#include "AWACycleUIController.h"

#include "AWAUIManager.h"

namespace AWACycleUI {

    Controller* Controller::GetSingleton() {
        static Controller instance;
        return &instance;
    }

    void Controller::ShowCycle(const CycleManager::Cycle& cycle, const AbilityInputConfig& ability) {
        AWAUI::UIManager::GetSingleton()->ShowCycle(cycle.name, ability, cycle.persistent, cycle.persistentDirection,
                                                    cycle.hudBackgroundColor, cycle.hudIconColor, cycle.hudHeaderColor,
                                                    cycle.hudTextColor);
    }

    void Controller::RestoreCycle(const CycleManager::Cycle& cycle, const AbilityInputConfig& ability) {
        AWAUI::UIManager::GetSingleton()->RestoreCycle(cycle.name, ability, cycle.persistentDirection,
                                                       cycle.hudBackgroundColor, cycle.hudIconColor,
                                                       cycle.hudHeaderColor, cycle.hudTextColor);
    }

}
