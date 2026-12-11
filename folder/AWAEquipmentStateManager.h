#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "AWAConfigManager.h"

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace EquipmentStateManager {

    struct EquipmentState {
        RE::FormID formID = 0;
        std::string pluginName;
    };

    void BeginOverride(EquipSlot hand);

    void EndOverride(EquipSlot hand);

    void Clear();

    bool HasState(EquipSlot hand);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization);

    void ClearRuntimeState();
}
