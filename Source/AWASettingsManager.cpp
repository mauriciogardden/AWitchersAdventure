#include "AWASettingsManager.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAUserSettingsMenu.h"
#include "SKSE/SKSE.h"

namespace {
    constexpr auto SETTINGS_FILE = "Data/AWitchersAdventure.ini";

    spdlog::level::level_enum logLevel = spdlog::level::info;

    std::string menuTitle = "A Witcher's Adventure";

    SettingsManager::EcosystemSettings ecosystemSettings;

    // [AlchemyMinigame] numeric fields: literal or Global:Name (see ConfigUtils::ParseNumericValue).
    // Globals are resolved by ResolveAlchemyMinigameValues() and read live by the getters.
    NumericValue alchemyMinigameKeyRevealIntervalSeconds{.literal = 0.5f};
    NumericValue alchemyMinigameCountdownIntervalSeconds{.literal = 1.0f};
    NumericValue alchemyMinigameCraftResultDelaySeconds{.literal = 1.0f};
    NumericValue alchemyMinigameMinKeysequenceSquares{.literal = 3.0f};
    NumericValue alchemyMinigameCountdownCount{.literal = 3.0f};

    //
    // Caminhos (relativos a pasta da view) dos 3 arquivos do painel do
    // minigame KeySequence -- ver comentario completo no .h.
    //
    std::string alchemyMinigameKeysequenceBackgroundImage;
    std::string alchemyMinigameKeysequenceSymbolsImage;
    std::string alchemyMinigameKeysequenceCirclesMaskImage;
    std::string alchemyMinigameKeysequenceLinesMaskImage;

    // [SkillMenuText] PointsLabel= -- template of the text under the title in the Skill Menu, with {available}/{spent}
    // placeholders (see AWASkillMenuUI::FormatPointsLabel, which does the substitution). Same pattern as menuTitle:
    // stays at this default if the section/key doesn't exist in the .ini.
    std::string skillMenuPointsLabel = "Points: {available} Available  -  {spent} Spent";

    //
    // [SkillMenuText] -- status exibido abaixo do nome de cada perk (ver
    // AWASkillMenuUI::SendMenuText/script.js). Mesmos defaults em ingles
    // se a chave nao existir no .ini.
    //
    std::string skillMenuStatusLocked = "";
    std::string skillMenuStatusAvailable = "";
    std::string skillMenuStatusUnlocked = "";

    //
    // [SkillMenuText] RequiresLabel= / TitleLabel= -- ver os getters em
    // AWASettingsManager.h.
    //
    std::string skillMenuRequiresLabel = "Requires";
    std::string skillMenuTitleLabel = "Skills";
    std::string skillMenuEffectsLabel = "Effects";

    // [SkillMenuText] LevelRequirementLabel= -- see the getter in AWASettingsManager.h.
    std::string skillMenuLevelRequirementLabel = "{Skill} level {Level}";

    // [SkillMenuText] LearnLabel= -- text of the button that unlocks the selected perk in the side panel (replaces the
    // old Yes/No confirmation dialog). Same translatable-via-.ini pattern as the other texts in this section.
    std::string skillMenuLearnLabel = "Learn";

    std::string alchemyMenuBenchKeyword;
    std::string alchemyMenuDisplayName = "Alchemy";
    std::vector<SettingsManager::AlchemyMenuCategoryConfig> alchemyMenuCategories;

    std::string alchemyMenuIngredientsMissingLabel = "Ingredients Missing";
    std::string alchemyMenuAllIngredientsPresentLabel = "All ingredients present";
    std::string alchemyMenuCraftButtonLabel = "Craft Item";
    std::string alchemyMenuFastCraftButtonLabel = "Fast Craft";
    std::string alchemyMenuRecipeVariantLabel = "Recipe {index} of {count}";
    std::string alchemyMenuEffectsTitle = "Effects";
    std::string alchemyMenuCraftHint = "Use your skills to improve (or decrease) final quality";
    std::string alchemyMenuFastCraftHint = "Craft the item in its default conditions";

    //
    // Textos exibidos dentro do painel de minigame KeySequence, e a
    // mensagem de resultado (Success/Fail) mostrada por ~1s no fim.
    //
    std::string alchemyMenuKeysequenceTitle = "Combination Sequence";
    std::string alchemyMenuKeysequenceHint = "Press the keys in the correct order";
    std::string alchemyMenuKeysequenceMemorizeStatus = "Memorize the sequence...";
    std::string alchemyMenuKeysequenceInputStatus = "Repeat the sequence";
    std::string alchemyMenuSuccessLabel = "Success";
    std::string alchemyMenuFailLabel = "Fail";
    std::string alchemyMenuPartialLabel = "Success";

    SettingsManager::SoundReference uiNavigateSound;
    SettingsManager::SoundReference alchemyMenuFastCraftSound;
    SettingsManager::SoundReference alchemyMenuCraftSuccessSound;
    SettingsManager::SoundReference alchemyMenuKeyRevealSound;
    SettingsManager::SoundReference alchemyMenuKeyRightSound;
    SettingsManager::SoundReference alchemyMenuKeyWrongSound;

    // [SkillMenuSound] PerkUnlockSound= -- played when SkillMenu::TryUnlockPerk() succeeds (see
    // AWASkillMenuUI::HandleUnlockPerk). Same technique/separate section as [AlchemyMenuSound] (the shared Navigate
    // sound stays in [UISound]). formID 0 = not configured (no sound).
    SettingsManager::SoundReference skillMenuPerkUnlockSound;

    // [SkillMenuSound] MenuOpenSound= -- played when the Skill Menu opens (see AWASkillMenuUI::Toggle). Same format
    // and rules as PerkUnlockSound above. formID 0 = not configured (no sound).
    SettingsManager::SoundReference skillMenuOpenSound;

    SettingsManager::CycleUIConfig cycleUIConfig;
    SettingsManager::SkillUIConfig skillUIConfig;

    //
    // Keyed by (action, controller) -- see the ActionDeviceKey hash
    // below. Populated with the built-in defaults first (see
    // ApplyKeyDefaults), then overwritten by whatever [SettingsMenuKeys]
    // actually sets.
    //
    struct ActionDeviceKey {
        SettingsManager::MenuAction action;
        bool controller;

        bool operator==(const ActionDeviceKey& rhs) const {
            return action == rhs.action && controller == rhs.controller;
        }
    };

    struct ActionDeviceHash {
        std::size_t operator()(const ActionDeviceKey& key) const {
            return (static_cast<std::size_t>(key.action) << 1) | (key.controller ? 1 : 0);
        }
    };

    std::unordered_map<ActionDeviceKey, std::vector<std::uint32_t>, ActionDeviceHash> menuKeys;
    std::unordered_map<ActionDeviceKey, bool, ActionDeviceHash> menuDoubleTap;

    // Same idea, fully separate maps: the Skill Menu's keys ([SkillMenuKeys]) and the menu switcher's
    // ([MenuSwitchKeys]). The latter doesn't go through ApplyKeyDefaults(): Next/Previous have no built-in default, see
    // the comment on GetMenuSwitchKeys (header).
    std::unordered_map<ActionDeviceKey, std::vector<std::uint32_t>, ActionDeviceHash> skillMenuKeys;
    std::unordered_map<ActionDeviceKey, bool, ActionDeviceHash> skillMenuDoubleTap;

