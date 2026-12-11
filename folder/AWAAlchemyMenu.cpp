#include "AWAAlchemyMenu.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <random>
#include <regex>
#include <sstream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAFormUtils.h"
#include "AWAIconManager.h"
#include "AWAObjectManager.h"
#include "AWASerializationUtils.h"
#include "AWASettingsManager.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    std::vector<AlchemyMenu::CategoryData> g_categories;

    // Resolved once (see Reload()'s comment in the .h). Stays nullptr if BenchKeyword= never resolved (not
    // configured, or the EditorID doesn't exist in any loaded plugin).
    RE::BGSKeyword* g_resolvedBenchKeyword = nullptr;

    // Only for ApplyMinigameFailPenalty (picks WHICH required ingredient loses 1 unit); separate from the RNG in
    // ApplyFormTransform (ObjectManager.cpp), which is a different concern.
    std::mt19937 g_failPenaltyRng{std::random_device{}()};

    // "10" if the magnitude is essentially a whole number (most Ingredient/Ingestible magic effects), "10.5"
    // (1 decimal) otherwise: the same informal rule the vanilla UI uses for the <mag> token in effect descriptions.
    std::string FormatEffectNumber(float value) {
        if (std::abs(value - std::round(value)) < 0.01f) {
            return std::to_string(static_cast<int>(std::round(value)));
        }

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(1) << value;
        return oss.str();
    }

    // <Global=Name> or <Global=Name*Factor>/<Global=Name/Factor>: this mod's OWN convention (not native to the
    // game) for embedding a Global's value in a magic effect's description, written in the MGEF's Description=
    // field in the CK. Same convention Trigger Function:UpdateDescription uses, but resolved on the spot here,
    // without needing a Trigger to have run, so it works for ANY magic effect with the token (useful because
    // AlchemyMenu shows Ingredient/Ingestible effects that never needed a Trigger). The whole token (angle
    // brackets included) becomes just the formatted number (FormatEffectNumber), like <mag>/<dur>/<area> below:
    // the brackets are the game's native bold markup and make no sense in our plain-text UI.
    std::string ResolveGlobalTokens(std::string_view text) {
        static const std::regex pattern(R"(<Global=([A-Za-z0-9_]+)(?:([*/])([0-9]*\.?[0-9]+))?>)");

        std::string source(text);
        std::string result;
        result.reserve(source.size());

        auto begin = source.cbegin();
        std::smatch match;

        while (std::regex_search(begin, source.cend(), match, pattern)) {
            result.append(begin, begin + match.position(0));

            std::string editorID = match[1].str();
            float value = 0.0f;

            if (auto* global = FormUtils::LookupRef<RE::TESGlobal>(editorID)) {
                value = global->value;

                if (match[2].matched && match[3].matched) {
                    float factor = std::stof(match[3].str());

                    if (match[2].str() == "*") {
                        value *= factor;
                    } else if (factor != 0.0f) {
                        value /= factor;
                    }
                }
            } else {
                logger::warn("AlchemyMenu: <Global={}> in effect description could not be resolved", editorID);
            }

            result += FormatEffectNumber(value);

            begin += match.position(0) + match.length(0);
        }

        result.append(begin, source.cend());

        return result;
    }

    // Magic effect descriptions (EffectSetting::magicItemDescription, see BuildEffectDescriptions) are a TEMPLATE
    // with literal <mag>/<dur>/<area> tokens that the vanilla UI replaces with the effect's REAL magnitude/
    // duration/area on that specific item when displaying: ex "Deals <mag> points of health damage" with
    // magnitude=10 becomes "Deals 10 points of health damage". An effect without magnitude (ex: "Paralyzes
    // target") has no <mag> in its template, so the replacement is a no-op. Also resolves <Global=...> (see
    // ResolveGlobalTokens). magicItemDescription is a raw BSFixedString (DNAM field, confirmed in
    // EffectSetting.h): there's no GetDescription(), only .c_str().
    std::string FormatEffectDescription(std::string_view rawDescription, float magnitude, std::uint32_t area,
                                        std::uint32_t duration) {
        std::string result = ResolveGlobalTokens(rawDescription);

        auto replaceToken = [&](std::string_view token, const std::string& replacement) {
            std::size_t pos;
            while ((pos = result.find(token)) != std::string::npos) {
                result.replace(pos, token.size(), replacement);
            }
        };

        replaceToken("<mag>", FormatEffectNumber(magnitude));
        replaceToken("<dur>", std::to_string(duration));
        replaceToken("<area>", std::to_string(area));

        return result;
    }

    // Lists the effects (name + keyword icon + description with tokens already substituted, see
    // FormatEffectDescription) of an item, in the form's own order (item->effects). There's no "effect not yet
    // discovered by the player" filter (unlike the vanilla raw-Ingredient tooltip): this is always a RECIPE for
    // something already craftable, so showing everything was more useful than replicating that discovery
    // mechanism. Effects without a baseEffect or with an empty description are skipped silently. A null item
    // (no source resolved) returns an empty list. iconPath comes from IconManager::ResolveKeywordIcon(effect->
    // baseEffect): the same [Icon:Name]/Keyword= resolution IngredientState::iconPath uses, but on the
    // EffectSetting (which carries the effect's CK Keywords=) instead of the item. Empty if no [Icon:] matched.
    std::vector<AlchemyMenu::EffectInfo> BuildEffectDescriptions(RE::MagicItem* item) {
        std::vector<AlchemyMenu::EffectInfo> result;

        if (!item) {
            return result;
        }

        for (auto* effect : item->effects) {
            if (!effect || !effect->baseEffect) {
                continue;
            }

            std::string_view rawDescription = effect->baseEffect->magicItemDescription.c_str();

            if (rawDescription.empty()) {
                continue;
            }

            AlchemyMenu::EffectInfo info;
            info.name = effect->baseEffect->GetFullName();
            info.description = FormatEffectDescription(rawDescription, effect->effectItem.magnitude,
                                                       effect->effectItem.area, effect->effectItem.duration);
            info.iconPath = IconManager::ResolveKeywordIcon(effect->baseEffect);

            result.push_back(std::move(info));
        }

        return result;
    }

    // Created item FormID -> every BGSConstructibleObject that produces it, in load order: covers a recipe with
    // more than one "variant" (ex: Dissolved Blood accepting Litengair OR Ostalik Blood, each "or" being a
    // separate COBJ in the CK). A key only exists after its first variant was found in Reload().
    std::unordered_map<RE::FormID, std::vector<RE::BGSConstructibleObject*>> g_recipeVariants;

    // Created item FormID (same key as RecipeSummary::formID) -> "crafted at least once in this save". Persisted
    // via Save/Load below (same pattern as SkillManager) and populated by Craft() through MarkCraftedBefore().
    // Guarded by craftedMutex: Craft/Save/Load can run on different threads.
    std::unordered_set<RE::FormID> g_craftedRecipes;
    std::mutex craftedMutex;

    // One [AlchemyMenu] Category= already resolved to its native Keyword. keyword == nullptr means "catch-all"
    // (Category=Name without Keyword=), at most one in the list (see Reload()).
    struct ResolvedCategory {
        std::string displayName;
        RE::BGSKeyword* keyword = nullptr;
        std::string minigameName;
    };

    // How many of 'item' the player has right now: GetInventory() filtered by the form itself. Returns 0 if item
    // is null or the player has none.
    std::uint32_t GetPlayerInventoryCount(RE::PlayerCharacter* player, RE::TESBoundObject* item) {
        if (!player || !item) {
            return 0;
        }

        auto inventory = player->GetInventory([item](RE::TESBoundObject& obj) { return &obj == item; });

        auto it = inventory.find(item);

        if (it == inventory.end()) {
            return 0;
        }

        return static_cast<std::uint32_t>(std::max(0, it->second.first));
    }

    // True if the player has, RIGHT NOW, the required count of EVERY ingredient of this specific variant. Used by
    // BuildRecipeData() to pick which variant to show when a recipe has more than one (see g_recipeVariants).
    bool HasAllIngredients(RE::BGSConstructibleObject* cobj, RE::PlayerCharacter* player) {
        bool satisfied = true;

        cobj->requiredItems.ForEachContainerObject([&](RE::ContainerObject& entry) {
            if (entry.obj && entry.count > 0 &&
                GetPlayerInventoryCount(player, entry.obj) < static_cast<std::uint32_t>(entry.count)) {
                satisfied = false;
                return RE::BSContainer::ForEachResult::kStop;
            }

            return RE::BSContainer::ForEachResult::kContinue;
        });

        return satisfied;
    }
}

