#include "catalog_store.hpp"
#include "duplicate_detector_engine.hpp"
#include "hashing.hpp"
#include <nlohmann/json.hpp>
#include "json_interface.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <lmdb.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

using SteadyClock = std::chrono::steady_clock;

double elapsed_ms(SteadyClock::time_point start, SteadyClock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

std::string trim_copy(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string read_text_line(const fs::path& path) {
    std::ifstream ifs(path);
    std::string line;
    if (!std::getline(ifs, line)) return {};
    return trim_copy(line);
}

std::string decode_mount_field(std::string value) {
    for (const auto& [escaped, replacement] :
         std::vector<std::pair<std::string, std::string>>{
             {"\\040", " "}, {"\\011", "\t"}, {"\\012", "\n"}, {"\\134", "\\"}}) {
        std::size_t pos = 0;
        while ((pos = value.find(escaped, pos)) != std::string::npos) {
            value.replace(pos, escaped.size(), replacement);
            pos += replacement.size();
        }
    }
    return value;
}

struct MountInfo {
    std::string mount_point;
    std::string options;
    std::string filesystem;
    std::string source;
};

MountInfo find_mount_info(const fs::path& path) {
    MountInfo best;
    std::error_code ec;
    const std::string absolute = fs::absolute(path, ec).lexically_normal().string();
    std::ifstream ifs("/proc/self/mountinfo");
    std::string line;
    while (std::getline(ifs, line)) {
        std::istringstream iss(line);
        MountInfo candidate;
        std::string id, parent, device, root;
        if (!(iss >> id >> parent >> device >> root >> candidate.mount_point >> candidate.options)) {
            continue;
        }
        candidate.mount_point = decode_mount_field(candidate.mount_point);
        std::string token;
        while (iss >> token) {
            if (token == "-") {
                iss >> candidate.filesystem >> candidate.source;
                break;
            }
        }
        const bool contains = candidate.mount_point == "/" || absolute == candidate.mount_point ||
            (absolute.size() > candidate.mount_point.size() &&
             absolute.compare(0, candidate.mount_point.size(), candidate.mount_point) == 0 &&
             absolute[candidate.mount_point.size()] == '/');
        if (contains && candidate.mount_point.size() >= best.mount_point.size()) {
            best = std::move(candidate);
        }
    }
    return best;
}

std::string detect_cpu_model() {
    std::ifstream ifs("/proc/cpuinfo");
    std::string line;
    while (std::getline(ifs, line)) {
        const std::string prefix = "model name";
        if (line.rfind(prefix, 0) != 0) continue;
        const auto colon = line.find(':');
        if (colon != std::string::npos) return trim_copy(line.substr(colon + 1));
    }
    return "unknown";
}

json collect_environment(const fs::path& work_dir) {
    struct utsname uts{};
    std::string kernel = "unknown";
    std::string architecture = "unknown";
    if (::uname(&uts) == 0) {
        kernel = std::string(uts.sysname) + " " + uts.release;
        architecture = uts.machine;
    }

    const long page_size = ::sysconf(_SC_PAGE_SIZE);
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const double memory_mib = (page_size > 0 && pages > 0)
        ? static_cast<double>(page_size) * static_cast<double>(pages) / (1024.0 * 1024.0)
        : 0.0;

    const MountInfo mount = find_mount_info(work_dir);
    std::string device_model = "unknown";
    std::string device_class = "unknown";
    struct stat st{};
    if (::stat(work_dir.c_str(), &st) == 0) {
        const std::string devno = std::to_string(major(st.st_dev)) + ":" +
                                  std::to_string(minor(st.st_dev));
        std::error_code ec;
        fs::path block = fs::canonical(fs::path("/sys/dev/block") / devno, ec);
        if (!ec) {
            if (fs::exists(block / "partition")) block = block.parent_path();
            const std::string model = read_text_line(block / "device/model");
            if (!model.empty()) device_model = model;
            const std::string rotational = read_text_line(block / "queue/rotational");
            if (rotational == "0") device_class = "non-rotational (SSD)";
            else if (rotational == "1") device_class = "rotational (HDD)";
        }
    }

    std::string build_type;
#ifdef FILEDEDUP_BUILD_TYPE
    build_type = FILEDEDUP_BUILD_TYPE;
#endif
    if (build_type.empty()) {
#ifdef NDEBUG
        build_type = "unspecified (NDEBUG)";
#else
        build_type = "unspecified (no NDEBUG)";
#endif
    }

    return json{
        {"kernel", kernel},
        {"architecture", architecture},
        {"cpu_model", detect_cpu_model()},
        {"logical_cpus", std::max(1u, std::thread::hardware_concurrency())},
        {"memory_total_mib", memory_mib},
        {"compiler", __VERSION__},
        {"build_type", build_type},
        {"lmdb_version", MDB_VERSION_STRING},
        {"storage", {
            {"device_model", device_model},
            {"device_class", device_class},
            {"source", mount.source.empty() ? "unknown" : mount.source},
            {"filesystem", mount.filesystem.empty() ? "unknown" : mount.filesystem},
            {"mount_point", mount.mount_point.empty() ? "unknown" : mount.mount_point},
            {"mount_options", mount.options.empty() ? "unknown" : mount.options},
        }},
    };
}

void evict_file_cache(const fs::path& file_path) {
#ifdef __linux__
    const int fd = ::open(file_path.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(fd);
    }
#else
    (void)file_path;
#endif
}

uint64_t file_allocated_bytes(const fs::path& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_blocks) * 512ULL;
}

uint64_t file_apparent_bytes(const fs::path& path) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

uint64_t read_proc_rss_kib(const char* field_name) {
    std::ifstream ifs("/proc/self/status");
    if (!ifs) return 0;
    std::string line;
    const std::string prefix = std::string(field_name) + ":";
    while (std::getline(ifs, line)) {
        if (line.rfind(prefix, 0) == 0) {
            std::istringstream iss(line.substr(prefix.size()));
            uint64_t kb = 0;
            iss >> kb;
            return kb;
        }
    }
    return 0;
}

struct HeapUsage {
    uint64_t vm_data_kib = 0;
    uint64_t allocated_bytes = 0;
};

HeapUsage read_heap_usage() {
    HeapUsage usage;
    usage.vm_data_kib = read_proc_rss_kib("VmData");
#ifdef __GLIBC__
    usage.allocated_bytes = mallinfo2().uordblks;
#endif
    return usage;
}

template <typename Fn>
json measure_heap_stability(std::size_t iterations, Fn&& fn) {
    // Trigger lazy allocator/arena initialization before the baseline. Subsequent
    // samples distinguish reusable high-water marks from growing live heap.
    fn();
    const HeapUsage start = read_heap_usage();
    json samples = json::array();
    for (std::size_t i = 0; i < iterations; ++i) {
        fn();
        const HeapUsage sample = read_heap_usage();
        samples.push_back({
            {"iteration", i + 1},
            {"vm_data_mib", static_cast<double>(sample.vm_data_kib) / 1024.0},
            {"allocated_mib", static_cast<double>(sample.allocated_bytes) / (1024.0 * 1024.0)},
        });
    }
    const HeapUsage end = read_heap_usage();
    const auto signed_delta = [](uint64_t a, uint64_t b) {
        return static_cast<double>(a) - static_cast<double>(b);
    };
    const double vm_data_growth_mib = signed_delta(end.vm_data_kib, start.vm_data_kib) / 1024.0;
    const double allocated_growth_mib =
        signed_delta(end.allocated_bytes, start.allocated_bytes) / (1024.0 * 1024.0);
    constexpr double kGrowthBudgetMiB = 8.0;
#ifdef __GLIBC__
    const bool ok = vm_data_growth_mib <= kGrowthBudgetMiB &&
                    allocated_growth_mib <= kGrowthBudgetMiB;
#else
    const bool ok = vm_data_growth_mib <= kGrowthBudgetMiB;
#endif
    return json{
        {"ok", ok},
        {"iterations", iterations},
        {"growth_budget_mib", kGrowthBudgetMiB},
        {"start_vm_data_mib", static_cast<double>(start.vm_data_kib) / 1024.0},
        {"end_vm_data_mib", static_cast<double>(end.vm_data_kib) / 1024.0},
        {"vm_data_growth_mib", vm_data_growth_mib},
        {"start_allocated_mib", static_cast<double>(start.allocated_bytes) / (1024.0 * 1024.0)},
        {"end_allocated_mib", static_cast<double>(end.allocated_bytes) / (1024.0 * 1024.0)},
        {"allocated_growth_mib", allocated_growth_mib},
        {"samples", std::move(samples)},
    };
}

std::string make_synthetic_path(std::size_t idx) {
    std::string base = "/archive/2026/bucket_" + std::to_string(idx % 200) +
                       "/sub_" + std::to_string((idx / 200) % 50) +
                       "/file_" + std::to_string(idx) + ".jpg";
    if (idx % 10 == 0) {
        // 10% paths > 511 bytes to exercise SHA-256(path) secondary indexing beyond LMDB key limit.
        std::string padding;
        padding.reserve(540);
        for (int k = 0; k < 27; ++k) {
            padding += "nested_directory_seg/";
        }
        return "/archive/" + padding + "long_file_" + std::to_string(idx) + ".jpg";
    }
    return base;
}

filededup::Sha256Digest make_synthetic_sha256(std::size_t idx) {
    // 10% duplicate digests (matching Section 13.2 benchmark methodology).
    const uint64_t group_id = (idx % 10 == 1) ? static_cast<uint64_t>(idx / 10) : static_cast<uint64_t>(idx);
    filededup::Sha256Digest digest{};
    std::uint64_t x = group_id ^ 0x9E3779B97F4A7C15ULL;
    for (int w = 0; w < 4; ++w) {
        x += 0x9E3779B97F4A7C15ULL;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31);
        std::memcpy(digest.data() + w * 8, &z, 8);
    }
    return digest;
}

uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    uint64_t z = x;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

uint64_t flip_hash_bits(uint64_t hash, int count) {
    for (int i = 0; i < count; ++i) hash ^= (1ULL << (i * 7));
    return hash;
}

std::pair<uint64_t, uint64_t> make_synthetic_perceptual_hashes(std::size_t idx) {
    constexpr uint64_t kBaseA = 0x123456789ABCDEF0ULL;
    constexpr uint64_t kBaseB = 0xFEDCBA9876543210ULL;
    if (idx == 100) return {kBaseA, kBaseA};
    if (idx == 5100) return {flip_hash_bits(kBaseA, 5), flip_hash_bits(kBaseA, 5)};
    if (idx == 200) return {kBaseB, kBaseB};
    if (idx == 7200) return {flip_hash_bits(kBaseB, 8), flip_hash_bits(kBaseB, 8)};
    return {splitmix64(idx ^ 0xA0761D6478BD642FULL),
            splitmix64(idx ^ 0xE7037ED1A0B428DBULL)};
}

struct ForkResult {
    bool ok = false;
    json payload;
    double peak_rss_mib = 0.0;
};

template <typename Fn>
ForkResult run_isolated_child(Fn&& fn) {
    ForkResult result;
    int pipefd[2];
    if (::pipe(pipefd) != 0) {
        return result;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return result;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        json out = fn();
        const std::string s = out.dump();
        std::size_t written = 0;
        while (written < s.size()) {
            const ssize_t n = ::write(pipefd[1], s.data() + written, s.size() - written);
            if (n <= 0) break;
            written += static_cast<std::size_t>(n);
        }
        ::close(pipefd[1]);
        ::_exit(0);
    }

    ::close(pipefd[1]);
    std::string raw;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) raw.append(buf, static_cast<std::size_t>(n));
        else break;
    }
    ::close(pipefd[0]);

    int status = 0;
    struct rusage ru{};
    if (::wait4(pid, &status, 0, &ru) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        try {
            result.payload = json::parse(raw);
            result.peak_rss_mib = static_cast<double>(ru.ru_maxrss) / 1024.0;
            result.ok = true;
        } catch (...) {
            result.ok = false;
        }
    }
    return result;
}

