#include "AWAConfigManager.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "SKSE/SKSE.h"

//
// Redirects logger::info/warn/error (used throughout this file) to
// the separate .ini logger, instead of the mod's main log.
//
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

namespace {
    std::vector<AbilityInputConfig> abilityInputs;
    std::vector<IconConfig> iconConfigs;
    std::vector<SkillConfig> skillConfigs;
    std::vector<PerkConfig> perkConfigs;
    std::vector<FormConfig> formConfigs;
    std::vector<SkillTreeConfig> skillTreeConfigs;
    std::vector<GlobalOverrideConfig> globalOverrides;
    std::vector<ValueConfig> valueConfigs;
    std::vector<CycleConfig> cycleConfigs;
    std::vector<EcosystemConfig> ecosystemConfigs;
    std::vector<HoldConfig> holdConfigs;
    std::vector<NifConfig> nifConfigs;
    std::vector<ModelConfig> modelConfigs;
    std::vector<ConditionConfig> conditionConfigs;
    std::vector<KeywordConfig> keywordConfigs;
    std::vector<ImmunityConfig> immunityConfigs;
    std::vector<LevelScaleConfig> levelScaleConfigs;
    std::vector<SensesConfig> sensesConfigs;
    std::vector<DialogueConfig> dialogueConfigs;

    //
    // Spawn= count: "N" or "Min-Max", both >= 1 and Min <= Max.
    //
    bool ParseSpawnCountRange(const std::string& text, int& outMin, int& outMax) {
        auto toInt = [](std::string s, int& out) {
            ConfigUtils::Trim(s);

            if (s.empty() || !std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                return false;
            }

            try {
                out = std::stoi(s);
            } catch (...) {
                return false;
            }

            return true;
        };

        const auto dash = text.find('-');

        int lo = 0;
        int hi = 0;

        if (dash == std::string::npos) {
            if (!toInt(text, lo)) {
                return false;
            }

            hi = lo;
        } else if (!toInt(text.substr(0, dash), lo) || !toInt(text.substr(dash + 1), hi)) {
            return false;
        }

        if (lo < 1 || hi < lo) {
            return false;
        }

        outMin = lo;
        outMax = hi;

        return true;
    }

