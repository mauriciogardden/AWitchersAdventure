#include "AWADialogueManager.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAReloadGate.h"
#include "AWASerializationUtils.h"
#include "AWATriggerManager.h"

namespace logger = SKSE::log;

namespace {
    constexpr std::ptrdiff_t CALLBACK_OFFSET = 0x00;
    constexpr std::ptrdiff_t SPEAKER_OFFSET = 0x08;
    constexpr std::ptrdiff_t TOPICID_OFFSET = 0x10;
    constexpr std::ptrdiff_t TYPE_OFFSET = 0x14;
    constexpr std::ptrdiff_t STAGE_OFFSET = 0x18;

    // Filled during startup, read-only afterwards (no lock needed).
    std::vector<DialogueManager::TopicListener> g_listeners;

    // [Dialogue:] rules, keyed by the FULL FormID of the INFO / topic / quest they target. Rebuilt by ResolveRules().
    struct Rule {
        std::string name;
        TriggerManager::ActorFilter speakerFilter;  // null = no conditions (only AddTopic=)
        std::vector<RE::FormID> addTopicIDs;
        std::vector<RE::FormID> afterIDs;  // empty = applies whatever topic the menu comes from
        std::vector<RE::FormID> hasSaidIDs;     // INFOs that must have been said (full FormIDs)
        std::vector<RE::FormID> hasNotSaidIDs;  // INFOs that must not have been said yet
    };

    std::shared_mutex rulesMutex;
    std::unordered_map<RE::FormID, std::vector<std::shared_ptr<const Rule>>> g_rules;
    std::atomic<bool> g_hasRules{false};

    struct ResponseSwap {
        RE::FormID sourceID;
        RE::FormID targetID;
        std::string ruleName;
        bool warned = false;
        std::vector<RE::FormID> whenSaid;     // swap only while all of these were said
        std::vector<RE::FormID> whenNotSaid;  // ...and none of these
    };

    struct AppliedSwap {
        RE::TESTopicInfo* source;
        RE::TESTopicInfo* original;  // source->dataInfo before the swap
    };

    std::mutex swapMutex;
    std::vector<ResponseSwap> g_swaps;                      // resolved from the INI
    std::unordered_map<RE::FormID, AppliedSwap> g_applied;  // source INFO -> what to put back
    std::atomic<bool> g_swapsPending{false};

    // INFOs may not be in the form map early on: if the lookup fails, look for it in its topic's own list.
    // That scan is heavy, so it only runs when allowScan is set (the first attempt).
    RE::TESTopicInfo* FindInfo(RE::FormID id, bool allowScan, const char*& how) {
        if (auto* info = RE::TESForm::LookupByID<RE::TESTopicInfo>(id)) {
            how = "form map";
            return info;
        }

        if (allowScan) {
            if (auto* handler = RE::TESDataHandler::GetSingleton()) {
                for (auto* topic : handler->GetFormArray<RE::TESTopic>()) {
                    for (std::uint32_t i = 0; topic && topic->topicInfos && i < topic->numTopicInfos; ++i) {
                        auto* info = topic->topicInfos[i];

                        if (info && info->GetFormID() == id) {
                            how = "topic list";
                            return info;
                        }
                    }
                }
            }
        }

        how = "not found";
        return nullptr;
    }

    // swapMutex must be held by the caller.
    void RestoreResponseSwaps() {
        for (auto& [id, applied] : g_applied) {
            applied.source->dataInfo = applied.original;
        }

        g_applied.clear();
    }

    using AddTopic_t = std::int64_t (*)(RE::MenuTopicManager*, RE::TESTopic*, RE::TESTopic*, std::uint64_t);
    AddTopic_t _AddTopic = nullptr;

    bool AlreadyListed(RE::MenuTopicManager* manager, const RE::TESTopic* topic) {
        if (!manager->dialogueList) {
            return false;
        }

        for (auto* dialogue : *manager->dialogueList) {
            if (dialogue && dialogue->parentTopic == topic) {
                return true;
            }
        }

        return false;
    }

    bool RuleAppliesAfter(const Rule& rule, const RE::TESTopic* activeTopic) {
        if (rule.afterIDs.empty()) {
            return true;
        }

        return activeTopic &&
               std::find(rule.afterIDs.begin(), rule.afterIDs.end(), activeTopic->GetFormID()) != rule.afterIDs.end();
    }

