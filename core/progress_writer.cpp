#include "progress_writer.hpp"

#include "json_interface.hpp"

namespace filededup {

ProgressWriter::ProgressWriter(std::string path,
                               std::string tool,
                               std::string workflow_id,
                               Logger& logger)
    : path_(std::move(path)),
      logger_(logger),
      started_at_(utc_now_iso8601()),
      start_steady_(std::chrono::steady_clock::now()),
      last_write_(start_steady_),
      state_({
          {"schema_version", "1.0"},
          {"tool", std::move(tool)},
          {"workflow_id", std::move(workflow_id)},
          {"status", "idle"},
          {"errors", 0},
      }) {}

void ProgressWriter::update(const nlohmann::json& fields, bool force) {
    if (!enabled() || !fields.is_object()) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    state_.update(fields);

    const auto now = std::chrono::steady_clock::now();
    if (!force && (now - last_write_) < kMinInterval) {
        return;
    }
    last_write_ = now;

    state_["started_at"] = started_at_;
    state_["updated_at"] = utc_now_iso8601();
    state_["elapsed_seconds"] = std::chrono::duration<double>(now - start_steady_).count();

    std::string err;
    if (!write_json_atomic(path_, state_, &err) && !warned_) {
        warned_ = true;
        logger_.warn("progress", "Failed to write progress file '" + path_ + "': " + err);
    }
}

}  // namespace filededup
