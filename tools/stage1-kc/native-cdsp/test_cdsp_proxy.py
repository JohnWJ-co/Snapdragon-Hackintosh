#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the CDSP proxy vote helpers with a recording RPMh transport."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parent
rpmh = root.parent / "native-display"
# Compile the production helpers without the surrounding IOKit/PAS dependencies.
src = (root / "X1ECdspPas.h").read_text()
start = src.index("static int voteRails(")
end = src.index("static void voteBusAndXo(", start)
test = r"""
#include "QcomRpmh.h"
#include <cassert>
#include <cstdio>

static QcomRpmhResource gCx{}, gMx{}, gNsp{};
static struct { bool va; } gRscW{true};
static struct { unsigned voteDone; } gPas{};
static bool lookupRails() { return true; }
static void IOLog(const char *, ...) {}
static unsigned calls, expected, version;
static bool ack;
static int status;

static int rpmhSendLocked(const uint32_t *addr, const uint32_t *val,
                          unsigned count, bool *done) {
    ++calls;
    assert(count == expected);
    auto layout = qcom_rsc_layout(version << 16);
    QcomRpmhWrite writes[20]{};
    unsigned n = qcom_rpmh_active_request(&layout, 1, addr, val, count, writes, 20);
    assert(n > 0);
    unsigned mask = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned cmd = layout.tcs_stride + i * layout.cmd_stride;
        for (unsigned j = 0; j < n; ++j) {
            if (writes[j].offset != cmd + layout.cmd_addr) continue;
            uint32_t a = writes[j].value;
            assert(j + 1 < n && writes[j + 1].offset == cmd + layout.cmd_data);
            uint32_t v = writes[j + 1].value;
            if (a == gCx.address) { mask |= 1; assert(v == (count == 3 ? 5 : 0)); }
            else if (a == gNsp.address) { mask |= 2; assert(v == (count == 3 ? 9 : 0)); }
            else { assert(a == gMx.address && count == 3 && v == 7); mask |= 4; }
        }
    }
    assert(mask == (count == 3 ? 7u : 3u));
    *done = ack;
    return status;
}
""" + src[start:end] + r"""
int main() {
    gCx.address = 0x30004;
    gMx.address = 0x30008;
    gNsp.address = 0x3000c;
    for (version = 2; version <= 3; ++version) {
        expected = 3;
        status = 0;
        ack = true;
        assert(voteRails(5, 7, 9) == 0 && gPas.voteDone);
        expected = 2;
        for (unsigned state = 0; state < 3; ++state) {
            status = state == 2 ? -22 : 0;
            ack = state == 0;
            gPas.voteDone = !ack;
            releaseCdspProxyRails();
            assert(gPas.voteDone == unsigned(ack));
        }
    }
    assert(calls == 8);
    puts("PASS: RPMh v2/v3 acquire, release, missing acknowledgement and error");
}
"""
with tempfile.TemporaryDirectory() as work:
    flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    subprocess.run([os.environ.get("CC", "cc"), *flags, "-c", rpmh / "QcomRpmh.c",
                    "-o", "rpmh.o"], cwd=work, check=True)
    Path(work, "test.cpp").write_text(test)
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", *flags, "-I", rpmh,
                    "test.cpp", "rpmh.o", "-o", "test"], cwd=work, check=True)
    subprocess.run(["./test"], cwd=work, check=True)