std::vector<std::string> build_lookup_samples(const std::vector<std::size_t>& indices,
                                              std::vector<std::string>& normal_paths,
                                              std::vector<std::string>& long_paths,
                                              std::vector<filededup::Sha256Digest>& shas) {
    std::vector<std::string> sha_hexes;
    normal_paths.clear();
    long_paths.clear();
    shas.clear();
    normal_paths.reserve(indices.size());
    long_paths.reserve(indices.size());
    shas.reserve(indices.size());
    sha_hexes.reserve(indices.size());
    for (std::size_t idx : indices) {
        const std::size_t norm_i = (idx % 10 == 0) ? (idx + 1) : idx;
        const std::size_t long_i = (idx / 10) * 10;
        normal_paths.push_back(make_synthetic_path(norm_i));
        long_paths.push_back(make_synthetic_path(long_i));
        auto d = make_synthetic_sha256(idx);
        shas.push_back(d);
        sha_hexes.push_back(filededup::sha256_raw_to_hex(d));
    }
    return sha_hexes;
}

json benchmark_lmdb_lookups(const fs::path& db_path,
                            const std::vector<std::string>& normal_paths,
                            const std::vector<std::string>& long_paths,
                            const std::vector<filededup::Sha256Digest>& shas,
                            std::size_t heap_iterations) {
    auto run_phase = [&](filededup::CatalogStore& store) {
        std::size_t sink = 0;

        auto t0 = SteadyClock::now();
        for (const auto& p : normal_paths) {
            if (store.find_file_by_path(p).has_value()) ++sink;
        }
        auto t1 = SteadyClock::now();

        for (const auto& p : long_paths) {
            if (store.find_file_by_path(p).has_value()) ++sink;
        }
        auto t2 = SteadyClock::now();

        for (const auto& s : shas) {
            sink += store.find_files_by_sha256(s).size();
        }
        auto t3 = SteadyClock::now();

        const double denom = std::max<std::size_t>(1, normal_paths.size());
        return json{
            {"path_normal_ms_per_op", elapsed_ms(t0, t1) / denom},
            {"path_long_ms_per_op", elapsed_ms(t1, t2) / denom},
            {"sha256_ms_per_op", elapsed_ms(t2, t3) / denom},
            {"hits", static_cast<uint64_t>(sink)},
        };
    };

    evict_file_cache(db_path / "data.mdb");

    filededup::CatalogConfig cfg;
    cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
    cfg.read_only = true;
    filededup::CatalogStore store;
    std::string err;
    const auto open_t0 = SteadyClock::now();
    const bool opened = store.open(db_path, cfg, &err);
    const double open_ms = elapsed_ms(open_t0, SteadyClock::now());
    if (!opened) {
        return json{{"ok", false}, {"error", err}};
    }

    // Same queries, but all sharing one read snapshot (one LMDB read txn for the whole phase).
    auto run_snapshot_phase = [&]() {
        std::size_t sink = 0;
        std::string snap_err;
        auto snap = store.begin_read(&snap_err);
        if (!snap) return json{{"ok", false}, {"error", snap_err}};

        auto t0 = SteadyClock::now();
        for (const auto& p : normal_paths) {
            if (snap->find_file_by_path(p).has_value()) ++sink;
        }
        auto t1 = SteadyClock::now();
        for (const auto& p : long_paths) {
            if (snap->find_file_by_path(p).has_value()) ++sink;
        }
        auto t2 = SteadyClock::now();
        for (const auto& s : shas) {
            sink += snap->find_files_by_sha256(s).size();
        }
        auto t3 = SteadyClock::now();

        const double denom = std::max<std::size_t>(1, normal_paths.size());
        return json{
            {"ok", true},
            {"path_normal_ms_per_op", elapsed_ms(t0, t1) / denom},
            {"path_long_ms_per_op", elapsed_ms(t1, t2) / denom},
            {"sha256_ms_per_op", elapsed_ms(t2, t3) / denom},
            {"hits", static_cast<uint64_t>(sink)},
        };
    };

    const json cold = run_phase(store);
    const json warm = run_phase(store);
    const json warm_snapshot = run_snapshot_phase();

    uint64_t scanned = 0;
    const auto scan_t0 = SteadyClock::now();
    store.for_each_file([&](const filededup::CatalogFileRecord&) {
        ++scanned;
        return true;
    });
    const double scan_ms = elapsed_ms(scan_t0, SteadyClock::now());

    const json heap_stability = measure_heap_stability(heap_iterations, [&]() {
        (void)run_phase(store);
    });

    return json{
        {"ok", true},
        {"open_ms", open_ms},
        {"cold", cold},
        {"warm", warm},
        {"warm_snapshot", warm_snapshot},
        {"full_scan_ms", scan_ms},
        {"scanned_rows", scanned},
        {"heap_stability", heap_stability},
    };
}

json semantic_detector_result(json result) {
    result.erase("created_at");
    return result;
}

json benchmark_lmdb_detector(const fs::path& db_path, std::size_t heap_iterations) {
    evict_file_cache(db_path / "data.mdb");

    filededup::CatalogConfig cfg;
    cfg.open_mode = filededup::CatalogOpenMode::OpenExisting;
    cfg.auto_grow = true;
    filededup::CatalogStore store;
    std::string err;
    if (!store.open(db_path, cfg, &err)) {
        return json{{"ok", false}, {"error", err}};
    }

    filededup::DetectorConfig detector_cfg;
    detector_cfg.threads = 1;
    detector_cfg.enable_exact = false;
    detector_cfg.enable_image_similarity = true;
    detector_cfg.enable_video_similarity = false;
    detector_cfg.enable_audio_similarity = false;
    detector_cfg.image_algorithm = "both";
    detector_cfg.image_threshold = 8;
    detector_cfg.image_dhash_threshold = 10;

    const auto cold_t0 = SteadyClock::now();
    const json cold = filededup::DuplicateDetectorEngine::run(store, detector_cfg, &err);
    const double cold_ms = elapsed_ms(cold_t0, SteadyClock::now());
    if (cold.value("status", "failed") != "completed") {
        return json{{"ok", false}, {"error", cold.value("error", err)}};
    }

    const auto warm_t0 = SteadyClock::now();
    const json warm = filededup::DuplicateDetectorEngine::run(store, detector_cfg, &err);
    const double warm_ms = elapsed_ms(warm_t0, SteadyClock::now());
    if (warm.value("status", "failed") != "completed") {
        return json{{"ok", false}, {"error", warm.value("error", err)}};
    }
    const bool parity_ok = semantic_detector_result(cold) == semantic_detector_result(warm);

    bool repeat_ok = true;
    const json heap_stability = measure_heap_stability(heap_iterations, [&]() {
        const json repeated = filededup::DuplicateDetectorEngine::run(store, detector_cfg, &err);
        if (repeated.value("status", "failed") != "completed" ||
            semantic_detector_result(repeated) != semantic_detector_result(warm)) {
            repeat_ok = false;
        }
    });
    const auto integrity = store.check_integrity();

    return json{
        {"ok", true},
        {"cold_ms", cold_ms},
        {"warm_ms", warm_ms},
        {"cold_warm_speedup", warm_ms > 0.0 ? cold_ms / warm_ms : 0.0},
        {"summary", cold.at("summary")},
        {"parity_ok", parity_ok && repeat_ok},
        {"integrity_ok", integrity.ok},
        {"integrity_issues", integrity.issues},
        {"heap_stability", heap_stability},
    };
}

