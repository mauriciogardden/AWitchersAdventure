#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

class SchedulerManager {
public:
    using TaskID = std::uint64_t;

    // Initializes the Scheduler thread. Call once (DataLoaded).
    static void Initialize();

    // Fully shuts down the Scheduler. Normally only when the Skyrim process terminates.
    static void Shutdown();

    // Removes all registered tasks, keeping the thread alive.
    static void ClearTasks();

    // Registers a periodic task.
    //  name:           used only for logs/debug.
    //  callback:       executed on the game's logic thread (queued with SKSE's task interface). In this runtime
    //                  the OS thread id of the game logic changes from run to run (events and tasks share the
    //                  same small group of threads), so never compare thread ids.
    //  interval:       time between executions.
    //  runImmediately: true runs on the next iteration; false waits for the first interval.
    static TaskID RegisterTask(std::string_view name, std::function<void()> callback,
                               std::chrono::milliseconds interval, bool runImmediately = false);

    // Removes a registered task.
    static void UnregisterTask(TaskID id);
};
