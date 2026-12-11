#pragma once

#include <cstdint>
#include <functional>

#include "RE/Skyrim.h"

// Creature skinning/loot (formerly GW_SCPT_Q_Manager_MonsterHunting.AddLoot) and per-race kill
// counters (formerly GW_SCPT_A_CrGen_KillCount).
//
// This manager knows no skill: it only fires events (SkinCreatureEvent here, DeathEvent in
// CombatManager), and SkillManager grants the XP via XPSource=Kill/SkinCreature -- the same split
// as ObjectManager::ItemCraftedEvent.
//
// Own config, read from every *_AWA.ini (like NPCPotionManager: ConfigManager only recognizes the
// section so it doesn't fall into the Ability branch). EVERYTHING is per race (there's no global
// [Skinning] section), so each race can have its own set of Globals/Token or share them:
//
//   [Race:RaceEditorID]        (repeatable, one per race)
//   Loot=Form:EditorID         ; LeveledItem rolled when skinning
//   Token=Form:EditorID        ; dummy removed from the corpse when skinning
//   KillCounter=Global:X       ; +1 per kill of THIS race
//   TotalKilled=Global:X       ; +1 per kill (sum across every race using the same Global)
//   TotalSkinned=Global:X      ; +1 per skinning
//   TotalLootItems=Global:X    ; + number of items received
namespace SkinningManager {

    struct SkinCreatureEvent {
        RE::Actor* creature = nullptr;
        RE::TESRace* race = nullptr;
        std::int32_t lootCount = 0;
    };

    using SkinCreatureListener = std::function<void(const SkinCreatureEvent&)>;

    void RegisterListener(SkinCreatureListener listener);

    // Reads [Race:*] from every *_AWA.ini and resolves forms. Runs at kDataLoaded and again in
    // ReloadConfig(). No persisted state.
    void Load();

    // Registers the death listener (kill counters) on CombatManager. Once, after CombatManager::Install().
    void Install();

    // The original Papyrus checks (combat, weapon drawn, jumping, swimming, mounted, sitting,
    // sneaking): shows the notification and returns false if any blocks. No side effects when true.
    bool CanSkinCreature(RE::TESObjectREFR* target);

    // Removes the race's token, rolls the leveled item, gives it to the player, updates counters
    // and fires SkinCreatureEvent. Returns false (logged) if target isn't an actor or its race has
    // no [Race:] with a resolved Loot=.
    bool SkinCreature(RE::TESObjectREFR* target);
}
