#pragma once

#include <spdlog/logger.h>

#include <memory>

// Separate logger for the .ini parser (AWAConfigManager/AWAConfigUtils), writing to
// AWitchersAdventure_INI.log so its hundreds of lines don't flood the main log.
namespace ConfigLog {
    std::shared_ptr<spdlog::logger>& Get();
}
