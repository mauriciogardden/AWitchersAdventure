#include "AWANPCPotionManager.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAConfigLog.h"
#include "AWACombatManager.h"
#include "AWACombatUtils.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWASchedulerManager.h"
#include "RE/T/TESDataHandler.h"

namespace logger = SKSE::log;

namespace {
    constexpr std::string_view SECTION_MAIN = "NPCPotions";
    constexpr std::string_view PREFIX_SET = "NPCPotionSet:";

    constexpr auto CONFIG_FOLDER = "Data";

    //
    // =========================================================
    // Small helpers
    // =========================================================
    //

    std::string Lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    bool EndsWith(const std::string& s, std::string_view suffix) {
        return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    std::vector<std::string> SplitList(const std::string& value) {
        std::vector<std::string> result;
        std::string token;
        std::stringstream ss(value);

        while (std::getline(ss, token, ',')) {
            ConfigUtils::Trim(token);

            if (!token.empty()) {
                result.push_back(token);
            }
        }

        return result;
    }

    bool TryParseFloat(const std::string& text, float& out) {
        try {
            std::size_t used = 0;
            out = std::stof(text, &used);
            return used == text.size();
        } catch (...) {
            return false;
        }
    }

    bool TryParseInt(const std::string& text, int& out) {
        try {
            std::size_t used = 0;
            out = std::stoi(text, &used);
            return used == text.size();
        } catch (...) {
            return false;
        }
    }

    //
    // "Health(40)" / "Magicka(25)" / "Stamina" (no parentheses -> 40).
    //
    bool ParseActorValue(const std::string& text, RE::ActorValue& av, float& threshold) {
        std::string name = text;
        threshold = 40.0f;

        auto open = text.find('(');

        if (open != std::string::npos) {
            auto close = text.find(')', open);

            if (close == std::string::npos) {
                return false;
            }

            name = text.substr(0, open);

            std::string number = text.substr(open + 1, close - open - 1);
            ConfigUtils::Trim(number);

            if (!TryParseFloat(number, threshold)) {
                return false;
            }
        }

        ConfigUtils::Trim(name);
        name = Lower(name);

        if (name == "health") {
            av = RE::ActorValue::kHealth;
        } else if (name == "magicka") {
            av = RE::ActorValue::kMagicka;
        } else if (name == "stamina") {
            av = RE::ActorValue::kStamina;
        } else {
            return false;
        }

        return true;
    }

    //
    // A number that can also come from a Global ("Global:MyGlobal",
    // optionally scaled: "Global:MyGlobal*10" / "Global:MyGlobal/100").
    // The Global is re-read on every Eval(), so MCM sliders take effect
    // live.
    //
    struct Number {
        float value = 0.0f;
        RE::TESGlobal* global = nullptr;
        char op = 0;  // '*' or '/' or 0
        float operand = 1.0f;

        float Eval() const {
            float v = global ? global->value : value;

            if (op == '*') {
                v *= operand;
            } else if (op == '/' && operand != 0.0f) {
                v /= operand;
            }

            return v;
        }
    };

    bool ParseNumber(const std::string& text, Number& out) {
        std::string s = text;
        ConfigUtils::Trim(s);

        constexpr std::string_view GLOBAL_PREFIX = "Global:";

        if (s.rfind(GLOBAL_PREFIX, 0) != 0) {
            out = Number{};
            return TryParseFloat(s, out.value);
        }

        std::string rest = s.substr(GLOBAL_PREFIX.size());
        char op = 0;
        float operand = 1.0f;

        auto pos = rest.find_last_of("*/");

        if (pos != std::string::npos) {
            op = rest[pos];

            std::string operandText = rest.substr(pos + 1);
            ConfigUtils::Trim(operandText);

            if (!TryParseFloat(operandText, operand)) {
                return false;
            }

            rest = rest.substr(0, pos);
        }

        ConfigUtils::Trim(rest);

        auto* global = FormUtils::LookupRef<RE::TESGlobal>(rest);

        if (!global) {
            ConfigLog::Get()->warn("NPCPotions: Global '{}' not found", rest);
            return false;
        }

        out = Number{};
        out.global = global;
        out.op = op;
        out.operand = operand;

        return true;
    }

    //
    // =========================================================
    // Potion filter (PotionWhitelist= / PotionBlacklist=):
    //   MyPotionEditorID         -> that potion
    //   Keyword:MyKeywordID      -> every potion with that keyword
    //   MagicEffect:MyEffectID   -> every potion with that effect
    //
    // PotionWhitelist only: any entry can end in "(Level)" -- a number or
    // Global:MyGlobal (optionally *N or /N) -- the minimum NPC level to
    // receive/drink what it matches. No "(...)" = no level restriction.
    //   PotionWhitelist=Potion:RestoreHealth01,Potion:RestoreHealth02(10),Potion:RestoreHealth03(Global:MyLevel)
    // =========================================================
    //

    enum class FilterKind { Potion, Keyword, MagicEffect };

    struct FilterEntry {
        FilterKind kind = FilterKind::Potion;
        RE::TESForm* form = nullptr;  // nullptr = never matches

        //
        // Optional "(N)" / "(Global:MyGlobal)" after the entry (PotionWhitelist
        // only): minimum NPC level to receive/drink what this entry matches.
        // Re-evaluated live (Number::Eval) like every other Global-backed value.
        //
        bool hasMinLevel = false;
        Number minLevel;
    };

    //
    // "Type:EditorID" -> prefix/id (both trimmed). No colon -> empty
    // prefix and the whole text as id.
    //
    void SplitPrefix(const std::string& token, std::string& prefix, std::string& id) {
        auto colon = token.find(':');

        prefix = colon == std::string::npos ? "" : token.substr(0, colon);
        id = colon == std::string::npos ? token : token.substr(colon + 1);

        ConfigUtils::Trim(prefix);
        ConfigUtils::Trim(id);
    }

    void ParseFilter(const std::vector<std::string>& tokens, std::vector<FilterEntry>& out, std::string_view context,
                     bool allowLevel = false) {
        for (const auto& token : tokens) {
            FilterEntry entry;

            std::string prefix, id;
            SplitPrefix(token, prefix, id);

            //
            // Trailing "(Level)" -- a plain number or Global:Name (optionally
            // scaled, same syntax as every other Number).
            //
            auto open = id.find('(');

            if (open != std::string::npos) {
                auto close = id.rfind(')');

                if (close == std::string::npos || close < open) {
                    ConfigLog::Get()->error("NPCPotions: missing ')' in '{}' ({})", token, context);
                    continue;
                }

                std::string levelText = id.substr(open + 1, close - open - 1);
                id = id.substr(0, open);
                ConfigUtils::Trim(id);

                if (!allowLevel) {
                    ConfigLog::Get()->warn("NPCPotions: '(level)' is only supported in PotionWhitelist -- ignored in '{}' ({})",
                                 token, context);
                } else if (!ParseNumber(levelText, entry.minLevel)) {
                    ConfigLog::Get()->error("NPCPotions: invalid level '{}' in '{}' ({})", levelText, token, context);
                    continue;
                } else {
                    entry.hasMinLevel = true;
                }
            }

            std::string kind = Lower(prefix);

            if (kind == "potion") {
                entry.kind = FilterKind::Potion;
                entry.form = FormUtils::LookupRef<RE::AlchemyItem>(id);
            } else if (kind == "keyword") {
                entry.kind = FilterKind::Keyword;
                entry.form = FormUtils::LookupRef<RE::BGSKeyword>(id);
            } else if (kind == "magiceffect") {
                entry.kind = FilterKind::MagicEffect;
                entry.form = FormUtils::LookupRef<RE::EffectSetting>(id);
            } else {
                ConfigLog::Get()->error("NPCPotions: invalid entry '{}' in {} (expected Potion:ID, Keyword:ID or MagicEffect:ID)",
                              token, context);
                continue;
            }

            if (!entry.form) {
                ConfigLog::Get()->warn("NPCPotions: '{}' in {} could not be resolved", token, context);
            }

            out.push_back(entry);
        }
    }

    bool EntryMatches(const FilterEntry& e, RE::AlchemyItem* potion) {
        if (!e.form) {
            return false;
        }

        switch (e.kind) {
            case FilterKind::Potion:
                return e.form == potion;

            case FilterKind::Keyword: {
                auto* kw = e.form->As<RE::BGSKeyword>();
                return kw && potion->HasKeyword(kw);
            }

            case FilterKind::MagicEffect:
                for (auto& effect : potion->effects) {
                    if (effect && effect->baseEffect == e.form) {
                        return true;
                    }
                }
                return false;
        }

        return false;
    }

    //
    // Same as MatchesAny, but an entry with a minimum level only counts when
    // the NPC's level reaches it. A potion matched by several entries is
    // allowed as soon as ONE of them allows it (so the lowest level wins).
    //
    bool MatchesAnyForLevel(const std::vector<FilterEntry>& list, RE::AlchemyItem* potion, std::uint16_t level) {
        for (const auto& e : list) {
            if (!EntryMatches(e, potion)) {
                continue;
            }

            if (e.hasMinLevel && static_cast<float>(level) < e.minLevel.Eval()) {
                continue;
            }

            return true;
        }

        return false;
    }

    bool MatchesAny(const std::vector<FilterEntry>& list, RE::AlchemyItem* potion) {
        for (const auto& e : list) {
            if (EntryMatches(e, potion)) {
                return true;
            }
        }

        return false;
    }

    //
    // Poisons and food are never drunk/granted. IsFood() alone let a
    // cooked rabbit through in testing, so the flag is read directly
    // too.
    //
    bool IsFoodOrPoison(RE::AlchemyItem* potion) {
        using Flag = RE::AlchemyItem::AlchemyFlag;

        return potion->IsPoison() || potion->IsFood() || potion->data.flags.any(Flag::kFoodItem);
    }

    //
    // =========================================================
    // Config model
    // =========================================================
    //

    enum class Targets { Hostile, All };
    enum class Prefer { Cheapest, Strongest };

    struct Settings {
        bool enable = false;
        std::vector<std::string> disableIfPluginLoaded;
        Targets targets = Targets::Hostile;
        float maxDistance = 3000.0f;
        float checkInterval = 1.0f;
        float cooldown = 8.0f;
        Prefer prefer = Prefer::Cheapest;
        bool grantPotions = true;
    };

    struct PotionSetRaw {
        std::string name;
        std::vector<std::string> factions, actorKeywordWhitelist, actorKeywordBlacklist;
        std::vector<std::string> potionWhitelist, potionBlacklist;
        std::string actorValue;  // "Health(40)"
        std::string minCountText = "1", maxCountText = "1";
        std::string chanceText = "100";
        int maxPerCombat = 2;
    };

    struct PotionSet {
        std::string name;

        std::vector<RE::TESFaction*> factions;
        std::vector<RE::BGSKeyword*> actorKeywordWhitelist;
        std::vector<RE::BGSKeyword*> actorKeywordBlacklist;

        std::vector<FilterEntry> whitelist;
        std::vector<FilterEntry> blacklist;

        bool hasActorValue = false;
        RE::ActorValue av = RE::ActorValue::kNone;
        float threshold = 40.0f;  // % of the actor value

        Number minCount, maxCount, chance;
        int maxPerCombat = 2;  // per NPC, per combat, for THIS Set. 0 = no limit

        //
        // Every potion in the game that passes whitelist/blacklist --
        // what the NPC gets when this Set succeeds (ONE random entry,
        // Count times).
        //
        std::vector<RE::AlchemyItem*> grantPool;
    };

    Settings settings;
    bool effectivelyEnabled = false;
    bool installed = false;

    std::vector<PotionSet> sets;

    // Config and runtime state. The CombatManager listener (event threads), the Scheduler task and LoadConfig()/
    // ReloadConfig() (any thread) all touch it, so every entry point takes stateMutex. Recursive because Tick()/
    // OnCombatState() call helpers that need the same state.
    std::recursive_mutex stateMutex;
    std::unordered_set<RE::FormID> inCombat;
    std::unordered_map<RE::FormID, std::vector<int>> drinksThisCombat;  // per Set index
    std::unordered_set<RE::FormID> grantedActors;
    std::unordered_set<RE::FormID> noPotionLogged;  // log-spam guard, per combat

    AWA::CombatUtils::EventThrottle<RE::FormID> cooldownThrottle{std::chrono::milliseconds(8000)};

    std::mt19937 rng{std::random_device{}()};

    //
    // =========================================================
    // File discovery / ini reading
    // =========================================================
    //

    //
    // awaSuffix=false -> every Data/*_SetAWA.ini, alphabetical (same set
    // SettingsManager reads). awaSuffix=true -> every Data/*_AWA.ini,
    // alphabetical (same set ConfigManager reads).
    //
    std::vector<std::filesystem::path> FindIniFiles(bool awaSuffix) {
        std::vector<std::filesystem::path> result;

        std::error_code ec;

        for (const auto& entry : std::filesystem::directory_iterator(CONFIG_FOLDER, ec)) {
            if (!entry.is_regular_file()) {
                continue;
            }

            std::string name = Lower(entry.path().filename().string());

            if (!EndsWith(name, ".ini")) {
                continue;
            }

            if (EndsWith(name, awaSuffix ? "_awa.ini" : "_setawa.ini")) {
                result.push_back(entry.path());
            }
        }

        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
            return Lower(a.filename().string()) < Lower(b.filename().string());
        });

