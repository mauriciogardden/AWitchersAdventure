#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "RE/Skyrim.h"

enum class EquipSlot { LeftHand, RightHand, Voice };

// Staff and Power are not separate types: Staff behaves like Weapon (EquipObject) and Power like
// Spell (a SpellItem cast/equipped the same way). Poison is distinct from Potion (detected via
// AlchemyItem::IsPoison()).
enum class AbilityType { Spell, Weapon, Potion, Poison, Shout, Unknown };

// Poison-only: which equipped weapon(s) ApplyOn= targets. LastHand is whichever hand the actor
// most recently attacked with (tracked by AlchemyManager from CombatManager hit events).
enum class PoisonApplyTarget { LeftHand, RightHand, BothHands, LastHand };

// Poison-only: how AutoApply= behaves once its conditions are met. Automatic applies silently;
// AskOnce prompts Yes/No the first time and remembers the answer per ability (persisted);
// AlwaysAsk prompts on every qualifying hit.
enum class AutoApplyMode { Automatic, AskOnce, AlwaysAsk };

// A number that is either a literal or resolved at runtime from a GlobalVariable
// ("Global:Name", optionally scaled by "*Mult" or "/Div"). Shared by every numeric .ini field
// that accepts a Global. 'literal' is used when globalEditorID is empty; otherwise resolvedGlobal
// (filled in at kDataLoaded, see ConfigUtils::ResolveNumericValue) drives the value.
// Rule= expressions with embedded "Global:X" references use the expression evaluator instead.
struct NumericValue {
    float literal = 0.0f;

    std::string globalEditorID;
    float multiplier = 1.0f;

    RE::TESGlobal* resolvedGlobal = nullptr;

    // Optional second Global operand for the "*Mult"/"/Div" suffix ("Global:A*Global:B").
    // When set, GetNumericValue() uses this Global's LIVE value instead of 'multiplier'
    // (which stays 1.0f). multiplierIsDivisor says whether the suffix was "*" or "/".
    // Only meaningful together with a Global base (globalEditorID).
    std::string multiplierGlobalEditorID;
    RE::TESGlobal* multiplierResolvedGlobal = nullptr;
    bool multiplierIsDivisor = false;
};

// One entry of Rank=/Entries= lists: either "Ability:Name" (an existing [Name] section) or a
// direct form reference ("Spell:"/"Shout:"/"Weapon:"/"Potion:"/"Poison:EditorID").
// AbilityManager::InstallAbilities() synthesizes an anonymous AbilityInputConfig for each unique
// direct reference, resolved like any declared ability.
struct AbilityReference {
    std::string type;      // "Ability", or a raw form type ("Spell"/"Shout"/"Weapon"/"Potion"/"Poison")
    std::string editorID;  // the [Name] (for "Ability") or the form's EditorID (direct reference)
};

// One "Function:Name(args)" entry of a Trigger's Entries=/EntriesFail=, ex:
// "Function:UpdateGlobal(Global:X, Global:X + Global:Y)" -> name="UpdateGlobal",
// rawArgs=["Global:X", "Global:X + Global:Y"]. Arguments are kept raw: each native function
// decides how to interpret them (see TriggerManager's ResolveFunctionCall).
// Parsed by ConfigUtils::ParseTriggerEntryList.
struct FunctionCallRef {
    std::string name;
    std::vector<std::string> rawArgs;
};

struct AbilityInputConfig {
    std::string name;

    // DisplayName= is an optional override; when empty, AbilityManager::InstallAbilities() fills it
    // from the resolved form's native Name (FormUtils::GetNativeName), falling back to 'name'.
    std::string displayName;

    std::string description;

    // Where the ability's form comes from (single AbilitySource= key):
    //   AbilitySource=Form:Plugin.esp|0xFORMID -> formID + pluginName
    //   AbilitySource=Form:EditorID            -> editorID
    // Only one is set at a time (FormUtils::ResolveForm() prefers editorID if both are).
    // EditorID is convenient but riskier here: an Ability usually points at one item from one mod,
    // and EditorIDs collide across mods, which would silently pick the WRONG item. Use it only
    // with unique (ex: prefixed) EditorIDs.
    RE::FormID formID = 0;
    std::string pluginName;
    std::string editorID;

    std::vector<std::uint32_t> keys;

    bool doubleTap = false;

    bool allowInMenus = false;

    bool requiresOwnership = true;

    // Blocked by default while swimming or mounted, unless set in the .ini or overridden by the
    // per-type default AbilityManager::InstallAbilities() applies once the type is known
    // (Weapon/Shout: both true; Potion/Spell/Poison: AllowWhenRidingMount true, AllowWhenSwimming false).
    bool allowWhenSwimming = false;
    bool allowWhenRidingMount = false;

    // True if the .ini explicitly set the flag above; an explicit value always beats the type default.
    bool allowWhenSwimmingSet = false;
    bool allowWhenRidingMountSet = false;

    EquipSlot slot = EquipSlot::LeftHand;

    // Which rank-inheritable fields THIS ability's own section wrote explicitly. A rank declared as
    // its own section (Rank=Ability:Name) keeps what it wrote and inherits the rest; a direct
    // reference (Rank=Poison:X) has no section, so it inherits all of them.
    bool requiresOwnershipSet = false;
    bool slotSet = false;
    bool applyOnSet = false;
    bool applyDoseSet = false;
    bool autoApplySet = false;
    bool autoApplyModeSet = false;
    bool autoApplyOnKeywordSet = false;

    // Not read from the .ini: detected by AbilityManager::InstallAbilities() from the resolved
    // form at kDataLoaded. Unknown until then.
    AbilityType type = AbilityType::Unknown;

    std::string iconPath;

    // Rank=: other abilities, weakest to strongest. Each is "Ability:Name" or a direct form
    // reference, ex: Rank=Ability:AardStrong,Poison:MyStrongerPoison
    std::vector<AbilityReference> rankNames;

    // Resolved by AbilityManager::InstallAbilities(): [this, ...rankNames]. The ability itself is
    // always rank 0 (weakest).
    std::vector<const AbilityInputConfig*> rankChain;

    // CostAV=, two forms:
    //   CostAV = ActorValue:Name -- static, any vanilla AV.
    //   CostAV = Global:Name("Stamina") -- live override via a GlobalVariable the settings menu can
    //     write; limited to Magicka/Stamina/Health (codes 0/1/2, see ConfigUtils::
    //     ParseCostAVGlobalForm/CostAVCodeToActorValue). The quoted name is only the fallback if
    //     the Global can't be resolved; once resolved, the Global's current value wins on every reload.
    std::string costAV;             // "ActorValue:Name" form only
    NumericValue costAVGlobalCode;  // "Global:Name(...)" form only
    bool costAVUsesGlobalForm = false;

    RE::ActorValue resolvedCostAV = RE::ActorValue::kNone;

    // Poison-only fields. ApplyDose is a literal or "Global:Name", resolved at
    // AbilityManager::InstallAbilities().
    PoisonApplyTarget applyOn = PoisonApplyTarget::RightHand;

    NumericValue applyDose{.literal = 1.0f};

    // Auto Apply: when a hit lands with an unpoisoned weapon on a target whose ActorBase has
    // AutoApplyOnKeyword, and the player owns this poison (gated by RequiresOwnership), the poison
    // is applied per AutoApplyMode. See AWAAlchemyManager.cpp.
    bool autoApply = false;

    // AutoApply=Global:EditorID("True"/"False"): autoApply is re-derived from the Global (1/0) on
    // every AbilityManager::InstallAbilities(); the quoted word is only the fallback. Lets the
    // Settings Menu flip it.
    NumericValue autoApplyGlobalCode;
    bool autoApplyUsesGlobalForm = false;

    // AutoApplyOnKeyword=: comma-separated, each item with the "Keyword:" prefix
    // (ex: Keyword:ActorTypeUndead,Keyword:ActorTypeGhost). The target needs only ONE (OR).
    std::vector<std::string> autoApplyOnKeywords;
    std::vector<RE::BGSKeyword*> resolvedAutoApplyKeywords;

    // DefaultMagnitude=/DefaultDuration=: optional overrides for the ability's own magic effects,
    // one entry per effect index. Each is a NumericValue (literal or Global:Name); an empty slot
    // (std::nullopt, ex: "DefaultMagnitude=,15,0") leaves that effect as the resolved form has it.
    // Applied in AbilityManager::InstallAbilities() for forms that are a RE::MagicItem
    // (Spell/Potion/Poison); a logged no-op for Weapon/Shout. Positions beyond the form's effect
    // count are logged and ignored.
    std::vector<std::optional<NumericValue>> defaultMagnitude;
    std::vector<std::optional<NumericValue>> defaultDuration;

    AutoApplyMode autoApplyMode = AutoApplyMode::AlwaysAsk;

    // AutoApplyMode=Global:EditorID("Automatic"/"AskOnce"/"AlwaysAsk"): same idea as
    // autoApplyGlobalCode (0/1/2), re-derived into autoApplyMode by InstallAbilities().
    NumericValue autoApplyModeGlobalCode;
    bool autoApplyModeUsesGlobalForm = false;

    // TrackUse=Global:EditorID (optional): +1 every time the PLAYER uses this ability (cast for
    // Spell/Shout, drink for Potion, apply-to-weapon for Poison, hit for Weapon). One-way and
    // additive, never reset by this system; raw stats tracking. NPCs never increment it.
    std::string trackUseGlobal;
};

// [Keyword:Name]: adds keywords to forms at kDataLoaded (see KeywordManager).
enum class KeywordTargetType {
    MagicEffect,
    Spell,
    Potion,
    Weapon,
    Armor,
    Ingredient,
    Ammo,
    Misc,
    Book,
    Scroll,
    NPC,
    Race
};

inline RE::FormType FormTypeOf(KeywordTargetType type) {
    switch (type) {
        case KeywordTargetType::MagicEffect:
            return RE::FormType::MagicEffect;
        case KeywordTargetType::Spell:
            return RE::FormType::Spell;
        case KeywordTargetType::Potion:
            return RE::FormType::AlchemyItem;
        case KeywordTargetType::Weapon:
            return RE::FormType::Weapon;
        case KeywordTargetType::Armor:
            return RE::FormType::Armor;
        case KeywordTargetType::Ingredient:
            return RE::FormType::Ingredient;
        case KeywordTargetType::Ammo:
            return RE::FormType::Ammo;
        case KeywordTargetType::Misc:
            return RE::FormType::Misc;
        case KeywordTargetType::Book:
            return RE::FormType::Book;
        case KeywordTargetType::Scroll:
            return RE::FormType::Scroll;
        case KeywordTargetType::NPC:
            return RE::FormType::NPC;
        case KeywordTargetType::Race:
            return RE::FormType::Race;
    }
    return RE::FormType::None;
}

struct IconConfig {
    std::string name;

    // Set when any key had an error: the icon is skipped instead of matching a wider set.
    bool invalid = false;

