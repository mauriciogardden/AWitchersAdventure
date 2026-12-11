#include "AWAActorManager.h"

#include <limits>
#include <random>

#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    // The actor's own base or its race has the keyword (what Papyrus' Actor.HasKeyword() reports).
    bool ActorHasKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (auto* base = actor->GetActorBase()) {
            auto* baseKeywordForm = base->As<RE::BGSKeywordForm>();

            if (baseKeywordForm && baseKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        if (auto* race = actor->GetRace()) {
            auto* raceKeywordForm = race->As<RE::BGSKeywordForm>();

            if (raceKeywordForm && raceKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        return false;
    }

    bool ActorHasMagicEffect(RE::Actor* actor, RE::EffectSetting* effect) {
        auto* magicTarget = actor->AsMagicTarget();

        return magicTarget && magicTarget->HasMagicEffect(effect);
    }

    std::mt19937& Rng() {
        static thread_local std::mt19937 rng{std::random_device{}()};

        return rng;
    }

    bool HasLineOfSight(RE::Actor* actor, RE::TESObjectREFR* center) {
        bool out = false;
        const bool ret = actor->HasLineOfSight(center, out);

        logger::debug("LOS actor {:08X} -> center {:08X}: return={} out={}", actor->GetFormID(), center->GetFormID(),
                      ret, out);

        return out;
    }

}

RE::Actor* ActorFinder::FindActor(const Filter& filter) {
    if (!filter.center || filter.radius <= 0.0f) {
        return nullptr;
    }

    auto* processLists = RE::ProcessLists::GetSingleton();

    if (!processLists) {
        return nullptr;
    }

    const RE::NiPoint3 origin = filter.center->GetPosition();
    const float radiusSq = filter.radius * filter.radius;

    RE::Actor* chosen = nullptr;
    float chosenDistSq = (std::numeric_limits<float>::max)();
    std::uint32_t matches = 0;

    auto consider = [&](RE::Actor* actor) {
        if (!actor || actor == filter.center) {
            return;
        }

        if (actor->IsPlayerRef() && !filter.includePlayer) {
            return;
        }

        if (actor->IsDeleted() || actor->IsDisabled() || !actor->Is3DLoaded()) {
            return;
        }

        const bool dead = actor->IsDead();

        if ((filter.aliveMode == ActorFinder::AliveMode::Alive && dead) ||
            (filter.aliveMode == ActorFinder::AliveMode::Dead && !dead)) {
            return;
        }

        const RE::NiPoint3 pos = actor->GetPosition();
        const float dx = pos.x - origin.x;
        const float dy = pos.y - origin.y;
        const float dz = pos.z - origin.z;
        const float distSq = dx * dx + dy * dy + dz * dz;

        if (distSq > radiusSq) {
            return;
        }

        if (filter.selectMode == ActorFinder::SelectMode::Nearest && distSq >= chosenDistSq) {
            return;
        }


        if (filter.hostileTo && (actor == filter.hostileTo || !actor->IsHostileToActor(filter.hostileTo))) {
            return;
        }

        if (filter.race && actor->GetRace() != filter.race) {
            return;
        }

        if (filter.minLevel > 0 || filter.maxLevel > 0) {
            const std::int32_t level = static_cast<std::int32_t>(actor->GetLevel());

            if ((filter.minLevel > 0 && level < filter.minLevel) || (filter.maxLevel > 0 && level > filter.maxLevel)) {
                return;
            }
        }

        if (filter.keyword && !ActorHasKeyword(actor, filter.keyword)) {
            return;
        }

        if (filter.magicEffect && !ActorHasMagicEffect(actor, filter.magicEffect)) {
            return;
        }

        if (filter.requireLineOfSight && !HasLineOfSight(actor, filter.center)) {
            return;
        }

        if (filter.selectMode == ActorFinder::SelectMode::Nearest) {
            if (distSq < chosenDistSq) {
                chosen = actor;
                chosenDistSq = distSq;
            }
        } else {
            // Reservoir sampling: every match ends up with the same chance, with no list kept.
            ++matches;

            std::uniform_int_distribution<std::uint32_t> pick(1, matches);

            if (pick(Rng()) == 1) {
                chosen = actor;
            }
        }
    };

    auto scan = [&](auto& handles) {
        for (auto& handle : handles) {
            if (auto actorPtr = handle.get()) {
                consider(actorPtr.get());
            }
        }
    };

    scan(processLists->highActorHandles);
    scan(processLists->middleHighActorHandles);
    scan(processLists->middleLowActorHandles);
    scan(processLists->lowActorHandles);

    // The player is not in those lists.
    if (filter.includePlayer) {
        consider(RE::PlayerCharacter::GetSingleton());
    }

    return chosen;
}
