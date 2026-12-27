#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace filededup {

struct ProcessResult {
    int exit_code = -1;
    std::vector<uint8_t> stdout_data;
};

// Executes an external command directly via POSIX pipe/fork/execvp without invoking a shell.
ProcessResult run_process_binary(const std::vector<std::string>& args);

// Runs fn(i) for i in [0, count) using up to num_threads worker threads.
void parallel_for(std::size_t count, std::size_t num_threads,
                  const std::function<void(std::size_t)>& fn);

// Network-mounted files are hashed serially to avoid NAS disk thrashing and
// SMB/NFS connection timeouts, independently of the local worker limit.
inline constexpr std::size_t kNetworkHashThreads = 1;

struct HashWorkPartition {
    std::vector<std::size_t> local_indices;
    std::vector<std::size_t> network_indices;
};

// Partitions original work-item indices using is_network(index).
HashWorkPartition partition_hash_work(
    std::size_t count,
    const std::function<bool(std::size_t)>& is_network);

// Runs local work with up to local_threads workers, then runs network work
// serially. The groups never overlap; fn receives the original work-item index.
void parallel_for_hash_work(const HashWorkPartition& work,
                            std::size_t local_threads,
                            const std::function<void(std::size_t)>& fn);

// SHA-256 helpers (OpenSSL EVP when available, pure C++ FIPS 180-4 fallback otherwise).
bool is_valid_sha256_hex(const std::string& hex);
std::string sha256_bytes(const uint8_t* data, std::size_t len);

// Sequential read-buffer size (bytes) recommended when hashing files on network
// mounts (CIFS/NFS), to amortize per-read round-trips. Local files use a smaller
// default buffer internally.
inline constexpr std::size_t kNetworkHashBufferBytes = 4 * 1024 * 1024;

std::optional<std::string> sha256_file_full(const std::filesystem::path& path,
                                            std::string* error_out = nullptr);
// As above, but with an explicit sequential read-buffer size (0 = internal default).
std::optional<std::string> sha256_file_full(const std::filesystem::path& path,
                                            std::size_t buffer_bytes,
                                            std::string* error_out = nullptr);
std::optional<std::string> sha256_file_partial(const std::filesystem::path& path,
                                               std::uint64_t file_size,
                                               std::size_t chunk_bytes = 65536,
                                               std::string* error_out = nullptr);

// 64-bit perceptual hash primitives.
uint64_t compute_phash_from_gray32(const uint8_t pixels[32 * 32]);
uint64_t compute_dhash_from_gray9x8(const uint8_t pixels[9 * 8]);
void downsample_gray_area(const uint8_t* src, int src_w, int src_h,
                          uint8_t* dst, int dst_w, int dst_h);

int hamming_distance(uint64_t a, uint64_t b);
std::string hash64_to_hex(uint64_t value);
std::optional<uint64_t> hex_to_hash64(const std::string& hex);

struct DecodedImageHashes {
    bool valid = false;
    uint64_t phash = 0;
    uint64_t dhash = 0;
    int width = 0;
    int height = 0;
    std::string error;
};

// Reads image dimensions from lightweight native headers (BMP, PGM, PPM, PNG, JPEG).
bool probe_image_dimensions_native(const std::filesystem::path& path, int& width, int& height);

// Decodes an image into 32x32 and 9x8 grayscale and computes pHash + dHash.
// Uses native C++ decoders for BMP/PGM/PPM and ffmpeg (with Pillow fallback) for other formats.
DecodedImageHashes compute_image_perceptual_hashes(const std::filesystem::path& path);

}  // namespace filededup
