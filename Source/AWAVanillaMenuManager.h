#pragma once

#include <functional>
#include <string>

#include "RE/Skyrim.h"

namespace VanillaMenuManager {
    // Fired on every native menu open/close (RE::MenuOpenCloseEvent), forwarded 1:1. menuName is
    // the native menu name (ex: "Magic Menu", "Inventory Menu", see RE::*Menu::MENU_NAME) and
    // 'opening' is true when opening, false when closing. Filtering by menuName/opening is each
    // listener's job, as CombatManager/MagicManager leave filtering to whoever registers.
    struct MenuOpenCloseEvent {
        std::string menuName;
        bool opening = false;
    };

    using MenuOpenCloseListener = std::function<void(const MenuOpenCloseEvent&)>;

    // Registers a listener notified on EVERY native menu opening or closing, unfiltered.
    // This file is the ONLY place in the plugin that talks directly to RE::UI/
    // RE::MenuOpenCloseEvent; everything else only knows this namespace, so no system needs its own
    // BSTEventSink on RE::UI. Safe to call any time after Install().
    void RegisterListener(MenuOpenCloseListener listener);

    // Registers the BSTEventSink on RE::UI and forwards every native RE::MenuOpenCloseEvent to the
    // registered listeners. Call once at kDataLoaded, BEFORE any manager that depends on
    // RegisterListener here (ex: SkillManager::Install()), the same ordering MagicManager::Install()
    // already requires.
    void Install();
}
