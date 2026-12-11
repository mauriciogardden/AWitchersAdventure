#include "AWAFormUtils.h"

#include <cstdint>
#include <string>

#include "RE/Skyrim.h"
#include "RE/T/TESDataHandler.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace FormUtils {
    RE::TESForm* ResolveForm(const AbilityInputConfig& ability) {
        // EditorID= takes priority over FormID=/PluginName= when set (see the warning on
        // AbilityInputConfig::editorID about collision risk).
        if (!ability.editorID.empty()) {
            auto* form = LookupRef<RE::TESForm>(ability.editorID);

            if (!form) {
                logger::error("Could not resolve '{}' from EditorID '{}'", ability.name, ability.editorID);

                return nullptr;
            }

            return form;
        }

        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            logger::error("TESDataHandler unavailable");
            return nullptr;
        }

        auto* form = dataHandler->LookupForm(ability.formID, ability.pluginName);

        if (!form) {
            logger::error("Could not resolve '{}' ({:08X}) from {}", ability.name, ability.formID, ability.pluginName);

            return nullptr;
        }

        return form;
    }

    AbilityType DetectAbilityType(RE::TESForm* form) {
        if (!form) {
            return AbilityType::Unknown;
        }

        if (form->As<RE::TESShout>()) {
            return AbilityType::Shout;
        }

        // Covers regular Spell, Power/LesserPower, Disease, Voice etc: all SpellItem, and all behave the same for
        // our system (cast via magic caster / EquipSpell).
        if (form->As<RE::SpellItem>()) {
            return AbilityType::Spell;
        }

        if (auto* alchemyItem = form->As<RE::AlchemyItem>()) {
            return alchemyItem->IsPoison() ? AbilityType::Poison : AbilityType::Potion;
        }

        // Covers regular weapons and staves: both are TESObjectWEAP and behave the same for our system (equip via
        // EquipObject).
        if (form->As<RE::TESObjectWEAP>()) {
            return AbilityType::Weapon;
        }

        return AbilityType::Unknown;
    }

    bool ParseFormIDField(const std::string& value, RE::FormID& outFormID, std::string& outPlugin) {
        if (value.find('|') != std::string::npos) {
            std::string plugin;
            RE::FormID formID = 0;

            if (!ConfigUtils::ParsePluginFormRef(value, plugin, formID)) {
                return false;
            }

            outFormID = formID;
            outPlugin = std::move(plugin);

            return true;
        }

        try {
            auto parsed = std::stoull(value, nullptr, 16);

            if (parsed > 0xFFFFFFFFull) {
                return false;
            }

            outFormID = static_cast<RE::FormID>(parsed);
        } catch (...) {
            return false;
        }

        return true;
    }

    std::string GetNativeName(RE::TESForm* form) {
        if (!form) {
            return {};
        }

        auto* fullName = form->As<RE::TESFullName>();

        if (!fullName) {
            return {};
        }

        return std::string{fullName->GetFullName()};
    }

    std::string ResolveReferenceName(const AbilityReference& ref) {
        if (ref.type == "Ability") {
            return ref.editorID;
        }

        return "__Direct_" + ref.type + ":" + ref.editorID;
    }

    bool FormHasKeyword(RE::TESForm* form, RE::BGSKeyword* keyword) {
        if (!form || !keyword) {
            return false;
        }

        if (auto* keywordForm = form->As<RE::BGSKeywordForm>()) {
            if (keywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        if (auto* spell = form->As<RE::SpellItem>()) {
            for (auto& effect : spell->effects) {
                if (!effect || !effect->baseEffect) {
                    continue;
                }

                if (auto* effectKeywordForm = effect->baseEffect->As<RE::BGSKeywordForm>()) {
                    if (effectKeywordForm->HasKeyword(keyword)) {
                        return true;
                    }
                }
            }
        }

        return false;
    }
}
