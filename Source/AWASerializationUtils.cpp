#include "AWASerializationUtils.h"

#include <cstdint>
#include <string>

namespace SerializationUtils {
    // Upper bound for a saved string. The strings written here are names/EditorIDs/plugin names; a bigger length can
    // only come from a corrupt or truncated record, and must not turn into a huge allocation.
    constexpr std::uint32_t MAX_STRING_LENGTH = 1u << 20;

    bool WriteString(SKSE::SerializationInterface* serialization, const std::string& value) {
        std::uint32_t length = static_cast<std::uint32_t>(value.size());

        if (!Write(serialization, length)) return false;

        if (length == 0) return true;

        return serialization->WriteRecordData(value.data(), length);
    }

    bool ReadString(SKSE::SerializationInterface* serialization, std::string& value) {
        std::uint32_t length = 0;

        if (!Read(serialization, length)) return false;

        if (length > MAX_STRING_LENGTH) return false;

        value.resize(length);

        if (length == 0) return true;

        return serialization->ReadRecordData(value.data(), length);
    }
}
