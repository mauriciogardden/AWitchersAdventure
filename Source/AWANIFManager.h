#pragma once

#include <string>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// Runtime NIF editing, driven by [Nif:Name] in the *_AWA.ini (ex: AWitchersAdventure_Nifs_AWA.ini).
// A [Nif:] says WHO receives it (Base=/Keyword=), WHICH shape (Shape=, empty = every shape of the
// 3D) and WHAT changes (Texture=, Alpha=, EmissiveColor=, EmissiveMultiple=). Firing is automatic:
// every time a ref's 3D loads, the rules matching it are applied.
namespace NifManager {

    // Resolves Base/Keyword/Alpha(Global)/EmissiveMultiple(Global) of the [Nif:] sections read by
    // ConfigManager. Runs at kDataLoaded (after ConfigManager::Load()) and in ReloadConfig(); safe
    // to call repeatedly.
    void ResolveConfig();

    // Installs the Load3D hook. Runs once (kDataLoaded); not part of ReloadConfig().
    void Install();

    // Applies EVERY rule matching 'ref' (Base=/Keyword=) to its current 3D. Safe from any thread:
    // the real work goes to the main thread via TaskInterface.
    void ApplyToRef(RE::TESObjectREFR* ref);

    // Applies ONE specific rule (by [Nif:Name]) to 'ref', ignoring Base=/Keyword= (only Shape= and
    // the edit fields apply). For future use: a native Papyrus function / Trigger Function:.
    // Returns false if the rule doesn't exist or 'ref' has no 3D.
    bool ApplyRuleToRef(RE::TESObjectREFR* ref, const std::string& ruleName);
}
