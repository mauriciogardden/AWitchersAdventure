#pragma once

#include <cstdint>
#include <string>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Papyrus-facing replacement for the old named C++ registry (MechanicFunctions): CallFunction(Name)
// in a [MenuOption:] no longer calls hardcoded C++; it sends an OnCallFunction event to any Papyrus
// object (Quest, Alias, etc.) registered under that name via RegisterForCallFunction (see
// AWAPapyrus.cpp). Mirrors AWADialogueManager's Register*/Dispatch pattern: only the FormID is
// stored, and the handle is recomputed on every dispatch since RE::VMHandle isn't stable across saves.
namespace CallFunctionManager {

    // Registers 'self' to receive OnCallFunction("name", value) every time Mechanic=
    // CallFunction(name) runs from the settings menu. One 'self' can register under several names
    // (call once per name, like DialogueManager::RegisterGeneral); registering the same self+name
    // twice is a harmless no-op (backed by unordered_set).
    bool Register(RE::TESForm* self, const std::string& functionName);

    bool Unregister(RE::TESForm* self, const std::string& functionName);

    // Sends OnCallFunction(functionName, value) to every 'self' registered under functionName.
    // Called by MenuOptionManager::ApplyMechanics when a CallFunction Mechanic fires. Logs a
    // warning (not fatal: just an .ini pointing at a name with no listener) if nobody is registered.
    void Dispatch(const std::string& functionName, float value);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
    void ClearRuntimeState();

}