const std::vector<AlchemyMenu::CategoryData>& AlchemyMenu::GetCategories() { return g_categories; }

void AlchemyMenu::Reload() {
    g_categories.clear();
    g_recipeVariants.clear();

    if (!g_resolvedBenchKeyword) {
        const auto& editorID = SettingsManager::GetAlchemyMenuBenchKeyword();

        if (editorID.empty()) {
            ConfigLog::Get()->warn("AlchemyMenu: no BenchKeyword= configured in [AlchemyMenu], nothing to list");
            return;
        }

        g_resolvedBenchKeyword = FormUtils::LookupRef<RE::BGSKeyword>(editorID);

        if (!g_resolvedBenchKeyword) {
            ConfigLog::Get()->warn("AlchemyMenu: BenchKeyword '{}' could not be resolved", editorID);
            return;
        }
    }

    // Resolve every configured Category= ONCE per Reload() (not per COBJ). Only one catch-all (empty Keyword) is
    // accepted; the second is ignored with a warning.
    std::vector<ResolvedCategory> resolvedCategories;
    bool catchAllSeen = false;

    for (const auto& category : SettingsManager::GetAlchemyMenuCategories()) {
        ResolvedCategory resolved;
        resolved.displayName = category.displayName;
        resolved.minigameName = category.minigameName;

        if (category.keywordEditorID.empty()) {
            if (catchAllSeen) {
                ConfigLog::Get()->warn(
                    "AlchemyMenu: more than one catch-all Category= (without Keyword=) declared, ignoring '{}'",
                    category.displayName);
                continue;
            }

            catchAllSeen = true;
        } else {
            resolved.keyword = FormUtils::LookupRef<RE::BGSKeyword>(category.keywordEditorID);

            if (!resolved.keyword) {
                ConfigLog::Get()->warn("AlchemyMenu: Category '{}' Keyword '{}' could not be resolved",
                                       category.displayName, category.keywordEditorID);
                continue;
            }
        }

        resolvedCategories.push_back(resolved);
    }

    // Create every configured category up front (even empty), so its header still shows in the UI before any
    // recipe fits, and the final order matches the .ini order.
    for (const auto& resolved : resolvedCategories) {
        g_categories.push_back({resolved.displayName, {}, resolved.minigameName});
    }

    auto* dataHandler = RE::TESDataHandler::GetSingleton();

    if (!dataHandler) {
        return;
    }

    bool anyUncategorized = false;
    std::size_t recipeCount = 0;

    for (auto* cobj : dataHandler->GetFormArray<RE::BGSConstructibleObject>()) {
        if (!cobj || cobj->benchKeyword != g_resolvedBenchKeyword || !cobj->createdItem) {
            continue;
        }

        RE::FormID createdFormID = cobj->createdItem->GetFormID();
        auto& variants = g_recipeVariants[createdFormID];
        variants.push_back(cobj);

        // A variant already existed for this same created item: just accumulate here; the list/category entry was
        // created the first time this item appeared (below), so it isn't duplicated.
        if (variants.size() > 1) {
            continue;
        }

        RecipeSummary summary;
        summary.formID = createdFormID;
        summary.displayName = FormUtils::GetNativeName(cobj->createdItem);

        recipeCount++;

        // The first Category= with a Keyword= matching the created item takes the recipe (.ini order); it only
        // falls to the catch-all (if any) when NONE with a Keyword= matched.
        int targetIndex = -1;

        for (std::size_t i = 0; i < resolvedCategories.size(); i++) {
            if (resolvedCategories[i].keyword &&
                FormUtils::FormHasKeyword(cobj->createdItem, resolvedCategories[i].keyword)) {
                targetIndex = static_cast<int>(i);
                break;
            }
        }

        if (targetIndex < 0) {
            for (std::size_t i = 0; i < resolvedCategories.size(); i++) {
                if (!resolvedCategories[i].keyword) {
                    targetIndex = static_cast<int>(i);
                    break;
                }
            }
        }

        if (targetIndex >= 0) {
            g_categories[static_cast<std::size_t>(targetIndex)].recipes.push_back(summary);
        } else {
            if (!anyUncategorized) {
                g_categories.push_back({"Uncategorized", {}, ""});
                anyUncategorized = true;
            }

            ConfigLog::Get()->warn("AlchemyMenu: recipe '{}' didn't match any Category= and no catch-all is configured",
                                   summary.displayName);

            g_categories.back().recipes.push_back(summary);
        }
    }

    // Alphabetical order INSIDE each category: the categories themselves keep the .ini (Category=) order, only
    // the items within each are reordered.
    for (auto& category : g_categories) {
        std::sort(category.recipes.begin(), category.recipes.end(),
                  [](const RecipeSummary& a, const RecipeSummary& b) { return a.displayName < b.displayName; });
    }

    logger::info("AlchemyMenu: {} recipe(s) across {} categor{}", recipeCount, g_categories.size(),
                 g_categories.size() == 1 ? "y" : "ies");
}

