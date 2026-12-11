#pragma once

#include <spdlog/common.h>

#include <cstdint>
#include <string>
#include <vector>

#include "AWAConfigManager.h"

// Reads Data/AWitchersAdventure.ini: a SINGLE file, separate from the *_AWA.ini (which any mod can
// add to register abilities/cycles/skills). It holds options exclusive to the framework itself: the
// main log's LogLevel, the menu keys, the menu title, and the menu content ([MenuOption:], see
// AWAMenuOptionManager.h).
//
// Split in two functions because of timing: Load() runs BEFORE SetupLog() (plugin.cpp), so it can't
// log and only reads [LogSettings]. LoadMenuSettings() runs later, at kDataLoaded, with logging and
// ConfigUtils available, and reads everything else (reopening the same file; the extra I/O is
// irrelevant).
//
// LoadMenuSettings() reads SEVERAL files, in this order: AWitchersAdventure.ini, then every
// Data/*_SetAWA.ini in alphabetical order (a suffix different from "_AWA.ini", which belongs to
// ConfigManager). Other authors add/edit options by creating their own <Name>_SetAWA.ini. Any
// section may be in any file; for repeated keys the last one wins. Exceptions: a repeated
// [AlchemyMenu] Category= (same name) is ignored (the first wins); in [MenuOption:Name] the first
// Entry=/Mechanic= of a file replaces those of earlier files; Hidden=, After= and Before= hide/
// reposition options (After/Before only work within the same Page).
namespace SettingsManager {

    void Load();

    spdlog::level::level_enum GetLogLevel();

    // Parses [SettingsMenuKeys]/[SettingsMenuTitle]/every [MenuOption:] section and hands the
    // resolved option list to MenuOptionManager::SetOptions(). Call at kDataLoaded: needs logging
    // (unlike Load()) and populates MenuOptionManager, which AWAUserSettingsUI needs before it can
    // build the menu.
    void LoadMenuSettings();

    // The menu's navigation actions plus Open (which toggles the menu itself). Each is configured
    // per device (Keyboard/Controller) inside [SettingsMenuKeys], ex: OpenController=274,
    // LeftKeyboard=203, LeftKeyboardDoubleTap=false.
    enum class MenuAction { Open, Up, Down, Left, Right, Activate, Back, Next, Previous };

    // Same comma-separated DXScanCode/gamepad-code list Keys= uses on an Ability. Empty if that
    // action+device isn't configured. Open has no default (no vanilla equivalent); Up/Down/Left/
    // Right/Activate/Back fall back to built-in defaults (Arrow keys/D-Pad/Enter/Escape), so the
    // menu is usable with no configuration.
    const std::vector<std::uint32_t>& GetMenuKeys(MenuAction action, bool controller);

    bool GetMenuDoubleTap(MenuAction action, bool controller);

    // Same as GetMenuKeys/GetMenuDoubleTap, for the Skill Menu (perk tree): [SkillMenuKeys] section
    // in the same .ini, same "<Action><Device>[DoubleTap]" format (OpenController=, LeftKeyboard=,
    // ...), same built-in defaults (Arrow keys/D-Pad/Enter+A/Escape+B) when the section or a
    // combination is missing. A completely separate map from GetMenuKeys: the two screens have
    // independent keys even though they share MenuAction.
    const std::vector<std::uint32_t>& GetSkillMenuKeys(MenuAction action, bool controller);

    bool GetSkillMenuDoubleTap(MenuAction action, bool controller);

    // Next/Previous are the only MenuActions not tied to ONE menu: they switch which of the mod's
    // menus (Settings, Skills, ...) is open, closing the current and opening the next/previous
    // (see AWAMenuSwitcher). Configured in their own [MenuSwitchKeys] section (same
    // "<Action><Device>[DoubleTap]" format; only NextKeyboard=/PreviousKeyboard=/etc make sense).
    // NO built-in default: unlike Up/Down/Left/Right/Activate/Back, this only exists if the .ini
    // configures it (empty map = key not configured = inert, like Open).
    const std::vector<std::uint32_t>& GetMenuSwitchKeys(MenuAction action, bool controller);

