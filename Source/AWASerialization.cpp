#include "AWASerialization.h"

#include "AWAAVManager.h"
#include "AWAAlchemyManager.h"
#include "AWACombatManager.h"
#include "AWAConditionsManager.h"
#include "AWACycleManager.h"
#include "AWADialogueManager.h"
#include "AWAEcosystemManager.h"
#include "AWAEquipmentStateManager.h"
#include "AWAImmunityManager.h"
#include "AWAInputManager.h"
#include "AWANPCPotionManager.h"
#include "AWAObjectManager.h"
#include "AWASensesManager.h"
#include "AWASerializationUtils.h"
#include "AWASkillManager.h"
#include "AWAStatusManager.h"
#include "AWATriggerManager.h"
#include "AWAUIManager.h"
#include "AWAUserSettingsMechanic.h"
#include "AWAUserSettingsMenu.h"
#include "AWAValueManager.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    constexpr std::uint32_t SERIALIZATION_ID = 'AWA1';
    constexpr std::uint32_t CYCLE_RECORD = 'CYCL';
    constexpr std::uint32_t EQUIPMENT_RECORD = 'EQST';
    constexpr std::uint32_t SKILL_RECORD = 'SKIL';
    constexpr std::uint32_t VALUE_RECORD = 'VALU';
    constexpr std::uint32_t LINE_SPOKEN_RECORD = 'LSNR';
    constexpr std::uint32_t STATUS_RECORD = 'STAT';
    constexpr std::uint32_t POISON_RECORD = 'PSON';
    constexpr std::uint32_t CALLFUNCTION_RECORD = 'CFNR';
    constexpr std::uint32_t COMBATHIT_RECORD = 'CBHT';
    constexpr std::uint32_t MENU_COLLAPSE_RECORD = 'MCOL';
    constexpr std::uint32_t NPC_POTION_RECORD = 'NPCP';
    constexpr std::uint32_t ECOSYSTEM_RECORD = 'ECOS';
    constexpr std::uint32_t CONDITION_RECORD = 'COND';
    constexpr std::uint32_t MODEL_SWAP_RECORD = 'MSWP';
    constexpr std::uint32_t IMMUNITY_RECORD = 'IMMU';
    constexpr std::uint32_t TRIGGER_RECORD = 'TRGC';
    constexpr std::uint32_t ESSENTIAL_RECORD = 'ESSN';
    constexpr std::uint32_t TRIGGER_CHANCE_RECORD = 'TRGH';
    constexpr std::uint32_t SENSES_RECORD = 'SENS';
    constexpr std::uint32_t VERSION = 1;

    constexpr std::uint32_t SKILL_VERSION = 4;

    // Bumped to 2 because of the persistentOrder field: Load() reads it conditionally on this version so old
    // saves keep working.
    constexpr std::uint32_t CYCLE_VERSION = 2;

    void Save(SKSE::SerializationInterface* serialization) {
        logger::info("Saving plugin data...");

        CycleManager::Save(serialization, CYCLE_RECORD, CYCLE_VERSION);

        EquipmentStateManager::Save(serialization, EQUIPMENT_RECORD, VERSION);

        SkillManager::Save(serialization, SKILL_RECORD, SKILL_VERSION);

        ValueManager::Save(serialization, VALUE_RECORD, VERSION);

        DialogueManager::Save(serialization, LINE_SPOKEN_RECORD, VERSION);

        StatusManager::Save(serialization, STATUS_RECORD, VERSION);

        AlchemyManager::Save(serialization, POISON_RECORD, VERSION);

        CombatManager::Save(serialization, COMBATHIT_RECORD, VERSION);

        CallFunctionManager::Save(serialization, CALLFUNCTION_RECORD, VERSION);

        MenuOptionManager::Save(serialization, MENU_COLLAPSE_RECORD, VERSION);

        NPCPotionManager::Save(serialization, NPC_POTION_RECORD, VERSION);

        EcosystemManager::Save(serialization, ECOSYSTEM_RECORD, VERSION);

        ConditionsManager::Save(serialization, CONDITION_RECORD, VERSION);

        ObjectManager::Save(serialization, MODEL_SWAP_RECORD, VERSION);

        ImmunityManager::Save(serialization, IMMUNITY_RECORD, VERSION);

        TriggerManager::Save(serialization, TRIGGER_RECORD, VERSION);

        TriggerManager::SaveEssential(serialization, ESSENTIAL_RECORD, VERSION);

        TriggerManager::SaveChance(serialization, TRIGGER_CHANCE_RECORD, VERSION);

        SensesManager::Save(serialization, SENSES_RECORD, VERSION);
    }

    void Load(SKSE::SerializationInterface* serialization) {
        logger::info("Loading plugin data...");

        // Starts the "hide everything for a couple seconds" window as early as possible in the load:
        // RestoreEquipment()/RestorePersistentUI() below happen well before the game's own fade-in from the
        // loading black screen finishes, and without this they'd show right on top of it.
        AWAUI::UIManager::GetSingleton()->BeginLoadFadeIn();

        CycleManager::ClearRuntimeState();
        EquipmentStateManager::ClearRuntimeState();
        SkillManager::ClearRuntimeState();
        ValueManager::ClearRuntimeState();
        DialogueManager::ClearRuntimeState();
        CombatManager::ClearRuntimeState();
        ImmunityManager::ClearRuntimeState();
        TriggerManager::ClearRuntimeState();
        StatusManager::ClearRuntimeState();
        AlchemyManager::ClearRuntimeState();
        CallFunctionManager::ClearRuntimeState();
        MenuOptionManager::ClearRuntimeState();
        NPCPotionManager::ClearRuntimeState();
        EcosystemManager::ClearRuntimeState();
        ConditionsManager::ClearRuntimeState();
        ObjectManager::ClearRuntimeState();
        SensesManager::ClearRuntimeState();

        std::uint32_t type = 0;
        std::uint32_t version = 0;
        std::uint32_t length = 0;

        while (serialization->GetNextRecordInfo(type, version, length)) {
            switch (type) {
                case CYCLE_RECORD:
                    CycleManager::Load(serialization, version);
                    break;

                case EQUIPMENT_RECORD:
                    EquipmentStateManager::Load(serialization);
                    break;

                case SKILL_RECORD:
                    SkillManager::Load(serialization, version);
                    break;

                case VALUE_RECORD:
                    ValueManager::Load(serialization, version);
                    break;

                case LINE_SPOKEN_RECORD:
                    DialogueManager::Load(serialization, version);
                    break;

                case STATUS_RECORD:
                    StatusManager::Load(serialization, version);
                    break;

                case POISON_RECORD:
                    AlchemyManager::Load(serialization, version);
                    break;

                case COMBATHIT_RECORD:
                    CombatManager::Load(serialization, version);
                    break;

                case MENU_COLLAPSE_RECORD:
                    MenuOptionManager::Load(serialization, version);
                    break;

                case CALLFUNCTION_RECORD:
                    CallFunctionManager::Load(serialization, version);
                    break;

                case NPC_POTION_RECORD:
                    NPCPotionManager::Load(serialization, version);
                    break;

                case ECOSYSTEM_RECORD:
                    EcosystemManager::Load(serialization, version);
                    break;

                case CONDITION_RECORD:
                    ConditionsManager::Load(serialization, version);
                    break;

                case MODEL_SWAP_RECORD:
                    ObjectManager::Load(serialization, version);
                    break;

                case IMMUNITY_RECORD:
                    ImmunityManager::Load(serialization, version);
                    break;

                case TRIGGER_RECORD:
                    TriggerManager::Load(serialization, version);
                    break;

                case ESSENTIAL_RECORD:
                    TriggerManager::LoadEssential(serialization, version);
                    break;

                case TRIGGER_CHANCE_RECORD:
                    TriggerManager::LoadChance(serialization, version);
                    break;

                case SENSES_RECORD:
                    SensesManager::Load(serialization, version);
                    break;
            }
        }

        CycleManager::RestoreEquipment();

        CycleManager::RestorePersistentUI();

        // ValueManager::Load() above already populated the player's actual Value state: safe to prime
        // HUDPersistenceMode=Always bars with it now (still covered by the load-hidden window).
        AWAUI::UIManager::GetSingleton()->PrimeAlwaysValueBars();
    }

    void Revert(SKSE::SerializationInterface*) {
        logger::info("Reverting plugin data...");

        CycleManager::ClearRuntimeState();

        EquipmentStateManager::ClearRuntimeState();

        SkillManager::ClearRuntimeState();
        SkillManager::ResetVanillaLevelProgress();

        ValueManager::ClearRuntimeState();

        DialogueManager::ClearRuntimeState();

        CombatManager::ClearRuntimeState();

        ImmunityManager::ClearRuntimeState();
        TriggerManager::ClearRuntimeState();

        StatusManager::ClearRuntimeState();

        AlchemyManager::ClearRuntimeState();

        CallFunctionManager::ClearRuntimeState();

        MenuOptionManager::ClearRuntimeState();

        NPCPotionManager::ClearRuntimeState();

        EcosystemManager::ClearRuntimeState();

        ConditionsManager::ClearRuntimeState();

        ObjectManager::ClearRuntimeState();

        // Revert happens on new game, save load, and when quitting to the main menu: destroys the persistent
        // cycles' visual state.
        AWAUI::UIManager::GetSingleton()->ResetPersistentState();

        InputManager::ResetMenuState();

        // Clears the Witcher Senses state (and stops its Scheduler task) so it doesn't leak between game sessions.
        SensesManager::ClearRuntimeState();
    }
}

void Serialization::Register() {
    auto* serialization = SKSE::GetSerializationInterface();

    serialization->SetUniqueID(SERIALIZATION_ID);

    serialization->SetSaveCallback(Save);

    serialization->SetLoadCallback(Load);

    serialization->SetRevertCallback(Revert);

    logger::info("Serialization registered");
}