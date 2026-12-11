#include "AWASkillManager.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AWAAlchemyManager.h"
#include "AWACombatManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAExpressionUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWAObjectManager.h"
#include "AWAPerkManager.h"
#include "AWASerializationUtils.h"
#include "AWASkinningManager.h"
#include "AWAVanillaMenuManager.h"
#include "RE/B/BGSListForm.h"
#include "RE/B/BGSPerk.h"
#include "RE/M/MagicItem.h"
#include "RE/M/MagicMenu.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESClass.h"
#include "RE/T/TESCombatStyle.h"
#include "RE/T/TESNPC.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    //
    // Resolved version of SkillXPSource -- form is the actual pointer
    // for the optional ":FormEditorID" part, or nullptr if this source
    // is ability-bound (matched via Entries= instead, the normal case
    // for Hit*/SpellCast*).
    //
    struct ResolvedXPSource {
        TriggerType eventType;
        RE::TESForm* form = nullptr;
        RE::BGSKeyword* keyword = nullptr;
        float xpAmount = 0.0f;
    };

    //
    // Resolved version of SkillPriorityEntry -- exactly one of
    // classForm/combatStyle is set (resolved once in LoadSkills() by
    // trying LookupByEditorID<TESClass> first, then
    // LookupByEditorID<TESCombatStyle>), so matching an NPC at runtime
    // is a pointer compare instead of a string compare.
    //
    struct ResolvedPriorityEntry {
        RE::TESClass* classForm = nullptr;
        RE::TESCombatStyle* combatStyle = nullptr;
        float priority = 0.0f;
    };

    //
    // Runtime state for one persistently-tracked NPC's progress on one
    // skill -- same shape as ResolvedSkill::totalXP/level, just keyed
    // per-NPC instead of being a single pair. See
    // ResolvedSkill::persistentNPCProgress.
    //
    struct PersistentNPCProgress {
        double totalXP = 0.0;
        std::uint32_t level = 1;
    };

    //
    // Level=(N)Perk: resolvidos -- NPC-only, nada aqui e'
    // persistido (AddPerk e' idempotente, reaplicado a cada load).
    //
    struct ResolvedNPCPerkEntry {
        std::uint32_t level = 0;
        RE::BGSPerk* perk = nullptr;
    };

    struct ResolvedDescriptionGate {
        std::uint32_t requiredLevel = 0;
        RE::EffectSetting* effect = nullptr;
    };

    //
    // Runtime version of SkillLevelEffectConfig -- resolved once in
    // LoadSkills(). A given instance targets either 'magicItem' (an
    // Ability's magic effect, index -> effect index) OR 'perk' (a
    // Perk's Entry, index -> Entry index), never both. base*
    // fields are a one-time snapshot of whatever that position
    // already held at resolve time (the Ability's own
    // DefaultMagnitude=/DefaultDuration=, or the Perk's own
    // DefaultValue=, or the form's native CK value if none was set)
    // -- every ApplyLevelEffects call recomputes from this same
    // snapshot (base + perLevel*level), it never accumulates on top
    // of the previous level's already-scaled value.
    //
    struct ResolvedSkillLevelEffect {
        RE::MagicItem* magicItem = nullptr;
        RE::BGSPerk* perk = nullptr;
        std::size_t index = 0;

        bool hasMagnitudePerLevel = false;
        float magnitudePerLevel = 0.0f;
        bool magnitudeRoundDown = false;
        float baseMagnitude = 0.0f;

        bool hasDurationPerLevel = false;
        float durationPerLevel = 0.0f;
        std::int32_t baseDuration = 0;

        bool hasValuePerLevel = false;
        float valuePerLevel = 0.0f;
        bool valueRoundDown = false;
        float baseValue = 0.0f;
    };

    struct ResolvedGlobalUpdate {
        RE::TESGlobal* targetGlobal = nullptr;
        std::shared_ptr<Expression::CompiledExpression> expression;
    };

    //
    // Runtime version of SkillConfig -- xpToReachLevel[L] is the total
    // XP needed to reach level L (index 0 and 1 are both 0, since
    // level 1 is the starting point). Built once in LoadSkills() by
    // summing the per-level cost level by level, which works the same
    // way for both curves (Linear/Power) without needing a closed-form
    // inverse -- maxLevel is small (~100), so this is cheap.
    //
    struct ResolvedSkill {
        std::string name;

        SkillXPCurve curve = SkillXPCurve::Linear;
        float xpBase = 0.0f;

        //
        // Meaning depends on curve -- per-level multiplier for Linear,
        // exponent for Power (see CostForLevel below). One field
        // instead of two since a skill only ever uses one meaning at a
        // time (was xpMult/xpExponent as two separate fields before).
        //
        float xpFactor = 0.0f;

        std::uint32_t maxLevel = 100;

        std::vector<ResolvedXPSource> xpSources;

        std::vector<double> xpToReachLevel;

        //
        // NPC generation -- see ResolvedPriorityEntry above.
        //
        std::vector<ResolvedPriorityEntry> priorities;

        //
        // Runtime state -- persisted (see Save/Load below). Player
        // only -- NPC skill levels are never stored anywhere, they're
        // recomputed on demand (see ComputeNPCSkillProfile).
        //
        double totalXP = 0.0;
        std::uint32_t level = 1;

        //
        // XPSource=EnteredCombat/ExitedCombat/EnteredSearching/
        // ExitedSearching(Amount) entries for this skill -- these four
        // event types have no concrete form behind them (unlike every
        // other TriggerType), so they can't go through the ability-
        // bound/form-bound dual path in xpSources above. Collected
        // here during LoadSkills() and fanned out into the global
        // combatStateSources map once this skill's index is known --
        // see GrantXPForCombatStateEvent.
        //
        std::vector<std::pair<TriggerType, float>> combatStateXP;

        //
        // Resolved from PersistentNPCsList= -- every member form's own
        // FormID, taken directly from the FormList (covers both an
        // actor reference and a base NPC record, whichever the modder
        // put in there -- see IsPersistentNPCForSkill). Empty means
        // this skill has no PersistentNPCsList= at all (the common
        // case, same as before this feature existed).
        //
        std::unordered_set<RE::FormID> persistentNPCFormIDs;

        //
        // Real per-NPC totalXP/level for every persistently-tracked
        // NPC that has actually earned XP on this skill so far, keyed
        // by the ACTOR's own FormID (not the base NPC record's --
        // same key SetNPCLevel/npcSkillOverrides already use). An NPC
        // can be a member of persistentNPCFormIDs above without an
        // entry here yet (they just haven't triggered any XP-granting
        // event for this skill). Persisted (see Save/Load below).
        //
        std::unordered_map<RE::FormID, PersistentNPCProgress> persistentNPCProgress;

        //
        // Resolved UpdateOnLevelUp= entries -- see ResolvedSkillLevelEffect
        // below. Populated once in LoadSkills(), after AbilityManager::
        // InstallAbilities() has already applied DefaultMagnitude=/
        // DefaultDuration= (and set the form's native CK values
        // otherwise), which is exactly what baseMagnitude/baseDuration
        // snapshot below.
        //
        std::vector<ResolvedSkillLevelEffect> levelEffects;

        std::vector<ResolvedGlobalUpdate> globalUpdates;

        //
        // Perk tree -- runtime state, player-only, persistido (ver
        // Save/Load). perkPointUses e' o contador de usos acumulado
        // (sem reset, ver ApplyXP); so relevante quando
        // vanillaPerkPoints=false.
        //
        bool vanillaPerkPoints = false;
        float usesPerPoint = 100.0f;
        bool increaseVanillaLevel = false;
        std::uint64_t perkPointUses = 0;
        std::unordered_set<std::string> unlockedPerks;
        bool killXPByLevel = false;
        NumericValue killXPByLevelMin;
        NumericValue killXPByLevelMax;

        //
        // Level=(N)Perk: resolvidos -- NPC-only, nada aqui e'
        // persistido (AddPerk e' idempotente, reaplicado a cada load).
        //
        std::vector<ResolvedNPCPerkEntry> npcPerkLevels;

        //
        // BlockEffectDescription= resolvidos -- ver
        // SkillEffectDescriptionGate em AWAConfigManager.h.
        //
        std::vector<ResolvedDescriptionGate> descriptionGates;

        RE::TESGlobal* resolvedReflectOnGlobal = nullptr;
    };

    // Guards every container below (skills, the lookup indices and the NPC override maps): the combat/magic/menu
    // listeners, Papyrus calls, the menus and ReloadConfig() (LoadSkills) can run on different threads. Recursive
    // because the listeners call back into the public getters, and level-up listeners may too.
    std::recursive_mutex skillsMutex;

    std::vector<ResolvedSkill> skills;

    //
    // NPC generation globals, resolved once in LoadSkills() alongside
    // everything else above.
    //
    NPCSkillGenerationConfig npcGenConfig;

    //
    // Total XP needed to take every configured skill from
    // npcGenConfig.startingLevel up to its own maxLevel, summed across
    // all skills. This is the "AWA skill XP pool" from the design --
    // an NPC's budget is a percentage of this, never an absolute
    // number, so adding/removing skills automatically rebalances
    // everyone without any manual recalibration.
    //
    double totalSkillXPPool = 0.0;

    //
    // progressionXPTable[L] is the cumulative "progression cost" to
    // reach NPC level L, using the same Linear/Power formula as a
    // skill's own XP curve but applied to NPCSkillGenerationConfig's
    // progressionBase/progressionMult/progressionExponent. Normalized
    // against progressionXPTable[100] at lookup time so level 100
    // always means 100% of the pool, regardless of curve shape.
    //
    std::vector<double> progressionXPTable;

    std::vector<SkillManager::SkillLevelListener> levelListeners;

    //
    // Explicit per-NPC overrides set via SkillManager::SetNPCLevel --
    // FormID -> skillName -> forced level. Checked first by
    // ComputeNPCSkillProfile/GetNPCLevel, ahead of the generated
    // profile. Unlike everything else NPC-related, this IS persisted
    // (see Save/Load).
    //
    std::unordered_map<RE::FormID, std::unordered_map<std::string, std::uint32_t>> npcSkillOverrides;

    void Dispatch(const SkillManager::SkillLevelEvent& event) {
        for (auto& listener : levelListeners) {
            listener(event);
        }
    }

    std::vector<SkillManager::SkillMaxedListener> maxedListeners;

    void DispatchMaxed(const SkillManager::SkillMaxedEvent& event) {
        for (auto& listener : maxedListeners) {
            listener(event);
        }
    }

    //
    // Maps a resolved ability's FormID to the index (or indices -- the
    // same ability can feed more than one skill) of every skill that
    // has it in Entries=. Only used for ability-bound sources (no
    // ":FormEditorID" in XPSource=).
    //
    std::unordered_map<RE::FormID, std::vector<std::size_t>> abilityToSkillIndices;

    //
    // Maps (eventType, form FormID) to every (skill index, xpAmount)
    // that should grant XP for it directly -- used for form-bound
    // sources (XPSource=Type:FormEditorID(Amount)), which are
    // deliberately decoupled from Entries=. This is the only way
    // MagicEffectApply can ever grant XP, since that event has no
    // ability/spell to correlate against Entries= at all.
    //
    std::unordered_map<std::uint64_t, std::vector<std::pair<std::size_t, float>>> formBoundSources;

    std::unordered_map<int, std::vector<std::tuple<RE::BGSKeyword*, std::size_t, float>>> keywordBoundSources;

    std::uint64_t MakeFormSourceKey(TriggerType eventType, RE::FormID formID) {
        return (static_cast<std::uint64_t>(eventType) << 32) | formID;
    }

    //
    // Maps EnteredCombat/ExitedCombat/EnteredSearching/ExitedSearching
    // to every (skill index, xpAmount) that should grant XP for it --
    // formless, unlike abilityToSkillIndices/formBoundSources above
    // (see ResolvedSkill::combatStateXP for why). Keyed by the raw
    // underlying TriggerType value since there are only four possible
    // keys here.
    //
    std::unordered_map<int, std::vector<std::pair<std::size_t, float>>> combatStateSources;

    //
    // Union of every skill's persistentNPCFormIDs -- lets every event
    // listener below cheaply bail out for the (overwhelming majority
    // of) actors that aren't persistently tracked by ANY skill, before
    // doing any per-skill work. Built once in LoadSkills(), alongside
    // each skill's own set.
    //
    std::unordered_set<RE::FormID> anyPersistentNPCFormIDs;

    //
    // Cost (in XP) to go from level to level+1. See the comment on
    // SkillConfig::curve/xpBase/xpFactor for the two formulas.
    //
    double CostForLevel(const ResolvedSkill& skill, std::uint32_t level) {
        if (skill.curve == SkillXPCurve::Linear) {
            return static_cast<double>(skill.xpBase) + static_cast<double>(skill.xpFactor) * level;
        }

        return static_cast<double>(skill.xpBase) * std::pow(static_cast<double>(level), skill.xpFactor);
    }

    void BuildXPTable(ResolvedSkill& skill) {
        skill.xpToReachLevel.assign(skill.maxLevel + 1, 0.0);

        for (std::uint32_t level = 1; level < skill.maxLevel; level++) {
            skill.xpToReachLevel[level + 1] = skill.xpToReachLevel[level] + CostForLevel(skill, level);
        }
    }

    //
    // Same shape as CostForLevel, applied to NPCSkillGenerationConfig
    // instead of a skill's own curve -- see progressionXPTable above.
    //
    double ProgressionCostForLevel(std::uint32_t level) {
        if (npcGenConfig.progressionCurve == SkillXPCurve::Linear) {
            return static_cast<double>(npcGenConfig.progressionBase) +
                   static_cast<double>(npcGenConfig.progressionMult) * level;
        }

        return static_cast<double>(npcGenConfig.progressionBase) *
               std::pow(static_cast<double>(level), npcGenConfig.progressionExponent);
    }

    constexpr std::uint32_t kProgressionMaxLevel = 100;

    void BuildProgressionTable() {
        progressionXPTable.assign(kProgressionMaxLevel + 1, 0.0);

        for (std::uint32_t level = 1; level < kProgressionMaxLevel; level++) {
            progressionXPTable[level + 1] = progressionXPTable[level] + ProgressionCostForLevel(level);
        }
    }

    //
    // 0..1 share of the AWA skill XP pool an NPC of this level has to
    // spend. Levels above kProgressionMaxLevel are clamped to 100%.
    //
    double GetProgressionPercent(std::uint32_t npcLevel) {
        if (progressionXPTable.empty() || progressionXPTable.back() <= 0.0) {
            return 0.0;
        }

        std::uint32_t clampedLevel = std::min(npcLevel, kProgressionMaxLevel);

        return progressionXPTable[clampedLevel] / progressionXPTable[kProgressionMaxLevel];
    }

    RE::TESClass* GetNPCClass(RE::Actor* npc) {
        if (!npc) {
            return nullptr;
        }

        auto* base = npc->GetActorBase();

        if (!base) {
            return nullptr;
        }

        return base->npcClass;
    }

    RE::TESCombatStyle* GetNPCCombatStyle(RE::Actor* npc) {
        if (!npc) {
            return nullptr;
        }

        auto* base = npc->GetActorBase();

        if (!base) {
            return nullptr;
        }

        return base->combatStyle;
    }

    //
    // Recomputes and applies every UpdateOnLevelUp= entry for this
    // skill against its CURRENT skill.level -- always an absolute
    // recompute from each entry's snapshotted base (never an
    // incremental add on top of whatever's on the effect right now),
    // so calling this repeatedly (every level-up, plus once after
    // Save-game Load to resync) is always safe and idempotent.
    //
    void ApplyLevelEffects(const ResolvedSkill& skill) {
        for (const auto& effect : skill.levelEffects) {
            if (effect.magicItem) {
                if (effect.index >= effect.magicItem->effects.size()) {
                    continue;
                }

                auto* magicEffect = effect.magicItem->effects[effect.index];

                if (effect.hasMagnitudePerLevel) {
                    float magnitude = effect.baseMagnitude + effect.magnitudePerLevel * static_cast<float>(skill.level);

                    if (effect.magnitudeRoundDown) {
                        magnitude = std::floor(magnitude);
                    }

                    magicEffect->effectItem.magnitude = magnitude;
                }

                if (effect.hasDurationPerLevel) {
                    float duration = static_cast<float>(effect.baseDuration) +
                                     effect.durationPerLevel * static_cast<float>(skill.level);

                    magicEffect->effectItem.duration = static_cast<std::int32_t>(duration);
                }
            } else if (effect.perk && effect.hasValuePerLevel) {
                float value = effect.baseValue + effect.valuePerLevel * static_cast<float>(skill.level);

                if (effect.valueRoundDown) {
                    value = std::floor(value);
                }

                PerkManager::SetEntryValue(effect.perk, effect.index, value);
            }
        }
    }

    class SkillLevelVariableContext : public Expression::IVariableContext {
    public:
        explicit SkillLevelVariableContext(std::uint32_t level) : level(level) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "Level") {
                outValue = static_cast<float>(level);
                return true;
            }

            return false;
        }

    private:
        std::uint32_t level;
    };

    // Syncs every BlockEffectDescription= of this skill with the current skill.level: below requiredLevel it blocks;
    // from it on, it releases (restoring the normal text, with any <Global=...> substituted). Same "sync on every
    // change/load" pattern ApplyLevelEffects already follows: called in the same 3 places.
    void UpdateDescriptionGates(const ResolvedSkill& skill) {
        for (const auto& gate : skill.descriptionGates) {
            MagicManager::SetDescriptionBlocked(gate.effect, skill.level < gate.requiredLevel);
        }
    }

    void UpdateReflectedGlobal(const ResolvedSkill& skill) {
        if (skill.resolvedReflectOnGlobal) {
            skill.resolvedReflectOnGlobal->value = static_cast<float>(skill.level);
        }
    }

    void ApplyGlobalUpdates(const ResolvedSkill& skill) {
        if (skill.globalUpdates.empty()) {
            return;
        }

        SkillLevelVariableContext context(skill.level);

        for (const auto& update : skill.globalUpdates) {
            if (!update.targetGlobal || !update.expression) {
                continue;
            }

            float result = Expression::Evaluate(*update.expression, context);
            logger::info("ApplyGlobalUpdates: writing {} = {}", update.targetGlobal->GetFormEditorID(), result);
            update.targetGlobal->value = Expression::Evaluate(*update.expression, context);
        }
    }

    // Vanilla: each time a skill reaches level N, it grants N points to the character's XP-to-next-level pool (ex:
    // 20->21 grants 21). The SAME rule is reused here, using the AWA Skill's level as the "level reached": it adds them
    // one by one if more than one level was crossed at once (XP big enough to skip several AWA Skill levels in a single
    // call). The threshold (levelThreshold) itself is what the game already maintains natively (75+25*level): there's
    // no need to recompute it, only to read/write the same pool the game already manages.
    void GrantVanillaLevelProgress(std::uint32_t oldLevel, std::uint32_t newLevel) {
        if (newLevel <= oldLevel) {
            return;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            logger::warn("GrantVanillaLevelProgress: no PlayerCharacter singleton");
            return;
        }

        auto* skills = player->GetInfoRuntimeData().skills;

        if (!skills || !skills->data) {
            logger::warn("GrantVanillaLevelProgress: skills/skills->data unavailable");
            return;
        }

        auto* data = skills->data;

        float before = data->xp;

        for (std::uint32_t level = oldLevel + 1; level <= newLevel; level++) {
            data->xp += static_cast<float>(level);
        }

        logger::info("GrantVanillaLevelProgress: xp {} -> {} (threshold={})", before, data->xp, data->levelThreshold);
    }

    //
    // Recomputes skill.level from skill.totalXP against the
    // precomputed table. Cheap linear scan (maxLevel is small), same
    // cost regardless of curve.
    //
    void RecalculateLevel(ResolvedSkill& skill) {
        std::uint32_t newLevel = 1;

        for (std::uint32_t level = 1; level <= skill.maxLevel; level++) {
            if (skill.totalXP >= skill.xpToReachLevel[level]) {
                newLevel = level;
            } else {
                break;
            }
        }

        if (newLevel != skill.level) {
            logger::info("Skill '{}' leveled up: {} -> {}", skill.name, skill.level, newLevel);

            SkillManager::SkillLevelEvent event;
            event.skillName = skill.name;
            event.oldLevel = skill.level;
            event.newLevel = newLevel;

            if (skill.increaseVanillaLevel) {
                GrantVanillaLevelProgress(skill.level, newLevel);
            }

            skill.level = newLevel;

            UpdateReflectedGlobal(skill);
            ApplyLevelEffects(skill);
            ApplyGlobalUpdates(skill);
            UpdateDescriptionGates(skill);

            Dispatch(event);

            if (newLevel == skill.maxLevel) {
                logger::info("Skill '{}' reached max level ({})", skill.name, skill.maxLevel);

                SkillManager::SkillMaxedEvent maxedEvent;
                maxedEvent.skillName = skill.name;
                maxedEvent.maxLevel = skill.maxLevel;

                DispatchMaxed(maxedEvent);
            }
        }
    }

    void ApplyXP(ResolvedSkill& skill, float xpAmount) {
        skill.totalXP += xpAmount;

        // Use counter for perk points (VanillaPerkPoints=false), accumulated with no reset, see GetPerkPointsAvailable.
        // Incremented on every event that grants XP, regardless of xpAmount (1 "use" = 1 event, not 1 XP point).
        skill.perkPointUses++;

        logger::info("Skill '{}' gained {} XP (total={:.1f})", skill.name, xpAmount, skill.totalXP);

        RecalculateLevel(skill);
    }

    //
    // Whether actor is a member of THIS skill's PersistentNPCsList= --
    // checks both the actor's own FormID and its base NPC record's,
    // since either could be what the modder put in the FormList.
    //
    bool IsPersistentNPCForSkill(const ResolvedSkill& skill, RE::Actor* actor) {
        if (!actor || skill.persistentNPCFormIDs.empty()) {
            return false;
        }

        if (skill.persistentNPCFormIDs.contains(actor->GetFormID())) {
            return true;
        }

        auto* base = actor->GetActorBase();

        return base && skill.persistentNPCFormIDs.contains(base->GetFormID());
    }

    //
    // Cheap upfront gate for every OnXForSkills listener below: true
    // for the player, or for an actor that's a member of ANY skill's
    // PersistentNPCsList= (checked against the union set, not each
    // skill individually -- GrantXPForEvent/GrantXPForCombatStateEvent
    // do the actual per-skill IsPersistentNPCForSkill check once we
    // already know which skills are even candidates for the event).
    //
    bool CouldGrantXP(RE::Actor* actor) {
        if (!actor) {
            return false;
        }

        if (actor == RE::PlayerCharacter::GetSingleton()) {
            return true;
        }

        if (anyPersistentNPCFormIDs.contains(actor->GetFormID())) {
            return true;
        }

        auto* base = actor->GetActorBase();

        return base && anyPersistentNPCFormIDs.contains(base->GetFormID());
    }

    //
    // Same math as RecalculateLevel, but for a persistent NPC's own
    // progress entry -- doesn't dispatch SkillLevelEvent/
    // SkillMaxedEvent, since those are player-facing (UI/HUD) and
    // carry no actor to tell an NPC's level-up from the player's.
    //
    void RecalculateNPCProgressLevel(const ResolvedSkill& skill, PersistentNPCProgress& progress) {
        std::uint32_t newLevel = 1;

        for (std::uint32_t level = 1; level <= skill.maxLevel; level++) {
            if (progress.totalXP >= skill.xpToReachLevel[level]) {
                newLevel = level;
            } else {
                break;
            }
        }

        progress.level = newLevel;
    }

    //
    // Persistent-NPC counterpart of ApplyXP -- lazily creates this
    // NPC's progress entry the first time they earn XP for this
    // skill, seeded from whatever GetNPCLevel() already returns for
    // them (the explicit SetNPCLevel override if one exists,
    // otherwise the generated Class/CombatStyle/Priority= profile),
    // so they don't regress the instant they start being tracked for
    // real.
    //
    void ApplyXPToNPC(ResolvedSkill& skill, RE::Actor* npc, float xpAmount) {
        auto formID = npc->GetFormID();
        auto it = skill.persistentNPCProgress.find(formID);

        if (it == skill.persistentNPCProgress.end()) {
            std::uint32_t seedLevel = std::min(SkillManager::GetNPCLevel(npc, skill.name), skill.maxLevel);

            PersistentNPCProgress progress;
            progress.totalXP = skill.xpToReachLevel[seedLevel];
            progress.level = seedLevel;

            it = skill.persistentNPCProgress.emplace(formID, progress).first;

            logger::info("Skill '{}': NPC {:08X} entered persistent tracking at level {}", skill.name, formID,
                         seedLevel);
        }

        it->second.totalXP += xpAmount;

        RecalculateNPCProgressLevel(skill, it->second);

        // Applies Level=(N)Perk: right away for this persistent NPC, without waiting for a reload/new
        // TESObjectLoadedEvent: the same path AWAObjectManager uses for generated NPCs.
        SkillManager::ApplyNPCLevelPerks(npc);

        logger::info("Skill '{}': NPC {:08X} gained {} XP (total={:.1f}, level={})", skill.name, formID, xpAmount,
                     it->second.totalXP, it->second.level);
    }

    // Grants XP for eventType/formID through both paths:
    // - Ability-bound: every skill that has formID in Entries= and an XPSource= entry (with no ":FormEditorID") for
    //   eventType.
    // - Form-bound: every XPSource=Type:FormEditorID(Amount) entry that was resolved to this exact formID, regardless of
    //   Entries=.
    // actor decides WHERE the XP goes for each candidate skill: the player's own totalXP/level if actor is the player,
    // that skill's persistentNPCProgress entry if actor is on ITS PersistentNPCsList=, or nowhere at all otherwise (ex:
    // an ordinary NPC hitting another ordinary NPC).
    //
    // xpMultiplier (default 1.0, so every existing caller is unchanged) multiplies the XP granted on the 3 paths below:
    // today only used by OnItemCraftedForSkills (see ComputeCraftXPMultiplier), so the craft minigame's result
    // (KeySequence) affects XP: 0.5x/0.0x on a FAIL (depending on whether it yielded any item), 1.5x on a PERFECT.
    // Generic enough for any future skill granting XP via XPSource=ItemCrafted:..., without knowing anything about
    // Potions/Oils specifically.
    void GrantXPForEvent(TriggerType eventType, RE::TESForm* eventForm, RE::Actor* actor, float xpMultiplier = 1.0f) {
        bool isPlayer = actor && actor == RE::PlayerCharacter::GetSingleton();
        RE::FormID formID = eventForm ? eventForm->GetFormID() : 0;

        auto abilityIt = abilityToSkillIndices.find(formID);

        if (abilityIt != abilityToSkillIndices.end()) {
            for (auto index : abilityIt->second) {
                auto& skill = skills[index];

                for (const auto& source : skill.xpSources) {
                    if (source.form || source.eventType != eventType) {
                        continue;
                    }

                    if (isPlayer) {
                        ApplyXP(skill, source.xpAmount * xpMultiplier);
                    } else if (IsPersistentNPCForSkill(skill, actor)) {
                        ApplyXPToNPC(skill, actor, source.xpAmount * xpMultiplier);
                    }

                    //
                    // Only one ability-bound XPSource= entry per event
                    // type is expected per skill -- this just skips
                    // the redundant scan. Other skills that also have
                    // this ability keep being processed by the outer loop.
                    //
                    break;
                }
            }
        }

        auto formIt = formBoundSources.find(MakeFormSourceKey(eventType, formID));

        if (formIt != formBoundSources.end()) {
            for (const auto& [index, xpAmount] : formIt->second) {
                auto& skill = skills[index];

                if (isPlayer) {
                    ApplyXP(skill, xpAmount * xpMultiplier);
                } else if (IsPersistentNPCForSkill(skill, actor)) {
                    ApplyXPToNPC(skill, actor, xpAmount * xpMultiplier);
                }
            }
        }

        if (eventForm) {
            auto keywordIt = keywordBoundSources.find(static_cast<int>(eventType));

            if (keywordIt != keywordBoundSources.end()) {
                for (const auto& [keyword, index, xpAmount] : keywordIt->second) {
                    if (!FormUtils::FormHasKeyword(eventForm, keyword)) {
                        continue;
                    }

                    auto& skill = skills[index];

                    if (isPlayer) {
                        ApplyXP(skill, xpAmount * xpMultiplier);
                    } else if (IsPersistentNPCForSkill(skill, actor)) {
                        ApplyXPToNPC(skill, actor, xpAmount * xpMultiplier);
                    }
                }
            }
        }
    }

    //
    // Grants XP for eventType through combatStateSources -- the
    // formless counterpart of GrantXPForEvent, for
    // EnteredCombat/ExitedCombat/EnteredSearching/ExitedSearching.
    // Same actor routing as GrantXPForEvent above.
    //
    void GrantXPForCombatStateEvent(TriggerType eventType, RE::Actor* actor) {
        auto it = combatStateSources.find(static_cast<int>(eventType));

        if (it == combatStateSources.end()) {
            return;
        }

        bool isPlayer = actor && actor == RE::PlayerCharacter::GetSingleton();

        for (const auto& [index, xpAmount] : it->second) {
            auto& skill = skills[index];

            if (isPlayer) {
                ApplyXP(skill, xpAmount);
            } else if (IsPersistentNPCForSkill(skill, actor)) {
                ApplyXPToNPC(skill, actor, xpAmount);
            }
        }
    }

    //
    // The player always levels up skills; an NPC only does if it's on
    // the matching skill's PersistentNPCsList= (see CouldGrantXP for
    // the cheap upfront check, and GrantXPForEvent for the actual
    // per-skill routing).
    //
    void OnCombatHitForSkills(const CombatManager::CombatHitEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!CouldGrantXP(event.attacker)) {
            return;
        }
        if (event.victimDead) {
            return;
        }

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

        if (!eventForm) {
            return;
        }

        GrantXPForEvent(hitType, eventForm, event.attacker);

        //
        // Additive, not exclusive -- an XPSource=HitWeaponMelee(...)
        // still grants XP on power attacks too (handled above); this
        // is only for XPSource entries that specifically want power
        // attacks and nothing else. Mirrors TriggerManager's dispatch.
        //
        if (hitType == TriggerType::HitWeaponMelee && event.powerAttack) {
            GrantXPForEvent(TriggerType::HitWeaponMeleePowerAttack, eventForm, event.attacker);
        }
    }

    void OnSpellCastForSkills(const MagicManager::SpellCastEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!CouldGrantXP(event.caster) || !event.spell) {
            return;
        }

        TriggerType castType = event.self ? TriggerType::SpellCastSelf : TriggerType::SpellCastNotSelf;

        GrantXPForEvent(castType, event.spell, event.caster);
    }

    //
    // MagicEffectApply never has an ability to correlate against
    // Entries= (see the design discussion) -- it only ever reaches
    // skills through formBoundSources, via GrantXPForEvent's
    // form-bound path.
    //
    void OnMagicEffectApplyForSkills(const MagicManager::MagicEffectApplyEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!CouldGrantXP(event.caster) || !event.effect) {
            return;
        }

        GrantXPForEvent(TriggerType::MagicEffectApply, event.effect, event.caster);
    }

    void OnDrinkPotionForSkills(const AlchemyManager::DrinkPotionEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!CouldGrantXP(event.actor) || !event.potion) {
            return;
        }

        GrantXPForEvent(TriggerType::DrinkPotion, event.potion, event.actor);
    }

    // Derives the XP multiplier purely from the fields already in the event (rankShift/quantityBonus/producedNothing):
    // it needs to know NOTHING about the KeySequence minigame itself, only what AlchemyMenu::finishKeySequenceMinigame
    // (script.js) already embeds in any craft: rankShift<0 only happens on a FAIL (0.5x, or 0.0x if producedNothing,
    // see ApplyFormTransform/ItemCraftedEvent, AWAObjectManager.h); rankShift>0 OR quantityBonus>0 only happens on a
    // PERFECT (1.5x); any other combination (including normal vanilla crafting and Fast Craft, which never touch those
    // 2 fields) stays at 1.0x, unchanged. Generic enough for any future Alchemy skill, not just Oils/Potions: it only
    // needs XPSource=ItemCrafted:... configured.
    float ComputeCraftXPMultiplier(const ObjectManager::ItemCraftedEvent& event) {
        if (event.rankShift < 0 || event.quantityBonus < 0) {
            return event.producedNothing ? 0.0f : 0.5f;
        }

        if (event.rankShift > 0 || event.quantityBonus > 0) {
            return 1.5f;
        }

        return 1.0f;
    }

    void OnItemCraftedForSkills(ObjectManager::ItemCraftedEvent& event) {
        std::lock_guard lock(skillsMutex);

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!CouldGrantXP(player) || !event.craftedItem) {
            return;
        }

        GrantXPForEvent(TriggerType::ItemCrafted, event.craftedItem, player, ComputeCraftXPMultiplier(event));
    }

    //
    // Maps CombatStateEvent's transition onto the shared TriggerType
    // vocabulary; Unchanged (including the "no previous state yet"
    // case) doesn't correspond to any of the four types, so it's
    // simply not dispatched. Same player-or-persistent-NPC gate as
    // every other listener above.
    //
    void OnCombatStateForSkills(const CombatManager::CombatStateEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!CouldGrantXP(event.actor)) {
            return;
        }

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
            default:
                return;
        }

        GrantXPForCombatStateEvent(eventType, event.actor);
    }

    // The creature's keyword for Kill:/SkinCreature: counts if on the ActorBase OR the Race (most creature keywords
    // live on the Race, but a specific NPC may have its own).
    bool CreatureHasKeyword(RE::Actor* creature, RE::BGSKeyword* keyword) {
        if (!creature || !keyword) {
            return false;
        }

        if (auto* base = creature->GetActorBase(); base && base->HasKeyword(keyword)) {
            return true;
        }

        auto* race = creature->GetRace();
        return race && race->HasKeyword(keyword);
    }

    //
    // Multiplicador de XP do Kill pra ESTA skill: nivel da criatura /
    // nivel do player (so' se KillXPByLevel=true; senao 1.0). Min/Max
    // sao lidos ao vivo (podem ser Global). Max <= 0 = sem teto.
    //
    float KillLevelScale(const ResolvedSkill& skill, RE::Actor* creature, RE::Actor* player) {
        if (!skill.killXPByLevel || !creature || !player) {
            return 1.0f;
        }

        float playerLevel = std::max(1.0f, static_cast<float>(player->GetLevel()));
        float scale = static_cast<float>(creature->GetLevel()) / playerLevel;

        float minScale = std::max(0.0f, ConfigUtils::GetNumericValue(skill.killXPByLevelMin));
        float maxScale = ConfigUtils::GetNumericValue(skill.killXPByLevelMax);

        scale = std::max(scale, minScale);

        if (maxScale > 0.0f) {
            scale = std::min(scale, maxScale);
        }

        return scale;
    }

    void GrantXPForCreatureEvent(TriggerType eventType, RE::Actor* creature, RE::Actor* player) {
        if (!creature || !player) {
            return;
        }

        const bool scaleByLevel = eventType == TriggerType::Kill;

        auto grant = [&](std::size_t index, float xpAmount) {
            auto& skill = skills[index];
            ApplyXP(skill, scaleByLevel ? xpAmount * KillLevelScale(skill, creature, player) : xpAmount);
        };

        RE::TESForm* forms[] = {creature->GetRace(), creature->GetActorBase()};

        for (auto* form : forms) {
            if (!form) {
                continue;
            }

            auto formIt = formBoundSources.find(MakeFormSourceKey(eventType, form->GetFormID()));

            if (formIt == formBoundSources.end()) {
                continue;
            }

            for (const auto& [index, xpAmount] : formIt->second) {
                grant(index, xpAmount);
            }
        }

        auto keywordIt = keywordBoundSources.find(static_cast<int>(eventType));

        if (keywordIt == keywordBoundSources.end()) {
            return;
        }

        for (const auto& [keyword, index, xpAmount] : keywordIt->second) {
            if (CreatureHasKeyword(creature, keyword)) {
                grant(index, xpAmount);
            }
        }
    }

    void OnDeathForSkills(const CombatManager::DeathEvent& event) {
        std::lock_guard lock(skillsMutex);

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!event.killedByPlayerSide || !event.victim || !player) {
            return;
        }

        GrantXPForCreatureEvent(TriggerType::Kill, event.victim, player);
    }

    void OnSkinCreatureForSkills(const SkinningManager::SkinCreatureEvent& event) {
        std::lock_guard lock(skillsMutex);

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return;
        }

        GrantXPForCombatStateEvent(TriggerType::SkinCreature, player);  // SkinCreature(X) formless
        GrantXPForCreatureEvent(TriggerType::SkinCreature, event.creature, player);
    }

    //
    // One candidate skill for a given NPC profile -- eligible (priority
    // >= 0) and matched to that NPC's class.
    //
    struct SkillCandidate {
        std::size_t skillIndex = 0;
        float priority = 0.0f;
    };

    //
    // Total XP a skill can receive from the NPC budget: the distance
    // between npcGenConfig.startingLevel and the skill's own maxLevel.
    // Clamped to 0 if startingLevel is already at or past maxLevel
    // (degenerate .ini config, but shouldn't crash).
    //
    double SkillGrowthRoom(const ResolvedSkill& skill) {
        std::uint32_t startLevel = std::min(npcGenConfig.startingLevel, skill.maxLevel);

        return skill.xpToReachLevel[skill.maxLevel] - skill.xpToReachLevel[startLevel];
    }

    std::uint32_t LevelForXP(const ResolvedSkill& skill, double xpAboveStart) {
        std::uint32_t startLevel = std::min(npcGenConfig.startingLevel, skill.maxLevel);
        double totalXP = skill.xpToReachLevel[startLevel] + xpAboveStart;

        std::uint32_t level = startLevel;

        for (std::uint32_t candidate = startLevel; candidate <= skill.maxLevel; candidate++) {
            if (totalXP >= skill.xpToReachLevel[candidate]) {
                level = candidate;
            } else {
                break;
            }
        }

        return level;
    }

    //
    // Computes every skill level for npc's Class+CombatStyle+Level,
    // from scratch, every call -- nothing here is cached or persisted
    // (see SkillManager::GetNPCLevel's comment). Only skills where npc's
    // Class and/or CombatStyle match at least one Priority= entry (and
    // the sum of every matching entry isn't negative) show up in the
    // result at all.
    //
    // Distribution is proportional to (summed) Priority among every
    // eligible Priority > 0 skill, with overflow from any skill that
    // hits its own maxLevel getting redistributed (proportionally,
    // again) among the skills still under their cap -- repeated until
    // either the whole budget is spent or every eligible skill is maxed.
    //
    std::unordered_map<std::string, std::uint32_t> ComputeNPCSkillProfile(RE::Actor* npc) {
        std::unordered_map<std::string, std::uint32_t> result;

        if (!npc) {
            return result;
        }

        auto* npcClass = GetNPCClass(npc);
        auto* npcCombatStyle = GetNPCCombatStyle(npc);

        std::vector<SkillCandidate> candidates;

        for (std::size_t i = 0; i < skills.size(); i++) {
            const auto& skill = skills[i];

            //
            // An NPC can match up to two entries for the same skill
            // (its Class and its CombatStyle) -- both get added
            // together before the < 0 / == 0 / > 0 rule is applied to
            // the sum. See SkillPriorityEntry.
            //
            bool anyMatch = false;
            float summedPriority = 0.0f;

            for (const auto& p : skill.priorities) {
                bool matchesThis =
                    (p.classForm && p.classForm == npcClass) || (p.combatStyle && p.combatStyle == npcCombatStyle);

                if (matchesThis) {
                    anyMatch = true;
                    summedPriority += p.priority;
                }
            }

            //
            // No matching entry at all = not eligible (Priority= is an
            // explicit allow-list -- see SkillPriorityEntry).
            //
            if (!anyMatch || summedPriority < 0.0f) {
                continue;
            }

            //
            // Eligible -- starts at StartingLevel regardless of
            // whether it ever grows.
            //
            result[skill.name] = std::min(npcGenConfig.startingLevel, skill.maxLevel);

            candidates.push_back({i, summedPriority});
        }

        std::vector<SkillCandidate> active;

        for (const auto& c : candidates) {
            if (c.priority > 0.0f) {
                active.push_back(c);
            }
        }

        if (active.empty()) {
            return result;
        }

        double budget = totalSkillXPPool * GetProgressionPercent(npc->GetLevel());

        std::unordered_map<std::size_t, double> xpGiven;

        //
        // Water-filling: split the remaining budget proportionally to
        // Priority among the still-active skills; any skill that would
        // overflow its own maxLevel this round gets capped instead and
        // drops out of "active", and whatever it didn't use goes back
        // into the pot for the next round. Repeats until the budget
        // runs dry or nothing is active anymore.
        //
        while (!active.empty() && budget > 0.0001) {
            double totalPriority = 0.0;

            for (const auto& c : active) {
                totalPriority += c.priority;
            }

            if (totalPriority <= 0.0) {
                break;
            }

            std::vector<std::size_t> capped;
            double spent = 0.0;

            for (const auto& c : active) {
                double share = budget * (c.priority / totalPriority);
                double already = xpGiven[c.skillIndex];
                double roomLeft = SkillGrowthRoom(skills[c.skillIndex]) - already;

                if (share >= roomLeft) {
                    xpGiven[c.skillIndex] = already + roomLeft;
                    spent += roomLeft;
                    capped.push_back(c.skillIndex);
                } else {
                    xpGiven[c.skillIndex] = already + share;
                    spent += share;
                }
            }

            budget -= spent;

            if (capped.empty()) {
                //
                // Nothing hit its cap this round -- the whole budget
                // was distributed cleanly, no overflow to redistribute.
                //
                break;
            }

            active.erase(std::remove_if(active.begin(), active.end(),
                                        [&](const SkillCandidate& c) {
                                            return std::find(capped.begin(), capped.end(), c.skillIndex) !=
                                                   capped.end();
                                        }),
                         active.end());
        }

        for (const auto& [skillIndex, xp] : xpGiven) {
            result[skills[skillIndex].name] = LevelForXP(skills[skillIndex], xp);
        }

        return result;
    }

    void OnMenuOpenCloseForSkills(const VanillaMenuManager::MenuOpenCloseEvent& event) {
        std::lock_guard lock(skillsMutex);

        if (!event.opening || event.menuName != RE::MagicMenu::MENU_NAME) {
            return;
        }

        // The only place where a blocked MagicEffect description (via a Skill's OR a Perk's BlockEffectDescription=) is
        // really visible to the player. A perk granted outside our system (console, another mod) only gets HasPerk()
        // checked again here or on our own Skill Menu's toggle (see SyncOwnedPerks above): without this, the description
        // would stay stale until someone happened to open the Skill Menu.
        SkillManager::SyncOwnedPerks();
    }

}  // namespace

