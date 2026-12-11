#include "AWASkillMenu.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <unordered_set>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWAPerkManager.h"
#include "AWASkillManager.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Rebuilt by Reload() while the UI reads it (via GetTreeList(), which returns a copy), so access is locked.
    std::mutex treeListMutex;
    std::vector<SkillMenu::TreeSummary> g_treeList;

    // A Perk's display name: its native (CK) name if it has one, else the raw EditorID (a perk with no FullName= in
    // the CK, rare but possible).
    std::string ResolvePerkDisplayName(const std::string& editorID) {
        auto* perk = FormUtils::LookupRef<RE::BGSPerk>(editorID);

        if (perk) {
            const char* name = perk->GetFullName();

            if (name && name[0] != '\0') {
                return name;
            }
        }

        return editorID;
    }

    std::string ResolvePerkDescription(const std::string& editorID) {
        auto* perk = FormUtils::LookupRef<RE::BGSPerk>(editorID);

        if (perk) {
            RE::BSString desc;
            perk->GetDescription(desc, perk);

            if (!desc.empty()) {
                // Same "<Global=EditorID>" substitution Function:UpdateDescription does for a MagicEffect
                // (MagicManager::RefreshEffectDescription), minus the engine-bound "<>" wrapper since this text goes
                // straight to the HTML. Stateless, so no refresh step: BuildTreeData() runs again every time the tree
                // is shown or a perk is unlocked, and reads the Globals' current values then.
                return MagicManager::ResolveGlobalTags(desc.c_str());
            }
        }

        return "";
    }

    // Builds "{sign}{number}{%} {label}" from the Entry Point's raw Function (see
    // BGSEntryPointPerkEntry::EntryData::Function) and the LIVE value already resolved (GetEntryValue: reflects any
    // DefaultValue= applied by PerkManager::InstallPerks()). Only covers the Functions whose number says it all
    // (Set/Add/Multiply Value, Add Range). Those that depend on an Actor Value read live from the actor
    // (kAddActorValueMult and the other *ActorValueMult*) or that carry no simple number (kAddLeveledList,
    // kSelectSpell, kSelectText, kSetText, kAddActivateChoice) return an empty string: the UI just skips the line, and
    // the CK Description still shows as usual.
    std::string FormatEffectLine(RE::BGSEntryPointPerkEntry::Function function, float value, const std::string& label) {
        using Function = RE::BGSEntryPointPerkEntry::Function;

        switch (function) {
            case Function::kMultiplyValue: {
                float percent = (value - 1.0f) * 100.0f;
                return std::format("{}{:.0f}% {}", percent >= 0.0f ? "+" : "", percent, label);
            }

            case Function::kAddValue:
            case Function::kAddRangeToValue: {
                return std::format("{}{:.0f} {}", value >= 0.0f ? "+" : "", value, label);
            }

            case Function::kSetValue: {
                return std::format("{}: {:.0f}", label, value);
            }

            default:
                return "";
        }
    }

    // One line per PerkConfig::effectLabels index that resolves for this perk (see PerkNodeState::effectLines in the
    // header for the full contract). Reads the real BGSPerk (not just the PerkConfig) because the value must come LIVE
    // from the form (it reflects DefaultValue=); only the label text comes from the .ini.
    std::vector<std::string> ResolvePerkEffectLines(const std::string& editorID) {
        std::vector<std::string> lines;

        auto* perk = FormUtils::LookupRef<RE::BGSPerk>(editorID);

        if (!perk) {
            return lines;
        }

        const auto& perks = ConfigManager::GetPerks();

        auto perkIt = std::find_if(perks.begin(), perks.end(), [&](const auto& p) { return p.name == editorID; });

        if (perkIt == perks.end()) {
            return lines;
        }

        for (std::size_t i = 0; i < perkIt->effectLabels.size(); i++) {
            const auto& label = perkIt->effectLabels[i];

            if (label.empty()) {
                continue;
            }

            float value = 0.0f;
            RE::BGSEntryPointPerkEntry::Function function{};

            if (!PerkManager::GetEntryValue(perk, i, value) || !PerkManager::GetEntryFunction(perk, i, function)) {
                continue;
            }

            auto line = FormatEffectLine(function, value, label);

            if (!line.empty()) {
                lines.push_back(std::move(line));
            }
        }

        return lines;
    }

    // [Perk:Name] Icon= not configured: generic square icon in the Skill Menu (Witcher 3 Remastered style: bordered
    // square with the icon inside, no circle). Must really exist in Data/PrismaUI/views/Shared/, the same folder as
    // the other icon defaults (see AWAIconManager.cpp).
    constexpr auto DEFAULT_PERK_ICON = "../Shared/Icons/Perks/Default.png";

    // [Perk:Name] Icon= (PerkConfig::iconPath), or DEFAULT_PERK_ICON if the perk isn't in ConfigManager or has no
    // Icon= of its own.
    std::string ResolvePerkIconPath(const std::string& editorID) {
        const auto& perks = ConfigManager::GetPerks();

        auto perkIt = std::find_if(perks.begin(), perks.end(), [&](const auto& p) { return p.name == editorID; });

        if (perkIt == perks.end() || perkIt->iconPath.empty()) {
            return DEFAULT_PERK_ICON;
        }

        return perkIt->iconPath;
    }

    // [SkillTree:Name] Color= not configured: the usual gold, now an explicit default.
    constexpr auto DEFAULT_TREE_COLOR = "#d4af6a";

    std::string ResolveTreeColor(const SkillTreeConfig& tree) {
        return tree.color.empty() ? DEFAULT_TREE_COLOR : tree.color;
    }

    // [SkillTree:Name] Background= not configured: the Skill Menu's generic background. Must really exist in
    // Data/PrismaUI/views/Shared/Backgrounds/.
    constexpr auto DEFAULT_TREE_BACKGROUND = "../Shared/Backgrounds/Default.png";

    std::string ResolveTreeBackground(const SkillTreeConfig& tree) {
        return tree.background.empty() ? DEFAULT_TREE_BACKGROUND : tree.background;
    }
}

