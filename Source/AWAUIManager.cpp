#include "AWAUIManager.h"

#include <cctype>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AWAAlchemyMenuUI.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAIconManager.h"
#include "AWASettingsManager.h"
#include "AWASkillManager.h"
#include "AWAUIUtils.h"
#include "AWAUserSettingsUI.h"
#include "AWAValueManager.h"
#include "RE/B/BGSSoundDescriptorForm.h"
#include "RE/B/BSAudioManager.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESForm.h"
#include "SKSE/SKSE.h"

namespace AWAUI {

    PRISMA_UI_API::IVPrismaUI1* PrismaUI = nullptr;

    std::string AbilityTypeToString(AbilityType type);

    // Cycle, Skill (LevelUp) and Value bars each live in their own Prisma view/HTML page
    // (Data/PrismaUI/views/AWitchersAdventure/Cycles|Skills|Values/). Each gets its own handle + "did onDomReady fire
    // yet" flag.
    static PrismaView CycleView = 0;
    static bool CycleReady = false;

    static PrismaView SkillView = 0;
    static bool SkillReady = false;

    static PrismaView ValueView = 0;
    static bool ValueReady = false;

    // Guards the view handles/flags and the Pending* state below: the Prisma onDomReady callbacks run on a different
    // thread from the game callers. Recursive because CreateView() may run its callback synchronously.
    static std::recursive_mutex uiMutex;

    static std::string PendingCycle;
    static std::string PendingAbility;
    static std::string PendingType;
    static std::string PendingIcon;
    static bool PendingPersistent = false;
    static PersistentDirection PendingDirection = PersistentDirection::Up;
    static std::string PendingBackgroundColor;
    static std::string PendingIconColor;
    static std::string PendingHeaderColor;
    static std::string PendingTextColor;

    // Resolved once in InstallGameplayListeners(), from SkillUIConfig::levelUpSound: null if unset or if the EditorID
    // didn't resolve to an actual Sound Descriptor.
    static RE::BGSSoundDescriptorForm* LevelUpSoundDescriptor = nullptr;

    // Message= is free text from the .ini (unlike ability/skill names, which only ever come from form/section names
    // elsewhere in this codebase), so it's the one string here actually likely to contain a '"' or '\' that would
    // break the JS string literal it gets embedded into.
    std::string EscapeForJS(std::string_view text) { return UIUtils::EscapeJsString(text, '"'); }

    // Plays a one-shot UI sound from a Sound Descriptor form.
    void PlayLevelUpSound() {
        if (!LevelUpSoundDescriptor) {
            return;
        }

        RE::BSSoundHandle soundHandle;
        auto* audioManager = RE::BSAudioManager::GetSingleton();

        if (audioManager && audioManager->GetSoundHandle(soundHandle, LevelUpSoundDescriptor)) {
            soundHandle.Play();
        } else {
            SKSE::log::warn("SkillUI: failed to build/play LevelUp sound");
        }
    }

    // There can be several persistent cycles to restore at once when loading a save before the view is ready, hence the
    // queue.
    static std::vector<std::string> PendingRestoreCommands;

    UIManager* UIManager::GetSingleton() {
        static UIManager instance;
        return &instance;
    }

    void UIManager::Initialize() { SKSE::log::info("AWA UI Manager waiting for PrismaUI"); }

    void UIManager::InitializePrisma() {
        PrismaUI = static_cast<PRISMA_UI_API::IVPrismaUI1*>(
            PRISMA_UI_API::RequestPluginAPI(PRISMA_UI_API::InterfaceVersion::V1));

        if (!PrismaUI) {
            SKSE::log::error("Failed to initialize PrismaUI API");

            return;
        }

        SKSE::log::info("PrismaUI API initialized successfully");
    }

    void UIManager::EnsureCycleView() {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            return;
        }

        if (CycleView) {
            return;
        }

        SKSE::log::info("Creating Cycle Prisma View");