    bool GetMenuSwitchDoubleTap(MenuAction action, bool controller);

    // [SettingsMenuTitle] DisplayName=: shown at the top of the menu. Falls back to
    // "A Witcher's Adventure" if unset.
    const std::string& GetMenuTitle();

    // [SkillMenuText] PointsLabel=: template of the text under the Skill Menu title, with
    // {available}/{spent} replaced by the real values when the UI is built (see
    // AWASkillMenuUI::SendTreeData). Lets this text be translated via .ini instead of hardcoded in
    // script.js. Falls back to the built-in default if the section/key is missing.
    const std::string& GetSkillMenuPointsLabel();

    const std::string& GetSkillMenuStatusLockedLabel();
    const std::string& GetSkillMenuStatusAvailableLabel();
    const std::string& GetSkillMenuStatusUnlockedLabel();

    // [SkillMenuText] LearnLabel=: text of the button that unlocks the selected perk in the side
    // panel. Default "Learn".
    const std::string& GetSkillMenuLearnLabel();

    // [SkillMenuText] RequiresLabel=: prefix of the prerequisites line in the side panel
    // ("Requires: X, Y"; the JS appends the ": ", so this is just the word). Default "Requires".
    const std::string& GetSkillMenuRequiresLabel();

    // [SkillMenuText] LevelRequirementLabel=: the line that shows a perk's skill-level requirement (its Perk=
    // Level=) in the side panel's Requires list. {Level} is replaced by the number and {Skill} by the tree's
    // display name. Default "{Skill} level {Level}". Only shown for perks with Level= above 0.
    const std::string& GetSkillMenuLevelRequirementLabel();

    // [SkillMenuText] EffectsLabel=: title of the effect line list (Perks' EffectLabel=) in the
    // side panel. Default "Effects".
    const std::string& GetSkillMenuEffectsLabel();

    // [SkillMenuText] TitleLabel=: title at the top of the Skill Menu ("----- Skills -----"; the
    // lines are CSS only). Default "Skills".
    const std::string& GetSkillMenuTitleLabel();

    // [AlchemyMenu] BenchKeyword=: the bare EditorID (ex: "GW_KYWD_Furniture_WitcherAlchemy"),
    // without the "Keyword:" prefix. SettingsManager never resolves it to an RE::BGSKeyword*;
    // AlchemyMenu::Reload() does and caches the result. Empty if unset.
    const std::string& GetAlchemyMenuBenchKeyword();

    // [AlchemyMenu] DisplayName=: title at the top of the Alchemy menu. Falls back to the default
    // (see .cpp) if unset.
    const std::string& GetAlchemyMenuDisplayName();

    // One [AlchemyMenu] Category=Name(Keyword:EditorID), optionally with a Minigame=:
    //   "Category=Potions(Keyword:X, Minigame:KeySequence)"
    //   "Category=Potions(Minigame:X)"   (no Keyword)
    //   "Category=Name"                  (no parentheses: the catch-all, receiving every recipe that
    //                                     matched no earlier category)
    // Only one catch-all is accepted (enforced by the consumer, AlchemyMenu::Reload());
    // SettingsManager just stores what the .ini said, in order.
    struct AlchemyMenuCategoryConfig {
        std::string displayName;
        std::string keywordEditorID;  // empty = catch-all

        // Free name (ex: "KeySequence", "Precision") identifying WHICH craft minigame this category
        // uses. Passed as an opaque string to the JS (see script.js), which maps it to an
        // implementation. Neither SettingsManager nor AlchemyMenu validates or knows the possible
        // names: a new minigame is just another entry in the JS dispatch, no C++ change. Empty = not
        // configured (the JS falls back to the default minigame).
        std::string minigameName;
    };

    // Every [AlchemyMenu] Category= declared, in .ini order.
    const std::vector<AlchemyMenuCategoryConfig>& GetAlchemyMenuCategories();

    // Same as GetSkillMenuKeys/GetSkillMenuDoubleTap, for the Alchemy Menu: [AlchemyMenuKeys]
    // section, same format and same built-in defaults (Arrow keys/D-Pad/Enter+A/Escape+B).
    const std::vector<std::uint32_t>& GetAlchemyMenuKeys(MenuAction action, bool controller);