    std::unordered_map<ActionDeviceKey, std::vector<std::uint32_t>, ActionDeviceHash> menuSwitchKeys;
    std::unordered_map<ActionDeviceKey, bool, ActionDeviceHash> menuSwitchDoubleTap;

    std::unordered_map<ActionDeviceKey, std::vector<std::uint32_t>, ActionDeviceHash> alchemyMenuKeys;
    std::unordered_map<ActionDeviceKey, bool, ActionDeviceHash> alchemyMenuDoubleTap;

    //
    // Local, minimal Trim/ParseLogLevel/ParseKeyList -- used only by
    // Load() (LogLevel), which runs before SetupLog()/ConfigUtils'
    // logging exist. LoadMenuSettings() below uses ConfigUtils'
    // versions instead, since it runs much later.
    //
    void TrimEarly(std::string& s) {
        auto first = s.find_first_not_of(" \t\r");

        if (first == std::string::npos) {
            s.clear();
            return;
        }

        auto last = s.find_last_not_of(" \t\r");

        s = s.substr(first, last - first + 1);
    }

    spdlog::level::level_enum ParseLogLevel(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (value == "trace") return spdlog::level::trace;
        if (value == "debug") return spdlog::level::debug;
        if (value == "info") return spdlog::level::info;
        if (value == "warn" || value == "warning") return spdlog::level::warn;
        if (value == "error" || value == "err") return spdlog::level::err;
        if (value == "off") return spdlog::level::off;

        return spdlog::level::info;
    }

    //
    // action/device name pairs used to build every "<Action><Device>
    // [DoubleTap]" key name inside [SettingsMenuKeys] -- ex: "Left"+
    // "Keyboard" -> "LeftKeyboard"/"LeftKeyboardDoubleTap". Kept as one
    // small table instead of 28 separate "if (key == ...)" branches.
    //
    constexpr std::array<std::pair<const char*, SettingsManager::MenuAction>, 9> ACTIONS{{
        {"Open", SettingsManager::MenuAction::Open},
        {"Up", SettingsManager::MenuAction::Up},
        {"Down", SettingsManager::MenuAction::Down},
        {"Left", SettingsManager::MenuAction::Left},
        {"Right", SettingsManager::MenuAction::Right},
        {"Activate", SettingsManager::MenuAction::Activate},
        {"Back", SettingsManager::MenuAction::Back},
        {"Next", SettingsManager::MenuAction::Next},
        {"Previous", SettingsManager::MenuAction::Previous},
    }};

    constexpr std::array<std::pair<const char*, bool>, 2> DEVICES{{
        {"Keyboard", false},
        {"Controller", true},
    }};

    // "Name" -> only outName filled, outKeyword/outMinigame empty (catch-all). "Name(Keyword:EditorID)",
    // "Name(Minigame:Name)" or "Name(Keyword:EditorID,Minigame:Name)" (in any order) -> outKeyword/outMinigame filled
    // according to what appeared. Returns false if malformed: unclosed parentheses, a segment that isn't "Type:Value",
    // an unknown type (only Keyword/Minigame are accepted here), or empty parentheses.
    bool ParseAlchemyMenuCategory(const std::string& value, std::string& outName, std::string& outKeyword,
                                  std::string& outMinigame) {
        outKeyword.clear();
        outMinigame.clear();

        auto openParen = value.find('(');

        if (openParen == std::string::npos) {
            outName = value;
            ConfigUtils::Trim(outName);
            return !outName.empty();
        }

        if (value.back() != ')') {
            return false;
        }

        outName = value.substr(0, openParen);
        ConfigUtils::Trim(outName);

        std::string inner = value.substr(openParen + 1, value.size() - openParen - 2);
        ConfigUtils::Trim(inner);

        if (inner.empty()) {
            return false;
        }

        std::stringstream segments(inner);
        std::string segment;

        while (std::getline(segments, segment, ',')) {
            ConfigUtils::Trim(segment);

            std::string type, name;

            if (!ConfigUtils::SplitTypedReference(segment, type, name)) {
                return false;
            }

            if (type == "Keyword") {
                outKeyword = name;
            } else if (type == "Minigame") {
                outMinigame = name;
            } else {
                return false;
            }
        }

        return !outName.empty();
    }

    // Built-in fallback so the menu is fully usable via keyboard AND controller with zero .ini configuration:
    // Up/Down/Left/Right match Arrow keys/D-Pad, Activate/Back match Enter+A/Escape+B. Open has no default (no vanilla
    // equivalent to fall back to): it stays empty (unconfigured) unless the .ini sets one. Reused for the Settings Menu
    // AND the Skill Menu (the same defaults make sense for both), so it takes the target maps by reference instead of
    // touching the 'menuKeys'/'menuDoubleTap' globals directly. NOT called for 'menuSwitchKeys': Next/Previous have no
    // default, on purpose (see GetMenuSwitchKeys in the header).
    void ApplyKeyDefaults(std::unordered_map<ActionDeviceKey, std::vector<std::uint32_t>, ActionDeviceHash>& keys,
                          std::unordered_map<ActionDeviceKey, bool, ActionDeviceHash>& doubleTap) {
        auto Set = [&](SettingsManager::MenuAction action, bool controller, std::vector<std::uint32_t> keyList) {
            keys[{action, controller}] = std::move(keyList);
            doubleTap[{action, controller}] = false;
        };

        Set(SettingsManager::MenuAction::Up, false, {200});       // Up Arrow
        Set(SettingsManager::MenuAction::Up, true, {266});        // D-Pad Up
        Set(SettingsManager::MenuAction::Down, false, {208});     // Down Arrow
        Set(SettingsManager::MenuAction::Down, true, {267});      // D-Pad Down
        Set(SettingsManager::MenuAction::Left, false, {203});     // Left Arrow
        Set(SettingsManager::MenuAction::Left, true, {268});      // D-Pad Left
        Set(SettingsManager::MenuAction::Right, false, {205});    // Right Arrow
        Set(SettingsManager::MenuAction::Right, true, {269});     // D-Pad Right
        Set(SettingsManager::MenuAction::Activate, false, {28});  // Enter
        Set(SettingsManager::MenuAction::Activate, true, {276});  // Gamepad A
        Set(SettingsManager::MenuAction::Back, false, {1});       // Escape
        Set(SettingsManager::MenuAction::Back, true, {277});      // Gamepad B

        Set(SettingsManager::MenuAction::Open, false, {});
        Set(SettingsManager::MenuAction::Open, true, {});
    }

    //
    // Tries to match 'key' (ex: "LeftKeyboardDoubleTap") against the
    // ACTIONS x DEVICES table -- fills outAction/outController/
    // outIsDoubleTap and returns true on a match, false (unchanged
    // outputs) otherwise.
    //
    bool MatchMenuKeyField(const std::string& key, SettingsManager::MenuAction& outAction, bool& outController,
                           bool& outIsDoubleTap) {
        std::string rest = key;

        constexpr std::string_view DOUBLETAP_SUFFIX = "DoubleTap";

        bool isDoubleTap = false;

        if (rest.size() > DOUBLETAP_SUFFIX.size() &&
            rest.compare(rest.size() - DOUBLETAP_SUFFIX.size(), DOUBLETAP_SUFFIX.size(), DOUBLETAP_SUFFIX) == 0) {
            isDoubleTap = true;
            rest = rest.substr(0, rest.size() - DOUBLETAP_SUFFIX.size());
        }

        for (const auto& [actionName, action] : ACTIONS) {
            std::string_view actionSv(actionName);

            if (rest.rfind(actionSv, 0) != 0) {
                continue;
            }

            std::string deviceName = rest.substr(actionSv.size());

            for (const auto& [devName, controller] : DEVICES) {
                if (deviceName == devName) {
                    outAction = action;
                    outController = controller;
                    outIsDoubleTap = isDoubleTap;

                    return true;
                }
            }
        }

        return false;
    }

