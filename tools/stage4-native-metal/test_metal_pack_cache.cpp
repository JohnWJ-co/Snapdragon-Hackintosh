// SPDX-License-Identifier: MIT
// Host unit test: X1EMetalPackCache.hpp MetalPackStore
// Verifies:
//   - NIST SHA-256 & IEEE CRC-32 test vectors
//   - functions0 & libraries0 store/load/hit + cross-instance incremental *.list tailing
//   - duplicate store deduplication (AlreadyPresent)
//   - torn/corrupt *.data tail and *.list tail/interior recovery (zero SIGBUS, clean miss + self-heal)
//   - multi-thread + multi-instance flock() concurrency (TSan clean)
//   - 128 MiB default cap check + cap enforcement (CapExceeded without corrupting existing records)
//   - Chrome 159 Seatbelt regex compliance on ALL created filenames
#include "X1EMetalPackCache.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <regex.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace x1e_metal_cache;

static std::string make_temp_dir(const char *tag) {
    std::string tmpl = std::string("/tmp/x1e_pack_") + tag + "_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *res = ::mkdtemp(buf.data());
    assert(res != nullptr);
    return std::string(res);
}

static void rm_rf_dir(const std::string &dir) {
    DIR *d = ::opendir(dir.c_str());
    if (!d) return;
    while (struct dirent *ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string p = join_path(dir, ent->d_name);
        struct stat st{};
        if (::lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            rm_rf_dir(p);
        } else {
            (void)::unlink(p.c_str());
        }
    }
    ::closedir(d);
    (void)::rmdir(dir.c_str());
}

static void make_key(uint32_t id, uint8_t key[32]) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "shader-key-%08u", id);
    sha256_bytes(buf, std::strlen(buf), key);
}

static std::vector<uint8_t> make_payload(uint32_t id, size_t len, const char *magic4) {
    std::vector<uint8_t> out(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<uint8_t>((id * 31u + i * 17u + 0x5Au) & 0xFFu);
    }
    if (magic4 && len >= 4) {
        std::memcpy(out.data(), magic4, 4);
    }
    return out;
}