    bool GetAlchemyMenuDoubleTap(MenuAction action, bool controller);

    // [AlchemyMenuText]: Alchemy menu texts definable in the .ini (like [SkillMenuText]): status
    // under each recipe in the side list, craft button labels, and the variant indicator template
    // ("Recipe {index} of {count}", with {index}/{count} replaced by script.js). Each getter falls
    // back to the English text in the .cpp if the key/section is missing.
    const std::string& GetAlchemyMenuIngredientsMissingLabel();
    const std::string& GetAlchemyMenuAllIngredientsPresentLabel();
    const std::string& GetAlchemyMenuCraftButtonLabel();
    const std::string& GetAlchemyMenuFastCraftButtonLabel();
    const std::string& GetAlchemyMenuRecipeVariantLabel();

    // [AlchemyMenuText] EffectsTitle=: title above the effect list in the craft area (see
    // AlchemyMenu::RecipeData::effects). Hidden only when the recipe lists no effect at all (see
    // loadRecipeData in script.js). Default "Effects".
    const std::string& GetAlchemyMenuEffectsTitle();

    // Small text under the Craft/Fast Craft buttons, changing with which of the two is highlighted
    // (keyboard/gamepad focus, see centerFocus/getFocusedStop in script.js). Neither highlighted =
    // empty text. Translatable via .ini like the rest of [AlchemyMenuText].
    const std::string& GetAlchemyMenuCraftHint();
    const std::string& GetAlchemyMenuFastCraftHint();

    // Small texts inside the KeySequence minigame panel: Title=/Hint= (top, ex: "Combination
    // Sequence"/"Press the keys..."), MemorizeStatus=/InputStatus= (status line at the bottom,
    // changing when the arrows disappear and input unlocks), and the result message shown for ~1s
    // at the end: SuccessLabel= (got EVERYTHING right), FailLabel= (got EVERYTHING wrong),
    // PartialLabel= (neither, mixed result; default "Success", meant to coexist with a custom
    // SuccessLabel= like "Perfect": together they form a Fail/Success/Perfect scale). The three
    // messages give feedback and also lock Activate for a moment, so a stray press can't
    // reactivate the craft button. One of the three ALWAYS appears.
    const std::string& GetAlchemyMenuKeysequenceTitle();
    const std::string& GetAlchemyMenuKeysequenceHint();
    const std::string& GetAlchemyMenuKeysequenceMemorizeStatus();
    const std::string& GetAlchemyMenuKeysequenceInputStatus();
    const std::string& GetAlchemyMenuSuccessLabel();
    const std::string& GetAlchemyMenuFailLabel();
    const std::string& GetAlchemyMenuPartialLabel();

    // Every numeric [AlchemyMinigame] field below (KeyRevealIntervalSeconds=, CountdownIntervalSeconds=,
    // CraftResultDelaySeconds=, MinKeySequenceSquares=, CountdownCount=) accepts a plain number or
    // Global:Name (optionally "*Mult"/"/Div", see ConfigUtils::ParseNumericValue). The getters read the
    // Global's CURRENT value and apply the clamp/range of each field, so they can be called at any
    // time after ResolveAlchemyMinigameValues().
    //
    // Resolves the Globals of those fields (ConfigUtils::ResolveNumericValue). Needs TESDataHandler, so
    // call it after kDataLoaded; idempotent (AlchemyMenuUI calls it before sending the config).
    void ResolveAlchemyMinigameValues();

    // [AlchemyMinigame] KeyRevealIntervalSeconds=: the KeySequence arrows appear one at a time;
    // this is the interval (seconds) between one appearing and the next. Once ALL have appeared, a
    // countdown (CountdownCount, default 3, 2, 1) runs before input unlocks (see CountdownIntervalSeconds). The player
    // can't press anything during that whole sequence (reveal + countdown), only afterwards (from
    // memory). OPTIONAL, default 0.5.
    float GetAlchemyMinigameKeyRevealIntervalSeconds();

