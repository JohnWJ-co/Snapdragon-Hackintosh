// SPDX-License-Identifier: MIT
// Host unit test: X1EMetalPackCache.hpp CacheTargetSelector
// Verifies:
//   - Generic enclosing bundle-ID extraction (outermost .app + .helper* fallback, zero Chrome hardcoding)
//   - Tier A (unsandboxed/App Sandbox) chooses persistent <darwinCache>/NativeAdrenoMetalV2-air-cache,
//     nm-v2-msl-cache, and OS-versioned nm-v2-msl-modules-<osver>
//   - Exact Chrome 159 Seatbelt gpu.sb simulator blocks Tier A, TMPDIR, and arbitrary filenames everywhere,
//     allowing ONLY:
//       - Directories under <dir>, <dir>/com.apple.metal, <dir>/com.apple.metalfe, <dir>/com.apple.gpuarchiver
//       - Regular files matching ^<dir>/com\.apple\.metal/[^/]+/(functions|libraries)[0-9]*\.(data|list)(\.tmp)?$
//     Verifies Tier B wins cleanly via functions9999<pid>.list.tmp, omits pcm_dir (no EPERM per compile),
//     emits ZERO double slashes, and EVERY touched regular file matches the exact Chrome 159 regex!
//   - Preserves NATIVE_METAL_DISABLE_DISK_CACHE=1, NATIVE_METAL_CACHE_DIR, _windowserver (uid 88),
//     Tier C tmp fallback, and optional read-only sys_msl_seed detection.
#include "X1EMetalPackCache.hpp"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <regex.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace x1e_metal_cache;

static std::string make_temp_dir(const char *tag) {
    std::string tmpl = std::string("/tmp/x1e_sel_") + tag + "_XXXXXX";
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

static std::string regex_escape(const std::string &s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '.': case '^': case '$': case '|': case '(': case ')':
            case '[': case ']': case '{': case '}': case '*': case '+':
            case '?': case '\\':
                out.push_back('\\');
                break;
            default:
                break;
        }
        out.push_back(c);
    }
    return out;
}

// Simulates Chrome 159's exact gpu.sb Seatbelt rules.
struct ChromeSeatbeltSim {
    std::string allowed_dir; // <DARWIN_USER_CACHE_DIR>/<enclosing-bundle-id>
    regex_t     file_regex{};
    std::vector<std::string> attempted_files;
    std::vector<std::string> allowed_files;
    std::vector<std::string> denied_files;

    explicit ChromeSeatbeltSim(std::string dir)
        : allowed_dir(strip_trailing_slashes(std::move(dir))) {
        const std::string pat = "^" + regex_escape(allowed_dir) +
                                "/com\\.apple\\.metal/[^/]+/(functions|libraries)[0-9]*\\.(data|list)(\\.tmp)?$";
        assert(::regcomp(&file_regex, pat.c_str(), REG_EXTENDED | REG_NOSUB) == 0);
    }

    ~ChromeSeatbeltSim() { ::regfree(&file_regex); }

    bool file_matches(const std::string &p) const {
        return ::regexec(&file_regex, p.c_str(), 0, nullptr, 0) == 0;
    }

    bool dir_allowed(const std::string &p) const {
        if (p == allowed_dir) return true;
        const std::string pfx1 = allowed_dir + "/com.apple.metal";
        const std::string pfx2 = allowed_dir + "/com.apple.metalfe";
        const std::string pfx3 = allowed_dir + "/com.apple.gpuarchiver";
        auto is_subpath = [](const std::string &path, const std::string &base) {
            return path == base ||
                   (path.size() > base.size() && path.compare(0, base.size(), base) == 0 && path[base.size()] == '/');
        };
        return is_subpath(p, pfx1) || is_subpath(p, pfx2) || is_subpath(p, pfx3);
    }

    static int sb_mkdir(void *raw, const char *path, mode_t mode) {
        auto *sim = static_cast<ChromeSeatbeltSim *>(raw);
        const std::string p(path);
        assert(p.find("//") == std::string::npos);
        if (!sim->dir_allowed(p)) {
            errno = EPERM;
            return -1;
        }
        return ::mkdir(path, mode);
    }

    static int sb_open(void *raw, const char *path, int flags, mode_t mode) {
        auto *sim = static_cast<ChromeSeatbeltSim *>(raw);
        const std::string p(path);
        assert(p.find("//") == std::string::npos);
        sim->attempted_files.push_back(p);
        if (!sim->file_matches(p)) {
            sim->denied_files.push_back(p);
            errno = EPERM;
            return -1;
        }
        sim->allowed_files.push_back(p);
        return ::open(path, flags, mode);
    }