    MenuOptionManager::OptionConfig* FindOptionByName(std::vector<MenuOptionManager::OptionConfig>& options,
                                                      const std::string& name) {
        auto it = std::find_if(options.begin(), options.end(),
                               [&](const MenuOptionManager::OptionConfig& option) { return option.name == name; });

        return it != options.end() ? &(*it) : nullptr;
    }

    // Read order: AWitchersAdventure.ini, then every Data/*_SetAWA.ini in alphabetical order (the suffix differs from
    // "_AWA.ini", so it doesn't collide with ConfigManager's files). Files from other authors join the same merge:
    // whoever comes later in the order wins conflicts.
    std::vector<std::string> CollectMenuIniFiles() {
        namespace fs = std::filesystem;

        constexpr std::string_view SUFFIX = "_setawa.ini";

        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };

        auto endsWith = [](const std::string& s, std::string_view suffix) {
            return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
        };

        std::vector<std::string> prefixed;

        std::error_code ec;

        for (const auto& entry : fs::directory_iterator("Data", ec)) {
            if (!entry.is_regular_file()) {
                continue;
            }

            std::string name = lower(entry.path().filename().string());

            if (!endsWith(name, SUFFIX)) {
                continue;
            }

            prefixed.push_back(entry.path().string());
        }

        std::sort(prefixed.begin(), prefixed.end(), [&](const std::string& a, const std::string& b) {
            return lower(fs::path(a).filename().string()) < lower(fs::path(b).filename().string());
        });

        std::vector<std::string> result;

        if (fs::exists(SETTINGS_FILE)) {
            result.push_back(SETTINGS_FILE);
        }

        result.insert(result.end(), prefixed.begin(), prefixed.end());

        return result;
    }
}

void SettingsManager::Load() {
    logLevel = spdlog::level::info;

    menuKeys.clear();
    menuDoubleTap.clear();
    skillMenuKeys.clear();
    skillMenuDoubleTap.clear();
    alchemyMenuKeys.clear();
    alchemyMenuDoubleTap.clear();
    alchemyMenuCategories.clear();
    menuSwitchKeys.clear();
    menuSwitchDoubleTap.clear();

    ApplyKeyDefaults(menuKeys, menuDoubleTap);
    ApplyKeyDefaults(skillMenuKeys, skillMenuDoubleTap);
    ApplyKeyDefaults(alchemyMenuKeys, alchemyMenuDoubleTap);

    if (!std::filesystem::exists(SETTINGS_FILE)) {
        return;
    }

    std::ifstream file(SETTINGS_FILE);

    if (!file.is_open()) {
        return;
    }

    std::string line;
    bool inLogSettings = false;

    while (std::getline(file, line)) {
        TrimEarly(line);

        if (line.empty() || line[0] == ';') {
            continue;
        }

        if (line.front() == '[' && line.back() == ']') {
            std::string section = line.substr(1, line.size() - 2);

            inLogSettings = (section == "LogSettings");

            continue;
        }

        if (!inLogSettings) {
            continue;
        }

        auto equals = line.find('=');

        if (equals == std::string::npos) {
            continue;
        }

        std::string key = line.substr(0, equals);
        std::string value = line.substr(equals + 1);

        TrimEarly(key);
        TrimEarly(value);

        if (key == "LogLevel") {
            logLevel = ParseLogLevel(value);
        }
    }
}

namespace {
    //
    // <Nome>Sound=Sound:Plugin.esp|0xFORMID -- escreve em 'target' (formID
    // + pluginName). Campo vazio = sem som (limpa o que um arquivo
    // anterior tinha posto). Qualquer outra coisa invalida loga erro e
    // deixa o som desligado.
    //
    void ParseSoundField(const std::string& key, const std::string& value, const char* section,
                         SettingsManager::SoundReference& target) {
        target = SettingsManager::SoundReference{};

        if (value.empty()) {
            return;
        }

        std::string type;
        std::string name;

        if (!ConfigUtils::SplitTypedReference(value, type, name) || type != "Sound" ||
            name.find('|') == std::string::npos ||
            !FormUtils::ParseFormIDField(name, target.formID, target.pluginName)) {
            target = SettingsManager::SoundReference{};

            ConfigLog::Get()->error("Invalid {} '{}' in [{}] (expected Sound:Plugin.esp|0xFORMID)", key, value,
                                    section);
        }
    }

    // Unknown key in a sound section: if it's one of the old ones (<Name>SoundFormID= / <Name>SoundPluginName=), say
    // which is the new field instead of the generic "Unknown key".
    void WarnUnknownSoundKey(const std::string& key, const char* section) {
        if (key.ends_with("SoundFormID") || key.ends_with("SoundPluginName")) {
            ConfigLog::Get()->warn(
                "Key '{}' in [{}] was replaced by '<Name>Sound=Sound:Plugin.esp|0xFORMID' -- ignoring it", key,
                section);
        } else {
            ConfigLog::Get()->warn("Unknown key '{}' in [{}]", key, section);
        }
    }
}

