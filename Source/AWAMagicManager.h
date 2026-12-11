#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "RE/Skyrim.h"

namespace MagicManager {
    struct SpellCastEvent {
        RE::Actor* caster = nullptr;

        RE::SpellItem* spell = nullptr;

        bool isPlayer = false;

        // Spell
        RE::MagicSystem::CastingType castingType{};
        RE::MagicSystem::Delivery delivery{};
        RE::MagicSystem::SpellType spellType{};

        // Classification
        bool hostile = false;

        bool concentration = false;
        bool fireAndForget = false;
        bool constantEffect = false;

        bool instantCast = false;
        bool ignoreResistance = false;
        bool ignoreLOS = false;
        bool noAbsorb = false;
        bool noDualCast = false;

        bool touch = false;
        bool aimed = false;
        bool targetActor = false;
        bool targetLocation = false;
        bool self = false;

        bool hasHostileEffect = false;
        bool hasRecoverEffect = false;
        bool hasDetrimentalEffect = false;

        // Misc
        RE::ActorValue school = RE::ActorValue::kNone;

        std::vector<RE::EffectArchetypes::ArchetypeID> archetypes;
        std::vector<std::string> effectNames;

        std::vector<RE::BGSKeyword*> effectKeywords;

        std::vector<float> effectMagnitudes;
        std::vector<float> effectDurations;
        std::vector<std::uint32_t> effectAreas;

        float magickaCost = 0.0f;
        float range = 0.0f;

        std::uint32_t effectCount = 0;
    };

    struct MagicEffectApplyEvent {
        RE::Actor* caster = nullptr;
        RE::Actor* target = nullptr;

        RE::EffectSetting* effect = nullptr;

        RE::FormID effectID = 0;

        std::string editorID;

        bool isPlayerCaster = false;
        bool isPlayerTarget = false;

        bool hostile = false;
        bool recover = false;
        bool detrimental = false;

        bool noDuration = false;
        bool noMagnitude = false;

        bool powerAffectsMagnitude = false;
        bool powerAffectsDuration = false;

        bool hideInUI = false;
        bool fxPersist = false;
        bool snapToNavmesh = false;

        RE::EffectArchetypes::ArchetypeID archetype = RE::EffectArchetypes::ArchetypeID::kNone;

        RE::ActorValue school = RE::ActorValue::kNone;

        RE::ActorValue resistance = RE::ActorValue::kNone;

        std::string effectName;

        float baseCost = 0.0f;

        float taperWeight = 0.0f;
        float taperCurve = 0.0f;
        float taperDuration = 0.0f;

        std::vector<RE::BGSKeyword*> keywords;

        bool HasKeyword(RE::BGSKeyword* keyword) const {
            return std::find(keywords.begin(), keywords.end(), keyword) != keywords.end();
        }

        bool HasArchetype(RE::EffectArchetypes::ArchetypeID value) const { return archetype == value; }

        bool IsHostile() const { return hostile || detrimental; }
    };

    struct MagicEffectApplyKey {
        RE::FormID caster;
        RE::FormID target;
        RE::FormID effect;

        bool operator==(const MagicEffectApplyKey& rhs) const {
            return caster == rhs.caster && target == rhs.target && effect == rhs.effect;
        }
    };

    // Raw RE::TESActiveEffectApplyRemoveEvent: any active effect, on any actor, being added (applied=true) or
    // removed (applied=false: expired, dispelled, actor died...). The engine only gives the active effect's
    // 16-bit unique ID, not its MagicEffect, and on removal the ActiveEffect is already gone: on 'applied' use
    // FindActiveEffect() to learn which effect it is and remember (target, uniqueID) if you need it at removal.
    struct ActiveEffectEvent {
        RE::Actor* caster = nullptr;
        RE::Actor* target = nullptr;

        std::uint16_t uniqueID = 0;

        bool applied = false;
    };

    using SpellCastListener = std::function<void(const SpellCastEvent&)>;

    using MagicEffectApplyListener = std::function<void(const MagicEffectApplyEvent&)>;

    void Install();

    void RegisterSpellCastListener(SpellCastListener listener);

    void RegisterMagicEffectListener(MagicEffectApplyListener listener);

    // Fires for every active effect added to / removed from any actor. Keep the listener cheap (return at once
    // when you have nothing waiting): it runs for every effect in the game.
    using ActiveEffectListener = std::function<void(const ActiveEffectEvent&)>;

    void RegisterActiveEffectListener(ActiveEffectListener listener);

