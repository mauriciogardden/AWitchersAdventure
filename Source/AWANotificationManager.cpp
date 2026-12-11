#include "AWANotificationManager.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "RE/B/BSTSmartPointer.h"
#include "RE/I/IMessageBoxCallback.h"
#include "RE/M/MessageBoxData.h"
#include "RE/M/MessageBoxMenu.h"
#include "RE/M/Misc.h"
#include "RE/S/SendHUDMessage.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    // The [Notifications] section lives in the main AWitchersAdventure.ini (it used to be a separate
    // AWitchersAdventureNotifications.ini). The loop below only reads that one section and skips every other.
    constexpr auto NOTIFICATION_FILE = "Data/AWitchersAdventure.ini";

    // Guards the message texts (static members of NotificationManager): Initialize() rewrites them while Show() can be
    // called from any thread.
    std::mutex textMutex;

    std::string LowerKey(std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        return text;
    }

    void ReplaceAll(std::string& text, std::string_view placeholder, const std::string& value) {
        for (std::size_t pos = text.find(placeholder); pos != std::string::npos;
             pos = text.find(placeholder, pos + value.size())) {
            text.replace(pos, placeholder.size(), value);
        }
    }

    // Custom message names already reported as missing (so a Function:Notify firing on every hit logs once).
    // Guarded by textMutex.
    std::unordered_set<std::string> warnedMissingCustom;

    std::string SubstituteAbility(const std::string& templateText, const std::string& abilityDisplayName) {
        constexpr std::string_view placeholder = "{ability}";

        std::string text = templateText;

        if (auto pos = text.find(placeholder); pos != std::string::npos) {
            text.replace(pos, placeholder.size(), abilityDisplayName);
        }

        return text;
    }

    // Calls the engine's MessageBoxMenu::Create directly, picking the Address Library ID by game version. The
    // CommonLib installed in this project still uses the old ID (52270, only valid up to AE 1.6.1129) and the plugin
    // died with "Failed to find the id within address library: 52270" when showing the Yes/No prompt (AE >= 1.6.1130
    // uses 442726).
    bool CreateMessageBox(RE::BSString& message, const RE::BSTSmartPointer<RE::IMessageBoxCallback>& callback,
                          std::uint8_t buttonPressOffset, std::int32_t warningType, std::int32_t menuDepth,
                          const RE::BSTArray<RE::BSString>& buttons) {
        using func_t = bool(RE::BSString&, const RE::BSTSmartPointer<RE::IMessageBoxCallback>&, std::uint8_t,
                            std::int32_t, std::int32_t, const RE::BSTArray<RE::BSString>&);

        static const bool olderAE =
            REL::Module::get().version().compare(REL::Version(1, 6, 1130, 0)) == std::strong_ordering::less;

        static REL::Relocation<func_t> func{RELOCATION_ID(51421, olderAE ? 52270 : 442726)};

        return func(message, callback, buttonPressOffset, warningType, menuDepth, buttons);
    }

    // IMessageBoxCallback::Run receives the pressed button's index (buttonPressOffset + index in buttonText).
    // ShowYesNo passes offset 0, so 0 == first button (Yes). Revisit if Yes/No ever comes out swapped in-game.
    class YesNoCallback : public RE::IMessageBoxCallback {
    public:
        explicit YesNoCallback(std::function<void(bool)> callback) : callback(std::move(callback)) {}

        void Run(std::uint8_t button) override {
            if (callback) {
                callback(button == 0);
            }
        }

    private:
        std::function<void(bool)> callback;
    };
}

namespace AWANotification {
    std::string NotificationManager::spellNotKnownText = "I have not learned this spell yet.";

    std::string NotificationManager::shoutNotKnownText = "I have not learned this shout yet.";

    std::string NotificationManager::weaponNotOwnedText = "I do not possess this weapon.";

    std::string NotificationManager::potionNotOwnedText = "I do not possess this potion.";

    std::string NotificationManager::cycleUnavailableText = "I have not mastered any abilities in this cycle.";

    std::string NotificationManager::cannotUseWhileSwimmingText = "I cannot do this while swimming.";

    std::string NotificationManager::cannotUseWhileRidingMountText = "I cannot do this while riding.";

    std::string NotificationManager::cannotApplyPoisonOnBothHandsText =
        "I don't have enough poison to apply to both my weapons.";

    std::string NotificationManager::poisonApplyPromptText = "Apply {ability} to your weapon?";

    std::string NotificationManager::lastPoisonApplyPromptText = "Last {ability} in my inventory. Apply to my weapon?";

    std::string NotificationManager::yesButtonText = "$Yes";

    std::string NotificationManager::noButtonText = "$No";

