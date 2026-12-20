#pragma once

#include "catalog_store.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace filededup {

struct ReconcileSummary {
    std::size_t completed = 0;
    std::size_t needs_review = 0;
    std::size_t failed = 0;
};

enum class JournalMoveOutcome {
    Planned = 0,
    Completed = 1,
    Failed = 2,
    NeedsReview = 3,
};

bool verify_file_identity(const std::filesystem::path& path,
                          uint64_t expected_size,
                          bool has_expected_sha256,
                          const Sha256Digest& expected_sha256,
                          std::string* mismatch_reason = nullptr);

bool move_file_checked(const std::filesystem::path& src,
                       const std::filesystem::path& dst,
                       uint64_t expected_size,
                       bool has_expected_sha256,
                       const Sha256Digest& expected_sha256,
                       std::string* error_out = nullptr);

// Reconciles all durable Intent operations (optionally filtered by workflow name)
// according to Section 9.B before executing new moves/renames.
ReconcileSummary reconcile_pending_operations(CatalogStore& store,
                                              std::string_view workflow_filter = {});

// Executes a single journaled move/rename with durable Intent before filesystem
// mutation, identity verification, conflict refusal, and atomic path+status update.
JournalMoveOutcome execute_journaled_move(CatalogStore& store,
                                          const CatalogFileRecord& rec,
                                          const std::filesystem::path& dst,
                                          std::string_view workflow,
                                          std::string_view reason,
                                          bool dry_run,
                                          std::string* detail_out = nullptr);

}  // namespace filededup
