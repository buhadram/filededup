#include "hashing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#ifdef FILEDEDUP_HAVE_OPENSSL
#include <openssl/evp.h>
#endif

namespace filededup {

namespace {

constexpr std::size_t kDefaultReadBufferBytes = 256 * 1024;

std::string bytes_to_hex(const uint8_t* bytes, std::size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (std::size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(bytes[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0F];
    }
    return out;
}

#ifndef FILEDEDUP_HAVE_OPENSSL
// Compact FIPS 180-4 SHA-256 fallback implementation when OpenSSL is not available.
class FallbackSha256 {
public:
    FallbackSha256() { reset(); }

    void reset() {
        state_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                  0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        bit_len_ = 0;
        buf_len_ = 0;
    }

    void update(const uint8_t* data, std::size_t len) {
        for (std::size_t i = 0; i < len; ++i) {
            buffer_[buf_len_++] = data[i];
            if (buf_len_ == 64) {
                transform(buffer_.data());
                bit_len_ += 512;
                buf_len_ = 0;
            }
        }
    }

    std::array<uint8_t, 32> finalize() {
        std::size_t i = buf_len_;
        buffer_[i++] = 0x80;
        if (i > 56) {
            while (i < 64) buffer_[i++] = 0x00;
            transform(buffer_.data());
            i = 0;
        }
        while (i < 56) buffer_[i++] = 0x00;

        bit_len_ += static_cast<uint64_t>(buf_len_) * 8u;
        for (int b = 7; b >= 0; --b) {
            buffer_[56 + (7 - b)] = static_cast<uint8_t>((bit_len_ >> (b * 8)) & 0xFFu);
        }
        transform(buffer_.data());

        std::array<uint8_t, 32> digest{};
        for (std::size_t j = 0; j < 8; ++j) {
            digest[j * 4] = static_cast<uint8_t>((state_[j] >> 24) & 0xFFu);
            digest[j * 4 + 1] = static_cast<uint8_t>((state_[j] >> 16) & 0xFFu);
            digest[j * 4 + 2] = static_cast<uint8_t>((state_[j] >> 8) & 0xFFu);
            digest[j * 4 + 3] = static_cast<uint8_t>(state_[j] & 0xFFu);
        }
        return digest;
    }

private:
    static inline uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32u - n));
    }

    void transform(const uint8_t block[64]) {
        static constexpr std::array<uint32_t, 64> kK = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };

        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + s1 + ch + kK[i] + w[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = s0 + maj;

            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }

        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, 64> buffer_{};
    uint64_t bit_len_ = 0;
    std::size_t buf_len_ = 0;
};
#endif

class Sha256Hasher {
public:
    Sha256Hasher() {
#ifdef FILEDEDUP_HAVE_OPENSSL
        ctx_ = EVP_MD_CTX_new();
        ok_ = ctx_ && EVP_DigestInit_ex(ctx_, EVP_sha256(), nullptr) == 1;
#else
        ok_ = true;
#endif
    }

    ~Sha256Hasher() {
#ifdef FILEDEDUP_HAVE_OPENSSL
        if (ctx_) EVP_MD_CTX_free(ctx_);
#endif
    }

    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;

    bool update(const uint8_t* data, std::size_t len) {
        if (!ok_) return false;
#ifdef FILEDEDUP_HAVE_OPENSSL
        if (EVP_DigestUpdate(ctx_, data, len) != 1) {
            ok_ = false;
            return false;
        }
        return true;
#else
        impl_.update(data, len);
        return true;
#endif
    }

    std::optional<std::string> finalize() {
        if (!ok_) return std::nullopt;
#ifdef FILEDEDUP_HAVE_OPENSSL
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int digest_len = 0;
        if (EVP_DigestFinal_ex(ctx_, digest, &digest_len) != 1) {
            ok_ = false;
            return std::nullopt;
        }
        return bytes_to_hex(digest, digest_len);
#else
        auto digest = impl_.finalize();
        return bytes_to_hex(digest.data(), digest.size());
#endif
    }

private:
    bool ok_ = false;
#ifdef FILEDEDUP_HAVE_OPENSSL
    EVP_MD_CTX* ctx_ = nullptr;
#else
    FallbackSha256 impl_;
#endif
};

// Native image decoders (BMP 24/32-bit uncompressed, PGM P5, PPM P6).
struct RawGrayImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> gray;
};

static uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static int32_t read_i32_le(const uint8_t* p) {
    return static_cast<int32_t>(read_u32_le(p));
}

