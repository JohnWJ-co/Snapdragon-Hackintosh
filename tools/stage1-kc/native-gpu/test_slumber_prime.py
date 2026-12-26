#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the wake-time PM4 sequence on the host with a recording ring 0."""
from pathlib import Path
import subprocess
import tempfile

cp = Path(__file__).with_name("X1EAdrenoCp.cpp").read_text()
start = cp.index("const uint64_t post0", cp.index("// Sync ring completion counters"))
end = cp.index("initPreemptPagesLocked();", start)
# Exercise the real fence emitter too. Stop at the first MMIO write.
submit = cp[cp.index("static bool ringSubmitAndWait("):]
submit = submit[:submit.index("__asm__")] + "return true; }"
body = cp[start:end].replace('__asm__ volatile("dsb sy" ::: "memory");', '')
test = r"""
#include <cassert>
#include <cstdint>
#include <vector>
static constexpr uint64_t kIovaMemptrs0 = 0x10000, kIovaPreemptRec0 = 0x20000;
struct { uint64_t seqno, slumberFailures; uint32_t wptr[1]; } gCp{};
std::vector<uint32_t> ring;
uint32_t pm4Type7(uint32_t op, uint32_t count) { return (op << 16) | count; }
void ringEmit(const uint32_t *p, uint32_t n) {
    ring.insert(ring.end(), p, p + n);
    gCp.wptr[0] += n;
}
bool writeWptrFenced(uint32_t w) { return w == ring.size(); }
bool idle = true;
bool isHwIdleAtWptrLocked(uint32_t *w) { *w = gCp.wptr[0]; return idle; }
void IODelay(unsigned) {}
void IOLog(const char *, ...) {}
""" + submit + """
bool prime() {
    volatile uint32_t *gpu = nullptr, *smmu = nullptr;
""" + body + """
    return true;
}
int main() {
    assert(prime());
    assert(ring.size() == 27);
    assert(ring[17] == pm4Type7(0x3d, 3));
    assert(ring[21] == pm4Type7(0x12, 0));
    assert(ring[22] == pm4Type7(0x6b, 4));
    idle = false;
    assert(!prime());
    assert(gCp.slumberFailures == 1);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "prime"
    subprocess.run(["clang++", "-std=c++17", "-fsanitize=address,undefined",
                    "-x", "c++", "-", "-o", exe], input=test, text=True, check=True)
    subprocess.run([exe], check=True)
