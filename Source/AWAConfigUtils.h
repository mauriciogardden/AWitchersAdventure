#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "AWAConfigManager.h"
#include "RE/Skyrim.h"

// Generic, stateless .ini value parsers (string -> type), split out of AWAConfigManager.
namespace ConfigUtils {

    // Trims spaces/tabs/CR from both ends.
    void Trim(std::string& s);

    // Case-insensitive comparison used for every .ini KEY (ApplyOn, applyon, APPLYON all match).
    // VALUES (True/False, event names like SpellCastSelf, ...) stay case-sensitive.
    bool KeyEquals(const std::string& key, std::string_view expected);

    bool ParseBool(std::string value);

    EquipSlot ParseSlot(std::string value);

    CycleBehavior ParseCycleBehavior(std::string value);

    // Poison-only: ApplyOn= (LeftHand/RightHand/BothHands/Last).
    PoisonApplyTarget ParseApplyOn(std::string value);

    // Poison-only: AutoApplyMode= (Automatic/AskOnce/AlwaysAsk).
    AutoApplyMode ParseAutoApplyMode(std::string value);

    // Comma-separated integers (ex: Keys=274,266).
    void ParseKeyList(const std::string& value, std::vector<std::uint32_t>& outKeys);

    // Comma-separated names (ex: Rank=A,B,C). Splits on every comma and drops empty tokens.
    void ParseNameList(const std::string& value, std::vector<std::string>& outNames);

    // "Plugin.esp|0xHEX" format.
    bool ParsePluginFormRef(const std::string& value, std::string& outPlugin, RE::FormID& outFormID);

    bool ParseTriggerType(const std::string& token, TriggerType& outType);

    // Parses a TriggerEvent= list. Each entry may carry a "(FormEditorID)" suffix narrowing the
    // match to one form, ex: "HitWeaponMelee(IronSword),SpellCastNotSelf(Flames)".
    void ParseTriggerEventList(const std::string& value, std::vector<TriggerEventFilter>& outEvents);

    // Splits on top-level commas only: a comma inside "(...)" doesn't split, ex:
    // "HitWeaponMelee(IronSword,SteelSword)" is one token. Use for fields whose entries can carry
    // a parenthesized, comma-separated payload (ParseNameList would break those in half).
    void SplitTopLevel(const std::string& value, std::vector<std::string>& outTokens);

    // Parses a Trigger's Entries=/EntriesFail= list: the "Type:Name" vocabulary
    // (Ability:/Spell:/Potion:/...) plus "Function:Name(args)" (see FunctionCallRef). The two kinds
    // go to separate lists (outAbilities/outFunctions); order is kept only within each list.
    // Uses SplitTopLevel since a Function's arguments can contain commas.
    void ParseTriggerEntryList(const std::string& value, std::vector<AbilityReference>& outAbilities,
                               std::vector<FunctionCallRef>& outFunctions, const std::string& context);

    bool ParseTriggerActor(const std::string& token, TriggerActor& outActor);

    bool ParseTriggerCounterMode(const std::string& token, TriggerCounterMode& outMode);

    bool ParseTriggerChanceScope(const std::string& token, TriggerChanceScope& outScope);

    // Syntax "A,B" (OR) / "A+B" (AND) / "A+B,C" ((A AND B) OR C). Each element of the outer vector
    // is an AND group; groups are combined with OR.
    std::vector<std::vector<std::string>> ParseGroupExpression(const std::string& value);

    bool ParseSkillXPCurve(const std::string& token, SkillXPCurve& outCurve);

