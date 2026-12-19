/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e_aned.mm: System-wide Apple Neural Engine daemon for Snapdragon X Elite
 * Hexagon HMX CDSP.
 *
 * Implements:
 *   1. NSXPCListener for MachServices:
 *        - com.apple.appleneuralengine         (_ANEDaemonInterface)
 *        - com.apple.appleneuralengine.private (_ANEDaemonInterfacePrivate)
 *        - com.apple.aneuserd                  (_ANEDaemonInterface)
 *   2. IOKit ANEDriver/H11ANEIn tunnel worker thread dequeueing externalMethod
 *      calls from X1ECdspNpu (ANE_ProgramSendRequest -> CDSP EXEC_GRAPH).
 *
 * Control:
 *   - Flag file `/private/var/db/x1e-ane-disabled` disables the daemon cleanly.
 *   - `X1E_ANED_LOG=1` enables verbose per-request logging to /var/log/x1e-aned.log.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach/mach.h>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <chrono>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "../../stage1-kc/native-cdsp/X1ECdspAbi.h"
#include "../ane_bridge/X1EAneCore.hpp"
#include "../ane_bridge/X1EAneCpuRef.hpp"
#include "../ane_bridge/X1EAneEspressoCpu.hpp"
#include "../ane_bridge/X1EAneEspressoCompiler.hpp"
#include "../ane_bridge/X1EAneCompare.hpp"

#include <cmath>
#include <fcntl.h>
#include <libproc.h>
#include <malloc/malloc.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unordered_set>

extern "C" int64_t sandbox_extension_consume(const char *extension_token);
extern "C" int sandbox_extension_release(int64_t extension_handle);

static constexpr const char *kDisableFlagPath = "/private/var/db/x1e-ane-disabled";
static constexpr const char *kCacheDirPath = "/var/db/x1e-ane";
static constexpr const char *kGateStatusPath = "/var/db/x1e-ane/gate_status.tsv";
static constexpr const char *kGateHistoryPath = "/var/db/x1e-ane/gate_history.tsv";
static constexpr const char *kSkelPrimaryPath = "/usr/local/lib/dsp/libx1e_npu_skel.so";
static constexpr const char *kSkelSecondaryPath = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp/libx1e_npu_skel.so";
static constexpr uint32_t kRequiredProbePasses = 3u;

namespace {

enum class BackendMode {
    EspressoCpu,
    CpuMil,
    DualProbe,
    NpuOnly,
};

static const char *backend_mode_name(BackendMode m) {
    switch (m) {
        case BackendMode::EspressoCpu: return "EspressoCpu";
        case BackendMode::CpuMil:      return "CpuMil";
        case BackendMode::DualProbe:   return "DualProbe";
        case BackendMode::NpuOnly:     return "NpuOnly";
    }
    return "Unknown";
}

struct DaemonProgram {
    BackendMode mode = BackendMode::CpuMil;
    std::string model_hash;
    std::string cache_id;
    std::string url_str;
    std::string fail_reason;
    std::shared_ptr<x1e_ane::EspressoCpuPlan> esp_plan;
    std::shared_ptr<x1e_ane::EspressoDynamicPlan> esp_dyn;
    std::shared_ptr<x1e_ane::CpuMilProgram> cpu_plan;
    std::shared_ptr<x1e_ane::CompiledModelPlan> npu_plan;
    std::vector<int> cpu_to_npu_proc;
    std::vector<BackendMode> proc_modes;
    std::vector<uint32_t> proc_pass_cnt;
    bool npu_resident = false;
    uint32_t probe_pass_cnt = 0u;
    std::unordered_map<std::string, std::unordered_set<uint64_t>> seen_probe_sigs;
    std::mutex mu;
};

static std::atomic<uint64_t> g_reqSeq{1u};

static inline uint64_t steady_now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

static std::atomic<uint64_t> g_lastActivityMs{0u};
static std::atomic<uint64_t> g_reclaimEvictions{0u};
static std::atomic<uint32_t> g_inflightEvals{0u};
static std::shared_mutex &g_evalSharedMu() {
    static std::shared_mutex *m = new std::shared_mutex();
    return *m;
}

static inline bool is_multiproc_npu(const DaemonProgram &p) {
    return p.npu_plan && p.npu_plan->supported && !p.npu_plan->procs.empty();
}

/* Lazy per-proc loading produces a sparse CpuMilProgram where only requested procs are loaded.
 * Never let a sparse cpu_plan shadow npu_plan metadata, proc maps, or I/O counts. */
static inline bool cpu_plan_is_complete(const std::shared_ptr<x1e_ane::CpuMilProgram> &cp) {
    if (!cp || !cp->valid || cp->procs.empty()) return false;
    for (const auto &p : cp->procs) {
        if (!p.loaded) return false;
    }
    return true;
}

static std::mutex &g_cpuPlanMutateMu() {
    static std::mutex *m = new std::mutex();
    return *m;
}

static inline std::string proc_gate_key(const DaemonProgram &p, uint32_t procIdx) {
    if (p.cpu_plan && procIdx < p.cpu_plan->procs.size() &&
        p.cpu_plan->procs[procIdx].loaded && !p.cpu_plan->procs[procIdx].name.empty()) {
        return p.model_hash + "#" + p.cpu_plan->procs[procIdx].name;
    }
    if (p.npu_plan && procIdx < p.npu_plan->procs.size() && !p.npu_plan->procs[procIdx].name.empty()) {
        return p.model_hash + "#" + p.npu_plan->procs[procIdx].name;
    }
    return p.model_hash + "#proc" + std::to_string(procIdx);
}

static bool all_npu_procs_promoted(const std::string &modelHash, const x1e_ane::CompiledModelPlan &np);

struct ProgramRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, std::shared_ptr<DaemonProgram>> map;
    std::unordered_map<uint64_t, uint64_t> handleToConn;
    std::unordered_map<uint64_t, std::vector<uint64_t>> connToHandles;
    std::atomic<uint64_t> nextSeq{1u};
    std::atomic<uint64_t> nextConnId{1u};
};

static ProgramRegistry &g_programs() {
    static ProgramRegistry *r = new ProgramRegistry();
    return *r;
}

struct CacheEntry {
    std::shared_ptr<x1e_ane::CompiledModelPlan> npu_tmpl;
    std::shared_ptr<x1e_ane::CompiledModelPlan> npu_prepared;
    std::shared_ptr<x1e_ane::CpuMilProgram> cpu_plan;
    std::shared_ptr<x1e_ane::EspressoCpuPlan> esp_plan;
    std::shared_ptr<x1e_ane::EspressoDynamicPlan> esp_dyn;
    std::shared_ptr<x1e_ane::EspressoDynamicPlan> esp_dyn_prepared;
    std::string model_hash;
    std::string url_str;
    std::string seg_key;
    uint64_t last_used_ms = 0u;
};

struct CacheRegistry {
    static constexpr size_t kMaxCacheEntries = 24u;
    std::mutex mu;
    std::unordered_map<std::string, CacheEntry> byId;
    std::unordered_map<std::string, std::string> byUrlSeg;
};

static CacheRegistry &g_cache() {
    static CacheRegistry *c = new CacheRegistry();
    return *c;
}

static std::string sanitize_cache_id(const std::string &raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') || ch == '_' || ch == '-') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "default";
    return out;
}

static std::string cache_file_path(const std::string &cid) {
    return std::string(kCacheDirPath) + "/" + sanitize_cache_id(cid) + ".x1ec";
}

static std::string cache_url_path(const std::string &cid) {
    return std::string(kCacheDirPath) + "/" + sanitize_cache_id(cid) + ".url";
}

static NSString *extract_existing_cache_id(id model) {
    if (!model) return nil;
    SEL s = sel_registerName("cacheURLIdentifier");
    if ([model respondsToSelector:s]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    SEL s2 = sel_registerName("getCacheURLIdentifier");
    if ([model respondsToSelector:s2]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s2);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    return nil;
}

static std::string resolve_or_create_cache_id(id model, const DaemonProgram &prog) {
    NSString *existing = extract_existing_cache_id(model);
    if (existing && existing.length > 0) return [existing UTF8String];
    if (prog.npu_plan && prog.npu_plan->supported) {
        return x1e_ane::compute_plan_cache_id(*prog.npu_plan);
    }
    return prog.model_hash;
}

static std::string persist_tmp_mil_dir(const std::string &cid, const std::string &src_dir) {
    if (src_dir.empty() || src_dir.find(".tmp.") == std::string::npos) return src_dir;
    std::string dst_dir = std::string(kCacheDirPath) + "/" + sanitize_cache_id(cid) + ".mil";
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *srcNS = [NSString stringWithUTF8String:src_dir.c_str()];
    NSString *dstNS = [NSString stringWithUTF8String:dst_dir.c_str()];
    [fm createDirectoryAtPath:dstNS withIntermediateDirectories:YES attributes:nil error:nil];
    NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:srcNS error:nil];
    bool copiedMil = false;
    for (NSString *it in items) {
        if ([it hasSuffix:@".mil"] || [it hasSuffix:@".bin"]) {
            NSString *sp = [srcNS stringByAppendingPathComponent:it];
            NSString *dp = [dstNS stringByAppendingPathComponent:it];
            [fm removeItemAtPath:dp error:nil];
            if ([fm copyItemAtPath:sp toPath:dp error:nil] && [it hasSuffix:@".mil"]) {
                copiedMil = true;
            }
        }
    }
    return copiedMil ? dst_dir : src_dir;
}

static void store_cached_program(const std::string &cid,
                                 const std::string &segKey,
                                 const std::shared_ptr<DaemonProgram> &prog) {
    if (cid.empty() || !prog) return;
    prog->cache_id = cid;
    CacheEntry ent;
    if (prog->npu_plan && prog->npu_plan->supported) {
        ent.npu_tmpl = x1e_ane::clone_compiled_plan_template(*prog->npu_plan);
        if (prog->esp_dyn) {
            ent.esp_dyn = x1e_ane::clone_espresso_dynamic_plan(*prog->esp_dyn,
                                                               static_cast<uint32_t>(ent.npu_tmpl->procs.size()));
        }
        if (prog->npu_plan->npu_ready) {
            ent.npu_prepared = prog->npu_plan;
            ent.esp_dyn_prepared = prog->esp_dyn;
            prog->npu_resident = true;
        }
    }
    ent.cpu_plan = prog->cpu_plan;
    ent.esp_plan = prog->esp_plan;
    ent.model_hash = prog->model_hash;
    ent.url_str = persist_tmp_mil_dir(cid, prog->url_str);
    ent.seg_key = segKey;
    ent.last_used_ms = steady_now_ms();
    {
        std::lock_guard<std::mutex> lk(g_cache().mu);
        g_cache().byId[cid] = ent;
        if (!ent.url_str.empty()) {
            std::string uk = ent.url_str + "|" + segKey;
            g_cache().byUrlSeg[uk] = cid;
        }
    }
    mkdir(kCacheDirPath, 0755);
    if (ent.npu_tmpl) {
        (void)x1e_ane::save_plan_cache(cache_file_path(cid).c_str(), *ent.npu_tmpl);
    }
    if (!ent.url_str.empty()) {
        FILE *fp = fopen(cache_url_path(cid).c_str(), "w");
        if (fp) {
            fwrite(ent.url_str.data(), 1u, ent.url_str.size(), fp);
            fclose(fp);
        }
    }
}

static void touch_cache_entry(const std::string &cid) {
    if (cid.empty()) return;
    const uint64_t now = steady_now_ms();
    g_lastActivityMs.store(now, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_cache().mu);
    auto it = g_cache().byId.find(cid);
    if (it != g_cache().byId.end()) {
        it->second.last_used_ms = now;
    }
}

static std::string lookup_cid_by_url_seg(const std::string &urlPath, const std::string &segKey) {
    if (urlPath.empty()) return "";
    std::lock_guard<std::mutex> lk(g_cache().mu);
    auto it = g_cache().byUrlSeg.find(urlPath + "|" + segKey);
    if (it != g_cache().byUrlSeg.end() && g_cache().byId.count(it->second) > 0) {
        return it->second;
    }
    return "";
}

static std::shared_ptr<DaemonProgram> lookup_cached_program(const std::string &cid) {
    if (cid.empty()) return nullptr;
    CacheEntry ent;
    bool hit = false;
    {
        std::lock_guard<std::mutex> lk(g_cache().mu);
        auto it = g_cache().byId.find(cid);
        if (it != g_cache().byId.end()) {
            it->second.last_used_ms = steady_now_ms();
            ent = it->second;
            hit = true;
        }
    }
    if (!hit) {
        ent.npu_tmpl = x1e_ane::load_plan_cache(cache_file_path(cid).c_str());
        FILE *fp = fopen(cache_url_path(cid).c_str(), "r");
        if (fp) {
            char buf[4096] = {};
            size_t n = fread(buf, 1u, sizeof(buf) - 1u, fp);
            fclose(fp);
            if (n > 0u) ent.url_str.assign(buf, n);
        }
        if (ent.npu_tmpl || !ent.url_str.empty()) {
            if (ent.npu_tmpl && ent.npu_tmpl->supported) {
                ent.model_hash = x1e_ane::compute_plan_cache_id(*ent.npu_tmpl);
            }
            if (!ent.npu_tmpl && !ent.url_str.empty()) {
                NSURL *u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:ent.url_str.c_str()]];
                /* Prefer compiling NPU plan directly from MIL without eager 22-proc CPU AST;
                 * individual CPU procs are compiled lazily on-demand in DualProbe / CpuMil. */
                auto np = x1e_ane::compile_mil_from_url_impl(u);
                if (np && np->supported) {
                    ent.npu_tmpl = x1e_ane::clone_compiled_plan_template(*np);
                    (void)x1e_ane::save_plan_cache(cache_file_path(cid).c_str(), *ent.npu_tmpl);
                    fprintf(stderr, "[x1e-aned] plan cache rebuilt cid=%s -> %s (procs=%zu)\n",
                            cid.c_str(), x1e_ane::compute_plan_cache_id(*ent.npu_tmpl).c_str(),
                            ent.npu_tmpl->procs.size());
                } else {
                    auto cp = x1e_ane::compile_cpu_mil_from_url(u);
                    if (cp && cp->valid) {
                        ent.cpu_plan = cp;
                    } else {
                        auto ep = x1e_ane::compile_espresso_cpu_from_url(u);
                        if (ep && ep->ready) ent.esp_plan = ep;
                    }
                }
            }
            if (ent.npu_tmpl && ent.npu_tmpl->supported) {
                ent.model_hash = x1e_ane::compute_plan_cache_id(*ent.npu_tmpl);
            } else if (ent.model_hash.empty()) {
                ent.model_hash = cid;
            }
            ent.last_used_ms = steady_now_ms();
            std::lock_guard<std::mutex> lk(g_cache().mu);
            g_cache().byId[cid] = ent;
            hit = true;
        }
    }
    if (!hit) return nullptr;
    auto prog = std::make_shared<DaemonProgram>();
    if (ent.npu_prepared && ent.npu_prepared->npu_ready) {
        prog->npu_plan = ent.npu_prepared;
        prog->esp_dyn = ent.esp_dyn_prepared ? ent.esp_dyn_prepared : ent.esp_dyn;
        prog->npu_resident = true;
    } else if (ent.npu_tmpl) {
        prog->npu_plan = x1e_ane::clone_compiled_plan_template(*ent.npu_tmpl);
        if (ent.esp_dyn) {
            prog->esp_dyn = x1e_ane::clone_espresso_dynamic_plan(*ent.esp_dyn,
                                                                static_cast<uint32_t>(prog->npu_plan->procs.size()));
        }
    }
    prog->cpu_plan = ent.cpu_plan;
    prog->esp_plan = ent.esp_plan;
    prog->model_hash = ent.model_hash;
    prog->cache_id = cid;
    prog->url_str = ent.url_str;
    if (prog->esp_plan && prog->esp_plan->ready && (!prog->cpu_plan || !prog->cpu_plan->valid)) {
        if (!prog->npu_plan || !prog->npu_plan->supported) {
            prog->mode = BackendMode::EspressoCpu;
        }
    }
    return prog;
}

static bool cache_exists_for_id(const std::string &cid) {
    if (cid.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(g_cache().mu);
        if (g_cache().byId.count(cid) > 0) return true;
    }
    if (access(cache_file_path(cid).c_str(), R_OK) == 0) return true;
    return false;
}

static void remove_cached_id(const std::string &cid) {
    if (cid.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_cache().mu);
        g_cache().byId.erase(cid);
    }
    unlink(cache_file_path(cid).c_str());
    unlink(cache_url_path(cid).c_str());
}

static std::atomic<bool> g_stopTunnel{false};

static bool daemon_verbose_log() {
    static int val = -1;
    if (val < 0) {
        const char *e = getenv("X1E_ANED_LOG");
        val = (e && atoi(e) > 0) ? 1 : 0;
    }
    return val == 1;
}

enum class GateDecision {
    PROBING = 0,
    PROMOTED_NPU = 1,
    DEMOTED_CPU = 2,
};

struct GateEntry {
    std::string hash;
    GateDecision state = GateDecision::PROBING;
    uint32_t pass_cnt = 0u;
    double last_min_cos = 0.0;
    std::string note;
    std::string runtime_fp;
};

static const char *gate_state_str(GateDecision d) {
    switch (d) {
        case GateDecision::PROMOTED_NPU: return "PROMOTED_NPU";
        case GateDecision::DEMOTED_CPU:  return "DEMOTED_CPU";
        default:                         return "PROBING";
    }
}