    // True if the engine marks this INFO as already said. An INFO that is not loaded counts as not said.
    bool WasSaid(RE::FormID id) {
        auto* info = RE::TESForm::LookupByID<RE::TESTopicInfo>(id);
        return info && info->saidOnce;
    }

    bool SaidConditionsHold(const std::vector<RE::FormID>& hasSaid, const std::vector<RE::FormID>& hasNotSaid) {
        return std::all_of(hasSaid.begin(), hasSaid.end(), WasSaid) &&
               std::none_of(hasNotSaid.begin(), hasNotSaid.end(), WasSaid);
    }

    // Rules aimed at this topic, at its quest or at any of its INFOs.
    std::vector<std::shared_ptr<const Rule>> CollectRulesForTopic(const RE::TESTopic* topic,
                                                                  const RE::TESTopic* activeTopic) {
        std::vector<std::shared_ptr<const Rule>> matching;

        std::shared_lock lock(rulesMutex);

        auto collect = [&](RE::FormID id) {
            if (auto it = g_rules.find(id); it != g_rules.end()) {
                matching.insert(matching.end(), it->second.begin(), it->second.end());
            }
        };

        collect(topic->GetFormID());

        if (topic->ownerQuest) {
            collect(topic->ownerQuest->GetFormID());
        }

        for (std::uint32_t i = 0; topic->topicInfos && i < topic->numTopicInfos; ++i) {
            if (auto* info = topic->topicInfos[i]) {
                collect(info->GetFormID());
            }
        }

        std::erase_if(matching,[&](const std::shared_ptr<const Rule>& rule) { 
            return !RuleAppliesAfter(*rule, activeTopic); 
        });

        return matching;
    }



    std::int64_t AddTopicHook(RE::MenuTopicManager* self, RE::TESTopic* topic, RE::TESTopic* activeTopic,
                              std::uint64_t arg4) {
        if (!self || !topic) {
            return _AddTopic(self, topic, activeTopic, arg4);
        }

        DialogueManager::ApplyResponseSwaps();  // cheap early-out when nothing is pending

        for (auto id : DialogueManager::GetInjectedTopics(topic, activeTopic)) {
            auto* injected = RE::TESForm::LookupByID<RE::TESTopic>(id);

            if (injected && !AlreadyListed(self, injected)) {
                _AddTopic(self, injected, activeTopic, arg4);  // original: the injected topic is never filtered
            }
        }

        if (!DialogueManager::IsTopicAllowed(topic, self->speaker.get().get(), activeTopic)) {
            return 0;
        }

        return _AddTopic(self, topic, activeTopic, arg4);
    }

    void InstallAddTopicHooks() {
        REL::Relocation<std::uintptr_t> callerA{RELOCATION_ID(34460, 35287)};
        REL::Relocation<std::uintptr_t> callerB{RELOCATION_ID(34477, 35304)};

        const auto addressA = callerA.address() + REL::Relocate(0xFA, 0x154);
        const auto addressB = callerB.address() + REL::Relocate(0x79, 0x6C);

        // Both are `call rel32` to MenuTopicManager::AddTopic. If the bytes are not a CALL the address is wrong
        // for this runtime: patching would corrupt the code, so don't.
        if (*reinterpret_cast<const std::uint8_t*>(addressA) != 0xE8 ||
            *reinterpret_cast<const std::uint8_t*>(addressB) != 0xE8) {
            logger::error("Dialogue: AddTopic call sites are not CALL instructions, hooks NOT installed");
            return;
        }

        auto& trampoline = SKSE::GetTrampoline();
        _AddTopic = reinterpret_cast<AddTopic_t>(trampoline.write_call<5>(addressA, AddTopicHook));
        trampoline.write_call<5>(addressB, AddTopicHook);

        logger::info("Dialogue: AddTopic hooks installed");
    }


    // =========================================================
    // REGISTRATION STATE
    // =========================================================
    //
    // Only the FormID of whoever called Register*(self) is stored. The Papyrus handle is recomputed on every event
    // (it isn't stable across saves). Registrations come from the Papyrus VM thread while events arrive on the game's
    // event thread, so every access goes through registrationMutex (never held while calling Papyrus).

    std::mutex registrationMutex;

