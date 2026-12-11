#include "AWACycleManager.h"

#include <algorithm>
#include <optional>
#include <mutex>
#include <unordered_map>

#include "AWAAbilityManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWACycleUIController.h"
#include "AWAEquipmentStateManager.h"
#include "AWAFormUtils.h"
#include "AWANotificationManager.h"
#include "AWASerializationUtils.h"
#include "RE/A/Actor.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Guards 'cycles' and persistentOrderCounter: input callbacks, ReloadConfig() (RegisterCycle) and Serialization
    // can run on different threads. Recursive because Toggle/Next call helpers that touch the map again.
    // GetCycle() returns a raw pointer into the map, so callers must not keep it across a reload.
    std::recursive_mutex cyclesMutex;

    std::unordered_map<std::string, CycleManager::Cycle> cycles;

    // Bumped every time a persistent cycle shows the UI: only gives the relative order between cycles on restore.
    std::uint64_t persistentOrderCounter = 0;
}

namespace {
    struct SerializedCycle {
        std::uint32_t nameLength;

        std::string name;

        std::uint32_t currentIndex;

        bool equipped;

        std::uint64_t persistentOrder;
    };
}

namespace {
    void TouchPersistentOrder(CycleManager::Cycle& cycle) {
        if (!cycle.persistent) {
            return;
        }

        cycle.persistentOrder = ++persistentOrderCounter;
    }
}

namespace {
    const char* SlotName(EquipSlot slot) {
        switch (slot) {
            case EquipSlot::LeftHand:
                return "LeftHand";
            case EquipSlot::RightHand:
                return "RightHand";
            case EquipSlot::Voice:
                return "Voice";
        }

        return "Unknown";
    }
}

namespace {
    bool HasOtherActiveCycle(const std::string& ignoreName, EquipSlot slot) {
        for (const auto& [name, cycle] : cycles) {
            if (name == ignoreName) continue;

            if (!cycle.equipped) continue;

            if (cycle.slot != slot) continue;

            return true;
        }

        return false;
    }

    void ResetCycle(CycleManager::Cycle& cycle) {
        cycle.equipped = false;

        if (cycle.behavior == CycleBehavior::Consume) {
            cycle.currentIndex = -1;
        } else {
            cycle.currentIndex = 0;
        }
    }

    void SelectCurrentEntry(CycleManager::Cycle& cycle, bool showUI) {
        if (cycle.entries.empty()) {
            return;
        }

        if (cycle.currentIndex < 0) {
            return;
        }

        if (static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
            return;
        }

        auto* ability = cycle.entries[cycle.currentIndex];

        const auto& resolved = AbilityManager::ResolveRank(*ability, cycle.requiresOwnership);

        if (showUI) {
            TouchPersistentOrder(cycle);

            AWACycleUI::Controller::GetSingleton()->ShowCycle(cycle, resolved);
        }

        logger::info("Cycle '{}' selected -> '{}'", cycle.name, resolved.name);
    }

    void ConsumeCurrentEntry(CycleManager::Cycle& cycle, bool showUI) {
        if (cycle.entries.empty()) {
            return;
        }

        if (cycle.currentIndex < 0) {
            return;
        }

        if (static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
            return;
        }

        auto* ability = cycle.entries[cycle.currentIndex];

        const auto& resolved = AbilityManager::ResolveRank(*ability, cycle.requiresOwnership);

        AbilityManager::Consume(resolved, cycle.requiresOwnership);

        if (showUI) {
            TouchPersistentOrder(cycle);

            AWACycleUI::Controller::GetSingleton()->ShowCycle(cycle, resolved);
        }

        logger::info("Cycle '{}' consumed '{}'", cycle.name, resolved.name);
    }

