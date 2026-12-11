#include "plugin.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <chrono>
#include <format>
#include <functional>
#include <memory>

#include "AWAAVManager.h"
#include "AWAAbilityManager.h"
#include "AWAAlchemyManager.h"
#include "AWAAlchemyMenu.h"
#include "AWAAlchemyMenuUI.h"
#include "AWACombatManager.h"
#include "AWAConditionsManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWACycleManager.h"
#include "AWADialogueManager.h"
#include "AWADistributionManager.h"
#include "AWAEcosystemManager.h"
#include "AWAFormUtils.h"
#include "AWAIconManager.h"
#include "AWAImmunityManager.h"
#include "AWAInputManager.h"
#include "AWAInputMap.h"
#include "AWAKeywordManager.h"
#include "AWALevelScaleManager.h"
#include "AWAMagicManager.h"
#include "AWAMenuSwitcher.h"
#include "AWANIFManager.h"
#include "AWANPCPotionManager.h"
#include "AWANotificationManager.h"
#include "AWAObjectManager.h"
#include "AWAPapyrus.h"
#include "AWAPerkManager.h"
#include "AWAReloadGate.h"
#include "AWASchedulerManager.h"
#include "AWASensesManager.h"
#include "AWASerialization.h"
#include "AWASettingsManager.h"
#include "AWASkillManager.h"
#include "AWASkillMenu.h"
#include "AWASkillMenuUI.h"
#include "AWASkinningManager.h"
#include "AWAStatusManager.h"
#include "AWATriggerManager.h"
#include "AWAUIManager.h"
#include "AWAUIUtils.h"
#include "AWAUserSettingsMenu.h"
#include "AWAUserSettingsUI.h"
#include "AWAValueManager.h"
#include "AWAVanillaMenuManager.h"
#include "RE/T/TESGlobal.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

// Applies every [Globals] entry from ConfigManager::GetGlobalOverrides() (normally only populated by
// AWAUserSettings.ini) directly onto the matching TESGlobal, via LookupByEditorID+SetValue: the same mechanism the
// MCM uses today on these same Globals, just driven by the override file. Deliberately does NOT go through
// ConfigUtils::ResolveNumericValue/GetNumericValue (there's no formula here, just a flat literal per entry). Must
// run before anything that could read the affected Global (AbilityManager::InstallAbilities()/
// PerkManager::InstallPerks(), which resolve DefaultMagnitude=/DefaultDuration=/DefaultValue=, chief among them), so
// it always runs first, both at kDataLoaded and in ReloadConfig() below.
static void ApplyGlobalOverrides() {
    for (const auto& override : ConfigManager::GetGlobalOverrides()) {
        auto* global = FormUtils::LookupRef<RE::TESGlobal>(override.editorID);

        if (!global) {
            ConfigLog::Get()->warn("Globals override: no Global found with EditorID '{}', ignoring", override.editorID);
            continue;
        }

        global->value = override.value;

        ConfigLog::Get()->info("Globals override: '{}' set to {}", override.editorID, override.value);
    }
}