static uint16_t read_u16_be(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

static uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

static uint8_t rgb_to_gray(uint8_t r, uint8_t g, uint8_t b) {
    // BT.601 luma
    return static_cast<uint8_t>((77u * r + 150u * g + 29u * b + 128u) >> 8);
}

bool decode_bmp_native(const std::filesystem::path& path, RawGrayImage& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;

    uint8_t hdr[54];
    if (!ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
    if (hdr[0] != 'B' || hdr[1] != 'M') return false;

    const uint32_t pixel_offset = read_u32_le(hdr + 10);
    const uint32_t dib_size = read_u32_le(hdr + 14);
    if (dib_size < 40) return false;

    const int32_t w = read_i32_le(hdr + 18);
    const int32_t h_raw = read_i32_le(hdr + 22);
    const uint16_t planes = read_u16_le(hdr + 26);
    const uint16_t bpp = read_u16_le(hdr + 28);
    const uint32_t compression = read_u32_le(hdr + 30);

    if (w <= 0 || h_raw == 0 || planes != 1 || compression != 0) return false;
    if (bpp != 24 && bpp != 32) return false;

    const bool top_down = h_raw < 0;
    const int h = top_down ? -h_raw : h_raw;
    if (w > 32768 || h > 32768) return false;

    const std::size_t bytes_per_pixel = bpp / 8;
    const std::size_t row_stride = ((static_cast<std::size_t>(w) * bytes_per_pixel) + 3u) & ~std::size_t(3u);

    ifs.seekg(static_cast<std::streamoff>(pixel_offset), std::ios::beg);
    if (!ifs) return false;

    out.width = w;
    out.height = h;
    out.gray.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));

    std::vector<uint8_t> row(row_stride);
    for (int y = 0; y < h; ++y) {
        if (!ifs.read(reinterpret_cast<char*>(row.data()), static_cast<std::streamsize>(row_stride))) {
            return false;
        }
        const int dst_y = top_down ? y : (h - 1 - y);
        uint8_t* dst = out.gray.data() + static_cast<std::size_t>(dst_y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const uint8_t b = row[x * bytes_per_pixel + 0];
            const uint8_t g = row[x * bytes_per_pixel + 1];
            const uint8_t r = row[x * bytes_per_pixel + 2];
            dst[x] = rgb_to_gray(r, g, b);
        }
    }
    return true;
}

bool read_pnm_token(std::ifstream& ifs, std::string& token) {
    token.clear();
    char ch = 0;
    while (ifs.get(ch)) {
        if (ch == '#') {
            while (ifs.get(ch) && ch != '\n') {}
        } else if (!std::isspace(static_cast<unsigned char>(ch))) {
            token.push_back(ch);
            break;
        }
    }
    if (token.empty()) return false;
    while (ifs.get(ch)) {
        if (std::isspace(static_cast<unsigned char>(ch))) break;
        token.push_back(ch);
    }
    return true;
}

bool decode_pnm_native(const std::filesystem::path& path, RawGrayImage& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;

    std::string magic, w_str, h_str, max_str;
    if (!read_pnm_token(ifs, magic)) return false;
    if (magic != "P5" && magic != "P6") return false;
    if (!read_pnm_token(ifs, w_str) || !read_pnm_token(ifs, h_str) || !read_pnm_token(ifs, max_str)) {
        return false;
    }

    int w = 0, h = 0, maxval = 0;
    try {
        w = std::stoi(w_str);
        h = std::stoi(h_str);
        maxval = std::stoi(max_str);
    } catch (...) {
        return false;
    }
    if (w <= 0 || h <= 0 || w > 32768 || h > 32768 || maxval <= 0 || maxval > 255) return false;

    const std::size_t pixels = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out.width = w;
    out.height = h;
    out.gray.resize(pixels);

    if (magic == "P5") {
        if (!ifs.read(reinterpret_cast<char*>(out.gray.data()), static_cast<std::streamsize>(pixels))) {
            return false;
        }
        if (maxval != 255) {
            for (auto& px : out.gray) {
                px = static_cast<uint8_t>((static_cast<unsigned>(px) * 255u) / static_cast<unsigned>(maxval));
            }
        }
        return true;
    }

    std::vector<uint8_t> rgb(pixels * 3u);
    if (!ifs.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()))) {
        return false;
    }
    for (std::size_t i = 0; i < pixels; ++i) {
        uint8_t r = rgb[i * 3 + 0];
        uint8_t g = rgb[i * 3 + 1];
        uint8_t b = rgb[i * 3 + 2];
        if (maxval != 255) {
            r = static_cast<uint8_t>((static_cast<unsigned>(r) * 255u) / static_cast<unsigned>(maxval));
            g = static_cast<uint8_t>((static_cast<unsigned>(g) * 255u) / static_cast<unsigned>(maxval));
            b = static_cast<uint8_t>((static_cast<unsigned>(b) * 255u) / static_cast<unsigned>(maxval));
        }
        out.gray[i] = rgb_to_gray(r, g, b);
    }
    return true;
}

