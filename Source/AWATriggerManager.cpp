#include "AWATriggerManager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAAVManager.h"
#include "AWAAbilityManager.h"
#include "AWAAlchemyManager.h"
#include "AWACombatManager.h"
#include "AWAConditionsManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWADialogueManager.h"
#include "AWAExpressionUtils.h"
#include "AWAFormUtils.h"
#include "AWAImmunityManager.h"
#include "AWAMagicManager.h"
#include "AWANIFManager.h"
#include "AWANotificationManager.h"
#include "AWAObjectManager.h"
#include "AWASchedulerManager.h"
#include "AWASensesManager.h"
#include "AWASerializationUtils.h"
#include "AWASkillManager.h"
#include "AWASpellUtils.h"
#include "AWAValueManager.h"
#include "RE/M/MagicSystem.h"
#include "RE/P/PlayerCharacter.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    //
    // Resolved (pointer-based) version of TriggerActorConditions --
    // filled in once at InstallTriggers() time from the EditorID
    // strings in the .ini.
    //
    //
    // One element of a Has*= "A,B"/"A+B" group -- either a plain form
    // (Keyword/Race/Magic Effect, depending on which field) or a
    // "Global:Name==Value"/"Global:Name!=Value" comparison, freely
    // mixed with plain EditorIDs in the same list/group (ex:
    // "MyKeyword,Global:MyFlag==1" means "has MyKeyword OR MyFlag==1").
    // Bare "Global:Name" (no "==`/"!=") defaults to checking ==1, the
    // same "truthy" convention Papyrus globals normally use.
    //
    //
    // Which kind of form a ResolvedConditionTerm checks -- meaningless
    // when term.global is set (Global comparisons don't have a kind).
    //
    enum class ConditionTermKind {
        Keyword,
        Race,
        MagicEffect,
        MagicEffectKeyword,
        Armor,
        Mesh,
        Perk,
        BodyArmor,
        State,
        AWAValue,
        Actor
    };

    //
    // BodyArmor:Light/Heavy/Clothing/None -- the kind of armor worn in the
    // body slot (32), the same thing Papyrus' GetEquippedArmorInSlot(32)
    // .GetWeightClass() reads. None = nothing worn there.
    //
    enum class BodyArmorClass { None, Light, Heavy, Clothing };

    //
    // State:Staggered/KnockedDown/GettingUp/Ragdolled -- what the actor's body
    // is doing right now, read straight from the engine (ActorState):
    //   Staggered   Actor::IsStaggering() (a stagger reaction is playing)
    //   KnockedDown any knock state other than normal (being knocked down, on
    //               the ground, or getting up) or in ragdoll
    //   GettingUp   only the get-up part of a knockdown
    //   Ragdolled   in ragdoll physics right now
    //   Sneaking    Actor::IsSneaking() (the actor is in sneak mode)
    //
    enum class ActorStateKind {
        Staggered,
        KnockedDown,
        GettingUp,
        Ragdolled,
        Sneaking,
        Killmove,
        PowerAttacking,
        Combat,
        WeaponDrawn
    };

    struct ResolvedConditionTerm {
        ConditionTermKind kind = ConditionTermKind::Keyword;
        RE::TESForm* form = nullptr;

        // BodyArmor only (no form behind it).
        BodyArmorClass bodyArmor = BodyArmorClass::None;

        // State only (no form behind it).
        ActorStateKind actorState = ActorStateKind::Staggered;

        // Mesh only: normalized path (lowercase, '\\', no "meshes\\" prefix; '*' is a wildcard)
        std::string mesh;

        // AWAValue only ("Value:Name(Threshold)", ex: Value:Adrenaline(80%)): no form behind it. True when the
        // actor's Value is >= the threshold (Value >= threshold), so under HasNotForm= it reads "is BELOW".
        ValueCondition valueCondition;

        RE::TESGlobal* global = nullptr;
        float compareValue = 1.0f;
        bool notEqual = false;
    };

    struct ResolvedActorConditions {
        //
        // HasForm= -- each term is Keyword:X/Race:X/MagicEffect:X/
        // Global:X, freely mixed within and across "A,B"/"A+B" groups
        // (see TermMatches for how each kind is actually checked).
        //
        std::vector<std::vector<ResolvedConditionTerm>> formGroups;

        bool hasMinLevel = false;

        //
        // A NumericValue now (literal or Global:Name) -- re-read live
        // on every MatchesConditions() check, same as counter/chance.
        //
        NumericValue minLevel;

        //
        // HasNotForm= -- inverted: the actor must NOT satisfy the expression (AND groups ORed together, same syntax
        // as formGroups). A flat "A,B" list is groups of one, so it still means "has none of them".
        //
        std::vector<std::vector<ResolvedConditionTerm>> notFormGroups;

        //
        // HasAWASkillLevel=/HasVanillaValue= -- neither needs a resolution
        // step (both are looked up by name at runtime -- SkillManager::
        // GetLevel() or GetActorValue() via ActorValueList), so these are
        // direct copies of the config-layer lists. (AWA Values are the
        // "Value:" term of the HasForm=/HasNotForm= groups above.)
        //
        std::vector<std::vector<ValueCondition>> skillLevelConditions;
        std::vector<std::vector<ValueCondition>> vanillaValueConditions;

        bool shouldBeBlocking = false;
        bool shouldNotBeBlocking = false;
    };

    //
    // Resolved version of TriggerEventFilter -- each name inside the
    // optional "(...)" list is classified at resolve time into one of
    // three buckets, and OR'd together across all three at match time:
    // - forms: specific-form match (ex: IronSword, FlamesSpell) --
    //   the original behavior, matched by exact FormID.
    // - keywords: matches any concrete form that carries this Keyword
    //   (weapons via BGSKeywordForm, spells via any of their effects'
    //   keywords -- see FormHasKeyword).
    // - magicEffects: only meaningful for SpellCastSelf/SpellCastNotSelf
    //   -- matches any spell that has this Magic Effect among its
    //   effects (see SpellHasMagicEffect).
    // All three empty -> no filter, matches any form of that TriggerType.
    //
    struct ResolvedTriggerEventFilter {
        TriggerType type;
        std::vector<RE::TESForm*> forms;
        std::vector<RE::BGSKeyword*> keywords;
        std::vector<RE::FormID> dialogueIDs;  // DialogueStart/DialogueEnd: INFO, topic or quest (full runtime FormID)
        std::vector<RE::EffectSetting*> magicEffects;

        // AfterTrigger only: the names of the Triggers this one follows.
        std::vector<std::string> triggerNames;
    };

    //
    // A resolved (ready-to-execute) Function: entry -- see
    // FunctionCallRef for the raw, unparsed form this comes from.
    // Each 'kind' owns its own argument interpretation, resolved once
    // here (Global lookups, Expression::Compile) and re-evaluated live
    // on every ExecuteFunctionCall() call, same "resolve once, re-read
    // live" pattern as NumericValue elsewhere in this codebase.
    //
    struct ResolvedFunctionCall {
        enum class Kind {
            UpdateGlobal,
            UpdateDescription,
            ApplyCondition,
            RemoveCondition,
            ApplyNif,
            ModActorValue,
            ModActorValueOverTime,
            TransferActorValue,
            ApplyImmunity,
            RemoveImmunity,
            Notify,
            ScaleDuration,
            SwapDescription,
            SetCounterLimit,
            PlayShader,
            ClearArrows,
            ApplyEssential,
            RemoveEssential,
            ApplyEffect,
            RemoveEffect,
            StartSenses,
            StopSenses,
            ToggleSenses,
            StartQuest,
            StopQuest,
            SetQuestStage
        };

        Kind kind = Kind::UpdateGlobal;

        // UpdateGlobal only -- the write-target (first argument) and
        // the compiled value expression (second argument).
        RE::TESGlobal* targetGlobal = nullptr;

        //
        // Held via shared_ptr (not by value) -- Expression::
        // CompiledExpression has no copy constructor (it owns a Node
        // tree by unique pointer), and ResolvedTrigger/resolvedTriggers
        // need to stay an ordinary copyable std::vector<ResolvedTrigger>
        // like every other Manager's resolved-config vector in this
        // codebase, not a move-only one. A shared_ptr copy is just a
        // refcount bump either way, so this costs nothing in practice.
        //
        std::shared_ptr<Expression::CompiledExpression> valueExpr;

        // UpdateDescription only -- always explicit (a
        // "MagicEffect:Name" argument), never implicitly "whatever
        // triggered this" -- see the comment on ResolveFunctionCall's
        // UpdateDescription branch for why.
        RE::EffectSetting* targetEffect = nullptr;

        // ApplyCondition/RemoveCondition only -- which [Condition:] to
        // act on, and how many stacks (a NumericValue, so Global:X works
        // and is read live on every call). conditionAllStacks is
        // RemoveCondition's 'All': drop every remaining stack instead of
        // a fixed number. The actor affected is the Trigger's ApplyOn=
        // actor, passed into ExecuteFunctionCall.
        std::string conditionName;
        NumericValue conditionStacks;
        bool conditionAllStacks = false;

        // ApplyNif only -- which [Nif:] rule to apply on the Trigger's ApplyOn= actor
        std::string nifName;

        // ApplyImmunity/RemoveImmunity only: the [Immunity:] name
        std::string immunityName;

        // Notify only: the [Notifications] entry to show (NotificationManager::ShowCustom)
        std::string notificationName;

        // ScaleDuration only: the multiplier (a NumericValue, Global:X read live on every call)
        NumericValue durationMultiplier;

        // ScaleDuration(Resistance) only: the multiplier is the target's resistance to the effect instead.
        bool durationByResistance = false;

        // SwapDescription only: the effect whose text shows instead of targetEffect's while the Trigger's Source
        // conditions hold on the player (see MagicManager::RegisterDescriptionVariant).
        RE::EffectSetting* alternateEffect = nullptr;

        // SetCounterLimit only: the Trigger (by name) whose Counter= this overrides for the ApplyOn= actor; the limit
        // itself is the compiled valueExpr.
        std::string counterLimitTrigger;

        // PlayShader: what to play and for how long (effectSeconds: a number or Global:Name).
        RE::TESEffectShader* shader = nullptr;
        NumericValue effectSeconds;

        // ModActorValue only: valueExpr gives the delta (positive restores, negative damages). When hasFallback,
        // the PoisonDamage variable is floored at fallback (literal or Global, read live).
        RE::ActorValue actorValue = RE::ActorValue::kNone;
        bool hasFallback = false;
        NumericValue fallback;

        // ApplyEffect/RemoveEffect only: the Ability:/Spell:/Perk:/Keyword: to add to / take off the ApplyOn= actor
        SpellUtils::ResolvedEffect effect;

        std::string sensesName;

        // StartQuest/StopQuest/SetQuestStage only
        RE::TESQuest* quest = nullptr;
        NumericValue questStage;
    };

    //
    // Expression::Evaluate needs an IVariableContext, but every
    // Function: argument expression only ever references Global:
    // (resolved internally by the expression compiler itself, per
    // AWAExpressionUtils.h) -- there's no named-variable vocabulary
    // for Function: calls today, so this always reports "unknown".
    //
    struct EmptyVariableContext : Expression::IVariableContext {
        bool GetVariable(const std::string&, float&) const override { return false; }
    };

    // Per-event values for Function: expressions. Set by the event handler for the duration of
    // ProcessTriggersForEvent (functions run synchronously inside it, on the same thread).
    struct EventPayload {
        bool hasPoisonDamage = false;
        float poisonDamage = 0.0f;

        // DamageBlocked* events: the Health the immunity took off (variable BlockedDamage).
        bool hasBlockedDamage = false;
        float blockedDamage = 0.0f;

        // MagnitudeEffect= of the trigger being run (variable EffectMagnitude).
        bool hasEffectMagnitude = false;
        float effectMagnitude = 0.0f;

        // ScaleEffectMagnitude=/ScaleEffectDuration=: the effect's own duration at application (variable
        // EffectDuration).
        bool hasEffectDuration = false;
        float effectDuration = 0.0f;

        // Weapon hits: the weapon's base damage, or the attacker's UnarmedDamage when that is 0 (variable
        // HitWeaponDamage).
        bool hasHitWeaponDamage = false;
        float hitWeaponDamage = 0.0f;

        std::vector<AlchemyManager::PoisonEffectInfo> poisonEffects;

        // DrinkPotion/DrinkPotionEarly: the potion's values (variables PotionMagnitude, PotionDuration, PotionValue,
        // PotionMagnitude<N>, PotionDuration<N>).
        bool hasPotion = false;
        float potionMagnitude = 0.0f;
        float potionDuration = 0.0f;
        float potionValue = 0.0f;
        const RE::AlchemyItem* potion = nullptr;
    };

    thread_local EventPayload currentPayload;

    // The ActiveEffect that just started, set only while MagicEffectStart triggers run (Function:ScaleDuration
    // acts on it). Null the rest of the time.
    thread_local RE::ActiveEffect* currentActiveEffect = nullptr;

    struct ScopedActiveEffect {
        explicit ScopedActiveEffect(RE::ActiveEffect* effect) { currentActiveEffect = effect; }
        ~ScopedActiveEffect() { currentActiveEffect = nullptr; }
    };

    // True only while a hit by a NON-hostile spell (a heal, a buff) is being dispatched to triggers: the ones with
    // HostileHitsOnly= skip it.
    thread_local bool currentHitNonHostileSpell = false;

    thread_local bool currentHitBlocked = false;
    thread_local bool currentHitTouchSpell = false;

    // The last physical weapon hit seen by OnCombatHitForTriggers (its event comes right BEFORE the damage reaches
    // AVManager). The DamageBlockedMelee/Ranged events use it to tell what kind of attack a blocked physical delta
    // belongs to. Game thread only.
    struct LastPhysicalHit {
        RE::FormID attacker = 0;
        RE::FormID victim = 0;
        bool melee = false;
        std::chrono::steady_clock::time_point at{};
    };

    LastPhysicalHit lastPhysicalHit;

    // Delay=: while a deferred trigger is replayed, the name of the ONE trigger the dispatch may run (null otherwise).
    thread_local const std::string* replayTriggerName = nullptr;

    // AfterTrigger: the name of the Trigger whose followers are being dispatched right now (null otherwise), and how
    // deep that nesting is (a Trigger that follows itself, directly or not, must not run forever).
    thread_local const std::string* currentAfterTrigger = nullptr;
    thread_local TriggerType currentAfterEventType = TriggerType::None;  // the event the followed Trigger ran for
    thread_local int afterTriggerDepth = 0;

    // Bumped on serialization Revert/Load: deferred triggers queued before it are dropped.
    std::atomic<std::uint32_t> deferredGeneration{0};

    struct ScopedPayload {
        explicit ScopedPayload(const AlchemyManager::PoisonDamageEvent& event) {
            currentPayload.hasPoisonDamage = true;
            currentPayload.poisonDamage = event.healthDamage;
            currentPayload.poisonEffects = event.effects;
        }

        explicit ScopedPayload(float blockedDamage) {
            currentPayload.hasBlockedDamage = true;
            currentPayload.blockedDamage = blockedDamage;
        }

        explicit ScopedPayload(const CombatManager::CombatHitEvent& event) {
            if (!event.weaponHit) {
                return;
            }

            float damage = event.weapon ? static_cast<float>(event.weapon->GetAttackDamage()) : 0.0f;

            if (damage <= 0.0f && event.attacker) {
                if (auto* avOwner = event.attacker->AsActorValueOwner()) {
                    damage = avOwner->GetActorValue(RE::ActorValue::kUnarmedDamage);
                }
            }

            currentPayload.hasHitWeaponDamage = true;
            currentPayload.hitWeaponDamage = damage;
        }

        explicit ScopedPayload(const AlchemyManager::DrinkPotionEvent& event) {
            currentPayload.hasPotion = true;
            currentPayload.potionMagnitude = event.magnitude;
            currentPayload.potionDuration = event.duration;
            currentPayload.potionValue = static_cast<float>(event.goldValue);
            currentPayload.potion = event.potion;
        }

        ~ScopedPayload() { currentPayload = {}; }
    };

    static bool GetPotionVariable(const std::string& name, float& outValue) {
        if (name == "PotionMagnitude") {
            outValue = currentPayload.potionMagnitude;
            return true;
        }

        if (name == "PotionDuration") {
            outValue = currentPayload.potionDuration;
            return true;
        }

        if (name == "PotionValue") {
            outValue = currentPayload.potionValue;
            return true;
        }

        constexpr std::string_view magnitudePrefix = "PotionMagnitude";
        constexpr std::string_view durationPrefix = "PotionDuration";

        const bool isMagnitude = name.rfind(magnitudePrefix, 0) == 0;
        const bool isDuration = !isMagnitude && name.rfind(durationPrefix, 0) == 0;

        if (!isMagnitude && !isDuration) {
            return false;
        }

        const std::string digits = name.substr(isMagnitude ? magnitudePrefix.size() : durationPrefix.size());

        if (digits.empty() ||
            !std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return std::isdigit(c); })) {
            return false;
        }

        const std::size_t index = std::stoul(digits);

        outValue = 0.0f;

        const auto* potion = currentPayload.potion;

        if (potion && index < potion->effects.size()) {
            if (const auto* effect = potion->effects[static_cast<std::uint32_t>(index)]) {
                outValue = isMagnitude ? effect->effectItem.magnitude : static_cast<float>(effect->effectItem.duration);
            }
        }

        return true;
    }

    struct PayloadVariableContext : Expression::IVariableContext {
        PayloadVariableContext(const float* poisonDamageFloor, const float* maxValue = nullptr,
                               RE::Actor* valueOwner = nullptr)
            : floor_(poisonDamageFloor), maxValue_(maxValue), valueOwner_(valueOwner) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "PoisonDamage" && currentPayload.hasPoisonDamage) {
                outValue = currentPayload.poisonDamage;

                if (floor_ && outValue < *floor_) {
                    outValue = *floor_;
                }

                return true;
            }

            // DamageBlocked* triggers only: the Health points the immunity (ex: the Quen shield) took off the hit.
            if (name == "BlockedDamage" && currentPayload.hasBlockedDamage) {
                outValue = currentPayload.blockedDamage;
                return true;
            }

            if (name == "HitWeaponDamage" && currentPayload.hasHitWeaponDamage) {
                outValue = currentPayload.hitWeaponDamage;
                return true;
            }

            if (name == "EffectMagnitude" && currentPayload.hasEffectMagnitude) {
                outValue = currentPayload.effectMagnitude;
                return true;
            }

            if (name == "EffectDuration" && currentPayload.hasEffectDuration) {
                outValue = currentPayload.effectDuration;
                return true;
            }

            // Function:ModActorValue only: the ApplyOn= actor's maximum of the call's own ActorValue.
            if (name == "MaxValue" && maxValue_) {
                outValue = *maxValue_;
                return true;
            }

            // DrinkPotion/DrinkPotionEarly triggers: the potion that was drunk. PotionMagnitude/PotionDuration are the
            // AVERAGE over its effects that have a value; PotionMagnitude<N>/PotionDuration<N> are the N-th effect
            // (0-based, in the potion's own order, 0 if there is none).
            if (currentPayload.hasPotion && GetPotionVariable(name, outValue)) {
                return true;
            }

            // Value<Name> (ex: ValueToxicity): the current effective amount of that [Value:Name] on the actor the
            // function acts on (ApplyOn=), or on the inflictor for ScaleEffect*=. Works for NPCs too.
            constexpr std::string_view valuePrefix = "Value";

            if (valueOwner_ && name.size() > valuePrefix.size() && name.rfind(valuePrefix, 0) == 0) {
                const std::string valueName = name.substr(valuePrefix.size());

                if (ValueManager::Exists(valueName)) {
                    outValue = ValueManager::GetValue(valueOwner_, valueName);
                    return true;
                }
            }

            return false;
        }

    private:
        const float* floor_;
        const float* maxValue_;
        RE::Actor* valueOwner_;
    };



    //
    // Interprets one FunctionCallRef according to its own name --
    // Function: is NOT a generic call-anything mechanism; each known
    // function name has its own fixed argument shape, checked here.
    // Returns false (and logs exactly why) for an unknown function
    // name or a malformed argument list -- callers should drop that
    // Function: entry entirely, same as any other unresolvable Trigger
    // entry.
    //
    bool ResolveFunctionCall(const FunctionCallRef& raw, const std::string& triggerName, ResolvedFunctionCall& out) {
        if (raw.name == "UpdateGlobal") {
            if (raw.rawArgs.size() != 2) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateGlobal expects exactly 2 arguments (a 'Global:Name' write-target "
                    "and a value expression), got {}, ignoring it",
                    triggerName, raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "Global") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateGlobal's first argument must be a 'Global:Name' write-target, "
                    "ignoring it",
                    triggerName);
                return false;
            }

            out.targetGlobal = FormUtils::LookupRef<RE::TESGlobal>(name);

            if (!out.targetGlobal) {
                ConfigLog::Get()->warn("Trigger '{}': Function:UpdateGlobal could not resolve Global '{}', ignoring it",
                                       triggerName, name);
                return false;
            }

            out.valueExpr = std::make_shared<Expression::CompiledExpression>();

            if (!Expression::Compile(raw.rawArgs[1], *out.valueExpr)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateGlobal's value expression '{}' failed to compile, ignoring it",
                    triggerName, raw.rawArgs[1]);
                return false;
            }

            out.kind = ResolvedFunctionCall::Kind::UpdateGlobal;
            return true;
        }

        if (raw.name == "UpdateDescription") {
            //
            // Always an explicit MagicEffect: target -- NEVER "whatever
            // effect happened to trigger this", even though that's
            // available (eventForm, when TriggerEvent=MagicEffectApply)
            // and would work for the common case. Two things make the
            // implicit form actively wrong: (1) the effect that fires
            // this Trigger isn't necessarily the same one whose
            // description has the <Global=...> tag (ex: a cooldown-
            // marker effect triggering an update to a different,
            // "real" damage effect's description), and (2) it can't
            // work at all outside a MagicEffectApply Trigger -- ex: a
            // Settings-Menu Mechanic=UpdateDescription(...), or the
            // kDataLoaded/on-load refresh pass (see MagicManager::
            // RefreshAllRegisteredDescriptions) -- neither has any
            // "event" to take an effect from.
            //
            if (raw.rawArgs.size() != 1 && raw.rawArgs.size() != 3) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateDescription expects 1 argument ('MagicEffect:Name') or 3 "
                    "('MagicEffect:Name, MagicEffect:ValueEffect, Spell:ValueSpell'), got {}, ignoring it",
                    triggerName, raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "MagicEffect") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateDescription's argument must be a 'MagicEffect:Name' target, "
                    "ignoring it",
                    triggerName);
                return false;
            }

            out.targetEffect = FormUtils::LookupRef<RE::EffectSetting>(name);

            if (!out.targetEffect) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:UpdateDescription could not resolve MagicEffect '{}', ignoring it",
                    triggerName, name);
                return false;
            }

            //
            // So a startup/on-load refresh pass (MagicManager::
            // RefreshAllRegisteredDescriptions) can cover this effect
            // too, without needing this Trigger to have fired even
            // once yet.
            //
            RE::EffectSetting* valueEffect = nullptr;
            RE::SpellItem* valueSpell = nullptr;

            if (raw.rawArgs.size() == 3) {
                std::string valueType, valueName, spellType, spellName;

                if (!ConfigUtils::SplitTypedReference(raw.rawArgs[1], valueType, valueName) ||
                    valueType != "MagicEffect" ||
                    !ConfigUtils::SplitTypedReference(raw.rawArgs[2], spellType, spellName) || spellType != "Spell") {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': Function:UpdateDescription's 2nd and 3rd arguments must be 'MagicEffect:Name' "
                        "and 'Spell:Name', ignoring it",
                        triggerName);
                    return false;
                }

                valueEffect = FormUtils::LookupRef<RE::EffectSetting>(valueName);
                valueSpell = FormUtils::LookupRef<RE::SpellItem>(spellName);

                const bool spellHasEffect =
                    valueSpell &&
                    std::any_of(valueSpell->effects.begin(), valueSpell->effects.end(),
                                [valueEffect](const RE::Effect* e) { return e && e->baseEffect == valueEffect; });

                if (!valueEffect || !valueSpell || !spellHasEffect) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': Function:UpdateDescription could not resolve MagicEffect '{}' as an effect of "
                        "Spell '{}', ignoring it",
                        triggerName, valueName, spellName);
                    return false;
                }
            }

            MagicManager::RegisterDescriptionTarget(out.targetEffect, valueEffect, valueSpell);

            out.kind = ResolvedFunctionCall::Kind::UpdateDescription;
            return true;
        }

        if (raw.name == "ApplyCondition" || raw.name == "RemoveCondition") {
            //
            // Function:ApplyCondition(Condition:Name[, Stacks]) adds
            // Stacks (default 1) stack(s) of that Condition to the
            // Trigger's ApplyOn= actor; Function:RemoveCondition(
            // Condition:Name[, Stacks|All]) takes them away (default 1;
            // All drops every remaining stack). Stacks accepts a number
            // or a Global:Name, same as everywhere else. ApplyFrom=
            // plays no part: a Condition has no "caster", only a
            // receiver.
            //
            const bool isRemove = raw.name == "RemoveCondition";

            if (raw.rawArgs.empty() || raw.rawArgs.size() > 2) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:{} expects 1 or 2 arguments (a 'Condition:Name' and, optionally, "
                    "the number of stacks{}), got {}, ignoring it",
                    triggerName, raw.name, isRemove ? " or 'All'" : "", raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "Condition") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:{}'s first argument must be a 'Condition:Name', ignoring it", triggerName,
                    raw.name);
                return false;
            }

            bool conditionExists = false;

            for (const auto& condition : ConfigManager::GetConditions()) {
                if (condition.name == name) {
                    conditionExists = true;
                    break;
                }
            }

            if (!conditionExists) {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} could not find a [Condition:{}] section, ignoring it",
                                       triggerName, raw.name, name);
                return false;
            }

            out.conditionName = name;
            out.conditionStacks.literal = 1.0f;
            out.conditionAllStacks = false;

            if (raw.rawArgs.size() == 2) {
                std::string stacksArg = raw.rawArgs[1];
                ConfigUtils::Trim(stacksArg);

                if (isRemove && ConfigUtils::KeyEquals(stacksArg, "All")) {
                    out.conditionAllStacks = true;
                } else if (ConfigUtils::ParseNumericValue(stacksArg, out.conditionStacks)) {
                    ConfigUtils::ResolveNumericValue(out.conditionStacks);
                } else {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': Function:{}'s stacks argument '{}' is not a number{} or Global:Name, "
                        "ignoring it",
                        triggerName, raw.name, stacksArg, isRemove ? ", 'All'," : "");
                    return false;
                }
            }

            out.kind =
                isRemove ? ResolvedFunctionCall::Kind::RemoveCondition : ResolvedFunctionCall::Kind::ApplyCondition;
            return true;
        }

        if (raw.name == "ApplyNif") {
            //
            // Function:ApplyNif(Nif:Name) -- applies that [Nif:] rule (Shape=,
            // Texture=, Alpha=, EmissiveColor=, EmissiveMultiple=...) to the 3D of
            // the Trigger's ApplyOn= actor. The rule's own Base=/Keyword= are ignored
            // here (they only drive the automatic apply when a 3D loads).
            //
            if (raw.rawArgs.size() != 1) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ApplyNif expects exactly 1 argument (a 'Nif:Name'), got {}, ignoring it",
                    triggerName, raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "Nif") {
                ConfigLog::Get()->warn("Trigger '{}': Function:ApplyNif's argument must be a 'Nif:Name', ignoring it",
                                       triggerName);
                return false;
            }

            const auto& nifs = ConfigManager::GetNifs();

            const bool exists =
                std::any_of(nifs.begin(), nifs.end(), [&](const NifConfig& nif) { return nif.name == name; });

            if (!exists) {
                ConfigLog::Get()->warn("Trigger '{}': Function:ApplyNif could not find a [Nif:{}] section, ignoring it",
                                       triggerName, name);
                return false;
            }

            out.nifName = name;
            out.kind = ResolvedFunctionCall::Kind::ApplyNif;
            return true;
        }

        if (raw.name == "PlayShader") {
            // Function:PlayShader(EffectShader:Name, Seconds)
            std::string type, name;

            if (raw.rawArgs.size() != 2 || !ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) ||
                type != "EffectShader" || !ConfigUtils::ParseNumericValue(raw.rawArgs[1], out.effectSeconds)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:PlayShader expects 'EffectShader:Name' and a duration in seconds (a "
                    "number or Global:Name), ignoring it",
                    triggerName);
                return false;
            }

            ConfigUtils::ResolveNumericValue(out.effectSeconds);

            out.shader = FormUtils::LookupRef<RE::TESEffectShader>(name);

            if (!out.shader) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:PlayShader could not resolve EffectShader '{}', ignoring it", triggerName,
                    name);
                return false;
            }

            out.kind = ResolvedFunctionCall::Kind::PlayShader;
            return true;
        }

        if (raw.name == "ClearArrows" || raw.name == "ApplyEssential" || raw.name == "RemoveEssential") {
            if (!raw.rawArgs.empty()) {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} takes no arguments, ignoring them", triggerName,
                                       raw.name);
            }

            out.kind = raw.name == "ClearArrows"      ? ResolvedFunctionCall::Kind::ClearArrows
                       : raw.name == "ApplyEssential" ? ResolvedFunctionCall::Kind::ApplyEssential
                                                      : ResolvedFunctionCall::Kind::RemoveEssential;
            return true;
        }

        if (raw.name == "SetCounterLimit") {
            // Function:SetCounterLimit(Trigger:Name, Expression): sets, for the ApplyOn= actor only, how many matching
            // activations the Counter= of the Trigger 'Name' needs (it replaces that Trigger's Counter= for that actor
            // until the effect named by its CounterResetOnEffect= ends). Expression is the same as UpdateGlobal's.
            std::string type, name;

            if (raw.rawArgs.size() != 2 || !ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) ||
                type != "Trigger") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:SetCounterLimit expects 'Trigger:Name' and a value expression, ignoring it",
                    triggerName);
                return false;
            }

            out.counterLimitTrigger = name;
            out.valueExpr = std::make_shared<Expression::CompiledExpression>();

            if (!Expression::Compile(raw.rawArgs[1], *out.valueExpr)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:SetCounterLimit's expression '{}' failed to compile, ignoring it",
                    triggerName, raw.rawArgs[1]);
                return false;
            }

            out.kind = ResolvedFunctionCall::Kind::SetCounterLimit;
            return true;
        }

        if (raw.name == "SwapDescription") {
            // Function:SwapDescription(MagicEffect:Regular, MagicEffect:Alternate): while the Trigger's Source*
            // conditions hold on the PLAYER (ex: SourceHasForm=Value:Adrenaline(80%)), Regular's description
            // shows Alternate's text. Meant for a TriggerEvent=None trigger: nothing needs to fire, the swap is
            // evaluated each time descriptions refresh (load, Magic menu open, UpdateDescription...).
            std::string typeA, nameA, typeB, nameB;

            if (raw.rawArgs.size() != 2 || !ConfigUtils::SplitTypedReference(raw.rawArgs[0], typeA, nameA) ||
                !ConfigUtils::SplitTypedReference(raw.rawArgs[1], typeB, nameB) || typeA != "MagicEffect" ||
                typeB != "MagicEffect") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:SwapDescription expects 2 arguments, 'MagicEffect:Regular, "
                    "MagicEffect:Alternate', ignoring it",
                    triggerName);
                return false;
            }

            out.targetEffect = FormUtils::LookupRef<RE::EffectSetting>(nameA);
            out.alternateEffect = FormUtils::LookupRef<RE::EffectSetting>(nameB);

            if (!out.targetEffect || !out.alternateEffect) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:SwapDescription could not resolve MagicEffect '{}' and/or '{}', "
                    "ignoring it",
                    triggerName, nameA, nameB);
                return false;
            }

            MagicManager::RegisterDescriptionTarget(out.targetEffect);

            out.kind = ResolvedFunctionCall::Kind::SwapDescription;
            return true;
        }

        if (raw.name == "ScaleDuration") {
            // Function:ScaleDuration(Global:Mult): multiplies the remaining AND total length of the effect that just
            // started. Only meaningful in a TriggerEvent=MagicEffectStart(...) trigger (it acts on that effect).
            // Function:ScaleDuration(Resistance): the multiplier is 1 - resist/100, the target's current value of the
            // effect's own Resist Value (ex: ResistFrost on a freeze): a vanilla resistance only reduces magnitude, so
            // this is what makes it shorten effects that have none. 100 resistance dispels the effect; skipped when
            // IgnoreResistance= lifts it for the caster.
            if (raw.rawArgs.size() == 1 && ConfigUtils::KeyEquals(raw.rawArgs[0], "Resistance")) {
                out.durationByResistance = true;
                out.kind = ResolvedFunctionCall::Kind::ScaleDuration;
                return true;
            }

            if (raw.rawArgs.size() != 1 || !ConfigUtils::ParseNumericValue(raw.rawArgs[0], out.durationMultiplier)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ScaleDuration expects 1 argument (a number or Global:Name), ignoring it",
                    triggerName);
                return false;
            }

            ConfigUtils::ResolveNumericValue(out.durationMultiplier);
            out.kind = ResolvedFunctionCall::Kind::ScaleDuration;
            return true;
        }

        if (raw.name == "Notify") {
            // Function:Notify(Name): shows the [Notifications] entry 'Name=...' as a HUD message. "{target}" in the
            // text is the ApplyOn= actor's name, "{source}" the ApplyFrom= actor's. The entry is looked up when the
            // function runs (the .ini is read after triggers resolve on some paths), a missing one is logged then.
            if (raw.rawArgs.size() != 1 || raw.rawArgs[0].empty()) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:Notify expects 1 argument (a [Notifications] entry name), got {}, "
                    "ignoring it",
                    triggerName, raw.rawArgs.size());
                return false;
            }

            out.notificationName = raw.rawArgs[0];
            out.kind = ResolvedFunctionCall::Kind::Notify;
            return true;
        }

        if (raw.name == "ApplyImmunity" || raw.name == "RemoveImmunity") {
            // Function:ApplyImmunity(Immunity:Name) / Function:RemoveImmunity(Immunity:Name), on the ApplyOn= actor.
            if (raw.rawArgs.size() != 1) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:{} expects 1 argument ('Immunity:Name'), got {}, ignoring it", triggerName,
                    raw.name, raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "Immunity") {
                ConfigLog::Get()->warn("Trigger '{}': Function:{}'s argument must be 'Immunity:Name', ignoring it",
                                       triggerName, raw.name);
                return false;
            }

            const ImmunityConfig* found = nullptr;

            for (const auto& immunity : ConfigManager::GetImmunities()) {
                if (immunity.name == name) {
                    found = &immunity;
                    break;
                }
            }

            if (!found) {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} references unknown [Immunity:{}], ignoring it",
                                       triggerName, raw.name, name);
                return false;
            }

            out.immunityName = found->name;
            out.kind = raw.name == "ApplyImmunity" ? ResolvedFunctionCall::Kind::ApplyImmunity
                                                   : ResolvedFunctionCall::Kind::RemoveImmunity;
            return true;
        }

        if (raw.name == "ModActorValue" || raw.name == "ModActorValueOverTime" || raw.name == "TransferActorValue") {
            // Function:ModActorValue(ActorValue:Name, Expression[, Fallback])
            if (raw.rawArgs.size() < 2 || raw.rawArgs.size() > 3) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ModActorValue expects 2 or 3 arguments (ActorValue:Name, expression, "
                    "optional fallback), got {}, ignoring it",
                    triggerName, raw.rawArgs.size());
                return false;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "ActorValue") {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ModActorValue's first argument must be 'ActorValue:Name', ignoring it",
                    triggerName);
                return false;
            }

            auto* avList = RE::ActorValueList::GetSingleton();
            out.actorValue = avList ? avList->LookupActorValueByName(name.c_str()) : RE::ActorValue::kNone;

            if (out.actorValue == RE::ActorValue::kNone) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ModActorValue could not find ActorValue '{}', ignoring it", triggerName,
                    name);
                return false;
            }

            out.valueExpr = std::make_shared<Expression::CompiledExpression>();

            if (!Expression::Compile(raw.rawArgs[1], *out.valueExpr)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:ModActorValue's expression '{}' failed to compile, ignoring it",
                    triggerName, raw.rawArgs[1]);
                return false;
            }

            out.hasFallback = false;

            if (raw.rawArgs.size() == 3) {
                std::string fallbackText = raw.rawArgs[2];
                ConfigUtils::Trim(fallbackText);

                if (!ConfigUtils::ParseNumericValue(fallbackText, out.fallback)) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': Function:ModActorValue's fallback '{}' is not a number or Global:Name, ignoring "
                        "it",
                        triggerName, raw.rawArgs[2]);
                    return false;
                }

                ConfigUtils::ResolveNumericValue(out.fallback);
                out.hasFallback = true;
            }

            if (raw.name == "ModActorValueOverTime") {
                out.kind = ResolvedFunctionCall::Kind::ModActorValueOverTime;
            } else if (raw.name == "TransferActorValue") {
                out.kind = ResolvedFunctionCall::Kind::TransferActorValue;
            } else {
                out.kind = ResolvedFunctionCall::Kind::ModActorValue;
            }

            return true;
        }

        if (raw.name == "ApplyEffect" || raw.name == "RemoveEffect") {
            if (raw.rawArgs.size() != 1 || !SpellUtils::ResolveEffect(raw.rawArgs[0], triggerName, out.effect)) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': Function:{} expects 1 argument (Ability:/Spell:/Perk:/Keyword:Name), ignoring it",
                    triggerName, raw.name);
                return false;
            }

            out.kind = raw.name == "ApplyEffect" ? ResolvedFunctionCall::Kind::ApplyEffect
                                                 : ResolvedFunctionCall::Kind::RemoveEffect;
            return true;
        }

        if (raw.name == "StartSenses" || raw.name == "StopSenses" || raw.name == "ToggleSenses") {
            std::string type, name;

            if (raw.rawArgs.size() != 1 || !ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) ||
                type != "Senses" || !SensesManager::Exists(name)) {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} expects 1 existing 'Senses:Name', ignoring it",
                                       triggerName, raw.name);
                return false;
            }

            out.sensesName = name;
            out.kind = raw.name == "StartSenses"  ? ResolvedFunctionCall::Kind::StartSenses
                       : raw.name == "StopSenses" ? ResolvedFunctionCall::Kind::StopSenses
                                                  : ResolvedFunctionCall::Kind::ToggleSenses;
            return true;
        }

                if (raw.name == "StartQuest" || raw.name == "StopQuest" || raw.name == "SetQuestStage") {
            const bool isStage = raw.name == "SetQuestStage";
            std::string type, name;

            if (raw.rawArgs.size() != (isStage ? 2u : 1u) ||
                !ConfigUtils::SplitTypedReference(raw.rawArgs[0], type, name) || type != "Quest") {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} expects 'Quest:Name'{}, ignoring it", triggerName,
                                       raw.name, isStage ? ", Stage" : "");
                return false;
            }

            out.quest = FormUtils::LookupRef<RE::TESQuest>(name);

            if (!out.quest) {
                ConfigLog::Get()->warn("Trigger '{}': Function:{} could not find quest '{}', ignoring it", triggerName,
                                       raw.name, name);
                return false;
            }

            if (isStage) {
                std::string stageText = raw.rawArgs[1];
                ConfigUtils::Trim(stageText);

                if (!ConfigUtils::ParseNumericValue(stageText, out.questStage)) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': Function:SetQuestStage's stage '{}' is not a number or Global:Name, ignoring it",
                        triggerName, raw.rawArgs[1]);
                    return false;
                }

                ConfigUtils::ResolveNumericValue(out.questStage);
            }

            out.kind = raw.name == "StartQuest"  ? ResolvedFunctionCall::Kind::StartQuest
                       : raw.name == "StopQuest" ? ResolvedFunctionCall::Kind::StopQuest
                                                 : ResolvedFunctionCall::Kind::SetQuestStage;
            return true;
        }

        ConfigLog::Get()->warn("Trigger '{}': unknown Function: '{}', ignoring it", triggerName, raw.name);
        return false;
    }

    //
    // Runs one resolved Function: call. applyOnActor is the firing
    // Trigger's ApplyOn= actor (already checked non-null by the caller)
    // -- only the Functions that act on an actor use it (today,
    // ApplyCondition/RemoveCondition); UpdateGlobal/UpdateDescription
    // ignore it.
    //
    // ---- Function:ModActorValueOverTime ----

    struct HealStream {
        RE::FormID victim = 0;
        RE::FormID attacker = 0;
        RE::ActorValue av = RE::ActorValue::kNone;
        std::shared_ptr<Expression::CompiledExpression> expression;

        // Base poison magnitude per second for each tick (the last one already holds the Minimum top-up).
        std::vector<float> ticks;
        std::size_t next = 0;

        SchedulerManager::TaskID taskID = 0;
    };

    struct StreamVariableContext : Expression::IVariableContext {
        explicit StreamVariableContext(float magnitude) : magnitude_(magnitude) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "PoisonMagnitude") {
                outValue = magnitude_;
                return true;
            }

            return false;
        }

    private:
        float magnitude_;
    };

    std::mutex streamMutex;
    std::unordered_set<SchedulerManager::TaskID> activeStreamTasks;

    // One tick per second. Each effect contributes its magnitude for as many ticks as it lasts (instant = 1), so the
    // heal mirrors the poison's damage second by second. If the whole sum ends below minimumTotal, the last tick tops
    // it up.
    std::vector<float> BuildTickSchedule(const std::vector<AlchemyManager::PoisonEffectInfo>& effects,
                                         float minimumTotal) {
        std::vector<int> lengths;
        int tickCount = 1;

        for (const auto& effect : effects) {
            const int length = std::max(1, static_cast<int>(std::lround(effect.duration)));
            lengths.push_back(length);
            tickCount = std::max(tickCount, length);
        }

        std::vector<float> ticks(static_cast<std::size_t>(tickCount), 0.0f);

        for (std::size_t i = 0; i < effects.size(); i++) {
            for (int t = 0; t < lengths[i]; t++) {
                ticks[static_cast<std::size_t>(t)] += effects[i].magnitude;
            }
        }

        const float total = std::accumulate(ticks.begin(), ticks.end(), 0.0f);

        if (minimumTotal > total) {
            ticks.back() += minimumTotal - total;
        }

        return ticks;
    }

    void EndHealStream(const HealStream& stream) {
        {
            std::lock_guard lock(streamMutex);
            activeStreamTasks.erase(stream.taskID);
        }

        SchedulerManager::UnregisterTask(stream.taskID);
    }

    void TickHealStream(HealStream& stream) {
        auto* victim = RE::TESForm::LookupByID<RE::Actor>(stream.victim);

        if (!victim || victim->IsDead() || stream.next >= stream.ticks.size()) {
            EndHealStream(stream);
            return;
        }

        const StreamVariableContext context(stream.ticks[stream.next]);

        const float delta = Expression::Evaluate(*stream.expression, context);

        auto* attacker = stream.attacker ? RE::TESForm::LookupByID<RE::Actor>(stream.attacker) : nullptr;

        AVManager::DamageActorValue(victim, stream.av, delta, attacker);

        if (++stream.next >= stream.ticks.size()) {
            EndHealStream(stream);
        }
    }

    void StartHealStream(RE::Actor* victim, RE::Actor* attacker, RE::ActorValue av,
                         const std::shared_ptr<Expression::CompiledExpression>& expression, std::vector<float> ticks) {
        if (!victim || !expression || ticks.empty()) {
            return;
        }

        auto stream = std::make_shared<HealStream>();

        stream->victim = victim->GetFormID();
        stream->attacker = attacker ? attacker->GetFormID() : 0;
        stream->av = av;
        stream->expression = expression;
        stream->ticks = std::move(ticks);

        std::lock_guard lock(streamMutex);

        stream->taskID = SchedulerManager::RegisterTask(
            "ModActorValueOverTime", [stream]() { TickHealStream(*stream); }, std::chrono::milliseconds(1000), true);

        activeStreamTasks.insert(stream->taskID);
    }

    // Runs 'work' on the game's main thread (next frame) with the two actors re-fetched from handles, so a Trigger
    // firing from an event thread never touches the scene graph or effects from there.
    void RunOnMainThread(RE::Actor* target, RE::Actor* other, std::function<void(RE::Actor*, RE::Actor*)> work) {
        if (!target) {
            return;
        }

        auto targetHandle = target->CreateRefHandle();
        auto otherHandle = other ? other->CreateRefHandle() : RE::ObjectRefHandle();

        SKSE::GetTaskInterface()->AddTask([targetHandle, otherHandle, work = std::move(work)]() {
            auto targetRef = targetHandle.get();
            auto* targetActor = targetRef ? targetRef->As<RE::Actor>() : nullptr;

            if (!targetActor) {
                return;
            }

            auto otherRef = otherHandle.get();

            work(targetActor, otherRef ? otherRef->As<RE::Actor>() : nullptr);
        });
    }

    // Removes the arrows stuck in the actor's body (the engine call behind Papyrus' ClearExtraArrows).
    void ClearAttachedArrows(RE::Actor* actor) {
        if (actor) {
            actor->ClearExtraArrows();
        }
    }

    // Function:ApplyEssential / RemoveEssential: marks the actor's ActorBase essential (so a kill move can't kill it)
    // and puts it back as it was. The flag lives on the BASE, shared by every actor of that base, so the state is kept
    // per base: reference counted, with the original value remembered. The change is deliberately not flagged as a
    // form change, so it never reaches the save by itself: the overrides are saved separately and re-applied on load.
    struct EssentialOverride {
        std::uint32_t count = 0;
        bool original = false;
    };

    std::mutex essentialMutex;
    std::unordered_map<RE::FormID, EssentialOverride> essentialOverrides;  // ActorBase FormID -> state

    void ApplyEssentialFlag(RE::Actor* actor) {
        auto* base = actor ? actor->GetActorBase() : nullptr;

        if (!base) {
            return;
        }

        std::lock_guard lock(essentialMutex);

        auto [it, inserted] = essentialOverrides.try_emplace(base->GetFormID());

        if (inserted) {
            it->second.original = base->IsEssential();
        }

        it->second.count++;

        base->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kEssential);
    }

    void RemoveEssentialFlag(RE::Actor* actor) {
        auto* base = actor ? actor->GetActorBase() : nullptr;

        if (!base) {
            return;
        }

        std::lock_guard lock(essentialMutex);

        auto it = essentialOverrides.find(base->GetFormID());

        if (it == essentialOverrides.end()) {
            return;
        }

        if (it->second.count > 1) {
            it->second.count--;
            return;
        }

        if (!it->second.original) {
            base->actorData.actorBaseFlags.reset(RE::ACTOR_BASE_DATA::Flag::kEssential);
        }

        essentialOverrides.erase(it);
    }

    // Puts every base back as it was (serialization Revert/Load: the in-memory flag would otherwise leak into the
    // next save).
    void RestoreAllEssential() {
        std::lock_guard lock(essentialMutex);

        for (const auto& [baseID, state] : essentialOverrides) {
            if (!state.original) {
                if (auto* base = RE::TESForm::LookupByID<RE::TESNPC>(baseID)) {
                    base->actorData.actorBaseFlags.reset(RE::ACTOR_BASE_DATA::Flag::kEssential);
                }
            }
        }

        essentialOverrides.clear();
    }

    // Function:SetCounterLimit's storage lives in resolvedTriggers, which is declared further down: defined there.
    void SetTriggerCounterLimit(const std::string& triggerName, RE::Actor* actor, std::uint32_t limit);

    // The maximum of 'av' on 'actor' as the HUD shows it (permanent value + temporary modifier, ex: a Fortify Health
    // potion), never negative. The temporary modifier lives on Actor, not on ActorValueOwner. Used as the MaxValue
    // variable of Function:ModActorValue / TransferActorValue.
    float ActorValueMax(RE::Actor* actor, RE::ActorValue av) {
        if (!actor) {
            return 0.0f;
        }

        auto* avOwner = actor->AsActorValueOwner();

        if (!avOwner) {
            return 0.0f;
        }

        const float maxValue = avOwner->GetPermanentActorValue(av) +
                               actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, av);

        return maxValue < 0.0f ? 0.0f : maxValue;
    }

    template <class... Args>
    void CallQuestMethod(RE::TESQuest* quest, const char* method, Args... args) {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;

        if (!quest || !policy) {
            return;
        }

        auto handle = policy->GetHandleForObject(quest->GetFormType(), quest);

        if (!handle) {
            return;
        }

        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> noCallback;
        vm->DispatchMethodCall(handle, "Quest", method, RE::MakeFunctionArguments(std::move(args)...), noCallback);
    }

    void ExecuteFunctionCall(const ResolvedFunctionCall& call, RE::Actor* applyOnActor, RE::Actor* applyFromActor) {
        switch (call.kind) {
            case ResolvedFunctionCall::Kind::UpdateGlobal: {
                static const EmptyVariableContext emptyContext;
                call.targetGlobal->value = Expression::Evaluate(*call.valueExpr, emptyContext);
            } break;

            case ResolvedFunctionCall::Kind::UpdateDescription:
            case ResolvedFunctionCall::Kind::SwapDescription:
                MagicManager::RefreshEffectDescription(call.targetEffect);
                break;

            case ResolvedFunctionCall::Kind::ApplyCondition: {
                const float stacks = ConfigUtils::GetNumericValue(call.conditionStacks);

                const bool applied =
                    ConditionsManager::Apply(applyOnActor, call.conditionName,
                                             stacks < 1.0f ? 1u : static_cast<std::uint32_t>(stacks), applyFromActor);

                logger::debug("Function:ApplyCondition '{}' x{} on {:08X} -> {}", call.conditionName, stacks,
                              applyOnActor ? applyOnActor->GetFormID() : 0, applied ? "applied" : "NOT applied");
            } break;

            case ResolvedFunctionCall::Kind::RemoveCondition: {
                if (call.conditionAllStacks) {
                    ConditionsManager::Remove(applyOnActor, call.conditionName);
                    break;
                }

                const float stacks = ConfigUtils::GetNumericValue(call.conditionStacks);

                ConditionsManager::RemoveStacks(applyOnActor, call.conditionName,
                                                stacks < 1.0f ? 1u : static_cast<std::uint32_t>(stacks));
            } break;

            case ResolvedFunctionCall::Kind::ApplyImmunity:
                ImmunityManager::Apply(applyOnActor, call.immunityName);
                break;

            case ResolvedFunctionCall::Kind::RemoveImmunity:
                ImmunityManager::Remove(applyOnActor, call.immunityName);
                break;

            case ResolvedFunctionCall::Kind::PlayShader: {
                if (!applyOnActor || !call.shader) {
                    break;
                }

                RunOnMainThread(applyOnActor, nullptr,
                                [shader = call.shader, seconds = ConfigUtils::GetNumericValue(call.effectSeconds)](
                                    RE::Actor* target, RE::Actor*) { target->ApplyEffectShader(shader, seconds); });
            } break;

            case ResolvedFunctionCall::Kind::ClearArrows:
                if (applyOnActor) {
                    RunOnMainThread(applyOnActor, nullptr,
                                    [](RE::Actor* target, RE::Actor*) { ClearAttachedArrows(target); });
                }
                break;

            case ResolvedFunctionCall::Kind::ApplyEssential:
                ApplyEssentialFlag(applyOnActor);
                break;

            case ResolvedFunctionCall::Kind::RemoveEssential:
                RemoveEssentialFlag(applyOnActor);
                break;

            case ResolvedFunctionCall::Kind::SetCounterLimit: {
                if (!applyOnActor) {
                    break;
                }

                static const EmptyVariableContext emptyContext;

                const float value = Expression::Evaluate(*call.valueExpr, emptyContext);
                const std::uint32_t limit = value > 0.0f ? static_cast<std::uint32_t>(value) : 0u;

                SetTriggerCounterLimit(call.counterLimitTrigger, applyOnActor, limit);
            } break;

            case ResolvedFunctionCall::Kind::ScaleDuration: {
                if (!currentActiveEffect) {
                    logger::warn("Function:ScaleDuration only works in a TriggerEvent=MagicEffectStart trigger");
                    break;
                }

                if (call.durationByResistance) {
                    auto* baseEffect = currentActiveEffect->GetBaseObject();

                    if (!baseEffect || !applyOnActor || baseEffect->data.resistVariable == RE::ActorValue::kNone ||
                        currentActiveEffect->duration <= 0.0f) {
                        break;
                    }

                    // A self-cast effect (caster == target) was never resisted: nothing to undo or apply.
                    if (applyFromActor && applyFromActor != applyOnActor &&
                        MagicManager::IgnoresResistance(baseEffect, applyFromActor)) {
                        break;
                    }

                    const float factor = MagicManager::ResistanceFactor(applyOnActor, baseEffect->data.resistVariable);

                    if (factor <= 0.0f) {
                        currentActiveEffect->Dispel(true);
                    } else if (factor != 1.0f) {
                        currentActiveEffect->duration *= factor;
                    }

                    break;
                }

                const float multiplier = ConfigUtils::GetNumericValue(call.durationMultiplier);

                // Instant effects (duration 0) have nothing to scale.
                if (multiplier > 0.0f && currentActiveEffect->duration > 0.0f) {
                    currentActiveEffect->duration *= multiplier;
                }
            } break;

            case ResolvedFunctionCall::Kind::Notify: {
                const char* targetName = applyOnActor ? applyOnActor->GetName() : nullptr;
                const char* sourceName = applyFromActor ? applyFromActor->GetName() : nullptr;

                AWANotification::NotificationManager::ShowCustom(call.notificationName, targetName ? targetName : "",
                                                                 sourceName ? sourceName : "");
            } break;

            case ResolvedFunctionCall::Kind::ModActorValueOverTime: {
                // Only meaningful inside a Poisoned trigger, which provides the poison's effects.
                if (!currentPayload.hasPoisonDamage || currentPayload.poisonEffects.empty()) {
                    break;
                }

                const float minimumTotal = call.hasFallback ? ConfigUtils::GetNumericValue(call.fallback) : 0.0f;

                StartHealStream(applyOnActor, applyFromActor, call.actorValue, call.valueExpr,
                                BuildTickSchedule(currentPayload.poisonEffects, minimumTotal));
            } break;

            case ResolvedFunctionCall::Kind::ModActorValue: {
                const float fallbackValue = call.hasFallback ? ConfigUtils::GetNumericValue(call.fallback) : 0.0f;

                const float maxValue = ActorValueMax(applyOnActor, call.actorValue);

                const PayloadVariableContext context(call.hasFallback ? &fallbackValue : nullptr, &maxValue,
                                                     applyOnActor);

                const float delta = Expression::Evaluate(*call.valueExpr, context);

                AVManager::DamageActorValue(applyOnActor, call.actorValue, delta, applyFromActor);
            } break;

            case ResolvedFunctionCall::Kind::TransferActorValue: {
                // Moves the amount Expression gives (positive) of this ActorValue from the ApplyOn= actor to the
                // ApplyFrom= actor. MaxValue is the ApplyOn= actor's maximum. It can't take more than the ApplyOn=
                // actor currently has; what it takes is what the ApplyFrom= actor gets.
                if (!applyOnActor || !applyFromActor || applyOnActor == applyFromActor) {
                    break;
                }

                auto* fromOwner = applyOnActor->AsActorValueOwner();

                if (!fromOwner) {
                    break;
                }

                const float maxValue = ActorValueMax(applyOnActor, call.actorValue);

                const PayloadVariableContext context(nullptr, &maxValue, applyOnActor);

                float amount = Expression::Evaluate(*call.valueExpr, context);

                const float available = (std::max)(0.0f, fromOwner->GetActorValue(call.actorValue));

                amount = (std::min)(amount, available);

                if (amount <= 0.0f) {
                    break;
                }

                AVManager::DamageActorValue(applyOnActor, call.actorValue, -amount, applyFromActor);
                AVManager::DamageActorValue(applyFromActor, call.actorValue, amount, applyFromActor);
            } break;

            case ResolvedFunctionCall::Kind::ApplyNif: {
                const bool ok = NifManager::ApplyRuleToRef(applyOnActor, call.nifName);

                logger::info("Trigger -> ApplyNif '{}' on {:08X}: {}", call.nifName, applyOnActor->GetFormID(),
                             ok ? "queued" : "FAILED (see warning above)");
            } break;

            case ResolvedFunctionCall::Kind::ApplyEffect:
            case ResolvedFunctionCall::Kind::RemoveEffect:
                if (applyOnActor) {
                    SpellUtils::ApplyOrRemoveEffect(applyOnActor, call.effect,
                                                    call.kind == ResolvedFunctionCall::Kind::ApplyEffect);
                }
                break;

            case ResolvedFunctionCall::Kind::StartSenses:
                SensesManager::Start(applyOnActor, call.sensesName);
                break;
            case ResolvedFunctionCall::Kind::StopSenses:
                SensesManager::Stop(applyOnActor, call.sensesName);
                break;
            case ResolvedFunctionCall::Kind::ToggleSenses:
                SensesManager::Toggle(applyOnActor, call.sensesName);
                break;

            case ResolvedFunctionCall::Kind::StartQuest:
                CallQuestMethod(call.quest, "Start");
                break;
            case ResolvedFunctionCall::Kind::StopQuest:
                CallQuestMethod(call.quest, "Stop");
                break;
            case ResolvedFunctionCall::Kind::SetQuestStage:
                CallQuestMethod(call.quest, "SetCurrentStageID",
                                static_cast<std::int32_t>(ConfigUtils::GetNumericValue(call.questStage)));
                break;
        }
    }

    struct ResolvedTrigger {
        std::string name;

        std::vector<const AbilityInputConfig*> entries;
        std::vector<ResolvedFunctionCall> entryFunctions;

        //
        // Fired instead of entries/entryFunctions when this trigger has
        // a Chance= and the roll fails -- see TriggerConfig::
        // failEntryNames. Empty by default (no EntriesFail= means "do
        // nothing on failure").
        //
        std::vector<const AbilityInputConfig*> failEntries;
        std::vector<ResolvedFunctionCall> failEntryFunctions;

        ResolvedActorConditions sourceConditions;
        ResolvedActorConditions targetConditions;

        // GuaranteedSource*=/GuaranteedTarget*=: when both match, Chance= is skipped (counts as passed).
        bool hasChanceBypass = false;
        ResolvedActorConditions chanceBypassSource;
        ResolvedActorConditions chanceBypassTarget;

        std::vector<ResolvedTriggerEventFilter> triggerEvents;

        // AfterTriggerEvent=: only follow the Trigger when it ran for one of these events (empty = any).
        std::vector<TriggerType> afterTriggerEvents;

        TriggerActor applyOn = TriggerActor::Target;
        TriggerActor applyFrom = TriggerActor::Source;

        //
        // Counter=/CounterMode= config. counter is a NumericValue now
        // (literal or Global:Name), so it's re-read live on every
        // PassesCounter() check instead of being cached as a plain
        // number -- changing the Global mid-game changes the period on
        // the fly, no re-InstallTriggers() needed.
        //
        bool hasCounter = false;
        NumericValue counter{.literal = 1.0f};
        TriggerCounterMode counterMode = TriggerCounterMode::Universal;

        //
        // Runtime counter state -- mutated as hits come in, so
        // resolvedTriggers is iterated by mutable reference. universalCount
        // is used when counterMode=Universal; perTargetCounts (keyed by
        // source+target FormID) is used when counterMode=PerTarget.
        //
        std::uint32_t universalCount = 0;
        std::unordered_map<std::uint64_t, std::uint32_t> perTargetCounts;

        //
        // Chance= config -- a NumericValue now (literal or Global:Name,
        // see PassesChance), same idea as counter above.
        //
        NumericValue chance{.literal = 100.0f};

        //
        // OverrideMagnitude= config -- a NumericValue now (literal or
        // Global:Name), same idea as counter/chance above. See the
        // comment on TriggerConfig::overrideMagnitude for what "unset"
        // (hasOverrideMagnitude=false) does.
        //
        bool hasOverrideMagnitude = false;
        NumericValue overrideMagnitude;

        //
        // Cooldown= config -- a NumericValue now (literal or
        // Global:Name), re-read live on every check same as
        // counter/chance. 0 (unset, the default) means no cooldown.
        //
        NumericValue cooldown;

        // Delay= (seconds, 0 = none): the trigger is evaluated and run this long AFTER its event, not during it.
        NumericValue delay;
        TriggerCounterMode cooldownMode = TriggerCounterMode::Universal;

        //
        // ApplyOnRadius=/ApplyOnRadiusMax= -- NumericValues re-read
        // live on every firing, same idea as counter/chance. See the
        // comment on TriggerConfig::applyOnRadius.
        //
        bool hasApplyOnRadius = false;
        NumericValue applyOnRadius;
        NumericValue applyOnRadiusMax;

        //
        // SpreadFromEffect= and its SpreadRadius=/SpreadAngle=/
        // SpreadWindow= (re-read live on every firing). spreadEffect is
        // null when spread mode is off. See TriggerConfig::spreadFromEffect.
        //
        RE::EffectSetting* spreadEffect = nullptr;
        bool hasSpreadRadius = false;
        NumericValue spreadRadius;
        bool hasSpreadAngle = false;
        NumericValue spreadAngle;
        bool hasSpreadWindow = false;
        NumericValue spreadWindow;

        //
        // SpreadFromCondition= (name, "Condition:" prefix stripped) and
        // SpreadStacks=. Empty = off. See TriggerConfig::spreadFromCondition.
        //
        std::string spreadCondition;
        bool hasSpreadStacks = false;
        NumericValue spreadStacks;

        //
        // Runtime state, same split as universalCount/perTargetCounts
        // above -- when this trigger (or this source+target pair, if
        // cooldownMode==PerTarget) last passed PassesCooldown() (see
        // there). Default-constructed to the clock's epoch, which is
        // always "long enough ago" for the very first check to pass
        // regardless of Cooldown='s value.
        //
        std::chrono::steady_clock::time_point universalLastFiredTime;
        std::unordered_map<std::uint64_t, std::chrono::steady_clock::time_point> perTargetLastFiredTime;

        //
        // CooldownAfterEffect= (null = off, plain Cooldown=). The effect whose END starts the cooldown clock.
        // cooldownRuns tracks, per cooldown key (see CooldownKey), the firing that is waiting for / running
        // that effect: 'armed' from the firing until the effect ends; boundEffects = the active effects
        // seen applied since then, as (targetFormID << 16 | uniqueID). Runtime state like the clocks above.
        //
        RE::EffectSetting* cooldownAfterEffect = nullptr;

        struct CooldownRun {
            bool armed = false;
            std::chrono::steady_clock::time_point armedAt;
            std::unordered_set<std::uint64_t> boundEffects;
        };

        std::unordered_map<std::uint64_t, CooldownRun> cooldownRuns;

        // CounterResetOnEffect= (null = off): the effect whose start/end zeroes this trigger's Counter= tally.
        RE::EffectSetting* counterResetEffect = nullptr;

        // HostileHitsOnly=: ignore non-hostile spell hits (see TriggerConfig::hostileHitsOnly).
        bool hostileHitsOnly = false;

        bool ignoreBlockedHits = false;
        bool ignoreTouchSpells = false;

        std::vector<RE::EffectSetting*> magnitudeEffects;
        TriggerActor magnitudeActor = TriggerActor::Target;
        bool chanceFromMagnitude = false;

        // Function:SetCounterLimit: per-Target override of Counter= (Target FormID -> limit). Runtime state, saved.
        std::unordered_map<RE::FormID, std::uint32_t> counterLimits;

        // ChanceIncrease= (ramping Chance=): the bonus added to Chance= by each failed roll, the scope that owns it,
        // and the accumulated bonus per owner key (see ChanceKey). Runtime state, saved (own record).
        bool hasChanceIncrease = false;
        NumericValue chanceIncrease;
        TriggerChanceScope chanceScope = TriggerChanceScope::Source;
        RE::TESGlobal* chanceDisplayGlobal = nullptr;
        std::unordered_map<std::uint64_t, float> chanceBonus;
    };

    // True while at least one resolved trigger uses CooldownAfterEffect=: lets the (very frequent) active effect
    // events return before taking triggersMutex when nothing could care.
    std::atomic<bool> anyCooldownAfterEffect{false};

    // True while some resolved trigger listens to MagicEffectStart / MagicEffectEnd (same early-out purpose).
    std::atomic<bool> anyEffectStartTrigger{false};
    std::atomic<bool> anyAfterTriggerTrigger{false};
    std::atomic<bool> anyEffectEndTrigger{false};

    // True while some resolved trigger uses CounterResetOnEffect= (same early-out purpose).
    std::atomic<bool> anyCounterResetEffect{false};

    // MagicEffectEnd: the engine only reports the active effect's unique ID on removal, so an effect that some
    // MagicEffectEnd trigger accepts is remembered when it starts: (targetFormID << 16 | uniqueID) -> effect + caster.
    struct TrackedEffect {
        RE::EffectSetting* effect = nullptr;
        RE::FormID caster = 0;
    };

    std::unordered_map<std::uint64_t, TrackedEffect> trackedEndEffects;  // guarded by triggersMutex

    // How long a CooldownAfterEffect= firing waits for its effect to show up on the target before giving up
    // (resisted, immune, cast failed...) and releasing the trigger with no cooldown.
    constexpr auto COOLDOWN_APPLY_GRACE = std::chrono::seconds(3);

    // Guards resolvedTriggers (and the per-trigger runtime counters inside it): ProcessTriggersForEvent iterates it
    // from event threads while ResolveTriggers() rebuilds it on reload. Recursive because casting a spell from a
    // trigger can fire events that come straight back into ProcessTriggersForEvent on the same thread.
    std::recursive_mutex triggersMutex;

    std::vector<ResolvedTrigger> resolvedTriggers;

    void SetTriggerCounterLimit(const std::string& triggerName, RE::Actor* actor, std::uint32_t limit) {
        if (!actor) {
            return;
        }

        std::lock_guard lock(triggersMutex);

        for (auto& trigger : resolvedTriggers) {
            if (trigger.name == triggerName) {
                trigger.counterLimits[actor->GetFormID()] = limit;
                return;
            }
        }

        logger::warn("Function:SetCounterLimit: no Trigger named '{}'", triggerName);
    }

    //
    // Only meaningful for SpellCastSelf/SpellCastNotSelf, where
    // eventForm is the SpellItem being cast -- true if any of the
    // spell's effects is this Magic Effect.
    //
    bool SpellHasMagicEffect(RE::TESForm* form, RE::EffectSetting* effect) {
        auto* spell = form ? form->As<RE::SpellItem>() : nullptr;

        if (!spell || !effect) {
            return false;
        }

        for (auto& spellEffect : spell->effects) {
            if (spellEffect && spellEffect->baseEffect == effect) {
                return true;
            }
        }

        return false;
    }

    //
    // true if this trigger accepts eventType for the concrete form
    // that's actually involved (eventForm) -- ex: a trigger with
    // TriggerEvent=HitWeaponMelee(IronSword) only matches a melee hit
    // where eventForm is specifically IronSword; TriggerEvent=
    // HitWeaponMelee(KeywordWeaponTypeSword) matches any melee hit
    // whose weapon carries that keyword; the two can be freely mixed
    // in the same list (ex: "IronSword,Keyword01,SteelSword,Keyword02").
    // A plain TriggerEvent=HitWeaponMelee (no filter at all) matches
    // any melee hit regardless of weapon. eventForm can be null (ex:
    // an unarmed hit, or a spell cast the game couldn't resolve a form
    // for) -- in that case only filters with no requirement at all can match.
    //
    bool TriggerAcceptsEvent(const ResolvedTrigger& trigger, TriggerType eventType, RE::TESForm* eventForm) {
        // AfterTrigger(Name): the "form" is a Trigger name, matched against the Trigger that just ran.
        if (eventType == TriggerType::AfterTrigger) {
            if (!currentAfterTrigger) {
                return false;
            }

            // AfterTriggerEvent=: the followed Trigger must have run for one of the listed events.
            if (!trigger.afterTriggerEvents.empty() &&
                std::find(trigger.afterTriggerEvents.begin(), trigger.afterTriggerEvents.end(),
                          currentAfterEventType) == trigger.afterTriggerEvents.end()) {
                return false;
            }

            for (const auto& filter : trigger.triggerEvents) {
                if (filter.type == TriggerType::AfterTrigger &&
                    std::find(filter.triggerNames.begin(), filter.triggerNames.end(), *currentAfterTrigger) !=
                        filter.triggerNames.end()) {
                    return true;
                }
            }

            return false;
        }

        for (const auto& filter : trigger.triggerEvents) {
            if (filter.type != eventType) {
                continue;
            }

            if (filter.forms.empty() && filter.keywords.empty() && filter.magicEffects.empty() &&
                filter.dialogueIDs.empty()) {
                return true;
            }

            if (!eventForm) {
                continue;
            }

            if (eventType == TriggerType::DialogueStart || eventType == TriggerType::DialogueEnd) {
                auto* info = eventForm->As<RE::TESTopicInfo>();
                auto* topic = info ? info->parentTopic : nullptr;
                auto* quest = topic ? topic->ownerQuest : nullptr;

                for (auto id : filter.dialogueIDs) {
                    if (id == eventForm->GetFormID() || (topic && id == topic->GetFormID()) ||
                        (quest && id == quest->GetFormID())) {
                        return true;
                    }
                }
            }

            for (auto* form : filter.forms) {
                if (form->GetFormID() == eventForm->GetFormID()) {
                    return true;
                }
            }

            for (auto* keyword : filter.keywords) {
                if (FormUtils::FormHasKeyword(eventForm, keyword)) {
                    return true;
                }
            }

            for (auto* effect : filter.magicEffects) {
                if (eventType == TriggerType::MagicEffectApply || eventType == TriggerType::MagicEffectStart ||
                    eventType == TriggerType::MagicEffectEnd) {
                    if (effect->GetFormID() == eventForm->GetFormID()) {
                        return true;
                    }
                } else if (SpellHasMagicEffect(eventForm, effect)) {
                    return true;
                }
            }
        }

        return false;
    }

    //
    // Equivalent to Papyrus' Actor.HasKeyword(): checks both the
    // actor's base (TESNPC/TESLevCharacter) and the associated Race --
    // many creature keywords live only on the Race, not the individual NPC.
    //
    bool ActorHasKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (!actor || !keyword) {
            return false;
        }

        if (auto* base = actor->GetActorBase()) {
            auto* baseKeywordForm = base->As<RE::BGSKeywordForm>();

            if (baseKeywordForm && baseKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        if (auto* race = actor->GetRace()) {
            auto* raceKeywordForm = race->As<RE::BGSKeywordForm>();

            if (raceKeywordForm && raceKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        return false;
    }

    //
    // Checks a race the same way Papyrus' GetIsRace would
    //
    bool ActorIsRace(RE::Actor* actor, RE::TESRace* race) {
        if (!actor || !race) {
            return false;
        }

        return actor->GetRace() == race;
    }

    // Armor: the actor's skin armor (its own, else its race's).
    // VERIFY (CLib fork): TESNPC::skin / TESRace::skin come from BGSSkinForm.
    RE::TESObjectARMO* ActorSkinArmor(RE::Actor* actor) {
        if (auto* base = actor->GetActorBase(); base && base->skin) {
            return base->skin;
        }

        if (auto* race = actor->GetRace()) {
            return race->skin;
        }

        return nullptr;
    }

    // Armor: true if 'armor' is the actor's skin or a piece it currently wears. Worn check asks each biped slot the
    // armor occupies. VERIFY (CLib fork): Actor::GetWornArmor(BipedObjectSlot).
    bool ActorHasArmor(RE::Actor* actor, RE::TESObjectARMO* armor) {
        if (!actor || !armor) {
            return false;
        }

        if (ActorSkinArmor(actor) == armor) {
            return true;
        }

        const std::uint32_t mask = armor->GetSlotMask().underlying();

        for (std::uint32_t bit = 0; bit < 32; ++bit) {
            const std::uint32_t slot = 1u << bit;

            if ((mask & slot) &&
                actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(slot)) == armor) {
                return true;
            }
        }

        return false;
    }

    // Mesh: lowercase, '/' -> '\', no leading "meshes\" -- so "meshes/Gardden/Golem01.nif" and "Gardden\Golem01.nif"
    // match.
    std::string NormalizeMeshPath(std::string path) {
        ConfigUtils::Trim(path);

        std::transform(path.begin(), path.end(), path.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

        std::replace(path.begin(), path.end(), '/', '\\');

        constexpr std::string_view prefix = "meshes\\";

        if (path.rfind(prefix, 0) == 0) {
            path.erase(0, prefix.size());
        }

        return path;
    }

    // '*' matches any run of characters; without '*' it's an exact comparison. Both sides already normalized.
    bool MeshWildcardMatch(std::string_view pattern, std::string_view text) {
        std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;

        while (t < text.size()) {
            if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                mark = t;
            } else if (p < pattern.size() && pattern[p] == text[t]) {
                ++p;
                ++t;
            } else if (star != std::string_view::npos) {
                p = star + 1;
                t = ++mark;
            } else {
                return false;
            }
        }

        while (p < pattern.size() && pattern[p] == '*') {
            ++p;
        }

        return p == pattern.size();
    }

    bool ModelMatches(const RE::TESModel* model, const std::string& wanted) {
        const char* raw = model ? model->GetModel() : nullptr;

        if (!raw || !*raw) {
            return false;
        }

        return MeshWildcardMatch(wanted, NormalizeMeshPath(raw));
    }

    // Mesh: true if the actor's race skeleton model, or a body model of its skin armor, is the wanted NIF. Worn
    // armors' addons are NOT checked. VERIFY (CLib fork): TESNPC::GetSex, TESRace::skeletonModels,
    // TESObjectARMO::armorAddons, TESObjectARMA::bipedModels, TESModel::GetModel.
    bool ActorUsesMesh(RE::Actor* actor, const std::string& wanted) {
        if (!actor) {
            return false;
        }

        auto* base = actor->GetActorBase();
        const auto sex = static_cast<std::size_t>(base ? base->GetSex() : RE::SEX::kMale);

        if (auto* race = actor->GetRace()) {
            if (ModelMatches(&race->skeletonModels[sex], wanted)) {
                return true;
            }
        }

        // A body mesh picked for this reference by ObjectManager's Model= swap REPLACES the skin armor's body model.
        const std::string swapped = ObjectManager::GetChosenModelMesh(actor->GetFormID());

        if (!swapped.empty()) {
            return MeshWildcardMatch(wanted, NormalizeMeshPath(swapped));
        }

        if (auto* skin = ActorSkinArmor(actor)) {
            for (auto* addon : skin->armorAddons) {
                if (addon && ModelMatches(&addon->bipedModels[sex], wanted)) {
                    return true;
                }
            }
        }

        return false;
    }

    //
    // Equivalent to Papyrus' Actor.HasMagicEffect(): true if the actor
    // currently has that effect active on them.
    //
    bool ActorHasMagicEffect(RE::Actor* actor, RE::EffectSetting* effect) {
        if (!actor || !effect) {
            return false;
        }

        auto* magicTarget = actor->AsMagicTarget();

        return magicTarget && magicTarget->HasMagicEffect(effect);
    }

    //
    // OR of AND groups: just ONE group needs to match entirely (all of
    // its elements) for a match. Empty -> no filter (always true).
    //
    template <typename T, typename MatchFn>
    bool MatchesGroups(RE::Actor* actor, const std::vector<std::vector<T>>& groups, MatchFn matchFn) {
        if (groups.empty()) {
            return true;
        }

        for (const auto& andGroup : groups) {
            bool allMatch = true;

            for (const auto& element : andGroup) {
                if (!matchFn(actor, element)) {
                    allMatch = false;
                    break;
                }
            }

            if (allMatch) {
                return true;
            }
        }

        return false;
    }

    //
    // Inverted check: true if the actor has NONE of the listed items.
    // Simple flat list (no AND/OR groups) -- an empty list means no
    // filter (always true).
    //
    template <typename T, typename MatchFn>
    bool ActorHasNoneOf(RE::Actor* actor, const std::vector<T>& list, MatchFn matchFn) {
        for (const auto& item : list) {
            if (matchFn(actor, item)) {
                return false;
            }
        }

        return true;
    }

    //
    // true if actor's current effective Value (clamped to [Min,Max])
    // is >= every listed threshold (AND). Empty list -> no filter.
    // condition.isPercent (a trailing "%" on the threshold) compares
    // against percentage-of-[Min,Max] instead of the raw number --
    // always well-defined here, since every AWA Value has a Min/Max.
    //
    bool ActorMeetsOneValueCondition(RE::Actor* actor, const ValueCondition& condition) {
        float threshold = ConfigUtils::GetNumericValue(condition.threshold);

        if (condition.isPercent) {
            return ValueManager::GetValuePercent(actor, condition.valueName) >= threshold;
        }

        return ValueManager::GetValue(actor, condition.valueName) >= threshold;
    }

    // Like the CK's HasMagicEffectKeyword: any currently active magic effect on the actor carries the keyword.
    bool ActorHasMagicEffectKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (!actor || !keyword) {
            return false;
        }

        auto* magicTarget = actor->AsMagicTarget();
        auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        if (!effects) {
            return false;
        }

        for (auto* activeEffect : *effects) {
            if (!activeEffect ||
                activeEffect->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
                continue;
            }

            auto* base = activeEffect->GetBaseObject();

            if (base && base->HasKeyword(keyword)) {
                return true;
            }
        }

        return false;
    }

    // The highest active magnitude among 'effects' on 'actor' (0 if none is active).
    float ActiveEffectMagnitude(RE::Actor* actor, const std::vector<RE::EffectSetting*>& effects) {
        auto* magicTarget = actor ? actor->AsMagicTarget() : nullptr;
        auto* list = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        float best = 0.0f;

        if (!list) {
            return best;
        }

        for (auto* activeEffect : *list) {
            if (!activeEffect ||
                activeEffect->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
                continue;
            }

            if (std::find(effects.begin(), effects.end(), activeEffect->GetBaseObject()) != effects.end()) {
                best = (std::max)(best, activeEffect->magnitude);
            }
        }

        return best;
    }

    bool ActorHasPerk(RE::Actor* actor, RE::BGSPerk* perk) { return actor && perk && actor->HasPerk(perk); }

    bool TermMatchesGlobal(const ResolvedConditionTerm& term) {
        bool eq = term.global->value == term.compareValue;
        return term.notEqual ? !eq : eq;
    }

    //
    // Kind of armor in the actor's body slot (32). Note the Papyrus
    // equivalent returns 0 (= light) for an actor wearing nothing there,
    // because calling GetWeightClass() on None gives the default value;
    // here "nothing worn" is its own class (None), so a script that relied
    // on that quirk has to list BodyArmor:None explicitly.
    //
    BodyArmorClass ActorBodyArmorClass(RE::Actor* actor) {
        if (!actor) {
            return BodyArmorClass::None;
        }

        auto* armor = actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);

        BodyArmorClass result = BodyArmorClass::Clothing;

        if (!armor) {
            result = BodyArmorClass::None;
        } else if (armor->IsHeavyArmor()) {
            result = BodyArmorClass::Heavy;
        } else if (armor->IsLightArmor()) {
            result = BodyArmorClass::Light;
        }

        logger::debug("BodyArmor: actor {:08X}, body slot armor {:08X} '{}' -> class {}", actor->GetFormID(),
                      armor ? armor->GetFormID() : 0, armor ? armor->GetName() : "(nothing)",
                      static_cast<int>(result));  // 0 None, 1 Light, 2 Heavy, 3 Clothing

        return result;
    }

    bool ActorHasState(RE::Actor* actor, ActorStateKind kind) {
        if (!actor) {
            return false;
        }

        auto* state = actor->AsActorState();

        if (!state) {
            return false;
        }

        if (kind == ActorStateKind::WeaponDrawn) {
            // Drawn or being drawn (close to the CK's IsWeaponOut). VERIFY: ActorState::GetWeaponState()/WEAPON_STATE.
            const auto weaponState = state->GetWeaponState();

            return weaponState == RE::WEAPON_STATE::kDrawn || weaponState == RE::WEAPON_STATE::kDrawing;
        }

        const auto knock = state->GetKnockState();

        // Actor::IsStaggering() is what Staggered uses. The raw ActorState2 bit is only logged, to compare: it
        // didn't follow the real stagger reaction in testing.
        const bool staggering = actor->IsStaggering();
        const bool staggeredBit = state->actorState2.staggered != 0;
        const bool ragdoll = actor->IsInRagdollState();

        logger::debug("State: actor {:08X}: IsStaggering={}, staggeredBit={}, knockState={}, ragdoll={}",
                      actor->GetFormID(), staggering, staggeredBit, static_cast<std::uint32_t>(knock), ragdoll);

        switch (kind) {
            case ActorStateKind::Staggered:
                return staggering;

            case ActorStateKind::KnockedDown:
                return knock != RE::KNOCK_STATE_ENUM::kNormal || ragdoll;

            case ActorStateKind::GettingUp:
                return knock == RE::KNOCK_STATE_ENUM::kGetUp;

            case ActorStateKind::Ragdolled:
                return ragdoll;

            case ActorStateKind::Sneaking:
                return actor->IsSneaking();

            case ActorStateKind::Killmove:
                return actor->IsInKillMove();

            case ActorStateKind::PowerAttacking: {
                auto* process = actor->GetActorRuntimeData().currentProcess;
                auto* high = process ? process->high : nullptr;
                auto* attack = high ? high->attackData.get() : nullptr;

                return attack && attack->data.flags.any(RE::AttackData::AttackFlag::kPowerAttack);
            }

            case ActorStateKind::Combat:
                return actor->IsInCombat();

            case ActorStateKind::WeaponDrawn:
                return false;  // handled above
        }

        return false;
    }

    bool TermMatches(RE::Actor* actor, const ResolvedConditionTerm& term) {
        if (term.global) {
            return TermMatchesGlobal(term);
        }

        switch (term.kind) {
            case ConditionTermKind::Keyword:
                return ActorHasKeyword(actor, term.form->As<RE::BGSKeyword>());

            case ConditionTermKind::Race:
                return ActorIsRace(actor, term.form->As<RE::TESRace>());

            case ConditionTermKind::MagicEffect:
                return ActorHasMagicEffect(actor, term.form->As<RE::EffectSetting>());

            case ConditionTermKind::Armor:
                return ActorHasArmor(actor, term.form->As<RE::TESObjectARMO>());

            case ConditionTermKind::Mesh:
                return ActorUsesMesh(actor, term.mesh);

            case ConditionTermKind::Perk:
                return ActorHasPerk(actor, term.form->As<RE::BGSPerk>());

            case ConditionTermKind::BodyArmor:
                return ActorBodyArmorClass(actor) == term.bodyArmor;

            case ConditionTermKind::State:
                return ActorHasState(actor, term.actorState);

            case ConditionTermKind::MagicEffectKeyword:
                return ActorHasMagicEffectKeyword(actor, term.form->As<RE::BGSKeyword>());

            case ConditionTermKind::AWAValue:
                return ActorMeetsOneValueCondition(actor, term.valueCondition);

            case ConditionTermKind::Actor: {
                auto* base = actor->GetActorBase();
                return term.form && (term.form == actor || term.form == base);
            }
        }

        return false;
    }

    //
    // Backs HasVanillaValue= -- ActorValue lookup via GetActorValue(),
    // covers both vanilla stats (Health, Stamina, ...) and vanilla
    // skills (OneHanded, Speechcraft, ...) since they're all just
    // ActorValues under the hood. condition.isPercent (a trailing "%" on the threshold) is only supported for
    // Health/Magicka/Stamina: GetPermanentActorValue() gives a well-defined "max" for those three, but not for an
    // arbitrary ActorValue like a skill (no "100%" ceiling to divide by). ValidateVanillaValueConditions() rejects any
    // other "%" (and unknown ActorValue names) at load time, so such a trigger never gets here; the checks below only
    // keep this function safe on its own, silently (it runs on every event).
    //
    bool ActorMeetsOneVanillaValueCondition(RE::Actor* actor, const ValueCondition& condition) {
        if (!actor) {
            return false;
        }

        auto* avList = RE::ActorValueList::GetSingleton();

        if (!avList) {
            return false;
        }

        RE::ActorValue av = avList->LookupActorValueByName(condition.valueName.c_str());

        if (av == RE::ActorValue::kNone) {
            return false;
        }

        auto* avOwner = actor->AsActorValueOwner();

        if (!avOwner) {
            return false;
        }

        float threshold = ConfigUtils::GetNumericValue(condition.threshold);

        if (!condition.isPercent) {
            return avOwner->GetActorValue(av) >= threshold;
        }

        if (av != RE::ActorValue::kHealth && av != RE::ActorValue::kMagicka && av != RE::ActorValue::kStamina) {
            return false;
        }

        float max = avOwner->GetPermanentActorValue(av);

        if (max <= 0.0f) {
            return false;
        }

        return (avOwner->GetActorValue(av) / max) * 100.0f >= threshold;
    }

    bool ActorMeetsVanillaValueConditions(RE::Actor* actor,
                                          const std::vector<std::vector<ValueCondition>>& conditions) {
        return MatchesGroups(actor, conditions, ActorMeetsOneVanillaValueCondition);
    }

    //
    // HasAWASkillLevel= -- Skills only ever track the player right now
    // (see AWASkillManager.h's design discussion), so this can only
    // ever be true for the player actor; any other actor always fails
    // it, same spirit as OnCombatHitForSkills' isPlayerAttacker gate.
    //
    bool ActorMeetsOneSkillLevelCondition(RE::Actor* actor, const ValueCondition& condition) {
        if (!actor || actor != RE::PlayerCharacter::GetSingleton()) {
            return false;
        }

        return static_cast<float>(SkillManager::GetLevel(condition.valueName)) >=
               ConfigUtils::GetNumericValue(condition.threshold);
    }

    bool ActorMeetsSkillLevelConditions(RE::Actor* actor, const std::vector<std::vector<ValueCondition>>& conditions) {
        return MatchesGroups(actor, conditions, ActorMeetsOneSkillLevelCondition);
    }

    //
    // If nothing is configured for this side at all (no Has*/HasNot*/
    // HasAWASkillLevel/... fields set), it always matches -- including when the
    // actor itself is null (ex: a future event with no clear source/
    // target). If anything IS configured, a null actor can never
    // satisfy it.
    //
    bool ActorMatchesConditions(RE::Actor* actor, const ResolvedActorConditions& conditions) {
        bool hasAnyFilter = !conditions.formGroups.empty() || conditions.hasMinLevel ||
                            !conditions.notFormGroups.empty() || !conditions.skillLevelConditions.empty() ||
                            !conditions.vanillaValueConditions.empty() || conditions.shouldBeBlocking ||
                            conditions.shouldNotBeBlocking;

        if (!hasAnyFilter) {
            return true;
        }

        if (!actor) {
            return false;
        }

        if (!MatchesGroups(actor, conditions.formGroups, TermMatches)) {
            return false;
        }

        if (conditions.hasMinLevel &&
            static_cast<float>(actor->GetLevel()) < ConfigUtils::GetNumericValue(conditions.minLevel)) {
            return false;
        }

        // HasNotForm=: fails when the actor DOES satisfy the expression.
        if (!conditions.notFormGroups.empty() && MatchesGroups(actor, conditions.notFormGroups, TermMatches)) {
            return false;
        }

        if (!ActorMeetsSkillLevelConditions(actor, conditions.skillLevelConditions)) {
            return false;
        }

        if (!ActorMeetsVanillaValueConditions(actor, conditions.vanillaValueConditions)) {
            return false;
        }

        if (conditions.shouldBeBlocking && !actor->IsBlocking()) {
            return false;
        }

        if (conditions.shouldNotBeBlocking && actor->IsBlocking()) {
            return false;
        }

        return true;
    }

    //
    // Tallies Counter=/CounterMode= for a trigger that just fully
    // matched. Returns true once the count reaches the configured
    // threshold (and resets it back to 0 so the next block of N
    // matches starts fresh); returns false while still counting up
    // to it. Triggers without Counter= (hasCounter=false) always
    // return true immediately -- same behavior as before this feature.
    //
    bool PassesCounter(ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target) {
        std::uint32_t counterThreshold =
            trigger.hasCounter ? static_cast<std::uint32_t>(ConfigUtils::GetNumericValue(trigger.counter)) : 0;

        // Function:SetCounterLimit overrides Counter= for this Target.
        if (target) {
            if (auto limitIt = trigger.counterLimits.find(target->GetFormID());
                limitIt != trigger.counterLimits.end()) {
                counterThreshold = limitIt->second;
            }
        }

        if (counterThreshold <= 1) {
            return true;
        }

        std::uint32_t* count = nullptr;

        if (trigger.counterMode != TriggerCounterMode::Universal) {
            std::uint64_t sourceID = source ? source->GetFormID() : 0;
            std::uint64_t targetID = target ? target->GetFormID() : 0;
            std::uint64_t key =
                trigger.counterMode == TriggerCounterMode::PerTargetOnly ? targetID : ((sourceID << 32) | targetID);

            count = &trigger.perTargetCounts[key];
        } else {
            count = &trigger.universalCount;
        }

        (*count)++;

        if (*count < counterThreshold) {
            return false;
        }

        *count = 0;

        return true;
    }

    // CounterResetOnEffect=: zeroes the Counter= tally. PerTarget tallies are keyed (source << 32 | target): every
    // one whose Target is 'target' goes. Universal has a single tally.
    void ResetTriggerCounters(ResolvedTrigger& trigger, RE::Actor* target, bool clearLimit = false) {
        // The per-actor limit (Function:SetCounterLimit) is dropped only when the effect ENDS: on start it was
        // normally just set, or is about to be set by a MagicEffectStart Trigger.
        if (clearLimit && target) {
            trigger.counterLimits.erase(target->GetFormID());
        }

        if (trigger.counterMode == TriggerCounterMode::Universal) {
            trigger.universalCount = 0;
            return;
        }

        const std::uint64_t targetID = target ? target->GetFormID() : 0;

        for (auto it = trigger.perTargetCounts.begin(); it != trigger.perTargetCounts.end();) {
            const auto keyTarget =
                trigger.counterMode == TriggerCounterMode::PerTargetOnly ? it->first : (it->first & 0xFFFFFFFFull);

            if (keyTarget == targetID) {
                it = trigger.perTargetCounts.erase(it);
            } else {
                ++it;
            }
        }
    }

    //
    //
    // Rolls Chance= odds. 100 (the default) always passes without
    // touching the RNG at all -- same behavior as before this feature.
    // trigger.chance is a NumericValue, so a Chance=Global:X is
    // re-read fresh on every roll (it can be tuned live via SetValue
    // in Papyrus/console), same as before this refactor. Out-of-range
    // values (from either a literal or a Global) are clamped to
    // [0,100] and logged -- a literal gets caught at parse time
    // already (see the Chance= parsing in ConfigManager.cpp), so this
    // mainly matters for a Global whose value drifted out of range at
    // runtime.
    //
    // ---- Ramping Chance= (ChanceIncrease=) ----

    // Whose bonus a roll uses: the caster, the victim, the pair, or one shared slot (0).
    std::uint64_t ChanceKey(const ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target) {
        const std::uint64_t sourceID = source ? source->GetFormID() : 0;
        const std::uint64_t targetID = target ? target->GetFormID() : 0;

        switch (trigger.chanceScope) {
            case TriggerChanceScope::Source:
                return sourceID;
            case TriggerChanceScope::Target:
                return targetID;
            case TriggerChanceScope::SourceTarget:
                return (sourceID << 32) | targetID;
            default:
                return 0;
        }
    }

    // Base Chance= (read live) + this key's bonus, in [0,100].
    float CurrentChance(const ResolvedTrigger& trigger, std::uint64_t key) {
        float chance = ConfigUtils::GetNumericValue(trigger.chance);

        if (const auto it = trigger.chanceBonus.find(key); it != trigger.chanceBonus.end()) {
            chance += it->second;
        }

        return std::clamp(chance, 0.0f, 100.0f);
    }

    // ChanceDisplayGlobal=: mirrors the PLAYER's current chance so a description can show it (<Global=...>).
    // Does nothing when the actors given aren't the player's own key.
    void WriteChanceDisplay(const ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target) {
        if (!trigger.hasChanceIncrease || !trigger.chanceDisplayGlobal) {
            return;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return;
        }

        bool isPlayer = false;

        switch (trigger.chanceScope) {
            case TriggerChanceScope::Source:
            case TriggerChanceScope::SourceTarget:
                isPlayer = source == player;
                break;
            case TriggerChanceScope::Target:
                isPlayer = target == player;
                break;
            default:
                isPlayer = true;
                break;
        }

        if (isPlayer) {
            trigger.chanceDisplayGlobal->value = CurrentChance(trigger, ChanceKey(trigger, source, target));
        }
    }

    // After a load / reload / revert: puts every display Global back in sync with the (restored) player state.
    void RefreshChanceDisplays() {
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return;
        }

        std::lock_guard lock(triggersMutex);

        for (const auto& trigger : resolvedTriggers) {
            WriteChanceDisplay(trigger, player, player);
        }
    }

    bool RollChance(const ResolvedTrigger& trigger, float chance) {
        if (chance < 0.0f || chance > 100.0f) {
            logger::warn("Trigger '{}': Chance resolved to {} (out of 0-100 range), clamping", trigger.name, chance);

            chance = std::clamp(chance, 0.0f, 100.0f);
        }

        if (chance >= 100.0f) {
            return true;
        }

        if (chance <= 0.0f) {
            return false;
        }

        static std::mt19937 rng{std::random_device{}()};
        static std::uniform_real_distribution<float> dist(0.0f, 100.0f);

        return dist(rng) < chance;
    }

    // Rolls the trigger's Chance=. Without ChanceIncrease= it is the plain stateless roll. With it, the odds are
    // base + the bonus of this roll's owner (ChanceScope=): a failed roll raises that bonus (never past 100 total),
    // a passed one zeroes it, and the player's value is mirrored to ChanceDisplayGlobal=.
    bool PassesChance(ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target,
                      const float* chanceOverride = nullptr) {
        const float baseChance = chanceOverride ? *chanceOverride : ConfigUtils::GetNumericValue(trigger.chance);

        if (!trigger.hasChanceIncrease) {
            return RollChance(trigger, baseChance);
        }

        const std::uint64_t key = ChanceKey(trigger, source, target);
        const float base = baseChance;

        float bonus = 0.0f;

        if (const auto it = trigger.chanceBonus.find(key); it != trigger.chanceBonus.end()) {
            bonus = it->second;
        }

        const bool passed = RollChance(trigger, base + bonus);

        if (passed) {
            trigger.chanceBonus.erase(key);
        } else {
            const float increase = ConfigUtils::GetNumericValue(trigger.chanceIncrease);

            if (increase > 0.0f) {
                trigger.chanceBonus[key] = (std::min)(bonus + increase, (std::max)(0.0f, 100.0f - base));
            }
        }

        WriteChanceDisplay(trigger, source, target);

        return passed;
    }

    //
    // Cooldown= gate -- checked (and, if it passes, updated) together
    // with Counter=/Chance=, gating the whole trigger at once
    // regardless of whether individual entries actually succeed
    // downstream. 0 (unset) always passes without touching the clock.
    // Mutates the relevant lastFiredTime on a pass, same "check and
    // consume" pattern PassesCounter uses -- so resolvedTriggers must
    // be iterated by mutable reference, same as for Counter=. source/
    // target and the PerTarget key derivation are the same as
    // PassesCounter's.
    //
    std::uint64_t CooldownKey(const ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target) {
        if (trigger.cooldownMode == TriggerCounterMode::Universal) {
            return 0;
        }

        std::uint64_t sourceID = source ? source->GetFormID() : 0;
        std::uint64_t targetID = target ? target->GetFormID() : 0;

        return trigger.cooldownMode == TriggerCounterMode::PerTargetOnly ? targetID : ((sourceID << 32) | targetID);
    }

    std::chrono::steady_clock::time_point& CooldownClock(ResolvedTrigger& trigger, std::uint64_t key) {
        return trigger.cooldownMode != TriggerCounterMode::Universal ? trigger.perTargetLastFiredTime[key]
                                                                     : trigger.universalLastFiredTime;
    }

    // Self-healing for CooldownAfterEffect=: drops the bound effects that no longer exist on their target (the
    // engine doesn't always send a removal event, ex: the actor got unloaded). True if any is still running.
    bool CooldownRunStillActive(ResolvedTrigger::CooldownRun& run) {
        for (auto it = run.boundEffects.begin(); it != run.boundEffects.end();) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(static_cast<RE::FormID>(*it >> 16));

            if (actor && MagicManager::FindActiveEffect(actor, static_cast<std::uint16_t>(*it & 0xFFFF))) {
                ++it;
            } else {
                it = run.boundEffects.erase(it);
            }
        }

        return !run.boundEffects.empty();
    }

    bool PassesCooldown(ResolvedTrigger& trigger, RE::Actor* source, RE::Actor* target, bool consume = true) {
        const float cooldownSeconds = ConfigUtils::GetNumericValue(trigger.cooldown);

        if (cooldownSeconds <= 0.0f && !trigger.cooldownAfterEffect) {
            return true;
        }

        const std::uint64_t key = CooldownKey(trigger, source, target);
        auto& lastFired = CooldownClock(trigger, key);
        const auto now = std::chrono::steady_clock::now();

        //
        // CooldownAfterEffect=: a previous firing may still be waiting for / running its effect.
        //
        if (trigger.cooldownAfterEffect) {
            auto it = trigger.cooldownRuns.find(key);

            if (it != trigger.cooldownRuns.end() && it->second.armed) {
                auto& run = it->second;

                if (run.boundEffects.empty()) {
                    if (now - run.armedAt < COOLDOWN_APPLY_GRACE) {
                        return false;
                    }

                    // The effect never showed up: release without cooldown.
                    run.armed = false;
                    lastFired = {};
                } else if (CooldownRunStillActive(run)) {
                    return false;
                } else {
                    // Every bound effect vanished without a removal event: the cooldown starts now.
                    run.armed = false;
                    lastFired = now;
                }
            }
        }

        const auto elapsed = std::chrono::duration<float>(now - lastFired).count();

        if (elapsed < cooldownSeconds) {
            return false;
        }

        if (!consume) {
            return true;
        }

        if (trigger.cooldownAfterEffect) {
            // The clock is stamped when the effect ends (OnActiveEffectForTriggers).
            auto& run = trigger.cooldownRuns[key];

            run.armed = true;
            run.armedAt = now;
            run.boundEffects.clear();

            return true;
        }

        lastFired = now;

        return true;
    }

    //
    // Generic per-event processing, shared by every event source
    // (hit, spellcast, magic effect apply). sourceActor/targetActor
    // map onto the Trigger's generic Source/Target roles for this
    // specific event occurrence -- either can be null if that source
    // doesn't have a clear one (ex: SpellCastNotSelf has no resolved
    // target yet, only MagicEffectApply/the Hit event know that).
    // eventForm is the concrete weapon/spell/magic effect involved (if
    // any), used to match TriggerEvent=Type(SpecificForm) filters.
    //
    void ProcessTriggersForEvent(TriggerType eventType, RE::TESForm* eventForm, RE::Actor* sourceActor,
                                 RE::Actor* targetActor);

    // Delay=: re-runs ONE trigger (by name) for an event after a pause, on the main thread. The actors are kept as
    // handles (they may be gone by then) and the event form as a FormID. It waits frame by frame until its deadline.
    struct DeferredTrigger {
        std::chrono::steady_clock::time_point deadline;
        std::string triggerName;
        TriggerType eventType{};
        RE::FormID eventFormID = 0;
        RE::ObjectRefHandle sourceHandle;
        RE::ObjectRefHandle targetHandle;
        bool hadSource = false;
        bool hadTarget = false;
        bool nonHostileSpell = false;
        std::uint32_t generation = 0;

        void operator()() const {
            if (generation != deferredGeneration.load()) {
                return;
            }

            if (std::chrono::steady_clock::now() < deadline) {
                SKSE::GetTaskInterface()->AddTask(*this);
                return;
            }

            auto sourceRef = sourceHandle.get();
            auto targetRef = targetHandle.get();

            auto* source = sourceRef ? sourceRef->As<RE::Actor>() : nullptr;
            auto* target = targetRef ? targetRef->As<RE::Actor>() : nullptr;

            // An actor that took part in the event is gone: nothing sensible to run.
            if ((hadSource && !source) || (hadTarget && !target)) {
                return;
            }

            RE::TESForm* form = eventFormID ? RE::TESForm::LookupByID(eventFormID) : nullptr;

            replayTriggerName = &triggerName;
            currentHitNonHostileSpell = nonHostileSpell;

            ProcessTriggersForEvent(eventType, form, source, target);

            replayTriggerName = nullptr;
            currentHitNonHostileSpell = false;
        }
    };

    void ScheduleDeferredTrigger(const std::string& triggerName, float seconds, TriggerType eventType,
                                 RE::TESForm* eventForm, RE::Actor* source, RE::Actor* target) {
        DeferredTrigger task;

        task.deadline =
            std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(seconds));
        task.triggerName = triggerName;
        task.eventType = eventType;
        task.eventFormID = eventForm ? eventForm->GetFormID() : 0;
        task.hadSource = source != nullptr;
        task.hadTarget = target != nullptr;
        task.sourceHandle = source ? source->CreateRefHandle() : RE::ObjectRefHandle();
        task.targetHandle = target ? target->CreateRefHandle() : RE::ObjectRefHandle();
        task.nonHostileSpell = currentHitNonHostileSpell;
        task.generation = deferredGeneration.load();

        SKSE::GetTaskInterface()->AddTask(task);
    }

    // Runs the Triggers that follow 'triggerName' (TriggerEvent=AfterTrigger(triggerName)) with the actors and event
    // form of the Trigger that just ran. They are never reached through the normal event path.
    void RunAfterTriggerFollowers(const std::string& triggerName, TriggerType parentEventType, RE::TESForm* eventForm,
                                  RE::Actor* sourceActor, RE::Actor* targetActor) {
        if (!anyAfterTriggerTrigger.load(std::memory_order_relaxed)) {
            return;
        }

        constexpr int maxDepth = 4;

        if (afterTriggerDepth >= maxDepth) {
            ConfigLog::Get()->warn(
                "Trigger '{}': AfterTrigger followers nested more than {} deep, not running them (a Trigger follows "
                "itself?)",
                triggerName, maxDepth);
            return;
        }

        const std::string* previous = currentAfterTrigger;
        const TriggerType previousEventType = currentAfterEventType;
        currentAfterTrigger = &triggerName;
        // a follower of a follower still reports the ORIGINAL event
        currentAfterEventType = parentEventType == TriggerType::AfterTrigger ? previousEventType : parentEventType;
        ++afterTriggerDepth;

        ProcessTriggersForEvent(TriggerType::AfterTrigger, eventForm, sourceActor, targetActor);

        --afterTriggerDepth;
        currentAfterTrigger = previous;
        currentAfterEventType = previousEventType;
    }

    void ProcessTriggersForEvent(TriggerType eventType, RE::TESForm* eventForm, RE::Actor* sourceActor,
                                 RE::Actor* targetActor) {
        std::lock_guard lock(triggersMutex);

        // Delay=: this dispatch is the replay of ONE deferred trigger. Taken (and cleared) right away: whatever that
        // trigger runs (ex: a spell that ends an effect, whose end event dispatches again from inside this call) must
        // see every trigger, not just this one.
        const std::string* replayOnly = replayTriggerName;
        replayTriggerName = nullptr;

        for (auto& trigger : resolvedTriggers) {
            // A deferred trigger is replayed alone; the others were dispatched with the event itself.
            if (replayOnly && trigger.name != *replayOnly) {
                continue;
            }

            // SpreadFromCondition= triggers have no Entries= by design: they act through the spread itself.
            if (trigger.entries.empty() && trigger.entryFunctions.empty() && trigger.failEntries.empty() &&
                trigger.failEntryFunctions.empty() && trigger.spreadCondition.empty()) {
                continue;
            }

            if (!TriggerAcceptsEvent(trigger, eventType, eventForm)) {
                continue;
            }

            if (trigger.hostileHitsOnly && currentHitNonHostileSpell) {
                continue;
            }

            if (trigger.ignoreBlockedHits && currentHitBlocked) {
                continue;
            }

            if (trigger.ignoreTouchSpells && currentHitTouchSpell) {
                continue;
            }

            // Delay=: decide later, not now. The damage of a hit is applied right after its event, so ending an effect
            // here (ex: a shield after its last block) would end it BEFORE that very hit is blocked. The cheap checks
            // run now so only plausible events are queued; everything is checked again when it runs.
            if (!replayOnly && eventType != TriggerType::AfterTrigger) {
                const float delaySeconds = ConfigUtils::GetNumericValue(trigger.delay);

                if (delaySeconds > 0.0f) {
                    if (ActorMatchesConditions(sourceActor, trigger.sourceConditions) &&
                        ActorMatchesConditions(targetActor, trigger.targetConditions)) {
                        ScheduleDeferredTrigger(trigger.name, delaySeconds, eventType, eventForm, sourceActor,
                                                targetActor);
                    }

                    continue;
                }
            }

            if (!ActorMatchesConditions(sourceActor, trigger.sourceConditions)) {
                continue;
            }

            if (!ActorMatchesConditions(targetActor, trigger.targetConditions)) {
                continue;
            }

            if (!PassesCounter(trigger, sourceActor, targetActor)) {
                continue;
            }

            //
            // Chance= now branches instead of just gating outright -- a
            // pass fires entries/entryFunctions (the original
            // behavior); a fail fires failEntries/failEntryFunctions
            // instead of skipping the whole trigger the way a failed
            // Chance= used to (see TriggerConfig::failEntryNames).
            //
            float effectMagnitude = 0.0f;

            if (!trigger.magnitudeEffects.empty()) {
                effectMagnitude =
                    ActiveEffectMagnitude(trigger.magnitudeActor == TriggerActor::Source ? sourceActor : targetActor,
                                          trigger.magnitudeEffects);
            }

            currentPayload.hasEffectMagnitude = !trigger.magnitudeEffects.empty();
            currentPayload.effectMagnitude = effectMagnitude;

            const bool chanceGuaranteed = trigger.hasChanceBypass &&
                                          ActorMatchesConditions(sourceActor, trigger.chanceBypassSource) &&
                                          ActorMatchesConditions(targetActor, trigger.chanceBypassTarget);

            bool chancePassed =
                chanceGuaranteed || PassesChance(trigger, sourceActor, targetActor,
                                                 trigger.chanceFromMagnitude ? &effectMagnitude : nullptr);

            // CooldownAfterEffect=: a failed Chance= roll applies nothing, so it must not arm the cooldown
            // (it only checks it). Plain Cooldown= keeps consuming on a failed roll, as before.
            if (!PassesCooldown(trigger, sourceActor, targetActor, chancePassed || !trigger.cooldownAfterEffect)) {
                continue;
            }

            const auto& abilityEntries = chancePassed ? trigger.entries : trigger.failEntries;
            const auto& functionEntries = chancePassed ? trigger.entryFunctions : trigger.failEntryFunctions;

            if (abilityEntries.empty() && functionEntries.empty() && trigger.spreadCondition.empty()) {
                continue;
            }

            RE::Actor* applyOnActor = trigger.applyOn == TriggerActor::Source ? sourceActor : targetActor;
            RE::Actor* applyFromActor = trigger.applyFrom == TriggerActor::Source ? sourceActor : targetActor;

            //
            // Ex: ApplyFrom=Source on an unarmed/environmental hit with
            // no source actor -- nothing to cast from, skip.
            //
            // ApplyOnRadius=: the targets come from the radius scan, so only the caster has to exist (a
            // SpellCastNotSelf has no Target, so ApplyOn=Target would be null here).
            if (!applyFromActor || (!applyOnActor && !trigger.hasApplyOnRadius)) {
                continue;
            }

            //
            // Fetched lazily, on the first Spell entry actually
            // encountered below -- a Trigger whose entries are all
            // Potions never needs one at all.
            //
            //
            // SpreadFromCondition=: the actors that already have the
            // Condition pass it on to the hostile actors behind them,
            // among the actors hit by this same cast. Uses the event's own
            // Source (caster) / Target (actor just hit), not ApplyOn/
            // ApplyFrom, and needs no Entries=.
            //
            if (!trigger.spreadCondition.empty() && sourceActor && targetActor) {
                MagicManager::SpreadBehindParams spreadParams;

                if (trigger.hasSpreadRadius) {
                    spreadParams.radius = ConfigUtils::GetNumericValue(trigger.spreadRadius);
                }

                if (trigger.hasSpreadAngle) {
                    spreadParams.angleDegrees = ConfigUtils::GetNumericValue(trigger.spreadAngle);
                }

                if (trigger.hasSpreadWindow) {
                    spreadParams.windowSeconds = ConfigUtils::GetNumericValue(trigger.spreadWindow);
                }

                const float rawStacks =
                    trigger.hasSpreadStacks ? ConfigUtils::GetNumericValue(trigger.spreadStacks) : 1.0f;

                const auto spreadStacks = static_cast<std::uint32_t>((std::max)(1.0f, rawStacks));

                const std::string& conditionName = trigger.spreadCondition;

                MagicManager::SpreadBehind(
                    sourceActor, targetActor, MagicManager::SpreadKeyForName(conditionName), conditionName,
                    spreadParams,
                    [&conditionName](RE::Actor* actor) {
                        return ConditionsManager::HasCondition(actor, conditionName);
                    },
                    [&conditionName, spreadStacks, sourceActor](RE::Actor* actor) {
                        ConditionsManager::Apply(actor, conditionName, spreadStacks, sourceActor);
                    });
            }

            RE::MagicCaster* magicCaster = nullptr;
            bool magicCasterFetchAttempted = false;

            //
            // All entries are cast/consumed in sequence, each one
            // resolving its own Rank (always the strongest -- hit
            // triggers have no concept of "ownership", they're reactive)
            //
            for (const auto* entry : abilityEntries) {
                const auto& resolved = AbilityManager::ResolveRank(*entry, false);

                if (resolved.type == AbilityType::Potion) {
                    //
                    // Potion entries only work when applyFrom resolves
                    // to the player -- AbilityManager::TryConsumeSilently
                    // (and the DrinkPotion call it wraps) has no notion
                    // of "make an arbitrary actor drink a potion" today.
                    //
                    if (applyFromActor != RE::PlayerCharacter::GetSingleton()) {
                        ConfigLog::Get()->warn(
                            "Trigger '{}': entry '{}' is a Potion but the applyFrom actor isn't the player, "
                            "skipping (Potion entries only work for the player for now)",
                            trigger.name, resolved.name);

                        continue;
                    }

                    if (AbilityManager::TryConsumeSilently(resolved, applyFromActor)) {
                        logger::debug("Trigger '{}': consumed '{}' -- applyFrom='{}' ({:08X})", trigger.name,
                                      resolved.name, applyFromActor->GetName() ? applyFromActor->GetName() : "unknown",
                                      applyFromActor->GetFormID());
                    }

                    continue;
                }

                if (resolved.type != AbilityType::Spell) {
                    ConfigLog::Get()->error("Trigger '{}': entry '{}' is not a Spell or Potion, ignoring", trigger.name,
                                            resolved.name);
                    continue;
                }

                auto* form = FormUtils::ResolveForm(resolved);

                auto* spell = form ? form->As<RE::SpellItem>() : nullptr;

                if (!spell) {
                    ConfigLog::Get()->error("Trigger '{}': could not resolve the spell for '{}'", trigger.name,
                                            resolved.name);
                    continue;
                }

                //
                // SpreadFromEffect=: pass the spell from the actors that
                // already have the effect to the ones behind them, among
                // the actors hit by this same cast. Uses the event's own
                // Source (caster) / Target (actor just hit), not
                // ApplyOn/ApplyFrom.
                //
                if (trigger.spreadEffect) {
                    logger::debug("Trigger '{}': spread check, caster {:08X}, hit {:08X}", trigger.name,
                                  sourceActor ? sourceActor->GetFormID() : 0,
                                  targetActor ? targetActor->GetFormID() : 0);

                    if (!sourceActor || !targetActor) {
                        continue;
                    }

                    MagicManager::SpreadBehindParams spreadParams;

                    spreadParams.fromEffect = trigger.spreadEffect;

                    if (trigger.hasSpreadRadius) {
                        spreadParams.radius = ConfigUtils::GetNumericValue(trigger.spreadRadius);
                    }

                    if (trigger.hasSpreadAngle) {
                        spreadParams.angleDegrees = ConfigUtils::GetNumericValue(trigger.spreadAngle);
                    }

                    if (trigger.hasSpreadWindow) {
                        spreadParams.windowSeconds = ConfigUtils::GetNumericValue(trigger.spreadWindow);
                    }

                    const float spreadMagnitude =
                        trigger.hasOverrideMagnitude ? ConfigUtils::GetNumericValue(trigger.overrideMagnitude) : 0.0f;

                    const auto spreadCasts =
                        MagicManager::SpreadSpellBehind(sourceActor, targetActor, spell, spreadParams, spreadMagnitude);

                    if (spreadCasts > 0) {
                        logger::debug("Trigger '{}': spread '{}' to {} actor(s) behind the ones with the effect",
                                      trigger.name, resolved.name, spreadCasts);
                    }

                    continue;
                }

                if (!magicCasterFetchAttempted) {
                    magicCaster = applyFromActor->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant);
                    magicCasterFetchAttempted = true;

                    if (!magicCaster) {
                        ConfigLog::Get()->error(
                            "Trigger '{}': applyFrom actor has no magic caster, skipping its Spell entries",
                            trigger.name);
                    }
                }

                if (!magicCaster) {
                    continue;
                }

                //
                // Deliberately NOT calling AbilityManager::
                // EnsureAvailable() here -- that's for the player-
                // hotkey equip/consume flow (it's hardcoded to
                // PlayerCharacter::GetSingleton() and calls AddSpell(),
                // permanently learning the spell). A Trigger just wants
                // a one-off, reactive application -- CastSpellImmediate
                // below doesn't require the caster to know/own the
                // spell at all, so there's nothing to "ensure".
                //

                // ApplyOn and ApplyFrom are fully independent -- if
                // both resolve to the same actor, it becomes a self-cast
                // (see the header warning about recast/coalescing risk)
                //
                float magnitudeOverride =
                    trigger.hasOverrideMagnitude ? ConfigUtils::GetNumericValue(trigger.overrideMagnitude) : 0.0f;

                //
                // ApplyOnRadius=: cast on every hostile actor around
                // applyFrom instead of on the single applyOn actor.
                //
                if (trigger.hasApplyOnRadius) {
                    const float radius = ConfigUtils::GetNumericValue(trigger.applyOnRadius);

                    const float maxRaw = ConfigUtils::GetNumericValue(trigger.applyOnRadiusMax);
                    const auto maxTargets = maxRaw > 0.0f ? static_cast<std::uint32_t>(maxRaw) : 0u;

                    const auto casts = MagicManager::CastSpellOnHostilesInRadius(applyFromActor, spell, radius,
                                                                                 magnitudeOverride, maxTargets);

                    logger::debug("Trigger '{}': cast '{}' on {} hostile actor(s) within {} units of {:08X}",
                                  trigger.name, resolved.name, casts, radius, applyFromActor->GetFormID());

                    continue;
                }

                logger::debug("Trigger '{}': casting '{}' on {:08X} from {:08X}, magnitude override {}", trigger.name,
                              resolved.name, applyOnActor->GetFormID(), applyFromActor->GetFormID(), magnitudeOverride);

                magicCaster->CastSpellImmediate(spell, false, applyOnActor, 1.0f, false, magnitudeOverride,
                                                applyFromActor);

                logger::debug("Trigger '{}': cast '{}' -- applyFrom='{}' ({:08X}), applyOn ({:08X})", trigger.name,
                              resolved.name, applyFromActor->GetName() ? applyFromActor->GetName() : "unknown",
                              applyFromActor->GetFormID(), applyOnActor->GetFormID());
            }

            //
            // Function: entries run after every ability entry above,
            // in .ini order among themselves -- see ResolvedFunctionCall
            // and ExecuteFunctionCall. Unlike Spell/Potion entries,
            // these don't depend on applyFromActor at all (UpdateGlobal/
            // UpdateDescription act on form-level state); the ones that
            // act on an actor, ApplyCondition/RemoveCondition, use
            // applyOnActor.
            //
            if (!functionEntries.empty()) {
                logger::debug("Trigger '{}': running {} function entr(y/ies), applyOn {:08X}", trigger.name,
                              functionEntries.size(), applyOnActor ? applyOnActor->GetFormID() : 0);
            }

            for (const auto& call : functionEntries) {
                ExecuteFunctionCall(call, applyOnActor, applyFromActor);
            }

            // This Trigger just ran: the ones with TriggerEvent=AfterTrigger(<its name>) run now, same actors.
            RunAfterTriggerFollowers(trigger.name, eventType, eventForm, sourceActor, targetActor);
        }
    }

    void OnCombatHitForTriggers(const CombatManager::CombatHitEvent& event) {
        if (!event.victim) {
            return;
        }
        if (event.victimDead) {
            return;
        }

        //
        // Maps the hit event's attacker/victim onto the Trigger's
        // generic Source/Target roles (Source=attacker, Target=victim).
        //
        TriggerType hitType;
        RE::TESForm* eventForm = nullptr;

        if (event.weaponHit && event.meleeWeapon) {
            hitType = TriggerType::HitWeaponMelee;
            eventForm = event.weapon;
        } else if (event.weaponHit && event.rangedWeapon) {
            hitType = TriggerType::HitWeaponRanged;
            eventForm = event.weapon;
        } else if (event.spell && event.concentrationSpell) {
            hitType = TriggerType::HitMagicConcentration;
            eventForm = event.spell;
        } else if (event.spell && !event.concentrationSpell) {
            hitType = TriggerType::HitMagicNonConcentration;
            eventForm = event.spell;
        } else {
            return;
        }

        currentHitNonHostileSpell = event.spell && !event.hostileSpell;
        currentHitBlocked = event.blocked;
        currentHitTouchSpell = event.touchSpell;

        const ScopedPayload payload(event);

        if (hitType == TriggerType::HitWeaponMelee || hitType == TriggerType::HitWeaponRanged) {
            lastPhysicalHit.attacker = event.attacker ? event.attacker->GetFormID() : 0;
            lastPhysicalHit.victim = event.victim->GetFormID();
            lastPhysicalHit.melee = hitType == TriggerType::HitWeaponMelee;
            lastPhysicalHit.at = std::chrono::steady_clock::now();
        }

        ProcessTriggersForEvent(hitType, eventForm, event.attacker, event.victim);

        //
        // HitWeaponMeleePowerAttack is additive, not exclusive: a
        // trigger listening for plain HitWeaponMelee still fires on
        // power attacks too (dispatched above); this is only for
        // triggers that specifically want power attacks and nothing else.
        //
        if (hitType == TriggerType::HitWeaponMelee && event.powerAttack) {
            ProcessTriggersForEvent(TriggerType::HitWeaponMeleePowerAttack, eventForm, event.attacker, event.victim);
        }

        currentHitNonHostileSpell = false;
        currentHitBlocked = false;
        currentHitTouchSpell = false;
    }

    void OnSpellCastForTriggers(const MagicManager::SpellCastEvent& event) {
        if (!event.caster) {
            return;
        }

        TriggerType castType = event.self ? TriggerType::SpellCastSelf : TriggerType::SpellCastNotSelf;

        //
        // Self-cast: caster and target are the same actor. Otherwise
        // (touch/aimed/target actor/location) the actual target isn't
        // known yet at cast time -- only MagicEffectApply or the Hit
        // event know that -- so TargetHas*/ApplyOn=Target simply won't
        // have an actor to check/cast on for a SpellCastNotSelf.
        //
        RE::Actor* targetActor = event.self ? event.caster : nullptr;

        ProcessTriggersForEvent(castType, event.spell, event.caster, targetActor);
    }

    void OnMagicEffectApplyForTriggers(const MagicManager::MagicEffectApplyEvent& event) {
        if (!event.target) {
            return;
        }

        ProcessTriggersForEvent(TriggerType::MagicEffectApply, event.effect, event.caster, event.target);
    }

    //
    // Everything driven by the engine's active-effect add/remove events:
    //  - CooldownAfterEffect=: binds an armed firing to the effect once it shows up on the target, and starts the
    //    cooldown clock when that effect is removed (the last one, if a firing hit several targets).
    //  - TriggerEvent=MagicEffectStart(X) / MagicEffectEnd(X): the effect actually started / ended on the target.
    //
    void OnActiveEffectForTriggers(const MagicManager::ActiveEffectEvent& event) {
        const bool cooldownWatch = anyCooldownAfterEffect.load(std::memory_order_relaxed);
        const bool startWatch = anyEffectStartTrigger.load(std::memory_order_relaxed);
        const bool endWatch = anyEffectEndTrigger.load(std::memory_order_relaxed);
        const bool counterWatch = anyCounterResetEffect.load(std::memory_order_relaxed);

        if ((!cooldownWatch && !startWatch && !endWatch && !counterWatch) || !event.target) {
            return;
        }

        const std::uint64_t boundID = (static_cast<std::uint64_t>(event.target->GetFormID()) << 16) | event.uniqueID;

        if (!event.applied) {
            RE::EffectSetting* endedEffect = nullptr;
            RE::FormID endedCaster = 0;

            {
                std::lock_guard lock(triggersMutex);

                if (cooldownWatch) {
                    const auto now = std::chrono::steady_clock::now();

                    for (auto& trigger : resolvedTriggers) {
                        if (!trigger.cooldownAfterEffect) {
                            continue;
                        }

                        for (auto& [key, run] : trigger.cooldownRuns) {
                            if (!run.armed || run.boundEffects.erase(boundID) == 0 || !run.boundEffects.empty()) {
                                continue;
                            }

                            run.armed = false;
                            CooldownClock(trigger, key) = now;

                            logger::debug("Trigger '{}': effect ended on {:08X}, cooldown started", trigger.name,
                                          event.target->GetFormID());
                        }
                    }
                }

                if (auto it = trackedEndEffects.find(boundID); it != trackedEndEffects.end()) {
                    endedEffect = it->second.effect;
                    endedCaster = it->second.caster;
                    trackedEndEffects.erase(it);

                    if (counterWatch) {
                        for (auto& trigger : resolvedTriggers) {
                            if (trigger.counterResetEffect == endedEffect) {
                                ResetTriggerCounters(trigger, event.target, true);
                            }
                        }
                    }
                }
            }

            if (endedEffect) {
                RE::Actor* caster = event.caster;

                if (!caster && endedCaster) {
                    caster = RE::TESForm::LookupByID<RE::Actor>(endedCaster);
                }

                ProcessTriggersForEvent(TriggerType::MagicEffectEnd, endedEffect, caster, event.target);
            }

            return;
        }

        auto* activeEffect = MagicManager::FindActiveEffect(event.target, event.uniqueID);
        auto* baseEffect = activeEffect ? activeEffect->GetBaseObject() : nullptr;

        if (!baseEffect) {
            return;
        }

        auto casterRef = activeEffect->GetCasterActor();
        RE::Actor* caster = event.caster ? event.caster : casterRef.get();

        {
            std::lock_guard lock(triggersMutex);

            if (cooldownWatch) {
                for (auto& trigger : resolvedTriggers) {
                    if (!trigger.cooldownAfterEffect || trigger.cooldownAfterEffect != baseEffect) {
                        continue;
                    }

                    const std::uint64_t key = CooldownKey(trigger, caster, event.target);
                    auto it = trigger.cooldownRuns.find(key);

                    if (it == trigger.cooldownRuns.end() || !it->second.armed) {
                        continue;
                    }

                    it->second.boundEffects.insert(boundID);

                    logger::debug("Trigger '{}': effect applied on {:08X}, cooldown waits for its end", trigger.name,
                                  event.target->GetFormID());
                }
            }

            if (counterWatch) {
                for (auto& trigger : resolvedTriggers) {
                    if (trigger.counterResetEffect == baseEffect) {
                        ResetTriggerCounters(trigger, event.target);
                    }
                }
            }

            if (endWatch || counterWatch) {
                const bool wanted =
                    std::any_of(resolvedTriggers.begin(), resolvedTriggers.end(), [&](const ResolvedTrigger& trigger) {
                        return (endWatch && TriggerAcceptsEvent(trigger, TriggerType::MagicEffectEnd, baseEffect)) ||
                               trigger.counterResetEffect == baseEffect;
                    });

                if (wanted) {
                    // Effects that never report their removal (unloaded actors...) would pile up: start over.
                    if (trackedEndEffects.size() > 4096) {
                        trackedEndEffects.clear();
                    }

                    trackedEndEffects[boundID] = {baseEffect, caster ? caster->GetFormID() : 0};
                }
            }
        }

        if (startWatch) {
            ScopedActiveEffect scope(activeEffect);

            ProcessTriggersForEvent(TriggerType::MagicEffectStart, baseEffect, caster, event.target);
        }
    }

    // True if some Trigger needs to know when 'effect' ends (MagicEffectEnd or CounterResetOnEffect=). Caller holds
    // triggersMutex.
    bool WantsEffectEnd(RE::EffectSetting* effect) {
        return std::any_of(resolvedTriggers.begin(), resolvedTriggers.end(), [&](const ResolvedTrigger& trigger) {
            return TriggerAcceptsEvent(trigger, TriggerType::MagicEffectEnd, effect) ||
                   trigger.counterResetEffect == effect;
        });
    }

    // Registers the watched effects that are ALREADY active on 'actor' (see TriggerManager::RebuildTrackedEffects).
    void TrackActorEffects(RE::Actor* actor) {
        auto* magicTarget = actor ? actor->AsMagicTarget() : nullptr;
        auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        if (!effects) {
            return;
        }

        std::lock_guard lock(triggersMutex);

        for (auto* activeEffect : *effects) {
            auto* baseEffect = activeEffect ? activeEffect->GetBaseObject() : nullptr;

            if (!baseEffect || !WantsEffectEnd(baseEffect)) {
                continue;
            }

            auto casterRef = activeEffect->GetCasterActor();

            const std::uint64_t boundID =
                (static_cast<std::uint64_t>(actor->GetFormID()) << 16) | activeEffect->usUniqueID;

            trackedEndEffects[boundID] = {baseEffect, casterRef ? casterRef->GetFormID() : 0};
        }
    }

    // Actors that load into the world after the game was loaded can come with watched effects already running.
    class ActorLoadedSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
            if (event && event->loaded &&
                (anyEffectEndTrigger.load(std::memory_order_relaxed) ||
                 anyCounterResetEffect.load(std::memory_order_relaxed))) {
                if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(event->formID)) {
                    TrackActorEffects(actor);
                }
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    ActorLoadedSink g_actorLoadedSink;

    //
    // Maps CombatManager::CombatStateEvent's transition onto the
    // shared TriggerType vocabulary -- Source=actor (whose state
    // changed), Target=target (their associated combat target, may be
    // null, ex. on ExitedCombat). No eventForm (these four have no
    // concrete form behind them), same as DrinkPotion. Unchanged
    // transitions (including the "no previous state yet" case) don't
    // correspond to any of the four TriggerTypes, so they're simply
    // not dispatched.
    //
    void OnCombatStateForTriggers(const CombatManager::CombatStateEvent& event) {
        TriggerType eventType;

        switch (event.transition) {
            case CombatManager::CombatStateTransition::EnteredCombat:
                eventType = TriggerType::EnteredCombat;
                break;
            case CombatManager::CombatStateTransition::ExitedCombat:
                eventType = TriggerType::ExitedCombat;
                break;
            case CombatManager::CombatStateTransition::EnteredSearching:
                eventType = TriggerType::EnteredSearching;
                break;
            case CombatManager::CombatStateTransition::ExitedSearching:
                eventType = TriggerType::ExitedSearching;
                break;
            case CombatManager::CombatStateTransition::Unchanged:
                //
                // CombatManager marks the FIRST event it ever sees for an actor in
                // the session (no history yet) as Unchanged, on purpose, so a save
                // load doesn't fake a transition. For Triggers that swallowed the
                // actor's first fight after loading. If that first event already
                // says "Combat", it really is the actor entering combat (the game
                // sends no event on load for actors that were already fighting),
                // so Triggers treat it as EnteredCombat. Other Unchanged events
                // (redundant ones) stay ignored.
                //
                if (!event.hadPreviousState && event.newState == RE::ACTOR_COMBAT_STATE::kCombat) {
                    eventType = TriggerType::EnteredCombat;
                    break;
                }

                return;
            default:
                return;
        }

        ProcessTriggersForEvent(eventType, nullptr, event.actor, event.target);
    }

    void OnActorKilledForTriggers(const CombatManager::DeathEvent& event) {
        ProcessTriggersForEvent(TriggerType::ActorKilled, nullptr, event.killer, event.victim);
    }

    void OnDialogueForTriggers(const DialogueManager::TopicInfoEvent& event) {
        if (!event.speaker || !event.topicInfo) {
            return;
        }

        const TriggerType type = event.type == DialogueManager::TopicEventType::kTopicBegin ? TriggerType::DialogueStart
                                                                                            : TriggerType::DialogueEnd;

        // Target: the other side of the conversation. NPC speaking -> the player; player speaking -> the NPC.
        RE::Actor* target = RE::PlayerCharacter::GetSingleton();

        if (event.isPlayerSpeaker) {
            target = nullptr;

            if (auto* topicManager = RE::MenuTopicManager::GetSingleton()) {
                if (auto ref = topicManager->speaker.get()) {
                    target = ref->As<RE::Actor>();
                }
            }
        }

        ProcessTriggersForEvent(type, event.topicInfo, event.speaker, target);
    }

    void OnDrinkPotionForTriggers(const AlchemyManager::DrinkPotionEvent& event) {
        if (!event.actor) {
            return;
        }

        const ScopedPayload payload(event);
        //
        // DrinkPotion has no Target role -- only Source (the actor who
        // drank it). ApplyOn/ApplyFrom=Target would have nothing to
        // resolve to for a trigger listening to this event.
        //
        ProcessTriggersForEvent(TriggerType::DrinkPotion, event.potion, event.actor, nullptr);
    }

    void OnDrinkPotionEarlyForTriggers(const AlchemyManager::DrinkPotionEvent& event) {
        if (!event.actor) {
            return;
        }

        const ScopedPayload payload(event);

        ProcessTriggersForEvent(TriggerType::DrinkPotionEarly, event.potion, event.actor, nullptr);
    }

    void OnPoisonDamageForTriggers(const AlchemyManager::PoisonDamageEvent& event) {
        if (!event.victim) {
            return;
        }

        const ScopedPayload payload(event);

        ProcessTriggersForEvent(TriggerType::Poisoned, event.source, event.attacker, event.victim);
    }

    // From AVManager: a Health hit from another actor that an immunity (ex: Quen) blocked. A magic effect behind it
    // -> DamageBlockedMagic; otherwise a physical delta is matched with the weapon hit that just happened (same
    // attacker and victim, a moment ago) to tell melee from ranged. Anything else (scripts, traps...) is ignored.
    void OnBlockedDamageForTriggers(const AVManager::BlockedDamageEvent& event) {
        if (!event.attacker || !event.victim || event.blockedDamage <= 0.0f) {
            return;
        }

        TriggerType type;
        RE::TESForm* form = nullptr;

        if (event.effect) {
            type = TriggerType::DamageBlockedMagic;
            form = const_cast<RE::EffectSetting*>(event.effect);
        } else if (event.type == ImmunityManager::DamageType::Physical) {
            constexpr auto maxHitAge = std::chrono::milliseconds(250);

            if (lastPhysicalHit.attacker != event.attacker->GetFormID() ||
                lastPhysicalHit.victim != event.victim->GetFormID() ||
                std::chrono::steady_clock::now() - lastPhysicalHit.at > maxHitAge) {
                return;
            }

            type = lastPhysicalHit.melee ? TriggerType::DamageBlockedMelee : TriggerType::DamageBlockedRanged;
        } else {
            return;
        }

        const ScopedPayload payload(event.blockedDamage);

        ProcessTriggersForEvent(type, form, event.attacker, event.victim);
    }

    void OnItemCraftedForTriggers(const ObjectManager::ItemCraftedEvent& event) {
        if (!event.craftedItem) {
            return;
        }

        ProcessTriggersForEvent(TriggerType::ItemCrafted, event.craftedItem, RE::PlayerCharacter::GetSingleton(),
                                nullptr);
    }

    //
    // Resolves one raw "A,B"/"A+B" group token into a ResolvedConditionTerm
    // -- either "Global:Name[==/!=Value]" (bare "Global:Name" defaults
    // to ==1, same "truthy" convention Papyrus globals normally use)
    // or "Type:EditorID" where Type is Keyword/Race/MagicEffect.
    // Returns false (and logs why) if the token doesn't match either
    // shape, or matches one but fails to resolve.
    //
    bool ResolveFormTerm(const std::string& rawToken, const std::string& triggerName, ResolvedConditionTerm& outTerm) {
        constexpr std::string_view globalPrefix = "Global:";

        if (rawToken.rfind(globalPrefix, 0) == 0) {
            std::string rest = rawToken.substr(globalPrefix.size());

            auto eqPos = rest.find("==");
            auto neqPos = rest.find("!=");

            std::string editorID = rest;
            std::string valueStr = "1";

            if (eqPos != std::string::npos) {
                editorID = rest.substr(0, eqPos);
                valueStr = rest.substr(eqPos + 2);
            } else if (neqPos != std::string::npos) {
                editorID = rest.substr(0, neqPos);
                valueStr = rest.substr(neqPos + 2);
                outTerm.notEqual = true;
            }

            ConfigUtils::Trim(editorID);
            ConfigUtils::Trim(valueStr);

            outTerm.global = FormUtils::LookupRef<RE::TESGlobal>(editorID);

            if (!outTerm.global) {
                ConfigLog::Get()->error("Trigger '{}': could not resolve Global in '{}'", triggerName, rawToken);
                return false;
            }

            try {
                outTerm.compareValue = std::stof(valueStr);
            } catch (...) {
                outTerm.compareValue = 1.0f;
            }

            return true;
        }

        auto colonPos = rawToken.find(':');

        if (colonPos == std::string::npos) {
            ConfigLog::Get()->error(
                "Trigger '{}': HasForm entry '{}' is missing a type prefix "
                "(Keyword:/Race:/MagicEffect:/MagicEffectKeyword:/Armor:/BodyArmor:/State:/Perk:/Mesh:/Value:/Global:)",
                triggerName, rawToken);
            return false;
        }

        std::string typeStr = rawToken.substr(0, colonPos);
        std::string editorID = rawToken.substr(colonPos + 1);

        ConfigUtils::Trim(typeStr);
        ConfigUtils::Trim(editorID);

        if (typeStr == "Keyword") {
            outTerm.kind = ConditionTermKind::Keyword;
            outTerm.form = FormUtils::LookupRef<RE::BGSKeyword>(editorID);
        } else if (typeStr == "Race") {
            outTerm.kind = ConditionTermKind::Race;
            outTerm.form = FormUtils::LookupRef<RE::TESRace>(editorID);
        } else if (typeStr == "MagicEffect") {
            outTerm.kind = ConditionTermKind::MagicEffect;
            outTerm.form = FormUtils::LookupRef<RE::EffectSetting>(editorID);
        } else if (typeStr == "Armor") {
            outTerm.kind = ConditionTermKind::Armor;
            outTerm.form = FormUtils::LookupRef<RE::TESObjectARMO>(editorID);
        } else if (typeStr == "MagicEffectKeyword") {
            outTerm.kind = ConditionTermKind::MagicEffectKeyword;
            outTerm.form = FormUtils::LookupRef<RE::BGSKeyword>(editorID);
        } else if (typeStr == "Perk") {
            outTerm.kind = ConditionTermKind::Perk;
            outTerm.form = FormUtils::LookupRef<RE::BGSPerk>(editorID);
        } else if (typeStr == "BodyArmor") {
            // no form behind it: the "EditorID" part is Light/Heavy/Clothing/None
            std::string wanted = editorID;

            std::transform(wanted.begin(), wanted.end(), wanted.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            outTerm.kind = ConditionTermKind::BodyArmor;

            if (wanted == "light") {
                outTerm.bodyArmor = BodyArmorClass::Light;
            } else if (wanted == "heavy") {
                outTerm.bodyArmor = BodyArmorClass::Heavy;
            } else if (wanted == "clothing") {
                outTerm.bodyArmor = BodyArmorClass::Clothing;
            } else if (wanted == "none") {
                outTerm.bodyArmor = BodyArmorClass::None;
            } else {
                ConfigLog::Get()->error("Trigger '{}': BodyArmor condition '{}' must be Light, Heavy, Clothing or None",
                                        triggerName, rawToken);
                return false;
            }

            return true;
        } else if (typeStr == "State") {
            // no form behind it: the "EditorID" part is Staggered/KnockedDown/GettingUp/Ragdolled
            std::string wanted = editorID;

            std::transform(wanted.begin(), wanted.end(), wanted.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            outTerm.kind = ConditionTermKind::State;

            if (wanted == "staggered") {
                outTerm.actorState = ActorStateKind::Staggered;
            } else if (wanted == "knockeddown") {
                outTerm.actorState = ActorStateKind::KnockedDown;
            } else if (wanted == "gettingup") {
                outTerm.actorState = ActorStateKind::GettingUp;
            } else if (wanted == "ragdolled") {
                outTerm.actorState = ActorStateKind::Ragdolled;
            } else if (wanted == "sneaking") {
                outTerm.actorState = ActorStateKind::Sneaking;
            } else if (wanted == "killmove") {
                outTerm.actorState = ActorStateKind::Killmove;
            } else if (wanted == "powerattacking") {
                outTerm.actorState = ActorStateKind::PowerAttacking;
            } else if (wanted == "combat") {
                outTerm.actorState = ActorStateKind::Combat;
            } else if (wanted == "weapondrawn") {
                outTerm.actorState = ActorStateKind::WeaponDrawn;
            } else {
                ConfigLog::Get()->error(
                    "Trigger '{}': State condition '{}' must be Staggered, KnockedDown, GettingUp, Ragdolled, "
                    "Sneaking, Killmove, PowerAttacking, Combat or WeaponDrawn",
                    triggerName, rawToken);
                return false;
            }

            return true;
        } else if (typeStr == "Value") {
            // no form behind it: the whole token is "Value:Name(Threshold)" (threshold literal, "Global:Name" or a "%")
            outTerm.kind = ConditionTermKind::AWAValue;

            if (!ConfigUtils::ParseValueCondition(rawToken, "Value", outTerm.valueCondition)) {
                ConfigLog::Get()->error("Trigger '{}': invalid Value condition '{}' (expected Value:Name(Threshold))",
                                        triggerName, rawToken);
                return false;
            }

            ConfigUtils::ResolveNumericValue(outTerm.valueCondition.threshold);

            return true;
        } else if (typeStr == "Mesh") {
            // no form behind it: the "EditorID" part is a NIF path
            outTerm.kind = ConditionTermKind::Mesh;
            outTerm.mesh = NormalizeMeshPath(editorID);

            if (outTerm.mesh.empty()) {
                ConfigLog::Get()->error("Trigger '{}': Mesh condition '{}' has an empty path", triggerName, rawToken);
                return false;
            }

            return true;

        } else if (typeStr == "Actor") {
            outTerm.kind = ConditionTermKind::Actor;
            outTerm.form = FormUtils::LookupRef<RE::TESNPC>(editorID);

        } else {
            ConfigLog::Get()->error(
                "Trigger '{}': unknown HasForm type '{}' (expected "
                "Keyword/Race/MagicEffect/MagicEffectKeyword/Armor/BodyArmor/State/Perk/Mesh/Value/Global)",
                triggerName, typeStr);
            return false;
        }

        if (!outTerm.form) {
            ConfigLog::Get()->error("Trigger '{}': could not resolve {} with EditorID '{}'", triggerName, typeStr,
                                    editorID);
            return false;
        }

        return true;
    }

    //
    // Resolves a HasForm= "A,B"/"A+B" group expression's raw string
    // tokens into ResolvedConditionTerms. A single unresolvable token
    // discards its whole AND-group, same as before this feature -- one
    // bad entry shouldn't silently narrow a filter instead of failing loudly.
    //
    std::vector<std::vector<ResolvedConditionTerm>> ResolveFormGroups(
        const std::vector<std::vector<std::string>>& groups, const std::string& triggerName) {
        std::vector<std::vector<ResolvedConditionTerm>> resolved;

        for (const auto& andGroup : groups) {
            std::vector<ResolvedConditionTerm> resolvedGroup;
            bool ok = true;

            for (const auto& rawToken : andGroup) {
                ResolvedConditionTerm term;

                if (!ResolveFormTerm(rawToken, triggerName, term)) {
                    ok = false;
                    break;
                }

                resolvedGroup.push_back(term);
            }

            if (ok) {
                resolved.push_back(resolvedGroup);
            }
        }

        return resolved;
    }

    //
    // Resolves one side's (Source or Target) Has*/HasNot* EditorID
    // groups into actual form pointers. Returns false (and logs why)
    // if any of the configured AND/OR filter types end up fully
    // unresolvable -- callers should skip the whole trigger in that
    // case, same as a trigger that fails to resolve its Entries.
    // The Has*Value= groups themselves are copied straight from
    // config, but each entry's threshold is a NumericValue now -- its
    // Global (if any) is resolved once here via ResolveThresholds.
    //
    void ResolveThresholds(std::vector<std::vector<ValueCondition>>& groups) {
        for (auto& group : groups) {
            for (auto& condition : group) {
                ConfigUtils::ResolveNumericValue(condition.threshold);
            }
        }
    }

    // Load-time check of HasVanillaValue=: every ActorValue name must exist, and a "%" threshold is only valid on
    // Health/Magicka/Stamina (see ActorMeetsOneVanillaValueCondition). Reported once here, in the .ini log, instead of
    // on every event; returns false so the caller ignores the whole trigger, like any other unresolvable condition
    // (dropping just the bad condition would silently turn an AND group into a weaker one, or into "no filter").
    bool ValidateVanillaValueConditions(const std::vector<std::vector<ValueCondition>>& groups,
                                        const std::string& triggerName, const char* roleLabel) {
        auto* avList = RE::ActorValueList::GetSingleton();

        if (!avList) {
            return true;  // can't validate yet; the runtime check stays silent
        }

        bool ok = true;

        for (const auto& group : groups) {
            for (const auto& condition : group) {
                auto av = avList->LookupActorValueByName(condition.valueName.c_str());

                if (av == RE::ActorValue::kNone) {
                    ConfigLog::Get()->error("Trigger '{}': {}HasVanillaValue references unknown ActorValue '{}'",
                                            triggerName, roleLabel, condition.valueName);
                    ok = false;
                    continue;
                }

                if (condition.isPercent && av != RE::ActorValue::kHealth && av != RE::ActorValue::kMagicka &&
                    av != RE::ActorValue::kStamina) {
                    ConfigLog::Get()->error(
                        "Trigger '{}': {}HasVanillaValue: a '%' threshold on '{}' isn't supported (only "
                        "Health/Magicka/Stamina have a well-defined max)",
                        triggerName, roleLabel, condition.valueName);
                    ok = false;
                }
            }
        }

        return ok;
    }

    bool ResolveActorConditions(TriggerActorConditions& config, const std::string& triggerName, const char* roleLabel,
                                ResolvedActorConditions& outConditions) {
        outConditions.hasMinLevel = config.hasMinLevel;
        ConfigUtils::ResolveNumericValue(config.minLevel);
        outConditions.minLevel = config.minLevel;
        outConditions.skillLevelConditions = config.skillLevelConditions;
        outConditions.vanillaValueConditions = config.vanillaValueConditions;

        ResolveThresholds(outConditions.skillLevelConditions);
        ResolveThresholds(outConditions.vanillaValueConditions);
        if (!ValidateVanillaValueConditions(outConditions.vanillaValueConditions, triggerName, roleLabel)) {
            ConfigLog::Get()->error("Trigger '{}': invalid {}HasVanillaValue, ignoring the trigger", triggerName,
                                    roleLabel);
            return false;
        }

        outConditions.shouldBeBlocking = config.shouldBeBlocking;
        outConditions.shouldNotBeBlocking = config.shouldNotBeBlocking;

        outConditions.notFormGroups = ResolveFormGroups(config.notFormNames, triggerName);

        outConditions.formGroups = ResolveFormGroups(config.formGroups, triggerName);

        if (!config.formGroups.empty() && outConditions.formGroups.empty()) {
            ConfigLog::Get()->error("Trigger '{}': all {}HasForm groups failed to resolve, ignoring the trigger",
                                    triggerName, roleLabel);
            return false;
        }

        return true;
    }

}  // namespace

TriggerManager::ActorFilter TriggerManager::BuildActorFilter(TriggerActorConditions& config,
                                                             const std::string& ownerName, const char* roleLabel) {
    auto resolved = std::make_shared<ResolvedActorConditions>();

    if (!ResolveActorConditions(config, ownerName, roleLabel, *resolved)) {
        return nullptr;
    }

    return resolved;
}

bool TriggerManager::ActorMatchesFilter(RE::Actor* actor, const ActorFilter& filter) {
    if (!filter) {
        return true;
    }

    return ActorMatchesConditions(actor, *static_cast<const ResolvedActorConditions*>(filter.get()));
}

void TriggerManager::InstallTriggers() {
    static bool installed = false;

    if (installed) {
        logger::warn("Triggers already installed!");
        return;
    }

    installed = true;

    ResolveTriggers();
    InstallTriggerListeners();
}

// The rebuildable half of InstallTriggers(): rebuilds resolvedTriggers from ConfigManager::GetMutableTriggers().
// Safe to call repeatedly (ex: a .ini hot-reload): unlike InstallTriggerListeners() below, it touches no engine-level
// registration, just our own data.
void TriggerManager::ResolveTriggers() {
    std::vector<ResolvedTrigger> newTriggers;

    // SwapProjectile= rules are owned by the Triggers: rebuilt from scratch on every (re)resolve.
    MagicManager::ClearProjectileSwaps();

    // IgnoreResistance= and SwapHitShader= rules too.
    MagicManager::ClearResistanceIgnores();
    MagicManager::ClearHitShaderSwaps();

    // Function:SwapDescription variants are owned by the Triggers too.
    MagicManager::ClearDescriptionVariants();

    MagicManager::ClearEffectScales();

    for (auto& config : ConfigManager::GetMutableTriggers()) {
        //
        // Unlike the other filters, TriggerEvent= has no "empty means
        // no filter" fallback -- a trigger with no event source can
        // never fire, so we refuse to install it instead of silently
        // defaulting to weapon hits like before.
        //
        if (config.triggerEvents.empty()) {
            ConfigLog::Get()->error("Trigger '{}': TriggerEvent= cannot be empty, ignoring the trigger", config.name);
            continue;
        }

        ResolvedTrigger resolved;

        resolved.name = config.name;
        resolved.applyOn = config.applyOn;
        resolved.applyFrom = config.applyFrom;
        resolved.hasCounter = config.hasCounter;
        resolved.counterMode = config.counterMode;

        //
        // counter/chance/overrideMagnitude are each a NumericValue now
        // -- resolve the Global once here (same timing as every other
        // EditorID resolution) and keep the whole NumericValue around
        // on ResolvedTrigger, since counter/chance are meant to be
        // re-read live on every check (see PassesCounter/PassesChance)
        // rather than snapshotted once.
        //
        ConfigUtils::ResolveNumericValue(config.counter);
        resolved.counter = config.counter;

        ConfigUtils::ResolveNumericValue(config.chance);
        resolved.chance = config.chance;

        if (!config.chance.globalEditorID.empty() && !config.chance.resolvedGlobal) {
            ConfigLog::Get()->warn(
                "Trigger '{}': could not resolve Global '{}' for Chance=, falling back to the literal value",
                config.name, config.chance.globalEditorID);
        }

        resolved.hasChanceIncrease = config.hasChanceIncrease;
        ConfigUtils::ResolveNumericValue(config.chanceIncrease);
        resolved.chanceIncrease = config.chanceIncrease;
        resolved.chanceScope = config.chanceScope;

        if (config.hasChanceIncrease && !config.chanceIncrease.globalEditorID.empty() &&
            !config.chanceIncrease.resolvedGlobal) {
            ConfigLog::Get()->warn(
                "Trigger '{}': could not resolve Global '{}' for ChanceIncrease=, falling back to the literal value",
                config.name, config.chanceIncrease.globalEditorID);
        }

        if (!config.chanceDisplayGlobal.empty()) {
            if (!config.hasChanceIncrease) {
                ConfigLog::Get()->warn("Trigger '{}': ChanceDisplayGlobal= needs ChanceIncrease=, ignoring it",
                                       config.name);
            } else {
                resolved.chanceDisplayGlobal = FormUtils::LookupRef<RE::TESGlobal>(config.chanceDisplayGlobal);

                if (!resolved.chanceDisplayGlobal) {
                    ConfigLog::Get()->warn("Trigger '{}': ChanceDisplayGlobal '{}' not found, ignoring it", config.name,
                                           config.chanceDisplayGlobal);
                }
            }
        }

        resolved.hasOverrideMagnitude = config.hasOverrideMagnitude;
        ConfigUtils::ResolveNumericValue(config.overrideMagnitude);
        resolved.overrideMagnitude = config.overrideMagnitude;

        ConfigUtils::ResolveNumericValue(config.cooldown);
        resolved.cooldown = config.cooldown;

        ConfigUtils::ResolveNumericValue(config.delay);
        resolved.delay = config.delay;
        resolved.afterTriggerEvents = config.afterTriggerEvents;
        resolved.cooldownMode = config.cooldownMode;
        resolved.hostileHitsOnly = config.hostileHitsOnly;
        resolved.ignoreBlockedHits = config.ignoreBlockedHits;
        resolved.ignoreTouchSpells = config.ignoreTouchSpells;

        if (!config.cooldownAfterEffect.empty()) {
            resolved.cooldownAfterEffect = FormUtils::LookupRef<RE::EffectSetting>(config.cooldownAfterEffect);

            if (!resolved.cooldownAfterEffect) {
                ConfigLog::Get()->error("Trigger '{}': CooldownAfterEffect '{}' not found, ignoring the trigger",
                                        config.name, config.cooldownAfterEffect);
                continue;
            }
        }

        if (!config.counterResetEffect.empty()) {
            resolved.counterResetEffect = FormUtils::LookupRef<RE::EffectSetting>(config.counterResetEffect);

            if (!resolved.counterResetEffect) {
                ConfigLog::Get()->error("Trigger '{}': CounterResetOnEffect '{}' not found, ignoring the trigger",
                                        config.name, config.counterResetEffect);
                continue;
            }
        }

        for (const auto& effectName : config.magnitudeEffects) {
            auto* effect = FormUtils::LookupRef<RE::EffectSetting>(effectName);

            if (!effect) {
                ConfigLog::Get()->error("Trigger '{}': MagnitudeEffect '{}' not found, ignoring the trigger",
                                        config.name, effectName);
                continue;
            }

            resolved.magnitudeEffects.push_back(effect);
        }

        resolved.magnitudeActor = config.magnitudeActor;
        resolved.chanceFromMagnitude = config.chanceFromMagnitude;

        if (config.chanceFromMagnitude && resolved.magnitudeEffects.empty()) {
            ConfigLog::Get()->warn(
                "Trigger '{}': Chance=EffectMagnitude needs a MagnitudeEffect=, the chance will be 0", config.name);
        }

        resolved.hasApplyOnRadius = config.hasApplyOnRadius;
        ConfigUtils::ResolveNumericValue(config.applyOnRadius);
        resolved.applyOnRadius = config.applyOnRadius;
        ConfigUtils::ResolveNumericValue(config.applyOnRadiusMax);
        resolved.applyOnRadiusMax = config.applyOnRadiusMax;

        //
        // SpreadFromEffect=: an unresolvable effect would silently turn
        // the trigger into a plain cast on ApplyOn, so refuse the whole
        // trigger instead.
        //
        resolved.hasSpreadRadius = config.hasSpreadRadius;
        ConfigUtils::ResolveNumericValue(config.spreadRadius);
        resolved.spreadRadius = config.spreadRadius;

        resolved.hasSpreadAngle = config.hasSpreadAngle;
        ConfigUtils::ResolveNumericValue(config.spreadAngle);
        resolved.spreadAngle = config.spreadAngle;

        resolved.hasSpreadWindow = config.hasSpreadWindow;
        ConfigUtils::ResolveNumericValue(config.spreadWindow);
        resolved.spreadWindow = config.spreadWindow;

        resolved.spreadCondition = config.spreadFromCondition;

        if (resolved.spreadCondition.size() > 10 &&
            std::equal(resolved.spreadCondition.begin(), resolved.spreadCondition.begin() + 10,
                       "Condition:", [](char a, char b) { return std::tolower(a) == std::tolower(b); })) {
            resolved.spreadCondition = resolved.spreadCondition.substr(10);
        }

        resolved.hasSpreadStacks = config.hasSpreadStacks;
        ConfigUtils::ResolveNumericValue(config.spreadStacks);
        resolved.spreadStacks = config.spreadStacks;

        if (!config.spreadFromEffect.empty()) {
            resolved.spreadEffect = FormUtils::LookupRef<RE::EffectSetting>(config.spreadFromEffect);

            if (!resolved.spreadEffect) {
                ConfigLog::Get()->error("Trigger '{}': SpreadFromEffect '{}' not found, ignoring the trigger",
                                        config.name, config.spreadFromEffect);
                continue;
            }
        }

        for (const auto& filter : config.triggerEvents) {
            ResolvedTriggerEventFilter resolvedFilter;
            resolvedFilter.type = filter.type;

            // AfterTrigger(Name[,Name2]): Trigger names, not forms. An optional "Trigger:" prefix is accepted.
            if (filter.type == TriggerType::AfterTrigger) {
                for (auto name : filter.formEditorIDs) {
                    ConfigUtils::Trim(name);

                    constexpr std::string_view prefix = "Trigger:";

                    if (name.size() > prefix.size() &&
                        std::equal(prefix.begin(), prefix.end(), name.begin(),
                                   [](char a, char b) { return std::tolower(a) == std::tolower(b); })) {
                        name = name.substr(prefix.size());
                    }

                    if (!name.empty()) {
                        resolvedFilter.triggerNames.push_back(name);
                    }
                }

                if (resolvedFilter.triggerNames.empty()) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': TriggerEvent=AfterTrigger needs the name of the Trigger it follows, ignoring "
                        "that entry",
                        config.name);
                    continue;
                }

                resolved.triggerEvents.push_back(resolvedFilter);
                continue;
            }

            //
            // Each entry is classified by its own form type -- tried as
            // Keyword and Magic Effect first (both are narrow,
            // unambiguous form types), falling back to "any form" last
            // (covers weapons, spells, etc., same as before this
            // feature). This lets a single list freely mix specific
            // forms with Keywords (ex: "IronSword,Keyword01").
            //
            for (const auto& editorID : filter.formEditorIDs) {
                if (filter.type == TriggerType::DialogueStart || filter.type == TriggerType::DialogueEnd) {
                    std::string plugin;
                    RE::FormID localID = 0;
                    RE::FormID fullID = 0;

                    if (ConfigUtils::ParsePluginFormRef(editorID, plugin, localID)) {
                        if (auto id = RE::TESDataHandler::GetSingleton()->LookupFormID(localID, plugin)) {
                            fullID = id;
                        }
                    } else if (auto* dialogueForm = FormUtils::LookupRef<RE::TESForm>(editorID)) {
                        fullID = dialogueForm->GetFormID();
                    }

                    if (!fullID) {
                        ConfigLog::Get()->warn(
                            "Trigger '{}': could not resolve dialogue form '{}' (plugin not loaded or wrong name?), "
                            "ignoring that entry",
                            config.name, editorID);
                        continue;
                    }

                    resolvedFilter.dialogueIDs.push_back(fullID);
                    continue;
                }

                if (auto* keyword = FormUtils::LookupRef<RE::BGSKeyword>(editorID)) {
                    resolvedFilter.keywords.push_back(keyword);
                    continue;
                }

                if (auto* effect = FormUtils::LookupRef<RE::EffectSetting>(editorID)) {
                    resolvedFilter.magicEffects.push_back(effect);
                    continue;
                }

                auto* form = FormUtils::LookupRef<RE::TESForm>(editorID);

                if (!form) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': could not resolve form '{}' for a TriggerEvent filter, ignoring that entry",
                        config.name, editorID);
                    continue;
                }

                resolvedFilter.forms.push_back(form);
            }

            if (!filter.formEditorIDs.empty() && resolvedFilter.forms.empty() && resolvedFilter.keywords.empty() &&
                resolvedFilter.magicEffects.empty() && resolvedFilter.dialogueIDs.empty()) {
                ConfigLog::Get()->warn(
                    "Trigger '{}': every entry in a TriggerEvent filter failed to resolve, ignoring it", config.name);
                continue;
            }

            resolved.triggerEvents.push_back(resolvedFilter);
        }

        //
        // Unlike the other filters, TriggerEvent= has no "empty means
        // no filter" fallback -- a trigger with no event source can
        // never fire, so we refuse to install it instead of silently
        // defaulting to weapon hits like before. This also catches the
        // case where every entry above failed to resolve its form filter.
        //
        if (resolved.triggerEvents.empty()) {
            ConfigLog::Get()->error("Trigger '{}': TriggerEvent= cannot be empty, ignoring the trigger", config.name);
            continue;
        }

        //
        // Same resolution for both branches (success/fail) -- an
        // AbilityReference either resolves to a Spell or Potion
        // AbilityInputConfig, or gets logged and dropped, same as
        // before EntriesFail= existed.
        //
        auto resolveAbilityEntries = [&config](const std::vector<AbilityReference>& refs,
                                               std::vector<const AbilityInputConfig*>& outEntries) {
            for (const auto& ref : refs) {
                std::string entryName = FormUtils::ResolveReferenceName(ref);

                auto* ability = ConfigManager::GetAbilityInput(entryName);

                if (!ability) {
                    ConfigLog::Get()->warn("Trigger '{}' references unknown ability '{}:{}'", config.name, ref.type,
                                           ref.editorID);
                    continue;
                }

                //
                // A Trigger's entries either get cast (Spell) or drunk
                // (Potion, player-only -- see AbilityManager::
                // TryConsumeSilently and the entry-firing loop below).
                //
                if (ability->type != AbilityType::Spell && ability->type != AbilityType::Potion) {
                    ConfigLog::Get()->warn(
                        "Trigger '{}': entry '{}:{}' resolves to a type Triggers can't use, ignoring it (only "
                        "Spell and Potion are supported)",
                        config.name, ref.type, ref.editorID);
                    continue;
                }

                outEntries.push_back(ability);
            }
        };

        resolveAbilityEntries(config.entryNames, resolved.entries);
        resolveAbilityEntries(config.failEntryNames, resolved.failEntries);

        auto resolveFunctionEntries = [&config](const std::vector<FunctionCallRef>& raws,
                                                std::vector<ResolvedFunctionCall>& outCalls) {
            for (const auto& raw : raws) {
                ResolvedFunctionCall call;

                if (ResolveFunctionCall(raw, config.name, call)) {
                    outCalls.push_back(std::move(call));
                }
            }
        };

        resolveFunctionEntries(config.entryFunctions, resolved.entryFunctions);
        resolveFunctionEntries(config.failEntryFunctions, resolved.failEntryFunctions);

        if (resolved.entries.empty() && resolved.entryFunctions.empty() && resolved.failEntries.empty() &&
            resolved.failEntryFunctions.empty() && resolved.spreadCondition.empty()) {
            ConfigLog::Get()->warn("Trigger '{}' has no valid entries, skipping", config.name);
            continue;
        }

        if (!ResolveActorConditions(config.sourceConditions, config.name, "Source", resolved.sourceConditions)) {
            continue;
        }

        if (!ResolveActorConditions(config.targetConditions, config.name, "Target", resolved.targetConditions)) {
            continue;
        }

        resolved.hasChanceBypass = config.hasChanceBypass;

        if (config.hasChanceBypass) {
            if (!ResolveActorConditions(config.chanceBypassSourceConditions, config.name, "GuaranteedSource",
                                        resolved.chanceBypassSource) ||
                !ResolveActorConditions(config.chanceBypassTargetConditions, config.name, "GuaranteedTarget",
                                        resolved.chanceBypassTarget)) {
                continue;
            }
        }

        //
        // Captured before the push_back below -- not strictly required
        // anymore (ResolvedTrigger is copyable again now that
        // ResolvedFunctionCall holds its CompiledExpression via
        // shared_ptr instead of by value), but std::move-ing 'resolved'
        // into the vector still avoids a needless copy, and reading
        // sizes from a moved-from vector is asking for trouble either
        // way.
        //
        //
        // SwapProjectile=: registered only now that the trigger is known valid (entries + Source conditions
        // resolved). The rule keeps its own copy of the Source conditions, so it doesn't depend on
        // resolvedTriggers (rebuilt on reload) and the launch hook can evaluate it on any shooter.
        //
        for (const auto& [swapEffectName, swapProjectileName] : config.swapProjectiles) {
            auto* swapEffect = FormUtils::LookupRef<RE::EffectSetting>(swapEffectName);
            auto* swapProjectile = FormUtils::LookupRef<RE::BGSProjectile>(swapProjectileName);

            if (swapEffect && swapProjectile) {
                auto sourceConditions = std::make_shared<const ResolvedActorConditions>(resolved.sourceConditions);

                MagicManager::RegisterProjectileSwap(swapEffect, swapProjectile, [sourceConditions](RE::Actor* actor) {
                    return ActorMatchesConditions(actor, *sourceConditions);
                });
            } else {
                ConfigLog::Get()->error(
                    "Trigger '{}': SwapProjectile= could not resolve effect '{}' and/or projectile '{}', ignoring it",
                    config.name, swapEffectName, swapProjectileName);
            }
        }

        // SwapHitShader=: same lifecycle as SwapProjectile= above.
        for (const auto& [shaderEffectName, shaderName] : config.swapHitShaders) {
            auto* shaderEffect = FormUtils::LookupRef<RE::EffectSetting>(shaderEffectName);
            auto* shader = FormUtils::LookupRef<RE::TESEffectShader>(shaderName);

            if (shaderEffect && shader) {
                auto sourceConditions = std::make_shared<const ResolvedActorConditions>(resolved.sourceConditions);

                MagicManager::RegisterHitShaderSwap(shaderEffect, shader, [sourceConditions](RE::Actor* actor) {
                    return ActorMatchesConditions(actor, *sourceConditions);
                });
            } else {
                ConfigLog::Get()->error(
                    "Trigger '{}': SwapHitShader= could not resolve effect '{}' and/or effect shader '{}', ignoring it",
                    config.name, shaderEffectName, shaderName);
            }
        }

        // IgnoreResistance=: same lifecycle as SwapProjectile= above (registered only for a valid trigger, own copy
        // of the Source conditions, evaluated on the caster whenever the effect is added to a target).
        for (const auto& effectName : config.ignoreResistEffects) {
            auto* ignoreEffect = FormUtils::LookupRef<RE::EffectSetting>(effectName);

            if (!ignoreEffect) {
                ConfigLog::Get()->error("Trigger '{}': IgnoreResistance= could not resolve effect '{}', ignoring it",
                                        config.name, effectName);
                continue;
            }

            auto sourceConditions = std::make_shared<const ResolvedActorConditions>(resolved.sourceConditions);

            MagicManager::RegisterResistanceIgnore(ignoreEffect, [sourceConditions](RE::Actor* actor) {
                return ActorMatchesConditions(actor, *sourceConditions);
            });
        }

                // ScaleEffectMagnitude= / ScaleEffectDuration=: same lifecycle as IgnoreResistance= (valid trigger only, own
        // copy of the Source conditions, evaluated on whoever inflicts the effect).
        for (const auto& scale : config.effectScales) {
            std::string selectorType, selectorName;

            if (!ConfigUtils::SplitTypedReference(scale.selector, selectorType, selectorName) ||
                (selectorType != "Keyword" && selectorType != "MagicEffect")) {
                ConfigLog::Get()->error(
                    "Trigger '{}': ScaleEffect*= selector '{}' must be Keyword:X or MagicEffect:X, ignoring it",
                    config.name, scale.selector);
                continue;
            }

            RE::EffectSetting* scaleEffect = nullptr;
            RE::BGSKeyword* scaleKeyword = nullptr;

            if (selectorType == "MagicEffect") {
                scaleEffect = FormUtils::LookupRef<RE::EffectSetting>(selectorName);
            } else {
                scaleKeyword = FormUtils::LookupRef<RE::BGSKeyword>(selectorName);
            }

            auto expression = std::make_shared<Expression::CompiledExpression>();

            if ((!scaleEffect && !scaleKeyword) || !Expression::Compile(scale.expression, *expression)) {
                ConfigLog::Get()->error(
                    "Trigger '{}': ScaleEffect*= could not resolve '{}' or compile '{}', ignoring it", config.name,
                    scale.selector, scale.expression);
                continue;
            }

            auto sourceConditions = std::make_shared<const ResolvedActorConditions>(resolved.sourceConditions);
            auto magnitudeEffects = resolved.magnitudeEffects;

            MagicManager::RegisterEffectScale(
                scale.duration ? MagicManager::EffectScaleKind::Duration : MagicManager::EffectScaleKind::Magnitude,
                scaleEffect, scaleKeyword, [sourceConditions, expression, magnitudeEffects](RE::Actor* inflictor, float baseDuration) {
                    if (!ActorMatchesConditions(inflictor, *sourceConditions)) {
                        return 1.0f;
                    }

                    const EventPayload saved = currentPayload;
                    currentPayload.hasEffectMagnitude = !magnitudeEffects.empty();
                    currentPayload.effectMagnitude = ActiveEffectMagnitude(inflictor, magnitudeEffects);
                    currentPayload.hasEffectDuration = baseDuration > 0.0f;
                    currentPayload.effectDuration = baseDuration;

                    const PayloadVariableContext context(nullptr, nullptr, inflictor);
                    const float factor = Expression::Evaluate(*expression, context);

                    currentPayload = saved;

                    return factor > 0.0f ? factor : 1.0f;
                });
        }

        for (const auto& call : resolved.entryFunctions) {
            if (call.kind != ResolvedFunctionCall::Kind::SwapDescription) {
                continue;
            }

            auto swapConditions = std::make_shared<const ResolvedActorConditions>(resolved.sourceConditions);

            MagicManager::RegisterDescriptionVariant(call.targetEffect, call.alternateEffect, [swapConditions]() {
                auto* player = RE::PlayerCharacter::GetSingleton();

                return player && ActorMatchesConditions(player, *swapConditions);
            });
        }

        std::size_t entryCount = resolved.entries.size() + resolved.entryFunctions.size();
        std::size_t failEntryCount = resolved.failEntries.size() + resolved.failEntryFunctions.size();

        newTriggers.push_back(std::move(resolved));

        ConfigLog::Get()->info(
            "Trigger '{}' resolved with {} entries / {} fail-entries (applyOn={}, applyFrom={}, counter={}, "
            "counterMode={}, chance={})",
            config.name, entryCount, failEntryCount, static_cast<int>(config.applyOn),
            static_cast<int>(config.applyFrom), config.hasCounter ? ConfigUtils::GetNumericValue(config.counter) : 1.0f,
            static_cast<int>(config.counterMode), ConfigUtils::GetNumericValue(config.chance));
    }

    ConfigLog::Get()->info("Resolved {} trigger(s)", newTriggers.size());

    std::lock_guard lock(triggersMutex);

    resolvedTriggers = std::move(newTriggers);

    RefreshChanceDisplays();

    anyCooldownAfterEffect = std::any_of(resolvedTriggers.begin(), resolvedTriggers.end(),
                                         [](const ResolvedTrigger& t) { return t.cooldownAfterEffect != nullptr; });

    const auto usesEvent = [](TriggerType type) {
        return std::any_of(resolvedTriggers.begin(), resolvedTriggers.end(), [type](const ResolvedTrigger& t) {
            return std::any_of(t.triggerEvents.begin(), t.triggerEvents.end(),
                               [type](const ResolvedTriggerEventFilter& f) { return f.type == type; });
        });
    };

    anyEffectStartTrigger = usesEvent(TriggerType::MagicEffectStart);
    anyAfterTriggerTrigger = usesEvent(TriggerType::AfterTrigger);
    anyEffectEndTrigger = usesEvent(TriggerType::MagicEffectEnd);

    anyCounterResetEffect = std::any_of(resolvedTriggers.begin(), resolvedTriggers.end(),
                                        [](const ResolvedTrigger& t) { return t.counterResetEffect != nullptr; });
}