    std::unordered_set<RE::FormID> g_general;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_byActor;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_byQuest;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_byTopicInfo;

    bool AddTo(std::unordered_set<RE::FormID>& set, RE::TESForm* self) {
        if (!self) return false;

        std::lock_guard lock(registrationMutex);

        set.insert(self->GetFormID());
        return true;
    }

    bool RemoveFrom(std::unordered_set<RE::FormID>& set, RE::TESForm* self) {
        if (!self) return false;

        std::lock_guard lock(registrationMutex);

        return set.erase(self->GetFormID()) > 0;
    }

    bool AddToMap(std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map, RE::TESForm* self,
                  RE::TESForm* filter) {
        if (!self || !filter) return false;

        std::lock_guard lock(registrationMutex);

        map[filter->GetFormID()].insert(self->GetFormID());
        return true;
    }

    bool RemoveFromMap(std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map, RE::TESForm* self,
                       RE::TESForm* filter) {
        if (!self || !filter) return false;

        std::lock_guard lock(registrationMutex);

        auto it = map.find(filter->GetFormID());
        if (it == map.end()) return false;
        bool removed = it->second.erase(self->GetFormID()) > 0;
        if (it->second.empty()) map.erase(it);
        return removed;
    }

    template <class T>
    T ReadField(const void* base, std::ptrdiff_t offset) {
        return *reinterpret_cast<const T*>(reinterpret_cast<const std::byte*>(base) + offset);
    }

    class TopicInfoSink : public RE::BSTEventSink<RE::TESTopicInfoEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESTopicInfoEvent* event,
                                              RE::BSTEventSource<RE::TESTopicInfoEvent>*) override {
            DialogueManager::ApplyResponseSwaps();
            if (!event) return RE::BSEventNotifyControl::kContinue;

            auto speakerRef = ReadField<RE::TESObjectREFR*>(event, SPEAKER_OFFSET);

            auto topicID = ReadField<RE::FormID>(event, TOPICID_OFFSET);

            auto type = ReadField<std::uint32_t>(event, TYPE_OFFSET);

            auto stage = ReadField<std::uint16_t>(event, STAGE_OFFSET);

            auto speaker = speakerRef ? speakerRef->As<RE::Actor>() : nullptr;

            auto topic = RE::TESForm::LookupByID<RE::TESTopicInfo>(topicID);

            DialogueManager::TopicInfoEvent e;

            e.speaker = speaker;
            e.topicInfo = topic;
            e.topicInfoID = topicID;
            e.stage = stage;
            e.type = static_cast<DialogueManager::TopicEventType>(type);
            e.isPlayerSpeaker = speaker == RE::PlayerCharacter::GetSingleton();

            DialogueManager::NotifyListeners(e);

            DialogueManager::DispatchToRegistrants(e);

            logger::debug("--------------------------");
            logger::debug("Topic Event");
            logger::debug("TopicID {:08X}", topicID);
            logger::debug("Type {}", type);
            logger::debug("Stage {}", stage);

            if (topic) logger::debug("SaidOnce {}", topic->saidOnce);
            if (speaker) logger::debug("Speaker {}", speaker->GetName());

            if (topic && speaker) {
                auto dialogue = topic->GetDialogueData(speaker);

                if (dialogue.currentResponse && dialogue.currentResponse->item) {
                    logger::debug("Current Response = {}", dialogue.currentResponse->item->text.c_str());
                }
            }

            logger::debug("--------------------------");

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    TopicInfoSink g_topicSink;
}

void DialogueManager::Install() {
    auto source = RE::ScriptEventSourceHolder::GetSingleton();

    if (!source) return;

    source->AddEventSink<RE::TESTopicInfoEvent>(&g_topicSink);

    InstallAddTopicHooks();

    logger::info("Dialogue Manager installed");
}

void DialogueManager::RegisterTopicListener(TopicListener listener) { g_listeners.push_back(std::move(listener)); }

void DialogueManager::NotifyListeners(const TopicInfoEvent& event) {
    ReloadGate::Dispatch gate;

    if (!gate) {
        return;
    }

    for (auto& listener : g_listeners) {
        listener(event);
    }
}

// =========================================================
// PAPYRUS REGISTRATION
// =========================================================

bool DialogueManager::RegisterGeneral(RE::TESForm* self) { return AddTo(g_general, self); }