    static ssize_t sb_write(void *, int fd, const void *buf, size_t n) { return ::write(fd, buf, n); }
    static int sb_close(void *, int fd) { return ::close(fd); }

    static int sb_unlink(void *raw, const char *path) {
        auto *sim = static_cast<ChromeSeatbeltSim *>(raw);
        const std::string p(path);
        assert(p.find("//") == std::string::npos);
        if (!sim->file_matches(p)) {
            errno = EPERM;
            return -1;
        }
        return ::unlink(path);
    }

    static int sb_access(void *, const char *path, int mode) { return ::access(path, mode); }
    static int sb_stat(void *, const char *path, struct stat *st) { return ::stat(path, st); }

    ProbeOps ops() {
        ProbeOps o{};
        o.ctx = this;
        o.mkdir_fn = sb_mkdir;
        o.open_fn = sb_open;
        o.write_fn = sb_write;
        o.close_fn = sb_close;
        o.unlink_fn = sb_unlink;
        o.access_fn = sb_access;
        o.stat_fn = sb_stat;
        return o;
    }
};

static void test_generic_bundle_id_helpers() {
    assert(find_outermost_app_bundle_path(
               "/Applications/Google Chrome.app/Contents/Frameworks/Google Chrome Framework.framework/"
               "Versions/159.0.0.0/Helpers/Google Chrome Helper (GPU).app") ==
           "/Applications/Google Chrome.app");
    assert(find_outermost_app_bundle_path(
               "/Applications/Visual Studio Code.app/Contents/Frameworks/Code Helper (GPU).app") ==
           "/Applications/Visual Studio Code.app");
    assert(find_outermost_app_bundle_path("/usr/libexec/something").empty());

    assert(derive_enclosing_bundle_id_fallback("com.google.Chrome.helper") == "com.google.Chrome");
    assert(derive_enclosing_bundle_id_fallback("com.google.Chrome.helper.renderer") == "com.google.Chrome");
    assert(derive_enclosing_bundle_id_fallback("com.microsoft.edgemac.helper.GPU") == "com.microsoft.edgemac");
    assert(derive_enclosing_bundle_id_fallback("com.brave.Browser.helper") == "com.brave.Browser");
    assert(derive_enclosing_bundle_id_fallback("com.apple.Safari") == "com.apple.Safari");
    std::printf("  [PASS] Generic outermost-.app & .helper* bundle-ID resolution\n");
}

static void test_tier_a_unsandboxed_persistent() {
    const std::string root = make_temp_dir("tier_a");
    const std::string dc = join_path(root, "C") + "/"; // trailing slash like real _CS_DARWIN_USER_CACHE_DIR!
    const std::string home_caches = join_path(root, "Library/Caches");
    const std::string tmp = join_path(root, "T") + "/";
    assert(::mkdir(join_path(root, "C").c_str(), 0700) == 0);
    assert(::mkdir(join_path(root, "Library").c_str(), 0700) == 0);
    assert(::mkdir(home_caches.c_str(), 0700) == 0);
    assert(::mkdir(join_path(root, "T").c_str(), 0700) == 0);

    CacheEnvInputs in{};
    in.euid = 501;
    in.uid = 501;
    in.pid = 4242;
    in.darwin_cache_dir = dc;
    in.user_caches_dir = home_caches;
    in.tmp_dir = tmp;
    in.main_bundle_id = "com.example.UnsandboxedApp";
    in.os_version = "26C60";
    in.sys_msl_seed_dir = join_path(root, "no-such-seed");

    const CacheTarget t = select_cache_target(in);
    assert(t.mode == CacheMode::Dir);
    assert(std::strcmp(t.mode_name(), "dir") == 0);
    assert(t.air_dir == join_path(root, "C/NativeAdrenoMetalV2-air-cache"));
    assert(t.msl_dir == join_path(root, "C/nm-v2-msl-cache"));
    assert(t.pcm_dir == join_path(root, "C/nm-v2-msl-modules-26C60"));
    assert(t.pack_dir.empty());
    assert(t.sys_msl_seed.empty());
    assert(t.last_err == 0);
    assert(t.air_dir.find("//") == std::string::npos);
    assert(t.msl_dir.find("//") == std::string::npos);
    assert(t.pcm_dir.find("//") == std::string::npos);

    rm_rf_dir(root);
    std::printf("  [PASS] Tier A (mode=dir) persistent AIR/MSL/OS-versioned PCM\n");
}

