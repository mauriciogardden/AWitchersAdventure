#include "AWAEquipUtils.h"

#include <mutex>

#include "RE/T/TESDataHandler.h"
#include "SKSE/SKSE.h"

namespace {
    RE::BGSEquipSlot* leftSlot = nullptr;
    RE::BGSEquipSlot* rightSlot = nullptr;
    RE::BGSEquipSlot* voiceSlot = nullptr;

    std::once_flag resolveFlag;

    constexpr RE::FormID LEFT_HAND_SLOT = 0x00013F43;
    constexpr RE::FormID RIGHT_HAND_SLOT = 0x00013F42;

    // Not yet confirmed 100% against xEdit/CK. Revisit if the Voice slot doesn't equip correctly.
    constexpr RE::FormID VOICE_SLOT = 0x00013F45;

    RE::BGSEquipSlot* LookupSlot(RE::TESDataHandler* dataHandler, RE::FormID formID) {
        auto* form = dataHandler->LookupForm(formID, "Skyrim.esm");

        return form ? form->As<RE::BGSEquipSlot>() : nullptr;
    }

    // Resolved once, thread-safely. Like before, it isn't retried if TESDataHandler isn't available the first time.
    void EnsureResolved() {
        std::call_once(resolveFlag, [] {
            auto* dataHandler = RE::TESDataHandler::GetSingleton();

            if (!dataHandler) {
                return;
            }

            leftSlot = LookupSlot(dataHandler, LEFT_HAND_SLOT);
            rightSlot = LookupSlot(dataHandler, RIGHT_HAND_SLOT);
            voiceSlot = LookupSlot(dataHandler, VOICE_SLOT);

            if (!leftSlot || !rightSlot) {
                SKSE::log::error("Could not resolve the Left/Right hand equip slots ({:08X}/{:08X})", LEFT_HAND_SLOT,
                                 RIGHT_HAND_SLOT);
            }

            if (!voiceSlot) {
                // A Voice failure doesn't break Left/RightHand: it only logs, since this FormID hasn't been
                // confirmed 100% yet.
                SKSE::log::error(
                    "Could not resolve Voice equip slot ({:08X}) -- Slot=Voice will not work until this is fixed",
                    VOICE_SLOT);
            }
        });
    }
}

RE::BGSEquipSlot* EquipUtils::GetEquipSlot(EquipSlot hand) {
    EnsureResolved();

    switch (hand) {
        case EquipSlot::LeftHand:
            return leftSlot;

        case EquipSlot::RightHand:
            return rightSlot;

        case EquipSlot::Voice:
            return voiceSlot;

        default:
            return leftSlot;
    }
}