bool DialogueManager::UnregisterGeneral(RE::TESForm* self) { return RemoveFrom(g_general, self); }

bool DialogueManager::RegisterForActor(RE::TESForm* self, RE::Actor* whichActor) {
    return AddToMap(g_byActor, self, whichActor);
}

bool DialogueManager::UnregisterForActor(RE::TESForm* self, RE::Actor* whichActor) {
    return RemoveFromMap(g_byActor, self, whichActor);
}

bool DialogueManager::RegisterForQuest(RE::TESForm* self, RE::TESQuest* whichQuest) {
    return AddToMap(g_byQuest, self, whichQuest);
}

bool DialogueManager::UnregisterForQuest(RE::TESForm* self, RE::TESQuest* whichQuest) {
    return RemoveFromMap(g_byQuest, self, whichQuest);
}

bool DialogueManager::RegisterForSpecific(RE::TESForm* self, RE::TESForm* whichTopicInfo) {
    return AddToMap(g_byTopicInfo, self, whichTopicInfo);
}

bool DialogueManager::UnregisterForSpecific(RE::TESForm* self, RE::TESForm* whichTopicInfo) {
    return RemoveFromMap(g_byTopicInfo, self, whichTopicInfo);
}

void DialogueManager::DispatchToRegistrants(const TopicInfoEvent& event) {
    // Collects every "self" that should receive the event, without duplicating anyone registered under more than
    // one filter at once. Taken as a snapshot under the lock; Papyrus is only called after releasing it.
    std::unordered_set<RE::FormID> targets;

    {
        std::lock_guard lock(registrationMutex);

        if (g_general.empty() && g_byActor.empty() && g_byQuest.empty() && g_byTopicInfo.empty()) {
            return;
        }

        targets = g_general;

        if (event.speaker) {
            if (auto it = g_byActor.find(event.speaker->GetFormID()); it != g_byActor.end()) {
                targets.insert(it->second.begin(), it->second.end());
            }
        }

        if (event.topicInfo && event.topicInfo->parentTopic) {
            if (auto* quest = event.topicInfo->parentTopic->ownerQuest; quest) {
                if (auto it = g_byQuest.find(quest->GetFormID()); it != g_byQuest.end()) {
                    targets.insert(it->second.begin(), it->second.end());
                }
            }
        }

        if (event.topicInfo) {
            if (auto it = g_byTopicInfo.find(event.topicInfo->GetFormID()); it != g_byTopicInfo.end()) {
                targets.insert(it->second.begin(), it->second.end());
            }
        }
    }

    if (targets.empty()) return;

    auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vm) return;

    auto policy = vm->GetObjectHandlePolicy();
    if (!policy) return;

    auto speakerRef = event.speaker ? event.speaker->AsReference() : nullptr;

    static const RE::BSFixedString kTopicStartEvent("OnTopicStart");
    static const RE::BSFixedString kTopicFinishEvent("OnTopicFinish");

    auto* eventName = event.type == TopicEventType::kTopicBegin ? &kTopicStartEvent : &kTopicFinishEvent;

    for (auto formID : targets) {
        auto* form = RE::TESForm::LookupByID(formID);
        if (!form) continue;

        auto handle = policy->GetHandleForObject(form->GetFormType(), form);
        if (!handle) continue;

        // A fresh arguments object per recipient: safer than reusing the same object across several SendEvent calls.
        auto args = RE::MakeFunctionArguments((RE::TESObjectREFR*)speakerRef, (RE::TESForm*)event.topicInfo);

        vm->SendEvent(handle, *eventName, args);
    }
}

// =========================================================
// SERIALIZATION
// =========================================================

namespace {
    void WriteFormIDSet(SKSE::SerializationInterface* serialization, const std::unordered_set<RE::FormID>& set) {
        std::uint32_t count = static_cast<std::uint32_t>(set.size());
        SerializationUtils::Write(serialization, count);
        for (auto formID : set) {
            SerializationUtils::Write(serialization, formID);
        }
    }

    void WriteFilterMap(SKSE::SerializationInterface* serialization,
                        const std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map) {
        std::uint32_t filterCount = static_cast<std::uint32_t>(map.size());
        SerializationUtils::Write(serialization, filterCount);
        for (auto& [filterID, selfIDs] : map) {
            SerializationUtils::Write(serialization, filterID);
            WriteFormIDSet(serialization, selfIDs);
        }
    }

