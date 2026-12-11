#include "AWAUserSettingsUI.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <sstream>
#include <string>
#include <string_view>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAExpressionUtils.h"
#include "AWAFormUtils.h"
#include "AWAInputManager.h"
#include "AWASchedulerManager.h"
#include "AWASettingsManager.h"
#include "AWASkillManager.h"
#include "AWAUIManager.h"
#include "AWAUserSettingsMenu.h"
#include "AWAUserSettingsUtils.h"
#include "AWAUIUtils.h"
#include "RE/B/BGSSoundDescriptorForm.h"
#include "RE/B/BSAudioManager.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESGlobal.h"
#include "SKSE/SKSE.h"
#include "plugin.h"

namespace logger = SKSE::log;

namespace {
    // The Prisma JS listeners, the input callbacks and the Scheduler tick may run on different threads, so the flags
    // the others read are atomic.
    std::atomic<PrismaView> SettingsView = 0;
    std::atomic<bool> ListenersRegistered = false;
    std::atomic<bool> SettingsOpen = false;

    // Auto-repeat state, shared by the input callback and the Scheduler tick: guarded by repeatMutex.
    std::mutex repeatMutex;
    SchedulerManager::TaskID repeatTask = 0;
    std::uint32_t repeatKey = 0;
    std::string repeatJsFunction;

    // Moment the current navigation key was pressed: RepeatTick holds the auto-repeat back until REPEAT_INITIAL_DELAY
    // has passed, so a quick tap doesn't already "jump" to a second value.
    std::chrono::steady_clock::time_point repeatKeyDownTime;

    constexpr auto REPEAT_INTERVAL = std::chrono::milliseconds(120);
    constexpr auto REPEAT_INITIAL_DELAY = std::chrono::milliseconds(500);

    //
    // Wraps a bare JS statement (ex: "menuUp()") -- centralizes the
    // "only while the menu is actually open" guard every Invoke needs.
    //
    void CallJs(const std::string& jsCall) {
        PrismaView view = SettingsView;

        if (!SettingsOpen || !view || !AWAUI::PrismaUI) {
            return;
        }

        AWAUI::PrismaUI->Invoke(view, jsCall.c_str());
    }

    // [UISound] NavigateSound: shared with the Alchemy/Skill Menu (see SettingsManager::GetUINavigateSound). Resolved
    // once (see ResolveSounds, called from the view-loaded callback in EnsureView, guarded by the same
    // ListenersRegistered). Null if the sound isn't configured or the FormID didn't resolve to a real Sound Descriptor.
    RE::BGSSoundDescriptorForm* NavigateSoundDescriptor = nullptr;

    RE::BGSSoundDescriptorForm* ResolveSound(const SettingsManager::SoundReference& ref, const char* label) {
        if (ref.formID != 0) {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            auto* form = dataHandler ? dataHandler->LookupForm(ref.formID, ref.pluginName) : nullptr;
            auto* descriptor = form ? form->As<RE::BGSSoundDescriptorForm>() : nullptr;

            if (!descriptor) {
                ConfigLog::Get()->warn("SettingsUI: could not resolve {} SoundFormID '{:08X}' from '{}'", label, ref.formID,
                                       ref.pluginName);
            }

            return descriptor;
        }

        return nullptr;
    }

    void ResolveSounds() { NavigateSoundDescriptor = ResolveSound(SettingsManager::GetUINavigateSound(), "Navigate"); }

    // Same technique as AWAUIManager::PlayLevelUpSound(): silent no-op if descriptor is null (sound not configured or
    // not resolved).
    void PlaySoundDescriptor(RE::BGSSoundDescriptorForm* descriptor) {
        if (!descriptor) {
            return;
        }

        RE::BSSoundHandle soundHandle;
        auto* audioManager = RE::BSAudioManager::GetSingleton();

        if (audioManager && audioManager->GetSoundHandle(soundHandle, descriptor)) {
            soundHandle.Play();
        } else {
            logger::warn("SettingsUI: failed to build/play sound");
        }
    }

    void StopRepeat() {
        SchedulerManager::TaskID task = 0;

        {
            std::lock_guard lock(repeatMutex);

            task = repeatTask;
            repeatTask = 0;
        }

        if (task != 0) {
            SchedulerManager::UnregisterTask(task);
        }
    }

