#include "AWASkinningManager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "AWACombatManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWANotificationManager.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    // Raw config (strings) of ONE [Race:], resolved to pointers in Load(). Every field is independent: several
    // [Race:] sections can point at the same Global/Token (sum/share) or each at its own.
    struct RawRace {
        std::string lootEditorID;
        std::string tokenEditorID;
        std::string killCounterEditorID;
        std::string totalKilledEditorID;
        std::string totalSkinnedEditorID;
        std::string totalLootItemsEditorID;
    };

    struct ResolvedRace {
        RE::TESLevItem* loot = nullptr;
        RE::TESBoundObject* token = nullptr;
        RE::TESGlobal* killCounter = nullptr;
        RE::TESGlobal* totalKilled = nullptr;
        RE::TESGlobal* totalSkinned = nullptr;
        RE::TESGlobal* totalLootItems = nullptr;
    };

    // Filled during startup, read-only afterwards (no lock needed).
    std::vector<SkinningManager::SkinCreatureListener> listeners;

    // Rebuilt by Load() (kDataLoaded and ReloadConfig()) while OnDeath()/SkinCreature() read it, so access is locked.
    std::shared_mutex racesMutex;
    std::unordered_map<RE::FormID, ResolvedRace> races;  // key = Race FormID

    // Reads "Global:X" / "Form:X": same mandatory prefix as the rest of the project.
    bool ParseTyped(const std::string& value, const char* requiredType, std::string& outName, const char* context) {
        std::string type;
        std::string name;

        if (!ConfigUtils::SplitTypedReference(value, type, name) || type != requiredType) {
            ConfigLog::Get()->error("SkinningManager: '{}' in {} must use the '{}:' prefix", value, context,
                                    requiredType);
            return false;
        }

        outName = name;
        return true;
    }

    template <class T>
    T* Lookup(const std::string& editorID, const char* what) {
        if (editorID.empty()) {
            return nullptr;
        }

        auto* form = FormUtils::LookupRef<T>(editorID);

        if (!form) {
            ConfigLog::Get()->warn("SkinningManager: could not resolve {} '{}'", what, editorID);
        }

        return form;
    }

    void Bump(RE::TESGlobal* global, float amount = 1.0f) {
        if (global) {
            global->value += amount;
        }
    }

    // Copied whole from GiveLeveledLoot (GarddenObjectFunctions); only the logger changed.
    std::int32_t GiveLeveledLoot(RE::Actor* actor, RE::TESLevItem* lootList) {
        if (!actor || !lootList) {
            return 0;
        }

        RE::BSScrapArray<RE::CALCED_OBJECT> results;

        lootList->CalculateCurrentFormList(actor->GetLevel(), 1, results, 0, true);

        if (results.empty()) {
            return 0;
        }

        std::int32_t totalCount = 0;

        for (auto& result : results) {
            auto* boundObject = result.form ? result.form->As<RE::TESBoundObject>() : nullptr;

            if (!boundObject) {
                logger::warn("SkinningManager: generated form is not TESBoundObject: {:08X}",
                             result.form ? result.form->GetFormID() : 0);
                continue;
            }

            actor->AddObjectToContainer(boundObject, nullptr, result.count, nullptr);
            totalCount += result.count;
        }

        return totalCount;
    }

    int GraphInt(RE::Actor* actor, const char* name) {
        std::int32_t value = 0;
        actor->GetGraphVariableInt(name, value);
        return value;
    }

    void OnDeath(const CombatManager::DeathEvent& event) {
        if (!event.killedByPlayerSide || !event.victim) {
            return;
        }

        auto* race = event.victim->GetRace();

        if (!race) {
            return;
        }

        ResolvedRace resolved;

        {
            std::shared_lock lock(racesMutex);

            auto it = races.find(race->GetFormID());

            if (it == races.end()) {
                return;
            }

            resolved = it->second;
        }

        // Each [Race:] bumps its own Globals: if two races share the same TotalKilled=, the Global naturally
        // accumulates the kills of both.
        Bump(resolved.totalKilled);
        Bump(resolved.killCounter);
    }

}  // namespace

