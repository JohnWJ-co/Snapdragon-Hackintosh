// SPDX-License-Identifier: MIT
#pragma once
#include "Target.hpp"
#include "Policy.hpp"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <dlfcn.h>
#include <os/log.h>
#import <AppKit/NSApplication.h>
#import <AppKit/NSView.h>
#import <AppKit/NSWindow.h>
#import <AppKit/NSScreen.h>
#import <AppKit/NSImageView.h>
namespace photos_gallery {
enum Phase : unsigned { Idle, Queued, Changing, Changed, Stopped };
static std::atomic<unsigned> phase{Idle};
static std::atomic<uint64_t> dimensions{0};
static std::atomic<uintptr_t> targetDevice{0};
// Access the documented NSApp global only in a client that already loaded
// AppKit. Do not create an application, or load AppKit in WindowServer.
static NSApplication *runningApp() {
    if (![NSThread isMainThread])
        return nil;
    void *slot = dlsym(RTLD_DEFAULT, "NSApp");
    if (!slot)
        return nil;
    auto current = *(NSApplication * __unsafe_unretained *)slot;
    return [current isKindOfClass:NSClassFromString(@"NSApplication")] ? current : nil;
}
static NSArray<CALayer *> *visibleRoots(NSApplication *app) {
    NSMutableArray<CALayer *> *nodes = [NSMutableArray array];
    NSUInteger budget = 1024;
    for (NSWindow *w in app.windows) {
        if (!w.visible || w.miniaturized)
            continue;
        NSView *v = w.contentView;
        if (!v)
            continue;
        NSMutableArray<NSView *> *todo = [NSMutableArray arrayWithObject:v];
        while (todo.count) {
            if (!budget--)
                return nil;
            NSView *next = todo.lastObject;
            [todo removeLastObject];
            CALayer *l = next.layer;
            if (l)
                [nodes addObject:l];
            else if (next.subviews.count)
                [todo addObjectsFromArray:next.subviews];
        }
    }
    return nodes;
}
static bool visible(CALayer *layer, CALayer *root);
namespace edr {
static inline bool sameBase(CAMetalLayer *v) {
    if (!v || !v.opaque || v.framebufferOnly || v.pixelFormat != MTLPixelFormatRGBA16Float)
        return false;
    auto c = v.colorspace;
    if (!c || !CFEqual(CGColorSpaceGetName(c) ?: CFSTR(""), kCGColorSpaceDisplayP3))
        return false;
    if (!v.device || (uintptr_t)(__bridge void *)v.device != targetDevice.load())
        return false;
    return true;
}
static inline bool target(CAMetalLayer *v) {
    if (!sameBase(v))
        return false;
    auto wh = v.drawableSize;
    uint64_t dims = dimensions.load();
    return dims && wh.width == double(dims >> 32) && wh.height == double(uint32_t(dims));
}
static bool localScreen(NSApplication *app, CAMetalLayer *v) {
    for (NSWindow *w in app.windows) {
        if (!w.visible || w.miniaturized)
            continue;
        CALayer *root = w.contentView.layer;
        CALayer *cur = v;
        for (unsigned i = 0; i < 96 && cur && cur != root; i++)
            cur = cur.superlayer;
        if (!cur || cur != root)
            continue;
        NSNumber *d = w.screen.deviceDescription[@"NSScreenNumber"];
        return
            [d isKindOfClass:NSNumber.class] && d.unsignedIntValue && CGDisplayIsBuiltin(d.unsignedIntValue);
    }
    return false;
}
static bool explicitOn(id x) {
    return ([x isKindOfClass:NSNumber.class] && [x doubleValue] == 1.) ||
           ([x isKindOfClass:NSString.class] &&
            ([x isEqualToString:@"1"] || [x isEqualToString:@"YES"] || [x isEqualToString:@"true"]));
}
static bool chosen(id local, id shared) {
    // Even an explicit false/unknown local value wins over the shared mirror.
    return explicitOn(local ?: shared);
}
static unsigned preference() {
    NSString *key = @"IPXDefaultViewFullHDR";
    NSUserDefaults *settings = [NSUserDefaults standardUserDefaults];
    id own = [settings objectForKey:key];
    if (own)
        return chosen(own, nil) ? 1 : 0;
    NSDictionary *shared = [settings persistentDomainForName:@"com.apple.photos.shareddefaults"];
    id mirror = shared[key];
    if (!mirror) {
        NSUserDefaults *other = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.photos.shareddefaults"];
        mirror = [other persistentDomainForName:@"com.apple.photos.shareddefaults"][key];
    }
    return chosen(nil, mirror) ? 2 : 0;
}
static bool eligible() {
    return photos_policy::mode() == photos_policy::Mode::Photos && phase.load() == Changed;
}
// Only change the EDR request. No change to ICC, transfer curve, geometry,
// extended values in the image, layer components, or user preferences.
static bool sizeOK(CAMetalLayer *v);
static bool write(CAMetalLayer *v, bool on) {
    if (!v || ![NSThread isMainThread] || !(sameBase(v) && (!on || sizeOK(v))))
        return false;
    const Shape previous(v);
    if (bool(previous.edr) == on)
        return false;
    Class trans = NSClassFromString(@"CATransaction");
    if (!trans)
        return false;
    bool ok = false;
    [trans begin];
    @try {
        [trans setDisableActions:YES];
        v.wantsExtendedDynamicRangeContent = on;
        ok = bool(v.wantsExtendedDynamicRangeContent) == on && (sameBase(v) && (!on || sizeOK(v))) &&
             CGSizeEqualToSize(v.drawableSize, previous.pixels) &&
             CGRectEqualToRect(v.bounds, previous.bounds) && v.contentsScale == previous.scale &&
             v.colorspace && previous.color && CFEqual(v.colorspace, previous.color);
    } @catch (NSException *) {
        ok = false;
    } @finally {
        if (!ok)
            @try {
                v.wantsExtendedDynamicRangeContent = previous.edr;
            } @catch (NSException *) {
            }
        [trans commit];
    }
    XR_EVENT("gallery", ok ? (on ? "edr-on" : "edr-off") : "edr-fail", previous.pixels.width,
             previous.pixels.height, on);
    return ok;
}
enum State : unsigned {
    Live = 0,
    Resized = 1,
    Inactive = 2,
    WindowGone = 3,
    OtherScreen = 4,
    Detached = 5,
    Hidden = 6,
    Multiple = 7,
    TooMany = 8,
    Unapproved = 9,
    OwnerStopped = 10,
    Reattached = 11,
    Unavailable = 12,
    UserOff = 13,
    Closing = 14,
    Failed = 15
};
static bool onMain() {
    return [NSThread isMainThread];
}
static bool sizeOK(CAMetalLayer *v) {
    auto p = v.drawableSize;
    return p.width >= 64 && p.height >= 64 && p.width <= 16384 && p.height <= 16384 &&
           v.bounds.size.width > 0 && v.bounds.size.height > 0;
}
struct Report {
    unsigned held = 0, metal = 0, same = 0, other = 0, fp = 0;
};
static State scan(NSArray<CALayer *> *roots, CAMetalLayer *v, Report &r) {
    if (!roots)
        return TooMany;
    NSMutableArray<CALayer *> *todo = [roots mutableCopy];
    NSHashTable<CALayer *> *seen =
        [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    Class cls = NSClassFromString(@"CAMetalLayer");
    bool visible = false;
    while (todo.count) {
        if (todo.count > 8192 || seen.count >= 8192)
            return TooMany;
        CALayer *l = todo.lastObject;
        [todo removeLastObject];
        if ([seen containsObject:l])
            continue;
        [seen addObject:l];
        if (l == v)
            r.held = 1;
        if (l.hidden || l.opacity < 0.001)
            continue;
        if ([l isKindOfClass:cls]) {
            CAMetalLayer *t = (CAMetalLayer *)l;
            r.metal++;
            if (t == v)
                visible = true;
            if (sameBase(t) && sizeOK(t)) {
                r.same++;
                if (t != v)
                    r.other++;
            }
        } else if ([l.contentsFormat isEqualToString:@"RGBA16Float"]) {
            r.fp++;
        }
        if (l.sublayers.count)
            [todo addObjectsFromArray:l.sublayers];
    }
    if (!visible)
        return r.held ? Hidden : Detached;
    if (r.same != 1 || r.other)
        return Multiple;
    return target(v) ? Live : Resized;
}
// Never transfers an EDR request to any other layer, even if its size
// and device match the original. Recheck current attachment and policy.
static __weak NSWindow *owner;
static __weak CAMetalLayer *watched;
static CGDirectDisplayID display;
static bool ours = false, busy = false;
static id tokens[7]; // Six lifecycle notifications plus the optional window update.
static NSWindow *attached(NSApplication *app, CAMetalLayer *v) {
    if (!app || !v)
        return nil;
    for (NSWindow *w in app.windows) {
        CALayer *root = w.contentView.layer;
        if (!root)
            continue;
        CALayer *cur = v;
        for (unsigned i = 0; i < 96 && cur && cur != root; i++)
            cur = cur.superlayer;
        if (cur == root)
            return w;
    }
    return nil;
}
static CGDirectDisplayID builtin(NSWindow *w) {
    NSNumber *n = w.screen.deviceDescription[@"NSScreenNumber"];
    if (![n isKindOfClass:NSNumber.class])
        return 0;
    unsigned d = n.unsignedIntValue;
    return d && CGDisplayIsBuiltin(d) ? d : 0;
}

static uint64_t observer = 0;
// AppKit state is main-thread only. A renderer may consume one hint after
// detachment, never a layer pointer. Each new decision supersedes old work.
static uint64_t revision = 0;
static std::atomic<uint64_t> drawHint{0};
static void invalidateHints() {
    ++revision;
    drawHint.store(0);
}
static void forget() {
    invalidateHints();
    ++observer;
    for (unsigned j = 0; j < sizeof(tokens) / sizeof(tokens[0]); j++) {
        id token = tokens[j];
        if (token)
            [[NSNotificationCenter defaultCenter] removeObserver:token];
        tokens[j] = nil;
    }
    watched = nil;
    owner = nil;
    ours = false;
}
static void withdraw(CAMetalLayer *v, [[maybe_unused]] State reason, bool terminal) {
    invalidateHints();
    if (ours && v && v.wantsExtendedDynamicRangeContent) {
        XR_EVENT("gallery", "edr-withdraw", reason, terminal);
        bool ok = write(v, false);
        if (!ok && v == watched && v.wantsExtendedDynamicRangeContent) {
            // Only undo the request placed on this same layer; never write
            // any other property, even when the owner changed its color space.
            v.wantsExtendedDynamicRangeContent = NO;
            ok = !v.wantsExtendedDynamicRangeContent;
            XR_EVENT("gallery", ok ? "edr-off" : "edr-fail", 0, 0, 0, 1);
        }
        if (!ok)
            terminal = true;
    }
    ours = false;

    if (terminal)
        forget();
}
static void step(bool allowHint = true) {
    invalidateHints();
    CAMetalLayer *v = watched;
    NSWindow *w = owner;
    NSApplication *app = runningApp();
    if (!v || !w || !app) {
        withdraw(v, WindowGone, true);
        return;
    }
    if (!eligible() || !sameBase(v) || bool(v.wantsExtendedDynamicRangeContent) != ours) {
        // Application reclaimed ownership. Do not re-enable on its behalf.
        withdraw(v, OwnerStopped, true);
        return;
    }
    // Keep observing the same owner while disabled. Restoring Full HDR
    // must pass the visibility, display and uniqueness checks again.
    if (!preference()) {
        withdraw(v, UserOff, false);
        return;
    }
    if (!app.active || app.hidden) {
        withdraw(v, Inactive, false);
        return;
    }
    if (!w.visible || w.miniaturized) {
        withdraw(v, Hidden, false);
        return;
    }
    if (!display || builtin(w) != display) {
        withdraw(v, OtherScreen, false);
        return;
    }
    // A detached or hidden layer can be rejected without enumerating other
    // windows. Never transfer an EDR request to another layer on this timer.
    if (!visible(v, w.contentView.layer)) {
        withdraw(v, Detached, false);
        if (allowHint && watched == v && !w.attachedSheet)
            drawHint.store(revision);
        return;
    }
    if (w.attachedSheet || !sizeOK(v)) {
        withdraw(v, Hidden, false);
        return;
    }
    // A stable, attached layer already owns the request. Check uniqueness
    // on acquisition and resize; do not walk the tree every idle tick.
    if (ours && target(v))
        return;
    Report r{};
    const auto state = scan(visibleRoots(app), v, r);
    if (state != Live && state != Resized) {
        withdraw(v, state, false);
        return;
    }
    if (state == Resized) {
        const auto size = v.drawableSize;
        if (size.width != uint32_t(size.width) || size.height != uint32_t(size.height)) {
            withdraw(v, Resized, false);
            return;
        }
        dimensions.store((uint64_t(size.width) << 32) | uint32_t(size.height));
    }
    if (!ours) {
        if (!write(v, true)) {
            withdraw(v, Failed, true);
            return;
        }
        ours = true;
    }
}
static void reconcile(bool allowHint) {
    busy = true;
    @try {
        step(allowHint);
    } @catch (NSException *) {
        @try {
            withdraw(watched, Failed, true);
        } @catch (NSException *) {
            forget();
        }
    } @finally {
        busy = false;
    }
}
static void tick() {
    if (!onMain() || busy)
        return;
    reconcile(true);
    if (!watched) {
        forget();
        return;
    }
    const auto token = observer;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
      if (token == observer)
          tick();
    });
}
// Wake the existing observer without starting a second periodic timer.
// A render pass alone does not establish visibility or EDR ownership.
static void galleryDraw(id<MTLDevice> device, uint32_t width, uint32_t height) {
    auto token = drawHint.load();
    if (!token || targetDevice.load() != (uintptr_t)(__bridge void *)device ||
        dimensions.load() != ((uint64_t(width) << 32) | height) ||
        !drawHint.compare_exchange_strong(token, 0))
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (token == revision && !busy && watched && !ours && owner && (owner.keyWindow || owner.mainWindow))
          reconcile(false);
    });
}
static void windowUpdated() {
    if (!onMain() || busy || !watched || !owner || !eligible())
        return;
    static uint64_t queued = 0;
    @try {
        if (queued == revision || (!ours && !drawHint.load()) ||
            visible(watched, owner.contentView.layer) == ours)
            return;
        const auto token = revision;
        queued = token;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (queued == token)
              queued = 0;
          if (token == revision && !busy && watched && owner && (owner.keyWindow || owner.mainWindow))
              reconcile(true);
        });
    } @catch (NSException *) {
        // The periodic check remains active if AppKit is changing the window.
    }
}
static bool observe() {
    // Use public AppKit notification values from already-linked AppKit. Never
    // load AppKit into WindowServer or register global event taps.
    const char *keys[] = {
        "NSApplicationWillResignActiveNotification", "NSApplicationWillTerminateNotification",
        "NSWindowDidChangeScreenNotification",       "NSWindowWillCloseNotification",
        "NSApplicationWillHideNotification",         "NSWindowWillMiniaturizeNotification"};
    for (unsigned i = 0; i < 6; i++) {
        void *slot = dlsym(RTLD_DEFAULT, keys[i]);
        if (!slot)
            return false;
        NSString *name = *(NSString * __unsafe_unretained *)slot;
        if (!name.length)
            return false;
        bool appEvent = (i == 0 || i == 1 || i == 4);
        id source = appEvent ? (id)runningApp() : (id)owner;
        if (!source)
            return false;
        tokens[i] =
            [[NSNotificationCenter defaultCenter] addObserverForName:name
                                                              object:source
                                                               queue:nil
                                                          usingBlock:^(NSNotification *) {
                                                            if (!onMain() || busy || !watched)
                                                                return;
                                                            if (i == 2 && builtin(owner) == display)
                                                                return;
                                                            busy = true;
                                                            @try {
                                                                withdraw(watched,
                                                                         i == 2               ? OtherScreen
                                                                         : (i == 1 || i == 3) ? Closing
                                                                                              : Inactive,
                                                                         i == 1 || i == 3);
                                                            } @catch (NSException *) {
                                                                forget();
                                                            } @finally {
                                                                busy = false;
                                                            }
                                                          }];
        if (!tokens[i])
            return false;
    }
    // Optional on older AppKit versions. Only the gallery window can wake us.
    void *slot = dlsym(RTLD_DEFAULT, "NSWindowDidUpdateNotification");
    NSString *update = slot ? *(NSString * __unsafe_unretained *)slot : nil;
    NSWindow *source = owner;
    if (update.length && source) {
        tokens[6] = [[NSNotificationCenter defaultCenter] addObserverForName:update
                                                                     object:source
                                                                      queue:nil
                                                                 usingBlock:^(NSNotification *) {
                                                                   windowUpdated();
                                                                 }];
    }
    return true;
}
static void tryOptIn(CAMetalLayer *v) {
    if (!v || !onMain() || !photos_policy::permitted())
        return;
    @autoreleasepool {
        @try {
            if (!eligible()) {
                return;
            }
            auto app = runningApp();
            if (v.wantsExtendedDynamicRangeContent || !target(v) || !app || !localScreen(app, v))
                return;
            owner = attached(app, v);
            display = builtin(owner);
            watched = v;
            if (!owner || !display || !observe()) {
                forget();
                return;
            }
            tick();
        } @catch (NSException *) {
            forget();
        }
    }
}
} // namespace edr
// The proof of an eligible 554 surface comes from a retired, validated
// Photos Store. Keep the original application ownership checks on every retry.
static std::atomic<bool> pending{false};
static std::atomic<uint64_t> currentGeneration{0};
static __weak CAMetalLayer *selected;
static __weak NSWindow *window;
static id closeToken;
static void removeCloseObserver() {
    if (closeToken)
        [[NSNotificationCenter defaultCenter] removeObserver:closeToken];
    closeToken = nil;
}
static void closeGallery() {
    if (![NSThread isMainThread])
        return;
    ++currentGeneration;
    removeCloseObserver();
    if (edr::watched)
        edr::withdraw(edr::watched, edr::Closing, true);
    else
        edr::forget();
    selected = nil;
    window = nil;
    targetDevice.store(0);
    dimensions.store(0);
    phase.store(Idle);
    XR_SUMMARY();
}