void SettingsManager::LoadMenuSettings() {
    auto files = CollectMenuIniFiles();

    if (files.empty()) {
        MenuOptionManager::SetOptions({});
        return;
    }

    std::vector<MenuOptionManager::OptionConfig> options;

    // Option order/visibility, resolved AFTER every file was read (a file may reference an option declared in another).
    // Last definition wins; After and Before replace each other.
    std::unordered_map<std::string, std::string> afterTarget;
    std::unordered_map<std::string, std::string> beforeTarget;
    std::unordered_set<std::string> hiddenOptions;

    enum class Section {
        None,
        MenuKeys,
        SkillMenuKeys,
        AlchemyMenuKeys,
        MenuSwitchKeys,
        MenuTitle,
        SkillMenuText,
        AlchemyMenu,
        MenuOption,
        AlchemyMenuText,
        AlchemyMinigame,
        AlchemyMenuSound,
        UISound,
        SkillMenuSound,
        EcosystemSettings,
        CycleUI,
        SkillUI
    };

    for (const auto& path : files) {
        std::ifstream file(path);

        if (!file.is_open()) {
            ConfigLog::Get()->error("Could not open '{}'", path);
            continue;
        }

        ConfigLog::Get()->info("SettingsManager: reading '{}'", path);

        Section currentSection = Section::None;
        MenuOptionManager::OptionConfig* currentOption = nullptr;

        // Per file: the first Entry=/Mechanic= of an option within this file clears what came from earlier files (only
        // the first: the following ones in the same file accumulate).
        std::set<std::string> entryReset;
        std::set<std::string> mechanicReset;

        std::string line;

        while (std::getline(file, line)) {
            ConfigUtils::Trim(line);

            if (line.empty() || line[0] == ';') {
                continue;
            }

            if (line.front() == '[' && line.back() == ']') {
                std::string section = line.substr(1, line.size() - 2);

                currentOption = nullptr;

                if (section == "SettingsMenuKeys") {
                    currentSection = Section::MenuKeys;
                } else if (section == "SkillMenuKeys") {
                    currentSection = Section::SkillMenuKeys;
                    ConfigLog::Get()->debug("SettingsManager: found [SkillMenuKeys] section");
                } else if (section == "AlchemyMenu") {
                    currentSection = Section::AlchemyMenu;
                    ConfigLog::Get()->debug("SettingsManager: found [AlchemyMenu] section");
                } else if (section == "AlchemyMenuKeys") {
                    currentSection = Section::AlchemyMenuKeys;
                    ConfigLog::Get()->debug("SettingsManager: found [AlchemyMenuKeys] section");
                } else if (section == "MenuSwitchKeys") {
                    currentSection = Section::MenuSwitchKeys;
                    ConfigLog::Get()->debug("SettingsManager: found [MenuSwitchKeys] section");
                } else if (section == "SettingsMenuTitle") {
                    currentSection = Section::MenuTitle;
                } else if (section == "AlchemyMinigame") {
                    currentSection = Section::AlchemyMinigame;
                    ConfigLog::Get()->debug("SettingsManager: found [AlchemyMinigame] section");
                } else if (section == "AlchemyMenuText") {
                    currentSection = Section::AlchemyMenuText;
                    ConfigLog::Get()->debug("SettingsManager: found [AlchemyMenuText] section");
                } else if (section == "AlchemyMenuSound") {
                    currentSection = Section::AlchemyMenuSound;
                    ConfigLog::Get()->debug("SettingsManager: found [AlchemyMenuSound] section");
                } else if (section == "UISound") {
                    currentSection = Section::UISound;
                    ConfigLog::Get()->debug("SettingsManager: found [UISound] section");
                } else if (section == "SkillMenuSound") {
                    currentSection = Section::SkillMenuSound;
                    ConfigLog::Get()->debug("SettingsManager: found [SkillMenuSound] section");
                } else if (section == "SkillMenuText") {
                    currentSection = Section::SkillMenuText;
                    ConfigLog::Get()->debug("SettingsManager: found [SkillMenuText] section");
                } else if (section == "EcosystemSettings") {
                    currentSection = Section::EcosystemSettings;
                    ConfigLog::Get()->debug("SettingsManager: found [EcosystemSettings] section");
                } else if (section == "CycleUI") {
                    currentSection = Section::CycleUI;
                    ConfigLog::Get()->debug("SettingsManager: found [CycleUI] section");
                } else if (section == "SkillUI") {
                    currentSection = Section::SkillUI;
                    ConfigLog::Get()->debug("SettingsManager: found [SkillUI] section");
                } else if (section.rfind("MenuOption:", 0) == 0) {
                    currentSection = Section::MenuOption;

                    std::string name = section.substr(11);
                    ConfigUtils::Trim(name);

                    if (name.empty()) {
                        //
                        // Anonymous [MenuOption:] -- shorthand for a spacer, since a
                        // nameless option can never be referenced elsewhere anyway
                        // (Entry=/BlockedBy=/Mechanic= all target something by
                        // name). Always creates a NEW slot (never reused/merged like
                        // a named option would be across *_AWA-style files) and
                        // defaults to Mode=Empty -- an explicit Mode= written inside
                        // this same section still overrides that normally, same as
                        // any other default in this file.
                        //
                        static std::uint32_t autoEmptyCounter = 0;

                        MenuOptionManager::OptionConfig config{};

                        config.name = "__AutoEmpty" + std::to_string(++autoEmptyCounter);
                        config.mode = MenuOptionManager::OptionMode::Empty;

                        options.push_back(config);

                        currentOption = &options.back();

                        ConfigLog::Get()->info("Found anonymous menu option (auto Empty) '{}'", config.name);
                    } else {
                        currentOption = FindOptionByName(options, name);

                        if (!currentOption) {
                            MenuOptionManager::OptionConfig config{};

                            config.name = name;

                            options.push_back(config);

                            currentOption = &options.back();

                            ConfigLog::Get()->info("Found menu option '{}'", name);
                        }
                    }
                } else {
                    //
                    // LogSettings (already handled by Load() above) or
                    // anything unrecognized -- ignored here.
                    //
                    currentSection = Section::None;
                }

                continue;
            }

            auto equals = line.find('=');

            if (equals == std::string::npos) {
                continue;
            }

            std::string key = line.substr(0, equals);
            std::string value = line.substr(equals + 1);

            ConfigUtils::Trim(key);
            ConfigUtils::Trim(value);

            if (currentSection == Section::MenuKeys || currentSection == Section::SkillMenuKeys ||
                currentSection == Section::MenuSwitchKeys) {
                auto& targetKeys = (currentSection == Section::MenuKeys)        ? menuKeys
                                   : (currentSection == Section::SkillMenuKeys) ? skillMenuKeys
                                                                                : menuSwitchKeys;
                auto& targetDoubleTap = (currentSection == Section::MenuKeys)        ? menuDoubleTap
                                        : (currentSection == Section::SkillMenuKeys) ? skillMenuDoubleTap
                                                                                     : menuSwitchDoubleTap;

                MenuAction action{};
                bool controller = false;
                bool isDoubleTap = false;

                if (MatchMenuKeyField(key, action, controller, isDoubleTap)) {
                    ConfigLog::Get()->debug("SettingsManager: matched '{}' = '{}' (section={})", key, value,
                                            static_cast<int>(currentSection));
                    if (isDoubleTap) {
                        targetDoubleTap[{action, controller}] = ConfigUtils::ParseBool(value);
                    } else {
                        std::vector<std::uint32_t> keys;

                        std::stringstream ss(value);
                        std::string token;

                        while (std::getline(ss, token, ',')) {
                            ConfigUtils::Trim(token);

                            if (token.empty()) {
                                continue;
                            }

                            try {
                                keys.push_back(static_cast<std::uint32_t>(std::stoul(token)));
                            } catch (...) {
                                ConfigLog::Get()->error("Invalid key '{}' in '{}'", token, key);
                            }
                        }

                        targetKeys[{action, controller}] = keys;
                    }
                } else {
                    const char* sectionName = currentSection == Section::MenuKeys        ? "SettingsMenuKeys"
                                              : currentSection == Section::SkillMenuKeys ? "SkillMenuKeys"
                                                                                         : "MenuSwitchKeys";
                    ConfigLog::Get()->warn("Unknown key '{}' in [{}]", key, sectionName);
                }

                continue;
            }

            if (currentSection == Section::MenuTitle) {
                if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                    menuTitle = value;
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [SettingsMenuTitle]", key);
                }

                continue;
            }

            if (currentSection == Section::SkillMenuText) {
                if (ConfigUtils::KeyEquals(key, "PointsLabel")) {
                    skillMenuPointsLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "StatusLocked")) {
                    skillMenuStatusLocked = value;
                } else if (ConfigUtils::KeyEquals(key, "StatusAvailable")) {
                    skillMenuStatusAvailable = value;
                } else if (ConfigUtils::KeyEquals(key, "StatusUnlocked")) {
                    skillMenuStatusUnlocked = value;
                } else if (ConfigUtils::KeyEquals(key, "LearnLabel")) {
                    skillMenuLearnLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "RequiresLabel")) {
                    skillMenuRequiresLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "LevelRequirementLabel")) {
                    skillMenuLevelRequirementLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "TitleLabel")) {
                    skillMenuTitleLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "EffectsLabel")) {
                    skillMenuEffectsLabel = value;
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [SkillMenuText]", key);
                }

                continue;
            }

            if (currentSection == Section::EcosystemSettings) {
                auto parse = [&](std::string_view expected, NumericValue& target, bool allowBoolWords = false) {
                    if (!ConfigUtils::KeyEquals(key, expected)) {
                        return false;
                    }

                    //
                    // ShowNotification= also accepts the plain words true/false
                    // (stored as 1/0); anything else (a number, Global:Name) goes
                    // through the normal NumericValue parser.
                    //
                    if (allowBoolWords) {
                        std::string lowered = value;

                        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                        if (lowered == "true" || lowered == "false") {
                            target = NumericValue{};
                            target.literal = lowered == "true" ? 1.0f : 0.0f;

                            return true;
                        }
                    }

                    if (!ConfigUtils::ParseNumericValue(value, target)) {
                        ConfigLog::Get()->error("Invalid {} '{}' in [EcosystemSettings]", key, value);
                    }

                    return true;
                };

                //
                // ActorKeyword=Keyword:X, Keyword:Y -- lista (OU). Cada ocorrencia da
                // chave SUBSTITUI a anterior (ultimo arquivo vence); vazia = limpa.
                //
                if (ConfigUtils::KeyEquals(key, "ActorKeyword")) {
                    ecosystemSettings.actorKeywords.clear();

                    ConfigUtils::ParseTypedNameList(value, "Keyword", ecosystemSettings.actorKeywords,
                                                    "[EcosystemSettings] ActorKeyword=");

                    continue;
                }

                if (!(parse("Enabled", ecosystemSettings.enabled) || parse("MaxActive", ecosystemSettings.maxActive) ||
                      parse("Interval", ecosystemSettings.interval) || parse("Chance", ecosystemSettings.chance) ||
                      parse("MinDistance", ecosystemSettings.minDistance) ||
                      parse("MaxDistance", ecosystemSettings.maxDistance) ||
                      parse("CleanupDistance", ecosystemSettings.cleanupDistance) ||
                      parse("ShowNotification", ecosystemSettings.showNotification, true) ||
                      parse("ActorThreshold", ecosystemSettings.actorThreshold) ||
                      parse("DoorThreshold", ecosystemSettings.doorThreshold) ||
                      parse("InteriorMaxActive", ecosystemSettings.interiorMaxActive) ||
                      parse("InteriorChance", ecosystemSettings.interiorChance) ||
                      parse("InteriorMinDistance", ecosystemSettings.interiorMinDistance) ||
                      parse("InteriorMaxDistance", ecosystemSettings.interiorMaxDistance) ||
                      parse("InteriorPersistHours", ecosystemSettings.interiorPersistHours))) {
                    ConfigLog::Get()->warn("Unknown key '{}' in [EcosystemSettings]", key);
                }

                continue;
            }

            if (currentSection == Section::AlchemyMinigame) {
                auto parse = [&](std::string_view expected, NumericValue& target) {
                    if (!ConfigUtils::KeyEquals(key, expected)) {
                        return false;
                    }

                    if (!ConfigUtils::ParseNumericValue(value, target)) {
                        ConfigLog::Get()->error("Invalid {} '{}' in [AlchemyMinigame]", key, value);
                    }

                    return true;
                };

                if (parse("KeyRevealIntervalSeconds", alchemyMinigameKeyRevealIntervalSeconds) ||
                    parse("CountdownIntervalSeconds", alchemyMinigameCountdownIntervalSeconds) ||
                    parse("CraftResultDelaySeconds", alchemyMinigameCraftResultDelaySeconds) ||
                    parse("MinKeySequenceSquares", alchemyMinigameMinKeysequenceSquares) ||
                    parse("CountdownCount", alchemyMinigameCountdownCount)) {
                    // handled by parse()
                } else if (ConfigUtils::KeyEquals(key, "BackgroundImage")) {
                    alchemyMinigameKeysequenceBackgroundImage = value;
                } else if (ConfigUtils::KeyEquals(key, "SymbolsImage")) {
                    alchemyMinigameKeysequenceSymbolsImage = value;
                } else if (ConfigUtils::KeyEquals(key, "CirclesMaskImage")) {
                    alchemyMinigameKeysequenceCirclesMaskImage = value;
                } else if (ConfigUtils::KeyEquals(key, "LinesMaskImage")) {
                    alchemyMinigameKeysequenceLinesMaskImage = value;
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [AlchemyMinigame]", key);
                }

                continue;
            }

            if (currentSection == Section::AlchemyMenuSound) {
                if (ConfigUtils::KeyEquals(key, "FastCraftSound")) {
                    ParseSoundField(key, value, "AlchemyMenuSound", alchemyMenuFastCraftSound);
                } else if (ConfigUtils::KeyEquals(key, "CraftSuccessSound")) {
                    ParseSoundField(key, value, "AlchemyMenuSound", alchemyMenuCraftSuccessSound);
                } else if (ConfigUtils::KeyEquals(key, "KeyRevealSound")) {
                    ParseSoundField(key, value, "AlchemyMenuSound", alchemyMenuKeyRevealSound);
                } else if (ConfigUtils::KeyEquals(key, "KeyRightSound")) {
                    ParseSoundField(key, value, "AlchemyMenuSound", alchemyMenuKeyRightSound);
                } else if (ConfigUtils::KeyEquals(key, "KeyWrongSound")) {
                    ParseSoundField(key, value, "AlchemyMenuSound", alchemyMenuKeyWrongSound);
                } else {
                    WarnUnknownSoundKey(key, "AlchemyMenuSound");
                }

                continue;
            }

            if (currentSection == Section::UISound) {
                if (ConfigUtils::KeyEquals(key, "NavigateSound")) {
                    ParseSoundField(key, value, "UISound", uiNavigateSound);
                } else {
                    WarnUnknownSoundKey(key, "UISound");
                }

                continue;
            }

            if (currentSection == Section::SkillMenuSound) {
                if (ConfigUtils::KeyEquals(key, "PerkUnlockSound")) {
                    ParseSoundField(key, value, "SkillMenuSound", skillMenuPerkUnlockSound);
                } else if (ConfigUtils::KeyEquals(key, "MenuOpenSound")) {
                    ParseSoundField(key, value, "SkillMenuSound", skillMenuOpenSound);
                } else {
                    WarnUnknownSoundKey(key, "SkillMenuSound");
                }

                continue;
            }

            if (currentSection == Section::CycleUI) {
                auto parse = [&](std::string_view expected, NumericValue& target) {
                    if (!ConfigUtils::KeyEquals(key, expected)) {
                        return false;
                    }

                    if (!ConfigUtils::ParseNumericValue(value, target)) {
                        ConfigLog::Get()->error("Invalid {} '{}' in [CycleUI]", key, value);
                    }

                    return true;
                };

                if (!(parse("PositionX", cycleUIConfig.positionX) || parse("PositionY", cycleUIConfig.positionY) ||
                      parse("Scale", cycleUIConfig.scale))) {
                    ConfigLog::Get()->warn("Unknown key '{}' in [CycleUI]", key);
                }

                continue;
            }

            if (currentSection == Section::SkillUI) {
                auto parse = [&](std::string_view expected, NumericValue& target) {
                    if (!ConfigUtils::KeyEquals(key, expected)) {
                        return false;
                    }

                    if (!ConfigUtils::ParseNumericValue(value, target)) {
                        ConfigLog::Get()->error("Invalid {} '{}' in [SkillUI]", key, value);
                    }

                    return true;
                };

                if (parse("PositionX", skillUIConfig.positionX) || parse("PositionY", skillUIConfig.positionY) ||
                    parse("Scale", skillUIConfig.scale)) {
                    // handled
                } else if (ConfigUtils::KeyEquals(key, "Message")) {
                    skillUIConfig.message = value;
                } else if (ConfigUtils::KeyEquals(key, "Color")) {
                    skillUIConfig.color = value;
                } else if (ConfigUtils::KeyEquals(key, "LevelUpSound")) {
                    skillUIConfig.levelUpSound.clear();

                    if (!value.empty()) {
                        std::string type;
                        std::string name;

                        if (!ConfigUtils::SplitTypedReference(value, type, name) || type != "Sound" || name.empty()) {
                            ConfigLog::Get()->error(
                                "Invalid LevelUpSound '{}' in [SkillUI] (expected Sound:EditorID or "
                                "Sound:Plugin.esp|0xFORMID)",
                                value);
                        } else {
                            skillUIConfig.levelUpSound = name;
                        }
                    }
                } else if (ConfigUtils::KeyEquals(key, "Sound") || ConfigUtils::KeyEquals(key, "SoundFormID") ||
                           ConfigUtils::KeyEquals(key, "SoundPluginName")) {
                    ConfigLog::Get()->warn(
                        "Key '{}' in [SkillUI] was replaced by 'LevelUpSound=Sound:EditorID' or "
                        "'LevelUpSound=Sound:Plugin.esp|0xFORMID' -- ignoring it",
                        key);
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [SkillUI]", key);
                }

                continue;
            }

            if (currentSection == Section::AlchemyMenu) {
                if (ConfigUtils::KeyEquals(key, "BenchKeyword")) {
                    std::string type, name;

                    if (ConfigUtils::SplitTypedReference(value, type, name) && type == "Keyword") {
                        alchemyMenuBenchKeyword = name;
                    } else {
                        ConfigLog::Get()->error(
                            "Invalid BenchKeyword '{}' in [AlchemyMenu]: expected 'Keyword:EditorID'", value);
                    }
                } else if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                    alchemyMenuDisplayName = value;
                } else if (ConfigUtils::KeyEquals(key, "Category")) {
                    std::string name, keyword, minigame;

                    if (ParseAlchemyMenuCategory(value, name, keyword, minigame)) {
                        auto lowerName = [](std::string s) {
                            std::transform(s.begin(), s.end(), s.begin(),
                                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                            return s;
                        };

                        bool duplicate = std::any_of(alchemyMenuCategories.begin(), alchemyMenuCategories.end(),
                                                     [&](const AlchemyMenuCategoryConfig& c) {
                                                         return lowerName(c.displayName) == lowerName(name);
                                                     });

                        if (duplicate) {
                            ConfigLog::Get()->warn(
                                "Duplicate Category '{}' in [AlchemyMenu] ignored (first definition wins)", name);
                        } else {
                            alchemyMenuCategories.push_back({name, keyword, minigame});
                        }
                    } else {
                        ConfigLog::Get()->error(
                            "Invalid Category '{}' in [AlchemyMenu]: expected 'Name', 'Name(Keyword:EditorID)', "
                            "'Name(Minigame:Nome)' or 'Name(Keyword:EditorID,Minigame:Nome)'",
                            value);
                    }
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [AlchemyMenu]", key);
                }

                continue;
            }

            if (currentSection == Section::AlchemyMenuText) {
                if (ConfigUtils::KeyEquals(key, "IngredientsMissingLabel")) {
                    alchemyMenuIngredientsMissingLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "AllIngredientsPresentLabel")) {
                    alchemyMenuAllIngredientsPresentLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "CraftButtonLabel")) {
                    alchemyMenuCraftButtonLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "FastCraftButtonLabel")) {
                    alchemyMenuFastCraftButtonLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "RecipeVariantLabel")) {
                    alchemyMenuRecipeVariantLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "EffectsTitle")) {
                    alchemyMenuEffectsTitle = value;
                } else if (ConfigUtils::KeyEquals(key, "CraftHint")) {
                    alchemyMenuCraftHint = value;
                } else if (ConfigUtils::KeyEquals(key, "FastCraftHint")) {
                    alchemyMenuFastCraftHint = value;
                } else if (ConfigUtils::KeyEquals(key, "KeysequenceTitle")) {
                    alchemyMenuKeysequenceTitle = value;
                } else if (ConfigUtils::KeyEquals(key, "KeysequenceHint")) {
                    alchemyMenuKeysequenceHint = value;
                } else if (ConfigUtils::KeyEquals(key, "KeysequenceMemorizeStatus")) {
                    alchemyMenuKeysequenceMemorizeStatus = value;
                } else if (ConfigUtils::KeyEquals(key, "KeysequenceInputStatus")) {
                    alchemyMenuKeysequenceInputStatus = value;
                } else if (ConfigUtils::KeyEquals(key, "SuccessLabel")) {
                    alchemyMenuSuccessLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "FailLabel")) {
                    alchemyMenuFailLabel = value;
                } else if (ConfigUtils::KeyEquals(key, "PartialLabel")) {
                    alchemyMenuPartialLabel = value;
                } else {
                    ConfigLog::Get()->warn("Unknown key '{}' in [AlchemyMenuText]", key);
                }

                continue;
            }

            if (currentSection == Section::MenuOption && currentOption) {
                if (ConfigUtils::KeyEquals(key, "Page")) {
                    currentOption->page = value;
                }

                else if (ConfigUtils::KeyEquals(key, "DisplayName")) {
                    currentOption->displayName = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Description")) {
                    currentOption->description = value;
                }

                else if (ConfigUtils::KeyEquals(key, "Mode")) {
                    MenuOptionManager::ParseMode(value, *currentOption);
                }

                else if (ConfigUtils::KeyEquals(key, "BlockedBy")) {
                    if (!MenuOptionManager::ParseBlockedBy(value, *currentOption)) {
                        ConfigLog::Get()->warn("Ignoring invalid BlockedBy in menu option '{}'", currentOption->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "UpdateNow")) {
                    currentOption->updateNow = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "Invert")) {
                    currentOption->invert = ConfigUtils::ParseBool(value);
                }

                else if (ConfigUtils::KeyEquals(key, "Hidden")) {
                    if (ConfigUtils::ParseBool(value)) {
                        hiddenOptions.insert(currentOption->name);
                    } else {
                        hiddenOptions.erase(currentOption->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "After")) {
                    afterTarget[currentOption->name] = value;
                    beforeTarget.erase(currentOption->name);
                }

                else if (ConfigUtils::KeyEquals(key, "Before")) {
                    beforeTarget[currentOption->name] = value;
                    afterTarget.erase(currentOption->name);
                }

                else if (ConfigUtils::KeyEquals(key, "Entry")) {
                    if (entryReset.insert(currentOption->name).second) {
                        currentOption->entryGlobals.clear();
                    }

                    std::stringstream ss(value);
                    std::string token;

                    while (std::getline(ss, token, ',')) {
                        ConfigUtils::Trim(token);

                        if (token.empty()) {
                            continue;
                        }

                        std::string type, name;

                        if (ConfigUtils::SplitTypedReference(token, type, name) && type == "Global") {
                            currentOption->entryGlobals.push_back(name);
                        } else {
                            ConfigLog::Get()->error(
                                "Invalid Entry '{}' in menu option '{}': expected 'Global:EditorID'", token,
                                currentOption->name);
                        }
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Mechanic")) {
                    if (mechanicReset.insert(currentOption->name).second) {
                        currentOption->mechanics.clear();
                    }

                    MenuOptionManager::MechanicConfig mechanic;

                    if (MenuOptionManager::ParseMechanic(value, mechanic)) {
                        currentOption->mechanics.push_back(mechanic);
                    } else {
                        ConfigLog::Get()->warn("Ignoring invalid Mechanic in menu option '{}'", currentOption->name);
                    }
                }

                else if (ConfigUtils::KeyEquals(key, "Value")) {
                    if (!MenuOptionManager::ParseTextValue(value, currentOption->textValue)) {
                        ConfigLog::Get()->warn("Ignoring invalid Value in menu option '{}'", currentOption->name);
                    }
                }

                else {
                    ConfigLog::Get()->warn("Unknown key '{}' in menu option '{}'", key, currentOption->name);
                }

                continue;
            }
        }
    }

    // Before=/After=: repositions in the order the options were declared (file read order), so a chain A After B,
    // B After C works. Runs BEFORE removing the Hidden ones, so a hidden option can still serve as an anchor.
    {
        auto indexOf = [&](const std::string& name) -> int {
            for (std::size_t i = 0; i < options.size(); ++i) {
                if (options[i].name == name) {
                    return static_cast<int>(i);
                }
            }

            return -1;
        };

        std::vector<std::string> toMove;

        for (const auto& option : options) {
            if (afterTarget.count(option.name) || beforeTarget.count(option.name)) {
                toMove.push_back(option.name);
            }
        }

        for (const auto& name : toMove) {
            bool after = afterTarget.count(name) > 0;
            const std::string target = after ? afterTarget[name] : beforeTarget[name];

            int from = indexOf(name);
            int to = indexOf(target);

            if (to < 0 || name == target) {
                ConfigLog::Get()->warn("Menu option '{}': {}='{}' not found, keeping original position", name,
                                       after ? "After" : "Before", target);
                continue;
            }

            auto moved = std::move(options[from]);
            options.erase(options.begin() + from);

            to = indexOf(target);  // indice mudou depois do erase
            options.insert(options.begin() + to + (after ? 1 : 0), std::move(moved));
        }

        options.erase(
            std::remove_if(options.begin(), options.end(),
                           [&](const MenuOptionManager::OptionConfig& o) { return hiddenOptions.count(o.name) > 0; }),
            options.end());
    }

    //
    // Options meant to actually be edited (Slider/Toggle/Menu) need an
    // Entry= -- Header/Empty don't (they're layout markers, not real
    // values). Logged and dropped here rather than left to crash/
    // misbehave downstream when AWAUserSettingsUI tries to read a
    // Global that was never set.
    //
    std::vector<MenuOptionManager::OptionConfig> validOptions;

    for (auto& option : options) {
        bool needsEntry = option.mode == MenuOptionManager::OptionMode::Slider ||
                          option.mode == MenuOptionManager::OptionMode::Toggle ||
                          option.mode == MenuOptionManager::OptionMode::Menu;

        if (needsEntry && option.entryGlobals.empty()) {
            ConfigLog::Get()->error("Menu option '{}' has no Entry=, skipping it", option.name);
            continue;
        }

        if (option.page.empty()) {
            ConfigLog::Get()->error("Menu option '{}' has no Page=, skipping it", option.name);
            continue;
        }

        // Invert= only makes sense on a Slider (Min/Max define the mirror). Checked here (not when parsing the key)
        // because Invert= may come before Mode= inside the same section.
        if (option.invert && option.mode != MenuOptionManager::OptionMode::Slider) {
            ConfigLog::Get()->warn("Menu option '{}': Invert= only works with Mode=Slider, ignoring it", option.name);
            option.invert = false;
        }

        validOptions.push_back(std::move(option));
    }

    MenuOptionManager::SetOptions(std::move(validOptions));
}