    // Type= (optional): the icon only applies to forms of this type. Alone, it matches every form of the type
    // (no keyword needed); with Keyword=, both must match.
    KeywordTargetType type = KeywordTargetType::MagicEffect;
    bool hasType = false;

    // AND/OR groups of Keyword EditorIDs: "A,B" = A OR B; "A+B" = A AND B; "A+B,C" = (A AND B) OR C.
    // Each outer element is an AND group; groups are ORed.
    std::vector<std::vector<std::string>> keywordGroups;

    int priority = 0;

    std::string iconPath;
};

enum class CycleBehavior { Equip, Select, Consume };

enum class PersistentDirection { Up, Down };

struct CycleConfig {
    std::string name;

    // Each entry is "Ability:Name" or a direct form reference (see AbilityReference); direct
    // references are synthesized into anonymous abilities by AbilityManager::InstallAbilities(),
    // same as Rank=.
    std::vector<AbilityReference> entries;

    bool requiresOwnership = true;

    CycleBehavior behavior = CycleBehavior::Equip;

    // ActivateKeys=/ActivateDoubleTap=: toggles the cycle on/off for Behavior=Equip/Select, or
    // consumes the current entry for Behavior=Consume.
    std::vector<std::uint32_t> activateKeys;
    bool activateDoubleTap = false;

    std::vector<std::uint32_t> cycleKeys;
    bool cycleDoubleTap = false;

    EquipSlot slot = EquipSlot::LeftHand;

    // Both set from the single Persistent=Off/OnUp/OnDown key.
    bool persistent = false;

    PersistentDirection persistentDirection = PersistentDirection::Up;

    // Optional HUD colors (empty = default look), applied via CSS custom properties with a
    // fallback -- see AWAUI::UIManager::ShowCycle/RestoreCycle and script.js.
    std::string hudBackgroundColor;  // box background (replaces the gradient, not blended)
    std::string hudIconColor;        // icon tint + box border/accent
    std::string hudHeaderColor;      // cycle name; overrides the AbilityType-based color
    std::string hudTextColor;        // entry (ability) name; overrides the default white
};

struct FormTransformOutcome {
    std::string formEditorID;
    NumericValue weight;
};

struct FormConfig {
    std::string name;
    std::vector<FormTransformOutcome> changeTo;
    NumericValue changeQuantity{1.0f};  // quantity of the added OUTCOME
    NumericValue removeQuantity{1.0f};  // quantity of the removed ORIGINAL
    bool removeOriginal = true;

    // Optional free text shown by the AlchemyMenu under the item's icon in the craft area
    // (AlchemyMenu::RecipeData::description). Independent of the other [Form:] fields: a section
    // with ONLY Description= (no ChangeTo=) is valid and just causes no item swap when crafted.
    std::string description;

    // GetEffectsFrom=Form:EditorID: an Ingestible/Ingredient (any RE::MagicItem) to pull magic
    // effects from for the AlchemyMenu craft area (AlchemyMenu::RecipeData::effects). Only needed
    // when the crafted item is an effectless dummy (MiscObject, normal for oils/potions with
    // ChangeTo=); when the created item is already a real Ingredient/Ingestible, its own effects
    // are used. Empty = no source configured.
    std::string getEffectsFrom;

    // TrackCrafted=Global:EditorID[,Global:EditorID,...]: optional and repeatable (comma list or
    // several lines, both accumulate). Every time this Form's transform applies (an ItemCrafted
    // matched the original and an outcome was added), ALL these Globals go up by that craft's
    // resolved ChangeQuantity= (not a flat +1). Several [Form:] sections may share a Global.
    // One-way and additive, like [Ability]'s TrackUse=.
    std::vector<std::string> trackCraftedGlobals;

    // Model=: mesh options for ACTORS whose base NPC (or race) is this form's EditorID, a Model Swapper style
    // framework (see ObjectManager). Each token is either a [Model:Name] section or an inline "Mesh:path" (no
    // conditions). Weight is the number of times a token appears: "A,B,C,A" gives A 50%, B/C 25% each. The pick happens
    // once per reference and is saved. Repeatable (several lines accumulate).
    std::vector<std::string> models;
};

// Event sources a Trigger/XPSource/Value Rule can react to.
// Hit* come from CombatManager's hit event. SpellCast* come from MagicManager's spell-cast event
// (fires when a spell starts casting, wherever it lands). MagicEffectApply comes from
// MagicManager's effect-apply event (fires when an effect is applied onto an actor).
// EnteredCombat/ExitedCombat/EnteredSearching/ExitedSearching come from
// CombatManager::CombatStateEvent: Source is the actor whose state changed, Target is its combat
// target (may be null, ex: on ExitedCombat). These four have no concrete form behind them, so a
// "(FormEditorID)" filter on them never matches; use the plain form.
enum class TriggerType {
    HitWeaponMelee,
    HitWeaponMeleePowerAttack,
    HitWeaponRanged,
    HitMagicConcentration,
    HitMagicNonConcentration,
    SpellCastSelf,
    SpellCastNotSelf,
    MagicEffectApply,

    // From AlchemyManager's DrinkPotion hook. Source only (the actor who drank); Target is null.
    DrinkPotion,

    // Same as DrinkPotion, but it runs BEFORE the Values' DrinkPotion Rules: a Value still holds what it had before
    // this potion's own effect on it. Source only (the actor who drank); Target is null.
    DrinkPotionEarly,

    // From AlchemyManager's PoisonDamage event: a poison (Poison potion OR Spell) just reached an actor and it has
    // Health-damaging PoisonResist effects. Source = whoever applied it (may be null), Target = the victim. The event
    // form is the poison/spell. Function: expressions can read the variable PoisonDamage.
    Poisoned,

    // From ObjectManager's ItemCrafted event (RE::ItemCrafted::Event). Player only; Source only
    // (the player), Target is null.
    ItemCrafted,

    // From CombatManager::CombatStateEvent transitions (see the note above the enum).
    EnteredCombat,
    ExitedCombat,
    EnteredSearching,
    ExitedSearching,

    // Death of an actor caused by the player or a teammate (CombatManager::DeathEvent). No ability
    // Source/Target; only usable in XPSource=. Formless Kill(XP) only applies to races that have a
    // [Creature:] (SkinningManager::IsTrackedRace); Kill:Race(XP) matches the victim's race.
    Kill,

    // Skinning finished (SkinningManager::SkinCreature). Formless SkinCreature(XP) or
    // SkinCreature:Race(XP).
    SkinCreature,

    // From the engine's active-effect add/remove events (MagicManager::ActiveEffectEvent), with the effect as the
    // event form: TriggerEvent=MagicEffectStart(GW_MGEF_X) fires when that effect has actually started on an actor,
    // MagicEffectEnd(GW_MGEF_X) when it ends (expired, dispelled, target died...). Source = who cast it, Target =
    // who has it. Unlike MagicEffectApply, Start can Function:ScaleDuration(...) the running effect.
    MagicEffectStart,
    MagicEffectEnd,

    // From AVManager: a Health-damaging delta coming from ANOTHER actor that an [Immunity:] (ex: the Quen shield)
    // blocked, fully or in part. The hook sees the damage BEFORE the engine applies it, which no Hit* event can.
    // Source = the attacker, Target = the victim. Function: expressions can read BlockedDamage = the Health points
    // the immunity took off (not available with Delay=).
    //  Melee  = physical weapon/unarmed/creature attack; Ranged = physical ranged weapon attack. Both are matched
    //           with the CombatManager hit event that comes right before the damage, so they have no event form.
    //  Magic  = damage from a magic effect (DoT ticks included); the event form is that magic effect, so
    //           "DamageBlockedMagic(EditorID)" filters like MagicEffectApply.
    // Damage with no hit event or effect behind it (traps, falling...) fires none of them.
    DamageBlockedMelee,
    DamageBlockedRanged,
    DamageBlockedMagic,

    // Death of an actor caused by the player or a teammate (CombatManager::DeathEvent), for Triggers.
    // Source = the killer, Target = the victim. No event form.
    ActorKilled,

    // Not dispatched by an engine event: "TriggerEvent=AfterTrigger(OtherTrigger)" runs right after the named Trigger
    // actually ran its Entries= (its Counter= was reached, its Chance= passed, ...), with the SAME Source/Target.
    // The parentheses hold Trigger NAMES (not forms), ex: a perk that adds something when a Quen breaks.
    AfterTrigger,

    // From DialogueManager's TESTopicInfoEvent. Event form = the TESTopicInfo (INFO). The parentheses accept an INFO,
    // its topic (DIAL) or its quest (QUST) as "Plugin.esp|0xFORMID" or EditorID. Plain DialogueStart = any line.
    // Source = the speaker, Target = the other party of the conversation (may be null).
    DialogueStart,
    DialogueEnd,

    // Not a real gameplay event: lets a Trigger exist purely to register Function: entries
    // (typically UpdateDescription) that only run at resolve time (ResolveFunctionCall) and in the
    // newgame/load/menuupdate refresh pass (MagicManager::RefreshAllRegisteredDescriptions).
    // No listener ever matches this type, so such a Trigger never fires through the event path.
    None
};

// One entry of TriggerEvent=. formEditorIDs optionally narrows the match to specific forms:
// "HitWeaponMelee(IronSword)" matches only melee hits with IronSword, "HitWeaponMelee(IronSword,SteelSword)"
// either one, plain "HitWeaponMelee" any melee weapon hit. EditorIDs are resolved generically
// (RE::TESForm); the expected form type depends on the TriggerType: weapon for HitWeaponMelee/
// HitWeaponMeleePowerAttack/HitWeaponRanged, spell for HitMagicConcentration/HitMagicNonConcentration/
// SpellCastSelf/SpellCastNotSelf, magic effect for MagicEffectApply.
struct TriggerEventFilter {
    TriggerType type = TriggerType::None;
    std::vector<std::string> formEditorIDs;
};

enum class TriggerActor { Source, Target };

// How Counter= (and Cooldown=) is tallied: Universal counts every matching activation together (every 3rd
// matching hit, whatever the target); PerTarget keeps a separate count per source/target pair; PerTargetOnly keeps
// one per Target alone, whoever the Source is (ex: hits taken by an actor from ANY attacker).
enum class TriggerCounterMode { Universal, PerTarget, PerTargetOnly };

// Whose "accumulated chance" a ramping Chance= (ChanceIncrease=) belongs to: Source = one per caster/attacker (each
// NPC ramps on its own), Target = one per victim, SourceTarget = one per source/target pair, Universal = a single
// shared one (the old Global-like behavior).
enum class TriggerChanceScope { Source, Target, SourceTarget, Universal };

// One "Type:Name(Threshold)" entry of a "Value:" term (HasForm=/HasNotForm=), HasAWASkillLevel= or HasVanillaValue=,
// ex: the "Adrenaline" and 5.0 of "Value:Adrenaline(5)". Values are looked up by name at runtime
// (ValueManager::GetValue()), so no EditorID resolution is needed.
struct ValueCondition {
    std::string valueName;
    NumericValue threshold;

