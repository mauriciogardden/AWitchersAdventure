#include "AWAPapyrus.h"

#include <string>
#include <vector>

#include "AWAAVManager.h"
#include "AWAActorManager.h"
#include "AWAAlchemyMenuUI.h"
#include "AWACombatManager.h"
#include "AWADialogueManager.h"
#include "AWAEcosystemManager.h"
#include "AWAImmunityManager.h"
#include "AWASkillManager.h"
#include "AWASkinningManager.h"
#include "AWAUserSettingsMechanic.h"
#include "AWAValueManager.h"
#include "RE/P/PlayerCharacter.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace AWAPapyrus {

    // =========================================================
    // ALCHEMY MENU
    // =========================================================
    // Called by the Papyrus script on the forge MiscObject (see GW_SCPT_O_WitcherMortar) instead of activating the
    // vanilla furniture: opens/closes the Alchemy Menu's Prisma view.

    void OpenAWAAlchemyMenu_Papyrus(RE::StaticFunctionTag*) { AlchemyMenuUI::Toggle(); }

    // =========================================================
    // SKINNING
    // =========================================================

    bool CanSkinCreature_Papyrus(RE::StaticFunctionTag*, RE::TESObjectREFR* akTarget) {
        return SkinningManager::CanSkinCreature(akTarget);
    }

    bool SkinCreature_Papyrus(RE::StaticFunctionTag*, RE::TESObjectREFR* akTarget) {
        return SkinningManager::SkinCreature(akTarget);
    }

    // =========================================================
    // SKILLS / VALUES
    // =========================================================
    // Both are player-tracked AND NPC-generated systems (Skills) or player+NPC tracked (Values): these wrappers pick
    // the right path depending on who akActor is, so the .psc side only ever calls one function.

    std::int32_t GetActorAWASkill_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asSkillName) {
        if (!akActor) {
            return 0;
        }

        std::string skillName = asSkillName.c_str();

        if (akActor == RE::PlayerCharacter::GetSingleton()) {
            return static_cast<std::int32_t>(SkillManager::GetLevel(skillName));
        }

        return static_cast<std::int32_t>(SkillManager::GetNPCLevel(akActor, skillName));
    }

    float GetActorAWAValue_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asValueName) {
        if (!akActor) {
            return 0.0f;
        }

        return ValueManager::GetValue(akActor, asValueName.c_str());
    }

    // =========================================================
    // ECOSYSTEMS
    // =========================================================

    std::int32_t RequestEcosystemSpawn_Papyrus(RE::StaticFunctionTag*, RE::TESForm* akOwner,
                                               RE::BSFixedString asEcosystem, RE::TESForm* akSpawnBase,
                                               float afTimeoutGameHours, std::int32_t aiCount) {
        return EcosystemManager::Request(akOwner, asEcosystem.c_str(), akSpawnBase, afTimeoutGameHours, aiCount);
    }

    void CancelEcosystemRequest_Papyrus(RE::StaticFunctionTag*, std::int32_t aiRequestID) {
        EcosystemManager::Cancel(aiRequestID);
    }

    RE::TESObjectREFR* PlaceAtNavmesh_Papyrus(RE::StaticFunctionTag*, RE::TESObjectREFR* akOrigin, RE::TESForm* akBase,
                                              float afMinDist, float afMaxDist, float afMaxHeightDiff,
                                              std::int32_t aiAttempts) {
        auto* base = akBase ? akBase->As<RE::TESBoundObject>() : nullptr;

        if (!akOrigin || !base) {
            logger::warn("PlaceAtNavmesh: origin or base is None/invalid");
            return nullptr;
        }

        return EcosystemManager::PlaceAtNavmesh(akOrigin, base, afMinDist, afMaxDist, afMaxHeightDiff, aiAttempts);
    }

    std::vector<float> FindTeleportBehind_Papyrus(RE::StaticFunctionTag*, RE::TESObjectREFR* akMover,
                                                  RE::TESObjectREFR* akTarget, float afDistance,
                                                  float afMaxHeightDiff) {
        RE::NiPoint3 offset;
        float yaw = 0.0f;

        if (!EcosystemManager::FindTeleportBehind(akMover, akTarget, afDistance, afMaxHeightDiff, offset, yaw)) {
            return {};
        }

        // Papyrus: offsets in units, angle in DEGREES
        return {offset.x, offset.y, offset.z, yaw * 57.2957795f};
    }

    // =========================================================
    // ACTOR FINDER
    // =========================================================
    // See ActorFinder::Filter. aiAliveMode: 0 = alive only, 1 = dead only, 2 = any. aiSelectMode: 0 = random among
    // the matches, 1 = the nearest one. Level 0 = no limit.

    RE::Actor* FindRandomActorReference_Papyrus(RE::StaticFunctionTag*, RE::TESObjectREFR* akCenter, float afRadius,
                                                RE::Actor* akHostileTo, RE::TESRace* akRace, RE::BGSKeyword* akKeyword,
                                                RE::EffectSetting* akMagicEffect, std::int32_t aiMinLevel,
                                                std::int32_t aiMaxLevel, std::int32_t aiAliveMode,
                                                std::int32_t aiSelectMode, bool abIncludePlayer, bool abRequireLOS) {
        if (!akCenter) {
            logger::warn("FindRandomActorReference: center is None");
            return nullptr;
        }

        ActorFinder::Filter filter;
        filter.center = akCenter;
        filter.radius = afRadius;
        filter.hostileTo = akHostileTo;
        filter.race = akRace;
        filter.keyword = akKeyword;
        filter.magicEffect = akMagicEffect;
        filter.minLevel = aiMinLevel;
        filter.maxLevel = aiMaxLevel;
        filter.aliveMode = aiAliveMode == 1   ? ActorFinder::AliveMode::Dead
                           : aiAliveMode == 2 ? ActorFinder::AliveMode::Any
                                              : ActorFinder::AliveMode::Alive;
        filter.selectMode = aiSelectMode == 1 ? ActorFinder::SelectMode::Nearest : ActorFinder::SelectMode::Random;
        filter.includePlayer = abIncludePlayer;
        filter.requireLineOfSight = abRequireLOS;

        return ActorFinder::FindActor(filter);
    }

    // Same actor-dependent branching as GetActorAWASkill above: the player's set goes through the normal XP/level
    // path (so SkillLevelEvent/SkillMaxedEvent fire as usual), any other actor sets an explicit, persisted override
    // (see SkillManager::SetNPCLevel).
    void SetActorAWASkill_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asSkillName,
                                  std::int32_t aiLevel) {
        if (!akActor || aiLevel < 0) {
            return;
        }

        std::string skillName = asSkillName.c_str();
        std::uint32_t level = static_cast<std::uint32_t>(aiLevel);

        if (akActor == RE::PlayerCharacter::GetSingleton()) {
            SkillManager::SetLevel(skillName, level);
        } else {
            SkillManager::SetNPCLevel(akActor, skillName, level);
        }
    }

    void SetActorAWAValue_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asValueName,
                                  float afValue) {
        if (!akActor) {
            return;
        }

        ValueManager::SetValue(akActor, asValueName.c_str(), afValue);
    }

    void ClearActorAWASkillOverride_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asSkillName) {
        if (!akActor) {
            return;
        }

        SkillManager::ClearNPCLevelOverride(akActor, asSkillName.c_str());
    }

    void SetImmune_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asImmunityName) {
        ImmunityManager::Apply(akActor, asImmunityName.c_str());
    }

    void UnsetImmune_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor, RE::BSFixedString asImmunityName) {
        ImmunityManager::Remove(akActor, asImmunityName.c_str());
    }

    void UnsetAllImmune_Papyrus(RE::StaticFunctionTag*, RE::Actor* akActor) {
        if (!akActor) {
            return;
        }

        ImmunityManager::RemoveAll(akActor);
    }

    // =========================================================
    // LINE SPOKEN REGISTRATION (Quests and other Forms)
    // =========================================================
    // GLOBAL functions on the "AWitchersAdventure" script (the same one used for StartWitcherSenses/
    // StopWitcherSenses), receiving "self" explicitly as the first Papyrus parameter (hence the
    // RE::StaticFunctionTag*). This avoids extending a vanilla script (e.g. "Form"), which would require recompiling
    // Bethesda's Form.pex and clash with any other mod doing the same.
    //
    // Actor/Alias/ActiveMagicEffect already receive OnTopicStart/OnTopicFinish automatically via SendAndRelayEvent, so
    // they don't register here: this is only for Quests and other references outside that automatic relay.

    bool RegisterForLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self) {
        return DialogueManager::RegisterGeneral(self);
    }

    bool UnregisterForLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self) {
        return DialogueManager::UnregisterGeneral(self);
    }

    bool RegisterForActorLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return DialogueManager::RegisterForActor(self, whichActor);
    }

    bool UnregisterForActorLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return DialogueManager::UnregisterForActor(self, whichActor);
    }

    bool RegisterForQuestLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::TESQuest* whichQuest) {
        return DialogueManager::RegisterForQuest(self, whichQuest);
    }

    bool UnregisterForQuestLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::TESQuest* whichQuest) {
        return DialogueManager::UnregisterForQuest(self, whichQuest);
    }

    bool RegisterForSpecificLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::TESForm* whichTopicInfo) {
        return DialogueManager::RegisterForSpecific(self, whichTopicInfo);
    }

    bool UnregisterForSpecificLineSpoken_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self,
                                                 RE::TESForm* whichTopicInfo) {
        return DialogueManager::UnregisterForSpecific(self, whichTopicInfo);
    }

    // =========================================================
    // CALL FUNCTION REGISTRATION (settings menu Mechanic=CallFunction)
    // =========================================================
    // Same GLOBAL-function pattern as the Line Spoken registration above: 'self' is explicit (StaticFunctionTag*
    // instead of an implicit self) for the same compatibility reason.

    bool RegisterForCallFunction_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::BSFixedString asFunctionName) {
        return CallFunctionManager::Register(self, asFunctionName.c_str());
    }

    bool UnregisterForCallFunction_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self,
                                           RE::BSFixedString asFunctionName) {
        return CallFunctionManager::Unregister(self, asFunctionName.c_str());
    }

    bool RegisterForCombatHit_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self) {
        return CombatManager::RegisterGeneral(self);
    }

    bool UnregisterForCombatHit_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self) {
        return CombatManager::UnregisterGeneral(self);
    }

    bool RegisterForCombatHitAttacker_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return CombatManager::RegisterForAttacker(self, whichActor);
    }

    bool UnregisterForCombatHitAttacker_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return CombatManager::UnregisterForAttacker(self, whichActor);
    }

    bool RegisterForCombatHitVictim_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return CombatManager::RegisterForVictim(self, whichActor);
    }

    bool UnregisterForCombatHitVictim_Papyrus(RE::StaticFunctionTag*, RE::TESForm* self, RE::Actor* whichActor) {
        return CombatManager::UnregisterForVictim(self, whichActor);
    }

    // =========================================================
    // DIALOGUE EVENTS
    // =========================================================

    void OnTopicEvent(const DialogueManager::TopicInfoEvent& event) { SendTopicEvent(event); }

    void SendTopicEvent(const DialogueManager::TopicInfoEvent& event) {
        auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm) {
            return;
        }

        auto policy = vm->GetObjectHandlePolicy();
        if (!policy) {
            return;
        }

        if (!event.speaker) {
            return;
        }

        auto handle = policy->GetHandleForObject(event.speaker->GetFormType(), event.speaker);

        if (!handle) {
            return;
        }

        auto speakerRef = event.speaker ? event.speaker->AsReference() : nullptr;

        auto args = RE::MakeFunctionArguments((RE::TESObjectREFR*)speakerRef, (RE::TESForm*)event.topicInfo);

        static RE::BSFixedString kTopicStartEvent("OnTopicStart");
        static RE::BSFixedString kTopicFinishEvent("OnTopicFinish");

        auto* eventName =
            event.type == DialogueManager::TopicEventType::kTopicBegin ? &kTopicStartEvent : &kTopicFinishEvent;

        RE::SkyrimVM::GetSingleton()->SendAndRelayEvent(handle, eventName, args, nullptr);
    }

    // =========================================================
    // REGISTER PAPYRUS FUNCTIONS
    // =========================================================

    bool RegisterFuncs(RE::BSScript::IVirtualMachine* a_vm) {
        if (!a_vm) {
            logger::error("invalid VM Papyrus!");
            return false;
        }

        auto vm = reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(a_vm);

        vm->RegisterFunction("OpenAWAAlchemyMenu", "AWitchersAdventure", OpenAWAAlchemyMenu_Papyrus);

        vm->RegisterFunction("GetActorAWASkill", "AWitchersAdventure", GetActorAWASkill_Papyrus);
        vm->RegisterFunction("GetActorAWAValue", "AWitchersAdventure", GetActorAWAValue_Papyrus);

        vm->RegisterFunction("SetActorAWASkill", "AWitchersAdventure", SetActorAWASkill_Papyrus);
        vm->RegisterFunction("SetActorAWAValue", "AWitchersAdventure", SetActorAWAValue_Papyrus);

        vm->RegisterFunction("ClearActorAWASkillOverride", "AWitchersAdventure", ClearActorAWASkillOverride_Papyrus);

        vm->RegisterFunction("RegisterForLineSpoken", "AWitchersAdventure", RegisterForLineSpoken_Papyrus);
        vm->RegisterFunction("UnregisterForLineSpoken", "AWitchersAdventure", UnregisterForLineSpoken_Papyrus);

        vm->RegisterFunction("RegisterForActorLineSpoken", "AWitchersAdventure", RegisterForActorLineSpoken_Papyrus);
        vm->RegisterFunction("UnregisterForActorLineSpoken", "AWitchersAdventure",
                             UnregisterForActorLineSpoken_Papyrus);

        vm->RegisterFunction("RegisterForQuestLineSpoken", "AWitchersAdventure", RegisterForQuestLineSpoken_Papyrus);
        vm->RegisterFunction("UnregisterForQuestLineSpoken", "AWitchersAdventure",
                             UnregisterForQuestLineSpoken_Papyrus);

        vm->RegisterFunction("RegisterForSpecificLineSpoken", "AWitchersAdventure",
                             RegisterForSpecificLineSpoken_Papyrus);
        vm->RegisterFunction("UnregisterForSpecificLineSpoken", "AWitchersAdventure",
                             UnregisterForSpecificLineSpoken_Papyrus);

        vm->RegisterFunction("RegisterForCallFunction", "AWitchersAdventure", RegisterForCallFunction_Papyrus);
        vm->RegisterFunction("UnregisterForCallFunction", "AWitchersAdventure", UnregisterForCallFunction_Papyrus);

        vm->RegisterFunction("SetImmune", "AWitchersAdventure", SetImmune_Papyrus);
        vm->RegisterFunction("UnsetImmune", "AWitchersAdventure", UnsetImmune_Papyrus);
        vm->RegisterFunction("UnsetAllImmune", "AWitchersAdventure", UnsetAllImmune_Papyrus);

        vm->RegisterFunction("RegisterForCombatHit", "AWitchersAdventure", RegisterForCombatHit_Papyrus);
        vm->RegisterFunction("UnregisterForCombatHit", "AWitchersAdventure", UnregisterForCombatHit_Papyrus);
        vm->RegisterFunction("RegisterForCombatHitAttacker", "AWitchersAdventure",
                             RegisterForCombatHitAttacker_Papyrus);
        vm->RegisterFunction("UnregisterForCombatHitAttacker", "AWitchersAdventure",
                             UnregisterForCombatHitAttacker_Papyrus);
        vm->RegisterFunction("RegisterForCombatHitVictim", "AWitchersAdventure", RegisterForCombatHitVictim_Papyrus);
        vm->RegisterFunction("UnregisterForCombatHitVictim", "AWitchersAdventure",
                             UnregisterForCombatHitVictim_Papyrus);

        vm->RegisterFunction("CanSkinCreature", "AWitchersAdventure", CanSkinCreature_Papyrus);
        vm->RegisterFunction("SkinCreature", "AWitchersAdventure", SkinCreature_Papyrus);

        vm->RegisterFunction("RequestEcosystemSpawn", "AWitchersAdventure", RequestEcosystemSpawn_Papyrus);
        vm->RegisterFunction("CancelEcosystemRequest", "AWitchersAdventure", CancelEcosystemRequest_Papyrus);

        vm->RegisterFunction("PlaceAtNavmesh", "AWitchersAdventure", PlaceAtNavmesh_Papyrus);

        vm->RegisterFunction("FindTeleportBehind", "AWitchersAdventure", FindTeleportBehind_Papyrus);

        vm->RegisterFunction("FindRandomActorReference", "AWitchersAdventure", FindRandomActorReference_Papyrus);

        DialogueManager::RegisterTopicListener(OnTopicEvent);

        logger::info("Papyrus functions registered!");

        return true;
    }

}