void AlchemyMenu::RefreshAvailability() {
    auto* player = RE::PlayerCharacter::GetSingleton();

    for (auto& category : g_categories) {
        for (auto& recipe : category.recipes) {
            recipe.allIngredientsPresent = false;

            auto it = g_recipeVariants.find(recipe.formID);

            if (it == g_recipeVariants.end()) {
                continue;
            }

            for (auto* variant : it->second) {
                if (HasAllIngredients(variant, player)) {
                    recipe.allIngredientsPresent = true;
                    break;
                }
            }
        }
    }
}

AlchemyMenu::RecipeData AlchemyMenu::BuildRecipeData(RE::FormID formID, int variantIndex) {
    RecipeData data;

    auto it = g_recipeVariants.find(formID);

    if (it == g_recipeVariants.end() || it->second.empty()) {
        return data;
    }

    auto& variants = it->second;
    auto* player = RE::PlayerCharacter::GetSingleton();

    std::size_t chosenIndex = 0;

    if (variantIndex >= 0) {
        // Manual switch (UI arrow): clamp instead of wrapping; wrapping is up to whoever sends the index
        // (script.js), this is just a safety net.
        chosenIndex = static_cast<std::size_t>(std::clamp(variantIndex, 0, static_cast<int>(variants.size()) - 1));
    } else {
        // Automatic: the first variant (COBJ load order) whose ingredients the player has ALL of: resolves the "or"
        // between different COBJs producing the same item without duplicating the recipe in the list (see
        // g_recipeVariants). If none is complete, stays on the first (index 0) so the player sees what's missing.
        for (std::size_t i = 0; i < variants.size(); i++) {
            if (HasAllIngredients(variants[i], player)) {
                chosenIndex = i;
                break;
            }
        }
    }

    RE::BGSConstructibleObject* chosen = variants[chosenIndex];

    data.formID = formID;
    data.displayName = FormUtils::GetNativeName(chosen->createdItem);
    data.iconPath = IconManager::ResolveKeywordIcon(chosen->createdItem);
    data.description = ObjectManager::GetFormDescription(formID);

    RE::MagicItem* effectsSource = chosen->createdItem ? chosen->createdItem->As<RE::MagicItem>() : nullptr;

    if (!effectsSource) {
        effectsSource = ObjectManager::GetFormEffectsSource(formID);
    }

    data.effects = BuildEffectDescriptions(effectsSource);

    data.createdObjectCount = chosen->data.numConstructed > 0 ? chosen->data.numConstructed : 1;
    data.variantIndex = static_cast<std::uint32_t>(chosenIndex);
    data.variantCount = static_cast<std::uint32_t>(variants.size());
    data.alreadyCrafted = HasCraftedBefore(formID);

    chosen->requiredItems.ForEachContainerObject([&](RE::ContainerObject& entry) {
        if (entry.obj && entry.count > 0) {
            IngredientState ingredient;

            ingredient.displayName = FormUtils::GetNativeName(entry.obj);
            ingredient.iconPath = IconManager::ResolveKeywordIcon(entry.obj);
            ingredient.requiredCount = static_cast<std::uint32_t>(entry.count);
            ingredient.playerHasCount = GetPlayerInventoryCount(player, entry.obj);

            data.ingredients.push_back(std::move(ingredient));
        }

        return RE::BSContainer::ForEachResult::kContinue;
    });

    return data;
}