static GateDecision parse_gate_state(const std::string &s) {
    if (s == "PROMOTED_NPU") return GateDecision::PROMOTED_NPU;
    if (s == "DEMOTED_CPU")  return GateDecision::DEMOTED_CPU;
    return GateDecision::PROBING;
}

/* NPU runtime errors caused by DSP/npud availability or buffer pressure rather
 * than by the model's numerics. They must never be persisted as DEMOTED_CPU:
 * the runtime fingerprint only changes with skel/compiler updates, so a
 * persisted demotion from a transient DSP outage would keep the model on CPU
 * across reboots (seen 2026-12-17 on cr_td: "alloc staging input buf failed").
 * Deterministic failures (EXEC_GRAPH execution error, layout/capacity
 * mismatches, numeric compare failures) keep the original demotion behaviour. */
static bool is_transient_npu_error(const std::string &err) {
    static const char *const kTransient[] = {
        "alloc staging input buf failed",
        "alloc staging output buf failed",
        "alloc NPU procedure buffers failed",
        "dsp re-prepare failed",
        "npu output snapshot failed",
        "cpu output snapshot failed",
        "cross-process input IOSurface read failed",
        "cross-process output IOSurface write failed",
        "cross-process output IOSurface size query failed",
        "cross-process multi-input IOSurfaceLookup unavailable",
        "cross-process multi-output IOSurfaceLookup unavailable",
    };
    for (const char *t : kTransient) {
        if (err == t) return true;
    }
    return false;
}

static std::string fnv1a_hex(const void *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *b = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return std::string(buf);
}

static uint64_t fnv1a_file_update(uint64_t h, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return h ^ 0x9e3779b97f4a7c15ULL;
    uint8_t buf[16384];
    size_t n = 0;
    while ((n = fread(buf, 1u, sizeof(buf), fp)) > 0u) {
        for (size_t i = 0; i < n; ++i) {
            h ^= buf[i];
            h *= 1099511628211ULL;
        }
    }
    fclose(fp);
    return h;
}

static std::string current_runtime_fingerprint() {
    static std::mutex fpMu;
    static struct stat st0{}, st1{};
    static std::string cachedFp;
    static uint64_t lastCheckMs = 0u;
    const uint64_t nowMs = steady_now_ms();
    std::lock_guard<std::mutex> lk(fpMu);
    if (!cachedFp.empty() && nowMs >= lastCheckMs && (nowMs - lastCheckMs) < 2000u) {
        return cachedFp;
    }
    lastCheckMs = nowMs;
    struct stat cur0{}, cur1{};
    (void)stat(kSkelPrimaryPath, &cur0);
    (void)stat(kSkelSecondaryPath, &cur1);
    if (!cachedFp.empty() &&
        cur0.st_size == st0.st_size && cur0.st_mtimespec.tv_sec == st0.st_mtimespec.tv_sec &&
        cur0.st_mtimespec.tv_nsec == st0.st_mtimespec.tv_nsec &&
        cur1.st_size == st1.st_size && cur1.st_mtimespec.tv_sec == st1.st_mtimespec.tv_sec &&
        cur1.st_mtimespec.tv_nsec == st1.st_mtimespec.tv_nsec) {
        return cachedFp;
    }
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_file_update(h, kSkelPrimaryPath);
    h = fnv1a_file_update(h, kSkelSecondaryPath);
    char out[64];
    snprintf(out, sizeof(out), "skel=%016llx:plan=v%u",
             (unsigned long long)h, x1e_ane::kX1ePlanCacheVer);
    st0 = cur0;
    st1 = cur1;
    cachedFp = out;
    return cachedFp;
}

static std::string current_espresso_runtime_fingerprint() {
    char buf[64];
    snprintf(buf, sizeof(buf), ":esp=v%u.%u.%u",
             x1e_ane::kX1eEspCompilerVer,
             x1e_ane::kX1eEspDequantVer,
             x1e_ane::kX1eEspLayoutVer);
    return current_runtime_fingerprint() + buf;
}

static std::string utc_iso8601_now() {
    time_t now = time(nullptr);
    struct tm tmUtc{};
    gmtime_r(&now, &tmUtc);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             tmUtc.tm_year + 1900, tmUtc.tm_mon + 1, tmUtc.tm_mday,
             tmUtc.tm_hour, tmUtc.tm_min, tmUtc.tm_sec);
    return std::string(buf);
}

static std::string sanitize_tsv_note(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\n' || c == '\r') out.push_back(' ');
        else out.push_back(c);
    }
    if (out.size() > 160u) out.resize(160u);
    return out;
}

static void gate_append_history_unlocked(const std::string &event, const std::string &hash,
                                         const char *oldState, const char *newState,
                                         const std::string &fp, uint32_t passCnt,
                                         double minCos, const std::string &note) {
    bool needHeader = false;
    struct stat st{};
    if (stat(kGateHistoryPath, &st) != 0 || st.st_size == 0) needHeader = true;
    FILE *fpHist = fopen(kGateHistoryPath, "a");
    if (!fpHist) return;
    if (needHeader) {
        fprintf(fpHist, "# utc_ts\tevent\thash\told_state\tnew_state\truntime_fp\tpass_cnt\tmin_cos\tnote\n");
    }
    fprintf(fpHist, "%s\t%s\t%s\t%s\t%s\t%s\t%u\t%.7f\t%s\n",
            utc_iso8601_now().c_str(), event.c_str(), hash.c_str(),
            oldState ? oldState : "-", newState ? newState : "-",
            fp.c_str(), passCnt, minCos, sanitize_tsv_note(note).c_str());
    fclose(fpHist);
}

static std::unordered_map<std::string, GateEntry> read_gate_map_unlocked() {
    std::unordered_map<std::string, GateEntry> m;
    FILE *fp = fopen(kGateStatusPath, "r");
    if (!fp) return m;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\0') continue;
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        size_t p1 = s.find('\t');
        if (p1 == std::string::npos) continue;
        size_t p2 = s.find('\t', p1 + 1);
        if (p2 == std::string::npos) continue;
        size_t p3 = s.find('\t', p2 + 1);
        if (p3 == std::string::npos) continue;
        size_t p4 = s.find('\t', p3 + 1);
        GateEntry e;
        e.hash = s.substr(0, p1);
        e.state = parse_gate_state(s.substr(p1 + 1, p2 - p1 - 1));
        e.pass_cnt = (uint32_t)strtoul(s.substr(p2 + 1, p3 - p2 - 1).c_str(), nullptr, 10);
        if (p4 == std::string::npos) {
            e.last_min_cos = strtod(s.substr(p3 + 1).c_str(), nullptr);
        } else {
            e.last_min_cos = strtod(s.substr(p3 + 1, p4 - p3 - 1).c_str(), nullptr);
            size_t p5 = s.find('\t', p4 + 1);
            if (p5 == std::string::npos) {
                e.note = s.substr(p4 + 1);
            } else {
                e.note = s.substr(p4 + 1, p5 - p4 - 1);
                e.runtime_fp = s.substr(p5 + 1);
            }
        }
        if (!e.hash.empty()) m[e.hash] = std::move(e);
    }
    fclose(fp);
    return m;
}

static void write_gate_map_unlocked(const std::unordered_map<std::string, GateEntry> &map) {
    std::string tmp = std::string(kGateStatusPath) + ".tmp";
    FILE *fp = fopen(tmp.c_str(), "w");
    if (fp) {
        fprintf(fp, "# hash\tstate\tpass_cnt\tlast_min_cos\tnote\truntime_fp\n");
        for (const auto &kv : map) {
            const auto &e = kv.second;
            fprintf(fp, "%s\t%s\t%u\t%.7f\t%s\t%s\n",
                    e.hash.c_str(), gate_state_str(e.state), e.pass_cnt, e.last_min_cos,
                    sanitize_tsv_note(e.note).c_str(),
                    sanitize_tsv_note(e.runtime_fp).c_str());
        }
        fclose(fp);
        rename(tmp.c_str(), kGateStatusPath);
    }
}

struct GateCache {
    std::mutex mu;
    bool loaded = false;
    std::unordered_map<std::string, GateEntry> map;
};

static GateCache &g_gate_cache() {
    static GateCache *gc = new GateCache();
    return *gc;
}

static GateEntry gate_lookup(const std::string &hash, const std::string &expectedFp = std::string()) {
    GateEntry def;
    def.hash = hash;
    if (hash.empty()) return def;
    const std::string curFp = expectedFp.empty() ? current_runtime_fingerprint() : expectedFp;
    auto &gc = g_gate_cache();
    std::lock_guard<std::mutex> lk(gc.mu);
    if (!gc.loaded) {
        mkdir(kCacheDirPath, 0755);
        int lfd = open("/var/db/x1e-ane/gate_status.lock", O_CREAT | O_RDWR, 0644);
        if (lfd >= 0) flock(lfd, LOCK_SH);
        gc.map = read_gate_map_unlocked();
        if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
        gc.loaded = true;
    }
    auto it = gc.map.find(hash);
    if (it == gc.map.end()) return def;
    const bool isEspEntry = (hash.compare(0u, 4u, "esp_") == 0);
    const bool needInv = (it->second.runtime_fp != curFp) &&
                         (it->second.state == GateDecision::PROMOTED_NPU ||
                          it->second.state == GateDecision::DEMOTED_CPU);
    if (needInv) {
        int lfd = open("/var/db/x1e-ane/gate_status.lock", O_CREAT | O_RDWR, 0644);
        if (lfd >= 0) flock(lfd, LOCK_EX);
        gc.map = read_gate_map_unlocked();
        it = gc.map.find(hash);
        if (it != gc.map.end() && it->second.runtime_fp != curFp &&
            (it->second.state == GateDecision::PROMOTED_NPU ||
             it->second.state == GateDecision::DEMOTED_CPU)) {
            std::string oldFp = it->second.runtime_fp.empty() ? "legacy" : it->second.runtime_fp;
            const char *oldSt = gate_state_str(it->second.state);
            std::string reason = std::string("invalidated ") + oldSt + " due to runtime/compiler change: " + oldFp + " -> " + curFp;
            gate_append_history_unlocked(isEspEntry ? "INVALIDATED_ESP_VERSION" : "INVALIDATED_SKEL_CHANGE",
                                         hash, oldSt, "PROBING",
                                         curFp, 0u, it->second.last_min_cos, reason);
            it->second.state = GateDecision::PROBING;
            it->second.pass_cnt = 0u;
            it->second.last_min_cos = 0.0;
            it->second.note = reason;
            it->second.runtime_fp = curFp;
            write_gate_map_unlocked(gc.map);
            fprintf(stderr, "[x1e-aned] gate INVALIDATED (%s -> PROBING) hash=%s (%s)\n",
                    oldSt, hash.c_str(), reason.c_str());
        }
        if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
        return (it != gc.map.end()) ? it->second : def;
    }
    /* Heal demotions written by older builds for transient DSP errors. The
     * entry goes back to PROBING with pass_cnt=0, so it still needs
     * kRequiredProbePasses measured DualProbe passes before NpuOnly. */
    if (it->second.state == GateDecision::DEMOTED_CPU && it->second.pass_cnt == 0u &&
        is_transient_npu_error(it->second.note)) {
        int lfd = open("/var/db/x1e-ane/gate_status.lock", O_CREAT | O_RDWR, 0644);
        if (lfd >= 0) flock(lfd, LOCK_EX);
        gc.map = read_gate_map_unlocked();
        it = gc.map.find(hash);
        if (it != gc.map.end() && it->second.state == GateDecision::DEMOTED_CPU &&
            it->second.pass_cnt == 0u && is_transient_npu_error(it->second.note)) {
            std::string reason = "re-probe after transient NPU error: " + it->second.note;
            gate_append_history_unlocked("RECOVERED_TRANSIENT_DEMOTION", hash, "DEMOTED_CPU", "PROBING",
                                         it->second.runtime_fp, 0u, 0.0, reason);
            it->second.state = GateDecision::PROBING;
            it->second.last_min_cos = 0.0;
            it->second.note = reason;
            write_gate_map_unlocked(gc.map);
            fprintf(stderr, "[x1e-aned] gate RECOVERED (DEMOTED_CPU -> PROBING) hash=%s (%s)\n",
                    hash.c_str(), reason.c_str());
        }
        if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
        return (it != gc.map.end()) ? it->second : def;
    }
    return it->second;
}

static bool all_npu_procs_promoted(const std::string &modelHash, const x1e_ane::CompiledModelPlan &np) {
    if (!np.supported || modelHash.empty()) return false;
    if (np.procs.empty()) {
        GateEntry ge = gate_lookup(modelHash);
        return (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses);
    }
    for (size_t ni = 0u; ni < np.procs.size(); ++ni) {
        std::string pname = np.procs[ni].name.empty() ? ("proc" + std::to_string(ni)) : np.procs[ni].name;
        GateEntry ge = gate_lookup(modelHash + "#" + pname);
        if (ge.state != GateDecision::PROMOTED_NPU || ge.pass_cnt < kRequiredProbePasses) {
            return false;
        }
    }
    return true;
}

static void gate_upsert(const GateEntry &entry) {
    if (entry.hash.empty()) return;
    mkdir(kCacheDirPath, 0755);
    GateEntry stored = entry;
    if (stored.runtime_fp.empty()) stored.runtime_fp = current_runtime_fingerprint();
    auto &gc = g_gate_cache();
    std::lock_guard<std::mutex> gclk(gc.mu);
    int lfd = open("/var/db/x1e-ane/gate_status.lock", O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) flock(lfd, LOCK_EX);
    gc.map = read_gate_map_unlocked();
    gc.loaded = true;
    const char *oldSt = "NONE";
    auto prevIt = gc.map.find(stored.hash);
    bool stateChanged = (prevIt == gc.map.end()) || (prevIt->second.state != stored.state);
    if (prevIt != gc.map.end()) oldSt = gate_state_str(prevIt->second.state);
    if (stateChanged || stored.state != GateDecision::PROBING || stored.pass_cnt > 0u) {
        const char *ev = (stored.state == GateDecision::PROMOTED_NPU) ? "PROMOTED_NPU" :
                         (stored.state == GateDecision::DEMOTED_CPU)  ? "DEMOTED_CPU" : "PROBE_PASS";
        gate_append_history_unlocked(ev, stored.hash, oldSt, gate_state_str(stored.state),
                                     stored.runtime_fp, stored.pass_cnt, stored.last_min_cos, stored.note);
    }
    gc.map[stored.hash] = stored;
    write_gate_map_unlocked(gc.map);
    if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
}

static void gate_append_history_locked(const std::string &event, const std::string &hash,
                                       const GateEntry &cur, const std::string &note) {
    auto &gc = g_gate_cache();
    std::lock_guard<std::mutex> gclk(gc.mu);
    int lfd = open("/var/db/x1e-ane/gate_status.lock", O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) flock(lfd, LOCK_EX);
    const char *st = gate_state_str(cur.state);
    gate_append_history_unlocked(event, hash, st, st, cur.runtime_fp, cur.pass_cnt, cur.last_min_cos, note);
    if (lfd >= 0) { flock(lfd, LOCK_UN); close(lfd); }
}

/* In-memory backoff for transient NPU runtime errors (never persisted). While a
 * key is backing off, requests are served by the CPU reference without touching
 * the gate state; once the window expires the next request tries the NPU again
 * in its normal mode. Window: 2 s doubling per consecutive failure, capped at
 * 300 s. A process restart clears it. */
struct NpuBackoffEntry {
    uint32_t fails = 0u;
    std::chrono::steady_clock::time_point retry_at{};
};

struct NpuBackoffTable {
    std::mutex mu;
    std::unordered_map<std::string, NpuBackoffEntry> map;
    std::atomic<uint32_t> active{0u};
};

static NpuBackoffTable &g_npu_backoff() {
    static NpuBackoffTable *t = new NpuBackoffTable();
    return *t;
}

static bool npu_backoff_active(const std::string &key) {
    auto &t = g_npu_backoff();
    if (t.active.load(std::memory_order_relaxed) == 0u) return false;
    std::lock_guard<std::mutex> lk(t.mu);
    auto it = t.map.find(key);
    return it != t.map.end() && std::chrono::steady_clock::now() < it->second.retry_at;
}

static void npu_backoff_note_failure(const std::string &key, const GateEntry &cur, const std::string &err) {
    auto &t = g_npu_backoff();
    uint32_t fails = 0u;
    uint32_t delay_s = 0u;
    {
        std::lock_guard<std::mutex> lk(t.mu);
        auto ins = t.map.emplace(key, NpuBackoffEntry{});
        if (ins.second) t.active.fetch_add(1u, std::memory_order_relaxed);
        NpuBackoffEntry &e = ins.first->second;
        e.fails += 1u;
        fails = e.fails;
        delay_s = (e.fails >= 9u) ? 300u : std::min<uint32_t>(300u, 2u << (e.fails - 1u));
        e.retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(delay_s);
    }
    fprintf(stderr, "[x1e-aned] transient NPU error key=%s err=%s fails=%u retry_in=%us (gate %s unchanged)\n",
            key.c_str(), err.c_str(), fails, delay_s, gate_state_str(cur.state));
    char note[256];
    snprintf(note, sizeof(note), "%s|fails=%u|retry_in=%us", err.c_str(), fails, delay_s);
    gate_append_history_locked("TRANSIENT_NPU_FAIL", key, cur, note);
}