    // HasObject=/HasNotObject=: "Type:EditorID,Type:EditorID". Type can be anything (Static/Activator/
    // FormList/...); it's only required to follow the .ini's typed-reference syntax. The EditorID is what
    // counts (a FormList is expanded at resolution, in EcosystemManager).
    void ParseAnyTypedNameList(const std::string& value, std::vector<std::string>& outNames, const std::string& context,
                               std::string_view key) {
        std::vector<std::string> tokens;
        ConfigUtils::SplitTopLevel(value, tokens);

        for (auto token : tokens) {
            ConfigUtils::Trim(token);

            if (token.empty()) {
                continue;
            }

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(token, type, name)) {
                logger::error("Invalid {} '{}' in {}: expected 'Type:EditorID'", key, token, context);
                continue;
            }

            outNames.push_back(name);
        }
    }

    // Hour=Start,End: two numbers from 0 to 24 (fractions allowed), comma separated. Start > End is valid
    // (wraps midnight). 24 is normalized to 0, so "0,24" = all day and "6,24" = 6h to midnight.
    bool ParseHourRange(const std::string& value, float& outStart, float& outEnd) {
        const auto comma = value.find(',');

        if (comma == std::string::npos) {
            return false;
        }

        std::string lo = value.substr(0, comma);
        std::string hi = value.substr(comma + 1);
        ConfigUtils::Trim(lo);
        ConfigUtils::Trim(hi);

        if (lo.empty() || hi.empty()) {
            return false;
        }

        try {
            std::size_t usedLo = 0;
            std::size_t usedHi = 0;

            const float start = std::stof(lo, &usedLo);
            const float end = std::stof(hi, &usedHi);

            if (usedLo != lo.size() || usedHi != hi.size()) {
                return false;
            }

            if (start < 0.0f || start > 24.0f || end < 0.0f || end > 24.0f) {
                return false;
            }

            outStart = start >= 24.0f ? 0.0f : start;
            outEnd = end >= 24.0f ? 0.0f : end;

            return true;
        } catch (...) {
            return false;
        }
    }

    // HasNotObject=/SpawnAwayFrom=: "Type:EditorID(Distance), Type:EditorID(Distance)". "(Distance)" is
    // optional (without it, it stays -1 and EcosystemManager uses its default).
    void ParseAwayRuleList(const std::string& value, std::vector<EcosystemAwayRule>& out, const std::string& context,
                           std::string_view key) {
        std::vector<std::string> tokens;
        ConfigUtils::SplitTopLevel(value, tokens);

        for (auto token : tokens) {
            ConfigUtils::Trim(token);

            if (token.empty()) {
                continue;
            }

            EcosystemAwayRule rule;
            std::string refPart = token;

            if (const auto open = token.find('('); open != std::string::npos) {
                bool ok = false;

                if (token.back() == ')' && open + 1 < token.size()) {
                    refPart = token.substr(0, open);

                    std::string distText = token.substr(open + 1, token.size() - open - 2);
                    ConfigUtils::Trim(distText);

                    try {
                        std::size_t used = 0;
                        const float distance = std::stof(distText, &used);

                        if (used == distText.size() && distance > 0.0f) {
                            rule.distance = distance;
                            ok = true;
                        }
                    } catch (...) {
                    }
                }

                if (!ok) {
                    logger::error("Invalid {} '{}' in {}: expected 'Type:EditorID(Distance)', Distance > 0", key, token,
                                  context);
                    continue;
                }
            }

            ConfigUtils::Trim(refPart);

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(refPart, type, name)) {
                logger::error("Invalid {} '{}' in {}: expected 'Type:EditorID(Distance)'", key, token, context);
                continue;
            }

            rule.editorID = name;
            out.push_back(rule);
        }
    }

    // [Hold:]: N comma-separated integers (negatives ok).
    bool ParseHoldInts(const std::string& value, std::size_t expectedCount, std::vector<int>& out) {
        std::vector<std::string> tokens;
        ConfigUtils::SplitTopLevel(value, tokens);

        if (tokens.size() != expectedCount) {
            return false;
        }

        out.clear();

        for (auto token : tokens) {
            ConfigUtils::Trim(token);

            try {
                std::size_t used = 0;
                const int number = std::stoi(token, &used);

                if (used != token.size()) {
                    return false;
                }

                out.push_back(number);
            } catch (...) {
                return false;
            }
        }

        return true;
    }

    // kind: "Rect" (xMin,xMax,yMin,yMax), "Row" (xMin,xMax,Y) or "Cell" (X,Y).
    bool ParseHoldRect(std::string_view kind, const std::string& value, HoldRect& out) {
        std::vector<int> n;

        if (kind == "Rect") {
            if (!ParseHoldInts(value, 4, n)) {
                return false;
            }

            out = {n[0], n[1], n[2], n[3]};
        } else if (kind == "Row") {
            if (!ParseHoldInts(value, 3, n)) {
                return false;
            }

            out = {n[0], n[1], n[2], n[2]};
        } else {
            if (!ParseHoldInts(value, 2, n)) {
                return false;
            }

            out = {n[0], n[0], n[1], n[1]};
        }

        return out.xMin <= out.xMax && out.yMin <= out.yMax;
    }

    // [Nif:] Texture=Slot:path. Slot by name (Diffuse/Normal/EnvMask/Glow/Height/Environment/
    // Multilayer/Specular). Only the first ':' splits.
    bool ParseNifTexture(const std::string& value, NifTextureOverride& out, const std::string& context) {
        const auto colon = value.find(':');

        if (colon == std::string::npos) {
            logger::error("Invalid Texture '{}' in {}: expected 'Slot:path'", value, context);
            return false;
        }

        std::string slotName = value.substr(0, colon);
        std::string path = value.substr(colon + 1);

        ConfigUtils::Trim(slotName);
        ConfigUtils::Trim(path);

        std::string lower = slotName;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return std::tolower(ch); });

        int slot = -1;

        if (lower == "diffuse" || lower == "color" || lower == "albedo")
            slot = 0;
        else if (lower == "normal")
            slot = 1;
        else if (lower == "glow" || lower == "emissive" || lower == "skin")
            slot = 2;
        else if (lower == "height" || lower == "parallax")
            slot = 3;
        else if (lower == "environment" || lower == "cubemap")
            slot = 4;
        else if (lower == "envmask" || lower == "environmentmask")
            slot = 5;
        else if (lower == "multilayer" || lower == "inner")
            slot = 6;
        else if (lower == "specular" || lower == "backlight")
            slot = 7;

        if (slot < 0 || path.empty()) {
            logger::error("Invalid Texture '{}' in {}: unknown slot '{}' or empty path", value, context, slotName);
            return false;
        }

        out.slot = slot;
        out.path = path;

        return true;
    }

    // [Nif:] EmissiveColor=R,G,B (0-255) or #RRGGBB -> 0..1.
    bool ParseNifColor(const std::string& value, float& r, float& g, float& b) {
        std::string text = value;
        ConfigUtils::Trim(text);

        try {
            if (!text.empty() && text[0] == '#' && text.size() == 7) {
                r = static_cast<float>(std::stoi(text.substr(1, 2), nullptr, 16)) / 255.0f;
                g = static_cast<float>(std::stoi(text.substr(3, 2), nullptr, 16)) / 255.0f;
                b = static_cast<float>(std::stoi(text.substr(5, 2), nullptr, 16)) / 255.0f;

                return true;
            }

            std::vector<std::string> parts;
            ConfigUtils::SplitTopLevel(text, parts);

            if (parts.size() != 3) {
                return false;
            }

            float rgb[3];

            for (int i = 0; i < 3; ++i) {
                ConfigUtils::Trim(parts[i]);

                const int n = std::stoi(parts[i]);

                if (n < 0 || n > 255) {
                    return false;
                }

                rgb[i] = static_cast<float>(n) / 255.0f;
            }

            r = rgb[0];
            g = rgb[1];
            b = rgb[2];

            return true;
        } catch (...) {
            return false;
        }
    }

    // "digits - digits" (spaces allowed) -- how a single-argument Spawn(...) tells a count range from a weight
    bool LooksLikeCountRange(const std::string& text) {
        const auto dash = text.find('-');

        if (dash == std::string::npos || dash == 0) {
            return false;
        }

        return std::all_of(text.begin(), text.end(),
                           [](unsigned char c) { return std::isdigit(c) != 0 || c == '-' || c == ' '; }) &&
               std::isdigit(static_cast<unsigned char>(text.front())) != 0;
    }

    // "Actor:X+Actor:Y(1-2)" -> {"Actor:X", "Actor:Y(1-2)"}: splits only on '+' OUTSIDE parentheses
    std::vector<std::string> SplitSpawnMembers(const std::string& token) {
        std::vector<std::string> parts;
        std::string current;
        int depth = 0;

        for (char c : token) {
            if (c == '(') {
                ++depth;
            } else if (c == ')') {
                depth = (std::max)(depth - 1, 0);
            }

            if (c == '+' && depth == 0) {
                parts.push_back(current);
                current.clear();
                continue;
            }

            current.push_back(c);
        }

        parts.push_back(current);

        return parts;
    }

    // One Spawn= member: "Type:EditorID" or "Type:EditorID(Quantity, Weight)". outHasWeight says whether
    // the text declared a weight (only then is outWeight valid).
    bool ParseSpawnMember(const std::string& text, EcosystemSpawnMember& outMember, NumericValue& outWeight,
                          bool& outHasWeight, const std::string& context) {
        outHasWeight = false;

        std::string token = text;
        ConfigUtils::Trim(token);

        const auto open = token.find('(');
        std::string refPart = open == std::string::npos ? token : token.substr(0, open);
        ConfigUtils::Trim(refPart);

        if (!ConfigUtils::SplitTypedReference(refPart, outMember.type, outMember.editorID)) {
            logger::warn("Spawn entry '{}' in {} must use a 'Type:' prefix, ignoring it", token, context);
            return false;
        }

        if (open == std::string::npos) {
            return true;
        }

        if (token.back() != ')') {
            logger::warn("Spawn entry '{}' in {} is missing ')', ignoring it", token, context);
            return false;
        }

        std::string inner = token.substr(open + 1, token.size() - open - 2);
        ConfigUtils::Trim(inner);

        std::vector<std::string> args;
        ConfigUtils::SplitTopLevel(inner, args);

        for (auto& arg : args) {
            ConfigUtils::Trim(arg);
        }

        std::string weightText;
        bool valid = true;

        if (args.size() == 1) {
            //
            // "(1-3)" is a count range; a lone "(2)" stays the weight,
            // exactly like before the count existed.
            //
            if (LooksLikeCountRange(args[0])) {
                valid = ParseSpawnCountRange(args[0], outMember.minCount, outMember.maxCount);
            } else {
                weightText = args[0];
            }
        } else if (args.size() == 2) {
            valid = ParseSpawnCountRange(args[0], outMember.minCount, outMember.maxCount);
            weightText = args[1];
        } else {
            valid = false;
        }

        if (!valid) {
            logger::warn(
                "Spawn entry '{}' in {} has an invalid count (expected N or Min-Max, both 1 or more, Min <= Max), "
                "ignoring it",
                token, context);
            return false;
        }

        if (!weightText.empty()) {
            if (!ConfigUtils::ParseNumericValue(weightText, outWeight)) {
                logger::warn("Spawn entry '{}' in {} has an invalid weight, ignoring it", token, context);
                return false;
            }

            outHasWeight = true;
        }

        return true;
    }

    NPCSkillGenerationConfig npcSkillGenerationConfig;
    std::vector<TriggerConfig> triggerConfigs;

    //
    // Tracks which file each named section (Ability/Cycle/Icon/
    // Keyword/Race/Skill/Trigger) was last defined in. Used to
    // support merging across .ini's: if the same section name shows
    // up again (in alphabetical file order), the existing instance is
    // reused (fields already set are overwritten, fields not
    // mentioned in the new file remain) instead of creating a
    // duplicate second instance. The key includes a category prefix
    // (ex: "Ability:", "Cycle:") so identical names in different
    // categories don't get mixed up.
    //
    std::unordered_map<std::string, std::string> sectionSourceFile;

    //
    // Looks up by name inside a vector<T> (T needs a .name field).
    // Returns nullptr if not found.
    //
    template <typename T>
    T* FindByName(std::vector<T>& configs, const std::string& name) {
        auto it = std::find_if(configs.begin(), configs.end(), [&](const T& config) { return config.name == name; });

        return it == configs.end() ? nullptr : &(*it);
    }

    //
    // Records/updates which file this section was last seen in. If it
    // already existed (i.e. we're merging), emits a warn letting the
    // user know the current file is overriding/merging fields defined
    // in the previous file.
    //
    void TrackSectionSource(const std::string& category, const std::string& name, const std::filesystem::path& path,
                            bool isMerge) {
        const std::string key = category + ":" + name;
        const std::string currentFile = path.filename().string();

        if (isMerge) {
            const std::string& previousFile = sectionSourceFile[key];

            logger::warn(
                "{} '{}' is already defined in '{}' - fields set in '{}' will override matching fields "
                "(new fields found only in '{}' are simply merged in)",
                category, name, previousFile, currentFile, currentFile);
        }

        sectionSourceFile[key] = currentFile;
    }

    //
    // Same idea as ParseTypedName below, but for Rank=/Entries=: each
    // entry can use ANY type prefix (not just one fixed one) --
    // "Ability:Name" for an existing section, or a raw form type
    // ("Spell:"/"Shout:"/"Weapon:"/"Potion:"/"Poison:") for a direct
    // reference (see AbilityReference). Whether a given type is
    // actually valid is checked later, in AbilityManager::
    // InstallAbilities() (it needs AbilityType, which lives in
    // FormUtils, not here) -- this only requires that SOME "Type:"
    // prefix is present, same as every other typed-reference field.
    //
    void ParseAbilityReferenceList(const std::string& value, std::vector<AbilityReference>& outRefs,
                                   const std::string& context) {
        outRefs.clear();

        std::vector<std::string> rawTokens;
        ConfigUtils::ParseNameList(value, rawTokens);

        for (const auto& token : rawTokens) {
            AbilityReference ref;

            if (!ConfigUtils::SplitTypedReference(token, ref.type, ref.editorID)) {
                logger::warn("Entry '{}' in {} must use a 'Type:' prefix, ignoring it", token, context);
                continue;
            }

            outRefs.push_back(std::move(ref));
        }
    }

    //
    // Same idea as ParseAbilityReferenceList above, but for a single
    // "Type:Name" value with ONE required type instead of a
    // comma-separated list of freely-typed entries (ex:
    // PersistentNPCsList=, AutoApplyOnKeyword=, CostAV=). Returns
    // false (already logged) if the prefix is missing or doesn't
    // match requiredType.
    //
    bool ParseTypedName(const std::string& value, std::string_view requiredType, std::string& outName,
                        const std::string& context) {
        std::string type;

        if (!ConfigUtils::SplitTypedReference(value, type, outName) || type != requiredType) {
            logger::error("'{}' in {} must use the '{}:' prefix", value, context, requiredType);
            return false;
        }

        return true;
    }

    //
    // "Spell: MySpell" / "Spell:MySpell" -> "Spell:MySpell" (whitespace
    // around the prefix and the name trimmed). Returns false if there is
    // no prefix or the name is empty.
    //
    bool NormalizeTypedReference(std::string text, std::string& out) {
        ConfigUtils::Trim(text);

        const auto colon = text.find(':');

        if (colon == std::string::npos) {
            return false;
        }

        std::string type = text.substr(0, colon);
        std::string name = text.substr(colon + 1);

        ConfigUtils::Trim(type);
        ConfigUtils::Trim(name);

        if (type.empty() || name.empty()) {
            return false;
        }

        out = type + ":" + name;

        return true;
    }

    //
    // Effect=Spell:A, Spell:B -- comma-separated typed references.
    //
    void ParseConditionEffectList(const std::string& value, std::vector<std::string>& outEffects,
                                  const std::string& context) {
        std::size_t start = 0;

        while (start <= value.size()) {
            auto comma = value.find(',', start);

            if (comma == std::string::npos) {
                comma = value.size();
            }

            std::string token = value.substr(start, comma - start);
            ConfigUtils::Trim(token);

            if (!token.empty()) {
                std::string normalized;

                if (NormalizeTypedReference(token, normalized)) {
                    outEffects.push_back(normalized);
                } else {
                    logger::error("Effect '{}' in {} must use a Type: prefix (Spell:/Ability:/Keyword:/Perk:)", token,
                                  context);
                }
            }

            start = comma + 1;
        }
    }

    //
    // StackEffect=Spell:MySpell(3, true) -- "Type:Name(Stacks[, Reset])".
    // Reset is optional and defaults to false.
    //
    bool ParseConditionStackEffect(const std::string& value, ConditionStackEffectConfig& out,
                                   const std::string& context) {
        std::string text = value;
        ConfigUtils::Trim(text);

        const auto open = text.find('(');

        if (open == std::string::npos || text.back() != ')') {
            logger::error("StackEffect '{}' in {} must look like 'Type:Name(Stacks, Reset)'", value, context);
            return false;
        }

        std::string reference = text.substr(0, open);
        std::string args = text.substr(open + 1, text.size() - open - 2);

        std::string stacksText = args;
        std::string resetText;

        if (const auto comma = args.find(','); comma != std::string::npos) {
            stacksText = args.substr(0, comma);
            resetText = args.substr(comma + 1);
        }

        ConfigUtils::Trim(stacksText);
        ConfigUtils::Trim(resetText);

        if (stacksText.empty() ||
            !std::all_of(stacksText.begin(), stacksText.end(),
                         [](unsigned char ch) { return std::isdigit(ch) != 0; }) ||
            std::stoul(stacksText) == 0) {
            logger::error("StackEffect '{}' in {}: stacks must be a whole number >= 1", value, context);
            return false;
        }

        std::string normalized;

        if (!NormalizeTypedReference(reference, normalized)) {
            logger::error("StackEffect '{}' in {} must use a Type: prefix (Spell:/Ability:/Keyword:/Perk:)", value,
                          context);
            return false;
        }

        out.effectRaw = normalized;
        out.stacks = static_cast<std::uint32_t>(std::stoul(stacksText));
        out.reset = resetText.empty() ? false : ConfigUtils::ParseBool(resetText);

        return true;
    }

    bool ParseKeywordTargetType(const std::string& value, KeywordTargetType& out) {
        struct Entry {
            std::string_view name;
            KeywordTargetType type;
        };

        static constexpr Entry entries[] = {
            {"MagicEffect", KeywordTargetType::MagicEffect},
            {"Spell", KeywordTargetType::Spell},
            {"Potion", KeywordTargetType::Potion},
            {"Weapon", KeywordTargetType::Weapon},
            {"Armor", KeywordTargetType::Armor},
            {"Ingredient", KeywordTargetType::Ingredient},
            {"Ammo", KeywordTargetType::Ammo},
            {"Misc", KeywordTargetType::Misc},
            {"Book", KeywordTargetType::Book},
            {"Scroll", KeywordTargetType::Scroll},
            {"NPC", KeywordTargetType::NPC},
            {"Race", KeywordTargetType::Race},
        };

        for (const auto& entry : entries) {
            if (ConfigUtils::KeyEquals(value, entry.name)) {
                out = entry.type;
                return true;
            }
        }

        return false;
    }

    // Names from the Creation Kit wiki list of EffectSetting flags. Returns false if any name is unknown.
    bool ParseKeywordFlagMask(const std::string& value, std::uint32_t& mask, const std::string& context,
                              std::string_view key) {
        struct Entry {
            std::string_view name;
            std::uint32_t bit;
        };

        static constexpr Entry entries[] = {
            {"Hostile", 0x1},
            {"Recover", 0x2},
            {"Detrimental", 0x4},
            {"NoHitEvent", 0x10},
            {"DispelKeywords", 0x100},
            {"NoDuration", 0x200},
            {"NoMagnitude", 0x400},
            {"NoArea", 0x800},
            {"FXPersist", 0x1000},
            {"GoryVisuals", 0x4000},
            {"HideInUI", 0x8000},
            {"NoRecast", 0x20000},
            {"Magnitude", 0x200000},
            {"Duration", 0x400000},
            {"Painless", 0x4000000},
            {"NoHitEffect", 0x8000000},
            {"NoDeathDispel", 0x10000000},
        };

        std::vector<std::string> names;
        ConfigUtils::ParseNameList(value, names);

        bool ok = true;

        for (const auto& name : names) {
            const auto it = std::find_if(std::begin(entries), std::end(entries),
                                         [&](const Entry& entry) { return ConfigUtils::KeyEquals(name, entry.name); });

            if (it == std::end(entries)) {
                logger::error("Unknown flag '{}' in {} {}=", name, context, key);
                ok = false;
                continue;
            }

            mask |= it->bit;
        }

        return ok;
    }

    // Self/Touch/Aimed/TargetActor/TargetLocation (MagicSystem::Delivery order) or NotSelf (everything but Self).
    bool ParseKeywordDeliveryMask(const std::string& value, std::uint32_t& mask, const std::string& context) {
        static constexpr std::string_view names[] = {"Self", "Touch", "Aimed", "TargetActor", "TargetLocation"};

        std::vector<std::string> tokens;
        ConfigUtils::ParseNameList(value, tokens);

        bool ok = true;

        for (const auto& token : tokens) {
            if (ConfigUtils::KeyEquals(token, "NotSelf")) {
                mask |= 0x1Eu;
                continue;
            }

            const auto it = std::find_if(std::begin(names), std::end(names),
                                         [&](std::string_view name) { return ConfigUtils::KeyEquals(token, name); });

            if (it == std::end(names)) {
                logger::error("Unknown delivery '{}' in {} Delivery=", token, context);
                ok = false;
                continue;
            }

            mask |= 1u << static_cast<std::uint32_t>(it - std::begin(names));
        }

        return ok;
    }

    // Typed keyword list ("Keyword:A,Keyword:B"): any bad entry makes the rule invalid.
    void ParseKeywordNames(const std::string& value, std::vector<std::string>& out, const std::string& context,
                           KeywordConfig& config) {
        std::vector<std::string> raw;
        ConfigUtils::ParseNameList(value, raw);

        const auto before = out.size();

        ConfigUtils::ParseTypedNameList(value, "Keyword", out, context);

        if (out.size() - before != raw.size()) {
            config.invalid = true;
        }
    }

    // Parses one actor-condition key (HasForm=, HasNotForm=, HasLevel=, ...). 'prefix' is "" for the actor holding the
    // rule or "Source". Returns true if the key was recognized (even if its value was invalid).
    bool ParseActorConditionKey(const std::string& key, const std::string& value, TriggerActorConditions& conditions,
                                const std::string& prefix, const std::string& context) {
        auto is = [&](const char* name) { return ConfigUtils::KeyEquals(key, prefix + name); };

        if (is("HasForm")) {
            conditions.formGroups = ConfigUtils::ParseGroupExpression(value);
        } else if (is("HasNotForm")) {
            conditions.notFormNames = ConfigUtils::ParseGroupExpression(value);
        } else if (is("HasLevel")) {
            if (ConfigUtils::ParseNumericValue(value, conditions.minLevel)) {
                conditions.hasMinLevel = true;
            } else {
                logger::error("Invalid {}HasLevel '{}' in {}", prefix, value, context);
            }
        } else if (is("HasAWASkillLevel")) {
            conditions.skillLevelConditions = ConfigUtils::ParseValueConditionGroupExpression(value, "Skill");
        } else if (is("HasVanillaValue")) {
            conditions.vanillaValueConditions = ConfigUtils::ParseValueConditionGroupExpression(value, "ActorValue");
        } else {
            return false;
        }

        return true;
    }

    bool LoadFile(const std::filesystem::path& path) {
        logger::info("----------------------------------------");
        logger::info("Loading {}", path.string());

        std::ifstream file(path);

        if (!file.is_open()) {
            logger::warn("Could not open {}", path.string());
            return false;
        }

        std::string line;

        AbilityInputConfig* currentAbility = nullptr;
        IconConfig* currentIcon = nullptr;
        CycleConfig* currentCycle = nullptr;
        TriggerConfig* currentTrigger = nullptr;
        SkillConfig* currentSkill = nullptr;
        PerkConfig* currentPerk = nullptr;
        FormConfig* currentForm = nullptr;
        SkillTreeConfig* currentSkillTree = nullptr;
        ValueConfig* currentValue = nullptr;
        EcosystemConfig* currentEcosystem = nullptr;
        HoldConfig* currentHold = nullptr;
        NifConfig* currentNif = nullptr;
        ModelConfig* currentModel = nullptr;
        ConditionConfig* currentCondition = nullptr;
        KeywordConfig* currentKeyword = nullptr;
        ImmunityConfig* currentImmunity = nullptr;
        LevelScaleConfig* currentLevelScale = nullptr;
        SensesConfig* currentSenses = nullptr;  
        DialogueConfig* currentDialogue = nullptr;
        bool currentNPCSkillGeneration = false;
        bool currentGlobals = false;

        //
        // [NPCPotionSet:*] belongs to NPCPotionManager,
        // which parses them itself -- here they're only recognized so they
        // don't fall into the Ability branch below, and their keys skipped.
        //
        bool currentNPCPotion = false;

        while (std::getline(file, line)) {
            ConfigUtils::Trim(line);

            if (line.empty()) {
                continue;
            }

            //----------------------------------------
            // Comment
            //----------------------------------------

            if (line[0] == ';') {
                continue;
            }

            //----------------------------------------
            // New section
            //----------------------------------------

            if (line.front() == '[' && line.back() == ']') {
                std::string section = line.substr(1, line.size() - 2);

                currentAbility = nullptr;
                currentIcon = nullptr;
                currentCycle = nullptr;
                currentSkill = nullptr;
                currentPerk = nullptr;
                currentForm = nullptr;
                currentSkillTree = nullptr;
                currentValue = nullptr;
                currentTrigger = nullptr;
                currentEcosystem = nullptr;
                currentHold = nullptr;
                currentNif = nullptr;
                currentModel = nullptr;
                currentCondition = nullptr;
                currentKeyword = nullptr;
                currentImmunity = nullptr;
                currentNPCSkillGeneration = false;
                currentGlobals = false;
                currentNPCPotion = false;
                currentLevelScale = nullptr;
                currentSenses = nullptr;
                currentDialogue = nullptr;

                //----------------------------------------
                // Icon
                //----------------------------------------

                if (section.rfind("Icon:", 0) == 0) {
                    std::string name = section.substr(5);

                    currentIcon = FindByName(iconConfigs, name);

                    if (currentIcon) {
                        TrackSectionSource("Icon", name, path, true);
                    } else {
                        IconConfig config;

                        config.name = name;

                        iconConfigs.push_back(config);

                        currentIcon = &iconConfigs.back();

                        TrackSectionSource("Icon", name, path, false);

                        logger::info("Found icon '{}'", currentIcon->name);
                    }
                }

                //----------------------------------------
                // Skill
                //----------------------------------------

                else if (section.rfind("Skill:", 0) == 0) {
                    std::string name = section.substr(6);

                    currentSkill = FindByName(skillConfigs, name);

                    if (currentSkill) {
                        TrackSectionSource("Skill", name, path, true);
                    } else {
                        SkillConfig config{};

                        config.name = name;

                        skillConfigs.push_back(config);

                        currentSkill = &skillConfigs.back();

                        TrackSectionSource("Skill", name, path, false);

                        logger::info("Found skill '{}'", currentSkill->name);
                    }
                }

                //----------------------------------------
                // Perk
                //----------------------------------------

                else if (section.rfind("Perk:", 0) == 0) {
                    std::string name = section.substr(5);

                    currentPerk = FindByName(perkConfigs, name);

                    if (currentPerk) {
                        TrackSectionSource("Perk", name, path, true);
                    } else {
                        PerkConfig config{};

                        config.name = name;

                        perkConfigs.push_back(config);

                        currentPerk = &perkConfigs.back();

                        TrackSectionSource("Perk", name, path, false);

                        logger::info("Found perk '{}'", currentPerk->name);
                    }
                }

                //----------------------------------------
                // Form
                //----------------------------------------

                else if (section.rfind("Form:", 0) == 0) {
                    std::string name = section.substr(5);

                    currentForm = FindByName(formConfigs, name);

                    if (currentForm) {
                        TrackSectionSource("Form", name, path, true);
                    } else {
                        FormConfig config{};

                        config.name = name;

                        formConfigs.push_back(config);

                        currentForm = &formConfigs.back();

                        TrackSectionSource("Form", name, path, false);

                        logger::info("Found form '{}'", currentForm->name);
                    }
                }

                //----------------------------------------
                // SkillTree
                //----------------------------------------

                else if (section.rfind("SkillTree:", 0) == 0) {
                    std::string name = section.substr(10);

                    currentSkillTree = FindByName(skillTreeConfigs, name);

                    if (currentSkillTree) {
                        TrackSectionSource("SkillTree", name, path, true);
                    } else {
                        SkillTreeConfig config{};

                        config.name = name;

                        skillTreeConfigs.push_back(config);

                        currentSkillTree = &skillTreeConfigs.back();

                        TrackSectionSource("SkillTree", name, path, false);

                        logger::info("Found skill tree '{}'", currentSkillTree->name);
                    }
                }

                //----------------------------------------
                // Condition
                //----------------------------------------

                else if (section.rfind("Condition:", 0) == 0) {
                    std::string name = section.substr(10);

                    currentCondition = FindByName(conditionConfigs, name);

                    if (currentCondition) {
                        TrackSectionSource("Condition", name, path, true);
                    } else {
                        ConditionConfig config{};

                        config.name = name;

                        conditionConfigs.push_back(config);

                        currentCondition = &conditionConfigs.back();

                        TrackSectionSource("Condition", name, path, false);

                        logger::info("Found condition '{}'", currentCondition->name);
                    }
                }

                //----------------------------------------
                // Value
                //----------------------------------------

                else if (section.rfind("Value:", 0) == 0) {
                    std::string name = section.substr(6);

                    currentValue = FindByName(valueConfigs, name);

                    if (currentValue) {
                        TrackSectionSource("Value", name, path, true);
                    } else {
                        ValueConfig config{};

                        config.name = name;

                        valueConfigs.push_back(config);

                        currentValue = &valueConfigs.back();

                        TrackSectionSource("Value", name, path, false);

                        logger::info("Found value '{}'", currentValue->name);
                    }
                }

                //----------------------------------------
                // Cycle
                //----------------------------------------

                else if (section.rfind("Cycle:", 0) == 0) {
                    std::string name = section.substr(6);

                    currentCycle = FindByName(cycleConfigs, name);

                    if (currentCycle) {
                        TrackSectionSource("Cycle", name, path, true);
                    } else {
                        CycleConfig config{};

                        config.name = name;

                        cycleConfigs.push_back(config);

                        currentCycle = &cycleConfigs.back();

                        TrackSectionSource("Cycle", name, path, false);

                        logger::info("Found cycle '{}' persistent={} direction={}", currentCycle->name,
                                     currentCycle->persistent,
                                     currentCycle->persistentDirection == PersistentDirection::Up ? "up" : "down");
                    }
                }

                //----------------------------------------
                // CycleUI / SkillUI -- moved to the settings ini
                //----------------------------------------

                else if (section == "CycleUI" || section == "SkillUI") {
                    logger::warn(
                        "[{}] is no longer read from *_AWA.ini ('{}') -- move it to AWitchersAdventure.ini or a "
                        "*_SetAWA.ini (read by SettingsManager). Ignoring this section.",
                        section, path.string());

                    currentNPCPotion = true;
                }

                //----------------------------------------
                // NPC Skill Generation
                //----------------------------------------

                else if (section == "NPCSkillGeneration") {
                    currentNPCSkillGeneration = true;

                    logger::info("Found NPC Skill Generation configuration");
                }

                //----------------------------------------
                // Globals (user-overrides file only, in practice --
                // see AWAUserSettings.ini in ConfigManager::Load)
                //----------------------------------------

                else if (section == "Globals") {
                    currentGlobals = true;

                    logger::info("Found Globals override section");
                }

                //----------------------------------------
                // Trigger
                //----------------------------------------

                else if (section.rfind("Trigger:", 0) == 0) {
                    std::string name = section.substr(8);

                    currentTrigger = FindByName(triggerConfigs, name);

                    if (currentTrigger) {
                        TrackSectionSource("Trigger", name, path, true);
                    } else {
                        TriggerConfig config{};

                        config.name = name;

                        triggerConfigs.push_back(config);

                        currentTrigger = &triggerConfigs.back();

                        TrackSectionSource("Trigger", name, path, false);

                        logger::info("Found Trigger '{}'", currentTrigger->name);
                    }
                }

                //----------------------------------------
                // Ecosystem
                //----------------------------------------

                else if (section.rfind("Ecosystem:", 0) == 0) {
                    std::string name = section.substr(10);

                    currentEcosystem = FindByName(ecosystemConfigs, name);

                    if (currentEcosystem) {
                        TrackSectionSource("Ecosystem", name, path, true);
                    } else {
                        EcosystemConfig config{};

                        config.name = name;

                        ecosystemConfigs.push_back(config);

                        currentEcosystem = &ecosystemConfigs.back();

                        TrackSectionSource("Ecosystem", name, path, false);

                        logger::info("Found ecosystem '{}'", currentEcosystem->name);
                    }
                }

                //----------------------------------------
                // Hold (each hold's cells, used by the ecosystems' Hold=)
                //----------------------------------------

                else if (section.rfind("Hold:", 0) == 0) {
                    std::string name = section.substr(5);

                    currentHold = FindByName(holdConfigs, name);

                    if (currentHold) {
                        TrackSectionSource("Hold", name, path, true);
                    } else {
                        HoldConfig config{};

                        config.name = name;

                        holdConfigs.push_back(config);

                        currentHold = &holdConfigs.back();

                        TrackSectionSource("Hold", name, path, false);

                        logger::info("Found hold '{}'", currentHold->name);
                    }
                }

                //----------------------------------------
                // Immunity (see AWAImmunityManager)
                //----------------------------------------

                else if (section.rfind("Immunity:", 0) == 0) {
                    std::string name = section.substr(9);

                    currentImmunity = FindByName(immunityConfigs, name);

                    if (currentImmunity) {
                        TrackSectionSource("Immunity", name, path, true);
                    } else {
                        ImmunityConfig config{};

                        config.name = name;

                        ConfigUtils::ParseNumericValue("100", config.percentBlocked);

                        immunityConfigs.push_back(config);

                        currentImmunity = &immunityConfigs.back();

                        TrackSectionSource("Immunity", name, path, false);

                        logger::info("Found immunity '{}'", currentImmunity->name);
                    }
                }

                //----------------------------------------
                // Senses
                //----------------------------------------

                else if (section.rfind("Senses:", 0) == 0) {
                    std::string name = section.substr(7);
                    currentSenses = FindByName(sensesConfigs, name);

                    if (currentSenses) {
                        TrackSectionSource("Senses", name, path, true);
                    } else {
                        SensesConfig config{};
                        config.name = name;
                        ConfigUtils::ParseNumericValue("0.83", config.introDelay);
                        ConfigUtils::ParseNumericValue("1", config.imodStrength);
                        ConfigUtils::ParseNumericValue("3", config.scanInterval);
                        sensesConfigs.push_back(config);
                        currentSenses = &sensesConfigs.back();
                        TrackSectionSource("Senses", name, path, false);
                        logger::info("Found senses '{}'", name);
                    }
                }

                //----------------------------------------
                // Dialogue
                //----------------------------------------

                else if (section.rfind("Dialogue:", 0) == 0) {
                    std::string name = section.substr(9);
                    currentDialogue = FindByName(dialogueConfigs, name);

                    if (currentDialogue) {
                        TrackSectionSource("Dialogue", name, path, true);
                    } else {
                        DialogueConfig config{};
                        config.name = name;
                        dialogueConfigs.push_back(config);
                        currentDialogue = &dialogueConfigs.back();
                        TrackSectionSource("Dialogue", name, path, false);
                        logger::info("Found dialogue '{}'", name);
                    }
                }

                //----------------------------------------
                // Level
                //----------------------------------------

                else if (section.rfind("LevelScale:", 0) == 0) {
                    std::string name = section.substr(11);

                    currentLevelScale = FindByName(levelScaleConfigs, name);

                    if (currentLevelScale) {
                        TrackSectionSource("LevelScale", name, path, true);
                    } else {
                        LevelScaleConfig config{};
                        config.name = name;
                        levelScaleConfigs.push_back(config);
                        currentLevelScale = &levelScaleConfigs.back();
                        TrackSectionSource("LevelScale", name, path, false);
                        logger::info("Found level scale '{}'", currentLevelScale->name);
                    }
                }

                //----------------------------------------
                // Keyword (see AWAKeywordManager)
                //----------------------------------------

                else if (section.rfind("Keyword:", 0) == 0) {
                    std::string name = section.substr(8);

                    currentKeyword = FindByName(keywordConfigs, name);

                    if (currentKeyword) {
                        TrackSectionSource("Keyword", name, path, true);
                    } else {
                        KeywordConfig config{};

                        config.name = name;

                        keywordConfigs.push_back(config);

                        currentKeyword = &keywordConfigs.back();

                        TrackSectionSource("Keyword", name, path, false);

                        logger::info("Found keyword rule '{}'", currentKeyword->name);
                    }
                }

                //----------------------------------------
                // Nif (runtime NIF editing, see AWANifManager)
                //----------------------------------------

                else if (section.rfind("Nif:", 0) == 0) {
                    std::string name = section.substr(4);

                    currentNif = FindByName(nifConfigs, name);

                    if (currentNif) {
                        TrackSectionSource("Nif", name, path, true);
                    } else {
                        NifConfig config{};

                        config.name = name;

                        nifConfigs.push_back(config);

                        currentNif = &nifConfigs.back();

                        TrackSectionSource("Nif", name, path, false);

                        logger::info("Found nif '{}'", currentNif->name);
                    }
                }

                //----------------------------------------
                // Model (mesh option for [Form:] Model= -- see ObjectManager)
                //----------------------------------------

                else if (section.rfind("Model:", 0) == 0) {
                    std::string name = section.substr(6);

                    currentModel = FindByName(modelConfigs, name);

                    if (currentModel) {
                        TrackSectionSource("Model", name, path, true);
                    } else {
                        ModelConfig config{};

                        config.name = name;

                        modelConfigs.push_back(config);

                        currentModel = &modelConfigs.back();

                        TrackSectionSource("Model", name, path, false);

                        logger::info("Found model '{}'", currentModel->name);
                    }
                }

                //----------------------------------------
                // NPCPotionSet (read by NPCPotionManager)
                //----------------------------------------

                else if (section.rfind("NPCPotionSet:", 0) == 0 || section.rfind("Race:", 0) == 0 ||
                         section.rfind("Distribute:", 0) == 0) {
                    currentNPCPotion = true;
                }

                //----------------------------------------
                // Ability
                //----------------------------------------

                else {
                    currentAbility = FindByName(abilityInputs, section);

                    if (currentAbility) {
                        TrackSectionSource("Ability", section, path, true);
                    } else {
                        AbilityInputConfig config;

                        config.name = section;

                        abilityInputs.push_back(config);

                        currentAbility = &abilityInputs.back();

                        TrackSectionSource("Ability", section, path, false);

                        logger::info("Found ability '{}'", currentAbility->name);
                    }
                }

                continue;
            }

            if (!currentAbility && !currentIcon && !currentSkill && !currentPerk && !currentSkillTree &&
                !currentCycle && !currentValue && !currentCondition && !currentTrigger && !currentNPCSkillGeneration &&
                !currentGlobals && !currentForm && !currentEcosystem && !currentHold && !currentNif && !currentModel &&
                !currentKeyword && !currentImmunity && !currentNPCPotion && !currentLevelScale && !currentSenses &&
                !currentDialogue) {
                logger::warn("Ignoring line outside section: {}", line);
                continue;
            }

            //----------------------------------------
            // Find the '='
            //----------------------------------------

            auto equals = line.find('=');

            if (equals == std::string::npos) {
                logger::warn("Invalid line (missing '='): {}", line);
                continue;
            }

            std::string key = line.substr(0, equals);
            std::string value = line.substr(equals + 1);

            ConfigUtils::Trim(key);
            ConfigUtils::Trim(value);

            logger::info("{} = {}", key, value);

            if (currentNPCPotion) {
                continue;
            }

            //----------------------------------------
            // NPC Skill Generation
            //----------------------------------------

            if (currentNPCSkillGeneration) {
                if (ConfigUtils::KeyEquals(key, "StartingLevel")) {
                    try {
                        npcSkillGenerationConfig.startingLevel = static_cast<std::uint32_t>(std::stoul(value));
                    } catch (...) {
                        logger::error("Invalid StartingLevel '{}'", value);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ProgressionCurve")) {
                    SkillXPCurve curve;

                    if (ConfigUtils::ParseSkillXPCurve(value, curve)) {
                        npcSkillGenerationConfig.progressionCurve = curve;
                    } else {
                        logger::warn("Unknown ProgressionCurve value '{}'", value);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ProgressionBase")) {
                    try {
                        npcSkillGenerationConfig.progressionBase = std::stof(value);
                    } catch (...) {
                        logger::error("Invalid ProgressionBase '{}'", value);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ProgressionMult")) {
                    try {
                        npcSkillGenerationConfig.progressionMult = std::stof(value);
                    } catch (...) {
                        logger::error("Invalid ProgressionMult '{}'", value);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ProgressionExponent")) {
                    try {
                        npcSkillGenerationConfig.progressionExponent = std::stof(value);
                    } catch (...) {
                        logger::error("Invalid ProgressionExponent '{}'", value);
                    }
                }

                else {
                    logger::warn("Unknown NPCSkillGeneration key '{}'", key);
                }

                continue;
            }

            //----------------------------------------
            // Globals
            //----------------------------------------

            if (currentGlobals) {
                //
                // Every key here is itself a Global's EditorID (not a
                // fixed field name), so no KeyEquals/Unknown-key
                // fallback like every other section -- literal case
                // preserved (matches however the EditorID is spelled
                // in the Creation Kit).
                //
                try {
                    float parsedValue = std::stof(value);

                    auto it =
                        std::find_if(globalOverrides.begin(), globalOverrides.end(),
                                     [&](const GlobalOverrideConfig& override) { return override.editorID == key; });

                    if (it != globalOverrides.end()) {
                        it->value = parsedValue;
                    } else {
                        globalOverrides.push_back({key, parsedValue});
                    }
                } catch (...) {
                    logger::error("Invalid Globals value '{}' for '{}'", value, key);
                }

                continue;
            }

            //----------------------------------------
            // Icon
            //----------------------------------------

            if (currentIcon) {
                if (ConfigUtils::KeyEquals(key, "Type")) {
                    if (ParseKeywordTargetType(value, currentIcon->type)) {
                        currentIcon->hasType = true;
                    } else {
                        logger::error("Unknown Type '{}' in icon '{}'", value, currentIcon->name);
                        currentIcon->invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Keyword")) {
                    currentIcon->keywordGroups = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "Icon")) {
                    currentIcon->iconPath = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Priority")) {
                    try {
                        currentIcon->priority = std::stoi(value);
                    } catch (...) {
                        logger::error("Invalid Priority '{}' in icon '{}'", value, currentIcon->name);
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in icon '{}'", key, currentIcon->name);
                }

                continue;
            }

            //----------------------------------------
            // Perk
            //----------------------------------------

            if (currentPerk) {
                if (ConfigUtils::KeyEquals(key, "DefaultValue")) {
                    ConfigUtils::ParseNumericValueList(value, currentPerk->defaultValue);
                }

                else if (ConfigUtils::KeyEquals(key, "BlockEffectDescription")) {
                    ConfigUtils::ParsePerkDescriptionGateList(value, currentPerk->descriptionGates);
                }

                else if (ConfigUtils::KeyEquals(key, "EffectLabel")) {
                    ConfigUtils::ParsePositionalStringList(value, currentPerk->effectLabels);
                }

                else if (ConfigUtils::KeyEquals(key, "Icon")) {
                    currentPerk->iconPath = value;
                }

                else {
                    logger::warn("Unknown key '{}' in perk '{}'", key, currentPerk->name);
                }

                continue;
            }

            //----------------------------------------
            // Form
            //----------------------------------------

            if (currentForm) {
                if (ConfigUtils::KeyEquals(key, "ChangeTo")) {
                    ConfigUtils::ParseFormTransformOutcomeList(value, currentForm->changeTo);
                }

                else if (ConfigUtils::KeyEquals(key, "ChangeQuantity")) {
                    ConfigUtils::ParseNumericValue(value, currentForm->changeQuantity);
                }

                else if (ConfigUtils::KeyEquals(key, "RemoveQuantity")) {
                    ConfigUtils::ParseNumericValue(value, currentForm->removeQuantity);
                }

                else if (ConfigUtils::KeyEquals(key, "RemoveOriginal")) {
                    currentForm->removeOriginal = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "TrackCrafted")) {
                    ConfigUtils::ParseTypedNameList(value, "Global", currentForm->trackCraftedGlobals,
                                                    fmt::format("Form '{}'", currentForm->name));
                }

                else if (ConfigUtils::KeyEquals(key, "Description")) {
                    currentForm->description = value;
                }

                else if (ConfigUtils::KeyEquals(key, "GetEffectsFrom")) {
                    ParseTypedName(value, "Form", currentForm->getEffectsFrom,
                                   fmt::format("Form '{}' GetEffectsFrom", currentForm->name));
                }

                else if (ConfigUtils::KeyEquals(key, "Model")) {
                    // accumulates across lines (ParseNameList clears its output); duplicates are kept: they are the
                    // weight
                    std::vector<std::string> tokens;
                    ConfigUtils::ParseNameList(value, tokens);
                    currentForm->models.insert(currentForm->models.end(), tokens.begin(), tokens.end());
                }

                else {
                    logger::warn("Unknown key '{}' in form '{}'", key, currentForm->name);
                }

                continue;
            }

            //----------------------------------------
            // Skill Tree
            //----------------------------------------

            if (currentSkillTree) {
                if (ConfigUtils::KeyEquals(key, "Entry")) {
                    ParseTypedName(value, "Skill", currentSkillTree->skillName,
                                   fmt::format("SkillTree '{}'", currentSkillTree->name));
                }

                else if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                    currentSkillTree->displayName = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Background")) {
                    currentSkillTree->background = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Category")) {
                    currentSkillTree->category = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Color")) {
                    currentSkillTree->color = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Icon")) {
                    currentSkillTree->icon = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Perk")) {
                    SkillTreePerkEntry entry;

                    if (ConfigUtils::ParseSkillTreePerkEntry(value, entry)) {
                        currentSkillTree->perks.push_back(entry);
                    } else {
                        logger::warn("Ignoring invalid Perk= in skill tree '{}'", currentSkillTree->name);
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in skill tree '{}'", key, currentSkillTree->name);
                }

                continue;
            }

            //----------------------------------------
            // Ecosystem
            //----------------------------------------

            if (currentEcosystem) {
                const std::string context = fmt::format("Ecosystem '{}'", currentEcosystem->name);

                if (ConfigUtils::KeyEquals(key, "Worldspace")) {
                    ParseTypedName(value, "Worldspace", currentEcosystem->worldspace, context);
                }

                else if (ConfigUtils::KeyEquals(key, "Mode")) {
                    if (value == "Ambient")
                        currentEcosystem->mode = EcosystemMode::Ambient;
                    else if (value == "OnDemand")
                        currentEcosystem->mode = EcosystemMode::OnDemand;
                    else if (value == "Both")
                        currentEcosystem->mode = EcosystemMode::Both;
                    else
                        logger::error("Invalid Mode '{}' in {} (Ambient/OnDemand/Both)", value, context);
                }

                else if (ConfigUtils::KeyEquals(key, "Place")) {
                    if (ConfigUtils::KeyEquals(value, "Exterior")) {
                        currentEcosystem->place = EcosystemPlace::Exterior;
                    } else if (ConfigUtils::KeyEquals(value, "Interior")) {
                        currentEcosystem->place = EcosystemPlace::Interior;
                    } else if (ConfigUtils::KeyEquals(value, "Both")) {
                        currentEcosystem->place = EcosystemPlace::Both;
                    } else {
                        ConfigLog::Get()->error("{}: Place='{}' must be Exterior, Interior or Both", context, value);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "XtoX")) {
                    currentEcosystem->hasX =
                        ConfigUtils::ParseIntRange(value, currentEcosystem->xMin, currentEcosystem->xMax);

                    if (!currentEcosystem->hasX) {
                        logger::error("Invalid XtoX '{}' in {} (expected 'Min,Max', e.g. -10,20 or 10,)", value,
                                      context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "YtoY")) {
                    currentEcosystem->hasY =
                        ConfigUtils::ParseIntRange(value, currentEcosystem->yMin, currentEcosystem->yMax);

                    if (!currentEcosystem->hasY) {
                        logger::error("Invalid YtoY '{}' in {} (expected 'Min,Max', e.g. -10,20 or 10,)", value,
                                      context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Region")) {
                    ConfigUtils::ParseTypedNameList(value, "Region", currentEcosystem->regions, context);
                }

                else if (ConfigUtils::KeyEquals(key, "LocationKeyword")) {
                    ConfigUtils::ParseTypedNameList(value, "Keyword", currentEcosystem->locationKeywords, context);
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludeLocationKeyword")) {
                    ConfigUtils::ParseTypedNameList(value, "Keyword", currentEcosystem->excludeLocationKeywords,
                                                    context);
                }

                else if (ConfigUtils::KeyEquals(key, "Location")) {
                    ConfigUtils::ParseTypedNameList(value, "Location", currentEcosystem->locations, context);
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludeLocation")) {
                    ConfigUtils::ParseTypedNameList(value, "Location", currentEcosystem->excludeLocations, context);
                }

                else if (ConfigUtils::KeyEquals(key, "EncounterZone")) {
                    ConfigUtils::ParseTypedNameList(value, "EncounterZone", currentEcosystem->encounterZones, context);
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludeEncounterZone")) {
                    ConfigUtils::ParseTypedNameList(value, "EncounterZone", currentEcosystem->excludeEncounterZones,
                                                    context);
                }

                else if (ConfigUtils::KeyEquals(key, "HasWater")) {
                    std::string lowered = value;

                    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                    if (lowered == "true" || lowered == "false") {
                        currentEcosystem->hasWaterFilter = true;
                        currentEcosystem->hasWater = lowered == "true";
                    } else {
                        logger::error("Invalid HasWater '{}' in {} (expected true/false)", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HasHeight")) {
                    currentEcosystem->hasHeight =
                        ConfigUtils::ParseIntRange(value, currentEcosystem->heightMin, currentEcosystem->heightMax);

                    if (!currentEcosystem->hasHeight) {
                        logger::error("Invalid HasHeight '{}' in {} (expected 'Min,Max', e.g. 5000, or -500,2000)",
                                      value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HasObject")) {
                    ParseAnyTypedNameList(value, currentEcosystem->hasObjects, context, "HasObject");
                }

                else if (ConfigUtils::KeyEquals(key, "HasNotObject") || ConfigUtils::KeyEquals(key, "SpawnAwayFrom")) {
                    ParseAwayRuleList(value, currentEcosystem->awayFrom, context, key);
                }

                else if (ConfigUtils::KeyEquals(key, "SpawnNearWater")) {
                    std::string lowered = value;

                    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                    if (lowered == "true" || lowered == "false") {
                        currentEcosystem->spawnNearWater = lowered == "true";
                    } else {
                        logger::error("Invalid SpawnNearWater '{}' in {} (expected true/false)", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludeCoordinates") ||
                         ConfigUtils::KeyEquals(key, "ExcludeCoordenates")) {
                    if (ConfigUtils::KeyEquals(key, "ExcludeCoordenates")) {
                        logger::warn("{}: 'ExcludeCoordenates' is the old spelling, use 'ExcludeCoordinates'", context);
                    }

                    HoldRect rect;

                    if (ParseHoldRect("Rect", value, rect) || ParseHoldRect("Cell", value, rect)) {
                        currentEcosystem->excludeCoordinates.push_back(rect);
                    } else {
                        logger::error(
                            "Invalid ExcludeCoordinates '{}' in {} (expected 'xMin,xMax,yMin,yMax' or 'X,Y', first "
                            "number of each pair <= second)",
                            value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Hold")) {
                    std::vector<std::string> tokens;
                    ConfigUtils::SplitTopLevel(value, tokens);

                    for (auto token : tokens) {
                        ConfigUtils::Trim(token);

                        if (!token.empty()) {
                            currentEcosystem->holds.push_back(token);
                        }
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Hour")) {
                    currentEcosystem->hasHour =
                        ParseHourRange(value, currentEcosystem->hourStart, currentEcosystem->hourEnd);

                    if (!currentEcosystem->hasHour) {
                        logger::error("Invalid Hour '{}' in {} (expected 'Start,End' from 0 to 24, e.g. 18,4)", value,
                                      context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Chance")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentEcosystem->chance)) {
                        logger::error("Invalid Chance '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Weight")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentEcosystem->weight)) {
                        logger::error("Invalid Weight '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Spawn")) {
                    std::vector<std::string> tokens;
                    ConfigUtils::SplitTopLevel(value, tokens);

                    for (auto token : tokens) {
                        ConfigUtils::Trim(token);

                        if (token.empty()) {
                            continue;
                        }

                        EcosystemSpawnEntry entry;
                        bool valid = true;

                        //
                        // "Actor:X(1-2, 2)+Actor:Y(1-2, 4)" -- members joined by
                        // '+' spawn together; the LAST explicit weight wins.
                        //
                        for (const auto& memberText : SplitSpawnMembers(token)) {
                            EcosystemSpawnMember member;
                            NumericValue memberWeight;
                            bool hasWeight = false;

                            if (!ParseSpawnMember(memberText, member, memberWeight, hasWeight, context)) {
                                valid = false;
                                break;
                            }

                            entry.members.push_back(std::move(member));

                            if (hasWeight) {
                                entry.weight = memberWeight;
                            }
                        }

                        if (!valid || entry.members.empty()) {
                            continue;
                        }

                        currentEcosystem->spawns.push_back(std::move(entry));
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Immunity
            //----------------------------------------

            if (currentImmunity) {
                const std::string context = fmt::format("Immunity '{}'", currentImmunity->name);
                auto& immunity = *currentImmunity;

                if (ConfigUtils::KeyEquals(key, "AV")) {
                    ConfigUtils::ParseNameList(value, immunity.avNames);
                }

                else if (ConfigUtils::KeyEquals(key, "BlockDecrease")) {
                    immunity.blockDecrease = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "BlockIncrease")) {
                    immunity.blockIncrease = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "BlockAll")) {
                    immunity.blockAll = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "PercentBlocked")) {
                    if (!ConfigUtils::ParseNumericValue(value, immunity.percentBlocked)) {
                        logger::error("Invalid PercentBlocked '{}' in {}", value, context);
                        immunity.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "DamageType")) {
                    ConfigUtils::ParseNameList(value, immunity.damageTypes);
                }

                else if (ConfigUtils::KeyEquals(key, "Includes")) {
                    std::vector<std::string> rawNames;
                    ConfigUtils::ParseNameList(value, rawNames);

                    const auto before = immunity.includes.size();

                    ConfigUtils::ParseTypedNameList(value, "Immunity", immunity.includes, context);

                    if (immunity.includes.size() - before != rawNames.size()) {
                        immunity.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Auto")) {
                    immunity.autoApply = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "EffectHasKeyword") ||
                         ConfigUtils::KeyEquals(key, "EffectHasNotKeyword")) {
                    const bool negated = ConfigUtils::KeyEquals(key, "EffectHasNotKeyword");
                    auto& target = negated ? immunity.effectHasNotKeywords : immunity.effectHasKeywords;

                    std::vector<std::string> rawNames;
                    ConfigUtils::ParseNameList(value, rawNames);

                    const auto before = target.size();

                    ConfigUtils::ParseTypedNameList(value, "Keyword", target, context);

                    if (target.size() - before != rawNames.size()) {
                        immunity.invalid = true;
                    }
                }

                else if (ParseActorConditionKey(key, value, immunity.holderConditions, "", context) ||
                         ParseActorConditionKey(key, value, immunity.sourceConditions, "Source", context)) {
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Senses
            //----------------------------------------

            if (currentSenses) {
                const std::string context = fmt::format("Senses '{}'", currentSenses->name);
                auto& senses = *currentSenses;

                if (ConfigUtils::KeyEquals(key, "Filter")) {
                    std::vector<std::string> tokens;
                    ConfigUtils::SplitTopLevel(value, tokens);

                    SensesFilterConfig filter;
                    bool hasRadius = false, ok = true;

                    for (const auto& token : tokens) {
                        std::string type, name;

                        if (token.rfind("Global:", 0) == 0 &&
                            (token.find("==") != std::string::npos || token.find("!=") != std::string::npos)) {
                            filter.conditions.push_back(token.substr(7));  // "Name==1" / "Name!=1"
                        } else if (token.rfind("Global:", 0) == 0) {
                            hasRadius = ConfigUtils::ParseNumericValue(token, filter.radius);
                            ok = ok && hasRadius;
                        } else if (ConfigUtils::SplitTypedReference(token, type, name)) {
                            if (type == "Keyword")
                                filter.keywords.push_back(name);
                            else if (type == "Form")
                                filter.forms.push_back(name);
                            else if (type == "EffectShader")
                                filter.effectShader = name;
                            else {
                                logger::error("Unknown '{}' in Filter of {}", type, context);
                                ok = false;
                            }
                        } else if (ConfigUtils::ParseNumericValue(token, filter.radius)) {
                            hasRadius = true;
                        } else {
                            logger::error("Invalid Filter term '{}' in {}", token, context);
                            ok = false;
                        }
                    }

                    if (ok && hasRadius && !filter.effectShader.empty() &&
                        (!filter.keywords.empty() || !filter.forms.empty())) {
                        senses.filters.push_back(std::move(filter));
                    } else {
                        logger::error("Filter needs Keyword:/Form:, one EffectShader: and a radius in {}", context);
                        senses.invalid = true;
                    }
                } else if (ConfigUtils::KeyEquals(key, "IntroImod"))
                    ParseTypedName(value, "ImageSpaceModifier", senses.introImod, context);
                else if (ConfigUtils::KeyEquals(key, "MainImod"))
                    ParseTypedName(value, "ImageSpaceModifier", senses.mainImod, context);
                else if (ConfigUtils::KeyEquals(key, "OutroImod"))
                    ParseTypedName(value, "ImageSpaceModifier", senses.outroImod, context);
                else if (ConfigUtils::KeyEquals(key, "IntroSound"))
                    ParseTypedName(value, "Sound", senses.introSound, context);
                else if (ConfigUtils::KeyEquals(key, "OutroSound"))
                    ParseTypedName(value, "Sound", senses.outroSound, context);
                else if (ConfigUtils::KeyEquals(key, "IntroDelay"))
                    ConfigUtils::ParseNumericValue(value, senses.introDelay);
                else if (ConfigUtils::KeyEquals(key, "ImodStrength"))
                    ConfigUtils::ParseNumericValue(value, senses.imodStrength);
                else if (ConfigUtils::KeyEquals(key, "ScanInterval"))
                    ConfigUtils::ParseNumericValue(value, senses.scanInterval);
                else if (ConfigUtils::KeyEquals(key, "OutroDelay"))
                    ConfigUtils::ParseNumericValue(value, senses.outroDelay);
                else if (ConfigUtils::KeyEquals(key, "Block"))
                    ParseActorConditionKey("HasForm", value, senses.blockConditions, "", context);
                else if (ConfigUtils::KeyEquals(key, "FailMessage")) {
                    senses.failMessage = value;
                    ConfigUtils::Trim(senses.failMessage);
                }
                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Dialogue
            //----------------------------------------

            if (currentDialogue) {
                const std::string context = fmt::format("Dialogue '{}'", currentDialogue->name);
                auto& dialogue = *currentDialogue;

                std::vector<std::string>* list = nullptr;

                if (ConfigUtils::KeyEquals(key, "Info")) {
                    list = &dialogue.infos;
                } else if (ConfigUtils::KeyEquals(key, "After")) {
                    list = &dialogue.afterTopics;
                } else if (ConfigUtils::KeyEquals(key, "AddTopic")) {
                    list = &dialogue.addTopics;
                } else if (ConfigUtils::KeyEquals(key, "HasSaid")) {
                    list = &dialogue.hasSaid;
                } else if (ConfigUtils::KeyEquals(key, "HasNotSaid")) {
                    list = &dialogue.hasNotSaid;
                } else if (ConfigUtils::KeyEquals(key, "ReplaceWhenSaid")) {
                    list = &dialogue.replaceWhenSaid;
                } else if (ConfigUtils::KeyEquals(key, "ReplaceWhenNotSaid")) {
                    list = &dialogue.replaceWhenNotSaid;
                }

                if (list) {
                    std::vector<std::string> tokens;
                    ConfigUtils::SplitTopLevel(value, tokens);

                    for (auto& token : tokens) {
                        ConfigUtils::Trim(token);

                        if (!token.empty()) {
                            list->push_back(token);
                        }
                    }
                } else if (ConfigUtils::KeyEquals(key, "ReplaceResponses")) {
                    std::string text = value;
                    ConfigUtils::Trim(text);
                    dialogue.replaceFragments = false;

                    // "Plugin.esp|0xFORMID" or "Plugin.esp|0xFORMID(true)"
                    if (!text.empty() && text.back() == ')') {
                        if (const auto open = text.rfind('('); open != std::string::npos) {
                            std::string flag = text.substr(open + 1, text.size() - open - 2);
                            ConfigUtils::Trim(flag);
                            std::transform(flag.begin(), flag.end(), flag.begin(),
                                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                            dialogue.replaceFragments = flag == "true" || flag == "1";
                            text = text.substr(0, open);
                            ConfigUtils::Trim(text);
                        }
                    }

                dialogue.replaceResponses = text;

                } else if (!ParseActorConditionKey(key, value, dialogue.speakerConditions, "Speaker", context)) {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Level
            //----------------------------------------

            if (currentLevelScale) {
                const std::string context = fmt::format("LevelScale '{}'", currentLevelScale->name);

                if (ConfigUtils::KeyEquals(key, "Filters")) {
                    currentLevelScale->filters.formGroups = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "AttackDamageMultiplier")) {
                    currentLevelScale->attackDamageMultiplier = value;
                    ConfigUtils::Trim(currentLevelScale->attackDamageMultiplier);
                }

                else if (ConfigUtils::KeyEquals(key, "Threshold")) {
                    ValueThresholdRange range;

                    if (ConfigUtils::ParseValueThresholdRange(value, range)) {
                        currentLevelScale->thresholds.push_back(range);
                    } else {
                        logger::warn("Ignoring invalid Threshold in {}", context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "MagnitudeEffect")) {
                    ConfigUtils::ParseTypedNameList(value, "MagicEffect", currentLevelScale->magnitudeEffects, context);
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Keyword
            //----------------------------------------

            if (currentKeyword) {
                const std::string context = fmt::format("Keyword '{}'", currentKeyword->name);
                auto& rule = *currentKeyword;

                if (ConfigUtils::KeyEquals(key, "Type")) {
                    if (ParseKeywordTargetType(value, rule.type)) {
                        rule.hasType = true;
                    } else {
                        logger::error("Unknown Type '{}' in {}", value, context);
                        rule.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Add")) {
                    ParseKeywordNames(value, rule.add, context, rule);
                }

                else if (ConfigUtils::KeyEquals(key, "HasNotKeyword")) {
                    ParseKeywordNames(value, rule.hasNotKeywords, context, rule);
                }

                else if (ConfigUtils::KeyEquals(key, "HasKeyword")) {
                    for (const auto& group : ConfigUtils::ParseGroupExpression(value)) {
                        std::vector<std::string> names;

                        for (const auto& token : group) {
                            std::string name;

                            if (ParseTypedName(token, "Keyword", name, context)) {
                                names.push_back(name);
                            } else {
                                rule.invalid = true;
                            }
                        }

                        if (!names.empty()) {
                            rule.hasKeywordGroups.push_back(std::move(names));
                        }
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Include")) {
                    ConfigUtils::ParseNameList(value, rule.includeForms);
                }

                else if (ConfigUtils::KeyEquals(key, "Exclude")) {
                    ConfigUtils::ParseNameList(value, rule.excludeForms);
                }

                else if (ConfigUtils::KeyEquals(key, "Plugin")) {
                    ConfigUtils::ParseNameList(value, rule.plugins);
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludePlugin")) {
                    ConfigUtils::ParseNameList(value, rule.excludePlugins);
                }

                else if (ConfigUtils::KeyEquals(key, "RequiresFlags")) {
                    if (!ParseKeywordFlagMask(value, rule.requiresFlags, context, "RequiresFlags")) {
                        rule.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ExcludesFlags")) {
                    if (!ParseKeywordFlagMask(value, rule.excludesFlags, context, "ExcludesFlags")) {
                        rule.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Delivery")) {
                    if (!ParseKeywordDeliveryMask(value, rule.deliveryMask, context)) {
                        rule.invalid = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Resistance")) {
                    if (!ParseTypedName(value, "ActorValue", rule.resistance, context)) {
                        rule.invalid = true;
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Hold
            //----------------------------------------

            if (currentHold) {
                const std::string context = fmt::format("Hold '{}'", currentHold->name);

                if (ConfigUtils::KeyEquals(key, "Worldspace")) {
                    ParseTypedName(value, "Worldspace", currentHold->worldspace, context);
                }

                else if (ConfigUtils::KeyEquals(key, "Rect") || ConfigUtils::KeyEquals(key, "Row") ||
                         ConfigUtils::KeyEquals(key, "Cell")) {
                    const std::string_view kind = ConfigUtils::KeyEquals(key, "Rect")  ? "Rect"
                                                  : ConfigUtils::KeyEquals(key, "Row") ? "Row"
                                                                                       : "Cell";

                    HoldRect rect;

                    if (ParseHoldRect(kind, value, rect)) {
                        currentHold->rects.push_back(rect);
                    } else {
                        logger::error(
                            "Invalid {} '{}' in {} (expected Rect=xMin,xMax,yMin,yMax / Row=xMin,xMax,Y / Cell=X,Y, "
                            "min <= max)",
                            kind, value, context);
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Model
            //----------------------------------------

            if (currentModel) {
                const std::string context = fmt::format("Model '{}'", currentModel->name);

                if (ConfigUtils::KeyEquals(key, "Mesh")) {
                    std::string mesh = value;

                    if (mesh.size() > 5 && (mesh.rfind("Mesh:", 0) == 0 || mesh.rfind("mesh:", 0) == 0)) {
                        mesh.erase(0, 5);
                    }

                    ConfigUtils::Trim(mesh);
                    currentModel->mesh = mesh;
                }

                else if (ConfigUtils::KeyEquals(key, "Location")) {
                    ConfigUtils::ParseTypedNameList(value, "Location", currentModel->locations, context);
                }

                else if (ConfigUtils::KeyEquals(key, "Hold")) {
                    std::vector<std::string> tokens;
                    ConfigUtils::SplitTopLevel(value, tokens);

                    for (auto token : tokens) {
                        ConfigUtils::Trim(token);

                        if (!token.empty()) {
                            currentModel->holds.push_back(token);
                        }
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HasForm")) {
                    currentModel->conditions.formGroups = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "HasNotForm")) {
                    currentModel->conditions.notFormNames = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "HasLevel")) {
                    if (ConfigUtils::ParseNumericValue(value, currentModel->conditions.minLevel)) {
                        currentModel->conditions.hasMinLevel = true;
                    } else {
                        logger::error("Invalid HasLevel '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HasAWASkillLevel")) {
                    currentModel->conditions.skillLevelConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "Skill");
                }

                else if (ConfigUtils::KeyEquals(key, "HasVanillaValue")) {
                    currentModel->conditions.vanillaValueConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "ActorValue");
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Nif
            //----------------------------------------

            if (currentNif) {
                const std::string context = fmt::format("Nif '{}'", currentNif->name);

                if (ConfigUtils::KeyEquals(key, "Base")) {
                    ParseAnyTypedNameList(value, currentNif->bases, context, "Base");
                }

                else if (ConfigUtils::KeyEquals(key, "Keyword")) {
                    ConfigUtils::ParseTypedNameList(value, "Keyword", currentNif->keywords, context);
                }

                else if (ConfigUtils::KeyEquals(key, "Shape")) {
                    ConfigUtils::ParseNameList(value, currentNif->shapes);
                }

                else if (ConfigUtils::KeyEquals(key, "Texture")) {
                    NifTextureOverride tex;

                    if (ParseNifTexture(value, tex, context)) {
                        // mesmo slot repetido: a ultima linha ganha
                        std::erase_if(currentNif->textures,
                                      [&](const NifTextureOverride& t) { return t.slot == tex.slot; });
                        currentNif->textures.push_back(tex);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Alpha")) {
                    if (ConfigUtils::ParseNumericValue(value, currentNif->alpha)) {
                        currentNif->hasAlpha = true;
                    } else {
                        logger::error("Invalid Alpha '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "AlphaBlend")) {
                    currentNif->alphaBlend = ConfigUtils::ParseBool(value);
                    currentNif->hasAlphaBlend = true;
                }

                else if (ConfigUtils::KeyEquals(key, "EmissiveColor")) {
                    if (ParseNifColor(value, currentNif->emissiveR, currentNif->emissiveG, currentNif->emissiveB)) {
                        currentNif->hasEmissiveColor = true;
                    } else {
                        logger::error("Invalid EmissiveColor '{}' in {} (expected R,G,B 0-255 or #RRGGBB)", value,
                                      context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "EmissiveMultiple")) {
                    if (ConfigUtils::ParseNumericValue(value, currentNif->emissiveMultiple)) {
                        currentNif->hasEmissiveMultiple = true;
                    } else {
                        logger::error("Invalid EmissiveMultiple '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Fade")) {
                    if (ConfigUtils::ParseNumericValue(value, currentNif->fade)) {
                        currentNif->hasFade = true;
                    } else {
                        logger::error("Invalid Fade '{}' in {}", value, context);
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Skill
            //----------------------------------------

            if (currentSkill) {
                if (ConfigUtils::KeyEquals(key, "Entries")) {
                    ParseAbilityReferenceList(value, currentSkill->entries,
                                              fmt::format("Skill '{}'", currentSkill->name));
                }

                else if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                    currentSkill->displayName = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Icon")) {
                    currentSkill->iconPath = value;
                }

                else if (ConfigUtils::KeyEquals(key, "MaxLevel")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->maxLevel)) {
                        logger::error("Invalid MaxLevel '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ReflectOnGlobal")) {
                    ParseTypedName(value, "Global", currentSkill->reflectOnGlobal,
                                   fmt::format("Skill '{}'", currentSkill->name));
                }

                else if (ConfigUtils::KeyEquals(key, "XPCurve")) {
                    std::string type, rest;

                    if (!ConfigUtils::SplitTypedReference(value, type, rest)) {
                        // No "Type:" prefix: the usual static form (Linear/Power).
                        SkillXPCurve curve;

                        if (ConfigUtils::ParseSkillXPCurve(value, curve)) {
                            currentSkill->curve = curve;
                        } else {
                            logger::warn("Unknown XPCurve value '{}' in skill '{}'", value, currentSkill->name);
                        }
                    } else if (type == "Global") {
                        currentSkill->curveUsesGlobalForm = ConfigUtils::ParseXPCurveGlobalForm(
                            rest, currentSkill->curveGlobalCode, fmt::format("Skill '{}'", currentSkill->name));
                    } else {
                        logger::warn("Unknown XPCurve value '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "XPBase")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->xpBase)) {
                        logger::error("Invalid XPBase '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "XPFactor")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->xpFactor)) {
                        logger::error("Invalid XPFactor '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "XPSource")) {
                    ConfigUtils::ParseSkillXPSourceList(value, currentSkill->xpSources);
                }

                else if (ConfigUtils::KeyEquals(key, "Priority")) {
                    ConfigUtils::ParseSkillPriorityList(value, currentSkill->priorities);
                }

                else if (ConfigUtils::KeyEquals(key, "PersistentNPCsList")) {
                    ParseTypedName(value, "FormList", currentSkill->persistentNPCsList,
                                   fmt::format("Skill '{}'", currentSkill->name));
                }

                else if (ConfigUtils::KeyEquals(key, "UpdateOnLevelUp")) {
                    std::string trimmedValue = value;
                    ConfigUtils::Trim(trimmedValue);

                    // Function:UpdateGlobal(Global:X, Expression) has a completely different shape from the
                    // Ability:/Perk: forms below (Global + expression, no index/magnitude), so it goes to its
                    // own list instead of being forced through ParseSkillLevelEffect.
                    if (trimmedValue.rfind("Function:UpdateGlobal(", 0) == 0 && !trimmedValue.empty() &&
                        trimmedValue.back() == ')') {
                        auto openParen = trimmedValue.find('(');
                        std::string args = trimmedValue.substr(openParen + 1, trimmedValue.size() - openParen - 2);

                        SkillGlobalUpdateConfig globalUpdate;

                        if (ConfigUtils::ParseSkillGlobalUpdate(args, globalUpdate)) {
                            currentSkill->globalUpdates.push_back(globalUpdate);
                        } else {
                            logger::warn("Ignoring invalid UpdateOnLevelUp (Function:UpdateGlobal) in skill '{}'",
                                         currentSkill->name);
                        }
                    } else {
                        SkillLevelEffectConfig effect;

                        if (ConfigUtils::ParseSkillLevelEffect(value, effect)) {
                            currentSkill->levelEffects.push_back(effect);
                        } else {
                            logger::warn("Ignoring invalid UpdateOnLevelUp in skill '{}'", currentSkill->name);
                        }
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "IncreaseVanillaLevel")) {
                    currentSkill->increaseVanillaLevel = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "KillXPByLevel")) {
                    currentSkill->killXPByLevel = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "KillXPByLevelMin")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->killXPByLevelMin)) {
                        logger::error("Invalid KillXPByLevelMin '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "KillXPByLevelMax")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->killXPByLevelMax)) {
                        logger::error("Invalid KillXPByLevelMax '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "VanillaPerkPoints")) {
                    currentSkill->vanillaPerkPoints = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "UsesPerPoint")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentSkill->usesPerPoint)) {
                        logger::error("Invalid UsesPerPoint '{}' in skill '{}'", value, currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Level")) {
                    SkillNPCPerkEntry entry;

                    if (ConfigUtils::ParseSkillNPCPerkLevel(value, entry)) {
                        currentSkill->npcPerkLevels.push_back(entry);
                    } else {
                        logger::warn("Ignoring invalid Level= in skill '{}'", currentSkill->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "BlockEffectDescription")) {
                    ConfigUtils::ParseSkillDescriptionGateList(value, currentSkill->descriptionGates);
                }

                else {
                    logger::warn("Unknown key '{}' in skill '{}'", key, currentSkill->name);
                }

                continue;
            }

            //----------------------------------------
            // Condition
            //----------------------------------------

            if (currentCondition) {
                const std::string context = "Condition '" + currentCondition->name + "'";

                if (ConfigUtils::KeyEquals(key, "Duration")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentCondition->duration)) {
                        logger::error("Invalid Duration '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "MaxStacks")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentCondition->maxStacks)) {
                        logger::error("Invalid MaxStacks '{}' in {}", value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Effect")) {
                    ParseConditionEffectList(value, currentCondition->effects, context);
                }

                else if (ConfigUtils::KeyEquals(key, "StackEffect")) {
                    ConditionStackEffectConfig stackEffect;

                    if (ParseConditionStackEffect(value, stackEffect, context)) {
                        currentCondition->stackEffects.push_back(std::move(stackEffect));
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "StackDamageTaken")) {
                    std::vector<std::string> parts;

                    ConfigUtils::ParseNameList(value, parts);

                    ConditionStackDamageTakenConfig entry;

                    char* end = nullptr;
                    const unsigned long stacks = parts.size() == 4 ? std::strtoul(parts[0].c_str(), &end, 10) : 0;

                    if (parts.size() == 4 && end && *end == '\0' && stacks > 0 &&
                        ConfigUtils::ParseNumericValue(parts[3], entry.percent)) {
                        entry.stacks = static_cast<std::uint32_t>(stacks);
                        entry.damageType = parts[1];
                        entry.actorValue = parts[2];

                        currentCondition->stackDamageTaken.push_back(std::move(entry));
                    } else {
                        logger::error(
                            "Invalid StackDamageTaken '{}' in {}: expected Stacks, DamageType, ActorValue, Percent",
                            value, context);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Opposes")) {
                    ConfigUtils::ParseNameList(value, currentCondition->opposes);
                }

                else if (ConfigUtils::KeyEquals(key, "OpposeMode")) {
                    currentCondition->opposeMode = value;
                }

                else if (ConfigUtils::KeyEquals(key, "PreventsDetection")) {
                    currentCondition->preventsDetection = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "ResistValue")) {
                    currentCondition->resistValue = value;
                    ConfigUtils::Trim(currentCondition->resistValue);
                }

                else if (ParseActorConditionKey(key, value, currentCondition->holdConditions, "HoldWhileTarget",
                                                context) ||
                         ParseActorConditionKey(key, value, currentCondition->holdSourceConditions, "HoldWhileSource",
                                                context)) {
                    // HoldWhile*= keys (see ConditionConfig::holdConditions).
                }

                else if (ConfigUtils::KeyEquals(key, "InterruptActions")) {
                    ConfigUtils::ParseNameList(value, currentCondition->interruptActions);
                }

                else if (ConfigUtils::KeyEquals(key, "InterruptCooldown")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentCondition->interruptCooldown)) {
                        logger::error("Invalid InterruptCooldown '{}' in {}", value, context);
                    }
                }

                else {
                    logger::warn("Unknown key '{}' in {}", key, context);
                }

                continue;
            }

            //----------------------------------------
            // Value
            //----------------------------------------

            if (currentValue) {
                if (ConfigUtils::KeyEquals(key, "Min")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->minValue)) {
                        logger::error("Invalid Min '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Max")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->maxValue)) {
                        logger::error("Invalid Max '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Default")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->defaultValue)) {
                        logger::error("Invalid Default '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Rule")) {
                    ValueRule rule;

                    if (ConfigUtils::ParseValueRule(value, rule)) {
                        currentValue->rules.push_back(rule);
                    } else {
                        logger::warn("Ignoring invalid Rule in value '{}'", currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ReflectOnGlobal")) {
                    ParseTypedName(value, "Global", currentValue->reflectOnGlobal,
                                   fmt::format("Value '{}'", currentValue->name));
                }

                else if (ConfigUtils::KeyEquals(key, "ClampToMax")) {
                    currentValue->clampToMax = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "AttackDamageMultiplier")) {
                    currentValue->attackDamageMultiplier = value;
                    ConfigUtils::Trim(currentValue->attackDamageMultiplier);
                }

                else if (ConfigUtils::KeyEquals(key, "Threshold")) {
                    ValueThresholdRange range;

                    if (ConfigUtils::ParseValueThresholdRange(value, range)) {
                        currentValue->thresholds.push_back(range);
                    } else {
                        logger::warn("Ignoring invalid Threshold in value '{}'", currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Overflow")) {
                    ConfigUtils::ParseNameList(value, currentValue->overflowEffects);
                }

                else if (ConfigUtils::KeyEquals(key, "HUD")) {
                    currentValue->hud = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "HUDName")) {
                    currentValue->hudName = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDValueColor")) {
                    currentValue->hudValueColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDBackgroundColor")) {
                    currentValue->hudBackgroundColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDIconColor")) {
                    currentValue->hudIconColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Icon")) {
                    currentValue->iconPath = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDPersistenceMode")) {
                    // Only writes on success (and logs why otherwise), so a bad line keeps the default.
                    ConfigUtils::ParseHUDPersistenceModeField(value, currentValue->hudPersistenceMode,
                                                              fmt::format("value '{}'", currentValue->name));
                }

                else if (ConfigUtils::KeyEquals(key, "HUDPositionX")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->hudPositionX)) {
                        logger::error("Invalid HUDPositionX '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HUDPositionY")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->hudPositionY)) {
                        logger::error("Invalid HUDPositionY '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HUDScale")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentValue->hudScale)) {
                        logger::error("Invalid HUDScale '{}' in value '{}'", value, currentValue->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HUDIconMode")) {
                    ConfigUtils::ParseHUDIconModeField(value, currentValue->hudIconMode,
                                                       fmt::format("value '{}'", currentValue->name));
                }

                else if (ConfigUtils::KeyEquals(key, "HUDDirection")) {
                    ConfigUtils::ParseHUDDirectionField(value, currentValue->hudDirection,
                                                        fmt::format("value '{}'", currentValue->name));
                }

                else if (ConfigUtils::KeyEquals(key, "HUDGlowRange")) {
                    auto dash = value.find('-');

                    std::string minStr = dash == std::string::npos ? "" : value.substr(0, dash);
                    std::string maxStr = dash == std::string::npos ? "" : value.substr(dash + 1);

                    ConfigUtils::Trim(minStr);
                    ConfigUtils::Trim(maxStr);

                    if (dash == std::string::npos || dash == 0 ||
                        !ConfigUtils::ParseNumericValue(minStr, currentValue->hudGlowMin) ||
                        !ConfigUtils::ParseNumericValue(maxStr, currentValue->hudGlowMax)) {
                        logger::error("Invalid HUDGlowRange '{}' in value '{}' (expected Min-Max)", value,
                                      currentValue->name);
                    } else {
                        currentValue->hasHudGlow = true;
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HUDGlowColor")) {
                    currentValue->hudGlowColor = value;
                }

                else {
                    logger::warn("Unknown key '{}' in value '{}'", key, currentValue->name);
                }

                continue;
            }

            //----------------------------------------
            // Cycle
            //----------------------------------------

            if (currentCycle) {
                if (ConfigUtils::KeyEquals(key, "Entries")) {
                    ParseAbilityReferenceList(value, currentCycle->entries,
                                              fmt::format("Cycle '{}'", currentCycle->name));
                }

                else if (ConfigUtils::KeyEquals(key, "Behavior")) {
                    currentCycle->behavior = ConfigUtils::ParseCycleBehavior(value);
                }

                else if (ConfigUtils::KeyEquals(key, "RequiresOwnership")) {
                    currentCycle->requiresOwnership = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "Persistent")) {
                    //
                    // Off/OnUp/OnDown -- replaces the old separate
                    // Persistent=true/false + PersistentDirection=Up/Down
                    // pair (which allowed the nonsensical
                    // "Persistent=false" + "PersistentDirection=Down"
                    // combo). Case-insensitive, same as PersistentDirection
                    // used to be.
                    //
                    std::string mode = value;

                    std::transform(mode.begin(), mode.end(), mode.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                    if (mode == "off") {
                        currentCycle->persistent = false;
                        currentCycle->persistentDirection = PersistentDirection::Up;
                    } else if (mode == "onup") {
                        currentCycle->persistent = true;
                        currentCycle->persistentDirection = PersistentDirection::Up;
                    } else if (mode == "ondown") {
                        currentCycle->persistent = true;
                        currentCycle->persistentDirection = PersistentDirection::Down;
                    } else {
                        logger::warn("Unknown Persistent value '{}' in cycle '{}', defaulting to Off", value,
                                     currentCycle->name);

                        currentCycle->persistent = false;
                        currentCycle->persistentDirection = PersistentDirection::Up;
                    }

                    logger::info("Cycle '{}' Persistent set to {}", currentCycle->name, mode);
                }

                else if (ConfigUtils::KeyEquals(key, "ActivateKeys")) {
                    ConfigUtils::ParseKeyList(value, currentCycle->activateKeys);
                }

                else if (ConfigUtils::KeyEquals(key, "ActivateDoubleTap")) {
                    currentCycle->activateDoubleTap = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "CycleKeys")) {
                    ConfigUtils::ParseKeyList(value, currentCycle->cycleKeys);
                }

                else if (ConfigUtils::KeyEquals(key, "CycleDoubleTap")) {
                    currentCycle->cycleDoubleTap = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "Slot")) {
                    currentCycle->slot = ConfigUtils::ParseSlot(value);
                }

                else if (ConfigUtils::KeyEquals(key, "HUDBackgroundColor")) {
                    currentCycle->hudBackgroundColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDIconColor")) {
                    currentCycle->hudIconColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDHeaderColor")) {
                    currentCycle->hudHeaderColor = value;
                }

                else if (ConfigUtils::KeyEquals(key, "HUDTextColor")) {
                    currentCycle->hudTextColor = value;
                }

                else {
                    logger::warn("Unknown key '{}' in cycle '{}'", key, currentCycle->name);
                }

                continue;
            }

            //----------------------------------------
            // Trigger
            //----------------------------------------

            if (currentTrigger) {
                if (ConfigUtils::KeyEquals(key, "Entries")) {
                    ConfigUtils::ParseTriggerEntryList(value, currentTrigger->entryNames,
                                                       currentTrigger->entryFunctions,
                                                       fmt::format("Trigger '{}'", currentTrigger->name));
                }

                else if (ConfigUtils::KeyEquals(key, "EntriesFail")) {
                    ConfigUtils::ParseTriggerEntryList(value, currentTrigger->failEntryNames,
                                                       currentTrigger->failEntryFunctions,
                                                       fmt::format("Trigger '{}'", currentTrigger->name));
                }

                else if (ConfigUtils::KeyEquals(key, "SourceHasForm")) {
                    currentTrigger->sourceConditions.formGroups = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "SourceHasLevel")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->sourceConditions.minLevel)) {
                        currentTrigger->sourceConditions.hasMinLevel = true;
                    } else {
                        logger::error("Invalid SourceHasLevel '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SourceHasNotForm")) {
                    currentTrigger->sourceConditions.notFormNames = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "SourceHasAWASkillLevel")) {
                    currentTrigger->sourceConditions.skillLevelConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "Skill");
                }

                else if (ConfigUtils::KeyEquals(key, "SourceHasVanillaValue")) {
                    currentTrigger->sourceConditions.vanillaValueConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "ActorValue");
                }

                else if (ConfigUtils::KeyEquals(key, "SourceShouldBeBlocking")) {
                    currentTrigger->sourceConditions.shouldBeBlocking = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "SourceShouldNotBeBlocking")) {
                    currentTrigger->sourceConditions.shouldNotBeBlocking = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "TargetHasForm")) {
                    currentTrigger->targetConditions.formGroups = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "TargetHasLevel")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->targetConditions.minLevel)) {
                        currentTrigger->targetConditions.hasMinLevel = true;
                    } else {
                        logger::error("Invalid TargetHasLevel '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "TargetHasNotForm")) {
                    currentTrigger->targetConditions.notFormNames = ConfigUtils::ParseGroupExpression(value);
                }

                else if (ConfigUtils::KeyEquals(key, "TargetHasAWASkillLevel")) {
                    currentTrigger->targetConditions.skillLevelConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "Skill");
                }

                else if (ConfigUtils::KeyEquals(key, "TargetHasVanillaValue")) {
                    currentTrigger->targetConditions.vanillaValueConditions =
                        ConfigUtils::ParseValueConditionGroupExpression(value, "ActorValue");
                }

                else if (ConfigUtils::KeyEquals(key, "TargetShouldBeBlocking")) {
                    currentTrigger->targetConditions.shouldBeBlocking = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "TargetShouldNotBeBlocking")) {
                    currentTrigger->targetConditions.shouldNotBeBlocking = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "ApplyOn")) {
                    TriggerActor actor;

                    if (ConfigUtils::ParseTriggerActor(value, actor)) {
                        currentTrigger->applyOn = actor;
                    } else {
                        logger::warn("Unknown ApplyOn value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ApplyFrom")) {
                    TriggerActor actor;

                    if (ConfigUtils::ParseTriggerActor(value, actor)) {
                        currentTrigger->applyFrom = actor;
                    } else {
                        logger::warn("Unknown ApplyFrom value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ApplyOnRadius")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->applyOnRadius)) {
                        currentTrigger->hasApplyOnRadius = true;
                    } else {
                        logger::error("Invalid ApplyOnRadius '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ApplyOnRadiusMax")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentTrigger->applyOnRadiusMax)) {
                        logger::error("Invalid ApplyOnRadiusMax '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadFromCondition")) {
                    currentTrigger->spreadFromCondition = value;
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadStacks")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->spreadStacks)) {
                        currentTrigger->hasSpreadStacks = true;
                    } else {
                        logger::error("Invalid SpreadStacks '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadFromEffect")) {
                    currentTrigger->spreadFromEffect = value;
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadRadius")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->spreadRadius)) {
                        currentTrigger->hasSpreadRadius = true;
                    } else {
                        logger::error("Invalid SpreadRadius '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadAngle")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->spreadAngle)) {
                        currentTrigger->hasSpreadAngle = true;
                    } else {
                        logger::error("Invalid SpreadAngle '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SpreadWindow")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->spreadWindow)) {
                        currentTrigger->hasSpreadWindow = true;
                    } else {
                        logger::error("Invalid SpreadWindow '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SwapProjectile")) {
                    std::vector<std::string> names;

                    ConfigUtils::ParseNameList(value, names);

                    // "MagicEffect:" / "Projectile:" prefixes are accepted (bare EditorIDs too).
                    const auto stripPrefix = [](std::string& name, std::string_view prefix) {
                        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
                            name.erase(0, prefix.size());
                        }
                    };

                    if (names.size() == 2) {
                        stripPrefix(names[0], "MagicEffect:");
                        stripPrefix(names[1], "Projectile:");

                        currentTrigger->swapProjectiles.emplace_back(names[0], names[1]);
                    } else {
                        logger::error(
                            "Invalid SwapProjectile '{}' in Trigger '{}': expected "
                            "MagicEffect:EditorID,Projectile:EditorID",
                            value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "SwapHitShader")) {
                    std::vector<std::string> names;

                    ConfigUtils::ParseNameList(value, names);

                    const auto stripPrefix = [](std::string& name, std::string_view prefix) {
                        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
                            name.erase(0, prefix.size());
                        }
                    };

                    if (names.size() == 2) {
                        stripPrefix(names[0], "MagicEffect:");
                        stripPrefix(names[1], "EffectShader:");

                        currentTrigger->swapHitShaders.emplace_back(names[0], names[1]);
                    } else {
                        logger::error(
                            "Invalid SwapHitShader '{}' in Trigger '{}': expected "
                            "MagicEffect:EditorID,EffectShader:EditorID",
                            value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "IgnoreResistance")) {
                    std::vector<std::string> names;

                    ConfigUtils::ParseNameList(value, names);

                    // The usual "MagicEffect:EditorID" form is accepted (a bare EditorID too).
                    constexpr std::string_view effectPrefix = "MagicEffect:";

                    for (auto& name : names) {
                        if (name.size() > effectPrefix.size() &&
                            name.compare(0, effectPrefix.size(), effectPrefix) == 0) {
                            name.erase(0, effectPrefix.size());
                        }
                    }

                    if (names.empty()) {
                        logger::error("Invalid IgnoreResistance '{}' in Trigger '{}': expected MagicEffectEditorIDs",
                                      value, currentTrigger->name);
                    } else {
                        currentTrigger->ignoreResistEffects.insert(currentTrigger->ignoreResistEffects.end(),
                                                                   names.begin(), names.end());
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ScaleEffectMagnitude") ||
                         ConfigUtils::KeyEquals(key, "ScaleEffectDuration")) {
                    const auto comma = value.find(',');

                    if (comma == std::string::npos) {
                        logger::error("Invalid {} '{}' in Trigger '{}': expected 'Selector, Expression'", key, value,
                                      currentTrigger->name);
                    } else {
                        TriggerConfig::EffectScaleConfig scale;
                        scale.duration = ConfigUtils::KeyEquals(key, "ScaleEffectDuration");
                        scale.selector = value.substr(0, comma);
                        scale.expression = value.substr(comma + 1);
                        ConfigUtils::Trim(scale.selector);
                        ConfigUtils::Trim(scale.expression);

                        currentTrigger->effectScales.push_back(std::move(scale));
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "TriggerEvent")) {
                    ConfigUtils::ParseTriggerEventList(value, currentTrigger->triggerEvents);
                }

                else if (ConfigUtils::KeyEquals(key, "AfterTriggerEvent")) {
                    std::vector<TriggerEventFilter> afterEvents;
                    ConfigUtils::ParseTriggerEventList(value, afterEvents);

                    for (const auto& afterEvent : afterEvents) {
                        currentTrigger->afterTriggerEvents.push_back(afterEvent.type);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Counter")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->counter)) {
                        currentTrigger->hasCounter = true;
                    } else {
                        logger::error("Invalid Counter '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "CounterMode")) {
                    TriggerCounterMode mode;

                    if (ConfigUtils::ParseTriggerCounterMode(value, mode)) {
                        currentTrigger->counterMode = mode;
                    } else {
                        logger::warn("Unknown CounterMode value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "OverrideMagnitude")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->overrideMagnitude)) {
                        currentTrigger->hasOverrideMagnitude = true;
                    } else {
                        logger::error("Invalid OverrideMagnitude '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Cooldown")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentTrigger->cooldown)) {
                        logger::error("Invalid Cooldown '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Delay")) {
                    if (!ConfigUtils::ParseNumericValue(value, currentTrigger->delay)) {
                        logger::error("Invalid Delay '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "CooldownMode")) {
                    TriggerCounterMode mode;

                    if (ConfigUtils::ParseTriggerCounterMode(value, mode)) {
                        currentTrigger->cooldownMode = mode;
                    } else {
                        logger::warn("Unknown CooldownMode value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "CooldownAfterEffect")) {
                    std::string effectName = value;

                    constexpr std::string_view prefix = "MagicEffect:";

                    if (effectName.size() > prefix.size() && effectName.compare(0, prefix.size(), prefix) == 0) {
                        effectName.erase(0, prefix.size());
                    }

                    currentTrigger->cooldownAfterEffect = effectName;
                }

                else if (ConfigUtils::KeyEquals(key, "CounterResetOnEffect")) {
                    std::string effectName = value;

                    constexpr std::string_view prefix = "MagicEffect:";

                    if (effectName.size() > prefix.size() && effectName.compare(0, prefix.size(), prefix) == 0) {
                        effectName.erase(0, prefix.size());
                    }

                    currentTrigger->counterResetEffect = effectName;
                }

                                else if (ConfigUtils::KeyEquals(key, "MagnitudeEffect")) {
                    std::vector<std::string> names;
                    ConfigUtils::ParseNameList(value, names);

                    for (auto& name : names) {
                        constexpr std::string_view prefix = "MagicEffect:";

                        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
                            name.erase(0, prefix.size());
                        }

                        currentTrigger->magnitudeEffects.push_back(name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "MagnitudeActor")) {
                    TriggerActor actor;

                    if (ConfigUtils::ParseTriggerActor(value, actor)) {
                        currentTrigger->magnitudeActor = actor;
                    } else {
                        logger::warn("Unknown MagnitudeActor value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "HostileHitsOnly")) {
                    currentTrigger->hostileHitsOnly = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "IgnoreBlockedHits")) {
                    currentTrigger->ignoreBlockedHits = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "IgnoreTouchSpells")) {
                    currentTrigger->ignoreTouchSpells = ConfigUtils::ParseBool(value);
                }

                else if (const std::string triggerContext = "Trigger '" + currentTrigger->name + "'";
                         ParseActorConditionKey(key, value, currentTrigger->chanceBypassSourceConditions,
                                                "GuaranteedSource", triggerContext) ||
                         ParseActorConditionKey(key, value, currentTrigger->chanceBypassTargetConditions,
                                                "GuaranteedTarget", triggerContext)) {
                    currentTrigger->hasChanceBypass = true;
                }

                else if (ConfigUtils::KeyEquals(key, "Chance")) {
                    //
                    // Literal Chance= still gets range-clamped to
                    // [0,100] here (same as before) -- a Global-backed
                    // Chance= is trusted as-is, same reasoning as
                    // before this refactor (the Global's value can
                    // legitimately change at runtime, clamping it here
                    // at parse time wouldn't mean much).
                    //
                    if (ConfigUtils::KeyEquals(value, "EffectMagnitude")) {
                        currentTrigger->chanceFromMagnitude = true;
                    } else
                        
                    if (!ConfigUtils::ParseNumericValue(value, currentTrigger->chance)) {
                        logger::error("Invalid Chance '{}' in Trigger '{}'", value, currentTrigger->name);
                    } else if (currentTrigger->chance.globalEditorID.empty() &&
                               (currentTrigger->chance.literal < 0.0f || currentTrigger->chance.literal > 100.0f)) {
                        logger::warn("Chance '{}' out of range (0-100) in Trigger '{}', clamping", value,
                                     currentTrigger->name);

                        currentTrigger->chance.literal = std::clamp(currentTrigger->chance.literal, 0.0f, 100.0f);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ChanceIncrease")) {
                    if (ConfigUtils::ParseNumericValue(value, currentTrigger->chanceIncrease)) {
                        currentTrigger->hasChanceIncrease = true;
                    } else {
                        logger::error("Invalid ChanceIncrease '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ChanceScope")) {
                    TriggerChanceScope scope;

                    if (ConfigUtils::ParseTriggerChanceScope(value, scope)) {
                        currentTrigger->chanceScope = scope;
                    } else {
                        logger::warn("Unknown ChanceScope value '{}' in Trigger '{}'", value, currentTrigger->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "ChanceDisplayGlobal")) {
                    std::string globalName = value;

                    constexpr std::string_view prefix = "Global:";

                    if (globalName.size() > prefix.size() && globalName.compare(0, prefix.size(), prefix) == 0) {
                        globalName.erase(0, prefix.size());
                    }

                    currentTrigger->chanceDisplayGlobal = globalName;
                }

                else {
                    logger::warn("Unknown key '{}' in Trigger '{}'", key, currentTrigger->name);
                }

                continue;
            }

            //----------------------------------------
            // Keys
            //----------------------------------------

            if (ConfigUtils::KeyEquals(key, "Keys")) {
                currentAbility->keys.clear();

                std::stringstream ss(value);

                std::string token;

                while (std::getline(ss, token, ',')) {
                    ConfigUtils::Trim(token);

                    try {
                        currentAbility->keys.push_back(static_cast<std::uint32_t>(std::stoi(token)));
                    } catch (const std::exception& e) {
                        logger::error("Invalid key '{}' in section '{}' ({})", token, currentAbility->name, e.what());
                    }
                }
            }

            //----------------------------------------

            else if (ConfigUtils::KeyEquals(key, "DoubleTap")) {
                currentAbility->doubleTap = ConfigUtils::ParseBool(value);
            }

            else if (ConfigUtils::KeyEquals(key, "AllowInMenus")) {
                currentAbility->allowInMenus = ConfigUtils::ParseBool(value);
            }

            else if (ConfigUtils::KeyEquals(key, "RequiresOwnership")) {
                currentAbility->requiresOwnership = ConfigUtils::ParseBool(value);
                currentAbility->requiresOwnershipSet = true;
            }

            else if (ConfigUtils::KeyEquals(key, "AllowWhenSwimming")) {
                currentAbility->allowWhenSwimming = ConfigUtils::ParseBool(value);
                currentAbility->allowWhenSwimmingSet = true;
            }

            else if (ConfigUtils::KeyEquals(key, "AllowWhenRidingMount")) {
                currentAbility->allowWhenRidingMount = ConfigUtils::ParseBool(value);
                currentAbility->allowWhenRidingMountSet = true;
            }

            else if (ConfigUtils::KeyEquals(key, "Slot")) {
                currentAbility->slot = ConfigUtils::ParseSlot(value);
                currentAbility->slotSet = true;
            }

            else if (ConfigUtils::KeyEquals(key, "AbilitySource")) {
                std::string type;
                std::string name;

                if (!ConfigUtils::SplitTypedReference(value, type, name) || type != "Form" || name.empty()) {
                    logger::error(
                        "Invalid AbilitySource '{}' in section '{}' (expected Form:EditorID or "
                        "Form:Plugin.esp|0xFORMID)",
                        value, currentAbility->name);
                } else if (name.find('|') != std::string::npos) {
                    if (FormUtils::ParseFormIDField(name, currentAbility->formID, currentAbility->pluginName)) {
                        currentAbility->editorID.clear();
                    } else {
                        logger::error("Invalid AbilitySource '{}' in section '{}'", value, currentAbility->name);
                    }
                } else {
                    currentAbility->editorID = name;
                    currentAbility->formID = 0;
                    currentAbility->pluginName.clear();
                }
            }

            else if (ConfigUtils::KeyEquals(key, "PluginName") || ConfigUtils::KeyEquals(key, "EditorID") ||
                     ConfigUtils::KeyEquals(key, "FormID")) {
                logger::warn(
                    "Key '{}' in section '{}' was replaced by AbilitySource=Form:EditorID or "
                    "AbilitySource=Form:Plugin.esp|0xFORMID -- ignoring it",
                    key, currentAbility->name);
            }

            else if (ConfigUtils::KeyEquals(key, "Icon")) {
                currentAbility->iconPath = value;
            }

            else if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                currentAbility->displayName = value;
            }

            else if (ConfigUtils::KeyEquals(key, "Rank")) {
                ParseAbilityReferenceList(value, currentAbility->rankNames,
                                          fmt::format("Ability '{}'", currentAbility->name));
            }

            else if (ConfigUtils::KeyEquals(key, "CostAV")) {
                std::string type, rest;

                if (!ConfigUtils::SplitTypedReference(value, type, rest)) {
                    logger::error("'{}' in Ability '{}' must use the 'ActorValue:' or 'Global:' prefix", value,
                                  currentAbility->name);
                } else if (type == "Global") {
                    currentAbility->costAVUsesGlobalForm = ConfigUtils::ParseCostAVGlobalForm(
                        rest, currentAbility->costAVGlobalCode, fmt::format("Ability '{}'", currentAbility->name));
                } else if (type == "ActorValue") {
                    currentAbility->costAV = rest;
                } else {
                    logger::error("'{}' in Ability '{}' must use the 'ActorValue:' or 'Global:' prefix", value,
                                  currentAbility->name);
                }
            }

            else if (ConfigUtils::KeyEquals(key, "TrackUse")) {
                ParseTypedName(value, "Global", currentAbility->trackUseGlobal,
                               fmt::format("Ability '{}'", currentAbility->name));
            }

            else if (ConfigUtils::KeyEquals(key, "ApplyOn")) {
                currentAbility->applyOn = ConfigUtils::ParseApplyOn(value);
                currentAbility->applyOnSet = true;
            }

            else if (ConfigUtils::KeyEquals(key, "ApplyDose")) {
                currentAbility->applyDoseSet = true;

                if (!ConfigUtils::ParseNumericValue(value, currentAbility->applyDose)) {
                    logger::error("Invalid ApplyDose '{}' in Ability '{}'", value, currentAbility->name);
                }
            }

            else if (ConfigUtils::KeyEquals(key, "AutoApply")) {
                currentAbility->autoApplySet = true;

                std::string type, rest;

                if (ConfigUtils::SplitTypedReference(value, type, rest) && type == "Global") {
                    currentAbility->autoApplyUsesGlobalForm = ConfigUtils::ParseAutoApplyGlobalForm(
                        rest, currentAbility->autoApplyGlobalCode, fmt::format("Ability '{}'", currentAbility->name));
                } else {
                    currentAbility->autoApplyUsesGlobalForm = false;
                    currentAbility->autoApply = ConfigUtils::ParseBool(value);
                }
            }

            else if (ConfigUtils::KeyEquals(key, "AutoApplyOnKeyword")) {
                currentAbility->autoApplyOnKeywordSet = true;
                currentAbility->autoApplyOnKeywords.clear();

                ConfigUtils::ParseTypedNameList(value, "Keyword", currentAbility->autoApplyOnKeywords,
                                                fmt::format("Ability '{}'", currentAbility->name));
            }

            else if (ConfigUtils::KeyEquals(key, "AutoApplyMode")) {
                currentAbility->autoApplyModeSet = true;

                std::string type, rest;

                if (ConfigUtils::SplitTypedReference(value, type, rest) && type == "Global") {
                    currentAbility->autoApplyModeUsesGlobalForm =
                        ConfigUtils::ParseAutoApplyModeGlobalForm(rest, currentAbility->autoApplyModeGlobalCode,
                                                                  fmt::format("Ability '{}'", currentAbility->name));
                } else {
                    currentAbility->autoApplyModeUsesGlobalForm = false;
                    currentAbility->autoApplyMode = ConfigUtils::ParseAutoApplyMode(value);
                }
            }

            else if (ConfigUtils::KeyEquals(key, "DefaultMagnitude")) {
                ConfigUtils::ParseNumericValueList(value, currentAbility->defaultMagnitude);
            }

            else if (ConfigUtils::KeyEquals(key, "DefaultDuration")) {
                ConfigUtils::ParseNumericValueList(value, currentAbility->defaultDuration);
            }

            else {
                logger::warn("Unknown key '{}' in section '{}'", key, currentAbility->name);
            }
        }

        for (const auto& skill : skillConfigs) {
            logger::info("Skill '{}' has {} entries", skill.name, skill.entries.size());
        }

        logger::info("Finished {}", path.filename().string());

        return true;
    }
}

// Not thread-safe: rebuilds every config container in place, so it must only run on the game's main
// thread (kDataLoaded, or ReloadConfig() from a task queued there) while no listener is reading them.
bool ConfigManager::Load() {
    abilityInputs.clear();
    iconConfigs.clear();
    skillConfigs.clear();
    perkConfigs.clear();
    globalOverrides.clear();
    valueConfigs.clear();
    cycleConfigs.clear();
    ecosystemConfigs.clear();
    holdConfigs.clear();
    nifConfigs.clear();
    modelConfigs.clear();
    conditionConfigs.clear();
    keywordConfigs.clear();
    immunityConfigs.clear();
    levelScaleConfigs.clear();
    sensesConfigs.clear();
    dialogueConfigs.clear();

    npcSkillGenerationConfig = NPCSkillGenerationConfig{};

    triggerConfigs.clear();
    sectionSourceFile.clear();

    logger::info("Searching for *_AWA.ini files...");

    const std::filesystem::path CONFIG_FOLDER = "Data";

    if (!std::filesystem::exists(CONFIG_FOLDER)) {
        logger::error("Config folder does not exist: {}", CONFIG_FOLDER.string());
        return false;
    }

    std::vector<std::filesystem::path> configFiles;

    //----------------------------------------
    // Find every *_AWA.ini
    //----------------------------------------

    try {
        for (const auto& entry : std::filesystem::directory_iterator(CONFIG_FOLDER)) {
            if (!entry.is_regular_file()) {
                continue;
            }

            auto path = entry.path();

            if (path.extension() != ".ini") {
                continue;
            }

            auto filename = path.filename().string();

            constexpr auto suffix = "_AWA.ini";

            if (filename.size() < std::strlen(suffix)) {
                continue;
            }

            if (filename.substr(filename.size() - std::strlen(suffix)) != suffix) {
                continue;
            }

            configFiles.push_back(path);
        }
    } catch (const std::exception& e) {
        logger::error("Failed to enumerate config files: {}", e.what());
        return false;
    }

    //----------------------------------------
    // Deterministic order
    //----------------------------------------

    std::sort(configFiles.begin(), configFiles.end(),
              [](const auto& a, const auto& b) { return a.filename().string() < b.filename().string(); });

    //----------------------------------------
    // Carrega
    //----------------------------------------

    std::size_t loadedFiles = 0;

    for (const auto& path : configFiles) {
        try {
            if (LoadFile(path)) {
                loadedFiles++;
            }
        } catch (const std::exception& e) {
            logger::error("Unhandled exception while loading {}: {}", path.string(), e.what());
        } catch (...) {
            logger::error("Unknown exception while loading {}", path.string());
        }
    }

    logger::info("----------------------------------------");
    logger::info("Loaded {} configuration file(s)", loadedFiles);
    logger::info("Loaded {} ability definition(s)", abilityInputs.size());
    logger::info("Loaded {} cycle definition(s)", cycleConfigs.size());
    logger::info("Loaded {} icon definition(s)", iconConfigs.size());
    logger::info("Loaded {} skill definition(s)", skillConfigs.size());
    logger::info("Loaded {} value definition(s)", valueConfigs.size());
    logger::info("Loaded {} trigger definition(s)", triggerConfigs.size());
    logger::info("Loaded {} ecosystem definition(s)", ecosystemConfigs.size());
    logger::info("Loaded {} hold definition(s)", holdConfigs.size());
    logger::info("Loaded {} nif definition(s)", nifConfigs.size());
    logger::info("Loaded {} model definition(s)", modelConfigs.size());
    logger::info("Loaded {} keyword rule(s)", keywordConfigs.size());
    logger::info("Loaded {} immunity rule(s)", immunityConfigs.size());

    if (loadedFiles == 0) {
        logger::warn("No *_AWA.ini files were found.");
    }

    //----------------------------------------
    // User overrides -- always loaded LAST, regardless of the
    // alphabetical sort above (its name doesn't even match the
    // "_AWA.ini" suffix, so it's never picked up by the loop at all).
    // Same LoadFile() as everything else -- a field this file sets on
    // an already-known [Ability:Name]/[Skill:Name]/[Cycle:Name]/
    // [Perk:Name] section overwrites whatever the *_AWA.ini files
    // resolved for that key, since every section here is found via
    // FindByName and every key is a plain overwrite. The one thing
    // that's genuinely new syntax is [Globals] -- see
    // GlobalOverrideConfig.
    //----------------------------------------

    const std::filesystem::path USER_SETTINGS_FILE = CONFIG_FOLDER / "AWAUserSettings.ini";

    if (std::filesystem::exists(USER_SETTINGS_FILE)) {
        try {
            if (LoadFile(USER_SETTINGS_FILE)) {
                logger::info("Loaded user overrides ({})", USER_SETTINGS_FILE.string());
            }
        } catch (const std::exception& e) {
            logger::error("Unhandled exception while loading {}: {}", USER_SETTINGS_FILE.string(), e.what());
        } catch (...) {
            logger::error("Unknown exception while loading {}", USER_SETTINGS_FILE.string());
        }
    }

    return !(abilityInputs.empty() && cycleConfigs.empty() && iconConfigs.empty() && skillConfigs.empty() &&
             perkConfigs.empty() && triggerConfigs.empty());
}

const AbilityInputConfig* ConfigManager::GetAbilityInput(const std::string& name) {
    auto it = std::find_if(abilityInputs.begin(), abilityInputs.end(),
                           [&](const AbilityInputConfig& ability) { return ability.name == name; });

    if (it == abilityInputs.end()) {
        return nullptr;
    }

    return &(*it);
}

const std::vector<AbilityInputConfig>& ConfigManager::GetAbilityInputs() { return abilityInputs; }

std::vector<AbilityInputConfig>& ConfigManager::GetMutableAbilityInputs() { return abilityInputs; }

const std::vector<CycleConfig>& ConfigManager::GetCycles() { return cycleConfigs; }

std::vector<CycleConfig>& ConfigManager::GetMutableCycles() { return cycleConfigs; }

const std::vector<IconConfig>& ConfigManager::GetIcons() { return iconConfigs; }

const std::vector<SkillConfig>& ConfigManager::GetSkills() { return skillConfigs; }

std::vector<SkillConfig>& ConfigManager::GetMutableSkills() { return skillConfigs; }

const std::vector<PerkConfig>& ConfigManager::GetPerks() { return perkConfigs; }

const std::vector<SkillTreeConfig>& ConfigManager::GetSkillTrees() { return skillTreeConfigs; }

std::vector<PerkConfig>& ConfigManager::GetMutablePerks() { return perkConfigs; }

const std::vector<FormConfig>& ConfigManager::GetForms() { return formConfigs; }

std::vector<FormConfig>& ConfigManager::GetMutableForms() { return formConfigs; }

const PerkConfig* ConfigManager::GetPerk(const std::string& name) {
    auto it =
        std::find_if(perkConfigs.begin(), perkConfigs.end(), [&](const PerkConfig& perk) { return perk.name == name; });

    if (it == perkConfigs.end()) {
        return nullptr;
    }

    return &(*it);
}

const std::vector<GlobalOverrideConfig>& ConfigManager::GetGlobalOverrides() { return globalOverrides; }

const NPCSkillGenerationConfig& ConfigManager::GetNPCSkillGeneration() { return npcSkillGenerationConfig; }

const std::vector<ValueConfig>& ConfigManager::GetValues() { return valueConfigs; }

std::vector<ValueConfig>& ConfigManager::GetMutableValues() { return valueConfigs; }

const std::vector<TriggerConfig>& ConfigManager::GetTriggers() { return triggerConfigs; }

std::vector<TriggerConfig>& ConfigManager::GetMutableTriggers() { return triggerConfigs; }

const std::vector<EcosystemConfig>& ConfigManager::GetEcosystems() { return ecosystemConfigs; }

std::vector<EcosystemConfig>& ConfigManager::GetMutableEcosystems() { return ecosystemConfigs; }

const std::vector<HoldConfig>& ConfigManager::GetHolds() { return holdConfigs; }

const std::vector<NifConfig>& ConfigManager::GetNifs() { return nifConfigs; }

std::vector<NifConfig>& ConfigManager::GetMutableNifs() { return nifConfigs; }

const std::vector<ModelConfig>& ConfigManager::GetModels() { return modelConfigs; }

std::vector<ModelConfig>& ConfigManager::GetMutableModels() { return modelConfigs; }

const std::vector<ConditionConfig>& ConfigManager::GetConditions() { return conditionConfigs; }

const std::vector<KeywordConfig>& ConfigManager::GetKeywords() { return keywordConfigs; }

const std::vector<ImmunityConfig>& ConfigManager::GetImmunities() { return immunityConfigs; }

std::vector<ImmunityConfig>& ConfigManager::GetMutableImmunities() { return immunityConfigs; }

std::vector<LevelScaleConfig>& ConfigManager::GetMutableLevelScales() { return levelScaleConfigs; }

std::vector<ConditionConfig>& ConfigManager::GetMutableConditions() { return conditionConfigs; }

const std::vector<SensesConfig>& ConfigManager::GetSenses() { return sensesConfigs; }

std::vector<SensesConfig>& ConfigManager::GetMutableSenses() { return sensesConfigs; }

const std::vector<DialogueConfig>& ConfigManager::GetDialogues() { return dialogueConfigs; }