bool probe_png_dimensions(const std::filesystem::path& path, int& width, int& height) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[24];
    if (!ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(hdr, kPngSig, 8) != 0) return false;
    if (std::memcmp(hdr + 12, "IHDR", 4) != 0) return false;
    width = static_cast<int>(read_u32_be(hdr + 16));
    height = static_cast<int>(read_u32_be(hdr + 20));
    return width > 0 && height > 0;
}

bool probe_jpeg_dimensions(const std::filesystem::path& path, int& width, int& height) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    uint8_t soi[2];
    if (!ifs.read(reinterpret_cast<char*>(soi), 2) || soi[0] != 0xFF || soi[1] != 0xD8) {
        return false;
    }
    while (ifs) {
        int b = ifs.get();
        if (b == EOF) break;
        if (b != 0xFF) continue;
        while ((b = ifs.get()) == 0xFF) {}
        if (b == EOF) break;
        if (b == 0xD9 || b == 0xDA) break;  // EOI or SOS
        if (b == 0x01 || (b >= 0xD0 && b <= 0xD7)) continue;  // standalone markers

        uint8_t len_bytes[2];
        if (!ifs.read(reinterpret_cast<char*>(len_bytes), 2)) break;
        const uint16_t seg_len = read_u16_be(len_bytes);
        if (seg_len < 2) break;

        const bool is_sof = (b >= 0xC0 && b <= 0xCF && b != 0xC4 && b != 0xC8 && b != 0xCC);
        if (is_sof && seg_len >= 7) {
            uint8_t sof[5];
            if (!ifs.read(reinterpret_cast<char*>(sof), 5)) break;
            height = static_cast<int>(read_u16_be(sof + 1));
            width = static_cast<int>(read_u16_be(sof + 3));
            return width > 0 && height > 0;
        }
        ifs.seekg(static_cast<std::streamoff>(seg_len - 2), std::ios::cur);
    }
    return false;
}

bool probe_bmp_dimensions(const std::filesystem::path& path, int& width, int& height) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    uint8_t hdr[26];
    if (!ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr))) return false;
    if (hdr[0] != 'B' || hdr[1] != 'M') return false;
    const uint32_t dib_size = read_u32_le(hdr + 14);
    if (dib_size < 40) return false;
    width = read_i32_le(hdr + 18);
    height = std::abs(read_i32_le(hdr + 22));
    return width > 0 && height > 0;
}

bool probe_pnm_dimensions(const std::filesystem::path& path, int& width, int& height) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    std::string magic, w_str, h_str;
    if (!read_pnm_token(ifs, magic)) return false;
    if (magic != "P5" && magic != "P6") return false;
    if (!read_pnm_token(ifs, w_str) || !read_pnm_token(ifs, h_str)) return false;
    try {
        width = std::stoi(w_str);
        height = std::stoi(h_str);
    } catch (...) {
        return false;
    }
    return width > 0 && height > 0;
}

std::string lower_extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

}  // namespace

ProcessResult run_process_binary(const std::vector<std::string>& args) {
    ProcessResult res;
    if (args.empty()) return res;

    int pipefd[2];
    if (pipe(pipefd) != 0) return res;

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return res;
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);

        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }

        execvp(argv[0], argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    uint8_t buf[16384];
    for (;;) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            res.stdout_data.insert(res.stdout_data.end(), buf, buf + n);
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (WIFEXITED(status)) {
        res.exit_code = WEXITSTATUS(status);
    } else {
        res.exit_code = -1;
    }
    return res;
}

void parallel_for(std::size_t count, std::size_t num_threads,
                  const std::function<void(std::size_t)>& fn) {
    if (count == 0) return;
    if (num_threads <= 1 || count == 1) {
        for (std::size_t i = 0; i < count; ++i) fn(i);
        return;
    }

    const std::size_t workers = std::min(count, num_threads);
    std::atomic<std::size_t> next_index{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t w = 0; w < workers; ++w) {
        threads.emplace_back([&]() {
            for (;;) {
                std::size_t idx = next_index.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) break;
                fn(idx);
            }
        });
    }
    for (auto& t : threads) t.join();
}

