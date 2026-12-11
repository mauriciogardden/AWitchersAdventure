#pragma once

#include <shared_mutex>

#include "RE/A/Actor.h"
#include "RE/F/FunctionArguments.h"
#include "RE/Skyrim.h"
#include "RE/T/TESObjectREFR.h"

namespace DialogueManager {
    struct TopicInfoEvent;
}

namespace AWAPapyrus {
    bool RegisterFuncs(RE::BSScript::IVirtualMachine* a_vm);

    void SendTopicEvent(const DialogueManager::TopicInfoEvent& event);
}