    // [AlchemyMinigame] CountdownIntervalSeconds=: the countdown runs in SECONDS, so this is the
    // interval between one number appearing and the next, and each step subtracts it from the
    // number. Each number stays on screen exactly 1 second. Ex: CountdownCount=10 with 1 shows
    // 10, 9, 8, ..., 1; with 2 shows 10, 8, 6, 4, 2 (screen empty for 1s between numbers). Rounded
    // to whole seconds, minimum 1. When the countdown ends the arrows disappear and input unlocks.
    // OPTIONAL, default 1.
    float GetAlchemyMinigameCountdownIntervalSeconds();

    // [AlchemyMinigame] CountdownCount=: the number the countdown starts from (see
    // CountdownIntervalSeconds for the step). 0 skips the countdown (input unlocks right after the
    // last arrow appears). Clamped to [0, 10]. OPTIONAL, default 3.
    int GetAlchemyMinigameCountdownCount();

    // [AlchemyMinigame] CraftResultDelaySeconds=: how long (seconds) to wait AFTER the craftable's
    // circle starts glowing (green/red, see finishKeySequenceMinigame in script.js) before the
    // "Success"/"Fail" text appears over it. Only for the 2 extreme results (PERFECT/FAIL); a
    // middle result shows no text, so the delay doesn't apply. OPTIONAL, default 1.0.
    float GetAlchemyMinigameCraftResultDelaySeconds();

    // [AlchemyMinigame] MinKeySequenceSquares=: how many squares the KeySequence sequence has at
    // the LOWEST rank (the "Weak" baseline); each higher rank adds 1 (see keysequenceSquareCount
    // in script.js: squares = this value + rank index, ex: default 3 with 5 ranks gives 3/4/5/6/7).
    // The MAXIMUM is deliberately not configurable: the JS computes it per recipe from its rank
    // count (outcomeCount, sent when the minigame starts) as 12 - (recipe rank count - 1), since 12
    // is what fits in the panel (2 rows of 6, see KEYSEQUENCE_INGREDIENT_CIRCLES). Clamped to
    // [3, 12] by the getter (an out-of-range value is clamped, never rejected).
    // OPTIONAL, default 3.
    int GetAlchemyMinigameMinKeysequenceSquares();

    // [AlchemyMinigame] BackgroundImage=/SymbolsImage=/CirclesMaskImage=/LinesMaskImage=: the 4
    // files composing the KeySequence minigame panel (relative to the view folder,
    // AWitchersAdventure/AlchemyMenu/):
    //  - BackgroundImage=: the engraved alchemy circle with EMPTY ingredient circles (script.js
    //    overlays an icon on the circles drawn for the recipe). The lines linking each circle to the
    //    central ring are already drawn here and always visible; LinesMaskImage= is only the glow
    //    over them, never the stroke itself.
    //  - SymbolsImage=: ONLY the original symbol of each circle, rest transparent; sits over the
    //    background and under any ingredient icon (which covers that circle's symbol, without
    //    editing the base image).
    //  - CirclesMaskImage=: a mask (solid white shapes, rest transparent; one per ingredient circle
    //    PLUS the central circle ALREADY COMBINED with the ring arc it touches: one piece, not two
    //    cutouts) used via CSS mask-image so the glow (see .keysequence-circle-glow in styles.css)
    //    follows each shape's ink outline instead of a perfect geometric circle.
    //  - LinesMaskImage=: same idea as CirclesMaskImage=, one mask per LINE (the 12 linking each
    //    ingredient circle to the central ring). A separate file because the shapes are very
    //    different (thin long lines vs circles), but it uses the SAME coordinate system as the
    //    other 3.
    // The COORDINATES of each circle/line (where x1/y1/x2/y2 fall inside these images) do NOT come
    // from the .ini: they're hardcoded in script.js (KEYSEQUENCE_INGREDIENT_CIRCLES/
    // KEYSEQUENCE_LINE_CIRCLES/KEYSEQUENCE_CRAFTABLE_GLOW_BOX, etc.) and tied to this specific art.
    // Swapping the art without updating them there misaligns icons/lines.
    // All OPTIONAL: empty = panel with only the default dark background, no ingredient/craftable
    // icons or glow (an empty LinesMaskImage= only removes the lines' GLOW; the lines themselves
    // still show, since they come from BackgroundImage=).
    const std::string& GetAlchemyMinigameKeysequenceBackgroundImage();
    const std::string& GetAlchemyMinigameKeysequenceSymbolsImage();
    const std::string& GetAlchemyMinigameKeysequenceCirclesMaskImage();
    const std::string& GetAlchemyMinigameKeysequenceLinesMaskImage();