static void npu_backoff_clear(const std::string &key, const GateEntry &cur) {
    auto &t = g_npu_backoff();
    if (t.active.load(std::memory_order_relaxed) == 0u) return;
    uint32_t fails = 0u;
    {
        std::lock_guard<std::mutex> lk(t.mu);
        auto it = t.map.find(key);
        if (it == t.map.end()) return;
        fails = it->second.fails;
        t.map.erase(it);
        t.active.fetch_sub(1u, std::memory_order_relaxed);
    }
    fprintf(stderr, "[x1e-aned] NPU recovered key=%s after %u transient failure(s)\n", key.c_str(), fails);
    gate_append_history_locked("TRANSIENT_NPU_RECOVERED", key, cur, "fails=" + std::to_string(fails));
}

/* Test hook: X1E_ANE_INJECT_TRANSIENT_NPU_ERR=<n> makes the first n NPU runs of
 * this process fail with "alloc staging input buf failed" before touching the
 * DSP. Only read from the environment; production launchd plists do not set it. */
static bool npu_inject_transient_error() {
    static std::atomic<int> remaining{[] {
        const char *v = getenv("X1E_ANE_INJECT_TRANSIENT_NPU_ERR");
        return v ? atoi(v) : 0;
    }()};
    int cur = remaining.load(std::memory_order_relaxed);
    while (cur > 0) {
        if (remaining.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {
            fprintf(stderr, "[x1e-aned] INJECTED transient NPU error (%d left)\n", cur - 1);
            return true;
        }
    }
    return false;
}

/* Raw byte image of an output surface (in-process lookup when possible, else the DSP byte bridge). */
static bool snapshot_surface_bytes(uint32_t sid, std::vector<uint8_t> &out) {
    out.clear();
    if (!sid) return false;
    IOSurfaceRef srf = IOSurfaceLookup(sid);
    if (srf) {
        IOSurfaceLock(srf, kIOSurfaceLockReadOnly, nullptr);
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(srf);
        const size_t sz = IOSurfaceGetAllocSize(srf);
        if (base && sz) out.assign(base, base + sz);
        IOSurfaceUnlock(srf, kIOSurfaceLockReadOnly, nullptr);
        CFRelease(srf);
        return !out.empty();
    }
    return x1e_ane::dsp_read_iosurface_bytes(sid, out) && !out.empty();
}

static x1e_ane::CompareSummary compare_surface_bytes(
    const std::vector<std::vector<uint8_t>> &npu_raw,
    const std::vector<std::vector<uint8_t>> &cpu_raw,
    const std::vector<x1e_ane::CompareTensorSpec> &specs,
    bool allow_whitelisted_hdr = false) {
    return x1e_ane::compare_surface_bytes_strict(npu_raw, cpu_raw, specs, allow_whitelisted_hdr);
}

static bool is_l0b1_hdr_whitelisted(const std::string &gateKey, const std::string &urlStr) {
    /* L0b-1 validated production whitelist:
     * - subject_lifting_gen1_rev5 seg0 (esp_a234f72e3a31f82e): IoU >= 0.9996 vs CPU, >= 0.9973 vs M1 Max */
    if (gateKey == "esp_a234f72e3a31f82e") return true;
    /* - VisionKit cr_td (x1e_24d1c2937c5aa630.mil): region_score HDR peak~4.98, plan=v16 max_abs=0.071 (1.42% peak <= 0.02*peak), OCR 0 diff */
    if (urlStr.find("x1e_24d1c2937c5aa630.mil") != std::string::npos) return true;
    /* - Vision Animals anodv4_drop6_fp16 (esp_07d3178eea035060): P3bbox_reg HDR peak~34.72, cos=0.9999992, rel_l2=0.00135, max_abs=0.1055 (0.304% peak <= 0.02*peak) */
    if (gateKey == "esp_07d3178eea035060") return true;
    const char *env = getenv("X1E_ANE_L0B1_WHITELIST");
    if (!env || !*env) return false;
    std::string list(env);
    size_t start = 0u;
    while (start <= list.size()) {
        size_t comma = list.find(',', start);
        std::string tok = (comma == std::string::npos) ? list.substr(start) : list.substr(start, comma - start);
        if (!tok.empty() && (gateKey == tok || (!urlStr.empty() && urlStr.find(tok) != std::string::npos))) {
            return true;
        }
        if (comma == std::string::npos) break;
        start = comma + 1u;
    }
    return false;
}

static uint64_t sample_surface_input_sig(uint32_t sid) {
    if (!sid) return 0u;
    std::vector<uint8_t> raw;
    if (!snapshot_surface_bytes(sid, raw) || raw.empty()) return 0u;
    uint64_t h = 14695981039346656037ULL;
    const size_t n = raw.size();
    const size_t stride = std::max<size_t>(1u, n / 256u);
    for (size_t i = 0u; i < n; i += stride) {
        h ^= raw[i];
        h *= 1099511628211ULL;
    }
    h ^= static_cast<uint64_t>(n);
    h *= 1099511628211ULL;
    return h;
}

[[maybe_unused]] static std::pair<bool, double> compare_npu_vs_cpu(const std::vector<std::vector<float>> &npu_outs,
                                                  const std::vector<x1e_ane::CpuTensor> &cpu_outs,
                                                  std::string &note_out) {
    if (npu_outs.size() != cpu_outs.size() || npu_outs.empty()) {
        note_out = "output count mismatch";
        return {false, 0.0};
    }
    double min_cos = 1.0;
    for (size_t j = 0; j < cpu_outs.size(); ++j) {
        const auto &nv = npu_outs[j];
        const auto &cv = cpu_outs[j].f32;
        size_t n = std::min(nv.size(), cv.size());
        if (nv.size() != cv.size() || n == 0u) {
            note_out = "output len mismatch on tensor " + std::to_string(j);
            return {false, 0.0};
        }
        double dot = 0.0, na = 0.0, nb = 0.0, max_abs = 0.0;
        for (size_t i = 0; i < n; ++i) {
            double a = (double)nv[i], b = (double)cv[i];
            if (!std::isfinite(a) || !std::isfinite(b)) {
                note_out = "non-finite value on tensor " + std::to_string(j);
                return {false, 0.0};
            }
            dot += a * b;
            na += a * a;
            nb += b * b;
            max_abs = std::max(max_abs, std::fabs(a - b));
        }
        double cos_v = 1.0;
        if (na < 1e-12 && nb < 1e-12) {
            if (max_abs > 1e-3) {
                note_out = "near-zero norm max_abs=" + std::to_string(max_abs);
                return {false, 0.0};
            }
        } else {
            cos_v = dot / (std::sqrt(na) * std::sqrt(nb) + 1e-18);
            min_cos = std::min(min_cos, cos_v);
            if (!(cos_v > 0.999)) {
                note_out = "low cos=" + std::to_string(cos_v) + " max_abs=" + std::to_string(max_abs) +
                           " out=" + std::to_string(j);
                return {false, min_cos};
            }
        }
    }
    note_out = "ok";
    return {true, min_cos};
}

static NSError *make_ane_err(NSInteger code, NSString *methodName, NSString *msg, SEL preferredFactory = nil) {
    Class errCls = NSClassFromString(@"_ANEErrors");
    if (errCls) {
        NSString *m = methodName ?: @"x1e-aned";
        SEL factorySel = preferredFactory;
        if (!factorySel) {
            if (code == 25) factorySel = sel_registerName("notSupportedErrorForMethod:");
            else if (code == 6) factorySel = sel_registerName("programLoadErrorForMethod:");
            else if (code == 4) factorySel = sel_registerName("programCreationErrorForMethod:");
            else if (code == 13) factorySel = sel_registerName("invalidModelErrorForMethod:");
        }
        if (factorySel && [errCls respondsToSelector:factorySel]) {
            NSError *e = ((id(*)(id, SEL, id))objc_msgSend)(errCls, factorySel, m);
            if (e) return e;
        }
        SEL genSel = sel_registerName("errorForCode:method:");
        if ([errCls respondsToSelector:genSel]) {
            NSError *e = ((id(*)(id, SEL, NSInteger, id))objc_msgSend)(errCls, genSel, code, m);
            if (e) return e;
        }
    }
    return [NSError errorWithDomain:@"com.apple.appleneuralengine"
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey: msg ?: @"ANE error"}];
}

static NSError *make_reject_err_for_reason(const std::string &failReason, NSString *methodName) {
    if (failReason == "no .mil file found") {
        return make_ane_err(13, methodName,
                            [NSString stringWithUTF8String:failReason.c_str()],
                            sel_registerName("invalidModelErrorForMethod:"));
    }
    NSString *msg = failReason.empty() ? @"Model unsupported on Hexagon HMX"
                                       : [NSString stringWithUTF8String:failReason.c_str()];
    return make_ane_err(25, methodName, msg, sel_registerName("notSupportedErrorForMethod:"));
}

static NSURL *extract_model_url(id model) {
    if (!model) return nil;
    SEL s = sel_registerName("modelURL");
    if ([model respondsToSelector:s]) {
        NSURL *u = ((id(*)(id, SEL))objc_msgSend)(model, s);
        if (u) return u;
    }
    SEL s2 = sel_registerName("sourceURL");
    if ([model respondsToSelector:s2]) {
        return ((id(*)(id, SEL))objc_msgSend)(model, s2);
    }
    return nil;
}