        return result;
    }

    //
    // Calls onLine(section, "", "") when a section starts, and
    // onLine(section, key, value) for every key=value inside it.
    //
    void ReadIni(const std::filesystem::path& path,
                 const std::function<void(const std::string&, const std::string&, const std::string&)>& onLine) {
        std::ifstream file(path);

        if (!file.is_open()) {
            ConfigLog::Get()->warn("NPCPotions: could not open {}", path.string());
            return;
        }

        std::string line, section;

        while (std::getline(file, line)) {
            ConfigUtils::Trim(line);

            if (line.empty() || line[0] == ';') {
                continue;
            }

            if (line.front() == '[' && line.back() == ']') {
                section = line.substr(1, line.size() - 2);
                ConfigUtils::Trim(section);
                onLine(section, "", "");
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

            onLine(section, key, value);
        }
    }

    //
    // =========================================================
    // Config parsing
    // =========================================================
    //

    void ParseMainKey(const std::string& key, const std::string& value) {
        auto badValue = [&]() { ConfigLog::Get()->error("NPCPotions: invalid {}='{}'", key, value); };

        if (ConfigUtils::KeyEquals(key, "EnableNPCsUsePotion")) {
            settings.enable = ConfigUtils::ParseBool(value);
        }

        else if (ConfigUtils::KeyEquals(key, "DisableIfPluginLoaded")) {
            settings.disableIfPluginLoaded = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "Targets")) {
            std::string v = Lower(value);

            if (v == "hostile") {
                settings.targets = Targets::Hostile;
            } else if (v == "all") {
                settings.targets = Targets::All;
            } else {
                badValue();
            }
        }

        else if (ConfigUtils::KeyEquals(key, "MaxDistance")) {
            if (!TryParseFloat(value, settings.maxDistance)) badValue();
        }

        else if (ConfigUtils::KeyEquals(key, "CheckInterval")) {
            if (!TryParseFloat(value, settings.checkInterval)) badValue();
        }

        else if (ConfigUtils::KeyEquals(key, "Cooldown")) {
            if (!TryParseFloat(value, settings.cooldown)) badValue();
        }

        else if (ConfigUtils::KeyEquals(key, "Prefer")) {
            std::string v = Lower(value);

            if (v == "cheapest") {
                settings.prefer = Prefer::Cheapest;
            } else if (v == "strongest") {
                settings.prefer = Prefer::Strongest;
            } else {
                badValue();
            }
        }

        else if (ConfigUtils::KeyEquals(key, "GrantPotions")) {
            settings.grantPotions = ConfigUtils::ParseBool(value);
        }

        else {
            ConfigLog::Get()->warn("NPCPotions: unknown key '{}' in [NPCPotions]", key);
        }
    }

    void ParseSetKey(PotionSetRaw& set, const std::string& key, const std::string& value) {
        if (ConfigUtils::KeyEquals(key, "Faction")) {
            set.factions = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "ActorKeywordWhitelist")) {
            set.actorKeywordWhitelist = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "ActorKeywordBlacklist")) {
            set.actorKeywordBlacklist = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "PotionWhitelist")) {
            set.potionWhitelist = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "PotionBlacklist")) {
            set.potionBlacklist = SplitList(value);
        }

        else if (ConfigUtils::KeyEquals(key, "ActorValue")) {
            set.actorValue = value;
        }

        else if (ConfigUtils::KeyEquals(key, "Count")) {
            auto parts = SplitList(value);

            if (parts.size() == 1) {
                set.minCountText = set.maxCountText = parts[0];
            } else if (parts.size() == 2) {
                set.minCountText = parts[0];
                set.maxCountText = parts[1];
            } else {
                ConfigLog::Get()->error("NPCPotions: invalid Count '{}' in [NPCPotionSet:{}] (expected N or Min,Max)", value,
                              set.name);
            }
        }

        else if (ConfigUtils::KeyEquals(key, "Chance")) {
            set.chanceText = value;
        }

        else if (ConfigUtils::KeyEquals(key, "MaxPerCombat")) {
            if (!TryParseInt(value, set.maxPerCombat) || set.maxPerCombat < 0) {
                ConfigLog::Get()->error("NPCPotions: invalid MaxPerCombat '{}' in [NPCPotionSet:{}]", value, set.name);
                set.maxPerCombat = 2;
            }
        }

        else {
            ConfigLog::Get()->warn("NPCPotions: unknown key '{}' in [NPCPotionSet:{}]", key, set.name);
        }
    }

    bool IsPluginLoaded(const std::string& name) {
        if (EndsWith(Lower(name), ".dll")) {
            return GetModuleHandleA(name.c_str()) != nullptr;
        }

        auto* dataHandler = RE::TESDataHandler::GetSingleton();

        return dataHandler && dataHandler->LookupModByName(name) != nullptr;
    }

    //
    // =========================================================
    // Runtime
    // =========================================================
    //

    bool ActorHasKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (auto* base = actor->GetActorBase(); base && base->HasKeyword(keyword)) {
            return true;
        }

        if (auto* race = actor->GetRace(); race && race->HasKeyword(keyword)) {
            return true;
        }

        return false;
    }

    bool IsEligible(RE::Actor* actor) {
        if (!actor || actor->IsPlayerRef() || actor->IsDead() || !actor->GetActorBase()) {
            return false;
        }

        if (settings.targets == Targets::Hostile) {
            auto* player = RE::PlayerCharacter::GetSingleton();

            if (!player || !actor->IsHostileToActor(player)) {
                return false;
            }
        }

        return true;
    }

    //
    // ActorKeywordBlacklist always excludes. Then, if the Set lists
    // any Faction/ActorKeywordWhitelist, the NPC needs to match at
    // least one of them; if it lists none, every eligible NPC matches.
    //
    bool ActorMatchesSet(RE::Actor* actor, const PotionSet& set) {
        for (auto* keyword : set.actorKeywordBlacklist) {
            if (ActorHasKeyword(actor, keyword)) return false;
        }

        if (set.factions.empty() && set.actorKeywordWhitelist.empty()) {
            return true;
        }

        for (auto* faction : set.factions) {
            if (actor->IsInFaction(faction)) return true;
        }

        for (auto* keyword : set.actorKeywordWhitelist) {
            if (ActorHasKeyword(actor, keyword)) return true;
        }

        return false;
    }

    bool PotionPassesSet(RE::AlchemyItem* potion, const PotionSet& set, std::uint16_t level) {
        if (!potion || IsFoodOrPoison(potion)) {
            return false;
        }

        return MatchesAnyForLevel(set.whitelist, potion, level) && !MatchesAny(set.blacklist, potion);
    }

    //
    // Rolls every Set that matches this NPC, once per NPC ever
    // (persisted in the save). Each matching Set rolls Chance%, and on
    // success gives Count of ONE random potion from its pool.
    // An NPC only counts as "already rolled" if at least one Set
    // matched it -- otherwise it would be locked out forever of Sets
    // added later.
    //
    void RollSets(RE::Actor* actor) {
        auto id = actor->GetFormID();

        if (!settings.grantPotions || sets.empty()) {
            logger::info("NPCPotions: {:08X} not rolled (GrantPotions={}, {} set(s) loaded)", id, settings.grantPotions,
                         sets.size());
            return;
        }

        if (grantedActors.count(id)) {
            logger::info("NPCPotions: {:08X} already rolled before -- no potions given", id);
            return;
        }

        std::uniform_real_distribution<float> chanceRoll(0.0f, 100.0f);

        bool anyMatch = false;

        for (const auto& set : sets) {
            if (!ActorMatchesSet(actor, set)) {
                logger::info("NPCPotions: {:08X} does not match Set '{}'", id, set.name);
                continue;
            }

            anyMatch = true;

            if (set.grantPool.empty()) {
                logger::warn("NPCPotions: Set '{}' matches {:08X} but its potion pool is empty", set.name, id);
                continue;
            }

            float chance = set.chance.Eval();
            float roll = chanceRoll(rng);

            if (roll >= chance) {
                logger::info("NPCPotions: Set '{}' chance failed for {:08X} (rolled {:.0f}, Chance={:.0f})", set.name,
                             id, roll, chance);
                continue;
            }

            int lo = std::max(0, static_cast<int>(set.minCount.Eval()));
            int hi = std::max(lo, static_cast<int>(set.maxCount.Eval()));

            std::uniform_int_distribution<int> countRoll(lo, hi);
            int count = countRoll(rng);

            if (count <= 0) {
                continue;
            }

            //
            // The pool only knows what the whitelist matches; entries with a
            // minimum level are filtered here, against THIS NPC's level.
            //
            auto level = actor->GetLevel();

            std::vector<RE::AlchemyItem*> eligible;

            for (auto* candidate : set.grantPool) {
                if (MatchesAnyForLevel(set.whitelist, candidate, level)) {
                    eligible.push_back(candidate);
                }
            }

            if (eligible.empty()) {
                logger::info("NPCPotions: Set '{}' has no potion available for {:08X} at level {}", set.name, id,
                             level);
                continue;
            }

            std::uniform_int_distribution<std::size_t> pick(0, eligible.size() - 1);
            auto* potion = eligible[pick(rng)];

            actor->AddObjectToContainer(potion, nullptr, count, nullptr);

            logger::info("NPCPotions: gave {}x '{}' to {:08X} (Set '{}')", count, potion->GetName(), id, set.name);
        }

        if (anyMatch) {
            grantedActors.insert(id);
        }
    }

    void TryDrink(RE::Actor* actor) {
        auto id = actor->GetFormID();
        auto& used = drinksThisCombat[id];

        if (used.size() != sets.size()) {
            used.assign(sets.size(), 0);
        }

        auto* owner = actor->AsActorValueOwner();

        if (!owner) {
            return;
        }

        for (std::size_t i = 0; i < sets.size(); ++i) {
            const auto& set = sets[i];

            if (!set.hasActorValue || !ActorMatchesSet(actor, set)) {
                continue;
            }

            if (set.maxPerCombat > 0 && used[i] >= set.maxPerCombat) {
                continue;
            }

            float maxValue = owner->GetPermanentActorValue(set.av);

            if (maxValue <= 0.0f) {
                continue;
            }

            float percent = owner->GetActorValue(set.av) / maxValue * 100.0f;

            if (percent > set.threshold) {
                continue;
            }

            auto inventory =
                actor->GetInventory([](RE::TESBoundObject& obj) { return obj.Is(RE::FormType::AlchemyItem); });

            RE::AlchemyItem* best = nullptr;
            auto level = actor->GetLevel();

            for (auto& [object, data] : inventory) {
                if (data.first <= 0) {
                    continue;
                }

                auto* potion = object ? object->As<RE::AlchemyItem>() : nullptr;

                if (!PotionPassesSet(potion, set, level)) {
                    continue;
                }

                if (!best) {
                    best = potion;
                } else if (settings.prefer == Prefer::Cheapest ? potion->GetGoldValue() < best->GetGoldValue()
                                                               : potion->GetGoldValue() > best->GetGoldValue()) {
                    best = potion;
                }
            }

            if (!best) {
                if (noPotionLogged.insert(id).second) {
                    logger::info(
                        "NPCPotions: {:08X} is at {:.0f}% (Set '{}', Threshold={:.0f}) but carries no matching potion",
                        id, percent, set.name, set.threshold);
                }

                continue;
            }

            if (!cooldownThrottle.ShouldDispatch(id)) {
                return;
            }

            actor->DrinkPotion(best, nullptr);

            ++used[i];

            logger::info("NPCPotions: {:08X} drank '{}' (Set '{}', {:.0f}%)", id, best->GetName(), set.name, percent);

            return;
        }
    }

    void Tick() {
        std::lock_guard lock(stateMutex);

        if (!effectivelyEnabled || inCombat.empty()) {
            return;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player || !player->Is3DLoaded()) {
            return;
        }

        std::vector<RE::FormID> ids(inCombat.begin(), inCombat.end());

        for (auto id : ids) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);

            if (!actor || actor->IsDead()) {
                inCombat.erase(id);
                drinksThisCombat.erase(id);
                continue;
            }

            //
            // The exit event can be missed (CombatManager skips an
            // actor's first event), so confirm the NPC is still fighting.
            //
            if (!actor->IsInCombat()) {
                inCombat.erase(id);
                drinksThisCombat.erase(id);
                noPotionLogged.erase(id);
                continue;
            }

            if (!actor->Is3DLoaded()) {
                continue;
            }

            if (settings.maxDistance > 0.0f &&
                actor->GetPosition().GetDistance(player->GetPosition()) > settings.maxDistance) {
                continue;
            }

            TryDrink(actor);
        }
    }

    void OnCombatState(const CombatManager::CombatStateEvent& event) {
        std::lock_guard lock(stateMutex);

        if (!event.actor || event.isPlayerActor) {
            return;
        }

        auto id = event.actor->GetFormID();

        if (event.exitedCombat) {
            inCombat.erase(id);
            drinksThisCombat.erase(id);
            noPotionLogged.erase(id);
            return;
        }

        //
        // CombatManager deliberately does NOT flag the FIRST event it
        // sees for an actor as "entered combat" (no previous state to
        // compare against) -- but for an NPC that never fought before,
        // that first event IS None -> Combat. So it's treated as an
        // entry here: a first event already carrying the Combat state.
        //
        bool entered =
            event.enteredCombat || (!event.hadPreviousState && event.newState == RE::ACTOR_COMBAT_STATE::kCombat);

        if (!entered) {
            return;
        }

        if (!effectivelyEnabled) {
            return;
        }

        bool eligible = IsEligible(event.actor);

        logger::info("NPCPotions: {:08X} '{}' entered combat (eligible={})", id, event.actor->GetName(), eligible);

        if (!eligible) {
            return;
        }

        RollSets(event.actor);

        inCombat.insert(id);
        drinksThisCombat[id].assign(sets.size(), 0);
    }
}

