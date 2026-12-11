#pragma once

#include <cstdint>

// Owner of the Alchemy Menu's Prisma view (Data/PrismaUI/views/AWitchersAdventure/AlchemyMenu/).
// Unlike SkillMenuUI/UserSettingsUI it has no Open key of its own (opened via the Papyrus script
// on the forge MiscObject, which calls Toggle()) and isn't part of the MenuSwitcher.
namespace AlchemyMenuUI {

    // Opens the view if closed, closes it if open. The Prisma view is created lazily on first toggle.
    void Toggle();

    bool IsOpen();

    // Same mechanic as SkillMenuUI::BeginNavigate: calls jsFunction() once, then repeats it
    // (after REPEAT_INITIAL_DELAY, every REPEAT_INTERVAL) while 'key' stays pressed.
    void BeginNavigate(std::uint32_t key, const char* jsFunction);

    // Relays the Activate input to the JS view.
    void Activate();

    void Back();

}