    // Reference to a Sound Descriptor form in the .ini, written in one field:
    // <Name>Sound=Sound:Plugin.esp|0xFORMID (same Type:Value pattern as the other inis; the FormID
    // is what xEdit shows, without the load order prefix). ALWAYS plugin|FormID, never EditorID:
    // Sound Descriptor EditorIDs don't resolve at runtime in practice. The parser splits the value
    // into formID + pluginName. SettingsManager only stores what the .ini said; AlchemyMenuUI
    // resolves the real RE::BGSSoundDescriptorForm*.
    struct SoundReference {
        std::uint32_t formID = 0;
        std::string pluginName;
    };

    // [UISound]: sounds SHARED between menus (unlike [AlchemyMenuSound], specific to the Alchemy
    // Menu). Always <Name>Sound=Sound:Plugin.esp|0xFORMID (see SoundReference).
    //  - NavigateSound=: whenever the selection changes in ANY supporting menu (category, recipe,
    //    zone, perk tree node, list item, etc.; keyboard/gamepad OR mouse click/hover). Today:
    //    Alchemy Menu, Skill Menu and Settings Menu.
    // formID 0 = not configured (no menu plays anything).
    const SoundReference& GetUINavigateSound();

    // [AlchemyMenuSound]: sounds played via native Sound Descriptor (BSAudioManager, same technique
    // as AWAUIManager::PlayLevelUpSound) at 5 SPECIFIC points of the Alchemy Menu (the shared
    // Navigate sound lives in [UISound]). Always <Name>Sound=Sound:Plugin.esp|0xFORMID (never
    // EditorID, see SoundReference):
    //  - FastCraftSound=: the instant the player presses Fast Craft (start of the fill animation,
    //    see script.js).
    //  - CraftSuccessSound=: when AlchemyMenu::Craft() returns success (see HandleCraftRecipe).
    //  - KeyRevealSound=: every time an arrow appears in the KeySequence squares (see
    //    [AlchemyMinigame] KeyRevealIntervalSeconds=).
    //  - KeyRightSound=: every time the player presses the RIGHT direction of the sequence (see
    //    handleKeySequenceDirectionInput in script.js).
    //  - KeyWrongSound=: every time the player presses the WRONG direction (same point).
    // formID 0 = no sound at that point (not configured, or empty field).
    const SoundReference& GetAlchemyMenuFastCraftSound();
    const SoundReference& GetAlchemyMenuCraftSuccessSound();
    const SoundReference& GetAlchemyMenuKeyRevealSound();
    const SoundReference& GetAlchemyMenuKeyRightSound();
    const SoundReference& GetAlchemyMenuKeyWrongSound();

    // [SkillMenuSound] PerkUnlockSound=: played when a perk is successfully bought in the Skill Menu
    // (see AWASkillMenuUI::HandleUnlockPerk). Separate section from [AlchemyMenuSound]
    // (the shared Navigate sound stays in [UISound]). formID 0 = not configured (no sound).
    const SoundReference& GetSkillMenuPerkUnlockSound();

    // [SkillMenuSound] MenuOpenSound=: played when the Skill Menu opens (see AWASkillMenuUI::Toggle). Same format as
    // PerkUnlockSound. formID 0 = not configured (no sound).
    const SoundReference& GetSkillMenuOpenSound();

