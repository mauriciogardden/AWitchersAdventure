#include "AWAInputManager.h"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAInputMap.h"
#include "AWASchedulerManager.h"
#include "AWAUIManager.h"
#include "SKSE/InputMap.h"

namespace logger = SKSE::log;

namespace {

    // Guards pressedKeys, registeredActions and openMenuCount: the input sink, the focus watchdog (Scheduler), menu
    // events and ReloadConfig() (which re-registers actions) can run on different threads. Held only for state
    // changes and read-only engine getters, never while running an action's callback.
    std::mutex inputMutex;

    std::unordered_set<std::uint32_t> pressedKeys;

    constexpr std::uint32_t kMouseWheelUp = SKSE::InputMap::kMacro_MouseButtonOffset + 8;
    constexpr std::uint32_t kMouseWheelDown = SKSE::InputMap::kMacro_MouseButtonOffset + 9;

    // Counts how many "real" menus are currently open. Doesn't rely on GameIsPaused(), so it keeps working with mods
    // that remove the pause from menus (e.g. Skyrim Souls - Unpaused Menus).
    int openMenuCount = 0;

    // Menus that don't represent a "real" menu blocking the screen (the HUD Menu is always open, for example):
    // ignored in the count.
    const std::unordered_set<std::string> ignoredMenus = {
        "HUD Menu",
        "Cursor Menu",
    };

    struct InputAction {
        std::vector<std::uint32_t> keys;

        bool doubleTapLastKey = false;

        bool allowInMenus = false;

        float doubleTapWindow = 0.30f;

        std::chrono::steady_clock::time_point lastTapTime{};

        std::function<void()> callback;

        bool active = false;
    };

    std::unordered_map<std::string, InputAction> registeredActions;

    bool registered = false;
    std::atomic<bool> wasPaused{false};

    // Tracks OS-level foreground focus for the game's own process, independent of GameIsPaused(). Alt+Tab or an
    // overlay stealing focus (PrintScreen opening the Xbox Game Bar/Snipping Tool, etc.) can happen during normal
    // unpaused gameplay too, where the pause/unpause reset never fires: this catches that case as well.
    std::atomic<bool> wasWindowFocused{true};

    // Call with inputMutex held.
    void DeactivateAllActionsLocked() {
        for (auto& [name, action] : registeredActions) {
            action.active = false;
        }
    }

    // Call with inputMutex held.
    void ResetInputStateLocked() {
        pressedKeys.clear();

        for (auto& [name, action] : registeredActions) {
            action.active = false;
            action.lastTapTime = {};
        }

        logger::debug("Input state reset");
    }

    void ResetInputState() {
        std::lock_guard lock(inputMutex);

        ResetInputStateLocked();
    }

    bool IsGameWindowFocused() {
        auto foreground = GetForegroundWindow();

        if (!foreground) {
            return false;
        }

        DWORD foregroundProcessID = 0;

        GetWindowThreadProcessId(foreground, &foregroundProcessID);

        return foregroundProcessID == GetCurrentProcessId();
    }

    // Drops any KEYBOARD key in pressedKeys that Windows no longer reports as physically held (GetAsyncKeyState).
    // Covers what a one-time reset doesn't: Windows/DirectInput sometimes re-sends a phantom "down" for the key used
    // to switch focus away (ex: Alt from Alt+Tab) right as the window regains focus, even though it's no longer
    // pressed. That key would never get a real "up" and would stay stuck in pressedKeys forever, breaking every
    // action's combo match. Only for raw keyboard scan codes (below kMacro_MouseButtonOffset): mouse buttons and the
    // normalized gamepad codes from AWAInputMap don't map through MapVirtualKey/GetAsyncKeyState the same way.
    void PruneStuckKeyboardKeys() {
        std::lock_guard lock(inputMutex);

        std::vector<std::uint32_t> stuck;

        for (auto key : pressedKeys) {
            if (key >= SKSE::InputMap::kMacro_MouseButtonOffset) {
                continue;
            }

            auto vk = MapVirtualKeyW(key, MAPVK_VSC_TO_VK_EX);

            if (vk == 0) {
                continue;
            }

            bool actuallyDown = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;

            if (!actuallyDown) {
                stuck.push_back(key);
            }
        }

        if (stuck.empty()) {
            return;
        }

        for (auto key : stuck) {
            pressedKeys.erase(key);

            logger::debug("Pruned stuck keyboard key {} (no longer physically held)", key);
        }

        DeactivateAllActionsLocked();
    }

