#include "operation_journal.hpp"

#include "hashing.hpp"

#include <chrono>

namespace filededup {

namespace fs = std::filesystem;

namespace {

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void set_msg(std::string* out, const std::string& msg) {
    if (out) *out = msg;
}

bool mark_op_and_error(CatalogStore& store,
                       uint64_t op_id,
                       uint64_t file_id,
                       CatalogOperationStatus status,
                       std::string_view tool,
                       std::string_view stage,
                       const std::string& path,
                       const std::string& message) {
    std::string err;
    return store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
        if (!batch.update_operation_status(op_id, status, message, &err)) return false;
        CatalogErrorRecord er;
        er.file_id = file_id;
        er.created_at_ns = now_ns();
        er.tool = std::string(tool);
        er.stage = std::string(stage);
        er.path = path;
        er.message = message;
        return batch.append_error(er, &err) != 0;
    }, &err);
}

bool complete_op_and_path(CatalogStore& store,
                          uint64_t op_id,
                          uint64_t file_id,
                          const std::string& new_path,
                          std::string_view reason,
                          std::string* err_out = nullptr) {
    std::string err;
    const bool ok = store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
        if (!batch.update_path(file_id, new_path, &err)) return false;
        if (!batch.update_operation_status(op_id, CatalogOperationStatus::Completed, reason, &err)) {
            return false;
        }
        return true;
    }, &err);
    if (!ok) set_msg(err_out, err);
    return ok;
}

}  // namespace

bool verify_file_identity(const fs::path& path,
                          uint64_t expected_size,
                          bool has_expected_sha256,
                          const Sha256Digest& expected_sha256,
                          std::string* mismatch_reason) {
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) {
        set_msg(mismatch_reason, "File does not exist: " + path.string());
        return false;
    }
    if (!fs::is_regular_file(path, ec) || ec) {
        set_msg(mismatch_reason, "Path is not a regular file: " + path.string());
        return false;
    }
    const uint64_t actual_size = static_cast<uint64_t>(fs::file_size(path, ec));
    if (ec) {
        set_msg(mismatch_reason, "Failed to read file size for " + path.string() + ": " + ec.message());
        return false;
    }
    if (actual_size != expected_size) {
        set_msg(mismatch_reason, "Size mismatch for " + path.string() +
                                 ": expected " + std::to_string(expected_size) +
                                 ", got " + std::to_string(actual_size));
        return false;
    }
    if (has_expected_sha256) {
        std::string hash_err;
        auto actual_hex = sha256_file_full(path, &hash_err);
        if (!actual_hex.has_value()) {
            set_msg(mismatch_reason, "Failed to hash " + path.string() + ": " + hash_err);
            return false;
        }
        const std::string expected_hex = sha256_raw_to_hex(expected_sha256);
        if (*actual_hex != expected_hex) {
            set_msg(mismatch_reason, "SHA-256 mismatch for " + path.string());
            return false;
        }
    }
    return true;
}

bool move_file_checked(const fs::path& src,
                       const fs::path& dst,
                       uint64_t expected_size,
                       bool has_expected_sha256,
                       const Sha256Digest& expected_sha256,
                       std::string* error_out) {
    std::error_code ec;
    if (dst.has_parent_path()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
            set_msg(error_out, "Failed to create destination directory '" +
                               dst.parent_path().string() + "': " + ec.message());
            return false;
        }
    }

    fs::rename(src, dst, ec);
    if (!ec) {
        std::string verify_err;
        if (!verify_file_identity(dst, expected_size, has_expected_sha256, expected_sha256, &verify_err)) {
            set_msg(error_out, "Post-rename verification failed: " + verify_err);
            return false;
        }
        return true;
    }

    // Cross-filesystem fallback: copy -> verify -> remove source.
    std::error_code copy_ec;
    fs::copy_file(src, dst, fs::copy_options::none, copy_ec);
    if (copy_ec) {
        set_msg(error_out, "Cross-filesystem copy failed: " + copy_ec.message());
        return false;
    }
    std::string verify_err;
    if (!verify_file_identity(dst, expected_size, has_expected_sha256, expected_sha256, &verify_err)) {
        std::error_code rm_ec;
        fs::remove(dst, rm_ec);
        set_msg(error_out, "Cross-filesystem copy verification failed: " + verify_err);
        return false;
    }
    std::error_code rm_ec;
    fs::remove(src, rm_ec);
    if (rm_ec) {
        set_msg(error_out, "Copied and verified destination, but failed removing source: " + rm_ec.message());
        return false;
    }
    return true;
}