static NSString *extract_cache_id(id model, uint64_t progHandle) {
    SEL s = sel_registerName("cacheURLIdentifier");
    if (model && [model respondsToSelector:s]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    SEL s2 = sel_registerName("getCacheURLIdentifier");
    if (model && [model respondsToSelector:s2]) {
        NSString *cid = ((id(*)(id, SEL))objc_msgSend)(model, s2);
        if ([cid isKindOfClass:[NSString class]] && cid.length > 0) return cid;
    }
    return [NSString stringWithFormat:@"x1e-ane-%llx", (unsigned long long)progHandle];
}

static uint64_t extract_program_handle(id model) {
    if (!model) return 0u;
    SEL s = sel_registerName("programHandle");
    if ([model respondsToSelector:s]) {
        return ((uint64_t(*)(id, SEL))objc_msgSend)(model, s);
    }
    return 0u;
}

static std::string compute_url_mil_hash(NSURL *u, const std::string &prefix) {
    if (u && u.path) {
        NSString *p = u.path;
        NSString *mp = [p hasSuffix:@".mil"] ? p : [p stringByAppendingPathComponent:@"model.mil"];
        NSData *d = [NSData dataWithContentsOfFile:mp];
        if (d && d.length > 0) {
            return prefix + fnv1a_hex(d.bytes, d.length);
        }
        const char *cs = [p UTF8String];
        if (cs) return prefix + fnv1a_hex(cs, strlen(cs));
    }
    return prefix + "unknown";
}

static NSDictionary *make_proc_dict(uint32_t pidx,
                                    const std::vector<std::string> &in_names,
                                    const std::vector<std::string> &out_names,
                                    NSMutableArray **out_in_syms = nullptr,
                                    NSMutableArray **out_out_syms = nullptr) {
    NSMutableArray *inIdx = [NSMutableArray arrayWithCapacity:in_names.size()];
    NSMutableArray *inSyms = [NSMutableArray arrayWithCapacity:in_names.size()];
    NSMutableArray *inAlign = [NSMutableArray arrayWithCapacity:in_names.size()];
    for (size_t i = 0; i < in_names.size(); ++i) {
        [inIdx addObject:@(i)];
        [inSyms addObject:[NSString stringWithUTF8String:in_names[i].c_str()]];
        [inAlign addObject:@NO];
    }
    NSMutableArray *outIdx = [NSMutableArray arrayWithCapacity:out_names.size()];
    NSMutableArray *outSyms = [NSMutableArray arrayWithCapacity:out_names.size()];
    NSMutableArray *outAlign = [NSMutableArray arrayWithCapacity:out_names.size()];
    for (size_t i = 0; i < out_names.size(); ++i) {
        [outIdx addObject:@(i)];
        [outSyms addObject:[NSString stringWithUTF8String:out_names[i].c_str()]];
        [outAlign addObject:@NO];
    }
    if (out_in_syms) *out_in_syms = inSyms;
    if (out_out_syms) *out_out_syms = outSyms;
    return @{
        @"ANEFModelProcedureID": @(pidx),
        @"ANEFModelInputSymbolIndexArray": inIdx,
        @"ANEFModelOutputSymbolIndexArray": outIdx,
        @"kANEFModelInputSymbolsArrayKey": inSyms,
        @"kANEFModelOutputSymbolsArrayKey": outSyms,
        @"ANEFModelInput16KAlignmentArray": inAlign,
        @"ANEFModelOutput16KAlignmentArray": outAlign
    };
}

static NSDictionary *build_model_attributes(id model, const DaemonProgram &prog) {
    NSMutableDictionary *attrs = [NSMutableDictionary dictionary];
    SEL s = sel_registerName("modelAttributes");
    if (model && [model respondsToSelector:s]) {
        id existing = ((id(*)(id, SEL))objc_msgSend)(model, s);
        if ([existing isKindOfClass:[NSDictionary class]]) {
            [attrs addEntriesFromDictionary:existing];
        }
    }

    NSMutableArray *procsArr = [NSMutableArray array];
    NSMutableDictionary *nameToId = [NSMutableDictionary dictionary];
    NSMutableArray *topInSyms = [NSMutableArray array];
    NSMutableArray *topOutSyms = [NSMutableArray array];

    if (prog.esp_plan && prog.esp_plan->ready) {
        std::vector<std::string> inNames, outNames;
        for (const auto &b : prog.esp_plan->inputs) inNames.push_back(b.name);
        for (const auto &b : prog.esp_plan->outputs) outNames.push_back(b.name);
        NSMutableArray *inS = nil, *outS = nil;
        [procsArr addObject:make_proc_dict(0u, inNames, outNames, &inS, &outS)];
        if (inS) topInSyms = inS;
        if (outS) topOutSyms = outS;
        /* Espresso names an ANE procedure "<segment>@<configuration>". ANERuntimeEngine::
         * compiler::build_segment (实测, macOS 27 Espresso disassembly) builds its
         * name -> symbol-index map like this:
         *   names[id] = key  for every (key, id) in kANEFModelProcedureNameToIDMapKey
         *                    (array sized to the map's count, so ids must be 0..count-1);
         *   for i in 0 ..< NetworkStatusList.count:
         *       mapper[names[i]] = ANEFModelProcedures[i] input/output symbol indices.
         * So the map must be a bijection onto the procedures (aliases would overwrite
         * names[id]) and NetworkStatusList needs one entry per procedure. Otherwise only one
         * name gets registered, and a request for any other configuration comes out empty
         * ("No input or output buffers", Vision Code=11). The CPU runner ignores the
         * procedure index and reshapes from the input surface. */
        const int sg = prog.esp_plan->segment;
        const auto &cfgs = prog.esp_plan->config_names;
        if (cfgs.empty()) {
            nameToId[[NSString stringWithFormat:@"%d@", sg]] = @0;
        }
        for (size_t ci = 0; ci < cfgs.size(); ++ci) {
            if (ci > 0) [procsArr addObject:make_proc_dict((uint32_t)ci, inNames, outNames)];
            nameToId[[NSString stringWithFormat:@"%d@%s", sg, cfgs[ci].c_str()]] = @(ci);
        }
        NSMutableArray *nsl = [NSMutableArray arrayWithCapacity:procsArr.count];
        for (NSUInteger pi = 0; pi < procsArr.count; ++pi) [nsl addObject:@{}];
        attrs[@"NetworkStatusList"] = nsl;
    } else if (prog.npu_plan && prog.npu_plan->supported && prog.npu_plan->procs.empty()) {
        std::vector<std::string> inNames, outNames;
        for (const auto &d : prog.npu_plan->inputs) inNames.push_back(d.name);
        for (const auto &d : prog.npu_plan->outputs) outNames.push_back(d.name);
        NSMutableArray *inS = nil, *outS = nil;
        [procsArr addObject:make_proc_dict(0u, inNames, outNames, &inS, &outS)];
        if (inS) topInSyms = inS;
        if (outS) topOutSyms = outS;
        nameToId[@"main"] = @0;
        nameToId[@"main_ane"] = @0;
    } else if (cpu_plan_is_complete(prog.cpu_plan)) {
        for (size_t pi = 0; pi < prog.cpu_plan->procs.size(); ++pi) {
            const auto &cp = prog.cpu_plan->procs[pi];
            std::vector<std::string> inNames, outNames;
            for (const auto &ps : cp.inputs) inNames.push_back(ps.name);
            for (const auto &rn : cp.return_names) outNames.push_back(rn);
            NSMutableArray *inS = nil, *outS = nil;
            [procsArr addObject:make_proc_dict((uint32_t)pi, inNames, outNames, &inS, &outS)];
            if (pi == 0u) {
                if (inS) topInSyms = inS;
                if (outS) topOutSyms = outS;
            }
            if (!cp.name.empty()) nameToId[[NSString stringWithUTF8String:cp.name.c_str()]] = @(pi);
            for (const auto &al : cp.aliases) {
                if (!al.empty()) nameToId[[NSString stringWithUTF8String:al.c_str()]] = @(pi);
            }
            nameToId[[NSString stringWithFormat:@"%zu@", pi]] = @(pi);
        }
        if (!nameToId[@"main"] && procsArr.count > 0) nameToId[@"main"] = @0;
        if (!nameToId[@"main_ane"] && procsArr.count > 0) nameToId[@"main_ane"] = @0;
    } else if (prog.npu_plan && prog.npu_plan->supported && !prog.npu_plan->procs.empty()) {
        for (size_t pi = 0; pi < prog.npu_plan->procs.size(); ++pi) {
            const auto &sp = prog.npu_plan->procs[pi];
            std::vector<std::string> inNames, outNames;
            for (const auto &d : sp.inputs) inNames.push_back(d.name);
            for (const auto &d : sp.outputs) outNames.push_back(d.name);
            NSMutableArray *inS = nil, *outS = nil;
            [procsArr addObject:make_proc_dict((uint32_t)pi, inNames, outNames, &inS, &outS)];
            if (pi == 0u) {
                if (inS) topInSyms = inS;
                if (outS) topOutSyms = outS;
            }
            if (!sp.name.empty()) nameToId[[NSString stringWithUTF8String:sp.name.c_str()]] = @(pi);
            for (const auto &al : sp.aliases) {
                if (!al.empty()) nameToId[[NSString stringWithUTF8String:al.c_str()]] = @(pi);
            }
            nameToId[[NSString stringWithFormat:@"%zu@", pi]] = @(pi);
        }
        if (!nameToId[@"main"] && procsArr.count > 0) nameToId[@"main"] = @0;
        if (!nameToId[@"main_ane"] && procsArr.count > 0) nameToId[@"main_ane"] = @0;
    } else if (prog.cpu_plan && prog.cpu_plan->valid) {
        for (size_t pi = 0; pi < prog.cpu_plan->procs.size(); ++pi) {
            const auto &cp = prog.cpu_plan->procs[pi];
            std::vector<std::string> inNames, outNames;
            for (const auto &ps : cp.inputs) inNames.push_back(ps.name);
            for (const auto &rn : cp.return_names) outNames.push_back(rn);
            NSMutableArray *inS = nil, *outS = nil;
            [procsArr addObject:make_proc_dict((uint32_t)pi, inNames, outNames, &inS, &outS)];
            if (pi == 0u) {
                if (inS) topInSyms = inS;
                if (outS) topOutSyms = outS;
            }
            if (!cp.name.empty()) nameToId[[NSString stringWithUTF8String:cp.name.c_str()]] = @(pi);
            for (const auto &al : cp.aliases) {
                if (!al.empty()) nameToId[[NSString stringWithUTF8String:al.c_str()]] = @(pi);
            }
            nameToId[[NSString stringWithFormat:@"%zu@", pi]] = @(pi);
        }
        if (!nameToId[@"main"] && procsArr.count > 0) nameToId[@"main"] = @0;
        if (!nameToId[@"main_ane"] && procsArr.count > 0) nameToId[@"main_ane"] = @0;
    }

    if (!attrs[@"ANEFModelDescription"] && procsArr.count > 0) {
        attrs[@"ANEFModelDescription"] = @{
            @"ANEFModelProcedures": procsArr,
            @"kANEFModelProcedureNameToIDMapKey": nameToId,
            @"kANEFModelInputSymbolsArrayKey": topInSyms,
            @"kANEFModelOutputSymbolsArrayKey": topOutSyms
        };
    }
    attrs[@"kANEFModelIsEncryptedKey"] = @NO;
    if (!attrs[@"kANEFModelType"]) attrs[@"kANEFModelType"] = @"kANEFModelMIL";
    if (!attrs[@"ANEFModelType"]) attrs[@"ANEFModelType"] = @"MIL";
    attrs[@"ANEFModelNumInputs"] = @(topInSyms.count);
    attrs[@"ANEFModelNumOutputs"] = @(topOutSyms.count);
    attrs[@"X1EHexagonBackend"] = @(prog.mode == BackendMode::NpuOnly);
    return attrs;
}

static std::shared_ptr<x1e_ane::CpuMilProgram> load_cpu_mil_for_model(id model, NSURL **usedUrlOut = nullptr) {
    NSURL *u = extract_model_url(model);
    if (u) {
        auto cp = x1e_ane::compile_cpu_mil_from_url(u);
        if (cp && cp->valid) {
            if (usedUrlOut) *usedUrlOut = u;
            return cp;
        }
    }
    SEL s2 = sel_registerName("sourceURL");
    if (model && [model respondsToSelector:s2]) {
        NSURL *su = ((id(*)(id, SEL))objc_msgSend)(model, s2);
        if (su && (!u || ![su isEqual:u])) {
            auto cp = x1e_ane::compile_cpu_mil_from_url(su);
            if (cp && cp->valid) {
                if (usedUrlOut) *usedUrlOut = su;
                return cp;
            }
        }
    }
    return nullptr;
}

static std::shared_ptr<x1e_ane::CompiledModelPlan> compile_npu_mil_for_model(id model, NSURL **usedUrlOut = nullptr) {
    NSURL *u = extract_model_url(model);
    if (u) {
        auto np = x1e_ane::compile_mil_from_url_impl(u);
        if (np && np->supported) {
            if (usedUrlOut) *usedUrlOut = u;
            return np;
        }
    }
    SEL s2 = sel_registerName("sourceURL");
    if (model && [model respondsToSelector:s2]) {
        NSURL *su = ((id(*)(id, SEL))objc_msgSend)(model, s2);
        if (su && (!u || ![su isEqual:u])) {
            auto np = x1e_ane::compile_mil_from_url_impl(su);
            if (np && np->supported) {
                if (usedUrlOut) *usedUrlOut = su;
                return np;
            }
        }
    }
    return nullptr;
}

static void select_mode_from_gate(const std::shared_ptr<DaemonProgram> &prog, bool prepareDsp) {
    if (!prog) return;
    if (prog->esp_plan && prog->esp_plan->ready && (!prog->cpu_plan || !prog->cpu_plan->valid)) {
        if (!prog->npu_plan || !prog->npu_plan->supported) {
            prog->mode = BackendMode::EspressoCpu;
            return;
        }
        if (prepareDsp && !x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
            prog->npu_plan.reset();
            prog->esp_dyn.reset();
            prog->mode = BackendMode::EspressoCpu;
            return;
        }
        if (prog->esp_dyn && prog->esp_dyn->has_dynamic_width) {
            uint32_t defW = prog->esp_dyn->default_in_shapes.empty() ? 0u : prog->esp_dyn->default_in_shapes[0][3];
            const std::string curFp = current_espresso_runtime_fingerprint();
            GateEntry ge = gate_lookup(prog->model_hash + "#w" + std::to_string(defW), curFp);
            if (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses &&
                ge.runtime_fp == curFp) {
                prog->mode = BackendMode::NpuOnly;
            } else {
                prog->mode = BackendMode::DualProbe;
            }
            return;
        }
        const std::string curFp = current_espresso_runtime_fingerprint();
        GateEntry ge = gate_lookup(prog->model_hash, curFp);
        if (ge.state == GateDecision::DEMOTED_CPU && ge.runtime_fp == curFp) {
            prog->mode = BackendMode::EspressoCpu;
        } else if (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses &&
                   ge.runtime_fp == curFp) {
            prog->mode = BackendMode::NpuOnly;
        } else {
            prog->mode = BackendMode::DualProbe;
            prog->probe_pass_cnt = ge.pass_cnt;
        }
        return;
    }
    const bool hasCpu = cpu_plan_is_complete(prog->cpu_plan);
    const bool hasLazyCpuUrl = !prog->url_str.empty();
    const bool canRefCpu = hasCpu || hasLazyCpuUrl;
    const bool npuSupported = (prog->npu_plan && prog->npu_plan->supported);
    if (!npuSupported) {
        if (prog->cpu_plan && prog->cpu_plan->valid) prog->mode = BackendMode::CpuMil;
        return;
    }
    if (prog->model_hash.empty()) {
        prog->model_hash = x1e_ane::compute_plan_cache_id(*prog->npu_plan);
    }

    if (!prog->npu_plan->procs.empty()) {
        if (!hasCpu) {
            const size_t nNpu = prog->npu_plan->procs.size();
            if (all_npu_procs_promoted(prog->model_hash, *prog->npu_plan)) {
                prog->cpu_to_npu_proc.resize(nNpu);
                for (size_t i = 0u; i < nNpu; ++i) prog->cpu_to_npu_proc[i] = static_cast<int>(i);
                prog->proc_modes.assign(nNpu, BackendMode::NpuOnly);
                prog->proc_pass_cnt.assign(nNpu, kRequiredProbePasses);
                if (prepareDsp && !x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
                    if (hasLazyCpuUrl) {
                        std::fill(prog->proc_modes.begin(), prog->proc_modes.end(), BackendMode::CpuMil);
                        prog->mode = BackendMode::CpuMil;
                        return;
                    }
                    prog->fail_reason = "multiproc dsp prepare failed (no cpu ref)";
                    prog->npu_plan.reset();
                    prog->mode = BackendMode::CpuMil;
                    return;
                }
                prog->mode = BackendMode::NpuOnly;
                return;
            }
            if (hasLazyCpuUrl) {
                prog->cpu_to_npu_proc.resize(nNpu);
                for (size_t i = 0u; i < nNpu; ++i) prog->cpu_to_npu_proc[i] = static_cast<int>(i);
                prog->proc_modes.assign(nNpu, BackendMode::DualProbe);
                prog->proc_pass_cnt.assign(nNpu, 0u);
                bool anyNpuActive = false;
                bool anyProbing = false;
                for (size_t ci = 0u; ci < nNpu; ++ci) {
                    GateEntry ge = gate_lookup(proc_gate_key(*prog, static_cast<uint32_t>(ci)));
                    if (ge.state == GateDecision::DEMOTED_CPU) {
                        prog->proc_modes[ci] = BackendMode::CpuMil;
                    } else if (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses) {
                        prog->proc_modes[ci] = BackendMode::NpuOnly;
                        prog->proc_pass_cnt[ci] = ge.pass_cnt;
                        anyNpuActive = true;
                    } else {
                        prog->proc_modes[ci] = BackendMode::DualProbe;
                        prog->proc_pass_cnt[ci] = ge.pass_cnt;
                        anyNpuActive = true;
                        anyProbing = true;
                    }
                }
                if (anyNpuActive && prepareDsp && !x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
                    std::fill(prog->proc_modes.begin(), prog->proc_modes.end(), BackendMode::CpuMil);
                    prog->mode = BackendMode::CpuMil;
                    return;
                }
                prog->mode = anyNpuActive ? (anyProbing ? BackendMode::DualProbe : BackendMode::NpuOnly)
                                          : BackendMode::CpuMil;
                return;
            }
            prog->fail_reason = "cpu reference unavailable for multi-proc DualProbe gate";
            prog->npu_plan.reset();
            prog->mode = BackendMode::CpuMil;
            fprintf(stderr, "[x1e-aned] gate REJECT_NO_CPUREF (multiproc) hash=%s (%s)\n",
                    prog->model_hash.c_str(), prog->url_str.c_str());
            return;
        }
        const size_t nCpu = prog->cpu_plan->procs.size();
        prog->cpu_to_npu_proc.assign(nCpu, -1);
        prog->proc_modes.assign(nCpu, BackendMode::CpuMil);
        prog->proc_pass_cnt.assign(nCpu, 0u);

        std::unordered_map<std::string, int> npuByName;
        for (size_t ni = 0u; ni < prog->npu_plan->procs.size(); ++ni) {
            const auto &sp = prog->npu_plan->procs[ni];
            if (!sp.name.empty()) npuByName[sp.name] = static_cast<int>(ni);
            for (const auto &al : sp.aliases) {
                if (!al.empty() && npuByName.find(al) == npuByName.end()) npuByName[al] = static_cast<int>(ni);
            }
        }

        bool anyNpuActive = false;
        bool anyProbing = false;
        for (size_t ci = 0u; ci < nCpu; ++ci) {
            const auto &cp = prog->cpu_plan->procs[ci];
            int mapped = -1;
            auto it = npuByName.find(cp.name);
            if (it != npuByName.end()) mapped = it->second;
            else {
                for (const auto &al : cp.aliases) {
                    auto it2 = npuByName.find(al);
                    if (it2 != npuByName.end()) { mapped = it2->second; break; }
                }
            }
            prog->cpu_to_npu_proc[ci] = mapped;
            if (mapped < 0) continue;

            GateEntry ge = gate_lookup(proc_gate_key(*prog, static_cast<uint32_t>(ci)));
            if (ge.state == GateDecision::DEMOTED_CPU) {
                prog->proc_modes[ci] = BackendMode::CpuMil;
            } else if (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses) {
                prog->proc_modes[ci] = BackendMode::NpuOnly;
                prog->proc_pass_cnt[ci] = ge.pass_cnt;
                anyNpuActive = true;
            } else {
                prog->proc_modes[ci] = BackendMode::DualProbe;
                prog->proc_pass_cnt[ci] = ge.pass_cnt;
                anyNpuActive = true;
                anyProbing = true;
            }
        }
        if (anyNpuActive && prepareDsp && !x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
            std::fill(prog->proc_modes.begin(), prog->proc_modes.end(), BackendMode::CpuMil);
            prog->mode = BackendMode::CpuMil;
            fprintf(stderr, "[x1e-aned] multiproc dsp prepare failed -> CpuMil hash=%s (%s)\n",
                    prog->model_hash.c_str(), prog->url_str.c_str());
            return;
        }
        prog->mode = anyNpuActive ? (anyProbing ? BackendMode::DualProbe : BackendMode::NpuOnly)
                                  : BackendMode::CpuMil;
        if (prog->mode == BackendMode::NpuOnly) {
            /* All procs promoted; free heavy FP32 CPU MIL AST/weights from memory. */
            prog->cpu_plan.reset();
        }
        return;
    }

    GateEntry ge = gate_lookup(prog->model_hash);
    if (ge.state == GateDecision::DEMOTED_CPU && canRefCpu) {
        prog->mode = BackendMode::CpuMil;
        return;
    }
    if (prepareDsp && !x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
        if (canRefCpu) prog->mode = BackendMode::CpuMil;
        else {
            prog->fail_reason = "dsp prepare failed and no cpu reference for DualProbe";
            prog->npu_plan.reset();
        }
        return;
    }
    if (ge.state == GateDecision::PROMOTED_NPU && ge.pass_cnt >= kRequiredProbePasses) {
        prog->mode = BackendMode::NpuOnly;
        prog->cpu_plan.reset();
    } else if (canRefCpu) {
        prog->mode = BackendMode::DualProbe;
        prog->probe_pass_cnt = ge.pass_cnt;
    } else {
        /* New NPU execution paths MUST go through DualProbe; never promote without CPU ref. */
        prog->fail_reason = "cpu reference unavailable for DualProbe gate";
        prog->npu_plan.reset();
        prog->mode = BackendMode::CpuMil;
        fprintf(stderr, "[x1e-aned] gate REJECT_NO_CPUREF hash=%s (%s)\n",
                prog->model_hash.c_str(), prog->url_str.c_str());
    }
}

/* Espresso segment key ({"isegment":N,"inputs":{name:{shape}},"outputs":{name:{shape}}}); empty if absent. */
static x1e_ane::EspressoSegmentSpec parse_espresso_segment_key(id model, std::string *keyOut) {
    x1e_ane::EspressoSegmentSpec seg;
    SEL ks = sel_registerName("key");
    if (!model || ![model respondsToSelector:ks]) return seg;
    NSString *key = ((id(*)(id, SEL))objc_msgSend)(model, ks);
    if (![key isKindOfClass:[NSString class]] || key.length == 0 || ![key hasPrefix:@"{"]) return seg;
    NSDictionary *d = [NSJSONSerialization JSONObjectWithData:[key dataUsingEncoding:NSUTF8StringEncoding]
                                                      options:0 error:nil];
    if (![d isKindOfClass:[NSDictionary class]]) return seg;
    NSDictionary *ins = d[@"inputs"], *outs = d[@"outputs"];
    if (![ins isKindOfClass:[NSDictionary class]] || ![outs isKindOfClass:[NSDictionary class]]) return seg;
    if ([d[@"isegment"] isKindOfClass:[NSNumber class]]) seg.segment = [d[@"isegment"] intValue];
    /* Sort for a stable symbol order; Espresso maps by name, not position. */
    for (NSString *n in [[ins allKeys] sortedArrayUsingSelector:@selector(compare:)]) seg.inputs.push_back([n UTF8String]);
    for (NSString *n in [[outs allKeys] sortedArrayUsingSelector:@selector(compare:)]) seg.outputs.push_back([n UTF8String]);
    if (keyOut) *keyOut = [key UTF8String];
    return seg;
}

static std::shared_ptr<DaemonProgram> compile_for_model(id model, id sandboxExt, bool prepareDsp, bool recordStats) {
    auto prog = std::make_shared<DaemonProgram>();
    int64_t extHandle = -1;
    if ([sandboxExt isKindOfClass:[NSString class]] && [sandboxExt length] > 0) {
        extHandle = sandbox_extension_consume([sandboxExt UTF8String]);
    }

    NSURL *url = extract_model_url(model);
    NSURL *milUrl = nil;
    prog->url_str = (url && url.path) ? [url.path UTF8String] : "";
    /* Try compiling NPU MIL plan directly first to avoid eager 22-proc FP32 CPU AST allocation. */
    prog->npu_plan = compile_npu_mil_for_model(model, &milUrl);
    if (prog->npu_plan && prog->npu_plan->supported) {
        NSURL *uCompile = milUrl ? milUrl : url;
        if (uCompile && uCompile.path) prog->url_str = [uCompile.path UTF8String];
        prog->model_hash = x1e_ane::compute_plan_cache_id(*prog->npu_plan);
        select_mode_from_gate(prog, prepareDsp);
    } else if ((prog->cpu_plan = load_cpu_mil_for_model(model, &milUrl)) && prog->cpu_plan->valid) {
        NSURL *uCompile = milUrl ? milUrl : url;
        if (uCompile && uCompile.path) prog->url_str = [uCompile.path UTF8String];
        prog->model_hash = compute_url_mil_hash(uCompile, "mil_");
        select_mode_from_gate(prog, prepareDsp);
    } else {
        /* Try Espresso CPU backend for .espresso.net models */
        std::shared_ptr<x1e_ane::EspressoCpuPlan> ep;
        NSURL *espUrl = nil;
        std::string segKey;
        const x1e_ane::EspressoSegmentSpec seg = parse_espresso_segment_key(model, &segKey);
        const x1e_ane::EspressoSegmentSpec *segp = seg.empty() ? nullptr : &seg;
        if (url) {
            ep = x1e_ane::compile_espresso_cpu_from_url(url, segp);
            if (ep && ep->ready) espUrl = url;
        }
        if (!ep || !ep->ready) {
            SEL s2 = sel_registerName("sourceURL");
            if (model && [model respondsToSelector:s2]) {
                NSURL *su = ((id(*)(id, SEL))objc_msgSend)(model, s2);
                if (su && (!url || ![su isEqual:url])) {
                    auto ep2 = x1e_ane::compile_espresso_cpu_from_url(su, segp);
                    if (ep2 && ep2->ready) {
                        ep = ep2;
                        espUrl = su;
                    }
                }
            }
        }
        if (ep && ep->ready) {
            prog->mode = BackendMode::EspressoCpu;
            prog->esp_plan = ep;
            if (espUrl && espUrl.path) prog->url_str = [espUrl.path UTF8String];
            else prog->url_str = ep->orig_net_path;
            const std::string hkey = segKey.empty() ? ep->orig_net_path : (ep->orig_net_path + "|" + segKey);
            prog->model_hash = "esp_" + fnv1a_hex(hkey.data(), hkey.size());
            std::shared_ptr<x1e_ane::CompiledModelPlan> npuPlan;
            std::shared_ptr<x1e_ane::EspressoDynamicPlan> espDyn;
            std::string npuErr;
            if (x1e_ane::compile_espresso_npu_from_plan(ep, npuPlan, espDyn, npuErr) && npuPlan && npuPlan->supported) {
                if (espDyn && espDyn->content_hash != 0u) {
                    const std::string ckey = hkey + "|ch=" + std::to_string(espDyn->content_hash);
                    prog->model_hash = "esp_" + fnv1a_hex(ckey.data(), ckey.size());
                }
                prog->npu_plan = npuPlan;
                prog->esp_dyn = espDyn;
                select_mode_from_gate(prog, prepareDsp);
                fprintf(stderr, "[x1e-aned] espresso NPU compiled [%s] hash=%s dyn=%d procs=%zu\n",
                        backend_mode_name(prog->mode), prog->model_hash.c_str(),
                        (espDyn && espDyn->has_dynamic_width) ? 1 : 0, npuPlan->procs.size());
            } else if (daemon_verbose_log() && !npuErr.empty()) {
                fprintf(stderr, "[x1e-aned] espresso NPU skip -> EspressoCpu hash=%s reason=%s\n",
                        prog->model_hash.c_str(), npuErr.c_str());
            }
            if (segp) {
                fprintf(stderr, "[x1e-aned] espresso segment in=%zu out=%zu key=%s\n",
                        ep->inputs.size(), ep->outputs.size(), segKey.c_str());
            }
        } else {
            if (ep && !ep->fail_reason.empty()) prog->fail_reason = ep->fail_reason;
            else if (prog->cpu_plan && !prog->cpu_plan->fail_reason.empty()) prog->fail_reason = prog->cpu_plan->fail_reason;
            else prog->fail_reason = "no runnable MIL or Espresso model found";
        }
    }

    if (recordStats) {
        if (prog->mode == BackendMode::NpuOnly || prog->mode == BackendMode::DualProbe) {
            x1e_ane::record_bridge_stats(1u, 0u, nullptr, 0u, 0u, 0u);
        } else if (prog->mode == BackendMode::CpuMil || prog->mode == BackendMode::EspressoCpu) {
            x1e_ane::record_bridge_stats(0u, 1u,
                (prog->mode == BackendMode::EspressoCpu) ? "cpu-espresso" : "cpu-mil-fallback",
                0u, 0u, 0u);
        } else {
            x1e_ane::record_bridge_stats(0u, 1u, prog->fail_reason.c_str(), 0u, 0u, 0u);
        }
    }

    if (extHandle >= 0) {
        sandbox_extension_release(extHandle);
    }
    return prog;
}

} // namespace

