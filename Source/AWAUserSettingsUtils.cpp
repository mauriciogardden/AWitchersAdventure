#include "AWAUserSettingsUtils.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "AWAConfigUtils.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {
    constexpr auto USER_SETTINGS_FILE = "Data/AWAUserSettings.ini";

    // The read-modify-write below must not interleave: the settings menu commits several Globals in a row, possibly
    // from different threads.
    std::mutex fileMutex;

    // True if 'line' (already trimmed) is a "key = ..." line whose key matches 'key' case-insensitively.
    bool LineMatchesKey(const std::string& line, const std::string& key) {
        auto eq = line.find('=');

        if (eq == std::string::npos) {
            return false;
        }

        std::string lineKey = line.substr(0, eq);
        ConfigUtils::Trim(lineKey);

        return ConfigUtils::KeyEquals(lineKey, key);
    }
}

bool UserSettingsUtils::SetValue(const std::string& section, const std::string& key, const std::string& value) {
    std::lock_guard lock(fileMutex);

    std::vector<std::string> lines;

    if (std::filesystem::exists(USER_SETTINGS_FILE)) {
        std::ifstream in(USER_SETTINGS_FILE);

        if (!in.is_open()) {
            logger::error("UserSettingsUtils: could not open '{}' for reading", USER_SETTINGS_FILE);
            return false;
        }

        std::string line;

        while (std::getline(in, line)) {
            // getline keeps a trailing '\r' on a CRLF file: strip it so comparisons/rewritten lines don't end up with
            // a stray character.
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            lines.push_back(line);
        }
    }

    std::string sectionHeader = "[" + section + "]";
    std::string newLine = key + " = " + value;

    // Finds the section header (exact match, same as ConfigManager's own [Section] parsing: case-sensitive, since
    // every section name elsewhere in this plugin already is).
    std::size_t sectionIndex = lines.size();

    for (std::size_t i = 0; i < lines.size(); i++) {
        std::string trimmed = lines[i];
        ConfigUtils::Trim(trimmed);

        if (trimmed == sectionHeader) {
            sectionIndex = i;
            break;
        }
    }

    if (sectionIndex == lines.size()) {
        // Section doesn't exist yet: append it (with a blank separator line first, if the file already had content).
        if (!lines.empty() && !lines.back().empty()) {
            lines.push_back("");
        }

        lines.push_back(sectionHeader);
        lines.push_back(newLine);
    } else {
        // Section exists: scan forward for an existing 'key' line (stopping at the next section header or EOF) and
        // replace it in place; otherwise insert right before the next section header (or at the end, if this was the
        // last section).
        std::size_t insertAt = lines.size();
        bool replaced = false;

        for (std::size_t i = sectionIndex + 1; i < lines.size(); i++) {
            std::string trimmed = lines[i];
            ConfigUtils::Trim(trimmed);

            if (!trimmed.empty() && trimmed.front() == '[' && trimmed.back() == ']') {
                insertAt = i;
                break;
            }

            if (LineMatchesKey(trimmed, key)) {
                lines[i] = newLine;
                replaced = true;
                break;
            }
        }

        if (!replaced) {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertAt), newLine);
        }
    }

    // Written to a temporary file and then renamed over the real one, so a crash mid-write can't leave the user's
    // settings truncated.
    const std::filesystem::path finalPath = USER_SETTINGS_FILE;
    const std::filesystem::path tempPath = std::filesystem::path(USER_SETTINGS_FILE).concat(".tmp");

    {
        std::ofstream out(tempPath, std::ios::trunc);

        if (!out.is_open()) {
            logger::error("UserSettingsUtils: could not open '{}' for writing", tempPath.string());
            return false;
        }

        for (const auto& line : lines) {
            out << line << "\n";
        }

        out.flush();

        if (!out) {
            logger::error("UserSettingsUtils: failed while writing '{}'", tempPath.string());
            return false;
        }
    }

    std::error_code ec;

    std::filesystem::rename(tempPath, finalPath, ec);

    if (ec) {
        logger::error("UserSettingsUtils: could not replace '{}': {}", finalPath.string(), ec.message());
        return false;
    }

    logger::info("UserSettingsUtils: [{}] {} = {}", section, key, value);

    return true;
}