    void EquipCurrentEntry(CycleManager::Cycle& cycle, bool showUI) {
        if (cycle.entries.empty()) {
            return;
        }

        if (cycle.currentIndex < 0) {
            return;
        }

        if (static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
            return;
        }

        auto* ability = cycle.entries[cycle.currentIndex];

        const auto& resolved = AbilityManager::ResolveRank(*ability, cycle.requiresOwnership);

        AbilityManager::Equip(resolved, cycle.slot, cycle.requiresOwnership);

        if (showUI) {
            TouchPersistentOrder(cycle);

            AWACycleUI::Controller::GetSingleton()->ShowCycle(cycle, resolved);
        }

        logger::info("Cycle '{}' -> '{}'", cycle.name, resolved.name);
    }

    void ApplyCycleEntry(CycleManager::Cycle& cycle, bool showUI) {
        switch (cycle.behavior) {
            case CycleBehavior::Equip: {
                EquipCurrentEntry(cycle, showUI);
                break;
            }

            case CycleBehavior::Select: {
                SelectCurrentEntry(cycle, showUI);
                break;
            }

            case CycleBehavior::Consume:
                ConsumeCurrentEntry(cycle, showUI);
                break;

            default:
                break;
        }
    }

    bool CanUseEntry(RE::PlayerCharacter* player, const AbilityInputConfig* ability) {
        //
        // No rank chain -> usual behavior (only checks this ability)
        //
        if (ability->rankChain.empty()) {
            auto* form = FormUtils::ResolveForm(*ability);

            if (!form) {
                logger::info("Could not resolve {}", ability->name);
                return false;
            }

            return AbilityManager::PlayerKnowsAbility(*ability);
        }

        //
        // With rank chain -> usable if the player knows ANY rank in the chain
        //
        for (const auto* rank : ability->rankChain) {
            if (AbilityManager::PlayerKnowsAbility(*rank)) {
                return true;
            }
        }

        return false;
    }
}

namespace {
    // Which "family" an AbilityType belongs to for mixing entries within one Cycle: Potion/Poison (both go
    // through Consume()), Spell/Weapon (both respect the Cycle's Slot=), and Shout alone (EquipShout() always goes
    // to the Voice slot regardless of Slot=). Unknown never matches anything, so an unresolved ability is always
    // rejected below.
    enum class CycleEntryFamily { Consume, Shout, Equip, Unknown };

    CycleEntryFamily FamilyOf(AbilityType type) {
        switch (type) {
            case AbilityType::Potion:
            case AbilityType::Poison:
                return CycleEntryFamily::Consume;

            case AbilityType::Shout:
                return CycleEntryFamily::Shout;

            case AbilityType::Spell:
            case AbilityType::Weapon:
                return CycleEntryFamily::Equip;

            default:
                return CycleEntryFamily::Unknown;
        }
    }
}