void SkillManager::RegisterListener(SkillLevelListener listener) { levelListeners.push_back(std::move(listener)); }

void SkillManager::RegisterMaxedListener(SkillMaxedListener listener) { maxedListeners.push_back(std::move(listener)); }

std::uint32_t SkillManager::GetLevel(const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        return 0;
    }

    return it->level;
}

double SkillManager::GetTotalXP(const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        return 0.0;
    }

    return it->totalXP;
}

double SkillManager::GetXPForNextLevel(const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        return 0.0;
    }

    if (it->level >= it->maxLevel) {
        return it->totalXP;
    }

    return it->xpToReachLevel[it->level + 1];
}

std::uint32_t SkillManager::GetNPCLevel(RE::Actor* npc, const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    if (npc) {
        auto formIt = npcSkillOverrides.find(npc->GetFormID());

        if (formIt != npcSkillOverrides.end()) {
            auto skillIt = formIt->second.find(skillName);

            if (skillIt != formIt->second.end()) {
                return skillIt->second;
            }
        }

        //
        // Persistent NPC progress -- if this NPC has already earned
        // real XP for this specific skill (see ApplyXPToNPC), that
        // takes precedence over the generated Class/CombatStyle/
        // Priority= profile below (but not over an explicit
        // SetNPCLevel override, checked above).
        //
        auto skillIt = std::find_if(skills.begin(), skills.end(),
                                    [&](const ResolvedSkill& skill) { return skill.name == skillName; });

        if (skillIt != skills.end()) {
            auto progressIt = skillIt->persistentNPCProgress.find(npc->GetFormID());

            if (progressIt != skillIt->persistentNPCProgress.end()) {
                return progressIt->second.level;
            }
        }
    }

    auto profile = ComputeNPCSkillProfile(npc);

    auto it = profile.find(skillName);

    return it != profile.end() ? it->second : 0;
}

