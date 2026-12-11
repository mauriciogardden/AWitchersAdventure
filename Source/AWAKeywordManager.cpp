#include "AWAKeywordManager.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace {
    template <typename... Args>
    void LogInfo(fmt::format_string<Args...> format, Args&&... args) {
        ConfigLog::Get()->info(format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void LogWarn(fmt::format_string<Args...> format, Args&&... args) {
        ConfigLog::Get()->warn(format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void LogError(fmt::format_string<Args...> format, Args&&... args) {
        ConfigLog::Get()->error(format, std::forward<Args>(args)...);
    }

    std::mutex stateMutex;

    // (form, keyword) pairs added by the last Apply(), so they can be removed on the next one.
    std::vector<std::pair<RE::FormID, RE::FormID>> applied;

    struct ResolvedRule {
        const KeywordConfig* config = nullptr;
        std::vector<RE::BGSKeyword*> add;
        std::vector<std::vector<RE::BGSKeyword*>> hasGroups;
        std::vector<RE::BGSKeyword*> hasNot;
        std::vector<RE::TESForm*> include;
        std::unordered_set<RE::FormID> exclude;
        std::vector<std::string> plugins;
        std::vector<std::string> excludePlugins;
        RE::ActorValue resistance = RE::ActorValue::kNone;
        bool hasFilters = false;
    };

    std::string Lower(std::string_view text) {
        std::string result(text);

        std::transform(result.begin(), result.end(), result.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        return result;
    }


    RE::BGSKeyword* ResolveKeyword(const std::string& editorID) {
        return RE::TESForm::LookupByEditorID<RE::BGSKeyword>(editorID);
    }

    // "Plugin.esp|0xFORMID", "EditorID" or "Type:EditorID" (the type is not needed here).
    RE::TESForm* ResolveForm(std::string token) {
        ConfigUtils::Trim(token);

        if (token.empty()) {
            return nullptr;
        }

        if (token.find('|') != std::string::npos) {
            std::string plugin;
            RE::FormID formID = 0;

            if (!ConfigUtils::ParsePluginFormRef(token, plugin, formID)) {
                return nullptr;
            }

            return RE::TESDataHandler::GetSingleton()->LookupForm(formID, plugin);
        }

        std::string type;
        std::string name;

        if (ConfigUtils::SplitTypedReference(token, type, name)) {
            return RE::TESForm::LookupByEditorID(name);
        }

        return RE::TESForm::LookupByEditorID(token);
    }

    bool Resolve(const KeywordConfig& config, ResolvedRule& rule) {
        const std::string context = "Keyword '" + config.name + "'";

        rule.config = &config;

        if (config.invalid) {
            LogError("{} skipped: it has errors in the .ini (see above)", context);
            return false;
        }

        if (!config.hasType) {
            LogError("{} skipped: Type= is required", context);
            return false;
        }

        if (config.add.empty()) {
            LogError("{} skipped: Add= is required", context);
            return false;
        }

        const bool hasMagicEffectFilters = config.requiresFlags != 0 || config.excludesFlags != 0 ||
                                           config.deliveryMask != 0 || !config.resistance.empty();

        if (hasMagicEffectFilters && config.type != KeywordTargetType::MagicEffect) {
            LogError("{} skipped: RequiresFlags=/ExcludesFlags=/Delivery=/Resistance= only work with Type=MagicEffect",
                     context);
            return false;
        }

        for (const auto& name : config.add) {
            auto* keyword = ResolveKeyword(name);

            if (!keyword) {
                LogWarn("{}: keyword '{}' in Add= was not found, ignoring it", context, name);
                continue;
            }

            rule.add.push_back(keyword);
        }

        if (rule.add.empty()) {
            LogError("{} skipped: none of the Add= keywords could be resolved", context);
            return false;
        }

        for (const auto& group : config.hasKeywordGroups) {
            std::vector<RE::BGSKeyword*> resolved;

            for (const auto& name : group) {
                auto* keyword = ResolveKeyword(name);

                if (!keyword) {
                    LogError("{} skipped: keyword '{}' in HasKeyword= was not found", context, name);
                    return false;
                }

                resolved.push_back(keyword);
            }

            rule.hasGroups.push_back(std::move(resolved));
        }

        for (const auto& name : config.hasNotKeywords) {
            auto* keyword = ResolveKeyword(name);

            if (!keyword) {
                LogError("{} skipped: keyword '{}' in HasNotKeyword= was not found", context, name);
                return false;
            }

            rule.hasNot.push_back(keyword);
        }

        if (!config.resistance.empty()) {
            rule.resistance = RE::ActorValueList::GetSingleton()->LookupActorValueByName(config.resistance.c_str());

            if (rule.resistance == RE::ActorValue::kNone) {
                LogError("{} skipped: ActorValue '{}' in Resistance= was not found", context, config.resistance);
                return false;
            }
        }

        const auto expectedType = FormTypeOf(config.type);

        for (const auto& token : config.includeForms) {
            auto* form = ResolveForm(token);

            if (!form || form->GetFormType() != expectedType) {
                LogWarn("{}: Include= entry '{}' was not found or is not of the rule's Type, ignoring it", context,
                        token);
                continue;
            }

            rule.include.push_back(form);
        }

        for (const auto& token : config.excludeForms) {
            auto* form = ResolveForm(token);

            if (!form) {
                LogWarn("{}: Exclude= entry '{}' was not found, ignoring it", context, token);
                continue;
            }

            rule.exclude.insert(form->GetFormID());
        }

        for (const auto& name : config.plugins) {
            rule.plugins.push_back(Lower(name));
        }

        for (const auto& name : config.excludePlugins) {
            rule.excludePlugins.push_back(Lower(name));
        }

        rule.hasFilters = !rule.hasGroups.empty() || !rule.hasNot.empty() || !rule.plugins.empty() ||
                          !rule.excludePlugins.empty() || hasMagicEffectFilters;

        if (!rule.hasFilters && rule.include.empty()) {
            LogError("{} skipped: it has no filter and no valid Include=, it would match every {}", context,
                     std::string(RE::FormTypeToString(expectedType)));
            return false;
        }

        return true;
    }

    bool PassesPlugin(const ResolvedRule& rule, const RE::TESForm* form) {
        if (rule.plugins.empty() && rule.excludePlugins.empty()) {
            return true;
        }

        const auto* file = form->GetFile(0);
        const std::string fileName = file ? Lower(file->GetFilename()) : std::string{};

        if (!rule.plugins.empty() && std::find(rule.plugins.begin(), rule.plugins.end(), fileName) == rule.plugins.end()) {
            return false;
        }

        return std::find(rule.excludePlugins.begin(), rule.excludePlugins.end(), fileName) == rule.excludePlugins.end();
    }

    template <class T>
    bool PassesRule(const ResolvedRule& rule, T* form) {
        if (rule.exclude.contains(form->GetFormID()) || !PassesPlugin(rule, form)) {
            return false;
        }

        auto* keywordForm = skyrim_cast<RE::BGSKeywordForm*>(form);

        if (!keywordForm) {
            return false;
        }

        if (!rule.hasGroups.empty()) {
            const bool anyGroup = std::any_of(rule.hasGroups.begin(), rule.hasGroups.end(), [&](const auto& group) {
                return std::all_of(group.begin(), group.end(), [&](auto* keyword) { return keywordForm->HasKeyword(keyword); });
            });

            if (!anyGroup) {
                return false;
            }
        }

        for (auto* keyword : rule.hasNot) {
            if (keywordForm->HasKeyword(keyword)) {
                return false;
            }
        }

        if constexpr (std::is_same_v<T, RE::EffectSetting>) {
            const auto& config = *rule.config;
            const auto flags = static_cast<std::uint32_t>(form->data.flags.underlying());

            if ((flags & config.requiresFlags) != config.requiresFlags || (flags & config.excludesFlags) != 0) {
                return false;
            }

            if (rule.resistance != RE::ActorValue::kNone && form->data.resistVariable != rule.resistance) {
                return false;
            }

            if (config.deliveryMask != 0 &&
                (config.deliveryMask & (1u << static_cast<std::uint32_t>(form->data.delivery))) == 0) {
                return false;
            }
        }

        return true;
    }

    template <class T>
    void Scan(const ResolvedRule& rule, std::vector<RE::TESForm*>& out) {
        for (auto* form : RE::TESDataHandler::GetSingleton()->GetFormArray<T>()) {
            if (form && PassesRule(rule, form)) {
                out.push_back(form);
            }
        }
    }

    void ScanType(const ResolvedRule& rule, std::vector<RE::TESForm*>& out) {
        switch (rule.config->type) {
            case KeywordTargetType::MagicEffect:
                Scan<RE::EffectSetting>(rule, out);
                break;
            case KeywordTargetType::Spell:
                Scan<RE::SpellItem>(rule, out);
                break;
            case KeywordTargetType::Potion:
                Scan<RE::AlchemyItem>(rule, out);
                break;
            case KeywordTargetType::Weapon:
                Scan<RE::TESObjectWEAP>(rule, out);
                break;
            case KeywordTargetType::Armor:
                Scan<RE::TESObjectARMO>(rule, out);
                break;
            case KeywordTargetType::Ingredient:
                Scan<RE::IngredientItem>(rule, out);
                break;
            case KeywordTargetType::Ammo:
                Scan<RE::TESAmmo>(rule, out);
                break;
            case KeywordTargetType::Misc:
                Scan<RE::TESObjectMISC>(rule, out);
                break;
            case KeywordTargetType::Book:
                Scan<RE::TESObjectBOOK>(rule, out);
                break;
            case KeywordTargetType::Scroll:
                Scan<RE::ScrollItem>(rule, out);
                break;
            case KeywordTargetType::NPC:
                Scan<RE::TESNPC>(rule, out);
                break;
            case KeywordTargetType::Race:
                Scan<RE::TESRace>(rule, out);
                break;
        }
    }

    // Rules run in .ini order: a later rule's HasKeyword= sees what earlier rules added.
    std::size_t ApplyRule(const ResolvedRule& rule) {
        std::vector<RE::TESForm*> matches;

        if (rule.hasFilters) {
            ScanType(rule, matches);
        }

        for (auto* form : rule.include) {
            if (!rule.exclude.contains(form->GetFormID())) {
                matches.push_back(form);
            }
        }

        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());

        std::size_t totalAdded = 0;

        for (auto* keyword : rule.add) {
            std::size_t added = 0;
            std::size_t alreadyHad = 0;

            for (auto* form : matches) {
                auto* keywordForm = skyrim_cast<RE::BGSKeywordForm*>(form);

                if (!keywordForm) {
                    continue;
                }

                if (keywordForm->HasKeyword(keyword)) {
                    alreadyHad++;
                    continue;
                }

                if (keywordForm->AddKeyword(keyword)) {
                    applied.emplace_back(form->GetFormID(), keyword->GetFormID());
                    added++;
                }
            }

            LogInfo("Keyword '{}': '{}' added to {} form(s), {} already had it", rule.config->name,
                    keyword->GetFormEditorID(), added, alreadyHad);

            totalAdded += added;
        }

        return totalAdded;
    }

    void Undo() {
        for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
            auto* form = RE::TESForm::LookupByID(it->first);
            auto* keyword = RE::TESForm::LookupByID<RE::BGSKeyword>(it->second);
            auto* keywordForm = form ? skyrim_cast<RE::BGSKeywordForm*>(form) : nullptr;

            if (keywordForm && keyword) {
                keywordForm->RemoveKeyword(keyword);
            }
        }

        applied.clear();
    }
}

void KeywordManager::Apply() {
    std::lock_guard lock(stateMutex);

    Undo();

    if (!RE::TESDataHandler::GetSingleton()) {
        LogError("KeywordManager: TESDataHandler is not available, nothing applied");
        return;
    }

    const auto& configs = ConfigManager::GetKeywords();

    std::size_t rulesApplied = 0;
    std::size_t rulesSkipped = 0;
    std::size_t formsPatched = 0;

    for (const auto& config : configs) {
        ResolvedRule rule;

        if (!Resolve(config, rule)) {
            rulesSkipped++;
            continue;
        }

        formsPatched += ApplyRule(rule);
        rulesApplied++;
    }

    LogInfo("KeywordManager: {} rule(s) applied, {} skipped, {} keyword(s) added", rulesApplied, rulesSkipped,
            formsPatched);

    SKSE::log::info("KeywordManager: {} rule(s) applied, {} skipped, {} keyword(s) added", rulesApplied, rulesSkipped,
                    formsPatched);
}