// Registers every input action derived from the current .ini config: Ability hotkeys plus each Cycle's
// Activate/Cycle keys. Shared between the initial kDataLoaded install and ReloadConfig() below; callers must run
// InputManager::ClearActions() first if this is a re-run (kDataLoaded's first run has nothing to clear).
static void RegisterInputActions() {
    for (const auto& ability : ConfigManager::GetAbilityInputs()) {
        InputManager::RegisterAction(ability.name, ability.keys, ability.doubleTap, ability.allowInMenus,

                                     [ability]() { AbilityManager::Activate(ability); });
    }

    for (const auto& cycle : ConfigManager::GetCycles()) {
        CycleManager::RegisterCycle(cycle);
    }

    for (const auto& cycle : ConfigManager::GetCycles()) {
        // ActivateKeys=: Behavior=Consume -> consumes the current entry; Behavior=Equip/Select -> toggles the cycle
        // on/off. One key pair, behavior already known per cycle.
        if (!cycle.activateKeys.empty()) {
            if (cycle.behavior == CycleBehavior::Consume) {
                InputManager::RegisterAction(cycle.name + "_Activate", cycle.activateKeys, cycle.activateDoubleTap,
                                             false, [name = cycle.name]() { CycleManager::Consume(name); });
            } else {
                InputManager::RegisterAction(cycle.name + "_Activate", cycle.activateKeys, cycle.activateDoubleTap,
                                             false, [name = cycle.name]() { CycleManager::Toggle(name); });
            }
        }

        // All cycles can change the selection
        if (!cycle.cycleKeys.empty()) {
            InputManager::RegisterAction(cycle.name + "_Cycle", cycle.cycleKeys, cycle.cycleDoubleTap, false,
                                         [name = cycle.name]() { CycleManager::Next(name); });
        }
    }

    // Not config-driven (it doesn't come from any *_AWA.ini, only from AWitchersAdventure.ini via SettingsManager),
    // but still registered here (not just once at kDataLoaded) because ReloadConfig() always starts with
    // InputManager::ClearActions(): without re-adding these, the very first edit made from inside the settings menu
    // itself would wipe the keys that drive it (ReloadConfig() runs as part of handling that edit, see
    // AWAUserSettingsUI.cpp's HandleSetGlobal). allowInMenus=true on all of them so they keep working while the menu
    // holds Prisma focus; UserSettingsUI itself no-ops whenever the menu isn't open, so none of this affects normal
    // gameplay.
    //
    // Two separate actions per action+device pair (Keyboard/Controller) since RegisterAction only matches one exact key
    // combo, not "either of these": an action+device with no keys configured (SettingsManager::GetMenuKeys came back
    // empty) is simply not registered.
    auto registerSettingsNav = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                  const char* jsFunction) {
        auto keys = SettingsManager::GetMenuKeys(action, controller);

        if (keys.empty()) {
            return;
        }

        // InputManager only fires this once per press (no native "held" repeat): BeginNavigate polls
        // InputManager::IsKeyDown on this exact key to keep repeating the nav action while it's held, which is why the
        // key itself is captured here (the "last" key in a multi-key combo, same convention InputManager's own
        // double-tap handling uses).
        auto lastKey = keys.back();

        InputManager::RegisterAction(name, keys, SettingsManager::GetMenuDoubleTap(action, controller), true,
                                     [lastKey, jsFunction]() { UserSettingsUI::BeginNavigate(lastKey, jsFunction); });
    };

    auto registerSettingsSingle = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                     std::function<void()> callback) {
        auto keys = SettingsManager::GetMenuKeys(action, controller);

        if (keys.empty()) {
            return;
        }

        InputManager::RegisterAction(name, keys, SettingsManager::GetMenuDoubleTap(action, controller), true,
                                     std::move(callback));
    };

        registerSettingsSingle("OpenSettingsMenu_Keyboard", SettingsManager::MenuAction::Open, false, []() {
        if (!UserSettingsUI::IsOpen() && UIUtils::IsBlockingSkyrimMenuOpen()) return;
        UserSettingsUI::Toggle();
    });
    registerSettingsSingle("OpenSettingsMenu_Controller", SettingsManager::MenuAction::Open, true, []() {
        if (!UserSettingsUI::IsOpen() && UIUtils::IsBlockingSkyrimMenuOpen()) return;
        UserSettingsUI::Toggle();
    });

    registerSettingsNav("SettingsMenuUp_Keyboard", SettingsManager::MenuAction::Up, false, "menuUp");
    registerSettingsNav("SettingsMenuUp_Controller", SettingsManager::MenuAction::Up, true, "menuUp");
    registerSettingsNav("SettingsMenuDown_Keyboard", SettingsManager::MenuAction::Down, false, "menuDown");
    registerSettingsNav("SettingsMenuDown_Controller", SettingsManager::MenuAction::Down, true, "menuDown");
    registerSettingsNav("SettingsMenuLeft_Keyboard", SettingsManager::MenuAction::Left, false, "menuLeft");
    registerSettingsNav("SettingsMenuLeft_Controller", SettingsManager::MenuAction::Left, true, "menuLeft");
    registerSettingsNav("SettingsMenuRight_Keyboard", SettingsManager::MenuAction::Right, false, "menuRight");
    registerSettingsNav("SettingsMenuRight_Controller", SettingsManager::MenuAction::Right, true, "menuRight");

    registerSettingsSingle("SettingsMenuActivate_Keyboard", SettingsManager::MenuAction::Activate, false,
                           []() { UserSettingsUI::Activate(); });
    registerSettingsSingle("SettingsMenuActivate_Controller", SettingsManager::MenuAction::Activate, true,
                           []() { UserSettingsUI::Activate(); });
    registerSettingsSingle("SettingsMenuBack_Keyboard", SettingsManager::MenuAction::Back, false,
                           []() { UserSettingsUI::Back(); });
    registerSettingsSingle("SettingsMenuBack_Controller", SettingsManager::MenuAction::Back, true,
                           []() { UserSettingsUI::Back(); });

    // Skill Menu (perk tree): same pair of lambdas, same logic, just using SettingsManager::GetSkillMenuKeys/
    // GetSkillMenuDoubleTap and SkillMenuUI instead. [SkillMenuKeys] in the .ini.
    auto registerSkillMenuNav = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                   const char* jsFunction) {
        auto keys = SettingsManager::GetSkillMenuKeys(action, controller);
        logger::debug("RegisterInputActions: '{}' -> {} key(s)", name, keys.size());

        if (keys.empty()) {
            return;
        }

        auto lastKey = keys.back();

        InputManager::RegisterAction(name, keys, SettingsManager::GetSkillMenuDoubleTap(action, controller), true,
                                     [lastKey, jsFunction]() { SkillMenuUI::BeginNavigate(lastKey, jsFunction); });
    };

    auto registerSkillMenuSingle = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                      std::function<void()> callback) {
        auto keys = SettingsManager::GetSkillMenuKeys(action, controller);
        logger::debug("RegisterInputActions: '{}' -> {} key(s)", name, keys.size());

        if (keys.empty()) {
            return;
        }

        InputManager::RegisterAction(name, keys, SettingsManager::GetSkillMenuDoubleTap(action, controller), true,
                                     std::move(callback));
    };

        registerSkillMenuSingle("OpenSkillMenu_Keyboard", SettingsManager::MenuAction::Open, false, []() {
        if (!SkillMenuUI::IsOpen() && UIUtils::IsBlockingSkyrimMenuOpen()) return;
        SkillMenuUI::Toggle();
    });
    registerSkillMenuSingle("OpenSkillMenu_Controller", SettingsManager::MenuAction::Open, true, []() {
        if (!SkillMenuUI::IsOpen() && UIUtils::IsBlockingSkyrimMenuOpen()) return;
        SkillMenuUI::Toggle();
    });

    // Up/Down move the cursor inside the grid (nearest node) OR toggle grid<->header (see script.js: menuUp() goes up
    // to the header when nothing is left above in the grid, menuDown() comes back). Left/Right do horizontal
    // nearest-node on the grid, OR switch tree/skill when focus is on the header: all that branching lives in the JS,
    // here it's just the usual relay.
    registerSkillMenuNav("SkillMenuUp_Keyboard", SettingsManager::MenuAction::Up, false, "menuUp");
    registerSkillMenuNav("SkillMenuUp_Controller", SettingsManager::MenuAction::Up, true, "menuUp");
    registerSkillMenuNav("SkillMenuDown_Keyboard", SettingsManager::MenuAction::Down, false, "menuDown");
    registerSkillMenuNav("SkillMenuDown_Controller", SettingsManager::MenuAction::Down, true, "menuDown");
    registerSkillMenuNav("SkillMenuLeft_Keyboard", SettingsManager::MenuAction::Left, false, "menuLeft");
    registerSkillMenuNav("SkillMenuLeft_Controller", SettingsManager::MenuAction::Left, true, "menuLeft");
    registerSkillMenuNav("SkillMenuRight_Keyboard", SettingsManager::MenuAction::Right, false, "menuRight");
    registerSkillMenuNav("SkillMenuRight_Controller", SettingsManager::MenuAction::Right, true, "menuRight");

    registerSkillMenuSingle("SkillMenuActivate_Keyboard", SettingsManager::MenuAction::Activate, false,
                            []() { SkillMenuUI::Activate(); });
    registerSkillMenuSingle("SkillMenuActivate_Controller", SettingsManager::MenuAction::Activate, true,
                            []() { SkillMenuUI::Activate(); });
    registerSkillMenuSingle("SkillMenuBack_Keyboard", SettingsManager::MenuAction::Back, false,
                            []() { SkillMenuUI::Back(); });
    registerSkillMenuSingle("SkillMenuBack_Controller", SettingsManager::MenuAction::Back, true,
                            []() { SkillMenuUI::Back(); });

    // Alchemy Menu (WitcherAlchemy bench): same pair of lambdas as the Skill Menu, but WITHOUT Open (it opens via the
    // forge's Papyrus script, not by key) and not part of the MenuSwitcher (Next/Previous cycle only between Settings
    // and Skills). [AlchemyMenuKeys] in the .ini.
    auto registerAlchemyMenuNav = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                     const char* jsFunction) {
        auto keys = SettingsManager::GetAlchemyMenuKeys(action, controller);

        if (keys.empty()) {
            return;
        }

        auto lastKey = keys.back();

        InputManager::RegisterAction(name, keys, SettingsManager::GetAlchemyMenuDoubleTap(action, controller), true,
                                     [lastKey, jsFunction]() { AlchemyMenuUI::BeginNavigate(lastKey, jsFunction); });
    };

    auto registerAlchemyMenuSingle = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                        std::function<void()> callback) {
        auto keys = SettingsManager::GetAlchemyMenuKeys(action, controller);

        if (keys.empty()) {
            return;
        }

        InputManager::RegisterAction(name, keys, SettingsManager::GetAlchemyMenuDoubleTap(action, controller), true,
                                     std::move(callback));
    };

    registerAlchemyMenuNav("AlchemyMenuUp_Keyboard", SettingsManager::MenuAction::Up, false, "menuUp");
    registerAlchemyMenuNav("AlchemyMenuUp_Controller", SettingsManager::MenuAction::Up, true, "menuUp");
    registerAlchemyMenuNav("AlchemyMenuDown_Keyboard", SettingsManager::MenuAction::Down, false, "menuDown");
    registerAlchemyMenuNav("AlchemyMenuDown_Controller", SettingsManager::MenuAction::Down, true, "menuDown");
    registerAlchemyMenuNav("AlchemyMenuLeft_Keyboard", SettingsManager::MenuAction::Left, false, "menuLeft");
    registerAlchemyMenuNav("AlchemyMenuLeft_Controller", SettingsManager::MenuAction::Left, true, "menuLeft");
    registerAlchemyMenuNav("AlchemyMenuRight_Keyboard", SettingsManager::MenuAction::Right, false, "menuRight");
    registerAlchemyMenuNav("AlchemyMenuRight_Controller", SettingsManager::MenuAction::Right, true, "menuRight");

    registerAlchemyMenuSingle("AlchemyMenuActivate_Keyboard", SettingsManager::MenuAction::Activate, false,
                              []() { AlchemyMenuUI::Activate(); });
    registerAlchemyMenuSingle("AlchemyMenuActivate_Controller", SettingsManager::MenuAction::Activate, true,
                              []() { AlchemyMenuUI::Activate(); });
    registerAlchemyMenuSingle("AlchemyMenuBack_Keyboard", SettingsManager::MenuAction::Back, false,
                              []() { AlchemyMenuUI::Back(); });
    registerAlchemyMenuSingle("AlchemyMenuBack_Controller", SettingsManager::MenuAction::Back, true,
                              []() { AlchemyMenuUI::Back(); });

    // Next/Previous: cycle between the menus registered in the MenuSwitcher (see plugin startup), regardless of which
    // one is open now. [MenuSwitchKeys] in the .ini, no default (see GetMenuSwitchKeys). Single-fire (no "hold to
    // repeat": each tap switches ONE menu).
    //
    auto registerMenuSwitchSingle = [](const char* name, SettingsManager::MenuAction action, bool controller,
                                       std::function<void()> callback) {
        auto keys = SettingsManager::GetMenuSwitchKeys(action, controller);

        if (keys.empty()) {
            return;
        }

        InputManager::RegisterAction(name, keys, SettingsManager::GetMenuSwitchDoubleTap(action, controller), true,
                                     std::move(callback));
    };

    registerMenuSwitchSingle("NextMenu_Keyboard", SettingsManager::MenuAction::Next, false,
                             []() { MenuSwitcher::Next(); });
    registerMenuSwitchSingle("NextMenu_Controller", SettingsManager::MenuAction::Next, true,
                             []() { MenuSwitcher::Next(); });
    registerMenuSwitchSingle("PreviousMenu_Keyboard", SettingsManager::MenuAction::Previous, false,
                             []() { MenuSwitcher::Previous(); });
    registerMenuSwitchSingle("PreviousMenu_Controller", SettingsManager::MenuAction::Previous, true,
                             []() { MenuSwitcher::Previous(); });
}

