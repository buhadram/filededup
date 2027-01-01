#pragma once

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

// Terminal logger: one compact JSON object per line (JSON Lines) on
// stderr, e.g.
//   {"ts":"2026-12-31T08:03:01Z","level":"WARN","logger":"file_renamer.renamer","msg":"Failed writing suggestions file","path":"/tmp/a b.json"}
// The "logger" field is "<app>.<component>" when an app name is set
// (see set_app_name), otherwise just the component. There is no log
// file sink: capture output externally (redirection or `tee`).
class Logger {
public:
    Logger() = default;

    void set_level(LogLevel level);
    LogLevel level() const;

    void set_app_name(std::string_view app_name);
    std::string app_name() const;

    void set_stderr_enabled(bool enabled);
    bool stderr_enabled() const;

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
    std::string app_name_;
};

}  // namespace filededup
