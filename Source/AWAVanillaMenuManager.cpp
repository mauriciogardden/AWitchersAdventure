#include "AWAVanillaMenuManager.h"
#include "AWAReloadGate.h"

#include <string>
#include <vector>

#include "RE/M/MenuOpenCloseEvent.h"
#include "RE/U/UI.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // Filled during startup (RegisterListener before/after Install) and read-only afterwards, so it needs no lock.
    std::vector<VanillaMenuManager::MenuOpenCloseListener> listeners;

    void Dispatch(const VanillaMenuManager::MenuOpenCloseEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : listeners) {
            listener(event);
        }
    }

    class MenuOpenCloseSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event,
                                              RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (!event) {
                return RE::BSEventNotifyControl::kContinue;
            }

            VanillaMenuManager::MenuOpenCloseEvent menuEvent;
            menuEvent.menuName = event->menuName.c_str();
            menuEvent.opening = event->opening;

            Dispatch(menuEvent);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    MenuOpenCloseSink g_menuOpenCloseSink;
}

void VanillaMenuManager::RegisterListener(MenuOpenCloseListener listener) { listeners.push_back(std::move(listener)); }

void VanillaMenuManager::Install() {
    static bool installed = false;

    if (installed) {
        logger::warn("Vanilla Menu Manager already installed!");
        return;
    }

    installed = true;

    auto* ui = RE::UI::GetSingleton();

    if (!ui) {
        return;
    }

    ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_menuOpenCloseSink);

    logger::info("Vanilla Menu Manager installed");
}
