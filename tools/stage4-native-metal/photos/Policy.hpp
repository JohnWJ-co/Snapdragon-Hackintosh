// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cstring>
#include <atomic>
#include "Receipt.hpp"

namespace photos_policy {
constexpr uint32_t adrenoX185 = 0x43050c01u;
enum class Mode { Original, Consumer, Photos };

// Cache successful validation per device. Concurrent first callers use
// independent scratch textures. A recursive query must not start another probe.
class Capability {
    std::atomic<bool> verified{false};
    static bool &probing() {
        static thread_local bool active = false;
        return active;
    }

  public:
    template <class Probe> bool query(Probe probe) {
        if (verified.load(std::memory_order_acquire))
            return true;
        if (probing())
            return false;
        struct Guard {
            Guard() { probing() = true; }
            ~Guard() { probing() = false; }
        } guard;
        if (probe())
            verified.store(true, std::memory_order_release);
        return verified.load(std::memory_order_acquire);
    }
};

// Accept macOS 27.3 ("26C*") builds such as 26C60, 26C62, 26C62a, without
// hardcoding a single point build or admitting unrelated major releases.
static inline bool buildSupported(const char *build) {
    if (!build || build[0] != '2' || build[1] != '6' || build[2] != 'C')
        return false;
    size_t digits = 0;
    const char *p = build + 3;
    while (*p >= '0' && *p <= '9') {
        ++digits;
        ++p;
    }
    if (digits == 0 || digits > 4)
        return false;
    if (*p == '\0')
        return true;
    return (*p >= 'a' && *p <= 'z' && p[1] == '\0');
}

// Emergency zero-rebuild disable marker (same /Library/GPUBundles/NativeAdrenoMetal.*
// convention as the other switches). Factored so host tests can exercise the check.
static inline bool emergencyDisabledAt(const char *path) {
    return path && path[0] != '\0' && access(path, F_OK) == 0;
}
static inline bool emergencyDisabled(void) {
    return emergencyDisabledAt("/Library/GPUBundles/NativeAdrenoMetal.nophotosxr");
}

// Pure role selection (zero filesystem or env side effects, unit-testable).
static inline Mode select(const char *process, const char *path, const char *bundle, const char *build) {
    if (!process || !path || !buildSupported(build))
        return Mode::Original;
    if (!strcmp(process, "Photos") && bundle && !strcmp(bundle, "com.apple.Photos") &&
        !strcmp(path, "/System/Applications/Photos.app/Contents/MacOS/Photos"))
        return Mode::Photos;
    if (!strcmp(process, "WindowServer") &&
        (!strcmp(path,
                 "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer") ||
         !strcmp(path, "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer")))
        return Mode::Consumer;
    return Mode::Original;
}
static inline Mode mode() {
    static const Mode m = [] {
        const char *name = getprogname();
        if (!name || (strcmp(name, "Photos") && strcmp(name, "WindowServer")))
            return Mode::Original;
        // Emergency zero-rebuild disable marker matching other NativeAdrenoMetal.* switches.
        if (emergencyDisabled())
            return Mode::Original;
        char path[4096], build[64] = {};
        uint32_t n = sizeof path;
        size_t len = sizeof build;
        if (_NSGetExecutablePath(path, &n) || sysctlbyname("kern.osversion", build, &len, nullptr, 0))
            return Mode::Original;
        return select(name, path,
                      !strcmp(name, "Photos") ? NSBundle.mainBundle.bundleIdentifier.UTF8String : nullptr,
                      build);
    }();
    return m;
}
static inline bool permitted() {
    return mode() == Mode::Photos;
}
static inline bool wsEnabled() {
    return mode() == Mode::Consumer;
}
static inline bool localXR() {
    return permitted() || wsEnabled();
}
static inline bool isPacked(uint32_t cc) {
    return cc == 0x26773461u || cc == 0x26773372u;
}
static inline bool fromCoreAnimation(const void *ret) {
    Dl_info info{};
    if (!ret || !dladdr(ret, &info) || !info.dli_fname)
        return false;
    return !strcmp(info.dli_fname, "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore") ||
           !strcmp(info.dli_fname, "/System/Library/Frameworks/QuartzCore.framework/QuartzCore");
}
static bool matches(IOSurfaceRef s, uint32_t f) {
    return s && photos_receipt::linearGeometry(s, IOSurfaceGetBytesPerRow(s), f);
}
// An IOSurface root may be shared by several texture imports. Track the
// writers on the command entry so one CA import cannot authorize another.
struct LinearWriters {
    uint8_t mask;
    void add(bool ca) { mask |= ca ? 1u : 2u; }
    void merge(LinearWriters other) { mask |= other.mask; }
    bool onlyCA() const { return mask == 1; }
};
// A zero-plane Core Animation drawable can be presented by the application
// as soon as waitUntilScheduled returns. It does not carry a packed Ticket.
static inline bool linearDrawable(Mode role, bool ca, MTLTextureDescriptor *d, IOSurfaceRef s) {
    return role == Mode::Photos && ca && d.pixelFormat == MTLPixelFormatBGR10_XR &&
           d.usage == MTLTextureUsageRenderTarget && d.storageMode == MTLStorageModeManaged &&
           d.textureType == MTLTextureType2D && d.sampleCount == 1 && d.mipmapLevelCount == 1 &&
           d.arrayLength == 1 && d.depth == 1 && matches(s, 554) &&
           d.width == IOSurfaceGetWidth(s) && d.height == IOSurfaceGetHeight(s);
}
static bool publish(IOSurfaceRef s, uint32_t f, uint32_t seed, bool ownProbe = false) {
    return (permitted() || (ownProbe && wsEnabled())) && s &&
           photos_receipt::publishLinear(s, IOSurfaceGetBytesPerRow(s), f, seed);
}
static bool canRead(IOSurfaceRef s, uint32_t f) {
    uint32_t seed;
    uint64_t generation;
    return wsEnabled() && s &&
           photos_receipt::acceptLinear(s, IOSurfaceGetBytesPerRow(s), f, seed, generation);
}
static bool coreImageName(NSString *name) {
    return [name hasPrefix:@"ci"] || [name hasPrefix:@"_ci_"] || [name hasPrefix:@"__ci_"];
}
} // namespace photos_policy