void NPCPotionManager::LoadConfig() {
    std::lock_guard lock(stateMutex);

    settings = Settings{};
    sets.clear();
    effectivelyEnabled = false;

    //
    // 1) [NPCPotions] from every *_SetAWA.ini
    //
    for (const auto& path : FindIniFiles(false)) {
        ReadIni(path, [](const std::string& section, const std::string& key, const std::string& value) {
            if (section == SECTION_MAIN && !key.empty()) {
                ParseMainKey(key, value);
            }
        });
    }

    //
    // 2) [NPCPotionSet:] from every *_AWA.ini (same name in more than
    //    one file merges key by key, like ConfigManager does for its
    //    own sections)
    //
    std::vector<PotionSetRaw> rawSets;

    for (const auto& path : FindIniFiles(true)) {
        ReadIni(path, [&](const std::string& section, const std::string& key, const std::string& value) {
            if (section.rfind(PREFIX_SET, 0) != 0) {
                return;
            }

            std::string name = section.substr(PREFIX_SET.size());

            auto it =
                std::find_if(rawSets.begin(), rawSets.end(), [&](const PotionSetRaw& s) { return s.name == name; });

            if (it == rawSets.end()) {
                PotionSetRaw raw;
                raw.name = name;
                rawSets.push_back(raw);
                it = rawSets.end() - 1;
            }

            if (!key.empty()) {
                ParseSetKey(*it, key, value);
            }
        });
    }

    //
    // 3) Resolve Sets
    //
    auto* dataHandler = RE::TESDataHandler::GetSingleton();

    for (const auto& raw : rawSets) {
        PotionSet set;
        set.name = raw.name;
        set.maxPerCombat = raw.maxPerCombat;

        auto resolveNumber = [&](const std::string& text, Number& out, const char* field, float fallback) {
            if (!ParseNumber(text, out)) {
                ConfigLog::Get()->error(
                    "NPCPotions: [NPCPotionSet:{}] invalid {} '{}' (expected a number or Global:EditorID, optionally "
                    "*N or /N) -- using {}",
                    raw.name, field, text, fallback);

                out = Number{};
                out.value = fallback;
            }
        };

        resolveNumber(raw.minCountText, set.minCount, "Count", 1.0f);
        resolveNumber(raw.maxCountText, set.maxCount, "Count", 1.0f);
        resolveNumber(raw.chanceText, set.chance, "Chance", 100.0f);

        if (!raw.actorValue.empty()) {
            if (ParseActorValue(raw.actorValue, set.av, set.threshold)) {
                set.hasActorValue = true;
            } else {
                ConfigLog::Get()->error(
                    "NPCPotions: [NPCPotionSet:{}] invalid ActorValue '{}' (expected Health/Magicka/Stamina, "
                    "optionally "
                    "with (Threshold)) -- this Set won't make NPCs drink",
                    raw.name, raw.actorValue);
            }
        }

        //
        // Faction= takes "Faction:EditorID" entries; ActorKeywordWhitelist=
        // / ActorKeywordBlacklist= take "Keyword:EditorID" entries.
        //
        auto typedId = [&](const std::string& token, std::string_view expected, const char* field,
                           std::string& id) -> bool {
            std::string prefix;
            SplitPrefix(token, prefix, id);

            if (Lower(prefix) != Lower(std::string(expected))) {
                ConfigLog::Get()->error("NPCPotions: [NPCPotionSet:{}] {} entry '{}' must be written as {}:EditorID", raw.name,
                              field, token, expected);
                return false;
            }

            return true;
        };

        for (const auto& token : raw.factions) {
            std::string id;

            if (!typedId(token, "Faction", "Faction", id)) {
                continue;
            }

            if (auto* f = FormUtils::LookupRef<RE::TESFaction>(id)) {
                set.factions.push_back(f);
            } else {
                ConfigLog::Get()->warn("NPCPotions: [NPCPotionSet:{}] Faction '{}' not found", raw.name, id);
            }
        }

        for (const auto& token : raw.actorKeywordWhitelist) {
            std::string id;

            if (!typedId(token, "Keyword", "ActorKeywordWhitelist", id)) {
                continue;
            }

            if (auto* k = FormUtils::LookupRef<RE::BGSKeyword>(id)) {
                set.actorKeywordWhitelist.push_back(k);
            } else {
                ConfigLog::Get()->warn("NPCPotions: [NPCPotionSet:{}] ActorKeywordWhitelist '{}' not found", raw.name, id);
            }
        }

        for (const auto& token : raw.actorKeywordBlacklist) {
            std::string id;

            if (!typedId(token, "Keyword", "ActorKeywordBlacklist", id)) {
                continue;
            }

            if (auto* k = FormUtils::LookupRef<RE::BGSKeyword>(id)) {
                set.actorKeywordBlacklist.push_back(k);
            } else {
                ConfigLog::Get()->warn("NPCPotions: [NPCPotionSet:{}] ActorKeywordBlacklist '{}' not found", raw.name, id);
            }
        }

        std::string context = "[NPCPotionSet:" + raw.name + "]";

        ParseFilter(raw.potionWhitelist, set.whitelist, context + " PotionWhitelist", true);
        ParseFilter(raw.potionBlacklist, set.blacklist, context + " PotionBlacklist");

        if (set.whitelist.empty()) {
            ConfigLog::Get()->warn("NPCPotions: [NPCPotionSet:{}] has no valid PotionWhitelist -- dropped", raw.name);
            continue;
        }

        //
        // Pool of potions this Set can give: every potion in the game
        // that passes whitelist/blacklist (nameless ones skipped --
        // test/unused records).
        //
        if (dataHandler) {
            for (auto* potion : dataHandler->GetFormArray<RE::AlchemyItem>()) {
                if (!potion || IsFoodOrPoison(potion)) {
                    continue;
                }

                const char* name = potion->GetName();

                if (!name || !*name) {
                    continue;
                }

                if (MatchesAny(set.whitelist, potion) && !MatchesAny(set.blacklist, potion)) {
                    set.grantPool.push_back(potion);
                }
            }
        }

        ConfigLog::Get()->info("NPCPotions: [NPCPotionSet:{}] -> {} potion(s) in pool{}", raw.name, set.grantPool.size(),
                     set.hasActorValue ? "" : " (no ActorValue: gives potions, never triggers a drink)");

        sets.push_back(std::move(set));
    }

    //
    // 4) Conflicting mods
    //
    bool conflict = false;

    for (const auto& name : settings.disableIfPluginLoaded) {
        if (IsPluginLoaded(name)) {
            ConfigLog::Get()->warn("NPCPotions: '{}' is loaded -- NPC potion system disabled to avoid doubling it", name);
            conflict = true;
            break;
        }
    }

    settings.checkInterval = std::max(settings.checkInterval, 0.25f);

    cooldownThrottle.SetInterval(
        std::chrono::milliseconds(static_cast<long long>(std::max(settings.cooldown, 0.0f) * 1000.0f)));

    effectivelyEnabled = settings.enable && !conflict;

    if (effectivelyEnabled && sets.empty()) {
        ConfigLog::Get()->warn("NPCPotions: enabled, but no valid [NPCPotionSet:] was found -- nothing will happen");
    }

    ConfigLog::Get()->info("NPCPotions: {} (enable={}, conflict={}) | {} set(s), Targets={}, Prefer={}",
                 effectivelyEnabled ? "ENABLED" : "disabled", settings.enable, conflict, sets.size(),
                 settings.targets == Targets::Hostile ? "Hostile" : "All",
                 settings.prefer == Prefer::Cheapest ? "Cheapest" : "Strongest");
}