    // The active effect of 'target' with that unique ID, or null (not there anymore / not yet). Game thread.
    RE::ActiveEffect* FindActiveEffect(RE::Actor* target, std::uint16_t uniqueID);

    // Rebuilds effect->magicItemDescription from its ORIGINAL text (cached the first time the
    // effect is seen, before any edit of ours), replacing every "<Global=EditorID>" tag with that
    // Global's current value, trimmed to the shortest decimal that round-trips (20.000000 -> "20",
    // 20.001000 -> "20.001") instead of the engine's fixed 6 decimals. Other tags (<dur>, <mag>,
    // ...) are left for the engine. No-op if effect is null or has no "<Global=...>" tag.
    // Call it right after whatever changed the Global (typically a Trigger's
    // Function:UpdateDescription): the engine gives no signal when a Global changes.
    void RefreshEffectDescription(RE::EffectSetting* effect);

    // Same "<Global=EditorID>" substitution RefreshEffectDescription does (including the *N and /N forms and the
    // trimmed number format), but on arbitrary text and returning the bare number instead of the engine-bound
    // "<number>": for text we display ourselves (ex: a perk's description in the Skill Menu). Stateless: reads the
    // Globals' current values on every call, so there is nothing to refresh.
    std::string ResolveGlobalTags(const std::string& text);

        // Adds effect to the set of known UpdateDescription targets (see above). Optional 'valueEffect' + 'valueSpell'
    // (both or none): while the text of 'effect' is rebuilt, its "<mag>" and "<dur>" tags show the magnitude /
    // duration that 'valueSpell' gives its effect entry 'valueEffect', instead of being left for the engine (which
    // fills them from the effect's own entry in whichever spell shows it). A MagicEffect has no magnitude/duration
    // of its own, they live in the Effect entry of a Spell, which is why the Spell is needed. A later registration
    // with a source replaces the previous one; one without keeps it. Forgotten by ClearDescriptionVariants().
    void RegisterDescriptionTarget(RE::EffectSetting* effect, RE::EffectSetting* valueEffect = nullptr,
                                   RE::SpellItem* valueSpell = nullptr);

    // Runs RefreshEffectDescription() on every effect passed to RegisterDescriptionTarget().
    // Call once at kDataLoaded (after every Trigger/Mechanic is resolved, so the registry is
    // complete) and again on game/save load, so descriptions are correct the first time a
    // menu/tooltip opens.
    void RefreshAllRegisteredDescriptions();

    // Rebuilds the CostAV override table (Ability::resolvedCostAV -> costOverrides[spellFormID])
    // from ConfigManager::GetAbilityInputs(). Called at Install() (kDataLoaded) and from
    // ReloadConfig() (plugin.cpp), since resolvedCostAV can change on reload (edited .ini, or a
    // live CostAV Global flipping which AV wins) and GetAssociatedResource_Hook must reflect it
    // immediately. Rebuilds from scratch: an ability whose CostAV was removed/reverted to Magicka
    // must stop being overridden.
    void RefreshCostOverrides();

    // Marks/unmarks effect as "description blocked". While blocked, RefreshEffectDescription()
    // (and so every caller: RefreshAllRegisteredDescriptions, a Trigger's UpdateDescription, ...)
    // blanks the description instead of substituting "<Global=...>". The check lives inside
    // RefreshEffectDescription itself, so it doesn't depend on who calls last in any boot/reload
    // sequence. Re-runs RefreshEffectDescription(effect) immediately, so the change (blank <->
    // restored text) shows right away. No-op if effect is null.
    void SetDescriptionBlocked(RE::EffectSetting* effect, bool blocked);

    // Description variants: while 'useAlternate' returns true, RefreshEffectDescription(effect) shows the ORIGINAL
    // text of 'alternate' (its own "<Global=...>" tags resolved) instead of effect's own text. Several variants per
    // effect are allowed: the first whose predicate is true wins. Used by a Trigger's Function:SwapDescription (ex: a
    // spell effect whose text should describe the empowered version while Adrenaline >= 80%). The predicate runs on
    // every refresh, outside the description lock, so it may read actor state. Refreshes happen at load, whenever a
    // Function:UpdateDescription/SwapDescription runs and every time the Magic menu opens.
    void RegisterDescriptionVariant(RE::EffectSetting* effect, RE::EffectSetting* alternate,
                                    std::function<bool()> useAlternate);

    // Forgets every variant (a Trigger re-resolve rebuilds them). Does not refresh anything by itself.
    void ClearDescriptionVariants();

