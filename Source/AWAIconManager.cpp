#include "AWAIconManager.h"

#include <algorithm>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"

#include "RE/T/TESDataHandler.h"
#include "SKSE/SKSE.h"

// All logging in this file is about config resolution (the game keyword cache + resolving the [Icon:...] sections
// from the .ini), so it goes to the separate .ini log, not the main log.
namespace logger {
    template <typename... Args>
    void info(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->info(fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void warn(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->warn(fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void error(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->error(fmt, std::forward<Args>(args)...);
    }
}

namespace {

    // Guards keywordCache and keywordIcons: Initialize() (kDataLoaded and ReloadConfig()) rebuilds them while menus
    // may be resolving icons from another thread.
    std::shared_mutex iconMutex;

    std::unordered_map<std::string, RE::BGSKeyword*> keywordCache;

    struct CachedKeywordIcon {
        std::optional<RE::FormType> formType;                     
        std::vector<std::vector<RE::BGSKeyword*>> keywordGroups; 
        std::string iconPath;
        int priority = 0;
    };

    std::vector<CachedKeywordIcon> keywordIcons;

    constexpr auto DEFAULT_MAGIC_ICON = "../Shared/Icons/Magic/Default.png";
    constexpr auto DEFAULT_SHOUT_ICON = "../Shared/Icons/Shouts/Default.png";

    constexpr auto DEFAULT_WEAPON_MELEE_ICON = "../Shared/Icons/Weapons/DefaultMelee.png";
    constexpr auto DEFAULT_WEAPON_RANGED_ICON = "../Shared/Icons/Weapons/DefaultRanged.png";

    constexpr auto DEFAULT_POTION_ICON = "../Shared/Icons/Alchemy/DefaultPotion.png";
    constexpr auto DEFAULT_POISON_ICON = "../Shared/Icons/Alchemy/DefaultPoison.png";

    // Call with iconMutex held exclusively.
    void BuildKeywordCache() {
        if (!keywordCache.empty()) {
            return;
        }

        auto* dataHandler = RE::TESDataHandler::GetSingleton();

        if (!dataHandler) {
            logger::error("TESDataHandler unavailable");
            return;
        }

        auto keywords = dataHandler->GetFormArray<RE::BGSKeyword>();

        for (auto* keyword : keywords) {
            if (!keyword) {
                continue;
            }

            std::string editorID = keyword->GetFormEditorID();

            if (editorID.empty()) {
                continue;
            }

            keywordCache.emplace(editorID, keyword);
        }

        logger::info("Cached {} keywords", keywordCache.size());
    }

    RE::BGSKeyword* FindKeyword(std::string_view editorID) {
        if (editorID.empty()) {
            return nullptr;
        }

        auto it = keywordCache.find(std::string(editorID));

        if (it == keywordCache.end()) {
            return nullptr;
        }

        return it->second;
    }

    bool HasKeyword(RE::TESForm* form, RE::BGSKeyword* keyword) {
        if (!form || !keyword) {
            return false;
        }

        auto* keywordForm = form->As<RE::BGSKeywordForm>();

        if (!keywordForm) {
            return false;
        }

        return keywordForm->HasKeyword(keyword);
    }

    // Resolves the EditorIDs of each AND group into BGSKeyword pointers, via the cache. If any EditorID in a group
    // fails to resolve, that whole group is discarded (the other OR groups still apply).
    std::vector<std::vector<RE::BGSKeyword*>> ResolveKeywordGroups(
        const std::vector<std::vector<std::string>>& groups, const std::string& iconName) {
        std::vector<std::vector<RE::BGSKeyword*>> resolved;

        for (const auto& andGroup : groups) {
            std::vector<RE::BGSKeyword*> resolvedGroup;
            bool ok = true;

            for (const auto& editorID : andGroup) {
                auto* keyword = FindKeyword(editorID);

                if (!keyword) {
                    logger::warn("Icon '{}': could not resolve keyword '{}', discarding this group", iconName,
                                 editorID);
                    ok = false;
                    break;
                }

                resolvedGroup.push_back(keyword);
            }

            if (ok) {
                resolved.push_back(resolvedGroup);
            }
        }

        return resolved;
    }

    // True if the form matches at least one of the OR groups (within a group, all keywords must match: AND).
    bool MatchesKeywordGroups(RE::TESForm* form, const std::vector<std::vector<RE::BGSKeyword*>>& groups) {
        for (const auto& andGroup : groups) {
            bool allMatch = true;

            for (auto* keyword : andGroup) {
                if (!HasKeyword(form, keyword)) {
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

    // Type (if set) must match AND the keyword groups (if any) must match.
    // No keyword groups = the Type alone decides (Initialize guarantees one of the two exists).
    bool MatchesIcon(RE::TESForm* form, const CachedKeywordIcon& icon) {
        if (icon.formType && form->GetFormType() != *icon.formType) {
            return false;
        }

        if (icon.keywordGroups.empty()) {
            return true;
        }

        return MatchesKeywordGroups(form, icon.keywordGroups);
    }

    std::string ResolveDefaultIcon(RE::TESForm* form, const AbilityInputConfig& ability) {
        switch (ability.type) {
            case AbilityType::Spell:
                return DEFAULT_MAGIC_ICON;

            case AbilityType::Shout:
                return DEFAULT_SHOUT_ICON;

            case AbilityType::Potion:
                return DEFAULT_POTION_ICON;

            case AbilityType::Poison:
                return DEFAULT_POISON_ICON;

            case AbilityType::Weapon: {
                auto* weapon = form ? form->As<RE::TESObjectWEAP>() : nullptr;

                if (!weapon) {
                    return DEFAULT_WEAPON_MELEE_ICON;
                }

                if (weapon->IsBow() || weapon->IsCrossbow()) {
                    return DEFAULT_WEAPON_RANGED_ICON;
                }

                return DEFAULT_WEAPON_MELEE_ICON;
            }

            default:
                return DEFAULT_MAGIC_ICON;
        }
    }
}

std::string IconManager::ResolveKeywordIcon(RE::TESForm* form) {
    if (!form) {
        return {};
    }

    std::shared_lock lock(iconMutex);

    for (const auto& icon : keywordIcons) {
        if (MatchesIcon(form, icon)) {
            return icon.iconPath;
        }
    }

    return {};
}

std::string IconManager::ResolveIcon(RE::TESForm* form, const AbilityInputConfig& ability) {
    // Explicit icon on the ability
    if (!ability.iconPath.empty()) {
        return ability.iconPath;
    }

    // Keyword-based icon
    auto keywordIcon = ResolveKeywordIcon(form);

    if (!keywordIcon.empty()) {
        return keywordIcon;
    }

    // Type-based default icon
    return ResolveDefaultIcon(form, ability);
}

void IconManager::Initialize() {
    std::unique_lock lock(iconMutex);

    BuildKeywordCache();

    keywordIcons.clear();

    for (const auto& icon : ConfigManager::GetIcons()) {
        if (icon.invalid) {
            logger::warn("Icon '{}': invalid config, skipping", icon.name);
            continue;
        }

        if (icon.keywordGroups.empty() && !icon.hasType) {
            logger::warn("Icon '{}': needs Keyword= or Type=, skipping", icon.name);
            continue;
        }

        std::vector<std::vector<RE::BGSKeyword*>> resolvedGroups;

        if (!icon.keywordGroups.empty()) {
            resolvedGroups = ResolveKeywordGroups(icon.keywordGroups, icon.name);

            // Keyword= was written but nothing resolved: skip. Don't fall back to "the whole Type",
            // that would widen the match by mistake.
            if (resolvedGroups.empty()) {
                logger::warn("Icon '{}': all Keyword groups failed to resolve, skipping", icon.name);
                continue;
            }
        }

        std::optional<RE::FormType> formType;
        if (icon.hasType) {
            formType = FormTypeOf(icon.type);
        }

        keywordIcons.push_back({formType, resolvedGroups, icon.iconPath, icon.priority});

        logger::info("Icon '{}': {} keyword group(s){}", icon.name, resolvedGroups.size(),
                     icon.hasType ? fmt::format(", Type={}", RE::FormTypeToString(*formType)) : "");
    }

    // Stable: icons with the same priority keep their .ini order.
    std::stable_sort(keywordIcons.begin(), keywordIcons.end(),
                     [](const auto& a, const auto& b) { return a.priority > b.priority; });

    logger::info("Keyword icon priority order:");

    for (const auto& icon : keywordIcons) {
        logger::info("  Priority {:3} -> {}", icon.priority, icon.iconPath);
    }

    logger::info("Cached {} keyword icon mappings", keywordIcons.size());
}