    // True if the threshold was written with a trailing "%" (ex: "ActorValue:Health(50%)"): then
    // threshold is a 0-100 percentage. For a "Value:" term it's a percentage of [Min,Max]. For
    // HasVanillaValue= it's only supported for Health/Magicka/Stamina; any other vanilla
    // ActorValue with "%" is a misconfiguration (logged, never matches) since there's no
    // well-defined max.
    bool isPercent = false;
};

// Optional filters for one side of an event (Source or Target); each side has its own independent
// set (SourceHasKeyword=/TargetHasKeyword=, ...). All empty/unset = no filter. Events without a
// clear source/target simply don't populate one side.
struct TriggerActorConditions {
    // "Type:EditorID" or "Global:Name==Value"/"Global:Name!=Value" terms (Type is Keyword/Race/
    // MagicEffect/Armor/Mesh), or "Value:Name(Threshold)" (the Value's effective, clamped amount via
    // ValueManager::GetValue is >= the threshold: a number, "Global:Name" or a "%" of its [Min,Max]; under
    // HasNotForm= it reads "is below"), freely mixed in "A,B" (OR) / "A+B" (AND) / "A+B,C" groups. Each outer element
    // is an AND group; groups are ORed. Ex: "Keyword:MyKeyword+Global:MyFlag==1,Race:MyRace" means
    // (MyKeyword AND MyFlag==1) OR MyRace. Empty = no filter.
    std::vector<std::vector<std::string>> formGroups;

    bool hasMinLevel = false;

    // SourceHasLevel=/TargetHasLevel=: a literal or "Global:Name" (re-read live on every check).
    NumericValue minLevel;

    // Inverted filter: the actor must NOT satisfy the expression. Same "A,B" (OR) / "A+B" (AND) group syntax as
    // formGroups, negated as a whole: "Keyword:A,Race:B" = has neither; "Perk:X+State:Sneaking" = does NOT
    // (have the Perk AND be sneaking); "A+B,C" = NOT((A AND B) OR C). A list with no "+" behaves exactly as the old
    // flat list did. Empty = no filter.
    std::vector<std::vector<std::string>> notFormNames;

    // HasAWASkillLevel=: same group syntax with "Skill:Name(Threshold)" (ex: "Skill:Aard(50)"),
    // checked against SkillManager::GetLevel(Name). Skills only track the player, so this can only
    // be true for the player (see ActorMeetsSkillLevelConditions).
    std::vector<std::vector<ValueCondition>> skillLevelConditions;

    // HasVanillaValue=: same group syntax, but Name is a vanilla RE::ActorValue with the required
    // "ActorValue:" prefix (ex: "ActorValue:Health", "ActorValue:OneHanded"), checked via
    // GetActorValue(). Covers vanilla skills too. Combine checks with "+":
    // "ActorValue:Health(50)+ActorValue:OneHanded(30)".
    std::vector<std::vector<ValueCondition>> vanillaValueConditions;

    // SourceShouldBeBlocking=/SourceShouldNotBeBlocking= (and the Target= equivalents): the actor
    // must (or must not) currently be blocking (RE::ActorState::IsBlocking()). Setting both on one
    // side is a contradiction that never matches (not specially detected).
    bool shouldBeBlocking = false;
    bool shouldNotBeBlocking = false;
};

// [Model:Name]: one mesh option for a [Form:] Model= list (see ObjectManager). Conditions use the same keys as a
// Trigger side, without the Source prefix (HasForm=, HasNotForm=, HasLevel=, ...), checked once when the pick is made.
struct ModelConfig {
    std::string name;

    // Mesh=path ("Gardden/Creatures/Golem Rock/x.nif", with or without "meshes/")
    std::string mesh;

    TriggerActorConditions conditions;

    // Location=Location:EditorID,...: the actor must be in ANY of these locations (or a child of one). Empty =
    // anywhere.
    std::vector<std::string> locations;

    // Hold=Name,...: the actor must be in a cell of ANY of these [Hold:] sections (same names as an ecosystem's
    // Hold=). Empty = anywhere. Combined with Location=, both must pass.
    std::vector<std::string> holds;
};

// A generic rule: "on a matching event, if the conditions match, cast these abilities".
struct TriggerConfig {
    std::string name;

    // Entries=: each is "Ability:Name" or a direct form reference (see CycleConfig::entries).
    // Must resolve to a Spell or Potion ability; Weapon/Shout/Poison entries are logged and
    // skipped. Spells are cast via CastSpellImmediate; Potions are drunk (see
    // AbilityManager::TryConsumeSilently), only when applyFrom is the player, after a silent
    // inventory check (not owning the potion is an expected outcome, not a misconfiguration). All
    // entries fire in sequence, each resolving its own Rank.
    std::vector<AbilityReference> entryNames;

    // Function: entries mixed into the same Entries= line (ex: "Entries = Spell:X,
    // Function:UpdateGlobal(...)"). Kept separate (see FunctionCallRef) since they're resolved and
    // executed differently, but fire together with entryNames when Chance= passes.
    std::vector<FunctionCallRef> entryFunctions;

    // EntriesFail= and its Function: entries: same vocabulary and parsing as Entries= (see
    // ConfigUtils::ParseTriggerEntryList), fired instead of entryNames/entryFunctions when the
    // trigger has a Chance= and that roll fails. Empty = do nothing on failure.
    std::vector<AbilityReference> failEntryNames;
    std::vector<FunctionCallRef> failEntryFunctions;

    // SourceHasForm=/SourceHasNotForm= (Keyword:/Race:/MagicEffect:/Global:, supports OR/AND) and
    // SourceHasLevel=/SourceHasAWASkillLevel=/SourceHasVanillaValue=
    // (ex: on a hit, Source is the attacker).
    TriggerActorConditions sourceConditions;

    // Same for Target= (ex: on a hit, Target is the victim).
    TriggerActorConditions targetConditions;

    // TriggerEvent=HitWeaponMelee,HitWeaponRanged(IronBow),...: required (a trigger without an
    // event source can never fire). Load() logs an error and skips triggers that leave it empty.
    std::vector<TriggerEventFilter> triggerEvents;

    // AfterTriggerEvent= (with TriggerEvent=AfterTrigger(...)): the follower only runs when the Trigger it follows ran
    // for one of these events (ex: HitWeaponMelee). Empty = any event.
    std::vector<TriggerType> afterTriggerEvents;

    // ApplyOn=Source|Target: which side receives the spell.
    TriggerActor applyOn = TriggerActor::Target;

    // ApplyFrom=: which side is the Caster (what Papyrus receives in OnEffectStart). Defaults to Source.
    // WARNING: if ApplyOn and ApplyFrom resolve to the SAME actor the spell is a self-cast, which
    // causes the recast/coalescing bug on fast repeated hits on the same target (seen in Adrenaline).
    TriggerActor applyFrom = TriggerActor::Source;

    // Counter= (optional): only fire every Nth matching activation (Counter=3 -> on the 3rd match,
    // then the count restarts). Counter=1 or unset fires every time. Counter=Global:X is re-read
    // on every check, so changing the Global mid-game changes the period without re-installing.
    bool hasCounter = false;
    NumericValue counter{.literal = 1.0f};
    TriggerCounterMode counterMode = TriggerCounterMode::Universal;

    // Chance= (optional): 0-100 odds that a fully matching activation fires (literal, or
    // "Global:MyChance" / "Global:MyChance*0.5"; the Global is expected to already be 0-100).
    // Rolled on each activation that already passed Counter=, so they stack. Unset/100 always fires.
    NumericValue chance{.literal = 100.0f};

    // ChanceIncrease= (optional, literal or Global:Name, read live): turns Chance= into a RAMPING chance. Chance= is
    // the base; every failed roll adds this much (percentage points, capped at 100 total) to an accumulated bonus
    // kept PER ChanceScope= key (default: per Source actor), and a passed roll zeroes that bonus. The bonus is saved
    // with the game. Without ChanceIncrease= the chance is the plain stateless Chance= it always was.
    bool hasChanceIncrease = false;
    NumericValue chanceIncrease;

    // ChanceScope=Source|Target|SourceTarget|Universal (default Source): who owns the accumulated bonus above.
    TriggerChanceScope chanceScope = TriggerChanceScope::Source;

    // ChanceDisplayGlobal=Global:Name (optional): receives the PLAYER's current chance (base + bonus) after every
    // roll, on load and on reload, so an effect description can show it with <Global=Name>. Only the player's own
    // key is mirrored (NPCs never touch it). Needs ChanceIncrease=.
    std::string chanceDisplayGlobal;

    // OverrideMagnitude= (optional): absolute magnitude passed to
    // RE::MagicCaster::CastSpellImmediate's a_magnitudeOverride (native, not a multiplier). Unset
    // leaves the spell's own magnitude. "0" can't be told apart from "unset", so
    // OverrideMagnitude=0 is unsupported; use a tiny non-zero value instead.
    bool hasOverrideMagnitude = false;
    NumericValue overrideMagnitude;

    // Cooldown= (optional): minimum real (wall-clock) seconds between two firings. Checked and
    // updated together with Counter=/Chance= (after both pass), gating the whole trigger
    // regardless of whether entries succeed downstream (ex: an unowned Potion entry still starts
    // the cooldown). Unset/0 = no cooldown.
    NumericValue cooldown;

    NumericValue delay;

    // Universal: one shared cooldown clock for every actor; PerTarget: one per source+target pair
    // (same tracking as CounterMode=PerTarget). Only meaningful together with Cooldown=.
    TriggerCounterMode cooldownMode = TriggerCounterMode::Universal;

    // CooldownAfterEffect=MagicEffectEditorID (optional, "MagicEffect:" prefix allowed): the Cooldown= clock
    // starts when the effect this trigger applied ENDS (expired, dispelled, target died), instead of when the
    // trigger fires. While that effect is still running the trigger stays blocked (per CooldownMode: per
    // source+target pair, or globally). Meant for effects with a variable length (ex: Axii's sleep, which a hit
    // wakes early). The effect is the one the Entries= spell applies to the target. If it never shows up
    // after the cast (resisted, immune...), the trigger is released with no cooldown. With Chance=, a failed
    // roll doesn't start anything. Empty = plain Cooldown= (counted from the firing).
    std::string cooldownAfterEffect;

    // CounterResetOnEffect=MagicEffectEditorID (optional, "MagicEffect:" prefix allowed): the Counter= tally is
    // zeroed whenever that effect STARTS or ENDS on an actor. With CounterMode=PerTarget only the tallies of that
    // actor (as Target) are cleared; with Universal the single tally is. Meant for "N hits break the effect"
    // triggers, so a new application of the effect always starts counting from 0. Empty = never reset (default).
    std::string counterResetEffect;

    // MagnitudeEffect=MagicEffect:A,MagicEffect:B (optional): the effects whose active magnitude is read from the
    // MagnitudeActor= actor (default Target); the highest one wins, 0 if none is active. Exposed as the variable
    // EffectMagnitude in Function: expressions, and as Chance=EffectMagnitude (the magnitude IS the percentage).
    std::vector<std::string> magnitudeEffects;
    TriggerActor magnitudeActor = TriggerActor::Target;
    bool chanceFromMagnitude = false;

