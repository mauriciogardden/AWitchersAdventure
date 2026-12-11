#include "AWAUserSettingsMenu.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWASerializationUtils.h"
#include "AWAUserSettingsMechanic.h"
#include "RE/S/SpellItem.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    std::vector<MenuOptionManager::OptionConfig> allOptions;
    std::vector<std::string> pages;
    std::unordered_map<std::string, std::vector<MenuOptionManager::OptionConfig>> optionsByPage;
    std::unordered_map<std::string, bool> headerCollapsedState;

    // Guards headerCollapsedState: the JS "setHeaderCollapsed" listener, Serialization and the settings UI touch it.
    std::mutex headerMutex;

    // Splits a Mode=/Mechanic=(Args) argument list by commas. None of the arg shapes used here (EditorID references,
    // plain numbers, Label=value) contains a comma of its own, so a plain split is safe (unlike UpdateOnLevelUp='s args,
    // nothing here nests parentheses).
    std::vector<std::string> SplitArgs(const std::string& args) {
        std::vector<std::string> parts;

        std::stringstream ss(args);
        std::string token;

        while (std::getline(ss, token, ',')) {
            ConfigUtils::Trim(token);

            parts.push_back(token);
        }

        return parts;
    }

    bool ParseOperatorToken(const std::string& token, MenuOptionManager::MechanicOperator& outOp) {
        std::string text = token;
        ConfigUtils::Trim(text);

        if (text.empty()) {
            return true;
        }

        char op = text[0];

        if (op != '+' && op != '-' && op != '*' && op != '/') {
            ConfigLog::Get()->error("Invalid operator '{}': expected a leading +, -, * or /", token);
            return false;
        }

        try {
            outOp.operand = std::stof(text.substr(1));
            outOp.op = op;
            outOp.present = true;

            return true;
        } catch (...) {
            ConfigLog::Get()->error("Invalid operator '{}': non-numeric operand", token);
            return false;
        }
    }

    float ApplyOperator(float base, const MenuOptionManager::MechanicOperator& op) {
        if (!op.present) {
            return base;
        }

        switch (op.op) {
            case '+':
                return base + op.operand;
            case '-':
                return base - op.operand;
            case '*':
                return base * op.operand;
            case '/':
                return (op.operand != 0.0f) ? base / op.operand : base;
            default:
                return base;
        }
    }

    // Shared by every Mechanic= that targets "Type:EditorID(...)": splits the head/args out of 'value', checks the
    // reference's type prefix matches 'expectedType', and returns the argument list (already comma-split) past the
    // reference. Returns false (logging why) on any mismatch.
    bool ParseReferenceMechanic(const std::string& value, std::string_view expectedType, std::string& outName,
                                std::vector<std::string>& outArgs) {
        auto openParen = value.find('(');

        if (openParen == std::string::npos || value.back() != ')') {
            ConfigLog::Get()->error("Invalid Mechanic '{}': missing required (Args)", value);
            return false;
        }

        std::string args = value.substr(openParen + 1, value.size() - openParen - 2);

        outArgs = SplitArgs(args);

        if (outArgs.empty()) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': missing required reference argument", value);
            return false;
        }

        std::string type;

        if (!ConfigUtils::SplitTypedReference(outArgs[0], type, outName) || type != expectedType) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': first argument must be a '{}:' reference", value, expectedType);
            return false;
        }

        outArgs.erase(outArgs.begin());

        return true;
    }

    float GetCurrentGlobalValue(const std::string& editorID) {
        if (editorID.empty()) {
            return 0.0f;
        }

        auto* global = FormUtils::LookupRef<RE::TESGlobal>(editorID);

        return global ? global->value : 0.0f;
    }

    void ApplyOneMechanic(const MenuOptionManager::MechanicConfig& mechanic, float newValue) {
        switch (mechanic.type) {
            case MenuOptionManager::MechanicType::CallFunction: {
                CallFunctionManager::Dispatch(mechanic.targetName, newValue);
                break;
            }

            case MenuOptionManager::MechanicType::RecalcSpellMagnitude:
            case MenuOptionManager::MechanicType::RecalcSpellDuration: {
                auto* spell = FormUtils::LookupRef<RE::SpellItem>(mechanic.targetName);

                if (!spell) {
                    logger::warn("{}: no spell found with EditorID '{}'",
                                 mechanic.type == MenuOptionManager::MechanicType::RecalcSpellMagnitude
                                     ? "RecalcSpellMagnitude"
                                     : "RecalcSpellDuration",
                                 mechanic.targetName);
                    break;
                }

                if (mechanic.effectIndex < 0 ||
                    static_cast<std::size_t>(mechanic.effectIndex) >= spell->effects.size()) {
                    logger::warn("{}: effect index {} is out of range for spell '{}' ({} effect(s))",
                                 mechanic.type == MenuOptionManager::MechanicType::RecalcSpellMagnitude
                                     ? "RecalcSpellMagnitude"
                                     : "RecalcSpellDuration",
                                 mechanic.effectIndex, mechanic.targetName, spell->effects.size());
                    break;
                }

                float finalValue = ApplyOperator(newValue, mechanic.op);

                auto* effect = spell->effects[mechanic.effectIndex];

                if (mechanic.type == MenuOptionManager::MechanicType::RecalcSpellMagnitude) {
                    effect->effectItem.magnitude = finalValue;
                } else {
                    effect->effectItem.duration = static_cast<std::int32_t>(finalValue);
                }

                break;
            }

            case MenuOptionManager::MechanicType::UpdateDescription: {
                auto* effect = FormUtils::LookupRef<RE::EffectSetting>(mechanic.targetName);

                if (!effect) {
                    logger::warn("UpdateDescription: no MagicEffect found with EditorID '{}'", mechanic.targetName);
                    break;
                }

                MagicManager::RefreshEffectDescription(effect);

                break;
            }
        }
    }
}