HashWorkPartition partition_hash_work(
    std::size_t count,
    const std::function<bool(std::size_t)>& is_network) {
    HashWorkPartition work;
    for (std::size_t idx = 0; idx < count; ++idx) {
        if (is_network(idx)) {
            work.network_indices.push_back(idx);
        } else {
            work.local_indices.push_back(idx);
        }
    }
    return work;
}

void parallel_for_hash_work(const HashWorkPartition& work,
                            std::size_t local_threads,
                            const std::function<void(std::size_t)>& fn) {
    parallel_for(work.local_indices.size(), local_threads, [&](std::size_t pos) {
        fn(work.local_indices[pos]);
    });
    // Keep network hashing serial even when the caller requested more local workers.
    for (const std::size_t idx : work.network_indices) {
        fn(idx);
    }
}

bool is_valid_sha256_hex(const std::string& hex) {
    if (hex.size() != 64) return false;
    for (unsigned char c : hex) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

std::string sha256_bytes(const uint8_t* data, std::size_t len) {
    Sha256Hasher hasher;
    hasher.update(data, len);
    return hasher.finalize().value_or(std::string{});
}

std::optional<std::string> sha256_file_full(const std::filesystem::path& path,
                                            std::size_t buffer_bytes,
                                            std::string* error_out) {
    if (buffer_bytes == 0) {
        buffer_bytes = kDefaultReadBufferBytes;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        if (error_out) *error_out = "Failed to open file for SHA-256 hashing";
        return std::nullopt;
    }

    Sha256Hasher hasher;
    std::vector<uint8_t> buf(buffer_bytes);
    while (ifs) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (!hasher.update(buf.data(), static_cast<std::size_t>(got))) {
                if (error_out) *error_out = "SHA-256 digest update failed";
                return std::nullopt;
            }
        }
    }
    if (ifs.bad()) {
        if (error_out) *error_out = "I/O read error while hashing file";
        return std::nullopt;
    }

    auto res = hasher.finalize();
    if (!res && error_out) *error_out = "SHA-256 finalization failed";
    return res;
}

std::optional<std::string> sha256_file_full(const std::filesystem::path& path,
                                            std::string* error_out) {
    return sha256_file_full(path, kDefaultReadBufferBytes, error_out);
}

std::optional<std::string> sha256_file_partial(const std::filesystem::path& path,
                                               std::uint64_t file_size,
                                               std::size_t chunk_bytes,
                                               std::string* error_out) {
    if (file_size <= chunk_bytes * 2) {
        return sha256_file_full(path, error_out);
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        if (error_out) *error_out = "Failed to open file for partial SHA-256 hashing";
        return std::nullopt;
    }

    Sha256Hasher hasher;
    // Domain-separate by file size so different-sized files never collide even if reused.
    uint8_t size_bytes[8];
    for (int i = 0; i < 8; ++i) {
        size_bytes[i] = static_cast<uint8_t>((file_size >> (i * 8)) & 0xFFu);
    }
    hasher.update(size_bytes, sizeof(size_bytes));

    std::vector<uint8_t> buf(chunk_bytes);
    // Head chunk
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(chunk_bytes));
    if (ifs.gcount() != static_cast<std::streamsize>(chunk_bytes)) {
        if (error_out) *error_out = "Short read on head chunk during partial SHA-256";
        return std::nullopt;
    }
    hasher.update(buf.data(), chunk_bytes);

    // Tail chunk
    ifs.seekg(static_cast<std::streamoff>(file_size - chunk_bytes), std::ios::beg);
    if (!ifs) {
        if (error_out) *error_out = "Failed to seek to tail chunk during partial SHA-256";
        return std::nullopt;
    }
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(chunk_bytes));
    if (ifs.gcount() != static_cast<std::streamsize>(chunk_bytes)) {
        if (error_out) *error_out = "Short read on tail chunk during partial SHA-256";
        return std::nullopt;
    }
    hasher.update(buf.data(), chunk_bytes);

    auto res = hasher.finalize();
    if (!res && error_out) *error_out = "Partial SHA-256 finalization failed";
    return res;
}

