#pragma once

#include <string>

#include "SKSE/SKSE.h"

namespace SerializationUtils {
    template <class T>
    bool Write(SKSE::SerializationInterface* serialization, const T& value) {
        return serialization->WriteRecordData(&value, sizeof(T));
    }

    template <class T>
    bool Read(SKSE::SerializationInterface* serialization, T& value) {
        return serialization->ReadRecordData(&value, sizeof(T));
    }

    bool WriteString(SKSE::SerializationInterface* serialization, const std::string& value);

    bool ReadString(SKSE::SerializationInterface* serialization, std::string& value);
}
