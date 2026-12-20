// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++17 -fsanitize=address,undefined test_sensor_snapshot.cpp -o /tmp/test_sensor_snapshot
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>

static size_t allocated;
static bool openHandle, failRead, failAlloc;
static void *IOMallocZero(size_t size)
{
    assert(!allocated && size);
    if (failAlloc) return nullptr;
    allocated = size;
    return calloc(1, size);
}
static void IOFree(void *data, size_t size)
{
    assert(data && allocated == size);
    free(data);
    allocated = 0;
}
static int x1e_adsp_fw_read(void *handle, uint64_t offset, void *dst, size_t size)
{
    assert(handle == &openHandle && openHandle && !offset && size == allocated);
    memset(dst, 0x5a, failRead ? size / 2 : size);
    return failRead ? -1 : 0;
}
static void x1e_adsp_fw_close(void *handle)
{
    assert(handle == &openHandle && openHandle);
    openHandle = false;
}
#include "X1ESensorSnapshot.h"

int main()
{
    using namespace x1e_frpc;
    const uint64_t sizes[] = {0, 1, 11064, 32768, 42704, 185737, kMaxSensorSnapshot,
                              kMaxSensorSnapshot + 1, UINT64_MAX};
    unsigned cases = 0;
    for (uint64_t n : sizes) {
        for (unsigned faults = 0; faults < 4; ++faults) {
            failAlloc = faults & 1;
            failRead = faults & 2;
            openHandle = true;
            auto *data = snapshotSensorFile(&openHandle, n);
            assert(!openHandle);
            if (n && n <= kMaxSensorSnapshot && !faults) {
                assert(data && data[0] == 0x5a && data[n - 1] == 0x5a);
                IOFree(data, n);
            } else {
                assert(!data);
            }
            assert(!allocated);
            ++cases;
        }
    }
    printf("PASS %u sensor snapshot cases\n", cases);
}
