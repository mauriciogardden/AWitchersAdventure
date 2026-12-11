#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Owner of the perk tree's CONTENT: the SkillMenu equivalent of MenuOptionManager. Reads
// [SkillTree:Name] through ConfigManager (static: position/level/requirements) and crosses it with
// each skill's live state (points available/spent, unlocked perks) via SkillManager. The UI
// (AWASkillMenuUI) only calls BuildTreeData()/TryUnlockPerk() from here, never ConfigManager or
// SkillManager directly.
namespace SkillMenu {

    // One entry of the available tree list (one per successfully resolved [SkillTree:Name], i.e.
    // Entry=Skill:X pointing at a skill that exists). displayName falls back to the skill's name
    // when the SkillTree has no DisplayName=.
    struct TreeSummary {
        std::string skillName;
        std::string displayName;
        std::string background;

        // [Skill:Name] Icon= (SkillConfig::iconPath): the small icon shown in the sidebar. The tree's own image layer
        // over the background is TreeData::iconPath.
        std::string iconPath;

        // [SkillTree:Name] Category=: groups this tree under a tab of the top menu
        // (SkillMenu::Reload()). Empty = the single implicit group (the UI only shows tabs when
        // there's more than one distinct category among ALL trees).
        std::string category;

        // Perks bought / total perks placed in this tree's grid. Filled live by GetTreeList() (the cached list
        // doesn't hold them, they change on every purchase).
        std::uint32_t perksUnlocked = 0;
        std::uint32_t perksTotal = 0;
    };

    // Live state of one tree node, resolved at call time (never cached, same as the settings menu's
    // SendMenuManifest: resolved again every time the tree is shown or a perk is unlocked).
    struct PerkNodeState {
        std::string perkEditorID;
        std::string displayName;  // RE::BGSPerk::GetFullName(), or the EditorID itself if unnamed
        std::string description;  // RE::BGSPerk Description= text from the CK

        // [Perk:Name] Icon= (PerkConfig::iconPath): raw path, or the generic fallback icon
        // (SkillMenu.cpp/DEFAULT_PERK_ICON) if the perk has none.
        std::string iconPath;

        int x = 0;
        int y = 0;

        // [SkillTree:Name] Perk= Level= (PerkConfig-independent, from SkillTreePerkEntry::level): the skill level
        // this perk needs. 0 = no level requirement. Shown in the panel's Requires list.
        std::uint32_t requiredLevel = 0;

        // [SkillTree:Name] Perk= Radius=: cosmetic circle around the node, in grid cells (0 = none).
        float radius = 0.0f;

        bool unlocked = false;

        // True when the skill level AND the node's Requires= are satisfied, regardless of spare
        // points. The UI decides "clickable" by combining this with unlocked=false and
        // pointsAvailable>0 (see TreeData).
        bool requirementsMet = false;

        // Every Perk:EditorID mentioned in ANY Requires= group of this node, without duplicates,
        // INCLUDING the ones written as "Perk:X(false)" (drawn but not required). Only for drawing
        // connection lines (no visual AND/OR distinction; the destination node's color/state already
        // conveys it).
        std::vector<std::string> connectsFrom;

        // Line shape of each entry of connectsFrom, same order: 0 = straight, 1 = arc, -1 = arc bent the
        // other way (SkillTreeLinkStyle::Straight/Arc/ArcInverted).
        std::vector<int> connectsStyle;

        // Display names (not EditorIDs) of each REAL requirement (Perk:X(false) links are not listed), for
        // the side panel text ("Requires: X, Y"). Separate from connectsFrom, which needs the EditorID (the
        // key of currentNodesByID in script.js) and also covers the link-only ones.
        std::vector<std::string> requiresNames;

        // One line per EffectLabel= index (see PerkConfig) that resolved for this perk, ex:
        // "+50% Igni Damage". Resolved live in BuildTreeData(): reads the real BGSPerk through
        // PerkManager::GetEntryValue/GetEntryFunction, so it reflects any applied DefaultValue=.
        // Positions without EffectLabel=, or whose Function has no generic format (see
        // FormatEffectLine in the .cpp), produce no line. Empty = no EffectLabel= configured (the
        // panel shows only the CK Description).
        std::vector<std::string> effectLines;
    };

    struct TreeData {
        std::string skillName;
        std::string displayName;
        std::string background;

        // [SkillTree:Name] Icon= (raw path): a second layer drawn ON TOP of 'background', with the same sizing and
        // position. Empty = no layer (no fallback to the skill's [Skill:Name] Icon= anymore; not the same value as
        // TreeSummary::iconPath).
        std::string iconPath;

        // [SkillTree:Name] Color= (SkillTreeConfig::color), or the default gold (DEFAULT_TREE_COLOR
        // in the .cpp) if unset. Always a valid hex, so script.js needs no fallback of its own.
        std::string color;

        std::uint32_t pointsAvailable = 0;
        std::uint32_t pointsSpent = 0;

        std::vector<PerkNodeState> nodes;
    };

    // Every [SkillTree:Name] whose Entry=Skill:X resolves to a known skill (skills without a
    // configured tree don't appear). Order: as the [SkillTree:] sections appear in the .ini (one
    // tree per skill, so no alphabetical sorting is needed). Returned by value: Reload() rebuilds the list while the
    // UI may be reading it from another thread.
    std::vector<TreeSummary> GetTreeList();

    // Resolves the complete state of 'skillName's tree now. Returns an empty TreeData
    // (nodes.empty()) if the skill has no [SkillTree:].
    TreeData BuildTreeData(const std::string& skillName);

    // Tries to spend 1 point unlocking perkEditorID in skillName's tree. Returns false (logging
    // why) if the perk is already unlocked, requirements aren't met, or no point is available.
    // All real validation/persistence is delegated to SkillManager::TryUnlockPerk; this exists so
    // the UI talks to a single facade (SkillMenu), like the settings menu with MenuOptionManager.
    bool TryUnlockPerk(const std::string& skillName, const std::string& perkEditorID);

    // Called once at kDataLoaded, after ConfigManager::Load() and SkillManager::LoadSkills():
    // builds the TreeSummary list from ConfigManager::GetSkillTrees().
    void Reload();

    void SyncOwnedPerks();

}