#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "AWAExpressionUtils.h"
#include "SKSE/SKSE.h"

// Owns the settings menu's CONTENT (pages, options, their Mechanic= side effects), parsed by
// AWASettingsManager from Data/AWitchersAdventure.ini's [MenuOption:Name] sections (plus
// *_SetAWA.ini, see AWASettingsManager.h). AWAUserSettingsUI (the Prisma view) only reads from
// here to build what it shows; it knows nothing about Mode=/Mechanic= parsing.
namespace MenuOptionManager {

    // Mode=: decides which control the menu renders and what Left/Right does once Active.
    // Header/Empty aren't real options (no Entry=, nothing to edit): Header renders as a section
    // title spanning its column, Empty as a blank spacer; both still take one slot in the
    // left/right alternation (see OptionConfig::page). Text shows a read-only value next to its
    // DisplayName= (see TextValueSource).
    enum class OptionMode { Slider, Toggle, Menu, Header, Empty, Text };

    // Recognized fields of a Skill-based Text option's Value=.
    enum class TextValueField { Level, CurrentXP, XPForNextLevel };

    // What a Text option's Value= shows:
    //  - Skill: a value derived from an AWA Skill (needs a Field=).
    //  - Global: the Global's raw value as-is (no Field needed).
    //  - Expression: any other Value= text, compiled with Expression::Compile (ex:
    //    "100 - Global:MyGlobal") and re-evaluated live every time the manifest is sent.
    enum class TextValueSourceType { Skill, Global, Expression };

    struct TextValueSource {
        bool present = false;
        TextValueSourceType type = TextValueSourceType::Skill;
        std::string skillName;
        TextValueField field = TextValueField::Level;
        std::string globalEditorID;  // Global: only

        // Expression only. shared_ptr (not unique_ptr) because CompiledExpression is move-only and
        // OptionConfig is copied in several places (SetOptions, GetOptionsForPage): all copies share
        // the same compiled expression, which is immutable after Compile.
        std::shared_ptr<Expression::CompiledExpression> expression;
    };

    // One "Label=value" entry of a Menu-mode option's Options list.
    struct MenuValue {
        std::string label;
        float value = 0.0f;
    };

    // Every Mechanic= an option can trigger, once when the menu closes (with the value just
    // written to Entry=). Mechanic= is repeatable, so one option can trigger several.
    enum class MechanicType {
        CallFunction,          // sends OnCallFunction(name, newValue) to every Papyrus listener registered under
                               // 'name' (see CallFunctionManager)
        RecalcSpellMagnitude,  // writes into effects[effectIndex]->effectItem.magnitude
        RecalcSpellDuration,   // writes into effects[effectIndex]->effectItem.duration
        UpdateDescription,     // re-substitutes <Global=...> tags in a MagicEffect's description (see
                               // MagicManager::RefreshEffectDescription); same syntax and semantics as a Trigger's
                               // Function:UpdateDescription(MagicEffect:Name), fired by this option's Global
                               // changing instead of a TriggerEvent=
    };

    // The optional trailing "+N"/"-N"/"*N"/"/N" of a RecalcSpell* Mechanic=, applied to the
    // option's new value before writing it onto the Spell. present=false means the raw value is used.
    struct MechanicOperator {
        bool present = false;
        char op = '*';
        float operand = 1.0f;
    };

    struct MechanicConfig {
        MechanicType type = MechanicType::CallFunction;

        // The reference's EditorID (RecalcSpell*/UpdateDescription), or the bare function name
        // (CallFunction). Resolved fresh (LookupByEditorID) every time ApplyMechanics runs, not
        // cached: that only happens when the menu closes with real changes, never per frame.
        std::string targetName;

        // RecalcSpellMagnitude/RecalcSpellDuration only: 0-based effect index on the Spell (same
        // index SetNthEffect*/DefaultMagnitude=/UpdateOnLevelUp= use elsewhere).
        int effectIndex = 0;

        // RecalcSpell* only.
        MechanicOperator op;
    };

    // One [MenuOption:Name] section.
    struct OptionConfig {
        std::string name;

        // Page=: a page exists as soon as its name is first seen in any [MenuOption:] (no separate
        // declaration). Options are shown top-to-bottom, left column then right column, purely in
        // .ini order; Header/Empty take a slot in that alternation like any real option.
        std::string page;

        std::string displayName;

        // Description=: text shown in the menu's bottom box while this option is selected/active.
        // Optional; empty means nothing is shown.
        std::string description;

        OptionMode mode = OptionMode::Slider;

        // Entry=Global:EditorID[,Global:EditorID,...]: required for Slider/Toggle/Menu. One or more
        // Globals this option writes to: on commit the SAME new value is written to every Global
        // listed (ex: one slider driving XPBase for all 5 Signs at once). The FIRST entry is what the
        // manifest reads to show the current value. Not applicable to Header/Empty/Text.
        std::vector<std::string> entryGlobals;

        // BlockedBy=MenuOption:Name(Value), optional: this option can't be selected into edit mode
        // (blue outline) while the OTHER option 'Name' currently holds 'Value'; its own value is
        // ignored on commit and it's shown grayed out. It still takes a normal layout slot (unlike
        // Header/Empty): BlockedBy is about EDITABILITY, not layout.
        bool hasBlockedBy = false;
        std::string blockedByOption;
        float blockedByValue = 0.0f;