void CycleManager::RegisterCycle(const CycleConfig& config) {
    std::lock_guard lock(cyclesMutex);

    Cycle cycle;
    cycle.name = config.name;
    cycle.behavior = config.behavior;
    cycle.requiresOwnership = config.requiresOwnership;
    cycle.slot = config.slot;
    cycle.persistent = config.persistent;
    cycle.persistentDirection = config.persistentDirection;
    cycle.hudBackgroundColor = config.hudBackgroundColor;
    cycle.hudIconColor = config.hudIconColor;
    cycle.hudHeaderColor = config.hudHeaderColor;
    cycle.hudTextColor = config.hudTextColor;

    ConfigLog::Get()->info("Registering cycle '{}' persistent={} direction={}", cycle.name, cycle.persistent,
                           cycle.persistentDirection == PersistentDirection::Up ? "Up" : "Down");

    ResetCycle(cycle);

    ConfigLog::Get()->info("Cycle '{}' registered with slot {}", cycle.name, SlotName(cycle.slot));

    const auto& abilities = ConfigManager::GetAbilityInputs();

    // Set by the first successfully resolved entry: every later entry must belong to the same family (see
    // FamilyOf) or it's discarded. This is what stops a Cycle from mixing, say, a Shout into a Spell/Weapon Cycle.
    std::optional<CycleEntryFamily> cycleFamily;

    for (const auto& ref : config.entries) {
        std::string entryName = FormUtils::ResolveReferenceName(ref);

        auto it = std::find_if(abilities.begin(), abilities.end(),
                               [&](const AbilityInputConfig& ability) { return ability.name == entryName; });

        if (it == abilities.end()) {
            ConfigLog::Get()->warn("Cycle '{}' references unknown ability '{}:{}'", config.name, ref.type,
                                   ref.editorID);

            continue;
        }

        CycleEntryFamily family = FamilyOf(it->type);

        if (!cycleFamily) {
            cycleFamily = family;
        } else if (family != *cycleFamily) {
            ConfigLog::Get()->warn(
                "Cycle '{}': entry '{}' doesn't match the type of the Cycle's first entry, discarding it", config.name,
                entryName);

            continue;
        }

        cycle.entries.push_back(&(*it));

        ConfigLog::Get()->info("Cycle '{}' added '{}'", config.name, entryName);
    }

    if (cycle.entries.empty()) {
        ConfigLog::Get()->warn("Cycle '{}' has no valid entries", config.name);

        return;
    }

    // Keep what was already selected/equipped before this reload: ResetCycle() above only gives a sensible
    // default to a NEW Cycle. One that already existed (a ReloadConfig() re-run, not the first kDataLoaded) must
    // keep tracking the SAME position the player really has equipped, or the next Cycle/Activate desyncs from
    // what's actually in their hand.
    if (auto it = cycles.find(cycle.name); it != cycles.end()) {
        if (it->second.currentIndex >= 0 && static_cast<std::size_t>(it->second.currentIndex) < cycle.entries.size()) {
            cycle.currentIndex = it->second.currentIndex;
            cycle.equipped = it->second.equipped;
        }
    }

    cycles.erase(cycle.name);
    cycles.emplace(cycle.name, std::move(cycle));

    ConfigLog::Get()->info("Registered cycle '{}' ({} entries)", config.name, cycles[config.name].entries.size());
}

void CycleManager::Toggle(const std::string& cycleName) {
    std::lock_guard lock(cyclesMutex);

    auto it = cycles.find(cycleName);

    if (it == cycles.end()) {
        return;
    }

    auto& cycle = it->second;

    auto player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }

    //
    // ACTIVATE CYCLE
    //
    if (!cycle.equipped) {
        // If it requires ownership, checks whether at least one entry the player already has/knows exists.
        if (cycle.requiresOwnership) {
            auto dataHandler = RE::TESDataHandler::GetSingleton();
            if (!dataHandler) {
                return;
            }

            bool found = false;

            for (auto* ability : cycle.entries) {
                if (CanUseEntry(player, ability)) {
                    found = true;
                    break;
                }
            }

            if (!found) {
                logger::info("Player has no usable entries in cycle '{}'", cycle.name);
                AWANotification::NotificationManager::Show(AWANotification::Type::CycleUnavailable);
                return;
            }
        }

        // Saves what was equipped before.
        if (cycle.behavior == CycleBehavior::Equip) {
            if (!HasOtherActiveCycle(cycle.name, cycle.slot)) {
                EquipmentStateManager::BeginOverride(cycle.slot);
            }
        }

        cycle.equipped = true;

        if (cycle.currentIndex < 0 || static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
            cycle.currentIndex = 0;
        }

        logger::info("Equipping cycle '{}' using {} slot", cycle.name, SlotName(cycle.slot));

        ApplyCycleEntry(cycle, true);

        return;
    }

    //
    // UNEQUIP
    //
    cycle.equipped = false;

    logger::info("Cycle '{}' unequipped", cycle.name);

    if (cycle.behavior == CycleBehavior::Equip) {
        if (!HasOtherActiveCycle(cycle.name, cycle.slot)) {
            EquipmentStateManager::EndOverride(cycle.slot);
        }
    }
}

