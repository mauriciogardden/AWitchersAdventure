#pragma once

#include <cstddef>

#include "RE/B/BGSEntryPointPerkEntry.h"
#include "RE/Skyrim.h"

namespace PerkManager {
    // Resolves every [Perk:EditorID] section (by EditorID via RE::TESForm::LookupByEditorID<RE::BGSPerk>)
    // and applies DefaultValue= onto the matching Perk Entries. Call at kDataLoaded, after
    // ConfigManager::Load() and with TESDataHandler available: same timing as
    // AbilityManager::InstallAbilities(), right after it, so SkillManager::LoadSkills() (which
    // resolves UpdateOnLevelUp= Perk:... references next) always sees DefaultValue= already applied.
    void InstallPerks();

    // Resolves and syncs every [Perk:] BlockEffectDescription= with the player's CURRENT
    // RE::PlayerCharacter::HasPerk() state for the section's own Perk: Have blocks effectName's
    // description while the player HAS the perk, NotHave while they DON'T. Keeps no persisted state
    // (HasPerk() is always queryable live), so this is only a resync, never a source of truth.
    //
    // Called by InstallPerks() (resolve + one sync) and again whenever perk ownership may have
    // changed: after a successful SkillManager::TryUnlockPerk(), inside SkillManager::
    // SyncOwnedPerks() (perks granted from outside), at the end of SkillManager::Load() (perks the
    // game save already restored) and of SkillManager::ClearRuntimeState() (new game).
    // Silent no-op without a valid player: effects stay as the CK defined them until the next sync.
    void SyncDescriptionGates();

    // Reads/writes the single float value of 'perk's Nth Entry Point Perk Entry
    // (BGSEntryPointFunctionDataOneValue only: Set/Add/Multiply Value and similar). Shared by
    // InstallPerks()'s DefaultValue= and SkillManager's UpdateOnLevelUp=Perk:..., so both use the
    // same cast/validation. Return false if 'perk' is null, index is out of range, the Entry isn't
    // an Entry Point type, or its function doesn't carry a single float (ex: Add Leveled List,
    // Select Spell). Only Set logs why; Get stays quiet since callers use it to snapshot a base.
    bool GetEntryValue(RE::BGSPerk* perk, std::size_t index, float& outValue);

    bool SetEntryValue(RE::BGSPerk* perk, std::size_t index, float value);

    // The operation (Set/Add/Multiply Value, Add Range, etc., see
    // RE::BGSEntryPointPerkEntry::EntryData::Function) of 'perk's Nth Entry Point Perk Entry. Same
    // validation as GetEntryValue (null perk, index out of range, non-Entry-Point entry), but does
    // NOT require a single-value function (kOneValue): it returns the function for other kinds too
    // (ex: kAddLeveledList), since the caller decides what to do with it (see
    // SkillMenu::BuildTreeData, which only builds an EffectLabel= line when Function +
    // GetEntryValue() make sense). Returns false if 'perk' is null, index is out of range, or the
    // entry isn't an Entry Point.
    bool GetEntryFunction(RE::BGSPerk* perk, std::size_t index, RE::BGSEntryPointPerkEntry::Function& outFunction);
}
