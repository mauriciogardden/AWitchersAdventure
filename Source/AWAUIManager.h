#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "AWAConfigManager.h"
#include "PrismaUI_API.h"

namespace AWAUI {

    extern PRISMA_UI_API::IVPrismaUI1* PrismaUI;

    class UIManager {
    public:
        static UIManager* GetSingleton();

        void Initialize();

        // backgroundColor/iconColor/headerColor/textColor are CycleConfig::hudBackgroundColor and
        // friends. Pass empty string_views for any not set in the .ini: the JS side (and CSS var()
        // fallbacks) treat empty as "use the hardcoded default".
        void ShowCycle(std::string_view cycle, const AbilityInputConfig& ability, bool persistent,
                       PersistentDirection direction, std::string_view backgroundColor, std::string_view iconColor,
                       std::string_view headerColor, std::string_view textColor);

        // Called when loading a save, once per active persistent cycle. Builds the UI already in
        // its final form, with no entry animation.
        void RestoreCycle(std::string_view cycle, const AbilityInputConfig& ability, PersistentDirection direction,
                          std::string_view backgroundColor, std::string_view iconColor, std::string_view headerColor,
                          std::string_view textColor);

        void HideCycle();

        // Called on every open/close of ANY game menu. Only shows/hides the HUD visually; the data
        // is untouched.
        void SetHudVisible(bool visible);

        // Called when quitting to the Main Menu, loading a save or starting a new game. Destroys
        // the persistent cycles' state for good.
        void ResetPersistentState();

        // Called from Serialization::Load(), before RestoreEquipment()/RestorePersistentUI():
        // hides the whole HUD for a couple of seconds so anything restored from the save
        // (persistent cycles, Value bars) doesn't pop in over the black loading screen.
        void BeginLoadFadeIn();

        void InitializePrisma();

        // Ensures all 3 Prisma views (Cycle, Skill, Value) exist. Idempotent (each EnsureXView() is
        // a no-op if its view exists), so safe to call from several places. Call at kDataLoaded
        // (kPostLoadGame/kNewGame aren't reliable enough), so Value bars and the LevelUp text work
        // even if the player never touches a Cycle.
        void EnsureViewReady();

        // Shows the LevelUp text (SkillUIConfig::message with "{Skill}"/"{Level}" substituted, and
        // SkillUIConfig::color if set) and plays SkillUIConfig::levelUpSound if configured. Wired to
        // SkillManager's SkillLevelEvent via InstallGameplayListeners(), but callable on its own.
        void ShowLevelUp(std::string_view skillName, std::uint32_t newLevel);

        // Pushes a new fill percentage to valueName's bar (no-op if that Value isn't HUD=true).
        // Wired to ValueManager's ValueChangeEvent via InstallGameplayListeners().
        void UpdateValueBar(std::string_view valueName, float currentValue, float minValue, float maxValue);

        // Shows every HUDPersistenceMode=Always Value's bar right away with the player's actual
        // current value. Unlike normal updates it doesn't wait for a real ValueChangeEvent, so
        // "Always" bars aren't stuck invisible until the first change (which may never come, ex: a
        // Value that never leaves its default). Call once the player's data is available: from
        // Serialization::Load() (after ValueManager::Load()) and, best-effort, from kNewGame in
        // plugin.cpp. No-op if there's no player yet.
        void PrimeAlwaysValueBars();

        // Registers the SkillManager/ValueManager listeners this HUD needs (skill LevelUp text,
        // Value bars). Call at kDataLoaded, after SkillManager::Install()/ValueManager::Install().
        // Runs only once, ever (those managers' RegisterListener has no "unregister", so a second
        // call would double-fire).
        void InstallGameplayListeners();

    private:
        UIManager() = default;

        std::string FormatDisplayName(std::string_view name);

        // Cycle, Skill (LevelUp) and Value bars each have their own Prisma view/HTML page
        // (Data/PrismaUI/views/AWitchersAdventure/Cycles|Skills|Values/). Each Ensure*View() is
        // idempotent (no-op if its view exists) and pushes that view's position/scale (and, for
        // Cycle, any pending updateCycle/restore queue; for Value, the registerValueBar calls) once
        // its onDomReady fires.
        void EnsureCycleView();
        void EnsureSkillView();
        void EnsureValueView();

        // Sends registerValueBar(...) to the Value view for every Value with HUD=true. Called once
        // from EnsureValueView()'s onDomReady callback. Takes the view directly, since the
        // ValueView static isn't assigned yet if this runs synchronously during CreateView().
        void RegisterValueBars(PrismaView view);
    };

}
