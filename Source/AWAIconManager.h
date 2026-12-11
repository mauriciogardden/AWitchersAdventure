#pragma once

#include <string>

#include "AWAConfigManager.h"

namespace IconManager {

    void Initialize();

    std::string ResolveIcon(RE::TESForm* form, const AbilityInputConfig& ability);

    // Keyword-based Icon only (see [Icon:Name] in the .ini). Empty if no [Icon:] matched; no
    // per-AbilityType default fallback, which only makes sense inside the Ability system.
    // For systems outside Abilities that need a form's icon without an AbilityInputConfig
    // (ex: AlchemyMenu resolving potion/oil/ingredient icons).
    std::string ResolveKeywordIcon(RE::TESForm* form);

}