static const void *kX1EConnIdKey = &kX1EConnIdKey;

static void release_handles_for_connection(uint64_t connId) {
    if (connId == 0ULL) return;
    std::vector<std::shared_ptr<DaemonProgram>> dropped;
    {
        std::lock_guard<std::mutex> lk(g_programs().mu);
        auto it = g_programs().connToHandles.find(connId);
        if (it == g_programs().connToHandles.end()) return;
        for (uint64_t h : it->second) {
            g_programs().handleToConn.erase(h);
            auto pit = g_programs().map.find(h);
            if (pit != g_programs().map.end()) {
                dropped.push_back(std::move(pit->second));
                g_programs().map.erase(pit);
            }
        }
        g_programs().connToHandles.erase(it);
    }
    for (auto &prog : dropped) {
        if (prog && prog->npu_plan && !prog->npu_resident) {
            auto &st = x1e_ane::g_state();
            std::lock_guard<std::mutex> lk(st.mu);
            st.release_plan_bufs(*prog->npu_plan);
        }
    }
    if (!dropped.empty()) {
        malloc_zone_pressure_relief(nullptr, 0);
    }
}

static void purge_all_malloc_zones() {
    malloc_zone_pressure_relief(nullptr, 0);
    vm_address_t *zones = nullptr;
    unsigned int count = 0u;
    if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &count) == KERN_SUCCESS && zones) {
        for (unsigned int i = 0u; i < count; ++i) {
            if (zones[i]) malloc_zone_pressure_relief(reinterpret_cast<malloc_zone_t *>(zones[i]), 0);
        }
    }
}

static uint64_t current_connection_id() {
    NSXPCConnection *conn = [NSXPCConnection currentConnection];
    if (!conn) return 0ULL;
    NSNumber *num = objc_getAssociatedObject(conn, kX1EConnIdKey);
    return num ? [num unsignedLongLongValue] : 0ULL;
}

static void write_memstats_snapshot(const char *tag) {
    struct rusage_info_v4 ri{};
    uint64_t rss = 0u, phys = 0u, peak = 0u;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0) {
        rss = ri.ri_resident_size;
        phys = ri.ri_phys_footprint;
        peak = ri.ri_lifetime_max_phys_footprint;
    }
    int fds = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, nullptr, 0);
    int fd_cnt = (fds >= 0) ? (fds / (int)sizeof(struct proc_fdinfo)) : -1;

    size_t active_progs = 0u, active_conns = 0u;
    {
        std::lock_guard<std::mutex> lk(g_programs().mu);
        active_progs = g_programs().map.size();
        active_conns = g_programs().connToHandles.size();
    }
    size_t cache_cnt = 0u, npu_prep_cnt = 0u, npu_tmpl_cnt = 0u, cpu_cnt = 0u, esp_cnt = 0u, esp_sub_cnt = 0u;
    uint64_t npu_wt_bytes = 0u;
    {
        std::lock_guard<std::mutex> lk(g_cache().mu);
        cache_cnt = g_cache().byId.size();
        for (const auto &kv : g_cache().byId) {
            const auto &e = kv.second;
            if (e.npu_prepared) {
                ++npu_prep_cnt;
                npu_wt_bytes += e.npu_prepared->total_wt_bytes;
            }
            if (e.npu_tmpl) ++npu_tmpl_cnt;
            if (e.cpu_plan) ++cpu_cnt;
            if (e.esp_plan) {
                ++esp_cnt;
                esp_sub_cnt += e.esp_plan->active_subplan_count();
            }
        }
    }
    FILE *fp = fopen("/var/run/x1e-aned.memstats.tmp", "w");
    if (fp) {
        fprintf(fp,
                "tag=%s\npid=%d\nrss_mib=%.2f\nphys_mib=%.2f\npeak_mib=%.2f\nfd_count=%d\n"
                "active_progs=%zu\nactive_conns=%zu\ncache_entries=%zu\n"
                "npu_prepared=%zu\nnpu_tmpl=%zu\nnpu_wt_mib=%.2f\n"
                "cpu_plans=%zu\nesp_plans=%zu\nesp_subplans=%zu\nreclaim_evictions=%llu\n",
                tag ? tag : "snap", getpid(),
                rss / 1048576.0, phys / 1048576.0, peak / 1048576.0, fd_cnt,
                active_progs, active_conns, cache_cnt,
                npu_prep_cnt, npu_tmpl_cnt, npu_wt_bytes / 1048576.0,
                cpu_cnt, esp_cnt, esp_sub_cnt,
                (unsigned long long)g_reclaimEvictions.load(std::memory_order_relaxed));
        fclose(fp);
        rename("/var/run/x1e-aned.memstats.tmp", "/var/run/x1e-aned.memstats");
    }
}