void SkillManager::SetLevel(const std::string& skillName, std::uint32_t level) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        logger::warn("SetLevel: unknown skill '{}'", skillName);
        return;
    }

    std::uint32_t clampedLevel = std::clamp(level, 1u, it->maxLevel);

    it->totalXP = it->xpToReachLevel[clampedLevel];

    RecalculateLevel(*it);
}

void SkillManager::SetNPCLevel(RE::Actor* npc, const std::string& skillName, std::uint32_t level) {
    std::lock_guard lock(skillsMutex);

    if (!npc) {
        return;
    }

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        logger::warn("SetNPCLevel: unknown skill '{}'", skillName);
        return;
    }

    std::uint32_t clampedLevel = std::min(level, it->maxLevel);

    npcSkillOverrides[npc->GetFormID()][skillName] = clampedLevel;
}

void SkillManager::ClearNPCLevelOverride(RE::Actor* npc, const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    if (!npc) {
        return;
    }

    auto formIt = npcSkillOverrides.find(npc->GetFormID());

    if (formIt == npcSkillOverrides.end()) {
        return;
    }

    formIt->second.erase(skillName);

    //
    // Nothing left for this NPC at all -- drop the (now empty) entry
    // instead of leaving it around forever.
    //
    if (formIt->second.empty()) {
        npcSkillOverrides.erase(formIt);
    }
}