    // Casts 'spell' FROM 'caster' onto every actor hostile to it within 'radius' game units (3D distance,
    // measured from the caster; 70 units is about 1 meter). Used by a Trigger's ApplyOnRadius=. Scans the
    // loaded high-process actors (no cell walk), skipping the caster, dead/disabled actors and actors whose 3D
    // isn't loaded, and keeps only those where IsHostileToActor(caster). maxTargets > 0 keeps only the nearest
    // maxTargets (0 = no cap). magnitudeOverride is passed straight to CastSpellImmediate (0 = spell's own).
    // Returns how many casts were issued. Call from the game thread (same context Triggers already run in).
    std::uint32_t CastSpellOnHostilesInRadius(RE::Actor* caster, RE::SpellItem* spell, float radius,
                                              float magnitudeOverride = 0.0f, std::uint32_t maxTargets = 0);

    // Per-cast projectile swap. A spell always launches the projectile of its FIRST magic effect, and conditions
    // can't change that (they're only evaluated when each effect is applied, after the projectile is out), so the
    // projectile is replaced at the one place where it's actually decided: a hook on Projectile::Launch, which
    // runs once per launched projectile with the shooter and the spell in hand (works for any caster, NPCs
    // included, and is exact on the very first cast: no event-ordering assumptions).
    //
    // A rule says: when a spell that carries 'effect' launches that effect's own projectile and 'predicate'
    // accepts the shooter (null predicate = always), launch 'projectile' instead. First matching rule wins. The
    // effect's own data is never modified. Rules are rebuilt on every ResolveTriggers() (hot-reload safe).
    using ProjectileSwapPredicate = std::function<bool(RE::Actor*)>;

    void ClearProjectileSwaps();
    void RegisterProjectileSwap(RE::EffectSetting* effect, RE::BGSProjectile* projectile,
                                ProjectileSwapPredicate predicate);

    // Per-cast hit shader swap. The Hit Shader of a magic effect (the one drawn over the target's body) is asked of
    // the engine through the AVManager's GetHitEffectShader hook, which has the active effect and who inflicted it
    // in hand: when a rule says 'effect' shows 'shader' for the casters 'predicate' accepts (null = always), that
    // shader is returned instead. First matching rule wins; the effect's own data is never modified. Rebuilt on
    // every ResolveTriggers().
    using HitShaderSwapPredicate = std::function<bool(RE::Actor*)>;

    void ClearHitShaderSwaps();
    void RegisterHitShaderSwap(RE::EffectSetting* effect, RE::TESEffectShader* shader,
                               HitShaderSwapPredicate predicate);

    // The shader a rule gives 'effect' for that inflictor, or null (no rule / none accepts it / null inflictor).
    RE::TESEffectShader* GetHitShaderSwap(const RE::EffectSetting* effect, RE::Actor* inflictor);

    // Per-caster "ignore resistance". An effect's Resist Value (ResistFire...) is a property of the MagicEffect, the
    // same for everybody, so it can't be changed with conditions. The engine asks the TARGET how much it resists
    // (MagicTarget::CheckResistance) while the effect is being added to it (MagicTarget::AddTarget, which knows the
    // caster): both are hooked, and when a rule says 'effect' ignores resistance for that caster, the answer becomes
    // "no resistance" (1.0). The effect's own data is never modified, and it works for any caster, NPCs included.
    //
    // A rule says: when 'effect' is added to a target by a caster that 'predicate' accepts (null = always), the
    // target's resistance to it is ignored. Rules are rebuilt on every ResolveTriggers() (hot-reload safe).
    using ResistanceIgnorePredicate = std::function<bool(RE::Actor*)>;

    void ClearResistanceIgnores();
    void RegisterResistanceIgnore(RE::EffectSetting* effect, ResistanceIgnorePredicate predicate);

    // True when a rule says 'effect' ignores resistance for 'caster' (same check the engine hook above uses). For
    // resistances that live OUTSIDE the engine: ImmunityManager asks it so its percentage rules (which stand for a
    // resistance, ex: a monster's fire resistance) don't apply either. Null effect/caster = false. Game thread.
    bool IgnoresResistance(const RE::EffectSetting* effect, RE::Actor* caster);

    // The caster of the MagicTarget::AddTarget call running on this thread right now (null outside of one). The hit
    // shader is queried while an effect is being added, before its active effect knows its caster, so this is the
    // fallback to know who inflicted it.
    RE::Actor* CurrentAddTargetCaster();