spdlog::level::level_enum SettingsManager::GetLogLevel() { return logLevel; }

const std::vector<std::uint32_t>& SettingsManager::GetMenuKeys(MenuAction action, bool controller) {
    static const std::vector<std::uint32_t> empty;

    auto it = menuKeys.find({action, controller});

    return it != menuKeys.end() ? it->second : empty;
}

bool SettingsManager::GetMenuDoubleTap(MenuAction action, bool controller) {
    auto it = menuDoubleTap.find({action, controller});

    return it != menuDoubleTap.end() && it->second;
}

const std::vector<std::uint32_t>& SettingsManager::GetSkillMenuKeys(MenuAction action, bool controller) {
    static const std::vector<std::uint32_t> empty;

    auto it = skillMenuKeys.find({action, controller});

    return it != skillMenuKeys.end() ? it->second : empty;
}

bool SettingsManager::GetSkillMenuDoubleTap(MenuAction action, bool controller) {
    auto it = skillMenuDoubleTap.find({action, controller});

    return it != skillMenuDoubleTap.end() && it->second;
}

const std::vector<std::uint32_t>& SettingsManager::GetMenuSwitchKeys(MenuAction action, bool controller) {
    static const std::vector<std::uint32_t> empty;

    auto it = menuSwitchKeys.find({action, controller});

    return it != menuSwitchKeys.end() ? it->second : empty;
}