void NPCPotionManager::Install() {
    std::lock_guard lock(stateMutex);

    if (installed) {
        return;
    }

    installed = true;

    CombatManager::RegisterCombatStateListener(OnCombatState);

    SchedulerManager::RegisterTask("NPCPotions", Tick,
                                   std::chrono::milliseconds(static_cast<long long>(settings.checkInterval * 1000.0f)));

    logger::info("NPCPotionManager installed");
}

void NPCPotionManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                            std::uint32_t version) {
    std::lock_guard lock(stateMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("NPCPotionManager: could not open save record");
        return;
    }

    auto count = static_cast<std::uint32_t>(grantedActors.size());

    serialization->WriteRecordData(count);

    for (auto id : grantedActors) {
        serialization->WriteRecordData(id);
    }
}

void NPCPotionManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(stateMutex);

    grantedActors.clear();

    std::uint32_t count = 0;

    if (!serialization->ReadRecordData(count)) {
        return;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        RE::FormID oldID = 0, newID = 0;

        if (!serialization->ReadRecordData(oldID)) {
            break;
        }

        if (serialization->ResolveFormID(oldID, newID)) {
            grantedActors.insert(newID);
        }
    }
}

void NPCPotionManager::ClearRuntimeState() {
    std::lock_guard lock(stateMutex);

    inCombat.clear();
    drinksThisCombat.clear();
    grantedActors.clear();
    noPotionLogged.clear();
    cooldownThrottle.Clear();

    logger::info("NPCPotionManager runtime state cleared");
}