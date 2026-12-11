#include "AWAEquipmentStateManager.h"
#include "AWAEquipUtils.h"
#include "AWASerializationUtils.h"

#include <mutex>
#include <vector>

#include "RE/T/TESDataHandler.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Guards both stacks: input callbacks (Cycle toggles), Serialization and ReloadConfig() can run on different
    // threads. Never held while calling into the engine.
    std::mutex stackMutex;

    std::vector<EquipmentStateManager::EquipmentState> leftStack;
    std::vector<EquipmentStateManager::EquipmentState> rightStack;
}

void EquipmentStateManager::BeginOverride(EquipSlot hand) {
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return;
    }

    EquipmentState state;

    auto* form = player->GetEquippedObject(hand == EquipSlot::LeftHand);

    if (form) {
        state.formID = form->GetFormID();

        if (auto* file = form->GetFile(0)) {
            state.pluginName = file->GetFilename();
        }
    }

    logger::info("Saved form {:08X} ({})", state.formID, state.pluginName);

    std::size_t depth = 0;

    {
        std::lock_guard lock(stackMutex);

        auto& stack = (hand == EquipSlot::LeftHand) ? leftStack : rightStack;

        stack.push_back(state);
        depth = stack.size();
    }

    logger::info("Equipment state pushed ({}, depth={})", hand == EquipSlot::LeftHand ? "Left" : "Right", depth);
}

void EquipmentStateManager::EndOverride(EquipSlot hand) {
    EquipmentState state;
    std::size_t depth = 0;

    {
        std::lock_guard lock(stackMutex);

        auto& stack = (hand == EquipSlot::LeftHand) ? leftStack : rightStack;

        if (stack.empty()) {
            return;
        }

        state = stack.back();
        stack.pop_back();
        depth = stack.size();
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* equipManager = RE::ActorEquipManager::GetSingleton();
    auto* dataHandler = RE::TESDataHandler::GetSingleton();

    if (!player || !equipManager || !dataHandler) {
        return;
    }

    RE::TESForm* form = nullptr;

    if (state.formID != 0) {
        form = dataHandler->LookupForm(state.formID, state.pluginName);
    }

    logger::info("Restoring {:08X} ({})", state.formID, form ? form->GetName() : state.pluginName);

    auto* slot = EquipUtils::GetEquipSlot(hand);

    if (!slot) {
        logger::error("Failed to obtain equip slot.");
        return;
    }

    if (auto* spell = form ? form->As<RE::SpellItem>() : nullptr) {
        equipManager->EquipSpell(player, spell, slot);

    } else if (auto* object = form ? form->As<RE::TESBoundObject>() : nullptr) {
        equipManager->EquipObject(player, object,
                                  nullptr,  // ExtraData
                                  1,        // Count
                                  slot      // EquipSlot
        );

    } else if (state.formID != 0) {
        logger::warn("Could not restore form {:08X} from '{}'", state.formID, state.pluginName);
    }

    logger::info("Equipment restored ({}, depth={})", hand == EquipSlot::LeftHand ? "Left" : "Right", depth);
}

void EquipmentStateManager::Clear() {
    std::lock_guard lock(stackMutex);

    leftStack.clear();
    rightStack.clear();
}

bool EquipmentStateManager::HasState(EquipSlot hand) {
    std::lock_guard lock(stackMutex);

    return hand == EquipSlot::LeftHand ? !leftStack.empty() : !rightStack.empty();
}

void EquipmentStateManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                                 std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        return;
    }

    std::lock_guard lock(stackMutex);

    auto WriteStack = [&](const std::vector<EquipmentState>& stack) {
        std::uint32_t count = static_cast<std::uint32_t>(stack.size());

        SerializationUtils::Write(serialization, count);

        for (const auto& state : stack) {
            SerializationUtils::Write(serialization, state.formID);
            SerializationUtils::WriteString(serialization, state.pluginName);
        }
    };

    WriteStack(leftStack);
    WriteStack(rightStack);

    logger::info("Saved equipment state");
}

void EquipmentStateManager::Load(SKSE::SerializationInterface* serialization) {
    std::lock_guard lock(stackMutex);

    leftStack.clear();
    rightStack.clear();

    // Returns false if the record ends unexpectedly (a truncated/corrupt save must not allocate garbage sizes).
    auto ReadStack = [&](std::vector<EquipmentState>& stack) {
        std::uint32_t count = 0;

        if (!SerializationUtils::Read(serialization, count)) {
            return false;
        }

        for (std::uint32_t i = 0; i < count; i++) {
            EquipmentState state;

            if (!SerializationUtils::Read(serialization, state.formID) ||
                !SerializationUtils::ReadString(serialization, state.pluginName)) {
                return false;
            }

            stack.push_back(std::move(state));
        }

        return true;
    };

    if (!ReadStack(leftStack) || !ReadStack(rightStack)) {
        logger::error("Equipment state record ended unexpectedly");
        return;
    }

    logger::info("Loaded equipment state");
}

void EquipmentStateManager::ClearRuntimeState() {
    std::lock_guard lock(stackMutex);

    leftStack.clear();
    rightStack.clear();
}