bool MenuOptionManager::ParseMode(const std::string& value, OptionConfig& option) {
    std::string text = value;
    ConfigUtils::Trim(text);

    auto openParen = text.find('(');

    std::string head = (openParen == std::string::npos) ? text : text.substr(0, openParen);
    ConfigUtils::Trim(head);

    std::string lowered = head;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (lowered == "toggle") {
        option.mode = OptionMode::Toggle;

        if (openParen == std::string::npos) {
            return true;
        }

        if (text.back() != ')') {
            ConfigLog::Get()->error("Invalid Mode '{}': Toggle requires (OffLabel,OnLabel)", value);
            return false;
        }

        auto args = SplitArgs(text.substr(openParen + 1, text.size() - openParen - 2));

        if (args.size() > 2) {
            ConfigLog::Get()->warn("Mode '{}': Toggle only accepts 2 labels (Off/On), ignoring the rest", value);
        }

        for (std::size_t i = 0; i < args.size() && i < 2; i++) {
            if (i == 0) {
                option.toggleOffLabel = args[i];
            } else {
                option.toggleOnLabel = args[i];
            }
        }

        return true;
    }

    if (lowered == "header") {
        option.mode = OptionMode::Header;
        return true;
    }

    if (lowered == "text") {
        option.mode = OptionMode::Text;
        return true;
    }

    if (lowered == "empty") {
        option.mode = OptionMode::Empty;
        return true;
    }

    if (lowered == "slider") {
        option.mode = OptionMode::Slider;

        if (openParen == std::string::npos || text.back() != ')') {
            ConfigLog::Get()->error("Invalid Mode '{}': Slider requires (Min,Max,Step)", value);
            return false;
        }

        auto args = SplitArgs(text.substr(openParen + 1, text.size() - openParen - 2));

        if (args.size() != 3) {
            ConfigLog::Get()->error("Invalid Mode '{}': Slider requires exactly (Min,Max,Step)", value);
            return false;
        }

        try {
            option.min = std::stof(args[0]);
            option.max = std::stof(args[1]);
            option.step = std::stof(args[2]);
        } catch (...) {
            ConfigLog::Get()->error("Invalid Mode '{}': Min/Max/Step must be numbers", value);
            return false;
        }

        return true;
    }

    if (lowered == "menu") {
        option.mode = OptionMode::Menu;

        if (openParen == std::string::npos || text.back() != ')') {
            ConfigLog::Get()->error("Invalid Mode '{}': Menu requires (Label=value,...)", value);
            return false;
        }

        auto args = SplitArgs(text.substr(openParen + 1, text.size() - openParen - 2));

        option.options.clear();

        for (const auto& arg : args) {
            auto eq = arg.find('=');

            if (eq == std::string::npos) {
                ConfigLog::Get()->error("Invalid Menu entry '{}' in '{}': expected \"Label=value\", skipping it", arg, value);
                continue;
            }

            std::string label = arg.substr(0, eq);
            ConfigUtils::Trim(label);

            std::string valueText = arg.substr(eq + 1);
            ConfigUtils::Trim(valueText);

            try {
                float parsedValue = std::stof(valueText);

                option.options.push_back({label, parsedValue});
            } catch (...) {
                ConfigLog::Get()->error("Invalid Menu value '{}' in '{}', skipping it", arg, value);
            }
        }

        return true;
    }

    ConfigLog::Get()->error("Unknown Mode '{}'", value);

    return false;
}

