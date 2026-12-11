#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace ValueManager {

    // Fired whenever ModifyValue() actually changes an actor's effective value (clamped to
    // [Min,Max]). oldValue/newValue are the same clamped numbers GetValue() would return, not the
    // raw (possibly overflowing) accumulator. Compare them to tell increase from decrease.
    struct ValueChangeEvent {
        std::string valueName;
        RE::Actor* actor = nullptr;
        float oldValue = 0.0f;
        float newValue = 0.0f;
    };

    using ValueChangeListener = std::function<void(const ValueChangeEvent&)>;

    // Fired when an actor's effective value crosses into/out of one of the Value's Threshold=
    // ranges; minValue/maxValue identify the range as written in that Threshold= line. Only one
    // range is active at a time (the first matching), so an Enter for a new range always follows
    // an Exit for the previous one, never alone.
    struct ValueThresholdEvent {
        std::string valueName;
        RE::Actor* actor = nullptr;
        float minValue = 0.0f;
        float maxValue = 0.0f;

        // true = ValueThresholdEnter (just entered this range), false = ValueThresholdExit (just left it).
        bool entered = false;
    };

    using ValueThresholdListener = std::function<void(const ValueThresholdEvent&)>;

    // Fired whenever a change pushes the raw value further past maxValue than before. 'excess' is
    // just that increase (the same number Overflow=Damage(...)'s expression sees), not the total
    // accumulated excess. Fires whether or not an Overflow=Damage(...) entry is configured.
    struct ValueOverflowEvent {
        std::string valueName;
        RE::Actor* actor = nullptr;
        float excess = 0.0f;
    };

    using ValueOverflowListener = std::function<void(const ValueOverflowEvent&)>;

    // Static (per-.ini, not per-actor) HUD config for one Value with HUD=true: everything
    // AWAUIManager needs to build and position that Value's bar, without depending on
    // ValueManager's internal ResolvedValue. Snapshotted in LoadValues() and kept current by RefreshHUD(); doesn't
    // change at runtime (the bar fill itself comes from ValueChangeEvent).
    struct ValueHUDInfo {
        std::string name;
        std::string hudName;
        std::string hudValueColor;
        std::string hudBackgroundColor;
        std::string hudIconColor;
        std::string iconPath;

        float minValue = 0.0f;
        float maxValue = 0.0f;
        float defaultValue = 0.0f;

        // "always" / "vanilla" / "flash" (see ValueConfig::hudPersistenceMode)
        std::string persistenceMode = "vanilla";
        float positionX = 1.0f;
        float positionY = 50.0f;
        float scale = 1.0f;

        // "leftup" / "rightdown" / "off" (see ValueConfig::hudIconMode)
        std::string iconMode = "leftup";

        // "horizontal" / "vertical" (see ValueConfig::hudDirection)
        std::string direction = "horizontal";

        // HUDGlowRange=/HUDGlowColor= (see ValueConfig::hasHudGlow). When hasGlow, the bar pulses
        // while the effective value is in [glowMin,glowMax] (inclusive); empty glowColor = default red.
        bool hasGlow = false;
        float glowMin = 0.0f;
        float glowMax = 0.0f;
        std::string glowColor;
    };

    // Every Value with HUD=true, in .ini order. Safe after LoadValues(); meant to be read once
    // (ex: to build every bar at UI startup), not polled. Returned by value: LoadValues() rebuilds the list on
    // reload while the UI may be reading it.
    std::vector<ValueHUDInfo> GetHUDValues();

    // Notified on every effective value change (increase and decrease; inspect oldValue/newValue).
    // Safe to call any time after LoadValues().
    void RegisterListener(ValueChangeListener listener);

    // Notified on every ValueThresholdEnter/Exit (a listener that only cares about one direction
    // can check whether GetValue() falls inside [minValue,maxValue]). Safe after LoadValues().
    void RegisterThresholdListener(ValueThresholdListener listener);

    // Notified on every ValueOverflow. Safe after LoadValues().
    void RegisterOverflowListener(ValueOverflowListener listener);

    // Fired by RefreshHUD() once per HUD Value, with its full, already-updated info (persistence mode,
    // icon mode, direction, position, scale, min/max/default).
    using ValueHUDListener = std::function<void(const ValueHUDInfo&)>;
    void RegisterHUDListener(ValueHUDListener listener);

    // Re-pushes every HUD Value's current ValueHUDInfo to the HUD listeners, so the bars pick up what
    // LoadValues() just resolved from the Globals behind HUDPersistenceMode=/HUDIconMode=/HUDDirection=/
    // HUDPosition*=/HUDScale=/Min/Max/Default. Call right after LoadValues() on a config reload (see
    // ReloadConfig() in plugin.cpp); a no-op until a listener (the HUD) is registered.
    void RefreshHUD();

    // Resolves [Value:...] sections: compiles every Rule= expression and resolves every
    // Threshold=/Overflow= effect reference (Ability:/Keyword:/Perk:/Spell:). Call at kDataLoaded,
    // after ConfigManager::Load().
    void LoadValues();

    // Registers every CombatManager/MagicManager/AlchemyManager listener and the Every() tick
    // task, unconditionally and once (guarded internally), regardless of which Rule= types the
    // loaded Values use, so a future .ini hot-reload adding a new type still works. Call at
    // kDataLoaded, after LoadValues() and CombatManager::Install()/SchedulerManager::Initialize().
    void Install();

    // Feeds every DrinkPotion Rule= across all Values. Registered as an
    // AlchemyManager::RegisterListener callback in Install() (only if a Rule=DrinkPotion exists);
    // public in case something needs to feed it directly.
    void OnDrinkPotion(RE::Actor* actor, RE::AlchemyItem* potion, float magnitude, float duration,
                       std::int32_t goldValue);

    // Feeds every Poisoned Rule= across all Values. 'victim' received the poison (and owns the
    // Value); the other numbers are like OnDrinkPotion's, taken from the poison. Registered as an
    // AlchemyManager::RegisterPoisonedListener callback in Install().
    void OnPoisoned(RE::Actor* victim, RE::AlchemyItem* poison, float magnitude, float duration,
                    std::int32_t goldValue);

    // Current effective (clamped to [Min,Max]) value for actor, or 0.0f if the actor never touched
    // this Value or valueName doesn't exist.
    float GetValue(RE::Actor* actor, const std::string& valueName);

    // GetValue as a 0-100 percentage of [Min,Max]: (GetValue - Min)/(Max-Min)*100. Backs a "%"
    // threshold on HasAWAValue= (see ValueCondition::isPercent). Returns 0.0f in the same cases as
    // GetValue, and when Max == Min (a Value with no real range).
    float GetValuePercent(RE::Actor* actor, const std::string& valueName);

    // Sets actor's raw value to newValue (still floored to Min) through the same ModifyValue() path
    // as every other change, so Threshold=/Overflow= effects, ValueChangeEvent and
    // ValueOverflowEvent fire as if it had happened naturally. No-op if valueName doesn't exist.
    void SetValue(RE::Actor* actor, const std::string& valueName, float newValue);

    // Persists every tracked actor (player included). NPC state is cleared the moment they unload
    // (TESObjectLoadedEvent sink in the .cpp), so only actors still relevant at save time reach here.
    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version);

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t version);

    void ClearRuntimeState();

    // True if a [Value:valueName] exists.
    bool Exists(const std::string& valueName);

}