        CycleView = PrismaUI->CreateView(
            "AWitchersAdventure/Cycles/index.html",

            [](PrismaView view) {
                SKSE::log::debug("Cycle View loaded");

                std::lock_guard lock(uiMutex);

                CycleReady = true;

                auto& ui = SettingsManager::GetCycleUIConfig();

                float posX = ConfigUtils::GetNumericValue(ui.positionX);
                float posY = ConfigUtils::GetNumericValue(ui.positionY);
                float scale = ConfigUtils::GetNumericValue(ui.scale);

                SKSE::log::info("Cycle UI Position loaded: X={} Y={} Scale={}", posX, posY, scale);

                auto jsPosition = std::format("setWidgetPosition({}, {})", posX, posY);

                PrismaUI->Invoke(view, jsPosition.c_str());

                auto jsScale = std::format("setWidgetScale({})", scale);

                PrismaUI->Invoke(view, jsScale.c_str());

                if (!PendingAbility.empty()) {
                    auto jsCommand = std::format(
                        "updateCycle(\"{}\",\"{}\",\"{}\",\"{}\",{},\"{}\",\"{}\",\"{}\",\"{}\",\"{}\")", PendingCycle,
                        PendingAbility, PendingType, PendingIcon, PendingPersistent ? "true" : "false",
                        PendingDirection == PersistentDirection::Up ? "up" : "down",
                        EscapeForJS(PendingBackgroundColor), EscapeForJS(PendingIconColor),
                        EscapeForJS(PendingHeaderColor), EscapeForJS(PendingTextColor));

                    SKSE::log::debug("JS: {}", jsCommand);

                    PrismaUI->Invoke(view, jsCommand.c_str());

                    PendingCycle.clear();
                    PendingAbility.clear();
                    PendingType.clear();
                    PendingIcon.clear();
                    PendingBackgroundColor.clear();
                    PendingIconColor.clear();
                    PendingHeaderColor.clear();
                    PendingTextColor.clear();
                }

                for (const auto& restoreCommand : PendingRestoreCommands) {
                    SKSE::log::debug("JS (restore): {}", restoreCommand);

                    PrismaUI->Invoke(view, restoreCommand.c_str());
                }

                PendingRestoreCommands.clear();
            });