bool MenuOptionManager::ParseMechanic(const std::string& value, MechanicConfig& outMechanic) {
    std::string text = value;
    ConfigUtils::Trim(text);

    auto openParen = text.find('(');

    if (openParen == std::string::npos || text.back() != ')') {
        ConfigLog::Get()->error("Invalid Mechanic '{}': missing required (Args)", value);
        return false;
    }

    std::string head = text.substr(0, openParen);
    ConfigUtils::Trim(head);

    if (head == "CallFunction") {
        auto args = SplitArgs(text.substr(openParen + 1, text.size() - openParen - 2));

        if (args.size() != 1 || args[0].empty()) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': CallFunction takes exactly one function name", value);
            return false;
        }

        outMechanic.type = MechanicType::CallFunction;
        outMechanic.targetName = args[0];

        return true;
    }

    if (head == "RecalcSpellMagnitude" || head == "RecalcSpellDuration") {
        std::string name;
        std::vector<std::string> args;

        if (!ParseReferenceMechanic(text, "Spell", name, args) || args.empty() || args.size() > 2) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': {} takes Spell:, an Index, and an optional operator", value, head);
            return false;
        }

        outMechanic.type =
            (head == "RecalcSpellMagnitude") ? MechanicType::RecalcSpellMagnitude : MechanicType::RecalcSpellDuration;
        outMechanic.targetName = name;

        try {
            outMechanic.effectIndex = std::stoi(args[0]);
        } catch (...) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': Index must be an integer", value);
            return false;
        }

        if (args.size() == 2 && !ParseOperatorToken(args[1], outMechanic.op)) {
            return false;
        }

        return true;
    }

    if (head == "UpdateDescription") {
        std::string name;
        std::vector<std::string> args;

        if (!ParseReferenceMechanic(text, "MagicEffect", name, args) || !args.empty()) {
            ConfigLog::Get()->error("Invalid Mechanic '{}': UpdateDescription takes only a MagicEffect: reference", value);
            return false;
        }

        outMechanic.type = MechanicType::UpdateDescription;
        outMechanic.targetName = name;

        // Resolved (and registered) right away, not just cached as a string like RecalcSpell* above: this lets
        // MagicManager::RefreshAllRegisteredDescriptions() cover this effect at kDataLoaded/on-load, before this Mechanic
        // has ever run (see MagicManager::RegisterDescriptionTarget). ApplyMechanics still re-resolves fresh every time it
        // runs, like every other Mechanic here: this lookup only registers the target early.
        if (auto* effect = FormUtils::LookupRef<RE::EffectSetting>(name)) {
            MagicManager::RegisterDescriptionTarget(effect);
        } else {
            ConfigLog::Get()->warn("UpdateDescription: no MagicEffect found with EditorID '{}'", name);
        }

        return true;
    }

    ConfigLog::Get()->error("Unknown Mechanic '{}'", value);

    return false;
}

