#pragma once

#include <string>
#include <string_view>

#include "RE/Skyrim.h"

// Small helpers shared by the Prisma UI owners (Settings/Skill/Alchemy menus and the HUD).
namespace UIUtils {

    // Escapes 'text' so it can sit inside a JS string literal delimited by 'quote' (' by default, or "): backslash and
    // the quote get a backslash, '\r' is dropped and '\n' becomes \n. The content always comes from our own .ini/CK
    // data (DisplayName=, native names...), never from player input: this is about not breaking the generated JS on an
    // apostrophe/backslash, not a security boundary.
    inline std::string EscapeJsString(std::string_view text, char quote = '\'') {
        std::string out;
        out.reserve(text.size());

        for (char c : text) {
            if (c == quote || c == '\\') {
                out += '\\';
            }

            if (c == '\r') {
                continue;
            }

            if (c == '\n') {
                out += "\\n";
                continue;
            }

            out += c;
        }

        return out;
    }

        // True se algum menu "de verdade" do Skyrim está aberto (inventário, journal, console, diálogo, barter, mapa...).
    // HUD/Cursor/Fader e afins ficam de fora de propósito (estão sempre abertos).
    inline bool IsBlockingSkyrimMenuOpen() {
        auto* ui = RE::UI::GetSingleton();

        if (!ui) {
            return false;
        }

        static const char* const kBlockingMenus[] = {
            "InventoryMenu",   "MagicMenu",     "ContainerMenu",    "BarterMenu",   "GiftMenu",
            "Journal Menu",    "MapMenu",       "TweenMenu",        "StatsMenu",    "LevelUp Menu",
            "Console",         "Dialogue Menu", "Lockpicking Menu", "BookMenu",     "Crafting Menu",
            "Sleep/Wait Menu", "Loading Menu",  "MessageBoxMenu",   "RaceSex Menu", "TutorialMenu",
            "MainMenu",        "Training Menu", "FavoritesMenu",    "Credits Menu", "Mist Menu"};

        for (const char* name : kBlockingMenus) {
            if (ui->IsMenuOpen(name)) {
                return true;
            }
        }

        return false;
    }

}  // namespace UIUtils
