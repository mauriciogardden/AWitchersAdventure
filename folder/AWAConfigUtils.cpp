#include "AWAConfigUtils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <utility>

#include "AWAConfigLog.h"
#include "AWAFormUtils.h"
#include "SKSE/SKSE.h"

//
// Same redirection as AWAConfigManager.cpp -- parser logs go to
// AWitchersAdventure_INI.log, not the main log.
//
namespace logger {
    template <typename... Args>
    void info(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->info(fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void warn(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->warn(fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void error(fmt::format_string<Args...> fmt, Args&&... args) {
        ConfigLog::Get()->error(fmt, std::forward<Args>(args)...);
    }
}

void ConfigUtils::Trim(std::string& s) {
    auto first = s.find_first_not_of(" \t\r");

    if (first == std::string::npos) {
        s.clear();
        return;
    }

    auto last = s.find_last_not_of(" \t\r");

    s = s.substr(first, last - first + 1);
}

bool ConfigUtils::KeyEquals(const std::string& key, std::string_view expected) {
    if (key.size() != expected.size()) {
        return false;
    }

    for (std::size_t i = 0; i < key.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(key[i])) != std::tolower(static_cast<unsigned char>(expected[i]))) {
            return false;
        }
    }

    return true;
}

bool ConfigUtils::ParseBool(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    return value == "true" || value == "1" || value == "yes";
}

EquipSlot ConfigUtils::ParseSlot(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (value == "righthand") {
        return EquipSlot::RightHand;
    }

    if (value == "lefthand") {
        return EquipSlot::LeftHand;
    }

    if (value == "voice") {
        return EquipSlot::Voice;
    }

    logger::warn("Unknown slot '{}', defaulting to LeftHand", value);

    return EquipSlot::LeftHand;
}

CycleBehavior ConfigUtils::ParseCycleBehavior(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (value == "equip") {
        return CycleBehavior::Equip;
    }

    if (value == "select") {
        return CycleBehavior::Select;
    }

    if (value == "consume") {
        return CycleBehavior::Consume;
    }

    logger::warn("Unknown cycle behavior '{}'", value);

    return CycleBehavior::Equip;
}

PoisonApplyTarget ConfigUtils::ParseApplyOn(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (value == "lefthand") {
        return PoisonApplyTarget::LeftHand;
    }

    if (value == "righthand") {
        return PoisonApplyTarget::RightHand;
    }

    if (value == "bothhands") {
        return PoisonApplyTarget::BothHands;
    }

    if (value == "lasthand") {
        return PoisonApplyTarget::LastHand;
    }

    logger::warn("Unknown ApplyOn '{}', defaulting to RightHand", value);

    return PoisonApplyTarget::RightHand;
}

AutoApplyMode ConfigUtils::ParseAutoApplyMode(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (value == "automatic") {
        return AutoApplyMode::Automatic;
    }

    if (value == "askonce") {
        return AutoApplyMode::AskOnce;
    }

    if (value == "alwaysask") {
        return AutoApplyMode::AlwaysAsk;
    }

    logger::warn("Unknown AutoApplyMode '{}', defaulting to AlwaysAsk", value);

    return AutoApplyMode::AlwaysAsk;
}

void ConfigUtils::ParseKeyList(const std::string& value, std::vector<std::uint32_t>& outKeys) {
    outKeys.clear();

    std::stringstream ss(value);

    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        try {
            outKeys.push_back(static_cast<std::uint32_t>(std::stoi(token)));
        } catch (...) {
            logger::error("Invalid key '{}'", token);
        }
    }
}

void ConfigUtils::ParseNameList(const std::string& value, std::vector<std::string>& outNames) {
    outNames.clear();

    std::stringstream ss(value);

    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        if (!token.empty()) {
            outNames.push_back(token);
        }
    }
}

void ConfigUtils::ParsePositionalStringList(const std::string& value, std::vector<std::string>& outValues) {
    outValues.clear();

    std::stringstream ss(value);

    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        // Unlike ParseNameList, an empty token is NOT dropped: it keeps its position in the list (like
        // ParseNumericValueList with std::nullopt), just as an empty string, since a raw string has no
        // need to tell "empty" from "unparsed".
        outValues.push_back(token);
    }
}

bool ConfigUtils::ParsePluginFormRef(const std::string& value, std::string& outPlugin, RE::FormID& outFormID) {
    auto pipe = value.find('|');

    if (pipe == std::string::npos) {
        return false;
    }

    std::string plugin = value.substr(0, pipe);
    std::string hex = value.substr(pipe + 1);

    Trim(plugin);
    Trim(hex);

    if (plugin.empty() || hex.empty()) {
        return false;
    }

    try {
        outFormID = static_cast<RE::FormID>(std::stoul(hex, nullptr, 16));
    } catch (...) {
        return false;
    }

    outPlugin = plugin;

    return true;
}

bool ConfigUtils::ParseTriggerType(const std::string& token, TriggerType& outType) {
    if (token == "HitWeaponMelee") {
        outType = TriggerType::HitWeaponMelee;
        return true;
    }

    if (token == "HitWeaponMeleePowerAttack") {
        outType = TriggerType::HitWeaponMeleePowerAttack;
        return true;
    }

    if (token == "HitWeaponRanged") {
        outType = TriggerType::HitWeaponRanged;
        return true;
    }

    if (token == "HitMagicConcentration") {
        outType = TriggerType::HitMagicConcentration;
        return true;
    }

    if (token == "HitMagicNonConcentration") {
        outType = TriggerType::HitMagicNonConcentration;
        return true;
    }

    if (token == "SpellCastSelf") {
        outType = TriggerType::SpellCastSelf;
        return true;
    }

    if (token == "SpellCastNotSelf") {
        outType = TriggerType::SpellCastNotSelf;
        return true;
    }

    if (token == "MagicEffectApply") {
        outType = TriggerType::MagicEffectApply;
        return true;
    }

    if (token == "DrinkPotion") {
        outType = TriggerType::DrinkPotion;
        return true;
    }

    if (token == "DrinkPotionEarly") {
        outType = TriggerType::DrinkPotionEarly;
        return true;
    }

    if (token == "Poisoned") {
        outType = TriggerType::Poisoned;
        return true;
    }

    if (token == "ItemCrafted") {
        outType = TriggerType::ItemCrafted;
        return true;
    }

    if (token == "MagicEffectStart") {
        outType = TriggerType::MagicEffectStart;
        return true;
    }

    if (token == "MagicEffectEnd") {
        outType = TriggerType::MagicEffectEnd;
        return true;
    }

    if (token == "AfterTrigger") {
        outType = TriggerType::AfterTrigger;
        return true;
    }

    if (token == "DamageBlockedMelee") {
        outType = TriggerType::DamageBlockedMelee;
        return true;
    }

    if (token == "DamageBlockedRanged") {
        outType = TriggerType::DamageBlockedRanged;
        return true;
    }

    if (token == "DamageBlockedMagic") {
        outType = TriggerType::DamageBlockedMagic;
        return true;
    }

    if (token == "Kill") {
        outType = TriggerType::Kill;
        return true;
    }

    if (token == "SkinCreature") {
        outType = TriggerType::SkinCreature;
        return true;
    }

    if (token == "EnteredCombat") {
        outType = TriggerType::EnteredCombat;
        return true;
    }

    if (token == "ExitedCombat") {
        outType = TriggerType::ExitedCombat;
        return true;
    }

    if (token == "EnteredSearching") {
        outType = TriggerType::EnteredSearching;
        return true;
    }

    if (token == "ExitedSearching") {
        outType = TriggerType::ExitedSearching;
        return true;
    }

    if (token == "ActorKilled") {
        outType = TriggerType::ActorKilled;
        return true;
    }

    if (token == "DialogueStart") {
        outType = TriggerType::DialogueStart;
        return true;
    }

    if (token == "DialogueEnd") {
        outType = TriggerType::DialogueEnd;
        return true;
    }

    if (token == "None") {
        outType = TriggerType::None;
        return true;
    }

    return false;
}

