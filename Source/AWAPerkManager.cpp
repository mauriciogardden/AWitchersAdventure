#include "AWAPerkManager.h"

#include <mutex>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "RE/B/BGSEntryPointFunctionDataOneValue.h"
#include "RE/B/BGSEntryPointPerkEntry.h"
#include "RE/B/BGSPerk.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESForm.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Validation/cast common to all entry accessors: non-null perk, index inside perkEntries, and the entry at that
    // position really being an Entry Point (kEntryPoint). It does NOT check the function type yet: GetEntryFunction()
    // needs this even when the function is NOT single-value (ex: kAddLeveledList), unlike ResolveOneValueEntry, which
    // only makes sense for kOneValue.
    RE::BGSEntryPointPerkEntry* ResolveEntryPointEntry(RE::BGSPerk* perk, std::size_t index) {
        if (!perk) {
            return nullptr;
        }

        if (index >= perk->perkEntries.size()) {
            return nullptr;
        }

        auto* entry = perk->perkEntries[index];

        if (!entry || entry->GetType() != RE::PERK_ENTRY_TYPE::kEntryPoint) {
            return nullptr;
        }

        return static_cast<RE::BGSEntryPointPerkEntry*>(entry);
    }

    // Shared validation/cast behind GetEntryValue/SetEntryValue: returns nullptr (no logging here, callers decide)
    // for a null perk, an out-of-range index, a non-Entry-Point entry at that position, or an Entry Point function
    // whose data isn't a single float.
    RE::BGSEntryPointFunctionDataOneValue* ResolveOneValueEntry(RE::BGSPerk* perk, std::size_t index) {
        auto* entryPointEntry = ResolveEntryPointEntry(perk, index);

        if (!entryPointEntry) {
            return nullptr;
        }

        auto* functionData = entryPointEntry->functionData;

        if (!functionData ||
            functionData->GetType() != RE::BGSEntryPointFunctionData::ENTRY_POINT_FUNCTION_DATA::kOneValue) {
            return nullptr;
        }

        return static_cast<RE::BGSEntryPointFunctionDataOneValue*>(functionData);
    }

    struct ResolvedPerkDescriptionGate {
        RE::BGSPerk* perk = nullptr;
        RE::EffectSetting* effect = nullptr;
        bool blockWhileOwned = true;
    };

    // Rebuilt by InstallPerks() (kDataLoaded and ReloadConfig()) and read by SyncDescriptionGates() whenever perk
    // ownership changes, so access is locked.
    std::mutex gatesMutex;
    std::vector<ResolvedPerkDescriptionGate> descriptionGates;
}

bool PerkManager::GetEntryValue(RE::BGSPerk* perk, std::size_t index, float& outValue) {
    auto* oneValue = ResolveOneValueEntry(perk, index);

    if (!oneValue) {
        return false;
    }

    outValue = oneValue->data;

    return true;
}

bool PerkManager::SetEntryValue(RE::BGSPerk* perk, std::size_t index, float value) {
    auto* oneValue = ResolveOneValueEntry(perk, index);

    if (!oneValue) {
        return false;
    }

    oneValue->data = value;

    return true;
}

bool PerkManager::GetEntryFunction(RE::BGSPerk* perk, std::size_t index,
                                   RE::BGSEntryPointPerkEntry::Function& outFunction) {
    auto* entryPointEntry = ResolveEntryPointEntry(perk, index);

    if (!entryPointEntry) {
        return false;
    }

    outFunction = entryPointEntry->entryData.function.get();

    return true;
}

void PerkManager::InstallPerks() {
    std::vector<ResolvedPerkDescriptionGate> newGates;

    for (auto& perkConfig : ConfigManager::GetMutablePerks()) {
        auto* perk = FormUtils::LookupRef<RE::BGSPerk>(perkConfig.name);

        if (!perk) {
            ConfigLog::Get()->warn("Perk '{}': no Perk form found with this EditorID, ignoring", perkConfig.name);
            continue;
        }

        for (std::size_t i = 0; i < perkConfig.defaultValue.size(); i++) {
            if (!perkConfig.defaultValue[i]) {
                continue;
            }

            ConfigUtils::ResolveNumericValue(*perkConfig.defaultValue[i]);

            float resolvedValue = ConfigUtils::GetNumericValue(*perkConfig.defaultValue[i]);

            if (!SetEntryValue(perk, i, resolvedValue)) {
                ConfigLog::Get()->warn(
                    "Perk '{}': DefaultValue position {} isn't a single-value Entry Point Perk Entry (or is out of "
                    "range), ignoring it",
                    perkConfig.name, i);
            }
        }

        for (const auto& gate : perkConfig.descriptionGates) {
            auto* gateEffect = FormUtils::LookupRef<RE::EffectSetting>(gate.effectName);

            if (!gateEffect) {
                ConfigLog::Get()->warn(
                    "Perk '{}': BlockEffectDescription references unknown MagicEffect '{}', skipping", perkConfig.name,
                    gate.effectName);
                continue;
            }

            MagicManager::RegisterDescriptionTarget(gateEffect);
            newGates.push_back({perk, gateEffect, gate.blockWhileOwned});
        }

        ConfigLog::Get()->info("Perk '{}' resolved", perkConfig.name);
    }

    {
        std::lock_guard lock(gatesMutex);

        descriptionGates = std::move(newGates);
    }

    SyncDescriptionGates();
}

void PerkManager::SyncDescriptionGates() {
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return;
    }

    // Copied under the lock; SetDescriptionBlocked() runs after releasing it.
    std::vector<ResolvedPerkDescriptionGate> gates;

    {
        std::lock_guard lock(gatesMutex);

        gates = descriptionGates;
    }

    for (const auto& gate : gates) {
        bool hasPerk = gate.perk && player->HasPerk(gate.perk);

        MagicManager::SetDescriptionBlocked(gate.effect, hasPerk == gate.blockWhileOwned);
    }
}