    // Parses an XPCurve= Global form: Name("CurveName") ("Global:" prefix already stripped by the
    // caller via SplitTypedReference). CurveName must be "Linear" or "Power" (hardcoded 0/1).
    // outCode.literal holds the numeric code as a fallback for when the Global can't be resolved;
    // outCode.globalEditorID is set to Name. Returns false (logging why) if the "(...)" is
    // missing/malformed, the quoted name is unknown, or the Global name is empty.
    bool ParseXPCurveGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context);

    // Converts a resolved XPCurve code (0/1) to SkillXPCurve. Any code other than 1 is Linear;
    // callers resolving a live Global should validate/clamp first (see SkillManager::LoadSkills()).
    SkillXPCurve XPCurveCodeToEnum(float code);

    // Parses an XPSource= list. Each entry is "Type(XPAmount)" or "Type:FormEditorID(XPAmount)",
    // ex: "SpellCastSelf(10),MagicEffectApply:AardEffect01(5)". Unlike TriggerEvent=, the
    // parenthesized value is required (it's the XP amount, itself a NumericValue); the
    // ":FormEditorID" part is the optional one (see SkillXPSource::formEditorID).
    void ParseSkillXPSourceList(const std::string& value, std::vector<SkillXPSource>& outSources);

    // Parses a Priority= list of "Type:Name(Number)" entries, Type being "Class" or "CombatStyle"
    // (required), ex: "Class:Battlemage(10),CombatStyle:CombatStyleAggressive(5)". The number may
    // be negative (see SkillPriorityEntry). Malformed entries are logged and dropped.
    void ParseSkillPriorityList(const std::string& value, std::vector<SkillPriorityEntry>& outPriorities);

    // Parses a HasAWASkillLevel=/HasVanillaValue= expression (a "Value:" term of HasForm= goes through
    // ParseValueCondition): "A,B" (OR) / "A+B" (AND) groups of "Type:Name(Threshold)" entries, ex:
    // "Value:Adrenaline(5)+Value:Toxicity(10),Value:Fear(20)" means
    // (Adrenaline>=5 AND Toxicity>=10) OR Fear>=20. The threshold is a NumericValue ("Global:" works).
    // expectedType is the required prefix for the field ("Value"/"Skill"/"ActorValue"); entries with
    // a wrong/missing prefix, missing "(Threshold)" or a non-numeric one are logged and dropped.
    std::vector<std::vector<ValueCondition>> ParseValueConditionGroupExpression(const std::string& value,
                                                                                std::string_view expectedType);

    // Parses ONE "Type:Name(Threshold)" entry (the unit ParseValueConditionGroupExpression splits into), ex:
    // "Value:Adrenaline(80%)". Used directly by the Trigger condition engine for a "Value:" term inside HasForm=/
    // HasNotForm= groups. Returns false (logging why) on a missing prefix/threshold; outCondition is untouched then.
    bool ParseValueCondition(const std::string& entry, std::string_view expectedType, ValueCondition& outCondition);

    // Parses one Rule= line: "Event(Arg):Expression [Condition=List]". Arg is optional (not used by
    // DrinkPotion); Condition= is optional and is a comma-separated list of "Name", "Name(Arg)" or
    // "!Name(Arg)" entries -- ALL must hold, "!" negates. Returns false (logging why) if Event or
    // the ':' are missing/unrecognized; callers should drop that Rule= entirely.
    bool ParseValueRule(const std::string& value, ValueRule& outRule);

    // Parses one Threshold= line: "Min-Max,Name1,Name2,...". Min/Max are NumericValues
    // (ex: "Global:MyMin-Global:MyMax,Ability:Foo"). Returns false (logging why) if the range is
    // missing or malformed. Overflow= has no range and uses ParseNameList.
    bool ParseValueThresholdRange(const std::string& value, ValueThresholdRange& outRange);

    // Parses a NumericValue field: a plain number, or "Global:Name" optionally scaled by a trailing
    // "*Mult" or "/Div" (ex: "Global:MyChance*0.5"). The suffix can itself be a Global
    // ("Global:A*Global:B"), in which case its LIVE value is used on every GetNumericValue() call
    // (see NumericValue::multiplierGlobalEditorID). Only fills literal/globalEditorID/multiplier/
    // multiplierGlobalEditorID/multiplierIsDivisor; the resolved Global pointers stay null (parsing
    // runs before TESDataHandler is up) and are filled later by ResolveNumericValue. Returns false
    // (logging why) if a "Global:" prefix has an empty name (either operand) or a literal fails to
    // parse as a float; callers should log and skip/default like any malformed entry.
    bool ParseNumericValue(const std::string& value, NumericValue& outValue);

    // Parses a positional, comma-separated list of NumericValues (ex: DefaultMagnitude=,15,Global:Foo)
    // where position matters (the Nth entry maps to the ability's Nth magic effect). An empty token
    // becomes std::nullopt at that position ("leave this effect untouched") instead of being
    // dropped, which would shift later indices. A malformed token is logged and also becomes
    // std::nullopt; it doesn't abort the rest of the list.
    void ParseNumericValueList(const std::string& value, std::vector<std::optional<NumericValue>>& outValues);

    // Positional list of raw strings (ex: EffectLabel=,,Igni Damage -> indices 0/1 unlabeled,
    // index 2 labeled). Empty tokens are kept as empty strings at their position, unlike
    // ParseNameList.
    void ParsePositionalStringList(const std::string& value, std::vector<std::string>& outValues);

    // Parses one UpdateOnLevelUp= entry. Two forms:
    //   "Ability:Name(Effect=N, MagnitudePerLevel=X, DurationPerLevel=Y, MagnitudeRoundDown=true)"
    //   "Perk:EditorID(Entry=N, ValuePerLevel=X, ValueRoundDown=true)" (single-value Entry Point entry)
    // The "Ability:"/"Perk:" prefix and Effect=/Entry= are required, plus at least one applicable
    // PerLevel field (MagnitudePerLevel=/DurationPerLevel= for Ability:, ValuePerLevel= for Perk:).
    // PerLevel fields of the wrong reference type are logged and ignored. Returns false (logging
    // why) if the "(...)" is missing, the prefix is unknown, Effect=/Entry= is missing/not an
    // integer, or no applicable PerLevel field exists; callers should drop the entry.
    bool ParseSkillLevelEffect(const std::string& value, SkillLevelEffectConfig& outEffect);

    // Parses the "Global:X, Expression" arguments of a Function:UpdateGlobal(...) UpdateOnLevelUp=
    // entry (the caller strips "Function:UpdateGlobal(" and the trailing ")"). Splits on the first
    // TOP-LEVEL comma only, so commas inside the expression (ex: min(a,b)) aren't mistaken for the
    // separator. Returns false (logging why) if there's no top-level comma or the first argument
    // isn't a valid "Global:EditorID". The expression is NOT compiled here; that's deferred to
    // SkillManager::LoadSkills().
    bool ParseSkillGlobalUpdate(const std::string& value, SkillGlobalUpdateConfig& outUpdate);

    // Parses "Perk:Name(X=,Y=,Level=,Radius=,Requires=)". X/Y/Level are integers. Radius= (optional, cosmetic) is
    // a number of grid cells: a circle of that radius is drawn around the perk, behind everything else in the tree.
    // Requires= is optional and always the LAST argument, since it contains commas of its own (OR separator, same
    // syntax as ParseGroupExpression, but parenthesis-aware): everything after the literal "Requires=" up to the
    // closing parenthesis is parsed as OR groups of AND terms; the rest is parsed by comma+equals. Each term is
    // "Perk:Name" optionally followed by "(options)": true/false (false = draw the connection but do NOT require
    // that perk; default true) and Straight/Arc/ArcInverted (line shape; default Straight), in any order, ex:
    // Requires=Perk:A(false), Perk:B(Arc), Perk:C+Perk:D(false, ArcInverted). Returns false (logging why)
    // if the "Perk:" prefix or parentheses are missing, or X/Y aren't valid integers.
    bool ParseSkillTreePerkEntry(const std::string& value, SkillTreePerkEntry& outEntry);

    // Parses "(N)Perk:EditorID" -- the repeatable Level= of [Skill:]. Returns false (logging why)
    // if the "(...)" or "Perk:" is missing, or N isn't a valid integer.
    bool ParseSkillNPCPerkLevel(const std::string& value, SkillNPCPerkEntry& outEntry);

    // Parses a comma-separated (SplitTopLevel) list of "MagicEffect:EditorID(N)" -- the
    // BlockEffectDescription= of [Skill:]. Tokens without "(...)", without the "MagicEffect:"
    // prefix, or with an invalid N are skipped with a warning; the rest of the list is kept.
    void ParseSkillDescriptionGateList(const std::string& value, std::vector<SkillEffectDescriptionGate>& outGates);

    // Same as ParseSkillDescriptionGateList, but for the BlockEffectDescription= of [Perk:]: the
    // parenthesized argument is the keyword Have/NotHave (case-insensitive, via KeyEquals) instead
    // of a level. Invalid tokens are skipped with a warning.
    void ParsePerkDescriptionGateList(const std::string& value, std::vector<PerkEffectDescriptionGate>& outGates);

    void ParseFormTransformOutcomeList(const std::string& value, std::vector<FormTransformOutcome>& outOutcomes);

    // Resolves value.resolvedGlobal via FormUtils::LookupRef (EditorID or Plugin.esp|0xFORMID) if
    // globalEditorID is set, and value.multiplierResolvedGlobal the same way if
    // multiplierGlobalEditorID is also set. Call at kDataLoaded, once TESDataHandler is available.
    // No-op if globalEditorID is empty (the literal drives GetNumericValue). An unresolvable
    // EditorID logs a warning and leaves the pointer null; GetNumericValue then falls back to the
    // literal for the base operand, and treats a missing multiplier Global as a factor of 1.0f.
    void ResolveNumericValue(NumericValue& value);

    // Current value: resolvedGlobal's value (times a scaling factor) if resolved, else the literal.
    // The factor is 'multiplier' unless multiplierResolvedGlobal is set, in which case it's that
    // Global's CURRENT value (or its reciprocal if multiplierIsDivisor), re-read live on every
    // call. A zero-valued divisor Global is silently treated as 1.0f (not logged, since this can
    // run every frame). Safe to call any time; before ResolveNumericValue() it's just the literal.
    float GetNumericValue(const NumericValue& value);

    // Splits a "Type:Name" reference into outType/outName -- the shared helper for every field that
    // requires a type prefix (Ability:/Keyword:/Global:/FormList:/Skill:/Value:/ActorValue:/...).
    // Returns false if there's no ':' or either side is empty after trimming. Callers log the
    // field/section themselves.
    bool SplitTypedReference(const std::string& value, std::string& outType, std::string& outName);

    // Parses a CostAV= Global form: Name("AVName") ("Global:" prefix already stripped by the caller).
    // AVName must be one of the settings menu's Cost Source options (Magicka/Stamina/Health), not
    // the full vanilla ActorValue namespace. outCode.literal holds the code (0/1/2) as a fallback
    // for when the Global can't be resolved; outCode.globalEditorID is set to Name. Returns false
    // (logging why) if the "(...)" is missing/malformed, the quoted name is unknown, or the Global
    // name is empty.
    bool ParseCostAVGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context);

    // Converts a resolved CostAV code (0/1/2) into the RE::ActorValue to spend instead of Magicka.
    // 0 (Magicka) and any code outside {0,1,2} map to RE::ActorValue::kNone ("no override", same
    // sentinel as the static "ActorValue:Name" form). Callers resolving a live Global should
    // validate/clamp first (see AbilityManager::InstallAbilities()).
    RE::ActorValue CostAVCodeToActorValue(float code);

    // AutoApply=Global:Name("True"/"False") and AutoApplyMode=Global:Name("Automatic"/"AskOnce"/
    // "AlwaysAsk"), same shape as the CostAV Global form. The quoted word (case-insensitive) is only
    // the FALLBACK, stored in outCode.literal as 1/0 (AutoApply) or 0/1/2 (AutoApplyMode); the
    // Global's live value wins when it resolves. Return false (logging why) on a missing/malformed
    // "(...)", an unrecognized word, or an empty Global name.
    bool ParseAutoApplyGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context);
    bool ParseAutoApplyModeGlobalForm(const std::string& value, NumericValue& outCode, const std::string& context);

    // [Value:] HUDPersistenceMode= / HUDIconMode= / HUDDirection=. Each accepts two forms:
    //   Word                  -- static (ex: HUDIconMode=RightDown)
    //   Global:Name("Word")   -- live via the Global 'Name'; the word is only the fallback (literal)
    // Words are case-insensitive:
    //   HUDPersistenceMode: Flash=0, Vanilla=1, Always=2
    //   HUDIconMode:        Off=0, LeftUp=1, RightDown=2 ("Left"/"Right" accepted as aliases)
    //   HUDDirection:       Horizontal=0, Vertical=1
    // outCode is only written on success; returns false (logging why) on a malformed Global form, an
    // unknown word, or an empty Global name.
    bool ParseHUDPersistenceModeField(const std::string& value, NumericValue& outCode, const std::string& context);
    bool ParseHUDIconModeField(const std::string& value, NumericValue& outCode, const std::string& context);
    bool ParseHUDDirectionField(const std::string& value, NumericValue& outCode, const std::string& context);

    // Resolved code -> the lowercase word the HUD's JS side expects ("flash"/"vanilla"/"always",
    // "off"/"leftup"/"rightdown", "horizontal"/"vertical"). Any out-of-range code (ex: a Global
    // holding garbage) falls back to the default: vanilla / leftup / horizontal.
    std::string HUDPersistenceModeFromCode(float code);
    std::string HUDIconModeFromCode(float code);
    std::string HUDDirectionFromCode(float code);

    // 0 = Automatic, 1 = AskOnce, 2 = AlwaysAsk. Any other code is AlwaysAsk (same default as
    // ParseAutoApplyMode); callers resolving a live Global validate the range first.
    AutoApplyMode AutoApplyModeFromCode(int code);

    // Parses a comma-separated list of "Type:EditorID" references (ex: "Global:A,Global:B") into
    // outNames, keeping only the EditorID. Tokens that are empty, malformed, or don't match
    // requiredType are logged (using 'context' to identify the .ini section/field) and skipped.
    // Doesn't clear outNames: a repeated key (ex: two TrackCrafted= lines) keeps appending.
    void ParseTypedNameList(const std::string& value, std::string_view requiredType, std::vector<std::string>& outNames,
                            const std::string& context);

    // Parses "Min,Max" (integers, negatives allowed). An empty side means no limit ("10," -> >=10,
    // ",20" -> <=20). Resets outMin/outMax to the int limits before parsing. Returns false if the
    // comma is missing, both sides are empty, a side isn't a valid integer, or Min > Max.
    bool ParseIntRange(const std::string& value, int& outMin, int& outMax);

}