//
// Splits value on top-level commas only -- a comma inside a
// "(...)" (ex: "HitWeaponMelee(IronSword,SteelSword)" or
// "Function:UpdateGlobal(Global:X, Global:X + Global:Y)") does NOT
// split the entry, since it's parenthesized data belonging to the
// token before it, not a new token. Shared by ParseTriggerEventList
// (splitting a TriggerEvent= list) and ParseTriggerEntryList
// (splitting an Entries=/EntriesFail= list, and each Function:'s own
// argument list) below -- anywhere a plain ParseNameList would break
// on an internal comma.
//
void ConfigUtils::SplitTopLevel(const std::string& value, std::vector<std::string>& outTokens) {
    outTokens.clear();

    std::string current;
    int depth = 0;

    for (char c : value) {
        if (c == '(') {
            depth++;
            current += c;
        } else if (c == ')') {
            if (depth > 0) {
                depth--;
            }
            current += c;
        } else if (c == ',' && depth == 0) {
            outTokens.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }

    outTokens.push_back(current);

    for (auto& token : outTokens) {
        Trim(token);
    }

    std::erase_if(outTokens, [](const std::string& token) { return token.empty(); });
}

void ConfigUtils::ParseTriggerEventList(const std::string& value, std::vector<TriggerEventFilter>& outEvents) {
    outEvents.clear();

    //
    // Can't just split the whole value on ',' with a plain
    // stringstream here -- "HitWeaponMelee(IronSword,SteelSword)"
    // has a comma INSIDE the parentheses that must NOT split this
    // into two separate entries. SplitTopLevel only splits at depth 0.
    //
    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    for (auto token : tokens) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        TriggerEventFilter filter;

        auto openParen = token.find('(');

        if (openParen != std::string::npos && !token.empty() && token.back() == ')') {
            std::string formList = token.substr(openParen + 1, token.size() - openParen - 2);

            ParseNameList(formList, filter.formEditorIDs);

            token = token.substr(0, openParen);
            Trim(token);
        }

        TriggerType type;

        if (ParseTriggerType(token, type)) {
            filter.type = type;
            outEvents.push_back(filter);
        } else {
            logger::warn("Unknown TriggerEvent value '{}'", token);
        }
    }
}

bool ConfigUtils::ParseTriggerActor(const std::string& token, TriggerActor& outActor) {
    if (token == "Source") {
        outActor = TriggerActor::Source;
        return true;
    }

    if (token == "Target") {
        outActor = TriggerActor::Target;
        return true;
    }

    return false;
}

bool ConfigUtils::ParseTriggerCounterMode(const std::string& token, TriggerCounterMode& outMode) {
    if (token == "Universal") {
        outMode = TriggerCounterMode::Universal;
        return true;
    }

    if (token == "PerTarget") {
        outMode = TriggerCounterMode::PerTarget;
        return true;
    }

    if (token == "PerTargetOnly") {
        outMode = TriggerCounterMode::PerTargetOnly;
        return true;
    }

    return false;
}

bool ConfigUtils::ParseTriggerChanceScope(const std::string& token, TriggerChanceScope& outScope) {
    if (token == "Source") {
        outScope = TriggerChanceScope::Source;
        return true;
    }

    if (token == "Target") {
        outScope = TriggerChanceScope::Target;
        return true;
    }

    if (token == "SourceTarget") {
        outScope = TriggerChanceScope::SourceTarget;
        return true;
    }

    if (token == "Universal") {
        outScope = TriggerChanceScope::Universal;
        return true;
    }

    return false;
}

namespace {
    // Splits 'text' on 'delimiter', ignoring delimiters inside parentheses (so "Perk:A(false, Arc)" stays whole).
    std::vector<std::string> SplitOutsideParens(const std::string& text, char delimiter) {
        std::vector<std::string> parts;
        std::string current;
        int depth = 0;

        for (char c : text) {
            if (c == '(') {
                depth++;
            } else if (c == ')' && depth > 0) {
                depth--;
            }

            if (c == delimiter && depth == 0) {
                parts.push_back(current);
                current.clear();
            } else {
                current += c;
            }
        }

        parts.push_back(current);

        return parts;
    }
}

std::vector<std::vector<std::string>> ConfigUtils::ParseGroupExpression(const std::string& value) {
    std::vector<std::vector<std::string>> groups;

    // Parenthesis-aware, so a term like "Value:Adrenaline(Global:A + Global:B)" keeps its ',' / '+' inside the "(...)".
    for (const auto& orTerm : SplitOutsideParens(value, ',')) {
        std::vector<std::string> andGroup;

        for (auto andTerm : SplitOutsideParens(orTerm, '+')) {
            Trim(andTerm);

            if (!andTerm.empty()) {
                andGroup.push_back(andTerm);
            }
        }

        if (!andGroup.empty()) {
            groups.push_back(andGroup);
        }
    }

    return groups;
}

bool ConfigUtils::ParseSkillXPCurve(const std::string& token, SkillXPCurve& outCurve) {
    if (token == "Linear") {
        outCurve = SkillXPCurve::Linear;
        return true;
    }

    if (token == "Power") {
        outCurve = SkillXPCurve::Power;
        return true;
    }

    return false;
}

void ConfigUtils::ParseSkillXPSourceList(const std::string& value, std::vector<SkillXPSource>& outSources) {
    outSources.clear();

    std::stringstream ss(value);
    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        auto openParen = token.find('(');

        if (openParen == std::string::npos || token.back() != ')') {
            logger::warn("XPSource entry '{}' is missing a required (XPAmount), ignoring this entry", token);
            continue;
        }

        std::string head = token.substr(0, openParen);
        Trim(head);

        std::string amountStr = token.substr(openParen + 1, token.size() - openParen - 2);
        Trim(amountStr);

        //
        // Optional "Type:FormEditorID" instead of plain "Type" --
        // decouples this source from Entries= (see the comment on
        // SkillXPSource::formEditorID).
        //
        std::string typeName = head;
        std::string formEditorID;

        auto colon = head.find(':');

        if (colon != std::string::npos) {
            typeName = head.substr(0, colon);
            formEditorID = head.substr(colon + 1);

            Trim(typeName);
            Trim(formEditorID);
        }

        TriggerType type;

        if (!ParseTriggerType(typeName, type)) {
            logger::warn("Unknown XPSource event '{}', ignoring this entry", typeName);
            continue;
        }

        try {
            SkillXPSource source;
            source.eventType = type;
            source.formEditorID = formEditorID;

            if (!ParseNumericValue(amountStr, source.xpAmount)) {
                logger::error("Invalid XP amount '{}' in XPSource entry '{}'", amountStr, token);
                continue;
            }

            outSources.push_back(source);
        } catch (...) {
            logger::error("Invalid XP amount '{}' in XPSource entry '{}'", amountStr, token);
        }
    }
}

