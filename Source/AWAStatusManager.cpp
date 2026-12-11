#include "AWAStatusManager.h"

#include <chrono>
#include <mutex>
#include <unordered_map>

#include "AWACombatManager.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"

namespace logger = SKSE::log;

namespace {

    // Guards combatStats: the combat listener (event threads), the cleanup task and Serialization all touch it.
    std::mutex statsMutex;

    std::unordered_map<RE::FormID, StatusManager::CombatStats> combatStats;

    // How often the stale-entry cleanup task runs. Combat stats don't need to be pruned aggressively: this only
    // exists to stop combatStats from growing forever with FormIDs of actors that no longer exist (dead summons,
    // deleted temporary refs, etc).
    constexpr auto CLEANUP_INTERVAL = std::chrono::minutes(5);

    std::uint64_t NowSeconds() {
        auto now = std::chrono::system_clock::now();

        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
    }

    // Closes out an in-progress combat window (adds the elapsed time to totalCombatSeconds and clears
    // lastEnteredCombatTimestamp), shared between the normal ExitedCombat handler and the cleanup task (which needs
    // the same for actors that died mid-combat without ever firing an ExitedCombat transition).
    void FinalizeCombatWindow(StatusManager::CombatStats& stats, std::uint64_t now) {
        if (stats.lastEnteredCombatTimestamp != 0 && now > stats.lastEnteredCombatTimestamp) {
            stats.totalCombatSeconds += (now - stats.lastEnteredCombatTimestamp);
        }

        stats.lastEnteredCombatTimestamp = 0;

        stats.lastExitedCombatTimestamp = now;
    }

    void HandleCombatStateEvent(const CombatManager::CombatStateEvent& event) {
        if (!event.actor) {
            return;
        }

        // Only real transitions matter: Unchanged also covers "first event ever seen for this actor"
        // (hadPreviousState == false), which shouldn't count as an actual combat entry.
        if (!event.enteredCombat && !event.exitedCombat) {
            return;
        }

        std::lock_guard lock(statsMutex);

        auto& stats = combatStats[event.actor->GetFormID()];

        if (event.enteredCombat) {
            stats.timesEnteredCombat++;

            stats.lastEnteredCombatTimestamp = NowSeconds();

            return;
        }

        // event.exitedCombat
        FinalizeCombatWindow(stats, NowSeconds());
    }

    // Periodic cleanup (same pattern CombatManager uses for its hit/concentration caches), registered via
    // SchedulerManager so combatStats doesn't grow unbounded over a long session. Two things happen here:
    //   1. Entries whose FormID no longer resolves to an Actor (deleted, ex: a temporary/summoned reference) are
    //      dropped.
    //   2. Entries still "in combat" (lastEnteredCombatTimestamp != 0) whose actor is dead are finalized: if an
    //      actor dies mid-fight, TESCombatEvent may never send a transition away from kCombat, so without this the
    //      entry would stay "in combat" forever and its last combat window would never reach totalCombatSeconds.
    void CleanupStaleEntries() {
        auto now = NowSeconds();

        std::size_t removed = 0;
        std::size_t finalized = 0;

        {
            std::lock_guard lock(statsMutex);

            for (auto it = combatStats.begin(); it != combatStats.end();) {
                auto* form = RE::TESForm::LookupByID(it->first);
                auto* actor = form ? form->As<RE::Actor>() : nullptr;

                if (!actor) {
                    it = combatStats.erase(it);
                    removed++;
                    continue;
                }

                if (actor->IsDead() && it->second.lastEnteredCombatTimestamp != 0) {
                    FinalizeCombatWindow(it->second, now);
                    finalized++;
                }

                ++it;
            }
        }

        if (removed > 0 || finalized > 0) {
            logger::info("StatusManager cleanup: removed {} stale entr{}, finalized {} dead-in-combat entr{}", removed,
                         removed == 1 ? "y" : "ies", finalized, finalized == 1 ? "y" : "ies");
        }
    }

}  // namespace

void StatusManager::Install() {
    CombatManager::RegisterCombatStateListener(HandleCombatStateEvent);

    SchedulerManager::RegisterTask("StatusManagerCleanup", CleanupStaleEntries, CLEANUP_INTERVAL, false);

    logger::info("Status Manager installed");
}

// The returned pointer is only valid until the next combat event or cleanup pass: read it right away, on the main
// thread, and don't keep it.
const StatusManager::CombatStats* StatusManager::GetCombatStats(RE::FormID formID) {
    std::lock_guard lock(statsMutex);

    auto it = combatStats.find(formID);

    if (it == combatStats.end()) {
        return nullptr;
    }

    return &it->second;
}

void StatusManager::ClearRuntimeState() {
    {
        std::lock_guard lock(statsMutex);

        combatStats.clear();
    }

    logger::info("StatusManager runtime state cleared");
}

void StatusManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("StatusManager: failed to open record for save");
        return;
    }

    std::lock_guard lock(statsMutex);

    auto count = static_cast<std::uint32_t>(combatStats.size());

    if (!SerializationUtils::Write(serialization, count)) {
        logger::error("StatusManager: failed to write record count");
        return;
    }

    for (auto& [formID, stats] : combatStats) {
        SerializationUtils::Write(serialization, formID);

        SerializationUtils::Write(serialization, stats);
    }
}

void StatusManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::lock_guard lock(statsMutex);

    std::uint32_t count = 0;

    if (!SerializationUtils::Read(serialization, count)) {
        logger::error("StatusManager: failed to read record count");
        return;
    }

    for (std::uint32_t i = 0; i < count; i++) {
        RE::FormID savedFormID = 0;
        CombatStats stats{};

        if (!SerializationUtils::Read(serialization, savedFormID) || !SerializationUtils::Read(serialization, stats)) {
            logger::error("StatusManager: failed to read entry {} of {}, aborting load", i, count);
            return;
        }

        RE::FormID resolvedFormID = 0;

        // FormIDs can change between saves if the plugin load order changes (mainly dynamic refs). ResolveFormID
        // translates the saved FormID to the current session's; if it can't be resolved (ex: the mod that created
        // the actor was removed), the entry is discarded instead of keeping an invalid FormID.
        if (!serialization->ResolveFormID(savedFormID, resolvedFormID)) {
            logger::warn("StatusManager: could not resolve FormID {:08X}, discarding entry", savedFormID);
            continue;
        }

        combatStats[resolvedFormID] = stats;
    }
}
