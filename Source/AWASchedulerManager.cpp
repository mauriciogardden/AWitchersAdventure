#include "AWASchedulerManager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    struct Task {
        SchedulerManager::TaskID id;

        std::string name;

        std::function<void()> callback;

        std::chrono::milliseconds interval;

        std::chrono::steady_clock::time_point nextRun;

        // True while a run of this task is queued on the game thread and hasn't finished. While it is, the Scheduler
        // doesn't queue another one: if the main thread stalls (ex: a loading screen), runs don't pile up and then all
        // fire in a burst when it resumes. Shared with the queued lambda, so it outlives the Task if it's unregistered.
        std::shared_ptr<std::atomic_bool> pending = std::make_shared<std::atomic_bool>(false);
    };

    std::vector<Task> tasks;

    std::mutex taskMutex;

    std::atomic_uint64_t nextID = 1;

    std::atomic_bool running = false;

    std::jthread schedulerThread;
}

static void SchedulerLoop() {
    logger::info("Scheduler thread started");

    while (running) {
        auto now = std::chrono::steady_clock::now();

        // Copies only the tasks that are ready. The mutex is held for the shortest possible time.
        struct PendingTask {
            std::string name;

            std::function<void()> callback;

            std::shared_ptr<std::atomic_bool> pending;
        };

        std::vector<PendingTask> ready;

        {
            std::scoped_lock lock(taskMutex);

            for (auto& task : tasks) {
                if (now >= task.nextRun) {
                    task.nextRun = now + task.interval;

                    // Still queued/running from the previous interval: skip this one.
                    if (task.pending->exchange(true)) {
                        continue;
                    }

                    ready.push_back({task.name, task.callback, task.pending});
                }
            }
        }

        // Queues the callbacks on the game's main thread, outside the mutex. A callback already queued still runs
        // once even if its task is unregistered in the meantime.
        for (auto& task : ready) {
            SKSE::GetTaskInterface()->AddTask(
                [name = task.name, callback = task.callback, pending = task.pending]() {
                    try {
                        callback();
                    } catch (const std::exception& e) {
                        logger::error("Scheduler task '{}' exception: {}", name, e.what());
                    } catch (...) {
                        logger::error("Scheduler task '{}' threw an unknown exception", name);
                    }

                    pending->store(false);
                });
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    logger::info("Scheduler thread stopped");
}

void SchedulerManager::Initialize() {
    if (running) {
        return;
    }

    logger::info("Initializing Scheduler");

    {
        std::scoped_lock lock(taskMutex);

        tasks.clear();

        tasks.reserve(32);
    }

    running = true;

    schedulerThread = std::jthread(SchedulerLoop);
}

void SchedulerManager::Shutdown() {
    if (!running) {
        return;
    }

    logger::info("Shutting down Scheduler");

    running = false;

    if (schedulerThread.joinable()) {
        schedulerThread.join();
    }

    std::scoped_lock lock(taskMutex);

    tasks.clear();
}

void SchedulerManager::ClearTasks() {
    std::scoped_lock lock(taskMutex);

    tasks.clear();

    logger::info("Scheduler tasks cleared");
}

SchedulerManager::TaskID SchedulerManager::RegisterTask(std::string_view name, std::function<void()> callback,
                                                        std::chrono::milliseconds interval, bool runImmediately) {
    std::scoped_lock lock(taskMutex);

    Task task;

    task.id = nextID++;

    task.name = std::string(name);

    task.callback = std::move(callback);

    task.interval = interval;

    task.nextRun = runImmediately ? std::chrono::steady_clock::now() : std::chrono::steady_clock::now() + interval;

    tasks.push_back(std::move(task));

    logger::info("Registered Scheduler Task {} ({})", tasks.back().id, tasks.back().name);

    return tasks.back().id;
}

void SchedulerManager::UnregisterTask(TaskID id) {
    std::scoped_lock lock(taskMutex);

    auto it = std::find_if(tasks.begin(), tasks.end(), [&](const Task& task) { return task.id == id; });

    if (it != tasks.end()) {
        logger::info("Unregistered Scheduler Task {} ({})", it->id, it->name);

        tasks.erase(it);
    }
}