    // The multiplier a target's resistance puts on an effect: 1 - resist/100, where resist is the target's current
    // value of 'resistAV' (ex: ResistFire) clamped to [-100, 100]. 1 = no effect, 0 = fully resisted, > 1 = weakness.
    // Returns 1 for a null target or ResistAV none. Doesn't look at IgnoresResistance(): callers do.
    float ResistanceFactor(RE::Actor* target, RE::ActorValue resistAV);

    // "Spread behind": passes a magic effect from the actors that already have it to the actors BEHIND them, among
    // those hit by the same cast. Used by a Trigger's SpreadFromEffect= (ex: Aard hitting a burning enemy passes the
    // Igni effect to the other enemies the Aard hit, further along the same line).
    //
    // Call it once per hit (ex: from a MagicEffectApply trigger: caster = who cast, hitActor = who just got hit).
    // Hits of the same caster are remembered for windowSeconds, so it works whatever the order the actors are hit
    // in: every call evaluates every pair (B = hit actor that has fromEffect, V = hit actor that doesn't) and casts
    // 'spell' on each V that is hostile to the caster and BEHIND B. "Behind B" is measured on the ground plane from
    // the direction caster -> B: V is within angleDegrees (HALF the opening; 90 = the whole half-plane past B, 180 =
    // no direction rule) of that direction, and, if radius > 0, within 'radius' (3D, from B). Actors that received
    // the spread never act as sources (no chains), and an actor never gets the same spell twice per window.
    // Returns how many casts were issued. Game thread only.
    struct SpreadBehindParams {
        RE::EffectSetting* fromEffect = nullptr;

        // 0 = no limit.
        float radius = 0.0f;

        float angleDegrees = 90.0f;
        float windowSeconds = 0.4f;
    };

    std::uint32_t SpreadSpellBehind(RE::Actor* caster, RE::Actor* hitActor, RE::SpellItem* spell,
                                    const SpreadBehindParams& params, float magnitudeOverride = 0.0f);

    // The engine behind SpreadSpellBehind, for anything that isn't "cast a spell": 'hasSource' says whether an actor
    // is a source (ex: has a Condition), 'applyTo' gives the effect to a recipient (ex: applies that Condition).
    // 'spreadKey' identifies WHAT is being spread, so an actor never gets the same thing twice per window and
    // recipients of one spread aren't sources of another (use SpreadKeyForName for a name-based key; a spell uses its
    // FormID). 'label' is only for the log. params.fromEffect is ignored here.
    using SpreadSourcePredicate = std::function<bool(RE::Actor*)>;
    using SpreadApplyFunction = std::function<void(RE::Actor*)>;

    std::uint64_t SpreadKeyForName(const std::string& name);

    std::uint32_t SpreadBehind(RE::Actor* caster, RE::Actor* hitActor, std::uint64_t spreadKey,
                               const std::string& label, const SpreadBehindParams& params,
                               const SpreadSourcePredicate& hasSource, const SpreadApplyFunction& applyTo);


    // Per-effect scaling of magnitude / duration for the effects a rule selects (by MagicEffect or by Keyword of the
    // effect), decided at the one place where an effect is added to a target (MagicTarget::AddTarget). A rule says:
    // when an effect it selects is added by an inflictor, multiply its magnitude / duration by factor(inflictor)
    // (1 = untouched). All matching rules multiply. The effect's own data is never modified. Rebuilt on every
    // ResolveTriggers() (hot-reload safe).
    enum class EffectScaleKind { Magnitude, Duration };
    using EffectScaleFactor = std::function<float(RE::Actor* inflictor, float baseDuration)>;

    void ClearEffectScales();
    void RegisterEffectScale(EffectScaleKind kind, RE::EffectSetting* effect, RE::BGSKeyword* keyword,
                             EffectScaleFactor factor);

    // baseDuration: the effect's own duration in seconds at the moment it is added (0 when unknown).
    float GetEffectScale(EffectScaleKind kind, const RE::EffectSetting* effect, RE::Actor* inflictor,
                         float baseDuration = 0.0f);

    // While alive, effects added on this thread are credited to 'inflictor' instead of the AddTarget caster. For
    // constant-effect abilities that an actor "casts" on itself (a Condition's Spell): the real inflictor is
    // somebody else. Null = no override. Nests.
    class ScopedEffectInflictor {
    public:
        explicit ScopedEffectInflictor(RE::Actor* inflictor);
        ~ScopedEffectInflictor();

        ScopedEffectInflictor(const ScopedEffectInflictor&) = delete;
        ScopedEffectInflictor& operator=(const ScopedEffectInflictor&) = delete;

    private:
        RE::FormID previous_ = 0;
    };
}