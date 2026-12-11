#include "AWAObjectManager.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <optional>
#include <random>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAEcosystemManager.h"
#include "AWAFormUtils.h"
#include "AWASkillManager.h"
#include "AWATriggerManager.h"
#include "RE/I/ItemCrafted.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    // Filled during startup, read-only afterwards (no lock needed).
    std::vector<ObjectManager::ItemCraftedListener> itemCraftedListeners;

    // Guards the three resolved maps below: ResolveFormTransforms() rebuilds them (kDataLoaded and ReloadConfig())
    // while crafting and AlchemyMenu read them from other threads.
    std::shared_mutex transformsMutex;

    std::unordered_map<RE::FormID, ObjectManager::ResolvedFormTransform> formTransforms;
    std::unordered_map<RE::FormID, std::string> formDescriptions;
    std::unordered_map<RE::FormID, RE::MagicItem*> formEffectsSources;

    // The RNG is shared and stateful, so it has its own lock (it can't run under the shared transformsMutex).
    std::mutex rngMutex;
    std::mt19937 formTransformRng{std::random_device{}()};

    // The roll itself (by the current weights of the chance Globals), split from the rest of ApplyFormTransform so
    // RollFormOutcomeIndex (below) can call it alone. Same fallback as always (last outcome) if every weight resolves
    // to 0. Call with transformsMutex held (at least shared).
    std::size_t PickWeightedOutcomeIndex(const ObjectManager::ResolvedFormTransform& transform) {
        float totalWeight = 0.0f;

        for (auto& outcome : transform.outcomes) {
            totalWeight += std::max(0.0f, ConfigUtils::GetNumericValue(outcome.weight));
        }

        if (totalWeight <= 0.0f) {
            return transform.outcomes.size() - 1;
        }

        float pick = 0.0f;

        {
            std::lock_guard lock(rngMutex);

            std::uniform_real_distribution<float> roll(0.0f, totalWeight);
            pick = roll(formTransformRng);
        }

        std::size_t index = transform.outcomes.size() - 1;
        float accumulated = 0.0f;

        for (std::size_t i = 0; i < transform.outcomes.size(); i++) {
            accumulated += std::max(0.0f, ConfigUtils::GetNumericValue(transform.outcomes[i].weight));

            if (pick <= accumulated) {
                index = i;
                break;
            }
        }

        return index;
    }

    void ApplyFormTransform(ObjectManager::ItemCraftedEvent& event) {
        if (!event.craftedItem) {
            return;
        }

        std::shared_lock lock(transformsMutex);

        auto it = formTransforms.find(event.craftedItem->GetFormID());
        if (it == formTransforms.end()) {
            // No [Form:] with a resolved ChangeTo= for this item (ex: monster parts, which are already the final
            // item, with no rank to shift). The minigame's QUANTITY BONUS (PERFECT on a recipe with no rank system =
            // 1 free extra item, see AlchemyMenu::Craft) still applies directly on the created item itself, since
            // there's no "swapped outcome" to apply it to.
            if (event.quantityBonus != 0) {
                auto* bound = event.craftedItem->As<RE::TESBoundObject>();
                auto* player = RE::PlayerCharacter::GetSingleton();

                if (bound && player) {
                    if (event.quantityBonus > 0) {
                        player->AddObjectToContainer(bound, nullptr, event.quantityBonus, nullptr);
                        logger::info(
                            "ApplyFormTransform: {:08X} has no [Form:] transform -- granted quantityBonus {} "
                            "directly",
                            event.craftedItem->GetFormID(), event.quantityBonus);
                    } else {
                        player->RemoveItem(bound, -event.quantityBonus, RE::ITEM_REMOVE_REASON::kRemove, nullptr,
                                           nullptr);
                        logger::info(
                            "ApplyFormTransform: {:08X} has no [Form:] transform -- removed {} directly "
                            "(quantityBonus penalty)",
                            event.craftedItem->GetFormID(), -event.quantityBonus);
                    }
                }
            }

            logger::debug("ApplyFormTransform: no [Form:] for item {:08X} ({} transform(s) resolved total)",
                          event.craftedItem->GetFormID(), formTransforms.size());
            return;
        }

        auto& transform = it->second;

        if (transform.outcomes.empty()) {
            logger::warn("ApplyFormTransform: item {:08X} has no resolved ChangeTo outcome",
                         event.craftedItem->GetFormID());
            return;
        }

        // event.fixedBaselineIndex (see ItemCraftedEvent in AWAObjectManager.h) skips the roll and uses an index
        // already decided earlier: AlchemyMenu does this when the minigame needs the baseline BEFORE it starts (to
        // calibrate difficulty) and then applies the rankShift on top of the SAME roll, never a new one. -1 (default,
        // vanilla crafting and Fast Craft) rolls normally.
        std::size_t baselineIndex;

        if (event.fixedBaselineIndex >= 0) {
            baselineIndex = std::clamp(static_cast<std::size_t>(event.fixedBaselineIndex), std::size_t{0},
                                       transform.outcomes.size() - 1);
        } else {
            baselineIndex = PickWeightedOutcomeIndex(transform);
        }

        // event.rankShift moves the index (see ItemCraftedEvent): 0 for normal vanilla crafting and Fast Craft, +-1
        // when the AlchemyMenu minigame ended with PERFECT/FAIL.
        int shiftedIndex = std::clamp(static_cast<int>(baselineIndex) + event.rankShift, 0,
                                      static_cast<int>(transform.outcomes.size()) - 1);

        RE::TESForm* chosen = transform.outcomes[static_cast<std::size_t>(shiftedIndex)].form;

        auto* chosenBound = chosen ? chosen->As<RE::TESBoundObject>() : nullptr;
        auto* originalBound = event.craftedItem->As<RE::TESBoundObject>();
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!chosenBound || !originalBound || !player) {
            logger::warn("ApplyFormTransform: item {:08X} -- chosen/original not a TESBoundObject, or no player",
                         event.craftedItem->GetFormID());
            return;
        }

        auto quantity =
            static_cast<std::int32_t>(ConfigUtils::GetNumericValue(transform.changeQuantity)) + event.quantityBonus;

        if (transform.removeOriginal) {
            auto removeQty = static_cast<std::int32_t>(ConfigUtils::GetNumericValue(transform.removeQuantity));
            if (removeQty > 0) {
                player->RemoveItem(originalBound, removeQty, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            }
        }

        if (quantity <= 0) {
            // The craft gave nothing (a rank with ChangeQuantity=0, or a quantityBonus penalty), but the crafted
            // original is still removed above, so the dummy doesn't stay in the inventory.
            event.producedNothing = true;

            logger::info("ApplyFormTransform: {:08X} -> nothing (quantity {}, baseline index {}, rankShift {})",
                         event.craftedItem->GetFormID(), quantity, baselineIndex, event.rankShift);
            return;
        }

        player->AddObjectToContainer(chosenBound, nullptr, quantity, nullptr);

        for (auto* global : transform.trackCraftedGlobals) {
            global->value += static_cast<float>(quantity);
        }

        logger::info("ApplyFormTransform: {:08X} -> {:08X} x{} (baseline index {}, rankShift {})",
                     event.craftedItem->GetFormID(), chosen->GetFormID(), quantity, baselineIndex, event.rankShift);
    }

    // =================================================================
    //  MODEL SWAP ([Form:] Model=)
    // =================================================================
    // [Form:Actor-or-Race] Model= lists mesh options for the ACTORS of that base (or race). A token is a [Model:Name]
    // (mesh + conditions) or an inline "Mesh:path" (no conditions); a token that appears N times has weight N. The pick
    // happens once per reference, the first time its 3D loads (covers spawns), and is saved with the game. The swap
    // itself replaces the skin armor addon's body model path only while that actor's Load3D runs.

    struct ModelOption {
        std::string label;
        std::string mesh;                         // normalized
        TriggerManager::ActorFilter filter;       // null = unconditional
        std::vector<RE::BGSLocation*> locations;  // empty = anywhere
        std::vector<std::string> holds;           // empty = anywhere
        int weight = 1;
    };

    struct ModelSwapDef {
        std::vector<ModelOption> options;
    };

    struct SwapPlan {
        std::string mesh;                 // picked ("" = decided: no swap)
        std::vector<std::string> family;  // every option's mesh, to find the addon that holds the body
    };

    std::shared_mutex modelSwapMutex;                         // guards modelSwaps (rebuilt by ResolveFormTransforms)
    std::unordered_map<RE::FormID, ModelSwapDef> modelSwaps;  // keyed by the NPC or Race FormID

    std::mutex chosenMutex;
    std::unordered_map<RE::FormID, std::string> chosenModels;  // ref FormID -> picked mesh ("" = decided: no swap)

    std::mutex swapLoadMutex;  // one swapped Load3D at a time: the addon's model path is shared data

    std::string LowerCopy(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

        return s;
    }

    // lowercase, '/' -> '\', no leading "meshes\" (same normalization the Mesh: trigger condition uses)
    std::string NormalizeMeshPath(std::string path) {
        ConfigUtils::Trim(path);
        path = LowerCopy(std::move(path));
        std::replace(path.begin(), path.end(), '/', '\\');

        constexpr std::string_view prefix = "meshes\\";

        if (path.rfind(prefix, 0) == 0) {
            path.erase(0, prefix.size());
        }

        return path;
    }

    // The actor's skin armor: its own NPC skin, else its race's.
    RE::TESObjectARMO* SkinArmorOf(RE::Actor* actor) {
        if (auto* base = actor->GetActorBase(); base && base->skin) {
            return base->skin;
        }

        if (auto* race = actor->GetRace()) {
            return race->skin;
        }

        return nullptr;
    }

    // The actor is in ANY of these locations, or in a child of one.
    // VERIFY (CLib fork): Actor::GetCurrentLocation, BGSLocation::parentLoc.
    bool InAnyLocation(RE::Actor* actor, const std::vector<RE::BGSLocation*>& locations) {
        if (locations.empty()) {
            return true;
        }

        auto* location = actor->GetCurrentLocation();

        for (int depth = 0; location && depth < 16; ++depth) {
            if (std::find(locations.begin(), locations.end(), location) != locations.end()) {
                return true;
            }

            location = location->parentLoc;
        }

        return false;
    }

    // Weighted pick among the options whose conditions pass NOW. "" = none eligible.
    std::string RollModel(RE::Actor* actor, const ModelSwapDef& def) {
        std::vector<const ModelOption*> eligible;
        int totalWeight = 0;

        for (const auto& option : def.options) {
            if (!TriggerManager::ActorMatchesFilter(actor, option.filter) || !InAnyLocation(actor, option.locations) ||
                (!option.holds.empty() && !EcosystemManager::IsInAnyHold(actor, option.holds))) {
                continue;
            }

            eligible.push_back(&option);
            totalWeight += option.weight;
        }

        if (eligible.empty() || totalWeight <= 0) {
            return {};
        }

        int pick = 0;

        {
            std::lock_guard lock(rngMutex);

            std::uniform_int_distribution<int> roll(0, totalWeight - 1);
            pick = roll(formTransformRng);
        }

        for (const auto* option : eligible) {
            if (pick < option->weight) {
                return option->mesh;
            }

            pick -= option->weight;
        }

        return eligible.back()->mesh;
    }

    // Finds this actor's swap definition (by base NPC, else by race), picks once per reference and remembers it.
    std::optional<SwapPlan> PlanFor(RE::Actor* actor) {
        ModelSwapDef def;

        {
            std::shared_lock lock(modelSwapMutex);

            if (modelSwaps.empty()) {
                return std::nullopt;
            }

            auto* base = actor->GetActorBase();
            auto it = base ? modelSwaps.find(base->GetFormID()) : modelSwaps.end();

            if (it == modelSwaps.end()) {
                auto* race = actor->GetRace();

                it = race ? modelSwaps.find(race->GetFormID()) : modelSwaps.end();
            }

            if (it == modelSwaps.end()) {
                return std::nullopt;
            }

            def = it->second;  // copied: the map can be rebuilt by ReloadConfig() while we work
        }

        SwapPlan plan;

        for (const auto& option : def.options) {
            plan.family.push_back(option.mesh);
        }

        {
            std::lock_guard lock(chosenMutex);

            if (auto it = chosenModels.find(actor->GetFormID()); it != chosenModels.end()) {
                plan.mesh = it->second;
                return plan;
            }
        }

        // not decided yet: roll OUTSIDE chosenMutex (the conditions call into other managers)
        const std::string rolled = RollModel(actor, def);

        {
            std::lock_guard lock(chosenMutex);

            // if another thread decided in the meantime, its pick stands
            auto [it, inserted] = chosenModels.emplace(actor->GetFormID(), rolled);

            plan.mesh = it->second;

            if (inserted) {
                logger::info("ModelSwap: {:08X} ({}) picked '{}'", actor->GetFormID(), actor->GetName(),
                             rolled.empty() ? "<none eligible>" : rolled);
            }
        }

        return plan;
    }

    // The TESModel that holds the body mesh: the skin addon whose path is one of the options (the default skin mesh
    // must be listed in Model=), else the only addon that has a model at all. VERIFY (CLib fork): TESNPC::GetSex,
    // TESObjectARMO::armorAddons, TESObjectARMA::bipedModels, TESModel::GetModel.
    RE::TESModel* FindBodyModel(RE::Actor* actor, const std::vector<std::string>& family) {
        auto* skin = SkinArmorOf(actor);

        if (!skin) {
            return nullptr;
        }

        auto* base = actor->GetActorBase();
        const auto sex = static_cast<std::size_t>(base ? base->GetSex() : RE::SEX::kMale);

        RE::TESModel* onlyModel = nullptr;
        int withModel = 0;

        for (auto* addon : skin->armorAddons) {
            if (!addon) {
                continue;
            }

            RE::TESModel* model = &addon->bipedModels[sex];
            const char* raw = model->GetModel();

            if (!raw || !*raw) {
                continue;
            }

            ++withModel;
            onlyModel = model;

            if (std::find(family.begin(), family.end(), NormalizeMeshPath(raw)) != family.end()) {
                return model;
            }
        }

        return withModel == 1 ? onlyModel : nullptr;
    }

    // Hook on Character::Load3D (vfunc 0x6A, same slot NifManager hooks: the two chain). VERIFY: index for your game
    // version.
    struct CharacterLoad3DHook {
        static RE::NiAVObject* Thunk(RE::Character* self, bool backgroundLoading) {
            std::optional<SwapPlan> plan;

            if (self && !self->IsPlayerRef()) {
                plan = PlanFor(self);
            }

            if (!plan || plan->mesh.empty()) {
                return _orig(self, backgroundLoading);
            }

            RE::TESModel* target = FindBodyModel(self, plan->family);

            if (!target) {
                logger::warn("ModelSwap: {:08X} -- no skin addon found to swap, mesh '{}' not applied",
                             self->GetFormID(), plan->mesh);
                return _orig(self, backgroundLoading);
            }

            const std::string original = target->GetModel() ? target->GetModel() : "";

            if (NormalizeMeshPath(original) == plan->mesh) {
                return _orig(self, backgroundLoading);  // the picked mesh IS the default one
            }

            std::lock_guard lock(swapLoadMutex);

            logger::info("ModelSwap: {:08X} -> '{}' (was '{}')", self->GetFormID(), plan->mesh, original);

            target->SetModel(plan->mesh.c_str());

            auto* result = _orig(self, backgroundLoading);

            target->SetModel(original.c_str());

            return result;
        }

        static inline REL::Relocation<decltype(Thunk)> _orig;

        static void Install() {
            REL::Relocation<std::uintptr_t> vtbl{RE::VTABLE_Character[0]};

            _orig = vtbl.write_vfunc(0x6A, Thunk);
        }
    };

    // Resolves every [Form:] Model= into modelSwaps. Called at the end of ResolveFormTransforms().
    void ResolveModelSwaps() {
        std::unordered_map<RE::FormID, ModelSwapDef> newSwaps;

        for (auto& form : ConfigManager::GetMutableForms()) {
            if (form.models.empty()) {
                continue;
            }

            auto* base = FormUtils::LookupRef<RE::TESForm>(form.name);

            if (!base) {
                ConfigLog::Get()->warn("Form '{}': Model= given but the form could not be resolved", form.name);
                continue;
            }

            ModelSwapDef def;
            std::unordered_map<std::string, std::size_t> seen;  // token (lowercase) -> index in def.options

            for (const auto& token : form.models) {
                std::string key = LowerCopy(token);

                // "Model:Name" and "Name" are the same option (also for the repeated-token weight below).
                if (key.rfind("model:", 0) == 0) {
                    key.erase(0, 6);
                    ConfigUtils::Trim(key);
                }

                if (auto it = seen.find(key); it != seen.end()) {
                    ++def.options[it->second].weight;  // repeated token = more weight
                    continue;
                }

                ModelOption option;

                option.label = token;

                if (key.rfind("mesh:", 0) == 0) {
                    option.mesh = NormalizeMeshPath(token.substr(5));
                } else {
                    ModelConfig* config = nullptr;

                    for (auto& candidate : ConfigManager::GetMutableModels()) {
                        if (LowerCopy(candidate.name) == key) {
                            config = &candidate;
                            break;
                        }
                    }

                    if (!config) {
                        ConfigLog::Get()->warn("Form '{}': Model '{}' is neither a [Model:] section nor 'Mesh:path'",
                                               form.name, token);
                        continue;
                    }

                    option.mesh = NormalizeMeshPath(config->mesh);

                    option.filter = TriggerManager::BuildActorFilter(config->conditions, "Model:" + config->name);

                    for (const auto& name : config->locations) {
                        if (auto* location = FormUtils::LookupRef<RE::BGSLocation>(name)) {
                            option.locations.push_back(location);
                        } else {
                            ConfigLog::Get()->warn("Model '{}': Location '{}' could not be resolved", config->name,
                                                   name);
                        }
                    }

                    option.holds = config->holds;

                    for (const auto& holdName : option.holds) {
                        const auto& holds = ConfigManager::GetHolds();

                        const bool exists = std::any_of(holds.begin(), holds.end(), [&](const HoldConfig& hold) {
                            return ConfigUtils::KeyEquals(hold.name, holdName);
                        });

                        if (!exists) {
                            ConfigLog::Get()->warn("Model '{}': Hold '{}' does not exist (no [Hold:{}])", config->name,
                                                   holdName, holdName);
                        }
                    }

                    if (option.filter == nullptr &&
                        (!config->conditions.formGroups.empty() || !config->conditions.notFormNames.empty())) {
                        ConfigLog::Get()->error("Model '{}': conditions failed to resolve, ignoring this option",
                                                config->name);
                        continue;
                    }
                }

                if (option.mesh.empty()) {
                    ConfigLog::Get()->warn("Form '{}': Model '{}' has no mesh path, ignoring it", form.name, token);
                    continue;
                }

                seen[key] = def.options.size();
                def.options.push_back(std::move(option));
            }

            if (!def.options.empty()) {
                newSwaps[base->GetFormID()] = std::move(def);
            }
        }

        ConfigLog::Get()->info("Resolved {} model swap definition(s)", newSwaps.size());

        std::unique_lock lock(modelSwapMutex);

        modelSwaps = std::move(newSwaps);
    }

    class LoadedEventSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        static LoadedEventSink* GetSingleton() {
            static LoadedEventSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
            if (!event || !event->loaded) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* form = RE::TESForm::LookupByID(event->formID);

            if (!form) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* actor = form->As<RE::Actor>();

            if (!actor) {
                return RE::BSEventNotifyControl::kContinue;
            }

            // Level=(N)Perk: is explicitly NPC-only: the player already has its own path (UpdateOnLevelUp=), fired by
            // SkillLevelEvent, not by a 3D load.
            if (actor->IsPlayerRef()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            SkillManager::ApplyNPCLevelPerks(actor);

            return RE::BSEventNotifyControl::kContinue;
        }

    private:
        LoadedEventSink() = default;
    };

    class ItemCraftedSink : public RE::BSTEventSink<RE::ItemCrafted::Event> {
    public:
        static ItemCraftedSink* GetSingleton() {
            static ItemCraftedSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::ItemCrafted::Event* event,
                                              RE::BSTEventSource<RE::ItemCrafted::Event>*) override {
            if (!event || !event->item) {
                return RE::BSEventNotifyControl::kContinue;
            }

            ObjectManager::ItemCraftedEvent craftedEvent;
            craftedEvent.craftedItem = event->item;

            ObjectManager::DispatchItemCrafted(craftedEvent);

            return RE::BSEventNotifyControl::kContinue;
        }

    private:
        ItemCraftedSink() = default;
    };

}

