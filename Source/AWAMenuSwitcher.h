#pragma once

#include <functional>
#include <string>

// Central registry of the mod's own menus (today Settings and Skills; a new one only needs another
// RegisterMenu()). Exists to resolve Next/Previous (SettingsManager::MenuAction::Next/Previous,
// [MenuSwitchKeys]): given which menu is open (each exposes its own IsOpen()), closes it and opens
// the next/previous in registration order, wrapping at the ends. If NO mod menu is open, Next()/
// Previous() do nothing: the key cycles between open windows, it doesn't blindly open the first
// (that's each [XMenuKeys] Open=).
namespace MenuSwitcher {

    // Appends 'name' to the cycling order. 'toggle' must open when closed and close when open (same
    // signature as UserSettingsUI::Toggle/SkillMenuUI::Toggle); 'isOpen' reports the current state.
    // Call once per menu at kDataLoaded: the call order IS the cycling order.
    void RegisterMenu(std::string name, std::function<void()> toggle, std::function<bool()> isOpen);

    // Closes the open menu (if any) and opens the next one, wrapping to the first after the last.
    // No-op if no registered menu is open.
    void Next();

    // Same, in the opposite direction (wraps to the last before the first).
    void Previous();

}