//
// The one-time half of what InstallTriggers() used to do: registers
// every possible listener type unconditionally, exactly once, ever
// (guarded by InstallTriggers()'s own 'installed' check). Deliberately
// no longer gated by AnyTriggerUsesAnyOf -- that used to skip
// registering a listener type no currently-loaded Trigger needed, but
// that meant a type absent on first load could never start firing
// later (ex: a future .ini hot-reload adding a Trigger of a
// previously-unused type) since listener registration only ever runs
// this one time. The cost is a callback that iterates resolvedTriggers
// and finds nothing to do -- negligible next to the alternative.
//
void TriggerManager::InstallTriggerListeners() {
    CombatManager::RegisterListener(OnCombatHitForTriggers);
    MagicManager::RegisterSpellCastListener(OnSpellCastForTriggers);
    MagicManager::RegisterMagicEffectListener(OnMagicEffectApplyForTriggers);
    MagicManager::RegisterActiveEffectListener(OnActiveEffectForTriggers);

    if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
        holder->AddEventSink<RE::TESObjectLoadedEvent>(&g_actorLoadedSink);
    }
    AlchemyManager::RegisterListener(OnDrinkPotionForTriggers);
    AlchemyManager::RegisterEarlyListener(OnDrinkPotionEarlyForTriggers);
    AlchemyManager::RegisterPoisonDamageListener(OnPoisonDamageForTriggers);
    CombatManager::RegisterCombatStateListener(OnCombatStateForTriggers);
    CombatManager::RegisterDyingListener(OnActorKilledForTriggers);
    ObjectManager::RegisterItemCraftedListener(OnItemCraftedForTriggers);
    AVManager::RegisterBlockedDamageListener(OnBlockedDamageForTriggers);
    DialogueManager::RegisterTopicListener(OnDialogueForTriggers);

    ConfigLog::Get()->info("Trigger listeners installed");
}