bool SettingsManager::GetMenuSwitchDoubleTap(MenuAction action, bool controller) {
    auto it = menuSwitchDoubleTap.find({action, controller});

    return it != menuSwitchDoubleTap.end() && it->second;
}

const std::string& SettingsManager::GetMenuTitle() { return menuTitle; }

const std::string& SettingsManager::GetSkillMenuPointsLabel() { return skillMenuPointsLabel; }

const std::string& SettingsManager::GetSkillMenuStatusLockedLabel() { return skillMenuStatusLocked; }
const std::string& SettingsManager::GetSkillMenuStatusAvailableLabel() { return skillMenuStatusAvailable; }
const std::string& SettingsManager::GetSkillMenuStatusUnlockedLabel() { return skillMenuStatusUnlocked; }
const std::string& SettingsManager::GetSkillMenuLearnLabel() { return skillMenuLearnLabel; }
const std::string& SettingsManager::GetSkillMenuRequiresLabel() { return skillMenuRequiresLabel; }

const std::string& SettingsManager::GetSkillMenuLevelRequirementLabel() { return skillMenuLevelRequirementLabel; }
const std::string& SettingsManager::GetSkillMenuTitleLabel() { return skillMenuTitleLabel; }
const std::string& SettingsManager::GetSkillMenuEffectsLabel() { return skillMenuEffectsLabel; }

