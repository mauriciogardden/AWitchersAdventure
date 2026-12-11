#pragma once

#include <string>

// Writes a single key=value into Data/AWAUserSettings.ini, creating the file and/or the [section]
// header if missing and preserving everything else (comments, other sections/keys, manual edits):
// a line-based read-modify-write, not a full re-serialize through ConfigManager's parser/structs.
//
// Kept separate from ConfigManager (which only READS *_AWA.ini files) on purpose: this is the one
// piece of the plugin that persists back to disk, so ConfigManager's parsing never has to think
// about write concerns (formatting, preserving comments, etc).
namespace UserSettingsUtils {

    // section: ex "Globals", "Ability:Aard", "Skill:Igni" (the header text ConfigManager's [section]
    // parsing expects, without the brackets).
    // key: matched case-insensitively within that section: an existing "EditorID = oldValue" line
    // gets its value replaced in place; a key not yet present is appended at the end of the section.
    // value: written verbatim (the caller formats numbers/bools/etc).
    // Returns false (logging why) only on a real I/O failure (can't read an existing file, can't
    // write the result); a missing file/section is not a failure, both get created.
    bool SetValue(const std::string& section, const std::string& key, const std::string& value);

}