static void test_tier_b_chrome159_seatbelt() {
    const std::string root = make_temp_dir("tier_b_chrome");
    const std::string dc_base = join_path(root, "C");
    const std::string chrome_dir = join_path(dc_base, "com.google.Chrome");
    const std::string home_caches = join_path(root, "Library/Caches");
    const std::string tmp = join_path(root, "T");
    const std::string sys_seed = join_path(root, "sys-msl-v1");
    assert(::mkdir(dc_base.c_str(), 0700) == 0);
    assert(::mkdir(chrome_dir.c_str(), 0700) == 0);
    assert(::mkdir(join_path(root, "Library").c_str(), 0700) == 0);
    assert(::mkdir(home_caches.c_str(), 0700) == 0);
    assert(::mkdir(tmp.c_str(), 0700) == 0);
    assert(::mkdir(sys_seed.c_str(), 0700) == 0);

    // Populate optional read-only sys_msl_seed to verify detection
    {
        MetalPackStore seed_maker(sys_seed, "libraries0");
        uint8_t k[32]{};
        sha256_bytes("seed-msl", 8, k);
        const char mtlb[] = "MTLBseedpayload";
        assert(seed_maker.store(k, reinterpret_cast<const uint8_t *>(mtlb), sizeof(mtlb)) == PackStoreStatus::Stored);
    }

    ChromeSeatbeltSim sim(chrome_dir);
    ProbeOps ops = sim.ops();

    CacheEnvInputs in{};
    in.euid = 501;
    in.uid = 501;
    in.pid = 561;
    in.darwin_cache_dir = dc_base + "/"; // trailing slash!
    in.user_caches_dir = home_caches;
    in.tmp_dir = tmp + "/";
    in.main_bundle_id = "com.google.Chrome.helper";
    in.enclosing_bundle_id = ""; // force generic .helper fallback!
    in.os_version = "26C60";
    in.sys_msl_seed_dir = sys_seed;

    const CacheTarget t = select_cache_target(in, &ops);
    assert(t.mode == CacheMode::MetalPack);
    assert(std::strcmp(t.mode_name(), "metal-pack") == 0);
    assert(t.pack_dir == join_path(chrome_dir, "com.apple.metal/x1e-nmv2-v1"));
    assert(t.air_dir.empty());
    assert(t.msl_dir.empty());
    assert(t.pcm_dir.empty()); // Chrome gpu.sb blocks tmp PCM -> cleanly omitted!
    assert(t.sys_msl_seed == sys_seed);
    assert(t.last_err == 0);

    // Confirm probe used exact functions9999561.list.tmp and matched Chrome 159 regex!
    assert(sim.allowed_files.size() == 1);
    assert(sim.allowed_files[0] == join_path(chrome_dir, "com.apple.metal/x1e-nmv2-v1/functions9999561.list.tmp"));
    assert(sim.file_matches(sim.allowed_files[0]));
    // Verify the probe file was unlinked cleanly
    struct stat st{};
    assert(::stat(sim.allowed_files[0].c_str(), &st) != 0 && errno == ENOENT);

    // Verify end-to-end MetalPackStore functions0 & libraries0 inside pack_dir emit ONLY regex-compliant files!
    MetalPackStore fn_pack(t.pack_dir, "functions0");
    MetalPackStore lib_pack(t.pack_dir, "libraries0");
    uint8_t k[32]{};
    sha256_bytes("chrome-dawn-shader", 18, k);
    const char mtlb[] = "MTLB_CHROME_DAWN";
    assert(fn_pack.store(k, reinterpret_cast<const uint8_t *>(mtlb), sizeof(mtlb)) == PackStoreStatus::Stored);
    assert(lib_pack.store(k, reinterpret_cast<const uint8_t *>(mtlb), sizeof(mtlb)) == PackStoreStatus::Stored);
    assert(sim.file_matches(fn_pack.data_path()));
    assert(sim.file_matches(fn_pack.list_path()));
    assert(sim.file_matches(lib_pack.data_path()));
    assert(sim.file_matches(lib_pack.list_path()));

    // Confirm ZERO non-compliant files exist anywhere under chrome_dir/com.apple.metal/x1e-nmv2-v1!
    DIR *d = ::opendir(t.pack_dir.c_str());
    assert(d != nullptr);
    int n = 0;
    while (struct dirent *ent = ::readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string full = join_path(t.pack_dir, ent->d_name);
        assert(full.find("//") == std::string::npos);
        assert(sim.file_matches(full));
        ++n;
    }
    ::closedir(d);
    assert(n == 4);

    rm_rf_dir(root);
    std::printf("  [PASS] Tier B (mode=metal-pack) under exact Chrome 159 gpu.sb Seatbelt simulator\n");
}