    // The Read helpers below stop at the first failed read: a truncated/corrupt record must not keep looping over
    // garbage counts.
    bool ReadFormIDSetInto(SKSE::SerializationInterface* serialization, std::unordered_set<RE::FormID>& set) {
        std::uint32_t count = 0;

        if (!SerializationUtils::Read(serialization, count)) {
            return false;
        }

        for (std::uint32_t i = 0; i < count; i++) {
            RE::FormID oldID = 0;

            if (!SerializationUtils::Read(serialization, oldID)) {
                return false;
            }

            RE::FormID newID = 0;
            if (serialization->ResolveFormID(oldID, newID)) {
                set.insert(newID);
            }
        }

        return true;
    }

    bool ReadFilterMapInto(SKSE::SerializationInterface* serialization,
                           std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>>& map) {
        std::uint32_t filterCount = 0;

        if (!SerializationUtils::Read(serialization, filterCount)) {
            return false;
        }

        for (std::uint32_t i = 0; i < filterCount; i++) {
            RE::FormID oldFilterID = 0;

            if (!SerializationUtils::Read(serialization, oldFilterID)) {
                return false;
            }

            RE::FormID newFilterID = 0;
            bool filterOk = serialization->ResolveFormID(oldFilterID, newFilterID);

            std::uint32_t selfCount = 0;

            if (!SerializationUtils::Read(serialization, selfCount)) {
                return false;
            }

            for (std::uint32_t j = 0; j < selfCount; j++) {
                RE::FormID oldSelfID = 0;

                if (!SerializationUtils::Read(serialization, oldSelfID)) {
                    return false;
                }

                RE::FormID newSelfID = 0;
                if (filterOk && serialization->ResolveFormID(oldSelfID, newSelfID)) {
                    map[newFilterID].insert(newSelfID);
                }
            }
        }

        return true;
    }
}

void DialogueManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                           std::uint32_t version) {
    if (!serialization->OpenRecord(recordType, version)) {
        logger::error("Failed to open line-spoken listeners record");
        return;
    }

    std::lock_guard lock(registrationMutex);

    WriteFormIDSet(serialization, g_general);
    WriteFilterMap(serialization, g_byActor);
    WriteFilterMap(serialization, g_byQuest);
    WriteFilterMap(serialization, g_byTopicInfo);
}

void DialogueManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::lock_guard lock(registrationMutex);

    if (!ReadFormIDSetInto(serialization, g_general) || !ReadFilterMapInto(serialization, g_byActor) ||
        !ReadFilterMapInto(serialization, g_byQuest) || !ReadFilterMapInto(serialization, g_byTopicInfo)) {
        logger::error("Line-spoken listeners record ended unexpectedly");
    }
}

void DialogueManager::ClearRuntimeState() {
    std::lock_guard lock(registrationMutex);

    g_general.clear();
    g_byActor.clear();
    g_byQuest.clear();
    g_byTopicInfo.clear();
}