static void memory_reaper_loop() {
    while (!g_stopTunnel.load(std::memory_order_relaxed)) {
        sleep(3);
        if (g_stopTunnel.load(std::memory_order_relaxed)) break;

        const uint64_t now = steady_now_ms();
        const uint64_t lastAct = g_lastActivityMs.load(std::memory_order_relaxed);
        const bool daemonIdle = (lastAct > 0u && now > lastAct && (now - lastAct) >= 15000ULL);

        std::unordered_set<std::string> activeCids;
        {
            std::lock_guard<std::mutex> lk(g_programs().mu);
            for (const auto &kv : g_programs().map) {
                if (kv.second && !kv.second->cache_id.empty()) {
                    activeCids.insert(kv.second->cache_id);
                }
            }
        }

        std::vector<std::shared_ptr<x1e_ane::EspressoCpuPlan>> espsToEvict;
        std::vector<std::shared_ptr<x1e_ane::CompiledModelPlan>> npusToRelease;
        bool didFree = false;

        std::unique_lock<std::shared_mutex> evalUlk;
        bool safeIdleReclaim = false;
        if (daemonIdle && g_inflightEvals.load(std::memory_order_acquire) == 0u) {
            evalUlk = std::unique_lock<std::shared_mutex>(g_evalSharedMu(), std::try_to_lock);
            if (evalUlk.owns_lock()) {
                const uint64_t now2 = steady_now_ms();
                const uint64_t la2 = g_lastActivityMs.load(std::memory_order_acquire);
                safeIdleReclaim = (g_inflightEvals.load(std::memory_order_acquire) == 0u &&
                                   la2 > 0u && now2 > la2 && (now2 - la2) >= 15000ULL);
            }
        }

        if (safeIdleReclaim && (now - lastAct) >= 120000ULL) {
            std::lock_guard<std::mutex> lk(g_programs().mu);
            for (auto &kv : g_programs().map) {
                auto &prog = kv.second;
                if (!prog) continue;
                if (prog->cpu_plan) {
                    prog->cpu_plan.reset();
                    didFree = true;
                }
                if (prog->npu_plan && prog->npu_plan->npu_ready) {
                    npusToRelease.push_back(prog->npu_plan);
                    prog->npu_resident = false;
                    didFree = true;
                }
                if (prog->esp_plan && prog->esp_plan->active_subplan_count() > 0u) {
                    espsToEvict.push_back(prog->esp_plan);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lk(g_cache().mu);
            std::vector<std::pair<uint64_t, std::string>> lruCandidates;
            for (auto &kv : g_cache().byId) {
                const std::string &cid = kv.first;
                CacheEntry &e = kv.second;
                const bool inUse = (activeCids.count(cid) > 0);
                const uint64_t ageMs = (now > e.last_used_ms) ? (now - e.last_used_ms) : 0ULL;
                if ((ageMs >= 12000ULL || safeIdleReclaim) && e.esp_plan && e.esp_plan->active_subplan_count() > 0u) {
                    espsToEvict.push_back(e.esp_plan);
                }
                if ((!inUse && ageMs >= 120000ULL) || (safeIdleReclaim && ageMs >= 120000ULL)) {
                    if (e.cpu_plan) {
                        e.cpu_plan.reset();
                        didFree = true;
                    }
                }
                if ((daemonIdle && safeIdleReclaim && ageMs >= 12000ULL) ||
                    (!inUse && daemonIdle && ageMs >= 15000ULL)) {
                    if (e.npu_prepared) {
                        npusToRelease.push_back(e.npu_prepared);
                        e.npu_prepared.reset();
                        didFree = true;
                    }
                    if (e.esp_dyn_prepared) {
                        e.esp_dyn_prepared.reset();
                        didFree = true;
                    }
                }
                if (!inUse) {
                    lruCandidates.emplace_back(e.last_used_ms, cid);
                }
            }
            if (g_cache().byId.size() > CacheRegistry::kMaxCacheEntries && !lruCandidates.empty()) {
                std::sort(lruCandidates.begin(), lruCandidates.end());
                size_t toDrop = g_cache().byId.size() - CacheRegistry::kMaxCacheEntries;
                for (size_t i = 0; i < lruCandidates.size() && toDrop > 0; ++i) {
                    const std::string &dcid = lruCandidates[i].second;
                    auto it = g_cache().byId.find(dcid);
                    if (it != g_cache().byId.end()) {
                        if (it->second.npu_prepared) npusToRelease.push_back(it->second.npu_prepared);
                        if (!it->second.url_str.empty()) {
                            g_cache().byUrlSeg.erase(it->second.url_str + "|" + it->second.seg_key);
                        }
                        g_cache().byId.erase(it);
                        --toDrop;
                        didFree = true;
                    }
                }
            }
        }

        for (auto &ep : espsToEvict) {
            ep->evict_idle_plans();
            didFree = true;
        }
        espsToEvict.clear();
        if (daemonIdle) {
            size_t totalSubplans = 0u;
            {
                std::lock_guard<std::mutex> lk(g_cache().mu);
                for (const auto &kv : g_cache().byId) {
                    if (kv.second.esp_plan) totalSubplans += kv.second.esp_plan->active_subplan_count();
                }
            }
            if (totalSubplans == 0u) {
                if (x1e_ane::g_espresso_cpu_api().reclaim_idle_context()) {
                    didFree = true;
                }
            }
        }
        if (!npusToRelease.empty()) {
            auto &st = x1e_ane::g_state();
            std::lock_guard<std::mutex> lk(st.mu);
            for (auto &np : npusToRelease) {
                st.release_plan_bufs(*np);
            }
        }
        npusToRelease.clear();
        if (didFree) {
            g_reclaimEvictions.fetch_add(1u, std::memory_order_relaxed);
            purge_all_malloc_zones();
        } else if (daemonIdle && safeIdleReclaim) {
            purge_all_malloc_zones();
        }
        write_memstats_snapshot(didFree ? "reclaimed" : "tick");
    }
}

@interface X1EAneDaemonServer : NSObject <NSXPCListenerDelegate>
@property(nonatomic, strong) NSXPCInterface *pubIface;
@property(nonatomic, strong) NSXPCInterface *privIface;
@property(nonatomic, strong) NSXPCListener *pubListener;
@property(nonatomic, strong) NSXPCListener *privListener;
@property(nonatomic, strong) NSXPCListener *userListener;
@end

@implementation X1EAneDaemonServer

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)newConnection {
    if (access(kDisableFlagPath, F_OK) == 0) {
        return NO;
    }
    const uint64_t connId = g_programs().nextConnId.fetch_add(1u, std::memory_order_relaxed);
    objc_setAssociatedObject(newConnection, kX1EConnIdKey, @(connId), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    newConnection.invalidationHandler = ^{
        release_handles_for_connection(connId);
    };
    newConnection.interruptionHandler = ^{
        release_handles_for_connection(connId);
    };
    NSXPCInterface *iface = (listener == self.privListener && self.privIface) ? self.privIface : self.pubIface;
    if (iface) newConnection.exportedInterface = iface;
    newConnection.exportedObject = self;
    [newConnection resume];
    return YES;
}

static bool program_is_ready(const std::shared_ptr<DaemonProgram> &prog) {
    if (!prog) return false;
    const bool hasCpu = (prog->cpu_plan && prog->cpu_plan->valid) ||
                        (prog->esp_plan && prog->esp_plan->ready);
    const bool hasNpu = (prog->npu_plan && prog->npu_plan->supported);
    const bool canLazyCpu = hasNpu && !prog->url_str.empty();
    switch (prog->mode) {
        case BackendMode::EspressoCpu:
            return prog->esp_plan && prog->esp_plan->ready;
        case BackendMode::CpuMil:
            return (prog->cpu_plan && prog->cpu_plan->valid) || canLazyCpu;
        case BackendMode::DualProbe:
            return (hasCpu || canLazyCpu) && hasNpu;
        case BackendMode::NpuOnly:
            return hasNpu;
    }
    return false;
}

static void program_io_counts(const DaemonProgram &prog, uint32_t &nIn, uint32_t &nOut) {
    if (prog.esp_plan && prog.esp_plan->ready) {
        nIn = (uint32_t)prog.esp_plan->inputs.size();
        nOut = (uint32_t)prog.esp_plan->outputs.size();
    } else if (prog.npu_plan && prog.npu_plan->supported && prog.npu_plan->procs.empty()) {
        nIn = (uint32_t)prog.npu_plan->inputs.size();
        nOut = (uint32_t)prog.npu_plan->outputs.size();
    } else if (cpu_plan_is_complete(prog.cpu_plan)) {
        nIn = (uint32_t)prog.cpu_plan->procs[0].inputs.size();
        nOut = (uint32_t)prog.cpu_plan->procs[0].return_names.size();
    } else if (prog.npu_plan && prog.npu_plan->supported && !prog.npu_plan->procs.empty()) {
        nIn = (uint32_t)prog.npu_plan->procs[0].inputs.size();
        nOut = (uint32_t)prog.npu_plan->procs[0].outputs.size();
    } else if (prog.cpu_plan && prog.cpu_plan->valid && !prog.cpu_plan->procs.empty()) {
        nIn = (uint32_t)prog.cpu_plan->procs[0].inputs.size();
        nOut = (uint32_t)prog.cpu_plan->procs[0].return_names.size();
    } else {
        nIn = 0u;
        nOut = 0u;
    }
}

- (void)compileModel:(id)model
    sandboxExtension:(id)sandboxExtension
             options:(id)options
                 qos:(unsigned int)qos
           withReply:(void (^)(BOOL, NSDictionary *, NSString *, NSError *))reply {
    (void)options;
    (void)qos;
    auto prog = compile_for_model(model, sandboxExtension, false, true);
    if (!program_is_ready(prog)) {
        NSURL *u = extract_model_url(model);
        fprintf(stderr, "[x1e-aned] compileModel failed (%s): %s\n",
                u && u.path ? [u.path UTF8String] : "(nil)", prog->fail_reason.c_str());
        if (reply) reply(NO, nil, nil,
                         make_reject_err_for_reason(prog->fail_reason, @"compileModel:options:qos:error:"));
        return;
    }
    std::string segKey;
    (void)parse_espresso_segment_key(model, &segKey);
    std::string cidStr = resolve_or_create_cache_id(model, *prog);
    store_cached_program(cidStr, segKey, prog);
    NSDictionary *attrs = build_model_attributes(model, *prog);
    NSString *cid = [NSString stringWithUTF8String:cidStr.c_str()];
    if (daemon_verbose_log()) {
        NSURL *u = extract_model_url(model);
        uint32_t nIn = 0, nOut = 0;
        program_io_counts(*prog, nIn, nOut);
        fprintf(stderr, "[x1e-aned] compileModel OK [%s]: hash=%s cid=%s in=%u out=%u %s\n",
                backend_mode_name(prog->mode), prog->model_hash.c_str(), cidStr.c_str(),
                nIn, nOut, u && u.path ? [u.path UTF8String] : "(nil)");
    }
    if (reply) reply(YES, attrs, cid, nil);
}

- (void)handleLoadModel:(id)model
       sandboxExtension:(id)sandboxExtension
                options:(id)options
                    qos:(unsigned int)qos
              withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                                  uint32_t, uint32_t, NSString *, NSError *))reply {
    (void)options;
    (void)qos;
    const auto loadT0 = std::chrono::steady_clock::now();
    g_lastActivityMs.store(steady_now_ms(), std::memory_order_relaxed);
    NSString *existingCid = extract_existing_cache_id(model);
    std::string segKey;
    (void)parse_espresso_segment_key(model, &segKey);
    NSURL *reqUrl = extract_model_url(model);
    std::shared_ptr<DaemonProgram> prog;
    std::string cidStr;
    if (existingCid && existingCid.length > 0) {
        cidStr = [existingCid UTF8String];
    } else if (reqUrl && reqUrl.path) {
        cidStr = lookup_cid_by_url_seg([reqUrl.path UTF8String], segKey);
    }
    if (!cidStr.empty()) {
        prog = lookup_cached_program(cidStr);
        if (prog) {
            if ((!prog->cpu_plan || !prog->cpu_plan->valid) &&
                (!prog->esp_plan || !prog->esp_plan->ready) &&
                (!prog->npu_plan || !prog->npu_plan->supported) &&
                prog->mode != BackendMode::EspressoCpu) {
                int64_t extHandle = -1;
                if ([sandboxExtension isKindOfClass:[NSString class]] && [sandboxExtension length] > 0) {
                    extHandle = sandbox_extension_consume([sandboxExtension UTF8String]);
                }
                auto cp = load_cpu_mil_for_model(model);
                if ((!cp || !cp->valid) && !prog->url_str.empty()) {
                    NSURL *pu = [NSURL fileURLWithPath:[NSString stringWithUTF8String:prog->url_str.c_str()]];
                    cp = x1e_ane::compile_cpu_mil_from_url(pu);
                }
                if (cp && cp->valid) prog->cpu_plan = cp;
                if (extHandle >= 0) sandbox_extension_release(extHandle);
            }
            if (prog->mode != BackendMode::EspressoCpu) {
                select_mode_from_gate(prog, true);
            }
            if (prog->npu_plan && prog->npu_plan->supported && prog->npu_plan->npu_ready && !prog->npu_resident) {
                std::lock_guard<std::mutex> lk(g_cache().mu);
                auto &ent = g_cache().byId[cidStr];
                if (!ent.npu_prepared) {
                    ent.npu_prepared = prog->npu_plan;
                    ent.esp_dyn_prepared = prog->esp_dyn;
                } else {
                    prog->npu_plan = ent.npu_prepared;
                    if (ent.esp_dyn_prepared) prog->esp_dyn = ent.esp_dyn_prepared;
                }
                prog->npu_resident = true;
            }
            if (program_is_ready(prog)) {
                if (prog->mode == BackendMode::NpuOnly || prog->mode == BackendMode::DualProbe) {
                    x1e_ane::record_bridge_stats(1u, 0u, nullptr, 0u, 0u, 0u);
                } else {
                    x1e_ane::record_bridge_stats(0u, 1u,
                        (prog->mode == BackendMode::EspressoCpu) ? "cpu-espresso" : "cpu-mil-fallback",
                        0u, 0u, 0u);
                }
            }
        }
    }
    if (!prog || !program_is_ready(prog)) {
        prog = compile_for_model(model, sandboxExtension, true, true);
        if (program_is_ready(prog)) {
            cidStr = resolve_or_create_cache_id(model, *prog);
            store_cached_program(cidStr, segKey, prog);
        }
    }
    if (!program_is_ready(prog)) {
        NSURL *u = extract_model_url(model);
        fprintf(stderr, "[x1e-aned] loadModel failed (cid=%s url=%s): %s\n",
                existingCid ? [existingCid UTF8String] : "(nil)",
                u && u.path ? [u.path UTF8String] : "(nil)",
                prog->fail_reason.c_str());
        NSError *err = make_reject_err_for_reason(prog->fail_reason, @"loadModel:options:qos:error:");
        if (reply) reply(NO, nil, 0ULL, 0ULL, 0, 0u, 0u, nil, err);
        return;
    }

    uint64_t seq = g_programs().nextSeq.fetch_add(1u);
    uint64_t progHandle = 0x5831450000000000ULL | seq;
    uint64_t ibufHandle = 0x5831458000000000ULL | seq;
    uint32_t nIn = 0u, nOut = 0u;
    program_io_counts(*prog, nIn, nOut);
    NSDictionary *attrs = build_model_attributes(model, *prog);
    NSString *cid = cidStr.empty() ? extract_cache_id(model, progHandle)
                                   : [NSString stringWithUTF8String:cidStr.c_str()];

    const uint64_t connId = current_connection_id();
    {
        std::lock_guard<std::mutex> lk(g_programs().mu);
        g_programs().map[progHandle] = prog;
        if (connId != 0ULL) {
            g_programs().handleToConn[progHandle] = connId;
            g_programs().connToHandles[connId].push_back(progHandle);
        }
    }

    if (daemon_verbose_log() || prog->mode == BackendMode::EspressoCpu) {
        const auto loadT1 = std::chrono::steady_clock::now();
        const double t1ms = std::chrono::duration<double, std::milli>(loadT1.time_since_epoch()).count();
        const double dms = std::chrono::duration<double, std::milli>(loadT1 - loadT0).count();
        NSURL *u = extract_model_url(model);
        fprintf(stderr, "[x1e-aned] loadModel OK [%s] t=%.1f ms=%.2f resident=%d: handle=0x%llx hash=%s in=%u out=%u url=%s\n",
                backend_mode_name(prog->mode), t1ms, dms, prog->npu_resident ? 1 : 0,
                (unsigned long long)progHandle, prog->model_hash.c_str(),
                nIn, nOut, u && u.path ? [u.path UTF8String] : "(nil)");
    }
    if (reply) reply(YES, attrs, progHandle, ibufHandle, (int8_t)4, nIn, nOut, cid, nil);
}

- (void)loadModel:(id)model
 sandboxExtension:(id)sandboxExtension
          options:(id)options
              qos:(unsigned int)qos
        withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                            uint32_t, uint32_t, NSString *, NSError *))reply {
    [self handleLoadModel:model sandboxExtension:sandboxExtension options:options qos:qos withReply:reply];
}

- (void)loadModelNewInstance:(id)model
                     options:(id)options
             modelInstParams:(id)modelInstParams
                         qos:(unsigned int)qos
                   withReply:(void (^)(BOOL, NSDictionary *, uint64_t, uint64_t, int8_t,
                                       uint32_t, uint32_t, NSString *, NSError *))reply {
    (void)modelInstParams;
    [self handleLoadModel:model sandboxExtension:nil options:options qos:qos withReply:reply];
}

- (void)unloadModel:(id)model
            options:(id)options
                qos:(unsigned int)qos
          withReply:(void (^)(BOOL, NSError *))reply {
    (void)options;
    (void)qos;
    uint64_t h = extract_program_handle(model);
    if (h != 0ULL) {
        std::shared_ptr<DaemonProgram> prog;
        {
            std::lock_guard<std::mutex> lk(g_programs().mu);
            auto it = g_programs().map.find(h);
            if (it != g_programs().map.end()) {
                prog = it->second;
                g_programs().map.erase(it);
            }
            auto cit = g_programs().handleToConn.find(h);
            if (cit != g_programs().handleToConn.end()) {
                auto &vec = g_programs().connToHandles[cit->second];
                vec.erase(std::remove(vec.begin(), vec.end(), h), vec.end());
                if (vec.empty()) g_programs().connToHandles.erase(cit->second);
                g_programs().handleToConn.erase(cit);
            }
        }
        if (prog && prog->npu_plan && !prog->npu_resident) {
            auto &st = x1e_ane::g_state();
            std::lock_guard<std::mutex> lk(st.mu);
            st.release_plan_bufs(*prog->npu_plan);
        }
        if (daemon_verbose_log()) {
            const double t1ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            fprintf(stderr, "[x1e-aned] unloadModel t=%.1f handle=0x%llx resident=%d\n",
                    t1ms, (unsigned long long)h, (prog && prog->npu_resident) ? 1 : 0);
        }
    }
    if (reply) reply(YES, nil);
}

- (void)compiledModelExistsFor:(id)model withReply:(void (^)(BOOL, NSString *, NSError *))reply {
    NSString *existingCid = extract_existing_cache_id(model);
    if (existingCid && existingCid.length > 0) {
        std::string cidStr = [existingCid UTF8String];
        if (cache_exists_for_id(cidStr)) {
            if (reply) reply(YES, existingCid, nil);
            return;
        }
    }
    if (reply) reply(NO, nil, nil);
}

- (void)compiledModelExistsMatchingHash:(NSString *)hash withReply:(void (^)(BOOL, NSError *))reply {
    BOOL ok = (hash && hash.length > 0 && cache_exists_for_id([hash UTF8String])) ? YES : NO;
    if (reply) reply(ok, nil);
}

- (void)compiledModelExistsInCacheFor:(NSString *)hash
                limitToCurrentProcess:(BOOL)limit
                            withReply:(void (^)(BOOL, NSError *))reply {
    (void)limit;
    BOOL ok = (hash && hash.length > 0 && cache_exists_for_id([hash UTF8String])) ? YES : NO;
    if (reply) reply(ok, nil);
}

- (void)purgeCompiledModel:(id)model withReply:(void (^)(BOOL, NSError *))reply {
    NSString *cid = extract_existing_cache_id(model);
    if (cid && cid.length > 0) remove_cached_id([cid UTF8String]);
    if (reply) reply(YES, nil);
}

- (void)purgeCompiledModelMatchingHash:(NSString *)hash withReply:(void (^)(BOOL, NSError *))reply {
    if (hash && hash.length > 0) remove_cached_id([hash UTF8String]);
    if (reply) reply(YES, nil);
}

- (void)updatePurgeabilityLevelForModelTrackedByHash:(NSString *)hash
                                                  to:(NSNumber *)level
                                           withReply:(void (^)(BOOL, NSError *))reply {
    (void)hash;
    (void)level;
    if (reply) reply(YES, nil);
}

- (void)updateCachedModelLocationForModelTrackedByHash:(NSString *)hash
                                            toAppGroup:(NSString *)appGroup
                                             withReply:(void (^)(BOOL, NSError *))reply {
    (void)hash;
    (void)appGroup;
    if (reply) reply(YES, nil);
}

- (void)updateSourcePathForModelTrackedByHash:(NSString *)hash
                                           to:(NSString *)path
                                    withReply:(void (^)(BOOL, NSError *))reply {
    (void)hash;
    (void)path;
    if (reply) reply(YES, nil);
}

- (void)prepareChainingWithModel:(id)model
                         options:(id)options
                     chainingReq:(id)chainingReq
                             qos:(unsigned int)qos
                       withReply:(void (^)(BOOL, NSError *))reply {
    (void)model;
    (void)options;
    (void)chainingReq;
    (void)qos;
    if (reply) reply(NO, make_ane_err(25, @"prepareChainingWithModel:options:chainingReq:qos:withReply:", @"Chaining unsupported"));
}

- (void)echo:(NSString *)msg withReply:(void (^)(BOOL, NSError *))reply {
    (void)msg;
    auto &st = x1e_ane::g_state();
    std::lock_guard<std::mutex> lk(st.mu);
    BOOL ok = st.ensure_dsp() ? YES : NO;
    if (reply) reply(ok, ok ? nil : make_ane_err(6, @"echo:withReply:", @"CDSP session unavailable"));
}

- (void)reportTelemetryToPPS:(NSString *)tag playload:(id)payload {
    (void)tag;
    (void)payload;
}

- (void)beginRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply {
    if (reply) reply(YES, nil);
}

- (void)endRealTimeTaskWithReply:(void (^)(BOOL, NSError *))reply {
    if (reply) reply(YES, nil);
}

@end

/* ==================== ANEDriver / H11ANEIn IOKit Tunnel Worker ==================== */

