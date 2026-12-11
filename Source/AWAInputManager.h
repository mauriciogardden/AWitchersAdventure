#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace InputManager {

    void Register();

    bool IsKeyDown(std::uint32_t key);

    bool IsComboPressed(const std::vector<std::uint32_t>& keys);

    void RegisterAction(const std::string& name, const std::vector<std::uint32_t>& keys, bool doubleTapLastKey,
                        bool allowInMenus, std::function<void()> callback);

    // Removes every registered action. For a .ini hot-reload: call before rerunning the
    // RegisterAction() loops in plugin.cpp, so an Ability/Cycle removed or renamed in the new
    // config doesn't leave its old key binding and callback behind (RegisterAction() only
    // overwrites by name; it never removes).
    void ClearActions();

    void CheckActions(std::uint32_t pressedKey);

    // Resets the open-menu counter. Called on serialization Revert (new game, load, main menu).
    void ResetMenuState();

    void ResetState();

}