std::vector<SkillMenu::TreeSummary> SkillMenu::GetTreeList() {
    std::vector<TreeSummary> list;

    {
        std::lock_guard lock(treeListMutex);

        list = g_treeList;
    }

    // Perks bought / total of each tree, live (never cached, they change on every purchase).
    const auto& trees = ConfigManager::GetSkillTrees();

    for (auto& summary : list) {
        auto treeIt = std::find_if(trees.begin(), trees.end(),
                                   [&](const auto& tree) { return tree.skillName == summary.skillName; });

        if (treeIt == trees.end()) {
            continue;
        }

        for (const auto& perkEntry : treeIt->perks) {
            summary.perksTotal++;

            if (SkillManager::IsPerkUnlocked(summary.skillName, perkEntry.perkName)) {
                summary.perksUnlocked++;
            }
        }
    }

    return list;
}

void SkillMenu::Reload() {
    std::vector<TreeSummary> newList;

    for (const auto& tree : ConfigManager::GetSkillTrees()) {
        const auto& skills = ConfigManager::GetSkills();

        auto skillIt =
            std::find_if(skills.begin(), skills.end(), [&](const auto& skill) { return skill.name == tree.skillName; });

        if (skillIt == skills.end()) {
            ConfigLog::Get()->warn("SkillTree '{}': Entry references unknown skill '{}', skipping", tree.name,
                                   tree.skillName);
            continue;
        }

        TreeSummary summary;
        summary.skillName = tree.skillName;
        summary.displayName = tree.displayName.empty() ? tree.skillName : tree.displayName;
        summary.background = tree.background;
        summary.iconPath = skillIt->iconPath;
        summary.category = tree.category;

        newList.push_back(summary);
    }

    ConfigLog::Get()->info("SkillMenu: {} perk tree(s) available", newList.size());

    std::lock_guard lock(treeListMutex);

    g_treeList = std::move(newList);
}

SkillMenu::TreeData SkillMenu::BuildTreeData(const std::string& skillName) {
    TreeData data;
    data.skillName = skillName;

    const auto& trees = ConfigManager::GetSkillTrees();

    auto treeIt =
        std::find_if(trees.begin(), trees.end(), [&](const auto& tree) { return tree.skillName == skillName; });

    if (treeIt == trees.end()) {
        return data;
    }

    data.displayName = treeIt->displayName.empty() ? skillName : treeIt->displayName;
    data.background = ResolveTreeBackground(*treeIt);

    // [SkillTree:Name] Icon=: a second image layer over the background, handled just like Background= (raw path),
    // except there's no default: empty = no layer. No fallback to the skill's [Skill:Name] Icon= (that one is only
    // the sidebar icon, TreeSummary::iconPath).
    data.iconPath = treeIt->icon;
    data.color = ResolveTreeColor(*treeIt);
    data.pointsAvailable = SkillManager::GetPerkPointsAvailable(skillName);
    data.pointsSpent = SkillManager::GetPerkPointsSpent(skillName);

    for (const auto& perkEntry : treeIt->perks) {
        PerkNodeState node;
        node.perkEditorID = perkEntry.perkName;
        node.displayName = ResolvePerkDisplayName(perkEntry.perkName);
        node.description = ResolvePerkDescription(perkEntry.perkName);
        node.iconPath = ResolvePerkIconPath(perkEntry.perkName);
        node.x = perkEntry.x;
        node.y = perkEntry.y;
        node.radius = perkEntry.radius;
        node.requiredLevel = perkEntry.level;
        node.unlocked = SkillManager::IsPerkUnlocked(skillName, perkEntry.perkName);
        node.requirementsMet = SkillManager::ArePerkRequirementsMet(skillName, perkEntry.perkName);
        node.effectLines = ResolvePerkEffectLines(perkEntry.perkName);

        // Connection lines: every link (required or not) with its line shape. Without duplicates.
        std::unordered_set<std::string> seenLinks;

        for (const auto& link : perkEntry.links) {
            if (seenLinks.insert(link.fromPerk).second) {
                node.connectsFrom.push_back(link.fromPerk);

                switch (link.style) {
                    case SkillTreeLinkStyle::Arc:
                        node.connectsStyle.push_back(1);
                        break;
                    case SkillTreeLinkStyle::ArcInverted:
                        node.connectsStyle.push_back(-1);
                        break;
                    default:
                        node.connectsStyle.push_back(0);
                        break;
                }
            }
        }

        // "Requires: X, Y" panel text: only the REAL requirements (every AND/OR group flattened, no duplicates),
        // resolved to display names here, since ResolvePerkDisplayName only exists in this file.
        std::unordered_set<std::string> seen;

        for (const auto& andGroup : perkEntry.requirements) {
            for (const auto& required : andGroup) {
                if (seen.insert(required).second) {
                    node.requiresNames.push_back(ResolvePerkDisplayName(required));
                }
            }
        }

        data.nodes.push_back(std::move(node));
    }

    return data;
}

bool SkillMenu::TryUnlockPerk(const std::string& skillName, const std::string& perkEditorID) {
    return SkillManager::TryUnlockPerk(skillName, perkEditorID);
}

void SkillMenu::SyncOwnedPerks() { SkillManager::SyncOwnedPerks(); }