void ConfigUtils::ParseSkillPriorityList(const std::string& value, std::vector<SkillPriorityEntry>& outPriorities) {
    outPriorities.clear();

    std::stringstream ss(value);
    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        auto openParen = token.find('(');

        if (openParen == std::string::npos || token.back() != ')') {
            logger::warn("Priority entry '{}' is missing a required (Number), ignoring this entry", token);
            continue;
        }

        std::string head = token.substr(0, openParen);
        Trim(head);

        std::string priorityStr = token.substr(openParen + 1, token.size() - openParen - 2);
        Trim(priorityStr);

        std::string type;
        std::string name;

        if (!SplitTypedReference(head, type, name) || (type != "Class" && type != "CombatStyle")) {
            logger::warn("Priority entry '{}' must use a 'Class:' or 'CombatStyle:' prefix, ignoring this entry",
                         token);
            continue;
        }

        try {
            SkillPriorityEntry priority;
            priority.type = type;
            priority.name = name;
            priority.priority = std::stof(priorityStr);

            outPriorities.push_back(priority);
        } catch (...) {
            logger::error("Invalid priority value '{}' in Priority entry '{}'", priorityStr, token);
        }
    }
}

bool ConfigUtils::ParseSkillLevelEffect(const std::string& value, SkillLevelEffectConfig& outEffect) {
    std::string text = value;
    Trim(text);

    auto openParen = text.find('(');

    if (openParen == std::string::npos || text.back() != ')') {
        logger::error("Invalid UpdateOnLevelUp '{}': missing required (Args)", value);
        return false;
    }

    std::string head = text.substr(0, openParen);
    Trim(head);

    std::string argsStr = text.substr(openParen + 1, text.size() - openParen - 2);
    Trim(argsStr);

    std::string type;
    std::string name;

    if (!SplitTypedReference(head, type, name) || (type != "Ability" && type != "Perk")) {
        logger::error("Invalid UpdateOnLevelUp '{}': must start with an 'Ability:' or 'Perk:' reference", value);
        return false;
    }

    outEffect.targetName = name;
    outEffect.isPerk = (type == "Perk");

    bool hasIndex = false;

    std::stringstream ss(argsStr);
    std::string arg;

    while (std::getline(ss, arg, ',')) {
        Trim(arg);

        if (arg.empty()) {
            continue;
        }

        auto eq = arg.find('=');

        if (eq == std::string::npos) {
            logger::warn("Ignoring malformed UpdateOnLevelUp argument '{}' in '{}'", arg, value);
            continue;
        }

        std::string argKey = arg.substr(0, eq);
        std::string argValue = arg.substr(eq + 1);
        Trim(argKey);
        Trim(argValue);

        //
        // Effect= (Ability) and Entry= (Perk) are the same underlying
        // 'index' field -- accepted interchangeably here, the
        // mismatch (ex: Effect= on a Perk: reference) is only warned
        // about below, once we know outEffect.isPerk for sure.
        //
        if (KeyEquals(argKey, "Effect") || KeyEquals(argKey, "Entry")) {
            try {
                outEffect.index = static_cast<std::size_t>(std::stoul(argValue));
                hasIndex = true;
            } catch (...) {
                logger::error("Invalid {} index '{}' in UpdateOnLevelUp '{}'", argKey, argValue, value);
                return false;
            }
        } else if (KeyEquals(argKey, "MagnitudePerLevel")) {
            if (!ParseNumericValue(argValue, outEffect.magnitudePerLevel)) {
                logger::error("Invalid MagnitudePerLevel '{}' in UpdateOnLevelUp '{}'", argValue, value);
                return false;
            }

            outEffect.hasMagnitudePerLevel = true;
        } else if (KeyEquals(argKey, "DurationPerLevel")) {
            if (!ParseNumericValue(argValue, outEffect.durationPerLevel)) {
                logger::error("Invalid DurationPerLevel '{}' in UpdateOnLevelUp '{}'", argValue, value);
                return false;
            }

            outEffect.hasDurationPerLevel = true;
        } else if (KeyEquals(argKey, "MagnitudeRoundDown")) {
            outEffect.magnitudeRoundDown = ParseBool(argValue);
        } else if (KeyEquals(argKey, "ValuePerLevel")) {
            if (!ParseNumericValue(argValue, outEffect.valuePerLevel)) {
                logger::error("Invalid ValuePerLevel '{}' in UpdateOnLevelUp '{}'", argValue, value);
                return false;
            }

            outEffect.hasValuePerLevel = true;
        } else if (KeyEquals(argKey, "ValueRoundDown")) {
            outEffect.valueRoundDown = ParseBool(argValue);
        } else {
            logger::warn("Unknown UpdateOnLevelUp argument '{}' in '{}', ignoring it", argKey, value);
        }
    }

    if (!hasIndex) {
        logger::error("Invalid UpdateOnLevelUp '{}': missing required {}=", value,
                      outEffect.isPerk ? "Entry" : "Effect");
        return false;
    }

    if (outEffect.isPerk) {
        if (outEffect.hasMagnitudePerLevel || outEffect.hasDurationPerLevel) {
            logger::warn(
                "UpdateOnLevelUp '{}': MagnitudePerLevel=/DurationPerLevel= don't apply to a Perk: reference, "
                "ignoring them (use ValuePerLevel= instead)",
                value);
        }

        if (!outEffect.hasValuePerLevel) {
            logger::error("Invalid UpdateOnLevelUp '{}': a Perk: reference needs ValuePerLevel=", value);
            return false;
        }
    } else {
        if (outEffect.hasValuePerLevel) {
            logger::warn(
                "UpdateOnLevelUp '{}': ValuePerLevel= doesn't apply to an Ability: reference, ignoring it (use "
                "MagnitudePerLevel=/DurationPerLevel= instead)",
                value);
        }

        if (!outEffect.hasMagnitudePerLevel && !outEffect.hasDurationPerLevel) {
            logger::error(
                "Invalid UpdateOnLevelUp '{}': an Ability: reference needs at least one of MagnitudePerLevel=/"
                "DurationPerLevel=",
                value);
            return false;
        }
    }

    return true;
}