void ObjectManager::RegisterItemCraftedListener(ItemCraftedListener listener) {
    itemCraftedListeners.push_back(std::move(listener));
}

void ObjectManager::DispatchItemCrafted(ItemCraftedEvent& event) {
    for (auto& listener : itemCraftedListeners) {
        listener(event);
    }
}

void ObjectManager::ResolveFormTransforms() {
    // Resolved into local maps first and swapped in at the end, so readers never see a half-built state.
    std::unordered_map<RE::FormID, ResolvedFormTransform> newTransforms;
    std::unordered_map<RE::FormID, std::string> newDescriptions;
    std::unordered_map<RE::FormID, RE::MagicItem*> newEffectsSources;

    for (auto& config : ConfigManager::GetMutableForms()) {
        auto* originalForm = FormUtils::LookupRef<RE::TESForm>(config.name);

        if (!originalForm) {
            ConfigLog::Get()->warn("Form '{}': could not resolve, ignoring", config.name);
            continue;
        }

        if (!config.description.empty()) {
            newDescriptions[originalForm->GetFormID()] = config.description;
        }

        if (!config.getEffectsFrom.empty()) {
            auto* effectsForm = FormUtils::LookupRef<RE::TESForm>(config.getEffectsFrom);
            auto* magicItem = effectsForm ? effectsForm->As<RE::MagicItem>() : nullptr;

            if (magicItem) {
                newEffectsSources[originalForm->GetFormID()] = magicItem;
            } else {
                ConfigLog::Get()->warn(
                    "Form '{}': GetEffectsFrom '{}' could not be resolved to an Ingestible/Ingredient", config.name,
                    config.getEffectsFrom);
            }
        }

        ResolvedFormTransform resolved;
        resolved.changeQuantity = config.changeQuantity;
        ConfigUtils::ResolveNumericValue(resolved.changeQuantity);
        resolved.removeQuantity = config.removeQuantity;
        ConfigUtils::ResolveNumericValue(resolved.removeQuantity);
        resolved.removeOriginal = config.removeOriginal;

        for (auto& editorID : config.trackCraftedGlobals) {
            if (auto* global = FormUtils::LookupRef<RE::TESGlobal>(editorID)) {
                resolved.trackCraftedGlobals.push_back(global);
            } else {
                ConfigLog::Get()->warn("Form '{}': TrackCrafted Global '{}' could not be resolved", config.name,
                                       editorID);
            }
        }

        for (auto& outcome : config.changeTo) {
            auto* outForm = FormUtils::LookupRef<RE::TESForm>(outcome.formEditorID);

            if (!outForm) {
                ConfigLog::Get()->warn("Form '{}': ChangeTo references unknown form '{}', skipping", config.name,
                                       outcome.formEditorID);
                continue;
            }

            NumericValue weight = outcome.weight;
            ConfigUtils::ResolveNumericValue(weight);

            resolved.outcomes.push_back({outForm, weight});
        }

        if (!resolved.outcomes.empty()) {
            newTransforms[originalForm->GetFormID()] = std::move(resolved);
        }
    }

    ConfigLog::Get()->info("Resolved {} form transform(s)", newTransforms.size());

    ResolveModelSwaps();

    std::unique_lock lock(transformsMutex);

    formTransforms = std::move(newTransforms);
    formDescriptions = std::move(newDescriptions);
    formEffectsSources = std::move(newEffectsSources);
}