// Re-reads every *_AWA.ini and rebuilds everything derived from it, without touching anything that must only run
// once per process (engine hooks/event sinks: CombatManager/MagicManager/AlchemyManager/StatusManager/
// DialogueManager::Install(), SchedulerManager::Initialize(), Serialization::Register(), or listener registration
// like the Install()-halves of ValueManager/SkillManager/TriggerManager and UIManager::InstallGameplayListeners():
// those managers' RegisterListener has no "unregister", so calling them again would double-fire every event).
// Mirrors the kDataLoaded sequence below, keeping only the config-derived subset, in the same relative order
// (AbilityManager/PerkManager before SkillManager, etc).
//
// Called by the settings menu's commit (AWAUserSettingsUI.cpp, HandleSetGlobal), queued onto the game's main
// thread, after writing the changed Global(s) to AWAUserSettings.ini.
//
// KNOWN GAPS:
//  - CycleManager::RegisterCycle (like InputManager::RegisterAction) only overwrites by name: a Cycle removed or
//    renamed in the reloaded config leaves its old entry (and whatever equip/persistent state it holds) in
//    CycleManager. InputManager::ClearActions() below solves this for input bindings; CycleManager has no
//    equivalent yet. Fine while every field edited live is a value inside an existing Ability/Skill/Perk/Cycle,
//    never a whole Cycle appearing/disappearing.
//  - ConfigManager::Load() rebuilds its containers in place, and some managers keep pointers into them (ex:
//    Cycle::entries, resolved Trigger entries) that stay stale until their own re-resolve step below. Event
//    listeners are kept away from that window by ReloadGate (AWAReloadGate.h): the fan-outs of CombatManager/
//    MagicManager/AlchemyManager/VanillaMenuManager/DialogueManager are skipped while the reload runs (those events
//    are dropped), and the reload first waits (up to 250 ms) for listeners that were already running. What the gate
//    does NOT cover: UI handlers on the Prisma thread that read config directly (those are queued onto the main
//    thread instead, which is where this runs) and anything else calling into the managers from another thread.
//    The log line at the end of this function reports how long the whole window lasts.
void ReloadConfig() {
    logger::info("Reloading config...");

    const auto reloadStart = std::chrono::steady_clock::now();

    // Event listeners skip their work from here to the end of this function (see AWAReloadGate.h); the constructor
    // also waits for any listener already running on another thread to finish before anything gets rebuilt.
    ReloadGate::Scope reloadGate;

    const auto gateReady = std::chrono::steady_clock::now();

    if (reloadGate.TimedOut()) {
        logger::warn("ReloadConfig: an event listener was still running after 250 ms, reloading anyway");
    }

    InputManager::ClearActions();

    ConfigManager::Load();

    ApplyGlobalOverrides();

    KeywordManager::Apply();

    ImmunityManager::Resolve();

    SensesManager::Resolve();

    DialogueManager::ResolveRules();
    DialogueManager::ApplyResponseSwaps();

    AbilityManager::InstallAbilities();

    MagicManager::RefreshCostOverrides();

    MenuOptionManager::ApplyAllMechanics();

    PerkManager::InstallPerks();

    ValueManager::LoadValues();

    // LoadValues() just re-resolved every HUD Value's layout Globals; push them to the (already built) HUD bars.
    ValueManager::RefreshHUD();

    ConditionsManager::LoadConditions();

    NPCPotionManager::LoadConfig();

    IconManager::Initialize();

    SkillManager::LoadSkills();

    SkinningManager::Load();

    DistributionManager::Load();

    EcosystemManager::ResolveConfig();

    NifManager::ResolveConfig();

    // Rebuilds the perk tree list (SkillMenu::GetTreeList()) from what ConfigManager::Load()/SkillManager::LoadSkills()
    // just resolved: must run after both.
    SkillMenu::Reload();

    TriggerManager::ResolveTriggers();

    ObjectManager::ResolveFormTransforms();

    // Every effect any Trigger/Mechanic references via Function:/Mechanic=UpdateDescription(MagicEffect:...) was just
    // (re-)registered by ResolveTriggers() above (SettingsManager::LoadMenuSettings() isn't re-run here, but its own
    // registrations from kDataLoaded persist in MagicManager's registry, so both origins are covered): refresh them all
    // now so any Global= they display is correct right after a reload, not only the next time each Trigger fires.
    MagicManager::RefreshAllRegisteredDescriptions();

    RegisterInputActions();

    // Events arriving from other threads are dropped for this whole span (see AWAReloadGate.h): this is the number to
    // look at if reloads ever seem to eat gameplay events.
    using Ms = std::chrono::duration<double, std::milli>;

    logger::info("Config reloaded in {:.1f} ms ({:.1f} ms of it waiting for in-flight event listeners)",
                 Ms(std::chrono::steady_clock::now() - reloadStart).count(), Ms(gateReady - reloadStart).count());
}

