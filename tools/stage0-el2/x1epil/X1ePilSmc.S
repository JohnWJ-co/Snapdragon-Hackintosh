// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SMCCC64 helper and cache flush helper for x1epil.efi (EL1 only).
// No GPL code copied; follows Arm SMCCC64 and QcomScm.h conventions.

.text
.align 3

.global X1ePilSmcCall
X1ePilSmcCall:
  // Args: x0=fn, x1=arginfo, x2=a0, x3=a1, x4=a2, x5=a3, x6=session, x7=out_x1_ptr
  stp   x19, x20, [sp, #-16]!
  mov   x19, x7
  smc   #0
  cbz   x19, 1f
  str   x1, [x19]
1:
  ldp   x19, x20, [sp], #16
  ret

.global X1ePilReadCurrentEl
X1ePilReadCurrentEl:
  mrs   x0, CurrentEL
  lsr   x0, x0, #2
  ret

.global X1ePilReadCntPct
X1ePilReadCntPct:
  isb
  mrs   x0, cntpct_el0
  ret

.global X1ePilReadCntFrq
X1ePilReadCntFrq:
  mrs   x0, cntfrq_el0
  ret

.global X1ePilCleanInvRange
X1ePilCleanInvRange:
  // Args: x0=addr, x1=len
  cbz   x1, 3f
  mrs   x2, ctr_el0
  ubfx  x2, x2, #16, #4
  mov   x3, #4
  lsl   x3, x3, x2          // D-cache line bytes
  sub   x4, x3, #1
  add   x5, x0, x1
  bic   x0, x0, x4
2:
  dc    civac, x0
  add   x0, x0, x3
  cmp   x0, x5
  b.lo  2b
  dsb   sy
  isb
3:
  ret
