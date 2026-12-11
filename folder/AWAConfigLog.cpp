#include "AWAConfigLog.h"

#include <spdlog/sinks/basic_file_sink.h>

#include <format>
#include <utility>

#include "SKSE/SKSE.h"

std::shared_ptr<spdlog::logger>& ConfigLog::Get() {
    // Function-local static: initialization is thread-safe (C++11), so concurrent first calls
    // can't build two loggers or observe a half-built one. The sink itself is _mt (thread-safe).
    static std::shared_ptr<spdlog::logger> instance = [] {
        auto logsFolder = SKSE::log::log_directory();

        if (!logsFolder) {
            // No log folder available: shouldn't happen in a normal session (the main log would
            // have failed first). Fall back to a sink-less logger instead of crashing.
            return std::make_shared<spdlog::logger>("ini");
        }

        try {
            auto pluginName = SKSE::PluginDeclaration::GetSingleton()->GetName();

            auto logFilePath = *logsFolder / std::format("{}_INI.log", pluginName);

            auto fileSink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logFilePath.string(), true);

            auto logger = std::make_shared<spdlog::logger>("ini", std::move(fileSink));

            logger->set_level(spdlog::level::trace);
            logger->flush_on(spdlog::level::trace);

            return logger;
        } catch (const spdlog::spdlog_ex&) {
            // The file couldn't be opened (read-only folder, etc.): same sink-less fallback.
            return std::make_shared<spdlog::logger>("ini");
        }
    }();

    return instance;
}