    // Runs every REPEAT_INTERVAL while a nav key is held: stops itself (unregisters) the moment the menu closes or the
    // specific key that started this is no longer down, so release is detected within one interval, with no separate
    // "key up" event needed.
    void RepeatTick() {
        std::uint32_t key = 0;
        std::string jsFunction;
        std::chrono::steady_clock::time_point keyDownTime;

        {
            std::lock_guard lock(repeatMutex);

            key = repeatKey;
            jsFunction = repeatJsFunction;
            keyDownTime = repeatKeyDownTime;
        }

        if (!SettingsOpen || !InputManager::IsKeyDown(key)) {
            StopRepeat();
            return;
        }

        // Still inside the initial delay window: don't repeat yet, just keep checking each tick that the key is held.
        if (std::chrono::steady_clock::now() - keyDownTime < REPEAT_INITIAL_DELAY) {
            return;
        }

        CallJs(jsFunction + "()");
    }

    using UIUtils::EscapeJsString;

    const char* ModeName(MenuOptionManager::OptionMode mode) {
        switch (mode) {
            case MenuOptionManager::OptionMode::Slider:
                return "slider";
            case MenuOptionManager::OptionMode::Toggle:
                return "toggle";
            case MenuOptionManager::OptionMode::Menu:
                return "menu";
            case MenuOptionManager::OptionMode::Header:
                return "header";
            case MenuOptionManager::OptionMode::Text:
                return "text";
            case MenuOptionManager::OptionMode::Empty:
                return "empty";
        }

        return "slider";
    }

    float GetGlobalValue(const std::string& editorID) {
        if (editorID.empty()) {
            return 0.0f;
        }

        auto* global = FormUtils::LookupRef<RE::TESGlobal>(editorID);

        return global ? global->value : 0.0f;
    }

    // Context with no named variables: the Text expression only uses numbers and Global:EditorID (which Evaluate itself
    // resolves).
    class NoVariablesContext : public Expression::IVariableContext {
    public:
        bool GetVariable(const std::string&, float&) const override { return false; }
    };

    double GetTextValue(const MenuOptionManager::TextValueSource& source) {
        if (!source.present) {
            return 0.0;
        }

        if (source.type == MenuOptionManager::TextValueSourceType::Global) {
            return static_cast<double>(GetGlobalValue(source.globalEditorID));
        }

        if (source.type == MenuOptionManager::TextValueSourceType::Expression) {
            if (!source.expression) {
                return 0.0;
            }

            static const NoVariablesContext context;

            return static_cast<double>(Expression::Evaluate(*source.expression, context));
        }

        switch (source.field) {
            case MenuOptionManager::TextValueField::Level:
                return static_cast<double>(SkillManager::GetLevel(source.skillName));
            case MenuOptionManager::TextValueField::CurrentXP:
                return std::round(SkillManager::GetTotalXP(source.skillName));
            case MenuOptionManager::TextValueField::XPForNextLevel:
                return std::round(SkillManager::GetXPForNextLevel(source.skillName));
        }

        return 0.0;
    }

    // The value the MENU shows for an option with Entry=: same as the Global's value, except with Invert=true (Slider),
    // where it's the mirror within the range: Min + Max - Global. It's also the value BlockedBy= compares (the .ini
    // author writes BlockedBy= thinking of what the player sees in the menu, not the raw Global value).
    float GetDisplayValue(const MenuOptionManager::OptionConfig& option) {
        if (option.entryGlobals.empty()) {
            return 0.0f;
        }

        float raw = GetGlobalValue(option.entryGlobals[0]);

        return option.invert ? option.min + option.max - raw : raw;
    }

    // If 'editorID' is an Entry= of some option with Invert=true, returns true and that slider's Min/Max: used by
    // HandleSetGlobal to convert the displayed value (which the JS sends) back to the Global's raw value before
    // writing it.
    bool TryGetInvertRange(const std::string& editorID, float& outMin, float& outMax) {
        for (const auto& page : MenuOptionManager::GetPages()) {
            for (const auto& option : MenuOptionManager::GetOptionsForPage(page)) {
                if (!option.invert) {
                    continue;
                }

                for (const auto& entry : option.entryGlobals) {
                    if (entry == editorID) {
                        outMin = option.min;
                        outMax = option.max;
                        return true;
                    }
                }
            }
        }

        return false;
    }