void DialogueManager::ResolveRules() {
    std::unordered_map<RE::FormID, std::vector<std::shared_ptr<const Rule>>> fresh;
    std::vector<ResponseSwap> freshSwaps;

    // "Plugin.esp|0xFORMID" -> full FormID; an EditorID also works for topics and quests. 0 = not found.
    auto resolveRef = [](const std::string& ref) -> RE::FormID {
        std::string plugin;
        RE::FormID localID = 0;

        if (ConfigUtils::ParsePluginFormRef(ref, plugin, localID)) {
            auto id = RE::TESDataHandler::GetSingleton()->LookupFormID(localID, plugin);
            return id ? id : 0;
        }

        auto* form = FormUtils::LookupRef<RE::TESForm>(ref);
        return form ? form->GetFormID() : 0;
    };

    for (auto config : ConfigManager::GetDialogues()) {  // by value: BuildActorFilter needs a mutable 

        const auto& c = config.speakerConditions;
        const bool hasSpeakerConditions = !c.formGroups.empty() || !c.notFormNames.empty() || c.hasMinLevel ||
                                          !c.skillLevelConditions.empty() || !c.vanillaValueConditions.empty();
        const bool hasConditions = hasSpeakerConditions || !config.hasSaid.empty() || !config.hasNotSaid.empty();

        if (config.invalid || config.infos.empty() ||
            (!hasConditions && config.addTopics.empty() && config.replaceResponses.empty())) {
            logger::warn(
                "Dialogue '{}' needs Info= and a Speaker condition, an AddTopic= or a ReplaceResponses=, "
                "skipping it",
                config.name);
            continue;
        }

        auto rule = std::make_shared<Rule>();
        rule->name = config.name;

        if (hasSpeakerConditions) {
            rule->speakerFilter = TriggerManager::BuildActorFilter(config.speakerConditions, config.name, "Speaker");

            if (!rule->speakerFilter) {
                continue;  // already logged
            }
        }

        for (const auto& ref : config.addTopics) {
            if (auto id = resolveRef(ref)) {
                rule->addTopicIDs.push_back(id);
            } else {
                logger::warn("Dialogue '{}': could not resolve AddTopic '{}', ignoring that entry", config.name, ref);
            }
        }

        RE::FormID swapTargetID = 0;

        if (!config.replaceResponses.empty()) {
            swapTargetID = resolveRef(config.replaceResponses);

            if (!swapTargetID) {
                logger::warn("Dialogue '{}': could not resolve ReplaceResponses '{}'", config.name,
                             config.replaceResponses);
            }

            if (config.replaceFragments) {
                logger::warn(
                    "Dialogue '{}': ReplaceResponses (true) is not implemented yet, only audio and subtitle "
                    "are swapped",
                    config.name);
            }
        }

        bool afterFailed = false;

        for (const auto& ref : config.afterTopics) {
            if (auto id = resolveRef(ref)) {
                rule->afterIDs.push_back(id);
            } else {
                logger::warn("Dialogue '{}': could not resolve After '{}'", config.name, ref);
                afterFailed = true;
            }
        }

        if (afterFailed) {
            continue;  // never let a bad After= widen the rule to "everywhere"
        }

                auto resolveList = [&](const std::vector<std::string>& refs, std::vector<RE::FormID>& out, const char* key) {
            bool ok = true;

            for (const auto& ref : refs) {
                if (auto id = resolveRef(ref)) {
                    out.push_back(id);
                } else {
                    logger::warn("Dialogue '{}': could not resolve {} '{}'", config.name, key, ref);
                    ok = false;
                }
            }

            return ok;
        };

        std::vector<RE::FormID> swapSaid, swapNotSaid;

        if (!resolveList(config.hasSaid, rule->hasSaidIDs, "HasSaid") ||
            !resolveList(config.hasNotSaid, rule->hasNotSaidIDs, "HasNotSaid") ||
            !resolveList(config.replaceWhenSaid, swapSaid, "ReplaceWhenSaid") ||
            !resolveList(config.replaceWhenNotSaid, swapNotSaid, "ReplaceWhenNotSaid")) {
            continue;  // a bad reference must not silently loosen the rule
        }

        for (const auto& ref : config.infos) {
            if (auto id = resolveRef(ref)) {
                if (hasConditions || !rule->addTopicIDs.empty()) {
                    fresh[id].push_back(rule);
                }

                if (swapTargetID) {
                    freshSwaps.push_back({id, swapTargetID, config.name, false, swapSaid, swapNotSaid});
                }
            } else {
                logger::warn("Dialogue '{}': could not resolve Info '{}', ignoring that entry", config.name, ref);
            }
        }
    }

    {
        std::lock_guard swapLock(swapMutex);
        RestoreResponseSwaps();  // hot-reload: every swapped INFO goes back before the new list takes over
        g_swaps = std::move(freshSwaps);
        g_swapsPending = !g_swaps.empty();
    }

    std::unique_lock lock(rulesMutex);
    g_rules = std::move(fresh);
    g_hasRules = !g_rules.empty();
}