namespace {
    //
    // Acha a entrada Perk= de skillName/perkEditorID dentro de
    // [SkillTree:] -- nullptr se a skill nao tem arvore, ou o perk nao
    // esta nela.
    //
    const SkillTreePerkEntry* FindTreeEntry(const std::string& skillName, const std::string& perkEditorID) {
        for (const auto& tree : ConfigManager::GetSkillTrees()) {
            if (tree.skillName != skillName) {
                continue;
            }

            for (const auto& entry : tree.perks) {
                if (entry.perkName == perkEditorID) {
                    return &entry;
                }
            }
        }

        return nullptr;
    }

    //
    // true se pelo menos um grupo E de 'requirements' esta totalmente
    // contido em 'unlocked' -- grupos vazios (sem Requires=) contam
    // como satisfeitos automaticamente.
    //
    bool RequirementGroupsSatisfied(const std::vector<std::vector<std::string>>& requirements,
                                    const std::unordered_set<std::string>& unlocked) {
        if (requirements.empty()) {
            return true;
        }

        for (const auto& andGroup : requirements) {
            bool allMet = true;

            for (const auto& required : andGroup) {
                if (!unlocked.contains(required)) {
                    allMet = false;
                    break;
                }
            }

            if (allMet) {
                return true;
            }
        }

        return false;
    }
}