json benchmark_json_baseline(const fs::path& json_path,
                             std::size_t n,
                             const std::vector<std::string>& normal_paths,
                             const std::vector<std::string>& long_paths,
                             const std::vector<std::string>& sha_hexes) {
    // 1. Serialize JSON manifest.
    const auto ser_t0 = SteadyClock::now();
    {
        std::ofstream ofs(json_path);
        if (!ofs) return json{{"ok", false}, {"error", "cannot write json file"}};
        ofs << "{\"schema_version\":\"1.0\",\"tool\":\"file_scanner\",\"files\":[";
        for (std::size_t i = 0; i < n; ++i) {
            if (i > 0) ofs << ",";
            const std::string p = make_synthetic_path(i);
            const std::string sha = filededup::sha256_raw_to_hex(make_synthetic_sha256(i));
            ofs << "{\"file_id\":" << i
                << ",\"path\":\"" << p << "\""
                << ",\"size_bytes\":" << (1000 + (i % 50000))
                << ",\"sha256\":\"" << sha << "\""
                << ",\"width\":4000,\"height\":3000"
                << ",\"date_time_original\":\"2024:05:17 14:32:45\""
                << ",\"camera_make\":\"Canon\",\"camera_model\":\"EOS R6\"}";
        }
        ofs << "]}";
    }
    const double serialize_ms = elapsed_ms(ser_t0, SteadyClock::now());
    const uint64_t disk_bytes = file_apparent_bytes(json_path);

    evict_file_cache(json_path);

    // 2. Parse full DOM + build lookup maps.
    const auto parse_t0 = SteadyClock::now();
    std::ifstream ifs(json_path);
    json doc;
    ifs >> doc;
    const double parse_ms = elapsed_ms(parse_t0, SteadyClock::now());

    const auto idx_t0 = SteadyClock::now();
    std::unordered_map<std::string, std::size_t> by_path;
    std::unordered_map<std::string, std::vector<std::size_t>> by_sha;
    by_path.reserve(n);
    by_sha.reserve(n);
    const auto& files = doc.at("files");
    for (std::size_t i = 0; i < files.size(); ++i) {
        by_path[files[i].at("path").get<std::string>()] = i;
        by_sha[files[i].at("sha256").get<std::string>()].push_back(i);
    }
    const double index_ms = elapsed_ms(idx_t0, SteadyClock::now());

    std::size_t sink = 0;
    const auto l0 = SteadyClock::now();
    for (const auto& p : normal_paths) {
        if (by_path.find(p) != by_path.end()) ++sink;
    }
    const auto l1 = SteadyClock::now();
    for (const auto& p : long_paths) {
        if (by_path.find(p) != by_path.end()) ++sink;
    }
    const auto l2 = SteadyClock::now();
    for (const auto& s : sha_hexes) {
        auto it = by_sha.find(s);
        if (it != by_sha.end()) sink += it->second.size();
    }
    const auto l3 = SteadyClock::now();
    const double denom = std::max<std::size_t>(1, normal_paths.size());

    return json{
        {"ok", true},
        {"serialize_ms", serialize_ms},
        {"parse_ms", parse_ms},
        {"index_ms", index_ms},
        {"disk_mib", static_cast<double>(disk_bytes) / (1024.0 * 1024.0)},
        {"path_normal_ms_per_op", elapsed_ms(l0, l1) / denom},
        {"path_long_ms_per_op", elapsed_ms(l1, l2) / denom},
        {"sha256_ms_per_op", elapsed_ms(l2, l3) / denom},
        {"hits", static_cast<uint64_t>(sink)},
    };
}

std::string fmt_double(double v, int prec = 4) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