void MenuOptionManager::SetOptions(std::vector<OptionConfig> options) {
    allOptions = std::move(options);

    optionsByPage.clear();
    pages.clear();

    for (const auto& option : allOptions) {
        optionsByPage[option.page].push_back(option);
    }

    for (const auto& [page, unused] : optionsByPage) {
        pages.push_back(page);
    }

    std::sort(pages.begin(), pages.end());

    ConfigLog::Get()->info("Menu options resolved: {} page(s), {} option(s)", pages.size(), allOptions.size());
}

const std::vector<std::string>& MenuOptionManager::GetPages() { return pages; }

const std::vector<MenuOptionManager::OptionConfig>& MenuOptionManager::GetOptionsForPage(const std::string& page) {
    static const std::vector<OptionConfig> empty;

    auto it = optionsByPage.find(page);

    return it != optionsByPage.end() ? it->second : empty;
}

bool MenuOptionManager::ParseBlockedBy(const std::string& value, OptionConfig& option) {
    std::string type, rest;

    if (!ConfigUtils::SplitTypedReference(value, type, rest) || type != "MenuOption") {
        ConfigLog::Get()->error("Invalid BlockedBy '{}': expected a 'MenuOption:Name(Value)' reference", value);
        return false;
    }

    auto openParen = rest.find('(');

    if (openParen == std::string::npos || rest.back() != ')') {
        ConfigLog::Get()->error("Invalid BlockedBy '{}': missing required (Value)", value);
        return false;
    }

    std::string name = rest.substr(0, openParen);
    ConfigUtils::Trim(name);

    std::string valueText = rest.substr(openParen + 1, rest.size() - openParen - 2);
    ConfigUtils::Trim(valueText);

    if (name.empty()) {
        ConfigLog::Get()->error("Invalid BlockedBy '{}': empty MenuOption name", value);
        return false;
    }

    try {
        option.blockedByValue = std::stof(valueText);
    } catch (...) {
        ConfigLog::Get()->error("Invalid BlockedBy '{}': Value must be a number", value);
        return false;
    }

    option.blockedByOption = name;
    option.hasBlockedBy = true;

    return true;
}

void MenuOptionManager::ApplyMechanics(const std::vector<std::pair<std::string, float>>& changes) {
    for (const auto& option : allOptions) {
        float newValue = 0.0f;
        bool matched = false;

        for (const auto& [editorID, changedValue] : changes) {
            if (std::find(option.entryGlobals.begin(), option.entryGlobals.end(), editorID) !=
                option.entryGlobals.end()) {
                newValue = changedValue;
                matched = true;
                break;
            }
        }

        if (!matched) {
            continue;
        }

        for (const auto& mechanic : option.mechanics) {
            ApplyOneMechanic(mechanic, newValue);
        }
    }
}

// Re-applies EVERY option's Mechanic= using the CURRENT value of its Entry= Global (not a change). Covers
// RecalcSpell* persisting no effect on its own outside MagicManager's live map: without this, a cost configured in
// a previous session would revert to the .ini/vanilla default on the next boot until the player touched that slider
// again. Called once at kDataLoaded (after MagicManager::Install()) and again on every ReloadConfig().
void MenuOptionManager::ApplyAllMechanics() {
    for (const auto& option : allOptions) {
        if (option.mechanics.empty() || option.entryGlobals.empty()) {
            continue;
        }

        float currentValue = GetCurrentGlobalValue(option.entryGlobals[0]);

        for (const auto& mechanic : option.mechanics) {
            ApplyOneMechanic(mechanic, currentValue);
        }
    }
}

namespace {

    // True if 'text' is EXACTLY a Skill:... reference or a plain Global:EditorID: the two formats ParseTextValue handled
    // before expressions existed. Global: only counts as "plain" if what follows is a valid EditorID (letters/digits/
    // underscore); "Global:A - 5" isn't, and falls to the expression path.
    bool IsPlainSkillOrGlobalReference(const std::string& text) {
        if (text.rfind("Skill:", 0) == 0) {
            return true;
        }

        if (text.rfind("Global:", 0) != 0) {
            return false;
        }

        std::string id = text.substr(7);
        ConfigUtils::Trim(id);

        return !id.empty() &&
               std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
    }

}

