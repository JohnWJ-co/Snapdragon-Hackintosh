// SPDX-License-Identifier: MIT
// X1EMetalPackCache.hpp — Standalone host-testable C++17 primitives for NativeAdrenoMetalV2:
//   1. MetalPackStore: crash-safe, zero-mmap, multi-process flock() flat-pack cache
//      compatible with macOS Seatbelt com.apple.metal/<tag>/(functions|libraries)[0-9]*.(data|list)(.tmp)?
//   2. CacheTargetSelector: generic bundle-ID + real open/write/unlink Tier A/B/C cache selection
//   3. LargeStackWorker: POD static persistent reusable 16 MiB stack worker (zero __cxa_atexit)
//
// Zero XNU / Objective-C / Foundation headers; compiles cleanly on Linux & macOS (arm64e).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

namespace x1e_metal_cache {

// ============================================================================
// 1. Little-endian codecs, IEEE CRC-32, and SHA-256
// ============================================================================

inline void put_le32(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void put_le64(uint8_t *p, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

inline uint32_t get_le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t get_le64(const uint8_t *p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

namespace detail {

constexpr std::array<uint32_t, 256> make_crc32_table() noexcept {
    std::array<uint32_t, 256> tbl{};
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }
    return tbl;
}

inline constexpr std::array<uint32_t, 256> kCrc32Table = make_crc32_table();

#ifndef __APPLE__
inline constexpr uint32_t rotr32(uint32_t x, uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

inline constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};
#endif

} // namespace detail

inline uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = detail::kCrc32Table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

class Sha256 {
public:
    Sha256() noexcept { reset(); }

    void reset() noexcept {
#ifdef __APPLE__
        CC_SHA256_Init(&ctx_);
#else
        state_[0] = 0x6a09e667u;
        state_[1] = 0xbb67ae85u;
        state_[2] = 0x3c6ef372u;
        state_[3] = 0xa54ff53au;
        state_[4] = 0x510e527fu;
        state_[5] = 0x9b05688cu;
        state_[6] = 0x1f83d9abu;
        state_[7] = 0x5be0cd19u;
        total_bytes_ = 0;
        buf_len_ = 0;
#endif
    }

    void update(const void *data, size_t len) noexcept {
        if (!data || len == 0) return;
        const auto *p = static_cast<const uint8_t *>(data);
#ifdef __APPLE__
        while (len > 0) {
            const CC_LONG chunk = len > 0x40000000u ? static_cast<CC_LONG>(0x40000000u)
                                                    : static_cast<CC_LONG>(len);
            CC_SHA256_Update(&ctx_, p, chunk);
            p += chunk;
            len -= static_cast<size_t>(chunk);
        }
#else
        total_bytes_ += static_cast<uint64_t>(len);
        if (buf_len_ > 0) {
            const size_t take = std::min(64u - buf_len_, len);
            std::memcpy(buf_ + buf_len_, p, take);
            buf_len_ += take;
            p += take;
            len -= take;
            if (buf_len_ == 64u) {
                compress(buf_);
                buf_len_ = 0;
            }
        }
        while (len >= 64u) {
            compress(p);
            p += 64u;
            len -= 64u;
        }
        if (len > 0) {
            std::memcpy(buf_, p, len);
            buf_len_ = len;
        }
#endif
    }

    void final(uint8_t out[32]) noexcept {
#ifdef __APPLE__
        CC_SHA256_Final(out, &ctx_);
#else
        const uint64_t bit_len = total_bytes_ * 8ULL;
        buf_[buf_len_++] = 0x80u;
        if (buf_len_ > 56u) {
            std::memset(buf_ + buf_len_, 0, 64u - buf_len_);
            compress(buf_);
            buf_len_ = 0;
        }
        std::memset(buf_ + buf_len_, 0, 56u - buf_len_);
        for (int i = 0; i < 8; ++i) {
            buf_[56 + i] = static_cast<uint8_t>((bit_len >> ((7 - i) * 8)) & 0xFFu);
        }
        compress(buf_);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
        }
#endif
    }

private:
#ifdef __APPLE__
    CC_SHA256_CTX ctx_{};
#else
    uint32_t state_[8]{};
    uint64_t total_bytes_ = 0;
    uint8_t  buf_[64]{};
    size_t   buf_len_ = 0;

    void compress(const uint8_t block[64]) noexcept {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4 + 0]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = detail::rotr32(w[i - 15], 7) ^ detail::rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = detail::rotr32(w[i - 2], 17) ^ detail::rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = detail::rotr32(e, 6) ^ detail::rotr32(e, 11) ^ detail::rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + S1 + ch + detail::kSha256K[i] + w[i];
            const uint32_t S0 = detail::rotr32(a, 2) ^ detail::rotr32(a, 13) ^ detail::rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }
#endif
};

inline void sha256_bytes(const void *data, size_t len, uint8_t out[32]) noexcept {
    Sha256 h;
    h.update(data, len);
    h.final(out);
}

inline void bytes_to_hex32(const uint8_t in[32], char out[65]) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        out[i * 2 + 0] = kHex[in[i] >> 4];
        out[i * 2 + 1] = kHex[in[i] & 0x0Fu];
    }
    out[64] = '\0';
}

// ============================================================================
// 2. Path & Bundle-ID Utilities (Zero Hardcoded App Names)
// ============================================================================

inline std::string strip_trailing_slashes(const std::string &s) {
    size_t end = s.size();
    while (end > 1u && s[end - 1u] == '/') {
        --end;
    }
    return s.substr(0, end);
}

inline std::string join_path(const std::string &base, const std::string &comp) {
    if (base.empty()) return comp;
    if (comp.empty()) return strip_trailing_slashes(base);
    std::string a = strip_trailing_slashes(base);
    size_t b_start = 0;
    while (b_start < comp.size() && comp[b_start] == '/') {
        ++b_start;
    }
    std::string b = strip_trailing_slashes(comp.substr(b_start));
    if (b.empty()) return a;
    if (a == "/") return "/" + b;
    return a + "/" + b;
}

