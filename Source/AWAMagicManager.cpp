#include "AWAMagicManager.h"

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <regex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWACombatUtils.h"
#include "AWAConfigLog.h"
#include "AWAFormUtils.h"
#include "AWANotificationManager.h"
#include "AWAReloadGate.h"
#include "RE/A/ActorValueList.h"
#include "RE/M/MagicUtilities.h"
#include "RE/P/PlayerCharacter.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Listener lists are filled during startup and read-only afterwards (no lock needed).
    std::vector<MagicManager::SpellCastListener> listeners;

    std::vector<MagicManager::MagicEffectApplyListener> magicEffectListeners;

    std::vector<MagicManager::ActiveEffectListener> activeEffectListeners;

    // Spell FormID -> CostAV override. Rebuilt by RefreshCostOverrides() (kDataLoaded and ReloadConfig()) while the
    // GetAssociatedResource/interrupt-cast hooks read it on game threads, so every access is locked.
    std::unordered_map<RE::FormID, RE::ActorValue> costOverrides;
    std::shared_mutex costOverridesMutex;

    // Guards descriptionTemplates, blockedDescriptions and descriptionTargets: Trigger Function:UpdateDescription,
    // settings menu Mechanics and Perk/Skill description gates can all refresh descriptions from different threads.
    // Recursive because RefreshAllRegisteredDescriptions() calls RefreshEffectDescription().
    std::recursive_mutex descriptionMutex;

    // ORIGINAL (untouched) magicItemDescription text of every EffectSetting RefreshEffectDescription has touched, by
    // FormID: captured lazily, the first time we see that effect, BEFORE substituting anything. Every refresh
    // rebuilds from this pristine original: once a "<Global=...>" tag becomes a literal number, there's no way to
    // find where it was.
    std::unordered_map<RE::FormID, std::string> descriptionTemplates;

    std::unordered_set<RE::FormID> blockedDescriptions;

    // Every EffectSetting ever passed to RegisterDescriptionTarget, deduplicated by FormID (matches
    // descriptionTemplates and avoids depending on pointer identity).
    std::unordered_map<RE::FormID, RE::EffectSetting*> descriptionTargets;

    // Description variants by the FormID of the effect whose text they replace (see RegisterDescriptionVariant).
    struct DescriptionVariant {
        RE::EffectSetting* alternate = nullptr;
        std::function<bool()> useAlternate;
    };

    std::unordered_map<RE::FormID, std::vector<DescriptionVariant>> descriptionVariants;

    // "<mag>" / "<dur>" sources by the FormID of the effect whose text they fill (see RegisterDescriptionTarget).
    struct DescriptionValueSource {
        RE::EffectSetting* effect = nullptr;
        RE::SpellItem* spell = nullptr;
    };

    std::unordered_map<RE::FormID, DescriptionValueSource> descriptionValueSources;

    // Formats value like the engine's own tag substitution (printf-style %f, 6 decimals), then trims trailing zeros
    // (and the decimal point if nothing is left after it): 20.000000 -> "20", 20.001000 -> "20.001".
    std::string FormatTrimmedNumber(float value) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6f", value);

        std::string text(buf);

        if (auto dot = text.find('.'); dot != std::string::npos) {
            auto lastNonZero = text.find_last_not_of('0');
            text.erase(lastNonZero + 1);

            if (!text.empty() && text.back() == '.') {
                text.pop_back();
            }
        }

        return text;
    }

    // Replaces every "<Global=EditorID>" (optionally "<Global=EditorID*N>" / "<Global=EditorID/N>") in 'text' with
    // that Global's current value (FormatTrimmedNumber). wrapInAngles=true keeps the result as "<value>", which is
    // what the ENGINE expects when it renders a MagicEffect description afterwards (it strips the brackets);
    // false gives the bare number, for text we display ourselves (Skill Menu). Tags whose Global doesn't resolve
    // are left untouched. Other tags (<dur>, <mag>, ...) are not touched.
    std::string SubstituteGlobalTags(const std::string& text, bool wrapInAngles) {
        static const std::regex globalTagPattern(R"(<Global=([^>*/]+)(?:([*/])([0-9]*\.?[0-9]+))?>)");

        std::string result;
        result.reserve(text.size());

        auto begin = text.cbegin();
        std::smatch match;

        while (std::regex_search(begin, text.cend(), match, globalTagPattern)) {
            result.append(begin, begin + match.position(0));

            auto* global = FormUtils::LookupRef<RE::TESGlobal>(match[1].str());

            if (global) {
                float value = global->value;

                if (match[2].matched) {
                    float factor = std::stof(match[3].str());

                    if (match[2].str() == "*") {
                        value *= factor;
                    } else if (factor != 0.0f) {
                        value /= factor;
                    }
                }

                if (wrapInAngles) {
                    result += '<';
                }

                result += FormatTrimmedNumber(value);

                if (wrapInAngles) {
                    result += '>';
                }
            } else {
                result.append(match[0].first, match[0].second);
            }

            begin += match.position(0) + match.length(0);
        }

        result.append(begin, text.cend());

        return result;
    }

        // Replaces "<mag>" / "<dur>" (any case) in 'text' with the magnitude / duration of the entry source.effect has
    // in source.spell, wrapped in angle brackets like SubstituteGlobalTags(text, true) does, since the engine
    // renders the final text afterwards. Left untouched if the spell has no such entry.
    std::string SubstituteEffectValueTags(const std::string& text, const DescriptionValueSource& source) {
        if (!source.effect || !source.spell) {
            return text;
        }

        const RE::Effect* entry = nullptr;

        for (const auto* effectItem : source.spell->effects) {
            if (effectItem && effectItem->baseEffect == source.effect) {
                entry = effectItem;
                break;
            }
        }

        if (!entry) {
            return text;
        }

        static const std::regex valueTagPattern(R"(<(mag|dur)>)", std::regex::icase);

        std::string result;
        result.reserve(text.size());

        auto begin = text.cbegin();
        std::smatch match;

        while (std::regex_search(begin, text.cend(), match, valueTagPattern)) {
            result.append(begin, begin + match.position(0));

            std::string kind = match[1].str();
            std::transform(kind.begin(), kind.end(), kind.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            const float value =
                kind == "mag" ? entry->effectItem.magnitude : static_cast<float>(entry->effectItem.duration);

            result += '<';
            result += FormatTrimmedNumber(value);
            result += '>';

            begin += match.position(0) + match.length(0);
        }

        result.append(begin, text.cend());

        return result;
    }

    using GetAssociatedResource_t = RE::ActorValue (*)(RE::MagicItem*, RE::MagicSystem::CastingSource);

    // Trampoline to the ORIGINAL code, built by MinHook (prologue already relocated). Don't use
    // Trampoline::write_branch<5> for this: it only returns a valid "original" if a JMP/CALL rel32 already exists at
    // the hooked address; at the start of a normal function it returns garbage and the game crashes
    // (EXCEPTION_ACCESS_VIOLATION) on the first call.
    GetAssociatedResource_t _GetAssociatedResource = nullptr;

    struct ProjectileSwapRule {
        RE::EffectSetting* effect = nullptr;
        RE::BGSProjectile* projectile = nullptr;
        MagicManager::ProjectileSwapPredicate predicate;
    };

    std::vector<ProjectileSwapRule> projectileSwapRules;
    std::shared_mutex projectileSwapMutex;

    using ProjectileLaunch_t = RE::ProjectileHandle* (*)(RE::ProjectileHandle*, RE::Projectile::LaunchData&);

    // Trampoline to the original Projectile::Launch, built by MinHook (see the note on _GetAssociatedResource).
    ProjectileLaunch_t _ProjectileLaunch = nullptr;

    bool SpellCarriesEffect(RE::MagicItem* spell, RE::EffectSetting* effect) {
        for (auto* effectItem : spell->effects) {
            if (effectItem && effectItem->baseEffect == effect) {
                return true;
            }
        }

        return false;
    }

    // Every projectile in the game goes through here (arrows included), so the common path (no rules, or not a
    // spell, or not a registered effect's own projectile) must stay allocation-free and cheap.
    RE::ProjectileHandle* ProjectileLaunch_Hook(RE::ProjectileHandle* result, RE::Projectile::LaunchData& data) {
        if (data.spell && data.projectileBase && data.shooter) {
            std::vector<ProjectileSwapRule> matching;

            {
                std::shared_lock lock(projectileSwapMutex);

                for (auto& rule : projectileSwapRules) {
                    if (rule.effect && rule.effect->data.projectileBase == data.projectileBase &&
                        SpellCarriesEffect(data.spell, rule.effect)) {
                        matching.push_back(rule);
                    }
                }
            }

            // Predicates run outside the lock: they evaluate actor conditions and may call back into the engine.
            if (!matching.empty()) {
                if (auto* shooter = data.shooter->As<RE::Actor>()) {
                    for (auto& rule : matching) {
                        if (rule.predicate && !rule.predicate(shooter)) {
                            continue;
                        }

                        logger::debug("ProjectileLaunch: '{}' ({:08X}) launches a swapped projectile ({:08X})",
                                      data.spell->GetName(), shooter->GetFormID(), rule.projectile->GetFormID());

                        data.projectileBase = rule.projectile;

                        break;
                    }
                }
            }
        }

        return _ProjectileLaunch(result, data);
    }

    void InstallProjectileLaunchHook() {
        REL::Relocation<std::uintptr_t> target{RELOCATION_ID(42928, 44108)};

        if (auto status = MH_Initialize(); status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error("Projectile::Launch: MH_Initialize failed: {}", MH_StatusToString(status));
            return;
        }

        auto* targetPtr = reinterpret_cast<LPVOID>(target.address());

        if (auto status = MH_CreateHook(targetPtr, reinterpret_cast<LPVOID>(&ProjectileLaunch_Hook),
                                        reinterpret_cast<LPVOID*>(&_ProjectileLaunch));
            status != MH_OK) {
            logger::error("Projectile::Launch: MH_CreateHook failed: {}", MH_StatusToString(status));
            _ProjectileLaunch = nullptr;
            return;
        }

        if (auto status = MH_EnableHook(targetPtr); status != MH_OK) {
            logger::error("Projectile::Launch: MH_EnableHook failed: {}", MH_StatusToString(status));
            _ProjectileLaunch = nullptr;
            return;
        }

        logger::info("Projectile::Launch hook installed");
    }

    // ---- Hit shader swaps (see MagicManager::RegisterHitShaderSwap) ----

    struct HitShaderSwapRule {
        RE::EffectSetting* effect = nullptr;
        RE::TESEffectShader* shader = nullptr;
        MagicManager::HitShaderSwapPredicate predicate;
    };

    std::vector<HitShaderSwapRule> hitShaderSwapRules;
    std::shared_mutex hitShaderSwapMutex;

    // ---- Per-caster ignore resistance (see MagicManager::RegisterResistanceIgnore) ----

    struct ResistanceIgnoreRule {
        RE::EffectSetting* effect = nullptr;
        MagicManager::ResistanceIgnorePredicate predicate;
    };

    std::vector<ResistanceIgnoreRule> resistanceIgnoreRules;
    std::shared_mutex resistanceIgnoreMutex;

    // The caster of the MagicTarget::AddTarget call running on this thread (null outside of one): CheckResistance
    // itself doesn't receive the caster. A stack of one, restored on exit, so a nested AddTarget is safe.
    thread_local RE::TESObjectREFR* currentAddTargetCaster = nullptr;

    bool ShouldIgnoreResistance(const RE::EffectSetting* effect, RE::Actor* caster) {
        std::vector<MagicManager::ResistanceIgnorePredicate> matching;

        {
            std::shared_lock lock(resistanceIgnoreMutex);

            for (auto& rule : resistanceIgnoreRules) {
                if (rule.effect == effect) {
                    matching.push_back(rule.predicate);
                }
            }
        }

        // Predicates run outside the lock: they evaluate actor conditions and may call back into the engine.
        for (auto& predicate : matching) {
            if (!predicate || predicate(caster)) {
                return true;
            }
        }

        return false;
    }

        // ---- Per-effect magnitude / duration scaling (see MagicManager::RegisterEffectScale) ----

    struct EffectScaleRule {
        MagicManager::EffectScaleKind kind = MagicManager::EffectScaleKind::Magnitude;
        RE::EffectSetting* effect = nullptr;  // either this...
        RE::BGSKeyword* keyword = nullptr;    // ...or this
        MagicManager::EffectScaleFactor factor;
    };

    std::vector<EffectScaleRule> effectScaleRules;
    std::shared_mutex effectScaleMutex;
    std::atomic<bool> anyEffectScale{false};

    // Set by MagicManager::ScopedEffectInflictor (FormID: 0 = none).
    thread_local RE::FormID scopedInflictorID = 0;

    float ComputeEffectScale(MagicManager::EffectScaleKind kind, const RE::EffectSetting* effect, RE::Actor* inflictor,
                             float baseDuration = 0.0f) {
        if (!effect || !inflictor || !anyEffectScale.load(std::memory_order_relaxed)) {
            return 1.0f;
        }

        std::vector<MagicManager::EffectScaleFactor> matching;

        {
            std::shared_lock lock(effectScaleMutex);

            for (const auto& rule : effectScaleRules) {
                if (rule.kind != kind) {
                    continue;
                }

                const bool hit =
                    rule.effect ? rule.effect == effect
                                : (rule.keyword && const_cast<RE::EffectSetting*>(effect)->HasKeyword(rule.keyword));

                if (hit) {
                    matching.push_back(rule.factor);
                }
            }
        }

        // Factors run outside the lock: they evaluate actor conditions and read active effects.
        float scale = 1.0f;

        for (auto& factor : matching) {
            if (factor) {
                scale *= factor(inflictor, baseDuration);
            }
        }

        return scale;
    }

    // Who inflicted the effect being added: the scoped override, else the AddTarget caster.
    RE::Actor* EffectInflictor(RE::TESObjectREFR* caster) {
        if (scopedInflictorID != 0) {
            if (auto* scoped = RE::TESForm::LookupByID<RE::Actor>(scopedInflictorID)) {
                return scoped;
            }
        }

        return caster ? caster->As<RE::Actor>() : nullptr;
    }

    // One instance per patched vtable (each keeps its own "original" function pointers).
    template <std::size_t Tag>
    struct MagicTargetHook {
        using AddTarget_t = bool (*)(RE::MagicTarget*, RE::MagicTarget::AddTargetData&);
        using CheckResistance_t = float (*)(RE::MagicTarget*, RE::MagicItem*, RE::Effect*, RE::TESBoundObject*);

        static inline std::uintptr_t originalAddTarget = 0;
        static inline std::uintptr_t originalCheckResistance = 0;

        static bool AddTarget(RE::MagicTarget* self, RE::MagicTarget::AddTargetData& data) {
            auto* previous = currentAddTargetCaster;
            currentAddTargetCaster = data.caster;

            auto* baseEffect = data.effect ? data.effect->baseEffect : nullptr;
            float durationScale = 1.0f;
            float magnitudeBase = 0.0f;
            float magnitudeScaled = 0.0f;
            std::vector<RE::ActiveEffect*> before;

            if (baseEffect && anyEffectScale.load(std::memory_order_relaxed)) {
                auto* inflictor = EffectInflictor(data.caster);

                const float baseDuration = data.effect ? static_cast<float>(data.effect->effectItem.duration) : 0.0f;

                const float magnitudeScale =
                    ComputeEffectScale(MagicManager::EffectScaleKind::Magnitude, baseEffect, inflictor, baseDuration);

                if (magnitudeScale != 1.0f) {
                    magnitudeBase = data.magnitude != 0.0f ? data.magnitude : data.effect->effectItem.magnitude;
                    magnitudeScaled = magnitudeBase * magnitudeScale;

                    logger::debug("AddTarget: '{}' magnitude {} x {} (inflictor {:08X}, override was {})",
                                  baseEffect->GetName(), magnitudeBase, magnitudeScale,
                                  inflictor ? inflictor->GetFormID() : 0, data.magnitude);

                    data.magnitude = magnitudeScaled;
                }

                durationScale =
                    ComputeEffectScale(MagicManager::EffectScaleKind::Duration, baseEffect, inflictor, baseDuration);

                if (durationScale != 1.0f) {
                    if (auto* list = self->GetActiveEffectList()) {
                        for (auto* activeEffect : *list) {
                            before.push_back(activeEffect);
                        }
                    }
                }
            }

            const bool result = reinterpret_cast<AddTarget_t>(originalAddTarget)(self, data);

            if (result && (magnitudeScaled != 0.0f || durationScale != 1.0f)) {
                if (auto* list = self->GetActiveEffectList()) {
                    // Only continuous damage/heal ("Value Modifier") effects read the magnitude on every frame, so only
                    // they can be fixed up afterwards; a Peak Value Modifier (Fortify, Slow...) applied its change at
                    // the start and would be left unbalanced when it ends.
                    const bool continuous =
                        baseEffect->data.archetype == RE::EffectArchetypes::ArchetypeID::kValueModifier;

                    for (auto* activeEffect : *list) {
                        if (!activeEffect || activeEffect->effect != data.effect) {
                            continue;
                        }

                        if (magnitudeScaled != 0.0f && continuous &&
                            activeEffect->GetCasterActor().get() == data.caster) {
                            // A hostile effect's active magnitude is stored NEGATIVE (log: -30 for a base of 30), so
                            // compare absolute values and keep the sign when writing.
                            const float current = std::abs(activeEffect->magnitude);
                            const float base = std::abs(magnitudeBase);
                            const float tolerance = 0.001f * (std::max)(1.0f, base);
                            const bool unscaled = std::abs(current - base) <= tolerance;

                            logger::debug("AddTarget: '{}' active effect magnitude {} (base {}, scaled {}){}",
                                          baseEffect->GetName(), activeEffect->magnitude, magnitudeBase,
                                          magnitudeScaled, unscaled ? " -> fixed up" : "");

                            if (unscaled) {
                                activeEffect->magnitude = std::copysign(magnitudeScaled, activeEffect->magnitude);
                            }
                        }

                        if (durationScale != 1.0f && activeEffect->duration > 0.0f &&
                            std::find(before.begin(), before.end(), activeEffect) == before.end()) {
                            logger::debug("AddTarget: '{}' duration {} x {}", baseEffect->GetName(),
                                          activeEffect->duration, durationScale);

                            activeEffect->duration *= durationScale;
                        }
                    }
                }
            }

            currentAddTargetCaster = previous;

            return result;
        }

        static float CheckResistance(RE::MagicTarget* self, RE::MagicItem* item, RE::Effect* effect,
                                     RE::TESBoundObject* source) {
            const float resistance =
                reinterpret_cast<CheckResistance_t>(originalCheckResistance)(self, item, effect, source);

            // 1.0 = the target doesn't resist it at all: nothing to undo (also keeps the common path cheap).
            if (resistance != 1.0f && currentAddTargetCaster && effect && effect->baseEffect) {
                if (auto* caster = currentAddTargetCaster->As<RE::Actor>();
                    caster && ShouldIgnoreResistance(effect->baseEffect, caster)) {
                    logger::debug("CheckResistance: '{}' ({:08X}) ignores the target's resistance ({}) to '{}'",
                                  caster->GetName(), caster->GetFormID(), resistance, effect->baseEffect->GetName());

                    return 1.0f;
                }
            }

            return resistance;
        }
    };

    template <class Hook>
    void HookMagicTargetVtable(REL::Relocation<std::uintptr_t> vtable, const char* name) {
        // MagicTarget virtuals: 0x01 = AddTarget, 0x0A = CheckResistance.
        Hook::originalAddTarget = vtable.write_vfunc(0x01, reinterpret_cast<std::uintptr_t>(&Hook::AddTarget));
        Hook::originalCheckResistance =
            vtable.write_vfunc(0x0A, reinterpret_cast<std::uintptr_t>(&Hook::CheckResistance));

        logger::info("MagicTarget::AddTarget/CheckResistance hooked on the {} vtable", name);
    }

    // The MagicTarget part of an Actor is vtable #4 (TESObjectREFR brings 4: TESForm, BSHandleRefObject,
    // BSTEventSink<BSAnimationGraphEvent>, IAnimationGraphManagerHolder). Every NPC/creature is a Character and
    // the player a PlayerCharacter, each with its own copy of that vtable.
    void InstallResistanceHook() {
        HookMagicTargetVtable<MagicTargetHook<0>>(REL::Relocation<std::uintptr_t>{RE::VTABLE_Character[4]},
                                                  "Character");
        HookMagicTargetVtable<MagicTargetHook<1>>(REL::Relocation<std::uintptr_t>{RE::VTABLE_PlayerCharacter[4]},
                                                  "PlayerCharacter");
    }

    void Dispatch(const MagicManager::SpellCastEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : listeners) {
            listener(event);
        }
    }

    void Dispatch(const MagicManager::MagicEffectApplyEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : magicEffectListeners) {
            listener(event);
        }
    }

    void Dispatch(const MagicManager::ActiveEffectEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : activeEffectListeners) {
            listener(event);
        }
    }

    void FillSpellInformation(MagicManager::SpellCastEvent& event, RE::SpellItem* spell) {
        if (!spell) {
            return;
        }

        event.spell = spell;

        event.castingType = spell->GetCastingType();
        event.delivery = spell->GetDelivery();
        event.spellType = spell->GetSpellType();

        event.instantCast = spell->data.flags.all(RE::SpellItem::SpellFlag::kInstantCast);

        event.ignoreResistance = spell->data.flags.all(RE::SpellItem::SpellFlag::kIgnoreResistance);

        event.ignoreLOS = spell->data.flags.all(RE::SpellItem::SpellFlag::kIgnoreLOSCheck);

        event.noAbsorb = spell->data.flags.all(RE::SpellItem::SpellFlag::kNoAbsorb);

        event.noDualCast = spell->data.flags.all(RE::SpellItem::SpellFlag::kNoDualCastMods);

        event.concentration = event.castingType == RE::MagicSystem::CastingType::kConcentration;

        event.fireAndForget = event.castingType == RE::MagicSystem::CastingType::kFireAndForget;

        event.constantEffect = event.castingType == RE::MagicSystem::CastingType::kConstantEffect;

        event.touch = event.delivery == RE::MagicSystem::Delivery::kTouch;

        event.aimed = event.delivery == RE::MagicSystem::Delivery::kAimed;

        event.targetActor = event.delivery == RE::MagicSystem::Delivery::kTargetActor;

        event.targetLocation = event.delivery == RE::MagicSystem::Delivery::kTargetLocation;

        event.self = event.delivery == RE::MagicSystem::Delivery::kSelf;

        event.school = spell->GetAssociatedSkill();

        event.effectCount = static_cast<std::uint32_t>(spell->effects.size());

        event.magickaCost = spell->CalculateMagickaCost(nullptr);

        event.range = spell->GetRange();

        for (auto& effect : spell->effects) {
            if (!effect || !effect->baseEffect) {
                continue;
            }

            auto* base = effect->baseEffect;

            // Magic Effect name
            event.effectNames.push_back(base->GetName());

            // Effect values
            event.effectMagnitudes.push_back(effect->effectItem.magnitude);
            event.effectDurations.push_back(effect->effectItem.duration);
            event.effectAreas.push_back(effect->effectItem.area);

            // Magic Effect keywords
            for (std::uint32_t i = 0; i < base->GetNumKeywords(); i++) {
                auto keyword = base->GetKeywordAt(i);

                if (keyword) {
                    event.effectKeywords.push_back(*keyword);
                }
            }

            // Archetype
            event.archetypes.push_back(base->GetArchetype());

            // Flags
            if (base->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kHostile)) {
                event.hasHostileEffect = true;
            }

            if (base->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kRecover)) {
                event.hasRecoverEffect = true;
            }

            if (base->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kDetrimental)) {
                event.hasDetrimentalEffect = true;
            }

            if (event.hasDetrimentalEffect) {
                event.hostile = true;
            }
        }
    }

    void FillMagicEffectInformation(MagicManager::MagicEffectApplyEvent& event, RE::EffectSetting* effect) {
        if (!effect) {
            return;
        }

        event.effect = effect;

        event.effectID = effect->GetFormID();

        event.editorID = effect->GetFormEditorID();

        event.school = effect->GetMagickSkill();

        event.resistance = effect->data.resistVariable;

        event.baseCost = effect->data.baseCost;

        event.taperWeight = effect->data.taperWeight;

        event.taperCurve = effect->data.taperCurve;

        event.taperDuration = effect->data.taperDuration;

        event.effectName = effect->GetName();

        event.archetype = effect->GetArchetype();

        event.hostile = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kHostile);

        event.recover = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kRecover);

        event.detrimental = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kDetrimental);

        event.noDuration = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kNoDuration);

        event.noMagnitude = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kNoMagnitude);

        event.powerAffectsMagnitude =
            effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kPowerAffectsMagnitude);

        event.powerAffectsDuration =
            effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kPowerAffectsDuration);

        event.hideInUI = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kHideInUI);

        event.fxPersist = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kFXPersist);

        event.snapToNavmesh = effect->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kSnapToNavMesh);

        for (std::uint32_t i = 0; i < effect->GetNumKeywords(); i++) {
            auto keyword = effect->GetKeywordAt(i);

            if (keyword) {
                event.keywords.push_back(*keyword);
            }
        }
    }

    struct MagicEffectKeyHash {
        std::size_t operator()(const MagicManager::MagicEffectApplyKey& key) const {
            return std::hash<RE::FormID>()(key.caster) ^ (std::hash<RE::FormID>()(key.target) << 1) ^
                   (std::hash<RE::FormID>()(key.effect) << 2);
        }
    };

    constexpr auto MAGIC_EFFECT_INTERVAL = std::chrono::seconds(1);

    AWA::CombatUtils::EventThrottle<MagicManager::MagicEffectApplyKey, MagicEffectKeyHash> magicEffectThrottle(
        MAGIC_EFFECT_INTERVAL);

    // Guards magicEffectThrottle (effect apply events can arrive on several threads).
    std::mutex throttleMutex;

    bool ShouldDispatchMagicEffect(RE::Actor* caster, RE::Actor* target, RE::EffectSetting* effect) {
        if (!caster || !target || !effect) {
            return true;
        }

        MagicManager::MagicEffectApplyKey key{caster->GetFormID(), target->GetFormID(), effect->GetFormID()};

        std::lock_guard lock(throttleMutex);

        return magicEffectThrottle.ShouldDispatch(key);
    }

    RE::ActorValue GetAssociatedResource_Hook(RE::MagicItem* a_item, RE::MagicSystem::CastingSource a_castingSource) {
        // This hook has no caster parameter: costOverrides is keyed only by spell FormID, so there's no way to tell
        // whether the player or an NPC is casting. Every overridden ability comes from a player-facing [Ability]
        // hotkey/cycle entry, so an NPC casting one is an unlikely edge case; checking the player's GodMode
        // unconditionally is a deliberate simplification.
        //
        // Vanilla Magicka casts already cost nothing under GodMode (the engine's cost check special-cases it);
        // redirecting to another AV bypasses that, so it's re-added here: while GodMode is on, fall back to the
        // ORIGINAL resource instead of our override and let the vanilla path skip the cost.
        if (RE::PlayerCharacter::IsGodMode()) {
            return _GetAssociatedResource(a_item, a_castingSource);
        }

        if (a_item) {
            std::shared_lock lock(costOverridesMutex);

            if (auto it = costOverrides.find(a_item->GetFormID()); it != costOverrides.end()) {
                return it->second;
            }
        }

        return _GetAssociatedResource(a_item, a_castingSource);
    }

    // Vanilla's own "cast failed" cleanup (flash the resource meter, show the "not enough X" message, interrupt the
    // casting animation, clear currentSpell), called from two fixed call sites inside the engine's ActorMagicCaster
    // cast-check flow. Fully replaces the vanilla body (vanilla hardcodes Magicka for CannotCastReason::kMagicka
    // without consulting GetAssociatedResource) with equivalent behavior, substituting our resolved CostAV
    // (costOverrides) wherever vanilla would have flashed/reported Magicka.
    void FlashResourceMeter(RE::ActorValue av) {
        using func_t = void (*)(RE::ActorValue);
        REL::Relocation<func_t> func{RELOCATION_ID(51907, 52845)};
        func(av);
    }

    void CostAVInterruptCastHook(RE::ActorMagicCaster* caster, RE::MagicSystem::CannotCastReason reason) {
        if (caster && caster->currentSpell && caster->actor == RE::PlayerCharacter::GetSingleton()) {
            RE::ActorValue av = RE::ActorValue::kMagicka;

            if (auto* spell = caster->currentSpell->As<RE::SpellItem>()) {
                std::shared_lock lock(costOverridesMutex);

                if (auto it = costOverrides.find(spell->GetFormID()); it != costOverrides.end()) {
                    av = it->second;
                }
            }

            switch (reason) {
                case RE::MagicSystem::CannotCastReason::kMagicka: {
                    FlashResourceMeter(av);

                    switch (av) {
                        case RE::ActorValue::kHealth:
                            AWANotification::NotificationManager::Show(AWANotification::Type::NotEnoughHealth);
                            break;
                        case RE::ActorValue::kStamina:
                            AWANotification::NotificationManager::Show(AWANotification::Type::NotEnoughStamina);
                            break;
                        default:
                            AWANotification::NotificationManager::Show(AWANotification::Type::NotEnoughMagicka);
                            break;
                    }

                    break;
                }

                case RE::MagicSystem::CannotCastReason::kShoutWhileRecovering:
                    FlashResourceMeter(RE::ActorValue::kVoiceRate);
                    break;

                default:
                    break;
            }
        }

        if (caster && caster->actor) {
            switch (caster->castingSource) {
                case RE::MagicSystem::CastingSource::kLeftHand:
                    RE::SourceActionMap::DoAction(caster->actor, RE::DEFAULT_OBJECT::kActionLeftInterrupt);
                    break;
                case RE::MagicSystem::CastingSource::kRightHand:
                    RE::SourceActionMap::DoAction(caster->actor, RE::DEFAULT_OBJECT::kActionRightInterrupt);
                    break;
                case RE::MagicSystem::CastingSource::kOther:
                    RE::SourceActionMap::DoAction(caster->actor, RE::DEFAULT_OBJECT::kActionVoiceInterrupt);
                    break;
                default:
                    break;
            }
        }

        if (caster) {
            caster->SetCurrentSpellImpl(nullptr);
            caster->flags.reset(RE::ActorMagicCaster::Flags::kNone, RE::ActorMagicCaster::Flags::kDualCasting);
        }
    }

    void InstallInterruptCastHook() {
        REL::Relocation<std::uintptr_t> target1{RELOCATION_ID(33355, 34136), 0x51};
        REL::Relocation<std::uintptr_t> target2{RELOCATION_ID(33358, 34139), 0xB9};

        // Offsets INSIDE a function change when the game is recompiled (ex: 1.7.x). Before overwriting anything,
        // check that both sites are still a CALL rel32 (0xE8) to the SAME function (the "cast failed" cleanup, see
        // FlashResourceMeter). If not, don't install the hook (CostAV only loses the meter/message adjustment on a
        // failed cast) instead of corrupting engine code.
        auto callDestination = [](std::uintptr_t site) -> std::uintptr_t {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(site);

            if (bytes[0] != 0xE8) {
                return 0;
            }

            std::int32_t disp = 0;
            std::memcpy(&disp, bytes + 1, sizeof(disp));

            return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(site) + 5 + disp);
        };

        const auto destination1 = callDestination(target1.address());
        const auto destination2 = callDestination(target2.address());

        if (destination1 == 0 || destination1 != destination2) {
            logger::error(
                "CostAV interrupt-cast hook NOT installed: call sites don't match the expected pattern "
                "(offsets probably changed in this game version)");
            return;
        }

        auto& trampoline = SKSE::GetTrampoline();

        trampoline.write_call<5>(target1.address(), CostAVInterruptCastHook);
        trampoline.write_call<5>(target2.address(), CostAVInterruptCastHook);

        logger::info("CostAV interrupt-cast hook installed");
    }

    void InstallCostAVHook() {
        REL::Relocation<std::uintptr_t> target{RELOCATION_ID(33817, 34609)};

        if (auto status = MH_Initialize(); status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error("GetAssociatedResource: MH_Initialize failed: {}", MH_StatusToString(status));
            return;
        }

        auto* targetPtr = reinterpret_cast<LPVOID>(target.address());

        if (auto status = MH_CreateHook(targetPtr, reinterpret_cast<LPVOID>(&GetAssociatedResource_Hook),
                                        reinterpret_cast<LPVOID*>(&_GetAssociatedResource));
            status != MH_OK) {
            logger::error("GetAssociatedResource: MH_CreateHook failed: {}", MH_StatusToString(status));
            _GetAssociatedResource = nullptr;
            return;
        }

        if (auto status = MH_EnableHook(targetPtr); status != MH_OK) {
            logger::error("GetAssociatedResource: MH_EnableHook failed: {}", MH_StatusToString(status));
            _GetAssociatedResource = nullptr;
            return;
        }

        logger::info("GetAssociatedResource hook installed");
    }

    void InstallCostOverrides() {
        std::unordered_map<RE::FormID, RE::ActorValue> newOverrides;

        for (auto& ability : ConfigManager::GetAbilityInputs()) {
            if (ability.resolvedCostAV == RE::ActorValue::kNone) {
                continue;
            }

            auto* form = FormUtils::ResolveForm(ability);
            auto* spell = form ? form->As<RE::SpellItem>() : nullptr;

            if (!spell) {
                ConfigLog::Get()->warn("'{}': CostAV is defined but form is not a spell, ignoring", ability.name);
                continue;
            }

            newOverrides[spell->GetFormID()] = ability.resolvedCostAV;

            ConfigLog::Get()->info("'{}': casting cost redirected to {}", ability.name, ability.resolvedCostAV);
        }

        std::unique_lock lock(costOverridesMutex);

        costOverrides = std::move(newOverrides);
    }

    class SpellCastSink : public RE::BSTEventSink<RE::TESSpellCastEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* event,
                                              RE::BSTEventSource<RE::TESSpellCastEvent>*) override {
            if (!event) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* caster = event->object ? event->object->As<RE::Actor>() : nullptr;

            if (!caster) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* form = RE::TESForm::LookupByID(event->spell);

            auto* spell = form ? form->As<RE::SpellItem>() : nullptr;

            if (!spell) {
                return RE::BSEventNotifyControl::kContinue;
            }

            MagicManager::SpellCastEvent castEvent;

            castEvent.caster = caster;
            castEvent.isPlayer = (caster == RE::PlayerCharacter::GetSingleton());

            FillSpellInformation(castEvent, spell);

            Dispatch(castEvent);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class MagicEffectApplySink : public RE::BSTEventSink<RE::TESMagicEffectApplyEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESMagicEffectApplyEvent* event,
                                              RE::BSTEventSource<RE::TESMagicEffectApplyEvent>*) override {
            if (!event) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* caster = event->caster ? event->caster->As<RE::Actor>() : nullptr;

            auto* target = event->target ? event->target->As<RE::Actor>() : nullptr;

            auto* form = RE::TESForm::LookupByID(event->magicEffect);

            auto* effect = form ? form->As<RE::EffectSetting>() : nullptr;

            if (!effect) {
                return RE::BSEventNotifyControl::kContinue;
            }

            if (!ShouldDispatchMagicEffect(caster, target, effect)) {
                return RE::BSEventNotifyControl::kContinue;
            }

            MagicManager::MagicEffectApplyEvent applyEvent;

            applyEvent.caster = caster;
            applyEvent.target = target;

            applyEvent.isPlayerCaster = caster == RE::PlayerCharacter::GetSingleton();

            applyEvent.isPlayerTarget = target == RE::PlayerCharacter::GetSingleton();

            FillMagicEffectInformation(applyEvent, effect);

            Dispatch(applyEvent);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class ActiveEffectSink : public RE::BSTEventSink<RE::TESActiveEffectApplyRemoveEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActiveEffectApplyRemoveEvent* event,
                                              RE::BSTEventSource<RE::TESActiveEffectApplyRemoveEvent>*) override {
            if (!event || activeEffectListeners.empty()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* target = event->target ? event->target->As<RE::Actor>() : nullptr;

            if (!target) {
                return RE::BSEventNotifyControl::kContinue;
            }

            MagicManager::ActiveEffectEvent activeEvent;

            activeEvent.caster = event->caster ? event->caster->As<RE::Actor>() : nullptr;
            activeEvent.target = target;
            activeEvent.uniqueID = event->activeEffectUniqueID;
            activeEvent.applied = event->isApplied;

            Dispatch(activeEvent);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Descriptions with a variant depend on live actor state (ex: Adrenaline), so they are rebuilt each time the
    // Magic menu opens (nothing changes while a menu is open: the game is paused).
    class MagicMenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event,
                                              RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (event && event->opening && std::string_view(event->menuName.c_str()) == RE::MagicMenu::MENU_NAME) {
                MagicManager::RefreshAllRegisteredDescriptions();
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    SpellCastSink g_spellCastSink;

    MagicEffectApplySink g_magicEffectApplySink;

    ActiveEffectSink g_activeEffectSink;

    MagicMenuSink g_magicMenuSink;

}

void MagicManager::RegisterSpellCastListener(SpellCastListener listener) { listeners.push_back(std::move(listener)); }

void MagicManager::RegisterMagicEffectListener(MagicEffectApplyListener listener) {
    magicEffectListeners.push_back(std::move(listener));
}

void MagicManager::RegisterActiveEffectListener(ActiveEffectListener listener) {
    activeEffectListeners.push_back(std::move(listener));
}

RE::ActiveEffect* MagicManager::FindActiveEffect(RE::Actor* target, std::uint16_t uniqueID) {
    auto* magicTarget = target ? target->AsMagicTarget() : nullptr;
    auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

    if (!effects) {
        return nullptr;
    }

    for (auto* activeEffect : *effects) {
        if (activeEffect && activeEffect->usUniqueID == uniqueID) {
            return activeEffect;
        }
    }

    return nullptr;
}

void MagicManager::RefreshCostOverrides() { InstallCostOverrides(); }

void MagicManager::RefreshEffectDescription(RE::EffectSetting* effect) {
    if (!effect) {
        return;
    }

    const auto formID = effect->GetFormID();

    // Which text to show: the effect's own, or the first variant whose predicate holds. Predicates are evaluated
    // before taking the lock (they read actor state), on a copy of the variant list.
    std::vector<DescriptionVariant> variants;

    {
        std::lock_guard lock(descriptionMutex);

        if (auto variantsIt = descriptionVariants.find(formID); variantsIt != descriptionVariants.end()) {
            variants = variantsIt->second;
        }
    }

    RE::EffectSetting* textSource = effect;

    for (const auto& variant : variants) {
        if (variant.alternate && variant.useAlternate && variant.useAlternate()) {
            textSource = variant.alternate;
            break;
        }
    }

    std::lock_guard lock(descriptionMutex);

    // First time we see this effect: cache its current text as the pristine original BEFORE touching anything.
    // Every later call for this same effect reuses that cached original.
    auto [it, inserted] = descriptionTemplates.try_emplace(formID, effect->magicItemDescription.c_str());

    if (blockedDescriptions.count(formID)) {
        effect->magicItemDescription = RE::BSFixedString("");
        return;
    }

    // The same pristine-original rule for the variant's source (its own text may have been rewritten already).
    if (textSource != effect) {
        it = descriptionTemplates.try_emplace(textSource->GetFormID(), textSource->magicItemDescription.c_str()).first;
    }

    const std::string& templateText = it->second;

    std::string result = SubstituteGlobalTags(templateText, true);

    if (auto sourceIt = descriptionValueSources.find(formID); sourceIt != descriptionValueSources.end()) {
        result = SubstituteEffectValueTags(result, sourceIt->second);
    }

    logger::debug("RefreshEffectDescription [{:08X}] template=\"{}\" -> result=\"{}\"", formID, templateText, result);

    effect->magicItemDescription = RE::BSFixedString(result.c_str());
}

std::string MagicManager::ResolveGlobalTags(const std::string& text) { return SubstituteGlobalTags(text, false); }

void MagicManager::RegisterDescriptionTarget(RE::EffectSetting* effect, RE::EffectSetting* valueEffect,
                                             RE::SpellItem* valueSpell) {
    if (!effect) {
        return;
    }

    std::lock_guard lock(descriptionMutex);

    descriptionTargets.try_emplace(effect->GetFormID(), effect);

    if (valueEffect && valueSpell) {
        descriptionValueSources[effect->GetFormID()] = {valueEffect, valueSpell};
    }
}

void MagicManager::RefreshAllRegisteredDescriptions() {
    std::lock_guard lock(descriptionMutex);

    for (auto& [formID, effect] : descriptionTargets) {
        RefreshEffectDescription(effect);
    }
}

void MagicManager::RegisterDescriptionVariant(RE::EffectSetting* effect, RE::EffectSetting* alternate,
                                              std::function<bool()> useAlternate) {
    if (!effect || !alternate || !useAlternate) {
        return;
    }

    std::lock_guard lock(descriptionMutex);

    descriptionVariants[effect->GetFormID()].push_back({alternate, std::move(useAlternate)});
    descriptionTargets.try_emplace(effect->GetFormID(), effect);
}

void MagicManager::ClearDescriptionVariants() {
    std::lock_guard lock(descriptionMutex);

    descriptionVariants.clear();
    descriptionValueSources.clear();
}

void MagicManager::SetDescriptionBlocked(RE::EffectSetting* effect, bool blocked) {
    if (!effect) {
        return;
    }

    {
        std::lock_guard lock(descriptionMutex);

        if (blocked) {
            blockedDescriptions.insert(effect->GetFormID());
        } else {
            blockedDescriptions.erase(effect->GetFormID());
        }
    }

    RefreshEffectDescription(effect);
}

void MagicManager::ClearProjectileSwaps() {
    std::unique_lock lock(projectileSwapMutex);

    projectileSwapRules.clear();
}

void MagicManager::RegisterProjectileSwap(RE::EffectSetting* effect, RE::BGSProjectile* projectile,
                                          ProjectileSwapPredicate predicate) {
    if (!effect || !projectile) {
        return;
    }

    std::unique_lock lock(projectileSwapMutex);

    projectileSwapRules.push_back({effect, projectile, std::move(predicate)});
}

void MagicManager::ClearHitShaderSwaps() {
    std::unique_lock lock(hitShaderSwapMutex);

    hitShaderSwapRules.clear();
}

void MagicManager::RegisterHitShaderSwap(RE::EffectSetting* effect, RE::TESEffectShader* shader,
                                         HitShaderSwapPredicate predicate) {
    if (!effect || !shader) {
        return;
    }

    std::unique_lock lock(hitShaderSwapMutex);

    hitShaderSwapRules.push_back({effect, shader, std::move(predicate)});
}

RE::TESEffectShader* MagicManager::GetHitShaderSwap(const RE::EffectSetting* effect, RE::Actor* inflictor) {
    if (!effect || !inflictor) {
        return nullptr;
    }

    std::vector<std::pair<RE::TESEffectShader*, HitShaderSwapPredicate>> matching;

    {
        std::shared_lock lock(hitShaderSwapMutex);

        for (const auto& rule : hitShaderSwapRules) {
            if (rule.effect == effect) {
                matching.emplace_back(rule.shader, rule.predicate);
            }
        }
    }

    // Predicates run outside the lock (they evaluate actor conditions).
    for (const auto& [shader, predicate] : matching) {
        if (!predicate || predicate(inflictor)) {
            return shader;
        }
    }

    return nullptr;
}

void MagicManager::ClearResistanceIgnores() {
    std::unique_lock lock(resistanceIgnoreMutex);

    resistanceIgnoreRules.clear();
}

void MagicManager::RegisterResistanceIgnore(RE::EffectSetting* effect, ResistanceIgnorePredicate predicate) {
    if (!effect) {
        return;
    }

    std::unique_lock lock(resistanceIgnoreMutex);

    resistanceIgnoreRules.push_back({effect, std::move(predicate)});
}

void MagicManager::ClearEffectScales() {
    std::unique_lock lock(effectScaleMutex);

    effectScaleRules.clear();
    anyEffectScale.store(false, std::memory_order_relaxed);
}

void MagicManager::RegisterEffectScale(EffectScaleKind kind, RE::EffectSetting* effect, RE::BGSKeyword* keyword,
                                       EffectScaleFactor factor) {
    if ((!effect && !keyword) || !factor) {
        return;
    }

    std::unique_lock lock(effectScaleMutex);

    effectScaleRules.push_back({kind, effect, keyword, std::move(factor)});
    anyEffectScale.store(true, std::memory_order_relaxed);
}

float MagicManager::GetEffectScale(EffectScaleKind kind, const RE::EffectSetting* effect, RE::Actor* inflictor,
                                   float baseDuration) {
    return ComputeEffectScale(kind, effect, inflictor, baseDuration);
}

MagicManager::ScopedEffectInflictor::ScopedEffectInflictor(RE::Actor* inflictor) : previous_(scopedInflictorID) {
    scopedInflictorID = inflictor ? inflictor->GetFormID() : 0;
}

MagicManager::ScopedEffectInflictor::~ScopedEffectInflictor() { scopedInflictorID = previous_; }

float MagicManager::ResistanceFactor(RE::Actor* target, RE::ActorValue resistAV) {
    if (!target || resistAV == RE::ActorValue::kNone) {
        return 1.0f;
    }

    auto* avOwner = target->AsActorValueOwner();

    if (!avOwner) {
        return 1.0f;
    }

    const float resist = std::clamp(avOwner->GetActorValue(resistAV), -100.0f, 100.0f);

    return 1.0f - resist / 100.0f;
}

RE::Actor* MagicManager::CurrentAddTargetCaster() {
    return currentAddTargetCaster ? currentAddTargetCaster->As<RE::Actor>() : nullptr;
}

bool MagicManager::IgnoresResistance(const RE::EffectSetting* effect, RE::Actor* caster) {
    if (!effect || !caster) {
        return false;
    }

    return ShouldIgnoreResistance(effect, caster);
}

namespace {
    // Recent hits of one cast, per caster (see MagicManager::SpreadBehind). Records live a few hundred
    // milliseconds, so this stays tiny.
    struct SpreadHit {
        RE::FormID formID = 0;
        RE::ObjectRefHandle handle;
        std::chrono::steady_clock::time_point time{};

        // Spread keys already given to this actor in this window. Non-empty = it is a spread RECIPIENT, so it
        // must never act as a source itself (no chains).
        std::vector<std::uint64_t> keysSpread;
    };

    std::unordered_map<RE::FormID, std::vector<SpreadHit>> spreadHits;
    std::mutex spreadHitsMutex;

    bool ActorHasEffect(RE::Actor* actor, RE::EffectSetting* effect) {
        if (!actor || !effect) {
            return false;
        }

        auto* magicTarget = actor->AsMagicTarget();

        return magicTarget && magicTarget->HasMagicEffect(effect);
    }
}

std::uint64_t MagicManager::SpreadKeyForName(const std::string& name) {
    // Bit 32 keeps name keys apart from spell keys (a FormID never reaches it).
    return 0x100000000ull | (static_cast<std::uint64_t>(std::hash<std::string>{}(name)) & 0xFFFFFFFFull);
}

std::uint32_t MagicManager::SpreadBehind(RE::Actor* caster, RE::Actor* hitActor, std::uint64_t spreadKey,
                                         const std::string& label, const SpreadBehindParams& params,
                                         const SpreadSourcePredicate& hasSource, const SpreadApplyFunction& applyTo) {
    if (!caster || !hitActor || !hasSource || !applyTo) {
        return 0;
    }

    struct Candidate {
        RE::NiPointer<RE::Actor> actor;

        // Already got a spread (any key): never a source.
        bool isRecipient = false;

        bool hasThisKey = false;
    };

    std::vector<Candidate> candidates;

    // 1) Record this hit and snapshot every live hit of this caster still inside the window.
    {
        const auto now = std::chrono::steady_clock::now();

        std::scoped_lock lock(spreadHitsMutex);

        // Housekeeping: nothing older than a few seconds is ever useful, whatever the caster's window.
        for (auto it = spreadHits.begin(); it != spreadHits.end();) {
            auto& records = it->second;

            records.erase(
                std::remove_if(records.begin(), records.end(),
                               [&](const SpreadHit& hit) { return now - hit.time > std::chrono::seconds(5); }),
                records.end());

            it = records.empty() ? spreadHits.erase(it) : std::next(it);
        }

        auto& records = spreadHits[caster->GetFormID()];

        records.erase(std::remove_if(records.begin(), records.end(),
                                     [&](const SpreadHit& hit) {
                                         return std::chrono::duration<float>(now - hit.time).count() >
                                                params.windowSeconds;
                                     }),
                      records.end());

        const auto hitID = hitActor->GetFormID();

        const bool known =
            std::any_of(records.begin(), records.end(), [&](const SpreadHit& hit) { return hit.formID == hitID; });

        if (!known) {
            SpreadHit hit;

            hit.formID = hitID;
            hit.handle = hitActor->CreateRefHandle();
            hit.time = now;

            records.push_back(std::move(hit));
        }

        for (auto& hit : records) {
            auto ref = hit.handle.get();
            auto* actor = ref ? ref->As<RE::Actor>() : nullptr;

            if (!actor || actor->IsDead() || actor->IsDisabled() || !actor->Is3DLoaded()) {
                continue;
            }

            Candidate candidate;

            candidate.actor = RE::NiPointer<RE::Actor>(actor);
            candidate.isRecipient = !hit.keysSpread.empty();
            candidate.hasThisKey =
                std::find(hit.keysSpread.begin(), hit.keysSpread.end(), spreadKey) != hit.keysSpread.end();

            candidates.push_back(std::move(candidate));
        }
    }

    logger::debug("SpreadBehind: caster {:08X}, new hit {:08X}, '{}', {} live hit(s) in the {}s window",
                  caster->GetFormID(), hitActor->GetFormID(), label, candidates.size(), params.windowSeconds);

    for (auto& candidate : candidates) {
        logger::debug("SpreadBehind:   hit {:08X}: is a source={}, already a recipient={}, already has this={}",
                      candidate.actor->GetFormID(), hasSource(candidate.actor.get()), candidate.isRecipient,
                      candidate.hasThisKey);
    }

    if (candidates.size() < 2) {
        return 0;
    }

    // 2) Every (source B, recipient V) pair.
    constexpr float kDegreesToRadians = 0.017453292519943295f;

    const float angle = std::clamp(params.angleDegrees, 0.0f, 180.0f);
    const float cosLimit = std::cos(angle * kDegreesToRadians);
    const float radiusSq = params.radius * params.radius;

    const auto casterPos = caster->GetPosition();

    std::vector<RE::NiPointer<RE::Actor>> targets;

    for (auto& source : candidates) {
        if (source.isRecipient || !hasSource(source.actor.get())) {
            continue;
        }

        const auto sourcePos = source.actor->GetPosition();

        // Direction caster -> B on the ground plane. B on top of the caster: use where the caster is facing.
        float dx = sourcePos.x - casterPos.x;
        float dy = sourcePos.y - casterPos.y;
        float dLen = std::sqrt(dx * dx + dy * dy);

        if (dLen < 1.0f) {
            const float yaw = caster->GetAngleZ();

            dx = std::sin(yaw);
            dy = std::cos(yaw);
            dLen = 1.0f;
        }

        for (auto& other : candidates) {
            if (other.actor.get() == source.actor.get() || other.hasThisKey) {
                continue;
            }

            const bool alreadyChosen =
                std::any_of(targets.begin(), targets.end(),
                            [&](const RE::NiPointer<RE::Actor>& target) { return target.get() == other.actor.get(); });

            if (alreadyChosen || hasSource(other.actor.get())) {
                continue;
            }

            if (!other.actor->IsHostileToActor(caster)) {
                logger::debug("SpreadBehind:   {:08X} behind {:08X}? no: not hostile to the caster",
                              other.actor->GetFormID(), source.actor->GetFormID());
                continue;
            }

            const auto otherPos = other.actor->GetPosition();

            const float vx = otherPos.x - sourcePos.x;
            const float vy = otherPos.y - sourcePos.y;
            const float vz = otherPos.z - sourcePos.z;

            if (params.radius > 0.0f && vx * vx + vy * vy + vz * vz > radiusSq) {
                logger::debug("SpreadBehind:   {:08X} behind {:08X}? no: farther than the radius ({} > {})",
                              other.actor->GetFormID(), source.actor->GetFormID(),
                              std::sqrt(vx * vx + vy * vy + vz * vz), params.radius);
                continue;
            }

            // Same spot as B (|v| ~ 0): no direction to compare, counts as behind.
            const float vLen = std::sqrt(vx * vx + vy * vy);

            const float angleToDirection =
                vLen >= 1.0f
                    ? std::acos(std::clamp((vx * dx + vy * dy) / (vLen * dLen), -1.0f, 1.0f)) / kDegreesToRadians
                    : 0.0f;

            if (vLen >= 1.0f && vx * dx + vy * dy < vLen * dLen * cosLimit) {
                logger::debug(
                    "SpreadBehind:   {:08X} behind {:08X}? no: {} degrees off the caster->source line (limit {})",
                    other.actor->GetFormID(), source.actor->GetFormID(), angleToDirection, angle);
                continue;
            }

            logger::debug("SpreadBehind:   {:08X} behind {:08X}? yes ({} degrees, {} units)", other.actor->GetFormID(),
                          source.actor->GetFormID(), angleToDirection, std::sqrt(vx * vx + vy * vy + vz * vz));

            targets.push_back(other.actor);
        }
    }

    if (targets.empty()) {
        return 0;
    }

    // 3) Mark the recipients BEFORE applying (applying can re-enter events), then apply.
    {
        std::scoped_lock lock(spreadHitsMutex);

        auto it = spreadHits.find(caster->GetFormID());

        if (it != spreadHits.end()) {
            for (auto& hit : it->second) {
                for (auto& target : targets) {
                    if (hit.formID == target->GetFormID()) {
                        hit.keysSpread.push_back(spreadKey);
                    }
                }
            }
        }
    }

    for (auto& target : targets) {
        applyTo(target.get());
    }

    logger::debug("SpreadBehind: '{}' from {:08X} -> {} recipient(s)", label, caster->GetFormID(), targets.size());

    return static_cast<std::uint32_t>(targets.size());
}

std::uint32_t MagicManager::SpreadSpellBehind(RE::Actor* caster, RE::Actor* hitActor, RE::SpellItem* spell,
                                              const SpreadBehindParams& params, float magnitudeOverride) {
    if (!caster || !hitActor || !spell || !params.fromEffect) {
        return 0;
    }

    auto* magicCaster = caster->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant);

    if (!magicCaster) {
        logger::warn("SpreadSpellBehind: caster {:08X} has no instant magic caster", caster->GetFormID());

        return 0;
    }

    return SpreadBehind(
        caster, hitActor, spell->GetFormID(), spell->GetName(), params,
        [effect = params.fromEffect](RE::Actor* actor) { return ActorHasEffect(actor, effect); },
        [&](RE::Actor* target) {
            magicCaster->CastSpellImmediate(spell, false, target, 1.0f, false, magnitudeOverride, caster);
        });
}

std::uint32_t MagicManager::CastSpellOnHostilesInRadius(RE::Actor* caster, RE::SpellItem* spell, float radius,
                                                        float magnitudeOverride, std::uint32_t maxTargets) {
    if (!caster || !spell || radius <= 0.0f) {
        return 0;
    }

    auto* magicCaster = caster->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant);

    if (!magicCaster) {
        logger::warn("CastSpellOnHostilesInRadius: caster {:08X} has no instant magic caster", caster->GetFormID());

        return 0;
    }

    auto* processLists = RE::ProcessLists::GetSingleton();

    if (!processLists) {
        return 0;
    }

    const auto origin = caster->GetPosition();
    const float radiusSq = radius * radius;

    // NiPointer keeps every candidate alive until the casts below are done: a cast can trigger scripts/events that
    // unload or kill actors, and highActorHandles may change under us.
    struct Candidate {
        RE::NiPointer<RE::Actor> actor;
        float distanceSq = 0.0f;
    };

    std::vector<Candidate> candidates;

    for (auto& handle : processLists->highActorHandles) {
        auto actor = handle.get();

        if (!actor || actor.get() == caster) {
            continue;
        }

        if (actor->IsDead() || actor->IsDisabled() || !actor->Is3DLoaded()) {
            continue;
        }

        const auto pos = actor->GetPosition();

        const float dx = pos.x - origin.x;
        const float dy = pos.y - origin.y;
        const float dz = pos.z - origin.z;
        const float distanceSq = dx * dx + dy * dy + dz * dz;

        if (distanceSq > radiusSq) {
            continue;
        }

        if (!actor->IsHostileToActor(caster)) {
            continue;
        }

        candidates.push_back({std::move(actor), distanceSq});
    }

    if (maxTargets > 0 && candidates.size() > maxTargets) {
        std::partial_sort(candidates.begin(), candidates.begin() + maxTargets, candidates.end(),
                          [](const Candidate& a, const Candidate& b) { return a.distanceSq < b.distanceSq; });

        candidates.resize(maxTargets);
    }

    std::uint32_t casts = 0;

    for (auto& candidate : candidates) {
        magicCaster->CastSpellImmediate(spell, false, candidate.actor.get(), 1.0f, false, magnitudeOverride, caster);

        casts++;
    }

    logger::debug("CastSpellOnHostilesInRadius: '{}' from {:08X}, radius {} -> {} target(s)", spell->GetName(),
                  caster->GetFormID(), radius, casts);

    return casts;
}

