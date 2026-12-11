#include "AWASkillMenuUI.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAInputManager.h"
#include "AWASchedulerManager.h"
#include "AWASettingsManager.h"
#include "AWASkillMenu.h"
#include "AWAUIManager.h"
#include "AWAUIUtils.h"
#include "RE/B/BGSSoundDescriptorForm.h"
#include "RE/B/BSAudioManager.h"
#include "RE/T/TESDataHandler.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Menu state. The Prisma JS listeners, the input callbacks and the Scheduler tick may run on different threads,
    // so the flags the others read are atomic.
    std::atomic<PrismaView> TreeView = 0;
    std::atomic<bool> ListenersRegistered = false;
    std::atomic<bool> MenuOpen = false;
    std::atomic<bool> ViewReady = false;

    // Same auto-repeat mechanism (and constants) as AWAUserSettingsUI: see UserSettingsUI::BeginNavigate for the full
    // reasoning. The repeat state is shared by the input callback and the Scheduler tick, so repeatMutex guards it.
    std::mutex repeatMutex;
    SchedulerManager::TaskID repeatTask = 0;
    std::uint32_t repeatKey = 0;
    std::string repeatJsFunction;
    std::chrono::steady_clock::time_point repeatKeyDownTime;

    constexpr auto REPEAT_INTERVAL = std::chrono::milliseconds(120);
    constexpr auto REPEAT_INITIAL_DELAY = std::chrono::milliseconds(500);

    void CallJs(const std::string& jsCall) {
        PrismaView view = TreeView;

        if (!MenuOpen || !view || !AWAUI::PrismaUI) {
            return;
        }

        AWAUI::PrismaUI->Invoke(view, jsCall.c_str());
    }

    // Resolved once (see ResolveSounds, called from EnsureView's onDomReady, guarded by the same ListenersRegistered).
    // Null if [UISound] NavigateSoundFormID= isn't configured, or the FormID didn't resolve to a real Sound
    // Descriptor. [UISound] is SHARED with the Alchemy Menu (see AWASettingsManager::GetUINavigateSound): one sound,
    // set once in the .ini, played by both menus (and later the Settings Menu too).
    RE::BGSSoundDescriptorForm* NavigateSoundDescriptor = nullptr;

    // [SkillMenuSound] PerkUnlockSoundFormID=: played from HandleUnlockPerk() when SkillMenu::TryUnlockPerk() succeeds.
    // Same technique as the Alchemy Menu's CraftSuccessSound (played by the C++ itself, not via window.playSound()
    // from script.js: only this side knows about the success).
    RE::BGSSoundDescriptorForm* PerkUnlockSoundDescriptor = nullptr;

    // [SkillMenuSound] MenuOpenSound=: played when the menu opens (Toggle(), or the first DOM-ready if the view was
    // still loading, since the descriptors are only resolved then).
    RE::BGSSoundDescriptorForm* MenuOpenSoundDescriptor = nullptr;

    // Same logic (and reason) as ResolveSound/PlaySoundDescriptor in AWAAlchemyMenuUI.cpp: duplicated here instead of
    // shared through a common module (small enough that a new dependency isn't worth it). Always FormID + PluginName
    // (never EditorID, see SettingsManager::SoundReference).
    RE::BGSSoundDescriptorForm* ResolveSound(const SettingsManager::SoundReference& ref, const char* label) {
        if (ref.formID != 0) {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            auto* form = dataHandler ? dataHandler->LookupForm(ref.formID, ref.pluginName) : nullptr;
            auto* descriptor = form ? form->As<RE::BGSSoundDescriptorForm>() : nullptr;

            if (!descriptor) {
                ConfigLog::Get()->warn("SkillMenuUI: could not resolve {} SoundFormID '{:08X}' from '{}'", label,
                                       ref.formID, ref.pluginName);
            }

            return descriptor;
        }

        return nullptr;
    }

    void ResolveSounds() {
        NavigateSoundDescriptor = ResolveSound(SettingsManager::GetUINavigateSound(), "Navigate");
        PerkUnlockSoundDescriptor = ResolveSound(SettingsManager::GetSkillMenuPerkUnlockSound(), "PerkUnlock");
        MenuOpenSoundDescriptor = ResolveSound(SettingsManager::GetSkillMenuOpenSound(), "MenuOpen");
    }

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
            logger::warn("SkillMenuUI: failed to build/play sound");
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

        if (!MenuOpen || !InputManager::IsKeyDown(key)) {
            StopRepeat();
            return;
        }

        if (std::chrono::steady_clock::now() - keyDownTime < REPEAT_INITIAL_DELAY) {
            return;
        }

        CallJs(jsFunction + "()");
    }

    using UIUtils::EscapeJsString;

    void SendTreeList(PrismaView view) {
        std::string listJs = "[";
        bool first = true;

        for (const auto& tree : SkillMenu::GetTreeList()) {
            if (!first) {
                listJs += ",";
            }

            first = false;

            listJs += std::format(
                "{{skillName:'{}',displayName:'{}',background:'{}',iconPath:'{}',category:'{}',"
                "perksUnlocked:{},perksTotal:{}}}",
                EscapeJsString(tree.skillName), EscapeJsString(tree.displayName), EscapeJsString(tree.background),
                EscapeJsString(tree.iconPath), EscapeJsString(tree.category), tree.perksUnlocked, tree.perksTotal);
        }

        listJs += "]";

        auto js = std::format("buildSkillMenu({})", listJs);

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // Replaces {available}/{spent} with the real values in the template from the .ini
    // (SettingsManager::GetSkillMenuPointsLabel()). Done here, not in the JS, to keep the final text ready and the JS
    // dumb (it just shows what arrives).
    std::string FormatPointsLabel(const std::string& tmpl, std::uint32_t available, std::uint32_t spent) {
        std::string result = tmpl;

        auto replaceAll = [](std::string& s, const std::string& from, const std::string& to) {
            std::size_t pos = 0;
            while ((pos = s.find(from, pos)) != std::string::npos) {
                s.replace(pos, from.length(), to);
                pos += to.length();
            }
        };

        replaceAll(result, "{available}", std::to_string(available));
        replaceAll(result, "{spent}", std::to_string(spent));

        return result;
    }

    // Serializes a list of strings into a JS array ['a','b']: shared by connects/requiresNames/effectLines in
    // SendTreeData (three parallel string vectors of independent sizes, same serialization for all three).
    std::string JsStringArray(const std::vector<std::string>& values) {
        std::string js = "[";

        for (std::size_t i = 0; i < values.size(); i++) {
            if (i > 0) {
                js += ",";
            }

            js += "'" + EscapeJsString(values[i]) + "'";
        }

        js += "]";

        return js;
    }

    // Same idea as JsStringArray, for the integer vectors (ex: connectsStyle).
    std::string JsIntArray(const std::vector<int>& values) {
        std::string js = "[";

        for (std::size_t i = 0; i < values.size(); i++) {
            if (i > 0) {
                js += ",";
            }

            js += std::to_string(values[i]);
        }

        js += "]";

        return js;
    }

    void SendTreeData(PrismaView view, const std::string& skillName) {
        auto data = SkillMenu::BuildTreeData(skillName);

        auto pointsText =
            FormatPointsLabel(SettingsManager::GetSkillMenuPointsLabel(), data.pointsAvailable, data.pointsSpent);

        std::string nodesJs = "[";
        bool first = true;

        for (const auto& node : data.nodes) {
            if (!first) {
                nodesJs += ",";
            }

            first = false;

            nodesJs += std::format(
                "{{perk:'{}',displayName:'{}',description:'{}',iconPath:'{}',x:{},y:{},radius:{},level:{},unlocked:{},"
                "requirementsMet:{},"
                "connects:{},connectsStyle:{},requiresNames:{},effectLines:{}}}",
                EscapeJsString(node.perkEditorID), EscapeJsString(node.displayName), EscapeJsString(node.description),
                EscapeJsString(node.iconPath), node.x, node.y, node.radius, node.requiredLevel,
                node.unlocked ? "true" : "false", node.requirementsMet ? "true" : "false",
                JsStringArray(node.connectsFrom), JsIntArray(node.connectsStyle), JsStringArray(node.requiresNames),
                JsStringArray(node.effectLines));
        }

        nodesJs += "]";

        auto js = std::format("loadTreeData('{}','{}','{}','{}','{}',{},{},'{}',{})", EscapeJsString(data.skillName),
                              EscapeJsString(data.displayName), EscapeJsString(data.background),
                              EscapeJsString(data.iconPath), EscapeJsString(data.color), data.pointsAvailable,
                              data.pointsSpent, EscapeJsString(pointsText), nodesJs);

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // "selectTree": argument "<skillName>". BuildTreeData reads ConfigManager's containers directly, so the work is
    // queued onto the game's main thread, which is where ReloadConfig() runs: it can't overlap a reload.
    void HandleSelectTree(const char* argument) {
        if (!argument || !TreeView) {
            return;
        }

        SKSE::GetTaskInterface()->AddTask([skillName = std::string(argument)]() {
            if (PrismaView view = TreeView) {
                SendTreeData(view, skillName);
            }
        });
    }

    // "unlockPerk": argument "<skillName>|<perkEditorID>". Unlocking adds a Perk to the player, so it's queued onto the
    // game's main thread (SKSE task queue); if the JS listener already runs there, this just defers it to the next
    // frame.
    void HandleUnlockPerk(const char* argument) {
        std::string message(argument ? argument : "");

        auto separator = message.find('|');

        if (separator == std::string::npos) {
            logger::error("SkillMenuUI: malformed unlockPerk argument '{}'", message);
            return;
        }

        std::string skillName = message.substr(0, separator);
        std::string perkEditorID = message.substr(separator + 1);

        SKSE::GetTaskInterface()->AddTask([skillName, perkEditorID]() {
            if (!SkillMenu::TryUnlockPerk(skillName, perkEditorID)) {
                logger::info("SkillMenuUI: unlock of '{}' on skill '{}' refused", perkEditorID, skillName);
            } else {
                PlaySoundDescriptor(PerkUnlockSoundDescriptor);
            }

            // Resend the same tree's state either way: success or not, what the UI shows must reflect the current
            // truth (ex: a fast double click on the same perk must not desync).
            if (PrismaView view = TreeView) {
                SendTreeData(view, skillName);
            }
        });
    }

    // Sends the tree list AND, if there is any, also pushes the full data of the first one straight away: it doesn't
    // depend on the window.selectTree() round trip (buildSkillMenu -> selectTreeByIndex(0) -> selectTree) to load
    // header/background/perks. That round trip still runs on the JS side (just to keep the .active highlight right in
    // the side list), but the real data arrives from here regardless: it removes the race between
    // RegisterJSListener("selectTree", ...) and the moment the JS can actually call back, which exists even inside the
    // same CreateView callback (registering and invoking may not be atomic if PrismaUI does it through message
    // passing).
    void SendTreeListAndSelectFirst(PrismaView view) {
        SendTreeList(view);

        const auto list = SkillMenu::GetTreeList();

        if (!list.empty()) {
            SendTreeData(view, list.front().skillName);
        }
    }

    void SendMenuText(PrismaView view) {
        auto js = std::format("setSkillMenuText('{}','{}','{}','{}','{}','{}','{}','{}')",
                              EscapeJsString(SettingsManager::GetSkillMenuStatusLockedLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuStatusAvailableLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuStatusUnlockedLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuLearnLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuRequiresLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuTitleLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuEffectsLabel()),
                              EscapeJsString(SettingsManager::GetSkillMenuLevelRequirementLabel()));

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    void EnsureView() {
        if (!AWAUI::PrismaUI || TreeView) {
            return;
        }

        logger::info("Creating Skill Menu Prisma View");

        TreeView = AWAUI::PrismaUI->CreateView("AWitchersAdventure/SkillMenu/index.html", [](PrismaView view) {
            logger::debug("Skill Menu View loaded");

            if (!ListenersRegistered) {
                AWAUI::PrismaUI->RegisterJSListener(view, "selectTree", HandleSelectTree);
                AWAUI::PrismaUI->RegisterJSListener(view, "unlockPerk", HandleUnlockPerk);
                AWAUI::PrismaUI->RegisterJSListener(view, "closeMenu", [](const char*) { SkillMenuUI::Toggle(); });
                AWAUI::PrismaUI->RegisterJSListener(view, "playSound", [](const char* argument) {
                    if (!argument) {
                        return;
                    }

                    std::string_view key(argument);

                    if (key == "navigate") {
                        PlaySoundDescriptor(NavigateSoundDescriptor);
                    } else {
                        logger::warn("SkillMenuUI: unknown playSound key '{}'", key);
                    }
                });

                ResolveSounds();

                ListenersRegistered = true;
            }

            ViewReady = true;

            // Same reason as HandleSelectTree: this callback runs on the Prisma thread.
            SKSE::GetTaskInterface()->AddTask([view]() {
                SendMenuText(view);
                SendTreeListAndSelectFirst(view);

                // First open of the session: Toggle() ran before the sounds were resolved, so it couldn't play the
                // open sound yet.
                if (MenuOpen) {
                    PlaySoundDescriptor(MenuOpenSoundDescriptor);
                }
            });
        });
    }

}

void SkillMenuUI::Toggle() {
    logger::debug("SkillMenuUI::Toggle() called, currently {}", MenuOpen ? "open" : "closed");
    if (!AWAUI::PrismaUI) {
        return;
    }

    EnsureView();

    PrismaView view = TreeView;

    if (!view) {
        return;
    }

    if (MenuOpen) {
        StopRepeat();
        AWAUI::PrismaUI->Unfocus(view);
        AWAUI::PrismaUI->Hide(view);
        MenuOpen = false;
    } else {
        SkillMenu::SyncOwnedPerks();

        MenuOpen = true;

        if (ViewReady) {
            SendTreeListAndSelectFirst(view);
            PlaySoundDescriptor(MenuOpenSoundDescriptor);
        }

        AWAUI::PrismaUI->Show(view);
        AWAUI::PrismaUI->Focus(view, true, false);
    }
}

bool SkillMenuUI::IsOpen() { return MenuOpen; }

void SkillMenuUI::BeginNavigate(std::uint32_t key, const char* jsFunction) {
    if (!MenuOpen) {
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

    auto task = SchedulerManager::RegisterTask("SkillMenuRepeat", RepeatTick, REPEAT_INTERVAL, false);

    std::lock_guard lock(repeatMutex);

    repeatTask = task;
}

void SkillMenuUI::Activate() { CallJs("menuActivate()"); }

void SkillMenuUI::Back() { CallJs("menuBack()"); }