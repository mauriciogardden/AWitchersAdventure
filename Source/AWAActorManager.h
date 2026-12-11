#pragma once

#include <cstdint>

#include "RE/Skyrim.h"

// Finds an actor around a reference by filters (race, keyword, magic effect, level, alive/dead, hostility), exposed
// to Papyrus as AWitchersAdventure.FindRandomActorReference. It walks the game's process lists (actors only, no
// cell scan), so it is cheap enough to call every second.
namespace ActorFinder {

    enum class AliveMode : std::int32_t { Alive = 0, Dead = 1, Any = 2 };

    enum class SelectMode : std::int32_t { Random = 0, Nearest = 1 };

    struct Filter {
        // Center of the search; an actor that IS the center is never returned.
        RE::TESObjectREFR* center = nullptr;

        // 3D distance from the center, in game units. <= 0 finds nothing.
        float radius = 0.0f;

        // Only actors hostile to this actor (the actor itself is skipped). None = no hostility filter.
        RE::Actor* hostileTo = nullptr;

        // Each filter below is skipped when null / 0.
        RE::TESRace* race = nullptr;
        RE::BGSKeyword* keyword = nullptr;      // the actor's base or race has it (same as Papyrus' HasKeyword)
        RE::EffectSetting* magicEffect = nullptr;  // the actor currently has this magic effect active

        std::int32_t minLevel = 0;  // 0 = no minimum
        std::int32_t maxLevel = 0;  // 0 = no maximum

        AliveMode aliveMode = AliveMode::Alive;
        SelectMode selectMode = SelectMode::Random;

        bool includePlayer = false;

        // The actor must be able to see the center: a wall in between rejects it.
        bool requireLineOfSight = false;
    };

    // Returns the chosen actor, or null if none matches. Actors that are disabled, deleted or have no loaded 3D are
    // never returned. Game thread.
    RE::Actor* FindActor(const Filter& filter);

}
