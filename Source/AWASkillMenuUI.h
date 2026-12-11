#pragma once

#include <cstdint>

// Owner of the perk tree's Prisma view (Data/PrismaUI/views/AWitchersAdventure/SkillMenu/),
// separate from both the passive HUD and the Settings Menu (own input focus, no ordering fights
// with other views). [SkillMenuKeys] in the .ini (same format as [SettingsMenuKeys], see
// AWASettingsManager) configures Open/Up/Down/Left/Right/Activate/Back:
//  - Up/Down move the cursor spatially to the nearest node in that direction within the current tree.
//  - Left/Right do the same while focus is on the grid; when focus is on the header (moved up past
//    the top of the tree) they switch tree/skill instead.
//  - Activate unlocks the selected node; Back closes the menu.
// All node/header focus logic lives in script.js; this file only relays keys, like AWAUserSettingsUI.
namespace SkillMenuUI {

    // Opens the view if closed, closes it if open. The Prisma view is created lazily on the first
    // toggle, which also registers the JS listeners ("selectTree"/"unlockPerk"/"closeMenu").
    // On open, resends the tree list (buildSkillMenu), since a [SkillTree:] may have changed
    // (ReloadConfig()).
    void Toggle();

    // True while the Skill Menu is open. Used by MenuSwitcher to know which menu is current.
    bool IsOpen();

    // Same mechanic as UserSettingsUI::BeginNavigate: calls jsFunction() once, then repeats it
    // (SchedulerManager, every REPEAT_INTERVAL after REPEAT_INITIAL_DELAY) while 'key' stays
    // pressed (InputManager::IsKeyDown). Called once per key press, from the callback registered
    // in RegisterInputActions().
    void BeginNavigate(std::uint32_t key, const char* jsFunction);

    // Unlocks the currently selected tree node (calls menuActivate() in JS). No effect if nothing
    // is selected or the menu is closed.
    void Activate();

    // Closes the menu (calls menuBack() in JS, which calls closeMenu()). Back's only use here:
    // there's no "edit mode" to exit like in the settings menu.
    void Back();

}
