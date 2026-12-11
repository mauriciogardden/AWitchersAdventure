#pragma once

#include <string>
#include <string_view>

#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "RE/T/TESDataHandler.h"

namespace FormUtils {
    RE::TESForm* ResolveForm(const AbilityInputConfig& ability);

    // Detects the AbilityType from the resolved form (Staff counts as Weapon, Power as Spell;
    // Potion vs Poison comes from AlchemyItem::IsPoison()).
    // Returns AbilityType::Unknown for unsupported forms or nullptr.
    AbilityType DetectAbilityType(RE::TESForm* form);

    // The form's native Name (TESFullName), used as the default AbilityInputConfig::displayName
    // when DisplayName= isn't set. Empty if the form is null or has no TESFullName.
    std::string GetNativeName(RE::TESForm* form);

    // Maps an AbilityReference to the AbilityInputConfig::name to look up in ConfigManager:
    // "Ability:Name" -> Name; a direct form reference -> the name AbilityManager::InstallAbilities()
    // synthesized for it. Always use this; never build "__Direct_" names by hand.
    std::string ResolveReferenceName(const AbilityReference& ref);

    // Form.HasKeyword() for weapons and spells. Spells have no keywords of their own,
    // so any effect carrying the keyword counts as a match.
    bool FormHasKeyword(RE::TESForm* form, RE::BGSKeyword* keyword);

    // Resolves a form reference from any .ini field: "EditorID" or "Plugin.esp|0xFORMID"
    // (the '|' tells them apart). Returns nullptr if not found or not a T.
    // Every .ini-driven lookup should go through here, since some forms (Sound Descriptors,
    // Regions, Locations...) have no EditorID at runtime and need the plugin|FormID form.
    template <class T>
    T* LookupRef(std::string_view ref) {
        const std::string text(ref);

        if (text.find('|') == std::string::npos) {
            return RE::TESForm::LookupByEditorID<T>(text);
        }

        std::string plugin;
        RE::FormID formID = 0;

        if (!ConfigUtils::ParsePluginFormRef(text, plugin, formID)) {
            return nullptr;
        }

        auto* dataHandler = RE::TESDataHandler::GetSingleton();

        return dataHandler ? dataHandler->LookupForm<T>(formID, plugin) : nullptr;
    }

    // Parses a FormID= style field:
    //   "Plugin.esp|0x00ABCDEF" -> sets outFormID and outPlugin
    //   "0x00ABCDEF"            -> sets only outFormID (plugin stays whatever PluginName= set)
    // Returns false and leaves the outputs untouched if the text is invalid.
    bool ParseFormIDField(const std::string& value, RE::FormID& outFormID, std::string& outPlugin);
}