static void handle_ane_send_request(const X1ECdspAneReq &req, X1ECdspAneResp &resp) {
    /*
     * ANEProgramRequestArgs (3152 B) layout verified on macOS 27.3 (553d):
     *   +0x000 (u64) programHandle
     *   +0x008 (u64) transactionHandle
     *   +0x010 (u32) requestType
     *   +0x014 (u32) qos
     *   +0x01c (u32) procedureIndex
     *   +0x020 (u32) numInputs
     *   +0x024 (u32[255]) surfaceIDs (inputs[0..numInputs-1], outputs[numInputs..numInputs+numOutputs-1])
     *   +0x420 (u32[255]) symbolIndices
     *   +0x81c (u32) numOutputs
     */
    const uint32_t dsz = (req.structInSz < X1E_ANE_MAX_STRUCT) ? req.structInSz : X1E_ANE_MAX_STRUCT;
    if (dsz < 0x820u) {
        resp.kr = kIOReturnBadArgument;
        return;
    }

    struct EvalActivityGuard {
        std::shared_lock<std::shared_mutex> slk;
        EvalActivityGuard() : slk(g_evalSharedMu()) {
            g_inflightEvals.fetch_add(1u, std::memory_order_acq_rel);
            g_lastActivityMs.store(steady_now_ms(), std::memory_order_relaxed);
        }
        ~EvalActivityGuard() {
            g_lastActivityMs.store(steady_now_ms(), std::memory_order_relaxed);
            g_inflightEvals.fetch_sub(1u, std::memory_order_acq_rel);
        }
    } evalGuard;

    const auto reqT0 = std::chrono::steady_clock::now();
    const char *reqMode = "?";
    uint32_t reqProc = 0u;
    uint64_t progHandle = 0ULL;
    uint64_t transHandle = 0ULL;
    memcpy(&progHandle, req.structIn + 0x000, 8u);
    memcpy(&transHandle, req.structIn + 0x008, 8u);

    uint32_t numInputs = 0u;
    uint32_t numOutputs = 0u;
    memcpy(&numInputs, req.structIn + 0x020, 4u);
    memcpy(&numOutputs, req.structIn + 0x81c, 4u);

    bool ok = false;
    const char *errMsg = nullptr;
    uint64_t copyBytes = 0ULL;

    if (numInputs > 0u && numOutputs > 0u && numInputs + numOutputs <= 255u) {
        std::shared_ptr<DaemonProgram> prog;
        {
            std::lock_guard<std::mutex> lk(g_programs().mu);
            auto it = g_programs().map.find(progHandle);
            if (it != g_programs().map.end()) prog = it->second;
        }
        if (prog) {
            touch_cache_entry(prog->cache_id);
            uint32_t procIdx = 0u;
            memcpy(&procIdx, req.structIn + 0x01c, 4u);
            const uint32_t *surfIds = reinterpret_cast<const uint32_t *>(req.structIn + 0x024);
            const uint32_t *symIds = reinterpret_cast<const uint32_t *>(req.structIn + 0x420);

            uint32_t orderedInBuf[16] = {};
            uint32_t orderedOutBuf[16] = {};
            std::vector<uint32_t> orderedInVec, orderedOutVec;
            uint32_t *orderedIn = orderedInBuf;
            uint32_t *orderedOut = orderedOutBuf;
            if (numInputs > 16u) { orderedInVec.assign(numInputs, 0u); orderedIn = orderedInVec.data(); }
            if (numOutputs > 16u) { orderedOutVec.assign(numOutputs, 0u); orderedOut = orderedOutVec.data(); }
            for (uint32_t i = 0u; i < numInputs; ++i) {
                uint32_t idx = symIds[i];
                uint32_t slot = (idx < numInputs && orderedIn[idx] == 0u) ? idx : i;
                orderedIn[slot] = surfIds[i];
            }
            for (uint32_t j = 0u; j < numOutputs; ++j) {
                uint32_t idx = symIds[numInputs + j];
                uint32_t slot = (idx < numOutputs && orderedOut[idx] == 0u) ? idx : j;
                orderedOut[slot] = surfIds[numInputs + j];
            }

            const bool isEsp = (prog->esp_plan && prog->esp_plan->ready && (!prog->cpu_plan || !prog->cpu_plan->valid));
            const bool isMulti = !isEsp && is_multiproc_npu(*prog);
            const bool mappedNpu = isMulti && procIdx < prog->cpu_to_npu_proc.size() &&
                                   prog->cpu_to_npu_proc[procIdx] >= 0;
            reqMode = backend_mode_name(prog->mode);
            reqProc = procIdx;

            auto ensure_cpu_mil_proc = [&](uint32_t targetIdx, const std::string *targetName) -> bool {
                std::lock_guard<std::mutex> cmk(g_cpuPlanMutateMu());
                if (prog->cpu_plan && prog->cpu_plan->valid &&
                    targetIdx < prog->cpu_plan->procs.size() &&
                    prog->cpu_plan->procs[targetIdx].loaded) {
                    return true;
                }
                if (prog->url_str.empty()) return false;
                NSURL *u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:prog->url_str.c_str()]];
                bool okLoad = x1e_ane::ensure_cpu_mil_proc_loaded(u, prog->cpu_plan, targetIdx, targetName);
                if (okLoad && prog->cpu_plan && !prog->cache_id.empty()) {
                    std::lock_guard<std::mutex> lk(g_cache().mu);
                    auto cit = g_cache().byId.find(prog->cache_id);
                    if (cit != g_cache().byId.end() && !cit->second.cpu_plan) {
                        cit->second.cpu_plan = prog->cpu_plan;
                    }
                }
                return okLoad;
            };
            auto release_unused_cpu_mil_proc = [&](uint32_t targetIdx) {
                std::lock_guard<std::mutex> cmk(g_cpuPlanMutateMu());
                if (!prog->cpu_plan || targetIdx >= prog->cpu_plan->procs.size()) return;
                prog->cpu_plan->procs[targetIdx].release_resources();
                bool anyLoaded = false;
                for (const auto &p : prog->cpu_plan->procs) {
                    if (p.loaded) { anyLoaded = true; break; }
                }
                if (!anyLoaded) {
                    prog->cpu_plan.reset();
                }
                malloc_zone_pressure_relief(nullptr, 0);
            };

            if (prog->mode == BackendMode::EspressoCpu ||
                (isEsp && (!prog->npu_plan || !prog->npu_plan->supported))) {
                reqMode = "EspressoCpu";
                if (daemon_verbose_log()) {
                    fprintf(stderr, "[x1e-aned] req [%s] handle=0x%llx proc=%u in=%u out=%u\n",
                            reqMode, (unsigned long long)progHandle, procIdx, numInputs, numOutputs);
                }
                ok = x1e_ane::run_espresso_cpu_surface_ids(prog->esp_plan, orderedIn, numInputs,
                                                            orderedOut, numOutputs, &errMsg);
            } else if (!isEsp && ((!isMulti && (prog->mode == BackendMode::CpuMil || procIdx != 0u)) ||
                                  (isMulti && !mappedNpu))) {
                std::lock_guard<std::mutex> plk(prog->mu);
                reqMode = "CpuMil";
                if (daemon_verbose_log()) {
                    fprintf(stderr, "[x1e-aned] req [CpuMil] handle=0x%llx proc=%u in=%u out=%u\n",
                            (unsigned long long)progHandle, procIdx, numInputs, numOutputs);
                }
                uint32_t effProc = (!prog->cpu_plan && !prog->npu_plan) ? 0u : procIdx;
                if (prog->cpu_plan && effProc >= prog->cpu_plan->procs.size()) effProc = 0u;
                const std::string *targetName = (prog->npu_plan && effProc < prog->npu_plan->procs.size())
                    ? &prog->npu_plan->procs[effProc].name : nullptr;
                if (!ensure_cpu_mil_proc(effProc, targetName)) {
                    errMsg = "cpu mil lazy load failed";
                    ok = false;
                } else {
                    ok = x1e_ane::run_cpu_mil_surface_ids(prog->cpu_plan, effProc, orderedIn, numInputs,
                                                           orderedOut, numOutputs, nullptr, &errMsg);
                }
            } else {
                std::lock_guard<std::mutex> plk(prog->mu);
                const bool isDynEsp = isEsp && prog->esp_dyn && prog->esp_dyn->has_dynamic_width;
                uint32_t npuProcIdx = isMulti ? static_cast<uint32_t>(prog->cpu_to_npu_proc[procIdx]) : 0u;
                uint32_t detectedDynW = 0u;
                std::string gateKey = isMulti ? proc_gate_key(*prog, procIdx) : prog->model_hash;
                if (isDynEsp) {
                    bool ambigW = false;
                    detectedDynW = x1e_ane::detect_espresso_width_from_sid(
                        orderedIn[0], numOutputs > 0u ? orderedOut[0] : 0u, prog->esp_dyn, 192u, &ambigW);
                    if (ambigW) {
                        fprintf(stderr, "[x1e-aned] esp ambiguous layout proc=%u -> EspressoCpu hash=%s\n",
                                procIdx, prog->model_hash.c_str());
                        reqMode = "EspressoCpu";
                        ok = x1e_ane::run_espresso_cpu_surface_ids(prog->esp_plan, orderedIn, numInputs,
                                                                    orderedOut, numOutputs, &errMsg);
                        goto req_finish;
                    }
                    std::string derr;
                    int dpIdx = x1e_ane::ensure_espresso_proc_for_width(prog->esp_dyn, *prog->npu_plan, detectedDynW, derr);
                    if (dpIdx < 0) {
                        reqMode = "EspressoCpu";
                        ok = x1e_ane::run_espresso_cpu_surface_ids(prog->esp_plan, orderedIn, numInputs,
                                                                    orderedOut, numOutputs, &errMsg);
                        goto req_finish;
                    }
                    npuProcIdx = static_cast<uint32_t>(dpIdx);
                    gateKey = prog->model_hash + "#w" + std::to_string(detectedDynW);
                }
                const uint32_t cpuProcIdx = isMulti ? procIdx : 0u;
                const BackendMode cpuFallbackMode = isEsp ? BackendMode::EspressoCpu : BackendMode::CpuMil;
                BackendMode localDynMode = BackendMode::DualProbe;
                uint32_t localDynPass = 0u;
                BackendMode &activeMode = isDynEsp ? localDynMode : (isMulti ? prog->proc_modes[procIdx] : prog->mode);
                uint32_t &activePass = isDynEsp ? localDynPass : (isMulti ? prog->proc_pass_cnt[procIdx] : prog->probe_pass_cnt);

                const std::string curFp = isEsp ? current_espresso_runtime_fingerprint() : current_runtime_fingerprint();
                GateEntry latest = gate_lookup(gateKey, curFp);
                const bool cpuLoaded = isEsp
                    ? (prog->esp_plan && prog->esp_plan->ready)
                    : (prog->cpu_plan && prog->cpu_plan->valid && cpuProcIdx < prog->cpu_plan->procs.size() &&
                       prog->cpu_plan->procs[cpuProcIdx].loaded);
                const bool cpuValid = isEsp ? cpuLoaded : (cpuLoaded || !prog->url_str.empty());
                if (latest.state == GateDecision::DEMOTED_CPU && cpuValid) activeMode = cpuFallbackMode;
                else if (latest.state == GateDecision::PROMOTED_NPU &&
                         latest.pass_cnt >= kRequiredProbePasses &&
                         (!isEsp || latest.runtime_fp == curFp)) activeMode = BackendMode::NpuOnly;
                else if (cpuValid) activeMode = BackendMode::DualProbe;

                const std::string *cpuProcName = (!isEsp && isMulti && prog->npu_plan &&
                                                  npuProcIdx < prog->npu_plan->procs.size())
                    ? &prog->npu_plan->procs[npuProcIdx].name : nullptr;

                reqMode = backend_mode_name(activeMode);
                reqProc = isDynEsp ? npuProcIdx : procIdx;
                if (daemon_verbose_log()) {
                    fprintf(stderr, "[x1e-aned] req [%s] handle=0x%llx proc=%u->%u key=%s in=%u out=%u\n",
                            reqMode, (unsigned long long)progHandle, procIdx, npuProcIdx, gateKey.c_str(), numInputs, numOutputs);
                }

                auto run_cpu_ref = [&](x1e_ane::RawOutputLayout *layouts = nullptr) -> bool {
                    if (isEsp) {
                        return x1e_ane::run_espresso_cpu_surface_ids(prog->esp_plan, orderedIn, numInputs,
                                                                     orderedOut, numOutputs, &errMsg, layouts);
                    }
                    if (!ensure_cpu_mil_proc(cpuProcIdx, cpuProcName)) {
                        errMsg = "cpu mil lazy load failed";
                        return false;
                    }
                    return x1e_ane::run_cpu_mil_surface_ids(prog->cpu_plan, cpuProcIdx, orderedIn, numInputs,
                                                            orderedOut, numOutputs, nullptr, &errMsg);
                };

                auto ensure_dsp_ready = [&]() -> bool {
                    if (!prog->npu_plan || !prog->npu_plan->supported) return false;
                    if (prog->npu_plan->npu_ready) return true;
                    if (!x1e_ane::prepare_plan_on_dsp(prog->npu_plan)) {
                        errMsg = "dsp re-prepare failed";
                        return false;
                    }
                    prog->npu_resident = true;
                    if (!prog->cache_id.empty()) {
                        std::lock_guard<std::mutex> clk(g_cache().mu);
                        auto cit = g_cache().byId.find(prog->cache_id);
                        if (cit != g_cache().byId.end() && !cit->second.npu_prepared) {
                            cit->second.npu_prepared = prog->npu_plan;
                            cit->second.esp_dyn_prepared = prog->esp_dyn;
                        }
                    }
                    return true;
                };

                /* Transient NPU error backoff: serve from CPU, leave the gate state alone. */
                const bool npuBackoffCpu = cpuValid &&
                    (activeMode == BackendMode::NpuOnly || activeMode == BackendMode::DualProbe) &&
                    npu_backoff_active(gateKey);
                if (npuBackoffCpu) reqMode = backend_mode_name(cpuFallbackMode);

                if (npuBackoffCpu || activeMode == BackendMode::CpuMil || activeMode == BackendMode::EspressoCpu) {
                    ok = run_cpu_ref();
                } else if (activeMode == BackendMode::NpuOnly) {
                    if (npu_inject_transient_error()) {
                        errMsg = "alloc staging input buf failed";
                        ok = false;
                    } else {
                        ok = ensure_dsp_ready() &&
                             x1e_ane::run_plan_with_surface_ids(prog->npu_plan, orderedIn, numInputs,
                                                                orderedOut, numOutputs,
                                                                &copyBytes, &errMsg, npuProcIdx);
                    }
                    if (ok) {
                        npu_backoff_clear(gateKey, latest);
                    } else if (cpuValid) {
                        const char *npuFail = errMsg ? errMsg : "npu eval failed";
                        fprintf(stderr, "[x1e-aned] NPU runtime fallback to CPU key=%s err=%s\n",
                                gateKey.c_str(), npuFail);
                        ok = run_cpu_ref();
                        reqMode = backend_mode_name(cpuFallbackMode);
                        if (is_transient_npu_error(npuFail)) {
                            npu_backoff_note_failure(gateKey, latest, npuFail);
                        } else {
                            activeMode = cpuFallbackMode;
                            GateEntry ge{gateKey, GateDecision::DEMOTED_CPU, 0u, 0.0, npuFail, curFp};
                            gate_upsert(ge);
                        }
                    }
                } else {
                    /* DualProbe: ensure lazy CPU proc exists before running; never promote without CPU ref */
                    if (!isEsp && !ensure_cpu_mil_proc(cpuProcIdx, cpuProcName)) {
                        errMsg = "cpu reference unavailable for DualProbe lazy load";
                        ok = false;
                        goto req_finish;
                    }
                    /* DualProbe: sample input sig, run NPU, verify output snapshot, run CPU ref, verify snapshot, compare */
                    const uint64_t reqId = g_reqSeq.fetch_add(1u, std::memory_order_relaxed);
                    const uint64_t inSig = isEsp ? sample_surface_input_sig(orderedIn[0]) : 0u;
                    const char *npuErr = nullptr;
                    std::vector<x1e_ane::RawOutputLayout> npuLayouts(isEsp ? numOutputs : 0);
                    std::vector<x1e_ane::RawOutputLayout> cpuLayouts(isEsp ? numOutputs : 0);
                    if (npu_inject_transient_error()) npuErr = "alloc staging input buf failed";
                    bool npuOk = !npuErr && ensure_dsp_ready() &&
                                 x1e_ane::run_plan_with_surface_ids(prog->npu_plan, orderedIn, numInputs,
                                                                    orderedOut, numOutputs,
                                                                    &copyBytes, &npuErr, npuProcIdx, isEsp ? npuLayouts.data() : nullptr);
                    if (!npuOk && !npuErr) npuErr = errMsg;
                    std::vector<std::vector<uint8_t>> npuRaw;
                    if (npuOk) {
                        npuRaw.resize(numOutputs);
                        bool npuSnapOk = true;
                        for (uint32_t j = 0u; j < numOutputs; ++j) {
                            if (!snapshot_surface_bytes(orderedOut[j], npuRaw[j])) {
                                npuSnapOk = false;
                                break;
                            }
                        }
                        if (!npuSnapOk) {
                            npuOk = false;
                            npuErr = "npu output snapshot failed";
                        }
                    }

                    if (npuOk) npu_backoff_clear(gateKey, latest);
                    ok = run_cpu_ref(isEsp ? cpuLayouts.data() : nullptr);
                    if (!ok) {
                        fprintf(stderr, "[x1e-aned] DualProbe CPU ref FAILED key=%s npuOk=%d err=%s\n",
                                gateKey.c_str(), npuOk ? 1 : 0, errMsg ? errMsg : "(null)");
                    }
                    if (ok) {
                        x1e_ane::CompareSummary cmp;
                        cmp.min_cos = 0.0;
                        bool snapBothOk = true;
                        if (!npuOk) {
                            cmp.ok = false;
                            cmp.note = npuErr ? npuErr : "npu eval failed";
                        } else {
                            std::vector<std::vector<uint8_t>> cpuRaw(numOutputs);
                            for (uint32_t j = 0u; j < numOutputs; ++j) {
                                if (!snapshot_surface_bytes(orderedOut[j], cpuRaw[j])) {
                                    snapBothOk = false;
                                    break;
                                }
                            }
                            if (!snapBothOk) {
                                cmp.ok = false;
                                cmp.note = "cpu output snapshot failed";
                            } else {
                                const auto &outDescs = (!prog->npu_plan->procs.empty() && npuProcIdx < prog->npu_plan->procs.size())
                                                           ? prog->npu_plan->procs[npuProcIdx].outputs
                                                           : prog->npu_plan->outputs;
                                std::vector<x1e_ane::CompareTensorSpec> specs;
                                if (outDescs.size() == numOutputs) {
                                    specs.reserve(numOutputs);
                                    for (uint32_t j = 0u; j < numOutputs; ++j) {
                                        const auto &od = outDescs[j];
                                        uint32_t lw = (od.shape.size() >= 2u) ? od.shape.back() : 0u;
                                        uint32_t lrows = (lw > 0u) ? (od.elms / lw) : 0u;
                                        bool isF32 = (od.dtype == "fp32" || od.dtype == "float32");
                                        uint32_t rowStride = 0u;
                                        if (lw > 0u && lrows > 1u) {
                                            const size_t rowBytes = static_cast<size_t>(lw) * (isF32 ? 4u : 2u);
                                            if (isEsp && (npuLayouts[j].bytes || cpuLayouts[j].bytes)) {
                                                const auto &npu = npuLayouts[j];
                                                const auto &cpu = cpuLayouts[j];
                                                if (isF32 || npu.width != lw || cpu.width != lw || npu.rows != lrows ||
                                                    cpu.rows != lrows || npu.bytes != cpu.bytes || npu.bytes % lrows ||
                                                    npu.bytes / lrows > UINT32_MAX) {
                                                    cmp.note = "raw output layout mismatch out=" + std::to_string(j);
                                                    break;
                                                }
                                                rowStride = static_cast<uint32_t>(npu.bytes / lrows);
                                            } else if (IOSurfaceRef outSrf = IOSurfaceLookup(orderedOut[j])) {
                                                const size_t bpr = IOSurfaceGetBytesPerRow(outSrf);
                                                const size_t w = IOSurfaceGetWidth(outSrf);
                                                const size_t h = IOSurfaceGetHeight(outSrf);
                                                CFRelease(outSrf);
                                                if (w == lw && h >= lrows && bpr >= rowBytes && bpr <= UINT32_MAX) {
                                                    rowStride = static_cast<uint32_t>(bpr);
                                                }
                                            }
                                        }
                                        specs.push_back({od.elms, lw, lrows, isF32, rowStride});
                                    }
                                    if (specs.size() == numOutputs) {
                                        const bool allowHdr = is_l0b1_hdr_whitelisted(gateKey, prog->url_str);
                                        cmp = compare_surface_bytes(npuRaw, cpuRaw, specs, allowHdr);
                                    }
                                } else {
                                    cmp.ok = false;
                                    cmp.note = "output descriptor count mismatch";
                                }
                            }
                        }

                        if (isEsp) {
                            std::string cfgName = (prog->esp_plan && procIdx < prog->esp_plan->config_names.size())
                                                      ? prog->esp_plan->config_names[procIdx] : "-";
                            size_t inCap = 0u, outCap = 0u;
                            (void)x1e_ane::dsp_query_iosurface_size(orderedIn[0], inCap);
                            if (numOutputs > 0u) (void)x1e_ane::dsp_query_iosurface_size(orderedOut[0], outCap);
                            std::string npuOutShape = "-";
                            const auto &outDescs = (!prog->npu_plan->procs.empty() && npuProcIdx < prog->npu_plan->procs.size())
                                                       ? prog->npu_plan->procs[npuProcIdx].outputs
                                                       : prog->npu_plan->outputs;
                            if (!outDescs.empty() && outDescs[0].shape.size() == 4u) {
                                const auto &s = outDescs[0].shape;
                                npuOutShape = std::to_string(s[0]) + "x" + std::to_string(s[1]) + "x" +
                                              std::to_string(s[2]) + "x" + std::to_string(s[3]);
                            }
                            fprintf(stderr,
                                    "[x1e-aned] esp_probe req=%llu seg=%d proc=%u(%s)->npu=%u key=%s dynW=%u in_cap=%zu out_cap=%zu out_shape=%s in_sig=0x%016llx ok=%d cos=%.7f max_abs=%.5f rel_l2=%.5f norm_ratio=%.4f copyB=%llu note=%s\n",
                                    (unsigned long long)reqId, prog->esp_plan ? prog->esp_plan->segment : -1,
                                    procIdx, cfgName.c_str(), npuProcIdx, gateKey.c_str(), detectedDynW,
                                    inCap, outCap, npuOutShape.c_str(), (unsigned long long)inSig,
                                    cmp.ok ? 1 : 0, cmp.min_cos, cmp.worst_max_abs, cmp.worst_rel_l2,
                                    cmp.worst_norm_ratio, (unsigned long long)copyBytes, cmp.note.c_str());
                        }

                        if (!cmp.ok && is_transient_npu_error(cmp.note)) {
                            /* DSP/npud availability problem, not a numeric verdict:
                             * the CPU result is already in the output surfaces. */
                            npu_backoff_note_failure(gateKey, latest, cmp.note);
                        } else if (cmp.ok) {
                            if (inSig != 0u) prog->seen_probe_sigs[gateKey].insert(inSig);
                            const size_t uniq = prog->seen_probe_sigs[gateKey].size();
                            const bool reqDiv = (getenv("X1E_ANE_REQUIRE_DIVERSE_PROBE") &&
                                                 atoi(getenv("X1E_ANE_REQUIRE_DIVERSE_PROBE")) != 0);
                            uint32_t cnt = latest.pass_cnt + 1u;
                            activePass = cnt;
                            GateDecision nd = (cnt >= kRequiredProbePasses && (!reqDiv || uniq >= 2u))
                                                  ? GateDecision::PROMOTED_NPU
                                                  : GateDecision::PROBING;
                            char noteBuf[256];
                            snprintf(noteBuf, sizeof(noteBuf), "%s|uniq=%zu|in_sig=0x%016llx",
                                     prog->url_str.c_str(), uniq, (unsigned long long)inSig);
                            if (nd == GateDecision::PROMOTED_NPU) {
                                activeMode = BackendMode::NpuOnly;
                                fprintf(stderr, "[x1e-aned] gate PROMOTED_NPU key=%s pass=%u/%u uniq=%zu min_cos=%.7f (%s)\n",
                                        gateKey.c_str(), cnt, kRequiredProbePasses, uniq, cmp.min_cos,
                                        prog->url_str.c_str());
                                if (!isEsp) release_unused_cpu_mil_proc(cpuProcIdx);
                            }
                            GateEntry ge{gateKey, nd, cnt, cmp.min_cos, noteBuf, curFp};
                            gate_upsert(ge);
                        } else {
                            activeMode = cpuFallbackMode;
                            fprintf(stderr, "[x1e-aned] gate DEMOTED_CPU key=%s min_cos=%.7f reason=%s (%s)\n",
                                    gateKey.c_str(), cmp.min_cos, cmp.note.c_str(), prog->url_str.c_str());
                            if (const char *dumpPath = getenv("X1E_ANE_DUMP_FAIL_IN")) {
                                if (*dumpPath && numInputs > 0u) {
                                    std::vector<uint8_t> inRaw;
                                    if (x1e_ane::dsp_read_iosurface_bytes(orderedIn[0], inRaw) && !inRaw.empty()) {
                                        if (FILE *df = fopen(dumpPath, "wb")) {
                                            size_t wr = std::min<size_t>(inRaw.size(), 921600u);
                                            fwrite(inRaw.data(), 1, wr, df);
                                            fclose(df);
                                            fprintf(stderr, "[x1e-aned] dumped fail_in %zu/%zu bytes to %s\n",
                                                    wr, inRaw.size(), dumpPath);
                                        }
                                    }
                                }
                            }
                            GateEntry ge{gateKey, GateDecision::DEMOTED_CPU, 0u, cmp.min_cos, cmp.note, curFp};
                            gate_upsert(ge);
                        }
                    }
                }
            }
            req_finish:;
        } else {
            errMsg = "unknown programHandle";
        }
    } else {
        errMsg = "invalid numInputs/numOutputs";
    }

    if (daemon_verbose_log()) {
        const auto reqT1 = std::chrono::steady_clock::now();
        const double t1ms = std::chrono::duration<double, std::milli>(reqT1.time_since_epoch()).count();
        const double dms = std::chrono::duration<double, std::milli>(reqT1 - reqT0).count();
        fprintf(stderr, "[x1e-aned] reqdone t=%.1f [%s] handle=0x%llx proc=%u ok=%d ms=%.2f\n",
                t1ms, reqMode, (unsigned long long)progHandle, reqProc, ok ? 1 : 0, dms);
    }
    if (!ok && daemon_verbose_log()) {
        fprintf(stderr, "[x1e-aned] request fail pid=%u handle=0x%llx in=%u out=%u err=%s\n",
                req.pid, (unsigned long long)progHandle, numInputs, numOutputs, errMsg ? errMsg : "(null)");
    }

    /* ANEReqCallbackData (64B): cb[0]=progHandle, cb[1]=transHandle, cb[4]=err, cb[5]=4 (success) */
    uint64_t cb[8] = {0};
    cb[0] = progHandle;
    cb[1] = transHandle;
    cb[4] = ok ? 0ULL : 0xe00002bcULL;
    cb[5] = ok ? 4ULL : 0ULL;
    const uint32_t outSz = (req.structOutCap >= 64u) ? 64u : req.structOutCap;
    if (outSz > 0u) {
        memcpy(resp.structOut, cb, outSz < 64u ? outSz : 64u);
    }
    resp.structOutSz = outSz;
    resp.kr = KERN_SUCCESS;

    const bool isSync = (req.scalarInCnt > 0u && req.scalarIn[0] == 1ULL);
    if (!isSync && req.isAsync) {
        /* ANE::ANERequestReceiver::FrameDone expects numArgs==13:
         * [0]=err, [1]=transLo, [2]=transHi, [3]=progHi, [4]=progLo, [7]=4 (success) */
        resp.sendAsync = 1u;
        resp.asyncStatus = ok ? KERN_SUCCESS : kIOReturnAborted;
        resp.asyncRefCnt = 13u;
        resp.asyncRefs[0] = ok ? 0ULL : 1ULL;
        resp.asyncRefs[1] = static_cast<uint64_t>(transHandle & 0xffffffffULL);
        resp.asyncRefs[2] = static_cast<uint64_t>(transHandle >> 32);
        resp.asyncRefs[3] = static_cast<uint64_t>(progHandle >> 32);
        resp.asyncRefs[4] = static_cast<uint64_t>(progHandle & 0xffffffffULL);
        resp.asyncRefs[7] = ok ? 4ULL : 0ULL;
    }
}

