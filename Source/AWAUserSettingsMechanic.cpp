#include "AWAUserSettingsMechanic.h"

#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "AWASerializationUtils.h"

namespace logger = SKSE::log;

namespace {
    // Registrations come from the Papyrus VM thread; Dispatch() runs from the settings menu. Every access goes through
    // listenersMutex, which is never held while calling Papyrus.
    std::mutex listenersMutex;

    std::unordered_map<std::string, std::unordered_set<RE::FormID>> g_listeners;
}

bool CallFunctionManager::Register(RE::TESForm* self, const std::string& functionName) {
    if (!self || functionName.empty()) return false;

    std::lock_guard lock(listenersMutex);

    g_listeners[functionName].insert(self->GetFormID());

    return true;
}

bool CallFunctionManager::Unregister(RE::TESForm* self, const std::string& functionName) {
    if (!self) return false;

    std::lock_guard lock(listenersMutex);

    auto it = g_listeners.find(functionName);
    if (it == g_listeners.end()) return false;

    bool removed = it->second.erase(self->GetFormID()) > 0;

    if (it->second.empty()) g_listeners.erase(it);

    return removed;
}

void CallFunctionManager::Dispatch(const std::string& functionName, float value) {
    // Snapshot of the recipients taken under the lock; Papyrus is only called after releasing it.
    std::unordered_set<RE::FormID> targets;

    {
        std::lock_guard lock(listenersMutex);

        auto it = g_listeners.find(functionName);

        if (it == g_listeners.end() || it->second.empty()) {
            logger::warn("CallFunction: no listener registered for '{}'", functionName);
            return;
        }

        targets = it->second;
    }

    auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vm) return;

    auto policy = vm->GetObjectHandlePolicy();
    if (!policy) return;

    static const RE::BSFixedString kCallFunctionEvent("OnCallFunction");

    for (auto formID : targets) {
        auto* form = RE::TESForm::LookupByID(formID);
        if (!form) continue;

        auto handle = policy->GetHandleForObject(form->GetFormType(), form);
        if (!handle) continue;

        auto args = RE::MakeFunctionArguments(RE::BSFixedString(functionName.c_str()), static_cast<float>(value));

        vm->SendEvent(handle, kCallFunctionEvent, args);
    }
}

// =========================================================
// SERIALIZATION
// =========================================================

void CallFunctionManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                               std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("Failed to open CallFunction listeners record");
        return;
    }

    std::lock_guard lock(listenersMutex);

    std::uint32_t nameCount = static_cast<std::uint32_t>(g_listeners.size());
    SerializationUtils::Write(serialization, nameCount);

    for (const auto& [name, selfIDs] : g_listeners) {
        SerializationUtils::WriteString(serialization, name);

        std::uint32_t selfCount = static_cast<std::uint32_t>(selfIDs.size());
        SerializationUtils::Write(serialization, selfCount);

        for (auto formID : selfIDs) {
            SerializationUtils::Write(serialization, formID);
        }
    }
}

void CallFunctionManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::lock_guard lock(listenersMutex);

    // Stops at the first failed read: a truncated/corrupt record must not keep looping over garbage counts.
    std::uint32_t nameCount = 0;

    if (!SerializationUtils::Read(serialization, nameCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < nameCount; i++) {
        std::string name;
        std::uint32_t selfCount = 0;

        if (!SerializationUtils::ReadString(serialization, name) || !SerializationUtils::Read(serialization, selfCount)) {
            logger::error("CallFunction listeners record ended unexpectedly");
            return;
        }

        for (std::uint32_t j = 0; j < selfCount; j++) {
            RE::FormID oldID = 0;

            if (!SerializationUtils::Read(serialization, oldID)) {
                logger::error("CallFunction listeners record ended unexpectedly");
                return;
            }

            RE::FormID newID = 0;
            if (serialization->ResolveFormID(oldID, newID)) {
                g_listeners[name].insert(newID);
            }
        }
    }
}

void CallFunctionManager::ClearRuntimeState() {
    std::lock_guard lock(listenersMutex);

    g_listeners.clear();
}