    // HostileHitsOnly=true: for HitMagic* events, spell hits that are not hostile (heals, buffs cast on the Target)
    // are ignored by this Trigger. Weapon hits are always hostile. Default false (every spell hit counts, as before).
    bool hostileHitsOnly = false;

    // IgnoreBlockedHits=true: hits the Target blocked are ignored by this Trigger.
    bool ignoreBlockedHits = false;

    // IgnoreTouchSpells=true: for HitMagic* events, hits by a spell delivered by touch are ignored.
    bool ignoreTouchSpells = false;

    // GuaranteedSource*= / GuaranteedTarget*= (same keys as SourceHas*/TargetHas*, ex: GuaranteedTargetHasForm=
    // State:Staggered, State:KnockedDown): when the Source AND the Target both satisfy their Guaranteed
    // conditions, Chance= is skipped and counts as passed (no roll, so no EntriesFail). A side left empty
    // matches anyone. Only the roll is skipped: every other condition and the Cooldown= still apply.
    TriggerActorConditions chanceBypassSourceConditions;
    TriggerActorConditions chanceBypassTargetConditions;

    // True once any Guaranteed* key was set (an empty bypass must never match everything).
    bool hasChanceBypass = false;

    // ApplyOnRadius= (optional): game units (70 ~ 1 meter), literal or Global:Name (re-read on every firing).
    // When set, Spell entries are NOT cast on the single ApplyOn actor: ApplyFrom casts each Spell onto every
    // actor HOSTILE to it within this radius (see MagicManager::CastSpellOnHostilesInRadius). ApplyOn= is then
    // only a "must exist" guard, so ApplyOn=Source with ApplyFrom=Source is fine even for a SpellCastNotSelf
    // (which has no Target). Function: entries still use ApplyOn as before.
    bool hasApplyOnRadius = false;
    NumericValue applyOnRadius;

    // ApplyOnRadiusMax= (optional): cast on at most this many actors, nearest first. Unset/0 = no cap.
    NumericValue applyOnRadiusMax;

    // SwapProjectile=MagicEffect:EditorID,Projectile:EditorID (optional, the type prefixes are optional; the key is
    // repeatable, one line per effect, all sharing this trigger's Source conditions): any spell carrying that effect
    // launches ProjectileEditorID instead of the effect's own projectile whenever the SHOOTER matches this trigger's
    // Source conditions (SourceHas*=, e.g. SourceHasForm=Value:Adrenaline(80%); none = always). Decided at the
    // actual projectile launch (hook on Projectile::Launch), so it is exact from the first cast and works for NPCs. The
    // MagicEffect must be the spell's first effect (the one whose projectile the spell launches). Only the Source
    // conditions count here: TriggerEvent=, Chance=, Cooldown=, Counter= and Target conditions are ignored for the
    // swap. The trigger itself must still be valid (it needs at least one entry), or it is skipped and the swap with
    // it. See MagicManager::RegisterProjectileSwap.
    std::vector<std::pair<std::string, std::string>> swapProjectiles;

    // SwapHitShader=MagicEffect:EditorID,EffectShader:EditorID (the type prefixes are optional): while the caster
    // matches this trigger's Source conditions (SourceHas*=), the effect's Hit Shader (the one that covers the
    // target's body) is replaced by that EffectShader. Like SwapProjectile=: TriggerEvent=, Chance=, Cooldown= and
    // Target conditions are ignored, and the trigger must still be valid (at least one entry). Works for any caster,
    // and for a Condition's effect the "caster" is whoever applied the Condition. The key is repeatable (one line per
    // effect, ex: the spell's own effect and a Condition's); every pair shares this trigger's Source conditions.
    std::vector<std::pair<std::string, std::string>> swapHitShaders;

    // IgnoreResistance=MagicEffectEditorID[, MagicEffectEditorID...] (optional): those effects ignore the target's
    // resistance (ResistFire, ResistMagic...: the effect's Resist Value) whenever the CASTER matches this
    // trigger's Source conditions (SourceHas*=, e.g. SourceHasForm=Value:Adrenaline(80%); none = always). It
    // applies to every cast of those effects from that caster, whatever delivers them (its own projectile, a
    // Spell: entry cast by a trigger, a spread...). TriggerEvent=, Chance=, Cooldown=, Counter= and Target
    // conditions are ignored for it, like SwapProjectile=. The trigger itself must still be valid (it needs at
    // least one entry), or it is skipped and this with it. See MagicManager::RegisterResistanceIgnore.
    std::vector<std::string> ignoreResistEffects;

    // ScaleEffectMagnitude= / ScaleEffectDuration= "Selector, Expression" (repeatable): Selector is Keyword:X or
    // MagicEffect:X (an effect carrying the keyword / that effect); Expression the multiplier, which can use
    // EffectMagnitude (see MagnitudeEffect=). Applies to effects inflicted by an actor matching this trigger's
    // Source conditions (SourceHas*=). See MagicManager::RegisterEffectScale.
    struct EffectScaleConfig {
        bool duration = false;
        std::string selector;
        std::string expression;
    };

    std::vector<EffectScaleConfig> effectScales;

    // SpreadFromEffect=MagicEffectEditorID (optional): "spread behind" mode, meant for a MagicEffectApply trigger
    // (Source = caster, Target = the actor just hit). Each Spell entry is NOT cast on ApplyOn; instead, among the
    // actors hit by the same cast (remembered for SpreadWindow= seconds), every actor that already has the effect
    // passes the Spell on to the hostile actors BEHIND it (see MagicManager::SpreadSpellBehind). Works whatever
    // order the actors are hit in. ApplyOn=/ApplyFrom= are ignored for Spell entries (the event's Source/Target
    // are used); Function: entries still use them.
    //   SpreadRadius=: game units from the source (70 ~ 1 m), literal or Global:Name. Unset/0 = no limit.
    //   SpreadAngle=:  HALF the opening, in degrees, around the caster -> source direction. Default 90 (all of
    //                  the half-plane past the source); 180 = no direction rule.
    //   SpreadWindow=: seconds a hit stays in the cast's group. Default 0.4.
    std::string spreadFromEffect;

    bool hasSpreadRadius = false;
    NumericValue spreadRadius;

    bool hasSpreadAngle = false;
    NumericValue spreadAngle;

    bool hasSpreadWindow = false;
    NumericValue spreadWindow;

    // SpreadFromCondition=ConditionName (the "Condition:" prefix is optional): like SpreadFromEffect=, but the
    // actors that already have that CONDITION pass the same Condition on to the hostile actors behind them
    // (ConditionsManager::Apply), SpreadStacks= stacks each (literal or Global:Name; default 1). No Entries= needed.
    // Pair it with Opposes= on the Conditions and a spread onto an actor with an opposed Condition goes through the
    // duel like any other Apply. SpreadRadius=/SpreadAngle=/SpreadWindow= work as in SpreadFromEffect=.
    std::string spreadFromCondition;

    bool hasSpreadStacks = false;
    NumericValue spreadStacks;
};

// How XP-per-level is calculated. Both take two numbers but grow differently
// (see SkillConfig::xpBase/xpFactor).
enum class SkillXPCurve { Linear, Power };

// One entry of XPSource=: how much XP a skill gains per occurrence of an event. Reuses the
// TriggerType vocabulary, so anything that can fire a Trigger can also feed a Skill. Unlike
// TriggerEvent=, the parenthesized value is required (the XP amount, not a form filter).
struct SkillXPSource {
    TriggerType eventType = TriggerType::None;

    // Optional: "Type:FormEditorID(XPAmount)" instead of "Type(XPAmount)". When set, the source is
    // decoupled from Entries=: it grants XP whenever the game fires eventType involving THIS form
    // (resolved via LookupByEditorID), whether or not it's one of the skill's Entries= abilities.
    // Required in practice for MagicEffectApply, which can't be correlated back to an originating
    // ability: plain "MagicEffectApply(10)" never grants XP.
    std::string formEditorID;

    NumericValue xpAmount;
};

// One entry of Priority=: how much of an NPC's skill budget goes into this skill. 'type' is
// "Class" (TESClass) or "CombatStyle" (TESCombatStyle) from the required prefix; 'name' is the
// vanilla EditorID (see NPCSkillGenerationConfig for how it becomes a level).
//
// An NPC can match two entries for the same skill (its Class and its CombatStyle); their
// priorities are summed before this rule is applied:
//   sum < 0  -> the skill doesn't exist for that NPC
//   sum == 0 -> the skill exists (starts at StartingLevel) but never grows
//   sum > 0  -> the skill shares the NPC's XP budget, proportional to this number vs the other
//               matching priority > 0 entries
// An NPC whose Class AND CombatStyle are both unmentioned doesn't get the skill: Priority= is an
// explicit allow-list.
struct SkillPriorityEntry {
    std::string type;  // "Class" or "CombatStyle"
    std::string name;
    float priority = 0.0f;
};

// One entry of UpdateOnLevelUp=:
//   "Ability:Name(Effect=N, MagnitudePerLevel=X, DurationPerLevel=Y, MagnitudeRoundDown=true)"
//   "Perk:EditorID(Entry=N, ValuePerLevel=X, ValueRoundDown=true)"
// Every time the skill's level changes, the target's magnitude/duration (or Perk Entry value) is
// recomputed as (base + perLevel*newLevel), where 'base' is the value at the moment
// SkillManager::LoadSkills() resolved the entry (the ability's DefaultMagnitude=/DefaultDuration=
// if set, else its native CK value). An Ability: line can set only magnitude, only duration, or
// both. The target must be an "Ability:Name" (not a direct form reference): it needs the exact
// RE::MagicItem the ability resolved to.
struct SkillLevelEffectConfig {
    // Ability's [Name] (isPerk=false, resolved via ConfigManager::GetAbilityInput -> its
    // RE::MagicItem*) or a Perk's EditorID (isPerk=true, resolved via
    // RE::TESForm::LookupByEditorID<RE::BGSPerk>), from the "Ability:"/"Perk:" prefix.
    std::string targetName;
    bool isPerk = false;

    // Effect= (Ability: Nth magic effect) or Entry= (Perk: Nth Perk Entry). One shared index: a
    // line is always one or the other.
    std::size_t index = 0;

    // Ability only (ignored with a log if isPerk).
    bool hasMagnitudePerLevel = false;
    NumericValue magnitudePerLevel;
    bool magnitudeRoundDown = false;

    bool hasDurationPerLevel = false;
    NumericValue durationPerLevel;

    // Perk only (ignored with a log if !isPerk). Separate from the magnitude fields because a Perk
    // Entry's single value isn't really a "magnitude".
    bool hasValuePerLevel = false;
    NumericValue valuePerLevel;
    bool valueRoundDown = false;
};