    std::string NotificationManager::cannotUseWhileInCombatText = "I cannot do this while there are enemies nearby.";
    std::string NotificationManager::cannotUseWithWeaponDrawnText = "I cannot do this with my weapon drawn.";
    std::string NotificationManager::cannotUseWhileJumpingText = "I cannot do this while jumping.";
    std::string NotificationManager::cannotUseWhileSittingText = "I cannot do this while sitting.";
    std::string NotificationManager::cannotUseWhileSneakingText = "I cannot do this while sneaking.";
    std::string NotificationManager::nothingFromCreatureText = "Could not get anything from this creature.";
    std::string NotificationManager::monstersNearbyText = "There are monsters nearby";
    std::string NotificationManager::notEnoughHealthText = "I don't have enough Health";
    std::string NotificationManager::notEnoughStaminaText = "I don't have enough Stamina";
    std::string NotificationManager::notEnoughMagickaText = "I don't have enough Magicka";

    std::unordered_map<std::string, std::string> NotificationManager::customTexts;

    void NotificationManager::Initialize() {
        if (!std::filesystem::exists(NOTIFICATION_FILE)) {
            ConfigLog::Get()->info("Notification file not found. Using default messages.");
            return;
        }

        std::ifstream file(NOTIFICATION_FILE);

        if (!file.is_open()) {
            ConfigLog::Get()->warn("Could not open notification file.");
            return;
        }

        std::lock_guard lock(textMutex);

        customTexts.clear();
        warnedMissingCustom.clear();

        std::string line;
        std::string currentSection;

        while (std::getline(file, line)) {
            ConfigUtils::Trim(line);

            if (line.empty()) continue;

            if (line[0] == ';' || line[0] == '#') continue;

            if (line.front() == '[' && line.back() == ']') {
                currentSection = line.substr(1, line.size() - 2);
                ConfigUtils::Trim(currentSection);
                continue;
            }

            if (currentSection != "Notifications") continue;

            auto equals = line.find('=');

            if (equals == std::string::npos) continue;

            std::string key = line.substr(0, equals);
            std::string value = line.substr(equals + 1);

            ConfigUtils::Trim(key);
            ConfigUtils::Trim(value);

            if (ConfigUtils::KeyEquals(key, "SpellNotKnown"))
                spellNotKnownText = value;
            else if (ConfigUtils::KeyEquals(key, "ShoutNotKnown"))
                shoutNotKnownText = value;
            else if (ConfigUtils::KeyEquals(key, "WeaponNotOwned"))
                weaponNotOwnedText = value;
            else if (ConfigUtils::KeyEquals(key, "PotionNotOwned"))
                potionNotOwnedText = value;
            else if (ConfigUtils::KeyEquals(key, "CycleUnavailable"))
                cycleUnavailableText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileSwimming"))
                cannotUseWhileSwimmingText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileRidingMount"))
                cannotUseWhileRidingMountText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotApplyPoisonOnBothHands"))
                cannotApplyPoisonOnBothHandsText = value;
            else if (ConfigUtils::KeyEquals(key, "PoisonApplyPrompt"))
                poisonApplyPromptText = value;
            else if (ConfigUtils::KeyEquals(key, "LastPoisonApplyPrompt"))
                lastPoisonApplyPromptText = value;
            else if (ConfigUtils::KeyEquals(key, "Yes"))
                yesButtonText = value;
            else if (ConfigUtils::KeyEquals(key, "No"))
                noButtonText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileInCombat"))
                cannotUseWhileInCombatText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWithWeaponDrawn"))
                cannotUseWithWeaponDrawnText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileJumping"))
                cannotUseWhileJumpingText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileSitting"))
                cannotUseWhileSittingText = value;
            else if (ConfigUtils::KeyEquals(key, "CannotUseWhileSneaking"))
                cannotUseWhileSneakingText = value;
            else if (ConfigUtils::KeyEquals(key, "NothingFromCreature"))
                nothingFromCreatureText = value;
            else if (ConfigUtils::KeyEquals(key, "MonstersNearby"))
                monstersNearbyText = value;
            else if (ConfigUtils::KeyEquals(key, "NotEnoughHealth"))
                notEnoughHealthText = value;
            else if (ConfigUtils::KeyEquals(key, "NotEnoughStamina"))
                notEnoughStaminaText = value;
            else if (ConfigUtils::KeyEquals(key, "NotEnoughMagicka"))
                notEnoughMagickaText = value;
            else
                customTexts[LowerKey(key)] = value;
        }

        ConfigLog::Get()->info("NotificationManager initialized.");
    }

