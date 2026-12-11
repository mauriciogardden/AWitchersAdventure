#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Owner of the WitcherAlchemy menu CONTENT. Unlike SkillMenu (which reads [SkillTree:] from the
// .ini), the source of truth here is entirely native: each RE::BGSConstructibleObject from the CK
// (Required Item List / Created Object / Created Object Count) describes a recipe. The
// [AlchemyMenu] BenchKeyword=/Category= settings (AWitchersAdventure.ini, see AWASettingsManager)
// filter WHICH constructible objects appear and in which category.
//
// Reload() resolves everything from scratch and runs ONCE at kDataLoaded. Unlike SkillMenu::Reload()
// it is not part of ReloadConfig(): recipes come from native forms and BenchKeyword=/Category= come
// from SettingsManager::LoadMenuSettings(), which ReloadConfig() doesn't re-run.
namespace AlchemyMenu {

    // One recipe in a category's list. formID is the CREATED ITEM's FormID (CreatedObject=), not a
    // specific BGSConstructibleObject: every COBJ whose benchKeyword matches is grouped by the item
    // it produces, so a recipe with several "ways to make it" (one COBJ each, since COBJ has no
    // native "or") appears once. See BuildRecipeData() for how the variant is chosen.
    struct RecipeSummary {
        RE::FormID formID = 0;
        std::string displayName;  // GetFullName() of the created item

        // True if at least ONE variant has all ingredients in the player's inventory right now.
        // Recomputed by RefreshAvailability(), not Reload().
        bool allIngredientsPresent = false;
    };

    // One [AlchemyMenu] Category=Name(Keyword:X) with the recipes that landed in it (alphabetical
    // by displayName). Categories keep the .ini order. If a recipe matched no Category= that has a
    // Keyword= and there's no catch-all (Category=Name without Keyword=), an extra "Uncategorized"
    // category is appended (and a warning logged).
    struct CategoryData {
        std::string displayName;
        std::vector<RecipeSummary> recipes;

        // Category's Minigame:Name setting, passed to the JS as an opaque string. Empty if unset
        // (and for "Uncategorized").
        std::string minigameName;
    };

    struct IngredientState {
        std::string displayName;

        // From IconManager::ResolveKeywordIcon(entry.obj); empty if no [Icon:Name] matched.
        std::string iconPath;

        std::uint32_t requiredCount = 0;

        // How many the player has RIGHT NOW (live inventory query, never cached).
        std::uint32_t playerHasCount = 0;
    };

    // One magic effect of a recipe's item. name/description come from the EffectSetting
    // (baseEffect); iconPath is resolved like IngredientState::iconPath. Empty if nothing matched.
    struct EffectInfo {
        std::string name;         // GetFullName() of the EffectSetting
        std::string description;  // with <mag>/<dur>/<area>/<Global=...> already substituted
        std::string iconPath;
    };

    struct RecipeData {
        RE::FormID formID = 0;
        std::string displayName;  // created item's name
        std::string iconPath;     // created item's icon

        // [Form:EditorID] Description= of the ORIGINAL form (the dummy this recipe crafts), shown
        // under the item's icon/name in the craft area. Empty if unset. Shared by all variants.
        std::string description;

        // One entry per magic effect, in the form's own order. Resolved in two steps:
        // (1) if the created item (chosen->createdItem) is itself a RE::MagicItem (normal for
        // monster parts without ChangeTo=), use its effects; (2) otherwise (dummy item, normal for
        // oils/potions) use the [Form:] GetEffectsFrom= source. Empty if neither resolves.
        std::vector<EffectInfo> effects;

        std::uint32_t createdObjectCount = 0;

        std::vector<IngredientState> ingredients;

        // Which variant (0-based, into g_recipeVariants) built this data, and how many exist.
        // variantCount == 1 means no "or", so the UI shows no variant-switch arrow.
        std::uint32_t variantIndex = 0;
        std::uint32_t variantCount = 1;

        // True if crafted at least once in this save (see HasCraftedBefore). The UI shows only
        // Craft Item (mandatory minigame) the first time, and Fast Craft as well afterwards.
        bool alreadyCrafted = false;
    };

    // Every [AlchemyMenu] Category= in .ini order (even empty ones), each with its recipes
    // sorted alphabetically.
    const std::vector<CategoryData>& GetCategories();