bool ConfigUtils::ParseSkillTreePerkEntry(const std::string& value, SkillTreePerkEntry& outEntry) {
    std::string text = value;
    Trim(text);

    auto openParen = text.find('(');

    if (openParen == std::string::npos || text.back() != ')') {
        logger::error("Invalid SkillTree Perk= '{}': missing required (Args)", value);
        return false;
    }

    std::string head = text.substr(0, openParen);
    Trim(head);

    std::string type, name;

    if (!SplitTypedReference(head, type, name) || type != "Perk") {
        logger::error("Invalid SkillTree Perk= '{}': must start with a 'Perk:' reference", value);
        return false;
    }

    outEntry.perkName = name;

    std::string argsStr = text.substr(openParen + 1, text.size() - openParen - 2);
    Trim(argsStr);

    // Requires= is always the LAST argument (it has commas of its own, the OR separator): split it off
    // before any comma split.
    std::string requiresValue;
    bool hasRequires = false;

    auto requiresPos = argsStr.find("Requires=");

    if (requiresPos == std::string::npos) {
        requiresPos = argsStr.find("requires=");
    }

    if (requiresPos != std::string::npos) {
        hasRequires = true;
        requiresValue = argsStr.substr(requiresPos + 9);  // strlen("Requires=")
        Trim(requiresValue);

        argsStr = argsStr.substr(0, requiresPos);

        // Drop the comma that separated Requires= from the rest, if one is left.
        while (!argsStr.empty() &&
               (argsStr.back() == ',' || std::isspace(static_cast<unsigned char>(argsStr.back())))) {
            argsStr.pop_back();
        }
    }

    bool hasX = false, hasY = false;

    std::stringstream ss(argsStr);
    std::string arg;

    while (std::getline(ss, arg, ',')) {
        Trim(arg);

        if (arg.empty()) {
            continue;
        }

        auto eq = arg.find('=');

        if (eq == std::string::npos) {
            logger::warn("Ignoring malformed SkillTree Perk= argument '{}' in '{}'", arg, value);
            continue;
        }

        std::string argKey = arg.substr(0, eq);
        std::string argValue = arg.substr(eq + 1);
        Trim(argKey);
        Trim(argValue);

        try {
            if (KeyEquals(argKey, "X")) {
                outEntry.x = std::stoi(argValue);
                hasX = true;
            } else if (KeyEquals(argKey, "Y")) {
                outEntry.y = std::stoi(argValue);
                hasY = true;
            } else if (KeyEquals(argKey, "Level")) {
                outEntry.level = static_cast<std::uint32_t>(std::stoul(argValue));
            } else if (KeyEquals(argKey, "Radius")) {
                outEntry.radius = std::stof(argValue);

                if (outEntry.radius < 0.0f) {
                    logger::warn("Negative Radius= in SkillTree Perk= '{}', ignoring it", value);
                    outEntry.radius = 0.0f;
                }
            } else {
                logger::warn("Unknown SkillTree Perk= argument '{}' in '{}'", argKey, value);
            }
        } catch (...) {
            logger::error("Invalid numeric value '{}' for '{}' in SkillTree Perk= '{}'", argValue, argKey, value);
            return false;
        }
    }

    if (!hasX || !hasY) {
        logger::error("SkillTree Perk= '{}': missing required X=/Y=", value);
        return false;
    }

    if (hasRequires) {
        // OR groups (','), each an AND of terms ('+'). Each term must be "Perk:EditorID", optionally followed by
        // "(options)" (see the header). A term with a wrong/missing prefix is dropped with a warning. A term
        // marked (false) is kept as a link only (drawn, not required); a group left with no required term is
        // dropped.
        for (const auto& orTerm : SplitOutsideParens(requiresValue, ',')) {
            std::vector<std::string> andGroup;

            for (auto andTerm : SplitOutsideParens(orTerm, '+')) {
                Trim(andTerm);

                if (andTerm.empty()) {
                    continue;
                }

                std::string refText = andTerm;
                bool required = true;
                SkillTreeLinkStyle style = SkillTreeLinkStyle::Straight;
                auto optOpen = andTerm.find('(');

                if (optOpen != std::string::npos) {
                    if (andTerm.back() != ')') {
                        logger::warn("Ignoring Requires= token '{}' in SkillTree Perk= '{}': missing ')'", andTerm,
                                     value);
                        continue;
                    }

                    refText = andTerm.substr(0, optOpen);
                    Trim(refText);

                    std::string optsText = andTerm.substr(optOpen + 1, andTerm.size() - optOpen - 2);

                    for (auto opt : SplitOutsideParens(optsText, ',')) {
                        Trim(opt);
                        std::transform(opt.begin(), opt.end(), opt.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                        if (opt.empty()) {
                            continue;
                        }

                        if (opt == "true") {
                            required = true;
                        } else if (opt == "false") {
                            required = false;
                        } else if (opt == "straight") {
                            style = SkillTreeLinkStyle::Straight;
                        } else if (opt == "arc") {
                            style = SkillTreeLinkStyle::Arc;
                        } else if (opt == "arcinverted") {
                            style = SkillTreeLinkStyle::ArcInverted;
                        } else {
                            logger::warn(
                                "Unknown Requires= option '{}' in '{}' (SkillTree Perk= '{}'): expected true/false "
                                "or Straight/Arc/ArcInverted",
                                opt, andTerm, value);
                        }
                    }
                }

                std::string reqType, reqName;

                if (!SplitTypedReference(refText, reqType, reqName) || reqType != "Perk") {
                    logger::warn("Ignoring invalid Requires= token '{}' in SkillTree Perk= '{}'", andTerm, value);
                    continue;
                }

                outEntry.links.push_back({reqName, style});

                if (required) {
                    andGroup.push_back(reqName);
                }
            }

            if (!andGroup.empty()) {
                outEntry.requirements.push_back(std::move(andGroup));
            }
        }
    }

    return true;
}

bool ConfigUtils::ParseSkillNPCPerkLevel(const std::string& value, SkillNPCPerkEntry& outEntry) {
    std::string text = value;
    Trim(text);

    if (text.empty() || text.front() != '(') {
        logger::error("Invalid Level= '{}': must start with '(N)'", value);
        return false;
    }

    auto closeParen = text.find(')');

    if (closeParen == std::string::npos) {
        logger::error("Invalid Level= '{}': missing closing ')'", value);
        return false;
    }

    std::string levelStr = text.substr(1, closeParen - 1);
    Trim(levelStr);

    try {
        outEntry.level = static_cast<std::uint32_t>(std::stoul(levelStr));
    } catch (...) {
        logger::error("Invalid level '{}' in Level= '{}'", levelStr, value);
        return false;
    }

    std::string rest = text.substr(closeParen + 1);
    Trim(rest);

    std::string type, name;

    if (!SplitTypedReference(rest, type, name) || type != "Perk") {
        logger::error("Invalid Level= '{}': must be followed by a 'Perk:' reference", value);
        return false;
    }

    outEntry.perkName = name;

    return true;
}

bool ConfigUtils::ParseValueCondition(const std::string& entry, std::string_view expectedType,
                                      ValueCondition& outCondition) {
    std::string andTerm = entry;
    Trim(andTerm);

    auto openParen = andTerm.find('(');

    if (andTerm.empty() || openParen == std::string::npos || andTerm.back() != ')') {
        logger::warn("Entry '{}' is missing a required (Threshold), ignoring this entry", andTerm);
        return false;
    }

    std::string head = andTerm.substr(0, openParen);
    Trim(head);

    std::string thresholdStr = andTerm.substr(openParen + 1, andTerm.size() - openParen - 2);
    Trim(thresholdStr);

    //
    // Trailing "%" (ex: "(50%)" or "(Global:MyThreshold%)") --
    // strip it and remember it as a percentage threshold
    // instead of an absolute one (see ValueCondition::isPercent
    // for what that means per field). Works the same whether
    // the rest is a literal or a Global.
    //
    bool isPercent = false;

    if (!thresholdStr.empty() && thresholdStr.back() == '%') {
        isPercent = true;
        thresholdStr.pop_back();
        Trim(thresholdStr);
    }

    std::string type;
    std::string name;

    if (!SplitTypedReference(head, type, name) || type != expectedType) {
        logger::warn("Entry '{}' must use the '{}:' prefix, ignoring this entry", andTerm, expectedType);
        return false;
    }

    ValueCondition condition;
    condition.valueName = name;
    condition.isPercent = isPercent;

    if (!ParseNumericValue(thresholdStr, condition.threshold)) {
        logger::error("Invalid threshold '{}' in entry '{}'", thresholdStr, andTerm);
        return false;
    }

    outCondition = condition;

    return true;
}

std::vector<std::vector<ValueCondition>> ConfigUtils::ParseValueConditionGroupExpression(
    const std::string& value, std::string_view expectedType) {
    std::vector<std::vector<ValueCondition>> groups;

    for (const auto& orTerm : SplitOutsideParens(value, ',')) {
        std::vector<ValueCondition> andGroup;

        for (auto andTerm : SplitOutsideParens(orTerm, '+')) {
            Trim(andTerm);

            if (andTerm.empty()) {
                continue;
            }

            ValueCondition condition;

            if (ParseValueCondition(andTerm, expectedType, condition)) {
                andGroup.push_back(condition);
            }
        }

        if (!andGroup.empty()) {
            groups.push_back(andGroup);
        }
    }

    return groups;
}

bool ConfigUtils::ParseValueRule(const std::string& value, ValueRule& outRule) {
    std::string text = value;
    Trim(text);

    //
    // Optional trailing "Condition=Name" or "Condition=Name(Arg)" --
    // chopped off first so it doesn't get swept into the expression
    // text below. The "(Arg)" part is optional -- conditions that take
    // no argument (NotInCombat/InCombat) just leave conditionArg empty.
    //
    auto conditionPos = text.find("Condition=");

    if (conditionPos != std::string::npos) {
        std::string conditionText = text.substr(conditionPos + 10);
        Trim(conditionText);

        text = text.substr(0, conditionPos);
        Trim(text);

        //
        // Condition= takes one or more entries separated by commas (ALL
        // must hold), each "Name", "Name(Arg)" or "!Name(Arg)" ("!" =
        // negated). Only commas OUTSIDE the parentheses split entries.
        //
        std::vector<std::string> parts;
        std::string current;
        int depth = 0;

        for (char c : conditionText) {
            if (c == '(') {
                ++depth;
            } else if (c == ')' && depth > 0) {
                --depth;
            }

            if (c == ',' && depth == 0) {
                parts.push_back(current);
                current.clear();
            } else {
                current += c;
            }
        }

        parts.push_back(current);

        for (auto& part : parts) {
            Trim(part);

            if (part.empty()) {
                continue;
            }

            ValueRuleCondition condition;

            if (part[0] == '!') {
                condition.negate = true;
                part.erase(0, 1);
                Trim(part);
            }

            auto condOpenParen = part.find('(');

            if (condOpenParen != std::string::npos && !part.empty() && part.back() == ')') {
                condition.arg = part.substr(condOpenParen + 1, part.size() - condOpenParen - 2);
                Trim(condition.arg);

                part = part.substr(0, condOpenParen);
                Trim(part);
            }

            condition.name = part;

            if (condition.name.empty()) {
                logger::error("Invalid Rule '{}': empty entry in Condition=", value);
                continue;
            }

            outRule.conditions.push_back(std::move(condition));
        }

        if (!outRule.conditions.empty()) {
            outRule.condition = outRule.conditions.front().name;
            outRule.conditionArg = outRule.conditions.front().arg;
        }
    }

    size_t searchFrom = 0;
    auto firstParen = text.find('(');
    auto firstColon = text.find(':');

    if (firstParen != std::string::npos && (firstColon == std::string::npos || firstParen < firstColon)) {
        auto closeParen = text.find(')', firstParen);

        if (closeParen == std::string::npos) {
            logger::error("Invalid Rule '{}': missing ')'", value);
            return false;
        }

        searchFrom = closeParen + 1;
    }

    auto colonPos = text.find(':', searchFrom);

    if (colonPos == std::string::npos) {
        logger::error("Invalid Rule '{}': missing ':' between the event and the expression", value);
        return false;
    }

    std::string head = text.substr(0, colonPos);
    Trim(head);

    outRule.expression = text.substr(colonPos + 1);
    Trim(outRule.expression);

    if (outRule.expression.empty()) {
        logger::error("Invalid Rule '{}': empty expression", value);
        return false;
    }

    auto openParen = head.find('(');

    if (openParen != std::string::npos && !head.empty() && head.back() == ')') {
        outRule.eventArg = head.substr(openParen + 1, head.size() - openParen - 2);
        Trim(outRule.eventArg);

        head = head.substr(0, openParen);
        Trim(head);
    }

    if (head == "Every") {
        outRule.event = ValueEventType::Every;
    } else if (head == "DrinkPotion") {
        outRule.event = ValueEventType::DrinkPotion;
    } else if (head == "Poisoned") {
        outRule.event = ValueEventType::Poisoned;
    } else {
        //
        // Anything else is checked against the same TriggerType
        // vocabulary Trigger's TriggerEvent= and Skill's XPSource=
        // use (HitWeaponMelee, SpellCastSelf, MagicEffectApply, ...).
        // Note this replaces the old bare "OnHit" event name -- existing
        // .ini files need to be updated to name the specific Hit*
        // event(s) they actually want (ex: OnHit -> HitWeaponMelee, or
        // one Rule= line per Hit* type if more than one applied before).
        //
        TriggerType type;

        if (!ParseTriggerType(head, type)) {
            logger::error("Unknown Rule event '{}'", head);
            return false;
        }

        outRule.event = ValueEventType::TriggerEvent;
        outRule.triggerType = type;
    }

    return true;
}

bool ConfigUtils::ParseValueThresholdRange(const std::string& value, ValueThresholdRange& outRange) {
    std::stringstream ss(value);
    std::string rangeToken;

    if (!std::getline(ss, rangeToken, ',')) {
        logger::error("Invalid Threshold '{}': missing Min-Max range", value);
        return false;
    }

    Trim(rangeToken);

    auto dash = rangeToken.find('-');

    if (dash == std::string::npos || dash == 0) {
        logger::error("Invalid Threshold range '{}': expected Min-Max", rangeToken);
        return false;
    }

    std::string minStr = rangeToken.substr(0, dash);
    std::string maxStr = rangeToken.substr(dash + 1);
    Trim(minStr);
    Trim(maxStr);

    if (!ParseNumericValue(minStr, outRange.minValue) || !ParseNumericValue(maxStr, outRange.maxValue)) {
        logger::error("Invalid Threshold range '{}'", rangeToken);
        return false;
    }

    std::string name;

    while (std::getline(ss, name, ',')) {
        Trim(name);

        if (!name.empty()) {
            outRange.effectNames.push_back(name);
        }
    }

    if (outRange.effectNames.empty()) {
        logger::warn("Threshold '{}' has a range but no effect names", value);
    }

    return true;
}

void ConfigUtils::ParseNumericValueList(const std::string& value, std::vector<std::optional<NumericValue>>& outValues) {
    outValues.clear();

    std::stringstream ss(value);

    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        if (token.empty()) {
            outValues.push_back(std::nullopt);
            continue;
        }

        NumericValue parsed;

        if (ParseNumericValue(token, parsed)) {
            outValues.push_back(parsed);
        } else {
            logger::error("Invalid numeric value '{}' in list '{}', skipping this position", token, value);

            outValues.push_back(std::nullopt);
        }
    }
}