uint64_t compute_phash_from_gray32(const uint8_t pixels[32 * 32]) {
    // Precompute 32-point Type-II DCT cosine table for frequencies u in [0, 8).
    static const auto cos_table = []() {
        std::array<std::array<double, 32>, 8> t{};
        constexpr double kPi = 3.14159265358979323846;
        for (int u = 0; u < 8; ++u) {
            const double alpha = (u == 0) ? std::sqrt(1.0 / 32.0) : std::sqrt(2.0 / 32.0);
            for (int x = 0; x < 32; ++x) {
                t[u][x] = alpha * std::cos(((2.0 * x + 1.0) * u * kPi) / 64.0);
            }
        }
        return t;
    }();

    // Separable 2D DCT: first transform rows into 32x8 intermediate buffer.
    double row_dct[32][8];
    for (int y = 0; y < 32; ++y) {
        const uint8_t* row = pixels + y * 32;
        for (int u = 0; u < 8; ++u) {
            double sum = 0.0;
            for (int x = 0; x < 32; ++x) {
                sum += static_cast<double>(row[x]) * cos_table[u][x];
            }
            row_dct[y][u] = sum;
        }
    }

    // Transform columns to obtain top-left 8x8 DCT block.
    double dct8x8[64];
    std::array<double, 63> ac_values{};
    int ac_idx = 0;
    for (int v = 0; v < 8; ++v) {
        for (int u = 0; u < 8; ++u) {
            double sum = 0.0;
            for (int y = 0; y < 32; ++y) {
                sum += row_dct[y][u] * cos_table[v][y];
            }
            const int idx = v * 8 + u;
            dct8x8[idx] = sum;
            if (idx != 0) {
                ac_values[ac_idx++] = sum;
            }
        }
    }

    // Median of the 63 AC coefficients (excludes DC component [0,0] for brightness invariance).
    std::nth_element(ac_values.begin(), ac_values.begin() + 31, ac_values.end());
    const double median = ac_values[31];

    uint64_t hash = 0;
    for (int i = 1; i < 64; ++i) {
        if (dct8x8[i] > median) {
            hash |= (uint64_t(1) << i);
        }
    }
    return hash;
}

uint64_t compute_dhash_from_gray9x8(const uint8_t pixels[9 * 8]) {
    uint64_t hash = 0;
    int bit = 0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            const uint8_t left = pixels[y * 9 + x];
            const uint8_t right = pixels[y * 9 + x + 1];
            if (left < right) {
                hash |= (uint64_t(1) << bit);
            }
            ++bit;
        }
    }
    return hash;
}

void downsample_gray_area(const uint8_t* src, int src_w, int src_h,
                          uint8_t* dst, int dst_w, int dst_h) {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;
    const double scale_x = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double scale_y = static_cast<double>(src_h) / static_cast<double>(dst_h);

    for (int dy = 0; dy < dst_h; ++dy) {
        const double sy0 = dy * scale_y;
        const double sy1 = (dy + 1) * scale_y;
        const int iy0 = std::max(0, static_cast<int>(std::floor(sy0)));
        const int iy1 = std::min(src_h - 1, static_cast<int>(std::floor(std::max(sy0, sy1 - 1e-9))));

        for (int dx = 0; dx < dst_w; ++dx) {
            const double sx0 = dx * scale_x;
            const double sx1 = (dx + 1) * scale_x;
            const int ix0 = std::max(0, static_cast<int>(std::floor(sx0)));
            const int ix1 = std::min(src_w - 1, static_cast<int>(std::floor(std::max(sx0, sx1 - 1e-9))));

            double sum = 0.0;
            double weight_sum = 0.0;
            for (int sy = iy0; sy <= iy1; ++sy) {
                const double wy = std::min(sy1, static_cast<double>(sy + 1)) -
                                  std::max(sy0, static_cast<double>(sy));
                const double eff_wy = (wy > 0.0) ? wy : 1.0;
                const uint8_t* row = src + static_cast<std::size_t>(sy) * static_cast<std::size_t>(src_w);
                for (int sx = ix0; sx <= ix1; ++sx) {
                    const double wx = std::min(sx1, static_cast<double>(sx + 1)) -
                                      std::max(sx0, static_cast<double>(sx));
                    const double eff_wx = (wx > 0.0) ? wx : 1.0;
                    const double w = eff_wx * eff_wy;
                    sum += static_cast<double>(row[sx]) * w;
                    weight_sum += w;
                }
            }
            const double val = (weight_sum > 0.0) ? (sum / weight_sum) : 0.0;
            dst[dy * dst_w + dx] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
        }
    }
}

int hamming_distance(uint64_t a, uint64_t b) {
    return std::popcount(a ^ b);
}