std::uint32_t SkillManager::GetPerkPointsAvailable(const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        return 0;
    }

    if (it->vanillaPerkPoints) {
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return 0;
        }

        // Perk points aren't an ActorValue in this fork: they're a field directly on PlayerCharacter::GameStateData
        // (perkCount, int8_t), exposed via GetGameStatsData(). Negative should never happen, but int8_t allows it: clamped
        // to 0 for safety.
        std::int8_t points = player->GetGameStatsData().perkCount;

        return points > 0 ? static_cast<std::uint32_t>(points) : 0;
    }

    if (it->usesPerPoint <= 0.0f) {
        return 0;
    }

    std::uint32_t earned = static_cast<std::uint32_t>(static_cast<double>(it->perkPointUses) / it->usesPerPoint);
    std::uint32_t spent = static_cast<std::uint32_t>(it->unlockedPerks.size());

    return earned > spent ? earned - spent : 0;
}

std::uint32_t SkillManager::GetPerkPointsSpent(const std::string& skillName) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    return it != skills.end() ? static_cast<std::uint32_t>(it->unlockedPerks.size()) : 0;
}

bool SkillManager::IsPerkUnlocked(const std::string& skillName, const std::string& perkEditorID) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    return it != skills.end() && it->unlockedPerks.contains(perkEditorID);
}

bool SkillManager::ArePerkRequirementsMet(const std::string& skillName, const std::string& perkEditorID) {
    std::lock_guard lock(skillsMutex);

    auto it =
        std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        return false;
    }

    const auto* entry = FindTreeEntry(skillName, perkEditorID);

    if (!entry) {
        return false;
    }

    if (it->level < entry->level) {
        return false;
    }

    return RequirementGroupsSatisfied(entry->requirements, it->unlockedPerks);
}

bool SkillManager::TryUnlockPerk(const std::string& skillName, const std::string& perkEditorID) {
    std::lock_guard lock(skillsMutex);

    auto it = std::find_if(skills.begin(), skills.end(), [&](ResolvedSkill& skill) { return skill.name == skillName; });

    if (it == skills.end()) {
        logger::error("TryUnlockPerk: unknown skill '{}'", skillName);
        return false;
    }

    if (it->unlockedPerks.contains(perkEditorID)) {
        logger::info("TryUnlockPerk: '{}' already unlocked on skill '{}'", perkEditorID, skillName);
        return false;
    }

    if (!ArePerkRequirementsMet(skillName, perkEditorID)) {
        logger::info("TryUnlockPerk: requirements not met for '{}' on skill '{}'", perkEditorID, skillName);
        return false;
    }

    if (GetPerkPointsAvailable(skillName) == 0) {
        logger::info("TryUnlockPerk: no perk points available on skill '{}'", skillName);
        return false;
    }

    auto* perk = FormUtils::LookupRef<RE::BGSPerk>(perkEditorID);

    if (!perk) {
        logger::error("TryUnlockPerk: unknown perk '{}'", perkEditorID);
        return false;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return false;
    }

    player->AddPerk(perk);

    if (it->vanillaPerkPoints) {
        auto& gameStats = player->GetGameStatsData();

        if (gameStats.perkCount > 0) {
            gameStats.perkCount -= 1;
        }
    }

    it->unlockedPerks.insert(perkEditorID);

    PerkManager::SyncDescriptionGates();

    logger::info("Skill '{}': unlocked perk '{}'", skillName, perkEditorID);

    return true;
}

void SkillManager::SyncOwnedPerks() {
    std::lock_guard lock(skillsMutex);

    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return;
    }

    const auto& trees = ConfigManager::GetSkillTrees();

    for (auto& skill : skills) {
        auto treeIt =
            std::find_if(trees.begin(), trees.end(), [&](const auto& t) { return t.skillName == skill.name; });

        if (treeIt == trees.end()) {
            continue;
        }

        for (const auto& entry : treeIt->perks) {
            if (skill.unlockedPerks.contains(entry.perkName)) {
                continue;
            }

            auto* perk = FormUtils::LookupRef<RE::BGSPerk>(entry.perkName);

            if (!perk) {
                continue;
            }

            if (player->HasPerk(perk)) {
                skill.unlockedPerks.insert(entry.perkName);

                logger::info(
                    "SyncOwnedPerks: '{}' already owned on skill '{}' (granted outside TryUnlockPerk) -- marking as "
                    "unlocked",
                    entry.perkName, skill.name);
            }
        }
    }

    PerkManager::SyncDescriptionGates();
}