bool ConfigUtils::ParseNumericValue(const std::string& value, NumericValue& outValue) {
    std::string text = value;
    Trim(text);

    constexpr std::string_view globalPrefix = "Global:";

    if (text.rfind(globalPrefix, 0) != 0) {
        //
        // Plain literal -- same as every numeric field before this
        // type existed.
        //
        try {
            outValue.literal = std::stof(text);
        } catch (...) {
            logger::error("Invalid number '{}'", value);
            return false;
        }

        outValue.globalEditorID.clear();
        outValue.multiplier = 1.0f;

        return true;
    }

    std::string rest = text.substr(globalPrefix.size());

    //
    // Optional "*Multiplier" or "/Divisor" suffix -- whichever comes
    // first wins if someone writes both (unlikely). Neither present ->
    // multiplier stays 1.0 (no-op).
    //
    auto mulPos = rest.find('*');
    auto divPos = rest.find('/');

    outValue.multiplier = 1.0f;

    if (mulPos != std::string::npos && (divPos == std::string::npos || mulPos < divPos)) {
        std::string multStr = rest.substr(mulPos + 1);
        Trim(multStr);
        rest = rest.substr(0, mulPos);

        if (multStr.rfind(globalPrefix, 0) == 0) {
            outValue.multiplierGlobalEditorID = multStr.substr(globalPrefix.size());
            Trim(outValue.multiplierGlobalEditorID);
            outValue.multiplierIsDivisor = false;

            if (outValue.multiplierGlobalEditorID.empty()) {
                logger::error("Empty multiplier Global EditorID in NumericValue '{}'", value);
            }
        } else {
            try {
                outValue.multiplier = std::stof(multStr);
            } catch (...) {
                logger::error("Invalid multiplier '{}' in NumericValue '{}'", multStr, value);
            }
        }
    } else if (divPos != std::string::npos) {
        std::string divStr = rest.substr(divPos + 1);
        Trim(divStr);
        rest = rest.substr(0, divPos);

        if (divStr.rfind(globalPrefix, 0) == 0) {
            outValue.multiplierGlobalEditorID = divStr.substr(globalPrefix.size());
            Trim(outValue.multiplierGlobalEditorID);
            outValue.multiplierIsDivisor = true;

            if (outValue.multiplierGlobalEditorID.empty()) {
                logger::error("Empty divisor Global EditorID in NumericValue '{}'", value);
            }
        } else {
            try {
                float divisor = std::stof(divStr);

                if (divisor == 0.0f) {
                    logger::error("Divisor is zero in NumericValue '{}', ignoring it", value);
                } else {
                    outValue.multiplier = 1.0f / divisor;
                }
            } catch (...) {
                logger::error("Invalid divisor '{}' in NumericValue '{}'", divStr, value);
            }
        }
    }

    Trim(rest);
    outValue.globalEditorID = rest;
    outValue.literal = 0.0f;

    if (outValue.globalEditorID.empty()) {
        logger::error("Empty Global EditorID in NumericValue '{}'", value);
        return false;
    }

    return true;
}