std::string ObjectManager::GetFormDescription(RE::FormID formID) {
    std::shared_lock lock(transformsMutex);

    auto it = formDescriptions.find(formID);
    return it != formDescriptions.end() ? it->second : std::string{};
}

RE::MagicItem* ObjectManager::GetFormEffectsSource(RE::FormID formID) {
    std::shared_lock lock(transformsMutex);

    auto it = formEffectsSources.find(formID);
    return it != formEffectsSources.end() ? it->second : nullptr;
}

int ObjectManager::RollFormOutcomeIndex(RE::FormID formID) {
    std::shared_lock lock(transformsMutex);

    auto it = formTransforms.find(formID);

    if (it == formTransforms.end() || it->second.outcomes.empty()) {
        return -1;
    }

    return static_cast<int>(PickWeightedOutcomeIndex(it->second));
}

std::size_t ObjectManager::GetFormOutcomeCount(RE::FormID formID) {
    std::shared_lock lock(transformsMutex);

    auto it = formTransforms.find(formID);
    return it != formTransforms.end() ? it->second.outcomes.size() : 0;
}

void ObjectManager::Install() {
    auto* holder = RE::ScriptEventSourceHolder::GetSingleton();

    if (!holder) {
        logger::error("ObjectManager: could not get ScriptEventSourceHolder");
        return;
    }

    holder->AddEventSink(LoadedEventSink::GetSingleton());

    if (auto* itemCraftedSource = RE::ItemCrafted::GetEventSource()) {
        itemCraftedSource->AddEventSink(ItemCraftedSink::GetSingleton());
        RegisterItemCraftedListener(ApplyFormTransform);
    } else {
        logger::error("ObjectManager: could not get ItemCrafted event source");
    }

    CharacterLoad3DHook::Install();

    logger::info("ObjectManager: TESObjectLoadedEvent + ItemCrafted sinks + Character::Load3D hook installed");
}

