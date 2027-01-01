#pragma once

#include <nlohmann/json.hpp>
#include "logger.hpp"

#include <chrono>
#include <mutex>
#include <string>

namespace filededup {

// Thread-safe, throttled writer for live tool progress. Each update is merged
// into the retained state, so the last completed/forced write also includes
// fields updated by earlier throttled calls.
class ProgressWriter {
public:
    ProgressWriter(std::string path,
                   std::string tool,
                   std::string workflow_id,
                   Logger& logger);

    bool enabled() const { return !path_.empty(); }

    // Writes immediately when force is true; otherwise writes at most once per
    // throttle interval. Progress write failures warn once and never throw.
    void update(const nlohmann::json& fields, bool force = false);

private:
    static constexpr auto kMinInterval = std::chrono::milliseconds(250);

    std::string path_;
    Logger& logger_;
    std::string started_at_;
    std::chrono::steady_clock::time_point start_steady_;
    std::chrono::steady_clock::time_point last_write_;
    nlohmann::json state_;
    bool warned_ = false;
    std::mutex mutex_;
};

}  // namespace filededup