bool AlchemyMenu::HasCraftedBefore(RE::FormID recipeFormID) {
    std::lock_guard lock(craftedMutex);

    return g_craftedRecipes.contains(recipeFormID);
}

void AlchemyMenu::MarkCraftedBefore(RE::FormID recipeFormID) {
    std::lock_guard lock(craftedMutex);

    g_craftedRecipes.insert(recipeFormID);
}

void AlchemyMenu::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("AlchemyMenu: failed to open save record");
        return;
    }

    std::lock_guard lock(craftedMutex);

    auto count = static_cast<std::uint32_t>(g_craftedRecipes.size());

    SerializationUtils::Write(serialization, count);

    for (auto formID : g_craftedRecipes) {
        SerializationUtils::Write(serialization, formID);
    }

    logger::info("AlchemyMenu: saved {} crafted recipe(s)", count);
}

void AlchemyMenu::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(craftedMutex);

    std::uint32_t count = 0;

    if (!SerializationUtils::Read(serialization, count)) {
        return;
    }

    for (std::uint32_t i = 0; i < count; i++) {
        RE::FormID formID = 0;

        if (!SerializationUtils::Read(serialization, formID)) {
            break;
        }

        g_craftedRecipes.insert(formID);
    }

    logger::info("AlchemyMenu: loaded {} crafted recipe(s)", g_craftedRecipes.size());
}