void SkillManager::ApplyNPCLevelPerks(RE::Actor* npc) {
    std::lock_guard lock(skillsMutex);

    if (!npc || npc->IsPlayerRef()) {
        return;
    }

    for (auto& skill : skills) {
        if (skill.npcPerkLevels.empty()) {
            continue;
        }

        std::uint32_t npcLevel = GetNPCLevel(npc, skill.name);

        if (npcLevel == 0) {
            continue;
        }

        for (const auto& entry : skill.npcPerkLevels) {
            if (npcLevel >= entry.level && entry.perk && !npc->HasPerk(entry.perk)) {
                npc->AddPerk(entry.perk);
            }
        }
    }
}

void SkillManager::LoadSkills() {
    std::lock_guard lock(skillsMutex);

    struct SavedSkillProgress {
        double totalXP = 0.0;
        std::uint32_t level = 1;
        std::unordered_map<RE::FormID, PersistentNPCProgress> persistentNPCProgress;

        // Perk tree: needs the same preserve/restore care as totalXP/level above, otherwise a .ini hot-reload would zero
        // the player's already unlocked perks.
        std::uint64_t perkPointUses = 0;
        std::unordered_set<std::string> unlockedPerks;
    };

    std::unordered_map<std::string, SavedSkillProgress> savedProgress;

    for (auto& oldSkill : skills) {
        savedProgress[oldSkill.name] = {oldSkill.totalXP, oldSkill.level, std::move(oldSkill.persistentNPCProgress),
                                        oldSkill.perkPointUses, std::move(oldSkill.unlockedPerks)};
    }

    skills.clear();
    abilityToSkillIndices.clear();
    formBoundSources.clear();
    combatStateSources.clear();
    anyPersistentNPCFormIDs.clear();

    for (auto& config : ConfigManager::GetMutableSkills()) {
        //
        // Unlike the other filters throughout the .ini, XPSource= has
        // no "empty means no filter" fallback -- a skill with no XP
        // source can never level up, so we refuse to install it.
        //
        if (config.xpSources.empty()) {
            ConfigLog::Get()->error("Skill '{}': XPSource= cannot be empty, ignoring the skill", config.name);
            continue;
        }

        ResolvedSkill skill;
        skill.name = config.name;

        if (config.curveUsesGlobalForm) {
            ConfigUtils::ResolveNumericValue(config.curveGlobalCode);

            if (!config.curveGlobalCode.globalEditorID.empty() && !config.curveGlobalCode.resolvedGlobal) {
                ConfigLog::Get()->error("Skill '{}': XPCurve Global '{}' could not be resolved", config.name,
                                        config.curveGlobalCode.globalEditorID);
            }

            float code = ConfigUtils::GetNumericValue(config.curveGlobalCode);

            //
            // Only a live (resolved) Global can hold a bad value -- the
            // fallback code baked in at parse time always comes from the
            // fixed Linear/Power table, so it's never out of range.
            //
            if (config.curveGlobalCode.resolvedGlobal) {
                int rounded = static_cast<int>(std::lround(code));

                if (rounded != 0 && rounded != 1) {
                    ConfigLog::Get()->warn(
                        "Skill '{}': XPCurve Global '{}' has an out-of-range value ({}), resetting it to 0 (Linear)",
                        config.name, config.curveGlobalCode.globalEditorID, rounded);

                    config.curveGlobalCode.resolvedGlobal->value = 0.0f;
                    code = 0.0f;
                }
            }

            skill.curve = ConfigUtils::XPCurveCodeToEnum(code);
        } else {
            skill.curve = config.curve;
        }

        //
        // MaxLevel/XPBase/XPFactor are each a NumericValue now
        // (literal or Global:Name) -- resolve the Global once here and
        // read the actual number back with GetNumericValue.
        //
        ConfigUtils::ResolveNumericValue(config.maxLevel);
        ConfigUtils::ResolveNumericValue(config.xpBase);
        ConfigUtils::ResolveNumericValue(config.xpFactor);

        skill.xpBase = ConfigUtils::GetNumericValue(config.xpBase);
        skill.xpFactor = ConfigUtils::GetNumericValue(config.xpFactor);

        auto resolvedMaxLevel = static_cast<std::uint32_t>(ConfigUtils::GetNumericValue(config.maxLevel));
        skill.maxLevel = resolvedMaxLevel > 0 ? resolvedMaxLevel : 100;

        //
        // Perk tree -- pontos (vanilla ou proprios) e Level=(N)Perk:
        // NPC-only. Ver SkillMenu/AWAObjectManager pro resto do
        // sistema.
        //
        skill.vanillaPerkPoints = config.vanillaPerkPoints;

        ConfigUtils::ResolveNumericValue(config.usesPerPoint);
        skill.usesPerPoint = ConfigUtils::GetNumericValue(config.usesPerPoint);

        skill.increaseVanillaLevel = config.increaseVanillaLevel;

        skill.killXPByLevel = config.killXPByLevel;
        skill.killXPByLevelMin = config.killXPByLevelMin;
        skill.killXPByLevelMax = config.killXPByLevelMax;
        ConfigUtils::ResolveNumericValue(skill.killXPByLevelMin);
        ConfigUtils::ResolveNumericValue(skill.killXPByLevelMax);

        for (const auto& npcPerkEntry : config.npcPerkLevels) {
            auto* npcPerk = FormUtils::LookupRef<RE::BGSPerk>(npcPerkEntry.perkName);

            if (!npcPerk) {
                ConfigLog::Get()->warn("Skill '{}': Level=({})Perk:{} references unknown perk, skipping", config.name,
                                       npcPerkEntry.level, npcPerkEntry.perkName);
                continue;
            }

            skill.npcPerkLevels.push_back({npcPerkEntry.level, npcPerk});
        }

        for (const auto& gate : config.descriptionGates) {
            auto* gateEffect = FormUtils::LookupRef<RE::EffectSetting>(gate.effectName);

            if (!gateEffect) {
                ConfigLog::Get()->warn(
                    "Skill '{}': BlockEffectDescription references unknown MagicEffect '{}', skipping", config.name,
                    gate.effectName);
                continue;
            }

            MagicManager::RegisterDescriptionTarget(gateEffect);
            skill.descriptionGates.push_back({gate.requiredLevel, gateEffect});
        }

        //
        // PersistentNPCsList= -- resolve the FormList once here and
        // just take every member form's own FormID directly (covers
        // both an actor reference and a base NPC record without
        // needing to know which one the modder used -- see
        // IsPersistentNPCForSkill). Also feeds anyPersistentNPCFormIDs
        // below, once this skill's set is built.
        //
        if (!config.persistentNPCsList.empty()) {
            auto* list = FormUtils::LookupRef<RE::BGSListForm>(config.persistentNPCsList);

            if (!list) {
                ConfigLog::Get()->warn("Skill '{}': could not resolve PersistentNPCsList '{}', ignoring it", config.name,
                             config.persistentNPCsList);
            } else {
                for (auto* form : list->forms) {
                    if (form) {
                        skill.persistentNPCFormIDs.insert(form->GetFormID());
                    }
                }

                ConfigLog::Get()->info("Skill '{}': PersistentNPCsList '{}' resolved with {} member(s)", config.name,
                             config.persistentNPCsList, skill.persistentNPCFormIDs.size());
            }
        }

        //
        // Resolve each source's optional ":FormEditorID" now, once.
        // Form-bound entries (formEditorID set) get wired into
        // formBoundSources below, once we know this skill's index.
        //
        for (auto& source : config.xpSources) {
            //
            // EnteredCombat/ExitedCombat/EnteredSearching/ExitedSearching
            // have no concrete form behind them at all (see the
            // TriggerType comment in AWAConfigManager.h) -- they can't
            // go through the ability-bound/form-bound path below, so
            // they're collected separately (see combatStateXP) and
            // fanned out into the global combatStateSources map once
            // this skill's index is known, further down.
            //
            const bool isCombatState =
                source.eventType == TriggerType::EnteredCombat || source.eventType == TriggerType::ExitedCombat ||
                source.eventType == TriggerType::EnteredSearching || source.eventType == TriggerType::ExitedSearching;

            // SkinCreature sem :Form = "qualquer skinning" (mesmo caminho formless dos eventos de combate)
            const bool isSkinFormless = source.eventType == TriggerType::SkinCreature && source.formEditorID.empty();

            if (source.eventType == TriggerType::Kill && source.formEditorID.empty()) {
                ConfigLog::Get()->warn(
                    "Skill '{}': XPSource=Kill needs ':RaceEditorID' or ':KeywordEditorID' (ex: Kill:MyKeyword(10)) "
                    "-- ignoring this entry",
                    config.name);
                continue;
            }

            if (isCombatState || isSkinFormless) {
                if (isCombatState && !source.formEditorID.empty()) {
                    ConfigLog::Get()->warn("Skill '{}': XPSource={} has no concrete form, ':{}' is ignored", config.name,
                                 source.formEditorID, source.formEditorID);
                }

                ConfigUtils::ResolveNumericValue(source.xpAmount);

                skill.combatStateXP.emplace_back(source.eventType, ConfigUtils::GetNumericValue(source.xpAmount));
                continue;
            }

            ResolvedXPSource resolvedSource;
            resolvedSource.eventType = source.eventType;

            ConfigUtils::ResolveNumericValue(source.xpAmount);
            resolvedSource.xpAmount = ConfigUtils::GetNumericValue(source.xpAmount);

            if (!source.formEditorID.empty()) {
                // Same automatic classification TriggerEvent= already uses: tries Keyword first (lets
                // XPSource=ItemCrafted:MyKeyword(15) cover any form with that keyword, without listing each one), falls back to the
                // generic form otherwise.
                if (auto* keyword = FormUtils::LookupRef<RE::BGSKeyword>(source.formEditorID)) {
                    resolvedSource.keyword = keyword;
                } else {
                    resolvedSource.form = FormUtils::LookupRef<RE::TESForm>(source.formEditorID);

                    if (!resolvedSource.form) {
                        ConfigLog::Get()->warn(
                            "Skill '{}': could not resolve form or keyword '{}' for an XPSource entry, ignoring it",
                            config.name, source.formEditorID);
                        continue;
                    }
                }
            } else if (source.eventType == TriggerType::MagicEffectApply) {
                //
                // MagicEffectApply has no ability to correlate against
                // Entries= at all (see the design discussion) -- without
                // a specific form, this entry can never grant XP.
                //
                ConfigLog::Get()->warn(
                    "Skill '{}': XPSource=MagicEffectApply with no :FormEditorID will never grant XP (that "
                    "event can't be matched against Entries=) -- use MagicEffectApply:SomeEffectEditorID(...) instead",
                    config.name);
                continue;
            }

            skill.xpSources.push_back(resolvedSource);
        }

        if (skill.xpSources.empty() && skill.combatStateXP.empty()) {
            ConfigLog::Get()->warn("Skill '{}' has no valid XPSource entries, skipping", config.name);
            continue;
        }

        if (skill.xpBase <= 0.0f && (skill.curve == SkillXPCurve::Power || skill.xpFactor <= 0.0f)) {
            ConfigLog::Get()->warn(
                "Skill '{}': XPBase/XPFactor look unset (cost per level would be 0) -- the skill will "
                "hit MaxLevel on the very first XP gain",
                config.name);
        }

        BuildXPTable(skill);

        //
        // Priority= entries, resolved once here so NPC profile
        // generation is a pointer compare instead of a string compare.
        // p.type ("Class"/"CombatStyle", from the required prefix) says
        // exactly which one to resolve -- no more try-Class-then-
        // CombatStyle guessing.
        //
        for (const auto& p : config.priorities) {
            ResolvedPriorityEntry resolved;
            resolved.priority = p.priority;

            if (p.type == "Class") {
                resolved.classForm = FormUtils::LookupRef<RE::TESClass>(p.name);
            } else if (p.type == "CombatStyle") {
                resolved.combatStyle = FormUtils::LookupRef<RE::TESCombatStyle>(p.name);
            }

            if (!resolved.classForm && !resolved.combatStyle) {
                ConfigLog::Get()->warn("Skill '{}': could not resolve '{}:{}' for a Priority entry, ignoring it", config.name,
                             p.type, p.name);
                continue;
            }

            skill.priorities.push_back(resolved);
        }

        //
        // UpdateOnLevelUp= entries -- each one needs the resolved
        // RE::MagicItem* (via GetAbilityInput, same lookup Entries=
        // uses below) or RE::BGSPerk* (via LookupByEditorID, same as
        // PerkManager::InstallPerks()) the reference names. Runs after
        // AbilityManager::InstallAbilities()/PerkManager::InstallPerks()
        // (guaranteed by call order in plugin.cpp), so whatever gets
        // snapshotted as base*/here already reflects DefaultMagnitude=/
        // DefaultDuration=/DefaultValue= (or the form's native CK
        // value, if none was set).
        //
        for (const auto& levelEffect : config.levelEffects) {
            if (levelEffect.isPerk) {
                auto* perk = FormUtils::LookupRef<RE::BGSPerk>(levelEffect.targetName);

                if (!perk) {
                    ConfigLog::Get()->warn("Skill '{}': UpdateOnLevelUp references unknown perk 'Perk:{}', ignoring it",
                                 config.name, levelEffect.targetName);
                    continue;
                }

                float baseValue = 0.0f;

                if (!PerkManager::GetEntryValue(perk, levelEffect.index, baseValue)) {
                    ConfigLog::Get()->warn(
                        "Skill '{}': UpdateOnLevelUp Entry index {} on perk '{}' isn't a single-value Entry Point "
                        "Perk Entry (or is out of range), ignoring this entry",
                        config.name, levelEffect.index, levelEffect.targetName);
                    continue;
                }

                ResolvedSkillLevelEffect resolved;
                resolved.perk = perk;
                resolved.index = levelEffect.index;

                NumericValue perLevel = levelEffect.valuePerLevel;
                ConfigUtils::ResolveNumericValue(perLevel);

                resolved.hasValuePerLevel = true;
                resolved.valuePerLevel = ConfigUtils::GetNumericValue(perLevel);
                resolved.valueRoundDown = levelEffect.valueRoundDown;
                resolved.baseValue = baseValue;

                skill.levelEffects.push_back(resolved);

                continue;
            }

            auto* ability = ConfigManager::GetAbilityInput(levelEffect.targetName);

            if (!ability) {
                ConfigLog::Get()->warn("Skill '{}': UpdateOnLevelUp references unknown ability 'Ability:{}', ignoring it",
                             config.name, levelEffect.targetName);
                continue;
            }

            auto* form = FormUtils::ResolveForm(*ability);
            auto* magicItem = form ? form->As<RE::MagicItem>() : nullptr;

            if (!magicItem) {
                ConfigLog::Get()->warn(
                    "Skill '{}': UpdateOnLevelUp's ability '{}' isn't a Spell/Potion/Poison, ignoring this entry",
                    config.name, levelEffect.targetName);
                continue;
            }

            if (levelEffect.index >= magicItem->effects.size()) {
                ConfigLog::Get()->warn(
                    "Skill '{}': UpdateOnLevelUp Effect index {} is out of range for ability '{}' ({} effect(s)), "
                    "ignoring this entry",
                    config.name, levelEffect.index, levelEffect.targetName, magicItem->effects.size());
                continue;
            }

            ResolvedSkillLevelEffect resolved;
            resolved.magicItem = magicItem;
            resolved.index = levelEffect.index;

            auto* magicEffect = magicItem->effects[levelEffect.index];

            if (levelEffect.hasMagnitudePerLevel) {
                NumericValue perLevel = levelEffect.magnitudePerLevel;
                ConfigUtils::ResolveNumericValue(perLevel);

                resolved.hasMagnitudePerLevel = true;
                resolved.magnitudePerLevel = ConfigUtils::GetNumericValue(perLevel);
                resolved.magnitudeRoundDown = levelEffect.magnitudeRoundDown;
                resolved.baseMagnitude = magicEffect->effectItem.magnitude;
            }

            if (levelEffect.hasDurationPerLevel) {
                NumericValue perLevel = levelEffect.durationPerLevel;
                ConfigUtils::ResolveNumericValue(perLevel);

                resolved.hasDurationPerLevel = true;
                resolved.durationPerLevel = ConfigUtils::GetNumericValue(perLevel);
                resolved.baseDuration = magicEffect->effectItem.duration;
            }

            skill.levelEffects.push_back(resolved);
        }

        for (const auto& globalUpdate : config.globalUpdates) {
            auto* targetGlobal = FormUtils::LookupRef<RE::TESGlobal>(globalUpdate.targetGlobalEditorID);

            if (!targetGlobal) {
                ConfigLog::Get()->warn(
                    "Skill '{}': UpdateOnLevelUp (Function:UpdateGlobal) references unknown Global '{}', ignoring it",
                    config.name, globalUpdate.targetGlobalEditorID);
                continue;
            }

            ResolvedGlobalUpdate resolved;
            resolved.targetGlobal = targetGlobal;
            resolved.expression = std::make_shared<Expression::CompiledExpression>();

            if (!Expression::Compile(globalUpdate.expressionText, *resolved.expression)) {
                ConfigLog::Get()->warn(
                    "Skill '{}': UpdateOnLevelUp (Function:UpdateGlobal) has an invalid expression '{}', ignoring it",
                    config.name, globalUpdate.expressionText);
                continue;
            }

            skill.globalUpdates.push_back(std::move(resolved));
        }

        //
        // Entries= abilities feed the ability-bound sources (the ones
        // with no :FormEditorID above)
        //
        std::vector<RE::FormID> resolvedAbilityIDs;

        for (const auto& ref : config.entries) {
            std::string abilityName = FormUtils::ResolveReferenceName(ref);

            auto* ability = ConfigManager::GetAbilityInput(abilityName);

            if (!ability) {
                ConfigLog::Get()->warn("Skill '{}' references unknown ability '{}:{}'", config.name, ref.type, ref.editorID);
                continue;
            }

            auto* form = FormUtils::ResolveForm(*ability);

            if (!form) {
                ConfigLog::Get()->warn("Skill '{}': could not resolve ability '{}:{}', skipping this entry", config.name,
                             ref.type, ref.editorID);
                continue;
            }

            resolvedAbilityIDs.push_back(form->GetFormID());
        }

        bool hasAbilityBoundSource = std::any_of(skill.xpSources.begin(), skill.xpSources.end(),
                                                 [](const auto& source) { return !source.form && !source.keyword; });

        if (resolvedAbilityIDs.empty() && hasAbilityBoundSource) {
            ConfigLog::Get()->warn("Skill '{}' has no valid abilities, skipping", config.name);
            continue;
        }

        std::size_t index = skills.size();

        if (auto it = savedProgress.find(skill.name); it != savedProgress.end()) {
            skill.totalXP = it->second.totalXP;
            skill.level = it->second.level;
            skill.persistentNPCProgress = std::move(it->second.persistentNPCProgress);
            skill.perkPointUses = it->second.perkPointUses;
            skill.unlockedPerks = std::move(it->second.unlockedPerks);

            // Re-derives the level from the preserved totalXP, against the XPBase/XPFactor/MaxLevel/Curve this reload just
            // resolved: only fires SkillLevelEvent/reapplies UpdateOnLevelUp if the level really changes with the new formula
            // (ex: the player lowered XPBase in the menu and that alone pushes the level up), not on every ordinary reload.
            RecalculateLevel(skill);

            for (auto& [formID, progress] : skill.persistentNPCProgress) {
                RecalculateNPCProgressLevel(skill, progress);
            }
        }

        if (!config.reflectOnGlobal.empty()) {
            skill.resolvedReflectOnGlobal = FormUtils::LookupRef<RE::TESGlobal>(config.reflectOnGlobal);

            if (!skill.resolvedReflectOnGlobal) {
                ConfigLog::Get()->warn("Skill '{}': ReflectOnGlobal '{}' could not be resolved", config.name,
                                       config.reflectOnGlobal);
            }
        }

        UpdateReflectedGlobal(skill);

        skills.push_back(std::move(skill));

        for (auto formID : resolvedAbilityIDs) {
            abilityToSkillIndices[formID].push_back(index);
        }

        for (const auto& source : skills[index].xpSources) {
            if (source.form) {
                formBoundSources[MakeFormSourceKey(source.eventType, source.form->GetFormID())].emplace_back(
                    index, source.xpAmount);
            } else if (source.keyword) {
                keywordBoundSources[static_cast<int>(source.eventType)].emplace_back(source.keyword, index,
                                                                                     source.xpAmount);
            }
        }

        for (const auto& [eventType, xpAmount] : skills[index].combatStateXP) {
            combatStateSources[static_cast<int>(eventType)].emplace_back(index, xpAmount);
        }

        for (auto formID : skills[index].persistentNPCFormIDs) {
            anyPersistentNPCFormIDs.insert(formID);
        }

        //
        // Syncs the effects to level 1 (the default skill.level) right
        // away -- Load() below re-runs this again once the real saved
        // level is known, same as the old Papyrus UpdateAllSignSpells()
        // running once at game startup.
        //
        ApplyLevelEffects(skills[index]);
        ApplyGlobalUpdates(skills[index]);
        UpdateDescriptionGates(skills[index]);

        ConfigLog::Get()->info("Skill '{}' resolved with {} ability(ies) (curve={}, maxLevel={})", config.name,
                     resolvedAbilityIDs.size(), static_cast<int>(config.curve), skills[index].maxLevel);
    }

    npcGenConfig = ConfigManager::GetNPCSkillGeneration();

    BuildProgressionTable();

    totalSkillXPPool = 0.0;

    for (const auto& skill : skills) {
        totalSkillXPPool += SkillGrowthRoom(skill);
    }

    ConfigLog::Get()->info("Loaded {} skill(s)", skills.size());
    ConfigLog::Get()->info("NPC skill XP pool: {:.1f} (startingLevel={})", totalSkillXPPool,
                           npcGenConfig.startingLevel);
}