void ConfigUtils::ResolveNumericValue(NumericValue& value) {
    if (value.globalEditorID.empty()) {
        return;
    }

    value.resolvedGlobal = FormUtils::LookupRef<RE::TESGlobal>(value.globalEditorID);

    if (!value.resolvedGlobal) {
        logger::warn("Could not resolve Global '{}'", value.globalEditorID);
    }

    if (!value.multiplierGlobalEditorID.empty()) {
        value.multiplierResolvedGlobal = FormUtils::LookupRef<RE::TESGlobal>(value.multiplierGlobalEditorID);

        if (!value.multiplierResolvedGlobal) {
            logger::warn("Could not resolve multiplier Global '{}'", value.multiplierGlobalEditorID);
        }
    }
}

float ConfigUtils::GetNumericValue(const NumericValue& value) {
    if (!value.resolvedGlobal) {
        return value.literal;
    }

    float factor = value.multiplier;

    if (value.multiplierResolvedGlobal) {
        float multGlobalValue = value.multiplierResolvedGlobal->value;

        if (value.multiplierIsDivisor) {
            //
            // Zero divisor at runtime (Global changed live via the
            // Settings Menu, ex.) -- same "ignore it" behavior as a
            // literal zero divisor at parse time, just re-checked
            // every call since the Global can change.
            //
            factor = (multGlobalValue != 0.0f) ? (1.0f / multGlobalValue) : 1.0f;
        } else {
            factor = multGlobalValue;
        }
    }

    return value.resolvedGlobal->value * factor;
}

bool ConfigUtils::SplitTypedReference(const std::string& value, std::string& outType, std::string& outName) {
    auto colon = value.find(':');

    if (colon == std::string::npos) {
        return false;
    }

    outType = value.substr(0, colon);
    outName = value.substr(colon + 1);

    Trim(outType);
    Trim(outName);

    return !outType.empty() && !outName.empty();
}

void ConfigUtils::ParseTriggerEntryList(const std::string& value, std::vector<AbilityReference>& outAbilities,
                                        std::vector<FunctionCallRef>& outFunctions, const std::string& context) {
    outAbilities.clear();
    outFunctions.clear();

    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    static constexpr std::string_view functionPrefix = "Function:";

    for (const auto& token : tokens) {
        if (token.size() > functionPrefix.size() &&
            std::string_view(token).substr(0, functionPrefix.size()) == functionPrefix) {
            std::string rest = token.substr(functionPrefix.size());
            Trim(rest);

            auto openParen = rest.find('(');

            if (openParen == std::string::npos || rest.empty() || rest.back() != ')') {
                logger::warn("Entry '{}' in {} is a Function: but is missing its '(...)' argument list, ignoring it",
                             token, context);
                continue;
            }

            FunctionCallRef call;
            call.name = rest.substr(0, openParen);
            Trim(call.name);

            if (call.name.empty()) {
                logger::warn("Entry '{}' in {} is a Function: with no name, ignoring it", token, context);
                continue;
            }

            std::string argsText = rest.substr(openParen + 1, rest.size() - openParen - 2);
            SplitTopLevel(argsText, call.rawArgs);

            outFunctions.push_back(std::move(call));
            continue;
        }

        AbilityReference ref;

        if (!SplitTypedReference(token, ref.type, ref.editorID)) {
            logger::warn("Entry '{}' in {} must use a 'Type:' prefix, ignoring it", token, context);
            continue;
        }

        outAbilities.push_back(std::move(ref));
    }
}

bool ConfigUtils::ParseCostAVGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context) {
    std::string text = value;
    Trim(text);

    auto openParen = text.find('(');

    if (openParen == std::string::npos || text.back() != ')') {
        logger::error("Invalid CostAV '{}' in {}: Global form requires (\"AVName\")", value, context);
        return false;
    }

    std::string name = text.substr(0, openParen);
    Trim(name);

    std::string arg = text.substr(openParen + 1, text.size() - openParen - 2);
    Trim(arg);

    if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') {
        arg = arg.substr(1, arg.size() - 2);
    }

    float code;

    if (arg == "Magicka") {
        code = 0.0f;
    } else if (arg == "Stamina") {
        code = 1.0f;
    } else if (arg == "Health") {
        code = 2.0f;
    } else {
        logger::error("Invalid CostAV '{}' in {}: unknown Actor Value '{}' (expected Magicka/Stamina/Health)", value,
                      context, arg);
        return false;
    }

    if (name.empty()) {
        logger::error("Invalid CostAV '{}' in {}: empty Global EditorID", value, context);
        return false;
    }

    outCode.literal = code;
    outCode.globalEditorID = name;
    outCode.multiplier = 1.0f;
    outCode.resolvedGlobal = nullptr;

    return true;
}