void AlchemyMenu::ClearRuntimeState() {
    std::lock_guard lock(craftedMutex);

    g_craftedRecipes.clear();
}

AlchemyMenu::CraftPreparation AlchemyMenu::PrepareCraft(RE::FormID formID, int variantIndex) {
    CraftPreparation prep;

    auto it = g_recipeVariants.find(formID);

    if (it == g_recipeVariants.end() || it->second.empty()) {
        logger::error("AlchemyMenu::PrepareCraft: unknown recipe {:08X}", formID);
        return prep;
    }

    auto& variants = it->second;
    std::size_t index = static_cast<std::size_t>(std::clamp(variantIndex, 0, static_cast<int>(variants.size()) - 1));

    RE::BGSConstructibleObject* cobj = variants[index];

    if (!cobj->createdItem) {
        return prep;
    }

    RE::FormID createdFormID = cobj->createdItem->GetFormID();

    prep.baselineIndex = ObjectManager::RollFormOutcomeIndex(createdFormID);
    prep.outcomeCount = static_cast<std::uint32_t>(ObjectManager::GetFormOutcomeCount(createdFormID));

    return prep;
}

void AlchemyMenu::ApplyMinigameFailPenalty(RE::FormID formID, int variantIndex) {
    auto it = g_recipeVariants.find(formID);

    if (it == g_recipeVariants.end() || it->second.empty()) {
        logger::error("AlchemyMenu::ApplyMinigameFailPenalty: unknown recipe {:08X}", formID);
        return;
    }

    auto& variants = it->second;
    std::size_t index = static_cast<std::size_t>(std::clamp(variantIndex, 0, static_cast<int>(variants.size()) - 1));

    RE::BGSConstructibleObject* cobj = variants[index];
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return;
    }

    std::vector<RE::TESBoundObject*> requiredItems;

    cobj->requiredItems.ForEachContainerObject([&](RE::ContainerObject& entry) {
        if (entry.obj && entry.count > 0) {
            requiredItems.push_back(entry.obj);
        }

        return RE::BSContainer::ForEachResult::kContinue;
    });

    if (requiredItems.empty()) {
        return;
    }

    std::uniform_int_distribution<std::size_t> pick(0, requiredItems.size() - 1);
    auto* penalized = requiredItems[pick(g_failPenaltyRng)];

    if (GetPlayerInventoryCount(player, penalized) == 0) {
        logger::info("AlchemyMenu::ApplyMinigameFailPenalty: recipe {:08X} -- player has no '{}' to lose, skipping",
                     formID, FormUtils::GetNativeName(penalized));
        return;
    }

    player->RemoveItem(penalized, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);

    logger::info("AlchemyMenu::ApplyMinigameFailPenalty: recipe {:08X} -- lost 1x '{}'", formID,
                 FormUtils::GetNativeName(penalized));
}