    void NotificationManager::Show(Type type) {
        // The text is copied under the lock and shown after releasing it.
        std::string text;

        // The "not enough <resource>" messages were shown by MagicManager with the emphasis flag set explicitly: kept
        // exactly as they were.
        bool emphasize = false;

        {
            std::lock_guard lock(textMutex);

            switch (type) {
                case Type::SpellNotKnown:
                    text = spellNotKnownText;
                    break;

                case Type::ShoutNotKnown:
                    text = shoutNotKnownText;
                    break;

                case Type::WeaponNotOwned:
                    text = weaponNotOwnedText;
                    break;

                case Type::PotionNotOwned:
                    text = potionNotOwnedText;
                    break;

                case Type::CycleUnavailable:
                    text = cycleUnavailableText;
                    break;

                case Type::CannotUseWhileSwimming:
                    text = cannotUseWhileSwimmingText;
                    break;

                case Type::CannotUseWhileRidingMount:
                    text = cannotUseWhileRidingMountText;
                    break;

                case Type::CannotApplyPoisonOnBothHands:
                    text = cannotApplyPoisonOnBothHandsText;
                    break;

                case Type::CannotUseWhileInCombat:
                    text = cannotUseWhileInCombatText;
                    break;

                case Type::CannotUseWithWeaponDrawn:
                    text = cannotUseWithWeaponDrawnText;
                    break;

                case Type::CannotUseWhileJumping:
                    text = cannotUseWhileJumpingText;
                    break;

                case Type::CannotUseWhileSitting:
                    text = cannotUseWhileSittingText;
                    break;

                case Type::CannotUseWhileSneaking:
                    text = cannotUseWhileSneakingText;
                    break;

                case Type::NothingFromCreature:
                    text = nothingFromCreatureText;
                    break;

                case Type::MonstersNearby:
                    text = monstersNearbyText;
                    break;

                case Type::NotEnoughHealth:
                    text = notEnoughHealthText;
                    emphasize = true;
                    break;

                case Type::NotEnoughStamina:
                    text = notEnoughStaminaText;
                    emphasize = true;
                    break;

                case Type::NotEnoughMagicka:
                    text = notEnoughMagickaText;
                    emphasize = true;
                    break;
            }
        }

        if (emphasize) {
            RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, true);
        } else {
            RE::SendHUDMessage::ShowHUDMessage(text.c_str());
        }
    }

    void NotificationManager::ShowCustom(const std::string& name, const std::string& targetName,
                                         const std::string& sourceName) {
        std::string text;

        {
            std::lock_guard lock(textMutex);

            auto it = customTexts.find(LowerKey(name));

            if (it == customTexts.end()) {
                if (warnedMissingCustom.insert(LowerKey(name)).second) {
                    logger::warn("NotificationManager: no '{}=' entry in [Notifications], nothing to show", name);
                }

                return;
            }

            text = it->second;
        }

        ReplaceAll(text, "{target}", targetName);
        ReplaceAll(text, "{source}", sourceName);

        RE::SendHUDMessage::ShowHUDMessage(text.c_str());
    }

    void NotificationManager::ShowYesNo(const std::string& bodyText, std::function<void(bool)> callback) {
        RE::BSString body = bodyText.c_str();

        RE::BSTArray<RE::BSString> buttons;

        {
            std::lock_guard lock(textMutex);

            buttons.push_back(RE::BSString(yesButtonText.c_str()));
            buttons.push_back(RE::BSString(noButtonText.c_str()));
        }

        RE::BSTSmartPointer<RE::IMessageBoxCallback> messageCallback =
            RE::make_smart<YesNoCallback>(std::move(callback));

        // Same call RE::DebugMessageBox uses internally (warningType 4, menuDepth 10): the engine creates/queues the
        // MessageBoxData. CreateMessageBox above, not RE::MessageBoxMenu::Create, because of the Address Library ID
        // (see the comment there). If the box doesn't show up in game, try another warningType (0-29).
        if (!CreateMessageBox(body, messageCallback, 0, 4, 10, buttons)) {
            logger::warn("NotificationManager: failed to create Yes/No message box");
        }
    }

    void NotificationManager::ShowPoisonApplyPrompt(const std::string& abilityDisplayName,
                                                    std::function<void(bool)> callback) {
        std::string templateText;

        {
            std::lock_guard lock(textMutex);

            templateText = poisonApplyPromptText;
        }

        ShowYesNo(SubstituteAbility(templateText, abilityDisplayName), std::move(callback));
    }

    void NotificationManager::ShowLastPoisonPrompt(const std::string& abilityDisplayName,
                                                   std::function<void(bool)> callback) {
        std::string templateText;

        {
            std::lock_guard lock(textMutex);

            templateText = lastPoisonApplyPromptText;
        }

        ShowYesNo(SubstituteAbility(templateText, abilityDisplayName), std::move(callback));
    }
}