ReconcileSummary reconcile_pending_operations(CatalogStore& store,
                                              std::string_view workflow_filter) {
    ReconcileSummary summary;
    const auto intents = store.get_operations_requiring_recovery();
    for (const auto& op : intents) {
        if (!workflow_filter.empty() && op.workflow != workflow_filter) {
            continue;
        }
        const fs::path src(op.old_path);
        const fs::path dst(op.new_path);
        std::error_code sec, dec;
        const bool src_exists = fs::exists(src, sec) && !sec;
        const bool dst_exists = fs::exists(dst, dec) && !dec;
        const std::string tool = op.workflow.empty() ? "journal_recovery" : op.workflow;

        std::string src_err, dst_err;
        const bool src_ok = src_exists &&
            verify_file_identity(src, op.expected_size_bytes, op.has_expected_sha256,
                                 op.expected_sha256, &src_err);
        const bool dst_ok = dst_exists &&
            verify_file_identity(dst, op.expected_size_bytes, op.has_expected_sha256,
                                 op.expected_sha256, &dst_err);

        if (src_ok && !dst_exists) {
            // Case 1: Interrupted before move happened — retry cleanly.
            std::string move_err;
            if (move_file_checked(src, dst, op.expected_size_bytes, op.has_expected_sha256,
                                  op.expected_sha256, &move_err)) {
                if (complete_op_and_path(store, op.op_id, op.file_id, op.new_path,
                                         "recovered: retried move")) {
                    ++summary.completed;
                } else {
                    mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::NeedsReview,
                                      tool, "reconcile", op.new_path,
                                      "Move succeeded during recovery but catalog update failed");
                    ++summary.needs_review;
                }
            } else {
                mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::Failed,
                                  tool, "reconcile", op.old_path,
                                  "Retry failed during recovery: " + move_err);
                ++summary.failed;
            }
        } else if (!src_exists && dst_ok) {
            // Case 2: Move succeeded before catalog update — complete catalog update.
            if (complete_op_and_path(store, op.op_id, op.file_id, op.new_path,
                                     "recovered: completed catalog update")) {
                ++summary.completed;
            } else {
                mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::NeedsReview,
                                  tool, "reconcile", op.new_path,
                                  "Destination verified but catalog update failed during recovery");
                ++summary.needs_review;
            }
        } else if (src_ok && dst_ok) {
            // Case 3: Interrupted cross-filesystem copy — verify destination, remove source, update catalog.
            std::error_code rm_ec;
            fs::remove(src, rm_ec);
            if (!rm_ec) {
                if (complete_op_and_path(store, op.op_id, op.file_id, op.new_path,
                                         "recovered: removed duplicate source after copy")) {
                    ++summary.completed;
                } else {
                    mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::NeedsReview,
                                      tool, "reconcile", op.new_path,
                                      "Source removed after verified copy but catalog update failed");
                    ++summary.needs_review;
                }
            } else {
                mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::NeedsReview,
                                  tool, "reconcile", op.old_path,
                                  "Interrupted copy verified, failed removing source: " + rm_ec.message());
                ++summary.needs_review;
            }
        } else {
            // Case 4: Ambiguous/conflicting/missing — never guess or overwrite.
            std::string reason = "Ambiguous recovery state";
            if (!src_exists && !dst_exists) {
                reason = "Neither source nor destination exists";
            } else if (dst_exists && !dst_ok) {
                reason = "Destination contains conflicting or altered file: " + dst_err;
            } else if (src_exists && !src_ok) {
                reason = "Source file changed since intent: " + src_err;
            }
            mark_op_and_error(store, op.op_id, op.file_id, CatalogOperationStatus::NeedsReview,
                              tool, "reconcile", op.old_path, reason);
            ++summary.needs_review;
        }
    }
    return summary;
}