std::string hash64_to_hex(uint64_t value) {
    std::ostringstream oss;
    oss << std::hex << std::nouppercase << std::setfill('0') << std::setw(16) << value;
    return oss.str();
}

std::optional<uint64_t> hex_to_hash64(const std::string& hex) {
    if (hex.empty() || hex.size() > 16) return std::nullopt;
    uint64_t out = 0;
    for (char c : hex) {
        uint64_t v = 0;
        if (c >= '0' && c <= '9') v = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = static_cast<uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = static_cast<uint64_t>(c - 'A' + 10);
        else return std::nullopt;
        out = (out << 4) | v;
    }
    return out;
}

bool probe_image_dimensions_native(const std::filesystem::path& path, int& width, int& height) {
    if (probe_png_dimensions(path, width, height)) return true;
    if (probe_jpeg_dimensions(path, width, height)) return true;
    if (probe_bmp_dimensions(path, width, height)) return true;
    if (probe_pnm_dimensions(path, width, height)) return true;
    return false;
}

DecodedImageHashes compute_image_perceptual_hashes(const std::filesystem::path& path) {
    DecodedImageHashes result;
    if (!std::filesystem::exists(path)) {
        result.error = "Image file does not exist";
        return result;
    }

    // 1. Fast native decode for BMP/PGM/PPM (zero subprocess overhead).
    const std::string ext = lower_extension(path);
    RawGrayImage raw;
    bool decoded_native = false;
    if (ext == ".bmp") {
        decoded_native = decode_bmp_native(path, raw);
    } else if (ext == ".pgm" || ext == ".ppm") {
        decoded_native = decode_pnm_native(path, raw);
    }

    if (decoded_native) {
        uint8_t gray32[32 * 32];
        uint8_t gray9x8[9 * 8];
        downsample_gray_area(raw.gray.data(), raw.width, raw.height, gray32, 32, 32);
        downsample_gray_area(raw.gray.data(), raw.width, raw.height, gray9x8, 9, 8);
        result.valid = true;
        result.width = raw.width;
        result.height = raw.height;
        result.phash = compute_phash_from_gray32(gray32);
        result.dhash = compute_dhash_from_gray9x8(gray9x8);
        return result;
    }

    // Probe native dimensions quickly (PNG/JPEG headers) before calling decoder.
    probe_image_dimensions_native(path, result.width, result.height);

    // 2. Decode via ffmpeg into 32x32 raw grayscale in a single pass.
    auto ff = run_process_binary({
        "ffmpeg", "-v", "error", "-nostdin",
        "-i", path.string(),
        "-frames:v", "1",
        "-vf", "scale=32:32:flags=area,format=gray",
        "-f", "rawvideo", "pipe:1"
    });
    if (ff.exit_code == 0 && ff.stdout_data.size() >= 32 * 32) {
        uint8_t gray9x8[9 * 8];
        downsample_gray_area(ff.stdout_data.data(), 32, 32, gray9x8, 9, 8);
        result.valid = true;
        result.phash = compute_phash_from_gray32(ff.stdout_data.data());
        result.dhash = compute_dhash_from_gray9x8(gray9x8);
        return result;
    }

    // 3. Fallback via Python Pillow (handles formats ffmpeg may not decode, e.g., some HEIC/TIFF variants).
    auto py = run_process_binary({
        "python3", "-c",
        "import sys; from PIL import Image\n"
        "im = Image.open(sys.argv[1]).convert('L')\n"
        "sys.stdout.buffer.write(im.size[0].to_bytes(4,'little') + im.size[1].to_bytes(4,'little'))\n"
        "sys.stdout.buffer.write(im.resize((32,32), Image.Resampling.BILINEAR).tobytes())\n"
        "sys.stdout.buffer.write(im.resize((9,8), Image.Resampling.BILINEAR).tobytes())\n",
        path.string()
    });
    if (py.exit_code == 0 && py.stdout_data.size() == 8 + 32 * 32 + 9 * 8) {
        if (result.width <= 0 || result.height <= 0) {
            result.width = static_cast<int>(read_u32_le(py.stdout_data.data()));
            result.height = static_cast<int>(read_u32_le(py.stdout_data.data() + 4));
        }
        result.valid = true;
        result.phash = compute_phash_from_gray32(py.stdout_data.data() + 8);
        result.dhash = compute_dhash_from_gray9x8(py.stdout_data.data() + 8 + 32 * 32);
        return result;
    }

    result.error = "Failed to decode image for perceptual hashing";
    return result;
}

}  // namespace filededup