// =========================
// LOG
// =========================
static void SetupLog() {
    //
    // Needs to run before anything else: sets the LogLevel that the
    // rest of SetupLog will use.
    //
    SettingsManager::Load();

    auto logsFolder = SKSE::log::log_directory();
    if (!logsFolder) SKSE::stl::report_and_fail("SKSE log_directory not provided, logs disabled.");

    auto pluginName = SKSE::PluginDeclaration::GetSingleton()->GetName();
    auto logFilePath = *logsFolder / std::format("{}.log", pluginName);

    auto fileLoggerPtr = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logFilePath.string(), true);
    auto loggerPtr = std::make_shared<spdlog::logger>("log", std::move(fileLoggerPtr));

    spdlog::set_default_logger(std::move(loggerPtr));
    spdlog::set_level(SettingsManager::GetLogLevel());
    spdlog::flush_on(SettingsManager::GetLogLevel());
}

// =========================
// MESSAGES
// =========================
static void MessageHandler(SKSE::MessagingInterface::Message* msg) {
    if (!msg) return;

    switch (msg->type) {
        case SKSE::MessagingInterface::kDataLoaded:
            logger::info("DataLoaded received!");

            AWAUI::UIManager::GetSingleton()->InitializePrisma();

            // Detects the gamepad profile (XInput vs native DirectInput) before
            // registering the input sink, so the very first button press is
            // already normalized correctly.
            GamepadMapper::DetectProfile();

            //
            // Must run before InputManager::Register() -- Register()
            // schedules the OS-focus watchdog task via
            // SchedulerManager::RegisterTask(), and Initialize() below
            // unconditionally clears every registered task. Registering
            // it first and initializing after would silently wipe the
            // watchdog before the scheduler thread ever started.
            //
            SchedulerManager::Initialize();

            InputManager::Register();

            ConfigManager::Load();

                        //
            // Applies [Globals] from AWAUserSettings.ini (if present)
            // before anything that could read one of those Globals --
            // TESDataHandler is already up by kDataLoaded, so
            // LookupByEditorID<TESGlobal> is safe here.
            //
            ApplyGlobalOverrides();

            // Before anything that reads keywords (abilities, perks, values, triggers).
            KeywordManager::Apply();

            LevelScaleManager::Load();

            ImmunityManager::Resolve();

            SensesManager::Resolve();

            DialogueManager::ResolveRules();

            //
            // Parses [SettingsMenuKeys]/[SettingsMenuTitle]/every
            // [MenuOption:] from Data/AWitchersAdventure.ini and hands
            // the resolved option list to MenuOptionManager -- needs
            // logging (unlike the LogLevel-only SettingsManager::Load()
            // called earlier in SetupLog()), so it only runs here.
            // Must happen before RegisterInputActions() below (needs
            // GetMenuKeys()) and before the player could possibly open
            // the menu (needs MenuOptionManager populated).
            //
            SettingsManager::LoadMenuSettings();

            //
            // Needs TESDataHandler (resolves the actual form for each
            // ability), so it runs right after the textual Load() and
            // before anything that depends on AbilityInputConfig::type
            // (IconManager::Initialize() and InstallTriggers() below).
            //
            AbilityManager::InstallAbilities();

            //
            // resolvedCostAV can change on this very reload (an edited .ini,
            // or -- the whole point of this call being here -- a CostAV
            // Global just written by the settings menu flipping which AV
            // wins). Without this, GetAssociatedResource_Hook keeps consulting
            // whatever costOverrides held from the last time this ran (boot,
            // or the previous reload), so a live change here would silently
            // never take effect until the next full game restart.
            //
            MagicManager::RefreshCostOverrides();

            //
            // Same TESDataHandler timing requirement as
            // AbilityManager::InstallAbilities() right above -- must
            // also run before SkillManager::LoadSkills(), which
            // resolves UpdateOnLevelUp=Perk:... references and expects
            // DefaultValue= to already be applied by then (same
            // ordering guarantee AbilityManager gives it for
            // Ability: references).
            //
            PerkManager::InstallPerks();

            ValueManager::LoadValues();

            //
            // Same ordering requirement as ValueManager::LoadValues()
            // right above: needs TESDataHandler and
            // AbilityManager::InstallAbilities() already done
            // (Effect=Ability:X resolves through the ability list).
            //
            ConditionsManager::LoadConditions();

            IconManager::Initialize();

            Serialization::Register();

            CombatManager::Install();

            EcosystemManager::Install();

            SkinningManager::Install();
            DistributionManager::Load();
            EcosystemManager::ResolveConfig();

            // Resolves the [Nif:] sections (Base/Keyword/Globals) and installs the Load3D hook: the hook only runs once
            // (not part of ReloadConfig()).
            NifManager::ResolveConfig();
            NifManager::Install();

            MagicManager::Install();
            AVManager::Install();
            VanillaMenuManager::Install();

            MenuOptionManager::ApplyAllMechanics();

            //
            // Needs CombatManager::Install() already done -- registers a
            // CombatStateEvent listener to start accumulating derived stats
            // (time in combat, how many times entered, etc).
            //
            StatusManager::Install();

            //
            // Needs CombatManager::Install()/SchedulerManager::Initialize()
            // already done (registers a hit listener and/or a 1-second
            // tick task, depending on what the loaded Values actually use).
            //
            ValueManager::Install();

            LevelScaleManager::Install();

            //
            // Needs SchedulerManager::Initialize() already done
            // (registers the 1-second Condition tick) and
            // ConditionsManager::LoadConditions() above.
            //
            ConditionsManager::Install();

            //
            // Doesn't depend on data being loaded (it's a raw function
            // hook), but installed here for consistency with everything
            // else -- ValueManager::Install() running first just means
            // there's something for HandleDrinkPotion to feed once this
            // hook starts firing.
            //
            AlchemyManager::Install();

            //
            // Needs CombatManager::Install()/SchedulerManager::Initialize()
            // already done -- registers a combat-state listener and a tick
            // task (unconditionally; both bail out while the system is
            // disabled in the .ini).
            //
            NPCPotionManager::LoadConfig();

            NPCPotionManager::Install();

            SkillManager::LoadSkills();
            SkinningManager::Load();

            // Registers the TESObjectLoadedEvent sink that applies Level=(N)Perk: to NPCs: only once (not part of
            // ReloadConfig(), unlike SkillMenu::Reload() below; a repeated AddEventSink would duplicate the listener).
            // Also registers the ItemCrafted listener that applies Form:/ChangeTo=, which must come BEFORE
            // SkillManager::Install() right below (that one registers the Skill's own ItemCrafted listener, via
            // XPSource=ItemCrafted): DispatchItemCrafted runs each listener in registration order, so for the item to
            // already come out swapped by the Form BEFORE that craft's XP is granted (and so before any
            // UpdateOnLevelUp= that XP triggers), ObjectManager must register first.
            //
            ObjectManager::Install();

            ObjectManager::ResolveFormTransforms();

            SkillManager::Install();

            AbilityManager::Install();

            SkillMenu::Reload();

            AlchemyMenu::Reload();

            // Registration order = Next/Previous cycling order (see MenuSwitcher): only once, like
            // ObjectManager::Install() above (registering again would just duplicate the entries; not part of
            // ReloadConfig()).
            //
            MenuSwitcher::RegisterMenu("Settings", UserSettingsUI::Toggle, UserSettingsUI::IsOpen);
            MenuSwitcher::RegisterMenu("Skills", SkillMenuUI::Toggle, SkillMenuUI::IsOpen);

            //
            // Needs SkillManager::Install()/ValueManager::Install()
            // already done -- wires the skill LevelUp text and the
            // AWAValue HUD bars to SkillLevelEvent/ValueChangeEvent.
            //
            AWAUI::UIManager::GetSingleton()->InstallGameplayListeners();

            //
            // Creates the Prisma view right away instead of waiting for
            // the first Cycle action -- kPostLoadGame/kNewGame aren't
            // reliable enough to depend on for this, and this same
            // timing (kDataLoaded) already works fine for
            // InitializePrisma() above, so CreateView() should be just
            // as safe here.
            //
            AWAUI::UIManager::GetSingleton()->EnsureViewReady();

            TriggerManager::InstallTriggers();

            //
            // Every effect referenced so far by a Trigger's
            // Function:UpdateDescription(MagicEffect:...) (just
            // registered by InstallTriggers() above) or a Settings-Menu
            // Mechanic=UpdateDescription(...) (registered earlier by
            // SettingsManager::LoadMenuSettings()) gets its description
            // resynced with its Global='s current value right now --
            // otherwise it would stay showing the engine's default
            // (raw, 6-decimal) text until the first time that specific
            // Trigger/Mechanic happens to fire.
            //
            MagicManager::RefreshAllRegisteredDescriptions();

            // See ReloadConfig() above: the settings menu calls it to apply a change live, instead of repeating this
            // whole kDataLoaded sequence.

            DialogueManager::Install();

            AWANotification::NotificationManager::Initialize();

            RegisterInputActions();

            break;

        case SKSE::MessagingInterface::kPostLoadGame:
            logger::info("PostLoadGame received!");

            //
            // Globals are per-save (a slider in the settings menu, or a
            // Rule='s DrinkPotion escalation, etc.) -- after loading a
            // save, whatever description text was last computed could
            // reflect a completely different save's values (or none at
            // all, on the very first load this session). Resync every
            // registered effect now instead of waiting for its Trigger/
            // Mechanic to fire again.
            //
            MagicManager::RefreshAllRegisteredDescriptions();
            PerkManager::InstallPerks();

            // MagicEffectEnd / CounterResetOnEffect only follow effects that started while the plugin was watching:
            // register the ones the loaded save already had running (ex: a Quen cast before saving).
            TriggerManager::RebuildTrackedEffects();

            SensesManager::RestoreAfterLoad();
            DialogueManager::ApplyResponseSwaps();

            break;

        case SKSE::MessagingInterface::kNewGame:
            logger::info("NewGame received!");

            // Without this, a New Game in the same process that already loaded another save (with skills above level 1)
            // keeps that save's totalXP/level: Serialization::Load() never fires here (there's no co-save), so
            // ClearRuntimeState() is the only point that resets the skills to a new-character state before the
            // description refresh right below.
            SkillManager::ClearRuntimeState();

            //
            // Same reasoning as kPostLoadGame above -- a brand new game
            // resets every Global back to its .esp default, so
            // descriptions need the same resync here.
            //
            MagicManager::RefreshAllRegisteredDescriptions();
            PerkManager::InstallPerks();

            SensesManager::RestoreAfterLoad();
            DialogueManager::ApplyResponseSwaps();

            //
            // Serialization::Load() (where this normally happens)
            // never fires on a brand new game -- there's no co-save
            // data yet. kNewGame isn't rock solid, but the fallback if
            // it doesn't fire is graceful: Always-mode Value bars just
            // stay hidden until their first real change, same as
            // before this existed.
            //
            AWAUI::UIManager::GetSingleton()->BeginLoadFadeIn();
            AWAUI::UIManager::GetSingleton()->PrimeAlwaysValueBars();

            break;
    }
}

// =========================
// ENTRY POINT
// =========================
SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SetupLog();

    SKSE::Init(skse);
    SKSE::AllocTrampoline(96);

    // =========================
    // MESSAGING
    // =========================
    auto messaging = SKSE::GetMessagingInterface();
    if (messaging) {
        messaging->RegisterListener(MessageHandler);
    }

    // =========================
    // PAPYRUS
    // =========================
    SKSE::GetPapyrusInterface()->Register(AWAPapyrus::RegisterFuncs);

    logger::info("Plugin loaded");

    return true;
}