void SkinningManager::RegisterListener(SkinCreatureListener listener) { listeners.push_back(std::move(listener)); }

void SkinningManager::Load() {
    std::unordered_map<std::string, RawRace> rawRaces;  // key = Race EditorID

    const std::filesystem::path folder = "Data";

    std::error_code ec;

    if (!std::filesystem::exists(folder, ec)) {
        return;
    }

    // Alphabetical order, same merge criterion as the other *_AWA.ini: the last file wins (field by field, not the
    // whole section).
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
        RawRace* current = nullptr;

        while (std::getline(file, line)) {
            ConfigUtils::Trim(line);

            if (line.empty() || line[0] == ';') {
                continue;
            }

            if (line.front() == '[' && line.back() == ']') {
                std::string section = line.substr(1, line.size() - 2);
                current = nullptr;

                if (section.rfind("Race:", 0) == 0) {
                    std::string name = section.substr(5);
                    ConfigUtils::Trim(name);

                    if (!name.empty()) {
                        current = &rawRaces[name];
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

            if (ConfigUtils::KeyEquals(key, "Loot")) {
                ParseTyped(value, "Form", current->lootEditorID, "[Race:] Loot=");
            } else if (ConfigUtils::KeyEquals(key, "Token")) {
                ParseTyped(value, "Form", current->tokenEditorID, "[Race:] Token=");
            } else if (ConfigUtils::KeyEquals(key, "KillCounter")) {
                ParseTyped(value, "Global", current->killCounterEditorID, "[Race:] KillCounter=");
            } else if (ConfigUtils::KeyEquals(key, "TotalKilled")) {
                ParseTyped(value, "Global", current->totalKilledEditorID, "[Race:] TotalKilled=");
            } else if (ConfigUtils::KeyEquals(key, "TotalSkinned")) {
                ParseTyped(value, "Global", current->totalSkinnedEditorID, "[Race:] TotalSkinned=");
            } else if (ConfigUtils::KeyEquals(key, "TotalLootItems")) {
                ParseTyped(value, "Global", current->totalLootItemsEditorID, "[Race:] TotalLootItems=");
            } else {
                ConfigLog::Get()->warn("Unknown key '{}' in [Race:]", key);
            }
        }
    }

    std::unordered_map<RE::FormID, ResolvedRace> newRaces;

    for (auto& [raceEditorID, raw] : rawRaces) {
        auto* race = Lookup<RE::TESRace>(raceEditorID, "[Race:] race");

        if (!race) {
            continue;
        }

        ResolvedRace resolved;
        resolved.loot = Lookup<RE::TESLevItem>(raw.lootEditorID, "Loot");
        resolved.token = Lookup<RE::TESBoundObject>(raw.tokenEditorID, "Token");
        resolved.killCounter = Lookup<RE::TESGlobal>(raw.killCounterEditorID, "KillCounter Global");
        resolved.totalKilled = Lookup<RE::TESGlobal>(raw.totalKilledEditorID, "TotalKilled Global");
        resolved.totalSkinned = Lookup<RE::TESGlobal>(raw.totalSkinnedEditorID, "TotalSkinned Global");
        resolved.totalLootItems = Lookup<RE::TESGlobal>(raw.totalLootItemsEditorID, "TotalLootItems Global");

        newRaces[race->GetFormID()] = resolved;

        ConfigLog::Get()->info(
            "SkinningManager: [Race:{}] ({:08X}) loot={} token={} killCounter={} totalKilled={} totalSkinned={} "
            "totalLootItems={}",
            raceEditorID, race->GetFormID(), resolved.loot ? "ok" : "MISSING", resolved.token ? "ok" : "none",
            resolved.killCounter ? "ok" : "none", resolved.totalKilled ? "ok" : "none",
            resolved.totalSkinned ? "ok" : "none", resolved.totalLootItems ? "ok" : "none");
    }

    ConfigLog::Get()->info("SkinningManager: {} [Race:] section(s) read, {} resolved", rawRaces.size(),
                           newRaces.size());

    std::unique_lock lock(racesMutex);

    races = std::move(newRaces);
}

void SkinningManager::Install() {
    static bool installed = false;

    if (installed) {
        return;
    }

    installed = true;

    CombatManager::RegisterDeathListener(OnDeath);
}

bool SkinningManager::CanSkinCreature(RE::TESObjectREFR* target) {
    using AWANotification::NotificationManager;
    using AWANotification::Type;

    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player || !target) {
        return false;
    }

    // Same order as the original AddLoot. IsInCombat() only covers the "in combat" state (Papyrus'
    // GetCombatState()!=0 also caught "searching"): if that matters in game, switch to a direct ACTOR_COMBAT_STATE
    // check.
    if (player->IsInCombat()) {
        NotificationManager::Show(Type::CannotUseWhileInCombat);
    } else if (player->AsActorState()->IsWeaponDrawn()) {
        NotificationManager::Show(Type::CannotUseWithWeaponDrawn);
    } else if (GraphInt(player, "bInJumpState") == 1) {
        NotificationManager::Show(Type::CannotUseWhileJumping);
    } else if (player->AsActorState()->IsSwimming()) {
        NotificationManager::Show(Type::CannotUseWhileSwimming);
    } else if (GraphInt(player, "bIsRiding") == 1) {
        NotificationManager::Show(Type::CannotUseWhileRidingMount);
    } else if (player->AsActorState()->GetSitSleepState() == RE::SIT_SLEEP_STATE::kIsSitting) {
        NotificationManager::Show(Type::CannotUseWhileSitting);
    } else if (player->IsSneaking()) {
        NotificationManager::Show(Type::CannotUseWhileSneaking);
    } else {
        return true;
    }

    return false;
}

bool SkinningManager::SkinCreature(RE::TESObjectREFR* target) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* actor = target ? target->As<RE::Actor>() : nullptr;

    if (!player || !actor) {
        logger::warn("SkinCreature: target {:08X} is not an actor (or no player)", target ? target->GetFormID() : 0);
        return false;
    }

    auto* race = actor->GetRace();

    ResolvedRace entry;
    std::size_t raceCount = 0;
    bool found = false;

    if (race) {
        std::shared_lock lock(racesMutex);

        raceCount = races.size();

        if (auto it = races.find(race->GetFormID()); it != races.end()) {
            entry = it->second;
            found = true;
        }
    }

    logger::info("SkinCreature: called on {:08X} '{}', race {:08X} '{}' ({} [Race:] loaded)", actor->GetFormID(),
                 actor->GetName(), race ? race->GetFormID() : 0, race ? race->GetName() : "", raceCount);

    if (!race) {
        logger::warn("SkinCreature: actor {:08X} has no race", actor->GetFormID());
        return false;
    }

    if (!found) {
        logger::warn(
            "SkinCreature: race {:08X} has NO [Race:] section resolved (check the EditorID after 'Race:' and that "
            "SkinningManager::Load() ran -- {} race(s) loaded)",
            race->GetFormID(), raceCount);
        return false;
    }

    if (!entry.loot) {
        logger::warn("SkinCreature: race {:08X} has a [Race:] but its Loot= did not resolve", race->GetFormID());
        return false;
    }

    if (entry.token) {
        actor->RemoveItem(entry.token, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
    }

    std::int32_t lootCount = GiveLeveledLoot(player, entry.loot);

    if (lootCount == 0) {
        AWANotification::NotificationManager::Show(AWANotification::Type::NothingFromCreature);
    }

    Bump(entry.totalSkinned);
    Bump(entry.totalLootItems, static_cast<float>(lootCount));

    SkinCreatureEvent event;
    event.creature = actor;
    event.race = race;
    event.lootCount = lootCount;

    logger::info("SkinCreature: done, lootCount {}, {} listener(s) notified", lootCount, listeners.size());

    for (auto& listener : listeners) {
        listener(event);
    }

    return true;
}
