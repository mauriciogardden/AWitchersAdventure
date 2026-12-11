#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "AWAConfigManager.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Object-level event sinks and the item-crafting pipeline:
//  - RE::TESObjectLoadedEvent: applies [Skill:] Level=(N)Perk:EditorID perks to NPCs as soon as the
//    actor's 3D loads, covering both on-demand generated NPCs (Class/CombatStyle/Priority=) and
//    PersistentNPCsList= NPCs (see SkillManager::ApplyNPCLevelPerks). Kept out of AWASkillManager
//    since this low-level event may have other consumers.
//  - ItemCrafted: [Form:] transforms on craft (ChangeTo=, quantities, TrackCrafted=).
namespace ObjectManager {

    // Fired via RE::ItemCrafted::GetEventSource() whenever the player crafts something at any
    // station (alchemy, forge, enchanting). The native event has no reliable field to tell stations
    // apart (only the unk08/unk09/unk0A flags, whose meaning is unconfirmed), so this does NOT
    // filter by station; consumers decide via Keyword=/FormEditorID of the craftedItem.
    // craftedItem is the resulting form (never null when the event fires). The native event has no
    // actor: crafting only happens through the player, so listeners use
    // RE::PlayerCharacter::GetSingleton() when they need one.
    struct ItemCraftedEvent {
        RE::TESForm* craftedItem = nullptr;

        // Index offset applied on top of the BASELINE (see fixedBaselineIndex). 0 (default) keeps
        // the baseline result: always the case for the native RE::ItemCrafted::Event (vanilla
        // crafting is unchanged) and Fast Craft. AlchemyMenu's craft minigame uses it to move up/down
        // one rank. ASSUMES ChangeTo= is declared in ascending rank order (Weak -> Masterly), since
        // it only shifts the outcome INDEX. Clamped to [0, outcomes.size()-1] in ApplyFormTransform.
        int rankShift = 0;

        // Added on top of ChangeQuantity= (or, if the item has no resolved [Form:], e.g. monster
        // parts, directly on top of the created item's normal quantity) when deciding how many items
        // to give. 0 (default) keeps current behavior. AlchemyMenu uses it when the minigame ends
        // with a perfect score on a recipe already at the top rank (or with no ranks): instead of
        // ranking up (impossible) it gives 1 free extra item.
        int quantityBonus = 0;

        // -1 (default): roll the baseline normally from the current chance Globals (native
        // RE::ItemCrafted::Event and Fast Craft). >= 0: use THIS index as the baseline instead of
        // rolling. Needed when the baseline must be known BEFORE the real craft (the minigame
        // calibrates difficulty on it, see AlchemyMenu::PrepareCraft/ObjectManager::
        // RollFormOutcomeIndex), so the same roll is used for difficulty and as the base of
        // rankShift, never rolling twice for one craft. Clamped in ApplyFormTransform if larger
        // than outcomes.size()-1 (ex: the [Form:] changed size between PrepareCraft and the craft).
        int fixedBaselineIndex = -1;

        // Written by ApplyFormTransform (never by Fast Craft/vanilla crafting, which always yield
        // quantity > 0): true only when the final quantity (the chosen outcome's ChangeQuantity= +
        // quantityBonus) came out <= 0, i.e. the craft produced no item at all (only when the
        // modder sets ChangeQuantity=0 for some rank, typically the weakest, to mean "the craft
        // failed so badly nothing was left"). Read by SkillManager::OnItemCraftedForSkills to decide
        // the XP multiplier (ComputeCraftXPMultiplier), so any skill earning XP via
        // XPSource=ItemCrafted:... respects it without knowing about the minigame.
        // Works because listeners receive the event by MUTABLE reference and run in REGISTRATION
        // ORDER: ObjectManager::Install() runs before SkillManager::Install() (see plugin.cpp), so
        // ApplyFormTransform has already decided this when OnItemCraftedForSkills reads it.
        bool producedNothing = false;
    };

    using ItemCraftedListener = std::function<void(ItemCraftedEvent&)>;

    void RegisterItemCraftedListener(ItemCraftedListener listener);

    // Dispatches the registered listeners (this file's ApplyFormTransform + SkillManager::
    // OnItemCraftedForSkills) manually, without the native RE::ItemCrafted::Event. Used by
    // AlchemyMenu, which crafts through its own (Prisma) flow, so the native event never fires for
    // its recipes. The RE::ItemCrafted::Event sink (vanilla crafting) also calls this, with
    // rankShift/quantityBonus at 0: one point dispatches both cases. 'event' is a MUTABLE
    // reference on purpose (see ItemCraftedEvent::producedNothing): listeners run in registration
    // order on the SAME object, so a later listener can read what an earlier one wrote.
    void DispatchItemCrafted(ItemCraftedEvent& event);

