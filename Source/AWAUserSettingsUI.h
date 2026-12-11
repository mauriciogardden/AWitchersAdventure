#pragma once

#include <cstdint>

// Owns the settings menu's Prisma view (Data/PrismaUI/views/AWitchersAdventure/SettingsMenu/),
// separate from AWAUI::UIManager's view (the passive Cycles/LevelUp/Value HUD). This one takes real
// keyboard/mouse focus, so keeping it separate means opening it never fights the always-visible
// HUD view for focus/ordering.
//
// The menu (pages, options, layout) is entirely data-driven from MenuOptionManager::GetPages()/
// GetOptionsForPage(). This file's job: send that data to JS as a manifest (SendMenuManifest in
// the .cpp) and relay Up/Down/Left/Right/Activate/Back presses to the JS navigation state machine
// (selection, active/passive editing, the actual value changes) via Invoke. Nothing about a
// specific option lives in C++.
namespace UserSettingsUI {

    // Opens the menu if closed, closes it if open. Creates the Prisma view lazily on first call
    // (registering the "setGlobal" and "closeMenu" JS listeners at that point, once). On open,
    // (re)sends the full page/field manifest (a Global may have changed since last shown). On
    // close, tells the JS side to flush pending changes before hiding the view: nothing is written
    // to disk/applied until the menu actually closes.
    void Toggle();

    // Moves the selection (if no field is being edited) or adjusts the active field's value (if one
    // is) via the JS function named by 'jsFunction' ("menuUp"/"menuDown"/"menuLeft"/"menuRight"),
    // and keeps repeating that call at a fixed interval while 'key' (the exact key/gamepad code that
    // triggered this) stays held (InputManager::IsKeyDown), stopping on its own shortly after
    // release. Call once, from the RegisterAction callback (InputManager fires it once per press,
    // hence the repeat mechanism here).
    void BeginNavigate(std::uint32_t key, const char* jsFunction);

    // True while the settings menu is open (SettingsOpen). Exposed so other systems (ex: the
    // SkillLevelEvent listener that plays the level-up sound) can suppress gameplay-only audio/
    // visual feedback while the player edits values in the menu, without relying on UpdateNow= or
    // any other signal.
    bool IsOpen();

    // Toggles the selected field in/out of edit mode (blue outline). Single-fire, no repeat
    // (repeating would just flip in/out rapidly). No-op if the menu isn't open.
    void Activate();

    // Exits edit mode if a field is being edited, otherwise closes the whole menu (same as Toggle
    // while open). Single-fire, no repeat. No-op if the menu isn't open.
    void Back();

}
