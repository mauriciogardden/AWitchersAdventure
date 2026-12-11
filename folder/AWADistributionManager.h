#pragma once

#include "RE/Skyrim.h"

// Distributes items/leveled lists into base containers (CONT), NPCs (TESNPC) and faction vendor
// chests. Replaces Container Item Distributor (CID) for what the mod needs. Config is read from
// every *_AWA.ini; ConfigManager only recognizes the section.
//
//   [Distribute:Name]                  (repeatable)
//   Container = +Container:EditorID, FormList:EditorID, Faction:EditorID, NPC:EditorID, -Container:EditorID
//   Item      = +Form:EditorID(Count), -Form:EditorID
//   Chance    = 100 | Global:EditorID  ; 0-100, rolled ONCE per container on each application
//   RequiresPlugin = +Dawnguard.esm, -Other.esp
//
// Container=/Item=/RequiresPlugin= are lists that accumulate across lines and files (alphabetical
// order of the *_AWA.ini): no prefix or '+' adds, '-' removes from the list accumulated so far.
// Chance= is a scalar; the last file that defines it wins.
//
// Changes are made to the base container in memory (never saved), so they're reapplied on every
// Load(). A vendor chest already initialized in an ongoing save only gets the change on its next
// restock/cell reset (same limitation as CID).
namespace DistributionManager {

    // Undoes what the previous call added, re-reads every [Distribute:*] and reapplies.
    // Runs at kDataLoaded and again in ReloadConfig(); safe to call repeatedly, never duplicates.
    void Load();

}