std::string render_markdown_report(const json& report) {
    std::ostringstream md;
    md << "# Phase M4 Benchmark Report — LMDB Catalog vs. JSON DOM\n\n";
    md << "- **Generated at:** " << report.value("created_at", "") << "\n";
    md << "- **Lookups per phase:** " << report.value("lookups", 0) << "\n";
    md << "- **Synthetic dataset:** 10% paths > 511 B, 10% duplicate `sha256`, "
          "batch size 5,000, hot `CatalogMediaMetadata` and cached image hashes populated per row\n";
    md << "- **Cache methodology:** `posix_fadvise(POSIX_FADV_DONTNEED)` before cold phases; "
          "warm phases are immediate repeats. Cold results are best-effort, not a rebooted-system cache.\n";
    md << "- **Heap methodology:** repeated warm workloads; growth budget is 8 MiB for both "
          "Linux `VmData` and glibc allocated heap after warmup.\n\n";

    const auto& env = report.at("environment");
    const auto& storage = env.at("storage");
    md << "## Environment\n\n";
    md << "| Item | Value |\n| --- | --- |\n";
    md << "| Kernel / architecture | " << env.at("kernel").get<std::string>()
       << " / " << env.at("architecture").get<std::string>() << " |\n";
    md << "| CPU | " << env.at("cpu_model").get<std::string>()
       << " (" << env.at("logical_cpus").get<unsigned>() << " logical CPUs) |\n";
    md << "| Memory | " << fmt_double(env.at("memory_total_mib").get<double>() / 1024.0, 1)
       << " GiB |\n";
    md << "| Storage | " << storage.at("device_model").get<std::string>() << "; "
       << storage.at("device_class").get<std::string>() << "; "
       << storage.at("source").get<std::string>() << " |\n";
    md << "| Filesystem | **" << storage.at("filesystem").get<std::string>() << "** at "
       << storage.at("mount_point").get<std::string>() << " ("
       << storage.at("mount_options").get<std::string>() << ") |\n";
    md << "| Compiler / build | " << env.at("compiler").get<std::string>() << "; **"
       << env.at("build_type").get<std::string>() << "** |\n";
    md << "| LMDB | " << env.at("lmdb_version").get<std::string>() << " |\n\n";

    const auto& verification = report.at("verification");
    md << "## M4 Verification\n\n";
    md << "- **Overall:** " << (verification.at("overall_ok").get<bool>() ? "PASS" : "FAIL") << "\n";
    md << "- Shared-fixture LMDB/JSON lookup parity: "
       << (verification.at("lookup_parity_ok").get<bool>() ? "PASS" : "FAIL") << "\n";
    md << "- Repeated-operation heap stability: "
       << (verification.at("heap_stability_ok").get<bool>() ? "PASS" : "FAIL") << "\n";
    md << "- Detector cold/warm/repeated output parity and catalog integrity: "
       << (verification.at("detector_ok").get<bool>() ? "PASS" : "FAIL") << "\n\n";

    md << "## LMDB Results\n\n";
    md << "| Rows | Build (s) | Build Peak RSS (MiB) | Disk apparent / alloc (MiB) | Integrity check | Open (ms) | "
          "Cold path (ms/op) | Warm path (ms/op) | Warm long >511B (ms/op) | Warm sha256 (ms/op) | "
          "Full scan (ms) | Lookup Peak RSS (MiB) |\n";
    md << "| ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";
    for (const auto& row : report.at("results")) {
        const auto& l = row.at("lmdb");
        const auto& lk = l.at("lookups");
        md << "| " << row.at("rows").get<std::size_t>()
           << " | " << fmt_double(l.at("build_ms").get<double>() / 1000.0, 2)
           << " | " << fmt_double(l.at("build_vmhwm_mib").get<double>(), 1)
           << " | " << fmt_double(l.at("disk_apparent_mib").get<double>(), 1)
           << " / " << fmt_double(l.at("disk_alloc_mib").get<double>(), 1)
           << " | " << (l.at("integrity_ok").get<bool>() ? "OK" : "FAIL")
           << " | " << fmt_double(lk.at("open_ms").get<double>(), 2)
           << " | " << fmt_double(lk.at("cold").at("path_normal_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(lk.at("warm").at("path_normal_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(lk.at("warm").at("path_long_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(lk.at("warm").at("sha256_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(lk.at("full_scan_ms").get<double>(), 1)
           << " | " << fmt_double(l.at("lookup_peak_rss_mib").get<double>(), 1)
           << " |\n";
    }

    md << "\n## LMDB Warm Lookups, Shared Read Snapshot (one read txn per phase)\n\n";
    md << "Same queries as the table above, but every lookup in a phase shares one LMDB read "
          "transaction. The difference from the per-call warm columns is the transaction "
          "setup/teardown cost paid on each call.\n\n";
    md << "| Rows | Per-call warm path (ms/op) | Snapshot warm path (ms/op) | "
          "Per-call warm long >511B (ms/op) | Snapshot warm long >511B (ms/op) | "
          "Per-call warm sha256 (ms/op) | Snapshot warm sha256 (ms/op) |\n";
    md << "| ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";
    for (const auto& row : report.at("results")) {
        const auto& lk = row.at("lmdb").at("lookups");
        if (!lk.contains("warm_snapshot") || !lk.at("warm_snapshot").value("ok", false)) continue;
        const auto& w = lk.at("warm");
        const auto& s = lk.at("warm_snapshot");
        md << "| " << row.at("rows").get<std::size_t>()
           << " | " << fmt_double(w.at("path_normal_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(s.at("path_normal_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(w.at("path_long_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(s.at("path_long_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(w.at("sha256_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(s.at("sha256_ms_per_op").get<double>(), 4)
           << " |\n";
    }

    md << "\n## JSON DOM Baseline (Capped to Avoid OOM)\n\n";
    md << "| Rows | Serialize (s) | Parse (ms) | Hash-Map Index (ms) | Disk (MiB) | "
          "Path lookup (ms/op) | SHA-256 lookup (ms/op) | Peak RSS (MiB) |\n";
    md << "| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";
    for (const auto& row : report.at("results")) {
        if (!row.contains("json") || row.at("json").is_null()) continue;
        const auto& j = row.at("json");
        md << "| " << row.at("rows").get<std::size_t>()
           << " | " << fmt_double(j.at("serialize_ms").get<double>() / 1000.0, 2)
           << " | " << fmt_double(j.at("parse_ms").get<double>(), 1)
           << " | " << fmt_double(j.at("index_ms").get<double>(), 1)
           << " | " << fmt_double(j.at("disk_mib").get<double>(), 1)
           << " | " << fmt_double(j.at("path_normal_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(j.at("sha256_ms_per_op").get<double>(), 4)
           << " | " << fmt_double(j.at("peak_rss_mib").get<double>(), 1)
           << " |\n";
    }
    md << "\n## LMDB Cached Image Detector Scaling\n\n";
    md << "Single-threaded image similarity using persisted pHash/dHash values; exact, video, and audio "
          "stages are disabled so this measures indexing and cached-feature matching without media decoding. "
          "Every run replaces and verifies the same semantic groups.\n\n";
    md << "| Rows | Cold (s) | Warm (s) | Cold/Warm Speedup | Similar Groups | Output Parity | Integrity | Peak RSS (MiB) |\n";
    md << "| ---: | ---: | ---: | ---: | ---: | :---: | :---: | ---: |\n";
    for (const auto& row : report.at("results")) {
        if (!row.contains("detector") || row.at("detector").is_null()) continue;
        const auto& d = row.at("detector");
        md << "| " << row.at("rows").get<std::size_t>()
           << " | " << fmt_double(d.at("cold_ms").get<double>() / 1000.0, 3)
           << " | " << fmt_double(d.at("warm_ms").get<double>() / 1000.0, 3)
           << " | " << fmt_double(d.at("cold_warm_speedup").get<double>(), 2) << "x"
           << " | " << d.at("summary").at("similar_image_groups").get<std::size_t>()
           << " | " << (d.at("parity_ok").get<bool>() ? "PASS" : "FAIL")
           << " | " << (d.at("integrity_ok").get<bool>() ? "OK" : "FAIL")
           << " | " << fmt_double(d.at("peak_rss_mib").get<double>(), 1)
           << " |\n";
    }

    md << "\n## Repeated-Operation Heap Stability\n\n";
    md << "An additional warm-up pass runs before each baseline to trigger lazy allocator initialization. "
          "Stable or negative deltas indicate allocator reuse rather than monotonically growing live state.\n\n";
    md << "| Rows | Workload | Iterations | VmData Growth (MiB) | Allocated Heap Growth (MiB) | Result |\n";
    md << "| ---: | --- | ---: | ---: | ---: | :---: |\n";
    for (const auto& row : report.at("results")) {
        const auto& h = row.at("lmdb").at("lookups").at("heap_stability");
        md << "| " << row.at("rows").get<std::size_t>() << " | LMDB point lookups"
           << " | " << h.at("iterations").get<std::size_t>()
           << " | " << fmt_double(h.at("vm_data_growth_mib").get<double>(), 3)
           << " | " << fmt_double(h.at("allocated_growth_mib").get<double>(), 3)
           << " | " << (h.at("ok").get<bool>() ? "PASS" : "FAIL") << " |\n";
        if (row.contains("detector") && row.at("detector").is_object()) {
            const auto& dh = row.at("detector").at("heap_stability");
            md << "| " << row.at("rows").get<std::size_t>() << " | LMDB cached image detector"
               << " | " << dh.at("iterations").get<std::size_t>()
               << " | " << fmt_double(dh.at("vm_data_growth_mib").get<double>(), 3)
               << " | " << fmt_double(dh.at("allocated_growth_mib").get<double>(), 3)
               << " | " << (dh.at("ok").get<bool>() ? "PASS" : "FAIL") << " |\n";
        }
    }
    return md.str();
}

void print_usage() {
    std::cout
        << "Usage: benchmark_catalog [options]\n"
        << "\n"
        << "Options:\n"
        << "  --sizes <csv>            Comma-separated row counts (default: 10000,100000,1000000)\n"
        << "  --work-dir <path>        Temporary directory for benchmark artifacts (default: ./bench_tmp)\n"
        << "  --lookups <N>            Point lookups per measurement phase (default: 10000)\n"
        << "  --json-max-rows <N>      Max row count for JSON DOM baseline (default: 100000)\n"
        << "  --detector-max-rows <N>  Max rows for cached LMDB detector benchmark; 0 disables (default: 100000)\n"
        << "  --heap-iterations <N>    Repeated warm passes for heap-growth checks (default: 3)\n"
        << "  --output <path>          Write JSON benchmark report to file\n"
        << "  --markdown <path>        Write Markdown benchmark report to file\n"
        << "  --keep                   Keep generated LMDB/JSON artifacts\n"
        << "  -h, --help               Show this help message\n";
}

std::vector<std::size_t> parse_sizes(const std::string& csv) {
    std::vector<std::size_t> out;
    std::istringstream iss(csv);
    std::string tok;
    while (std::getline(iss, tok, ',')) {
        if (tok.empty()) continue;
        const long long v = std::stoll(tok);
        if (v < 1) throw std::invalid_argument("size must be >= 1");
        out.push_back(static_cast<std::size_t>(v));
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::size_t> sizes = {10000, 100000, 1000000};
    fs::path work_dir = "./bench_tmp";
    std::size_t lookups = 10000;
    std::size_t json_max_rows = 100000;
    std::size_t detector_max_rows = 100000;
    std::size_t heap_iterations = 3;
    std::string output_json;
    std::string output_md;
    bool keep_files = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        try {
            if (a == "-h" || a == "--help") {
                print_usage();
                return 0;
            } else if (a == "--sizes" && i + 1 < argc) {
                sizes = parse_sizes(argv[++i]);
            } else if (a == "--work-dir" && i + 1 < argc) {
                work_dir = argv[++i];
            } else if (a == "--lookups" && i + 1 < argc) {
                const long long v = std::stoll(argv[++i]);
                if (v < 1) throw std::invalid_argument("lookups must be >= 1");
                lookups = static_cast<std::size_t>(v);
            } else if (a == "--json-max-rows" && i + 1 < argc) {
                const long long v = std::stoll(argv[++i]);
                if (v < 0) throw std::invalid_argument("json-max-rows must be >= 0");
                json_max_rows = static_cast<std::size_t>(v);
            } else if (a == "--detector-max-rows" && i + 1 < argc) {
                const long long v = std::stoll(argv[++i]);
                if (v < 0) throw std::invalid_argument("detector-max-rows must be >= 0");
                detector_max_rows = static_cast<std::size_t>(v);
            } else if (a == "--heap-iterations" && i + 1 < argc) {
                const long long v = std::stoll(argv[++i]);
                if (v < 1) throw std::invalid_argument("heap-iterations must be >= 1");
                heap_iterations = static_cast<std::size_t>(v);
            } else if (a == "--output" && i + 1 < argc) {
                output_json = argv[++i];
            } else if (a == "--markdown" && i + 1 < argc) {
                output_md = argv[++i];
            } else if (a == "--keep") {
                keep_files = true;
            } else {
                std::cerr << "Unknown or incomplete option: " << a << "\n";
                return 2;
            }
        } catch (const std::exception& ex) {
            std::cerr << "Invalid argument for " << a << ": " << ex.what() << "\n";
            return 2;
        }
    }

    std::error_code ec;
    fs::create_directories(work_dir, ec);
    if (ec) {
        std::cerr << "Cannot create work directory '" << work_dir.string() << "': " << ec.message() << "\n";
        return 1;
    }

    const json environment = collect_environment(work_dir);
    json results = json::array();
    constexpr std::size_t kBatchSize = 5000;

    for (std::size_t n : sizes) {
        const fs::path db_dir = work_dir / ("bench_" + std::to_string(n) + ".lmdb");
        const fs::path json_file = work_dir / ("bench_" + std::to_string(n) + ".json");
        fs::remove_all(db_dir, ec);
        fs::remove(json_file, ec);

        // Deterministic pseudo-random lookup indices covering full range.
        const std::size_t q_count = std::min(lookups, n);
        std::vector<std::size_t> q_indices;
        q_indices.reserve(q_count);
        uint64_t rng = 0x123456789ABCDEF0ULL ^ static_cast<uint64_t>(n);
        for (std::size_t i = 0; i < q_count; ++i) {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            q_indices.push_back(static_cast<std::size_t>(rng % n));
        }

        std::vector<std::string> normal_paths, long_paths;
        std::vector<filededup::Sha256Digest> shas;
        const auto sha_hexes = build_lookup_samples(q_indices, normal_paths, long_paths, shas);

        // Build LMDB catalog.
        double build_ms = 0.0;
        double integrity_ms = 0.0;
        bool integrity_ok = false;
        uint64_t apparent_bytes = 0;
        uint64_t alloc_bytes = 0;
        uint64_t build_rss_kib = 0;
        {
            filededup::CatalogConfig cfg;
            cfg.open_mode = filededup::CatalogOpenMode::CreateIfMissing;
            cfg.initial_map_size = 256ULL * 1024ULL * 1024ULL;
            cfg.auto_grow = true;
            cfg.max_grow_retries = 12;
            filededup::CatalogStore store;
            std::string err;
            if (!store.open(db_dir, cfg, &err)) {
                std::cerr << "Failed creating benchmark catalog: " << err << "\n";
                return 1;
            }

            const auto t0 = SteadyClock::now();
            for (std::size_t off = 0; off < n; off += kBatchSize) {
                const std::size_t end_idx = std::min(off + kBatchSize, n);
                const bool ok = store.with_write_txn([&](filededup::CatalogStore::WriteBatch& batch) {
                    for (std::size_t i = off; i < end_idx; ++i) {
                        filededup::CatalogFileRecord rec;
                        rec.file_id = static_cast<uint64_t>(i + 1);
                        rec.path = make_synthetic_path(i);
                        rec.size_bytes = 1000 + (i % 50000);
                        rec.has_dev_inode = true;
                        rec.device_id = 1;
                        rec.inode = static_cast<uint64_t>(100000 + i);
                        rec.mtime_ns = 1700000000000000000LL + static_cast<int64_t>(i);
                        rec.category = filededup::FileCategory::Image;
                        rec.metadata_state = filededup::MetadataState::Done;
                        rec.hash_state = filededup::HashState::Full;
                        rec.has_full_sha256 = true;
                        rec.full_sha256 = make_synthetic_sha256(i);
                        const auto [phash, dhash] = make_synthetic_perceptual_hashes(i);
                        rec.has_phash = true;
                        rec.has_dhash = true;
                        rec.phash = phash;
                        rec.dhash = dhash;
                        if (batch.upsert_file(rec, &err) == 0) return false;

                        filededup::CatalogMediaMetadata meta;
                        meta.file_id = rec.file_id;
                        meta.width = 4000;
                        meta.height = 3000;
                        meta.non_null_field_count = 4;
                        meta.total_field_count = 15;
                        meta.raw_source = "exiftool";
                        meta.date_time_original = "2024:05:17 14:32:45";
                        meta.date_timezone_status = "unknown";
                        meta.camera_make = "Canon";
                        meta.camera_model = "EOS R6";
                        if (!batch.put_metadata(meta, &err)) return false;
                    }
                    return true;
                }, &err);
                if (!ok) {
                    std::cerr << "Benchmark insert failed at N=" << n << ": " << err << "\n";
                    return 1;
                }
            }
            build_ms = elapsed_ms(t0, SteadyClock::now());
            build_rss_kib = read_proc_rss_kib("VmHWM");

            const auto int_t0 = SteadyClock::now();
            const auto report = store.check_integrity();
            integrity_ms = elapsed_ms(int_t0, SteadyClock::now());
            integrity_ok = report.ok;
            if (!integrity_ok) {
                std::cerr << "Integrity check FAILED at N=" << n << " ("
                          << report.issues.size() << " issues)\n";
                return 1;
            }
            store.close();
            apparent_bytes = file_apparent_bytes(db_dir / "data.mdb");
            alloc_bytes = file_allocated_bytes(db_dir / "data.mdb");
        }

        // Measure cold/warm LMDB lookups + full scan in an isolated child for clean peak RSS.
        const auto lmdb_child = run_isolated_child([&]() {
            return benchmark_lmdb_lookups(db_dir, normal_paths, long_paths, shas, heap_iterations);
        });
        if (!lmdb_child.ok || !lmdb_child.payload.value("ok", false)) {
            std::cerr << "LMDB lookup child failed at N=" << n << "\n";
            return 1;
        }

        json entry = {
            {"rows", n},
            {"lmdb", {
                {"build_ms", build_ms},
                {"build_vmhwm_mib", static_cast<double>(build_rss_kib) / 1024.0},
                {"integrity_ok", integrity_ok},
                {"integrity_ms", integrity_ms},
                {"disk_apparent_mib", static_cast<double>(apparent_bytes) / (1024.0 * 1024.0)},
                {"disk_alloc_mib", static_cast<double>(alloc_bytes) / (1024.0 * 1024.0)},
                {"lookup_peak_rss_mib", lmdb_child.peak_rss_mib},
                {"lookups", lmdb_child.payload},
            }},
        };

        if (n <= json_max_rows) {
            const auto json_child = run_isolated_child([&]() {
                return benchmark_json_baseline(json_file, n, normal_paths, long_paths, sha_hexes);
            });
            if (json_child.ok && json_child.payload.value("ok", false)) {
                json jres = json_child.payload;
                jres["peak_rss_mib"] = json_child.peak_rss_mib;
                entry["json"] = std::move(jres);
            } else {
                entry["json"] = nullptr;
            }
        } else {
            entry["json"] = nullptr;
        }

        if (entry.at("json").is_object()) {
            const auto& lookups_json = entry.at("lmdb").at("lookups");
            const auto json_hits = entry.at("json").at("hits");
            const bool parity = lookups_json.at("cold").at("hits") == json_hits &&
                                lookups_json.at("warm").at("hits") == json_hits &&
                                lookups_json.at("warm_snapshot").at("hits") == json_hits;
            entry["lmdb"]["lookup_parity_ok"] = parity;
        } else {
            entry["lmdb"]["lookup_parity_ok"] = nullptr;
        }

        if (detector_max_rows > 0 && n <= detector_max_rows) {
            const auto detector_child = run_isolated_child([&]() {
                return benchmark_lmdb_detector(db_dir, heap_iterations);
            });
            if (!detector_child.ok || !detector_child.payload.value("ok", false)) {
                std::cerr << "LMDB detector child failed at N=" << n;
                if (detector_child.payload.contains("error")) {
                    std::cerr << ": " << detector_child.payload.at("error").get<std::string>();
                }
                std::cerr << "\n";
                return 1;
            }
            json detector = detector_child.payload;
            detector["peak_rss_mib"] = detector_child.peak_rss_mib;
            entry["detector"] = std::move(detector);
        } else {
            entry["detector"] = nullptr;
        }

        const bool lookup_heap_ok = entry.at("lmdb").at("lookups").at("heap_stability").at("ok");
        const bool detector_ok = !entry.at("detector").is_object() ||
            (entry.at("detector").at("parity_ok").get<bool>() &&
             entry.at("detector").at("integrity_ok").get<bool>());
        entry["verification"] = {
            {"lookup_parity_ok", entry.at("lmdb").at("lookup_parity_ok")},
            {"heap_stability_ok", lookup_heap_ok &&
                (!entry.at("detector").is_object() ||
                 entry.at("detector").at("heap_stability").at("ok").get<bool>())},
            {"detector_ok", detector_ok},
        };

        std::cout << "[N=" << n << "] LMDB build=" << fmt_double(build_ms / 1000.0, 2)
                  << "s, alloc=" << fmt_double(static_cast<double>(alloc_bytes) / (1024.0 * 1024.0), 1)
                  << " MiB, open=" << fmt_double(lmdb_child.payload.at("open_ms").get<double>(), 2)
                  << " ms, cold_path=" << fmt_double(lmdb_child.payload.at("cold").at("path_normal_ms_per_op").get<double>(), 4)
                  << " ms/op, warm_path=" << fmt_double(lmdb_child.payload.at("warm").at("path_normal_ms_per_op").get<double>(), 4)
                  << " ms/op, warm_sha=" << fmt_double(lmdb_child.payload.at("warm").at("sha256_ms_per_op").get<double>(), 4)
                  << " ms/op, rss=" << fmt_double(lmdb_child.peak_rss_mib, 1) << " MiB";
        if (entry.contains("json") && entry["json"].is_object()) {
            const auto& j = entry["json"];
            std::cout << " | JSON parse=" << fmt_double(j.at("parse_ms").get<double>(), 1)
                      << " ms, disk=" << fmt_double(j.at("disk_mib").get<double>(), 1)
                      << " MiB, rss=" << fmt_double(j.at("peak_rss_mib").get<double>(), 1) << " MiB";
        }
        if (entry.at("detector").is_object()) {
            const auto& d = entry["detector"];
            std::cout << " | detector cold=" << fmt_double(d.at("cold_ms").get<double>() / 1000.0, 3)
                      << "s, warm=" << fmt_double(d.at("warm_ms").get<double>() / 1000.0, 3)
                      << "s, rss=" << fmt_double(d.at("peak_rss_mib").get<double>(), 1) << " MiB";
        }
        std::cout << "\n";

        results.push_back(std::move(entry));

        if (!keep_files) {
            fs::remove_all(db_dir, ec);
            fs::remove(json_file, ec);
        }
    }

    if (!keep_files) {
        fs::remove_all(work_dir, ec);
    }

    bool lookup_parity_ok = true;
    bool heap_stability_ok = true;
    bool detector_ok = true;
    for (const auto& row : results) {
        const auto& v = row.at("verification");
        if (!v.at("lookup_parity_ok").is_null()) {
            lookup_parity_ok = lookup_parity_ok && v.at("lookup_parity_ok").get<bool>();
        }
        heap_stability_ok = heap_stability_ok && v.at("heap_stability_ok").get<bool>();
        detector_ok = detector_ok && v.at("detector_ok").get<bool>();
    }
    const bool overall_ok = lookup_parity_ok && heap_stability_ok && detector_ok;

    json report = {
        {"schema_version", "1.0"},
        {"tool", "benchmark_catalog"},
        {"created_at", filededup::utc_now_iso8601()},
        {"environment", environment},
        {"lookups", lookups},
        {"json_max_rows", json_max_rows},
        {"detector_max_rows", detector_max_rows},
        {"heap_iterations", heap_iterations},
        {"verification", {
            {"overall_ok", overall_ok},
            {"lookup_parity_ok", lookup_parity_ok},
            {"heap_stability_ok", heap_stability_ok},
            {"detector_ok", detector_ok},
        }},
        {"results", std::move(results)},
    };

    if (!output_json.empty()) {
        std::string err;
        if (!filededup::write_json_manifest(output_json, report, &err)) {
            std::cerr << err << "\n";
            return 1;
        }
    }
    if (!output_md.empty()) {
        const fs::path md_path(output_md);
        if (md_path.has_parent_path()) {
            fs::create_directories(md_path.parent_path(), ec);
        }
        std::ofstream ofs(md_path);
        if (!ofs) {
            std::cerr << "Cannot write markdown report: " << output_md << "\n";
            return 1;
        }
        ofs << render_markdown_report(report);
    }

    if (!overall_ok) {
        std::cerr << "M4 verification failed; inspect the benchmark report for details.\n";
    }
    return overall_ok ? 0 : 1;
}
