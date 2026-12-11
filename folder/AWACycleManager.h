#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "AWAConfigManager.h"
#include "SKSE/SKSE.h"

namespace CycleManager {

    struct Cycle {
        std::string name;

        CycleBehavior behavior = CycleBehavior::Equip;

        std::vector<const AbilityInputConfig*> entries;

        int currentIndex = 0;

        bool equipped = false;

        bool requiresOwnership = true;

        EquipSlot slot = EquipSlot::LeftHand;

        bool persistent = false;

        PersistentDirection persistentDirection = PersistentDirection::Up;

        // Relative order in which this cycle was last shown (restores the persistent stack in order).
        std::uint64_t persistentOrder = 0;

        // Copied from CycleConfig at RegisterCycle() time (see CycleConfig for what each does).
        std::string hudBackgroundColor;
        std::string hudIconColor;
        std::string hudHeaderColor;
        std::string hudTextColor;
    };

    void RegisterCycle(const CycleConfig& config);

    const Cycle* GetCycle(const std::string& name);

    const AbilityInputConfig* GetCurrentAbility(const std::string& cycleName);

    void Toggle(const std::string& cycleName);

    void Next(const std::string& cycleName);

    void Consume(const std::string& cycleName);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void RestoreEquipment();

    // Call after Load: tells the UI about each active persistent cycle so it can build the squares without animation.
    void RestorePersistentUI();

    void ClearRuntimeState();

}
