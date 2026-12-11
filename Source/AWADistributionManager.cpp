#include "AWADistributionManager.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "SKSE/SKSE.h"

// Everything this file logs is about reading/resolving the [Distribute:] .ini sections, so it goes to the separate
// .ini log (ConfigLog), not the main log.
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

    // Raw config of ONE [Distribute:] after summing every file.
    struct RawItem {
        std::string editorID;
        std::string countText;  // "" = 1
    };

    struct RawRule {
        std::vector<std::string> containers;  // "Type:EditorID" (type already validated)
        std::vector<RawItem> items;
        std::vector<std::string> plugins;
        std::string chanceText;  // "" = 100
    };

    struct ResolvedItem {
        RE::TESBoundObject* object = nullptr;
        NumericValue count;
    };

    struct ResolvedRule {
        std::string name;
        std::vector<RE::TESContainer*> containers;
        std::vector<ResolvedItem> items;
        std::vector<std::string> plugins;
        NumericValue chance;
    };

    struct Applied {
        RE::TESContainer* container = nullptr;
        RE::TESBoundObject* object = nullptr;
        std::int32_t count = 0;
    };

    std::vector<Applied> applied;  // to undo on the next Load()
    std::mt19937 rng{std::random_device{}()};

    // Serializes Load(): kDataLoaded and ReloadConfig() share `applied` and `rng`.
    std::mutex loadMutex;

    // Splits 'text' on ',' but ONLY outside parentheses (ConfigUtils::SplitTopLevel), trimming and dropping empty
    // tokens: "Form:A(Global:B),Form:C(2)".
    std::vector<std::string> SplitTopLevel(const std::string& text) {
        std::vector<std::string> parts;
        ConfigUtils::SplitTopLevel(text, parts);
        return parts;
    }

    // Strips a leading '+'/'-'. true = remove.
    bool StripOperator(std::string& token) {
        bool remove = false;

        if (!token.empty() && (token.front() == '+' || token.front() == '-')) {
            remove = token.front() == '-';
            token.erase(0, 1);
            ConfigUtils::Trim(token);
        }

        return remove;
    }

    template <class T>
    void AddUnique(std::vector<T>& list, const T& value) {
        if (std::find(list.begin(), list.end(), value) == list.end()) {
            list.push_back(value);
        }
    }

    template <class T>
    void RemoveValue(std::vector<T>& list, const T& value) {
        list.erase(std::remove(list.begin(), list.end(), value), list.end());
    }

    void ParseContainerList(const std::string& value, RawRule& rule, const std::string& context) {
        for (auto token : SplitTopLevel(value)) {
            bool remove = StripOperator(token);

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(token, type, name) ||
                (type != "Container" && type != "FormList" && type != "Faction" && type != "NPC")) {
                logger::error("{}: invalid Container entry '{}' (expected Container:/FormList:/Faction:/NPC:EditorID)",
                              context, token);
                continue;
            }

            std::string key = type + ":" + name;

            if (remove) {
                RemoveValue(rule.containers, key);
            } else {
                AddUnique(rule.containers, key);
            }
        }
    }

    void ParseItemList(const std::string& value, RawRule& rule, const std::string& context) {
        for (auto token : SplitTopLevel(value)) {
            bool remove = StripOperator(token);

            std::string type, rest;

            if (!ConfigUtils::SplitTypedReference(token, type, rest) || type != "Form") {
                logger::error("{}: invalid Item entry '{}' (expected Form:EditorID(Count))", context, token);
                continue;
            }

            RawItem item;
            auto open = rest.find('(');

            if (open == std::string::npos) {
                item.editorID = rest;
            } else {
                if (rest.back() != ')') {
                    logger::error("{}: invalid Item entry '{}' (missing ')')", context, token);
                    continue;
                }

                item.editorID = rest.substr(0, open);
                item.countText = rest.substr(open + 1, rest.size() - open - 2);
            }

            ConfigUtils::Trim(item.editorID);
            ConfigUtils::Trim(item.countText);

            if (item.editorID.empty()) {
                logger::error("{}: empty Item EditorID in '{}'", context, token);
                continue;
            }

            auto sameID = [&](const RawItem& other) { return other.editorID == item.editorID; };

            if (remove) {
                rule.items.erase(std::remove_if(rule.items.begin(), rule.items.end(), sameID), rule.items.end());
            } else {
                // same item again (another file) = update Count instead of duplicating
                auto it = std::find_if(rule.items.begin(), rule.items.end(), sameID);

                if (it != rule.items.end()) {
                    it->countText = item.countText;
                } else {
                    rule.items.push_back(item);
                }
            }
        }
    }

    void ParsePluginList(const std::string& value, RawRule& rule) {
        for (auto token : SplitTopLevel(value)) {
            bool remove = StripOperator(token);

            if (token.empty()) {
                continue;
            }

            if (remove) {
                RemoveValue(rule.plugins, token);
            } else {
                AddUnique(rule.plugins, token);
            }
        }
    }

    // Reads every *_AWA.ini in alphabetical order and sums the [Distribute:*] sections.
    std::map<std::string, RawRule> ReadRules() {
        std::map<std::string, RawRule> rules;

        const std::filesystem::path folder = "Data";

        std::error_code ec;

        if (!std::filesystem::exists(folder, ec)) {
            return rules;
        }

        std::vector<std::filesystem::path> files;

        for (auto& entry : std::filesystem::directory_iterator(folder, ec)) {
            auto name = entry.path().stem().string();

            if (entry.is_regular_file(ec) && entry.path().extension() == ".ini" && name.size() >= 4 &&
                name.compare(name.size() - 4, 4, "_AWA") == 0) {
                files.push_back(entry.path());
            }
        }

        std::sort(files.begin(), files.end());

        for (auto& path : files) {
            std::ifstream file(path);
            std::string line;
            RawRule* current = nullptr;
            std::string currentName;

            while (std::getline(file, line)) {
                ConfigUtils::Trim(line);

                if (line.empty() || line[0] == ';') {
                    continue;
                }

                if (line.front() == '[' && line.back() == ']') {
                    std::string section = line.substr(1, line.size() - 2);
                    current = nullptr;

                    if (section.rfind("Distribute:", 0) == 0) {
                        currentName = section.substr(11);
                        ConfigUtils::Trim(currentName);

                        if (!currentName.empty()) {
                            current = &rules[currentName];
                        }
                    }

                    continue;
                }

                if (!current) {
                    continue;
                }

                auto equals = line.find('=');

                if (equals == std::string::npos) {
                    continue;
                }

                std::string key = line.substr(0, equals);
                std::string value = line.substr(equals + 1);

                ConfigUtils::Trim(key);
                ConfigUtils::Trim(value);

                std::string context = "[Distribute:" + currentName + "]";

                if (ConfigUtils::KeyEquals(key, "Container")) {
                    ParseContainerList(value, *current, context);
                } else if (ConfigUtils::KeyEquals(key, "Item")) {
                    ParseItemList(value, *current, context);
                } else if (ConfigUtils::KeyEquals(key, "RequiresPlugin")) {
                    ParsePluginList(value, *current);
                } else if (ConfigUtils::KeyEquals(key, "Chance")) {
                    current->chanceText = value;  // scalar: the last file wins
                } else {
                    logger::warn("{}: unknown key '{}'", context, key);
                }
            }
        }

        return rules;
    }

    bool IsPluginLoaded(const std::string& name) {
        auto* dataHandler = RE::TESDataHandler::GetSingleton();

        return dataHandler &&
               (dataHandler->LookupLoadedModByName(name) || dataHandler->LookupLoadedLightModByName(name));
    }

    // CONT and TESNPC inherit from TESContainer, but TESContainer has no FORMTYPE (As<> doesn't work):
    // convert by the form's type.
    RE::TESContainer* AsContainer(RE::TESForm* form) {
        if (!form) {
            return nullptr;
        }

        if (auto* container = form->As<RE::TESObjectCONT>()) {
            return container;
        }

        if (auto* npc = form->As<RE::TESNPC>()) {
            return npc;
        }

        return nullptr;
    }

    void AddContainerUnique(std::vector<RE::TESContainer*>& list, RE::TESContainer* container) {
        if (container) {
            AddUnique(list, container);
        }
    }

    void ResolveContainerTargets(const std::string& key, const std::string& ruleName,
                                 std::vector<RE::TESContainer*>& out) {
        auto colon = key.find(':');
        std::string type = key.substr(0, colon);
        std::string name = key.substr(colon + 1);

        auto* form = FormUtils::LookupRef<RE::TESForm>(name);

        if (!form) {
            logger::warn("[Distribute:{}]: could not resolve {} '{}'", ruleName, type, name);
            return;
        }

        if (type == "Container" || type == "NPC") {
            auto* container = AsContainer(form);

            if (!container || (type == "Container" && !form->As<RE::TESObjectCONT>()) ||
                (type == "NPC" && !form->As<RE::TESNPC>())) {
                logger::warn("[Distribute:{}]: '{}' is not a {}", ruleName, name,
                             type == "NPC" ? "NPC" : "container (CONT)");
                return;
            }

            AddContainerUnique(out, container);
            return;
        }

        if (type == "FormList") {
            auto* list = form->As<RE::BGSListForm>();

            if (!list) {
                logger::warn("[Distribute:{}]: '{}' is not a FormList", ruleName, name);
                return;
            }

            for (auto* entry : list->forms) {
                if (auto* container = AsContainer(entry)) {
                    AddContainerUnique(out, container);
                } else if (entry) {
                    logger::warn("[Distribute:{}]: FormList '{}' has {:08X}, which is not a container/NPC", ruleName,
                                 name, entry->GetFormID());
                }
            }

            return;
        }

        // Faction: the faction vendor's chest. If this field has another name in your CommonLib version
        // (TESFaction::vendorData.merchantContainer), adjust it here.
        auto* faction = form->As<RE::TESFaction>();

        if (!faction) {
            logger::warn("[Distribute:{}]: '{}' is not a Faction", ruleName, name);
            return;
        }

        auto* chest = faction->vendorData.merchantContainer;
        auto* base = chest ? chest->GetBaseObject() : nullptr;
        auto* container = AsContainer(base);

        if (!container) {
            logger::warn("[Distribute:{}]: faction '{}' has no vendor chest with a container base", ruleName, name);
            return;
        }

        AddContainerUnique(out, container);
    }

    void UndoPrevious() {
        for (auto& entry : applied) {
            if (entry.container && entry.object && entry.count > 0) {
                entry.container->RemoveObjectFromContainer(entry.object, entry.count);
            }
        }

        if (!applied.empty()) {
            logger::info("DistributionManager: undid {} previous addition(s)", applied.size());
        }

        applied.clear();
    }

}  // namespace