namespace {
    //
    // Shared body of ParseAutoApplyGlobalForm/ParseAutoApplyModeGlobalForm:
    // "Name("Word")" -> outCode (literal = code of Word, globalEditorID =
    // Name). 'table' maps each accepted word (case-insensitive) to its code.
    //
    bool ParseGlobalCodeForm(const std::string& value, NumericValue& outCode, const std::string& context,
                             const char* key, const char* expected,
                             std::initializer_list<std::pair<const char*, float>> table) {
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };

        std::string text = value;
        ConfigUtils::Trim(text);

        auto openParen = text.find('(');

        if (openParen == std::string::npos || text.back() != ')') {
            logger::error("Invalid {} '{}' in {}: Global form requires (\"{}\")", key, value, context, expected);
            return false;
        }

        std::string name = text.substr(0, openParen);
        ConfigUtils::Trim(name);

        std::string arg = text.substr(openParen + 1, text.size() - openParen - 2);
        ConfigUtils::Trim(arg);

        if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') {
            arg = arg.substr(1, arg.size() - 2);
        }

        const std::string wanted = lower(arg);

        float code = 0.0f;
        bool found = false;

        for (const auto& [label, labelCode] : table) {
            if (wanted == lower(label)) {
                code = labelCode;
                found = true;
                break;
            }
        }

        if (!found) {
            logger::error("Invalid {} '{}' in {}: unknown value '{}' (expected {})", key, value, context, arg,
                          expected);
            return false;
        }

        if (name.empty()) {
            logger::error("Invalid {} '{}' in {}: empty Global EditorID", key, value, context);
            return false;
        }

        outCode.literal = code;
        outCode.globalEditorID = name;
        outCode.multiplier = 1.0f;
        outCode.resolvedGlobal = nullptr;

        return true;
    }
}

bool ConfigUtils::ParseAutoApplyGlobalForm(const std::string& value, NumericValue& outCode,
                                           const std::string& context) {
    return ParseGlobalCodeForm(value, outCode, context, "AutoApply", "True\" or \"False",
                               {{"True", 1.0f}, {"False", 0.0f}});
}

bool ConfigUtils::ParseAutoApplyModeGlobalForm(const std::string& value, NumericValue& outCode,
                                               const std::string& context) {
    return ParseGlobalCodeForm(value, outCode, context, "AutoApplyMode", "Automatic\", \"AskOnce\" or \"AlwaysAsk",
                               {{"Automatic", 0.0f}, {"AskOnce", 1.0f}, {"AlwaysAsk", 2.0f}});
}

namespace {
    //
    // Shared body of the HUD*Field parsers: either a plain word ("Always") or
    // "Global:Name("Word")". The Global form reuses ParseGlobalCodeForm;
    // the plain form just fills literal and clears any Global.
    //
    bool ParseHybridCodeField(const std::string& value, NumericValue& outCode, const std::string& context,
                              const char* key, const char* expected,
                              std::initializer_list<std::pair<const char*, float>> table) {
        std::string text = value;
        ConfigUtils::Trim(text);

        if (text.empty()) {
            logger::error("Invalid {} in {}: empty value (expected \"{}\")", key, context, expected);
            return false;
        }

        if (text.find(':') != std::string::npos) {
            std::string type, rest;

            if (!ConfigUtils::SplitTypedReference(text, type, rest) || type != "Global") {
                logger::error("Invalid {} '{}' in {}: expected \"{}\" or Global:Name(\"{}\")", key, value, context,
                              expected, expected);
                return false;
            }

            return ParseGlobalCodeForm(rest, outCode, context, key, expected, table);
        }

        std::string wanted = text;
        std::transform(wanted.begin(), wanted.end(), wanted.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        for (const auto& [label, labelCode] : table) {
            std::string lowerLabel = label;
            std::transform(lowerLabel.begin(), lowerLabel.end(), lowerLabel.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            if (wanted == lowerLabel) {
                outCode = NumericValue{};
                outCode.literal = labelCode;
                return true;
            }
        }

        logger::error("Invalid {} '{}' in {}: unknown value (expected \"{}\")", key, value, context, expected);
        return false;
    }
}

bool ConfigUtils::ParseHUDPersistenceModeField(const std::string& value, NumericValue& outCode,
                                               const std::string& context) {
    return ParseHybridCodeField(value, outCode, context, "HUDPersistenceMode", "Flash\", \"Vanilla\" or \"Always",
                                {{"Flash", 0.0f}, {"Vanilla", 1.0f}, {"Always", 2.0f}});
}

bool ConfigUtils::ParseHUDIconModeField(const std::string& value, NumericValue& outCode, const std::string& context) {
    return ParseHybridCodeField(
        value, outCode, context, "HUDIconMode", "Off\", \"LeftUp\" or \"RightDown",
        {{"Off", 0.0f}, {"LeftUp", 1.0f}, {"RightDown", 2.0f}, {"Left", 1.0f}, {"Right", 2.0f}});
}

bool ConfigUtils::ParseHUDDirectionField(const std::string& value, NumericValue& outCode, const std::string& context) {
    return ParseHybridCodeField(value, outCode, context, "HUDDirection", "Horizontal\" or \"Vertical",
                                {{"Horizontal", 0.0f}, {"Vertical", 1.0f}});
}

std::string ConfigUtils::HUDPersistenceModeFromCode(float code) {
    switch (static_cast<int>(std::lround(code))) {
        case 0:
            return "flash";
        case 2:
            return "always";
        default:
            return "vanilla";
    }
}

std::string ConfigUtils::HUDIconModeFromCode(float code) {
    switch (static_cast<int>(std::lround(code))) {
        case 0:
            return "off";
        case 2:
            return "rightdown";
        default:
            return "leftup";
    }
}

std::string ConfigUtils::HUDDirectionFromCode(float code) {
    return static_cast<int>(std::lround(code)) == 1 ? "vertical" : "horizontal";
}

AutoApplyMode ConfigUtils::AutoApplyModeFromCode(int code) {
    switch (code) {
        case 0:
            return AutoApplyMode::Automatic;
        case 1:
            return AutoApplyMode::AskOnce;
        default:
            return AutoApplyMode::AlwaysAsk;
    }
}

RE::ActorValue ConfigUtils::CostAVCodeToActorValue(float code) {
    int rounded = static_cast<int>(std::lround(code));

    switch (rounded) {
        case 1:
            return RE::ActorValue::kStamina;
        case 2:
            return RE::ActorValue::kHealth;
        default:
            return RE::ActorValue::kNone;
    }
}

bool ConfigUtils::ParseXPCurveGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context) {
    std::string text = value;
    Trim(text);

    auto openParen = text.find('(');

    if (openParen == std::string::npos || text.back() != ')') {
        logger::error("Invalid XPCurve '{}' in {}: Global form requires (\"CurveName\")", value, context);
        return false;
    }

    std::string name = text.substr(0, openParen);
    Trim(name);

    std::string arg = text.substr(openParen + 1, text.size() - openParen - 2);
    Trim(arg);

    if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') {
        arg = arg.substr(1, arg.size() - 2);
    }