bool MenuOptionManager::ParseTextValue(const std::string& value, TextValueSource& outSource) {
    std::string text = value;
    ConfigUtils::Trim(text);

    if (!IsPlainSkillOrGlobalReference(text)) {
        auto expression = std::make_shared<Expression::CompiledExpression>();

        if (!Expression::Compile(text, *expression)) {
            ConfigLog::Get()->error(
                "Invalid Value '{}': expected 'Skill:Name(Field)', 'Global:EditorID' or an arithmetic expression "
                "(ex: 100 - Global:MyGlobal)",
                value);
            return false;
        }

        outSource.type = TextValueSourceType::Expression;
        outSource.expression = expression;
        outSource.present = true;

        return true;
    }

    std::string type, rest;

    if (!ConfigUtils::SplitTypedReference(text, type, rest)) {
        ConfigLog::Get()->error("Invalid Value '{}': expected a 'Skill:Name(Field)' or 'Global:EditorID' reference", value);
        return false;
    }

    if (type == "Global") {
        ConfigUtils::Trim(rest);

        if (rest.empty()) {
            ConfigLog::Get()->error("Invalid Value '{}': empty Global EditorID", value);
            return false;
        }

        outSource.type = TextValueSourceType::Global;
        outSource.globalEditorID = rest;
        outSource.present = true;

        return true;
    }

    if (type != "Skill") {
        ConfigLog::Get()->error("Invalid Value '{}': expected a 'Skill:Name(Field)' or 'Global:EditorID' reference", value);
        return false;
    }

    auto openParen = rest.find('(');

    if (openParen == std::string::npos || rest.back() != ')') {
        ConfigLog::Get()->error("Invalid Value '{}': Skill: requires (Field)", value);
        return false;
    }

    std::string skillName = rest.substr(0, openParen);
    ConfigUtils::Trim(skillName);

    std::string fieldText = rest.substr(openParen + 1, rest.size() - openParen - 2);
    ConfigUtils::Trim(fieldText);

    if (skillName.empty()) {
        ConfigLog::Get()->error("Invalid Value '{}': empty Skill name", value);
        return false;
    }

    if (fieldText == "Level") {
        outSource.field = TextValueField::Level;
    } else if (fieldText == "CurrentXP") {
        outSource.field = TextValueField::CurrentXP;
    } else if (fieldText == "XPForNextLevel") {
        outSource.field = TextValueField::XPForNextLevel;
    } else {
        ConfigLog::Get()->error("Invalid Value '{}': unknown field '{}' (expected Level/CurrentXP/XPForNextLevel)", value,
                      fieldText);
        return false;
    }

    outSource.type = TextValueSourceType::Skill;
    outSource.skillName = skillName;
    outSource.present = true;

    return true;
}

void MenuOptionManager::SetHeaderCollapsed(const std::string& name, bool collapsed) {
    std::lock_guard lock(headerMutex);

    headerCollapsedState[name] = collapsed;
}

bool MenuOptionManager::IsHeaderCollapsed(const std::string& name) {
    std::lock_guard lock(headerMutex);

    auto it = headerCollapsedState.find(name);

    return it != headerCollapsedState.end() && it->second;
}

void MenuOptionManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                             std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("Failed to open Settings Menu collapsed-header record");
        return;
    }

    std::lock_guard lock(headerMutex);

    std::uint32_t count = static_cast<std::uint32_t>(headerCollapsedState.size());
    SerializationUtils::Write(serialization, count);

    for (const auto& [name, collapsed] : headerCollapsedState) {
        SerializationUtils::WriteString(serialization, name);
        SerializationUtils::Write(serialization, collapsed);
    }
}

void MenuOptionManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::lock_guard lock(headerMutex);

    std::uint32_t count = 0;

    if (!SerializationUtils::Read(serialization, count)) {
        return;
    }

    for (std::uint32_t i = 0; i < count; i++) {
        std::string name;
        bool collapsed = false;

        if (!SerializationUtils::ReadString(serialization, name) ||
            !SerializationUtils::Read(serialization, collapsed)) {
            logger::error("Settings Menu collapsed-header record ended unexpectedly");
            return;
        }

        headerCollapsedState[name] = collapsed;
    }
}

void MenuOptionManager::ClearRuntimeState() {
    std::lock_guard lock(headerMutex);

    headerCollapsedState.clear();
}