// One UpdateOnLevelUp=Function:UpdateGlobal(Global:X, Expression) entry: writes an arbitrary
// Expression into a Global. expressionText can use the bare variable "Level" (the skill's NEW
// level, resolved via an IVariableContext in AWASkillManager.cpp), any Global:EditorID, and the
// operators/functions AWAExpressionUtils.h supports. Entries run in .ini order, so a later entry
// can read a Global an earlier one just wrote.
struct SkillGlobalUpdateConfig {
    std::string targetGlobalEditorID;
    std::string expressionText;
};

// A [Perk:] BlockEffectDescription=MagicEffect:X(Have|NotHave): blocks the description of
// 'effectName' depending on whether the PLAYER owns this section's Perk. Have blocks while the
// Perk is unlocked; NotHave blocks while it isn't.
struct PerkEffectDescriptionGate {
    std::string effectName;
    bool blockWhileOwned = true;
};

// A [Perk:EditorID] section. 'name' IS the Perk's EditorID (looked up via
// RE::TESForm::LookupByEditorID<RE::BGSPerk>); a Perk is never cast/equipped/consumed, so it
// doesn't need AbilityInputConfig's FormID/plugin indirection.
struct PerkConfig {
    std::string name;

    // DefaultValue=: positional, index i -> the i-th BGSPerkEntry (CK order). Only meaningful for
    // Entry Point entries whose function stores a single float (BGSEntryPointFunctionDataOneValue:
    // Set/Add/Multiply Value). A position pointing at another entry type (Quest/Ability entries,
    // two-value functions, leveled lists...) or out of range is logged and ignored.
    std::vector<std::optional<NumericValue>> defaultValue;

    // BlockEffectDescription=MagicEffect:X(Have/NotHave), repeatable.
    std::vector<PerkEffectDescriptionGate> descriptionGates;

    // EffectLabel=: positional, same index as defaultValue (i -> i-th BGSPerkEntry). Hand-written
    // friendly name (ex: "Igni Damage") used only for the effect line in the Skill Menu panel
    // (SkillMenu::BuildTreeData), combined with the entry's FunctionType (Set/Add/Multiply) and
    // live value, ex: "+50% Igni Damage". Empty or out-of-range = no effect line for that index
    // (only the CK Description shows). Empty slots are preserved (ConfigUtils::ParsePositionalStringList).
    std::vector<std::string> effectLabels;

    // [Perk:Name] Icon=: raw path (not through IconManager), used as this perk's square icon in the
    // Skill Menu. Empty = generic fallback icon (SkillMenu.cpp/DEFAULT_PERK_ICON).
    std::string iconPath;
};

// A [Skill:] Level=(N)Perk:EditorID. NPC-only (the player equivalent is UpdateOnLevelUp=). Once the
// NPC's computed/tracked level (SkillManager::GetNPCLevel) reaches 'level', the perk is granted
// and stays granted (NPC level never drops in this system).
struct SkillNPCPerkEntry {
    std::uint32_t level = 0;
    std::string perkName;
};

// A [Skill:] BlockEffectDescription=MagicEffect:X(N): while the skill level is below
// 'requiredLevel', the description of 'effectName' is empty (hidden in spell/tooltip); at
// requiredLevel the normal text returns (including any <Global=...>). Repeatable, comma-separated.
struct SkillEffectDescriptionGate {
    std::string effectName;
    std::uint32_t requiredLevel = 0;
};

// One entry of a [Globals] section (only meant for the user-overrides file AWAUserSettings.ini,
// see ConfigManager::Load): "EditorID = literal float", applied directly onto a TESGlobal. Not a
// NumericValue: these entries ARE the Globals being set, so indirection would be a loop.
struct GlobalOverrideConfig {
    std::string editorID;
    float value = 0.0f;
};

struct SkillConfig {
    std::string name;

    // Abilities that feed XP into this skill (same Entries= pattern as Cycle/Trigger).
    std::vector<AbilityReference> entries;

    std::string displayName;
    std::string iconPath;

    // XP cost to go from level N to N+1:
    //   Linear -> xpBase + xpFactor*N   (xpFactor is the per-level increase)
    //   Power  -> xpBase * N^xpFactor   (later levels cost much more, like vanilla skills; xpFactor
    //                                    is the exponent)
    // xpFactor's meaning depends on the curve, so one field covers both. Total XP to reach a level
    // is precomputed by summing the per-level cost, so both curves share one code path.
    // MaxLevel/XPBase/XPFactor accept a literal or a Global (ex: XPFactor=Global:GW_GLOB_MyFactor),
    // resolved at LoadSkills(); changing the Global afterwards changes the curve immediately.
    // MaxLevel is a float NumericValue; cast to uint32_t via ConfigUtils::GetNumericValue wherever a
    // real level count is needed.
    //
    // XPCurve= has two forms (like an Ability's CostAV=):
    //   XPCurve = Linear/Power -- static.
    //   XPCurve = Global:Name("Linear"/"Power") -- live override via 'Name' (0=Linear, 1=Power); the
    //     settings menu can write it. The quoted name is only the fallback if 'Name' can't be
    //     resolved; once resolved, the Global's current value wins on every reload.
    SkillXPCurve curve = SkillXPCurve::Linear;  // "Linear"/"Power" form only
    NumericValue curveGlobalCode;               // "Global:Name(...)" form only
    bool curveUsesGlobalForm = false;
    NumericValue maxLevel{.literal = 100.0f};
    NumericValue xpBase;
    NumericValue xpFactor;

    // Which events grant XP and how much. Required: a skill with no XP source can never level up.
    // Load() logs an error and skips skills that leave it empty.
    std::vector<SkillXPSource> xpSources;

    // NPC generation weights (see SkillPriorityEntry). Empty = no NPC is eligible (player-only skill).
    std::vector<SkillPriorityEntry> priorities;

    // PersistentNPCsList=FormList:Name (optional): NPCs whose reference OR base record is in this
    // FormList are treated like the player for THIS skill: they earn real XP from the same events
    // (GrantXPForEvent/GrantXPForCombatStateEvent) and it persists across saves, instead of a level
    // computed on demand from Class/CombatStyle/Priority=. Per skill. The first time a listed NPC
    // earns XP, their totalXP is seeded from what GetNPCLevel() returns at that moment (override if
    // any, else the generated profile), so they don't regress when tracking starts. Stores the
    // FormList EditorID; empty = no NPC is persistently tracked.
    std::string persistentNPCsList;

    // UpdateOnLevelUp= lines (repeatable, accumulate like Rule=/Threshold= on ValueConfig).
    // See SkillLevelEffectConfig.
    std::vector<SkillLevelEffectConfig> levelEffects;

    // UpdateOnLevelUp=Function:UpdateGlobal(...) lines (repeatable), in .ini order.
    // See SkillGlobalUpdateConfig.
    std::vector<SkillGlobalUpdateConfig> globalUpdates;

    // Perk tree (see [SkillTree:]). VanillaPerkPoints=true uses the native PerkPoints AV (shared
    // with the vanilla perk menu); false uses its own per-use count (UsesPerPoint=, default 100,
    // only relevant when VanillaPerkPoints=false). IncreaseVanillaLevel=true makes this skill also
    // contribute to the vanilla character level (mod compatibility), regardless of the other two.
    bool increaseVanillaLevel = false;
    bool vanillaPerkPoints = false;
    NumericValue usesPerPoint{.literal = 100.0f};

    // KillXPByLevel=true: the XP of every XPSource=Kill:...(X) of this skill is multiplied by
    // (creature level / player level). Min/Max clamp that multiplier (Max <= 0 = no cap). Both
    // accept a number or Global (read live on each kill).
    bool killXPByLevel = false;
    NumericValue killXPByLevelMin{.literal = 0.0f};
    NumericValue killXPByLevelMax{.literal = 0.0f};

    // Level=(N)Perk:EditorID, repeatable. See SkillNPCPerkEntry.
    std::vector<SkillNPCPerkEntry> npcPerkLevels;

    // BlockEffectDescription=MagicEffect:X(N), repeatable. See SkillEffectDescriptionGate.
    std::vector<SkillEffectDescriptionGate> descriptionGates;

    // ReflectOnGlobal=Global:EditorID (optional): one-way mirror. Every time the PLAYER-facing
    // number changes it's written into this Global's value (Skill: current LEVEL; Value: current
    // effective, clamped amount). Never the other way: changing the Global by other means (console,
    // another mod, settings menu) has no effect on the real number and gets overwritten on its next
    // change. Exists so a CK-authored Perk/Quest/Condition can read a number the CK can't reference
    // natively. NPCs are never reflected (a Global holds one actor's value at most).
    std::string reflectOnGlobal;
};

// One Perk= in [SkillTree:Name]: a tree node. Position on the shared 31(X) x 30(Y) grid: X origin
// (0) at the center (column 16 of 31), Y origin (0) at the bottom (row 30 of 30), signs like a
// Cartesian graph (positive X = right, positive Y = up). 'requirements' uses the AND/OR format of
// ParseGroupExpression() (inner vector = AND group, groups ORed) with typed "Perk:" references
// (validated and stripped of the prefix at parse time). Empty = no prerequisite (tree root).
//
// 'links' = every "Perk:X" mentioned in Requires=, in order, with how its connection line is drawn. A link
// written as "Perk:X(false)" is DRAWN but is NOT in 'requirements' (the line and arrow show up, but buying X is
// not needed to unlock this perk). Everything else is both a link and a requirement.
enum class SkillTreeLinkStyle { Straight, Arc, ArcInverted };

struct SkillTreeLink {
    std::string fromPerk;
    SkillTreeLinkStyle style = SkillTreeLinkStyle::Straight;
};

struct SkillTreePerkEntry {
    std::string perkName;
    int x = 0;
    int y = 0;
    std::uint32_t level = 0;
    std::vector<std::vector<std::string>> requirements;
    std::vector<SkillTreeLink> links;

    // Radius= (purely cosmetic): draws a circle around this perk, behind the perks and their icons but in front of
    // the background, to fill empty space in the tree. The value is in grid cells (can be fractional); 0 = no circle.
    float radius = 0.0f;
};

// A [SkillTree:Name]. 'name' is only a merge key across *_AWA.ini files (as for every repeatable
// section); the owning skill is 'skillName' (Entry=Skill:X). 'background' is a raw file path (like
// IconConfig::iconPath), not a Type:EditorID.
struct SkillTreeConfig {
    std::string name;

    std::string skillName;
    std::string displayName;
    std::string background;

    // Category= (optional): groups several [SkillTree:] under one tab of the Skill Menu's top bar
    // (ex: "Signs" grouping Igni/Quen/Aard/Axii/Yrden). Empty = a single implicit group
    // (SkillMenu::Reload()); the tree still appears, just not grouped with others.
    std::string category;

    // Color= (optional): accent color (hex, ex: "#d4af6a") of this tree's already UNLOCKED perks
    // in the Skill Menu (border, fill and the "learned" diamond; see --tree-accent-color/
    // --tree-accent-fill in script.js). Empty = default gold.
    std::string color;

    // [SkillTree:Name] Icon=: raw path of a second image layer drawn ON TOP of Background=, with exactly the same
    // sizing/position/fade (TreeData::iconPath in AWASkillMenu.h). SEPARATE from [Skill:Name] Icon= used in the
    // sidebar (SkillConfig::iconPath). Empty = no layer (there is no fallback and no default).
    std::string icon;