    // Builds the ENTIRE menu (title, pages in alphabetical order, and every option on each, see AWAUserSettingsMenu.h)
    // as one big JS call, "buildMenu(title, pages, options)": 'pages'/'options' are written as literal JS array/object
    // syntax, not JSON (no JSON library in this project), since Invoke() just executes whatever JS text it's given.
    // Called once the view's DOM is ready, and again every time the menu is (re)opened or a change is committed (a
    // Global could have changed since it was last shown: another session, another mod, or this menu's own previous
    // edit).
    //
    void SendMenuManifest(PrismaView view) {
        const auto& pages = MenuOptionManager::GetPages();

        std::string pagesJs = "[";

        for (std::size_t i = 0; i < pages.size(); i++) {
            if (i > 0) {
                pagesJs += ",";
            }

            pagesJs += "'" + EscapeJsString(pages[i]) + "'";
        }

        pagesJs += "]";

        // First pass: the current value of EACH option by name, so BlockedBy= can compare against another option's value
        // (ex: "Aard XP Base" checking whether "General XP" is 1) without a second lookup by name later.
        std::unordered_map<std::string, float> currentValueByName;

        for (const auto& page : pages) {
            for (const auto& option : MenuOptionManager::GetOptionsForPage(page)) {
                if (!option.entryGlobals.empty()) {
                    currentValueByName[option.name] = GetDisplayValue(option);
                }
            }
        }

        std::string optionsJs = "[";
        bool firstOption = true;

        for (const auto& page : pages) {
            for (const auto& option : MenuOptionManager::GetOptionsForPage(page)) {
                if (!firstOption) {
                    optionsJs += ",";
                }

                firstOption = false;

                std::string valuesJs = "[";

                for (std::size_t i = 0; i < option.options.size(); i++) {
                    if (i > 0) {
                        valuesJs += ",";
                    }

                    valuesJs += std::format("{{label:'{}',value:{}}}", EscapeJsString(option.options[i].label),
                                            option.options[i].value);
                }

                valuesJs += "]";

                std::string entriesJs = "[";

                for (std::size_t i = 0; i < option.entryGlobals.size(); i++) {
                    if (i > 0) {
                        entriesJs += ",";
                    }

                    entriesJs += "'" + EscapeJsString(option.entryGlobals[i]) + "'";
                }

                entriesJs += "]";

                bool blocked = false;

                if (option.hasBlockedBy) {
                    auto it = currentValueByName.find(option.blockedByOption);

                    blocked =
                        it != currentValueByName.end() && std::lround(it->second) == std::lround(option.blockedByValue);
                }

                optionsJs += std::format(
                    "{{name:'{}',page:'{}',displayName:'{}',mode:'{}',entries:{},value:{},min:{},max:{},step:{},"
                    "options:{},description:'{}',hasTextValue:{},textValue:{},updateNow:{},toggleOffLabel:'{}',"
                    "toggleOnLabel:'{}',blocked:{},collapsed:{}}}",
                    EscapeJsString(option.name), EscapeJsString(option.page),
                    EscapeJsString(option.displayName.empty() ? option.name : option.displayName),
                    ModeName(option.mode), entriesJs, option.entryGlobals.empty() ? 0.0f : GetDisplayValue(option),
                    option.min, option.max, option.step, valuesJs, EscapeJsString(option.description),
                    option.textValue.present ? "true" : "false", GetTextValue(option.textValue),
                    option.updateNow ? "true" : "false", EscapeJsString(option.toggleOffLabel),
                    EscapeJsString(option.toggleOnLabel), blocked ? "true" : "false",
                    MenuOptionManager::IsHeaderCollapsed(option.name) ? "true" : "false");
            }
        }

        optionsJs += "]";

        auto js =
            std::format("buildMenu('{}', {}, {})", EscapeJsString(SettingsManager::GetMenuTitle()), pagesJs, optionsJs);

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // Handles a "setGlobal" message from JS: one or more "editorID|value" pairs separated by ';' (see
    // flushPendingChanges in script.js, the only caller: everything the player changed since the menu opened, sent
    // together right before it closes). Persists each pair to AWAUserSettings.ini's [Globals] section, reruns
    // ReloadConfig() ONCE for the whole batch, and THEN runs every changed option's Mechanic= (AFTER the reload, so
    // anything a Mechanic reads elsewhere is already consistent with the new value). The reload and the Mechanics run
    // on the game's main thread (SKSE task queue).
    void HandleSetGlobal(const char* argument) {
        std::string message(argument ? argument : "");

        if (message.empty()) {
            return;
        }

        std::vector<std::pair<std::string, float>> changes;

        std::stringstream ss(message);
        std::string pair;

        while (std::getline(ss, pair, ';')) {
            auto separator = pair.find('|');

            if (separator == std::string::npos) {
                logger::error("SettingsUI: malformed setGlobal pair '{}'", pair);
                continue;
            }

            std::string editorID = pair.substr(0, separator);
            std::string valueText = pair.substr(separator + 1);

            // Invert=true: the JS sends the DISPLAYED value: convert it back to the Global's raw value (Min + Max -
            // displayed) before writing. From there on (.ini, ReloadConfig, Mechanic=) everything sees the raw value.
            float invertMin = 0.0f;
            float invertMax = 0.0f;

            if (TryGetInvertRange(editorID, invertMin, invertMax)) {
                try {
                    valueText = std::format("{}", invertMin + invertMax - std::stof(valueText));
                } catch (...) {
                    logger::error("SettingsUI: invalid numeric value '{}' for '{}'", valueText, editorID);
                    continue;
                }
            }

            if (!UserSettingsUtils::SetValue("Globals", editorID, valueText)) {
                continue;
            }

            try {
                changes.emplace_back(editorID, std::stof(valueText));
            } catch (...) {
                logger::error("SettingsUI: invalid numeric value '{}' for '{}'", valueText, editorID);
            }
        }

        if (changes.empty()) {
            return;
        }

        SKSE::GetTaskInterface()->AddTask([changes = std::move(changes)]() {
            ReloadConfig();

            InputManager::ResetState();

            MenuOptionManager::ApplyMechanics(changes);

            if (PrismaView view = SettingsView) {
                SendMenuManifest(view);
            }
        });
    }

    void HandleSetHeaderCollapsed(const char* argument) {
        std::string message(argument ? argument : "");

        auto separator = message.find('|');

        if (separator == std::string::npos) {
            return;
        }

        std::string name = message.substr(0, separator);
        std::string collapsedText = message.substr(separator + 1);

        MenuOptionManager::SetHeaderCollapsed(name, collapsedText == "1");
    }

    void EnsureView() {
        if (!AWAUI::PrismaUI || SettingsView) {
            return;
        }

        logger::info("Creating Settings Menu Prisma View");

        SettingsView = AWAUI::PrismaUI->CreateView("AWitchersAdventure/SettingsMenu/index.html", [](PrismaView view) {
            logger::debug("Settings Menu View loaded");

            if (!ListenersRegistered) {
                AWAUI::PrismaUI->RegisterJSListener(view, "setGlobal", HandleSetGlobal);

                AWAUI::PrismaUI->RegisterJSListener(view, "closeMenu", [](const char*) { UserSettingsUI::Toggle(); });

                AWAUI::PrismaUI->RegisterJSListener(view, "setHeaderCollapsed", HandleSetHeaderCollapsed);

                AWAUI::PrismaUI->RegisterJSListener(view, "playSound", [](const char* argument) {
                    if (!argument) {
                        return;
                    }

                    std::string_view key(argument);

                    if (key == "navigate") {
                        PlaySoundDescriptor(NavigateSoundDescriptor);
                    } else {
                        logger::warn("SettingsUI: unknown playSound key '{}'", key);
                    }
                });

                ResolveSounds();

                ListenersRegistered = true;
            }

            SendMenuManifest(view);
        });
    }
}

void UserSettingsUI::Toggle() {
    if (!AWAUI::PrismaUI) {
        return;
    }

    EnsureView();

    if (!SettingsView) {
        return;
    }

    if (SettingsOpen) {
        StopRepeat();

        // Tells JS to send everything pending (see flushPendingChanges in script.js) BEFORE hiding: HandleSetGlobal's
        // writes/ReloadConfig()/ApplyMechanics don't depend on the view being visible, so there's no need to wait for
        // that to actually run before proceeding to Unfocus/Hide right below.
        AWAUI::PrismaUI->Invoke(SettingsView, "flushPendingChanges()");

        AWAUI::PrismaUI->Unfocus(SettingsView);
        AWAUI::PrismaUI->Hide(SettingsView);

        SettingsOpen = false;
    } else {
        SettingsOpen = true;

        SendMenuManifest(SettingsView);

        AWAUI::PrismaUI->Show(SettingsView);

        // pauseGame=true, disableFocusMenu=false: same reasoning as any other real menu (Inventory, MCM): input should go
        // to the UI, not to gameplay, while it's open.
        AWAUI::PrismaUI->Focus(SettingsView, true, false);
    }
}

void UserSettingsUI::BeginNavigate(std::uint32_t key, const char* jsFunction) {
    if (!SettingsOpen) {
        return;
    }

    CallJs(std::string(jsFunction) + "()");

    StopRepeat();

    {
        std::lock_guard lock(repeatMutex);

        repeatKey = key;
        repeatJsFunction = jsFunction;
        repeatKeyDownTime = std::chrono::steady_clock::now();
    }

    auto task = SchedulerManager::RegisterTask("SettingsMenuRepeat", RepeatTick, REPEAT_INTERVAL, false);

    std::lock_guard lock(repeatMutex);

    repeatTask = task;
}

void UserSettingsUI::Activate() { CallJs("menuActivate()"); }

void UserSettingsUI::Back() { CallJs("menuBack()"); }

bool UserSettingsUI::IsOpen() { return SettingsOpen; }