static void test_tier_b_generic_electron_and_app_sandbox() {
    // Verify generic Electron app (e.g. VS Code) with Info.plist enclosing_bundle_id works identically
    const std::string root = make_temp_dir("tier_b_electron");
    const std::string dc_base = join_path(root, "C");
    const std::string app_dir = join_path(dc_base, "com.microsoft.VSCode");
    assert(::mkdir(dc_base.c_str(), 0700) == 0);
    assert(::mkdir(app_dir.c_str(), 0700) == 0);

    ChromeSeatbeltSim sim(app_dir);
    ProbeOps ops = sim.ops();

    CacheEnvInputs in{};
    in.euid = 501;
    in.uid = 501;
    in.pid = 8899;
    in.darwin_cache_dir = dc_base;
    in.main_bundle_id = "com.microsoft.VSCode.helper.GPU";
    in.enclosing_bundle_id = "com.microsoft.VSCode";
    in.os_version = "26C60";
    in.sys_msl_seed_dir = join_path(root, "absent");

    const CacheTarget t = select_cache_target(in, &ops);
    assert(t.mode == CacheMode::MetalPack);
    assert(t.pack_dir == join_path(app_dir, "com.apple.metal/x1e-nmv2-v1"));
    assert(sim.allowed_files.size() == 1);
    assert(sim.allowed_files[0] == join_path(app_dir, "com.apple.metal/x1e-nmv2-v1/functions99998899.list.tmp"));

    rm_rf_dir(root);
    std::printf("  [PASS] Tier B generic Electron (VS Code) Seatbelt fallback\n");
}

static void test_special_modes_preserved() {
    const std::string root = make_temp_dir("special");
    const std::string ro_explicit = join_path(root, "ro_explicit");
    const std::string ws_root = join_path(root, "ws_cache");
    const std::string tmp = join_path(root, "tmp");
    assert(::mkdir(ro_explicit.c_str(), 0700) == 0);
    assert(::mkdir(ws_root.c_str(), 0755) == 0);
    assert(::mkdir(tmp.c_str(), 0700) == 0);

    // 1. NATIVE_METAL_DISABLE_DISK_CACHE=1
    {
        CacheEnvInputs in{};
        in.disable_disk_cache = true;
        in.darwin_cache_dir = root;
        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::Disabled);
        assert(t.air_dir.empty() && t.pack_dir.empty() && t.msl_dir.empty() && t.pcm_dir.empty());
    }

    // 2. Explicit NATIVE_METAL_CACHE_DIR (even read-only 0500!)
    {
        assert(::chmod(ro_explicit.c_str(), 0500) == 0);
        CacheEnvInputs in{};
        in.explicit_cache_dir = ro_explicit;
        in.tmp_dir = tmp;
        in.os_version = "26C60";
        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::ExplicitDir);
        assert(t.air_dir == ro_explicit);
        assert(::chmod(ro_explicit.c_str(), 0700) == 0);
    }

    // 3. _windowserver (euid == 88) -> <ws_root>/air-v3
    {
        CacheEnvInputs in{};
        in.euid = 88;
        in.uid = 88;
        in.pid = 200;
        in.windowserver_root = ws_root;
        in.tmp_dir = tmp;
        in.os_version = "26C60";
        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::WindowServerDir);
        assert(t.air_dir == join_path(ws_root, "air-v3"));
    }

    // 4. Tier C tmp fallback when Tier A & Tier B roots are unwritable (ENOTDIR under /dev/null even as root)
    {
        CacheEnvInputs in{};
        in.euid = 501;
        in.uid = 501;
        in.pid = 777;
        in.darwin_cache_dir = "/dev/null/blocked_tier_a";
        in.user_caches_dir = "";
        in.tmp_dir = tmp;
        in.var_tmp_root = join_path(root, "vartmp");
        in.os_version = "26C60";
        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::TmpDir);
        assert(t.air_dir == join_path(tmp, "NativeAdrenoMetalV2-air-cache"));
        assert(t.msl_dir == join_path(tmp, "nm-v2-msl-cache"));
        assert(t.pcm_dir == join_path(tmp, "nm-v2-msl-modules-26C60"));
    }

    rm_rf_dir(root);
    std::printf("  [PASS] Disabled, ExplicitDir (read-only), _windowserver, and Tier C fallback preserved\n");
}