    std::vector<SkillTreePerkEntry> perks;
};

// [NPCSkillGeneration]: a single global section controlling how NPC skill profiles are generated
// from Level+Class, on demand (nothing is saved; levels are recomputed every time). Player skills
// are unaffected and still come from XPSource= events.
struct NPCSkillGenerationConfig {
    // Every skill an NPC's class is eligible for (Priority >= 0) starts at this level
    // (like vanilla's base skill level of 15).
    std::uint32_t startingLevel = 15;

    // Curve converting NPC level into a 0..1 "progression" share of the total AWA skill XP pool
    // (the sum, over every configured skill, of the XP from StartingLevel to that skill's
    // MaxLevel). Same Linear/Power shape as a skill's XPCurve/XPBase/XPFactor, applied to NPC level
    // and normalized so level 100 always resolves to 1.0.
    SkillXPCurve progressionCurve = SkillXPCurve::Linear;
    float progressionBase = 1.0f;
    float progressionMult = 0.0f;
    float progressionExponent = 1.0f;
};

// Which event a Rule= reacts to. TriggerEvent reuses the TriggerType vocabulary shared with
// Trigger's TriggerEvent= and Skill's XPSource= (see ValueRule::triggerType). Every is a plain
// timer (eventArg = interval in seconds). DrinkPotion/Poisoned come from AlchemyManager (no
// eventArg for DrinkPotion: only one actor role, whoever drank).
enum class ValueEventType { TriggerEvent, Every, DrinkPotion, Poisoned };

// One entry of a Rule='s Condition= list: "Name", "Name(Arg)", optionally prefixed with "!" to
// negate (ex: "!HasMagicEffectKeyword(MyKeyword)").
struct ValueRuleCondition {
    std::string name;
    std::string arg;
    bool negate = false;
};

// One Rule= line. 'expression' is raw text, compiled by ValueManager (see AWAExpressionUtils.h).
struct ValueRule {
    ValueEventType event = ValueEventType::TriggerEvent;

    // Only for event == TriggerEvent: which shared TriggerType this rule reacts to.
    TriggerType triggerType = TriggerType::HitWeaponMelee;

    // For TriggerEvent: "Target"/"Source". NOTE: opposite of Trigger's convention. Here "Target" =
    // whoever caused the event (attacker on a hit, caster on a cast/effect apply) and "Source" =
    // whoever received it (victim/target); kept this way so existing .ini entries don't change
    // behavior. For Every: the interval in seconds (as text). Empty for DrinkPotion.
    std::string eventArg;

    // Raw arithmetic expression (ex: "PotionMagnitude*Global:X"), evaluated against the event's
    // context plus the always-available variables (CurrentValue, MaxValue, Level, Health, ...).
    std::string expression;

    // Mirror of the FIRST entry of 'conditions' (condition name and its optional "(Arg)"), kept
    // for older readers. Empty = always applies.
    std::string condition;
    std::string conditionArg;

    // Every entry of Condition= (comma-separated, ALL must hold): what ValueManager evaluates.
    std::vector<ValueRuleCondition> conditions;
};

// One Threshold= or the implicit Overflow range. effectNames holds raw references: "Ability:Name"
// (an ability declared as [Name]) or "Keyword:"/"Perk:"/"Spell:EditorID" (resolved directly, like
// Trigger's Has* fields). Applied by set-comparison against the previously active range/overflow
// state: names staying in the set are left alone (no remove+reapply), names leaving are removed,
// names entering are applied.
struct ValueThresholdRange {
    NumericValue minValue;
    NumericValue maxValue;

    std::vector<std::string> effectNames;
};

struct ValueConfig {
    std::string name;

    // Min is a hard floor: the raw accumulated value never goes below it. Max is not a hard
    // ceiling: above it the value keeps accumulating (see overflowEffects) while the
    // "displayed"/effective value used by Threshold/HUD is clamped to Max. Each accepts a literal
    // or Global (ex: Max=Global:GW_GLOB_MyMax), resolved at LoadValues(); changing the Global
    // afterwards changes Min/Max/Default immediately for every actor sharing this Value.
    NumericValue minValue;
    NumericValue maxValue;
    NumericValue defaultValue;

    // Rule= lines, repeatable (accumulate instead of last-wins).
    std::vector<ValueRule> rules;

    // Threshold= lines, repeatable.
    std::vector<ValueThresholdRange> thresholds;

    // Overflow=: same effectNames syntax as a Threshold= range, plus an optional
    // "Damage(Health):Excess"-style action converting the overflow into damage. Active whenever the
    // raw value is above Max (Excess = rawValue - Max); entries enter/leave via the same
    // set-comparison as Threshold=, treating "above Max" as one more implicit range.
    std::vector<std::string> overflowEffects;

    bool hud = false;
    std::string hudName;

    // Bar fill color; mandatory when HUD=true. hudBackgroundColor/hudIconColor are optional
    // (empty = default look): background is the track fill; iconColor tints the icon AND the
    // track's border/outline (same relationship as CycleConfig::hudIconColor).
    std::string hudValueColor;
    std::string hudBackgroundColor;
    std::string hudIconColor;

    std::string iconPath;

    // HUDPersistenceMode= (Flash=0 / Vanilla=1 / Always=2): when the bar shows/hides. Two forms (like
    // an Ability's CostAV=):
    //   HUDPersistenceMode = Always -- static.
    //   HUDPersistenceMode = Global:Name("Always") -- the Global's live value (0/1/2) wins once it
    //     resolves; the quoted word is only the fallback (literal) if it can't be resolved.
    // Resolved at ValueManager::LoadValues() into the lowercase word ValueHUDInfo carries.
    //  Always  -- once shown, stays visible (no default-based hiding, no fade timer).
    //  Vanilla -- like Health/Magicka/Stamina: visible only while off default, no timer.
    //  Flash   -- shows on any change (even back to default) and fades out after a few seconds idle.
    // Each Value has its own Position/Scale, since several bars can be on screen together (unlike
    // CycleUI, which has one shared position).
    NumericValue hudPersistenceMode{.literal = 1.0f};

    // HUDPositionX=/HUDPositionY=/HUDScale=: NumericValues (literal or Global:Name), resolved at
    // ValueManager::LoadValues().
    NumericValue hudPositionX{.literal = 1.0f};
    NumericValue hudPositionY{.literal = 50.0f};
    NumericValue hudScale{.literal = 1.0f};

    // HUDIconMode= (Off=0 / LeftUp=1 / RightDown=2): where the icon sits, or Off for none. LeftUp =
    // left of the bar when HUDDirection is Horizontal, above it when Vertical; RightDown = right /
    // below. "Left"/"Right" are still accepted as aliases of LeftUp/RightDown. Same two forms as
    // HUDPersistenceMode= (plain word or Global:Name("LeftUp")).
    NumericValue hudIconMode{.literal = 1.0f};

    // HUDDirection= (Horizontal=0 / Vertical=1): bar orientation. Horizontal fills left->right;
    // Vertical fills bottom->top. Same two forms as HUDPersistenceMode=.
    NumericValue hudDirection{.literal = 0.0f};

    // HUDGlowRange=Min-Max / HUDGlowColor= (optional): pulsing glow on the HUD bar while the
    // player's effective (clamped) value is inside [Min,Max] (inclusive). Purely visual and
    // independent of Threshold=. Min/Max accept a literal or Global. Empty color = default red.
    bool hasHudGlow = false;
    NumericValue hudGlowMin;
    NumericValue hudGlowMax;
    std::string hudGlowColor;

    // ReflectOnGlobal=Global:EditorID: one-way mirror of the player's effective (clamped) amount
    // into this Global. See SkillConfig::reflectOnGlobal.
    std::string reflectOnGlobal;

    // AttackDamageMultiplier=<expression> (optional): multiplies the health damage of every hit
    // this Value's OWNER deals (hook on Actor::HandleHealthDamage). Same expression syntax as Rule=
    // (CurrentValue/MaxValue/MinValue/Level, Global:Name, min/max...) plus "Damage" (the incoming
    // damage). CurrentValue is the EFFECTIVE (clamped) value. The result is the damage factor
    // (1 = unchanged, negative is treated as 0), ex:
    // AttackDamageMultiplier=1 + CurrentValue * Global:MyDamagePerPoint
    // Raw text here; compiled by ValueManager::LoadValues().
    std::string attackDamageMultiplier;

    // ClampToMax=true/false (default false). By default the raw accumulator keeps going past Max
    // (the part above Max is the "overflow" used by Overflow=Damage(...)/ValueOverflow, ex:
    // Toxicity) and only the EFFECTIVE number is clamped to [Min,Max]. With ClampToMax=true the
    // accumulator itself stops at Max: no overflow, no excess to "lose" before the value starts
    // dropping (what a plain bar like Adrenaline wants).
    bool clampToMax = false;
};

// One member of an [Ecosystem:] Spawn=: "Type:EditorID(Quantity, Weight)". Everything in
// parentheses is optional:
//   Actor:X            -> 1 monster, weight 1
//   Actor:X(2)         -> 1 monster, weight 2        (legacy syntax: a single number = weight)
//   Actor:X(1-3)       -> 1 to 3 monsters, weight 1  (min-max = quantity per spawn)
//   Actor:X(2, 5)      -> exactly 2 monsters, weight 5
//   Actor:X(1-3, 2)    -> 1 to 3 monsters, weight 2
// The quantity is rolled (uniform in [min,max]) on every spawn. The weight does NOT live on the
// member: it applies to the whole entry (see EcosystemSpawnEntry).
struct EcosystemSpawnMember {
    std::string type;
    std::string editorID;

    int minCount = 1;
    int maxCount = 1;
};

// One Spawn= entry: one or more members joined by '+':
//   Actor:X+Actor:Y(1-2)  -> when the entry is picked, BOTH spawn (each with its own quantity).
// The entry's weight is the one from the LAST member that declares one: "Actor:X(1-2, 2)+Actor:Y(1-2, 4)"
// has weight 4 (the 2 is ignored). With no declared weight it's 1.
struct EcosystemSpawnEntry {
    std::vector<EcosystemSpawnMember> members;
    NumericValue weight{.literal = 1.0f};
};

// Who can use the ecosystem. OnDemand is the deliberate default: a newly created [Ecosystem:]
// never spawns on its own across the map until the author opts into Mode=Ambient/Both.
enum class EcosystemMode { Ambient, OnDemand, Both };

enum class EcosystemPlace { Exterior, Interior, Both };

// Inclusive rectangle of grid cells (cell coordinates: floor(pos / 4096)).
struct HoldRect {
    int xMin = 0;
    int xMax = 0;
    int yMin = 0;
    int yMax = 0;
};

// [Hold:Name]: which cells belong to a hold, for the Hold= of [Ecosystem:].
// Rect=xMin,xMax,yMin,yMax / Row=xMin,xMax,Y / Cell=X,Y (repeatable) become rectangles; the first
// hold/rectangle to declare a cell keeps it. Worldspace= (optional) restricts the hold to one
// worldspace; without it the hold applies in any.
struct HoldConfig {
    std::string name;
    std::string worldspace;
    std::vector<HoldRect> rects;
};

