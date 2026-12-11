#pragma once

#include "AWACycleManager.h"

namespace AWACycleUI {
    class Controller {
    public:
        static Controller* GetSingleton();

        void ShowCycle(const CycleManager::Cycle& cycle, const AbilityInputConfig& ability);

        void RestoreCycle(const CycleManager::Cycle& cycle, const AbilityInputConfig& ability);
    };
}