static void tunnel_worker_loop() {
    dispatch_queue_t npuQueue = dispatch_queue_create("com.x1e.aned.npu", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t cpuQueue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    while (!g_stopTunnel.load()) {
        if (access(kDisableFlagPath, F_OK) == 0) {
            usleep(200000);
            continue;
        }
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("X1ECdspNpu"));
        if (!svc) {
            fprintf(stderr, "[x1e-aned] waiting for X1ECdspNpu service...\n");
            sleep(1);
            continue;
        }
        io_connect_t conn = 0;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &conn);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || !conn) {
            fprintf(stderr, "[x1e-aned] IOServiceOpen(X1ECdspNpu) failed: 0x%x\n", kr);
            sleep(1);
            continue;
        }
        fprintf(stderr, "[x1e-aned] ANEDriver IOKit tunnel connected (conn=0x%x)\n", conn);
        fflush(stderr);

        auto completeMu = std::make_shared<std::mutex>();
        auto inflight = std::make_shared<std::atomic<uint32_t>>(0u);
        uint64_t nextCreateHandle = 0x5831454000000001ULL;
        while (!g_stopTunnel.load()) {
            if (access(kDisableFlagPath, F_OK) == 0) break;

            X1ECdspAneDequeueIn dq = {500u, 0u};
            X1ECdspAneReq req;
            memset(&req, 0, sizeof(req));
            size_t reqSz = sizeof(req);
            kr = IOConnectCallStructMethod(conn, X1ECdspMethodAneDequeue, &dq, sizeof(dq), &req, &reqSz);
            if (kr == kIOReturnTimeout || kr == kIOReturnAborted) continue;
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "[x1e-aned] AneDequeue error: 0x%x\n", kr);
                break;
            }

            if (req.selector == 2u && req.isAsync) {
                /* Dispatch compute requests asynchronously so ANE_ProgramCreate/Destroy and
                 * concurrent CPU/NPU evaluations do not serialize behind the tunnel dequeue loop. */
                uint64_t progHandle = 0ULL;
                uint32_t procIdx = 0u;
                if (req.structInSz >= 8u) memcpy(&progHandle, req.structIn, 8u);
                if (req.structInSz >= 0x20u) memcpy(&procIdx, req.structIn + 0x01c, 4u);
                bool useNpuQueue = false;
                std::shared_ptr<DaemonProgram> qprog;
                {
                    std::lock_guard<std::mutex> lk(g_programs().mu);
                    auto it = g_programs().map.find(progHandle);
                    if (it != g_programs().map.end()) qprog = it->second;
                }
                if (qprog) {
                    if (is_multiproc_npu(*qprog)) {
                        std::lock_guard<std::mutex> plk(qprog->mu);
                        BackendMode m = (procIdx < qprog->proc_modes.size()) ? qprog->proc_modes[procIdx] : BackendMode::CpuMil;
                        useNpuQueue = (m == BackendMode::NpuOnly || m == BackendMode::DualProbe);
                    } else {
                        useNpuQueue = (qprog->mode == BackendMode::NpuOnly || qprog->mode == BackendMode::DualProbe);
                    }
                }
                inflight->fetch_add(1u, std::memory_order_acq_rel);
                dispatch_queue_t q = useNpuQueue ? npuQueue : cpuQueue;
                dispatch_async(q, [conn, req, completeMu, inflight]() {
                    X1ECdspAneResp resp;
                    memset(&resp, 0, sizeof(resp));
                    resp.reqId = req.reqId;
                    resp.kr = KERN_SUCCESS;
                    resp.structOutSz = (req.structOutCap <= X1E_ANE_MAX_STRUCT) ? req.structOutCap : X1E_ANE_MAX_STRUCT;
                    handle_ane_send_request(req, resp);
                    {
                        std::lock_guard<std::mutex> lk(*completeMu);
                        kern_return_t ckr = IOConnectCallStructMethod(conn, X1ECdspMethodAneComplete,
                                                                      &resp, sizeof(resp), nullptr, nullptr);
                        if (ckr != KERN_SUCCESS && daemon_verbose_log()) {
                            fprintf(stderr, "[x1e-aned] AneComplete(id=%llu) err=0x%x\n",
                                    (unsigned long long)req.reqId, ckr);
                        }
                    }
                    inflight->fetch_sub(1u, std::memory_order_acq_rel);
                });
                continue;
            }

            X1ECdspAneResp resp;
            memset(&resp, 0, sizeof(resp));
            resp.reqId = req.reqId;
            resp.kr = KERN_SUCCESS;
            resp.structOutSz = (req.structOutCap <= X1E_ANE_MAX_STRUCT) ? req.structOutCap : X1E_ANE_MAX_STRUCT;
            const uint32_t dsz = (req.structInSz <= X1E_ANE_MAX_STRUCT) ? req.structInSz : X1E_ANE_MAX_STRUCT;

            if (req.selector == 0u || req.selector == 4u || req.selector == 5u) {
                /* ANEDeviceOpen (0), ANE_ProgramPrepare (4), ANE_ProgramMemoryMapRequest (5) */
                uint32_t cpy = (dsz < resp.structOutSz) ? dsz : resp.structOutSz;
                if (cpy > 0u) memcpy(resp.structOut, req.structIn, cpy);
            } else if ((req.selector == 2u && !req.isAsync) || req.selector == 3u) {
                /* ANE_ProgramCreate (sync sel=2/3) */
                if (resp.structOutSz >= 8u) {
                    uint64_t h = nextCreateHandle++;
                    memcpy(resp.structOut, &h, 8u);
                }
            } else if (req.selector == 1u || req.selector == 6u) {
                /* ANEDeviceClose (1), ANE_ProgramDestroy (6) */
                resp.structOutSz = 0u;
            } else if (req.isAsync) {
                resp.sendAsync = 1u;
                resp.asyncStatus = KERN_SUCCESS;
            }

            {
                std::lock_guard<std::mutex> lk(*completeMu);
                kr = IOConnectCallStructMethod(conn, X1ECdspMethodAneComplete, &resp, sizeof(resp), nullptr, nullptr);
            }
            if (kr != KERN_SUCCESS && daemon_verbose_log()) {
                fprintf(stderr, "[x1e-aned] AneComplete(id=%llu) err=0x%x\n",
                        (unsigned long long)req.reqId, kr);
            }
        }
        while (inflight->load(std::memory_order_acquire) > 0u) {
            usleep(1000);
        }
        IOServiceClose(conn);
        if (!g_stopTunnel.load()) sleep(1);
    }
}

int main(int argc, const char *argv[]) {
    (void)argc;
    (void)argv;
    if (access(kDisableFlagPath, F_OK) == 0) {
        fprintf(stderr, "[x1e-aned] disabled via %s, exiting\n", kDisableFlagPath);
        return 0;
    }
    mkdir(kCacheDirPath, 0755);

    @autoreleasepool {
        x1e_ane::EspressoCpuApi::ensure_daemon_no_ane_for_espresso();
        dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
        using IfaceFn = NSXPCInterface *(*)(void);
        IfaceFn pubFn = reinterpret_cast<IfaceFn>(dlsym(RTLD_DEFAULT, "_ANEDaemonInterface"));
        IfaceFn privFn = reinterpret_cast<IfaceFn>(dlsym(RTLD_DEFAULT, "_ANEDaemonInterfacePrivate"));

        X1EAneDaemonServer *srv = [[X1EAneDaemonServer alloc] init];
        srv.pubIface = pubFn ? pubFn() : nil;
        srv.privIface = privFn ? privFn() : nil;

        if (!srv.pubIface) {
            fprintf(stderr, "[x1e-aned] FATAL: _ANEDaemonInterface symbol unavailable\n");
            return 1;
        }

        srv.pubListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.appleneuralengine"];
        srv.pubListener.delegate = srv;
        srv.privListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.appleneuralengine.private"];
        srv.privListener.delegate = srv;
        srv.userListener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.aneuserd"];
        srv.userListener.delegate = srv;

        [srv.pubListener resume];
        [srv.privListener resume];
        [srv.userListener resume];

        fprintf(stderr, "[x1e-aned] XPC listeners active (appleneuralengine, .private, aneuserd)\n");
        fflush(stderr);

        std::thread tunnelThread(tunnel_worker_loop);
        tunnelThread.detach();

        g_lastActivityMs.store(steady_now_ms(), std::memory_order_relaxed);
        std::thread reaperThread(memory_reaper_loop);
        reaperThread.detach();

        dispatch_main();
    }
    return 0;
}