// HasNotObject= / SpawnAwayFrom=: an object (base or FormList EditorID) and the minimum distance.
// distance < 0 = not specified (the plugin default applies).
struct EcosystemAwayRule {
    std::string editorID;
    float distance = -1.0f;
};

// An [Ecosystem:Name]. Every filled-in condition must match (AND); an empty condition = no filter.
// Lists (Region=/LocationKeyword=) are OR within themselves.
struct EcosystemConfig {
    std::string name;

    EcosystemMode mode = EcosystemMode::OnDemand;

    // Place=Exterior (default) / Interior / Both: where the ecosystem applies. An interior one needs Location=,
    // LocationKeyword=, EncounterZone= or HasObject=, otherwise it would match every interior.
    EcosystemPlace place = EcosystemPlace::Exterior;

    // EncounterZone=EncounterZone:EditorID,...: the cell's own encounter zone must be one of these.
    // ExcludeEncounterZone= is the mirror.
    std::vector<std::string> encounterZones;
    std::vector<std::string> excludeEncounterZones;

    // Worldspace=Worldspace:EditorID; empty = any exterior worldspace.
    std::string worldspace;

    // XtoX=Min,Max / YtoY=Min,Max: cell grid coordinates, inclusive.
    bool hasX = false;
    bool hasY = false;
    int xMin = (std::numeric_limits<int>::min)();
    int xMax = (std::numeric_limits<int>::max)();
    int yMin = (std::numeric_limits<int>::min)();
    int yMax = (std::numeric_limits<int>::max)();

    // Region=Region:EditorID,... / LocationKeyword=Keyword:EditorID,...
    std::vector<std::string> regions;
    std::vector<std::string> locationKeywords;

    // Rejects the cell if its Location has ANY of these keywords.
    std::vector<std::string> excludeLocationKeywords;

    // Location=Location:EditorID,...: the cell passes if its Location OR ANY PARENT (parentLoc) is
    // one of these (ex: FalkreathHoldLocation accepts FalkreathLocation and everything with the
    // Hold as parent). ExcludeLocation= is the mirror: rejects if the chain has any of them.
    std::vector<std::string> locations;
    std::vector<std::string> excludeLocations;

    // HasWater=true/false: the cell has (true) or doesn't have (false) water.
    // hasWaterFilter = false -> no filter.
    bool hasWaterFilter = false;
    bool hasWater = false;

    // HasHeight=Min,Max: landscape height (world Z) at the spawn point, inclusive; same syntax as
    // XtoX ("Min,Max", negatives allowed, empty side = no limit).
    bool hasHeight = false;
    int heightMin = (std::numeric_limits<int>::min)();
    int heightMax = (std::numeric_limits<int>::max)();

    // HasObject=Type:EditorID,...: the cell must contain AT LEAST ONE (base) object from this
    // list. A FormList is expanded (the forms inside it).
    std::vector<std::string> hasObjects;

    // HasNotObject= / SpawnAwayFrom= (same field, two names): Type:EditorID(Distance),...: the
    // spawn point must be at least Distance units (2D) from ANY object of that base/FormList,
    // including in neighboring cells. Without "(Distance)" the plugin default applies.
    std::vector<EcosystemAwayRule> awayFrom;

    // Hour=Start,End: hours of the day (0-24, fractions allowed: 17.5 = 17:30) when the ecosystem
    // applies; Start inclusive, End exclusive. Start > End wraps midnight (18,4 = 18h to 4h).
    // Start == End (24 counts as 0) = all day (ex: 0,24).
    bool hasHour = false;
    float hourStart = 0.0f;
    float hourEnd = 0.0f;

    // Hold=Falkreath, Whiterun: [Hold:Name] names (case-insensitive); the cell must belong to ANY of them.
    std::vector<std::string> holds;

    // ExcludeCoordinates=xMin,xMax,yMin,yMax (or X,Y): cells where the ecosystem does NOT apply;
    // the line may repeat. Same cell coordinates as XtoX/YtoY. (The old spelling "ExcludeCoordenates" is still
    // accepted, with a warning.)
    std::vector<HoldRect> excludeCoordinates;

    // SpawnNearWater=true: among the ring candidates (player distance already respected), picks
    // the one closest to water.
    bool spawnNearWater = false;

    // Chance=0..100 (literal or Global:): % that an AMBIENT spawn actually happens when this
    // ecosystem is picked. OnDemand quest requests don't roll.
    NumericValue chance{.literal = 100.0f};

    NumericValue weight{.literal = 1.0f};
    std::vector<EcosystemSpawnEntry> spawns;
};

// [Nif:Name]: runtime NIF editing (AWANifManager). Who receives it (Base=/Keyword=), which shape
// (Shape=, empty = all) and what changes.
struct NifTextureOverride {
    int slot = 0;  // BSTextureSet::Texture index (0 diffuse, 1 normal, ...)
    std::string path;
};

struct NifConfig {
    std::string name;

    // Base=Type:EditorID,...: only the EditorID/FormID is kept (Type doesn't matter).
    std::vector<std::string> bases;

    // Keyword=Keyword:EditorID,...: only the EditorID is kept.
    std::vector<std::string> keywords;

    // Shape=Name,Other*: empty = all shapes.
    std::vector<std::string> shapes;

    // Texture=Slot:path (repeatable)
    std::vector<NifTextureOverride> textures;

    // Alpha=0..1 or Global:Name
    bool hasAlpha = false;
    NumericValue alpha;

    // AlphaBlend=true/false: toggles alpha blending on the shape's NiAlphaProperty (only works if
    // the shape ALREADY has a NiAlphaProperty in the NIF).
    bool hasAlphaBlend = false;
    bool alphaBlend = false;

    // EmissiveColor=R,G,B (0-255) or #RRGGBB; stored already as 0..1.
    bool hasEmissiveColor = false;
    float emissiveR = 0.0f;
    float emissiveG = 0.0f;
    float emissiveB = 0.0f;

    // EmissiveMultiple=number or Global:Name
    bool hasEmissiveMultiple = false;
    NumericValue emissiveMultiple;

    // Fade=seconds or Global:Name: EmissiveMultiple/EmissiveColor/Alpha ease to their target over this time
    // instead of snapping. 0 or unset = instant. Textures always swap instantly.
    bool hasFade = false;
    NumericValue fade;
};

// [Condition:Name]: a BG3-style status (Burning, Frozen, Wet...) that stacks and expires. Runtime
// lives in ConditionsManager. Stacks are proportional to the remaining time: 1 stack = Duration=
// seconds; applying adds Duration seconds per stack (up to MaxStacks x Duration), and the stack
// count is always ceil(remaining / Duration).

// One StackEffect=Type:Name(Stacks, Reset) entry. reset=false: the effect is active while
// stacks >= 'stacks'. reset=true: the Spell is cast once when stacks reach 'stacks', then the
// Condition ends. effectRaw keeps the typed reference ("Spell:X"), resolved later by
// SpellUtils::ResolveEffect.
struct ConditionStackEffectConfig {
    std::string effectRaw;
    std::uint32_t stacks = 1;
    bool reset = false;
};

// StackDamageTaken=Stacks, DamageType, ActorValue, Percent (repeatable): while the Condition has at least 'Stacks'
// stacks, the actor holding it takes Percent % more damage (negative = less) to that ActorValue from that kind of
// damage. Among the lines for the same DamageType+ActorValue the one with the highest 'Stacks' not above the current
// stack count wins (tiers, not cumulative). Percent is a literal or Global:Name (re-read live).
struct ConditionStackDamageTakenConfig {
    std::uint32_t stacks = 1;
    std::string damageType;
    std::string actorValue;
    NumericValue percent;
};

struct ConditionConfig {
    std::string name;

    // Length of ONE stack, in seconds of game time (paused in menus and dialogue).
    // Literal or Global:Name. Must be > 0.
    NumericValue duration;

    // Cap on the stack count, and so on the clock (MaxStacks x Duration).
    NumericValue maxStacks{.literal = 1.0f};

    // Effect=: typed references (Spell:/Ability:/Keyword:/Perk:), added when the Condition starts
    // and removed when it ends.
    std::vector<std::string> effects;

    // StackEffect=, repeatable.
    std::vector<ConditionStackEffectConfig> stackEffects;

    // StackDamageTaken=, repeatable (see ConditionStackDamageTakenConfig). The multiplier only applies to damage
    // that comes from ANOTHER actor (a weapon hit, a spell...), never to self-inflicted or environmental damage.
    std::vector<ConditionStackDamageTakenConfig> stackDamageTaken;

    // Opposes=Condition:A, Condition:B (the "Condition:" prefix is optional): Conditions that exclude this one.
    // Resolved the moment a Condition is APPLIED, comparing stacks (the stacks the incoming Condition would have
    // after the Apply vs the stacks of each opposed Condition active on the same actor). The relation is symmetric:
    // declaring it on either side is enough (a pair declared on both sides keeps each side's own OpposeMode).
    std::vector<std::string> opposes;

    // PreventsDetection=true: while the Condition is active the actor is BLIND: it detects nobody (see
    // ConditionsManager::IsBlind). Default false.
    bool preventsDetection = false;

    // ResistValue=ResistFrost (optional "ActorValue:" prefix): the target's resistance (a percentage ActorValue)
    // shortens the time every Apply puts on the clock, like a vanilla resistance shortens nothing but magnitude:
    // seconds x (1 - resist/100). A resistance of 100 makes the Condition not land at all; a negative one lengthens
    // it. Skipped when a Trigger's IgnoreResistance= lists an effect of this Condition's spells for the applier.
    std::string resistValue;

    // HoldWhile*=: freezes the Condition's clock (it neither counts down nor ends) while ALL the configured terms hold;
    // the moment one stops holding, the clock runs again from where it stopped. Two sets, the same grammar as a
    // Trigger's actor conditions:
    //   HoldWhileTargetHasForm= / HoldWhileTargetHasNotForm= / HoldWhileTargetHasLevel= /
    //     HoldWhileTargetHasAWASkillLevel= / ...: checked on the actor holding the Condition (ex:
    //     HoldWhileTargetHasForm=MagicEffect:GW_MGEF_Sign_Yrden_Effect2_Slow: while the target has that effect, it
    //     keeps burning).
    //   HoldWhileSourceHasForm= / HoldWhileSourceHasNotForm= / ...: checked on whoever applied the Condition (ex: a
    //     Perk). The applier is saved with the game; if it is configured and the applier is unknown (it unloaded,
    //     died or no longer exists), the clock is NOT held.
    // Nothing configured = never held. Stacks and effects are untouched while held.
    TriggerActorConditions holdConditions;
    TriggerActorConditions holdSourceConditions;