void TriggerManager::ClearRuntimeState() {
    std::unordered_set<SchedulerManager::TaskID> ids;

    {
        std::lock_guard lock(streamMutex);
        ids.swap(activeStreamTasks);
    }

    for (auto id : ids) {
        SchedulerManager::UnregisterTask(id);
    }

    // CooldownAfterEffect= firings don't survive a load/revert: their effects are gone.
    std::lock_guard lock(triggersMutex);

    for (auto& trigger : resolvedTriggers) {
        trigger.cooldownRuns.clear();

        // Counter= tallies and per-actor limits belong to a save: Load() below puts the saved ones back.
        trigger.universalCount = 0;
        trigger.perTargetCounts.clear();
        trigger.counterLimits.clear();

        // Ramping Chance= bonuses belong to a save too (own record, see LoadChance).
        trigger.chanceBonus.clear();
    }

    RefreshChanceDisplays();

    trackedEndEffects.clear();

    RestoreAllEssential();

    // Deferred triggers (Delay=) queued before this load/revert must not run into the new session.
    deferredGeneration.fetch_add(1);
}

void TriggerManager::SaveEssential(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                                   std::uint32_t version) {
    std::lock_guard lock(essentialMutex);

    if (essentialOverrides.empty() || !serialization->OpenRecord(recordType, version)) {
        return;
    }

    SerializationUtils::Write(serialization, static_cast<std::uint32_t>(essentialOverrides.size()));

    for (const auto& [baseID, state] : essentialOverrides) {
        SerializationUtils::Write(serialization, static_cast<std::uint32_t>(baseID));
        SerializationUtils::Write(serialization, static_cast<std::uint32_t>(state.count));
        SerializationUtils::Write(serialization, static_cast<std::uint8_t>(state.original ? 1 : 0));
    }
}

