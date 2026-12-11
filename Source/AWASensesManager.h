#pragma once

#include <cstdint>
#include <string>

#include "SKSE/SKSE.h"

namespace RE {
    class Actor;
}

// [Senses:Name] (AWitchersAdventure_Senses_AWA.ini): highlights the references around an actor that match its
// Filter= lines, with the optional intro/main/outro ImageSpaceModifiers and sounds. Started/stopped by
// Function:StartSenses / StopSenses / ToggleSenses (TriggerManager). Replaces AWAWitcherSensesManager/Utils and the
// Papyrus StartWitcherSenses/StopWitcherSenses.
//
// Threading: every state change runs on the game's main thread (Start/Stop/Toggle queue themselves there), so the
// state needs no mutex.
namespace SensesManager {

    // True if a valid [Senses:Name] exists in the config.
    bool Exists(const std::string& name);

    // (Re)builds the resolved definitions (names -> forms). Call at kDataLoaded and in ReloadConfig(), after
    // ConfigManager::Load(). Senses already running keep running with the new definition (or stop if removed).
    void Resolve();

    // 'center' = the actor the scan is centred on (null = the player). The ImageSpaceModifiers/sounds only play
    // when the center is the player.
    void Start(RE::Actor* center, const std::string& name);
    // Stops it only if 'actor' is the actor it is centered on (null = stops it regardless).
    void Stop(RE::Actor* actor, const std::string& name);
    void Toggle(RE::Actor* center, const std::string& name);

    // Forgets every running Senses and stops the tick task. Call on serialization Revert/Load.
    void ClearRuntimeState();

    // Persists which Senses were on, so they come back after a load.
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // Call at kPostLoadGame: restarts the saved Senses straight in the "on" state (no intro).
    void RestoreAfterLoad();
}