void SkillManager::Install() {
    static bool installed = false;

    if (installed) {
        logger::warn("Skill Manager already installed!");
        return;
    }

    installed = true;

    //
    // Registers every possible listener type unconditionally, exactly
    // once, ever -- deliberately no longer gated by whether the
    // currently-loaded skills actually use each XPSource= event type
    // (see TriggerManager::InstallTriggerListeners for the same
    // reasoning: a type absent on first load could otherwise never
    // start firing later, ex. a future .ini hot-reload adding an
    // XPSource= of a previously-unused type, since this only ever runs
    // once).
    //
    CombatManager::RegisterListener(OnCombatHitForSkills);
    CombatManager::RegisterDeathListener(OnDeathForSkills);
    SkinningManager::RegisterListener(OnSkinCreatureForSkills);
    MagicManager::RegisterSpellCastListener(OnSpellCastForSkills);
    MagicManager::RegisterMagicEffectListener(OnMagicEffectApplyForSkills);
    AlchemyManager::RegisterListener(OnDrinkPotionForSkills);
    CombatManager::RegisterCombatStateListener(OnCombatStateForSkills);
    VanillaMenuManager::RegisterListener(OnMenuOpenCloseForSkills);
    ObjectManager::RegisterItemCraftedListener(OnItemCraftedForSkills);

    logger::info("Skill Manager installed");
}

void SkillManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    std::lock_guard lock(skillsMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        return;
    }

    std::uint32_t count = static_cast<std::uint32_t>(skills.size());

    SerializationUtils::Write(serialization, count);

    for (const auto& skill : skills) {
        SerializationUtils::WriteString(serialization, skill.name);
        SerializationUtils::Write(serialization, skill.totalXP);
        SerializationUtils::Write(serialization, skill.level);

        //
        // Persistent NPC progress for THIS skill -- FormID ->
        // totalXP/level, same shape as the player's own pair above,
        // just repeated per tracked NPC.
        //
        std::uint32_t persistentCount = static_cast<std::uint32_t>(skill.persistentNPCProgress.size());

        SerializationUtils::Write(serialization, persistentCount);

        for (const auto& [formID, progress] : skill.persistentNPCProgress) {
            SerializationUtils::Write(serialization, formID);
            SerializationUtils::Write(serialization, progress.totalXP);
            SerializationUtils::Write(serialization, progress.level);
        }

        // Perk tree, version 4+. perkPointUses is the accumulated use counter (only relevant when VanillaPerkPoints=false,
        // but always written for simplicity); unlockedPerks is the set of EditorIDs unlocked on this skill.
        SerializationUtils::Write(serialization, skill.perkPointUses);

        std::uint32_t unlockedCount = static_cast<std::uint32_t>(skill.unlockedPerks.size());
        SerializationUtils::Write(serialization, unlockedCount);

        for (const auto& perkID : skill.unlockedPerks) {
            SerializationUtils::WriteString(serialization, perkID);
        }
    }

    //
    // NPC overrides -- FormID -> (count, then skillName/level pairs).
    //
    std::uint32_t npcCount = static_cast<std::uint32_t>(npcSkillOverrides.size());

    SerializationUtils::Write(serialization, npcCount);

    for (const auto& [formID, overrides] : npcSkillOverrides) {
        SerializationUtils::Write(serialization, formID);

        std::uint32_t overrideCount = static_cast<std::uint32_t>(overrides.size());

        SerializationUtils::Write(serialization, overrideCount);

        for (const auto& [skillName, level] : overrides) {
            SerializationUtils::WriteString(serialization, skillName);
            SerializationUtils::Write(serialization, level);
        }
    }

    logger::info("Saved {} skill(s), {} NPC skill override(s)", count, npcCount);
}

void SkillManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t version) {
    std::lock_guard lock(skillsMutex);

    std::uint32_t count = 0;

    SerializationUtils::Read(serialization, count);

    for (std::uint32_t i = 0; i < count; i++) {
        std::string name;
        double totalXP = 0.0;
        std::uint32_t level = 1;

        SerializationUtils::ReadString(serialization, name);
        SerializationUtils::Read(serialization, totalXP);
        SerializationUtils::Read(serialization, level);

        auto it =
            std::find_if(skills.begin(), skills.end(), [&](const ResolvedSkill& skill) { return skill.name == name; });

        if (it != skills.end()) {
            it->totalXP = totalXP;
            it->level = level;

            //
            // Resyncs this skill's UpdateOnLevelUp= effects to the
            // just-loaded level -- LoadSkills() already applied them
            // once for the default level 1, this corrects it to
            // whatever the save actually had.
            //
            ApplyLevelEffects(*it);
            ApplyGlobalUpdates(*it);
            UpdateDescriptionGates(*it);
        } else {
            //
            // Skill no longer exists in the .ini (removed/renamed) --
            // just drop the saved data for it. Its persistentNPCProgress
            // block below (if this save is version>=3) still needs to
            // be read to keep the stream aligned, just not applied
            // anywhere -- see the 'it == skills.end()' check inside it.
            //
            logger::warn("Loaded save data for unknown skill '{}', ignoring", name);
        }

        //
        // Persistent NPC progress for this skill -- only present from
        // version 3 onward.
        //
        if (version >= 3) {
            std::uint32_t persistentCount = 0;

            SerializationUtils::Read(serialization, persistentCount);

            for (std::uint32_t j = 0; j < persistentCount; j++) {
                RE::FormID oldFormID = 0;
                double npcTotalXP = 0.0;
                std::uint32_t npcLevel = 1;

                SerializationUtils::Read(serialization, oldFormID);
                SerializationUtils::Read(serialization, npcTotalXP);
                SerializationUtils::Read(serialization, npcLevel);

                if (it == skills.end()) {
                    continue;
                }

                RE::FormID newFormID = 0;

                if (serialization->ResolveFormID(oldFormID, newFormID)) {
                    PersistentNPCProgress progress;
                    progress.totalXP = npcTotalXP;
                    progress.level = npcLevel;

                    it->persistentNPCProgress[newFormID] = progress;
                }
            }
        }

        //
        // Perk tree -- version 4+.
        //
        if (version >= 4) {
            std::uint64_t perkPointUses = 0;
            SerializationUtils::Read(serialization, perkPointUses);

            std::uint32_t unlockedCount = 0;
            SerializationUtils::Read(serialization, unlockedCount);

            for (std::uint32_t j = 0; j < unlockedCount; j++) {
                std::string perkID;
                SerializationUtils::ReadString(serialization, perkID);

                if (it != skills.end()) {
                    it->unlockedPerks.insert(perkID);
                }
            }

            if (it != skills.end()) {
                it->perkPointUses = perkPointUses;
            }
        }
    }

    std::uint32_t npcCount = 0;

    //
    // NPC overrides only exist from version 2 onward -- an older save
    // simply has nothing more to read here.
    //
    if (version >= 2) {
        SerializationUtils::Read(serialization, npcCount);

        for (std::uint32_t i = 0; i < npcCount; i++) {
            RE::FormID oldFormID = 0;

            SerializationUtils::Read(serialization, oldFormID);

            RE::FormID newFormID = 0;
            bool formOk = serialization->ResolveFormID(oldFormID, newFormID);

            std::uint32_t overrideCount = 0;

            SerializationUtils::Read(serialization, overrideCount);

            for (std::uint32_t j = 0; j < overrideCount; j++) {
                std::string skillName;
                std::uint32_t level = 0;

                SerializationUtils::ReadString(serialization, skillName);
                SerializationUtils::Read(serialization, level);

                if (formOk) {
                    npcSkillOverrides[newFormID][skillName] = level;
                }
            }
        }
    }

    logger::info("Loaded {} skill(s), {} NPC skill override(s)", count, npcCount);

    PerkManager::SyncDescriptionGates();
}

void SkillManager::ClearRuntimeState() {
    std::lock_guard lock(skillsMutex);

    for (auto& skill : skills) {
        skill.totalXP = 0.0;
        skill.level = 1;
        skill.persistentNPCProgress.clear();
        skill.perkPointUses = 0;
        skill.unlockedPerks.clear();

        UpdateDescriptionGates(skill);
    }

    npcSkillOverrides.clear();

    PerkManager::SyncDescriptionGates();
}

void SkillManager::ResetVanillaLevelProgress() {
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        logger::warn("ResetVanillaLevelProgress: no PlayerCharacter singleton");
        return;
    }

    auto* skillsData = player->GetInfoRuntimeData().skills;

    if (!skillsData || !skillsData->data) {
        logger::warn("ResetVanillaLevelProgress: skills/skills->data unavailable");
        return;
    }

    logger::info("ResetVanillaLevelProgress: zeroing native level xp pool (was xp={}, threshold={})",
                 skillsData->data->xp, skillsData->data->levelThreshold);

    skillsData->data->xp = 0.0f;
}