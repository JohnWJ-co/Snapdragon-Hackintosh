// SPDX-License-Identifier: MIT
// Marks the steps that put the hardware to sleep in the kernel log, each on disk before the next one runs. The drive is still awake here, so
// after a power loss the log on disk ends at the step that caused it (debug.x1e_klog_kept).
#pragma once

#include <IOKit/IOLib.h>
#include <stdarg.h>

extern "C" void x1e_klog_flush_now(void);
extern "C" void x1e_klog_sleep_entry(bool entering); // both in X1ENVMeBlock

__attribute__((format(printf, 1, 2))) static inline void x1eSleepStep(const char *fmt, ...)
{
    char text[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    IOLog("[x1e-step] %s\n", text);
    x1e_klog_flush_now();
}
