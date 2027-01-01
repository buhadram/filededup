#include "logger.hpp"

#include <cctype>
#include <chrono>
#include <ctime>
#include <iostream>

namespace filededup {

namespace {

std::string format_log_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string to_lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string json_escape(std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(text.size() + 8);
    for (char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0f]);
                    out.push_back(kHex[c & 0x0f]);
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

}  // namespace

std::optional<LogLevel> parse_log_level(std::string_view text) {
    const std::string lower = to_lower_ascii(text);
    if (lower == "debug") return LogLevel::Debug;
    if (lower == "info") return LogLevel::Info;
    if (lower == "warn" || lower == "warning") return LogLevel::Warn;
    if (lower == "error") return LogLevel::Error;
    return std::nullopt;
}

std::string_view log_level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:
            return "DEBUG";
        case LogLevel::Info:
            return "INFO";
        case LogLevel::Warn:
            return "WARN";
        case LogLevel::Error:
            return "ERROR";
    }
    return "INFO";
}

void Logger::set_level(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    level_ = level;
}

LogLevel Logger::level() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return level_;
}

void Logger::set_app_name(std::string_view app_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    app_name_ = std::string(app_name);
}

std::string Logger::app_name() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return app_name_;
}

void Logger::set_stderr_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    stderr_enabled_ = enabled;
}

bool Logger::stderr_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stderr_enabled_;
}

void Logger::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stderr_enabled_) {
        std::cerr.flush();
    }
}

void Logger::log(LogLevel level, std::string_view component, std::string_view message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<int>(level) < static_cast<int>(level_)) {
        return;
    }
    std::string logger_name;
    if (!app_name_.empty() && !component.empty()) {
        logger_name = app_name_ + "." + std::string(component);
    } else if (!app_name_.empty()) {
        logger_name = app_name_;
    } else {
        logger_name = std::string(component);
    }
    const std::string line = "{\"ts\":\"" + format_log_timestamp() +
                             "\",\"level\":\"" + std::string(log_level_name(level)) +
                             "\",\"logger\":\"" + json_escape(logger_name) +
                             "\",\"msg\":\"" + json_escape(message) + "\"}\n";
    if (stderr_enabled_) {
        std::cerr << line;
    }
}

void Logger::debug(std::string_view component, std::string_view message) {
    log(LogLevel::Debug, component, message);
}

void Logger::info(std::string_view component, std::string_view message) {
    log(LogLevel::Info, component, message);
}

void Logger::warn(std::string_view component, std::string_view message) {
    log(LogLevel::Warn, component, message);
}

void Logger::error(std::string_view component, std::string_view message) {
    log(LogLevel::Error, component, message);
}

}  // namespace filededup