    // [EcosystemSettings]: parameters of EcosystemManager's Ambient mode (the [Ecosystem:] sections
    // themselves live in the *_AWA.ini). Ambient is off by default (Enabled=0). Everything is a
    // NumericValue (literal or Global:), read live on every tick, so a [MenuOption:] with
    // Entry=Global:... can toggle it and adjust density in game.
    struct EcosystemSettings {
        NumericValue enabled{.literal = 0.0f};         // 0 = ambient off
        NumericValue maxActive{.literal = 3.0f};       // max living ambient monsters
        NumericValue interval{.literal = 30.0f};       // seconds between attempts
        NumericValue chance{.literal = 100.0f};        // % that an attempt actually spawns
        NumericValue minDistance{.literal = 2500.0f};  // minimum distance from the player
        NumericValue maxDistance{.literal = 6000.0f};
        NumericValue cleanupDistance{.literal = 12000.0f};  // removes ambient beyond this (0 = never)
        NumericValue showNotification{.literal = 0.0f};     // 1 = notify on every spawn
        NumericValue actorThreshold{.literal =
                                        3.0f};  // living NPCs in a cell for it to count as "inhabited" (0 = no check)
        NumericValue doorThreshold{.literal = 2.0f};  // doors in a cell for it to count as "inhabited" (0 = no check)

        // Interiors (Place=Interior/Both ecosystems). The ambient monsters are spawned ONCE, when the player enters
        // the cell: anywhere on the navmesh, at least InteriorMinDistance from the player.
        NumericValue interiorMaxActive{.literal = 6.0f};       // max living ambient monsters per interior cell
        NumericValue interiorChance{.literal = 100.0f};        // % that each group spawns on entry
        NumericValue interiorMinDistance{.literal = 1200.0f};  // minimum distance from the player (entry and quests)
        NumericValue interiorMaxDistance{.literal = 3500.0f};  // outer radius, only for quest requests made INSIDE
        NumericValue interiorPersistHours{.literal = 24.0f};  // game hours an interior batch stays before it can be renewed (0 = new batch on every entry)

        // ActorKeyword=Keyword:X,...: only a living NPC with ANY of these keywords (on the NPC
        // itself or its Race) counts toward actorThreshold. Empty = every living actor. Stores
        // only the names (without "Keyword:"); EcosystemManager::ResolveConfig() resolves the forms.
        std::vector<std::string> actorKeywords;
    };

    const EcosystemSettings& GetEcosystemSettings();

    // Mutable only so EcosystemManager::ResolveConfig() can resolve the Globals' pointers
    // (LoadMenuSettings() isn't rerun in ReloadConfig(), so the values read stay in memory).
    EcosystemSettings& GetMutableEcosystemSettings();

    // [CycleUI]: position/scale of the Cycle (HUD) widget. Read from AWitchersAdventure.ini /
    // *_SetAWA.ini, with the rest of the interface settings. PositionX/PositionY/Scale are
    // NumericValues (literal or Global:), resolved once by UIManager::InstallGameplayListeners().
    struct CycleUIConfig {
        NumericValue positionX{.literal = 1.0f};
        NumericValue positionY{.literal = 80.0f};
        NumericValue scale{.literal = 1.0f};
    };

    // [SkillUI]: position/scale/message/sound/color of the skill LevelUp notification (simple
    // glowing text, no box; see AWAUIManager::ShowLevelUp). Message accepts the placeholders
    // "{Skill}" and "{Level}". LevelUpSound=Sound:EditorID or Sound:Plugin.esp|0xFORMID (empty = no
    // sound) is stored here only as the text after "Sound:", resolved by FormUtils::LookupRef.
    // Empty color = the usual gold.
    struct SkillUIConfig {
        NumericValue positionX{.literal = 50.0f};
        NumericValue positionY{.literal = 15.0f};
        NumericValue scale{.literal = 1.0f};

        std::string message = "{Skill} increased to level {Level}!";

        std::string levelUpSound;

        std::string color;
    };

    const CycleUIConfig& GetCycleUIConfig();
    const SkillUIConfig& GetSkillUIConfig();

    // Mutable only so UIManager::InstallGameplayListeners() can resolve the PositionX=/PositionY=/
    // Scale= Globals once (same role as GetMutableEcosystemSettings above).
    CycleUIConfig& GetMutableCycleUIConfig();
    SkillUIConfig& GetMutableSkillUIConfig();

}