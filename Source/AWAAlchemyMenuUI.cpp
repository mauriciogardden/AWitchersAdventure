#include "AWAAlchemyMenuUI.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "AWAAlchemyMenu.h"
#include "AWAConfigLog.h"
#include "AWAInputManager.h"
#include "AWASchedulerManager.h"
#include "AWASettingsManager.h"
#include "AWAUIManager.h"
#include "AWAUIUtils.h"
#include "RE/B/BGSSoundDescriptorForm.h"
#include "RE/B/BSAudioManager.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESForm.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Menu state. The Prisma JS listeners, the input callbacks and the Scheduler tick may run on different
    // threads, so the flags the others read are atomic.
    std::atomic<PrismaView> AlchemyView = 0;
    std::atomic<bool> ListenersRegistered = false;
    std::atomic<bool> MenuOpen = false;
    std::atomic<bool> ViewReady = false;

    // Same auto-repeat mechanism (and constants) as SkillMenuUI/UserSettingsUI: see UserSettingsUI::BeginNavigate
    // for the full reasoning. The repeat state is shared by the input callback and the Scheduler tick, so it is
    // guarded by repeatMutex.
    std::mutex repeatMutex;
    SchedulerManager::TaskID repeatTask = 0;
    std::uint32_t repeatKey = 0;
    std::string repeatJsFunction;
    std::chrono::steady_clock::time_point repeatKeyDownTime;

    constexpr auto REPEAT_INTERVAL = std::chrono::milliseconds(120);
    constexpr auto REPEAT_INITIAL_DELAY = std::chrono::milliseconds(500);

    void CallJs(const std::string& jsCall) {
        if (!MenuOpen || !AlchemyView || !AWAUI::PrismaUI) {
            return;
        }

        AWAUI::PrismaUI->Invoke(AlchemyView, jsCall.c_str());
    }

    // Resolved once (see ResolveSounds, called from EnsureView's onDomReady, guarded by the same
    // ListenersRegistered). Null if [AlchemyMenuSound] (or, for Navigate, [UISound], shared with other menus, see
    // AWASettingsManager) didn't configure that sound, or the FormID didn't resolve to a real Sound Descriptor.
    RE::BGSSoundDescriptorForm* NavigateSoundDescriptor = nullptr;
    RE::BGSSoundDescriptorForm* FastCraftSoundDescriptor = nullptr;
    RE::BGSSoundDescriptorForm* CraftSuccessSoundDescriptor = nullptr;
    RE::BGSSoundDescriptorForm* KeyRevealSoundDescriptor = nullptr;
    RE::BGSSoundDescriptorForm* KeyRightSoundDescriptor = nullptr;
    RE::BGSSoundDescriptorForm* KeyWrongSoundDescriptor = nullptr;

    // Always FormID + PluginName (EditorID support was removed, see SettingsManager::SoundReference).
    RE::BGSSoundDescriptorForm* ResolveSound(const SettingsManager::SoundReference& ref, const char* label) {
        if (ref.formID != 0) {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();
            auto* form = dataHandler ? dataHandler->LookupForm(ref.formID, ref.pluginName) : nullptr;
            auto* descriptor = form ? form->As<RE::BGSSoundDescriptorForm>() : nullptr;

            if (!descriptor) {
                ConfigLog::Get()->warn("AlchemyMenuUI: could not resolve {} SoundFormID '{:08X}' from '{}'", label,
                                       ref.formID, ref.pluginName);
            }

            return descriptor;
        }

        return nullptr;
    }

    void ResolveSounds() {
        NavigateSoundDescriptor = ResolveSound(SettingsManager::GetUINavigateSound(), "Navigate");
        FastCraftSoundDescriptor = ResolveSound(SettingsManager::GetAlchemyMenuFastCraftSound(), "FastCraft");
        CraftSuccessSoundDescriptor = ResolveSound(SettingsManager::GetAlchemyMenuCraftSuccessSound(), "CraftSuccess");
        KeyRevealSoundDescriptor = ResolveSound(SettingsManager::GetAlchemyMenuKeyRevealSound(), "KeyReveal");
        KeyRightSoundDescriptor = ResolveSound(SettingsManager::GetAlchemyMenuKeyRightSound(), "KeyRight");
        KeyWrongSoundDescriptor = ResolveSound(SettingsManager::GetAlchemyMenuKeyWrongSound(), "KeyWrong");
    }

    // Same technique as AWAUIManager::PlayLevelUpSound(): silent no-op if descriptor is null (sound not configured
    // or not resolved).
    void PlaySoundDescriptor(RE::BGSSoundDescriptorForm* descriptor) {
        if (!descriptor) {
            return;
        }

        RE::BSSoundHandle soundHandle;
        auto* audioManager = RE::BSAudioManager::GetSingleton();

        if (audioManager && audioManager->GetSoundHandle(soundHandle, descriptor)) {
            soundHandle.Play();
        } else {
            logger::warn("AlchemyMenuUI: failed to build/play sound");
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

    // Sends the title + every configurable [AlchemyMenuText] text (see AWASettingsManager) at once, when the view is
    // created: the JS keeps them in globals and reuses them on every render (see setAlchemyMenuText in script.js).
    // {index}/{count} inside recipeVariantLabel are left for the JS to substitute (see renderVariantIndicator), not
    // resolved here.
    void SendMenuText(PrismaView view) {
        auto js =
            std::format("setAlchemyMenuText('{}','{}','{}','{}','{}','{}','{}','{}','{}','{}','{}','{}','{}','{}')",
                        EscapeJsString(SettingsManager::GetAlchemyMenuDisplayName()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuIngredientsMissingLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuAllIngredientsPresentLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuCraftButtonLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuFastCraftButtonLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuRecipeVariantLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuKeysequenceTitle()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuKeysequenceHint()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuKeysequenceMemorizeStatus()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuKeysequenceInputStatus()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuSuccessLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuFailLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuPartialLabel()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuEffectsTitle()));

        AWAUI::PrismaUI->Invoke(view, js.c_str());

        // craftHint/fastCraftHint (see GetAlchemyMenuCraftHint/GetAlchemyMenuFastCraftHint) go in a second Invoke so
        // setAlchemyMenuText doesn't overflow its positional fields: setAlchemyCraftHints() only sets those two
        // variables, touching nothing else.
        auto hintsJs =
            std::format("setAlchemyCraftHints('{}','{}')", EscapeJsString(SettingsManager::GetAlchemyMenuCraftHint()),
                        EscapeJsString(SettingsManager::GetAlchemyMenuFastCraftHint()));

        AWAUI::PrismaUI->Invoke(view, hintsJs.c_str());
    }

    // Sends [AlchemyMinigame] KeyRevealIntervalSeconds=/CountdownIntervalSeconds=/CraftResultDelaySeconds=/
    // MinKeySequenceSquares=/CountdownCount= (see AWASettingsManager) when the view is created AND every time the
    // menu opens, so a Global: value changed in game (ex: via a [MenuOption:]) is picked up on the next opening.
    void SendMinigameConfig(PrismaView view) {
        SettingsManager::ResolveAlchemyMinigameValues();

        auto js = std::format("setAlchemyMinigameConfig({},{},{},{},{})",
                              SettingsManager::GetAlchemyMinigameKeyRevealIntervalSeconds(),
                              SettingsManager::GetAlchemyMinigameCountdownIntervalSeconds(),
                              SettingsManager::GetAlchemyMinigameCraftResultDelaySeconds(),
                              SettingsManager::GetAlchemyMinigameMinKeysequenceSquares(),
                              SettingsManager::GetAlchemyMinigameCountdownCount());

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // Sends [AlchemyMinigame] BackgroundImage=/SymbolsImage=/CirclesMaskImage=/LinesMaskImage= (see
    // AWASettingsManager) once, when the view is created; see setAlchemyMinigameKeysequenceImages in script.js.
    void SendMinigameKeysequenceImages(PrismaView view) {
        auto js = std::format("setAlchemyMinigameKeysequenceImages('{}','{}','{}','{}')",
                              EscapeJsString(SettingsManager::GetAlchemyMinigameKeysequenceBackgroundImage()),
                              EscapeJsString(SettingsManager::GetAlchemyMinigameKeysequenceSymbolsImage()),
                              EscapeJsString(SettingsManager::GetAlchemyMinigameKeysequenceCirclesMaskImage()),
                              EscapeJsString(SettingsManager::GetAlchemyMinigameKeysequenceLinesMaskImage()));

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // Builds the categories WITH their recipes embedded (see AlchemyMenu::CategoryData): the JS decides how to
    // flatten that into a navigable/collapsible list (see renderList() in script.js).
    //
    // resetSelection=true (default, used when the menu OPENS) calls buildAlchemyMenu() in the JS, which always goes
    // back to the first category/recipe. resetSelection=false (used after a craft, see HandleCraftRecipe) calls
    // updateAlchemyMenuCategories() instead, which only updates each recipe's present/missing status in both lists
    // WITHOUT touching the selected category/recipe, so the player stays on the same recipe after crafting and can
    // press Craft/Fast Craft again right away.
    void SendCategories(PrismaView view, bool resetSelection = true) {
        std::string categoriesJs = "[";
        bool firstCategory = true;

        for (const auto& category : AlchemyMenu::GetCategories()) {
            if (!firstCategory) {
                categoriesJs += ",";
            }

            firstCategory = false;

            std::string recipesJs = "[";
            bool firstRecipe = true;

            for (const auto& recipe : category.recipes) {
                if (!firstRecipe) {
                    recipesJs += ",";
                }

                firstRecipe = false;

                recipesJs +=
                    std::format("{{formID:{},displayName:'{}',present:{}}}", recipe.formID,
                                EscapeJsString(recipe.displayName), recipe.allIngredientsPresent ? "true" : "false");
            }

            recipesJs += "]";

            categoriesJs +=
                std::format("{{displayName:'{}',minigameName:'{}',recipes:{}}}", EscapeJsString(category.displayName),
                            EscapeJsString(category.minigameName), recipesJs);
        }

        categoriesJs += "]";

        auto js =
            std::format("{}({})", resetSelection ? "buildAlchemyMenu" : "updateAlchemyMenuCategories", categoriesJs);

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    // variantIndex = -1 (default) lets AlchemyMenu::BuildRecipeData choose automatically: used when selecting a NEW
    // recipe in the list (HandleSelectRecipe). A value >= 0 forces that specific variant: used by the
    // variant-switch arrow (HandleSelectVariant).
    void SendRecipeData(PrismaView view, RE::FormID formID, int variantIndex = -1) {
        auto data = AlchemyMenu::BuildRecipeData(formID, variantIndex);

        std::string ingredientsJs = "[";
        bool first = true;

        for (const auto& ingredient : data.ingredients) {
            if (!first) {
                ingredientsJs += ",";
            }

            first = false;

            ingredientsJs +=
                std::format("{{name:'{}',icon:'{}',required:{},has:{}}}", EscapeJsString(ingredient.displayName),
                            EscapeJsString(ingredient.iconPath), ingredient.requiredCount, ingredient.playerHasCount);
        }

        ingredientsJs += "]";

        std::string effectsJs = "[";
        bool firstEffect = true;

        for (const auto& effect : data.effects) {
            if (!firstEffect) {
                effectsJs += ",";
            }

            firstEffect = false;

            effectsJs += std::format("{{name:'{}',description:'{}',icon:'{}'}}", EscapeJsString(effect.name),
                                     EscapeJsString(effect.description), EscapeJsString(effect.iconPath));
        }

        effectsJs += "]";

        auto js = std::format("loadRecipeData({},'{}','{}','{}',{},{},{},{},{},{})", data.formID,
                              EscapeJsString(data.displayName), EscapeJsString(data.iconPath),
                              EscapeJsString(data.description), data.createdObjectCount, ingredientsJs, effectsJs,
                              data.variantIndex, data.variantCount, data.alreadyCrafted ? "true" : "false");

        AWAUI::PrismaUI->Invoke(view, js.c_str());
    }

    void HandleSelectRecipe(const char* argument) {
        if (!argument || !AlchemyView) {
            return;
        }

        RE::FormID formID = static_cast<RE::FormID>(std::strtoul(argument, nullptr, 10));

        SendRecipeData(AlchemyView, formID);
    }

    // Generic split on '|', reused by selectVariant, craftRecipe and prepareCraft (each validates the number of
    // parts that makes sense for itself).
    std::vector<std::string> SplitPipeArgs(const std::string& message) {
        std::vector<std::string> parts;
        std::size_t start = 0;

        while (true) {
            auto pos = message.find('|', start);

            if (pos == std::string::npos) {
                parts.push_back(message.substr(start));
                break;
            }

            parts.push_back(message.substr(start, pos - start));
            start = pos + 1;
        }

        return parts;
    }

    // "selectVariant": argument "<formID>|<variantIndex>", same separator as HandleUnlockPerk in SkillMenuUI. Fired by
    // the variant-switch arrow (mouse) or by Left/Right when a recipe with variantCount>1 is selected (see script.js).
    void HandleSelectVariant(const char* argument) {
        if (!argument || !AlchemyView) {
            return;
        }

        std::string message(argument);
        auto separator = message.find('|');

        if (separator == std::string::npos) {
            logger::error("AlchemyMenuUI: malformed selectVariant argument '{}'", message);
            return;
        }

        RE::FormID formID = static_cast<RE::FormID>(std::strtoul(message.substr(0, separator).c_str(), nullptr, 10));
        int variantIndex = std::atoi(message.substr(separator + 1).c_str());

        SendRecipeData(AlchemyView, formID, variantIndex);
    }

    // "prepareCraft": argument "<formID>|<variantIndex>", called by the JS when the player presses "Craft Item" (NEVER
    // Fast Craft, which goes straight to craftRecipe). Rolls the baseline ONCE (see AlchemyMenu::PrepareCraft) and
    // sends it back to the JS, which uses it to calibrate the minigame's difficulty BEFORE showing it. The same
    // baselineIndex comes back here later, inside craftRecipe (see HandleCraftRecipe), as the 5th field.
    void HandlePrepareCraft(const char* argument) {
        if (!argument || !AlchemyView) {
            return;
        }

        auto parts = SplitPipeArgs(argument);

        if (parts.size() != 2) {
            logger::error("AlchemyMenuUI: malformed prepareCraft argument '{}'", argument);
            return;
        }

        RE::FormID formID = static_cast<RE::FormID>(std::strtoul(parts[0].c_str(), nullptr, 10));
        int variantIndex = std::atoi(parts[1].c_str());

        auto prep = AlchemyMenu::PrepareCraft(formID, variantIndex);

        auto js = std::format("beginMinigamePrepared({},{})", prep.baselineIndex, prep.outcomeCount);

        AWAUI::PrismaUI->Invoke(AlchemyView, js.c_str());
    }

    // "craftRecipe": 2 accepted formats:
    //  - "<formID>|<variantIndex>|<rankShift>|<quantityBonus>" (4 parts): Fast Craft, no minigame, rankShift/
    //    quantityBonus always 0 (default result); fixedBaselineIndex stays -1 (rolls normally).
    //  - "<formID>|<variantIndex>|<rankShift>|<quantityBonus>|<baselineIndex>|<failPenalty 0/1>" (6 parts): end of a
    //    real minigame (Craft Item): baselineIndex is the SAME one HandlePrepareCraft rolled and sent to the JS at
    //    the start (never rolled again here); failPenalty=1 applies the loss of 1 ingredient BEFORE crafting (see
    //    AlchemyMenu::ApplyMinigameFailPenalty).
    // Always resends the list + recipe afterwards: success or not, what the UI shows must reflect the real state
    // (same philosophy as unlockPerk in SkillMenuUI).
    //
    // The craft changes the player's inventory, so it is queued onto the game's main thread (SKSE task queue); if
    // the JS listener already runs there, this just defers it to the next frame.
    void HandleCraftRecipe(const char* argument) {
        if (!argument || !AlchemyView) {
            return;
        }

        auto parts = SplitPipeArgs(argument);

        if (parts.size() != 4 && parts.size() != 6) {
            logger::error("AlchemyMenuUI: malformed craftRecipe argument '{}'", argument);
            return;
        }

        RE::FormID formID = static_cast<RE::FormID>(std::strtoul(parts[0].c_str(), nullptr, 10));
        int variantIndex = std::atoi(parts[1].c_str());
        int rankShift = std::atoi(parts[2].c_str());
        int quantityBonus = std::atoi(parts[3].c_str());
        int fixedBaselineIndex = -1;
        bool failPenalty = false;

        if (parts.size() == 6) {
            fixedBaselineIndex = std::atoi(parts[4].c_str());
            failPenalty = parts[5] == "1";
        }

        SKSE::GetTaskInterface()->AddTask(
            [formID, variantIndex, rankShift, quantityBonus, fixedBaselineIndex, failPenalty]() {
                if (failPenalty) {
                    AlchemyMenu::ApplyMinigameFailPenalty(formID, variantIndex);
                }

                if (!AlchemyMenu::Craft(formID, variantIndex, rankShift, quantityBonus, fixedBaselineIndex)) {
                    logger::info("AlchemyMenuUI: craft of recipe {:08X} (variant {}) refused", formID, variantIndex);
                } else {
                    PlaySoundDescriptor(CraftSuccessSoundDescriptor);
                }

                AlchemyMenu::RefreshAvailability();

                if (PrismaView view = AlchemyView) {
                    SendCategories(view, false);
                    SendRecipeData(view, formID, variantIndex);
                }
            });
    }

    // Sends the categories AND, if any category has a recipe, also pushes the first one found right away: same reason
    // as SkillMenu's SendTreeListAndSelectFirst (removes the race between registering the "selectRecipe" JS listener
    // and the moment the JS can actually call back). script.js itself visually selects that same first item when
    // processing buildAlchemyMenu(), so both sides stay in sync with no extra round trip.
    void SendCategoriesAndSelectFirst(PrismaView view) {
        AlchemyMenu::RefreshAvailability();

        SendCategories(view);

        for (const auto& category : AlchemyMenu::GetCategories()) {
            if (!category.recipes.empty()) {
                SendRecipeData(view, category.recipes.front().formID);
                return;
            }
        }
    }

    void EnsureView() {
        if (!AWAUI::PrismaUI || AlchemyView) {
            return;
        }

        logger::info("Creating Alchemy Menu Prisma View");

        AlchemyView = AWAUI::PrismaUI->CreateView("AWitchersAdventure/AlchemyMenu/index.html", [](PrismaView view) {
            logger::debug("Alchemy Menu View loaded");

            if (!ListenersRegistered) {
                AWAUI::PrismaUI->RegisterJSListener(view, "selectRecipe", HandleSelectRecipe);
                AWAUI::PrismaUI->RegisterJSListener(view, "selectVariant", HandleSelectVariant);
                AWAUI::PrismaUI->RegisterJSListener(view, "prepareCraft", HandlePrepareCraft);
                AWAUI::PrismaUI->RegisterJSListener(view, "craftRecipe", HandleCraftRecipe);
                AWAUI::PrismaUI->RegisterJSListener(view, "closeMenu", [](const char*) { AlchemyMenuUI::Toggle(); });
                AWAUI::PrismaUI->RegisterJSListener(view, "playSound", [](const char* argument) {
                    if (!argument) {
                        return;
                    }

                    std::string_view key(argument);

                    if (key == "navigate") {
                        PlaySoundDescriptor(NavigateSoundDescriptor);
                    } else if (key == "fastcraft") {
                        PlaySoundDescriptor(FastCraftSoundDescriptor);
                    } else if (key == "success") {
                        PlaySoundDescriptor(CraftSuccessSoundDescriptor);
                    } else if (key == "keyreveal") {
                        PlaySoundDescriptor(KeyRevealSoundDescriptor);
                    } else if (key == "keyright") {
                        PlaySoundDescriptor(KeyRightSoundDescriptor);
                    } else if (key == "keywrong") {
                        PlaySoundDescriptor(KeyWrongSoundDescriptor);
                    } else {
                        logger::warn("AlchemyMenuUI: unknown playSound key '{}'", key);
                    }
                });

                ResolveSounds();

                ListenersRegistered = true;
            }

            ViewReady = true;
            SendMenuText(view);
            SendMinigameConfig(view);
            SendMinigameKeysequenceImages(view);
            SendCategoriesAndSelectFirst(view);
        });
    }

}

void AlchemyMenuUI::Toggle() {
    logger::debug("AlchemyMenuUI::Toggle() called, currently {}", MenuOpen ? "open" : "closed");

    if (!AWAUI::PrismaUI) {
        return;
    }

    EnsureView();

    if (!AlchemyView) {
        return;
    }

    if (MenuOpen) {
        StopRepeat();
        AWAUI::PrismaUI->Unfocus(AlchemyView);
        AWAUI::PrismaUI->Hide(AlchemyView);
        MenuOpen = false;
    } else {
        MenuOpen = true;

        // SendCategoriesAndSelectFirst re-queries the player's inventory every time (see
        // AlchemyMenu::BuildRecipeData): no separate Reload() is needed here, just resend the current data to the UI.
        // buildAlchemyMenu() in the JS also resets the collapsed-category state on every call, so the menu always
        // opens fully expanded.
        if (ViewReady) {
            SendMinigameConfig(AlchemyView);
            SendCategoriesAndSelectFirst(AlchemyView);
        }

        AWAUI::PrismaUI->Show(AlchemyView);
        AWAUI::PrismaUI->Focus(AlchemyView, true, false);
    }
}

bool AlchemyMenuUI::IsOpen() { return MenuOpen; }

void AlchemyMenuUI::BeginNavigate(std::uint32_t key, const char* jsFunction) {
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

    auto task = SchedulerManager::RegisterTask("AlchemyMenuRepeat", RepeatTick, REPEAT_INTERVAL, false);

    std::lock_guard lock(repeatMutex);

    repeatTask = task;
}

void AlchemyMenuUI::Activate() { CallJs("menuActivate()"); }

void AlchemyMenuUI::Back() { CallJs("menuBack()"); }