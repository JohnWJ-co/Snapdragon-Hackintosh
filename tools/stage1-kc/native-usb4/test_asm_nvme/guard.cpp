// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1EPanPort.h"
#include "X1ETypecPanSnapshot.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
constexpr int kIOReturnSuccess = 0;
static x1e_typec::PanPublisher pub{};
static int refs = 0;
static unsigned fixturePort = 0;
static bool wrongPort = false;
static bool noMatch = false, noProvider = false;
static void IOLog(const char *, ...) __attribute__((format(printf, 1, 2)));
static void IOLog(const char *, ...) {}
struct OSDictionary {
    void release() { --refs; }
};
struct IOService {
    static OSDictionary *serviceMatching(const char *name) {
        assert(!strcmp(name, "AppleParavirtDisplay"));
        static OSDictionary d;
        if (noMatch)
            return nullptr;
        ++refs;
        return &d;
    }
    static IOService *copyMatchingService(OSDictionary *d) {
        assert(d);
        static IOService s;
        if (noProvider)
            return nullptr;
        ++refs;
        return &s;
    }
    void release() { --refs; }
    int callPlatformFunction(const char *name, bool wait, void *p, void *result, void *arg3, void *arg4) {
        assert(!strcmp(name, "X1ETypecPanSnapshotV1"));
        assert(!wait && uintptr_t(p) == fixturePort && !arg3 && !arg4);
        auto &snap = *static_cast<x1e_typec::PanSnapshot *>(result);
        auto kr = pub.copy(unsigned(uintptr_t(p)), snap) ? 0 : -1;
        if (wrongPort)
            snap.port = uint8_t(1 - fixturePort);
        return kr;
    }
};
struct Context {
    unsigned targetPort = fixturePort;
    struct Router {
        unsigned vendor = 0x174c, device = 0x2463;
    } devRouter;
    bool portClaimed = true, treeValid = true, devRouterValid = true, pcieTunnelActive = true,
         nvmeBlock = false;
    volatile bool linkActive = true, downstreamActive = true;
    unsigned panWord = x1e_typec_dp::packPort(1, 4, 0, 0xff00, false), panExt = 1;
    bool same = true;
    bool sameUsb4Cable() { return same; }
    void check() {
#include "guard.inc"
        if (fixturePort == 2) {
            pub.notify(2, 1, 4, 0xff00, 1, true);
            assert(!sameAsmCable());
            assert(!refs);
            return;
        }
        pub.notify(1 - fixturePort, 1, 4, 0xff00, 1, true);
        assert(!sameAsmCable()); // Only the other port is valid.
        pub.notify(fixturePort, 1, 4, 0xff00, 1, true);
        assert(sameAsmCable());
        assert(cableGen);
        pub.notify(fixturePort, 1, 4, 0xff00, 1, true);
        assert(sameAsmCable());
        targetPort = 1 - fixturePort;
        assert(!sameAsmCable());
        targetPort = fixturePort;
        wrongPort = true;
        assert(!sameAsmCable());
        wrongPort = false;
        pub.notify(1 - fixturePort, 2, 0, 0xff00, 0, true);
        assert(sameAsmCable());
        devRouter.device++;
        assert(!sameAsmCable());
        devRouter.device--;
        portClaimed = false;
        assert(!sameAsmCable());
        portClaimed = true;
        pcieTunnelActive = false;
        assert(!sameAsmCable());
        pcieTunnelActive = true;
        linkActive = false;
        assert(!sameAsmCable());
        linkActive = true;
        downstreamActive = false;
        assert(!sameAsmCable());
        downstreamActive = true;
        devRouterValid = false;
        assert(!sameAsmCable());
        devRouterValid = true;
        nvmeBlock = true;
        assert(!sameAsmCable());
        nvmeBlock = false;
        same = false;
        assert(!sameAsmCable());
        same = true;
        noMatch = true;
        assert(!sameAsmCable());
        noMatch = false;
        noProvider = true;
        assert(!sameAsmCable());
        noProvider = false;
        panExt = 0;
        assert(!sameAsmCable());
        panExt = 1;
        panWord ^= 1u;
        assert(!sameAsmCable());
        panWord ^= 1u;
        assert(sameAsmCable());
        pub.notify(fixturePort, 2, 0, 0xff00, 0, true);
        pub.notify(fixturePort, 1, 4, 0xff00, 1, true);
        assert(!sameAsmCable()); // Same port and orientation, different epoch.
        pub.invalidateAll();
        assert(!sameAsmCable());
        assert(!refs);
    }
};
int main() {
    for (fixturePort = 0; fixturePort < 3; fixturePort++) {
        pub.invalidateAll();
        Context x;
        x.check();
        printf("PASS P%u PAN %s\n", fixturePort,
               fixturePort == 2 ? "excluded"
                                : "live guard, port parameter, wrong port return, other connector "
                                  "isolation, generation, reference count");
    }
}