    // Builds the full recipe (created item name/count, ingredients with current player counts)
    // for the created item identified by formID (RecipeSummary::formID, NOT a COBJ FormID).
    // variantIndex selects the variant when several COBJ produce the same item:
    //  - -1 (default): the first variant (load order) whose ingredients the player fully has; if
    //    none, the first one anyway (so the player sees what's missing). Used when first selecting
    //    a recipe in the list.
    //  - >= 0: that variant, clamped to [0, variantCount-1]. Used when the player switches manually.
    // Returns an empty RecipeData (empty displayName) if formID matches no known recipe.
    RecipeData BuildRecipeData(RE::FormID formID, int variantIndex = -1);

    // Resolves the configured keyword/categories and scans every loaded BGSConstructibleObject.
    // Called once at kDataLoaded, after SettingsManager::LoadMenuSettings(); not part of ReloadConfig().
    void Reload();

    // Recomputes RecipeSummary::allIngredientsPresent for EVERY recipe, re-querying only the
    // player's inventory (no COBJ rescan). Called every time the menu opens
    // (AlchemyMenuUI::SendCategoriesAndSelectFirst).
    void RefreshAvailability();

    // True if recipeFormID (the CREATED item, same key as RecipeSummary::formID) was already
    // crafted in this save. Decides whether the minigame is mandatory or optional.
    bool HasCraftedBefore(RE::FormID recipeFormID);

    // Marks recipeFormID as crafted. Idempotent; persisted (see Save/Load).
    void MarkCraftedBefore(RE::FormID recipeFormID);

    // Result of PrepareCraft. baselineIndex = -1 / outcomeCount = 0 means the recipe has no rank
    // system (the created item is already final, ex: monster parts without [Form:] ChangeTo=).
    struct CraftPreparation {
        int baselineIndex = -1;
        std::uint32_t outcomeCount = 0;
    };

    // Called when the player presses "Craft Item" (never Fast Craft), BEFORE the minigame starts.
    // Rolls (once, see ObjectManager::RollFormOutcomeIndex) the baseline outcome the craft would
    // get without a minigame, and reports how many outcomes the [Form:] has, so the UI can
    // calibrate difficulty (ex: keysequence square count). Pass the returned baselineIndex back to
    // Craft() as fixedBaselineIndex so the minigame's rankShift applies on top of the SAME roll.
    // Returns an empty CraftPreparation if the recipe doesn't exist or has no rank system.
    CraftPreparation PrepareCraft(RE::FormID formID, int variantIndex);

    // Minigame FAIL penalty: removes 1 unit of ONE required ingredient (randomly picked) from the
    // player's inventory, on top of Craft()'s normal consumption -- so call it BEFORE Craft().
    // May zero that ingredient entirely (expected for monster parts, which usually need 1 each).
    // Silent no-op (logged) if the player has none of the picked ingredient or the recipe/variant
    // doesn't exist.
    void ApplyMinigameFailPenalty(RE::FormID formID, int variantIndex);

    // Performs the craft: rechecks ingredients, removes them, gives numConstructed copies of the
    // created item (usually 1), and dispatches ObjectManager::DispatchItemCrafted with
    // rankShift/quantityBonus/fixedBaselineIndex -- ApplyFormTransform (AWAObjectManager) and
    // SkillManager::OnItemCraftedForSkills handle the rest (rank swap, final quantity, XP) exactly
    // like vanilla crafting. Marks the recipe as crafted if it wasn't.
    //
    // formID/variantIndex identify the same recipe/variant BuildRecipeData(formID, variantIndex)
    // built; callers must pass the variant being DISPLAYED (never -1), so what's consumed matches
    // what the UI showed.
    //
    // fixedBaselineIndex: -1 (Fast Craft, no minigame) rolls normally; >= 0 (Craft Item) reuses
    // the roll from PrepareCraft (see ObjectManager::ItemCraftedEvent::fixedBaselineIndex).
    //
    // Returns false (logging why) if the recipe/variant doesn't exist or the ingredients no longer
    // match (rare race between UI and real inventory).
    bool Craft(RE::FormID formID, int variantIndex, int rankShift, int quantityBonus, int fixedBaselineIndex = -1);

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void ClearRuntimeState();

}