    // Runs periodically (see InputManager::Register()) for the plugin's whole lifetime. Two layers: a full reset on
    // the OS-focus regained edge (covers mouse/gamepad state too, even if less precisely), plus a continuous
    // per-tick prune of any individually stuck keyboard key. The prune is what actually fixes the Alt+Tab/PrintScreen
    // case, since a single edge-triggered reset can be undone by a phantom KeyDown arriving right after it.
    void CheckWindowFocus() {
        bool focused = IsGameWindowFocused();

        if (!wasWindowFocused.exchange(focused) && focused) {
            logger::debug("Game window regained OS focus. Resetting input state.");

            ResetInputState();
        }

        PruneStuckKeyboardKeys();
    }

    // Call with inputMutex held (only reads engine state).
    bool CanExecuteAction(const InputAction& action) {
        if (action.allowInMenus) {
            return true;
        }

        auto ui = RE::UI::GetSingleton();

        if (!ui) {
            return true;
        }

        if (ui->GameIsPaused()) {
            return false;
        }

        if (ui->IsMenuOpen(RE::FavoritesMenu::MENU_NAME)) {
            return false;
        }

        // Player is dead
        auto player = RE::PlayerCharacter::GetSingleton();

        if (player) {
            if (player->IsDead()) {
                return false;
            }
        }

        return true;
    }