bool AlchemyMenu::Craft(RE::FormID formID, int variantIndex, int rankShift, int quantityBonus, int fixedBaselineIndex) {
    auto it = g_recipeVariants.find(formID);

    if (it == g_recipeVariants.end() || it->second.empty()) {
        logger::error("AlchemyMenu::Craft: unknown recipe {:08X}", formID);
        return false;
    }

    auto& variants = it->second;
    std::size_t index = static_cast<std::size_t>(std::clamp(variantIndex, 0, static_cast<int>(variants.size()) - 1));

    RE::BGSConstructibleObject* cobj = variants[index];
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!cobj->createdItem || !player) {
        logger::error("AlchemyMenu::Craft: recipe {:08X} missing createdItem or no player", formID);
        return false;
    }

    // Defense: the JS should already have locked the craft button without enough ingredients, but the inventory
    // may have changed between the last loadRecipeData and now (ex: another system consuming the same item
    // during the minigame).
    if (!HasAllIngredients(cobj, player)) {
        logger::warn("AlchemyMenu::Craft: missing ingredients for recipe {:08X}, aborting", formID);
        return false;
    }

    cobj->requiredItems.ForEachContainerObject([&](RE::ContainerObject& entry) {
        if (entry.obj && entry.count > 0) {
            player->RemoveItem(entry.obj, entry.count, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
        }

        return RE::BSContainer::ForEachResult::kContinue;
    });

    auto* createdBound = cobj->createdItem->As<RE::TESBoundObject>();
    auto createdCount = cobj->data.numConstructed > 0 ? cobj->data.numConstructed : 1;

    if (createdBound) {
        player->AddObjectToContainer(createdBound, nullptr, createdCount, nullptr);
    }

    // Same path vanilla crafting already used (see AWAObjectManager): ApplyFormTransform swaps the dummy for the
    // right rank (with the ingredient minigame's shift) and gives the final quantity (with the fire minigame's
    // bonus); SkillManager::OnItemCraftedForSkills gives XP as usual. Neither knows this didn't come from the
    // native event.
    ObjectManager::ItemCraftedEvent event;
    event.craftedItem = cobj->createdItem;
    event.rankShift = rankShift;
    event.quantityBonus = quantityBonus;
    event.fixedBaselineIndex = fixedBaselineIndex;

    ObjectManager::DispatchItemCrafted(event);

    MarkCraftedBefore(formID);

    logger::info(
        "AlchemyMenu::Craft: crafted recipe {:08X} (variant {}, rankShift {}, quantityBonus {}, fixedBaselineIndex {})",
        formID, index, rankShift, quantityBonus, fixedBaselineIndex);

    return true;
}