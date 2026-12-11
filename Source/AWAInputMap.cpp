#include "AWAInputMap.h"

#include <Windows.h>
#include <Xinput.h>

#include <atomic>
#include <cstdint>
#include <unordered_map>

#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    using CodeMap = std::unordered_map<std::uint32_t, std::uint32_t>;

    const CodeMap xinputMap = {
        {1, 266},      // DPAD_UP
        {2, 267},      // DPAD_DOWN
        {4, 268},      // DPAD_LEFT
        {8, 269},      // DPAD_RIGHT
        {16, 270},     // START
        {32, 271},     // BACK
        {64, 272},     // LEFT_THUMB
        {128, 273},    // RIGHT_THUMB
        {256, 274},    // LEFT_SHOULDER
        {512, 275},    // RIGHT_SHOULDER
        {4096, 276},   // A
        {8192, 277},   // B
        {16384, 278},  // X
        {32768, 279},  // Y
        {9, 280},      // LT
        {10, 281}      // RT
    };

    const CodeMap nativeDS4Map = {
        {16, 266},   // DPAD_UP
        {64, 267},   // DPAD_DOWN
        {128, 268},  // DPAD_LEFT
        {32, 269},   // DPAD_RIGHT
        {8, 270},    // START

        // BACK doesn't generate an event on DirectInput

        {2, 272},      // LEFT_THUMB
        {4, 273},      // RIGHT_THUMB
        {1024, 274},   // LEFT_SHOULDER
        {2048, 275},   // RIGHT_SHOULDER
        {16384, 276},  // A
        {8192, 277},   // B
        {32768, 278},  // X
        {4096, 279},   // Y
        {9, 280},      // LT
        {10, 281}      // RT
    };

    // Starts by assuming XInput (Xbox/DS4Windows/Steam Input); overwritten by DetectProfile() as soon as it runs at
    // load. Atomic: Normalize() runs on the input thread while DetectProfile()/ResetDetection() run elsewhere.
    std::atomic<const CodeMap*> currentMap{&xinputMap};
}

namespace GamepadMapper {

    void DetectProfile() {
        XINPUT_CAPABILITIES caps{};

        // Checks all 4 slots: the controller may not be on slot 0 if another XInput device was already connected
        // before it.
        bool foundXInput = false;

        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            if (XInputGetCapabilities(i, XINPUT_FLAG_GAMEPAD, &caps) == ERROR_SUCCESS) {
                foundXInput = true;
                break;
            }
        }

        if (foundXInput) {
            currentMap = &xinputMap;
            logger::info("Gamepad detected via XInput (Xbox/DS4Windows/Steam Input). Using xinputMap.");
        } else {
            currentMap = &nativeDS4Map;
            logger::info("No XInput device found. Assuming native DirectInput (e.g. raw DS4). Using nativeDS4Map.");
        }
    }

    void ResetDetection() {
        // Re-runs the same no-input detection (called on new game/load/return to main menu), in case the connected
        // controller changed between sessions.
        DetectProfile();
    }

    std::uint32_t Normalize(std::uint32_t raw) {
        const CodeMap* map = currentMap.load();

        // Fallback for mid-session hot-swaps: if the raw code doesn't match the current profile but matches the
        // other one, switch.
        if (!map->contains(raw)) {
            const CodeMap* other = (map == &xinputMap) ? &nativeDS4Map : &xinputMap;

            if (other->contains(raw)) {
                map = other;
                currentMap = other;
                logger::info("Code {} didn't match the current profile -- switching gamepad profile.", raw);
            }
        }

        auto it = map->find(raw);

        if (it != map->end()) {
            return it->second;
        }

        return raw;
    }
}