        // Slider-only (Mode=Slider(Min,Max,Step)).
        float min = 0.0f;
        float max = 100.0f;
        float step = 1.0f;

        // Menu-only (Mode=Menu(Label=value,...)). Left/Right cycles through this list in
        // declaration order, wrapping at the ends, starting from the entry whose value is closest
        // to the Global's current value when the menu is first shown.
        std::vector<MenuValue> options;

        // Mechanic= lines (repeatable), run in declaration order when the menu closes.
        std::vector<MechanicConfig> mechanics;

        // Text-only, optional (see TextValueSource).
        TextValueSource textValue;

        // UpdateNow=true/false (default false): when true, the JS sends this change to C++
        // (window.setGlobal) the MOMENT it's confirmed (slider released, toggle clicked, menu
        // cycled) instead of waiting for the whole menu to close. For options that other fields on
        // the SAME page depend on live (ex: a Text(Skill:...) showing Level/XPForNextLevel beside
        // the XPBase/XPFactor slider feeding it). Everything after that (ReloadConfig(),
        // Mechanic=, the resent manifest) is identical to a normal batch commit, just triggered
        // per option.
        bool updateNow = false;

        // Invert=true/false (default false), Slider-only: when true the value SHOWN in the menu is
        // the mirror of the Global's value within the slider range: shown = Min + Max - Global
        // (ex: Slider(0,100) shows 100 - Global). For Globals used "backwards" (ex: a leveled
        // list's ChanceNone: Global 20 = 80% chance to appear, so the menu shows 80). The
        // conversion happens only at the edges (SendMenuManifest when showing, HandleSetGlobal when
        // writing): the .ini, the Global and the Mechanic= always see the RAW Global value.
        bool invert = false;

        // Toggle-only (Mode=Toggle(OffLabel,OnLabel), both optional; without "(...)" or with one
        // missing, the default "OFF"/"ON" is used). Only POSITION decides which label is code 0
        // (Off) and which is 1 (On): first declared = 0, second = 1; a 3rd+ is discarded with a warning.
        std::string toggleOffLabel = "OFF";
        std::string toggleOnLabel = "ON";
    };

    // Parses one Mode= value ("Slider(Min,Max,Step)"/"Toggle[(OffLabel,OnLabel)]"/
    // "Menu(Label=value,...)"/"Header"/"Empty"/"Text"; the mode name is case-insensitive) into
    // 'option' (mode + min/max/step/options as applicable). Returns false (logging why) if the mode
    // is unknown or a Slider/Menu's required "(...)" is missing/malformed; callers should treat the
    // whole option as invalid.
    bool ParseMode(const std::string& value, OptionConfig& option);

    // Parses one Mechanic= entry: "CallFunction(Name)" / "RecalcSpellMagnitude(Spell:EditorID,Index[,op])" /
    // "RecalcSpellDuration(Spell:EditorID,Index[,op])" / "UpdateDescription(MagicEffect:EditorID)".
    bool ParseMechanic(const std::string& value, MechanicConfig& outMechanic);

    // Parses a Text option's Value= ("Skill:Name(Field)", Field being Level/CurrentXP/
    // XPForNextLevel). Returns false (logging why) if the 'Skill:' prefix/parentheses are missing/
    // malformed, the Skill name is empty, or Field isn't one of the 3 recognized names.
    bool ParseTextValue(const std::string& value, TextValueSource& outSource);

    // Replaces the whole option list. Called once by AWASettingsManager::LoadMenuSettings() after
    // parsing every [MenuOption:] section. Pages are derived from it.
    void SetOptions(std::vector<OptionConfig> options);

    // Every page name used by at least one option, sorted alphabetically (never .ini order).
    const std::vector<std::string>& GetPages();

    // Every option on 'page', in .ini declaration order (meaningful, see OptionConfig::page).
    // Empty for an unknown page.
    const std::vector<OptionConfig>& GetOptionsForPage(const std::string& page);

    // Runs every Mechanic= of every option that had at least one Entry= Global changed in this
    // batch, using that Global's new value. Called once per commit from AWAUserSettingsUI.cpp's
    // "setGlobal" handler, AFTER every changed Global was written and ReloadConfig() ran. An option
    // with several Entry= Globals runs its Mechanics only ONCE per commit, even if more than one of
    // its Globals is in the batch (they're always written together).
    void ApplyMechanics(const std::vector<std::pair<std::string, float>>& changes);

    // Parses a BlockedBy= value: "MenuOption:Name(Value)". Returns false (logging why) if the
    // 'MenuOption:' prefix/parentheses are missing, the referenced Name is empty, or Value isn't a number.
    bool ParseBlockedBy(const std::string& value, OptionConfig& option);

    void ApplyAllMechanics();

    // Whether the Header option named 'name' is currently collapsed. A pure UI preference with no
    // gameplay effect. Persisted across saves (see Save/Load); reset to all-expanded on a brand new
    // game (ClearRuntimeState(), like every other manager).
    void SetHeaderCollapsed(const std::string& name, bool collapsed);
    bool IsHeaderCollapsed(const std::string& name);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
    void ClearRuntimeState();
}
