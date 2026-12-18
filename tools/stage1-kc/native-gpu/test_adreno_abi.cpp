// SPDX-License-Identifier: MIT
#include "NativeAdrenoABI.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>

namespace {

constexpr bool isSingleBit(uint32_t v)
{
    return v != 0u && (v & (v - 1u)) == 0u;
}

void testParamsFlags()
{
    const uint32_t flags[] = {
        NativeAdrenoParamsHostImport,
        NativeAdrenoParamsOwnedCoherent,
        NativeAdrenoParamsMemoryPressure,
        NativeAdrenoParamsSubmitManifest,
        NativeAdrenoParamsSubmitManifestSeed,
        NativeAdrenoParamsStatusPage,
        NativeAdrenoParamsSubmitManifestFlex,
        NativeAdrenoParamsImportRwCoherent,
        NativeAdrenoParamsImportUncachedProbe,
        NativeAdrenoParamsScanoutUbwc,
    };

    uint32_t mask = 0u;
    for (uint32_t f : flags) {
        assert(isSingleBit(f));
        assert((mask & f) == 0u);
        mask |= f;
    }
    assert(mask == 0x5FFu);
    assert(NativeAdrenoParamsImportRwCoherent == 128u);
    assert(NativeAdrenoParamsImportUncachedProbe == 256u);
    assert(NativeAdrenoParamsScanoutUbwc == 1024u);
    assert(NativeAdrenoParamsScanoutUbwc != NativeAdrenoParamsImportRwCoherent);
    assert(NativeAdrenoParamsScanoutUbwc != NativeAdrenoParamsImportUncachedProbe);
}

void testMethodsAndStatusFlags()
{
    const uint32_t methods[] = {
        NativeAdrenoMethodQuery,
        NativeAdrenoMethodBoAlloc,
        NativeAdrenoMethodBoMap,
        NativeAdrenoMethodBoFree,
        NativeAdrenoMethodSubmit,
        NativeAdrenoMethodWaitFence,
        NativeAdrenoMethodGetTimestamp,
        NativeAdrenoMethodGetStatus,
        NativeAdrenoMethodSetMetadata,
        NativeAdrenoMethodGetMetadata,
        NativeAdrenoMethodCreateQueue,
        NativeAdrenoMethodCloseQueue,
        NativeAdrenoMethodBoCpuMap,
        NativeAdrenoMethodBoCpuUnmap,
        NativeAdrenoMethodGetDeviceInfo,
        NativeAdrenoMethodBoImport,
        NativeAdrenoMethodSetPriority,
        NativeAdrenoMethodNote,
        NativeAdrenoMethodSubmitManifest,
        NativeAdrenoMethodGetSurfaceGen,
        NativeAdrenoMethodSubmitManifestFlex,
        NativeAdrenoMethodBindScanoutUbwc,
    };

    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i) {
        assert(methods[i] == static_cast<uint32_t>(i + 1u));
        for (size_t j = i + 1; j < sizeof(methods) / sizeof(methods[0]); ++j)
            assert(methods[i] != methods[j]);
    }
    assert(NativeAdrenoMethodSubmitManifestFlex == 21u);
    assert(NativeAdrenoMethodBindScanoutUbwc == 22u);

    const uint32_t sflags[] = {
        NativeAdrenoStatusFlagIrqRetire,
        NativeAdrenoStatusFlagPoisoned,
        NativeAdrenoStatusFlagPreemption,
        NativeAdrenoStatusFlagScanoutUbwc,
    };
    uint32_t smask = 0u;
    for (uint32_t sf : sflags) {
        assert(isSingleBit(sf));
        assert((smask & sf) == 0u);
        smask |= sf;
    }
    assert(smask == 0x0Fu);
    assert(NativeAdrenoStatusFlagScanoutUbwc == (1u << 3));
}

void testWireLayouts()
{
    assert(sizeof(NativeAdrenoAbiParams) == 24u);
    assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64u);
    assert(sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) == 48u);
    assert(sizeof(NativeAdrenoAbiBindScanoutUbwc) == 40u);
    assert(offsetof(NativeAdrenoAbiBindScanoutUbwc, bo_handle) == 32u);
    assert(sizeof(NativeAdrenoSharedStatus) == 64u);
}

} // namespace

int main()
{
    testParamsFlags();
    testMethodsAndStatusFlags();
    testWireLayouts();
    puts("PASS: NativeAdrenoABI params flags, methods, status flags, and wire layouts verified");
    return 0;
}