void MagicManager::Install() {
    static bool installed = false;

    if (installed) {
        return;
    }

    installed = true;

    auto source = RE::ScriptEventSourceHolder::GetSingleton();

    if (!source) {
        return;
    }

    source->AddEventSink<RE::TESSpellCastEvent>(&g_spellCastSink);

    source->AddEventSink<RE::TESMagicEffectApplyEvent>(&g_magicEffectApplySink);

    source->AddEventSink<RE::TESActiveEffectApplyRemoveEvent>(&g_activeEffectSink);

    if (auto* ui = RE::UI::GetSingleton()) {
        ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_magicMenuSink);
    }

    InstallCostOverrides();
    InstallCostAVHook();
    InstallInterruptCastHook();
    InstallProjectileLaunchHook();
    InstallResistanceHook();

    logger::info("Magic Manager installed");

    RegisterSpellCastListener([](const SpellCastEvent& event) {
        if (!spdlog::default_logger_raw()->should_log(spdlog::level::debug)) {
            return;
        }

        logger::debug("========== Spell Cast ==========");

        logger::debug("Caster: {:08X} ({})", event.caster->GetFormID(), event.caster->GetName());

        logger::debug("Spell: {:08X} ({})", event.spell->GetFormID(), event.spell->GetName());

        logger::debug("SpellType={}", static_cast<int>(event.spellType));

        logger::debug("CastingType={} Delivery={}", static_cast<int>(event.castingType),
                      static_cast<int>(event.delivery));

        logger::debug("Hostile={}", event.hostile);

        logger::debug("Effect Flags | Hostile={} Recover={} Detrimental={}", event.hasHostileEffect,
                      event.hasRecoverEffect, event.hasDetrimentalEffect);

        logger::debug("Touch={} Aimed={} TargetActor={} TargetLocation={} Self={} Concentration={}", event.touch,
                      event.aimed, event.targetActor, event.targetLocation, event.self, event.concentration);

        logger::debug("School={}", static_cast<int>(event.school));

        logger::debug("Effects={}", event.effectCount);

        logger::debug("Magicka Cost={}", event.magickaCost);

        logger::debug("Archetypes:");

        for (auto archetype : event.archetypes) {
            logger::debug(" - {}", static_cast<int>(archetype));
        }

        logger::debug("Magic Effects:");

        for (size_t i = 0; i < event.effectNames.size(); i++) {
            logger::debug(" - {} | Magnitude={} Duration={} Area={}", event.effectNames[i], event.effectMagnitudes[i],
                          event.effectDurations[i], event.effectAreas[i]);
        }

        logger::debug("Keywords:");

        for (auto* keyword : event.effectKeywords) {
            logger::debug(" - {:08X} ({})", keyword->GetFormID(), keyword->GetFormEditorID());
        }

        logger::debug("Player={}", event.isPlayer);

        logger::debug("===============================");
    });

    RegisterMagicEffectListener([](const MagicEffectApplyEvent& event) {
        if (!spdlog::default_logger_raw()->should_log(spdlog::level::debug)) {
            return;
        }

        logger::debug("====== Magic Effect Apply ======");

        if (event.caster) {
            logger::debug("Caster: {:08X} ({})", event.caster->GetFormID(), event.caster->GetName());
        }

        if (event.target) {
            logger::debug("Target: {:08X} ({})", event.target->GetFormID(), event.target->GetName());
        }

        logger::debug("Effect: {:08X} ({}) [{}]", event.effectID, event.effectName, event.editorID);

        logger::debug("Archetype={}", static_cast<int>(event.archetype));

        logger::debug("School={} Resistance={}", static_cast<int>(event.school), static_cast<int>(event.resistance));

        logger::debug("Hostile={} Recover={} Detrimental={}", event.hostile, event.recover, event.detrimental);

        logger::debug("NoMagnitude={} NoDuration={} PowerMag={} PowerDur={}", event.noMagnitude, event.noDuration,
                      event.powerAffectsMagnitude, event.powerAffectsDuration);

        logger::debug("HideInUI={} FXPersist={} SnapToNavmesh={}", event.hideInUI, event.fxPersist,
                      event.snapToNavmesh);

        logger::debug("BaseCost={} TaperWeight={} TaperCurve={} TaperDuration={}", event.baseCost, event.taperWeight,
                      event.taperCurve, event.taperDuration);

        logger::debug("Keywords:");

        for (auto* keyword : event.keywords) {
            logger::debug(" - {:08X} ({})", keyword->GetFormID(), keyword->GetFormEditorID());
        }

        logger::debug("PlayerCaster={} PlayerTarget={}", event.isPlayerCaster, event.isPlayerTarget);

        logger::debug("===============================");
    });
}