static bool visible(CALayer *layer, CALayer *root) {
    for (unsigned i = 0; layer && i < 96; ++i, layer = layer.superlayer) {
        if (layer.hidden || layer.opacity < 0.001)
            return false;
        if (layer == root)
            return true;
    }
    return false;
}
static bool shape(CAMetalLayer *v, const Request &req) {
    if (!req.matches(v) || !v.opaque || v.wantsExtendedDynamicRangeContent)
        return false;
    auto c = v.colorspace;
    return c && CFEqual(CGColorSpaceGetName(c) ?: CFSTR(""), kCGColorSpaceDisplayP3);
}
static unsigned match(NSArray<CALayer *> *roots, const Request &req, CAMetalLayer *previous,
                      CAMetalLayer *__autoreleasing *result) {
    *result = nil;
    if (![NSThread isMainThread] || !roots.count) {
        XR_EVENT("gallery", "match0", req.width, req.height);
        return 0;
    }
    NSMutableArray<CALayer *> *todo = [roots mutableCopy];
    NSHashTable<CALayer *> *seen =
        [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    Class cls = NSClassFromString(@"CAMetalLayer");
    CAMetalLayer *found = nil;
    while (todo.count) {
        if (todo.count > 8192 || seen.count >= 8192) {
            XR_EVENT("gallery", "match3", req.width, req.height);
            return 3;
        }
        CALayer *l = todo.lastObject;
        [todo removeLastObject];
        if ([seen containsObject:l])
            continue;
        [seen addObject:l];
        if (l.hidden || l.opacity < 0.001)
            continue;
        if ([l isKindOfClass:cls]) {
            auto v = (CAMetalLayer *)l;
#if X1E_PHOTOS_XR_TRACE
            auto space = v.colorspace;
            XR_EVENT("gallery", "scan-layer", v.pixelFormat,v.drawableSize.width,v.drawableSize.height,
                     v.framebufferOnly,v.opaque,space && CFEqual(CGColorSpaceGetName(space) ?: CFSTR(""), kCGColorSpaceDisplayP3));
#endif
            if (v == previous) {
                XR_EVENT("gallery", "match4", req.width, req.height);
                return 4; // Never override the app reclaiming its own layer.
            }
            if (req.matches(v)) {
                if (found) {
                    XR_EVENT("gallery", "match2", req.width, req.height);
                    return 2;
                }
                if (!shape(v, req)) {
                    XR_EVENT("gallery", "match5", req.width, req.height);
                    return 5;
                }
                found = v;
            } else if (v.device == req.device && v.pixelFormat == MTLPixelFormatRGBA16Float &&
                       v.drawableSize.width == req.width && v.drawableSize.height == req.height) {
                XR_EVENT("gallery", "match6", req.width, req.height);
                return 6;
            }
        }
        if (l.sublayers.count)
            [todo addObjectsFromArray:l.sublayers];
    }
    *result = found;
#if X1E_PHOTOS_XR_TRACE
    traceLayer(found ? "match1" : "match0", found, req);
#endif
    return found ? 1 : 0;
}
// Linear CA drawables have no packed Ticket. A completed, independently
// verifiable receipt is required before they may request a gallery scan.
static bool linearStore(IOSurfaceRef surface, size_t stride, uint32_t seed, bool ca, bool writeOnly) {
    uint32_t observed = 0;
    uint64_t generation = 0;
    return ca && writeOnly && photos_receipt::acceptLinear(surface, stride, 554, observed, generation) &&
           seed == observed;
}
static bool current(uint64_t generation, CAMetalLayer *v) {
    return generation == currentGeneration && v && v == selected && phase.load() == Changed;
}
static void check(uint64_t generation, unsigned trial) {
    @autoreleasepool {
        @try {
            if (generation != currentGeneration || phase.load() != Changed)
                return;
            CAMetalLayer *v = selected;
            if (!v) {
                return;
            }
            if (!current(generation, v) || edr::watched)
                return;
            bool retained = edr::target(v);

            if (!retained || v.wantsExtendedDynamicRangeContent || !edr::eligible())
                return;
            auto app = runningApp();
            NSWindow *owner = app ? edr::attached(app, v) : nil;
            if (owner && owner == window && app.active && !app.hidden && !owner.attachedSheet &&
                visible(v, owner.contentView.layer) && edr::builtin(owner)) {
                edr::tryOptIn(v);
                if (edr::watched == v) {
                    return;
                }
            }

            if (trial < 6 && current(generation, v))
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (trial < 2 ? 250 : 750) * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{
                                 check(generation, trial + 1);
                               });
        } @catch (NSException *) {
        }
    }
}
static void watchGallery(CAMetalLayer *v, NSWindow *owner) {
    const auto generation = ++currentGeneration;
    selected = v;
    window = owner;
    removeCloseObserver();
    // Closing a Photos window must reset the carrier even with Full HDR off.
    if (owner) {
        void *slot = dlsym(RTLD_DEFAULT, "NSWindowWillCloseNotification");
        NSString *name = slot ? *(NSString * __unsafe_unretained *)slot : nil;
        if (name)
            closeToken = [[NSNotificationCenter defaultCenter]
                addObserverForName:name
                            object:owner
                             queue:nil
                        usingBlock:^(NSNotification *) {
                          if ([NSThread isMainThread] && generation == currentGeneration.load())
                              closeGallery();
                        }];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 650 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
      check(generation, 0);
    });
}
static bool replaceGallery(CAMetalLayer *v, const Request &req, NSWindow *owner) {
    if (![NSThread isMainThread] || edr::busy || !shape(v, req) || v == selected ||
        (targetDevice.load() && targetDevice.load() != (uintptr_t)(__bridge void *)req.device))
        return false;
    if (edr::watched && edr::watched != selected)
        return false;
    // Keep ownership and the observer intact if the new layer rejects FP16.
    const auto prior = dimensions.load();
    dimensions.store((uint64_t(req.width) << 32) | req.height);
    phase.store(Changing);
    const bool applied = set(v, req, true);
    if (!applied)
        dimensions.store(prior);
    phase.store(Changed);
    if (!applied)
        return false;
    if (edr::watched) {
        CAMetalLayer *old = edr::watched;
        if (edr::ours && edr::sameBase(old) && old.wantsExtendedDynamicRangeContent)
            edr::withdraw(old, edr::Detached, true);
        else
            edr::forget();
    } else
        edr::forget();

    watchGallery(v, owner);
    return true;
}
static void attempt(Request req, unsigned trial);
static void refresh(Request req, unsigned trial, uint64_t epoch, bool early = false) {
    @autoreleasepool {
        @try {
            if (phase.load() != Changed || photos_policy::mode() != photos_policy::Mode::Photos ||
                epoch != currentGeneration.load() ||
                targetDevice.load() != (uintptr_t)(__bridge void *)req.device) {
                pending = false;
                return;
            }
            auto app = runningApp();
            // Handle a released window whose close notification was unavailable.
            // This request still comes from a new, fully retired Store.
            if (!window) {
                closeGallery();
                pending = false;
                unsigned previous = Idle;
                if (phase.compare_exchange_strong(previous, Queued))
                    attempt(req, 0);
                return;
            }
            // Try a same-size replacement on the next main-queue turn.
            // Preserve all four timed attempts if the transition is incomplete.
            const bool defer = early && (dimensions.load() != ((uint64_t(req.width) << 32) | req.height) ||
                                         visible(selected, window.contentView.layer));
            CAMetalLayer *found = nil;
            auto roots = (!defer && app && app.active && !app.hidden) ? visibleRoots(app) : nil;
            const unsigned n = match(roots, req, selected, &found);

            if (n == 1 && found) {
                NSWindow *owner = edr::attached(app, found);
                if (owner && owner == window && (owner.keyWindow || owner.mainWindow) &&
                    !owner.attachedSheet && owner.visible && !owner.miniaturized && edr::builtin(owner) &&
                    visible(found, owner.contentView.layer) && replaceGallery(found, req, owner)) {

                    pending = false;
                    return;
                }
            }
            if (early || trial < 3) {
                const int delay = early ? 80 : (trial == 0 ? 130 : 380);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{
                                 refresh(req, early ? 0 : trial + 1, epoch);
                               });
            } else {
                pending = false;
            }
        } @catch (NSException *) {
            pending = false;
        }
    }
}

