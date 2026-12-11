#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "RE/A/Actor.h"
#include "SKSE/SKSE.h"

namespace SkillManager {

    // Fired whenever a skill's level changes. Levels never go down today (XP only accumulates), but
    // this stays direction-agnostic: compare oldLevel/newLevel to tell SkillUp from SkillDown.
    struct SkillLevelEvent {
        std::string skillName;
        std::uint32_t oldLevel = 0;
        std::uint32_t newLevel = 0;
    };

    using SkillLevelListener = std::function<void(const SkillLevelEvent&)>;

    // Fired once, the moment a skill's level reaches its configured maxLevel (not again on later XP
    // gains while maxed: RecalculateLevel's newLevel != skill.level guard means only the transition
    // into maxLevel fires).
    struct SkillMaxedEvent {
        std::string skillName;
        std::uint32_t maxLevel = 0;
    };

    using SkillMaxedListener = std::function<void(const SkillMaxedEvent&)>;

    // Notified on every skill level change. Safe to call any time after LoadSkills().
    void RegisterListener(SkillLevelListener listener);

    // Notified when a skill reaches its configured maxLevel. Safe to call any time after LoadSkills().
    void RegisterMaxedListener(SkillMaxedListener listener);

    // Lifetime accumulated XP for skillName (not "since this level"), or 0.0 if the skill doesn't
    // exist. Player only, like GetLevel below.
    double GetTotalXP(const std::string& skillName);

    // XP threshold to reach the level after skillName's CURRENT level
    // (skill.xpToReachLevel[level+1]); what "XP for Next Level" shows in the settings menu. At
    // maxLevel it returns the skill's own current totalXP; 0.0 if the skill doesn't exist.
    double GetXPForNextLevel(const std::string& skillName);

    // Current level of the named skill, or 0 if it doesn't exist. Always the PLAYER's level (hence
    // no actor parameter); a persistently tracked NPC (PersistentNPCsList=) has its own level, which
    // GetNPCLevel returns. Callers that need "is this actor the player" (ex: a Trigger's
    // HasAWASkillLevel=) check that themselves.
    std::uint32_t GetLevel(const std::string& skillName);

    // Sets the player's skill level directly (clamped to [1,maxLevel]) by setting totalXP to the
    // exact amount needed. Goes through the same RecalculateLevel() path as normal XP gain, so
    // SkillLevelEvent/SkillMaxedEvent fire as if it had happened naturally. No-op if the skill
    // doesn't exist.
    void SetLevel(const std::string& skillName, std::uint32_t level);

    // NPC skill level, checked in this order:
    //  1. An explicit SetNPCLevel override for this npc+skill, if any.
    //  2. This skill's PersistentNPCsList= progress for npc, if npc is in that list and has earned at
    //     least one XP gain on this skill (see ApplyXPToNPC in the .cpp). From then on the NPC levels
    //     on real XP like the player, and is persisted (Save/Load).
    //  3. Otherwise computed on demand (never cached) from the actor's vanilla Class, CombatStyle and
    //     Level and the skill's Priority= entries (see SkillPriorityEntry/NPCSkillGenerationConfig in
    //     AWAConfigManager.h). Returns 0 if npc is null, if neither its Class nor CombatStyle has a
    //     Priority= entry for the skill (Priority= is an explicit allow-list), or if the matching
    //     priorities sum to a negative number. If eligible with a summed priority of exactly 0,
    //     returns NPCSkillGenerationConfig::startingLevel (the skill exists but doesn't grow).
    // Player-only skills via GetLevel() are unaffected: this is a separate, NPC-only path.
    std::uint32_t GetNPCLevel(RE::Actor* npc, const std::string& skillName);

    // Forces npc's level for this skill (clamped to [0,maxLevel]), overriding the generated
    // profile; GetNPCLevel checks it first from then on, for this npc+skill pair. Persisted
    // (Save/Load). Meant for deliberate one-off overrides (scripted/quest NPCs, debugging), not
    // for every NPC that walks by. Undo with ClearNPCLevelOverride (or a new game/
    // ClearRuntimeState). No-op if npc is null or the skill doesn't exist.
    void SetNPCLevel(RE::Actor* npc, const std::string& skillName, std::uint32_t level);