inline std::string sanitize_component(const std::string &raw, const char *fallback = "unknown") {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty() || out == "." || out == "..") {
        return fallback ? std::string(fallback) : std::string("unknown");
    }
    return out;
}

// Walk bundlePath upward/left-to-right to the outermost ".app" directory:
//   "/Applications/Google Chrome.app/Contents/Frameworks/.../Helpers/Google Chrome Helper (GPU).app"
//   -> "/Applications/Google Chrome.app"
inline std::string find_outermost_app_bundle_path(const std::string &bundle_path) {
    if (bundle_path.empty()) return {};
    const std::string clean = strip_trailing_slashes(bundle_path);
    size_t pos = 0;
    while (pos < clean.size()) {
        while (pos < clean.size() && clean[pos] == '/') ++pos;
        if (pos >= clean.size()) break;
        size_t slash = clean.find('/', pos);
        const size_t comp_end = (slash == std::string::npos) ? clean.size() : slash;
        const size_t comp_len = comp_end - pos;
        if (comp_len > 4u) {
            const char *suf = clean.data() + comp_end - 4u;
            if (suf[0] == '.' &&
                (suf[1] == 'a' || suf[1] == 'A') &&
                (suf[2] == 'p' || suf[2] == 'P') &&
                (suf[3] == 'p' || suf[3] == 'P')) {
                return clean.substr(0, comp_end);
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1u;
    }
    return {};
}

// Generic fallback when outer .app Info.plist cannot be read:
// strip ".helper" (case-insensitive) and any trailing helper qualifier (.gpu, .renderer, etc.).
inline std::string derive_enclosing_bundle_id_fallback(const std::string &main_bid) {
    if (main_bid.empty()) return {};
    std::string lower;
    lower.reserve(main_bid.size());
    for (unsigned char ch : main_bid) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    static constexpr const char kToken[] = ".helper";
    static constexpr size_t kTokenLen = sizeof(kToken) - 1u;
    size_t pos = 0;
    while ((pos = lower.find(kToken, pos)) != std::string::npos) {
        const size_t after = pos + kTokenLen;
        if (pos > 0 &&
            (after == lower.size() || lower[after] == '.' || lower[after] == '-' || lower[after] == '_')) {
            return main_bid.substr(0, pos);
        }
        pos += 1u;
    }
    return main_bid;
}

// ============================================================================
// 3. Flat-Pack Store (functions0.{data,list} & libraries0.{data,list})
//    Zero mmap, crash-safe pread(), multi-process flock() + in-process mutex.
// ============================================================================

inline constexpr uint8_t  kPackDataMagic[8]     = {'N', 'M', 'V', '2', 'D', 'A', 'T', '1'};
inline constexpr uint32_t kPackDataVersion      = 1u;
inline constexpr uint32_t kPackDataHeaderBytes  = 16u;
inline constexpr uint8_t  kPackRecMagic[4]      = {'N', 'R', 'E', 'C'};
inline constexpr uint32_t kPackRecHeaderBytes   = 72u; // 4 magic + 4 len + 32 key + 32 sha256
inline constexpr uint32_t kPackListEntryBytes   = 48u; // 32 key + 8 off + 4 len + 4 crc32
inline constexpr uint64_t kPackDefaultMaxBytes  = 128ULL * 1024ULL * 1024ULL; // 128 MiB
inline constexpr uint32_t kPackMaxPayloadBytes  = 32u * 1024u * 1024u;        // 32 MiB

enum class PackStoreStatus {
    Stored = 0,
    AlreadyPresent = 1,
    CapExceeded = 2,
    ReadOnly = 3,
    Error = -1,
};

class MetalPackStore {
public:
    MetalPackStore(std::string dir,
                   std::string stem,
                   bool read_only = false,
                   uint64_t max_data_bytes = kPackDefaultMaxBytes)
        : dir_(strip_trailing_slashes(std::move(dir))),
          stem_(std::move(stem)),
          data_path_(join_path(dir_, stem_ + ".data")),
          list_path_(join_path(dir_, stem_ + ".list")),
          read_only_(read_only),
          max_data_bytes_(max_data_bytes) {
        pthread_mutex_init(&mu_, nullptr);
    }

    ~MetalPackStore() {
        if (data_fd_ >= 0) ::close(data_fd_);
        if (list_fd_ >= 0) ::close(list_fd_);
        pthread_mutex_destroy(&mu_);
    }

    MetalPackStore(const MetalPackStore &) = delete;
    MetalPackStore &operator=(const MetalPackStore &) = delete;

    const std::string &data_path() const noexcept { return data_path_; }
    const std::string &list_path() const noexcept { return list_path_; }
    uint64_t max_data_bytes() const noexcept { return max_data_bytes_; }

    size_t indexed_count() {
        pthread_mutex_lock(&mu_);
        const size_t n = index_.size();
        pthread_mutex_unlock(&mu_);
        return n;
    }

    bool load(const uint8_t key[32], std::vector<uint8_t> &out_payload) {
        if (!key) return false;
        pthread_mutex_lock(&mu_);
        const bool ok = load_locked(key, out_payload);
        pthread_mutex_unlock(&mu_);
        return ok;
    }

    PackStoreStatus store(const uint8_t key[32], const uint8_t *payload, size_t payload_len) {
        if (read_only_) return PackStoreStatus::ReadOnly;
        if (!key || !payload || payload_len == 0 || payload_len > kPackMaxPayloadBytes) {
            return PackStoreStatus::Error;
        }
        pthread_mutex_lock(&mu_);
        const PackStoreStatus st = store_locked(key, payload, payload_len);
        pthread_mutex_unlock(&mu_);
        return st;
    }

private:
    using Key32 = std::array<uint8_t, 32>;

    struct Key32Hash {
        size_t operator()(const Key32 &k) const noexcept {
            uint64_t x = get_le64(k.data()) ^ get_le64(k.data() + 8);
            x += 0x9e3779b97f4a7c15ULL;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
            x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
            return static_cast<size_t>(x ^ (x >> 31));
        }
    };

    struct EntryLoc {
        uint64_t off = 0;
        uint32_t len = 0;
    };

    static bool pread_all(int fd, uint8_t *dst, size_t n, off_t off) noexcept {
        size_t done = 0;
        while (done < n) {
            const ssize_t r = ::pread(fd, dst + done, n - done, off + static_cast<off_t>(done));
            if (r < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (r == 0) return false;
            done += static_cast<size_t>(r);
        }
        return true;
    }

    static bool write_all(int fd, const uint8_t *src, size_t n) noexcept {
        size_t done = 0;
        while (done < n) {
            const ssize_t w = ::write(fd, src + done, n - done);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (w == 0) return false;
            done += static_cast<size_t>(w);
        }
        return true;
    }

    static bool pwrite_all(int fd, const uint8_t *src, size_t n, off_t off) noexcept {
        size_t done = 0;
        while (done < n) {
            const ssize_t w = ::pwrite(fd, src + done, n - done, off + static_cast<off_t>(done));
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (w == 0) return false;
            done += static_cast<size_t>(w);
        }
        return true;
    }

    static bool try_flock_ex(int fd, bool &out_locked) noexcept {
        out_locked = false;
        for (;;) {
            if (::flock(fd, LOCK_EX) == 0) {
                out_locked = true;
                return true;
            }
            const int e = errno;
            if (e == EINTR) continue;
            if (e == EPERM || e == EACCES || e == ENOTSUP || e == EOPNOTSUPP || e == ENOSYS || e == ENOLCK) {
                // Sandbox or filesystem disallows flock: proceed safely under in-process mutex.
                return true;
            }
            return false;
        }
    }

    bool ensure_read_fds_locked() noexcept {
        if (list_fd_ < 0) {
            list_fd_ = ::open(list_path_.c_str(), O_RDONLY | O_CLOEXEC);
        }
        if (data_fd_ < 0) {
            data_fd_ = ::open(data_path_.c_str(), O_RDONLY | O_CLOEXEC);
        }
        return (list_fd_ >= 0 && data_fd_ >= 0);
    }

    void refresh_from_fd_locked(int lfd) {
        struct stat st{};
        if (::fstat(lfd, &st) != 0 || st.st_size < 0) return;
        const uint64_t fsize = static_cast<uint64_t>(st.st_size);
        if (!have_list_stat_ || st.st_ino != list_ino_ || st.st_dev != list_dev_ || fsize < list_cursor_) {
            index_.clear();
            list_cursor_ = 0;
            list_ino_ = st.st_ino;
            list_dev_ = st.st_dev;
            have_list_stat_ = true;
        }
        const uint64_t aligned_end = (fsize / kPackListEntryBytes) * kPackListEntryBytes;
        if (aligned_end <= list_cursor_) return;

        uint8_t buf[kPackListEntryBytes * 128u];
        uint64_t pos = list_cursor_;
        while (pos < aligned_end) {
            const uint64_t rem = aligned_end - pos;
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, sizeof(buf)));
            if (!pread_all(lfd, buf, chunk, static_cast<off_t>(pos))) {
                break;
            }
            bool hit_tail_partial = false;
            for (size_t off = 0; off + kPackListEntryBytes <= chunk; off += kPackListEntryBytes) {
                const uint8_t *e = buf + off;
                const uint32_t expected_crc = get_le32(e + 44);
                const uint32_t actual_crc = crc32_ieee(e, 44);
                const uint64_t rec_off = get_le64(e + 32);
                const uint32_t rec_len = get_le32(e + 40);
                const uint64_t entry_end = pos + off + kPackListEntryBytes;
                if (actual_crc == expected_crc &&
                    rec_off >= kPackDataHeaderBytes &&
                    rec_len > 0 &&
                    rec_len <= kPackMaxPayloadBytes) {
                    Key32 k{};
                    std::memcpy(k.data(), e, 32);
                    index_[k] = EntryLoc{rec_off, rec_len};
                    list_cursor_ = entry_end;
                } else if (entry_end == aligned_end) {
                    // Could be a concurrent writer mid-write on the very last slot; re-check next load.
                    hit_tail_partial = true;
                    break;
                } else {
                    // Corrupt interior entry: skip past it cleanly.
                    list_cursor_ = entry_end;
                }
            }
            if (hit_tail_partial) break;
            pos += chunk;
        }
    }

    static bool read_and_verify_record(int dfd,
                                       const EntryLoc &loc,
                                       const uint8_t expected_key[32],
                                       std::vector<uint8_t> *out_payload) {
        if (loc.off < kPackDataHeaderBytes || loc.len == 0 || loc.len > kPackMaxPayloadBytes) {
            return false;
        }
        const size_t total = static_cast<size_t>(kPackRecHeaderBytes) + static_cast<size_t>(loc.len);
        std::vector<uint8_t> rec(total);
        if (!pread_all(dfd, rec.data(), total, static_cast<off_t>(loc.off))) {
            return false;
        }
        if (std::memcmp(rec.data(), kPackRecMagic, 4) != 0) return false;
        if (get_le32(rec.data() + 4) != loc.len) return false;
        if (std::memcmp(rec.data() + 8, expected_key, 32) != 0) return false;
        uint8_t calc_sha[32]{};
        sha256_bytes(rec.data() + kPackRecHeaderBytes, loc.len, calc_sha);
        if (std::memcmp(calc_sha, rec.data() + 40, 32) != 0) return false;
        if (out_payload) {
            out_payload->assign(rec.begin() + kPackRecHeaderBytes, rec.end());
        }
        return true;
    }

    bool load_locked(const uint8_t key[32], std::vector<uint8_t> &out_payload) {
        if (!ensure_read_fds_locked()) return false;
        refresh_from_fd_locked(list_fd_);
        Key32 k{};
        std::memcpy(k.data(), key, 32);
        auto it = index_.find(k);
        if (it == index_.end()) return false;
        if (!read_and_verify_record(data_fd_, it->second, key, &out_payload)) {
            index_.erase(it);
            return false;
        }
        return true;
    }

    PackStoreStatus store_locked(const uint8_t key[32], const uint8_t *payload, size_t payload_len) {
        int w_data_fd = ::open(data_path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (w_data_fd < 0) return PackStoreStatus::Error;

        bool locked = false;
        int w_list_fd = -1;
        struct Cleanup {
            int &dfd;
            int &lfd;
            bool &lk;
            ~Cleanup() {
                if (lfd >= 0) ::close(lfd);
                if (dfd >= 0) {
                    if (lk) (void)::flock(dfd, LOCK_UN);
                    ::close(dfd);
                }
            }
        } cleanup{w_data_fd, w_list_fd, locked};

        if (!try_flock_ex(w_data_fd, locked)) {
            return PackStoreStatus::Error;
        }

        struct stat dst{};
        if (::fstat(w_data_fd, &dst) != 0 || dst.st_size < 0) {
            return PackStoreStatus::Error;
        }
        uint64_t data_size = static_cast<uint64_t>(dst.st_size);
        bool reset_list_offset = false;
        if (data_size < kPackDataHeaderBytes) {
            uint8_t hdr[kPackDataHeaderBytes]{};
            std::memcpy(hdr, kPackDataMagic, 8);
            put_le32(hdr + 8, kPackDataVersion);
            put_le32(hdr + 12, 0u);
            if (!pwrite_all(w_data_fd, hdr, sizeof(hdr), 0)) {
                return PackStoreStatus::Error;
            }
            data_size = kPackDataHeaderBytes;
            reset_list_offset = (dst.st_size > 0);
        } else {
            uint8_t hdr[kPackDataHeaderBytes]{};
            if (!pread_all(w_data_fd, hdr, sizeof(hdr), 0) ||
                std::memcmp(hdr, kPackDataMagic, 8) != 0 ||
                get_le32(hdr + 8) != kPackDataVersion) {
                return PackStoreStatus::Error;
            }
        }

        w_list_fd = ::open(list_path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (w_list_fd < 0) return PackStoreStatus::Error;

        refresh_from_fd_locked(w_list_fd);

        Key32 k{};
        std::memcpy(k.data(), key, 32);
        if (!reset_list_offset) {
            auto it = index_.find(k);
            if (it != index_.end()) {
                if (read_and_verify_record(w_data_fd, it->second, key, nullptr)) {
                    return PackStoreStatus::AlreadyPresent;
                }
                index_.erase(it);
            }
        }

        const uint64_t rec_size = static_cast<uint64_t>(kPackRecHeaderBytes) + static_cast<uint64_t>(payload_len);
        if (data_size > max_data_bytes_ || rec_size > max_data_bytes_ - data_size) {
            return PackStoreStatus::CapExceeded;
        }

        uint8_t payload_sha[32]{};
        sha256_bytes(payload, payload_len, payload_sha);

        std::vector<uint8_t> rec(static_cast<size_t>(rec_size));
        std::memcpy(rec.data(), kPackRecMagic, 4);
        put_le32(rec.data() + 4, static_cast<uint32_t>(payload_len));
        std::memcpy(rec.data() + 8, key, 32);
        std::memcpy(rec.data() + 40, payload_sha, 32);
        std::memcpy(rec.data() + kPackRecHeaderBytes, payload, payload_len);

        const off_t end_off = ::lseek(w_data_fd, 0, SEEK_END);
        if (end_off < static_cast<off_t>(kPackDataHeaderBytes)) {
            return PackStoreStatus::Error;
        }
        const uint64_t rec_off = static_cast<uint64_t>(end_off);
        if (rec_off > max_data_bytes_ || rec_size > max_data_bytes_ - rec_off) {
            return PackStoreStatus::CapExceeded;
        }
        if (!write_all(w_data_fd, rec.data(), rec.size())) {
            return PackStoreStatus::Error;
        }

        struct stat lst{};
        if (::fstat(w_list_fd, &lst) != 0 || lst.st_size < 0) {
            return PackStoreStatus::Error;
        }
        const uint64_t list_aligned = reset_list_offset
            ? 0ULL
            : (static_cast<uint64_t>(lst.st_size) / kPackListEntryBytes) * kPackListEntryBytes;

        uint8_t entry[kPackListEntryBytes]{};
        std::memcpy(entry, key, 32);
        put_le64(entry + 32, rec_off);
        put_le32(entry + 40, static_cast<uint32_t>(payload_len));
        put_le32(entry + 44, crc32_ieee(entry, 44));

        if (reset_list_offset) {
            if (::ftruncate(w_list_fd, 0) != 0) {
                // Best-effort under strict sandboxes; pwrite at offset 0 still overwrites cleanly.
            }
        }
        if (!pwrite_all(w_list_fd, entry, sizeof(entry), static_cast<off_t>(list_aligned))) {
            return PackStoreStatus::Error;
        }

        if (reset_list_offset) {
            index_.clear();
            list_cursor_ = 0;
        }
        index_[k] = EntryLoc{rec_off, static_cast<uint32_t>(payload_len)};
        if (have_list_stat_ && lst.st_ino == list_ino_ && lst.st_dev == list_dev_ &&
            list_cursor_ == list_aligned) {
            list_cursor_ = list_aligned + kPackListEntryBytes;
        }
        return PackStoreStatus::Stored;
    }

    std::string dir_;
    std::string stem_;
    std::string data_path_;
    std::string list_path_;
    bool read_only_ = false;
    uint64_t max_data_bytes_ = kPackDefaultMaxBytes;
    pthread_mutex_t mu_{};
    int data_fd_ = -1;
    int list_fd_ = -1;
    bool have_list_stat_ = false;
    ino_t list_ino_ = 0;
    dev_t list_dev_ = 0;
    uint64_t list_cursor_ = 0;
    std::unordered_map<Key32, EntryLoc, Key32Hash> index_;
};

// ============================================================================
// 4. Universal Sandbox-Compatible Cache Target Selector (Tier A / B / C)
// ============================================================================

enum class CacheMode {
    Disabled = 0,
    ExplicitDir,
    WindowServerDir,
    Dir,        // Tier A: per-file persistent dir
    MetalPack,  // Tier B: com.apple.metal/x1e-nmv2-v1 flat-pack (Chrome/Electron/strict sandboxes)
    TmpDir,     // Tier C: temp fallback
};

struct CacheTarget {
    CacheMode mode = CacheMode::Disabled;
    std::string air_dir;       // non-empty for ExplicitDir / WindowServerDir / Dir / TmpDir
    std::string pack_dir;      // non-empty for MetalPack (<cand>/com.apple.metal/x1e-nmv2-v1)
    std::string msl_dir;       // non-empty for per-file MSL cache when writable
    std::string pcm_dir;       // non-empty ONLY when write-probe succeeded; empty -> omit writable -fmodules-cache-path=
    std::string ro_pcm_dir;    // non-empty when pcm_dir is empty & read-only system msl-modules-<osver> is R_OK|X_OK
    std::string sys_msl_seed;  // non-empty when read-only system MSL pack libraries0.{data,list} exists
    int last_err = 0;

    const char *mode_name() const noexcept {
        switch (mode) {
            case CacheMode::Disabled:        return "disabled";
            case CacheMode::ExplicitDir:     return "explicit";
            case CacheMode::WindowServerDir: return "windowserver";
            case CacheMode::Dir:             return "dir";
            case CacheMode::MetalPack:       return "metal-pack";
            case CacheMode::TmpDir:          return "tmp";
        }
        return "disabled";
    }
};

struct CacheEnvInputs {
    bool disable_disk_cache = false;
    bool disable_ro_pcm = false;
    std::string explicit_cache_dir;
    uid_t euid = 501;
    uid_t uid = 501;
    unsigned long pid = 1;
    std::string darwin_cache_dir;
    std::string user_caches_dir;
    std::string tmp_dir;
    std::string main_bundle_id;
    std::string enclosing_bundle_id;
    std::string os_version;
    std::string windowserver_root = "/private/var/tmp/NativeAdrenoMetal.cache";
    std::string var_tmp_root = "/var/tmp";
    std::string sys_msl_seed_dir = "/Library/GPUBundles/NativeAdrenoMetal.cache/msl-v1";
    std::string sys_ro_pcm_root = "/Library/GPUBundles/NativeAdrenoMetal.cache";
};

struct ProbeOps {
    void *ctx = nullptr;
    int (*mkdir_fn)(void *ctx, const char *path, mode_t mode) = nullptr;
    int (*open_fn)(void *ctx, const char *path, int flags, mode_t mode) = nullptr;
    ssize_t (*write_fn)(void *ctx, int fd, const void *buf, size_t n) = nullptr;
    int (*close_fn)(void *ctx, int fd) = nullptr;
    int (*unlink_fn)(void *ctx, const char *path) = nullptr;
    int (*access_fn)(void *ctx, const char *path, int mode) = nullptr;
    int (*stat_fn)(void *ctx, const char *path, struct stat *st) = nullptr;
};

namespace detail {

inline int posix_mkdir(void *, const char *path, mode_t mode) { return ::mkdir(path, mode); }
inline int posix_open(void *, const char *path, int flags, mode_t mode) { return ::open(path, flags, mode); }
inline ssize_t posix_write(void *, int fd, const void *buf, size_t n) { return ::write(fd, buf, n); }
inline int posix_close(void *, int fd) { return ::close(fd); }
inline int posix_unlink(void *, const char *path) { return ::unlink(path); }
inline int posix_access(void *, const char *path, int mode) { return ::access(path, mode); }
inline int posix_stat(void *, const char *path, struct stat *st) { return ::stat(path, st); }

inline ProbeOps default_probe_ops() noexcept {
    ProbeOps ops{};
    ops.mkdir_fn = posix_mkdir;
    ops.open_fn = posix_open;
    ops.write_fn = posix_write;
    ops.close_fn = posix_close;
    ops.unlink_fn = posix_unlink;
    ops.access_fn = posix_access;
    ops.stat_fn = posix_stat;
    return ops;
}

inline bool is_existing_dir(const ProbeOps &ops, const std::string &path) {
    struct stat st{};
    return ops.stat_fn(ops.ctx, path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool mkdir_p_ops(const ProbeOps &ops, const std::string &dir, mode_t mode, int *out_err) {
    if (dir.empty()) return false;
    const std::string clean = strip_trailing_slashes(dir);
    if (is_existing_dir(ops, clean)) return true;

    std::string cur;
    size_t pos = 0;
    if (clean[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= clean.size()) {
        const size_t slash = clean.find('/', pos);
        const size_t end = (slash == std::string::npos) ? clean.size() : slash;
        if (end > pos) {
            const std::string part = clean.substr(pos, end - pos);
            cur = (cur.empty() || cur == "/") ? (cur + part) : (cur + "/" + part);
            if (!is_existing_dir(ops, cur)) {
                if (ops.mkdir_fn(ops.ctx, cur.c_str(), mode) != 0) {
                    const int e = errno;
                    if (e != EEXIST) {
                        // Tolerate EPERM/EROFS on already-existing ancestor dirs where stat may fail,
                        // only fail if we are at the target leaf.
                        if (end == clean.size()) {
                            if (out_err) *out_err = e;
                            return false;
                        }
                    }
                }
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    if (!is_existing_dir(ops, clean)) {
        if (out_err && *out_err == 0) *out_err = ENOTDIR;
        return false;
    }
    return true;
}

// Real write-create + 1B write + close + unlink probe (NEVER access(W_OK) alone!).
inline bool probe_file_writable(const ProbeOps &ops,
                                const std::string &dir,
                                const std::string &probe_name,
                                int *out_err) {
    const std::string p = join_path(dir, probe_name);
    int fd = ops.open_fn(ops.ctx, p.c_str(), O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 && errno == EEXIST) {
        (void)ops.unlink_fn(ops.ctx, p.c_str());
        fd = ops.open_fn(ops.ctx, p.c_str(), O_CREAT | O_WRONLY | O_EXCL | O_CLOEXEC, 0600);
    }
    if (fd < 0) {
        if (out_err) *out_err = errno;
        return false;
    }
    const char one = '1';
    const ssize_t w = ops.write_fn(ops.ctx, fd, &one, 1);
    const int w_err = (w != 1) ? errno : 0;
    const int c_rc = ops.close_fn(ops.ctx, fd);
    const int c_err = (c_rc != 0) ? errno : 0;
    const int u_rc = ops.unlink_fn(ops.ctx, p.c_str());
    const int u_err = (u_rc != 0) ? errno : 0;
    if (w != 1) {
        if (out_err) *out_err = w_err ? w_err : EIO;
        return false;
    }
    if (c_rc != 0) {
        if (out_err) *out_err = c_err ? c_err : EIO;
        return false;
    }
    if (u_rc != 0) {
        if (out_err) *out_err = u_err ? u_err : EIO;
        return false;
    }
    return true;
}

inline bool probe_per_file_dir(const ProbeOps &ops,
                               const std::string &dir,
                               unsigned long pid,
                               mode_t mode,
                               int *out_err) {
    if (!mkdir_p_ops(ops, dir, mode, out_err)) return false;
    char probe_name[64];
    std::snprintf(probe_name, sizeof(probe_name), ".nmv2_probe_%lu", pid);
    return probe_file_writable(ops, dir, probe_name, out_err);
}

inline void check_sys_msl_seed(const ProbeOps &ops, const CacheEnvInputs &in, CacheTarget &out) {
    if (in.sys_msl_seed_dir.empty()) return;
    const std::string seed_dir = strip_trailing_slashes(in.sys_msl_seed_dir);
    const std::string data_p = join_path(seed_dir, "libraries0.data");
    const std::string list_p = join_path(seed_dir, "libraries0.list");
    if (ops.access_fn(ops.ctx, data_p.c_str(), R_OK) == 0 &&
        ops.access_fn(ops.ctx, list_p.c_str(), R_OK) == 0) {
        out.sys_msl_seed = seed_dir;
    }
}

// Read-only shared pre-seeded Clang PCM directory discovery (NO write probe!).
inline void check_sys_ro_pcm(const ProbeOps &ops,
                             const CacheEnvInputs &in,
                             const std::string &os_tag,
                             CacheTarget &out) {
    if (out.mode == CacheMode::Disabled || !out.pcm_dir.empty() ||
        in.disable_ro_pcm || in.sys_ro_pcm_root.empty()) {
        return;
    }
    const std::string cand = join_path(strip_trailing_slashes(in.sys_ro_pcm_root),
                                       "msl-modules-" + os_tag);
    if (is_existing_dir(ops, cand) &&
        ops.access_fn(ops.ctx, cand.c_str(), R_OK | X_OK) == 0) {
        out.ro_pcm_dir = cand;
    }
}

} // namespace detail

namespace detail_impl {

inline CacheTarget select_cache_target_impl(const CacheEnvInputs &in,
                                            const ProbeOps &ops,
                                            const std::string &os_tag) {
    CacheTarget out{};
    if (in.disable_disk_cache) {
        out.mode = CacheMode::Disabled;
        return out;
    }
    const std::string pcm_leaf = "nm-v2-msl-modules-" + os_tag;
    const std::string darwin_cache = strip_trailing_slashes(in.darwin_cache_dir);
    const std::string user_caches = strip_trailing_slashes(in.user_caches_dir);
    const std::string tmp_dir = strip_trailing_slashes(in.tmp_dir);

    detail::check_sys_msl_seed(ops, in, out);

    // 1. Explicit NATIVE_METAL_CACHE_DIR (preserves read-only precompiled cache acceptance).
    if (!in.explicit_cache_dir.empty()) {
        const std::string dir = strip_trailing_slashes(in.explicit_cache_dir);
        struct stat st{};
        bool ok = false;
        if (ops.stat_fn(ops.ctx, dir.c_str(), &st) == 0) {
            ok = S_ISDIR(st.st_mode) && (ops.access_fn(ops.ctx, dir.c_str(), R_OK | X_OK) == 0);
            if (!ok) out.last_err = errno ? errno : ENOTDIR;
        } else {
            int mk_err = 0;
            if (detail::mkdir_p_ops(ops, dir, 0700, &mk_err) &&
                ops.access_fn(ops.ctx, dir.c_str(), R_OK | X_OK) == 0) {
                ok = true;
            } else {
                out.last_err = mk_err ? mk_err : errno;
            }
        }
        if (ok) {
            out.mode = CacheMode::ExplicitDir;
            out.air_dir = dir;
            if (!tmp_dir.empty()) {
                const std::string msl = join_path(tmp_dir, "nm-v2-msl-cache");
                if (detail::probe_per_file_dir(ops, msl, in.pid, 0700, nullptr)) {
                    out.msl_dir = msl;
                }
                const std::string pcm = join_path(tmp_dir, pcm_leaf);
                if (detail::probe_per_file_dir(ops, pcm, in.pid, 0700, nullptr)) {
                    out.pcm_dir = pcm;
                }
            }
            out.last_err = 0;
        }
        return out;
    }

    // 2. _windowserver (uid 88 or root) publishes to /private/var/tmp/NativeAdrenoMetal.cache/air-v3.
    if ((in.euid == 88u || in.euid == 0u) && !in.windowserver_root.empty()) {
        const std::string ws_root = strip_trailing_slashes(in.windowserver_root);
        if (ops.access_fn(ops.ctx, ws_root.c_str(), W_OK | X_OK) == 0) {
            const std::string sys_air = join_path(ws_root, "air-v3");
            int ws_err = 0;
            if (detail::mkdir_p_ops(ops, sys_air, 0755, &ws_err) &&
                ops.access_fn(ops.ctx, sys_air.c_str(), W_OK | X_OK) == 0) {
                out.mode = CacheMode::WindowServerDir;
                out.air_dir = sys_air;
                // Keep WindowServer's MSL/PCM caches writable under tmp_dir (or ws_root fallback).
                if (!tmp_dir.empty()) {
                    const std::string msl = join_path(tmp_dir, "nm-v2-msl-cache");
                    if (detail::probe_per_file_dir(ops, msl, in.pid, 0700, nullptr)) {
                        out.msl_dir = msl;
                    }
                    const std::string pcm = join_path(tmp_dir, pcm_leaf);
                    if (detail::probe_per_file_dir(ops, pcm, in.pid, 0700, nullptr)) {
                        out.pcm_dir = pcm;
                    }
                }
                out.last_err = 0;
                return out;
            }
            if (ws_err) out.last_err = ws_err;
        }
    }

    int last_err = 0;

    // 3. Tier A (mode=dir): reboot-persistent per-file directories with real open+write+unlink probe.
    {
        std::vector<std::string> roots;
        if (!darwin_cache.empty()) roots.push_back(darwin_cache);
        if (!user_caches.empty() && user_caches != darwin_cache) roots.push_back(user_caches);

        for (const std::string &root : roots) {
            const std::string air = join_path(root, "NativeAdrenoMetalV2-air-cache");
            int err = 0;
            if (detail::probe_per_file_dir(ops, air, in.pid, 0700, &err)) {
                out.mode = CacheMode::Dir;
                out.air_dir = air;
                const std::string msl = join_path(root, "nm-v2-msl-cache");
                if (detail::probe_per_file_dir(ops, msl, in.pid, 0700, nullptr)) {
                    out.msl_dir = msl;
                }
                const std::string pcm = join_path(root, pcm_leaf);
                if (detail::probe_per_file_dir(ops, pcm, in.pid, 0700, nullptr)) {
                    out.pcm_dir = pcm;
                }
                out.last_err = 0;
                return out;
            }
            if (err) last_err = err;
        }
    }

    // 4. Tier B (mode=metal-pack): universal Metal-regex flat-pack store for Chrome/Electron/strict sandboxes.
    {
        const std::string enclosing_bid = in.enclosing_bundle_id.empty()
            ? derive_enclosing_bundle_id_fallback(in.main_bundle_id)
            : in.enclosing_bundle_id;

        std::vector<std::string> cands;
        auto add_unique = [&](const std::string &p) {
            if (p.empty()) return;
            const std::string c = strip_trailing_slashes(p);
            if (std::find(cands.begin(), cands.end(), c) == cands.end()) {
                cands.push_back(c);
            }
        };
        if (!darwin_cache.empty() && !enclosing_bid.empty()) {
            add_unique(join_path(darwin_cache, enclosing_bid));
        }
        if (!darwin_cache.empty() && !in.main_bundle_id.empty()) {
            add_unique(join_path(darwin_cache, in.main_bundle_id));
        }
        if (!darwin_cache.empty()) {
            add_unique(darwin_cache);
        }
        if (!user_caches.empty() && !enclosing_bid.empty()) {
            add_unique(join_path(user_caches, enclosing_bid));
        }

        char pack_probe[64];
        std::snprintf(pack_probe, sizeof(pack_probe), "functions9999%lu.list.tmp", in.pid);

        for (const std::string &cand : cands) {
            // Create <cand>, <cand>/com.apple.metal, <cand>/com.apple.metal/x1e-nmv2-v1 (ignoring EEXIST).
            const std::string metal_dir = join_path(cand, "com.apple.metal");
            const std::string pack_dir = join_path(metal_dir, "x1e-nmv2-v1");

            (void)ops.mkdir_fn(ops.ctx, cand.c_str(), 0700);
            if (ops.mkdir_fn(ops.ctx, metal_dir.c_str(), 0700) != 0 && errno != EEXIST) {
                last_err = errno;
                if (!detail::is_existing_dir(ops, metal_dir)) continue;
            }
            if (ops.mkdir_fn(ops.ctx, pack_dir.c_str(), 0700) != 0 && errno != EEXIST) {
                last_err = errno;
                if (!detail::is_existing_dir(ops, pack_dir)) continue;
            }

            int err = 0;
            if (detail::probe_file_writable(ops, pack_dir, pack_probe, &err)) {
                out.mode = CacheMode::MetalPack;
                out.pack_dir = pack_dir;
                // Only enable -fmodules-cache-path= if a real write-probe succeeds in tmp_dir.
                if (!tmp_dir.empty()) {
                    const std::string pcm = join_path(tmp_dir, pcm_leaf);
                    if (detail::probe_per_file_dir(ops, pcm, in.pid, 0700, nullptr)) {
                        out.pcm_dir = pcm;
                    }
                }
                out.last_err = 0;
                return out;
            }
            if (err) last_err = err;
        }
    }

    // 5. Tier C (mode=tmp): temporary directory fallback with real open+write+unlink probe.
    {
        struct TmpCand {
            std::string root;
            std::string air;
        };
        std::vector<TmpCand> cands;
        if (!tmp_dir.empty()) {
            cands.push_back({tmp_dir, join_path(tmp_dir, "NativeAdrenoMetalV2-air-cache")});
        }
        if (!in.var_tmp_root.empty()) {
            const std::string vt = strip_trailing_slashes(in.var_tmp_root);
            char leaf[64];
            std::snprintf(leaf, sizeof(leaf), "NativeAdrenoMetalV2-air-cache-%u", static_cast<unsigned>(in.uid));
            cands.push_back({vt, join_path(vt, leaf)});
        }
        for (const auto &c : cands) {
            int err = 0;
            if (detail::probe_per_file_dir(ops, c.air, in.pid, 0700, &err)) {
                out.mode = CacheMode::TmpDir;
                out.air_dir = c.air;
                const std::string msl = join_path(c.root, "nm-v2-msl-cache");
                if (detail::probe_per_file_dir(ops, msl, in.pid, 0700, nullptr)) {
                    out.msl_dir = msl;
                }
                const std::string pcm = join_path(c.root, pcm_leaf);
                if (detail::probe_per_file_dir(ops, pcm, in.pid, 0700, nullptr)) {
                    out.pcm_dir = pcm;
                }
                out.last_err = 0;
                return out;
            }
            if (err) last_err = err;
        }
    }

    out.mode = CacheMode::Disabled;
    out.last_err = last_err;
    return out;
}

} // namespace detail_impl

inline CacheTarget select_cache_target(const CacheEnvInputs &in, const ProbeOps *custom_ops = nullptr) {
    const ProbeOps ops = custom_ops ? *custom_ops : detail::default_probe_ops();
    const std::string os_tag = sanitize_component(in.os_version);
    CacheTarget out = detail_impl::select_cache_target_impl(in, ops, os_tag);
    detail::check_sys_ro_pcm(ops, in, os_tag, out);
    return out;
}

// ============================================================================
// 5. Persistent Reusable 16 MiB Stack Worker (POD Static, Zero __cxa_atexit)
// ============================================================================

inline constexpr size_t kLargeStackDefaultBytes = 16u << 20; // 16 MiB

struct LargeStackWorker {
    pthread_mutex_t call_mu;
    pthread_mutex_t work_mu;
    pthread_cond_t  work_cond;
    pthread_cond_t  done_cond;
    pthread_t       worker_tid;
    bool            worker_ready;
    bool            has_work;
    bool            stop;
    bool            exited;
    void          (*fn)(void *);
    void           *ctx;
};

static_assert(std::is_trivially_destructible<LargeStackWorker>::value,
              "LargeStackWorker must be trivially destructible (zero __cxa_atexit)");

#define X1E_LARGE_STACK_WORKER_INIT { \
    PTHREAD_MUTEX_INITIALIZER, \
    PTHREAD_MUTEX_INITIALIZER, \
    PTHREAD_COND_INITIALIZER, \
    PTHREAD_COND_INITIALIZER, \
    pthread_t{}, false, false, false, false, nullptr, nullptr \
}

namespace detail {

inline void *large_stack_worker_main(void *arg) {
    auto *w = static_cast<LargeStackWorker *>(arg);
    pthread_mutex_lock(&w->work_mu);
    for (;;) {
        while (!w->has_work && !w->stop) {
            pthread_cond_wait(&w->work_cond, &w->work_mu);
        }
        if (w->stop && !w->has_work) {
            w->exited = true;
            w->worker_ready = false;
            pthread_cond_broadcast(&w->done_cond);
            pthread_mutex_unlock(&w->work_mu);
            return nullptr;
        }
        void (*local_fn)(void *) = w->fn;
        void *local_ctx = w->ctx;
        pthread_mutex_unlock(&w->work_mu);

        struct DoneGuard {
            LargeStackWorker *worker;
            ~DoneGuard() {
                pthread_mutex_lock(&worker->work_mu);
                worker->fn = nullptr;
                worker->ctx = nullptr;
                worker->has_work = false;
                pthread_cond_signal(&worker->done_cond);
                // Keep work_mu locked for next iteration of outer loop.
            }
        } guard{w};

        if (local_fn) {
            local_fn(local_ctx);
        }
    }
}

} // namespace detail

inline void large_stack_worker_run(LargeStackWorker *w,
                                   void (*fn)(void *),
                                   void *ctx,
                                   size_t stack_bytes = kLargeStackDefaultBytes) {
    if (!fn) return;
    if (!w) {
        fn(ctx);
        return;
    }

    // Reentrancy guard (TSan-clean under work_mu; never acquires call_mu on recursive call).
    pthread_mutex_lock(&w->work_mu);
    const bool is_self = w->worker_ready && (pthread_equal(pthread_self(), w->worker_tid) != 0);
    pthread_mutex_unlock(&w->work_mu);
    if (is_self) {
        fn(ctx);
        return;
    }

    pthread_mutex_lock(&w->call_mu);
    pthread_mutex_lock(&w->work_mu);
    if (!w->worker_ready) {
        w->stop = false;
        w->exited = false;
        pthread_attr_t attr;
        bool spawned = false;
        if (pthread_attr_init(&attr) == 0) {
            const bool attr_ok =
                (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0) &&
                (pthread_attr_setstacksize(&attr, stack_bytes) == 0);
            if (attr_ok) {
                pthread_t tid{};
                if (pthread_create(&tid, &attr, detail::large_stack_worker_main, w) == 0) {
                    w->worker_tid = tid;
                    w->worker_ready = true;
                    spawned = true;
                }
            }
            pthread_attr_destroy(&attr);
        }
        if (!spawned) {
            pthread_mutex_unlock(&w->work_mu);
            pthread_mutex_unlock(&w->call_mu);
            fn(ctx);
            return;
        }
    }

    w->fn = fn;
    w->ctx = ctx;
    w->has_work = true;
    pthread_cond_signal(&w->work_cond);
    while (w->has_work) {
        pthread_cond_wait(&w->done_cond, &w->work_mu);
    }
    pthread_mutex_unlock(&w->work_mu);
    pthread_mutex_unlock(&w->call_mu);
}

// Host-test-only graceful shutdown so sanitizers observe clean worker exit.
inline void large_stack_worker_shutdown_for_test(LargeStackWorker *w) {
    if (!w) return;
    pthread_mutex_lock(&w->call_mu);
    pthread_mutex_lock(&w->work_mu);
    if (w->worker_ready) {
        w->stop = true;
        pthread_cond_broadcast(&w->work_cond);
        while (!w->exited) {
            pthread_cond_wait(&w->done_cond, &w->work_mu);
        }
    }
    pthread_mutex_unlock(&w->work_mu);
    pthread_mutex_unlock(&w->call_mu);
}

} // namespace x1e_metal_cache