void CycleManager::Consume(const std::string& cycleName) {
    std::lock_guard lock(cyclesMutex);

    auto it = cycles.find(cycleName);

    if (it == cycles.end()) {
        return;
    }

    auto& cycle = it->second;

    if (cycle.behavior != CycleBehavior::Consume) {
        return;
    }

    ConsumeCurrentEntry(cycle, true);
}

const CycleManager::Cycle* CycleManager::GetCycle(const std::string& name) {
    std::lock_guard lock(cyclesMutex);

    auto it = cycles.find(name);

    if (it == cycles.end()) {
        return nullptr;
    }

    return &it->second;
}

const AbilityInputConfig* CycleManager::GetCurrentAbility(const std::string& cycleName) {
    std::lock_guard lock(cyclesMutex);

    auto it = cycles.find(cycleName);

    if (it == cycles.end()) {
        return nullptr;
    }

    auto& cycle = it->second;

    if (cycle.entries.empty()) {
        return nullptr;
    }

    if (cycle.currentIndex < 0) {
        return nullptr;
    }

    if (static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
        return nullptr;
    }

    return cycle.entries[cycle.currentIndex];
}

void CycleManager::Next(const std::string& cycleName) {
    std::lock_guard lock(cyclesMutex);

    auto it = cycles.find(cycleName);

    if (it == cycles.end()) {
        return;
    }

    auto& cycle = it->second;

    if (cycle.behavior != CycleBehavior::Consume && !cycle.equipped) {
        logger::debug("Cycle '{}' ignored (not equipped)", cycle.name);
        return;
    }

    if (cycle.entries.empty()) {
        return;
    }

    auto player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return;
    }

    cycle.currentIndex++;

    if (cycle.currentIndex >= static_cast<int>(cycle.entries.size())) {
        cycle.currentIndex = 0;
    }

    for (std::size_t i = 0; i < cycle.entries.size(); i++) {
        auto* ability = cycle.entries[cycle.currentIndex];

        if (!cycle.requiresOwnership) {
            if (cycle.behavior == CycleBehavior::Consume) {
                const auto& resolved = AbilityManager::ResolveRank(*ability, cycle.requiresOwnership);

                AbilityManager::EnsureAvailable(resolved, cycle.requiresOwnership);
                SelectCurrentEntry(cycle, true);
            } else {
                ApplyCycleEntry(cycle, true);
            }

            return;
        }

        if (CanUseEntry(player, ability)) {
            if (cycle.behavior == CycleBehavior::Consume) {
                const auto& resolved = AbilityManager::ResolveRank(*ability, cycle.requiresOwnership);

                AbilityManager::EnsureAvailable(resolved, cycle.requiresOwnership);
                SelectCurrentEntry(cycle, true);
            } else {
                ApplyCycleEntry(cycle, true);
            }

            return;
        }

        cycle.currentIndex++;

        if (cycle.currentIndex >= static_cast<int>(cycle.entries.size())) {
            cycle.currentIndex = 0;
        }
    }

    logger::info("Cycle '{}' has no usable entries", cycle.name);
    AWANotification::NotificationManager::Show(AWANotification::Type::CycleUnavailable);
}

// ---- Serialization ----

void CycleManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    std::lock_guard lock(cyclesMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        return;
    }

    std::uint32_t count = static_cast<std::uint32_t>(cycles.size());

    SerializationUtils::Write(serialization, count);

    for (const auto& [name, cycle] : cycles) {
        SerializationUtils::WriteString(serialization, name);

        std::int32_t index = cycle.currentIndex;

        SerializationUtils::Write(serialization, index);
        SerializationUtils::Write(serialization, cycle.equipped);
        SerializationUtils::Write(serialization, cycle.persistentOrder);
    }

    logger::info("Saved {} cycles", count);
}

void CycleManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t version) {
    std::lock_guard lock(cyclesMutex);

    logger::info("Cycles registered: {}", cycles.size());

    std::uint32_t count = 0;

    if (!SerializationUtils::Read(serialization, count)) {
        return;
    }

    std::uint64_t maxPersistentOrder = 0;

    for (std::uint32_t i = 0; i < count; i++) {
        std::string name;
        std::int32_t currentIndex = 0;
        bool equipped = false;
        std::uint64_t persistentOrder = 0;

        if (!SerializationUtils::ReadString(serialization, name) ||
            !SerializationUtils::Read(serialization, currentIndex) ||
            !SerializationUtils::Read(serialization, equipped)) {
            logger::error("Cycle save data ended unexpectedly, dropping the rest");
            break;
        }

        // Old saves (version 1) don't have this field.
        if (version >= 2) {
            SerializationUtils::Read(serialization, persistentOrder);
        }

        maxPersistentOrder = std::max(maxPersistentOrder, persistentOrder);

        auto it = cycles.find(name);

        if (it == cycles.end()) {
            logger::warn("Cycle '{}' no longer exists. Skipping.", name);
            continue;
        }

        auto& cycle = it->second;

        if (cycle.entries.empty()) {
            ResetCycle(cycle);
            continue;
        } else if (currentIndex < -1) {
            cycle.currentIndex = -1;
        } else if (currentIndex >= static_cast<std::int32_t>(cycle.entries.size())) {
            cycle.currentIndex = static_cast<std::int32_t>(cycle.entries.size()) - 1;
        } else {
            cycle.currentIndex = currentIndex;
        }

        cycle.equipped = equipped;
        cycle.persistentOrder = persistentOrder;
    }

    // Any new activation after the load must get an order higher than everything restored.
    persistentOrderCounter = std::max(persistentOrderCounter, maxPersistentOrder);

    logger::info("Loaded {} cycles", count);
}

void CycleManager::RestoreEquipment() {
    std::lock_guard lock(cyclesMutex);

    for (auto& [name, cycle] : cycles) {
        if (!cycle.equipped) {
            continue;
        }

        if (cycle.behavior != CycleBehavior::Equip) {
            continue;
        }

        ApplyCycleEntry(cycle, false);

        logger::info("Restored cycle '{}'", name);
    }
}

void CycleManager::RestorePersistentUI() {
    std::lock_guard lock(cyclesMutex);

    std::vector<Cycle*> active;

    for (auto& [name, cycle] : cycles) {
        if (!cycle.persistent) {
            continue;
        }

        if (cycle.entries.empty()) {
            continue;
        }

        if (cycle.currentIndex < 0 || static_cast<std::size_t>(cycle.currentIndex) >= cycle.entries.size()) {
            continue;
        }

        // Equip/Select have an "off" state (equipped=false) that should keep the widget hidden. Consume has no
        // such concept: having a selected entry is enough to show the reminder.
        bool isActive = cycle.behavior == CycleBehavior::Consume || cycle.equipped;

        if (!isActive) {
            continue;
        }

        active.push_back(&cycle);
    }

    // Restore from oldest to newest: RestoreCycle stacks the same way as when the cycle really appeared, so
    // this reproduces the visual order from before the save.
    //
    std::sort(active.begin(), active.end(),
              [](const Cycle* a, const Cycle* b) { return a->persistentOrder < b->persistentOrder; });

    for (auto* cycle : active) {
        auto* ability = cycle->entries[cycle->currentIndex];

        const auto& resolved = AbilityManager::ResolveRank(*ability, cycle->requiresOwnership);

        AWACycleUI::Controller::GetSingleton()->RestoreCycle(*cycle, resolved);

        logger::info("Restored persistent UI for cycle '{}' -> '{}' (order={})", cycle->name, resolved.name,
                     cycle->persistentOrder);
    }
}

void CycleManager::ClearRuntimeState() {
    std::lock_guard lock(cyclesMutex);

    for (auto& [name, cycle] : cycles) {
        ResetCycle(cycle);
    }

    logger::info("Cycle runtime state cleared");
}