const std::string& SettingsManager::GetAlchemyMenuBenchKeyword() { return alchemyMenuBenchKeyword; }
const std::string& SettingsManager::GetAlchemyMenuDisplayName() { return alchemyMenuDisplayName; }

const std::vector<std::uint32_t>& SettingsManager::GetAlchemyMenuKeys(MenuAction action, bool controller) {
    static const std::vector<std::uint32_t> empty;
    auto it = alchemyMenuKeys.find({action, controller});
    return it != alchemyMenuKeys.end() ? it->second : empty;
}

bool SettingsManager::GetAlchemyMenuDoubleTap(MenuAction action, bool controller) {
    auto it = alchemyMenuDoubleTap.find({action, controller});
    return it != alchemyMenuDoubleTap.end() && it->second;
}

const std::vector<SettingsManager::AlchemyMenuCategoryConfig>& SettingsManager::GetAlchemyMenuCategories() {
    return alchemyMenuCategories;
}

const std::string& SettingsManager::GetAlchemyMenuIngredientsMissingLabel() {
    return alchemyMenuIngredientsMissingLabel;
}
const std::string& SettingsManager::GetAlchemyMenuAllIngredientsPresentLabel() {
    return alchemyMenuAllIngredientsPresentLabel;
}
const std::string& SettingsManager::GetAlchemyMenuCraftButtonLabel() { return alchemyMenuCraftButtonLabel; }
const std::string& SettingsManager::GetAlchemyMenuFastCraftButtonLabel() { return alchemyMenuFastCraftButtonLabel; }
const std::string& SettingsManager::GetAlchemyMenuRecipeVariantLabel() { return alchemyMenuRecipeVariantLabel; }
const std::string& SettingsManager::GetAlchemyMenuEffectsTitle() { return alchemyMenuEffectsTitle; }
const std::string& SettingsManager::GetAlchemyMenuCraftHint() { return alchemyMenuCraftHint; }
const std::string& SettingsManager::GetAlchemyMenuFastCraftHint() { return alchemyMenuFastCraftHint; }

