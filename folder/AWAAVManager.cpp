#include "AWAAVManager.h"

#include <MinHook.h>

#include <algorithm>
#include <vector>

#include "AWAConditionsManager.h"
#include "AWAImmunityManager.h"
#include "AWAMagicManager.h"
#include "RE/A/ActiveEffect.h"
#include "RE/A/ActiveEffectReferenceEffectController.h"
#include "RE/D/DualValueModifierEffect.h"
#include "RE/P/PeakValueModifierEffect.h"
#include "RE/V/ValueModifierEffect.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    // The ValueModifierEffect applying a delta right now on this thread (set around ModifyActorValue), so the
    // ModActorValue hook can tell what kind of damage it is. scriptDepth > 0 while our own DamageActorValue runs.
    thread_local const RE::ActiveEffect* currentEffect = nullptr;
    thread_local int scriptDepth = 0;

    struct EffectScope {
        explicit EffectScope(const RE::ActiveEffect* effect) : previous(currentEffect) { currentEffect = effect; }
        ~EffectScope() { currentEffect = previous; }

        const RE::ActiveEffect* previous;
    };

    struct ScriptScope {
        ScriptScope() { ++scriptDepth; }
        ~ScriptScope() { --scriptDepth; }
    };

    std::vector<AVManager::BlockedDamageListener> blockedDamageListeners;

    // > 0 while a BlockedDamage listener runs on this thread: nested blocked deltas are not reported.
    thread_local int blockedNotifyDepth = 0;

    void NotifyBlockedDamage(const AVManager::BlockedDamageEvent& event) {
        if (blockedDamageListeners.empty()) {
            return;
        }

        ++blockedNotifyDepth;

        for (const auto& listener : blockedDamageListeners) {
            listener(event);
        }

        --blockedNotifyDepth;
    }

    // Fall damage: Health lost with no attacker, no magic effect and no script behind it, while the character
    // controller has just dropped from a height. The check on the drop is what tells it apart from drowning/traps,
    // which look the same to this hook. VERIFY (CLib fork): Actor::GetCharController(),
    // bhkCharacterController::fallStartHeight / fallTime.
    bool IsFallDamage(RE::Actor* target, RE::ActorValue av, float delta, RE::Actor* source) {
        if (!target || av != RE::ActorValue::kHealth || delta >= 0.0f || source) {
            return false;
        }

        auto* controller = target->GetCharController();

        if (!controller) {
            return false;
        }

        const float fallen = controller->fallStartHeight - target->GetPositionZ();

        logger::debug(
            "AVManager: sourceless Health delta {:.2f} on {:08X}: fallStartHeight={:.1f} z={:.1f} fallTime={:.2f}",
            delta, target->GetFormID(), controller->fallStartHeight, target->GetPositionZ(), controller->fallTime);

        return fallen > 1.0f;
    }

    ImmunityManager::DamageType ClassifyDelta(RE::Actor* target, RE::ActorValue av, float delta, RE::Actor* source) {
        if (scriptDepth > 0) {
            return ImmunityManager::DamageType::Unknown;
        }

        if (currentEffect) {
            return ImmunityManager::DamageTypeOf(currentEffect->GetBaseObject());
        }

        if (IsFallDamage(target, av, delta, source)) {
            return ImmunityManager::DamageType::Fall;
        }

        return ImmunityManager::DamageType::Physical;
    }

    // The magic effect behind the delta being applied (null for physical hits and for our own script deltas).
    // ImmunityManager uses it to know whether a Trigger's IgnoreResistance= lifts the resistance-like rules.
    const RE::EffectSetting* CurrentBaseEffect() {
        if (scriptDepth > 0 || !currentEffect) {
            return nullptr;
        }

        return currentEffect->GetBaseObject();
    }

    using ModActorValue_t = void (*)(RE::Character*, RE::ACTOR_VALUE_MODIFIER, RE::ActorValue, float, RE::Character*);

    // Pointer to the ORIGINAL code (the trampoline MinHook builds with the relocated function
    // prologue). It can't be a REL::Relocation filled by Trampoline::write_branch<5>: that returns
    // the target of a JMP/CALL rel32 already at the address, and there's none at the start of a
    // normal function, so the "original" would be garbage and the game would crash
    // (EXCEPTION_ACCESS_VIOLATION) on the first _ModActorValue call.
    ModActorValue_t _ModActorValue = nullptr;
    bool modActorValueHookInstalled = false;

    // Actor::ModActorValue: the convergence point of practically every AV delta (combat damage,
    // potion/spell healing, drains, regen). Same relocation as actor-value-generator's own
    // ModActorValueHook (RelocationID 37523/38468, validated by them on SE/AE/VR), reused for the
    // same reason they chose it: it catches every caller, unlike a Perk Entry Point condition,
    // which only sees the "normal" combat damage path.
    //
    // NOTE: their struct comment ("Note, hook is actually for SetBaseActorValue") looks like a
    // copy-paste error: the signature (modifier, av, delta, source actor) matches ModActorValue,
    // not SetBaseActorValue. Worth confirming in practice: log every delta reaching here for a
    // known AV (ex: Health) and compare with a real combat hit.
    void ModActorValue_Hook(RE::Character* a_target, RE::ACTOR_VALUE_MODIFIER a_modifier, RE::ActorValue a_av,
                            float a_delta, RE::Character* a_source) {
        // Filled below when an immunity takes Health off a delta from another actor; reported after the engine ran.
        AVManager::BlockedDamageEvent blockedEvent;
        bool notifyBlocked = false;

        if (a_target && a_delta != 0.0f) {
            const auto type = ClassifyDelta(a_target, a_av, a_delta, a_source);

            const auto* effect = CurrentBaseEffect();

            // A Condition's Spell is an ability the target "casts" on itself, so its damage arrives credited to the
            // target itself (or to nobody) and would look self-inflicted: credit it to whoever applied the
            // Condition, so resistances/immunities and IgnoreResistance= treat it like any other hit. Only affects
            // this check: the delta itself still goes to the engine with the original source.
            RE::Actor* immunitySource = a_source;

            if (effect && (!a_source || a_source == a_target)) {
                if (auto* applier = ConditionsManager::GetEffectApplier(a_target, effect)) {
                    immunitySource = applier;
                }
            }

            float pass = ImmunityManager::GetPassFraction(a_target, immunitySource, a_av, a_delta < 0.0f, type, effect);

            const float immunityPass = pass;

            // Damage the immunity took off a Health hit from another actor (ex: the Quen shield): reported to the
            // BlockedDamage listeners once the engine call below is done (they may apply deltas of their own).
            if (a_delta < 0.0f && a_av == RE::ActorValue::kHealth && pass < 1.0f && immunitySource &&
                immunitySource != a_target && blockedNotifyDepth == 0 && !blockedDamageListeners.empty()) {
                blockedEvent.attacker = immunitySource;
                blockedEvent.victim = a_target;
                blockedEvent.originalDamage = -a_delta;
                blockedEvent.blockedDamage = -a_delta * (1.0f - std::max(pass, 0.0f));
                blockedEvent.type = type;
                blockedEvent.effect = effect;
                notifyBlocked = true;
            }

            // Conditions' StackDamageTaken=: damage taken from ANOTHER actor is multiplied while the target holds the
            // Condition (ex: an armor-burned target takes more physical damage).
            if (a_delta < 0.0f && immunitySource && immunitySource != a_target) {
                pass *= ConditionsManager::GetDamageTakenFactor(a_target, a_av, type);
            }

            // The engine's own resistance (the effect's Resist Value, ex: ResistFire) is only applied to a spell
            // cast by ANOTHER actor, so a Condition's self-cast ability escapes it. For that damage (credited to its
            // applier above) the target's resistance is applied here, as the engine would have: the damage is scaled
            // by (1 - resist/100), unless a Trigger's IgnoreResistance= lifts it for the applier. A resistance of 100
            // blocks it entirely; a negative one (weakness) amplifies it.
            const bool conditionDamage = immunitySource != a_source && immunitySource != nullptr;

            if (conditionDamage && a_delta < 0.0f && effect->data.resistVariable != RE::ActorValue::kNone) {
                const float factor = MagicManager::ResistanceFactor(a_target, effect->data.resistVariable);

                if (factor != 1.0f && !MagicManager::IgnoresResistance(effect, immunitySource)) {
                    pass *= factor;
                }
            }

            if (immunityPass != 1.0f) {
                const float after = a_delta * std::max(immunityPass, 0.0f);
                const float change = std::abs(after) - std::abs(a_delta);

                logger::debug(
                    "Immunity: target={:08X} av={} {} {:.2f} -> {:.2f} ({:+.2f}, x{:.2f}) type={} source={:08X} "
                    "effect={}",
                    a_target->GetFormID(), static_cast<int>(a_av), a_delta < 0.0f ? "damage" : "restore",
                    std::abs(a_delta), std::abs(after), change, immunityPass, static_cast<int>(type),
                    immunitySource ? immunitySource->GetFormID() : 0, effect ? effect->GetFormEditorID() : "-");
            }

            if (pass != 1.0f || conditionDamage) {
                logger::debug(
                    "ModActorValue: target={:08X} av={} delta={:.2f} source={:08X} credited={:08X} effect={} ({:08X}) "
                    "type={} pass={:.2f}",
                    a_target->GetFormID(), static_cast<int>(a_av), a_delta, a_source ? a_source->GetFormID() : 0,
                    immunitySource ? immunitySource->GetFormID() : 0, effect ? effect->GetFormEditorID() : "-",
                    effect ? effect->GetFormID() : 0, static_cast<int>(type), pass);
            }

            if (pass <= 0.0f) {
                if (notifyBlocked) {
                    NotifyBlockedDamage(blockedEvent);
                }

                return;
            }

            a_delta *= pass;
        }

        _ModActorValue(a_target, a_modifier, a_av, a_delta, a_source);

        if (notifyBlocked) {
            NotifyBlockedDamage(blockedEvent);
        }
    }

    void InstallModActorValueHook() {
        REL::Relocation<std::uintptr_t> target{RELOCATION_ID(37523, 38468)};

        if (auto status = MH_Initialize(); status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
            logger::error("AVManager: MH_Initialize failed: {}", MH_StatusToString(status));
            return;
        }

        auto* targetPtr = reinterpret_cast<LPVOID>(target.address());

        if (auto status = MH_CreateHook(targetPtr, reinterpret_cast<LPVOID>(&ModActorValue_Hook),
                                        reinterpret_cast<LPVOID*>(&_ModActorValue));
            status != MH_OK) {
            logger::error("AVManager: MH_CreateHook(ModActorValue) failed: {}", MH_StatusToString(status));
            _ModActorValue = nullptr;
            return;
        }

        if (auto status = MH_EnableHook(targetPtr); status != MH_OK) {
            logger::error("AVManager: MH_EnableHook(ModActorValue) failed: {}", MH_StatusToString(status));
            _ModActorValue = nullptr;
            return;
        }

        modActorValueHookInstalled = true;

        logger::info("AVManager: ModActorValue hook installed");
    }

    using GetHitEffectShader_t = RE::TESEffectShader* (*)(RE::ActiveEffectReferenceEffectController*);
    REL::Relocation<GetHitEffectShader_t> _GetHitEffectShader;

    // The hit shader (fire/frost/etc. showing on the body) fires just from the effect "touching"
    // the target, regardless of resistance or magnitude (which is why even 100% vanilla resistance
    // doesn't prevent it). Blocking ModActorValue alone could never fix that visual bug, so this
    // intercepts the shader's real origin.
    RE::TESEffectShader* GetHitEffectShader_Hook(RE::ActiveEffectReferenceEffectController* a_this) {
        auto* original = _GetHitEffectShader(a_this);

        auto* activeEffect = a_this->effect;

        if (!activeEffect) {
            return original;
        }

        auto* targetRef = a_this->GetTargetReference();
        auto* target = targetRef ? targetRef->As<RE::Actor>() : nullptr;

        auto* baseEffect = activeEffect->GetBaseObject();

        // Who inflicted the effect: its caster, or, for a Condition's self-cast ability, whoever applied the Condition.
        RE::Actor* inflictor = nullptr;

        if (target && baseEffect) {
            if (const auto casterPtr = activeEffect->GetCasterActor()) {
                inflictor = casterPtr.get();
            }

            // The shader is queried while the effect is still being added: its caster may not be set yet.
            if (!inflictor) {
                inflictor = MagicManager::CurrentAddTargetCaster();
            }

            if (auto* applier = ConditionsManager::GetEffectApplier(target, baseEffect)) {
                inflictor = applier;
            }

            // Trigger SwapHitShader=: the shader this inflictor's effect shows instead.
            if (auto* swapped = MagicManager::GetHitShaderSwap(baseEffect, inflictor)) {
                original = swapped;
            }
        }

        if (!target || !baseEffect || !baseEffect->IsDetrimental()) {
            return original;
        }

        auto archetype = baseEffect->GetArchetype();

        const auto type = ImmunityManager::DamageTypeOf(baseEffect);

        bool immune = false;

        if (archetype == RE::EffectArchetype::kValueModifier) {
            auto av = baseEffect->data.primaryAV;

            immune =
                av != RE::ActorValue::kNone && ImmunityManager::IsImmune(target, av, true, type, inflictor, baseEffect);

        } else if (archetype == RE::EffectArchetype::kDualValueModifier) {
            // Affects two AVs at once (ex: Sparks: Health + Magicka). Only suppress the shader if
            // BOTH are immune: if just one blocks, the spell is still really affecting the other,
            // so the shader should keep showing.
            auto primaryAV = baseEffect->data.primaryAV;
            auto secondaryAV = baseEffect->data.secondaryAV;

            bool primaryImmune = primaryAV != RE::ActorValue::kNone &&
                                 ImmunityManager::IsImmune(target, primaryAV, true, type, inflictor, baseEffect);
            bool secondaryImmune = secondaryAV != RE::ActorValue::kNone &&
                                   ImmunityManager::IsImmune(target, secondaryAV, true, type, inflictor, baseEffect);

            immune = primaryImmune && secondaryImmune;
        }

        // A resistance of 100 (the effect's Resist Value, ex: ResistFire) blocks the effect completely, so, like a
        // full immunity, the shader mustn't show either. Not when the effect ignores resistance for whoever inflicted
        // it (Trigger IgnoreResistance=), nor for a Condition's self-cast effect with no known applier (the
        // resistance isn't applied to those: see ModActorValue_Hook).
        if (!immune && baseEffect->data.resistVariable != RE::ActorValue::kNone &&
            MagicManager::ResistanceFactor(target, baseEffect->data.resistVariable) <= 0.0f) {
            const bool selfCast = inflictor && inflictor == target;

            if (!selfCast) {
                immune = !(inflictor && MagicManager::IgnoresResistance(baseEffect, inflictor));
            }
        }

        logger::debug("HitShaderHook: targetID={:08X} effect={} inflictor={:08X} archetype={} immune={}",
                      target->GetFormID(), baseEffect->GetFormEditorID(), inflictor ? inflictor->GetFormID() : 0,
                      static_cast<int>(archetype), immune);

        if (immune) {
            return nullptr;
        }

        return original;
    }

    using ModifyActorValue_t = void (*)(RE::ValueModifierEffect*, RE::Actor*, float, RE::ActorValue);

    // ValueModifierEffect::ModifyActorValue (vfunc 0x20) is where an effect applies its delta. Peak and Dual effects
    // have their own vtables, so each gets its own hook (and original).
    REL::Relocation<ModifyActorValue_t> _ModifyActorValueBase;
    REL::Relocation<ModifyActorValue_t> _ModifyActorValuePeak;
    REL::Relocation<ModifyActorValue_t> _ModifyActorValueDual;

    void ModifyActorValue_HookBase(RE::ValueModifierEffect* a_this, RE::Actor* a_actor, float a_value,
                                   RE::ActorValue a_av) {
        EffectScope scope(a_this);
        _ModifyActorValueBase(a_this, a_actor, a_value, a_av);
    }

    void ModifyActorValue_HookPeak(RE::ValueModifierEffect* a_this, RE::Actor* a_actor, float a_value,
                                   RE::ActorValue a_av) {
        EffectScope scope(a_this);
        _ModifyActorValuePeak(a_this, a_actor, a_value, a_av);
    }

    void ModifyActorValue_HookDual(RE::ValueModifierEffect* a_this, RE::Actor* a_actor, float a_value,
                                   RE::ActorValue a_av) {
        EffectScope scope(a_this);
        _ModifyActorValueDual(a_this, a_actor, a_value, a_av);
    }

    void InstallEffectContextHooks() {
        constexpr std::size_t modifyActorValueIndex = 0x20;

        REL::Relocation<std::uintptr_t> baseVtbl{RE::ValueModifierEffect::VTABLE[0]};
        REL::Relocation<std::uintptr_t> peakVtbl{RE::PeakValueModifierEffect::VTABLE[0]};
        REL::Relocation<std::uintptr_t> dualVtbl{RE::DualValueModifierEffect::VTABLE[0]};

        _ModifyActorValueBase = baseVtbl.write_vfunc(modifyActorValueIndex, &ModifyActorValue_HookBase);
        _ModifyActorValuePeak = peakVtbl.write_vfunc(modifyActorValueIndex, &ModifyActorValue_HookPeak);
        _ModifyActorValueDual = dualVtbl.write_vfunc(modifyActorValueIndex, &ModifyActorValue_HookDual);

        logger::info("AVManager: ValueModifierEffect::ModifyActorValue hooks installed");
    }

    void InstallHitShaderHook() {
        REL::Relocation<std::uintptr_t> vtbl{RE::ActiveEffectReferenceEffectController::VTABLE[0]};

        _GetHitEffectShader = vtbl.write_vfunc(0x0D, &GetHitEffectShader_Hook);

        logger::info("AVManager: GetHitEffectShader hook installed");
    }

}

void AVManager::Install() {
    static bool installed = false;

    if (installed) {
        return;
    }

    installed = true;

    InstallModActorValueHook();
    InstallHitShaderHook();
    InstallEffectContextHooks();

    logger::info("AV Manager installed");
}

void AVManager::DamageActorValue(RE::Actor* target, RE::ActorValue av, float delta, RE::Actor* source) {
    if (!target || av == RE::ActorValue::kNone || delta == 0.0f) {
        return;
    }

    if (!modActorValueHookInstalled) {
        if (auto* avOwner = target->AsActorValueOwner()) {
            avOwner->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, av, delta);
        }

        return;
    }

    logger::debug("DamageActorValue: target={:08X} av={} delta={:.2f} source={:08X}", target->GetFormID(),
                  static_cast<int>(av), delta, source ? source->GetFormID() : 0);

    ScriptScope scope;

    ModActorValue_Hook(static_cast<RE::Character*>(target), RE::ACTOR_VALUE_MODIFIER::kDamage, av, delta,
                       static_cast<RE::Character*>(source));
}

void AVManager::RegisterBlockedDamageListener(BlockedDamageListener listener) {
    blockedDamageListeners.push_back(std::move(listener));
}