void DistributionManager::Load() {
    // One Load at a time. Modifying base containers must only happen on the game's main thread while nothing is
    // reading them (kDataLoaded, or ReloadConfig() from a task queued there).
    std::lock_guard lock(loadMutex);

    UndoPrevious();

    auto rawRules = ReadRules();

    std::size_t totalAdded = 0;

    for (auto& [name, raw] : rawRules) {
        ResolvedRule rule;
        rule.name = name;
        rule.plugins = raw.plugins;

        // --- plugin requirements
        bool requirementsMet = true;

        for (auto& plugin : rule.plugins) {
            if (!IsPluginLoaded(plugin)) {
                logger::info("[Distribute:{}]: required plugin '{}' is not loaded, skipping this rule", name, plugin);
                requirementsMet = false;
                break;
            }
        }

        if (!requirementsMet) {
            continue;
        }

        // --- chance (100 if omitted)
        rule.chance.literal = 100.0f;

        if (!raw.chanceText.empty() && !ConfigUtils::ParseNumericValue(raw.chanceText, rule.chance)) {
            logger::error("[Distribute:{}]: invalid Chance '{}', using 100", name, raw.chanceText);
            rule.chance = NumericValue{};
            rule.chance.literal = 100.0f;
        }

        ConfigUtils::ResolveNumericValue(rule.chance);

        // --- items
        for (auto& rawItem : raw.items) {
            auto* object = FormUtils::LookupRef<RE::TESBoundObject>(rawItem.editorID);

            if (!object) {
                logger::warn("[Distribute:{}]: could not resolve Item '{}'", name, rawItem.editorID);
                continue;
            }

            ResolvedItem item;
            item.object = object;
            item.count.literal = 1.0f;

            if (!rawItem.countText.empty() && !ConfigUtils::ParseNumericValue(rawItem.countText, item.count)) {
                logger::error("[Distribute:{}]: invalid Count '{}' for '{}', using 1", name, rawItem.countText,
                              rawItem.editorID);
                item.count = NumericValue{};
                item.count.literal = 1.0f;
            }

            ConfigUtils::ResolveNumericValue(item.count);
            rule.items.push_back(std::move(item));
        }

        // --- containers
        for (auto& key : raw.containers) {
            ResolveContainerTargets(key, name, rule.containers);
        }

        if (rule.items.empty() || rule.containers.empty()) {
            logger::warn("[Distribute:{}]: {} item(s) and {} container(s) resolved, nothing to do", name,
                         rule.items.size(), rule.containers.size());
            continue;
        }

        // --- apply
        float chance = std::clamp(ConfigUtils::GetNumericValue(rule.chance), 0.0f, 100.0f);
        std::uniform_real_distribution<float> roll(0.0f, 100.0f);
        std::size_t containersHit = 0;

        for (auto* container : rule.containers) {
            // Chance rolled ONCE per container (all the rule's items go in together, or none)
            if (chance < 100.0f && roll(rng) >= chance) {
                continue;
            }

            for (auto& item : rule.items) {
                auto count = static_cast<std::int32_t>(std::lround(ConfigUtils::GetNumericValue(item.count)));

                if (count <= 0) {
                    continue;
                }

                container->AddObjectToContainer(item.object, count, nullptr);
                applied.push_back({container, item.object, count});
                totalAdded++;
            }

            containersHit++;
        }

        logger::info("[Distribute:{}]: {} item(s) -> {}/{} container(s) (chance {:.0f}%)", name, rule.items.size(),
                     containersHit, rule.containers.size(), chance);
    }

    logger::info("DistributionManager: {} rule(s) read, {} addition(s) applied", rawRules.size(), totalAdded);
}