void TriggerManager::LoadEssential(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    constexpr std::uint32_t MAX_ENTRIES = 1u << 16;

    std::uint32_t entryCount = 0;

    if (!SerializationUtils::Read(serialization, entryCount) || entryCount > MAX_ENTRIES) {
        logger::error("Essential overrides: could not read the saved entry count, skipping");
        return;
    }

    std::lock_guard lock(essentialMutex);

    for (std::uint32_t i = 0; i < entryCount; i++) {
        std::uint32_t savedID = 0;
        std::uint32_t count = 0;
        std::uint8_t original = 0;

        if (!SerializationUtils::Read(serialization, savedID) || !SerializationUtils::Read(serialization, count) ||
            !SerializationUtils::Read(serialization, original)) {
            logger::error("Essential overrides: save data ended unexpectedly, dropping the rest");
            return;
        }

        RE::FormID baseID = 0;

        if (!serialization->ResolveFormID(savedID, baseID)) {
            continue;
        }

        auto* base = RE::TESForm::LookupByID<RE::TESNPC>(baseID);

        if (!base || count == 0) {
            continue;
        }

        // The in-memory base is back to its file value after the load: set the shield's flag again, with the saved
        // original so the matching RemoveEssential restores it.
        essentialOverrides[baseID] = {count, original != 0};

        base->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kEssential);
    }
}

void TriggerManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                          std::uint32_t version) {
    std::lock_guard lock(triggersMutex);

    const auto hasState = [](const ResolvedTrigger& trigger) {
        if (trigger.universalCount > 0 || !trigger.counterLimits.empty()) {
            return true;
        }

        return std::any_of(trigger.perTargetCounts.begin(), trigger.perTargetCounts.end(),
                           [](const auto& entry) { return entry.second > 0; });
    };

    const auto triggerCount =
        static_cast<std::uint32_t>(std::count_if(resolvedTriggers.begin(), resolvedTriggers.end(), hasState));

    if (triggerCount == 0 || !serialization->OpenRecord(recordType, version)) {
        return;
    }

    SerializationUtils::Write(serialization, triggerCount);

    for (const auto& trigger : resolvedTriggers) {
        if (!hasState(trigger)) {
            continue;
        }

        SerializationUtils::WriteString(serialization, trigger.name);
        SerializationUtils::Write(serialization, static_cast<std::uint8_t>(trigger.counterMode));
        SerializationUtils::Write(serialization, static_cast<std::uint32_t>(trigger.universalCount));

        // Tallies at 0 (a Counter= that just fired) carry no information.
        std::uint32_t countEntries = 0;

        for (const auto& [key, count] : trigger.perTargetCounts) {
            if (count > 0) {
                countEntries++;
            }
        }

        SerializationUtils::Write(serialization, countEntries);

        for (const auto& [key, count] : trigger.perTargetCounts) {
            if (count > 0) {
                SerializationUtils::Write(serialization, static_cast<std::uint64_t>(key));
                SerializationUtils::Write(serialization, static_cast<std::uint32_t>(count));
            }
        }

        SerializationUtils::Write(serialization, static_cast<std::uint32_t>(trigger.counterLimits.size()));

        for (const auto& [formID, limit] : trigger.counterLimits) {
            SerializationUtils::Write(serialization, static_cast<std::uint32_t>(formID));
            SerializationUtils::Write(serialization, static_cast<std::uint32_t>(limit));
        }
    }

    logger::info("Saved Trigger counters for {} trigger(s)", triggerCount);
}

void TriggerManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(triggersMutex);

    // A sanity cap: a bigger count can only come from a corrupt record.
    constexpr std::uint32_t MAX_ENTRIES = 1u << 20;

    std::uint32_t triggerCount = 0;

    if (!SerializationUtils::Read(serialization, triggerCount) || triggerCount > MAX_ENTRIES) {
        logger::error("Triggers: could not read the saved trigger count, skipping");
        return;
    }

    // Saved FormIDs are resolved (load order changes); 0 means "no actor" and stays 0.
    const auto resolve = [&](std::uint32_t saved, RE::FormID& out) {
        if (saved == 0) {
            out = 0;
            return true;
        }

        return serialization->ResolveFormID(saved, out);
    };

    std::uint32_t restored = 0;

    for (std::uint32_t t = 0; t < triggerCount; t++) {
        std::string name;
        std::uint8_t mode = 0;
        std::uint32_t universal = 0;
        std::uint32_t countEntries = 0;

        if (!SerializationUtils::ReadString(serialization, name) || !SerializationUtils::Read(serialization, mode) ||
            !SerializationUtils::Read(serialization, universal) ||
            !SerializationUtils::Read(serialization, countEntries) || countEntries > MAX_ENTRIES) {
            logger::error("Triggers: save data ended unexpectedly, dropping the rest");
            return;
        }

        // Consume the whole block first, no matter what, so the stream stays aligned.
        std::vector<std::pair<std::uint64_t, std::uint32_t>> counts;

        for (std::uint32_t i = 0; i < countEntries; i++) {
            std::uint64_t key = 0;
            std::uint32_t count = 0;

            if (!SerializationUtils::Read(serialization, key) || !SerializationUtils::Read(serialization, count)) {
                logger::error("Triggers: save data ended unexpectedly, dropping the rest");
                return;
            }

            counts.emplace_back(key, count);
        }

        std::uint32_t limitEntries = 0;

        if (!SerializationUtils::Read(serialization, limitEntries) || limitEntries > MAX_ENTRIES) {
            logger::error("Triggers: save data ended unexpectedly, dropping the rest");
            return;
        }

        std::vector<std::pair<std::uint32_t, std::uint32_t>> limits;

        for (std::uint32_t i = 0; i < limitEntries; i++) {
            std::uint32_t formID = 0;
            std::uint32_t limit = 0;

            if (!SerializationUtils::Read(serialization, formID) || !SerializationUtils::Read(serialization, limit)) {
                logger::error("Triggers: save data ended unexpectedly, dropping the rest");
                return;
            }

            limits.emplace_back(formID, limit);
        }

        auto triggerIt = std::find_if(resolvedTriggers.begin(), resolvedTriggers.end(),
                                      [&](const ResolvedTrigger& trigger) { return trigger.name == name; });

        if (triggerIt == resolvedTriggers.end()) {
            logger::warn("Loaded save data for unknown Trigger '{}', ignoring", name);
            continue;
        }

        auto& trigger = *triggerIt;

        // Tallies only mean something in the mode they were counted in.
        if (static_cast<std::uint8_t>(trigger.counterMode) != mode) {
            logger::warn("Trigger '{}': its CounterMode changed since the save, dropping the saved tallies", name);
        } else {
            trigger.universalCount = universal;

            for (const auto& [key, count] : counts) {
                RE::FormID sourceID = 0;
                RE::FormID targetID = 0;
                std::uint64_t newKey = 0;

                if (trigger.counterMode == TriggerCounterMode::PerTargetOnly) {
                    if (!resolve(static_cast<std::uint32_t>(key), targetID)) {
                        continue;
                    }

                    newKey = targetID;
                } else {
                    if (!resolve(static_cast<std::uint32_t>(key >> 32), sourceID) ||
                        !resolve(static_cast<std::uint32_t>(key & 0xFFFFFFFFull), targetID)) {
                        continue;
                    }

                    newKey = (static_cast<std::uint64_t>(sourceID) << 32) | targetID;
                }

                if (!RE::TESForm::LookupByID<RE::Actor>(targetID)) {
                    continue;
                }

                trigger.perTargetCounts[newKey] = count;
            }
        }

        for (const auto& [savedID, limit] : limits) {
            RE::FormID resolvedID = 0;

            if (resolve(savedID, resolvedID) && RE::TESForm::LookupByID<RE::Actor>(resolvedID)) {
                trigger.counterLimits[resolvedID] = limit;
            }
        }

        restored++;
    }

    logger::info("Loaded Trigger counters for {} trigger(s)", restored);
}

