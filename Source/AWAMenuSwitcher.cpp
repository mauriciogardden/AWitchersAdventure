#include "AWAMenuSwitcher.h"

#include <vector>

#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    struct MenuEntry {
        std::string name;
        std::function<void()> toggle;
        std::function<bool()> isOpen;
    };

    // Filled by RegisterMenu() during startup (kDataLoaded) and read-only afterwards, so it needs no lock.
    std::vector<MenuEntry> g_menus;

    // Index of the currently open menu in g_menus, or -1 if no registered menu is open. Assumes at most one is open
    // at a time (true today: each Toggle() takes focus/pauses the game, which already prevents opening two).
    int CurrentOpenIndex() {
        for (std::size_t i = 0; i < g_menus.size(); i++) {
            if (g_menus[i].isOpen()) {
                return static_cast<int>(i);
            }
        }

        return -1;
    }

    void SwitchTo(int delta) {
        if (g_menus.empty()) {
            return;
        }

        int current = CurrentOpenIndex();

        logger::debug("MenuSwitcher::SwitchTo delta={}, {} menu(s) registered, open index={}", delta, g_menus.size(),
                      current);

        if (current < 0) {
            return;
        }

        int count = static_cast<int>(g_menus.size());
        int next = ((current + delta) % count + count) % count;

        g_menus[current].toggle();
        g_menus[next].toggle();

        logger::info("MenuSwitcher: '{}' -> '{}'", g_menus[current].name, g_menus[next].name);
    }
}

void MenuSwitcher::RegisterMenu(std::string name, std::function<void()> toggle, std::function<bool()> isOpen) {
    g_menus.push_back({std::move(name), std::move(toggle), std::move(isOpen)});
}

void MenuSwitcher::Next() { SwitchTo(1); }

void MenuSwitcher::Previous() { SwitchTo(-1); }
