#pragma once

// Re-reads every *_AWA.ini (+ AWAUserSettings.ini) and rebuilds everything derived from it,
// without touching anything that must run only once per process (engine hooks, one-time listener
// registration). Defined in plugin.cpp (which needs almost every manager's header); declared here
// so other translation units (ex: the settings menu's "setGlobal" JS listener) can call it.
void ReloadConfig();