JournalMoveOutcome execute_journaled_move(CatalogStore& store,
                                          const CatalogFileRecord& rec,
                                          const fs::path& dst,
                                          std::string_view workflow,
                                          std::string_view reason,
                                          bool dry_run,
                                          std::string* detail_out) {
    const fs::path src(rec.path);
    const std::string dst_str = dst.string();
    const std::string wf_str(workflow);
    const std::string reason_str(reason);

    if (dry_run) {
        CatalogOperation op;
        op.file_id = rec.file_id;
        op.created_at_ns = now_ns();
        op.workflow = wf_str;
        op.status = CatalogOperationStatus::Planned;
        op.old_path = rec.path;
        op.new_path = dst_str;
        op.expected_size_bytes = rec.size_bytes;
        op.has_expected_sha256 = rec.has_full_sha256;
        op.expected_sha256 = rec.full_sha256;
        op.reason = reason_str;
        store.append_operation(op);
        set_msg(detail_out, "planned");
        return JournalMoveOutcome::Planned;
    }

    if (rec.file_id == 0) {
        set_msg(detail_out, "invalid file_id 0");
        return JournalMoveOutcome::Failed;
    }

    std::string id_err;
    if (!verify_file_identity(src, rec.size_bytes, rec.has_full_sha256, rec.full_sha256, &id_err)) {
        CatalogOperation op;
        op.file_id = rec.file_id;
        op.created_at_ns = now_ns();
        op.workflow = wf_str;
        op.status = CatalogOperationStatus::Failed;
        op.old_path = rec.path;
        op.new_path = dst_str;
        op.expected_size_bytes = rec.size_bytes;
        op.has_expected_sha256 = rec.has_full_sha256;
        op.expected_sha256 = rec.full_sha256;
        op.reason = id_err;
        std::string err;
        store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
            if (batch.append_operation(op, &err) == 0) return false;
            CatalogErrorRecord er;
            er.file_id = rec.file_id;
            er.created_at_ns = op.created_at_ns;
            er.tool = wf_str;
            er.stage = "verify_source";
            er.path = rec.path;
            er.message = id_err;
            return batch.append_error(er, &err) != 0;
        }, &err);
        set_msg(detail_out, id_err);
        return JournalMoveOutcome::Failed;
    }

    if (src == dst) {
        set_msg(detail_out, "source and destination identical");
        return JournalMoveOutcome::Completed;
    }

    std::error_code dst_ec;
    if (fs::exists(dst, dst_ec) && !dst_ec) {
        std::string conflict_msg = "Refusing to overwrite occupied destination: " + dst_str;
        CatalogOperation op;
        op.file_id = rec.file_id;
        op.created_at_ns = now_ns();
        op.workflow = wf_str;
        op.status = CatalogOperationStatus::NeedsReview;
        op.old_path = rec.path;
        op.new_path = dst_str;
        op.expected_size_bytes = rec.size_bytes;
        op.has_expected_sha256 = rec.has_full_sha256;
        op.expected_sha256 = rec.full_sha256;
        op.reason = conflict_msg;
        std::string err;
        store.with_write_txn([&](CatalogStore::WriteBatch& batch) {
            if (batch.append_operation(op, &err) == 0) return false;
            CatalogErrorRecord er;
            er.file_id = rec.file_id;
            er.created_at_ns = op.created_at_ns;
            er.tool = wf_str;
            er.stage = "conflict";
            er.path = dst_str;
            er.message = conflict_msg;
            return batch.append_error(er, &err) != 0;
        }, &err);
        set_msg(detail_out, conflict_msg);
        return JournalMoveOutcome::NeedsReview;
    }

    // Step 1: Persist durable Intent before mutating the filesystem.
    CatalogOperation intent;
    intent.file_id = rec.file_id;
    intent.created_at_ns = now_ns();
    intent.workflow = wf_str;
    intent.status = CatalogOperationStatus::Intent;
    intent.old_path = rec.path;
    intent.new_path = dst_str;
    intent.expected_size_bytes = rec.size_bytes;
    intent.has_expected_sha256 = rec.has_full_sha256;
    intent.expected_sha256 = rec.full_sha256;
    intent.reason = reason_str;

    std::string txn_err;
    auto op_id = store.append_operation(intent, &txn_err);
    if (!op_id.has_value()) {
        set_msg(detail_out, "Failed to record durable intent: " + txn_err);
        return JournalMoveOutcome::Failed;
    }

    // Step 2: Execute and verify filesystem move/rename.
    std::string move_err;
    if (!move_file_checked(src, dst, rec.size_bytes, rec.has_full_sha256, rec.full_sha256, &move_err)) {
        mark_op_and_error(store, *op_id, rec.file_id, CatalogOperationStatus::Failed,
                          wf_str, "move", rec.path, move_err);
        set_msg(detail_out, move_err);
        return JournalMoveOutcome::Failed;
    }

    // Step 3: Atomically update catalog path + secondary index and mark Completed.
    std::string complete_err;
    if (!complete_op_and_path(store, *op_id, rec.file_id, dst_str, reason_str, &complete_err)) {
        mark_op_and_error(store, *op_id, rec.file_id, CatalogOperationStatus::NeedsReview,
                          wf_str, "catalog_update", dst_str,
                          "Move succeeded but catalog path update failed: " + complete_err);
        set_msg(detail_out, complete_err);
        return JournalMoveOutcome::NeedsReview;
    }

    set_msg(detail_out, "completed");
    return JournalMoveOutcome::Completed;
}

}  // namespace filededup