const std::string& SettingsManager::GetAlchemyMenuKeysequenceTitle() { return alchemyMenuKeysequenceTitle; }
const std::string& SettingsManager::GetAlchemyMenuKeysequenceHint() { return alchemyMenuKeysequenceHint; }
const std::string& SettingsManager::GetAlchemyMenuKeysequenceMemorizeStatus() {
    return alchemyMenuKeysequenceMemorizeStatus;
}
const std::string& SettingsManager::GetAlchemyMenuKeysequenceInputStatus() { return alchemyMenuKeysequenceInputStatus; }
const std::string& SettingsManager::GetAlchemyMenuSuccessLabel() { return alchemyMenuSuccessLabel; }
const std::string& SettingsManager::GetAlchemyMenuFailLabel() { return alchemyMenuFailLabel; }
const std::string& SettingsManager::GetAlchemyMenuPartialLabel() { return alchemyMenuPartialLabel; }

void SettingsManager::ResolveAlchemyMinigameValues() {
    ConfigUtils::ResolveNumericValue(alchemyMinigameKeyRevealIntervalSeconds);
    ConfigUtils::ResolveNumericValue(alchemyMinigameCountdownIntervalSeconds);
    ConfigUtils::ResolveNumericValue(alchemyMinigameCraftResultDelaySeconds);
    ConfigUtils::ResolveNumericValue(alchemyMinigameMinKeysequenceSquares);
    ConfigUtils::ResolveNumericValue(alchemyMinigameCountdownCount);
}

float SettingsManager::GetAlchemyMinigameKeyRevealIntervalSeconds() {
    return std::max(0.0f, ConfigUtils::GetNumericValue(alchemyMinigameKeyRevealIntervalSeconds));
}

float SettingsManager::GetAlchemyMinigameCountdownIntervalSeconds() {
    // Whole seconds, minimum 1: the countdown is in seconds and each number stays on screen 1s.
    return std::max(1.0f, std::round(ConfigUtils::GetNumericValue(alchemyMinigameCountdownIntervalSeconds)));
}

float SettingsManager::GetAlchemyMinigameCraftResultDelaySeconds() {
    return std::max(0.0f, ConfigUtils::GetNumericValue(alchemyMinigameCraftResultDelaySeconds));
}

int SettingsManager::GetAlchemyMinigameMinKeysequenceSquares() {
    return std::clamp(static_cast<int>(ConfigUtils::GetNumericValue(alchemyMinigameMinKeysequenceSquares)), 3, 12);
}

int SettingsManager::GetAlchemyMinigameCountdownCount() {
    return std::clamp(static_cast<int>(ConfigUtils::GetNumericValue(alchemyMinigameCountdownCount)), 0, 10);
}

const std::string& SettingsManager::GetAlchemyMinigameKeysequenceBackgroundImage() {
    return alchemyMinigameKeysequenceBackgroundImage;
}
const std::string& SettingsManager::GetAlchemyMinigameKeysequenceSymbolsImage() {
    return alchemyMinigameKeysequenceSymbolsImage;
}
const std::string& SettingsManager::GetAlchemyMinigameKeysequenceCirclesMaskImage() {
    return alchemyMinigameKeysequenceCirclesMaskImage;
}
const std::string& SettingsManager::GetAlchemyMinigameKeysequenceLinesMaskImage() {
    return alchemyMinigameKeysequenceLinesMaskImage;
}

const SettingsManager::SoundReference& SettingsManager::GetUINavigateSound() { return uiNavigateSound; }
const SettingsManager::SoundReference& SettingsManager::GetAlchemyMenuFastCraftSound() {
    return alchemyMenuFastCraftSound;
}
const SettingsManager::SoundReference& SettingsManager::GetAlchemyMenuCraftSuccessSound() {
    return alchemyMenuCraftSuccessSound;
}
const SettingsManager::SoundReference& SettingsManager::GetSkillMenuPerkUnlockSound() {
    return skillMenuPerkUnlockSound;
}
const SettingsManager::SoundReference& SettingsManager::GetSkillMenuOpenSound() { return skillMenuOpenSound; }
const SettingsManager::SoundReference& SettingsManager::GetAlchemyMenuKeyRevealSound() {
    return alchemyMenuKeyRevealSound;
}
const SettingsManager::SoundReference& SettingsManager::GetAlchemyMenuKeyRightSound() {
    return alchemyMenuKeyRightSound;
}
const SettingsManager::SoundReference& SettingsManager::GetAlchemyMenuKeyWrongSound() {
    return alchemyMenuKeyWrongSound;
}

const SettingsManager::EcosystemSettings& SettingsManager::GetEcosystemSettings() { return ecosystemSettings; }

SettingsManager::EcosystemSettings& SettingsManager::GetMutableEcosystemSettings() { return ecosystemSettings; }

const SettingsManager::CycleUIConfig& SettingsManager::GetCycleUIConfig() { return cycleUIConfig; }

const SettingsManager::SkillUIConfig& SettingsManager::GetSkillUIConfig() { return skillUIConfig; }

SettingsManager::CycleUIConfig& SettingsManager::GetMutableCycleUIConfig() { return cycleUIConfig; }

SettingsManager::SkillUIConfig& SettingsManager::GetMutableSkillUIConfig() { return skillUIConfig; }