    class InputEventSink : public RE::BSTEventSink<RE::InputEvent*> {
    public:
        static InputEventSink* GetSingleton() {
            static InputEventSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* events,
                                              RE::BSTEventSource<RE::InputEvent*>*) override {
            if (!events) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* ui = RE::UI::GetSingleton();

            bool paused = ui && ui->GameIsPaused();

            if (wasPaused.exchange(paused) && !paused) {
                logger::debug("Game resumed. Resetting input state.");

                ResetInputState();
            }

            for (auto event = *events; event; event = event->next) {
                if (event->eventType != RE::INPUT_EVENT_TYPE::kButton) {
                    continue;
                }

                auto buttonEvent = event->AsButtonEvent();

                if (!buttonEvent) {
                    continue;
                }

                auto key = buttonEvent->GetIDCode();

                auto device = event->GetDevice();

                logger::trace("Device = {}, RawKey = {}", static_cast<std::uint32_t>(device), buttonEvent->GetIDCode());

                switch (device) {
                    case RE::INPUT_DEVICE::kGamepad:
                        key = GamepadMapper::Normalize(key);
                        break;

                    case RE::INPUT_DEVICE::kMouse:
                        key += SKSE::InputMap::kMacro_MouseButtonOffset;
                        break;

                    default:
                        break;
                }

                // ---- Key Down ----
                if (buttonEvent->IsDown()) {
                    {
                        std::lock_guard lock(inputMutex);

                        if (!pressedKeys.insert(key).second) {
                            logger::warn("Received duplicate KeyDown for {}. Resetting input state.", key);

                            ResetInputStateLocked();

                            pressedKeys.insert(key);
                        }
                    }

                    logger::trace("AWitchersAdventure Key down: {}", key);

                    InputManager::CheckActions(key);

                    // Mouse wheel ticks are pulse-only: the engine never sends a matching KeyUp for them (there's
                    // no physical "holding" a wheel notch), so without this they'd sit in pressedKeys forever,
                    // permanently corrupting every future combo's exact-size match, until something else (Alt+Tab,
                    // a pause/unpause) happened to call ResetInputState(). Synthesize the missing "up" ourselves,
                    // right away: after CheckActions() already ran with the wheel key present, so a combo like
                    // "Shift+WheelUp" still fires correctly at the moment of the tick.
                    if (key == kMouseWheelUp || key == kMouseWheelDown) {
                        std::lock_guard lock(inputMutex);

                        pressedKeys.erase(key);
                        DeactivateAllActionsLocked();
                    }
                }

                // ---- Key Up ----
                if (buttonEvent->IsUp()) {
                    std::lock_guard lock(inputMutex);

                    auto removed = pressedKeys.erase(key);

                    if (removed > 0) {
                        DeactivateAllActionsLocked();

                        logger::trace("AWitchersAdventure Key up: {}", key);
                    }
                }
            }

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class MenuEventSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        static MenuEventSink* GetSingleton() {
            static MenuEventSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event,
                                              RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (!event) {
                return RE::BSEventNotifyControl::kContinue;
            }

            std::string menuName = event->menuName.c_str();

            if (ignoredMenus.contains(menuName)) {
                return RE::BSEventNotifyControl::kContinue;
            }

            // Increments/decrements instead of relying on a single event: works regardless of the arrival order
            // between a menu closing and another opening in its place, and doesn't depend on GameIsPaused()
            // (compatible with mods that remove the pause from menus).
            int count = 0;

            {
                std::lock_guard lock(inputMutex);

                if (event->opening) {
                    openMenuCount++;
                } else if (openMenuCount > 0) {
                    openMenuCount--;
                }

                count = openMenuCount;
            }

            AWAUI::UIManager::GetSingleton()->SetHudVisible(count == 0);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

}

void InputManager::ResetState() { ResetInputState(); }

bool InputManager::IsComboPressed(const std::vector<std::uint32_t>& keys) {
    std::lock_guard lock(inputMutex);

    if (pressedKeys.size() != keys.size()) {
        return false;
    }

    for (auto key : keys) {
        if (!pressedKeys.contains(key)) {
            return false;
        }
    }

    return true;
}

void InputManager::RegisterAction(const std::string& name, const std::vector<std::uint32_t>& keys,
                                  bool doubleTapLastKey, bool allowInMenus, std::function<void()> callback) {
    InputAction action;

    action.keys = keys;
    action.doubleTapLastKey = doubleTapLastKey;
    action.allowInMenus = allowInMenus;
    action.callback = std::move(callback);

    {
        std::lock_guard lock(inputMutex);

        registeredActions[name] = std::move(action);
    }

    ConfigLog::Get()->info("Registered input action {} with {} keys", name, keys.size());
}

void InputManager::ClearActions() {
    {
        std::lock_guard lock(inputMutex);

        registeredActions.clear();
    }

    ConfigLog::Get()->info("Cleared all input actions");
}

void InputManager::CheckActions(std::uint32_t pressedKey) {
    // Matching and state updates happen under the lock, but the callbacks themselves are collected and run after
    // releasing it: they can open menus, equip things, or even re-register actions (ReloadConfig()).
    std::vector<std::pair<std::string, std::function<void()>>> toRun;

    {
        std::lock_guard lock(inputMutex);

        for (auto& [name, action] : registeredActions) {
            if (action.keys.empty()) {
                continue;
            }

            if (action.doubleTapLastKey) {
                // The last combo key must be exactly the key that just generated the event.
                auto lastKey = action.keys.back();

                if (pressedKey != lastKey) {
                    continue;
                }

                // The set of pressed keys must be exactly equal to the combo.
                bool modifiersPressed = (pressedKeys.size() == action.keys.size());

                if (modifiersPressed) {
                    for (size_t i = 0; i + 1 < action.keys.size(); i++) {
                        if (!pressedKeys.contains(action.keys[i])) {
                            modifiersPressed = false;
                            break;
                        }
                    }
                }

                if (!modifiersPressed) {
                    continue;
                }

                // Double tap
                auto now = std::chrono::steady_clock::now();

                auto elapsed = std::chrono::duration<float>(now - action.lastTapTime).count();

                if (elapsed <= action.doubleTapWindow) {
                    if (!CanExecuteAction(action)) {
                        continue;
                    }

                    logger::debug("Executing action: {}", name);

                    if (action.callback) {
                        toRun.emplace_back(name, action.callback);
                    }

                    action.active = false;
                    action.lastTapTime = {};

                } else {
                    action.lastTapTime = now;
                }

                continue;
            }

            bool pressed = true;

            if (pressedKeys.size() != action.keys.size()) {
                pressed = false;
            } else {
                for (auto key : action.keys) {
                    if (!pressedKeys.contains(key)) {
                        pressed = false;
                        break;
                    }
                }
            }

            if (pressed && !action.active) {
                action.active = true;

                if (!CanExecuteAction(action)) {
                    continue;
                }

                logger::debug("Executing action: {}", name);

                if (action.callback) {
                    toRun.emplace_back(name, action.callback);
                }
            }

            if (!pressed) {
                action.active = false;
            }
        }
    }

    for (auto& [name, callback] : toRun) {
        callback();
    }
}

// ---- Registration ----

void InputManager::Register() {
    if (registered) {
        return;
    }

    auto inputManager = RE::BSInputDeviceManager::GetSingleton();

    if (!inputManager) {
        logger::error("Failed to get BSInputDeviceManager");

        return;
    }

    inputManager->AddEventSink(InputEventSink::GetSingleton());

    auto ui = RE::UI::GetSingleton();

    if (ui) {
        ui->AddEventSink(MenuEventSink::GetSingleton());

        logger::info("AWitchersAdventure menu open/close sink registered");
    } else {
        logger::error("Failed to get RE::UI to register menu sink");
    }

    SchedulerManager::RegisterTask("InputFocusWatchdog", CheckWindowFocus, std::chrono::milliseconds(250), true);

    registered = true;

    logger::info("AWitchersAdventure InputManager registered");
}

bool InputManager::IsKeyDown(std::uint32_t key) {
    std::lock_guard lock(inputMutex);

    return pressedKeys.contains(key);
}

void InputManager::ResetMenuState() {
    {
        std::lock_guard lock(inputMutex);

        openMenuCount = 0;
    }

    AWAUI::UIManager::GetSingleton()->SetHudVisible(true);

    logger::info("Menu state reset");
}