static void attempt(Request req, unsigned trial) {
    if (![NSThread isMainThread] || phase.load() != Queued)
        return;
    @autoreleasepool {
        @try {
            if (!photos_policy::permitted())
                return;
            auto app = runningApp();
            auto roots = app ? visibleRoots(app) : nil;
            CAMetalLayer *target = nil;
            unsigned n = match(roots, req, nil, &target);
            NSWindow *owner = target ? edr::attached(app, target) : nil;
            if ((!owner || !(owner.keyWindow || owner.mainWindow) || owner.attachedSheet || !app.active ||
                 app.hidden || !edr::builtin(owner) || !visible(target, owner.contentView.layer))) {
                target = nil;
                n = 0;
            }

            if (!n && app && trial < 2) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, trial == 0 ? 50000000 : 220000000),
                               dispatch_get_main_queue(), ^{
                                 attempt(req, trial + 1);
                               });
                return;
            }
            if (n != 1 || !target || !req.matches(target)) {
                phase.store(Idle);
                return;
            }
            if (!NSClassFromString(@"CATransaction")) {
                phase.store(Stopped);
                return;
            }
            dimensions.store((uint64_t(req.width) << 32) | req.height);
            targetDevice.store((uintptr_t)(__bridge void *)req.device);
            phase.store(Changing);
            const bool applied = set(target, req, true);
            phase.store(applied ? Changed : Stopped);
            if (applied)
                watchGallery(target, owner);
        } @catch (NSException *) {
            phase.store(Stopped);
        }
    }
}
static void schedule(id<MTLDevice> device, uint32_t width, uint32_t height) {
    if (!device || !width || !height || !photos_policy::permitted())
        return;
    const uint64_t epoch = currentGeneration.load();
    unsigned prior = Idle;
    if (!phase.compare_exchange_strong(prior, Queued)) {
        // A new scan needs fresh proof from the existing 554 Store completion path.
        if (prior == Changed && photos_policy::mode() == photos_policy::Mode::Photos &&
            targetDevice.load() == (uintptr_t)(__bridge void *)device && !pending.exchange(true)) {
            Request fresh{device, width, height};
            dispatch_async(dispatch_get_main_queue(), ^{
              refresh(fresh, 0, epoch, true);
            });
        }
        return;
    }
    Request r{device, width, height};
    dispatch_async(dispatch_get_main_queue(), ^{
      attempt(r, 0);
    });
}
static bool candidate(id dev, IOSurfaceRef s, MTLTextureDescriptor *desc, NSUInteger plane, bool ca) {
    const unsigned st = phase.load();
    if ((st != Changed && st != Changing) || !s || !desc ||
        (uintptr_t)(__bridge void *)dev != targetDevice.load() ||
        ((uint64_t(desc.width) << 32) | uint64_t(desc.height)) != dimensions.load() || plane ||
        desc.pixelFormat != MTLPixelFormatRGBA16Float || desc.textureType != MTLTextureType2D ||
        desc.mipmapLevelCount != 1 || desc.depth != 1 || desc.arrayLength != 1 || desc.sampleCount != 1)
        return false;
    // CA may request MTLTextureUsageUnknown (0). NMV2Texture's *public*
    // usage then reports 0x17. A real color-attachment load below, not
    // this descriptor, establishes that a render operation is occurring.
    const bool use = desc.usage == MTLTextureUsageUnknown || (desc.usage & MTLTextureUsageRenderTarget);
    if (!ca || !use)
        return false;
    const bool known = IOSurfaceGetPixelFormat(s) == 0x52476841u && !IOSurfaceGetPlaneCount(s) &&
                       IOSurfaceGetBytesPerElement(s) == 8 && IOSurfaceGetWidth(s) == desc.width &&
                       IOSurfaceGetHeight(s) == desc.height && IOSurfaceGetBytesPerRow(s) >= 8 * desc.width &&
                       IOSurfaceGetAllocSize(s) / IOSurfaceGetBytesPerRow(s) >= desc.height;
    if (!known)
        phase.store(Stopped);
    return known;
}
} // namespace photos_gallery