bool DialogueManager::IsLineAllowed(const RE::TESTopicInfo* info, RE::TESObjectREFR* speaker,
                                    const RE::TESTopic* activeTopic) {
    if (!g_hasRules.load(std::memory_order_relaxed) || !info || !speaker) {
        return true;
    }

    auto* actor = speaker->As<RE::Actor>();

    if (!actor) {
        return true;
    }

    std::vector<std::shared_ptr<const Rule>> matching;

    {
        std::shared_lock lock(rulesMutex);


        auto collect = [&](RE::FormID id) {
            if (auto it = g_rules.find(id); it != g_rules.end()) {
                matching.insert(matching.end(), it->second.begin(), it->second.end());
            }
        };

        collect(info->GetFormID());

        if (auto* topic = info->parentTopic) {
            collect(topic->GetFormID());

            if (auto* quest = topic->ownerQuest) {
                collect(quest->GetFormID());
            }
        }
    }

    std::erase_if(matching,
                  [&](const std::shared_ptr<const Rule>& rule) { return !RuleAppliesAfter(*rule, activeTopic); });

    // Outside the lock: the filter evaluates actor conditions and may call back into the engine.
    for (auto& rule : matching) {
        if (!SaidConditionsHold(rule->hasSaidIDs, rule->hasNotSaidIDs) ||
            !TriggerManager::ActorMatchesFilter(actor, rule->speakerFilter)) {
            return false;
        }
    }

    return true;
}

bool DialogueManager::IsTopicAllowed(RE::TESTopic* topic, RE::TESObjectREFR* speaker, const RE::TESTopic* activeTopic) {
    if (!g_hasRules.load(std::memory_order_relaxed) || !topic || !speaker) {
        return true;
    }

    if (CollectRulesForTopic(topic, activeTopic).empty()) {
        return true;  // nothing touches this topic from this parent: don't evaluate anything
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    bool anyAccepted = false;

    for (std::uint32_t i = 0; topic->topicInfos && i < topic->numTopicInfos; ++i) {
        auto* info = topic->topicInfos[i];

        if (!info || !info->objConditions.IsTrue(speaker, player)) {
            continue;  // the engine would reject it anyway
        }

        anyAccepted = true;

        if (IsLineAllowed(info, speaker, activeTopic)) {
            return true;
        }
    }

    // Hidden only if the engine had something to say and every bit of it was blocked by a rule.
    return !anyAccepted;
}

std::vector<RE::FormID> DialogueManager::GetInjectedTopics(const RE::TESTopic* topic, const RE::TESTopic* activeTopic) {
    std::vector<RE::FormID> result;

    if (!g_hasRules.load(std::memory_order_relaxed) || !topic) {
        return result;
    }

    for (auto& rule : CollectRulesForTopic(topic, activeTopic)) {
        result.insert(result.end(), rule->addTopicIDs.begin(), rule->addTopicIDs.end());
    }

    return result;
}

void DialogueManager::ApplyResponseSwaps() {
    if (!g_swapsPending.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard lock(swapMutex);
    bool keepChecking = false;

    for (auto& swap : g_swaps) {
        const bool dynamic = !swap.whenSaid.empty() || !swap.whenNotSaid.empty();
        keepChecking = keepChecking || dynamic;

        const bool wanted = SaidConditionsHold(swap.whenSaid, swap.whenNotSaid);
        auto appliedIt = g_applied.find(swap.sourceID);

        if (appliedIt != g_applied.end()) {
            if (!wanted) {
                appliedIt->second.source->dataInfo = appliedIt->second.original;
                g_applied.erase(appliedIt);
                logger::info("Dialogue '{}': swap of INFO {:08X} removed (its condition no longer holds)",
                             swap.ruleName, swap.sourceID);
            }

            continue;
        }

        if (!wanted) {
            continue;
        }

        const char* sourceHow = "";
        const char* targetHow = "";
        auto* source = FindInfo(swap.sourceID, !swap.warned, sourceHow);
        auto* target = FindInfo(swap.targetID, !swap.warned, targetHow);

        if (!source || !target || source == target) {
            keepChecking = true;

            if (!swap.warned) {
                swap.warned = true;
                logger::warn(
                    "Dialogue '{}': swap not possible yet (source {:08X}: {}, target {:08X}: {}), will "
                    "retry when a dialogue starts",
                    swap.ruleName, swap.sourceID, sourceHow, swap.targetID, targetHow);
            }

            continue;
        }

        g_applied[swap.sourceID] = {source, source->dataInfo};
        source->dataInfo = target;

        logger::info("Dialogue '{}': INFO {:08X} ({}) now takes its responses from {:08X} ({})", swap.ruleName,
                     swap.sourceID, sourceHow, swap.targetID, targetHow);
    }

    g_swapsPending = keepChecking;
}