void TriggerManager::SaveChance(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                                std::uint32_t version) {
    std::lock_guard lock(triggersMutex);

    const auto triggerCount = static_cast<std::uint32_t>(
        std::count_if(resolvedTriggers.begin(), resolvedTriggers.end(),
                      [](const ResolvedTrigger& trigger) { return !trigger.chanceBonus.empty(); }));

    if (triggerCount == 0 || !serialization->OpenRecord(recordType, version)) {
        return;
    }

    SerializationUtils::Write(serialization, triggerCount);

    for (const auto& trigger : resolvedTriggers) {
        if (trigger.chanceBonus.empty()) {
            continue;
        }

        SerializationUtils::WriteString(serialization, trigger.name);
        SerializationUtils::Write(serialization, static_cast<std::uint8_t>(trigger.chanceScope));
        SerializationUtils::Write(serialization, static_cast<std::uint32_t>(trigger.chanceBonus.size()));

        for (const auto& [key, bonus] : trigger.chanceBonus) {
            SerializationUtils::Write(serialization, static_cast<std::uint64_t>(key));
            SerializationUtils::Write(serialization, static_cast<float>(bonus));
        }
    }

    logger::info("Saved ramping Chance= state for {} trigger(s)", triggerCount);
}

void TriggerManager::LoadChance(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(triggersMutex);

    // A sanity cap: a bigger count can only come from a corrupt record.
    constexpr std::uint32_t MAX_ENTRIES = 1u << 20;

    std::uint32_t triggerCount = 0;

    if (!SerializationUtils::Read(serialization, triggerCount) || triggerCount > MAX_ENTRIES) {
        logger::error("Trigger chance: could not read the saved trigger count, skipping");
        return;
    }

    // Saved FormIDs are resolved (load order changes); 0 means "no actor" and stays 0.
    const auto resolve = [&](std::uint32_t saved, RE::FormID& out) {
        if (saved == 0) {
            out = 0;
            return true;
        }

        return serialization->ResolveFormID(saved, out);
    };

    // An owner that no longer exists (or isn't in memory) takes its bonus with it.
    const auto actorExists = [](RE::FormID id) { return id == 0 || RE::TESForm::LookupByID<RE::Actor>(id) != nullptr; };

    std::uint32_t restored = 0;

    for (std::uint32_t t = 0; t < triggerCount; t++) {
        std::string name;
        std::uint8_t scope = 0;
        std::uint32_t entryCount = 0;

        if (!SerializationUtils::ReadString(serialization, name) || !SerializationUtils::Read(serialization, scope) ||
            !SerializationUtils::Read(serialization, entryCount) || entryCount > MAX_ENTRIES) {
            logger::error("Trigger chance: save data ended unexpectedly, dropping the rest");
            return;
        }

        // Consume the whole block first, no matter what, so the stream stays aligned.
        std::vector<std::pair<std::uint64_t, float>> entries;

        for (std::uint32_t i = 0; i < entryCount; i++) {
            std::uint64_t key = 0;
            float bonus = 0.0f;

            if (!SerializationUtils::Read(serialization, key) || !SerializationUtils::Read(serialization, bonus)) {
                logger::error("Trigger chance: save data ended unexpectedly, dropping the rest");
                return;
            }

            entries.emplace_back(key, bonus);
        }

        auto triggerIt = std::find_if(resolvedTriggers.begin(), resolvedTriggers.end(),
                                      [&](const ResolvedTrigger& trigger) { return trigger.name == name; });

        if (triggerIt == resolvedTriggers.end()) {
            logger::warn("Loaded chance data for unknown Trigger '{}', ignoring", name);
            continue;
        }

        auto& trigger = *triggerIt;

        if (!trigger.hasChanceIncrease || static_cast<std::uint8_t>(trigger.chanceScope) != scope) {
            logger::warn(
                "Trigger '{}': its ChanceIncrease=/ChanceScope= changed since the save, dropping the saved chance",
                name);
            continue;
        }

        for (const auto& [key, bonus] : entries) {
            if (!(bonus > 0.0f)) {
                continue;
            }

            std::uint64_t newKey = 0;

            switch (trigger.chanceScope) {
                case TriggerChanceScope::Source:
                case TriggerChanceScope::Target: {
                    RE::FormID id = 0;

                    if (!resolve(static_cast<std::uint32_t>(key), id) || !actorExists(id)) {
                        continue;
                    }

                    newKey = id;
                } break;

                case TriggerChanceScope::SourceTarget: {
                    RE::FormID sourceID = 0;
                    RE::FormID targetID = 0;

                    if (!resolve(static_cast<std::uint32_t>(key >> 32), sourceID) ||
                        !resolve(static_cast<std::uint32_t>(key & 0xFFFFFFFFull), targetID) || !actorExists(sourceID) ||
                        !actorExists(targetID)) {
                        continue;
                    }

                    newKey = (static_cast<std::uint64_t>(sourceID) << 32) | targetID;
                } break;

                default:
                    newKey = 0;
                    break;
            }

            trigger.chanceBonus[newKey] = bonus;
        }

        restored++;
    }

    // The player's own bonus is back: the description Globals show it again.
    RefreshChanceDisplays();

    logger::info("Loaded ramping Chance= state for {} trigger(s)", restored);
}

void TriggerManager::RebuildTrackedEffects() {
    // Defensive: the game restores its own Globals around the plugin's Load, so the displayed chance is re-synced
    // once the load is completely done.
    RefreshChanceDisplays();

    if (!anyEffectEndTrigger.load(std::memory_order_relaxed) &&
        !anyCounterResetEffect.load(std::memory_order_relaxed)) {
        return;
    }

    TrackActorEffects(RE::PlayerCharacter::GetSingleton());

    if (auto* processLists = RE::ProcessLists::GetSingleton()) {
        for (auto& handle : processLists->highActorHandles) {
            if (auto actor = handle.get()) {
                TrackActorEffects(actor.get());
            }
        }
    }

    logger::info("Trigger effect tracking rebuilt after load");
}