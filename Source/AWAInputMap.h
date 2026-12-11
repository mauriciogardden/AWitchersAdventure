#pragma once

#include <cstdint>

namespace GamepadMapper {
    std::uint32_t Normalize(std::uint32_t raw);

    // Detects the active gamepad profile (XInput vs native DirectInput, ex: a DS4 plugged in
    // without DS4Windows) without needing player input. Call once during plugin load.
    void DetectProfile();

    // Safety fallback for mid-session gamepad hot-swaps (ex: unplugging an Xbox controller and
    // plugging in a raw DS4).
    void ResetDetection();
}