    // Removes a single SetNPCLevel override for this npc+skillName, if any; GetNPCLevel then falls
    // through to the next step of its chain. Safe to call if none was set. No-op if npc is null.
    void ClearNPCLevelOverride(RE::Actor* npc, const std::string& skillName);

    // Perk points available/spent NOW in skillName's tree (live, never cached); 0/0 if the skill
    // doesn't exist. VanillaPerkPoints=true: available reflects the player's native PerkPoints AV;
    // spent is only the number of unlocked perks IN THIS tree (the AV is shared with the vanilla
    // menu). false: available = floor(perkPointUses/UsesPerPoint) - spent.
    std::uint32_t GetPerkPointsAvailable(const std::string& skillName);
    std::uint32_t GetPerkPointsSpent(const std::string& skillName);

    bool IsPerkUnlocked(const std::string& skillName, const std::string& perkEditorID);

    // True if the skill level AND the node's Requires= groups (AND within a group, OR between
    // groups) are satisfied, regardless of available points (see GetPerkPointsAvailable).
    bool ArePerkRequirementsMet(const std::string& skillName, const std::string& perkEditorID);

    // Spends 1 point unlocking perkEditorID in skillName's tree. Returns false (logging why) if
    // already unlocked, requirements unmet, no point available, or the Perk/skill doesn't exist.
    // On success: AddPerk on the player, marks it in unlockedPerks (persisted), and with
    // VanillaPerkPoints=true deducts 1 from the native PerkPoints AV.
    bool TryUnlockPerk(const std::string& skillName, const std::string& perkEditorID);

    // Grants npc every Level=(N)Perk: whose N is <= its current level in each skill (via
    // GetNPCLevel, covering override/persistent/generated uniformly). Called by AWAObjectManager on
    // every actor TESObjectLoadedEvent, and again internally whenever a persistent NPC gains XP.
    // AddPerk is idempotent, so reapplying is safe and cheap. No-op if npc is null or the player
    // (NPC-only path).
    void ApplyNPCLevelPerks(RE::Actor* npc);

    // Resolves [Skill:...] sections into runtime skills and maps each resolved ability form back
    // to the skill(s) it feeds XP into. Call at kDataLoaded, after ConfigManager::Load() (needs the
    // ability list resolved by name) and with TESDataHandler available (to resolve each ability's
    // form).
    void LoadSkills();

    // Registers every CombatManager/MagicManager/AlchemyManager/VanillaMenuManager listener the
    // skill system could need, unconditionally and once (guarded internally), regardless of which
    // XPSource= event types the loaded skills use, so a future .ini hot-reload adding a new type
    // still works. Call at kDataLoaded, after LoadSkills() and after CombatManager::Install()/
    // MagicManager::Install()/VanillaMenuManager::Install().
    void Install();

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void ClearRuntimeState();

    // Scans every [SkillTree:] for perks the player already owns (console, another mod, anything
    // outside this system's TryUnlockPerk) but that aren't in unlockedPerks yet, and marks them
    // unlocked without spending a point or calling AddPerk again. Called every time the Skill Menu
    // is about to open (SkillMenuUI::Toggle via SkillMenu::SyncOwnedPerks), so the menu reflects
    // the character's real state.
    void SyncOwnedPerks();

    // Resets ONLY the character's native XP-to-next-level pool
    // (PlayerCharacter::GetInfoRuntimeData().skills->data->xp). Separate from ClearRuntimeState()
    // on purpose: that one runs on both Revert() and Load(), and Load() runs AFTER the engine has
    // restored the correct native xp/level from the save (resetting there would wipe a value that
    // was just loaded correctly). Call it ONLY from Revert() (AWASerialization.cpp), never Load().
    void ResetVanillaLevelProgress();

}
