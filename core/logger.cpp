#include "logger.hpp"

#include <algorithm>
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

void Logger::set_stderr_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    stderr_enabled_ = enabled;
}

bool Logger::stderr_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stderr_enabled_;
}

bool Logger::set_file(const std::filesystem::path& path, std::string* error_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    if (path.empty()) {
        return true;
    }
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error_out) {
                *error_out = "Failed to create log directory '" +
                             path.parent_path().string() + "': " + ec.message();
            }
            return false;
        }
    }
    file_.open(path, std::ios::out | std::ios::app);
    if (!file_.is_open()) {
        if (error_out) {
            *error_out = "Failed to open log file '" + path.string() + "'";
        }
        return false;
    }
    return true;
}

void Logger::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.flush();
    }
    if (stderr_enabled_) {
        std::cerr.flush();
    }
}

void Logger::log(LogLevel level, std::string_view component, std::string_view message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (static_cast<int>(level) < static_cast<int>(level_)) {
        return;
    }
    const std::string line = "[" + format_log_timestamp() + "] [" +
                             std::string(log_level_name(level)) + "] [" +
                             std::string(component) + "] " + std::string(message) + "\n";
    if (stderr_enabled_) {
        std::cerr << line;
    }
    if (file_.is_open()) {
        file_ << line;
        file_.flush();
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