    // InterruptActions=PowerAttack, BowDraw, Cast (any of them): while the Condition is active, the actor holding it
    // can't carry those actions through: the moment it starts one (a power attack wind-up or swing, drawing a bow,
    // charging or casting a spell) it takes a visible stagger, and a spell cast is also cancelled. Checked ~10 times
    // a second. InterruptCooldown= (literal or Global:Name, default 1) is the minimum number of seconds between two
    // interruptions of the same actor, so it can't be stunlocked.
    std::vector<std::string> interruptActions;
    NumericValue interruptCooldown{.literal = 1.0f};

    // OpposeMode=Duel (default) or Subtract.
    //   Duel:     more stacks wins. The loser is removed whole; the winner keeps ALL its stacks. Equal stacks:
    //             both are removed.
    //   Subtract: both lose min(a, b) stacks (the one left with none is removed).
    std::string opposeMode;
};

// [Immunity:Name]: reduces or blocks ActorValue deltas on an actor (see ImmunityManager). Applied by name (Papyrus
// SetImmune, Function:ApplyImmunity).
struct ImmunityConfig {
    std::string name;

    // Set when any key had an error: the rule is skipped.
    bool invalid = false;

    // AV=Health,Stamina / AV=All (optional "ActorValue:" prefix).
    std::vector<std::string> avNames;

    bool blockDecrease = true;
    bool blockIncrease = false;

    // 100 = blocks everything, 0 = nothing, negative = AMPLIFIES (-50 = +50% damage). A literal or Global:Name.
    NumericValue percentBlocked;

    // false = only deltas credited to ANOTHER actor (attacks, spells, DoTs, heals from others).
    bool blockAll = true;

    // DamageType=Physical,Fire,Frost,Shock,Poison,Magic: the rule only affects deltas of those kinds. Empty = any.
    std::vector<std::string> damageTypes;

    // Includes=Immunity:A,Immunity:B: applying/removing this immunity also applies/removes those. With no AV=, the
    // immunity only groups them.
    std::vector<std::string> includes;

    // HasForm=, HasNotForm=, HasLevel=, ... on the actor holding the immunity (checked live on every delta).
    TriggerActorConditions holderConditions;

    // SourceHasForm=, ... on the actor the delta is credited to. Without a source actor the rule doesn't apply.
    TriggerActorConditions sourceConditions;

    // Auto=true: the immunity applies to every actor with no SetImmune/Function:ApplyImmunity (the HasForm=/
    // HasNotForm=/Source... conditions decide who it affects). Nothing is saved. It also makes what it Includes=
    // automatic.
    bool autoApply = false;

    // EffectHasKeyword=Keyword:A,Keyword:B (any of them) / EffectHasNotKeyword= (none of them): filter on the magic
    // effect behind the delta. A delta with no effect (weapon hit, script) fails EffectHasKeyword= and passes
    // EffectHasNotKeyword=.
    std::vector<std::string> effectHasKeywords;
    std::vector<std::string> effectHasNotKeywords;
};



struct KeywordConfig {
    std::string name;

    // Set when any key had an error: the rule is skipped instead of running with a wider match.
    bool invalid = false;

    KeywordTargetType type = KeywordTargetType::MagicEffect;
    bool hasType = false;

    // Add=Keyword:EditorID,...: keywords given to every matching form.
    std::vector<std::string> add;

    // Include=/Exclude=: "Plugin.esp|0xFORMID" or EditorID. Include forms always match; Exclude forms never do.
    std::vector<std::string> includeForms;
    std::vector<std::string> excludeForms;

    // HasKeyword=: same "A,B" (OR) / "A+B" (AND) syntax as the other groups; HasNotKeyword=: none of them.
    std::vector<std::vector<std::string>> hasKeywordGroups;
    std::vector<std::string> hasNotKeywords;

    // Plugin=/ExcludePlugin=: the plugin that originally defined the form.
    std::vector<std::string> plugins;
    std::vector<std::string> excludePlugins;

    // Type=MagicEffect only. Flag names follow the Creation Kit wiki list (EffectSetting flags).
    // RequiresFlags: all bits set. ExcludesFlags: no bit set. Delivery: bit per MagicSystem::Delivery, 0 = any.
    std::uint32_t requiresFlags = 0;
    std::uint32_t excludesFlags = 0;
    std::uint32_t deliveryMask = 0;
    std::string resistance;  // ActorValue name, ex: PoisonResist
};

// [LevelScale:Name]: applies the Threshold= effects matching the actor's level when it loads (see LevelScaleManager).
struct LevelScaleConfig {
    std::string name;
    bool invalid = false;

    // Filters=Race:A+Keyword:B,Race:C (same grammar as a Trigger's HasForm=). Empty = every actor.
    TriggerActorConditions filters;

    std::vector<ValueThresholdRange> thresholds;

    // AttackDamageMultiplier=<expression> (optional): multiplies the weapon damage of every hit dealt by an actor that
    // matches Filters=. Variables: Level (the attacker's level), Damage. Same syntax as a Value's
    // AttackDamageMultiplier.
    std::string attackDamageMultiplier;

    // MagnitudeEffect=MagicEffect:A, MagicEffect:B (optional): the highest magnitude among these effects active on
    // the attacker is the variable EffectMagnitude of AttackDamageMultiplier=.
    std::vector<std::string> magnitudeEffects;
};

struct SensesFilterConfig {
    std::vector<std::string> keywords;  // Keyword:X
    std::vector<std::string> forms;     // Form:X (any base form, replaces the FormList)
    std::string effectShader;           // EffectShader:X
    NumericValue radius;                // literal or Global:
    std::vector<std::string> conditions;  // Global:Name==Value / Global:Name!=Value, as "Name==Value"
};

// [Senses:Name] (see SensesManager). Started/stopped by Function:StartSenses/StopSenses/ToggleSenses.
struct SensesConfig {
    std::string name;
    bool invalid = false;
    std::vector<SensesFilterConfig> filters;
    std::string introImod, mainImod, outroImod, introSound, outroSound;
    NumericValue introDelay, imodStrength, scanInterval, outroDelay;
    // Block=: same group grammar as a Trigger's HasForm= (ex: State:Combat). While the actor matches it, the Senses
    // can't be started.
    TriggerActorConditions blockConditions;

    // FailMessage=: the [Notifications] entry shown when Block= stops a start.
    std::string failMessage;
};

// [Dialogue:Name] (see DialogueManager): extra conditions a dialogue line (INFO, or all of a topic/quest) needs.
struct DialogueConfig {
    std::string name;
    bool invalid = false;
    std::vector<std::string> infos;            // "Plugin.esp|0xFORMID" (INFO/topic/quest) or an EditorID (topic/quest)
    TriggerActorConditions speakerConditions;  // SpeakerHasForm=, SpeakerHasNotForm=, ...
    std::vector<std::string> addTopics;        // topics (DIAL) offered in the menu next to the Info= targets
    std::string replaceResponses;   // "Plugin.esp|0xFORMID" of the INFO that holds the new audio + subtitle ("" = none)
    bool replaceFragments = false;  // "(true)" after it: also bring that INFO's script fragments (not implemented yet)
    std::vector<std::string> afterTopics;  // the rule only applies when the menu comes from one of these topics
    std::vector<std::string> hasSaid;             // INFOs that must already have been said (target visibility)
    std::vector<std::string> hasNotSaid;          // INFOs that must not have been said yet
    std::vector<std::string> replaceWhenSaid;     // ReplaceResponses only applies while all of these were said
    std::vector<std::string> replaceWhenNotSaid;  // ...and none of these
};




namespace ConfigManager {

    bool Load();

    const std::vector<AbilityInputConfig>& GetAbilityInputs();

    // Mutable accessors below are meant only for the Install/Load step of the owning manager
    // (needs TESDataHandler, so it runs after the textual Load(), at kDataLoaded), which resolves
    // each config's Globals/forms once.

    // Used only by AbilityManager::InstallAbilities() (fills AbilityInputConfig::type).
    std::vector<AbilityInputConfig>& GetMutableAbilityInputs();

    const AbilityInputConfig* GetAbilityInput(const std::string& name);

    const std::vector<CycleConfig>& GetCycles();

    // Used only by AbilityManager::InstallAbilities() (synthesizes anonymous abilities for direct
    // Entries= references, see SynthesizeDirectReferences).
    std::vector<CycleConfig>& GetMutableCycles();

    const std::vector<IconConfig>& GetIcons();

    const std::vector<TriggerConfig>& GetTriggers();

    // Used only by TriggerManager::InstallTriggers() (Counter=/OverrideMagnitude=/Chance=/Has*Value= thresholds).
    std::vector<TriggerConfig>& GetMutableTriggers();

    const std::vector<SkillConfig>& GetSkills();

    // Used only by SkillManager::LoadSkills() (MaxLevel=/XPBase=/XPFactor=/XPSource= XPAmount).
    std::vector<SkillConfig>& GetMutableSkills();

    const std::vector<PerkConfig>& GetPerks();

    const std::vector<SkillTreeConfig>& GetSkillTrees();

    // Used only by PerkManager::InstallPerks() (DefaultValue=).
    std::vector<PerkConfig>& GetMutablePerks();

    const std::vector<FormConfig>& GetForms();
    std::vector<FormConfig>& GetMutableForms();

    // Looks up a Perk config by section name (== the Perk's EditorID). nullptr if not declared.
    const PerkConfig* GetPerk(const std::string& name);

    // Every [Globals] entry collected while parsing -- normally only from the user-overrides file
    // (AWAUserSettings.ini), loaded last so these win. Applying them (LookupByEditorID+SetValue) is
    // the caller's job; ConfigManager never touches game state. Must run before anything that
    // could read the affected Global (AbilityManager::InstallAbilities(), PerkManager::InstallPerks(), ...).
    const std::vector<GlobalOverrideConfig>& GetGlobalOverrides();

    const NPCSkillGenerationConfig& GetNPCSkillGeneration();

    const std::vector<ValueConfig>& GetValues();

    // Used only by ValueManager::LoadValues() (Min=/Max=/Default=/Threshold= ranges).
    std::vector<ValueConfig>& GetMutableValues();

    const std::vector<EcosystemConfig>& GetEcosystems();
    std::vector<EcosystemConfig>& GetMutableEcosystems();  // resolves Globals/forms at kDataLoaded

    const std::vector<HoldConfig>& GetHolds();

    const std::vector<NifConfig>& GetNifs();
    std::vector<NifConfig>& GetMutableNifs();

    const std::vector<ModelConfig>& GetModels();
    std::vector<ModelConfig>& GetMutableModels();

    const std::vector<ConditionConfig>& GetConditions();

    const std::vector<KeywordConfig>& GetKeywords();

    const std::vector<ImmunityConfig>& GetImmunities();

    std::vector<ImmunityConfig>& GetMutableImmunities();

    // Used only by ConditionsManager::LoadConditions().
    std::vector<ConditionConfig>& GetMutableConditions();

    std::vector<LevelScaleConfig>& GetMutableLevelScales();

    const std::vector<SensesConfig>& GetSenses();
    std::vector<SensesConfig>& GetMutableSenses();

    const std::vector<DialogueConfig>& GetDialogues();
}