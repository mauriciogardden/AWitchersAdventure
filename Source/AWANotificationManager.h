#pragma once

#include <functional>
#include <string>
#include <unordered_map>

namespace AWANotification {
    enum class Type {
        SpellNotKnown,
        ShoutNotKnown,
        WeaponNotOwned,
        PotionNotOwned,
        CycleUnavailable,
        CannotUseWhileSwimming,
        CannotUseWhileRidingMount,
        CannotApplyPoisonOnBothHands,
        CannotUseWhileInCombat,
        CannotUseWithWeaponDrawn,
        CannotUseWhileJumping,
        CannotUseWhileSitting,
        CannotUseWhileSneaking,
        NothingFromCreature,
        MonstersNearby,
        NotEnoughHealth,   // Cost=ActorValue:Health on a spell the player can't pay for
        NotEnoughStamina,
        NotEnoughMagicka
    };

    class NotificationManager {
    public:
        static void Initialize();
        static void Show(Type type);

        // Shows a native Yes/No message box (RE::MessageBoxData). Async: the callback fires
        // whenever the player answers (possibly seconds later), never synchronously.
        // accepted=true means the first button (Yes) was picked.
        static void ShowYesNo(const std::string& bodyText, std::function<void(bool accepted)> callback);

        // Poison Auto Apply's Yes/No prompt. Text comes from PoisonApplyPrompt= in the .ini, with
        // "{ability}" replaced by abilityDisplayName. Separate from ShowYesNo so callers like
        // AlchemyManager don't need to know the placeholder syntax.
        static void ShowPoisonApplyPrompt(const std::string& abilityDisplayName,
                                          std::function<void(bool accepted)> callback);

        // Prompt for when the player is about to consume the LAST unit of a RequiresOwnership
        // poison. Own text (LastPoisonApplyPrompt= in the .ini) so it can be told apart from the
        // regular prompt.
        static void ShowLastPoisonPrompt(const std::string& abilityDisplayName,
                                         std::function<void(bool accepted)> callback);

        // Free-form messages: any key of the [Notifications] section that isn't one of the built-in ones is kept
        // as a named message (ex: "AxiiSleepResisted={target} resisted Axii's sleep effect."). Shows it as a HUD
        // notification with "{target}" / "{source}" replaced by the given names (every occurrence). Used by a
        // Trigger's Function:Notify(Name). Unknown name: logged once and nothing is shown.
        static void ShowCustom(const std::string& name, const std::string& targetName = {},
                               const std::string& sourceName = {});

    private:
        static std::unordered_map<std::string, std::string> customTexts;  // lower-case name -> text
        static std::string spellNotKnownText;
        static std::string shoutNotKnownText;
        static std::string weaponNotOwnedText;
        static std::string potionNotOwnedText;
        static std::string cycleUnavailableText;
        static std::string cannotUseWhileSwimmingText;
        static std::string cannotUseWhileRidingMountText;
        static std::string cannotApplyPoisonOnBothHandsText;
        static std::string poisonApplyPromptText;
        static std::string lastPoisonApplyPromptText;
        static std::string yesButtonText;
        static std::string noButtonText;
        static std::string cannotUseWhileInCombatText;
        static std::string cannotUseWithWeaponDrawnText;
        static std::string cannotUseWhileJumpingText;
        static std::string cannotUseWhileSittingText;
        static std::string cannotUseWhileSneakingText;
        static std::string nothingFromCreatureText;
        static std::string monstersNearbyText;
        static std::string notEnoughHealthText;
        static std::string notEnoughStaminaText;
        static std::string notEnoughMagickaText;
    };
}