std::string ObjectManager::GetChosenModelMesh(RE::FormID refFormID) {
    std::lock_guard lock(chosenMutex);

    auto it = chosenModels.find(refFormID);
    return it != chosenModels.end() ? it->second : std::string{};
}

void ObjectManager::ClearRuntimeState() {
    std::lock_guard lock(chosenMutex);

    chosenModels.clear();
}

void ObjectManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    std::lock_guard lock(chosenMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("ObjectManager: could not open the model swap record");
        return;
    }

    const auto count = static_cast<std::uint32_t>(chosenModels.size());

    serialization->WriteRecordData(count);

    for (const auto& [refID, mesh] : chosenModels) {
        const auto length = static_cast<std::uint32_t>(mesh.size());

        serialization->WriteRecordData(refID);
        serialization->WriteRecordData(length);

        if (length > 0) {
            serialization->WriteRecordData(mesh.data(), length);
        }
    }
}

void ObjectManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(chosenMutex);

    std::uint32_t count = 0;

    if (!serialization->ReadRecordData(count)) {
        return;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        RE::FormID savedID = 0;
        std::uint32_t length = 0;

        if (!serialization->ReadRecordData(savedID) || !serialization->ReadRecordData(length)) {
            return;
        }

        std::string mesh(length, '\0');

        if (length > 0 && !serialization->ReadRecordData(mesh.data(), length)) {
            return;
        }

        // load order may have changed since the save: remap the reference's FormID (dynamic 0xFF refs map to
        // themselves)
        RE::FormID refID = 0;

        if (serialization->ResolveFormID(savedID, refID)) {
            chosenModels[refID] = std::move(mesh);
        }
    }

    logger::info("ObjectManager: loaded {} model swap pick(s)", chosenModels.size());
}