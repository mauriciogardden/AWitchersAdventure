#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Dynamic monster spawning through "ecosystems" ([Ecosystem:Name] in the *_AWA.ini).
// Two uses over the same core:
//  - Ambient:  always-on periodic tick (toggle and limits in [EcosystemSettings]).
//  - OnDemand: a quest opens a request via Papyrus (RequestEcosystemSpawn); the plugin finds a
//              valid spot and answers with OnEcosystemSpawn / OnEcosystemRequestFailed on 'owner'.
namespace EcosystemManager {

    // Resolves Region/Keyword/Worldspace/Spawn of the ecosystems read by ConfigManager, plus the
    // [EcosystemSettings] NumericValues. Runs at kDataLoaded and in ReloadConfig(); safe to repeat.
    void ResolveConfig();

    // Registers the Scheduler task. Runs once (kDataLoaded); not part of ReloadConfig().
    void Install();

    // Opens an OnDemand request. Returns the request ID (> 0), or 0 on failure (null owner,
    // unknown ecosystem, or Mode=Ambient). A null spawnBase draws from the ecosystem's Spawn=.
    // timeoutGameHours <= 0 means no timeout.
    // count (1-20) only applies with spawnBase (a specific monster requested by the quest);
    // otherwise the group size comes from Spawn= and count is ignored (warning logged if > 1).
    std::int32_t Request(RE::TESForm* owner, const std::string& ecosystem, RE::TESForm* spawnBase,
                         float timeoutGameHours, int count = 1);

    void Cancel(std::int32_t requestID);

    // Clears non-config state (pending requests, tracked ambient actors, caches).
    // Call on serialization Load/Revert.
    void ClearRuntimeState();

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // Creates 'base' on the NAVMESH in a [minDist, maxDist] ring around 'origin' (any direction).
    // Tries up to 'attempts' random points and keeps the first that passes FindGroundPoint.
    // Returns the created ref, or nullptr if no valid point was found. Exterior only
    // (FindGroundPoint uses landscape height).
    RE::TESObjectREFR* PlaceAtNavmesh(RE::TESObjectREFR* origin, RE::TESBoundObject* base, float minDist, float maxDist,
                                      float maxHeightDiff = 300.0f, int attempts = 24);

    // True when 'ref' stands in an exterior cell that belongs to ANY of the [Hold:] sections named in 'holdNames'
    // (case-insensitive; same cell rules as an ecosystem's Hold=). Interiors belong to no hold. Thread safe, and it
    // never takes the ecosystems' own mutex (safe to call from a Load3D hook).
    bool IsInAnyHold(RE::TESObjectREFR* ref, const std::vector<std::string>& holdNames);

    // Finds a valid NAVMESH point BEHIND 'target' (opposite 'mover': the mover -> target line
    // continued past the target), 'distance' units away. If invalid, tries +-120 degrees around,
    // then a shorter distance. Moves nothing: returns the point as a world offset from the target
    // plus the yaw (radians) to face it; the actual move is done by Papyrus (MoveTo), which updates
    // the actor's physics controller.
    bool FindTeleportBehind(RE::TESObjectREFR* mover, RE::TESObjectREFR* target, float distance, float maxHeightDiff,
                            RE::NiPoint3& outOffset, float& outYaw);
}
