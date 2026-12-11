#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <unordered_map>

namespace AWA::CombatUtils {
    // Per-key rate limiter: ShouldDispatch() returns false if the key fired less than 'interval' ago.
    template <class TKey, class THash = std::hash<TKey>>
    class EventThrottle {
    public:
        using Clock = std::chrono::steady_clock;

        explicit EventThrottle(std::chrono::milliseconds interval) : _interval(interval) {}

        bool ShouldDispatch(const TKey& key) {
            auto now = Clock::now();

            auto it = _cache.find(key);

            if (it != _cache.end()) {
                if ((now - it->second) < _interval) {
                    return false;
                }

                it->second = now;
            } else {
                _cache.emplace(key, now);
            }

            return true;
        }

        // Removes entries older than maxAge; returns how many were removed.
        [[nodiscard]]
        std::size_t Cleanup(std::chrono::milliseconds maxAge) {
            auto now = Clock::now();

            std::size_t removed = 0;

            for (auto it = _cache.begin(); it != _cache.end();) {
                if ((now - it->second) > maxAge) {
                    it = _cache.erase(it);
                    ++removed;
                } else {
                    ++it;
                }
            }

            return removed;
        }

        void Clear() { _cache.clear(); }

        [[nodiscard]]
        std::size_t Size() const {
            return _cache.size();
        }

        [[nodiscard]]
        std::chrono::milliseconds GetInterval() const {
            return _interval;
        }

        void SetInterval(std::chrono::milliseconds interval) { _interval = interval; }

    private:
        std::unordered_map<TKey, Clock::time_point, THash> _cache;

        std::chrono::milliseconds _interval;
    };
}