    // Note: not the same type as the global FormTransformOutcome in AWAConfigManager.h (that one
    // holds an EditorID; this one holds the resolved form).
    struct FormTransformOutcome {
        RE::TESForm* form = nullptr;
        NumericValue weight;
    };

    struct ResolvedFormTransform {
        std::vector<FormTransformOutcome> outcomes;
        NumericValue changeQuantity;
        NumericValue removeQuantity;
        bool removeOriginal = true;

        // Resolved from FormConfig::trackCraftedGlobals. Only successfully resolved Globals are
        // stored (an unresolved EditorID is logged and skipped in ResolveFormTransforms()).
        std::vector<RE::TESGlobal*> trackCraftedGlobals;
    };

    // Resolves every [Form:EditorID] into a map FormID(original) -> ResolvedFormTransform. Call at
    // kDataLoaded, after ConfigManager::Load() and with TESDataHandler available (same window as
    // LoadSkills()/InstallPerks()), and again on a future .ini hot-reload (same role as
    // ResolveTriggers()).
    void ResolveFormTransforms();

    // [Form:EditorID] Description= by the FormID of the ORIGINAL form (ex: the dummy
    // GW_MISC_Alchemy_OilBeastBase, not the item it becomes). Returns the raw .ini text, or an
    // empty string if unset or the form doesn't exist. Populated by ResolveFormTransforms()
    // INDEPENDENTLY of outcomes: a [Form:] with only Description= (no ChangeTo=) still appears
    // here, though it never enters the outcomes map used by ApplyFormTransform. Used by
    // AlchemyMenu::BuildRecipeData to show under the item's circular icon in the craft area.
    // Returned by value: the underlying map is rebuilt by ReloadConfig() while other threads may be reading.
    std::string GetFormDescription(RE::FormID formID);

    // [Form:EditorID] GetEffectsFrom= (see FormConfig::getEffectsFrom) by the FormID of the
    // ORIGINAL form (same key as GetFormDescription). Returns the resolved RE::MagicItem* (the
    // configured Ingestible/Ingredient), or nullptr if unset or the EditorID didn't resolve to such
    // a form. Populated independently of outcomes, like GetFormDescription. Used by
    // AlchemyMenu::BuildRecipeData as a fallback to list the item's effects when the recipe's
    // created item (the dummy) isn't itself an RE::MagicItem.
    RE::MagicItem* GetFormEffectsSource(RE::FormID formID);

    // Rolls the outcome index ApplyFormTransform would pick NOW for the current chance Globals of
    // formID (the ORIGINAL form, same key as GetFormDescription/GetFormEffectsSource), WITHOUT
    // applying anything (no item swap, no inventory removal, no TrackCrafted=). Used by
    // AlchemyMenu::PrepareCraft to pin the baseline BEFORE the minigame starts (see
    // ItemCraftedEvent::fixedBaselineIndex); pass the returned index back as fixedBaselineIndex at
    // real craft time, never rolling again for the same craft. Returns -1 if formID has no [Form:]
    // with resolved ChangeTo= (no rank system, ex: monster parts) or every weight resolved to 0.
    int RollFormOutcomeIndex(RE::FormID formID);

    // Number of resolved outcomes (ChangeTo=) of formID's [Form:]; 0 if none (same case as
    // RollFormOutcomeIndex returning -1). Used with RollFormOutcomeIndex to compute minigame
    // difficulty (ex: keysequence uses it to know how many squares to show).
    std::size_t GetFormOutcomeCount(RE::FormID formID);

    // ---- Model swap ([Form:] Model=, [Model:]) ----
    // Actors whose base NPC (or race) has a [Form:] with Model= get ONE of its mesh options, picked the first time
    // their 3D loads (so it also covers spawns) and saved with the game; it never changes afterwards. The body model of
    // the actor's skin armor is replaced by that mesh while its 3D loads (hook on Character::Load3D, installed by
    // Install()). Rebuilt by ResolveFormTransforms() (kDataLoaded / ReloadConfig).

    // Mesh picked for this REFERENCE (normalized: lowercase, '\\', no "meshes\\" prefix), or empty if none was picked
    // (no swap configured, not rolled yet, or no option was eligible). Thread safe.
    std::string GetChosenModelMesh(RE::FormID refFormID);

    // Forgets every picked mesh (not config). Call on serialization Load/Revert, like the other managers.
    void ClearRuntimeState();

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    // Registers the sink on RE::ScriptEventSourceHolder. Call once at kDataLoaded, after
    // SkillManager::LoadSkills() (the handler consults already-resolved skills).
    void Install();

}