        SKSE::log::debug("Cycle CreateView finished");
    }

    void UIManager::EnsureSkillView() {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            return;
        }

        if (SkillView) {
            return;
        }

        SKSE::log::info("Creating Skill Prisma View");

        SkillView = PrismaUI->CreateView(
            "AWitchersAdventure/Skills/index.html",

            [](PrismaView view) {
                SKSE::log::debug("Skill View loaded");

                std::lock_guard lock(uiMutex);

                SkillReady = true;

                auto& skillUI = SettingsManager::GetSkillUIConfig();

                auto jsPosition =
                    std::format("setLevelUpPosition({}, {})", ConfigUtils::GetNumericValue(skillUI.positionX),
                                ConfigUtils::GetNumericValue(skillUI.positionY));

                PrismaUI->Invoke(view, jsPosition.c_str());

                auto jsScale = std::format("setLevelUpScale({})", ConfigUtils::GetNumericValue(skillUI.scale));

                PrismaUI->Invoke(view, jsScale.c_str());
            });

        SKSE::log::debug("Skill CreateView finished");
    }

    void UIManager::EnsureValueView() {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            return;
        }

        if (ValueView) {
            return;
        }

        SKSE::log::info("Creating Value Prisma View");

        ValueView = PrismaUI->CreateView("AWitchersAdventure/Values/index.html",

                                         [](PrismaView view) {
                                             SKSE::log::debug("Value View loaded");

                                             std::lock_guard lock(uiMutex);

                                             ValueReady = true;

                                             UIManager::GetSingleton()->RegisterValueBars(view);
                                         });

        SKSE::log::debug("Value CreateView finished");
    }

    void UIManager::ShowCycle(std::string_view cycle, const AbilityInputConfig& ability, bool persistent,
                              PersistentDirection direction, std::string_view backgroundColor,
                              std::string_view iconColor, std::string_view headerColor, std::string_view textColor) {
        SKSE::log::debug("ShowCycle called");

        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            SKSE::log::error("PrismaUI null");
            return;
        }

        EnsureCycleView();

        auto formattedCycle = FormatDisplayName(cycle);
        auto formattedEntry = FormatDisplayName(ability.displayName);

        PendingIcon = IconManager::ResolveIcon(FormUtils::ResolveForm(ability), ability);

        PendingCycle = formattedCycle;
        PendingAbility = formattedEntry;
        PendingType = AbilityTypeToString(ability.type);
        PendingPersistent = persistent;
        PendingDirection = direction;
        PendingBackgroundColor = backgroundColor;
        PendingIconColor = iconColor;
        PendingHeaderColor = headerColor;
        PendingTextColor = textColor;

        if (!CycleReady) {
            SKSE::log::debug("Cycle UI not ready. Waiting.");

            return;
        }

        auto jsCommand =
            std::format("updateCycle(\"{}\",\"{}\",\"{}\",\"{}\",{},\"{}\",\"{}\",\"{}\",\"{}\",\"{}\")",
                        formattedCycle, formattedEntry, PendingType, PendingIcon, PendingPersistent ? "true" : "false",
                        PendingDirection == PersistentDirection::Up ? "up" : "down", EscapeForJS(backgroundColor),
                        EscapeForJS(iconColor), EscapeForJS(headerColor), EscapeForJS(textColor));

        SKSE::log::debug("JS: {}", jsCommand);

        PrismaUI->Invoke(CycleView, jsCommand.c_str());
    }

    void UIManager::RestoreCycle(std::string_view cycle, const AbilityInputConfig& ability,
                                 PersistentDirection direction, std::string_view backgroundColor,
                                 std::string_view iconColor, std::string_view headerColor, std::string_view textColor) {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            SKSE::log::error("PrismaUI null");
            return;
        }

        EnsureCycleView();

        auto formattedCycle = FormatDisplayName(cycle);
        auto formattedEntry = FormatDisplayName(ability.displayName);
        auto icon = IconManager::ResolveIcon(FormUtils::ResolveForm(ability), ability);
        auto type = AbilityTypeToString(ability.type);

        auto jsCommand = std::format(
            "restorePersistentCycle(\"{}\",\"{}\",\"{}\",\"{}\",\"{}\",\"{}\",\"{}\",\"{}\",\"{}\")", formattedCycle,
            formattedEntry, type, icon, direction == PersistentDirection::Up ? "up" : "down",
            EscapeForJS(backgroundColor), EscapeForJS(iconColor), EscapeForJS(headerColor), EscapeForJS(textColor));

        if (!CycleReady) {
            SKSE::log::info("Cycle UI not ready. Queuing restore for '{}'.", formattedCycle);

            PendingRestoreCommands.push_back(jsCommand);

            return;
        }

        SKSE::log::debug("JS: {}", jsCommand);

        PrismaUI->Invoke(CycleView, jsCommand.c_str());
    }

    void UIManager::HideCycle() {
        // Hiding visually is the same as hiding because of a menu.
        SetHudVisible(false);
    }

    void UIManager::SetHudVisible(bool visible) {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            return;
        }

        auto jsCommand = std::format("setHudVisible({})", visible ? "true" : "false");

        if (CycleReady && CycleView) {
            PrismaUI->Invoke(CycleView, jsCommand.c_str());
        }

        if (SkillReady && SkillView) {
            PrismaUI->Invoke(SkillView, jsCommand.c_str());
        }

        if (ValueReady && ValueView) {
            PrismaUI->Invoke(ValueView, jsCommand.c_str());
        }
    }

    void UIManager::ResetPersistentState() {
        // Doesn't make sense to reapply a pending updateCycle after a reset (ex: the view only became ready after the
        // load).
        {
            std::lock_guard lock(uiMutex);

            PendingCycle.clear();
            PendingAbility.clear();
            PendingType.clear();
            PendingIcon.clear();
            PendingPersistent = false;
            PendingBackgroundColor.clear();
            PendingIconColor.clear();
            PendingHeaderColor.clear();
            PendingTextColor.clear();
        }

        if (!PrismaUI) {
            return;
        }

        if (CycleReady && CycleView) {
            PrismaUI->Invoke(CycleView, "resetPersistentState()");
        }

        // Value bars aren't part of the persistent-cycles state, but they're player-actor-keyed the same way, and
        // ValueManager's own ClearRuntimeState() (also called on Revert) resets every actor back to defaultValue
        // server-side without dispatching a ValueChangeEvent for it, so the client-side fills need an explicit nudge
        // here or they'd keep showing stale numbers.
        if (ValueReady && ValueView) {
            PrismaUI->Invoke(ValueView, "resetValueBars()");
        }
    }

    void UIManager::BeginLoadFadeIn() {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            return;
        }

        if (CycleReady && CycleView) {
            PrismaUI->Invoke(CycleView, "beginLoadFadeIn()");
        }

        if (SkillReady && SkillView) {
            PrismaUI->Invoke(SkillView, "beginLoadFadeIn()");
        }

        if (ValueReady && ValueView) {
            PrismaUI->Invoke(ValueView, "beginLoadFadeIn()");
        }
    }

    std::string UIManager::FormatDisplayName(std::string_view name) {
        std::string result;

        for (std::size_t i = 0; i < name.size(); i++) {
            char c = name[i];

            bool addSpace = false;

            if (i > 0) {
                char prev = name[i - 1];

                bool prevLower = std::islower(static_cast<unsigned char>(prev));

                bool currentUpper = std::isupper(static_cast<unsigned char>(c));

                bool prevLetter = std::isalpha(static_cast<unsigned char>(prev));

                bool currentDigit = std::isdigit(static_cast<unsigned char>(c));

                bool prevDigit = std::isdigit(static_cast<unsigned char>(prev));

                //
                // lowercase -> Uppercase
                // DaedricSword
                //        ^
                //
                if (prevLower && currentUpper) {
                    addSpace = true;
                }

                //
                // Letter -> Number
                // Fireball03
                //        ^
                //
                if (prevLetter && currentDigit) {
                    addSpace = true;
                }

                //
                // Number -> Letter
                // Potion01Healing
                //         ^
                //
                if (prevDigit && std::isalpha(static_cast<unsigned char>(c))) {
                    addSpace = true;
                }

                //
                // Acronym -> Normal word
                // MCMSettings
                //    ^
                //
                if (i > 1) {
                    char prevPrev = name[i - 2];

                    bool prevPrevUpper = std::isupper(static_cast<unsigned char>(prevPrev));

                    if (prevPrevUpper && currentUpper) {
                        if (i + 1 < name.size()) {
                            char next = name[i + 1];

                            if (std::islower(static_cast<unsigned char>(next))) {
                                addSpace = true;
                            }
                        }
                    }
                }
            }

            if (addSpace) {
                result += ' ';
            }

            result += c;
        }

        return result;
    }

    void UIManager::EnsureViewReady() {
        EnsureCycleView();
        EnsureSkillView();
        EnsureValueView();
    }

    void UIManager::ShowLevelUp(std::string_view skillName, std::uint32_t newLevel) {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI) {
            SKSE::log::error("PrismaUI null");
            return;
        }

        EnsureSkillView();

        // DisplayName= (if configured in [Skill:]) takes priority over the raw section name formatted automatically: it
        // exists for the same reason as DisplayName= everywhere else in the system (so the .ini author doesn't have to
        // duplicate a readable name).
        std::string resolvedName;

        for (const auto& skill : ConfigManager::GetSkills()) {
            if (skill.name == skillName) {
                resolvedName = skill.displayName;
                break;
            }
        }

        auto formattedSkill = resolvedName.empty() ? FormatDisplayName(skillName) : resolvedName;

        const auto& skillUI = SettingsManager::GetSkillUIConfig();

        std::string message = skillUI.message;

        // Only two placeholders today ({Skill}/{Level}): a simple find-and-replace-all is enough, no need for a real
        // template engine.
        for (const auto& [placeholder, replacement] :
             {std::pair<std::string_view, std::string>{"{Skill}", formattedSkill},
              std::pair<std::string_view, std::string>{"{Level}", std::to_string(newLevel)}}) {
            std::size_t pos = 0;

            while ((pos = message.find(placeholder, pos)) != std::string::npos) {
                message.replace(pos, placeholder.size(), replacement);
                pos += replacement.size();
            }
        }

        if (!SkillReady) {
            SKSE::log::warn("Skill UI not ready yet, dropping LevelUp message for '{}' (level {})", formattedSkill,
                            newLevel);
        } else {
            auto jsCommand =
                std::format("showLevelUp(\"{}\",\"{}\")", EscapeForJS(message), EscapeForJS(skillUI.color));

            SKSE::log::debug("JS: {}", jsCommand);

            PrismaUI->Invoke(SkillView, jsCommand.c_str());
        }

        if (!UserSettingsUI::IsOpen() && !AlchemyMenuUI::IsOpen()) {
            PlayLevelUpSound();
        }
    }

    void UIManager::UpdateValueBar(std::string_view valueName, float currentValue, float minValue, float maxValue) {
        std::lock_guard lock(uiMutex);

        if (!PrismaUI || !ValueReady || !ValueView) {
            return;
        }

        bool isHUDValue = false;

        for (const auto& hudValue : ValueManager::GetHUDValues()) {
            if (hudValue.name == valueName) {
                isHUDValue = true;
                break;
            }
        }

        if (!isHUDValue) {
            return;
        }

        auto jsCommand = std::format("updateValueBar(\"{}\",{},{},{})", valueName, currentValue, minValue, maxValue);

        PrismaUI->Invoke(ValueView, jsCommand.c_str());
    }

    void UIManager::PrimeAlwaysValueBars() {
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return;
        }

        for (const auto& hudValue : ValueManager::GetHUDValues()) {
            if (hudValue.persistenceMode != "always") {
                continue;
            }

            auto currentValue = ValueManager::GetValue(player, hudValue.name);

            // Goes through the same UpdateValueBar() as a real ValueChangeEvent would: "always" mode there already
            // shows unconditionally on any update, so this reveals it immediately without needing an actual change.
            UpdateValueBar(hudValue.name, currentValue, hudValue.minValue, hudValue.maxValue);
        }
    }

    void UIManager::RegisterValueBars(PrismaView view) {
        if (!PrismaUI) {
            return;
        }

        for (const auto& hudValue : ValueManager::GetHUDValues()) {
            auto jsCommand = std::format(
                "registerValueBar(\"{}\",\"{}\",\"{}\",\"{}\",{},{},{},\"{}\",{},{},{},\"{}\",\"{}\",\"{}\",{},{},{},"
                "\"{}\",\"{}\")",
                hudValue.name, EscapeForJS(hudValue.hudName), EscapeForJS(hudValue.hudValueColor), hudValue.iconPath,
                hudValue.minValue, hudValue.maxValue, hudValue.defaultValue, hudValue.persistenceMode,
                hudValue.positionX, hudValue.positionY, hudValue.scale, hudValue.iconMode,
                EscapeForJS(hudValue.hudBackgroundColor), EscapeForJS(hudValue.hudIconColor),
                hudValue.hasGlow ? "true" : "false", hudValue.glowMin, hudValue.glowMax,
                EscapeForJS(hudValue.glowColor), hudValue.direction);

            SKSE::log::debug("JS: {}", jsCommand);

            PrismaUI->Invoke(view, jsCommand.c_str());
        }
    }

    void UIManager::InstallGameplayListeners() {
        static bool installed = false;

        if (installed) {
            SKSE::log::warn("UIManager gameplay listeners already installed!");
            return;
        }

        installed = true;

        SkillManager::RegisterListener([](const SkillManager::SkillLevelEvent& event) {
            // SkillLevelEvent stays direction-agnostic (see its own comment), but a LevelUp notification only makes
            // sense on an actual increase.
            if (event.newLevel <= event.oldLevel) {
                return;
            }

            UIManager::GetSingleton()->ShowLevelUp(event.skillName, event.newLevel);
        });

        ValueManager::RegisterListener([](const ValueManager::ValueChangeEvent& event) {
            auto* player = RE::PlayerCharacter::GetSingleton();

            // Bars are player-only: ValueManager tracks NPCs too (ex: PersistentNPCsList=-style features elsewhere),
            // but there's no HUD to show an NPC's value on.
            if (!player || event.actor != player) {
                return;
            }

            float minValue = 0.0f;
            float maxValue = 0.0f;

            for (const auto& hudValue : ValueManager::GetHUDValues()) {
                if (hudValue.name == event.valueName) {
                    minValue = hudValue.minValue;
                    maxValue = hudValue.maxValue;
                    break;
                }
            }

            UIManager::GetSingleton()->UpdateValueBar(event.valueName, event.newValue, minValue, maxValue);
        });

        // HUDPersistenceMode=/HUDIconMode=/HUDDirection=/HUDPosition*=/HUDScale= can be Globals the Settings Menu
        // writes live: ValueManager::RefreshHUD() notices the change and this pushes the new layout to the bar.
        ValueManager::RegisterHUDListener([](const ValueManager::ValueHUDInfo& hud) {
            if (!PrismaUI || !ValueReady || !ValueView) {
                return;
            }

            auto jsCommand = std::format("updateValueBarLayout(\"{}\",\"{}\",{},{},{},\"{}\",\"{}\",{},{},{})",
                                         hud.name, hud.persistenceMode, hud.positionX, hud.positionY, hud.scale,
                                         hud.iconMode, hud.direction, hud.minValue, hud.maxValue, hud.defaultValue);

            PrismaUI->Invoke(ValueView, jsCommand.c_str());

            // "Always" bars show unconditionally on any update; reveal it now instead of waiting for a value change.
            auto* player = RE::PlayerCharacter::GetSingleton();

            if (hud.persistenceMode == "always" && player) {
                UIManager::GetSingleton()->UpdateValueBar(hud.name, ValueManager::GetValue(player, hud.name),
                                                          hud.minValue, hud.maxValue);
            }
        });

        const auto& skillUI = SettingsManager::GetSkillUIConfig();

        // LevelUpSound= is a single "Sound:EditorID" or "Sound:Plugin.esp|0xFORMID" (already stripped of the "Sound:"
        // by SettingsManager): FormUtils::LookupRef resolves both.
        if (!skillUI.levelUpSound.empty()) {
            LevelUpSoundDescriptor = FormUtils::LookupRef<RE::BGSSoundDescriptorForm>(skillUI.levelUpSound);

            if (!LevelUpSoundDescriptor) {
                ConfigLog::Get()->warn("SkillUI: could not resolve LevelUpSound '{}'", skillUI.levelUpSound);
            }
        }

        // PositionX=/PositionY=/Scale= (both CycleUI and SkillUI) are each a NumericValue (literal or Global:Name):
        // resolve the Global once here, same timing as everything else at kDataLoaded. The onDomReady callbacks of
        // EnsureCycleView()/EnsureSkillView() read them back with ConfigUtils::GetNumericValue on every view creation
        // (which itself only happens once: each Ensure*View() is idempotent).
        auto& cycleUI = SettingsManager::GetMutableCycleUIConfig();

        ConfigUtils::ResolveNumericValue(cycleUI.positionX);
        ConfigUtils::ResolveNumericValue(cycleUI.positionY);
        ConfigUtils::ResolveNumericValue(cycleUI.scale);

        auto& mutableSkillUI = SettingsManager::GetMutableSkillUIConfig();

        ConfigUtils::ResolveNumericValue(mutableSkillUI.positionX);
        ConfigUtils::ResolveNumericValue(mutableSkillUI.positionY);
        ConfigUtils::ResolveNumericValue(mutableSkillUI.scale);

        SKSE::log::info("UI gameplay listeners installed");
    }

    std::string AbilityTypeToString(AbilityType type) {
        switch (type) {
            case AbilityType::Spell:
                return "magic";

            case AbilityType::Weapon:
                return "weapon";

            case AbilityType::Potion:
                return "potion";

            case AbilityType::Poison:
                return "poison";

            case AbilityType::Shout:
                return "shout";

            default:
                return "unknown";
        }
    }

}