    float code;

    if (arg == "Linear") {
        code = 0.0f;
    } else if (arg == "Power") {
        code = 1.0f;
    } else {
        logger::error("Invalid XPCurve '{}' in {}: unknown curve '{}' (expected Linear/Power)", value, context, arg);
        return false;
    }

    if (name.empty()) {
        logger::error("Invalid XPCurve '{}' in {}: empty Global EditorID", value, context);
        return false;
    }

    outCode.literal = code;
    outCode.globalEditorID = name;
    outCode.multiplier = 1.0f;
    outCode.resolvedGlobal = nullptr;

    return true;
}

SkillXPCurve ConfigUtils::XPCurveCodeToEnum(float code) {
    int rounded = static_cast<int>(std::lround(code));

    return (rounded == 1) ? SkillXPCurve::Power : SkillXPCurve::Linear;
}

void ConfigUtils::ParseSkillDescriptionGateList(const std::string& value,
                                                std::vector<SkillEffectDescriptionGate>& outGates) {
    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    for (auto token : tokens) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        auto openParen = token.find('(');

        if (openParen == std::string::npos || token.back() != ')') {
            logger::warn("Invalid BlockEffectDescription entry '{}': missing required (Level)", token);
            continue;
        }

        std::string head = token.substr(0, openParen);
        Trim(head);

        std::string levelStr = token.substr(openParen + 1, token.size() - openParen - 2);
        Trim(levelStr);

        std::string type, name;

        if (!SplitTypedReference(head, type, name) || type != "MagicEffect") {
            logger::warn("Invalid BlockEffectDescription entry '{}': must be a 'MagicEffect:Name' reference", token);
            continue;
        }

        SkillEffectDescriptionGate gate;
        gate.effectName = name;

        try {
            gate.requiredLevel = static_cast<std::uint32_t>(std::stoul(levelStr));
        } catch (...) {
            logger::error("Invalid level '{}' in BlockEffectDescription entry '{}'", levelStr, token);
            continue;
        }

        outGates.push_back(gate);
    }
}

void ConfigUtils::ParsePerkDescriptionGateList(const std::string& value,
                                               std::vector<PerkEffectDescriptionGate>& outGates) {
    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    for (auto token : tokens) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        auto openParen = token.find('(');

        if (openParen == std::string::npos || token.back() != ')') {
            logger::warn("Invalid BlockEffectDescription entry '{}': missing required (Have/NotHave)", token);
            continue;
        }

        std::string head = token.substr(0, openParen);
        Trim(head);

        std::string modeStr = token.substr(openParen + 1, token.size() - openParen - 2);
        Trim(modeStr);

        std::string type, name;

        if (!SplitTypedReference(head, type, name) || type != "MagicEffect") {
            logger::warn("Invalid BlockEffectDescription entry '{}': must be a 'MagicEffect:Name' reference", token);
            continue;
        }

        PerkEffectDescriptionGate gate;
        gate.effectName = name;

        if (KeyEquals(modeStr, "Have")) {
            gate.blockWhileOwned = true;
        } else if (KeyEquals(modeStr, "NotHave")) {
            gate.blockWhileOwned = false;
        } else {
            logger::error("Invalid mode '{}' in BlockEffectDescription entry '{}': expected Have or NotHave", modeStr,
                          token);
            continue;
        }

        outGates.push_back(gate);
    }
}

void ConfigUtils::ParseFormTransformOutcomeList(const std::string& value,
                                                std::vector<FormTransformOutcome>& outOutcomes) {
    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    for (auto token : tokens) {
        Trim(token);
        if (token.empty()) continue;

        auto openParen = token.find('(');
        if (openParen == std::string::npos || token.back() != ')') {
            logger::warn("Invalid ChangeTo entry '{}': missing required (Weight)", token);
            continue;
        }

        std::string head = token.substr(0, openParen);
        Trim(head);
        std::string weightStr = token.substr(openParen + 1, token.size() - openParen - 2);
        Trim(weightStr);

        std::string type, name;
        if (!SplitTypedReference(head, type, name) || type != "Form") {
            logger::warn("Invalid ChangeTo entry '{}': must be a 'Form:Name' reference", token);
            continue;
        }

        FormTransformOutcome outcome;
        outcome.formEditorID = name;

        if (!ParseNumericValue(weightStr, outcome.weight)) {
            logger::error("Invalid weight '{}' in ChangeTo entry '{}'", weightStr, token);
            continue;
        }

        outOutcomes.push_back(outcome);
    }
}

bool ConfigUtils::ParseSkillGlobalUpdate(const std::string& value, SkillGlobalUpdateConfig& outUpdate) {
    std::vector<std::string> tokens;
    SplitTopLevel(value, tokens);

    if (tokens.size() < 2) {
        logger::error("Invalid Function:UpdateGlobal args '{}': expected 'Global:X, Expression'", value);
        return false;
    }

    std::string head = tokens[0];
    Trim(head);

    std::string type, name;

    if (!SplitTypedReference(head, type, name) || type != "Global") {
        logger::error("Invalid Function:UpdateGlobal args '{}': first argument must be a 'Global:Name' reference",
                      value);
        return false;
    }

    // Tokens[1:] rejoined with commas: normally there's a single second token (the whole expression,
    // since SplitTopLevel respects parentheses), but if a typo produces a stray comma outside
    // parentheses this keeps the behavior predictable instead of silently dropping the rest of the
    // expression.
    std::string expressionText = tokens[1];

    for (std::size_t i = 2; i < tokens.size(); i++) {
        expressionText += "," + tokens[i];
    }

    Trim(expressionText);

    if (expressionText.empty()) {
        logger::error("Invalid Function:UpdateGlobal args '{}': empty expression", value);
        return false;
    }

    outUpdate.targetGlobalEditorID = name;
    outUpdate.expressionText = expressionText;

    return true;
}

void ConfigUtils::ParseTypedNameList(const std::string& value, std::string_view requiredType,
                                     std::vector<std::string>& outNames, const std::string& context) {
    std::stringstream ss(value);
    std::string token;

    while (std::getline(ss, token, ',')) {
        Trim(token);

        if (token.empty()) {
            continue;
        }

        std::string type, name;

        if (SplitTypedReference(token, type, name) && type == requiredType) {
            outNames.push_back(name);
        } else {
            logger::error("Invalid '{}' in {}: expected a '{}:' reference", token, context, requiredType);
        }
    }
}

bool ConfigUtils::ParseIntRange(const std::string& value, int& outMin, int& outMax) {
    outMin = (std::numeric_limits<int>::min)();
    outMax = (std::numeric_limits<int>::max)();

    const auto comma = value.find(',');
    if (comma == std::string::npos) {
        return false;
    }

    std::string lo = value.substr(0, comma);
    std::string hi = value.substr(comma + 1);
    Trim(lo);
    Trim(hi);

    if (lo.empty() && hi.empty()) {
        return false;
    }

    try {
        std::size_t pos = 0;

        if (!lo.empty()) {
            outMin = std::stoi(lo, &pos);
            if (pos != lo.size()) return false;
        }

        if (!hi.empty()) {
            pos = 0;
            outMax = std::stoi(hi, &pos);
            if (pos != hi.size()) return false;
        }
    } catch (...) {
        return false;
    }

    return outMin <= outMax;
}