#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace DialogueManager {
    enum class TopicEventType : std::uint32_t { kTopicBegin = 0, kTopicEnd = 1 };

    struct TopicInfoEvent {
        RE::Actor* speaker = nullptr;

        RE::TESTopicInfo* topicInfo = nullptr;

        RE::FormID topicInfoID = 0;

        TopicEventType type = TopicEventType::kTopicBegin;

        std::uint16_t stage = 0;

        bool isPlayerSpeaker = false;
    };

    using TopicListener = std::function<void(const TopicInfoEvent&)>;

    void Install();

    void RegisterTopicListener(TopicListener listener);

    void NotifyListeners(const TopicInfoEvent& event);

    // Papyrus registration (RegisterForLineSpoken and variants).
    // Only the FormID of the caller (self) is stored; the RE::VMHandle is recomputed on every
    // dispatch via ObjectHandlePolicy, since handles aren't stable across save/load.
    bool RegisterGeneral(RE::TESForm* self);
    bool UnregisterGeneral(RE::TESForm* self);

    bool RegisterForActor(RE::TESForm* self, RE::Actor* whichActor);
    bool UnregisterForActor(RE::TESForm* self, RE::Actor* whichActor);

    bool RegisterForQuest(RE::TESForm* self, RE::TESQuest* whichQuest);
    bool UnregisterForQuest(RE::TESForm* self, RE::TESQuest* whichQuest);

    bool RegisterForSpecific(RE::TESForm* self, RE::TESForm* whichTopicInfo);
    bool UnregisterForSpecific(RE::TESForm* self, RE::TESForm* whichTopicInfo);

    // Internal (TopicInfoSink): notifies manually registered Papyrus listeners.
    // Actor/Alias/ActiveMagicEffect are already covered by SendAndRelayEvent.
    void DispatchToRegistrants(const TopicInfoEvent& event);

    // [Dialogue:] rules. Call at kDataLoaded and in ReloadConfig(), after ConfigManager::Load().
    void ResolveRules();

    // False if a [Dialogue:] rule aimed at this line (or its topic / quest) says this speaker can't say it right now.
    // Cheap (one atomic read) when there are no rules.
    bool IsLineAllowed(const RE::TESTopicInfo* info, RE::TESObjectREFR* speaker,
                       const RE::TESTopic* activeTopic = nullptr);

    // Menu topics. False if a [Dialogue:] rule hides this topic for this speaker: every INFO of it that the engine
    // would accept is blocked by a rule. Cheap when no rule touches the topic.
    bool IsTopicAllowed(RE::TESTopic* topic, RE::TESObjectREFR* speaker, const RE::TESTopic* activeTopic);

    // FormIDs of the topics that [Dialogue:] AddTopic= wants offered together with 'topic'.
    std::vector<RE::FormID> GetInjectedTopics(const RE::TESTopic* topic, const RE::TESTopic* activeTopic);

    // [Dialogue:] ReplaceResponses=: points each Info= INFO's response data (audio + subtitle) at another INFO.
    // Needs the INFO objects to exist, so call it at kPostLoadGame, kNewGame and after ResolveRules() in a reload.
    // Idempotent; INFOs swapped by an earlier call are put back first.
    void ApplyResponseSwaps();

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);
    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);
    void ClearRuntimeState();
}