static void test_ro_pcm_discovery() {
    const std::string root = make_temp_dir("ro_pcm");
    const std::string dc_base = join_path(root, "C");
    const std::string chrome_dir = join_path(dc_base, "com.google.Chrome");
    const std::string sys_cache_root = join_path(root, "sys_cache");
    const std::string ro_pcm = join_path(sys_cache_root, "msl-modules-26C60");
    const std::string tmp = join_path(root, "T");
    assert(::mkdir(dc_base.c_str(), 0700) == 0);
    assert(::mkdir(chrome_dir.c_str(), 0700) == 0);
    assert(::mkdir(sys_cache_root.c_str(), 0755) == 0);
    assert(::mkdir(ro_pcm.c_str(), 0555) == 0);
    assert(::mkdir(tmp.c_str(), 0700) == 0);

    // 1. Chrome 159 gpu.sb simulator blocks ALL writes outside com.apple.metal -> pcm_dir empty,
    //    ro_pcm_dir discovered cleanly via stat + access(R_OK|X_OK) with ZERO open/mkdir/write on sys_cache_root!
    {
        ChromeSeatbeltSim sim(chrome_dir);
        ProbeOps ops = sim.ops();
        CacheEnvInputs in{};
        in.euid = 501;
        in.uid = 501;
        in.pid = 7001;
        in.darwin_cache_dir = dc_base + "/";
        in.tmp_dir = tmp + "/";
        in.main_bundle_id = "com.google.Chrome.helper";
        in.os_version = "26C60";
        in.sys_ro_pcm_root = sys_cache_root + "/";
        in.sys_msl_seed_dir = join_path(root, "absent");

        const CacheTarget t = select_cache_target(in, &ops);
        assert(t.mode == CacheMode::MetalPack);
        assert(t.pcm_dir.empty());
        assert(t.ro_pcm_dir == ro_pcm);
        assert(t.ro_pcm_dir.find("//") == std::string::npos);
        // Confirm zero write/open attempts targeted sys_cache_root!
        for (const auto &f : sim.attempted_files) {
            assert(f.find(sys_cache_root) == std::string::npos);
        }
    }

    // 2. NATIVE_METAL_DISABLE_RO_PCM=1 opt-out cleanly suppresses ro_pcm_dir!
    {
        ChromeSeatbeltSim sim(chrome_dir);
        ProbeOps ops = sim.ops();
        CacheEnvInputs in{};
        in.euid = 501;
        in.uid = 501;
        in.pid = 7002;
        in.disable_ro_pcm = true;
        in.darwin_cache_dir = dc_base;
        in.tmp_dir = tmp;
        in.main_bundle_id = "com.google.Chrome.helper";
        in.os_version = "26C60";
        in.sys_ro_pcm_root = sys_cache_root;
        in.sys_msl_seed_dir = join_path(root, "absent");

        const CacheTarget t = select_cache_target(in, &ops);
        assert(t.mode == CacheMode::MetalPack);
        assert(t.pcm_dir.empty());
        assert(t.ro_pcm_dir.empty());
    }

    // 3. Tier A (unsandboxed writable pcm_dir) takes precedence -> ro_pcm_dir stays empty!
    {
        CacheEnvInputs in{};
        in.euid = 501;
        in.uid = 501;
        in.pid = 7003;
        in.darwin_cache_dir = dc_base;
        in.tmp_dir = tmp;
        in.main_bundle_id = "com.example.Unsandboxed";
        in.os_version = "26C60";
        in.sys_ro_pcm_root = sys_cache_root;
        in.sys_msl_seed_dir = join_path(root, "absent");

        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::Dir);
        assert(!t.pcm_dir.empty());
        assert(t.ro_pcm_dir.empty());
    }

    // 4. NATIVE_METAL_DISABLE_DISK_CACHE=1 -> ro_pcm_dir stays empty!
    {
        CacheEnvInputs in{};
        in.disable_disk_cache = true;
        in.os_version = "26C60";
        in.sys_ro_pcm_root = sys_cache_root;
        const CacheTarget t = select_cache_target(in);
        assert(t.mode == CacheMode::Disabled);
        assert(t.ro_pcm_dir.empty());
    }

    (void)::chmod(ro_pcm.c_str(), 0755);
    rm_rf_dir(root);
    std::printf("  [PASS] ro_pcm_dir (RO discovery w/o write probe, DISABLE_RO_PCM opt-out, writable pcm_dir precedence)\n");
}

int main() {
    std::printf("=== test_cache_selector ===\n");
    test_generic_bundle_id_helpers();
    test_tier_a_unsandboxed_persistent();
    test_tier_b_chrome159_seatbelt();
    test_tier_b_generic_electron_and_app_sandbox();
    test_special_modes_preserved();
    test_ro_pcm_discovery();
    std::printf("ALL test_cache_selector CHECKS PASSED!\n");
    return 0;
}