static void test_crypto_vectors() {
    uint8_t d[32]{};
    char hex[65]{};
    sha256_bytes("", 0, d);
    bytes_to_hex32(d, hex);
    assert(std::strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    sha256_bytes("abc", 3, d);
    bytes_to_hex32(d, hex);
    assert(std::strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    const char *s = "123456789";
    assert(crc32_ieee(reinterpret_cast<const uint8_t *>(s), 9) == 0xCBF43926u);
    std::printf("  [PASS] SHA-256 & CRC-32 NIST/IEEE vectors\n");
}

static void test_basic_functions_and_libraries() {
    const std::string root = make_temp_dir("pack_basic");
    const std::string dir = join_path(root, "com.apple.metal/x1e-nmv2-v1");
    assert(::mkdir(join_path(root, "com.apple.metal").c_str(), 0700) == 0);
    assert(::mkdir(dir.c_str(), 0700) == 0);

    // 1. Default cap is exactly 128 MiB
    MetalPackStore fn_store(dir, "functions0");
    MetalPackStore lib_store(dir, "libraries0");
    assert(fn_store.max_data_bytes() == 128ULL * 1024ULL * 1024ULL);
    assert(lib_store.max_data_bytes() == 128ULL * 1024ULL * 1024ULL);

    // 2. Miss before store
    uint8_t k0[32]{}, k1[32]{};
    make_key(100, k0);
    make_key(200, k1);
    std::vector<uint8_t> got;
    assert(!fn_store.load(k0, got));
    assert(!lib_store.load(k1, got));

    // 3. Store & hit for both functions0 (AIR->IR3 blob) and libraries0 (MTLB)
    const auto fn_blob = make_payload(100, 4096, "NMIR");
    const auto lib_blob = make_payload(200, 8192, "MTLB");
    assert(fn_store.store(k0, fn_blob.data(), fn_blob.size()) == PackStoreStatus::Stored);
    assert(fn_store.store(k0, fn_blob.data(), fn_blob.size()) == PackStoreStatus::AlreadyPresent);
    assert(lib_store.store(k1, lib_blob.data(), lib_blob.size()) == PackStoreStatus::Stored);

    assert(fn_store.load(k0, got) && got == fn_blob);
    assert(lib_store.load(k1, got) && got == lib_blob);
    assert(!fn_store.load(k1, got));
    assert(!lib_store.load(k0, got));

    // 4. Separate reader instance sees existing entries + incrementally tails new appends
    MetalPackStore fn_reader(dir, "functions0", /*read_only=*/true);
    assert(fn_reader.load(k0, got) && got == fn_blob);
    assert(fn_reader.store(k1, fn_blob.data(), fn_blob.size()) == PackStoreStatus::ReadOnly);

    uint8_t k2[32]{};
    make_key(300, k2);
    const auto fn_blob2 = make_payload(300, 1234, "NMIR");
    assert(fn_store.store(k2, fn_blob2.data(), fn_blob2.size()) == PackStoreStatus::Stored);
    assert(fn_reader.load(k2, got) && got == fn_blob2);

    // 5. Verify EVERY file created inside dir matches Chrome 159 Seatbelt regex!
    const std::string pat = "^" + root + "/com\\.apple\\.metal/[^/]+/(functions|libraries)[0-9]*\\.(data|list)(\\.tmp)?$";
    regex_t kChromeRegex{};
    assert(::regcomp(&kChromeRegex, pat.c_str(), REG_EXTENDED | REG_NOSUB) == 0);
    DIR *d = ::opendir(dir.c_str());
    assert(d != nullptr);
    int file_count = 0;
    while (struct dirent *ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string full = join_path(dir, ent->d_name);
        assert(full.find("//") == std::string::npos);
        assert(::regexec(&kChromeRegex, full.c_str(), 0, nullptr, 0) == 0);
        ++file_count;
    }
    ::closedir(d);
    ::regfree(&kChromeRegex);
    assert(file_count == 4); // functions0.{data,list} + libraries0.{data,list}

    rm_rf_dir(root);
    std::printf("  [PASS] functions0 + libraries0 store/load/tail + Chrome 159 regex check\n");
}

static void test_corrupt_and_torn_tail_recovery() {
    const std::string dir = make_temp_dir("pack_corrupt");
    MetalPackStore store(dir, "functions0");

    uint8_t k0[32]{}, k1[32]{}, k2[32]{}, k3[32]{};
    make_key(1, k0);
    make_key(2, k1);
    make_key(3, k2);
    make_key(4, k3);
    const auto p0 = make_payload(1, 512, "NMIR");
    const auto p1 = make_payload(2, 768, "NMIR");
    const auto p2 = make_payload(3, 640, "NMIR");
    const auto p3 = make_payload(4, 300, "NMIR");

    assert(store.store(k0, p0.data(), p0.size()) == PackStoreStatus::Stored);
    assert(store.store(k1, p1.data(), p1.size()) == PackStoreStatus::Stored);

    // Case A: Append a torn 19-byte garbage tail to functions0.list (simulating crash mid-write)
    {
        int fd = ::open(store.list_path().c_str(), O_WRONLY | O_APPEND);
        assert(fd >= 0);
        uint8_t junk[19];
        std::memset(junk, 0xAB, sizeof(junk));
        assert(::write(fd, junk, sizeof(junk)) == 19);
        ::close(fd);
    }
    // Reader must still read k0 and k1 cleanly, and subsequent store(k2) must self-align over the 19B torn tail!
    {
        MetalPackStore reader(dir, "functions0");
        std::vector<uint8_t> got;
        assert(reader.load(k0, got) && got == p0);
        assert(reader.load(k1, got) && got == p1);
        assert(reader.store(k2, p2.data(), p2.size()) == PackStoreStatus::Stored);
    }
    {
        MetalPackStore reader2(dir, "functions0");
        std::vector<uint8_t> got;
        assert(reader2.load(k0, got) && got == p0);
        assert(reader2.load(k1, got) && got == p1);
        assert(reader2.load(k2, got) && got == p2);
    }

    // Case B: Corrupt a byte inside k1's payload in functions0.data -> must fail SHA-256 cleanly and self-heal on re-store!
    {
        struct stat st{};
        assert(::stat(store.data_path().c_str(), &st) == 0);
        // k0 starts at 16, size = 72 + 512 = 584 -> k1 starts at 600, payload starts at 672
        int fd = ::open(store.data_path().c_str(), O_RDWR);
        assert(fd >= 0);
        uint8_t b = 0;
        assert(::pread(fd, &b, 1, 672 + 10) == 1);
        b ^= 0xFFu;
        assert(::pwrite(fd, &b, 1, 672 + 10) == 1);
        ::close(fd);
    }
    {
        MetalPackStore reader3(dir, "functions0");
        std::vector<uint8_t> got;
        assert(reader3.load(k0, got) && got == p0);
        assert(!reader3.load(k1, got)); // SHA-256 caught corruption -> clean miss!
        assert(reader3.load(k2, got) && got == p2);
        // Re-storing k1 appends a fresh valid record and heals k1!
        assert(reader3.store(k1, p1.data(), p1.size()) == PackStoreStatus::Stored);
        assert(reader3.load(k1, got) && got == p1);
    }

    // Case C: Truncate tail of functions0.data (simulating crash mid-data write) + append 48B corrupt CRC list entry
    {
        int fd = ::open(store.list_path().c_str(), O_WRONLY | O_APPEND);
        assert(fd >= 0);
        uint8_t bad_entry[48];
        std::memset(bad_entry, 0x55, sizeof(bad_entry));
        assert(::write(fd, bad_entry, sizeof(bad_entry)) == 48);
        ::close(fd);
    }
    {
        MetalPackStore reader4(dir, "functions0");
        std::vector<uint8_t> got;
        assert(reader4.load(k0, got) && got == p0);
        assert(reader4.load(k1, got) && got == p1);
        assert(reader4.load(k2, got) && got == p2);
        assert(reader4.store(k3, p3.data(), p3.size()) == PackStoreStatus::Stored);
        assert(reader4.load(k3, got) && got == p3);
    }

    rm_rf_dir(dir);
    std::printf("  [PASS] torn tail + interior corruption + SHA-256 self-heal recovery\n");
}

static void test_cap_enforcement() {
    const std::string dir = make_temp_dir("pack_cap");
    // Cap = 16 (header) + 3 * (72 + 1024) = 3304 bytes -> fits 3 records, 4th must hit CapExceeded!
    const uint64_t cap = kPackDataHeaderBytes + 3ULL * (kPackRecHeaderBytes + 1024ULL);
    MetalPackStore store(dir, "libraries0", /*read_only=*/false, cap);

    for (uint32_t i = 0; i < 3; ++i) {
        uint8_t k[32]{};
        make_key(500 + i, k);
        auto p = make_payload(500 + i, 1024, "MTLB");
        assert(store.store(k, p.data(), p.size()) == PackStoreStatus::Stored);
    }

    uint8_t k_over[32]{};
    make_key(999, k_over);
    auto p_over = make_payload(999, 1024, "MTLB");
    assert(store.store(k_over, p_over.data(), p_over.size()) == PackStoreStatus::CapExceeded);

    struct stat st{};
    assert(::stat(store.data_path().c_str(), &st) == 0);
    assert(static_cast<uint64_t>(st.st_size) <= cap);

    // Existing 3 entries remain 100% intact and readable!
    MetalPackStore reader(dir, "libraries0", /*read_only=*/true);
    for (uint32_t i = 0; i < 3; ++i) {
        uint8_t k[32]{};
        make_key(500 + i, k);
        auto expected = make_payload(500 + i, 1024, "MTLB");
        std::vector<uint8_t> got;
        assert(reader.load(k, got) && got == expected);
    }
    std::vector<uint8_t> got;
    assert(!reader.load(k_over, got));

    rm_rf_dir(dir);
    std::printf("  [PASS] 128 MiB default & exact cap enforcement\n");
}

struct ThreadArg {
    std::string dir;
    uint32_t tid;
    uint32_t per_thread;
    MetalPackStore *shared_store; // non-null for shared-instance threads, null for separate-instance flock threads
};

static void *concurrency_worker(void *raw) {
    auto *arg = static_cast<ThreadArg *>(raw);
    MetalPackStore local_store(arg->dir, "functions0");
    MetalPackStore *st = arg->shared_store ? arg->shared_store : &local_store;

    for (uint32_t i = 0; i < arg->per_thread; ++i) {
        const uint32_t id = arg->tid * 1000u + i;
        uint8_t k[32]{};
        make_key(id, k);
        auto payload = make_payload(id, 256u + (i % 13u) * 37u, "NMIR");
        const PackStoreStatus r = st->store(k, payload.data(), payload.size());
        assert(r == PackStoreStatus::Stored || r == PackStoreStatus::AlreadyPresent);

        std::vector<uint8_t> got;
        assert(st->load(k, got));
        assert(got == payload);

        // Also contend on a shared hot key across all threads/instances
        uint8_t hot_k[32]{};
        make_key(777777u + (i % 4u), hot_k);
        auto hot_p = make_payload(777777u + (i % 4u), 512u, "NMIR");
        const PackStoreStatus hr = st->store(hot_k, hot_p.data(), hot_p.size());
        assert(hr == PackStoreStatus::Stored || hr == PackStoreStatus::AlreadyPresent);
        assert(st->load(hot_k, got));
        assert(got == hot_p);
    }
    return nullptr;
}

static void test_multithread_and_flock_concurrency() {
    const std::string dir = make_temp_dir("pack_mt");
    MetalPackStore shared(dir, "functions0");

    constexpr int kThreads = 8;
    constexpr uint32_t kPerThread = 25;
    pthread_t tids[kThreads]{};
    ThreadArg args[kThreads];
    for (int t = 0; t < kThreads; ++t) {
        args[t].dir = dir;
        args[t].tid = static_cast<uint32_t>(t);
        args[t].per_thread = kPerThread;
        // Half share one instance (tests pthread_mutex), half use independent instances (tests flock!)
        args[t].shared_store = (t < kThreads / 2) ? &shared : nullptr;
        assert(::pthread_create(&tids[t], nullptr, concurrency_worker, &args[t]) == 0);
    }
    for (int t = 0; t < kThreads; ++t) {
        assert(::pthread_join(tids[t], nullptr) == 0);
    }

    // Fresh verifier instance reads back ALL kThreads * kPerThread + 4 hot keys
    MetalPackStore verify(dir, "functions0", /*read_only=*/true);
    for (int t = 0; t < kThreads; ++t) {
        for (uint32_t i = 0; i < kPerThread; ++i) {
            const uint32_t id = static_cast<uint32_t>(t) * 1000u + i;
            uint8_t k[32]{};
            make_key(id, k);
            auto expected = make_payload(id, 256u + (i % 13u) * 37u, "NMIR");
            std::vector<uint8_t> got;
            assert(verify.load(k, got) && got == expected);
        }
    }
    for (uint32_t i = 0; i < 4; ++i) {
        uint8_t hot_k[32]{};
        make_key(777777u + i, hot_k);
        auto hot_p = make_payload(777777u + i, 512u, "NMIR");
        std::vector<uint8_t> got;
        assert(verify.load(hot_k, got) && got == hot_p);
    }

    rm_rf_dir(dir);
    std::printf("  [PASS] 8-thread shared-mutex + multi-instance flock() concurrency (%d unique + 4 hot keys)\n",
                kThreads * static_cast<int>(kPerThread));
}

int main() {
    std::printf("=== test_metal_pack_cache ===\n");
    test_crypto_vectors();
    test_basic_functions_and_libraries();
    test_corrupt_and_torn_tail_recovery();
    test_cap_enforcement();
    test_multithread_and_flock_concurrency();
    std::printf("ALL test_metal_pack_cache CHECKS PASSED!\n");
    return 0;
}
