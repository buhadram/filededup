#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace filededup {

enum class LogLevel {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

std::optional<LogLevel> parse_log_level(std::string_view text);
std::string_view log_level_name(LogLevel level);

class Logger {
public:
    Logger() = default;

    void set_level(LogLevel level);
    LogLevel level() const;

    void set_stderr_enabled(bool enabled);
    bool stderr_enabled() const;

    // Opens a log file in append mode (creating parent directories if needed).
    // Passing an empty path closes any active log file.
    bool set_file(const std::filesystem::path& path, std::string* error_out = nullptr);
    void flush();

    void log(LogLevel level, std::string_view component, std::string_view message);
    void debug(std::string_view component, std::string_view message);
    void info(std::string_view component, std::string_view message);
    void warn(std::string_view component, std::string_view message);
    void error(std::string_view component, std::string_view message);

private:
    mutable std::mutex mutex_;
    LogLevel level_ = LogLevel::Info;
    bool stderr_enabled_ = true;
    std::ofstream file_;
};

}  // namespace filededup
