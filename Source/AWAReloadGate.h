#pragma once

#include <atomic>
#include <chrono>
#include <thread>

// Keeps event listeners from running against half-rebuilt config while ReloadConfig() (plugin.cpp) is in progress.
//
// ConfigManager::Load() rebuilds its containers in place, and several managers keep pointers into them until their
// own re-resolve step runs. Skyrim's event sinks can fire on threads other than the one running the reload, so every
// place that fans an event out to the listeners wraps that fan-out in a ReloadGate::Dispatch: while a reload is in
// progress the dispatch is simply skipped (the event is dropped; a reload lasts a few milliseconds), and ReloadConfig()
// itself starts with a ReloadGate::Scope, which raises the flag and then waits for any dispatch already running to
// finish before it touches anything.
namespace ReloadGate {

    namespace detail {
        inline std::atomic<bool> reloading{false};
        inline std::atomic<int> inFlight{0};
    }  // namespace detail

    inline bool IsReloading() { return detail::reloading.load(); }

    // Wraps one fan-out of an event to the listeners. Use as:
    //     ReloadGate::Dispatch gate;
    //     if (!gate) return;
    // The dispatch counts as "in flight" for as long as the object lives. Nested dispatches on the same thread (a
    // listener that triggers another event) are fine: a reload can't start in the middle of them, since it only runs
    // as a main-thread task.
    class Dispatch {
    public:
        Dispatch() {
            if (detail::reloading.load()) {
                return;
            }

            detail::inFlight.fetch_add(1);

            // The reload may have started between the check above and the increment: back out if so.
            if (detail::reloading.load()) {
                detail::inFlight.fetch_sub(1);
                return;
            }

            entered_ = true;
        }

        ~Dispatch() {
            if (entered_) {
                detail::inFlight.fetch_sub(1);
            }
        }

        Dispatch(const Dispatch&) = delete;
        Dispatch& operator=(const Dispatch&) = delete;

        // True if the dispatch may proceed (no reload in progress).
        explicit operator bool() const { return entered_; }

    private:
        bool entered_ = false;
    };

    // Held by ReloadConfig() for its whole duration. Raises the flag, then waits (bounded) for dispatches that were
    // already running to finish. If one is still running after the timeout the reload goes ahead anyway (a stuck
    // listener must not freeze the game) and the caller can check TimedOut().
    class Scope {
    public:
        Scope() {
            detail::reloading.store(true);

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);

            while (detail::inFlight.load() > 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    timedOut_ = true;
                    break;
                }

                std::this_thread::yield();
            }
        }

        ~Scope() { detail::reloading.store(false); }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

        bool TimedOut() const { return timedOut_; }

    private:
        bool timedOut_ = false;
    };

}  // namespace ReloadGate
