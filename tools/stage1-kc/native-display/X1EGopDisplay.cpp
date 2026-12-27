// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-metal X1E80100 GOP adaptation of xnulinux's XnuDisplay (BSD-2-Clause-Patent).
// Drives the UEFI GOP framebuffer (0xe4800000, 2944x1840 BGRA8888) via Write-Combining mapping
// with no hosted Linux upcalls or virtio-gpu dependency.
// XnuDisplay: the hosted macOS's display. It is DroidVMDisplay of Droid-VM/macOS-DroidVM (overlay/kext/DroidVMDisplay, BSD-2-Clause-
// Patent) as it stands, renamed: an IOMobileFramebufferLegacy whose scanout is the boot framebuffer (stage 1 below). xnu.ko reserves
// that framebuffer in the boot data and passes it as boot_args Video; Linux reads it for screenshots. There is no virtio-gpu here:
// DroidVMVirtioGpu.h in this directory stands in for the DroidVM board's transport and reports no device, so stage 2 never starts.
//
// The original notes follow.
//
// XnuDisplay: the macOS display of a DroidVM guest, an IOMobileFramebufferLegacy (IOMobileGraphicsFamily) over the firmware
// framebuffer, as AppleParavirtDisplay (AppleParavirtGPUIOGPUFamily, the vma2 display) is over the paravirtual GPU. The family runs
// the swap queue, the user client and the notifications; the driver supplies the hardware hooks AppleParavirtDisplay overrides.
//
// Stage 2: crosvm's virtio-gpu (--virtio-mmio-gpu, /arm-io/virtio-gpu) scans out the swap's surface itself: its pages become a
// guest-handle blob resource, the host blits them to the app's window on each RESOURCE_FLUSH (no copy in the guest). Without the device,
// or for a format it cannot show, stage 1 copies.
//
// Stage 1: the GOP framebuffer the bootloader set up (boot_args Video: PE_Video of the platform) is the scanout. A 16 ms timer takes
// the queued swaps (AppleParavirtDisplay::swap_begin_gated) and the CPU copies the swap's main IOSurface into it, then completes the
// swap. Display attributes, timing and color elements are published as AppleParavirtDisplay::createDisplayAttributes does.
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) expects as many framebuffers as the DisplayPortCount
// of the AppleParavirtGPU services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for them. Apple's
// AppleParavirtGPUIOGPUFamily is not in the collection, so the class of that name here is the nub of that node and the provider
// of the display.
//
// Offsets into IOMobileFramebufferLegacy and its swap requests are those AppleParavirtDisplay of the same kernelcache (kc265)
// uses; the addresses noted are its code (research/re/apd/).
#include "IOMobileFramebufferABI.h"
#include "DroidVMVirtioGpu.h"
#include "X1EDpuTiming.h"
#include "X1EEdpAux.h"
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
#include "X1ETypecPanSnapshot.h"
#endif
#include "X1ETypecDp.h"
#include "X1EUsbRoute.h"
#if X1E_USB4_HANDOFF
#include "../native-usb4/X1EUsb4Reservation.h"
#if !X1E_USB4_PORT2
#include "../native-usb4/X1EUsb4Lease.h"
#endif
#endif
#include "X1EDpuPcc.h"
#include "X1EDpu10Bit.h"
#include "X1ECpuFreq.h"
#include "X1ECpuTopology.h"
#include "X1EMemlat.h"
#include "X1ETsens.h"
#include "X1EYogaEC.h"
#include "X1EAdspSurvey.h"
#include "X1EBattery.h"
#include "X1EAppleSmc.h"
#include "X1EQrtrProbe.h"
#include "X1ESensors.h"
#include "X1EAmbientLight.h"
#include "X1EFastRpcStd.h"
#include "X1EAdspPas.h"
#include "X1EPlatformShared.h"
#include "X1EPowerContract.h"
#include "X1ESleepTrace.h"
#include "X1EBoardPower.h"
#include "X1EEdpLink.h"
#include "X1EIomfbSwapCompat.h"
#include "../native-audio/X1EAudioEngine.h"
#include "../native-video/X1EVpu33Engine.h"
#include "../native-video/X1EVideoParavirt.h"

extern "C" int x1e_boot_wdog_get(void);
extern "C" void x1e_boot_wdog_disarm(void);
extern "C" bool x1e_sleep_enabled(void);
extern "C" void x1e_cpuidle_pause(void);
extern "C" void x1e_cpuidle_resume(void);
extern "C" void (* volatile x1e_klog_flush_fn)(void);
extern "C" int x1e_get_cpu_busy_idle(unsigned int cpu_id, uint64_t *busy_mach, uint64_t *idle_mach);
extern "C" int ml_get_cpu_number(uint32_t phys_id);
extern "C" volatile int32_t x1e_gpu_thermal_max_opp;
#include "X1EDisplayPacing.h"
#include "X1EDpuSlotMap.h"
#include "../native-gpu/X1EScanoutUbwc.h"
#include "../native-gpu/X1ESurfaceFence.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/thread_policy.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/thread_call.h>

extern "C" void proc_selfname(char *, int);

// R1 cursor knobs, live from user space (root): sysctl debug.x1e_cursor_model / debug.x1e_cursor_test; boot-args
// x1e-cursor-model / x1e-cursor-test set their start values.
//   model 0: legacy, set_parameter position + swap origin (both added)
//   model 1: whichever source came last (swap origin, or set_parameter position taken as the surface origin)
//   model 2: swap origin only
//   model 3: set_parameter position only
//   model 4: set_parameter position + (swap origin - set_parameter position) learned at each swap; swap origin until learned
//   test 0: off; 1: opaque 64x64 test square at a fixed place (1440,880) in the cursor buffer; 2: the square at the cursor place
//   regs 0: the diag reads only CTL/LM registers; 1: also read DMA_0/DMA_1 once (a pipe whose clock is off may stall the bus)
static int gX1ECursorModel = 0;
static int gX1ECursorTest = 0;
static int gX1ECursorRegs = 0;
//   fix (bitmask, applied to the DMA cursor pipes at every update): bit 0 SRC_OP_MODE PE_OVERRIDE + SW pixel extension
//   (REQ_PIXELS = the rectangle, as msm programs every pipe); bit 1 QoS/CDP (FETCH_CONFIG, DANGER/SAFE/CREQ LUTs, QOS_CTRL,
//   CDP_CNTL) copied from VIG_0; bit 2 SSPP_CLK_CTRL copied from VIG_0. UEFI only set up VIG_0/VIG_1.
//   bit 3: source split as UEFI runs it (VIG_0/VIG_1 staged on both LM_0 and LM_1, OUT_XY in panel coordinates): one DMA_0
//   rectangle in panel coordinates staged on both mixers. bit 4: VBIF, once: un-halt xin 1/5 (DMA_0/DMA_1) and give them the
//   read limits of xin 0/4 (VIG_0/VIG_1) where theirs are 0.
//   bit 5: CTL_FLUSH bit 17 on every cursor update (4.23c behaviour: whole panel dims while the cursor moves); default is
//   bit 17 only when CTL_LAYER / FETCH_PIPE_ACTIVE change. bit 6: add VIG_0|VIG_1 to a flush that carries bit 17.
static int gX1ECursorFix = 8;   // R1 default: source split (4.23c: DMA_1 on LM_1 alone dims the panel)
//   pipe (with fix bit 3): 0 DMA_0, 1 VIG_2 (an unused pipe of the type UEFI's VIG_0/VIG_1 already show): tells a DMA-pipe
//   problem from a blend-stage problem.
static int gX1ECursorPipe = 0;
// R2 present latch (boot-arg x1e-present-latch, sysctl debug.x1e_present_latch): 1 = with the zero-copy flip (x1e-dpu-flip=2),
// a main swap completes only once the DPU has latched its flip (CTL_FLUSH VIG bits clear at a vsync), so WindowServer never gets
// back, and draws into, the buffer still being scanned out. 0 = complete at once (4.23 and before: Dock flicker).
static int gX1EPresentLatch = 1;
// F0-1b (2026-12-04): R2 answered a non-blocking swap_wait with success while a swap waits for its latch, so that WindowServer
// would not take the display for stuck. If WindowServer reuses buffers on that answer, it draws into the buffer still on screen
// (X1EScanoutSync oldW). sysctl debug.x1e_swapwait_release: 1 = R2 behaviour, 0 = answer such queries honestly (busy).
// 4.25b A/B in one boot (2026-12-04, user video + counters): 1 -> oldW 222 / newW 91 per ~1600 flips, half-drawn and stale frames
// on screen when opening / closing windows; 0 -> both +0 over 1712 flips, no flicker, WindowServer fine. Default 0 since 4.26.
static int gX1ESwapWaitRelease = 0;
// G5/P-4 (UniXNU/GopFramebuffer PR #14): emit IOMobileFramebufferLegacy::relbufinfo_notify_dispatch on swap completion
// so WindowServer knows immediately when buffers are free instead of polling swap_wait.
static int gX1ERelbufInfo = 1;
// P-5: X1EFrameTrace auto-publish period in seconds (0 = on-demand only via debug.x1e_ftrace_publish, 1..60 = periodic).
static int gX1EFtracePeriod = 0;
static int gX1EFtracePublish = 0;
// 4.51: Per-surface GPU write fence tracking (1 = wait only for surface's own GPU fence; 0 = conservative global fence)
static int gX1ESurfaceFence = 1;
// 4.51: Gate periodic 2s/10s VBL IOLog summaries off the hot path by default (0 = off, 1 = on)
static int gX1EVblLog = 0;
static volatile uint32_t gX1EDp0Mirror = 0;
static int gX1EDp0MirrorOpt = static_cast<int>(x1e_typec_dp::kDesktopOptions);
static int gX1EDp0Auto = 0;
static int gX1EExtend = 0;
static int gX1EExternalIrq = 0;
static int gX1EExternalRates = 0;
static uint32_t gX1EDpRecoveries = 0;
static bool gX1ESecondPort = false;
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
static x1e_typec::PanPublisher gTypecSnapshots{};
#endif
static x1e_typec_dp::DpConnectors gX1EDpConnectors{};
static x1e_usb_route::Port gX1EUsbRoutes[x1e_typec_dp::kPortCount]{};      /* gX1EBattLock */
static x1e_usb_route::Saved *gX1EUsbSaved[x1e_typec_dp::kPortCount]{};     /* Dp0State.lock, or gX1EBattLock while there is none */
#if X1E_USB4_HANDOFF
static x1e_usb4::ReservedPan gUsb4Pan{};
#if !X1E_USB4_PORT2
static x1e_usb4::Port0Peer gUsb4DisplayLease{};
#endif
#endif
static char *gX1EDp0DpuDump = nullptr;   // allocated on first ctl=13/15 (keeps __DATA small)
static constexpr size_t kX1EDp0DpuDumpCap = 6144u;
// 4.53 (G4e): UBWC 4.0 compressed scanout mode (0=off/linear, 1=kernel 3-band pattern, 2=Sidecar UBWC BO)
static int gX1EDpuUbwc = 0;

extern "C" uint64_t mach_continuous_time(void);

extern "C" {
// ArmCpu GICv3 SPI attach (provided by ArmCpu kext in KC; BSD-2-Clause-Patent UniXNU)
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                  uint32_t *readback, uint64_t *router);
}

enum {
    LINUX64_FB_FRAME = 1,
    LINUX64_FB_CURSOR_MOVE = 2,
    LINUX64_FB_CURSOR_IMAGE = 3,
    LINUX64_FB_SCANOUT = 4,
};
struct linux64_fb_update {
    unsigned int op;
    int x, y;
    unsigned int visible, w, h, hot_x, hot_y, stride, refresh_hz;
    const void *pixels;
};
struct xnudrm_scanout {
    uint32_t iosurface_id, client, handle, width, height, bytes_per_row;
    uint64_t offset, published;
};

extern "C" task_t kernel_task;
extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);   // machine_routines.h declares it to the kernel's own files only
static inline void linux64_fb_update(const void *) { __builtin_arm_dsb(0xf); }

// Verified against vma2 AppleParavirtDisplay and IOMobileFramebufferLegacy in 26C60.
// The swap request's surface array and queue links moved by different amounts.
#ifdef X1E_IOMFB_26C60
static constexpr size_t kCurrentSwap = 8192;
static constexpr size_t kSwapQueueFirst = 8200;
static constexpr size_t kSwapQueueLast = 8208;
static constexpr size_t kDisplayWidth = 8624;
static constexpr size_t kDisplayHeight = 8628;
static constexpr size_t kOnScreenSwapID = 8636;
static constexpr size_t kSystemPowerState = 8652;
static constexpr size_t kAPIPowerState = 8656;
static constexpr size_t kHardwarePowered = 8660;
static constexpr size_t kSwapInfoHeld = 9114;
static constexpr size_t kSwapLayers = 1144;
static constexpr size_t kSwapDropReasons = 1164;
static constexpr size_t kSwapInfoA = 1072;
static constexpr size_t kSwapInfoB = 1136;
static constexpr size_t kSwapRequestID = 1140;
static constexpr size_t kSwapMainSurface = 3336;
static constexpr size_t kSwapNext = 4040;
static constexpr size_t kSwapPrev = 4048;
static constexpr size_t kSwapRecordID = 216;
static constexpr size_t kBrightnessOffsetDelta = 96;
#else
// macOS 27.2 offsets. The addresses in these comments are those of the 26.5 collection where each was first found; k27/TODO.md
// names the same instruction of the same function in 27's.
// IOMobileFramebufferLegacy (instance 0x1de0)
static constexpr size_t kCurrentSwap = 6720;       // the swap being programmed (swap_begin_gated 0x...dba5c, clean_queue_gated)
static constexpr size_t kSwapQueueFirst = 6728;    // TAILQ head of the pending swaps
static constexpr size_t kSwapQueueLast = 6736;     // its tqh_last
static constexpr size_t kDisplayWidth = 7152;      // display_width() / display_height() (set_digital_out_mode block 0x...d6a60)
static constexpr size_t kDisplayHeight = 7156;
static constexpr size_t kOnScreenSwapID = 7164;
static constexpr size_t kSystemPowerState = 7180;  // u32: setPowerState's state (do_power_state_change_action_gated, request type 0)
static constexpr size_t kAPIPowerState = 7184;     // u32: setAPIPowerState's state (power_state_change_interrupt, request type 1)
static constexpr size_t kHardwarePowered = 7188;   // u32: the display is powered ("PowerStates-Cntr" in swap_wait_gated's report); with
                                                   // kHardwareStarted set, swap_wait fails kIOReturnOffline while it is 0 (0x...2d1e4)
static constexpr size_t kSwapInfoHeld = 7634;      // u16: swap info notifications are held (notify_swap_done_gated 0x...d9430)
// +264, which AppleParavirtDisplay's notify_swap_done_gated reads as the swap info's time (0x...d93f0), is the family's last VBL
// time (note_vbl_ISR). It is no longer written here: the swap's completion time is fSwapDoneTime.
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 984;         // bit 0: main surface, bit 1: cursor surface (program_hardware_gated 0x...db858)
static constexpr size_t kSwapDropReasons = 1004;    // programmed when nothing but bit 3 is set, else dropped (swap_begin_gated 0x...dbac0)
static constexpr size_t kSwapInfoA = 912;         // swap info words 3 and 4 (notify_swap_done_gated 0x...d93f4)
static constexpr size_t kSwapInfoB = 976;
static constexpr size_t kSwapRequestID = 980;
static constexpr size_t kSwapMainSurface = 2944;   // layer i's surface at + 8 * i
static constexpr size_t kSwapNext = 3384;          // TAILQ entry of the queue
static constexpr size_t kSwapPrev = 3392;
static constexpr size_t kSwapRecordID = 152;
static constexpr size_t kBrightnessOffsetDelta = 0;
#endif
// Shared by both displays. Keeping the LUT outside XnuDisplay saves 1 KiB per
// instance, so the larger 26C60 base still fits the 16 KiB typed allocator.
struct Xr10Table {
    uint8_t bytes[1024] = {};
    constexpr Xr10Table() {
        for (unsigned value = 385; value < 894; ++value)
            bytes[value] = static_cast<uint8_t>((value - 384) / 2);
        for (unsigned value = 894; value < 1024; ++value)
            bytes[value] = 255;
    }
};
static constexpr Xr10Table kXr10ToByte{};

static constexpr size_t kHardwareStarted = 140;
static constexpr unsigned kSwapLayerCount = 4;
// IOMFBNotifyRequest
static constexpr size_t kNotifyAsyncReference = 24;   // OSAsyncReference64 of the user client (do_swap_info_notify_gated 0x...d9370)
static constexpr size_t kNotifyMask = 120;            // which swap info words the client wants; bit 31: as 32-bit halves
static constexpr size_t kNotifyLastTime = 128;        // the time of the previous notification (word 1 is the delta)
// IOAVElement: the element ID and its score (createTimingElementWithDimensionsAndRate 0x...d8974, createColorElementWithDepthAndEDR)
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
bool iomfbSetDisplayRefreshProperties(IOMobileFramebufferLegacy *)
    __asm("__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t swapID, uint64_t time1, uint64_t time2)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
// The family's VBL bookkeeping (docs/iomfb-frameinfo-re.md): count +256, time +264 (get_current_absolute_time), interval +272 (since
// the previous call; the first call converts its argument, a period in ns). clear_up_swap_queue_gated sends those three to the type-5
// (vsync) subscribers; without it the interval is 0 there and swap_notify_dispatch_gated reports 16.67 ms (60 Hz).
void iomfbNoteVBL(IOMobileFramebufferLegacy *, unsigned int periodNs) __asm("__ZN25IOMobileFramebufferLegacy12note_vbl_ISREj");
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");   // protected in IOUserClient.h
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
uint32_t ioSurfaceID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
// IOAVVideoTimingData: per axis (horizontal, vertical) 32 bytes of which total +4, active +8, sync width +12, back porch +16,
// front porch +20, sync rate +24, sync polarity +28, then the pixel clock at +68 (IOAVVideoTimingElement's getters; the element keeps
// the data at +32).
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

// The virtio-gpu of /arm-io/virtio-gpu (crosvm --virtio-mmio-gpu): the DroidVM board's transport (DroidVMVirtioGpu.cpp, exported by
// k27/build-native-display.sh), one control queue shared by the display and the 3D contexts of DroidVMVirtioGpu3D.cpp, which serve
// the GPU's user clients (NativeAdreno's methods 0x7200 on); this class is the display's view of it.
using VirtioGpuHeader = DroidVMVirtioGpu::Header;
using VirtioGpuEntry = DroidVMVirtioGpu::Entry;
struct VirtioGpuRect {uint32_t x, y, width, height;};

class VirtioGpu {
public:
    static constexpr uint32_t kRequestBytes = DroidVMVirtioGpu::MaxCommand;   // a blob's page list: 8 K entries
    static constexpr uint32_t kMaxEntries = (kRequestBytes - 64) / sizeof(VirtioGpuEntry);
    const char *start() {return DroidVMVirtioGpu::start() ? nullptr : "the transport did not start (see virtio-gpu: lines)";}
    bool ready() const {return DroidVMVirtioGpu::ready();}
    uint64_t features() const {return DroidVMVirtioGpu::features();}
    IOReturn command(const void *, uint32_t, const void *extra = nullptr, uint32_t extraSize = 0, bool fenced = true);
    uint64_t commands() const {return droidvm_virtio_gpu_commands;}
};

// Sends a command (and the entries that follow it) and waits for its answer. Fenced, as the iOS board's: the host answers once it has
// done the command; a fenced RESOURCE_FLUSH, once the host's blit to the window has finished (crosvm defers it to the display fence).
// Unfenced, it answers once it has taken the command.
IOReturn VirtioGpu::command(const void *data, uint32_t size, const void *extra, uint32_t extraSize, bool fenced)
{
    if (!ready())
        return kIOReturnNotReady;
    VirtioGpuHeader reply;
    if (fenced)
        return DroidVMVirtioGpu::command(data, size, extra, extraSize, &reply, sizeof(reply));
    uint8_t copy[256];
    if (size < sizeof(VirtioGpuHeader) || size > sizeof(copy))
        return kIOReturnBadArgument;
    memcpy(copy, data, size);
    reinterpret_cast<VirtioGpuHeader *>(copy)->flags &= ~3u;
    uint32_t ticket = 0;
    if (IOReturn status = DroidVMVirtioGpu::post(copy, size, extra, extraSize, sizeof(reply), false, &ticket))
        return status;
    return DroidVMVirtioGpu::wait(ticket, 1000000, &reply, sizeof(reply));
}

class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t extend = 0;
    PE_parse_boot_argn("x1e-ext", &extend, sizeof(extend));
    gX1ESecondPort = extend == 1u || extend == 2u;
    uint32_t irqs = 0;
    PE_parse_boot_argn("x1e-dpu-irq", &irqs, sizeof(irqs));
    gX1EExternalIrq = gX1ESecondPort && irqs == 2u;
    uint32_t rates = 0;
    PE_parse_boot_argn("x1e-dpr", &rates, sizeof(rates));
    gX1EExternalRates = gX1ESecondPort && rates >= 1u && rates <= 2u;
    x1e_typec_dp::gDpFastMode = gX1ESecondPort && rates == 2u ? 1 : 0;   // HBR3 where the sink has a mode HBR2 cannot carry
    gX1EExtend = gX1ESecondPort ? 1 : 0;
    setProperty("DisplayPortCount", gX1ESecondPort ? 2ULL : 1ULL, 32);
    registerService();
    IOLog("XnuDisplay: AppleParavirtGPU on %s, %u display ports\n", provider->getName(), gX1ESecondPort ? 2u : 1u);
    return true;
}

class X1EBacklight;
class XnuDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(XnuDisplay)
public:
    int dp0MirrorCtl(int cmd);   // 5.43: 13 = mirror on, 14 = off, 15 = read-only pipeline dump
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn get_matrix(unsigned int, unsigned long long (*)[3][3]) const override;
    IOReturn set_matrix(unsigned int, unsigned long long const (*)[3][3]) override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    bool are_timings_enabled() const override;
    IOReturn get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) const override;
    IOReturn do_power_state_change_gated() override;
    IOReturn set_parameter(IOMFBParameterName, const unsigned long long *, unsigned int) override;
    IOReturn set_brightness_gated(int) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3, void *param4) override;

private:
    XnuDisplay *fExternalHead = nullptr;
    XnuDisplay *fPanel = nullptr;
    volatile uint32_t fExternalOnline = 0;
    volatile uint32_t fExternalIrqBit = 0;
    void setExternalVsync(bool enabled);
    uint32_t fExternalWidth = 0, fExternalHeight = 0;
    x1e_typec_dp::ExternalIdentity fExternalId{};   // from the sink's EDID; empty mfg = the original CYS panel
    void setExternalPanel(const x1e_typec_dp::Dp0State &link);
    x1e_typec_dp::ExternalTimings fExternalTimings{};
    bool fExternalFast;
    IOReturn switchExternalRate(uint32_t hz);
    void setExternalTiming(const x1e_typec_dp::VideoMode &mode);
    bool createExternalHead(IOService *provider);
    bool startExternalHead(IOService *provider);
    static IOReturn externalLinkGated(OSObject *, void *, void *, void *, void *);
    bool flipExternalLocked(uint32_t iova, uint32_t stride, uint32_t fmt, uint32_t unpack,
                            uint32_t width, uint32_t height);
    // The refresh rate of the timing published (boot-arg droidvm-display-hz, 30 to 240): defaults to 120 Hz, and exposes
    // standard refresh modes up to the host panel's active rate in TimingElements so macOS Display Settings can switch live
    // without jumping to an unsupported higher rate stored in old WindowServer preferences.
    uint32_t fRefreshHz;
    uint32_t fHostMaxHz;
    static constexpr unsigned kMaxTimings = 6;
    uint32_t fTimingCount;
    uint32_t fTimingHz[kMaxTimings];
    // Yoga Slim 7x 14.5-inch OLED 面板真实物理尺寸 (302 x 189 mm)
    static constexpr uint32_t kWidthMM = 302, kHeightMM = 189;
    static constexpr uint32_t kColorID = 100, kTimingID = 1000;  // AppleParavirtDisplay's IDs of its first color and timing element

    bool clean_queue_gated();
    void program_hardware_gated();
    void updateCursor(IOSurface *, int32_t, int32_t);
    IOReturn moveCursor(bool image);
    IOBufferMemoryDescriptor *fCursorPixels;
    IOSurface *fCursorSurface;
    uint32_t fCursorSeed;
    uint32_t fCursorResource, fCursorWidth, fCursorHeight;
    int32_t fCursorX, fCursorY, fCursorOffsetX, fCursorOffsetY;
    uint32_t fCursorCropX, fCursorCropY;
    bool fCursorVisible;
    X1EBacklight *fBacklight = nullptr;
    uint64_t fSwapNits = 0;
    uint32_t fSwapNitsRejected = 0;
    uint32_t fSwapNitsRejectedSeen = 0;
    bool fBacklightEnabled = false;
    void drainBacklightSwap_gated();
    bool fPccEnabled = false;
    uint32_t fPccMode = 0; // 0=off, 1=gamma-2.2 compensated (TrueTone/NightShift), 2=raw linear
    bool fPccActive = false;
    uint32_t fPccMat[3][3] = {{0x08000u, 0, 0}, {0, 0x08000u, 0}, {0, 0, 0x08000u}};
    uint32_t fPccLinDiag[3] = {0x08000u, 0x08000u, 0x08000u};
    uint64_t fStoredMatrix[3][3] = {{1ULL << 32, 0, 0}, {0, 1ULL << 32, 0}, {0, 0, 1ULL << 32}};
    void applyPccLocked(bool enable);
    uint64_t fCursorUpdates, fCursorMoves;
    // R1 cursor diagnostics: the two position sources are kept apart. A swap's layer-1 words (+97/+101) are where the cursor
    // surface's pixel (0, 0) goes; set_parameter(-1) carries its own x/y (semantics measured with debug.x1e_cursor_model).
    uint64_t fCursorParamCount = 0, fCursorSwapPosCount = 0;
    int32_t fCursorDeltaX = 0, fCursorDeltaY = 0;   // swap origin minus the latest set_parameter position, learned at each swap
    bool fCursorDeltaValid = false;
    uint8_t fCursorLastSrc = 0;                     // 0: the latest position came with a swap, 1: with set_parameter
    int32_t fCursorLastCx = 0, fCursorLastCy = 0;   // what the last cursor update placed (panel pixels, glyph top-left)
    void cursorOriginLocked(int32_t &cx, int32_t &cy);
    void noteCursorSwapPosLocked(int32_t x, int32_t y);
    void publishCursorDiag();
public:
    void cursorKnobChanged();
    void runDpu90HzSwitchAsync(bool to90);
    bool triggerDpu90HzSwitch(bool to90);
    int dpu90HzState() const { return __atomic_load_n(&fDpu90HzState, __ATOMIC_ACQUIRE); }
    void setDpuUbwcMode(int mode);
    int runDpu10BitSelfTest(int mode);
    IOReturn triggerTracePublish(int mode);
    IOReturn setTraceEnabled(bool enable);
    bool traceEnabled() const { return __atomic_load_n(&fTraceOn, __ATOMIC_ACQUIRE); }
    uint32_t tracePublishedSeq() const { return __atomic_load_n(&fTracePublishedSeq, __ATOMIC_RELAXED); }
private:
    bool copySurface(IOSurface *, bool refresh = false);
    bool scanOut(IOSurface *);
    struct ScanoutResource;
    ScanoutResource *scanoutResource(IOSurface *, uint32_t format);
    bool releaseResource(ScanoutResource &);
    void requestCopy(IOSurface *, bool refresh, uint64_t work = 0);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *);
    void releaseSurfaceMaps();
    void stopCopies();
    bool createDisplayAttributes();
    void scheduleNextVBL();
    void vblTick(uint64_t hwTs);
    static void vblFired(OSObject *, IOTimerEventSource *);
    static void vblIrqAction(OSObject *, IOInterruptEventSource *, int);
    static void dpuVsyncIrqHandler(void *ctx);

    struct SwapInfo {   // IOMobileFramebufferLegacy::SwapInfoBlob as AppleParavirtDisplay fills it (48 bytes)
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 16;
    void flushSwapInfoRing_gated();

    // Stage 2: the blob resources of the last surfaces shown (WindowServer swaps a few framebuffers in turn), each holding its
    // surface retained and its memory prepared (the host reads the pages) until RESOURCE_UNREF.
    struct ScanoutResource {
        IOSurface *surface;
        IOMemoryDescriptor *memory;
        uint64_t offset, used;
        uint32_t id, format, width, height, stride;
    };
    static constexpr unsigned kScanoutResources = 8;
    VirtioGpu fGpu;
    ScanoutResource fResources[kScanoutResources];
    VirtioGpuEntry *fEntries;   // a blob's page list being built (copy thread)
    uint64_t fResourceClock, fFlushes, fFlushNs, fFlushMaxNs;
    uint64_t fLastFrameTime, fFrameGapMaxNs, fHitches;   // main frames apart by 50 to 500 ms (a still screen is longer)
    uint64_t fSecondStart, fSecondFrames, fPeakFps;      // main frames in each second, the most of a report's seconds
    // Scheduling latency in the guest: the copy thread from its wakeup to running, the VBL timer past its period.
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    uint64_t fSwapDoneTime = 0;   // the completing swap's time, for notify_swap_done_gated
    // A BGRA surface of another size than the framebuffer (a scaled mode: the display advertises layer scaling) is scaled to fill
    // it, nearest neighbour, as a display controller would: source column per framebuffer column, made for fXMapSourceWidth.
    uint32_t *fXMap = nullptr;
    uint64_t fXMapSourceWidth = 0, fScaledCopies = 0;
    // boot-arg xnudisplay-vbl-hold=1: a main frame's swap info that arrives early waits for the next VBL tick (the 11-27 pacing).
    // Default 0: sent at once, so WindowServer's next frame need not wait a tick (measured 2-tick cadence, 45 fps at 90 Hz, with it).
    uint32_t fVBLHold = 0;
    // xcm-early-scheduled=1 (XnuCpuMetal's waitUntilScheduled returns before the GPU is done): a main swap's surface is written back
    // after the swap, so its copy waits until the surface's seed moves past the one seen at the swap (or kSeedWaitTicks VBLs).
    // Copying at the swap showed the buffer's older frame (window drag: 192 of 499 steps went backwards).
    bool fWaitSeed = false, fPendingCopy = false;
    uint32_t fPendingSeed = 0, fPendingTicks = 0;
    uint64_t fPendingWork = 0, fSeedWaitCopies = 0, fSeedWaitTimeouts = 0;
    static constexpr uint32_t kSeedWaitTicks = 3;
    // While a copy is pending, its surface's seed is polled every kSeedPollUs on the work loop: the copy starts as soon as the
    // write-back lands rather than at the next VBL. fPendingSince is the first pending frame's arrival, kept while newer frames
    // supersede it, so a fast drag cannot keep the screen waiting: after kSeedWaitTicks refreshes the newest surface is copied anyway.
    IOTimerEventSource *fSeedPoll = nullptr;
    uint64_t fPendingSince = 0;
    static constexpr uint32_t kSeedPollUs = 1000;
    // xcm-zero-copy=1 (docs/zero-copy-plan.md step 3, with xcm-early-scheduled): a pending main frame XnuCpuMetal published
    // through XnuDrm after its swap is not copied: the host gets where it is (LINUX64_FB_SCANOUT) and the viewer imports it.
    // The plugin writes the IOSurface back just before it publishes, so a written surface waits up to kPublishWaitNs for it.
    bool fZeroCopy = false, fLastWasScanout = false;
    IOService *fDrm = nullptr;
    IOService *fAdrenoSvc = nullptr;
    bool fInvalLines = false;
    uint64_t adrenoLastFence();
    uint32_t adrenoFreqMHz();
    void adrenoScanMark(uint64_t pa, uint32_t mode);
    bool adrenoWaitFence(uint64_t fence, uint64_t timeoutNs = 15000000ULL, uint32_t *outWaitUs = nullptr);
    bool adrenoQuerySurfaceFence(uint64_t firstPa, x1e_gpu::X1ESurfaceFenceReply *out);
    bool adrenoLookupScanoutUbwc(uint32_t sid, x1e_gpu::X1EScanoutUbwcLookup *out);
    void adrenoSetScanoutUbwc(bool enabled);
    uint64_t lookupDpuSlotPa(IOSurface *surface);
    bool captureSurfacePhase1(IOSurface *surface, uint64_t gpuFence, bool refresh = false, bool ready = false);
    bool flushDirtyToScanout(bool publish = true);
    uint32_t fPendingSid = 0;
    uint64_t fPendingSwapTime = 0, fWrittenSince = 0, fScanouts = 0, fScanoutCopies = 0;
    static constexpr uint64_t kPublishWaitNs = 3000000;
    bool lookupScanout(uint32_t sid, xnudrm_scanout *out);
    static void seedPollFired(OSObject *, IOTimerEventSource *);
    bool checkPendingCopy_gated(bool atVBL);
    // Swap timing (reported every 2 s with main frames): VBL ticks between main frames, when in its tick each one arrives,
    // and WindowServer's blocking swap_waits, to find where a frame loses a tick.
    // G0 frame trace v2 (boot-arg x1e-ftrace=1, docs/handbook/08-gpu-display.md): one record per main frame with the time it was
    // submitted, programmed, ready (GPU fence passed), presented (DPU flip / scanout written), DPU INTF frame counter,
    // VBL arrival offset, GPU fence wait duration, active GPU OPP MHz, and status flags.
    static constexpr uint16_t kTraceFlagFlipped    = 1u << 0;
    static constexpr uint16_t kTraceFlagLateWork   = 1u << 1;
    static constexpr uint16_t kTraceFlagGpuTimeout = 1u << 2;
    static constexpr uint16_t kTraceFlagCopyFailed = 1u << 3;
    struct FrameTraceRecord {
        uint32_t seq;          // main frame number (1, 2, ...)
        uint32_t tick;         // VBL tick the frame was programmed on
        uint64_t submitNs;     // swap_submit, ns since boot (the programming time when the submit was not seen)
        uint32_t programUs;    // program_hardware_gated, after submit
        uint32_t readyUs;      // GPU work complete (fence done / Phase1 capture), after submit (0: not yet)
        uint32_t presentUs;    // DPU flip / scanout written, after submit (0: merged into a later frame or not shown)
        uint32_t hwFrame;      // INTF_FRAME_COUNT at present (0: no DPU counter)
        uint32_t vblOffsetUs;  // program_hardware_gated offset from last VBL tick (us)
        uint32_t gpuWaitUs;    // time spent waiting for GPU fences for this frame (us)
        uint16_t gpuMHz;       // GPU OPP frequency sampled on present (MHz)
        uint16_t flags;        // kTraceFlag*
        uint32_t vblPeriodUs;  // active VBL period (us, e.g. 16667 or 11111)
    };
    static_assert(sizeof(FrameTraceRecord) == 48, "frame trace v2 record layout is read by tools/frame-pacing/report.py");
    struct FrameTraceHeader {
        uint32_t magic;        // 'X1FT'
        uint16_t version;      // 2
        uint16_t recordSize;   // 48
        uint32_t refreshHz;    // VBL grid rate
        uint32_t panelMilliHz; // measured panel rate (0: unknown)
        uint32_t count;        // records that follow, oldest first
        uint32_t lastSeq;
        uint32_t merged;       // frames never presented on their own since boot
        uint32_t reserved;
    };
    static IOReturn tracePublishGated(OSObject *owner, void *arg0, void *, void *, void *);
    static IOReturn traceEnableGated(OSObject *owner, void *arg0, void *, void *, void *);
    static constexpr uint32_t kTraceRecords = 512, kTraceBins = 256, kTraceNoPending = 0xffffffffu;
    bool fTraceOn = false;
    FrameTraceRecord *fTrace = nullptr;
    uint32_t fTraceSeq = 0;
    uint32_t fTraceCurrent = kTraceNoPending;            // ring index of the frame being programmed (work loop only)
    volatile uint32_t fTracePending = kTraceNoPending;   // ring index of the frame ready and waiting for its present
    uint64_t fTraceLastPresentNs = 0;
    uint32_t fTraceLastHwFrame = 0, fTraceMerged = 0, fTracePublishedSeq = 0;
    uint32_t fTraceIntervalBins[kTraceBins] = {};   // present-to-present, 0.25 ms bins (last bin: 63.75 ms and above)
    uint32_t fTraceLatencyBins[kTraceBins] = {};    // submit-to-present, same bins
    uint32_t fTraceHwFrames[6] = {};                // panel frames between consecutive presents: 0, 1, 2, 3, 4, 5+
    void traceProgram(uint64_t submitted, uint64_t now, uint32_t vblOffsetUs);
    void traceReady(bool captured);
    void traceReadyAtFlip(uint32_t gpuWaitUs);
    void traceSkipped(uint32_t gpuWaitUs, uint16_t reason);
    void tracePresent(bool flipped = false, bool lateWork = false, uint32_t gpuWaitUs = 0);
    void tracePublish(bool summary);
    void publishDpuDiagProperties_gated();
    uint64_t fLastTickTime = 0, fLastMainTick = 0;
    uint32_t fGapTicks[6] = {}, fPhase2ms[9] = {}, fTimingFrames = 0;
    uint64_t fWaitBlocking = 0, fWaitBlockingNs = 0, fWaitBlockingMaxNs = 0, fWaitBusy = 0, fWaitCalls = 0;
    uint64_t fLastVSyncStamp;                                                // monotonic VBL-grid timestamp of last dispatched main SwapInfo
    bool fCurrentSwapIsMain;                                                 // true while completing a main-desktop swap inside program_hardware_gated
    uint64_t fSubmitTime[16], fFenceWaits, fFenceWaitNs, fFenceWaitMaxNs;   // diagnostic: swap submitted -> programmed (IOSurface fences)
    // A swap's GPU work: the 3D submissions made before it (droidvm_virtgpu_submitted at swap_submit). The host reads the surface for
    // the screen in another context, which does not wait for the guest's renderers: shown before that work has finished, a frame came
    // out half drawn (the wallpaper twitched). The copy thread waits for it; the waits, their time and the ones given up after 200 ms.
    uint64_t fSubmitWork[16], fCopyWork, fGpuWaits, fGpuWaitNs, fGpuWaitMaxNs, fGpuLate;
    uint32_t fScanoutResource;
    unsigned fScanoutFailures;

    PE_Video fVideo;
    IOMemoryMap *fScanoutMap;
    uint8_t *fHalfToByte;     // 'RGhA' surfaces: the 8-bit value of each half float >> 2 (a channel), clamped to [0, 1]
    uint16_t *fRow;           // one 'RGhA' row
    uint32_t *fLine;          // one converted row, written to the scanout at once (it is write-combined)
    uint64_t fRowBytes;
    uint8_t *fScanout;
    uint8_t *fShadow = nullptr;
    size_t fShadowSize = 0;
    uint32_t fRenderScale = 1;
    uint32_t fRenderWidth = 0, fRenderHeight = 0;
    uint32_t fPanelWidth = 0, fPanelHeight = 0, fNotchMode = 0;
    IOLock *fScanoutLock = nullptr;
    uint32_t *fSwCursor = nullptr;   // cropped premultiplied BGRA cursor (up to 128x128)
    uint32_t fSwCursorW = 0, fSwCursorH = 0;
    int32_t fDrawnCursorX = 0, fDrawnCursorY = 0;
    uint32_t fDrawnCursorW = 0, fDrawnCursorH = 0;
    bool fDrawnCursorValid = false;
    void writeScaledRow(uint32_t ry, uint32_t x0, uint32_t x1);
    void writeScaledRowBuf(uint32_t ry, uint32_t x0, uint32_t x1, uint64_t *rowBuf);
    void copyStripe(uint32_t stripeIdx);
    static void stripeWorkerMain(void *arg, wait_result_t);
    static constexpr uint32_t kCopyStripes = 4u;
    struct StripeWorkerArg {
        XnuDisplay *self;
        uint32_t idx;
    };
    StripeWorkerArg fStripeArgs[kCopyStripes] = {};
    IOLock *fStripeLock = nullptr;
    uint64_t *fWorkerRowBuf[kCopyStripes] = {};
    uint32_t *fWorkerLine[kCopyStripes] = {};
    uint32_t *fWorkerSrcLine[kCopyStripes] = {};
    uint16_t *fRowDirtyX0 = nullptr;
    uint16_t *fRowDirtyX1 = nullptr;
    uint16_t *fPendingDirtyX0 = nullptr;
    uint16_t *fPendingDirtyX1 = nullptr;
    uint16_t *fFlushDirtyX0 = nullptr;
    uint16_t *fFlushDirtyX1 = nullptr;
    bool fFlushPending = false;
    size_t fWorkerSrcLineBytes = 0;
    const uint8_t *fStripeSrc = nullptr;
    uint64_t fStripeRowBytes = 0;
    uint64_t fStripeSrcWidth = 0;
    uint64_t fStripeSrcHeight = 0;
    bool fStripeScaled = false;
    bool fStripeB3A8 = false;
    bool fStripeStop = false;
    uint32_t fStripeGen = 0;
    uint32_t fStripeWorkersRunning = 0;
    volatile uint32_t fStripeDone = 0;
    volatile uint32_t fStripeDirty = 0;
    void restoreSwCursorLocked();
    void drawSwCursorLocked();
    void blitSwCursorLocked();
    void initDpuVsync();
    void initDpuVsyncIrq();
    void probeDisplaySmmuReadOnly();
    void dumpDpuEdpTimingReadOnly();
    static IOReturn applyActiveRefreshGated(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
    void updateG5RateAndUnderrun_gated();
    void initDpuSmmuStage1();
    void probeDpuUbwcRegs();
    void revertDpuSmmuToBypass(const char *reason, uint32_t fsr);
    bool dpuDirectFlip(IOSurface *surface, bool refresh, const x1e_gpu::X1EScanoutUbwcLookup *prelooked,
                       bool &retry);
    void dpuShowBootFbForCopy(uint32_t srcW, uint32_t srcH);
    void uploadHwCursorGlyphLocked();
    bool ensureUbwcTestBuffer();
    void programVig01UbwcLocked(uint32_t iova, uint32_t pixelOffset, uint32_t pixelStride, uint32_t metaStride);
    void programVig01LinearLocked(uint32_t iova, uint32_t stride, uint32_t srcFmt = 0u, uint32_t unpack = 0u);
    bool ensureFp16ScanoutBufs();
    void publishDpu10BitState();
    void dpuUpdateHwCursorLocked();
    void checkPresentLatch_gated(uint64_t hwTs);
    uint32_t dpuCursorCtlLocked(uint32_t layer0, uint32_t layer1, uint32_t fetchAct);
    void dpuCursorPipeExtrasLocked(uint32_t base, uint32_t w, uint32_t h);
    volatile uint32_t *dpuVbif();
    IOMemoryMap *fDpuVbifMap = nullptr;
    bool fDpuVbifFixDone = false;
    void waitDpuSafeBeam(uint32_t dirtyY0, uint32_t dirtyY1);
    IOMemoryMap *fDpuMap = nullptr;
    volatile uint32_t *fDpuMdp = nullptr;
    IOMemoryMap *fMdssMap = nullptr;
    volatile uint32_t *fMdssBase = nullptr;
    IOInterruptEventSource *fDpuVblSource = nullptr;
    // G4b/G4c: APPS SMMU CB4 in-place Stage-1 translation + VIG0/VIG1 CTL0 zero-copy flip + DMA0/DMA1 hw cursor
    // (page-table layout inspired by BSD-2-Clause-Patent UniXNU-j716f J716fDpuScanout/J716fDpuSmmu).
    static constexpr uint32_t kDpuSmmuWindow      = 0x10000000u;
    static constexpr uint32_t kDpuSmmuSlots       = 4u;
    static constexpr uint32_t kDpuSmmuSlotBytes   = (32u << 20);
    static constexpr uint32_t kDpuSmmuSlotL3s     = (kDpuSmmuSlotBytes >> 21); // 16 L3 pages per 32 MiB slot
    static constexpr uint32_t kDpuCursorIova      = 0x18000000u;               // L2[192] -> page 66 (16 x 4K = 64 KiB)
    static constexpr uint32_t kDpuSmmuTotalPages  = 2u + kDpuSmmuSlots * kDpuSmmuSlotL3s + 1u; // 67 pages = 268 KiB
    static constexpr uint32_t kExternalWindow = 0x20000000u;
    static constexpr uint32_t kExternalSlotBytes = 64u << 20;   // 5120x3200x4 = 62.5 MiB
    static constexpr uint32_t kExternalTables = kDpuSmmuSlots * (kExternalSlotBytes >> 21);
    uint32_t slotBytes() const { return fPanel ? kExternalSlotBytes : kDpuSmmuSlotBytes; }
    static_assert(kExternalWindow >= kDpuCursorIova + (2u << 20) &&
                  (kExternalWindow >> 21) + kExternalTables <= 512u, "external DPU slots");
    static constexpr uint32_t kDpuSmmuFaultMask   = 0xC00001FEu;
    struct DpuFlipSlot {
        IOSurface *surface = nullptr;
        IOMemoryDescriptor *mem = nullptr;
        bool ownsMemRef = false;
        bool isUbwc = false;
        uint32_t iova = 0;
        uint32_t rowBytes = 0;
        uint32_t pixelOffset = 0;
        uint32_t metaStride = 0;
        uint64_t base = 0;
        uint64_t size = 0;
        uint64_t lastUsed = 0;
        uint64_t pa0 = 0;               // F0-1: first physical page (scanout write watch key)
    };
    uint32_t fDpuFlipMode = 0;          // boot-arg x1e-dpu-flip: 0=off, 1=CB4 S1 only, 2=zero-copy VIG0/1 flip
    bool fDpuSmmuReady = false;
    bool fDpuCursorReady = false;       // G4c: DMA_0/DMA_1 hardware cursor active
    bool fDpuCursorLeftOn = false;
    bool fDpuCursorRightOn = false;
    IOMemoryMap *fDpuSmmuMap = nullptr;
    volatile uint32_t *fDpuCb = nullptr; // CB4 MMIO VA (0x15084000)
    IOBufferMemoryDescriptor *fDpuPtDesc = nullptr;
    uint64_t *fDpuStagedMap = nullptr;
    uint64_t *fDpuPtVa = nullptr;       // 67 contiguous 4K pages: page 0=L1, 1=L2, 2..65=L3 slots, 66=L3 cursor
    uint64_t fDpuPtPa = 0;
    IOBufferMemoryDescriptor *fDpuCursorDesc = nullptr;
    uint32_t *fDpuCursorVa = nullptr;   // 128x128 BGRA8 premultiplied cursor buffer (64 KiB, IOVA 0x18000000)
    uint64_t fDpuCursorPa = 0;
    uint32_t fDpuCursorFmt = 0x000237FFu;
    uint32_t fDpuCursorUnpack = 0x03020001u;
    uint32_t fDpuCtlLayer0Orig = 0;
    uint32_t fDpuCtlLayer1Orig = 0;
    uint32_t fDpuCtlFetchActOrig = 0x30000u;
    uint32_t fDpuCtlLayer0Cur = 0;     // last CTL_LAYER / FETCH_PIPE_ACTIVE the cursor path flushed (R1: CTL flush only on change)
    uint32_t fDpuCtlLayer1Cur = 0;
    uint32_t fDpuCtlFetchActCur = 0x30000u;
    uint32_t fDpuCtlFlushes = 0;       // cursor updates that carried CTL_FLUSH bit 17
    uint32_t fDpuCbSavedSctlr = 0;
    uint32_t fDpuCbSavedRegs[5] = {};   // TTBR0_LO, TTBR0_HI, TCR2, TCR, MAIR0
    uint32_t fDpuBootAddr = 0xE4800000u;
    uint32_t fDpuBootStride = 0x2E00u;
    uint32_t fDpuVigOrigFmt = 0x000237FFu;
    uint32_t fDpuVigOrigUnpack = 0x03020001u;
    uint32_t fDpuVigOrigOp = 0x80000000u;
    uint32_t fDpuVigOrigUbwc = 0xC0000101u;
    uint32_t fDpuVigOrigFetch = 0x00000087u;
    bool fDpuVigIsUbwc = false;
    bool fDpu10BitEnabled = false;
    uint32_t fDpuVigCurFmt = 0x000237FFu;
    uint32_t fDpuVigCurUnpack = 0x03020001u;
    bool fDpuVigIsXr10 = false;
    uint64_t fDpu10BitFlips = 0, fDpuXr10Flips = 0, fDpuFp16Flips = 0;
    IOBufferMemoryDescriptor *fDpuFp16Desc[2] = {nullptr, nullptr};
    uint8_t *fDpuFp16Va[2] = {nullptr, nullptr};
    uint32_t fDpuFp16BufIdx = 0;
    bool fDpuUbwcSynced = false;
    uint64_t fDpuUbwcFlips = 0, fDpuLinearFlips = 0, fDpuUbwcHits = 0, fDpuUbwcMisses = 0, fDpuUbwcFallbacks = 0;
    uint64_t fDpuUbwcUnderrunBase = 0;
    IOBufferMemoryDescriptor *fDpuUbwcTestDesc = nullptr;
    DpuFlipSlot fDpuSlots[kDpuSmmuSlots];
    uint64_t fDpuSlotClock = 0;
    int fDpuActiveSlot = -1;
    int fDpuPrevSlot = -1;
    uint64_t fDpuFlips = 0, fDpuFlipMaps = 0, fDpuFlipFallbacks = 0, fDpuHwCursorUpdates = 0;
    // 4.75: scaled modes (System Settings > Displays "looks like" / non-native resolutions). WindowServer hands over surfaces
    // whose size is not the panel's; the VIG pipes do not scale, so those frames go through the CPU copy path (nearest-neighbour
    // scaling into the GOP framebuffer) and VIG_0/VIG_1 scan that framebuffer out until a panel-sized surface comes back.
    bool fDpuOnBootFb = false;
    uint32_t fDpuScaledW = 0, fDpuScaledH = 0;            // source size of the current scaled mode (0: native)
    uint32_t fDpuLastFbW = 0, fDpuLastFbH = 0, fDpuLastFbFmt = 0;   // last surface direct flip refused
    uint64_t fDpuScaledEnters = 0, fDpuScaledFrames = 0;
    // 4.76: the hardware cursor glyph as uploaded (scaled by panel / source size in a scaled mode, so its size and hotspot match)
    uint32_t fHwGlyphW = 0, fHwGlyphH = 0, fHwGlyphSrcW = 0, fHwGlyphSrcH = 0;
    // 4.78 diag: the first bytes of the last swap that carried the cursor layer, and that cursor surface's size
    uint8_t fCursorSwapRaw[256] = {};
    uint32_t fCursorSurfW = 0, fCursorSurfH = 0;
    uint32_t fDpuIntfOff = 0;
    uint32_t fDpuVTotal = 0;        // total lines per frame (INTF_VSYNC_PERIOD_F0 / hsync period)
    uint32_t fDpuVStart = 0;        // first active line (INTF_DISPLAY_V_START_F0 / hsync period)
    uint32_t fDpuMilliHz = 0;       // panel refresh measured from INTF_FRAME_COUNT, in mHz
    IOLock *fDpuCtlLock = nullptr;  // leaf lock guarding CTL_0 (0x15000) writes
    uint32_t fDpu90HzMode = 0;      // boot-arg x1e-dpu-90hz: 0=off(60Hz), 1=desktop auto-switch, 2=90Hz
    uint32_t fDpu90HzMinMilliHz = 89900u;
    uint32_t fDpu90HzMaxMilliHz = 90100u;
    volatile int fDpu90HzState = 0; // 0=60Hz, 1=switching, 2=90Hz active, -1=reverted/locked
    bool fDpu90HzPending = false;
    thread_call_t fDpu90HzCall = nullptr;
    IOCommandGate *fDpuRefreshGate = nullptr;
    uint32_t fDpuRateWinStartFrame = 0;
    uint64_t fDpuRateWinStartNs = 0;
    uint32_t fDpuPrecise10sMilliHz = 0;
    bool fDpu10sLogged = false;
    uint64_t fDpuUnderrunCount = 0;
    bool fDpuUnderrunPropInit = false;
    bool fDpuVsyncActive = false;
    bool fDpuPll = false;           // fVBL ticks phase-locked to the INTF line counter (end of active area)
    volatile bool fDpuIrqActive = false;   // G3: MDSS SPI 83 INTF_5 hardware vsync IRQ active
    volatile bool fDpuIrqTripped = false;  // G3: storm guard tripped -> fallback to software timer
    volatile uint64_t fDpuIrqCount = 0;
    volatile uint64_t fDpuIrqStray = 0;
    volatile uint32_t fDpuIrqConsecStray = 0;
    volatile uint64_t fDpuIrqLastTs = 0;
    volatile uint32_t fDpuIrqLastHwFrame = 0;
    uint64_t fDpuIrqLatSumUs = 0, fDpuIrqLatMaxUs = 0, fDpuIrqLatSamples = 0;
    uint64_t fDpuWaits = 0, fDpuWaitUs = 0, fDpuPllTicks = 0, fDpuPllBadReads = 0;
    uint32_t dpuActiveRow(uint32_t line) const;
    bool dpuNextVBL(uint64_t now, uint64_t period, uint64_t *due);
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
public:
    uint64_t fFrames;
private:
    uint64_t fLayerShape;             // bring-up: the layers of the last swap, logged when they change
    uint64_t fLastLit, fLastCenter;   // bring-up: lit pixels and centre pixel of the last frame shown
    uint64_t fTicks, fDropped, fReported;   // swap_begin_gated runs, swaps dropped, fSubmitted + fFrames + fDropped + fStalled at the last report
    uint64_t fWaitFailures;                 // diagnostic: swap_wait calls that failed (WindowServer's display readiness)
    uint64_t fWaitReleased;                 // swap_wait calls answered for the swap on screen (swap_wait)
    uint64_t fWaitNonBlock, fWaitLatchReleased, fWaitLatchHeld;   // F0-1b: non-blocking swap_wait; answered done / busy only because of the latch
    uint64_t fCopies, fCopyNs, fCopyMaxNs;  // diagnostic: copySurface runs and their time since the last report
    uint64_t fPrepareNs, fReadNs, fConvertNs, fWriteNs;   // diagnostic: the parts of fCopyNs
    // The kernel mappings of the last surfaces copied (WindowServer swaps a few framebuffers in turn); readBytes of each row of an
    // unmapped descriptor was most of the copy's time.
    struct SurfaceMap {
        IOSurface *surface;   // retained while mapped
        IOMemoryMap *map;
        uint64_t used;
    };
    static constexpr unsigned kSurfaceMaps = 4;
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    // The copies run on a thread of their own: a copy is tens of milliseconds of reading write-combined GPU memory (the surfaces'
    // pages are WC for the GPU, a cached alias reads stale lines), and in the work loop it held the command gate WindowServer swaps
    // through. A swap completes at once; the thread copies the newest surface asked for, the ones it had no time for are skipped.
    IOLock *fCopyLock;
    IOSurface *fCopyNext;             // retained; the next surface to copy
    bool fCopyRefresh, fCopyStop, fCopyThreadDone;
    // R2 present latch: one main swap in flight until its flip has latched (see gX1EPresentLatch)
    uint32_t fCopySeq = 0;
    uint32_t fActiveCopySeq = 0;
    uint32_t fLatchSeqToCopy = 0;       // set by program_hardware_gated just before requestCopy              // main-swap sequence of the request in fCopyNext (0 = refresh / none)
    uint32_t fLatchSeq = 0;             // sequence of the swap waiting for its latch
    volatile uint32_t fFlipDoneSeq = 0; // copy thread: last main sequence handled
    volatile uint32_t fFlipDoneHw = 0;  // copy thread: 1 = that one was a DPU flip (wait for CTL_FLUSH), 0 = scanOut / copy
    bool fLatchPending = false, fLatchCompleting = false;
    uint64_t fGpuLateWork = 0;          // R2: main frames whose flip waited on GPU work submitted after swap_submit
    uint64_t fGpuFrameSkips = 0;
    uint64_t fGpuSlowFrames = 0;        // main frames held for longer than one wait slice
    uint64_t fGpuGaveUp = 0;            // main frames completed without a flip: the GPU did not finish within the limit
    uint32_t fGpuSlowMaxUs = 0;
    uint32_t fLatchTicks = 0;
    uint32_t fLatchHandledTicks = 0;    // VBLs since the copy thread handled the held swap
    uint64_t fLatchArmed = 0;           // mach time the held swap was handed to the copy thread
    uint64_t fLatchDone = 0, fLatchHist[4] = {}, fLatchTimeouts = 0, fLatchNoFlip = 0, fLatchMaxTicks = 0;
    uint64_t fCopiesSkipped;
    uint64_t fSubmitted, fStalled;          // swaps verified, VBL ticks with a queued swap clean_queue_gated did not hand over
    SwapInfo fSwapInfo[kSwapInfoRing];   // held while kSwapInfoHeld is set, sent in order afterwards
    // The surface on screen, copied again on the ticks without a swap, as a display controller scans out the buffer it shows. Core
    // Animation swaps as soon as it has committed the frame's GPU work, not when the GPU is done, so the copy at the swap can take a
    // frame the GPU is still drawing; once the screen is still (no more swaps) the half-drawn frame stayed (a menu's upper half
    // missing, the outline of a closed window left over the desktop). WindowServer does not draw into the surface on screen until a
    // later swap replaces it.
    static constexpr unsigned kRefreshTicks = 4;
    IOSurface *fShown;
    uint32_t fLastCopiedSeed;
    uint32_t fSeenLayerMasks;
    unsigned fRefreshLeft;
    unsigned fSwapInfoRead, fSwapInfoWrite;
    x1e_display_pacing::PeriodEstimator fPeriodEst = {};
    uint64_t fPrevVblTs = 0;
    uint64_t fRelbufSent = 0;
    uint64_t fSurfFenceHits = 0;
    uint64_t fSurfFenceMisses = 0;
    uint64_t fSurfFenceSaved = 0;
    bool fWorkLoopPrioSet = false;
};

// Registered by the name of vma2's display class: WindowServer (SLCADisplay::read_pv_preferences, GenerateClientUUIDForDisplay)
// takes an external display whose service is an AppleParavirtDisplay with a ParavirtDisplayPrefs dictionary for paravirtualized,
// and names it by its CADisplay uniqueId (IOMFBUUID) rather than a random UUID kept in the Data volume. BackBoard's hit tests look
// the touchscreen's displayUUID (DroidVMInput: IOMFBUUID, as HSTouchHIDService reads a display service's) up among those names.
OSDefineMetaClassWithInit(XnuDisplay, IOMobileFramebufferLegacy, )
XnuDisplay::MetaClass::MetaClass() : OSMetaClass("AppleParavirtDisplay", XnuDisplay::superClass, sizeof(XnuDisplay)) {}
OSDefineDefaultStructors(XnuDisplay, IOMobileFramebufferLegacy)

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

static XnuDisplay *gX1EDisplay = nullptr;

static int x1eCursorKnobSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg2;
    int value = *static_cast<int *>(arg1);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 127)
        return EINVAL;
    if (arg1 == &gX1ECursorFix || arg1 == &gX1ECursorPipe) {
        using namespace x1e_typec_dp;
        Dp0State *state = dp0State();
        if (!state) return ENOMEM;
        IOLockLock(state->lock);
        const uint32_t opts = state->activeOptions;
        const bool busy = (arg1 == &gX1ECursorFix && !(value & 8) && (opts & (kMirOptCursor | kMirOptDma1))) ||
                          (arg1 == &gX1ECursorPipe && value == 1 && (opts & (kMirOptCursor | kMirOptDualFetch)));
        if (!busy) *static_cast<int *>(arg1) = value;
        IOLockUnlock(state->lock);
        if (busy) return EBUSY;
    } else {
        *static_cast<int *>(arg1) = value;
    }
    if (XnuDisplay *display = gX1EDisplay)
        display->cursorKnobChanged();
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cursor_model, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1ECursorModel, 0,
            x1eCursorKnobSysctl, "I", "X1E cursor position model (0 legacy sum .. 4 learned delta)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cursor_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1ECursorTest, 0,
            x1eCursorKnobSysctl, "I", "X1E cursor test square (0 off, 1 fixed place, 2 at the cursor)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cursor_regs, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1ECursorRegs, 0,
            x1eCursorKnobSysctl, "I", "X1E cursor diag: 1 reads DMA_0/DMA_1 registers once");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cursor_pipe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1ECursorPipe, 0,
            x1eCursorKnobSysctl, "I", "X1E cursor test pipe with fix bit 3 (0 DMA_0, 1 VIG_2)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cursor_fix, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1ECursorFix, 0,
            x1eCursorKnobSysctl, "I", "X1E cursor DMA pipe setup bits (1 PE, 2 QoS/CDP, 4 CLK_CTRL, 8 split, 16 VBIF)");
static int x1ePresentLatchSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    int value = *static_cast<int *>(arg1);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 1)
        return EINVAL;
    *static_cast<int *>(arg1) = value;
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_present_latch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gX1EPresentLatch, 0,
            x1ePresentLatchSysctl, "I", "X1E R2: complete main swaps once the DPU flip latched (1) or at once (0)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_swapwait_release, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gX1ESwapWaitRelease, 0, x1ePresentLatchSysctl, "I",
            "X1E F0-1b: answer non-blocking swap_wait as done while a swap waits for its latch (1) or busy (0)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_relbuf_info, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gX1ERelbufInfo, 0, x1ePresentLatchSysctl, "I",
            "X1E P-4: send RelbufInfo notifications on swap completion (1) or disable (0)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_surface_fence, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gX1ESurfaceFence, 0, x1ePresentLatchSysctl, "I",
            "X1E 4.51: per-surface GPU fence wait in copyLoop (1) or global fallback (0)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vbl_log, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gX1EVblLog, 0, x1ePresentLatchSysctl, "I",
            "X1E 4.51: enable periodic 2s/10s VBL IOLog summaries (0=off, 1=on)");
static int x1eFtracePeriodSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    int value = *static_cast<int *>(arg1);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 60)
        return EINVAL;
    *static_cast<int *>(arg1) = value;
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ftrace_period, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gX1EFtracePeriod, 0, x1eFtracePeriodSysctl, "I",
            "X1E P-5: X1EFrameTrace auto-publish period in seconds (0 = on-demand only, 1..60)");
static int x1eFtracePublishSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    XnuDisplay *display = gX1EDisplay;
    int value = display ? static_cast<int>(display->tracePublishedSeq()) : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (!display)
        return ENODEV;
    if (value < 1 || value > 3)
        return EINVAL;
    gX1EFtracePublish = value;
    IOReturn rc = display->triggerTracePublish(value);
    return rc == kIOReturnSuccess ? 0 : EIO;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ftrace_publish, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eFtracePublishSysctl, "I",
            "X1E P-5: write 1=publish trace+diag, 2=trace+summary+diag, 3=diag only; read=last published seq");
static int x1eFtraceEnableSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    XnuDisplay *display = gX1EDisplay;
    int value = (display && display->traceEnabled()) ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (!display)
        return ENODEV;
    if (value != 0 && value != 1)
        return EINVAL;
    return (display->setTraceEnabled(value == 1) == kIOReturnSuccess) ? 0 : ENOMEM;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ftrace_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eFtraceEnableSysctl, "I",
            "X1E 4.90: runtime toggle for X1EFrameTrace v2 (0=off, 1=lazy alloc & enable)");
static int x1eArm64MmRegsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    uint64_t sctlr = 0, tcr = 0, mair = 0, midr = 0;
    __asm__ volatile("mrs %0, SCTLR_EL1" : "=r"(sctlr));
    __asm__ volatile("mrs %0, TCR_EL1"   : "=r"(tcr));
    __asm__ volatile("mrs %0, MAIR_EL1"  : "=r"(mair));
    __asm__ volatile("mrs %0, MIDR_EL1"  : "=r"(midr));
    char buf[192];
    snprintf(buf, sizeof(buf),
             "sctlr=0x%016llx tcr=0x%016llx mair=0x%016llx midr=0x%08llx",
             static_cast<unsigned long long>(sctlr),
             static_cast<unsigned long long>(tcr),
             static_cast<unsigned long long>(mair),
             static_cast<unsigned long long>(midr));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_arm64_mm_regs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eArm64MmRegsSysctl, "A",
            "X1E M4a: read SCTLR_EL1, TCR_EL1, MAIR_EL1, MIDR_EL1");
static int x1eDpu90HzSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    XnuDisplay *display = gX1EDisplay;
    int value = display ? display->dpu90HzState() : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (!display)
        return ENODEV;
    if (value != 90 && value != 60)
        return EINVAL;
    if (!display->triggerDpu90HzSwitch(value == 90))
        return EBUSY;
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dpu_90hz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpu90HzSysctl, "I",
            "X1E G5-3: read state (0=60Hz,1=switching,2=90Hz,-1=reverted); write 90 or 60 to switch");
static int x1eDpuUbwcSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EDpuUbwc, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 2)
        return EINVAL;
    if (XnuDisplay *display = gX1EDisplay)
        display->setDpuUbwcMode(value);
    else
        __atomic_store_n(&gX1EDpuUbwc, value, __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dpu_ubwc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpuUbwcSysctl, "I",
            "X1E 4.53 G4e: DPU UBWC 4.0 scanout (0=off, 1=kernel-pattern, 2=sidecar-ubwc)");
static volatile int gX1EDpu10BitTest = 0;
static int x1eDpu10BitTestSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EDpu10BitTest, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 3)
        return EINVAL;
    if (value > 0 && gX1EDisplay) {
        int rc = gX1EDisplay->runDpu10BitSelfTest(value);
        __atomic_store_n(&gX1EDpu10BitTest, rc == 0 ? value : -rc, __ATOMIC_RELEASE);
        return rc == 0 ? 0 : EIO;
    }
    __atomic_store_n(&gX1EDpu10BitTest, value, __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dpu_10bit_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpu10BitTestSysctl, "I",
            "X1E 4.72: DPU 10-bit/XR10/RGBA16F scanout self-test (1=AR30, 2=XR30+PCC, 3=RGhA->AR30)");
static int x1eBootWdogSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = x1e_boot_wdog_get();
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value == 0) {
        x1e_boot_wdog_disarm();
        return 0;
    }
    return EINVAL;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_boot_wdog, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eBootWdogSysctl, "I",
            "X1E 4.59 boot-hang watchdog (read: 1=armed 0=disarmed; write 0 to disarm)");

// ============================================================================
// X1E80100 Overnight Watchdogs:
//   debug.x1e_hb_wdog : renewable kernel thread_call watchdog (seconds; 0=off, 15..3600=arm/renew)
//   debug.x1e_hw_wdog : ARM SBSA GWDT hardware watchdog
// ============================================================================
static constexpr uint64_t kX1EGwdtCtrlPhys    = 0x1c840000ULL;
static constexpr uint64_t kX1EGwdtRefreshPhys = 0x1c850000ULL;
static constexpr uint64_t kX1EGwdtFrameSize   = 0x1000ULL;
static constexpr uint32_t kX1EGwdtOffset      = 19200000u * 100u;

static IOLock *gX1EWdogLock = nullptr;
static IOMemoryMap *gX1EGwdtRefreshMap = nullptr;
static IOMemoryMap *gX1EGwdtCtrlMap = nullptr;
static volatile uint32_t *gX1EGwdtRefreshReg = nullptr;
static volatile uint32_t *gX1EGwdtCtrlReg = nullptr;
static volatile int gX1EHwWdogState = 0;
static volatile int gX1EHbWdogSecs = 0;
static uint64_t gX1EHbWdogDeadlineAbs = 0;
static thread_call_t gX1EHbWdogCall = nullptr;

static bool x1eGwdtMapLocked()
{
    if (gX1EGwdtRefreshReg && gX1EGwdtCtrlReg)
        return true;
    IODeviceMemory *refMem = IODeviceMemory::withRange(kX1EGwdtRefreshPhys, kX1EGwdtFrameSize);
    IODeviceMemory *ctrlMem = IODeviceMemory::withRange(kX1EGwdtCtrlPhys, kX1EGwdtFrameSize);
    if (!refMem || !ctrlMem) {
        if (refMem) refMem->release();
        if (ctrlMem) ctrlMem->release();
        return false;
    }
    gX1EGwdtRefreshMap = refMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    refMem->release();
    gX1EGwdtCtrlMap = ctrlMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    ctrlMem->release();
    if (!gX1EGwdtRefreshMap || !gX1EGwdtCtrlMap) {
        if (gX1EGwdtRefreshMap) { gX1EGwdtRefreshMap->release(); gX1EGwdtRefreshMap = nullptr; }
        if (gX1EGwdtCtrlMap) { gX1EGwdtCtrlMap->release(); gX1EGwdtCtrlMap = nullptr; }
        return false;
    }
    gX1EGwdtRefreshReg = reinterpret_cast<volatile uint32_t *>(gX1EGwdtRefreshMap->getVirtualAddress());
    gX1EGwdtCtrlReg = reinterpret_cast<volatile uint32_t *>(gX1EGwdtCtrlMap->getVirtualAddress());
    uint32_t iidr = gX1EGwdtCtrlReg[0xfccu / 4u];
    IOLog("[X1E-HW-WDOG] SBSA GWDT mapped W_IIDR=0x%08x\n", iidr);
    return true;
}

static void x1eHbWdogCb(thread_call_param_t, thread_call_param_t)
{
    int secs = 0;
    uint64_t dl = 0;
    if (gX1EWdogLock) IOLockLock(gX1EWdogLock);
    secs = __atomic_load_n(&gX1EHbWdogSecs, __ATOMIC_ACQUIRE);
    dl = gX1EHbWdogDeadlineAbs;
    if (gX1EWdogLock) IOLockUnlock(gX1EWdogLock);
    if (secs <= 0)
        return;
    const uint64_t now = mach_absolute_time();
    if (now < dl) {
        if (gX1EHbWdogCall)
            thread_call_enter_delayed(gX1EHbWdogCall, dl);
        return;
    }
    IOLog("[X1E-HB-WDOG] expired (%d s without renewal) -> flushing klog & PSCI reset\n", secs);
    if (x1e_klog_flush_fn)
        x1e_klog_flush_fn();
    IOSleep(50);
    if (PE_halt_restart)
        PE_halt_restart(kPERestartCPU);
}

static int x1eHbWdogSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EHbWdogSecs, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value != 0 && (value < 15 || value > 3600))
        return EINVAL;
    if (!gX1EWdogLock) return ENOMEM;
    if (value == 0) {
        if (gX1EWdogLock) IOLockLock(gX1EWdogLock);
        __atomic_store_n(&gX1EHbWdogSecs, 0, __ATOMIC_RELEASE);
        gX1EHbWdogDeadlineAbs = 0;
        thread_call_t call = gX1EHbWdogCall;
        if (gX1EWdogLock) IOLockUnlock(gX1EWdogLock);
        if (call)
            thread_call_cancel(call);
        return 0;
    }
    uint64_t dl = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(value), NSEC_PER_SEC, &dl);
    if (gX1EWdogLock) IOLockLock(gX1EWdogLock);
    if (!gX1EHbWdogCall)
        gX1EHbWdogCall = thread_call_allocate(x1eHbWdogCb, nullptr);
    thread_call_t call = gX1EHbWdogCall;
    if (!call) {
        if (gX1EWdogLock) IOLockUnlock(gX1EWdogLock);
        return ENOMEM;
    }
    __atomic_store_n(&gX1EHbWdogSecs, value, __ATOMIC_RELEASE);
    gX1EHbWdogDeadlineAbs = dl;
    if (__atomic_load_n(&gX1EHwWdogState, __ATOMIC_ACQUIRE) == 1 && gX1EGwdtRefreshReg) {
        gX1EGwdtRefreshReg[0] = 1u;
        __builtin_arm_dsb(0xf);
    }
    if (gX1EWdogLock) IOLockUnlock(gX1EWdogLock);
    thread_call_enter_delayed(call, dl);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_hb_wdog, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eHbWdogSysctl, "I",
            "X1E renewable heartbeat watchdog (seconds; write 0 to disarm, 15..3600 to arm/renew)");

static int x1eSetHardwareWatchdogLocked(int value)
{
    if (!x1eGwdtMapLocked()) return EIO;
    const bool owned = __atomic_load_n(&gX1EHwWdogState, __ATOMIC_ACQUIRE) != 0;
    const uint32_t before = gX1EGwdtCtrlReg[0];
    if ((before & 1u) && !owned) return EBUSY;
    if (value && !(before & 1u)) {
        gX1EGwdtCtrlReg[2] = kX1EGwdtOffset;
        if (((gX1EGwdtCtrlReg[0xfccu / 4u] >> 16) & 0xfu) == 1u)
            gX1EGwdtCtrlReg[3] = 0u;
        __builtin_arm_dsb(0xf);
        if (gX1EGwdtCtrlReg[2] != kX1EGwdtOffset || (gX1EGwdtCtrlReg[3] & 0xffffu)) {
            return EIO;
        }
    }
    gX1EGwdtCtrlReg[0] = static_cast<uint32_t>(value);
    __builtin_arm_dsb(0xf);
    if (value) {
        gX1EGwdtRefreshReg[0] = 1u;
        __builtin_arm_dsb(0xf);
        IODelay(100);
    }
    const uint32_t actual = gX1EGwdtCtrlReg[0];
    __atomic_store_n(&gX1EHwWdogState, static_cast<int>(actual & 1u), __ATOMIC_RELEASE);
    uint64_t ticks = 0;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    IOLog("[X1E-HW-WDOG] WCS=0x%x->0x%x WOR=0x%x WCV=%08x%08x now=%llx\n",
          before, actual, gX1EGwdtCtrlReg[2], gX1EGwdtCtrlReg[5], gX1EGwdtCtrlReg[4],
          static_cast<unsigned long long>(ticks));
    return (actual & 1u) == static_cast<uint32_t>(value) ? 0 : EIO;
}

static int x1eHwWdogSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = __atomic_load_n(&gX1EHwWdogState, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    if (!gX1EWdogLock) return ENOMEM;
    IOLockLock(gX1EWdogLock);
    error = value && !__atomic_load_n(&gX1EHbWdogSecs, __ATOMIC_ACQUIRE) ? EINVAL :
            x1eSetHardwareWatchdogLocked(value);
    IOLockUnlock(gX1EWdogLock);
    return error;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_hw_wdog, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eHwWdogSysctl, "I",
            "X1E ARM SBSA GWDT hardware watchdog (requires heartbeat, 0=off, 1=arm)");

static int gX1EEdpAuxState = 0;
static IOLock *gX1EEdpAuxLock = nullptr;
static uint16_t gX1EBrightnessMaxRaw = 2047u;
static uint16_t gX1EBrightnessRaw = 1024u;
static uint16_t gX1EBrightnessSavedRaw = 1024u;
static int gX1EBrightnessPct = 50;
static bool gX1EBrightnessInited = false;

static constexpr uint16_t kX1EOledStepTable[16] = {
    20u, 44u, 80u, 128u, 188u, 260u, 348u, 452u,
    576u, 720u, 888u, 1080u, 1296u, 1536u, 1792u, 2047u
};

static void x1eAuxDelayUs(uint32_t us) { IODelay(us); }

static void x1eEdpInitLocked(volatile uint8_t *base)
{
    if (gX1EBrightnessInited)
        return;
    uint8_t d720[8] = {};
    auto r = x1e_edp_aux::dpcdRead(base, 0x0720u, d720, 8, x1eAuxDelayUs);
    if (r.rc == 0) {
        uint32_t bits = d720[4] & 0x1Fu;
        if (bits >= 8u && bits <= 16u)
            gX1EBrightnessMaxRaw = (uint16_t)((1u << bits) - 1u);
        uint16_t cur = (uint16_t)(((uint16_t)d720[2] << 8) | d720[3]);
        if (cur <= gX1EBrightnessMaxRaw) {
            gX1EBrightnessRaw = cur;
            gX1EBrightnessSavedRaw = cur > 0 ? cur : 1024u;
            gX1EBrightnessPct = (int)(((uint32_t)cur * 100u + (gX1EBrightnessMaxRaw / 2u)) / gX1EBrightnessMaxRaw);
        }
        uint8_t psr[2] = {};
        auto pr = x1e_edp_aux::dpcdRead(base, 0x0070u, psr, 2, x1eAuxDelayUs);
        if (pr.rc == 0 && gX1EDisplay) {
            char pbuf[64];
            snprintf(pbuf, sizeof(pbuf), "dpcd70=0x%02x dpcd71=0x%02x psr=%u", psr[0], psr[1], (unsigned)(psr[0] & 0x7u));
            gX1EDisplay->setProperty("X1EOledPsrCaps", pbuf);
            IOLog("XnuDisplay: G6-4 eDP PSR survey: %s\n", pbuf);
        }
        gX1EBrightnessInited = true;
    }
}

void x1eEdpEnsureInited(uint16_t *outRaw, uint16_t *outMaxRaw)
{
    if (!gX1EBrightnessInited) {
        if (!gX1EEdpAuxLock)
            gX1EEdpAuxLock = IOLockAlloc();
        if (gX1EEdpAuxLock)
            IOLockLock(gX1EEdpAuxLock);
        IODeviceMemory *edpMem = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize);
        if (edpMem) {
            IOMemoryMap *edpMap = edpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
            edpMem->release();
            if (edpMap) {
                volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(edpMap->getVirtualAddress());
                x1eEdpInitLocked(base);
                edpMap->release();
            }
        }
        if (gX1EEdpAuxLock)
            IOLockUnlock(gX1EEdpAuxLock);
    }
    if (outRaw) *outRaw = gX1EBrightnessRaw;
    if (outMaxRaw) *outMaxRaw = gX1EBrightnessMaxRaw;
}

int x1eEdpSetRaw(uint16_t raw, bool saveForWake)
{
    auto *display = gX1EDisplay;
    if (!display)
        return ENODEV;
    if (!gX1EEdpAuxLock)
        gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock)
        IOLockLock(gX1EEdpAuxLock);

    IODeviceMemory *edpMem = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize);
    if (!edpMem) {
        if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);
        return ENOMEM;
    }
    IOMemoryMap *edpMap = edpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    edpMem->release();
    if (!edpMap) {
        if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);
        return ENOMEM;
    }
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(edpMap->getVirtualAddress());
    x1eEdpInitLocked(base);

    if (raw > gX1EBrightnessMaxRaw)
        raw = gX1EBrightnessMaxRaw;
    uint8_t wb[2] = { (uint8_t)((raw >> 8) & 0xFFu), (uint8_t)(raw & 0xFFu) };
    auto wr = x1e_edp_aux::dpcdWrite(base, 0x0722u, wb, 2, x1eAuxDelayUs);
    uint8_t rb[2] = { 0, 0 };
    uint16_t readback = 0;
    if (wr.rc == 0) {
        auto rr = x1e_edp_aux::dpcdRead(base, 0x0722u, rb, 2, x1eAuxDelayUs);
        if (rr.rc == 0)
            readback = (uint16_t)(((uint16_t)rb[0] << 8) | rb[1]);
    }
    edpMap->release();

    int pct = (int)(((uint32_t)raw * 100u + (gX1EBrightnessMaxRaw / 2u)) / gX1EBrightnessMaxRaw);
    if (wr.rc == 0) {
        gX1EBrightnessRaw = raw;
        gX1EBrightnessPct = pct;
        if (saveForWake && raw > 0)
            gX1EBrightnessSavedRaw = raw;
    }
    if (gX1EEdpAuxLock)
        IOLockUnlock(gX1EEdpAuxLock);

    char buf[160];
    snprintf(buf, sizeof(buf), "pct=%d raw=%u/%u readback=%u rc=%d intr=0x%x",
             pct, (unsigned)raw, (unsigned)gX1EBrightnessMaxRaw, (unsigned)readback,
             wr.rc, wr.intrStatus & 0xFFu);
    display->setProperty("X1EOledBrightness", buf);
    IOLog("XnuDisplay: G6-2 OLED brightness %s\n", buf);
    return wr.rc == 0 ? 0 : EIO;
}

static uint32_t gX1EEdpD3Enable = 0u;
// Campaign B3: 3K OLED eDP D3 + 0x0AEA0000 Link Retrain 开关（默认 0；debug.x1e_edp_d3_mode=2 或 boot-arg x1e-edp-d3=2 启用）
static volatile uint32_t gX1EEdpD3Mode = 0u;
static volatile uint64_t gX1EEdpD3Count = 0ULL;
static volatile uint64_t gX1EEdpRetrainOk = 0ULL;
static volatile uint64_t gX1EEdpRetrainFail = 0ULL;
static x1e_edp_link::EdpSnapshot gX1EEdpSnap = {};
static x1e_edp_link::EdpTrainReport gX1EEdpLastRep = {};

// R3-1 / R3.1 / R3.3 / R3.4: 三星 3K OLED VREG_EDP_3P3 (TLMM GPIO 70 = 0x0F146000) + EL_ON3 (PMC8380 SID3 GPIO4, PPID=0x38B) 睡眠冷断电（只在 eDP D3 启用时进行）
static constexpr uint64_t kX1EEdpPwrGpioPhys    = 0x0F146000ULL; // TLMM GPIO 70 (yoga_live.dts: regulator-edp-3p3)
static constexpr uint32_t kX1EEdpPwrT12MinMs    = 500u;          // Samsung ATNA 面板最小下电保持间隔 T12 (ms)
static constexpr uint32_t kX1EEdpElOn3PreStopMs = 25u;           // Samsung ATNA 拉低 EL_ON3 后停视频流前最小等待 (>=20 ms)
static constexpr uint32_t kX1EEdpElOn3OffWaitMs = 160u;          // Samsung ATNA Note 3: 拉低 EL_ON3 后断 3.3V 前最小等待 (>=150 ms)
static constexpr uint32_t kX1EEdpElOn3DelayMs   = 420u;          // Samsung ATNA Note 2: 上电后拉高 EL_ON3 前最小等待 (>=400 ms)
static constexpr uint64_t kX1ESpmiCorePhys      = 0x0C400000ULL;
static constexpr uint64_t kX1ESpmiCnfgPhys      = 0x0C42D000ULL;
static constexpr uint64_t kX1ESpmiObsvPhys      = 0x0C440000ULL;
static constexpr uint64_t kX1ESpmiChnlsPhys     = 0x0C500000ULL;
static constexpr uint32_t kX1EElOn3Ppid         = 0x38Bu;        // PMC8380 SID=3, gpio4 = 0x8800 + (4-1)*0x100 = 0x8B00
// R3.3 位掩码：0x1=严格 atna33xc20 下电顺序与 160ms 放电等待, 0x2=等 HPD CONNECTED 并清 HPD ACK,
// 0x4=保存并恢复 UEFI DPCD 0x0300..0x030B, 0x8=冷上电置位 DPCD 0x0720 BACKLIGHT_ENABLE
// R3.3/R3.4: 三星 OLED 冷断电修复位掩码（默认 0x1F：0x1=160ms+preStop, 0x2=HPD ACK, 0x4=DPCD 0x300, 0x8=DPCD 0x720=1, 0x10=UPDATE_SDP）
static volatile uint32_t gX1EEdpPwrFlags        = 0x1Fu;
static volatile uint32_t gX1EEdpPwrSleep        = 1u;            // 1=EL_ON3+GPIO70 冷断电, 0=禁用, 2=仅 EL_ON3；eDP D3 未启用时不生效
static volatile uint32_t gX1EEdpD3Entered       = 0u;            // the link went down for display sleep and has to be retrained
static volatile uint32_t gX1EEdpPwrIsOff        = 0u;
static volatile uint32_t gX1EEdpElOn3IsOff      = 0u;
static volatile uint64_t gX1EEdpPwrOffMs        = 0ULL;
static volatile uint64_t gX1EEdpElOn3OffMs      = 0ULL;
static volatile uint64_t gX1EEdpPwrOffOk        = 0ULL;
static volatile uint64_t gX1EEdpPwrOnOk         = 0ULL;
static volatile uint64_t gX1EEdpPwrFail         = 0ULL;
static volatile uint64_t gX1EEdpElOn3OffOk      = 0ULL;
static volatile uint64_t gX1EEdpElOn3OnOk       = 0ULL;
static volatile uint64_t gX1EEdpElOn3Fail       = 0ULL;
static volatile uint32_t gX1EEdpPwrLastReadyMs  = 0u;
static volatile int32_t  gX1EEdpPwrLastRc       = 0;
static volatile int32_t  gX1EEdpElOn3LastRc     = 0;
static bool              gX1EEdpDpcd720Valid    = false;
static uint8_t           gX1EEdpDpcd720Saved[8] = {};
static bool              gX1EEdpDpcd300Valid    = false;
static uint8_t           gX1EEdpDpcd300Saved[12] = {};

static inline uint64_t x1eEdpNowMs()
{
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000ULL;
}

static bool x1eEdpReadGpio70(uint32_t *cfgOut, uint32_t *ioOut)
{
    if (cfgOut) *cfgOut = 0u;
    if (ioOut) *ioOut = 0u;
    IODeviceMemory *m = IODeviceMemory::withRange(kX1EEdpPwrGpioPhys, 0x1000ULL);
    if (!m) return false;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return false;
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    if (cfgOut) *cfgOut = reg[0];
    if (ioOut) *ioOut = reg[1];
    mm->release();
    return true;
}

static int x1eTlmmDrive(uint64_t phys, bool high, uint32_t *after = nullptr)
{
    IODeviceMemory *m = IODeviceMemory::withRange(phys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    const uint32_t cfg = reg[0];
    // 安全校验：必须处于纯 GPIO 输出模式（FUNC_SEL[5:2]==0 且 OE bit9==1）才允许切电平
    if ((cfg & (0xFu << 2)) != 0u || (cfg & (1u << 9)) == 0u) {
        mm->release();
        return EPERM;
    }
    const uint32_t io = reg[1];
    reg[1] = high ? (io | (1u << 1)) : (io & ~(1u << 1));
    __asm__ volatile("dsb sy" ::: "memory");
    if (after) *after = reg[1];
    mm->release();
    return 0;
}

static int x1eEdpSetGpio70(bool high) { return x1eTlmmDrive(kX1EEdpPwrGpioPhys, high); }

// R3.1: SPMI PMIC Arbiter v7 访问 PMC8380 (SID=3) GPIO 4 (EL_ON3, PPID=0x38B)
struct X1EElOn3Info {
    bool ok;
    int32_t apid;
    uint32_t owner;
    uint8_t type;
    uint8_t subtype;
    uint8_t mode;
    uint8_t digOutSrc;
    uint8_t enCtl;
};

static bool x1eEdpSpmiWaitDone(volatile uint32_t *statusReg, uint32_t maxSpins)
{
    for (uint32_t i = 0u; i < maxSpins; ++i) {
        const uint32_t st = statusReg[0];
        if (st & 1u)
            return (st & 0xEu) == 0u;
    }
    return false;
}

static bool x1eEdpSpmiFindApid(uint32_t ppid, int32_t *apidOut, uint32_t *ownerOut)
{
    if (apidOut) *apidOut = -1;
    if (ownerOut) *ownerOut = 0xFFu;
    IODeviceMemory *mCore = IODeviceMemory::withRange(kX1ESpmiCorePhys, 0x3000ULL);
    IODeviceMemory *mCnfg = IODeviceMemory::withRange(kX1ESpmiCnfgPhys, 0x4000ULL);
    if (!mCore || !mCnfg) {
        if (mCore) mCore->release();
        if (mCnfg) mCnfg->release();
        return false;
    }
    IOMemoryMap *mmCore = mCore->map(kIOMapAnywhere | kIOMapInhibitCache);
    IOMemoryMap *mmCnfg = mCnfg->map(kIOMapAnywhere | kIOMapInhibitCache);
    mCore->release();
    mCnfg->release();
    if (!mmCore || !mmCnfg) {
        if (mmCore) mmCore->release();
        if (mmCnfg) mmCnfg->release();
        return false;
    }
    volatile uint32_t *core = reinterpret_cast<volatile uint32_t *>(mmCore->getVirtualAddress());
    volatile uint32_t *cnfg = reinterpret_cast<volatile uint32_t *>(mmCnfg->getVirtualAddress());
    const uint32_t ver = core[0];
    const uint32_t cnt = core[1] & 0x7FFu;
    int32_t found = -1;
    uint32_t bestOwner = 8u;
    if ((ver >> 28) == 7u && cnt != 0u && cnt <= 1024u) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            const uint32_t map = core[(0x2000u >> 2) + i];
            if (map == 0u || ((map >> 8) & 0xFFFu) != ppid)
                continue;
            const uint32_t owner = cnfg[i] & 7u;
            if (found < 0 || (owner == 0u && bestOwner != 0u)) {
                found = static_cast<int32_t>(i);
                bestOwner = owner;
            }
        }
    }
    mmCnfg->release();
    mmCore->release();
    if (found < 0)
        return false;
    if (apidOut) *apidOut = found;
    if (ownerOut) *ownerOut = bestOwner;
    return true;
}

static int x1eEdpSpmiReadReg(int32_t apid, uint8_t reg, uint8_t *valOut)
{
    if (apid < 0 || apid >= 1024 || !valOut) return EINVAL;
    const uint64_t chPhys = kX1ESpmiObsvPhys + 0x20ULL * static_cast<uint64_t>(apid);
    const uint64_t pagePhys = chPhys & ~0xFFFULL;
    const uint32_t pageOff = static_cast<uint32_t>(chPhys & 0xFFFULL);
    IODeviceMemory *m = IODeviceMemory::withRange(pagePhys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress() + pageOff);
    (void)x1eEdpSpmiWaitDone(&ch[2], 2000u);
    // SPMI v7 PMIC_ARB_OP_EXT_READL = 1, bc = 0 (1 byte)
    ch[0] = (1u << 27) | (static_cast<uint32_t>(reg) << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    const bool ok = x1eEdpSpmiWaitDone(&ch[2], 50000u);
    if (ok)
        *valOut = static_cast<uint8_t>(ch[6] & 0xFFu);
    mm->release();
    return ok ? 0 : EIO;
}

static int x1eEdpSpmiWriteReg(int32_t apid, uint8_t reg, uint8_t val)
{
    if (apid < 0 || apid >= 1024) return EINVAL;
    // SPMI v7 PMIC_ARB_CHANNEL_RW 步长 0x1000/APID (天然 4 KiB 页对齐)
    const uint64_t chPhys = kX1ESpmiChnlsPhys + 0x1000ULL * static_cast<uint64_t>(apid);
    IODeviceMemory *m = IODeviceMemory::withRange(chPhys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    (void)x1eEdpSpmiWaitDone(&ch[2], 2000u);
    ch[4] = static_cast<uint32_t>(val); // PMIC_ARB_WDATA0 (+0x10)
    __asm__ volatile("dsb sy" ::: "memory");
    // SPMI v7 PMIC_ARB_OP_EXT_WRITEL = 0, bc = 0 (1 byte)
    ch[0] = (static_cast<uint32_t>(reg) << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    const bool ok = x1eEdpSpmiWaitDone(&ch[2], 50000u);
    mm->release();
    return ok ? 0 : EIO;
}

static bool x1ePmicGpioProbe(uint32_t ppid, X1EElOn3Info &info)
{
    memset(&info, 0, sizeof(info));
    info.apid = -1;
    info.owner = 0xFFu;
    if (!x1eEdpSpmiFindApid(ppid, &info.apid, &info.owner))
        return false;
    if (x1eEdpSpmiReadReg(info.apid, 0x04u, &info.type) != 0 ||
        x1eEdpSpmiReadReg(info.apid, 0x05u, &info.subtype) != 0 ||
        x1eEdpSpmiReadReg(info.apid, 0x40u, &info.mode) != 0 ||
        x1eEdpSpmiReadReg(info.apid, 0x44u, &info.digOutSrc) != 0 ||
        x1eEdpSpmiReadReg(info.apid, 0x46u, &info.enCtl) != 0) {
        return false;
    }
    info.ok = true;
    return true;
}

static bool x1eEdpProbeElOn3(X1EElOn3Info &info) { return x1ePmicGpioProbe(kX1EElOn3Ppid, info); }

static int x1ePmicGpioDrive(uint32_t ppid, bool high)
{
    X1EElOn3Info info{};
    if (!x1ePmicGpioProbe(ppid, info))
        return ENODEV;
    // 5 重硬件安全校验：必须属于 APPS EE=0、TYPE=GPIO(0x10)、LV/MV 子类型、数字输出模式
    if (info.owner != 0u ||
        info.type != 0x10u ||
        info.subtype < 0x10u || info.subtype > 0x15u ||
        (info.mode & 0x3u) != 1u) {
        return EPERM;
    }
    const uint8_t next = high ? static_cast<uint8_t>(info.digOutSrc | 0x80u)
                              : static_cast<uint8_t>(info.digOutSrc & ~0x80u);
    const int rc = x1eEdpSpmiWriteReg(info.apid, 0x44u, next);
    if (rc != 0)
        return rc;
    uint8_t rb = 0u;
    if (x1eEdpSpmiReadReg(info.apid, 0x44u, &rb) != 0 || ((rb & 0x80u) != (next & 0x80u)))
        return EIO;
    return 0;
}

static int x1eEdpSetElOn3(bool high) { return x1ePmicGpioDrive(kX1EElOn3Ppid, high); }

struct X1EEdpHwCtx {
    volatile uint8_t *dp;
    volatile uint8_t *phy;
};

static uint32_t x1eEdpDpRd32(void *ctx, uint32_t off)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    return x1e_edp_aux::rd32(c->dp, off);
}
static void x1eEdpDpWr32(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    x1e_edp_aux::wr32(c->dp, off, val);
}
static uint32_t x1eEdpPhyRd32(void *ctx, uint32_t off)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    return c->phy ? x1e_edp_aux::rd32(c->phy, off) : 0u;
}
static void x1eEdpPhyWr32(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    if (c->phy) x1e_edp_aux::wr32(c->phy, off, val);
}
static int x1eEdpDpcdRd(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    return x1e_edp_aux::dpcdRead(c->dp, addr, buf, len, x1eAuxDelayUs).rc;
}
static int x1eEdpDpcdWr(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len)
{
    auto *c = static_cast<X1EEdpHwCtx *>(ctx);
    return x1e_edp_aux::dpcdWrite(c->dp, addr, buf, len, x1eAuxDelayUs).rc;
}
static void x1eEdpDelayUsCtx(void *, uint32_t us) { IODelay(us); }

static bool x1eEdpMapPair(IOMemoryMap **dpMapOut, IOMemoryMap **phyMapOut, X1EEdpHwCtx &ctx)
{
    *dpMapOut = nullptr;
    *phyMapOut = nullptr;
    ctx.dp = nullptr;
    ctx.phy = nullptr;
    IODeviceMemory *dpMem = IODeviceMemory::withRange(x1e_edp_link::kEdpCtrlPhysBase, x1e_edp_link::kEdpCtrlPhysSize);
    if (!dpMem) return false;
    *dpMapOut = dpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    dpMem->release();
    if (!*dpMapOut) return false;
    ctx.dp = reinterpret_cast<volatile uint8_t *>((*dpMapOut)->getVirtualAddress());

    if (IODeviceMemory *phyMem = IODeviceMemory::withRange(x1e_edp_link::kEdpPhyPhysBase, x1e_edp_link::kEdpPhyPhysSize)) {
        *phyMapOut = phyMem->map(kIOMapAnywhere | kIOMapInhibitCache);
        phyMem->release();
        if (*phyMapOut)
            ctx.phy = reinterpret_cast<volatile uint8_t *>((*phyMapOut)->getVirtualAddress());
    }
    return true;
}

// R3.3: 保存 UEFI 初始化的 DPCD 0x720..0x727 与 0x300..0x30B（含 Qualcomm OUI 8c.fd.f0 与 0x309/0x30a）
static void x1eEdpSaveVendorDpcdLocked(X1EEdpHwCtx &ctx)
{
    if (!gX1EEdpDpcd720Valid) {
        uint8_t d720[8] = {};
        if (x1eEdpDpcdRd(&ctx, 0x0720u, d720, 8u) == 0 && d720[4] != 0u) {
            memcpy(gX1EEdpDpcd720Saved, d720, sizeof(d720));
            gX1EEdpDpcd720Valid = true;
        }
    }
    if (!gX1EEdpDpcd300Valid) {
        uint8_t d300[12] = {};
        if (x1eEdpDpcdRd(&ctx, 0x0300u, d300, 12u) == 0 && (d300[0] | d300[1] | d300[2]) != 0u) {
            memcpy(gX1EEdpDpcd300Saved, d300, sizeof(d300));
            gX1EEdpDpcd300Valid = true;
        }
    }
}

// R3.3: 恢复 UEFI DPCD 0x0300..0x030B（按 DP 规范先写 3 字节 OUI 0x300..0x302，再写 0x303..0x30B）
static void x1eEdpRestoreDpcd300Locked(X1EEdpHwCtx &ctx)
{
    static constexpr uint8_t kFallback300[12] = {
        0x8Cu, 0xFDu, 0xF0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x29u, 0x19u, 0x00u
    };
    const uint8_t *src = gX1EEdpDpcd300Valid ? gX1EEdpDpcd300Saved : kFallback300;
    (void)x1eEdpDpcdWr(&ctx, 0x0300u, src, 3u);
    (void)x1eEdpDpcdWr(&ctx, 0x0303u, src + 3u, 9u);
}

// R3.3: 严格按 panel-samsung-atna33xc20.c 顺序，在停 DPU 视频流之前先拉低 EL_ON3 并等待 >= 20 ms
static void x1eEdpPreStopElOn3(uint32_t pwrModeOverride = 0xFFFFFFFFu)
{
    const uint32_t pwrMode = (pwrModeOverride != 0xFFFFFFFFu)
                                 ? pwrModeOverride
                                 : __atomic_load_n(&gX1EEdpPwrSleep, __ATOMIC_ACQUIRE);
    const uint32_t flags = __atomic_load_n(&gX1EEdpPwrFlags, __ATOMIC_ACQUIRE);
    if (pwrMode == 0u || (flags & 0x1u) == 0u)
        return;
    // Without the link going down as well nothing would switch EL_ON3 back on.
    if (pwrModeOverride == 0xFFFFFFFFu && !gX1EEdpD3Enable)
        return;
    if (__atomic_load_n(&gX1EEdpElOn3IsOff, __ATOMIC_ACQUIRE) != 0u)
        return;
    if (!gX1EEdpAuxLock)
        gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock)
        IOLockLock(gX1EEdpAuxLock);

    IOMemoryMap *dpMap = nullptr, *phyMap = nullptr;
    X1EEdpHwCtx ctx = {};
    if (x1eEdpMapPair(&dpMap, &phyMap, ctx)) {
        x1eEdpSaveVendorDpcdLocked(ctx);
        if ((flags & 0x8u) != 0u) {
            const uint8_t blOff = 0x00u;
            (void)x1eEdpDpcdWr(&ctx, 0x0720u, &blOff, 1u);
        }
        if (phyMap) phyMap->release();
        if (dpMap) dpMap->release();
    }
    const int erc = x1eEdpSetElOn3(false);
    __atomic_store_n(&gX1EEdpElOn3LastRc, -erc, __ATOMIC_RELEASE);
    if (erc == 0) {
        __atomic_store_n(&gX1EEdpElOn3OffMs, x1eEdpNowMs(), __ATOMIC_RELEASE);
        __atomic_store_n(&gX1EEdpElOn3IsOff, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gX1EEdpElOn3OffOk, 1ULL, __ATOMIC_RELAXED);
        IOSleep(kX1EEdpElOn3PreStopMs);
        IOLog("XnuDisplay: R3.3 OLED pre-stop EL_ON3 OFF (preStop=%ums)\n", kX1EEdpElOn3PreStopMs);
    } else {
        __atomic_add_fetch(&gX1EEdpElOn3Fail, 1ULL, __ATOMIC_RELAXED);
        IOLog("XnuDisplay: R3.3 OLED pre-stop EL_ON3 OFF failed rc=%d\n", erc);
    }
    if (gX1EEdpAuxLock)
        IOLockUnlock(gX1EEdpAuxLock);
}

/* Campaign B3: 息屏 DPCD D3 断链 + 亮屏 DPCD D0 与 0x0AEA0000/0x0AEC5000 完整 Link Retrain */
static int x1eEdpSetPanelPower(bool on, uint32_t pwrModeOverride = 0xFFFFFFFFu)
{
    // Whatever was switched off has to come back, even if the switch was turned off while the panel slept.
    const bool down = __atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE) || __atomic_load_n(&gX1EEdpElOn3IsOff, __ATOMIC_ACQUIRE) ||
                      __atomic_load_n(&gX1EEdpD3Entered, __ATOMIC_ACQUIRE);
    if (pwrModeOverride == 0xFFFFFFFFu && !(on ? down : gX1EEdpD3Enable != 0u))
        return 0;
    if (!gX1EEdpAuxLock)
        gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock)
        IOLockLock(gX1EEdpAuxLock);

    const uint32_t flags = __atomic_load_n(&gX1EEdpPwrFlags, __ATOMIC_ACQUIRE);
    int rc = ENOMEM;
    IOMemoryMap *dpMap = nullptr, *phyMap = nullptr;
    X1EEdpHwCtx ctx = {};
    if (x1eEdpMapPair(&dpMap, &phyMap, ctx)) {
        x1e_edp_link::EdpOps ops = {
            &ctx, x1eEdpDpRd32, x1eEdpDpWr32, x1eEdpPhyRd32, x1eEdpPhyWr32,
            x1eEdpDpcdRd, x1eEdpDpcdWr, x1eEdpDelayUsCtx
        };
        if (!on) {
            if (x1e_edp_link::captureSnapshot(ops, gX1EEdpSnap)) {
                const uint32_t pwrMode = (pwrModeOverride != 0xFFFFFFFFu)
                                             ? pwrModeOverride
                                             : __atomic_load_n(&gX1EEdpPwrSleep, __ATOMIC_ACQUIRE);
                if (pwrMode != 0u)
                    x1eEdpSaveVendorDpcdLocked(ctx);
                // R3.1 / R3.3: 若 pre-stop 阶段尚未拉低 EL_ON3，此处兜底拉低并等待 >= 20 ms
                bool elOn3OffOk = (__atomic_load_n(&gX1EEdpElOn3IsOff, __ATOMIC_ACQUIRE) != 0u);
                if (pwrMode >= 1u && !elOn3OffOk) {
                    const int erc = x1eEdpSetElOn3(false);
                    __atomic_store_n(&gX1EEdpElOn3LastRc, -erc, __ATOMIC_RELEASE);
                    if (erc == 0) {
                        __atomic_store_n(&gX1EEdpElOn3OffMs, x1eEdpNowMs(), __ATOMIC_RELEASE);
                        __atomic_store_n(&gX1EEdpElOn3IsOff, 1u, __ATOMIC_RELEASE);
                        __atomic_add_fetch(&gX1EEdpElOn3OffOk, 1ULL, __ATOMIC_RELAXED);
                        elOn3OffOk = true;
                        IOSleep(kX1EEdpElOn3PreStopMs);
                        IOLog("XnuDisplay: R3.3 OLED EL_ON3 (PMC8380 gpio4) powered OFF\n");
                    } else {
                        __atomic_add_fetch(&gX1EEdpElOn3Fail, 1ULL, __ATOMIC_RELAXED);
                        IOLog("XnuDisplay: R3.3 OLED EL_ON3 OFF failed rc=%d (skipping gpio70 off)\n", erc);
                    }
                }
                __atomic_store_n(&gX1EEdpD3Entered, 1u, __ATOMIC_RELEASE);
                int d3Rc = x1e_edp_link::enterD3(ops);
                if (d3Rc == 0)
                    __atomic_add_fetch(&gX1EEdpD3Count, 1ULL, __ATOMIC_RELAXED);
                rc = (d3Rc == 0) ? 0 : EIO;
                IOLog("XnuDisplay: eDP D3 enter rc=%d (bw=%#x %uMbps x%u ml=%#x st=%#x assr=%#x)\n",
                      d3Rc, gX1EEdpSnap.bwCode, gX1EEdpSnap.mbps, gX1EEdpSnap.lanes,
                      gX1EEdpSnap.origMainlinkCtrl, gX1EEdpSnap.origStateCtrl,
                      gX1EEdpSnap.hasEdpCfgSet ? gX1EEdpSnap.edpCfgSet : 0xFFu);
                // R3.3: 严格遵守三星规格书 Note 3，距 EL_ON3 拉低至少 160 ms (>=150 ms) 后才断开 GPIO 70 (3.3V)
                if (pwrMode == 1u && elOn3OffOk &&
                    d3Rc == 0 && __atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE) == 0u) {
                    if ((flags & 0x1u) != 0u) {
                        const uint64_t elOffMs = __atomic_load_n(&gX1EEdpElOn3OffMs, __ATOMIC_ACQUIRE);
                        const uint64_t nowMs = x1eEdpNowMs();
                        if (nowMs >= elOffMs && (nowMs - elOffMs) < kX1EEdpElOn3OffWaitMs) {
                            IOSleep(static_cast<uint32_t>(kX1EEdpElOn3OffWaitMs - (nowMs - elOffMs)));
                        }
                    } else {
                        IOSleep(10);
                    }
                    const int grc = x1eEdpSetGpio70(false);
                    __atomic_store_n(&gX1EEdpPwrLastRc, -grc, __ATOMIC_RELEASE);
                    if (grc == 0) {
                        __atomic_store_n(&gX1EEdpPwrOffMs, x1eEdpNowMs(), __ATOMIC_RELEASE);
                        __atomic_store_n(&gX1EEdpPwrIsOff, 1u, __ATOMIC_RELEASE);
                        __atomic_add_fetch(&gX1EEdpPwrOffOk, 1ULL, __ATOMIC_RELAXED);
                        IOLog("XnuDisplay: R3.3 OLED VREG_EDP_3P3 (gpio70) powered OFF\n");
                        x1e_klog_sleep_entry(true);
                    } else {
                        __atomic_add_fetch(&gX1EEdpPwrFail, 1ULL, __ATOMIC_RELAXED);
                        IOLog("XnuDisplay: R3.3 OLED gpio70 OFF failed rc=%d\n", grc);
                    }
                }
            } else {
                rc = EIO;
                IOLog("XnuDisplay: eDP D3 skipped (snapshot failed)\n");
            }
        } else {
            // R3.1 / R3.3: 只要此前拉低过 GPIO 70，醒来必须无条件先上电并等待面板冷启动就绪
            bool coldPowerOn = false;
            uint64_t tPowerOnMs = 0ULL;
            if (__atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE) != 0u) {
                const uint64_t offMs = __atomic_load_n(&gX1EEdpPwrOffMs, __ATOMIC_ACQUIRE);
                const uint64_t nowMs = x1eEdpNowMs();
                if (nowMs >= offMs && (nowMs - offMs) < kX1EEdpPwrT12MinMs) {
                    IOSleep(static_cast<uint32_t>(kX1EEdpPwrT12MinMs - (nowMs - offMs)));
                }
                const int grc = x1eEdpSetGpio70(true);
                __atomic_store_n(&gX1EEdpPwrIsOff, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gX1EEdpPwrLastRc, -grc, __ATOMIC_RELEASE);
                if (grc == 0) {
                    coldPowerOn = true;
                    tPowerOnMs = x1eEdpNowMs();
                    // 等待三星 OLED TCON 上电与 HPD CONNECTED (0x40000000) 就绪（最多 500 ms）
                    IOSleep(50);
                    bool auxReady = false;
                    for (uint32_t tries = 0u; tries < 45u; ++tries) {
                        const bool hpdOk = ((flags & 0x2u) == 0u) ||
                                           ((x1eEdpDpRd32(&ctx, 0x204u) & 0x40000000u) != 0u);
                        uint8_t rev = 0u;
                        if (hpdOk && x1eEdpDpcdRd(&ctx, 0x0000u, &rev, 1u) == 0 && rev != 0u) {
                            auxReady = true;
                            break;
                        }
                        IOSleep(10);
                    }
                    // R3.3: 清除因断电产生的 HPD UNPLUG/PLUG 中断锁存位 (REG_DP_DP_HPD_INT_ACK = 0x208)
                    if ((flags & 0x2u) != 0u) {
                        x1eEdpDpWr32(&ctx, 0x208u, 0xFu);
                        __asm__ volatile("dsb sy" ::: "memory");
                    }
                    // R3.3: 在 Link Retrain 前恢复 UEFI 写入的 DPCD 0x0300..0x030B (8c.fd.f0 + 0x309/0x30a)
                    if (auxReady && (flags & 0x4u) != 0u) {
                        x1eEdpRestoreDpcd300Locked(ctx);
                    }
                    const uint32_t readyMs = static_cast<uint32_t>(x1eEdpNowMs() - tPowerOnMs);
                    __atomic_store_n(&gX1EEdpPwrLastReadyMs, readyMs, __ATOMIC_RELEASE);
                    if (auxReady)
                        __atomic_add_fetch(&gX1EEdpPwrOnOk, 1ULL, __ATOMIC_RELAXED);
                    else
                        __atomic_add_fetch(&gX1EEdpPwrFail, 1ULL, __ATOMIC_RELAXED);
                    IOLog("XnuDisplay: R3.3 OLED gpio70 ON auxReady=%d readyMs=%u hpd=%#x\n",
                          auxReady ? 1 : 0, readyMs, x1eEdpDpRd32(&ctx, 0x204u));
                } else {
                    __atomic_add_fetch(&gX1EEdpPwrFail, 1ULL, __ATOMIC_RELAXED);
                    IOLog("XnuDisplay: R3.3 OLED gpio70 ON failed rc=%d\n", grc);
                }
            }
            __atomic_store_n(&gX1EEdpD3Entered, 0u, __ATOMIC_RELEASE);
            if (gX1EEdpSnap.valid) {
                gX1EEdpLastRep = x1e_edp_link::exitD0AndRetrain(ops, gX1EEdpSnap);
                if (gX1EEdpLastRep.rc == 0)
                    __atomic_add_fetch(&gX1EEdpRetrainOk, 1ULL, __ATOMIC_RELAXED);
                else
                    __atomic_add_fetch(&gX1EEdpRetrainFail, 1ULL, __ATOMIC_RELAXED);
                rc = (gX1EEdpLastRep.rc == 0) ? 0 : EIO;
                // R3.4: 触发 MMSS_DP_SDP_CFG3 (0x64C) UPDATE_SDP 脉冲，强制重发 VSC SDP 数据包
                if ((flags & 0x10u) != 0u) {
                    x1eEdpDpWr32(&ctx, 0x64Cu, 0x1u);
                    __asm__ volatile("dsb sy" ::: "memory");
                    IODelay(100u);
                    x1eEdpDpWr32(&ctx, 0x64Cu, 0x0u);
                    __asm__ volatile("dsb sy" ::: "memory");
                }
                // R3.3: 冷上电后完整恢复 DPCD 0x724 (11-bit 位宽)、0x721 (AUX 背光模式)、预置亮度 0x722/0x723 与 0x720
                if (coldPowerOn) {
                    const uint8_t bitCnt = (gX1EEdpDpcd720Valid && gX1EEdpDpcd720Saved[4] != 0u)
                                               ? gX1EEdpDpcd720Saved[4]
                                               : 0x0Bu;
                    (void)x1eEdpDpcdWr(&ctx, 0x0724u, &bitCnt, 1u);
                    const uint8_t mode721 = static_cast<uint8_t>(gX1EEdpDpcd720Valid ? gX1EEdpDpcd720Saved[1] : 0x02u);
                    (void)x1eEdpDpcdWr(&ctx, 0x0721u, &mode721, 1u);
                    const uint16_t preRaw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
                    const uint8_t br[2] = {
                        static_cast<uint8_t>((preRaw >> 8) & 0xFFu),
                        static_cast<uint8_t>(preRaw & 0xFFu)
                    };
                    (void)x1eEdpDpcdWr(&ctx, 0x0722u, br, 2u);
                    const uint8_t ctrl720 = ((flags & 0x8u) != 0u)
                                                ? 0x01u
                                                : static_cast<uint8_t>(gX1EEdpDpcd720Valid ? gX1EEdpDpcd720Saved[0] : 0x00u);
                    (void)x1eEdpDpcdWr(&ctx, 0x0720u, &ctrl720, 1u);
                }
                IOLog("XnuDisplay: eDP D0+Retrain rc=%d stg=%u cr=%u eq=%u tps=%u v=%u p=%u ls=%02x.%02x.%02x rdy=%#x cold=%d\n",
                      gX1EEdpLastRep.rc, gX1EEdpLastRep.stage, gX1EEdpLastRep.crLoops,
                      gX1EEdpLastRep.eqLoops, gX1EEdpLastRep.tpsUsed, gX1EEdpLastRep.swing,
                      gX1EEdpLastRep.preEmp, gX1EEdpLastRep.status[0], gX1EEdpLastRep.status[1],
                      gX1EEdpLastRep.status[2], gX1EEdpLastRep.mainlinkReady, coldPowerOn ? 1 : 0);
            } else {
                uint8_t d0 = 0x01u;
                rc = (x1eEdpDpcdWr(&ctx, 0x0600u, &d0, 1u) == 0) ? 0 : EIO;
            }
            // R3.3: 只要此前拉低过 EL_ON3，必须在视频流恢复且满足上电 >= 420 ms 间隔后无条件拉高 EL_ON3
            if (__atomic_load_n(&gX1EEdpElOn3IsOff, __ATOMIC_ACQUIRE) != 0u) {
                if (coldPowerOn && tPowerOnMs != 0ULL) {
                    const uint64_t elapsed = x1eEdpNowMs() - tPowerOnMs;
                    if (elapsed < kX1EEdpElOn3DelayMs)
                        IOSleep(static_cast<uint32_t>(kX1EEdpElOn3DelayMs - elapsed));
                }
                const int erc = x1eEdpSetElOn3(true);
                __atomic_store_n(&gX1EEdpElOn3IsOff, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gX1EEdpElOn3LastRc, -erc, __ATOMIC_RELEASE);
                if (erc == 0) {
                    __atomic_add_fetch(&gX1EEdpElOn3OnOk, 1ULL, __ATOMIC_RELAXED);
                    IOLog("XnuDisplay: R3.3 OLED EL_ON3 (PMC8380 gpio4) powered ON (cold=%d)\n",
                          coldPowerOn ? 1 : 0);
                    // R3.3: 拉高 EL_ON3 后对齐 drm_panel_enable + backlight_update_status 重发一次 0x720 + 亮度
                    if (coldPowerOn && (flags & 0x8u) != 0u) {
                        IOSleep(20);
                        const uint8_t blEn = 0x01u;
                        (void)x1eEdpDpcdWr(&ctx, 0x0720u, &blEn, 1u);
                        const uint16_t postRaw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
                        const uint8_t br[2] = {
                            static_cast<uint8_t>((postRaw >> 8) & 0xFFu),
                            static_cast<uint8_t>(postRaw & 0xFFu)
                        };
                        (void)x1eEdpDpcdWr(&ctx, 0x0722u, br, 2u);
                    }
                } else {
                    __atomic_add_fetch(&gX1EEdpElOn3Fail, 1ULL, __ATOMIC_RELAXED);
                    IOLog("XnuDisplay: R3.3 OLED EL_ON3 ON failed rc=%d\n", erc);
                }
            }
        }
        if (phyMap) phyMap->release();
        if (dpMap) dpMap->release();
    }
    if (gX1EEdpAuxLock)
        IOLockUnlock(gX1EEdpAuxLock);
    return rc;
}

static int x1eEdpRunSelfTest()
{
    if (!gX1EEdpAuxLock)
        gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock)
        IOLockLock(gX1EEdpAuxLock);

    int rc = ENOMEM;
    IOMemoryMap *dpMap = nullptr, *phyMap = nullptr;
    X1EEdpHwCtx ctx = {};
    if (x1eEdpMapPair(&dpMap, &phyMap, ctx)) {
        x1e_edp_link::EdpOps ops = {
            &ctx, x1eEdpDpRd32, x1eEdpDpWr32, x1eEdpPhyRd32, x1eEdpPhyWr32,
            x1eEdpDpcdRd, x1eEdpDpcdWr, x1eEdpDelayUsCtx
        };
        if (x1e_edp_link::captureSnapshot(ops, gX1EEdpSnap)) {
            int d3Rc = x1e_edp_link::enterD3(ops);
            IOSleep(100);
            gX1EEdpLastRep = x1e_edp_link::exitD0AndRetrain(ops, gX1EEdpSnap);
            if (d3Rc == 0 && gX1EEdpLastRep.rc == 0)
                __atomic_add_fetch(&gX1EEdpRetrainOk, 1ULL, __ATOMIC_RELAXED);
            else
                __atomic_add_fetch(&gX1EEdpRetrainFail, 1ULL, __ATOMIC_RELAXED);
            rc = (d3Rc == 0 && gX1EEdpLastRep.rc == 0) ? 0 : EIO;
            IOLog("XnuDisplay: eDP self-test d3=%d retrain_rc=%d stg=%u cr=%u eq=%u tps=%u ls=%02x.%02x.%02x rdy=%#x\n",
                  d3Rc, gX1EEdpLastRep.rc, gX1EEdpLastRep.stage, gX1EEdpLastRep.crLoops,
                  gX1EEdpLastRep.eqLoops, gX1EEdpLastRep.tpsUsed,
                  gX1EEdpLastRep.status[0], gX1EEdpLastRep.status[1], gX1EEdpLastRep.status[2],
                  gX1EEdpLastRep.mainlinkReady);
        } else {
            rc = EIO;
        }
        if (phyMap) phyMap->release();
        if (dpMap) dpMap->release();
    }
    if (gX1EEdpAuxLock)
        IOLockUnlock(gX1EEdpAuxLock);
    return rc;
}

#include "X1EBacklight.h"

static int x1eEdpSetPercent(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    uint16_t raw = 0;
    if (pct > 0) {
        raw = (uint16_t)(((uint32_t)pct * gX1EBrightnessMaxRaw + 50u) / 100u);
        if (raw < 20u) raw = 20u;
    }
    return x1eEdpSetRaw(raw, true);
}

static int x1eEdpStep(int delta)
{
    uint16_t cur = gX1EBrightnessRaw;
    int best = 0;
    int bestDiff = 0x7fffffff;
    for (int i = 0; i < 16; ++i) {
        int d = (int)kX1EOledStepTable[i] - (int)cur;
        if (d < 0) d = -d;
        if (d < bestDiff) {
            bestDiff = d;
            best = i;
        }
    }
    int next = best + delta;
    if (next < 0) next = 0;
    if (next > 15) next = 15;
    uint16_t raw = kX1EOledStepTable[next];
    if (gX1EBrightnessMaxRaw != 2047u)
        raw = (uint16_t)(((uint32_t)raw * gX1EBrightnessMaxRaw) / 2047u);
    return x1eEdpSetRaw(raw, true);
}

static int x1eBrightnessSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EBrightnessPct, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value == -1)
        return x1eEdpStep(-1);
    if (value == -2)
        return x1eEdpStep(+1);
    if (value < 0 || value > 100)
        return EINVAL;
    return x1eEdpSetPercent(value);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eBrightnessSysctl, "I",
            "X1E G6-2 OLED brightness percent (0..100; -1 step down, -2 step up)");

static int x1eEdpAuxSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EEdpAuxState, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    auto *display = gX1EDisplay;
    if (!display)
        return ENODEV;
    if (value == 1) {
        IODeviceMemory *edpMem = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize);
        if (!edpMem) return ENOMEM;
        IOMemoryMap *edpMap = edpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
        edpMem->release();
        if (!edpMap) return ENOMEM;
        volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(edpMap->getVirtualAddress());
        uint32_t hwVer = x1e_edp_aux::rd32(base, x1e_edp_aux::kAhbHwVer);
        uint32_t intr0 = x1e_edp_aux::rd32(base, x1e_edp_aux::kAhbIntrStatus);
        uint32_t ctrl0 = x1e_edp_aux::rd32(base, x1e_edp_aux::kAuxCtrl);
        uint32_t stat0 = x1e_edp_aux::rd32(base, x1e_edp_aux::kAuxStatus);
        uint8_t d0[4] = {}, d700[8] = {}, d720[8] = {}, d734[4] = {};
        auto r0   = x1e_edp_aux::dpcdRead(base, 0x0000u, d0, 4, x1eAuxDelayUs);
        auto r700 = x1e_edp_aux::dpcdRead(base, 0x0700u, d700, 8, x1eAuxDelayUs);
        auto r720 = x1e_edp_aux::dpcdRead(base, 0x0720u, d720, 8, x1eAuxDelayUs);
        auto r734 = x1e_edp_aux::dpcdRead(base, 0x0734u, d734, 4, x1eAuxDelayUs);
        x1eEdpInitLocked(base);
        edpMap->release();
        char buf[384];
        snprintf(buf, sizeof(buf),
            "hw=0x%08x intr=0x%08x ctrl=0x%08x stat=0x%08x "
            "r0(%d,0x%x)=%02x%02x%02x%02x "
            "r700(%d,0x%x)=%02x%02x%02x%02x%02x%02x%02x%02x "
            "r720(%d,0x%x)=%02x%02x%02x%02x%02x%02x%02x%02x "
            "r734(%d,0x%x)=%02x%02x%02x%02x",
            hwVer, intr0, ctrl0, stat0,
            r0.rc, r0.intrStatus & 0xFFu, d0[0], d0[1], d0[2], d0[3],
            r700.rc, r700.intrStatus & 0xFFu, d700[0], d700[1], d700[2], d700[3], d700[4], d700[5], d700[6], d700[7],
            r720.rc, r720.intrStatus & 0xFFu, d720[0], d720[1], d720[2], d720[3], d720[4], d720[5], d720[6], d720[7],
            r734.rc, r734.intrStatus & 0xFFu, d734[0], d734[1], d734[2], d734[3]);
        display->setProperty("X1EEdpAuxProbe", buf);
        IOLog("XnuDisplay: G6-2 eDP AUX probe: %s\n", buf);
        __atomic_store_n(&gX1EEdpAuxState, (r700.rc == 0 && r720.rc == 0) ? 1 : -1, __ATOMIC_RELEASE);
        return 0;
    }
    if (value >= 0 && value <= 100) {
        int rc = x1eEdpSetPercent(value);
        __atomic_store_n(&gX1EEdpAuxState, rc == 0 ? value : -2, __ATOMIC_RELEASE);
        return rc;
    }
    return EINVAL;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_aux, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eEdpAuxSysctl, "I",
            "X1E G6-2 eDP AUX DPCD probe (1=probe, 0/2..100=set brightness)");


// ============================================================================
// X1E80100 SCMI/CPUCP CPU Frequency Scaling (4.63)
// ============================================================================
static IOLock *gX1ECpuFreqLock = nullptr;
static IOMemoryMap *gX1ECpucpTxMap = nullptr;
static IOMemoryMap *gX1EScmiShmemMap = nullptr;
static volatile uint8_t *gX1ECpucpTxBase = nullptr;
static volatile uint8_t *gX1EScmiShmemBase = nullptr;
static uint16_t gX1EScmiToken = 1u;
static uint32_t gX1ECpuLevels[32] = {};
static uint32_t gX1ECpuLevelCount = 0u;
static uint32_t gX1ECpuCurKhz = 2976000u;
static uint32_t gX1ECpuMinKhz = 710400u;
static uint32_t gX1ECpuMaxKhz = 3417600u;
static uint32_t gX1ECpuSustainedKhz = 3417600u;
static uint32_t gX1ECpuSustainedLvl = 0u;
static uint32_t gX1ECpuFreqMult = 1u; // kHz per perf_level unit (computed from sustained_freq / sustained_level)
static int gX1ECpuFreqGov = 0;        // 0=manual, 1=dynamic, 2=max, 3=cluster-dvfs+tsens
static bool gX1ECpuFreqReady = false;
static thread_call_t gX1ECpuGovCall = nullptr;
static uint64_t gX1ECpuGovLastFrames = 0u;
static uint32_t gX1ECpuGovIdleTicks = 0u;

// A2/A3: Per-cluster 13-OPP state & TSENS v2 thermal state
static uint32_t gX1EClusterHwLvl[3] = { 12u, 12u, 12u };
static volatile uint32_t gX1EClusterCurKhz[3] = { 3417600u, 3417600u, 3417600u };
static volatile uint32_t gX1EClusterUtil1s[3] = { 0u, 0u, 0u };
static uint32_t gX1EClusterHoldTicks[3] = { 0u, 0u, 0u };
static uint32_t gX1EClusterDownDiv[3] = { 0u, 0u, 0u };
static uint64_t gX1EPrevCpuBusy[12] = {};
static uint64_t gX1EPrevCpuIdle[12] = {};
static bool gX1EPerCpuInit = false;
static constexpr uint32_t kX1EUtilWinTicks = 20u; // 20 * 50 ms = 1.0 s
static uint32_t gX1EUtilRing[3][kX1EUtilWinTicks] = {};
static uint32_t gX1EUtilRingIdx = 0u;
static uint32_t gX1EUtilRingCount = 0u;

static IOLock *gX1ETsensLock = nullptr;
static IOMemoryMap *gX1ETsensMaps[x1e_tsens::kNumControllers] = {};
static volatile uint8_t *gX1ETsensBases[x1e_tsens::kNumControllers] = {};
static bool gX1ETsensMapFailed = false;
static x1e_tsens::Snapshot gX1ETsensLastSnap = {};
static volatile int32_t gX1EThermalLimitC = 95;
static volatile int32_t gX1EThermalState = 0; // 0=normal, 1=soft(2.52GHz), 2=crit(806MHz+GPU390)
static volatile uint32_t gX1EThermalMaxLvl = 12u;

static bool x1eCpuFreqEnsureMappedLocked()
{
    if (gX1ECpucpTxBase && gX1EScmiShmemBase)
        return true;
    IODeviceMemory *txMem = IODeviceMemory::withRange(x1e_cpufreq::kCpucpTxPhys, x1e_cpufreq::kCpucpMboxSize);
    if (!txMem) return false;
    gX1ECpucpTxMap = txMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    txMem->release();
    if (!gX1ECpucpTxMap) return false;

    IODeviceMemory *shMem = IODeviceMemory::withRange(x1e_cpufreq::kScmiShmemPhys, x1e_cpufreq::kScmiShmemSize);
    if (!shMem) {
        gX1ECpucpTxMap->release();
        gX1ECpucpTxMap = nullptr;
        return false;
    }
    gX1EScmiShmemMap = shMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    shMem->release();
    if (!gX1EScmiShmemMap) {
        gX1ECpucpTxMap->release();
        gX1ECpucpTxMap = nullptr;
        return false;
    }
    gX1ECpucpTxBase = reinterpret_cast<volatile uint8_t *>(gX1ECpucpTxMap->getVirtualAddress());
    gX1EScmiShmemBase = reinterpret_cast<volatile uint8_t *>(gX1EScmiShmemMap->getVirtualAddress());
    return true;
}

static constexpr uint32_t kX1EOppKhz[13] = {
    710400u,  806400u,  998400u,  1190400u, 1440000u,
    1670400u, 1920000u, 2188800u, 2515200u, 2707200u,
    2976000u, 3206400u, 3417600u
};
static volatile int gX1ECpuGovSleeping = 0;

static uint32_t x1eCpuLevelToKhz(uint32_t lvl)
{
    if (lvl < 13u)
        return kX1EOppKhz[lvl];
    if (gX1ECpuSustainedLvl > 0u && gX1ECpuSustainedKhz > 0u)
        return (uint32_t)(((uint64_t)lvl * gX1ECpuSustainedKhz + (gX1ECpuSustainedLvl / 2u)) / gX1ECpuSustainedLvl);
    return lvl * gX1ECpuFreqMult;
}

static uint32_t x1eCpuKhzToNearestLevel(uint32_t wantKhz)
{
    if (wantKhz <= 12u)
        return wantKhz;
    uint32_t bestLvl = 0u;
    uint32_t bestDiff = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < 13u; ++i) {
        uint32_t khz = kX1EOppKhz[i];
        uint32_t d = (khz > wantKhz) ? (khz - wantKhz) : (wantKhz - khz);
        if (d < bestDiff) {
            bestDiff = d;
            bestLvl = i;
        }
    }
    return bestLvl;
}

static int x1eCpuFreqProbeLocked(char *outBuf, size_t outSize)
{
    if (!x1eCpuFreqEnsureMappedLocked())
        return ENOMEM;

    auto rv = x1e_cpufreq::scmiXfer(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                    x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgVersion,
                                    nullptr, 0, gX1EScmiToken++, x1eAuxDelayUs);
    uint32_t ver = (rv.rc == 0 && rv.rxWords >= 1u) ? rv.rx[0] : 0u;

    uint32_t dom0 = 0u;
    auto ra = x1e_cpufreq::scmiXfer(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                    x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgDomAttrs,
                                    &dom0, 1, gX1EScmiToken++, x1eAuxDelayUs);
    if (ra.rc == 0 && ra.rxWords >= 4u) {
        gX1ECpuSustainedKhz = ra.rx[2];
        gX1ECpuSustainedLvl = ra.rx[3];
    }

    // Enumerate OPPs for domain 0
    gX1ECpuLevelCount = 0u;
    uint32_t idx = 0u;
    for (int page = 0; page < 4 && gX1ECpuLevelCount < 32u; ++page) {
        uint32_t req[2] = { 0u, idx };
        auto rl = x1e_cpufreq::scmiXfer(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                        x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgDescLevels,
                                        req, 2, gX1EScmiToken++, x1eAuxDelayUs);
        if (rl.rc != 0 || rl.rxWords < 1u)
            break;
        uint32_t numRet = rl.rx[0] & 0xFFFu;
        uint32_t numRem = (rl.rx[0] >> 16) & 0xFFFFu;
        // Each level entry is 3 words (12 bytes): perf_level, power_cost, attrs
        // In SCMI v3.2 (>= 0x40000), entry is 6 words (24 bytes); detect from rxWords!
        uint32_t stride = (numRet > 0u && ((rl.rxWords - 1u) / numRet) >= 6u) ? 6u : 3u;
        for (uint32_t j = 0; j < numRet && gX1ECpuLevelCount < 32u; ++j) {
            uint32_t wOff = 1u + j * stride;
            if (wOff < rl.rxWords) {
                gX1ECpuLevels[gX1ECpuLevelCount++] = rl.rx[wOff];
            }
        }
        idx += numRet;
        if (numRem == 0u || numRet == 0u)
            break;
    }

    if (gX1ECpuLevelCount > 0u) {
        gX1ECpuMinKhz = x1eCpuLevelToKhz(gX1ECpuLevels[0]);
        gX1ECpuMaxKhz = x1eCpuLevelToKhz(gX1ECpuLevels[gX1ECpuLevelCount - 1u]);
    }

    uint32_t cur[3] = { 0, 0, 0 };
    int rcGet[3] = { -1, -1, -1 };
    for (uint32_t d = 0; d < 3u; ++d) {
        rcGet[d] = x1e_cpufreq::perfGetLevel(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                             d, &cur[d], gX1EScmiToken++, x1eAuxDelayUs);
    }
    if (rcGet[0] == 0) {
        for (uint32_t d = 0; d < 3u; ++d) {
            uint32_t l = (rcGet[d] == 0 && cur[d] <= 12u) ? cur[d] : 12u;
            gX1EClusterHwLvl[d] = l;
            __atomic_store_n(&gX1EClusterCurKhz[d], x1eCpuLevelToKhz(l), __ATOMIC_RELEASE);
        }
        gX1ECpuCurKhz = x1eCpuLevelToKhz(cur[0]);
        gX1ECpuFreqReady = true;
    }

    if (outBuf && outSize > 0) {
        snprintf(outBuf, outSize,
            "ver=0x%x(rc=%d) sust=%ukHz/lvl=%u nOpp=%u min=%u max=%u cur=[%u(%ukHz),%u(%ukHz),%u(%ukHz)] rc=[%d,%d,%d]",
            ver, rv.rc, gX1ECpuSustainedKhz, gX1ECpuSustainedLvl, gX1ECpuLevelCount,
            gX1ECpuMinKhz, gX1ECpuMaxKhz,
            cur[0], x1eCpuLevelToKhz(cur[0]),
            cur[1], x1eCpuLevelToKhz(cur[1]),
            cur[2], x1eCpuLevelToKhz(cur[2]),
            rcGet[0], rcGet[1], rcGet[2]);
    }
    return (rv.rc == 0 && rcGet[0] == 0) ? 0 : EIO;
}

// scmiRc, if given, gets the last failed transfer's own code instead of a plain EIO
static int x1eCpuFreqSetAllClustersKhz(uint32_t wantKhz, int *scmiRc = nullptr)
{
    if (!gX1ECpuFreqLock)
        gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock)
        IOLockLock(gX1ECpuFreqLock);

    if (!gX1ECpuFreqReady) {
        char tmp[256];
        if (x1eCpuFreqProbeLocked(tmp, sizeof(tmp)) != 0) {
            if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
            return EIO;
        }
    }

    uint32_t lvl = x1eCpuKhzToNearestLevel(wantKhz);
    int rc = 0;
    for (uint32_t d = 0; d < 3u; ++d) {
        int r = x1e_cpufreq::perfSetLevel(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                          d, lvl, gX1EScmiToken++, x1eAuxDelayUs);
        if (r != 0) rc = r;
    }
    if (scmiRc) *scmiRc = rc;
    uint32_t rb = 0;
    (void)x1e_cpufreq::perfGetLevel(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                         0u, &rb, gX1EScmiToken++, x1eAuxDelayUs);
    uint32_t actualKhz = x1eCpuLevelToKhz(lvl);
    if (rc == 0) {
        for (uint32_t d = 0; d < 3u; ++d) {
            gX1EClusterHwLvl[d] = lvl;
            __atomic_store_n(&gX1EClusterCurKhz[d], actualKhz, __ATOMIC_RELEASE);
        }
        gX1ECpuCurKhz = actualKhz;
    }

    if (gX1ECpuFreqLock)
        IOLockUnlock(gX1ECpuFreqLock);

    if (gX1EDisplay) {
        char buf[160];
        snprintf(buf, sizeof(buf), "want=%u lvl=%u rb=%u actual=%ukHz rc=%d",
                 wantKhz, lvl, rb, actualKhz, rc);
        gX1EDisplay->setProperty("X1ECpuFreqState", buf);
    }
    return rc == 0 ? 0 : EIO;
}

static int x1eCpuFreqSetClusterLevels(const uint32_t wantLvls[3], bool force)
{
    if (!gX1ECpuFreqLock)
        gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock)
        IOLockLock(gX1ECpuFreqLock);

    if (!gX1ECpuFreqReady) {
        char tmp[256];
        if (x1eCpuFreqProbeLocked(tmp, sizeof(tmp)) != 0) {
            if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
            return EIO;
        }
    }

    int rc = 0;
    uint32_t maxKhz = 0u;
    for (uint32_t d = 0; d < 3u; ++d) {
        uint32_t lvl = (wantLvls[d] <= 12u) ? wantLvls[d] : 12u;
        if (force || lvl != gX1EClusterHwLvl[d]) {
            int r = x1e_cpufreq::perfSetLevel(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                              d, lvl, gX1EScmiToken++, x1eAuxDelayUs);
            if (r == 0) {
                gX1EClusterHwLvl[d] = lvl;
                __atomic_store_n(&gX1EClusterCurKhz[d], x1eCpuLevelToKhz(lvl), __ATOMIC_RELEASE);
            } else {
                rc = r;
            }
        }
        uint32_t cKhz = x1eCpuLevelToKhz(gX1EClusterHwLvl[d]);
        if (cKhz > maxKhz)
            maxKhz = cKhz;
    }
    if (maxKhz > 0u)
        __atomic_store_n(&gX1ECpuCurKhz, maxKhz, __ATOMIC_RELEASE);

    if (gX1ECpuFreqLock)
        IOLockUnlock(gX1ECpuFreqLock);
    return rc == 0 ? 0 : EIO;
}

static int x1eCpuFreqProbeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = gX1ECpuFreqReady ? 1 : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
    char buf[384] = {};
    int rc = x1eCpuFreqProbeLocked(buf, sizeof(buf));
    if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
    if (gX1EDisplay) gX1EDisplay->setProperty("X1ECpuFreqProbe", buf);
    IOLog("X1ECpuFreq: probe rc=%d %s\n", rc, buf);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eCpuFreqProbeSysctl, "I",
            "X1E SCMI CPUCP cpufreq probe (write 1 to probe domains & OPPs)");

static int x1eCpuFreqKhzSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = (int)__atomic_load_n(&gX1ECpuCurKhz, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    uint32_t want = (uint32_t)val;
    if (val == 1) want = gX1ECpuMaxKhz;       // shortcut: 1 = max
    else if (val == 2) want = gX1ECpuMinKhz;  // shortcut: 2 = min
    else if (val == 3) want = 2515200u;       // shortcut: 3 = balanced
    if (want < 500000u || want > 5000000u) return EINVAL;
    return x1eCpuFreqSetAllClustersKhz(want);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_khz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eCpuFreqKhzSysctl, "I",
            "X1E SCMI CPU frequency in kHz (read=cur, write=target kHz; 1=max, 2=min, 3=balanced)");

extern "C" uint32_t avenrun[3];
extern "C" uint32_t sched_load_average;

static x1e_tsens::Snapshot x1eTsensSampleAndUpdate()
{
    if (!gX1ETsensLock)
        gX1ETsensLock = IOLockAlloc();
    if (gX1ETsensLock)
        IOLockLock(gX1ETsensLock);

    bool ready = (gX1ETsensBases[0] != nullptr);
    if (!ready && !gX1ETsensMapFailed) {
        bool allOk = true;
        for (uint32_t c = 0; c < x1e_tsens::kNumControllers; ++c) {
            IODeviceMemory *m = IODeviceMemory::withRange(x1e_tsens::kTmPhys[c], x1e_tsens::kTmSize);
            if (!m) {
                allOk = false;
                break;
            }
            gX1ETsensMaps[c] = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (!gX1ETsensMaps[c]) {
                allOk = false;
                break;
            }
            gX1ETsensBases[c] = reinterpret_cast<volatile uint8_t *>(gX1ETsensMaps[c]->getVirtualAddress());
        }
        if (!allOk) {
            gX1ETsensMapFailed = true;
            for (uint32_t c = 0; c < x1e_tsens::kNumControllers; ++c) {
                gX1ETsensBases[c] = nullptr;
                if (gX1ETsensMaps[c]) {
                    gX1ETsensMaps[c]->release();
                    gX1ETsensMaps[c] = nullptr;
                }
            }
        }
    }

    x1e_tsens::Snapshot snap = x1e_tsens::sampleAll(gX1ETsensBases);
    if (snap.valid) {
        gX1ETsensLastSnap = snap;
        int32_t limitC = __atomic_load_n(&gX1EThermalLimitC, __ATOMIC_RELAXED);
        if (limitC < 70) limitC = 70;
        if (limitC > 105) limitC = 105;
        int32_t prev = __atomic_load_n(&gX1EThermalState, __ATOMIC_RELAXED);
        int32_t next = prev;
        if (snap.overallMaxMc >= (limitC + 5) * 1000) {
            next = 2;
        } else if (snap.overallMaxMc >= limitC * 1000) {
            next = (prev == 2) ? 1 : 1;
        } else if (snap.overallMaxMc <= (limitC - 5) * 1000) {
            next = 0;
        } else if (prev == 2) {
            next = 1;
        }
        if (next != prev) {
            int32_t whole = snap.overallMaxMc / 1000;
            int32_t frac = (snap.overallMaxMc >= 0 ? snap.overallMaxMc : -snap.overallMaxMc) % 1000 / 100;
            IOLog("[X1E-TSENS] thermal state %d -> %d (max=%d.%dC limit=%dC)\n",
                  prev, next, whole, frac, limitC);
            __atomic_store_n(&gX1EThermalState, next, __ATOMIC_RELEASE);
        }
        uint32_t maxLvl = (next == 2) ? 1u : (next == 1 ? 8u : 12u);
        __atomic_store_n(&gX1EThermalMaxLvl, maxLvl, __ATOMIC_RELEASE);

        // Route 2: 5-tier GPU thermal ceiling with hysteresis so sustained OC never overheats:
        //   next==2 (overtemp) -> OPP 2 (390 MHz)
        //   next==1 (>=limitC) -> OPP 9 (1100 MHz)
        //   >=86 C             -> OPP 11 (1250 MHz stock ceiling)
        //   >=80 C             -> OPP 12 (1375 MHz)
        //   <76 C              -> OPP 13 (1500 MHz)
        static int32_t sGpuThermalOpp = 13;
        int32_t gpuThermalOpp = sGpuThermalOpp;
        if (next == 2) {
            gpuThermalOpp = 2;
        } else if (next == 1) {
            gpuThermalOpp = 9;
        } else if (snap.overallMaxMc >= 86000) {
            gpuThermalOpp = 11;
        } else if (snap.overallMaxMc >= 80000) {
            gpuThermalOpp = (sGpuThermalOpp <= 11) ? 11 : 12;
        } else if (snap.overallMaxMc >= 76000) {
            gpuThermalOpp = (sGpuThermalOpp < 12) ? 12 : sGpuThermalOpp;
        } else {
            gpuThermalOpp = 13;
        }
        if (gpuThermalOpp != sGpuThermalOpp) {
            if (gpuThermalOpp <= 12 || sGpuThermalOpp <= 12) {
                int32_t whole = snap.overallMaxMc / 1000;
                int32_t frac = (snap.overallMaxMc >= 0 ? snap.overallMaxMc : -snap.overallMaxMc) % 1000 / 100;
                IOLog("[X1E-TSENS] gpu thermal cap OPP %d -> %d (max=%d.%dC)\n",
                      sGpuThermalOpp, gpuThermalOpp, whole, frac);
            }
            sGpuThermalOpp = gpuThermalOpp;
        }
        __atomic_store_n(&x1e_gpu_thermal_max_opp, gpuThermalOpp, __ATOMIC_RELEASE);
    }

    x1e_tsens::Snapshot copy = gX1ETsensLastSnap;
    if (gX1ETsensLock)
        IOLockUnlock(gX1ETsensLock);
    return copy;
}

static int gX1EInputBoost = 1;
// 存储 I/O 保底档位（0=关，1..12=kX1EOppKhz 档位）：单流 I/O 线程大部分时间阻塞，按利用率看不到它，
// 钉页/解钉等 CPU 工作会停在 ~0.8 GHz（2026-12-21 USB4 NVMe 单流读实测）。
static int gX1EIoBoostLvl = 12;

static void x1eWakeCpuGovAsync(void)
{
    if (gX1ECpuGovCall && __atomic_load_n(&gX1ECpuFreqGov, __ATOMIC_RELAXED) == 3)
        thread_call_enter(gX1ECpuGovCall);
}

static uint32_t x1eClusterTargetLvl(uint32_t d, const uint32_t maxU[3], const uint32_t sumU[3],
                                      uint32_t totalBusyPct, uint32_t busiestCluster, bool uiActive,
                                      bool inputBoost, bool animBoost, uint32_t top1Cluster, uint32_t top2Cluster)
{
    uint32_t lvl = 0u;
    const bool uiBoost = inputBoost || animBoost;
    const uint32_t fullThr = uiBoost ? 25u : 40u;
    if (maxU[d] >= fullThr || sumU[d] >= 75u || (totalBusyPct >= 75u && d == busiestCluster)) {
        lvl = 12u; // 3417600 kHz
    } else if (maxU[d] >= 45u) {
        lvl = 10u; // 2976000 kHz
    } else if (maxU[d] >= 35u) {
        lvl = 8u;  // 2515200 kHz
    } else if (maxU[d] >= 25u) {
        lvl = 6u;  // 1920000 kHz
    } else if (maxU[d] >= 18u) {
        lvl = 5u;  // 1670400 kHz
    } else if (maxU[d] >= 12u) {
        lvl = 3u;  // 1190400 kHz
    } else if (maxU[d] >= 6u) {
        lvl = 2u;  // 998400 kHz
    } else if (maxU[d] >= 3u) {
        lvl = 1u;  // 806400 kHz
    }
    if (uiBoost) {
        const uint32_t busyThr = inputBoost ? 60u : 50u;
        if (totalBusyPct >= busyThr) {
            // 5.26 / 5.36: Under concurrent CPU load during active HID interaction or sustained UI animation
            // (e.g. cold-starting Maps/Photos while dragging Safari or scrolling), hold top-2 clusters at 3.42 GHz
            // and 3rd cluster at 2.98 GHz to prevent WindowServer CPU encode jitter; drops when idle.
            if ((d == top1Cluster || d == top2Cluster) && lvl < 12u)
                lvl = 12u; // 3417600 kHz
            else if (lvl < 10u)
                lvl = 10u; // 2976000 kHz
        } else if ((d == top1Cluster || d == top2Cluster) && lvl < 10u) {
            lvl = 10u; // 2976000 kHz floor on top-2 active clusters during 550ms input / sustained animation window
        } else if (lvl < 5u) {
            lvl = 5u;  // 1670400 kHz floor on remaining cluster
        }
    } else if (uiActive && d == busiestCluster && lvl < 5u) {
        lvl = 5u; // 1670400 kHz floor only on the active UI cluster
    }
    return lvl;
}

static int x1eInputBoostSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1EInputBoost, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    __atomic_store_n(&gX1EInputBoost, val, __ATOMIC_RELEASE);
    if (X1EPlatformShared *shared = x1ePlatformShared()) {
        __atomic_store_n(&shared->inputBoostDisabled, val ? 0u : 1u, __ATOMIC_RELEASE);
        if (!val)
            __atomic_store_n(&shared->lastUserInputAbs, 0ULL, __ATOMIC_RELEASE);
    }
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_input_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eInputBoostSysctl, "I",
            "X1E S1: HID/cursor 250ms input boost for gov=3 (0=off, 1=on)");

static int x1eIoBoostSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1EIoBoostLvl, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 12) return EINVAL;
    __atomic_store_n(&gX1EIoBoostLvl, val, __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_io_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eIoBoostSysctl, "I",
            "X1E gov=3 storage I/O floor level for active clusters within 30ms of I/O (0=off, 1..12)");

static x1e_cputopo::Topology x1eDetectedTopology()
{
    x1e_cputopo::Topology detected;
    if (x1e_cputopo::detect(ml_get_cpu_number, detected))
        return detected;
    return x1e_cputopo::defaultTopology();
}

static void x1eCpuGovTick(thread_call_param_t, thread_call_param_t)
{
    if (__atomic_load_n(&gX1ECpuGovSleeping, __ATOMIC_ACQUIRE) != 0)
        return;
    int gov = __atomic_load_n(&gX1ECpuFreqGov, __ATOMIC_ACQUIRE);
    if (gov == 0)
        return;

    X1EPlatformShared *shared = x1ePlatformShared();
    const bool boostEnabled = (__atomic_load_n(&gX1EInputBoost, __ATOMIC_RELAXED) != 0);
    bool inputBoost = false;
    if (gov == 3 && shared && boostEnabled) {
        const uint64_t lastIn = __atomic_load_n(&shared->lastUserInputAbs, __ATOMIC_ACQUIRE);
        const uint64_t nowAbs = mach_absolute_time();
        if (lastIn != 0ULL && nowAbs >= lastIn) {
            uint64_t dtNs = 0ULL;
            absolutetime_to_nanoseconds(nowAbs - lastIn, &dtNs);
            if (dtNs <= 550000000ULL)
                inputBoost = true;
        }
    }

    // 存储 I/O 保底：30 ms 内有 I/O 时，把有活动（maxU >= 5%）的簇抬到 gX1EIoBoostLvl
    const uint32_t ioBoostLvl = static_cast<uint32_t>(__atomic_load_n(&gX1EIoBoostLvl, __ATOMIC_RELAXED));
    bool ioBoost = false;
    if (gov == 3 && shared && ioBoostLvl != 0u) {
        const uint32_t lastIo = __atomic_load_n(&shared->storageIoLastMs, __ATOMIC_ACQUIRE);
        if (lastIo != 0u && static_cast<uint32_t>(x1eUptimeMs32() - lastIo) <= 30u)
            ioBoost = true;
    }

    static uint64_t lastThermalSample = 0;
    const uint64_t sampleTime = mach_absolute_time();
    uint64_t sinceThermal = 0;
    if (sampleTime >= lastThermalSample)
        absolutetime_to_nanoseconds(sampleTime - lastThermalSample, &sinceThermal);
    if (!lastThermalSample || sampleTime < lastThermalSample || sinceThermal >= 450000000ULL) {
        lastThermalSample = sampleTime;
        (void)x1eTsensSampleAndUpdate();
    }
    uint32_t thermalMaxLvl = __atomic_load_n(&gX1EThermalMaxLvl, __ATOMIC_ACQUIRE);
    if (thermalMaxLvl > 12u) thermalMaxLvl = 12u;

    uint64_t frames = gX1EDisplay ? __atomic_load_n(&gX1EDisplay->fFrames, __ATOMIC_RELAXED) : 0u;
    bool uiActive = (frames != gX1ECpuGovLastFrames);
    gX1ECpuGovLastFrames = frames;
    static uint32_t gX1ECpuAnimStreak = 0u;
    if (uiActive && gov == 3 && boostEnabled) {
        if (gX1ECpuAnimStreak < 20u)
            gX1ECpuAnimStreak++;
    } else {
        gX1ECpuAnimStreak = 0u;
    }
    const bool animBoost = (gX1ECpuAnimStreak >= 3u);

    if (gov == 3) {
        const x1e_cputopo::Topology topo = x1eDetectedTopology();
        x1e_cputopo::SampleResult sample = x1e_cputopo::sampleClusters(
            topo.map, x1e_get_cpu_busy_idle, gX1EPrevCpuBusy, gX1EPrevCpuIdle, gX1EPerCpuInit);
        const uint32_t *maxU = sample.maxU;
        const uint32_t *sumU = sample.sumU;
        if (sample.ok && gX1EPerCpuInit) {
            uint32_t rIdx = gX1EUtilRingIdx;
            gX1EUtilRingIdx = (rIdx + 1u) % kX1EUtilWinTicks;
            if (gX1EUtilRingCount < kX1EUtilWinTicks)
                gX1EUtilRingCount++;
            uint32_t peakMaxU = 0u;
            for (uint32_t d = 0; d < 3u; ++d) {
                if (maxU[d] > peakMaxU) peakMaxU = maxU[d];
                gX1EUtilRing[d][rIdx] = sample.avgU[d];
                uint32_t acc = 0u;
                for (uint32_t k = 0; k < gX1EUtilRingCount; ++k)
                    acc += gX1EUtilRing[d][k];
                __atomic_store_n(&gX1EClusterUtil1s[d],
                                 gX1EUtilRingCount ? (acc / gX1EUtilRingCount) : 0u,
                                 __ATOMIC_RELAXED);
            }
            if (shared)
                __atomic_store_n(&shared->cpuMaxClusterUtil, peakMaxU, __ATOMIC_RELAXED);

            uint32_t totalBusyPct = sumU[0] + sumU[1] + sumU[2];
            uint32_t busiestCluster = 0u;
            if (sumU[1] > sumU[busiestCluster]) busiestCluster = 1u;
            if (sumU[2] > sumU[busiestCluster]) busiestCluster = 2u;

            uint32_t top1Cluster = busiestCluster;
            uint32_t top2Cluster = (top1Cluster == 0u) ? 1u : 0u;
            for (uint32_t d = 0; d < 3u; ++d) {
                if (d != top1Cluster && sumU[d] >= sumU[top2Cluster])
                    top2Cluster = d;
            }

            uint32_t nextL[3] = { gX1EClusterHwLvl[0], gX1EClusterHwLvl[1], gX1EClusterHwLvl[2] };
            bool anyChange = false;
            for (uint32_t d = 0; d < 3u; ++d) {
                uint32_t curL = gX1EClusterHwLvl[d];
                uint32_t wantL = x1eClusterTargetLvl(d, maxU, sumU, totalBusyPct, busiestCluster, uiActive,
                                                     inputBoost, animBoost, top1Cluster, top2Cluster);
                if (ioBoost && maxU[d] >= 5u && wantL < ioBoostLvl)
                    wantL = ioBoostLvl;
                if (wantL > thermalMaxLvl)
                    wantL = thermalMaxLvl;

                if (wantL > curL) {
                    nextL[d] = wantL;
                    gX1EClusterHoldTicks[d] = (inputBoost || animBoost) ? 16u : 6u; // hold ~200-300 ms before down-stepping
                    gX1EClusterDownDiv[d] = 0u;
                } else if (curL > thermalMaxLvl) {
                    nextL[d] = thermalMaxLvl;
                    gX1EClusterHoldTicks[d] = 0u;
                    gX1EClusterDownDiv[d] = 0u;
                } else if (wantL < curL) {
                    if (gX1EClusterHoldTicks[d] > 0u) {
                        gX1EClusterHoldTicks[d]--;
                        nextL[d] = curL;
                    } else if ((++gX1EClusterDownDiv[d] & 1u) != 0u) {
                        nextL[d] = curL; // step every 2 ticks
                    } else {
                        nextL[d] = (curL >= wantL + 2u) ? (curL - 2u) : wantL;
                    }
                } else {
                    gX1EClusterDownDiv[d] = 0u;
                }
                if (nextL[d] != curL)
                    anyChange = true;
            }
            if (anyChange && gX1ECpuFreqReady) {
                (void)x1eCpuFreqSetClusterLevels(nextL, false);
            }
        } else if (sample.ok) {
            gX1EPerCpuInit = true;
        }
    } else {
        // Legacy gov=1 / gov=2 behavior with TSENS thermal ceiling
        uint32_t load1m = __atomic_load_n(&avenrun[0], __ATOMIC_RELAXED);
        uint32_t schedLoad = __atomic_load_n(&sched_load_average, __ATOMIC_RELAXED);
        bool cpuActive = (schedLoad >= 1u) || (load1m >= 200u);
        bool active = (gov == 2) || uiActive || cpuActive;
        uint32_t target = gX1ECpuCurKhz;
        if (active) {
            gX1ECpuGovIdleTicks = 0u;
            target = gX1ECpuMaxKhz;
        } else {
            gX1ECpuGovIdleTicks++;
            if (gX1ECpuGovIdleTicks >= 60u) target = 998400u;       // 6s idle -> 1.0 GHz
            else if (gX1ECpuGovIdleTicks >= 30u) target = 1670400u; // 3s idle -> 1.67 GHz
        }
        uint32_t capKhz = kX1EOppKhz[thermalMaxLvl];
        if (target > capKhz)
            target = capKhz;
        if (target != gX1ECpuCurKhz && gX1ECpuFreqReady) {
            (void)x1eCpuFreqSetAllClustersKhz(target);
        }
    }

    if (gX1ECpuGovCall && __atomic_load_n(&gX1ECpuFreqGov, __ATOMIC_ACQUIRE) != 0) {
        uint64_t dl = 0;
        uint32_t ms = (gov == 3) ? ((inputBoost || animBoost || ioBoost) ? 8u : 16u) : ((gov == 2) ? 500u : 100u);
        clock_interval_to_deadline(ms, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1ECpuGovCall, dl);
    }
}

static int x1eCpuFreqGovSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1ECpuFreqGov, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3) return EINVAL;
    __atomic_store_n(&gX1ECpuFreqGov, val, __ATOMIC_RELEASE);
    if (val == 2) {
        (void)x1eCpuFreqSetAllClustersKhz(gX1ECpuMaxKhz);
    }
    if (val >= 1) {
        if (!gX1ECpuFreqReady) {
            if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
            if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
            char tmp[256];
            (void)x1eCpuFreqProbeLocked(tmp, sizeof(tmp));
            if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
        }
        if (val == 3) {
            gX1EPerCpuInit = false;
            gX1EUtilRingIdx = 0u;
            gX1EUtilRingCount = 0u;
        }
        if (!gX1ECpuGovCall)
            gX1ECpuGovCall = thread_call_allocate(x1eCpuGovTick, nullptr);
        if (gX1ECpuGovCall) {
            uint64_t dl = 0;
            clock_interval_to_deadline((val == 3) ? 50u : 200u, kMillisecondScale, &dl);
            thread_call_enter_delayed(gX1ECpuGovCall, dl);
        }
    }
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_gov, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eCpuFreqGovSysctl, "I",
            "X1E SCMI CPU governor (0=manual, 1=legacy UI/idle, 2=max, 3=cluster DVFS+TSENS)");

static int x1eCpuFreqClustersSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char buf[160];
    snprintf(buf, sizeof(buf), "c0=%ukHz(%u%%) c1=%ukHz(%u%%) c2=%ukHz(%u%%) thr=%d",
             __atomic_load_n(&gX1EClusterCurKhz[0], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EClusterUtil1s[0], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EClusterCurKhz[1], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EClusterUtil1s[1], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EClusterCurKhz[2], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EClusterUtil1s[2], __ATOMIC_RELAXED),
             __atomic_load_n(&gX1EThermalState, __ATOMIC_RELAXED));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_clusters, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eCpuFreqClustersSysctl, "A",
                  "X1E per-cluster frequency (kHz) and 1s average utilization");

static int x1eCpuFreqClusterKhzSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    int idx = (arg2 >= 0 && arg2 < 3) ? arg2 : 0;
    int val = static_cast<int>(__atomic_load_n(&gX1EClusterCurKhz[idx], __ATOMIC_RELAXED));
    return sysctl_handle_int(oidp, &val, 0, req);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_c0_khz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eCpuFreqClusterKhzSysctl, "I", "X1E CPU cluster 0 current frequency (kHz)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_c1_khz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 1, x1eCpuFreqClusterKhzSysctl, "I", "X1E CPU cluster 1 current frequency (kHz)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cpufreq_c2_khz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 2, x1eCpuFreqClusterKhzSysctl, "I", "X1E CPU cluster 2 current frequency (kHz)");

// ============================================================================
// X1E80100 CPUCP SCMI Vendor Protocol 0x80 MEMLAT (DDR/LLCC/DDR_QOS scaling)
// Shares CPUCP mailbox/shmem under gX1ECpuFreqLock.
// ============================================================================
static x1e_memlat::State gX1EMemlatState = {};
static uint32_t gX1EMemlatDdrMinKhz = 200000u;

static void x1eMemlatFormatStatusLocked(char *out, size_t sz)
{
    snprintf(out, sz,
        "run=%d cfg=%d ver=0x%x(rc=%d,st=%d) tx=%u fail=%u/%u(rc=%d,st=%d) "
        "ddr=[%u,%u,%u,%u]kHz llcc=[%u,%u,%u]kHz qos=[%u,%u,%u] ddrMin=%u qrc=%d",
        gX1EMemlatState.running ? 1 : 0,
        gX1EMemlatState.configured ? 1 : 0,
        gX1EMemlatState.protoVer,
        gX1EMemlatState.verRc,
        (int)gX1EMemlatState.verScmiStatus,
        gX1EMemlatState.txCount,
        gX1EMemlatState.failedStep,
        gX1EMemlatState.failedParam,
        gX1EMemlatState.lastRc,
        (int)gX1EMemlatState.lastScmiStatus,
        gX1EMemlatState.ddrKhz[0], gX1EMemlatState.ddrKhz[1],
        gX1EMemlatState.ddrKhz[2], gX1EMemlatState.ddrKhz[3],
        gX1EMemlatState.llccKhz[0], gX1EMemlatState.llccKhz[1], gX1EMemlatState.llccKhz[2],
        gX1EMemlatState.qosVal[0], gX1EMemlatState.qosVal[1], gX1EMemlatState.qosVal[2],
        gX1EMemlatDdrMinKhz,
        gX1EMemlatState.queryRc);
}

static int x1eMemlatControlSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = gX1EMemlatState.running ? 1 : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;

    if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);

    int rc = 0;
    char buf[384] = {};
    if (!x1eCpuFreqEnsureMappedLocked()) {
        rc = ENOMEM;
    } else if (val == 2) {
        (void)x1e_memlat::probeVersion(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                       gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
        (void)x1e_memlat::queryAllCurFreqs(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                           gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
    } else if (val == 1) {
        int mrc = x1e_memlat::startHamoa(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                         gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState,
                                         x1e_memlat::kSampleMsDefault, x1eDetectedTopology().physMask);
        if (mrc == 0) {
            gX1EMemlatDdrMinKhz = 200000u;
            (void)x1e_memlat::queryAllCurFreqs(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                               gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
        } else {
            rc = EIO;
        }
    } else {
        int src = x1e_memlat::stopHamoa(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                        gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
        if (src != 0) rc = EIO;
    }
    x1eMemlatFormatStatusLocked(buf, sizeof(buf));
    if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);

    if (gX1EDisplay) gX1EDisplay->setProperty("X1EMemlat", buf);
    IOLog("X1EMemlat: ctl=%d rc=%d %s\n", val, rc, buf);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_memlat, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eMemlatControlSysctl, "I",
                  "X1E CPUCP SCMI 0x80 MEMLAT control (0=stop, 1=start, 2=probe-only)");

static int x1eMemlatStatusSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
    if (x1eCpuFreqEnsureMappedLocked()) {
        if (gX1EMemlatState.protoVer == 0u) {
            (void)x1e_memlat::probeVersion(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                           gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
        }
        (void)x1e_memlat::queryAllCurFreqs(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                           gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
    }
    char buf[384] = {};
    x1eMemlatFormatStatusLocked(buf, sizeof(buf));
    if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_memlat_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eMemlatStatusSysctl, "A",
                  "X1E CPUCP SCMI 0x80 MEMLAT live status and DDR/LLCC/QoS frequencies");

static int x1eMemlatDdrMinSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = static_cast<int>(gX1EMemlatDdrMinKhz);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 200000 || val > 4224000) return EINVAL;

    if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
    if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
    int rc = 0;
    if (!x1eCpuFreqEnsureMappedLocked() || !gX1EMemlatState.configured) {
        rc = ENODEV;
    } else {
        int mrc = x1e_memlat::setGroupMinFreqKhz(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                                 x1e_memlat::kHwDdr, 4u, static_cast<uint32_t>(val),
                                                 gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
        if (mrc == 0) gX1EMemlatDdrMinKhz = static_cast<uint32_t>(val);
        else rc = EIO;
    }
    if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_memlat_ddr_min, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eMemlatDdrMinSysctl, "I",
                  "X1E CPUCP MEMLAT DDR min frequency floor in kHz (200000..4224000)");

static int x1eTsensSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    x1e_tsens::Snapshot s = x1eTsensSampleAndUpdate();
    auto fmtC = [](char *dst, size_t sz, int32_t mc) {
        if (mc <= -90000) {
            snprintf(dst, sz, "NA");
        } else {
            int32_t a = (mc < 0) ? -mc : mc;
            snprintf(dst, sz, "%s%d.%dC", (mc < 0) ? "-" : "", a / 1000, (a % 1000) / 100);
        }
    };
    char bMax[16], bC0[16], bC1[16], bC2[16], bGpu[16], bNsp[16];
    fmtC(bMax, sizeof(bMax), s.overallMaxMc);
    fmtC(bC0, sizeof(bC0), s.clusterMaxMc[0]);
    fmtC(bC1, sizeof(bC1), s.clusterMaxMc[1]);
    fmtC(bC2, sizeof(bC2), s.clusterMaxMc[2]);
    fmtC(bGpu, sizeof(bGpu), s.gpuMaxMc);
    fmtC(bNsp, sizeof(bNsp), s.nspMaxMc);
    char out[192];
    snprintf(out, sizeof(out), "max=%s c0=%s c1=%s c2=%s gpu=%s nsp=%s thr=%d valid=%d",
             bMax, bC0, bC1, bC2, bGpu, bNsp,
             __atomic_load_n(&gX1EThermalState, __ATOMIC_RELAXED), s.valid ? 1 : 0);
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_tsens, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eTsensSysctl, "A",
                  "X1E TSENS v2 thermal sensor telemetry");

static int x1eTsensMaxMcSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    x1e_tsens::Snapshot s = x1eTsensSampleAndUpdate();
    int val = s.valid ? static_cast<int>(s.overallMaxMc) : -100000;
    return sysctl_handle_int(oidp, &val, 0, req);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_tsens_max_mc, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eTsensMaxMcSysctl, "I",
                  "X1E TSENS v2 maximum SoC temperature (milli-Celsius)");

static int x1eThermalLimitCSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1EThermalLimitC, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 70 || val > 105) return EINVAL;
    __atomic_store_n(&gX1EThermalLimitC, val, __ATOMIC_RELEASE);
    (void)x1eTsensSampleAndUpdate();
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_thermal_limit_c, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eThermalLimitCSysctl, "I",
                  "X1E TSENS soft thermal throttle threshold in degC (70..105, default 95)");


// ============================================================================
// X1E80100 Yoga Slim 7x EC Fan Telemetry (I2C5 0xB94000 @ 0x76) & SMEM Probe (4.65)
// ============================================================================
static IOLock *gX1EEcLock = nullptr;
static int gX1EEcFanRpm = -1;

// Runs fn(registers) with the EC bus mapped and to itself. fn is not called without the lock or the mapping.
template <typename Fn>
static void x1eWithEc(Fn fn)
{
    if (!gX1EEcLock) return;
    IOLockLock(gX1EEcLock);
    IODeviceMemory *m = IODeviceMemory::withRange(x1e_yoga_ec::kI2c5PhysBase, x1e_yoga_ec::kI2c5PhysSize);
    if (m) {
        IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (mm) {
            fn(reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress()));
            mm->release();
        }
    }
    IOLockUnlock(gX1EEcLock);
}

static volatile uint32_t gX1EEcSleepMode = 1u;
static volatile uint64_t gX1EEcSleepOk = 0ULL;
static volatile uint64_t gX1EEcWakeOk = 0ULL;
static volatile uint64_t gX1EEcSleepFail = 0ULL;
static volatile int32_t  gX1EEcLastRc = 0;
static bool gX1EEcToldSuspend = false;

static void x1eEcReportSleep(bool sleep)
{
    // Once the EC was told to suspend it also has to hear of the resume, even if the switch was turned off in between.
    if (sleep ? !__atomic_load_n(&gX1EEcSleepMode, __ATOMIC_ACQUIRE) : !gX1EEcToldSuspend)
        return;
    gX1EEcToldSuspend = sleep;
    int rc = -1;
    x1eWithEc([&](volatile uint8_t *base) { rc = x1e_yoga_ec::notifySleep(base, x1eAuxDelayUs, sleep); });
    __atomic_store_n(&gX1EEcLastRc, rc, __ATOMIC_RELEASE);
    __atomic_add_fetch(rc ? &gX1EEcSleepFail : sleep ? &gX1EEcSleepOk : &gX1EEcWakeOk, 1ULL, __ATOMIC_RELAXED);
    IOLog("[x1e-sleep] EC told %s: rc=%d\n", sleep ? "suspend" : "resume", rc);
}

static int x1eEcFanSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    x1e_yoga_ec::FanResult fr = { -1, 0, 0, 0, {} };
    x1eWithEc([&](volatile uint8_t *base) { fr = x1e_yoga_ec::readFanRpm(base, x1eAuxDelayUs); });
    if (fr.rc == 0)
        gX1EEcFanRpm = (int)fr.rpm;
    else
        gX1EEcFanRpm = fr.rc;

    if (gX1EDisplay) {
        char buf[160];
        snprintf(buf, sizeof(buf), "rc=%d rpm=%u fw=0x%08x irq=0x%08x reply=%02x,%02x,%02x",
                 fr.rc, fr.rpm, fr.fwRev, fr.irqSt, fr.reply[0], fr.reply[1], fr.reply[2]);
        gX1EDisplay->setProperty("X1EYogaEcFan", buf);
    }
    int val = gX1EEcFanRpm;
    return sysctl_handle_int(oidp, &val, 0, req);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ec_fan, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eEcFanSysctl, "I",
            "X1E Yoga Slim 7x EC Fan RPM via I2C5 0x76 (negative = error)");

static int gX1EEcTempC = -1;
static int x1eEcTempSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    if (gX1EEcLock) IOLockLock(gX1EEcLock);

    x1e_yoga_ec::EcTempsResult tr = { -1, {}, 0 };
    IODeviceMemory *m = IODeviceMemory::withRange(x1e_yoga_ec::kI2c5PhysBase, x1e_yoga_ec::kI2c5PhysSize);
    if (m) {
        IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (mm) {
            volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
            tr = x1e_yoga_ec::readAllTemps(base, x1eAuxDelayUs);
            mm->release();
        }
    }
    if (tr.rc == 0)
        gX1EEcTempC = (int)tr.temps[0];
    else
        gX1EEcTempC = tr.rc;

    if (gX1EEcLock) IOLockUnlock(gX1EEcLock);

    if (gX1EDisplay) {
        char buf[160];
        snprintf(buf, sizeof(buf), "rc=%d ec0=%u ec1=%u ec2=%u ec3=%u ec4=%u ec5=%u fw=0x%08x",
                 tr.rc, tr.temps[0], tr.temps[1], tr.temps[2], tr.temps[3], tr.temps[4], tr.temps[5], tr.fwRev);
        gX1EDisplay->setProperty("X1EYogaEcTemps", buf);
    }
    int val = gX1EEcTempC;
    return sysctl_handle_int(oidp, &val, 0, req);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ec_temp, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eEcTempSysctl, "I",
            "X1E Yoga Slim 7x EC thermistor ec0 degC via I2C5 0x76 (negative = error)");

static int gX1EEcMode = -1;
static int x1eEcModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;

    if (!req->newptr) {
        if (gX1EEcLock) IOLockLock(gX1EEcLock);
        x1e_yoga_ec::EcByteResult br = { -1, 0, 0, 0 };
        IODeviceMemory *m = IODeviceMemory::withRange(x1e_yoga_ec::kI2c5PhysBase, x1e_yoga_ec::kI2c5PhysSize);
        if (m) {
            IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (mm) {
                volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
                br = x1e_yoga_ec::readByteReg(base, x1e_yoga_ec::kRegSmartFanMode, x1eAuxDelayUs);
                mm->release();
            }
        }
        gX1EEcMode = (br.rc == 0) ? (int)br.val : br.rc;
        if (gX1EEcLock) IOLockUnlock(gX1EEcLock);

        if (gX1EDisplay) {
            char buf[128];
            snprintf(buf, sizeof(buf), "op=read rc=%d mode=0x%02x fw=0x%08x irq=0x%08x",
                     br.rc, br.val, br.fwRev, br.irqSt);
            gX1EDisplay->setProperty("X1EYogaEcMode", buf);
        }
        int val = gX1EEcMode;
        return sysctl_handle_int(oidp, &val, 0, req);
    }

    int target = 0;
    int err = sysctl_handle_int(oidp, &target, 0, req);
    if (err) return err;
    if (target < 0 || target > 0xFF || !x1e_yoga_ec::isValidSmartFanMode((uint8_t)target)) {
        return EINVAL; // 严格限定 0x11(17) / 0x13(19) / 0x15(21)
    }

    if (gX1EEcLock) IOLockLock(gX1EEcLock);
    x1e_yoga_ec::EcByteResult wr = { -1, 0, 0, 0 };
    IODeviceMemory *m = IODeviceMemory::withRange(x1e_yoga_ec::kI2c5PhysBase, x1e_yoga_ec::kI2c5PhysSize);
    if (m) {
        IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (mm) {
            volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
            wr = x1e_yoga_ec::writeSmartFanMode(base, (uint8_t)target, x1eAuxDelayUs);
            mm->release();
        }
    }
    if (wr.rc == 0) gX1EEcMode = (int)wr.val;
    if (gX1EEcLock) IOLockUnlock(gX1EEcLock);

    if (gX1EDisplay) {
        char buf[128];
        snprintf(buf, sizeof(buf), "op=write target=0x%02x rc=%d mode=0x%02x fw=0x%08x irq=0x%08x",
                 (unsigned)target, wr.rc, wr.val, wr.fwRev, wr.irqSt);
        gX1EDisplay->setProperty("X1EYogaEcMode", buf);
    }
    return wr.rc == 0 ? 0 : EIO;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ec_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eEcModeSysctl, "I",
            "X1E Yoga Slim 7x EC smart fan mode 0x82: 17(0x11=quiet)/19(0x13=balanced)/21(0x15=perf)");

static int gX1ESmemState = 0;
static int x1eSmemProbeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = gX1ESmemState;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;

    // Full read-only ADSP / SMEM / SMP2P / GLINK / AOSS / CMD-DB survey
    IODeviceMemory *m = IODeviceMemory::withRange(x1e_adsp_survey::kSmemPhys, x1e_adsp_survey::kSmemSize);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint8_t *smem = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());

    auto part = x1e_adsp_survey::findPartition(smem, x1e_adsp_survey::kHostApps, x1e_adsp_survey::kHostAdsp);
    auto smpIn  = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemSmp2pIn);
    auto smpOut = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemSmp2pOut);
    auto gDesc  = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkDesc);
    auto gTx    = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkTx);
    auto gRx    = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkRx);

    uint32_t smpInMagic = 0, smpInVal0 = 0;
    if (smpIn.found && smpIn.size >= 40u) {
        smpInMagic = x1e_adsp_survey::rd32(smem, smpIn.offset);
        // SMP2P header is 16 bytes, each entry is 20 bytes (16B name + 4B val)
        smpInVal0 = x1e_adsp_survey::rd32(smem, smpIn.offset + 16u + 16u);
    }
    uint32_t gd0 = 0, gd1 = 0, gd2 = 0, gd3 = 0;
    if (gDesc.found && gDesc.size >= 16u) {
        gd0 = x1e_adsp_survey::rd32(smem, gDesc.offset + 0u);
        gd1 = x1e_adsp_survey::rd32(smem, gDesc.offset + 4u);
        gd2 = x1e_adsp_survey::rd32(smem, gDesc.offset + 8u);
        gd3 = x1e_adsp_survey::rd32(smem, gDesc.offset + 12u);
    }
    mm->release();

    // Check CMD-DB magic (0x0c0330db at +0x04) & AOSS QMP magic
    uint32_t cmddbMagic = 0, aossM0 = 0, aossM1 = 0;
    if (IODeviceMemory *cm = IODeviceMemory::withRange(x1e_adsp_survey::kCmdDbPhys, 0x1000u)) {
        if (IOMemoryMap *cmm = cm->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *cp = reinterpret_cast<volatile uint32_t *>(cmm->getVirtualAddress());
            cmddbMagic = cp[1];
            cmm->release();
        }
        cm->release();
    }
    if (IODeviceMemory *am = IODeviceMemory::withRange(x1e_adsp_survey::kAossQmpPhys, 0x1000u)) {
        if (IOMemoryMap *amm = am->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *ap = reinterpret_cast<volatile uint32_t *>(amm->getVirtualAddress());
            aossM0 = ap[0]; aossM1 = ap[1];
            amm->release();
        }
        am->release();
    }

    char buf[448];
    snprintf(buf, sizeof(buf),
        "part(%d:off=0x%x,sz=0x%x,fu=0x%x) "
        "smpIn(%d:sz=%u,mag=0x%x,v0=0x%x) smpOut(%d:sz=%u) "
        "glink(desc=%d/%u[%u,%u,%u,%u] tx=%d/%u rx=%d/%u) "
        "cmddb=0x%08x aoss=0x%08x,0x%08x",
        part.found ? 1 : 0, part.offset, part.size, part.freeUncached,
        smpIn.found ? 1 : 0, smpIn.size, smpInMagic, smpInVal0,
        smpOut.found ? 1 : 0, smpOut.size,
        gDesc.found ? 1 : 0, gDesc.size, gd0, gd1, gd2, gd3,
        gTx.found ? 1 : 0, gTx.size, gRx.found ? 1 : 0, gRx.size,
        cmddbMagic, aossM0, aossM1);
    if (gX1EDisplay) gX1EDisplay->setProperty("X1ESmemProbe", buf);
    IOLog("X1EAdspSurvey: %s\n", buf);
    gX1ESmemState = part.found ? 1 : -1;
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_smem_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eSmemProbeSysctl, "I",
            "X1E read-only Qualcomm SMEM TOC / ADSP partition probe");


// ============================================================================
// X1E80100 ADSP GLINK PMIC Battery Manager & AppleSmartBattery (4.67)
// ============================================================================
static IOLock *gX1EBattLock = nullptr;
static IOMemoryMap *gX1EBattSmemMap = nullptr;
static IOMemoryMap *gX1EBattIpccMap = nullptr;
static volatile uint8_t *gX1EBattIpccBase = nullptr;
static QcomGlink gX1EGlink = {};
static QcomGlinkChannel *gX1EPmicChan = nullptr;
static uint8_t *gX1EPmicRxStorage = nullptr;
static QcomGlinkChannel *gX1EAudioChan = nullptr;
static uint8_t *gX1EAudioRxStorage = nullptr;
/* ADSP Power-Limits (PLD) Modern Standby 通道：睡前发 state=1 止住每秒 110 次 ADSP 狂醒 */
static QcomGlinkChannel *gX1EPwrLmtsChan = nullptr;
static uint8_t *gX1EPwrLmtsRxStorage = nullptr;
static volatile bool gX1EPwrLmtsUp = false;
static volatile uint32_t gX1EPwrLmtsMode = 0u;
static volatile uint32_t gX1EPwrLmtsRxCount = 0u;
static volatile uint64_t gX1EPwrLmtsSleepOk = 0ULL;
static volatile uint64_t gX1EPwrLmtsWakeOk = 0ULL;
static volatile uint64_t gX1EPwrLmtsFail = 0ULL;
static QcomGlinkChannel *gX1EQrtrChan = nullptr;
static uint8_t *gX1EQrtrRxStorage = nullptr;
static x1e_qrtr::State gX1EQrtrState = {};
static x1e_sns::State gX1ESnsState = {};
static bool gX1EBattRunning = false;
static bool gX1EQrtrInited = false;
static bool gX1EQrtrEnabled = false;
static volatile int32_t gX1EQrtrServloc = 1;
static uint32_t gX1EQrtrFastTicks = 0u;
static bool gX1EAudioUp = false;

static int x1eQrtrGlinkSend(void *, const uint8_t *frame, uint32_t len)
{
    if (!gX1EQrtrChan || !gX1EBattRunning)
        return -1;
    return qcom_glink_send(&gX1EGlink, gX1EQrtrChan, frame, len) == QcomGlinkOk ? 0 : -1;
}

static void x1eQrtrStateCb(void *, QcomGlinkChannel *ch, int up)
{
    gX1EQrtrState.servlocEnabled = (__atomic_load_n(&gX1EQrtrServloc, __ATOMIC_ACQUIRE) != 0) ? 1u : 0u;
    if (up && ch) {
        // Endpoint & SERVLOC responder are initialized: release deferred RX intents now so
        // ADSP's QRTR HELLO cannot be dropped before our receive handler is ready.
        qcom_glink_channel_rx_ready(&gX1EGlink, ch);
    }
    x1e_qrtr::onLinkState(&gX1EQrtrState, up != 0);
    IOLog("X1EQrtrProbe: IPCRTR GLINK channel %s (helloSent=%u txAgain=%u slEn=%u rxRefusals=%u)\n",
          up ? "UP" : "DOWN", (unsigned)gX1EQrtrState.helloSent, gX1EQrtrState.txAgain,
          (unsigned)gX1EQrtrState.servlocEnabled, ch ? ch->rx_not_ready_refusals : 0u);
}

static void x1eQrtrRecvCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len)
{
    const uint32_t prevCount = gX1EQrtrState.remoteCount;
    const uint8_t prevHello = gX1EQrtrState.helloRx;
    const uint8_t prevEol = gX1EQrtrState.eolSeen;
    const uint32_t prevSlRep = gX1EQrtrState.servlocReplies;
    (void)x1e_qrtr::receive(&gX1EQrtrState, data, len);
    if ((!prevHello && gX1EQrtrState.helloRx) || (!prevEol && gX1EQrtrState.eolSeen) ||
        gX1EQrtrState.remoteCount != prevCount || gX1EQrtrState.servlocReplies != prevSlRep) {
        char sbuf[320];
        x1e_qrtr::formatSummary(&gX1EQrtrState, gX1EQrtrChan != nullptr, sbuf, sizeof(sbuf));
        IOLog("X1EQrtrProbe: %s\n", sbuf);
    }
}

static void x1eSnsDataRxCb(void *, uint32_t dstPort, uint32_t, uint32_t,
                           const uint8_t *payload, uint32_t payloadLen)
{
    x1e_sns::onQrtrData(&gX1EQrtrState, &gX1ESnsState, dstPort, payload, payloadLen);
}

static int x1eQrtrAttachLocked()
{
    if (!gX1EQrtrInited) {
        x1e_qrtr::init(&gX1EQrtrState, x1eQrtrGlinkSend, nullptr);
        gX1EQrtrState.onDataRx = x1eSnsDataRxCb;
        gX1EQrtrState.onDataRxCtx = nullptr;
        gX1EQrtrInited = true;
    }
    gX1EQrtrState.servlocEnabled = (__atomic_load_n(&gX1EQrtrServloc, __ATOMIC_ACQUIRE) != 0) ? 1u : 0u;
    gX1EQrtrEnabled = true;
    gX1EQrtrFastTicks = 0u;
    if (gX1EQrtrChan)
        return 0;
    static const QcomGlinkClient kQrtrClient = { x1eQrtrStateCb, x1eQrtrRecvCb };
    // open_now=0: ADSP initiates OPEN("IPCRTR"); QcomGlink claims pending open if already received.
    if (!gX1EQrtrRxStorage)
        gX1EQrtrRxStorage = static_cast<uint8_t *>(IOMallocZero(16u * 1024u));
    if (!gX1EQrtrRxStorage)
        return ENOMEM;
    gX1EQrtrChan = qcom_glink_channel(&gX1EGlink, "IPCRTR", 1024u, 16u, gX1EQrtrRxStorage, &kQrtrClient, nullptr, 0);
    if (!gX1EQrtrChan) {
        IOLog("X1EQrtrProbe: failed to register IPCRTR GLINK channel\n");
        return ENOMEM;
    }
    // Upstream deferred-intent pattern: defer RX intent advertisement until state callback / endpoint ready.
    if (!gX1EQrtrChan->up) {
        qcom_glink_channel_defer_rx(gX1EQrtrChan, 1);
    } else {
        qcom_glink_channel_rx_ready(&gX1EGlink, gX1EQrtrChan);
    }
    IOLog("X1EQrtrProbe: registered IPCRTR channel (late_opens=%u defer=%u slEn=%u)\n",
          gX1EGlink.late_opens, (unsigned)gX1EQrtrChan->rx_deferred, (unsigned)gX1EQrtrState.servlocEnabled);
    return 0;
}
static bool gX1EAudioQuerySent = false;
static uint32_t gX1EAudioRxCount = 0u;
static uint32_t gX1EAudioLastOp = 0u;
static uint32_t gX1EAudioSpfStatus = 0xFFFFFFFFu;
static void x1eAudioStateCb(void *, QcomGlinkChannel *, int up)
{
    gX1EAudioUp = (up != 0);
    IOLog("X1EAudio: adsp_apps GLINK channel %s\n", gX1EAudioUp ? "UP" : "DOWN");
}
static void x1eAudioRecvCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len)
{
    gX1EAudioRxCount++;
    if (len >= 24u) {
        uint32_t op = 0;
        memcpy(&op, data + 20u, 4u);
        gX1EAudioLastOp = op;
        if (len >= 28u) {
            uint32_t st = 0;
            memcpy(&st, data + 24u, 4u);
            gX1EAudioSpfStatus = st;
        }
        if (gX1EAudioRxCount <= 8u)
            IOLog("X1EAudio: adsp_apps GPR rx len=%u op=0x%08x st=0x%08x\n", len, gX1EAudioLastOp, gX1EAudioSpfStatus);
    }
    x1e_audio::onGlinkRx(data, len);
}

static void x1ePwrLmtsStateCb(void *, QcomGlinkChannel *, int up)
{
    __atomic_store_n(&gX1EPwrLmtsUp, up != 0, __ATOMIC_RELEASE);
    IOLog("[x1e-adsp-pld] APPS_ADSP_PWR_LMTS_GLINK_PORT channel %s\n", up ? "UP" : "DOWN");
}

static void x1ePwrLmtsRecvCb(void *, QcomGlinkChannel *, const uint8_t *, uint32_t)
{
    __atomic_add_fetch(&gX1EPwrLmtsRxCount, 1u, __ATOMIC_RELAXED);
}

/* 对齐 Windows qcpep8380.sys：向 ADSP 发送 24B MODERN_STANDBY_STATE (1=进深睡, 0=唤醒) */
static void x1eAdspPwrLmtsSetStandby(bool enter)
{
    if (__atomic_load_n(&gX1EPwrLmtsMode, __ATOMIC_ACQUIRE) == 0u || !gX1EBattLock)
        return;
    struct __attribute__((packed)) PwrLmtsMsg {
        uint32_t size;
        uint32_t type;
        uint32_t count;
        uint32_t state;
        uint32_t reserved[2];
    };
    static_assert(sizeof(PwrLmtsMsg) == 24u, "PwrLmtsMsg must be 24 bytes");
    const PwrLmtsMsg msg = { 24u, 1u, 1u, enter ? 1u : 0u, { 0u, 0u } };

    IOLockLock(gX1EBattLock);
    bool sent = false;
    if (gX1EBattRunning && gX1EPwrLmtsChan && __atomic_load_n(&gX1EPwrLmtsUp, __ATOMIC_ACQUIRE)) {
        for (int tries = 0; tries < 4 && !sent; ++tries) {
            int rc = qcom_glink_send(&gX1EGlink, gX1EPwrLmtsChan, &msg, sizeof(msg));
            if (rc == QcomGlinkOk) {
                sent = true;
                for (int p = 0; p < 8; ++p) {
                    if (qcom_glink_poll(&gX1EGlink) <= 0) break;
                }
                break;
            }
            for (int p = 0; p < 8; ++p) {
                if (qcom_glink_poll(&gX1EGlink) <= 0) break;
            }
            IODelay(2000);
        }
    }
    IOLockUnlock(gX1EBattLock);

    if (sent) {
        if (enter) __atomic_add_fetch(&gX1EPwrLmtsSleepOk, 1ULL, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&gX1EPwrLmtsWakeOk, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-adsp-pld] sent MODERN_STANDBY_STATE=%u OK\n", enter ? 1u : 0u);
    } else {
        __atomic_add_fetch(&gX1EPwrLmtsFail, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-adsp-pld] skip/fail MODERN_STANDBY_STATE=%u (up=%d running=%d)\n",
              enter ? 1u : 0u, __atomic_load_n(&gX1EPwrLmtsUp, __ATOMIC_ACQUIRE) ? 1 : 0, gX1EBattRunning ? 1 : 0);
    }
}

bool x1eAudioGlinkIsUp()
{
    return (x1e_adsp_pas::gPas.stage >= 12) && gX1EBattRunning && gX1EAudioUp &&
           (gX1EAudioChan != nullptr);
}
bool x1eAudioGlinkSend(const uint8_t *data, uint32_t len)
{
    if (!gX1EBattLock || !data || !len) return false;
    IOLockLock(gX1EBattLock);
    bool ok = false;
    if (gX1EBattRunning && gX1EAudioUp && gX1EAudioChan)
        ok = (qcom_glink_send(&gX1EGlink, gX1EAudioChan, data, len) == QcomGlinkOk);
    IOLockUnlock(gX1EBattLock);
    return ok;
}
void x1eAudioGlinkPoll()
{
    if (!gX1EBattLock || !gX1EBattRunning) return;
    IOLockLock(gX1EBattLock);
    if (gX1EBattRunning) {
        for (int i = 0; i < 8; ++i) {
            if (qcom_glink_poll(&gX1EGlink) <= 0) break;
        }
    }
    IOLockUnlock(gX1EBattLock);
}
static bool gX1EPmicUp = false;
static uint32_t gX1EBattPollTicks = 0u;
static x1e_batt::BattSnapshot gX1EBattSnap = {
    .desiredStop = 100u,
    .desiredResume = 95u,
    .appliedStop = 100u,
    .appliedResume = 95u,
};
static x1e_batt_policy::TimeState gX1EBattTime;
static x1e_batt::TypecPanSnap *gX1ETypecPan = nullptr;
static int32_t gX1ETypecPanEnable = 0;
static bool gX1EUcsiDeferred = false;
static AppleSmartBattery *gX1ESmartBattery = nullptr;
static AppleSmartBatteryPack *gX1ESmartBatteryPack = nullptr;
static AppleSmartBatteryBank *gX1ESmartBatteryBank = nullptr;
static int32_t gX1EBattPackEnabled = 1;
static AppleSMC *gX1EAppleSmc = nullptr;
static int32_t gX1ESmcEnabled = 0;
static uint8_t gX1EChlsFlags = 0u;
static thread_call_t gX1EBattCall = nullptr;
static uint64_t gX1EBattNextInfo = 0;
static uint64_t gX1EBattNextStatus = 0;
static uint64_t gX1EBattNextTime = 0;
static uint64_t gX1EBattNextLimit = 0;
static bool gX1EBattNotifSent = false;
static bool gX1EBattNeedInfo = true;
static bool gX1EBattNeedStatus = true;
static bool gX1EBattNeedTime = true;
static bool gX1EBattNeedLimit = true;
static volatile int32_t gX1EBattWakeReapply = 0;

struct X1EBattSetEntry {
    uint32_t sequence;
    uint32_t value;
    IOReturn result;
    char process[32];
};
static X1EBattSetEntry gX1EBattSetLog[8] = {};
static uint32_t gX1EBattSetSequence = 0u;

static void x1eBattScheduleSeconds(uint64_t &deadline, uint32_t seconds)
{
    clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
}

static void x1eBattObserveRateLocked(bool changedSource, uint64_t deadline)
{
    auto &snap = gX1EBattSnap;
    const auto rate = x1e_batt_policy::decodeRate(snap.rate, snap.powerUnit, snap.voltageMv,
                                                  (snap.batState & 1u) != 0u);
    snap.amperageMa = rate.valid ? rate.milliamps : 0;
    gX1EBattTime.observe(snap.amperageMa, mach_absolute_time(), deadline, changedSource);
}

static void x1eBattPublishServicesLocked();

static void x1eBattInvalidateSamplesLocked()
{
    gX1EBattSnap.amperageMa = 0;
    gX1EBattSnap.times = {};
    gX1EBattTime = {};
    // Withdraw live readings from existing services before the validity checks
    // block publication. A closed PMIC channel may never send another packet.
    if (gX1ESmartBattery) x1eBattPublishServicesLocked();
    gX1EBattSnap.infoValid = false;
    gX1EBattSnap.statusValid = false;
    gX1EBattNeedInfo = true;
    gX1EBattNeedStatus = true;
    gX1EBattNeedTime = true;
}

static void x1eBattInvalidateTelemetryLocked()
{
    if (gX1EBattSnap.desiredStop < 55u || gX1EBattSnap.desiredStop > 100u) {
        gX1EBattSnap.desiredStop = 100u;
        gX1EBattSnap.desiredResume = 95u;
        gX1EBattSnap.appliedStop = 100u;
        gX1EBattSnap.appliedResume = 95u;
    }
    x1eBattInvalidateSamplesLocked();
    gX1EBattSnap.appliedStop = 100u;
    gX1EBattSnap.appliedResume = 95u;
    gX1EBattSnap.limitHeld = false;
    gX1EBattNotifSent = false;
    gX1EBattNeedLimit = true;
    gX1EBattNextInfo = 0;
    gX1EBattNextStatus = 0;
    gX1EBattNextTime = 0;
    gX1EBattNextLimit = 0;
    gX1EBattSnap.limitPending = true;
}

static void x1eBattDecodeString(char *destination, size_t destinationSize,
                                const char *source, size_t sourceSize)
{
    if (!destination || destinationSize == 0u) return;
    destination[0] = '\0';
    if (!source || sourceSize == 0u) return;
    size_t length = static_cast<uint8_t>(source[0]);
    if (length > sourceSize - 1u) length = sourceSize - 1u;
    if (length > destinationSize - 1u) length = destinationSize - 1u;
    if (length) memcpy(destination, source + 1u, length);
    destination[length] = '\0';
}

static void x1eBattRecordSetLocked(uint32_t value, IOReturn result, const char *process)
{
    X1EBattSetEntry &entry = gX1EBattSetLog[gX1EBattSetSequence % 8u];
    entry.sequence = ++gX1EBattSetSequence;
    entry.value = value;
    entry.result = result;
    strlcpy(entry.process, (process && process[0]) ? process : "unknown", sizeof(entry.process));

    if (!gX1ESmartBattery) return;
    char buffer[768] = {};
    size_t used = 0u;
    const uint32_t count = gX1EBattSetSequence < 8u ? gX1EBattSetSequence : 8u;
    const uint32_t first = gX1EBattSetSequence - count;
    for (uint32_t i = 0; i < count && used < sizeof(buffer); ++i) {
        const X1EBattSetEntry &item = gX1EBattSetLog[(first + i) % 8u];
        const int written = snprintf(buffer + used, sizeof(buffer) - used, "%s#%u %s=%u rc=0x%x",
                                     used ? "; " : "", item.sequence, item.process, item.value, item.result);
        if (written < 0) break;
        used += static_cast<size_t>(written) < sizeof(buffer) - used
            ? static_cast<size_t>(written) : sizeof(buffer) - used - 1u;
    }
    gX1ESmartBattery->setProperty("X1EBattSetLog", buffer);
}

static IOReturn x1eBattSetDesiredLimitLocked(uint32_t stop, uint32_t resume)
{
    if (stop < 55u || stop > 100u || resume < 50u || resume > 95u || resume >= stop)
        return kIOReturnBadArgument;
    gX1EBattSnap.desiredStop = stop;
    gX1EBattSnap.desiredResume = resume;
    gX1EBattSnap.limitPending = true;
    gX1EBattNeedLimit = true;
    gX1EBattNextLimit = 0;
    return kIOReturnSuccess;
}

IOReturn AppleSmartBattery::setProperties(OSObject *properties)
{
    OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
    OSNumber *number = dictionary ? OSDynamicCast(OSNumber, dictionary->getObject("ShipChargeLimitData")) : nullptr;
    if (!dictionary || dictionary->getCount() != 1u || !number)
        return kIOReturnUnsupported;
    if (IOUserClient::clientHasPrivilege((void *)current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;

    const uint32_t value = number->unsigned32BitValue();
    uint32_t stop = 80u;
    if (value == 0u) stop = 100u;
    else if (value >= 50u && value <= 99u) stop = value;
    const uint32_t resume = stop > 55u ? stop - 5u : 50u;
    char process[32] = {};
    proc_selfname(process, sizeof(process));

    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (!gX1EBattLock) return kIOReturnNoMemory;
    IOLockLock(gX1EBattLock);
    const IOReturn result = x1eBattSetDesiredLimitLocked(stop, resume);
    x1eBattRecordSetLocked(value, result, process);
    IOLockUnlock(gX1EBattLock);
    IOLog("X1EBattery: setProperties caller=%s ShipChargeLimitData=%u -> %u/%u rc=0x%x\n",
          process[0] ? process : "unknown", value, stop, resume, result);
    return result;
}

static inline x1e_batt::TypecPanSnap *x1eTypecState()
{
    x1e_batt::TypecPanSnap *p = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE);
    if (p) return p;
    auto *n = static_cast<x1e_batt::TypecPanSnap *>(IOMallocZero(sizeof(x1e_batt::TypecPanSnap)));
    if (!n) return nullptr;
    x1e_batt::TypecPanSnap *exp = nullptr;
    if (!__atomic_compare_exchange_n(&gX1ETypecPan, &exp, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOFree(n, sizeof(x1e_batt::TypecPanSnap));
        return exp;
    }
    return n;
}

static void x1eGlinkKick(void *)
{
    if (gX1EBattIpccBase) {
        *reinterpret_cast<volatile uint32_t *>(gX1EBattIpccBase + x1e_batt::kIpccSendOff) = x1e_batt::kIpccLpassGlink;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static void x1ePmicStateCb(void *, QcomGlinkChannel *, int up)
{
#if X1E_USB4_HANDOFF
    gUsb4Pan.invalidate();
#endif
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
    gTypecSnapshots.invalidateAll();
#endif
    gX1EPmicUp = (up != 0);
    x1eBattInvalidateTelemetryLocked();
    if (auto *pan = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE)) {
        pan->enableSent = false;
        pan->pendingAckMask = 0;
        pan->panReplyDeadline = 0;
        pan->panRefreshDeadline = 0;
        pan->ucsi = {};
        if (up && pan->rxTotal)
            clock_interval_to_deadline(15, NSEC_PER_SEC, &pan->panRestartDeadline);
    }
    IOLog("X1EBattery: PMIC_RTR_ADSP_APPS channel %s\n", gX1EPmicUp ? "UP" : "DOWN");
}

static void x1eBattPublishServicesLocked()
{
    if (!gX1EBattSnap.infoValid || !gX1EBattSnap.statusValid || !gX1EDisplay)
        return;
    auto &s = gX1EBattSnap;
    s.times = x1e_batt_policy::computeEstimate(
        {s.external, s.charging, s.full, s.curCap, s.fullCap, s.powerUnit, s.voltageMv}, gX1EBattTime);
    if (!gX1ESmartBattery) {
        gX1ESmartBattery = OSTypeAlloc(AppleSmartBattery);
        if (gX1ESmartBattery) {
            if (gX1ESmartBattery->init() && gX1ESmartBattery->attach(gX1EDisplay)) {
                gX1ESmartBattery->registerService();
                IOLog("X1EBattery: published AppleSmartBattery (IOPMPowerSource)\n");
            } else {
                gX1ESmartBattery->release();
                gX1ESmartBattery = nullptr;
            }
        }
    }
    if (!gX1ESmartBattery) return;

    gX1ESmartBattery->publishSnapshot(gX1EBattSnap);
    if (__atomic_load_n(&gX1EBattPackEnabled, __ATOMIC_ACQUIRE) != 0 && !gX1ESmartBatteryPack) {
        gX1ESmartBatteryPack = OSTypeAlloc(AppleSmartBatteryPack);
        if (gX1ESmartBatteryPack) {
            if (gX1ESmartBatteryPack->init() && gX1ESmartBatteryPack->attach(gX1ESmartBattery)) {
                gX1ESmartBatteryPack->registerService();
                IOLog("X1EBattery: published AppleSmartBatteryPack ID=0\n");
            } else {
                gX1ESmartBatteryPack->release();
                gX1ESmartBatteryPack = nullptr;
            }
        }
    }
    if (gX1ESmartBatteryPack) {
        gX1ESmartBatteryPack->publishSnapshot(gX1EBattSnap);
        if (!gX1ESmartBatteryBank) {
            gX1ESmartBatteryBank = OSTypeAlloc(AppleSmartBatteryBank);
            if (gX1ESmartBatteryBank) {
                if (gX1ESmartBatteryBank->init() && gX1ESmartBatteryBank->attach(gX1ESmartBatteryPack)) {
                    gX1ESmartBatteryBank->registerService();
                    IOLog("X1EBattery: published AppleSmartBatteryBank[0]\n");
                } else {
                    gX1ESmartBatteryBank->release();
                    gX1ESmartBatteryBank = nullptr;
                }
            }
        }
        if (gX1ESmartBatteryBank)
            gX1ESmartBatteryBank->publishSnapshot(gX1EBattSnap);
    }
}

static void x1ePmicRecvCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len)
{
    gX1EBattSnap.rxCount++;
    if (len < sizeof(x1e_batt::PmicGlinkHdr))
        return;
    x1e_batt::PmicGlinkHdr hdr;
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.owner == x1e_batt::kOwnerAltmode) {
        if (auto *tp = x1eTypecState()) {
            tp->rxTotal++;
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
            // Polling may receive a late response before the timeout check.
            const bool panExpired = tp->panReplyDeadline && mach_absolute_time() >= tp->panReplyDeadline;
            if (panExpired || (hdr.opcode & 0xffu) == 0x13u ||
                ((hdr.opcode & 0xffu) == x1e_batt::kOpPanNotif &&
                 (len != sizeof(x1e_batt::PanNotifMsg) || data[12] >= 3u)))
                gTypecSnapshots.invalidateAll();
#endif
            if (hdr.opcode == x1e_batt::kOpPanCmd) {
#if X1E_USB4_HANDOFF
                // GLINK 收包先于轮询超时处理，迟到的回复不能让旧快照重新有效。
                gUsb4Pan.checkDeadline(mach_absolute_time(), tp->panReplyDeadline);
#endif
                tp->panReplyDeadline = 0;
            }
            tp->lastOpcode = hdr.opcode;
            tp->lastLen = len;
            auto &entry = tp->log[tp->logHead % 8u];
            entry.seq = tp->rxTotal;
            entry.len = len;
            entry.opcode = hdr.opcode;
            memset(entry.payload, 0, sizeof(entry.payload));
            const uint32_t copyLen = (len > sizeof(x1e_batt::PmicGlinkHdr))
                ? ((len - (uint32_t)sizeof(x1e_batt::PmicGlinkHdr) > sizeof(entry.payload))
                    ? (uint32_t)sizeof(entry.payload)
                    : (len - (uint32_t)sizeof(x1e_batt::PmicGlinkHdr)))
                : 0u;
            if (copyLen > 0u)
                memcpy(entry.payload, data + sizeof(x1e_batt::PmicGlinkHdr), copyLen);
            tp->logHead++;
            if (tp->logCount < 8u) tp->logCount++;

#if X1E_USB4_HANDOFF
            // 未解码的旧式 0x13 或损坏的 0x16 也可能对应拔出。
            if (gX1EDpConnectors.reserved && ((hdr.opcode & 0xffu) == 0x13u ||
                ((hdr.opcode & 0xffu) == x1e_batt::kOpPanNotif &&
                 (len != sizeof(x1e_batt::PanNotifMsg) || data[12] >= 3))))
                gUsb4Pan.invalidate();
#endif
            if ((hdr.opcode & 0xFFu) == x1e_batt::kOpPanNotif && len == sizeof(x1e_batt::PanNotifMsg)) {
                x1e_batt::PanNotifMsg pm;
                memcpy(&pm, data, sizeof(pm));
                const uint32_t port = pm.port;
                if (port < 3u) {
                    auto &ps = tp->ports[port];
                    const uint16_t svid = static_cast<uint16_t>(hdr.opcode >> 16);
                    const uint8_t ext = static_cast<uint8_t>(pm.flags & 0xFFu);
                    ps.valid = true;
                    ps.orientation = pm.orientation;
                    ps.mux = pm.mux;
                    ps.svid = svid;
                    ps.svidPayload = pm.svid;
                    ps.extByte = ext;
                    if (svid == 0xFF01u) {
                        ps.pinAssign = static_cast<uint8_t>(ext & 0x3Fu);
                        ps.hpd = ((ext >> 6) & 1u) != 0;
                        ps.irqHpd = ((ext >> 7) & 1u) != 0;
                    } else {
                        ps.pinAssign = 0u;
                        ps.hpd = false;
                        ps.irqHpd = false;
                    }
                    ps.vid = pm.vid;
                    ps.events++;
                    const bool restarting = pm.vid == 0 && mach_absolute_time() < tp->panRestartDeadline;
                    const uint32_t packed = x1e_typec_dp::packPort(ps.orientation, ps.mux, ps.pinAssign,
                                                                  ps.svid, ps.hpd);
#if X1E_USB4_HANDOFF
                    if (gX1EDpConnectors.reserved)
                        gUsb4Pan.notify(port, (pm.type != 2 || pm.reserved || (hdr.opcode & 0xff00u)) ? 0 : packed,
                                        pm.svid, pm.flags, pm.ext[0], pm.ext[1], pm.vid);
#if X1E_USB4_PORT2
                    if (gX1EDpConnectors.excludes(port) && gUsb4Pan.samples <= 32u)
                        IOLog("X1EUsb4PAN2: type=%u op=%08x o=%u mux=%u r=%u vid=%04x svid=%04x "
                              "flags=%08x tail=%08x/%08x gen=%llu n=%u\n", hdr.type, hdr.opcode,
                              pm.orientation, pm.mux, pm.reserved, pm.vid, pm.svid, pm.flags,
                              pm.ext[0], pm.ext[1], (unsigned long long)gUsb4Pan.generation, gUsb4Pan.samples);
#endif
#endif
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
                    const bool snapshotOK = !panExpired && !restarting && gX1EPmicUp &&
                        !__atomic_load_n(&gX1ECpuGovSleeping,__ATOMIC_ACQUIRE) &&
                        __atomic_load_n(&gX1ETypecPanEnable,__ATOMIC_ACQUIRE) != 0 &&
                        pm.type == 2u && !pm.reserved && !(hdr.opcode & 0xff00u) &&
                        pm.svid == svid && !pm.ext[0] && !pm.ext[1];
                    gTypecSnapshots.notify(port,pm.orientation,pm.mux,svid,pm.flags,snapshotOK);
#endif
                    gX1EDpConnectors.update(port, packed, restarting);
                    auto plug = x1e_typec_dp::unpackPort(packed);
                    if (!pm.mux) plug.valid = true;     /* an open port reports orientation 2 */
                    gX1EUsbRoutes[port].notify(plug);
                    tp->pendingAckMask |= (1u << port);
                    IOLog("X1ETypecPAN: port=%u o=%u mux=%u op=0x%08x svid=0x%04x paySvid=0x%04x ext=0x%02x pin=0x%x hpd=%d irq=%d\n",
                          port, pm.orientation, pm.mux, hdr.opcode, svid, pm.svid, ext,
                          ps.pinAssign, ps.hpd ? 1 : 0, ps.irqHpd ? 1 : 0);
                }
            }
        }
        return;
    }
    if (hdr.owner == x1e_batt::kOwnerUcsi) {
        if (auto *tp = x1eTypecState()) {
            const uint32_t op = hdr.opcode & 0xFFu;
            if (op == x1e_batt::kOpUcsiNotify) {
                tp->ucsi.notifies++;
                tp->ucsi.notified = true;
            } else if (op == x1e_batt::kOpUcsiWrite && tp->ucsi.writing) {
                tp->ucsi.writing = false;
                if (len != 16u || data[12] || data[13] || data[14] || data[15])
                    tp->ucsi.step = x1e_batt::UcsiSession::Failed;
            } else if (op == x1e_batt::kOpUcsiRead) {
                tp->ucsi.received(data + 12u, len - 12u);
            }
        }
        return;
    }
    if (hdr.owner != x1e_batt::kOwnerBattmgr)
        return;
    const uint8_t *payload = data + sizeof(hdr);
    uint32_t plen = len - (uint32_t)sizeof(hdr);

    bool publish = false;
    if (hdr.opcode == x1e_batt::kOpReqNotif) {
        gX1EBattSnap.notificationAckCount++;
    } else if (hdr.opcode == x1e_batt::kOpNotif && plen == sizeof(uint32_t)) {
        uint32_t notification = 0u;
        memcpy(&notification, payload, sizeof(notification));
        notification &= 0xFFu;
        gX1EBattSnap.notificationCount++;
        if (notification == x1e_batt::kNotifBatInfo) {
            x1eBattInvalidateSamplesLocked();
        } else if (notification == x1e_batt::kNotifBatStatus ||
                   notification == x1e_batt::kNotifChargeState) {
            gX1EBattNeedStatus = true;
            gX1EBattNeedTime = true;
        }
    } else if (hdr.opcode == x1e_batt::kOpBatInfo &&
               (plen == sizeof(x1e_batt::BattInfoPayload) || plen == sizeof(x1e_batt::BattInfoPayload) + 4u)) {
        x1e_batt::BattInfoPayload info;
        memcpy(&info, payload, sizeof(info));
        const bool unitChanged = !gX1EBattSnap.infoValid || gX1EBattSnap.powerUnit != info.power_unit;
        gX1EBattSnap.infoValid = true;
        gX1EBattSnap.infoRxCount++;
        gX1EBattSnap.powerUnit = info.power_unit;
        // BAT_STATUS can precede BAT_INFO. Decode it again once the unit is known.
        if (unitChanged && gX1EBattTime.statusDeadline)
            x1eBattObserveRateLocked(true, gX1EBattTime.statusDeadline);
        gX1EBattSnap.designCap = info.design_capacity;
        gX1EBattSnap.fullCap = info.last_full_capacity;
        gX1EBattSnap.designMv = info.design_voltage;
        gX1EBattSnap.cycleCount = info.cycle_count;
        x1eBattDecodeString(gX1EBattSnap.model, sizeof(gX1EBattSnap.model), info.model_number, sizeof(info.model_number));
        x1eBattDecodeString(gX1EBattSnap.serialNumber, sizeof(gX1EBattSnap.serialNumber), info.serial_number, sizeof(info.serial_number));
        x1eBattDecodeString(gX1EBattSnap.batteryType, sizeof(gX1EBattSnap.batteryType), info.battery_type, sizeof(info.battery_type));
        x1eBattDecodeString(gX1EBattSnap.manufacturer, sizeof(gX1EBattSnap.manufacturer), info.oem_info, sizeof(info.oem_info));
        x1eBattDecodeString(gX1EBattSnap.uid, sizeof(gX1EBattSnap.uid), info.uid, sizeof(info.uid));
        memcpy(gX1EBattSnap.chemistry, info.battery_chemistry, sizeof(info.battery_chemistry));
        gX1EBattSnap.chemistry[sizeof(info.battery_chemistry)] = '\0';
        gX1EBattSnap.manufactureDay = info.day;
        gX1EBattSnap.manufactureMonth = info.month;
        gX1EBattSnap.manufactureYear = info.year;
        if (info.year >= 1980u && info.year <= 2107u && info.month >= 1u && info.month <= 12u &&
            info.day >= 1u && info.day <= 31u) {
            gX1EBattSnap.manufactureDate = static_cast<uint16_t>(((info.year - 1980u) << 9u) |
                (static_cast<uint16_t>(info.month) << 5u) | info.day);
        } else {
            gX1EBattSnap.manufactureDate = 0u;
        }
        snprintf(gX1EBattSnap.stableSerial, sizeof(gX1EBattSnap.stableSerial), "%s-%s-%04u%02u%02u",
                 gX1EBattSnap.model[0] ? gX1EBattSnap.model : "X1E",
                 gX1EBattSnap.serialNumber[0] ? gX1EBattSnap.serialNumber :
                    (gX1EBattSnap.uid[0] ? gX1EBattSnap.uid : "BATTERY"),
                 gX1EBattSnap.manufactureYear, gX1EBattSnap.manufactureMonth, gX1EBattSnap.manufactureDay);
        gX1EBattNeedInfo = false;
        x1eBattScheduleSeconds(gX1EBattNextInfo, 60u);
        publish = true;
    } else if (hdr.opcode == x1e_batt::kOpBatInfo) {
        gX1EBattSnap.invalidInfoCount++;
        IOLog("X1EBattery: rejected BAT_INFO payload length %u (expected 724 or 728)\n", plen);
    } else if (hdr.opcode == x1e_batt::kOpBatStatus && plen == sizeof(x1e_batt::BattStatusPayload)) {
        x1e_batt::BattStatusPayload st;
        memcpy(&st, payload, sizeof(st));
        gX1EBattSnap.statusValid = true;
        gX1EBattSnap.statusRxCount++;
        gX1EBattSnap.batState = st.battery_state;
        gX1EBattSnap.curCap = st.capacity;
        gX1EBattSnap.rate = st.rate;
        gX1EBattSnap.voltageMv = st.battery_voltage;
        gX1EBattSnap.powerState = st.power_state;
        gX1EBattSnap.chgSource = st.charging_source;
        gX1EBattSnap.tempDeciK = st.temperature;

        bool disch = (st.battery_state & 1u) != 0;
        bool chg   = (st.battery_state & 2u) != 0;
        bool ext   = (st.charging_source != 0u) || ((st.power_state & 1u) != 0);
        uint32_t denom = gX1EBattSnap.fullCap > 0u ? gX1EBattSnap.fullCap : gX1EBattSnap.designCap;
        int pct = 50;
        if (denom > 0u) {
            pct = (int)(((uint64_t)st.capacity * 100ULL + (denom / 2u)) / denom);
            if (pct > 100) pct = 100;
            if (pct < 0) pct = 0;
        }
        const bool changedSource = gX1EBattSnap.external != ext || gX1EBattSnap.charging != chg;
        gX1EBattSnap.percent = pct;
        gX1EBattSnap.external = ext;
        gX1EBattSnap.charging = chg;
        gX1EBattSnap.full = ext && !chg && !disch && (pct >= 98);
        uint64_t deadline = 0;
        x1eBattScheduleSeconds(deadline, 30u); // six missed five-second status polls
        x1eBattObserveRateLocked(changedSource, deadline);
        gX1EBattSnap.limitHeld = ext && pct >= static_cast<int>(gX1EBattSnap.appliedStop) && !chg && !disch;
        gX1EBattNeedStatus = false;
        x1eBattScheduleSeconds(gX1EBattNextStatus, 5u);
        publish = true;
    } else if ((hdr.opcode == x1e_batt::kOpDischargeTime || hdr.opcode == x1e_batt::kOpChargeTime) &&
               plen == sizeof(uint32_t)) {
        uint32_t seconds = x1e_batt_policy::kUnknownTime;
        memcpy(&seconds, payload, sizeof(seconds));
        auto &reply = hdr.opcode == x1e_batt::kOpDischargeTime ? gX1EBattTime.empty : gX1EBattTime.full;
        uint64_t deadline = 0;
        x1eBattScheduleSeconds(deadline, 60u); // two missed 30-second time polls
        reply.update(seconds, deadline);
        gX1EBattSnap.timeRxCount++;
        publish = true;
    } else if (hdr.opcode == x1e_batt::kOpChargeLimit && plen >= sizeof(uint32_t)) {
        gX1EBattSnap.appliedStop = gX1EBattSnap.desiredStop;
        gX1EBattSnap.appliedResume = gX1EBattSnap.desiredResume;
        gX1EBattSnap.limitPending = false;
        gX1EBattSnap.limitAckCount++;
        gX1EBattNeedLimit = false;
        x1eBattScheduleSeconds(gX1EBattNextLimit, 600u);
        publish = true;
    }
    if (publish)
        x1eBattPublishServicesLocked();
}

static void x1eBattPublishIoreg()
{
    if (!gX1EDisplay) return;
    char buf[1024];
    snprintf(buf, sizeof(buf),
        "up=%d pct=%d%% ext=%d chg=%d mV=%u mA=%d cap=%u/%u(des=%u,u=%u) cyc=%u ser=%s "
        "tte/ttf=%u/%u raw=%u/%u ema=%d/%u notif=%u/%u badInfo=%u lim=%u/%u ack=%u pending=%d held=%d "
        "src=%u st=0x%x/0x%x rx=%u(i=%u,s=%u,t=%u)",
        gX1EPmicUp ? 1 : 0, gX1EBattSnap.percent, gX1EBattSnap.external ? 1 : 0, gX1EBattSnap.charging ? 1 : 0,
        gX1EBattSnap.voltageMv, gX1EBattSnap.amperageMa, gX1EBattSnap.curCap, gX1EBattSnap.fullCap,
        gX1EBattSnap.designCap, gX1EBattSnap.powerUnit, gX1EBattSnap.cycleCount,
        gX1EBattSnap.stableSerial[0] ? gX1EBattSnap.stableSerial : "-",
        gX1EBattSnap.times.tteSec, gX1EBattSnap.times.ttfSec,
        gX1EBattTime.empty.seconds, gX1EBattTime.full.seconds,
        gX1EBattTime.current.avgMa, gX1EBattTime.current.samples,
        gX1EBattSnap.notificationCount, gX1EBattSnap.notificationAckCount, gX1EBattSnap.invalidInfoCount,
        gX1EBattSnap.desiredStop, gX1EBattSnap.desiredResume, gX1EBattSnap.limitAckCount,
        gX1EBattSnap.limitPending ? 1 : 0, gX1EBattSnap.limitHeld ? 1 : 0,
        gX1EBattSnap.chgSource, gX1EBattSnap.batState, gX1EBattSnap.powerState,
        gX1EBattSnap.rxCount, gX1EBattSnap.infoRxCount, gX1EBattSnap.statusRxCount, gX1EBattSnap.timeRxCount);
    gX1EDisplay->setProperty("X1EBattery", buf);

    char gbuf[384];
    snprintf(gbuf, sizeof(gbuf),
        "ver=%d broken=%d rxMsg=%u txMsg=%u rxData=%u unk=%u[%s]",
        (int)gX1EGlink.version_agreed, (int)gX1EGlink.broken,
        gX1EGlink.rx_messages, gX1EGlink.tx_messages, gX1EGlink.rx_data,
        gX1EGlink.unknown_opens, gX1EGlink.unknown_names);
    gX1EDisplay->setProperty("X1EGlinkStatus", gbuf);
    char abuf[160];
    snprintf(abuf, sizeof(abuf), "up=%d sent=%d rx=%u op=0x%08x spfStatus=0x%08x",
             gX1EAudioUp ? 1 : 0, gX1EAudioQuerySent ? 1 : 0, gX1EAudioRxCount,
             gX1EAudioLastOp, gX1EAudioSpfStatus);
    gX1EDisplay->setProperty("X1EAudioApmProbe", abuf);
    if (gX1EQrtrInited || gX1EQrtrEnabled) {
        char qbuf[512];
        x1e_qrtr::formatSummary(&gX1EQrtrState, gX1EQrtrChan != nullptr, qbuf, sizeof(qbuf));
        gX1EDisplay->setProperty("X1EQrtrProbe", qbuf);
    }
    if (auto *tp = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE)) {
        char tbuf[384];
        snprintf(tbuf, sizeof(tbuf),
            "en=%d sent=%d rx=%u ack=%u p0(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x) p1(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x) p2(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x) ucsi(st=%u,v=%d,ver=0x%x,cci=0x%x,n=%u,nc=%u)",
            __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED),
            tp->enableSent ? 1 : 0, tp->rxTotal, tp->acksSent,
            tp->ports[0].valid ? 1 : 0, tp->ports[0].orientation, tp->ports[0].mux, tp->ports[0].pinAssign, tp->ports[0].hpd ? 1 : 0, tp->ports[0].svid,
            tp->ports[1].valid ? 1 : 0, tp->ports[1].orientation, tp->ports[1].mux, tp->ports[1].pinAssign, tp->ports[1].hpd ? 1 : 0, tp->ports[1].svid,
            tp->ports[2].valid ? 1 : 0, tp->ports[2].orientation, tp->ports[2].mux, tp->ports[2].pinAssign, tp->ports[2].hpd ? 1 : 0, tp->ports[2].svid,
            tp->ucsi.step, tp->ucsi.version ? 1 : 0, tp->ucsi.version, tp->ucsi.cci, tp->ucsi.notifies, tp->ucsi.numConn);
        gX1EDisplay->setProperty("X1ETypecPan", tbuf);
    }
    if (__atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE)) {
        char dbuf[512];
        x1e_typec_dp::getStatus(dbuf, sizeof(dbuf));
        gX1EDisplay->setProperty("X1EDp0Status", dbuf);
    }
}

static void x1eUcsiPollLocked(x1e_batt::UcsiSession &session, bool enabled, uint64_t now)
{
    using namespace x1e_batt;
    if (session.step == UcsiSession::Failed) return;
    if (session.timedOut(enabled, now)) {
        IOLog("X1EUcsi: timeout st=%u cci=0x%x read=%d write=%d\n",
              session.step, session.cci, session.reading, session.writing);
        session.step = UcsiSession::Failed;
        return;
    }
    if (session.reading || session.writing) return;
    if (!enabled && session.step != UcsiSession::Start) return;
    UcsiSession::Stage target;
    const uint64_t control = session.next(enabled, target);
    if (control) {
        UcsiWriteReq request = {};
        request.owner = kOwnerUcsi;
        request.type = kTypeReqResp;
        request.opcode = kOpUcsiWrite;
        memcpy(request.buf + 8, &control, sizeof(control));
        if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &request, sizeof(request)) == QcomGlinkOk) {
            session.sent(target);
            clock_interval_to_deadline(5, NSEC_PER_SEC, &session.deadline);
        }
    } else if (session.step != UcsiSession::Idle || session.notified) {
        PmicGlinkHdr request = {kOwnerUcsi, kTypeReqResp, kOpUcsiRead};
        if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &request, sizeof(request)) == QcomGlinkOk) {
            if (session.step == UcsiSession::Start || session.step == UcsiSession::Idle)
                clock_interval_to_deadline(5, NSEC_PER_SEC, &session.deadline);
            if (session.step == UcsiSession::Start) session.step = UcsiSession::Version;
            session.notified = false;
            session.reading = true;
        }
    }
}

/* The DP code keeps a port from the first PHY write until both chips have their old values back. */
static bool x1eDpHoldsPort(const x1e_typec_dp::Dp0State *link, uint32_t port)
{
    return link && link->portIndex == port && (link->pipeActive || link->route.saved || link->retimerSaved);
}

/* Reset pin of the PS8830 behind each port, active low: PM8550 GPIO 10, TLMM 176, TLMM 185 (hamoa-lenovo-yoga-slim7x.dts). Both
 * drive functions refuse a pin that the firmware has not set up as an output. */
static int x1eRetimerPin(uint32_t port, bool high)
{
    static constexpr uint32_t pins[] = {0x191u, 0x0f1b0000u, 0x0f1b9000u};
    if (!port) return x1ePmicGpioDrive(pins[0], high);
    uint32_t now = 0;
    const int error = x1eTlmmDrive(pins[port], high, &now);
    return error ? error : ((now >> 1) & 1u) == uint32_t(high) ? 0 : EIO;
}

struct X1EUsbRouteBus {
    explicit X1EUsbRouteBus(uint32_t index) : port(index), hw(x1e_typec_dp::kDpPorts[index]), bus(x1e_typec_dp::displayUsbBus(index)) {}
    ~X1EUsbRouteBus() { for (auto *map : maps) OSSafeReleaseNULL(map); }

    /* The USB driver has no idle state of its own, so awake and powered means the controller can be read. */
    bool powered()
    {
        using namespace x1e_typec_dp;
        static constexpr uint32_t controllers[] = {0xa000000u, 0xa600000u, 0xa800000u};
        if (!map(0, kGccPhysBase, kGccPhysSize)) return false;
        const GccSnapshot clocks = readGccSnapshot(base[0], hw);
        if (!(clocks.uGdsc & mmioRd32(base[0], hw.phyReset + 0x24u) & kGdscPwrOnBit) ||
            ((clocks.pAux | clocks.pCom) & kClkOffBit) || ((clocks.pRst0 | clocks.pRst1) & 1u)) return false;
        if (!map(1, controllers[bus - 1u], 4096u) || !map(2, hw.phyBase, kQmpPhysSize)) return false;
        /* CAPLENGTH, no reset under way, controller ready */
        return (mmioRd32(base[1], 0u) & 0xffu) == 0x20u && !(rootRd(0x20u) & 2u) && !(rootRd(0x24u) & 0x800u);
    }
    uint32_t rootRd(uint32_t off) { return x1e_typec_dp::mmioRd32(base[1], off); }
    uint32_t portsc() { return rootRd(0x430u); }
    void portscWr(uint32_t value) { x1e_typec_dp::mmioWr32(base[1], 0x430u, value); }
    uint32_t pipe() { return x1e_typec_dp::mmioRd32(base[0], hw.usbBase + 0x6cu); }
    void pipeWr(uint32_t source)
    {
        x1e_typec_dp::mmioWr32(base[0], hw.usbBase + 0x6cu, (pipe() & ~3u) | source);
        (void)pipe();
        IODelay(2u);
    }
    void delay(uint32_t us)
    {
        if (us >= 1000u) IOSleep(us / 1000u);
        else IODelay(us);
    }
    uint32_t phyRd(uint32_t off) { return x1e_typec_dp::mmioRd32(base[2], off); }
    void phyWr(uint32_t off, uint32_t value) { x1e_typec_dp::mmioWr32(base[2], off, value); }
    int retimerRd(uint8_t (&value)[3])
    {
        uint8_t first = 0;
        return retimer(&first, 1u, value, 3u);
    }
    int retimerWr(uint8_t reg, uint8_t value)
    {
        const uint8_t packet[2] = {reg, value};
        return retimer(packet, 2u, nullptr, 0u);
    }
    /* Linux: 60 ms from the release of the pin until the chip answers. */
    int retimerReset()
    {
        const int low = x1eRetimerPin(port, false);
        delay(10000u);
        const int high = x1eRetimerPin(port, true);   /* also when the first call reported an error */
        delay(60000u);
        return low ? low : high;
    }

private:
    bool map(unsigned index, uint64_t phys, uint64_t size)
    {
        if (!maps[index]) maps[index] = x1e_typec_dp::mapPhys(phys, size, &base[index]);
        return maps[index] != nullptr;
    }
    int retimer(const uint8_t *tx, uint32_t txLen, uint8_t *rx, uint32_t rxLen)
    {
        using namespace x1e_typec_dp;
        uint32_t m = 0, s = 0, se = 0;
        if (!maps[3] && (!enableRetimerClocks(base[0], hw, &m, &s, &se) || !map(3, hw.i2cBase, kGeniPhysSize))) return EIO;
        KernMmioCtx context{base[3]};
        return geniI2cXfer(MmioOps{&context, kernRd32, kernWr32, kernDelayUs}, kPs8830I2cAddr, tx, txLen, rx, rxLen);
    }

    const uint32_t port;
    const x1e_typec_dp::DpHardware &hw;
    uint32_t bus;
    IOMemoryMap *maps[4] = {};
    volatile uint8_t *base[4] = {};
};

static x1e_usb_route::Saved *x1eUsbSaved(uint32_t index)
{
    auto *&saved = gX1EUsbSaved[index];
    if (!saved) saved = static_cast<x1e_usb_route::Saved *>(IOMallocZero(sizeof(*saved)));
    return saved;
}

static x1e_usb_route::Result x1eUsbPark(uint32_t index, x1e_usb_route::Trace &trace)
{
    auto *saved = x1eUsbSaved(index);
    if (!saved) return x1e_usb_route::Result::None;
    X1EUsbRouteBus bus(index);
    const auto result = x1e_usb_route::park(bus, *saved, trace);
    if (result != x1e_usb_route::Result::Parked)
        IOLog("X1EUsbRoute: port=%u not parked: %s portsc=%x pipe=%x bad=%x\n", index, x1e_usb_route::name(result), trace.portsc,
              result == x1e_usb_route::Result::PhyOff ? 0u : bus.pipe(), trace.bad);
    return result;
}

void x1e_typec_dp::parkUsb3(uint32_t port)
{
    x1e_usb_route::Trace trace;
    (void)x1eUsbPark(port, trace);
}

/* Bring USB3 up for the plug that is in, before the controller gets its acknowledge, or stop it for a four-lane display. USB4 and DP
 * program the same chips: they stop USB3 themselves when they take a port, and it is started here after they gave the port back. */
static void x1eUsbRouteLocked()
{
    using namespace x1e_usb_route;
    if (__atomic_load_n(&gX1ECpuGovSleeping, __ATOMIC_ACQUIRE)) return;
    for (uint32_t index = 0; index < x1e_typec_dp::kPortCount; ++index) {
        auto &port = gX1EUsbRoutes[index];
        if (!port.pending || gX1EDpConnectors.excludes(index)) continue;
        const bool stop = port.goal() == Goal::Park;
        if (!stop && gX1EDpConnectors.candidate() == index) continue;
        auto *link = __atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE);
        const bool locked = link && link->lock && IOLockTryLock(link->lock);
        if (link && !locked) continue;
        if (stop || !x1eDpHoldsPort(link, index)) {
            Trace trace;
            Result result = Result::None;
            if (stop) {
                result = x1eUsbPark(index, trace);
            } else if (auto *saved = x1eUsbSaved(index)) {
                X1EUsbRouteBus bus(index);
                result = run(bus, port.plug, *saved, trace);
            }
            port.done(result, trace);
            if (!port.pending)
                IOLog("X1EUsbRoute: port=%u o=%u mux=%u %s tries=%u portsc=%x sel=%x bad=%x restored=%u wait=%u "
                      "reset=%d ps=%02x.%02x.%02x -> %02x.%02x.%02x\n",
                      index, port.plug.orientation, port.plug.mux, name(result), port.tries, trace.portsc, trace.typec, trace.bad,
                      trace.restored, trace.waitedUs, trace.reset, trace.before[0], trace.before[1], trace.before[2], trace.after[0], trace.after[1],
                      trace.after[2]);
        }
        if (locked) IOLockUnlock(link->lock);
    }
}

static void x1eBattPollStepLocked()
{
    if (!gX1EBattRunning) return;
    // Expire estimates even if the firmware has stopped replying altogether.
    const bool woke = __atomic_exchange_n(&gX1EBattWakeReapply, 0, __ATOMIC_ACQ_REL) != 0;
    if (woke) {
        gX1EBattTime = {};
        gX1EBattNeedInfo = true;
        gX1EBattNeedStatus = true;
        gX1EBattNeedTime = true;
        gX1EBattNeedLimit = true;
        for (auto &port : gX1EUsbRoutes) port.recheck();
    }
    if (woke || gX1EBattTime.expire(mach_absolute_time())) {
        if (!gX1EBattTime.statusDeadline) gX1EBattSnap.amperageMa = 0;
        x1eBattPublishServicesLocked();
    }
    if (!gX1EGlink.rx.data && gX1EBattSmemMap) {
        volatile uint8_t *smem = reinterpret_cast<volatile uint8_t *>(gX1EBattSmemMap->getVirtualAddress());
        auto part = x1e_adsp_survey::findPartition(smem, x1e_adsp_survey::kHostApps, x1e_adsp_survey::kHostAdsp);
        auto gRx  = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkRx);
        if (part.found && gRx.found && gRx.size > 0u)
            qcom_glink_set_rx(&gX1EGlink, smem + gRx.offset, gRx.size);
    }
    if (gX1EBattIpccBase) {
        for (int i = 0; i < 8; ++i) {
            uint32_t id = *reinterpret_cast<volatile uint32_t *>(gX1EBattIpccBase + x1e_batt::kIpccRecvIdOff);
            if (id == x1e_batt::kIpccNone) break;
            *reinterpret_cast<volatile uint32_t *>(gX1EBattIpccBase + x1e_batt::kIpccRecvClearOff) = id;
            __asm__ volatile("dsb sy" ::: "memory");
        }
    }
    for (int i = 0; i < 16; ++i) {
        if (qcom_glink_poll(&gX1EGlink) <= 0) break;
    }

    if (gX1EPmicUp && gX1EPmicChan) {
        gX1EBattPollTicks++;
        const uint64_t now = mach_absolute_time();
        if (!gX1EBattNotifSent) {
            x1e_batt::BattNotificationReq req = {
                { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeNotify, x1e_batt::kOpReqNotif }, 0u, 0u, 0u, 0u
            };
            if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &req, sizeof(req)) == QcomGlinkOk)
                gX1EBattNotifSent = true;
        }
        if (gX1EBattNeedInfo || !gX1EBattNextInfo || now >= gX1EBattNextInfo) {
            x1e_batt::BattUpdateReq req = { { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeReqResp, x1e_batt::kOpBatInfo }, 0u };
            if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &req, sizeof(req)) == QcomGlinkOk) {
                gX1EBattNeedInfo = false;
                x1eBattScheduleSeconds(gX1EBattNextInfo, 5u);
            }
        }
        if (gX1EBattNeedStatus || !gX1EBattNextStatus || now >= gX1EBattNextStatus) {
            x1e_batt::BattUpdateReq req = { { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeReqResp, x1e_batt::kOpBatStatus }, 0u };
            if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &req, sizeof(req)) == QcomGlinkOk) {
                gX1EBattNeedStatus = false;
                x1eBattScheduleSeconds(gX1EBattNextStatus, 5u);
            }
        }
        if (gX1EBattNeedTime || !gX1EBattNextTime || now >= gX1EBattNextTime) {
            x1e_batt::BattTimeReq discharge = {
                { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeReqResp, x1e_batt::kOpDischargeTime }, 0u, 0u, 0u
            };
            x1e_batt::BattTimeReq charge = {
                { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeReqResp, x1e_batt::kOpChargeTime }, 0u, 100u, 0u
            };
            const bool dischargeSent = qcom_glink_send(&gX1EGlink, gX1EPmicChan, &discharge, sizeof(discharge)) == QcomGlinkOk;
            const bool chargeSent = qcom_glink_send(&gX1EGlink, gX1EPmicChan, &charge, sizeof(charge)) == QcomGlinkOk;
            if (dischargeSent && chargeSent) {
                gX1EBattNeedTime = false;
                x1eBattScheduleSeconds(gX1EBattNextTime, 30u);
            }
        }
        if (gX1EBattNeedLimit || !gX1EBattNextLimit || now >= gX1EBattNextLimit) {
            const uint32_t stop = gX1EBattSnap.desiredStop;
            const uint32_t resume = gX1EBattSnap.desiredResume;
            if (stop >= 55u && stop <= 100u && resume >= 50u && resume < stop) {
                x1e_batt::BattChargeLimitReq req = {
                    { x1e_batt::kOwnerBattmgr, x1e_batt::kTypeReqResp, x1e_batt::kOpChargeLimit },
                    1u, stop, stop - resume
                };
                if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &req, sizeof(req)) == QcomGlinkOk) {
                    gX1EBattNeedLimit = false;
                    gX1EBattSnap.limitPending = true;
                    x1eBattScheduleSeconds(gX1EBattNextLimit, 5u);
                }
            }
        }
        for (int i = 0; i < 8; ++i) {
            if (qcom_glink_poll(&gX1EGlink) <= 0) break;
        }
        x1eUsbRouteLocked();
        const int panMode = __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED);
        if (panMode != 0) {
            if (auto *tp = x1eTypecState()) {
                const uint64_t now = mach_absolute_time();
                if (tp->panReplyDeadline && now >= tp->panReplyDeadline) {
#if X1E_USB4_HANDOFF
                    gUsb4Pan.invalidate();
#endif
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
                    gTypecSnapshots.invalidateAll();
#endif
                    tp->panReplyDeadline = 0;
                    tp->enableSent = false;
                }
                if (!tp->panReplyDeadline && !tp->pendingAckMask &&
                    (!tp->enableSent || now >= tp->panRefreshDeadline)) {
                    x1e_batt::PanCmdReq req = {};
                    req.owner  = x1e_batt::kOwnerAltmode;
                    req.type   = x1e_batt::kTypeReqResp;
                    req.opcode = x1e_batt::kOpPanCmd;
                    req.cmd    = x1e_batt::kPanCmdEnable;
                    req.arg    = 0u;
                    if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &req, sizeof(req)) == QcomGlinkOk) {
                        tp->enableSent = true;
                        clock_interval_to_deadline(5, NSEC_PER_SEC, &tp->panReplyDeadline);
                        clock_interval_to_deadline(12, NSEC_PER_SEC, &tp->panRefreshDeadline);
                    }
                }
                for (uint32_t p = 0; p < 3u && !tp->panReplyDeadline; ++p) {
                    if (tp->pendingAckMask & (1u << p)) {
                        x1e_batt::PanCmdReq ack = {};
                        ack.owner  = x1e_batt::kOwnerAltmode;
                        ack.type   = x1e_batt::kTypeReqResp;
                        ack.opcode = x1e_batt::kOpPanCmd;
                        ack.cmd    = x1e_batt::kPanCmdAck;
                        ack.arg    = p;
                        if (qcom_glink_send(&gX1EGlink, gX1EPmicChan, &ack, sizeof(ack)) == QcomGlinkOk) {
                            tp->pendingAckMask &= ~(1u << p);
                            tp->acksSent++;
                            clock_interval_to_deadline(5, NSEC_PER_SEC, &tp->panReplyDeadline);
                        }
                    }
                }
                if (panMode >= 2 && !gX1EUcsiDeferred && tp->enableSent)
                    x1eUcsiPollLocked(tp->ucsi, panMode == 3, now);
            }
        }
    }
    if (gX1EAudioUp && gX1EAudioChan && !gX1EAudioQuerySent) {
        // 24-byte GPR APM_CMD_GET_SPF_STATE (0x01001021): version=0, hdrWords=6, pktSize=24, dstDom=2(ADSP), srcDom=3(APPS), port=1
        uint32_t pkt[6] = { 0x00001860u, 0x00000302u, 1u, 1u, 1u, 0x01001021u };
        if (qcom_glink_send(&gX1EGlink, gX1EAudioChan, pkt, sizeof(pkt)) == QcomGlinkOk) {
            gX1EAudioQuerySent = true;
            IOLog("X1EAudio: sent GPR APM_CMD_GET_SPF_STATE on adsp_apps\n");
        }
    }
    if (gX1EQrtrEnabled && gX1EQrtrChan) {
        x1e_qrtr::tick(&gX1EQrtrState);
        for (int i = 0; i < 16; ++i) {
            if (qcom_glink_poll(&gX1EGlink) <= 0) break;
        }
    }
    x1eBattPublishIoreg();
}

static void x1eBattTimerCb(thread_call_param_t, thread_call_param_t)
{
    if (!gX1EBattRunning) return;
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    x1eBattPollStepLocked();
    if (const X1EPlatformShared *shared = x1ePlatformShared())
        x1e_sns::setReporting(&gX1EQrtrState, &gX1ESnsState,
                              !__atomic_load_n(&shared->displayOff, __ATOMIC_ACQUIRE) &&
                              !__atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE));
    bool qrtrFast = false;
    if (gX1EQrtrEnabled && !gX1EQrtrState.eolSeen && gX1EQrtrFastTicks < 100u) {
        gX1EQrtrFastTicks++;
        qrtrFast = true;
    }
    bool fast = !gX1EBattSnap.statusValid || qrtrFast;
    if (gX1ETypecPan && gX1EPmicUp && __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED) == 3)
        fast |= gX1ETypecPan->ucsi.active();
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);

    if (gX1EBattCall && gX1EBattRunning) {
        uint64_t dl = 0;
        clock_interval_to_deadline(fast ? 50 : 200, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1EBattCall, dl);
    }
}

static int x1eBattStartLocked()
{
    if (gX1EBattRunning) return 0;
    if (!gX1EBattSmemMap) {
        IODeviceMemory *m = IODeviceMemory::withRange(x1e_adsp_survey::kSmemPhys, x1e_adsp_survey::kSmemSize);
        if (!m) return ENOMEM;
        gX1EBattSmemMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        if (!gX1EBattSmemMap) return ENOMEM;
    }
    if (!gX1EBattIpccMap) {
        IODeviceMemory *im = IODeviceMemory::withRange(x1e_batt::kIpccPhys, x1e_batt::kIpccSize);
        if (!im) return ENOMEM;
        gX1EBattIpccMap = im->map(kIOMapAnywhere | kIOMapInhibitCache);
        im->release();
        if (!gX1EBattIpccMap) return ENOMEM;
        gX1EBattIpccBase = reinterpret_cast<volatile uint8_t *>(gX1EBattIpccMap->getVirtualAddress());
    }

    volatile uint8_t *smem = reinterpret_cast<volatile uint8_t *>(gX1EBattSmemMap->getVirtualAddress());
    auto part  = x1e_adsp_survey::findPartition(smem, x1e_adsp_survey::kHostApps, x1e_adsp_survey::kHostAdsp);
    auto gDesc = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkDesc);
    auto gTx   = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkTx);
    auto gRx   = x1e_adsp_survey::findUncachedItem(smem, part, x1e_adsp_survey::kItemGlinkRx);
    if (!part.found || !gDesc.found || !gTx.found || gDesc.size < 16u)
        return ENODEV;

    volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(smem + gDesc.offset);
    QcomGlinkFifo txFifo = { &desc[1], &desc[0], smem + gTx.offset, gTx.size };
    QcomGlinkFifo rxFifo = { &desc[3], &desc[2], gRx.found ? (smem + gRx.offset) : nullptr, gRx.found ? gRx.size : 0u };
    qcom_glink_init(&gX1EGlink, txFifo, rxFifo, x1eGlinkKick, nullptr);

    if (!gX1EPmicRxStorage)
        gX1EPmicRxStorage = static_cast<uint8_t *>(IOMallocZero(4u * 2048u));
    if (!gX1EAudioRxStorage)
        gX1EAudioRxStorage = static_cast<uint8_t *>(IOMallocZero(16u * 512u));
    if (!gX1EPwrLmtsRxStorage)
        gX1EPwrLmtsRxStorage = static_cast<uint8_t *>(IOMallocZero(4u * 256u));
    if (!gX1EPmicRxStorage || !gX1EAudioRxStorage)
        return ENOMEM;

    static const QcomGlinkClient kPmicClient = { x1ePmicStateCb, x1ePmicRecvCb };
    gX1EPmicChan = qcom_glink_channel(&gX1EGlink, "PMIC_RTR_ADSP_APPS", 2048u, 4u, gX1EPmicRxStorage, &kPmicClient, nullptr, 1);
    static const QcomGlinkClient kAudioClient = { x1eAudioStateCb, x1eAudioRecvCb };
    gX1EAudioChan = qcom_glink_channel(&gX1EGlink, "adsp_apps", 512u, 16u, gX1EAudioRxStorage, &kAudioClient, nullptr, 1);
    if (gX1EPwrLmtsRxStorage) {
        static const QcomGlinkClient kPwrLmtsClient = { x1ePwrLmtsStateCb, x1ePwrLmtsRecvCb };
        gX1EPwrLmtsChan = qcom_glink_channel(&gX1EGlink, "APPS_ADSP_PWR_LMTS_GLINK_PORT", 256u, 4u, gX1EPwrLmtsRxStorage, &kPwrLmtsClient, nullptr, 1);
    }
    if (gX1EQrtrEnabled)
        (void)x1eQrtrAttachLocked();
    if (!gX1EPmicChan)
        return ENOMEM;

    x1eBattInvalidateTelemetryLocked();
    gX1EBattRunning = true;
    x1eBattPollStepLocked();
    if (!gX1EBattCall)
        gX1EBattCall = thread_call_allocate(x1eBattTimerCb, nullptr);
    if (gX1EBattCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(50, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1EBattCall, dl);
    }
    return 0;
}

static int x1eBattSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = gX1EBattSnap.statusValid ? gX1EBattSnap.percent : (gX1EBattRunning ? -1 : 0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    int rc = 0;
    if (val >= 1) {
        rc = x1eBattStartLocked();
        if (rc == 0) x1eBattPollStepLocked();
    }
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_batt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eBattSysctl, "I",
            "X1E ADSP PMIC-GLINK Battery (write 1 to start/poll, read=percent)");

static int x1eBattLimitSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int value = static_cast<int>(gX1EBattSnap.desiredStop * 100u + gX1EBattSnap.desiredResume);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;

    uint32_t stop = 0u, resume = 0u;
    if (value >= 55 && value <= 100) {
        stop = static_cast<uint32_t>(value);
        resume = stop > 55u ? stop - 5u : 50u;
    } else if (value > 0) {
        stop = static_cast<uint32_t>(value / 100);
        resume = static_cast<uint32_t>(value % 100);
    }
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (!gX1EBattLock) return ENOMEM;
    char process[32] = {};
    proc_selfname(process, sizeof(process));
    IOLockLock(gX1EBattLock);
    IOReturn result = x1eBattSetDesiredLimitLocked(stop, resume);
    x1eBattRecordSetLocked(static_cast<uint32_t>(value), result, process);
    if (result == kIOReturnSuccess && gX1EBattRunning)
        x1eBattPollStepLocked();
    IOLockUnlock(gX1EBattLock);
    return result == kIOReturnSuccess ? 0 : EINVAL;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_batt_limit, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eBattLimitSysctl, "I",
            "X1E ADSP charge limit (read=stop*100+resume; write stop or stop*100+resume; root only)");

static int x1eBattPackSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int value = __atomic_load_n(&gX1EBattPackEnabled, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (!gX1EBattLock) return ENOMEM;
    IOLockLock(gX1EBattLock);
    __atomic_store_n(&gX1EBattPackEnabled, value, __ATOMIC_RELEASE);
    if (!value && gX1ESmartBatteryPack) {
        if (gX1ESmartBatteryBank) {
            gX1ESmartBatteryBank->terminate(kIOServiceSynchronous);
            OSSafeReleaseNULL(gX1ESmartBatteryBank);
        }
        gX1ESmartBatteryPack->terminate(kIOServiceSynchronous);
        OSSafeReleaseNULL(gX1ESmartBatteryPack);
    } else if (value) {
        x1eBattPublishServicesLocked();
    }
    IOLockUnlock(gX1EBattLock);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_batt_pack, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eBattPackSysctl, "I",
            "X1E AppleSmartBatteryPack health service (0=unpublish, 1=publish; root only)");

/* 导出 ADSP PMIC-GLINK 原始电池能量(mWh)与实时电压/功率，杜绝 mAh 电压漂移误算 */
static int x1eBattRawSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[256] = {};
    snprintf(buf, sizeof(buf),
             "valid=%d unit=%u cur_mwh=%u full_mwh=%u des_mwh=%u rate=%u mv=%u des_mv=%u ma=%d pct=%d ext=%d chg=%d st=0x%x/0x%x",
             gX1EBattSnap.statusValid ? 1 : 0,
             gX1EBattSnap.powerUnit,
             gX1EBattSnap.curCap,
             gX1EBattSnap.fullCap,
             gX1EBattSnap.designCap,
             gX1EBattSnap.rate,
             gX1EBattSnap.voltageMv,
             gX1EBattSnap.designMv,
             gX1EBattSnap.amperageMa,
             gX1EBattSnap.percent,
             gX1EBattSnap.external ? 1 : 0,
             gX1EBattSnap.charging ? 1 : 0,
             gX1EBattSnap.batState,
             gX1EBattSnap.powerState);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_batt_raw,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eBattRawSysctl, "A",
                  "X1E ADSP PMIC-GLINK raw battery energy (mWh), rate, and voltage");

static void x1eSmcReadState(uint8_t *chlsSoc, uint8_t *chlsFlags, bool *shipEnabled, bool *shipHeld)
{
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    const bool enabled = gX1EBattSnap.limitAckCount > 0u && gX1EBattSnap.appliedStop < 100u;
    if (chlsSoc) *chlsSoc = enabled ? static_cast<uint8_t>(gX1EBattSnap.appliedStop) : 0u;
    if (chlsFlags) *chlsFlags = enabled ? gX1EChlsFlags : 0u;
    if (shipEnabled) *shipEnabled = enabled;
    if (shipHeld) *shipHeld = gX1EBattSnap.limitHeld;
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
}

static IOReturn x1eSmcApplyLimit(uint32_t stop, uint32_t resume, uint32_t loggedValue,
                                 bool updateFlags, uint8_t chlsFlags,
                                 const char *caller, const char *keyName)
{
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (!gX1EBattLock) return kIOReturnNoMemory;
    IOLockLock(gX1EBattLock);
    if (updateFlags)
        gX1EChlsFlags = (stop < 100u) ? chlsFlags : 0u;
    const IOReturn rc = x1eBattSetDesiredLimitLocked(stop, resume);
    x1eBattRecordSetLocked(loggedValue, rc, caller);
    if (rc == kIOReturnSuccess && gX1EBattRunning)
        x1eBattPollStepLocked();
    IOLockUnlock(gX1EBattLock);
    IOLog("X1EAppleSmc: caller=%s %s=%u -> %u/%u rc=0x%x\n",
          (caller && caller[0]) ? caller : "unknown", keyName, loggedValue, stop, resume, rc);
    return rc;
}

static IOReturn x1eSmcWriteChls(uint8_t soc, uint8_t flags, const char *caller)
{
    if (soc != 0u && (soc < 50u || soc > 100u))
        return kIOReturnBadArgument;
    uint32_t stop = 100u;
    uint32_t resume = 95u;
    if (soc == 0u || soc >= 100u) {
        stop = 100u;
        resume = 95u;
    } else if (soc < 55u) {
        stop = 55u;
        resume = 50u;
    } else {
        stop = soc;
        resume = stop > 55u ? stop - 5u : 50u;
    }
    return x1eSmcApplyLimit(stop, resume, soc, true, flags, caller, "CHLS");
}

static IOReturn x1eSmcWriteBscl(uint8_t val, const char *caller)
{
    uint32_t stop = 80u;
    if (val == 0u) stop = 100u;
    else if (val >= 50u && val <= 99u) stop = val;
    const uint32_t resume = stop > 55u ? stop - 5u : 50u;
    return x1eSmcApplyLimit(stop, resume, val, false, 0u, caller, "BSCL");
}

static int x1eSmcSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int value = __atomic_load_n(&gX1ESmcEnabled, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (!gX1EBattLock) return ENOMEM;

    AppleSMC *toRegister = nullptr;
    AppleSMC *toTerminate = nullptr;
    IOLockLock(gX1EBattLock);
    __atomic_store_n(&gX1ESmcEnabled, value, __ATOMIC_RELEASE);
    if (value == 1 && !gX1EAppleSmc) {
        AppleSMC *smc = OSTypeAlloc(AppleSMC);
        if (smc) {
            if (smc->init()) {
                const x1e_smc::SmcBatteryCallbacks cbs = {
                    x1eSmcReadState,
                    x1eSmcWriteChls,
                    x1eSmcWriteBscl,
                };
                smc->setCallbacks(cbs);
                IOService *parent = IOService::getResourceService();
                if (!parent)
                    parent = gX1EDisplay;
                if (parent && smc->attach(parent)) {
                    gX1EAppleSmc = smc;
                    smc->retain();
                    toRegister = smc;
                } else {
                    smc->release();
                }
            } else {
                smc->release();
            }
        }
    } else if (value == 0 && gX1EAppleSmc) {
        toTerminate = gX1EAppleSmc;
        gX1EAppleSmc = nullptr;
    }
    IOLockUnlock(gX1EBattLock);

    if (toRegister) {
        toRegister->registerService();
        toRegister->release();
        IOLog("X1EAppleSmc: published minimal AppleSMC stand-in (type-0/1)\n");
    }
    if (toTerminate) {
        toTerminate->terminate(kIOServiceSynchronous);
        toTerminate->release();
        IOLog("X1EAppleSmc: unpublished AppleSMC stand-in\n");
    }
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_smc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eSmcSysctl, "I",
            "X1E minimal AppleSMC charge-limit stand-in (0=off, 1=publish; root only)");

static int x1eQrtrProbeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    int val = 0;
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    val = gX1EQrtrInited ? x1e_qrtr::stageCode(&gX1EQrtrState, gX1EQrtrChan != nullptr) : 0;
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);

    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 1 || val > 2) return EINVAL;

    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    gX1EQrtrEnabled = true;
    int rc = 0;
    if (!gX1EBattRunning) {
        rc = x1eBattStartLocked();
    } else {
        rc = x1eQrtrAttachLocked();
    }
    if (rc == 0) {
        if (val == 2 && gX1EQrtrState.linkUp) {
            gX1EQrtrState.helloSent = 0u;
            gX1EQrtrFastTicks = 0u;
        }
        x1eBattPollStepLocked();
    }
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_qrtr_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eQrtrProbeSysctl, "I",
            "X1E read-only ADSP IPCRTR/QRTR probe (read=stage 0..3; write 1=start, 2=resend HELLO)");

static int x1eQrtrServicesSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[1536];
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    const size_t n = x1e_qrtr::formatDetailed(
        gX1EQrtrInited ? &gX1EQrtrState : nullptr,
        gX1EQrtrChan != nullptr,
        gX1EGlink.unknown_names,
        gX1EGlink.unknown_opens,
        out, sizeof(out));
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
    return SYSCTL_OUT(req, out, n + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_qrtr_services, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eQrtrServicesSysctl, "A",
            "X1E read-only ADSP IPCRTR/QRTR remote service enumeration report");

static void x1eAdspPauseGlinkCb(void *)
{
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    IOLockLock(gX1EBattLock);
#if X1E_USB4_HANDOFF
    gUsb4Pan.invalidate();
#endif
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
    gTypecSnapshots.invalidateAll();
#endif
    gX1EBattRunning = false;
    IOLockUnlock(gX1EBattLock);
    if (gX1EBattCall)
        thread_call_cancel_wait(gX1EBattCall);
    IOLog("[x1e-adsp-pas] Paused legacy GLINK polling for ADSP transition\n");
}

static int x1eAdspResumeGlinkCb(void *, bool reinit)
{
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    IOLockLock(gX1EBattLock);
    if (reinit) {
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
        gTypecSnapshots.invalidateAll();
#endif
        gX1EUcsiDeferred = false;
        gX1EPmicChan = nullptr;
        gX1EAudioChan = nullptr;
        gX1EPwrLmtsChan = nullptr;
        gX1EQrtrChan = nullptr;
        x1e_frpc::resetChannelOnGlinkRebuild();
        x1e_sns::forgetSession(&gX1ESnsState);
        gX1EPmicUp = false;
        gX1EAudioUp = false;
        __atomic_store_n(&gX1EPwrLmtsUp, false, __ATOMIC_RELEASE);
        gX1EAudioQuerySent = false;
        gX1EQrtrInited = false;
        gX1EQrtrEnabled = true;
        gX1EQrtrFastTicks = 0u;
        gX1EBattRunning = false;
        memset(&gX1EGlink, 0, sizeof(gX1EGlink));
    }
    int rc = x1eBattStartLocked();
    if (rc == 0) {
        // Pump several immediate cycles so GLINK version + channel opens + deferred IPCRTR + SERVLOC settle quickly
        for (int i = 0; i < 4; ++i) {
            x1eBattPollStepLocked();
            IOLockUnlock(gX1EBattLock);
            IOSleep(25);
            IOLockLock(gX1EBattLock);
        }
    }
    IOLockUnlock(gX1EBattLock);
    IOLog("[x1e-adsp-pas] Resumed GLINK (reinit=%d rc=%d)\n", reinit ? 1 : 0, rc);
    return rc;
}

static int x1eQrtrServlocSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1EQrtrServloc, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 1) return EINVAL;
    __atomic_store_n(&gX1EQrtrServloc, val, __ATOMIC_RELEASE);
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    if (gX1EQrtrInited) {
        gX1EQrtrState.servlocEnabled = val ? 1u : 0u;
        if (val && gX1EQrtrState.linkUp && gX1EQrtrState.helloRx && !gX1EQrtrState.servlocAnnounced)
            (void)x1e_qrtr::announceServloc(&gX1EQrtrState);
    }
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_qrtr_servloc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eQrtrServlocSysctl, "I",
            "X1E 5.12: enable local QRTR SERVLOC (0x40) PD responder for Yoga Slim 7x (0=off, 1=on)");

static int x1eAdspPasSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&x1e_adsp_pas::gPas.stage, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 1 && val != 2 && !(val >= 10 && val <= 15)) return EINVAL;
    x1e_adsp_pas::registerCallbacks(x1eAdspPauseGlinkCb, x1eAdspResumeGlinkCb, nullptr);
    int rc = x1e_adsp_pas::triggerMode(val);
    if (gX1EDisplay) {
        char sbuf[1024];
        x1e_adsp_pas::formatStatus(sbuf, sizeof(sbuf));
        gX1EDisplay->setProperty("X1EAdspPasStatus", sbuf);
    }
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_pas, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eAdspPasSysctl, "I",
            "X1E 5.12: ADSP PAS/SCM loader (read=stage; write 1=read-only survey+PAS probe, 2=load full qcadsp8380.mbn)");

static int x1eAdspPasStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[1536];
    const size_t n = x1e_adsp_pas::formatStatus(out, sizeof(out));
    if (gX1EDisplay)
        gX1EDisplay->setProperty("X1EAdspPasStatus", out);
    return SYSCTL_OUT(req, out, n + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_pas_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eAdspPasStatusSysctl, "A",
            "X1E 5.12: ADSP PAS/SCM status, PAS_IS_SUPPORTED results, and SCM call trace");

static int x1eSnsProbeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    int val = static_cast<int>(gX1ESnsState.indRx);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 1) return EINVAL;
    IOLockLock(gX1EBattLock);
    int rc = x1e_sns::runProbe(&gX1EQrtrState, &gX1ESnsState);
    if (rc == 0) {
        for (int i = 0; i < 8; ++i) {
            x1eBattPollStepLocked();
            IOLockUnlock(gX1EBattLock);
            IOSleep(25);
            IOLockLock(gX1EBattLock);
        }
    }
    char sbuf[256];
    x1e_sns::formatStatus(&gX1ESnsState, sbuf, sizeof(sbuf));
    if (gX1EDisplay) gX1EDisplay->setProperty("X1ESensors", sbuf);
    IOLockUnlock(gX1EBattLock);
    IOLog("[x1e-sns] probe rc=%d %s\n", rc, sbuf);
    return rc == 0 ? 0 : ENODEV;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_sns_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eSnsProbeSysctl, "I",
            "X1E 5.15: QMI_SNS_CLIENT_SVC (0x190) SUID lookup & ALS/RGB subscriber (write 1 to probe)");

static int x1eSnsStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[512];
    if (gX1EBattLock) IOLockLock(gX1EBattLock);
    const size_t n = x1e_sns::formatStatus(&gX1ESnsState, out, sizeof(out));
    if (gX1EDisplay) gX1EDisplay->setProperty("X1ESensors", out);
    if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
    return SYSCTL_OUT(req, out, n + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_sns_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eSnsStatusSysctl, "A",
            "X1E 5.15: QMI_SNS_CLIENT_SVC (0x190) probe & sensor telemetry");

static X1EAmbientLightDevice *gX1EAlsDev = nullptr;

static void x1eSnsAlsSampleCb(void *ctx, uint32_t luxCentis, uint16_t cctKelvin,
                              uint16_t chromX10k, uint16_t chromY10k)
{
    (void)ctx;
    // M2: 熄屏或系统睡眠期间屏蔽 ALS HID 投递，避免唤醒 WindowServer/corebrightnessd
    if (X1EPlatformShared *shared = x1ePlatformShared()) {
        if (__atomic_load_n(&shared->displayOff, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE) != 0u)
            return;
    }
    if (gX1EAlsDev) {
        (void)gX1EAlsDev->deliverSample(luxCentis, cctKelvin, chromX10k, chromY10k, 1u);
    }
}

static void x1eAlsPublishStart()
{
    if (gX1EAlsDev || !gX1EDisplay)
        return;
    X1EAmbientLightDevice *dev = OSTypeAlloc(X1EAmbientLightDevice);
    if (!dev)
        return;
    if (dev->initAls() && dev->attach(gX1EDisplay)) {
        if (dev->start(gX1EDisplay)) {
            dev->registerService();
            gX1EAlsDev = dev;
            gX1ESnsState.onAlsSample = x1eSnsAlsSampleCb;
            gX1ESnsState.alsCtx = nullptr;
            IOLog("[x1e-als] published X1EAmbientLightDevice (VID=0x05AC Page=0x20 Usage=0x41 Built-In=1 ColorSupport=1)\n");
            return;
        }
        dev->detach(gX1EDisplay);
    }
    dev->release();
}

static int x1eAlsStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[192];
    size_t n = 0;
    if (gX1EAlsDev) {
        n = gX1EAlsDev->formatStatus(out, sizeof(out));
    } else {
        n = static_cast<size_t>(snprintf(out, sizeof(out), "up=0"));
    }
    if (gX1EDisplay) gX1EDisplay->setProperty("X1EAmbientLight", out);
    return SYSCTL_OUT(req, out, n + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_als_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eAlsStatusSysctl, "A",
            "X1E 5.16: AMS TCS3701 HID Ambient Light Sensor status");

static int x1eAudioStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[1536];
    x1e_audio::formatStatus(out, sizeof(out));
    if (gX1EDisplay) gX1EDisplay->setProperty("X1EAudioStatus", out);
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eAudioStatusSysctl, "A",
            "X1E Track B: AudioReach + SoundWire WSA884x + VA DMIC status");

static int x1eAudioCtrlSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val > 0) {
        if (val >= 10) {
            uint32_t idle = 0;
            if (val == 61)
                __atomic_store_n(&x1e_audio::gEng.stepReq, 61u, __ATOMIC_RELEASE);
            else if (!__atomic_compare_exchange_n(&x1e_audio::gEng.stepReq, &idle, static_cast<uint32_t>(val),
                                                  false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return EBUSY;
        } else {
            __atomic_or_fetch(&x1e_audio::gEng.ctrlReq, static_cast<uint32_t>(val), __ATOMIC_ACQ_REL);
        }
        if (x1e_audio::gEng.lock) {
            IOLockLock(x1e_audio::gEng.lock);
            IOLockWakeup(x1e_audio::gEng.lock, &x1e_audio::gEng.rxHead, false);
            IOLockUnlock(x1e_audio::gEng.lock);
        }
    }
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_ctrl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eAudioCtrlSysctl, "I",
            "X1E AudioReach (1=tone, 2=mic, 4=stop, 8=sample amps, 60=30s DOUT trial, 61=restore)");
static int x1eAudioChMaskSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&x1e_audio::gEng.chMask, __ATOMIC_ACQUIRE) & 0xFu);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 15) return EINVAL;
    __atomic_store_n(&x1e_audio::gEng.chMask, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_chmask, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eAudioChMaskSysctl, "I",
            "X1E Audio 4-speaker channel mask (0..15: b0=L-W, b1=L-T, b2=R-W, b3=R-T)");

static int x1eAudioRegsSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[1024];
    x1e_audio::formatRegs(out, sizeof(out));
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_regs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eAudioRegsSysctl, "A",
            "X1E Audio live WSA0/WSA2/SWR0/SWR2/amp register telemetry");

static volatile uint32_t gX1EDpuSleepMode = 0u; /* 1=熄屏时停 DPU INTF_5 扫描 */
static volatile uint32_t gX1EDpuIntfPaused = 0u;
static volatile uint64_t gX1EDpuPauseOk = 0u;
static volatile uint64_t gX1EDpuResumeOk = 0u;

static int x1eAudioSleepModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&x1e_audio::gEng.sleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&x1e_audio::gEng.sleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAudioSleepModeSysctl, "I",
                  "X1E M3+: Audio sleep mode (0=off, 1=park+LDO, 2=park+LDO+release 13 PRM votes)");

static int x1eAudioSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[256] = {};
    x1e_audio::formatSleepStats(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_audio_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAudioSleepStatsSysctl, "A",
                  "X1E M3: Audio sleep LDO & worker telemetry");

static int x1eDpuSleepModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&gX1EDpuSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    __atomic_store_n(&gX1EDpuSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dpu_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eDpuSleepModeSysctl, "I",
                  "X1E M3: DPU INTF timing engine pause in display sleep (0=safe off, 1=pause scanout)");

static int x1eDpuSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[160] = {};
    snprintf(buf, sizeof(buf), "mode=%u paused=%u pause_ok=%llu resume_ok=%llu edp_d3=%u",
             __atomic_load_n(&gX1EDpuSleepMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EDpuIntfPaused, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EDpuPauseOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EDpuResumeOk, __ATOMIC_RELAXED)),
             gX1EEdpD3Enable);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dpu_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eDpuSleepStatsSysctl, "A",
                  "X1E M3: DPU scanout pause telemetry");

static int x1eSleepQuiesceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    X1EPlatformShared *shared = x1ePlatformShared();
    uint32_t mask = shared ? __atomic_load_n(&shared->sleepQuiesceMask, __ATOMIC_ACQUIRE) : 0u;
    uint32_t sleeping = shared ? __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE) : 0u;
    char buf[192] = {};
    snprintf(buf, sizeof(buf),
             "sleeping=%u mask=0x%02x (disp=%u gpu=%u wifi=%u bt=%u usb=%u nvme=%u audio=%u hid=%u)",
             sleeping, mask,
             (mask >> 0) & 1u, (mask >> 1) & 1u, (mask >> 2) & 1u, (mask >> 3) & 1u,
             (mask >> 4) & 1u, (mask >> 5) & 1u, (mask >> 6) & 1u, (mask >> 7) & 1u);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_sleep_quiesce,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eSleepQuiesceSysctl, "A",
                  "X1E M3: unified peripheral sleep quiesce bitmask");

// Campaign B1: Qualcomm X1E80100 GCC (0x00100000) 空闲 GDSC 分级门控与实时遥测
static volatile uint32_t gX1EBoardGdscMode = 0u; // debug.x1e_board_gdsc_mode
static volatile uint64_t gX1EBoardGdscSleepCnt = 0ULL;
static x1e_board_pwr::GdscSleepState gX1EBoardGdscLast = {};

static uint32_t x1eGccRd32(void *ctx, uint32_t off)
{
    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(ctx);
    uint32_t v = base[off / 4u];
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static void x1eGccWr32(void *ctx, uint32_t off, uint32_t val)
{
    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(ctx);
    base[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void x1eGccDelayUs(void *, uint32_t us) { IODelay(us); }

// R4.0/R4.1: DISPCC 睡眠门控开关与全芯片睡中 GDSC/时钟快照（debug.x1e_dispcc_sleep_mode：1=MDSS_GDSC HW_CTRL，2=再关 MDP/AHB CBCR）
static volatile uint32_t gX1EDispccSleepMode = 0u;
static bool gX1EDispccSavedValid = false;
static uint32_t gX1EDispccSavedGdsc = 0u;
static uint32_t gX1EDispccSavedMdp = 0u;
static uint32_t gX1EDispccSavedAhb = 0u;

struct X1ECxsdSleepSnap {
    bool valid;
    uint32_t gccPcieMask; // bit0..8: p3,p3p,p4,p4p,p5,p5p,p6a,p6b,p6p
    uint32_t gpuGx, gpuCx, gpuAhb, gpuGmu, gpuSmmu;
    uint32_t dispGdsc, dispInt2, dispMdp, dispAhb, dispNgAhb;
};
static X1ECxsdSleepSnap gX1ECxsdSnap = {};

static void x1eCaptureCxsdSnap(X1ECxsdSleepSnap &out, const void *gccBaseOpt)
{
    memset(&out, 0, sizeof(out));
    auto probeGcc = [&](volatile uint32_t *gb) {
        static constexpr uint32_t kPcieOffs[9] = {
            0x58004u, 0x3E000u, 0x6B004u, 0x6C000u, 0x2F004u, 0x30000u, 0x31004u, 0x8D004u, 0x8E000u
        };
        uint32_t m = 0u;
        for (uint32_t i = 0u; i < 9u; ++i) {
            uint32_t cfg = gb[(kPcieOffs[i] + 4u) / 4u];
            if ((cfg & (1u << 16)) != 0u)
                m |= (1u << i);
        }
        out.gccPcieMask = m;
    };
    if (gccBaseOpt) {
        probeGcc(reinterpret_cast<volatile uint32_t *>(const_cast<void *>(gccBaseOpt)));
    } else if (IODeviceMemory *gm = IODeviceMemory::withRange(x1e_board_pwr::kGccPhysBase, x1e_board_pwr::kGccPhysSize)) {
        if (IOMemoryMap *gmm = gm->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            probeGcc(reinterpret_cast<volatile uint32_t *>(gmm->getVirtualAddress()));
            gmm->release();
        }
        gm->release();
    }
    if (IODeviceMemory *um = IODeviceMemory::withRange(0x03D90000ULL, 0xA000ULL)) {
        if (IOMemoryMap *umm = um->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *u = reinterpret_cast<volatile uint32_t *>(umm->getVirtualAddress());
            out.gpuGx   = u[0x905Cu / 4u];
            out.gpuCx   = u[0x9108u / 4u];
            out.gpuAhb  = u[0x911Cu / 4u];
            out.gpuGmu  = u[0x913Cu / 4u];
            out.gpuSmmu = u[0x7000u / 4u];
            umm->release();
        }
        um->release();
    }
    if (IODeviceMemory *dm = IODeviceMemory::withRange(0x0AF00000ULL, 0x10000ULL)) {
        if (IOMemoryMap *dmm = dm->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(dmm->getVirtualAddress());
            out.dispGdsc  = d[0x9000u / 4u];
            out.dispInt2  = d[0xB000u / 4u];
            out.dispMdp   = d[0x800Cu / 4u];
            out.dispAhb   = d[0x80A8u / 4u];
            out.dispNgAhb = d[0xC004u / 4u];
            dmm->release();
        }
        dm->release();
    }
    out.valid = true;
}

static void x1eDispccEnterSleep()
{
    const uint32_t mode = __atomic_load_n(&gX1EDispccSleepMode, __ATOMIC_ACQUIRE);
    if (mode == 0u || gX1EDispccSavedValid)
        return;
    IODeviceMemory *dm = IODeviceMemory::withRange(0x0AF00000ULL, 0x10000ULL);
    if (!dm) return;
    IOMemoryMap *dmm = dm->map(kIOMapAnywhere | kIOMapInhibitCache);
    dm->release();
    if (!dmm) return;
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(dmm->getVirtualAddress());
    gX1EDispccSavedGdsc = d[0x9000u / 4u];
    gX1EDispccSavedMdp  = d[0x800Cu / 4u];
    gX1EDispccSavedAhb  = d[0x80A8u / 4u];
    if (mode >= 2u) {
        if ((gX1EDispccSavedMdp & 1u) != 0u) d[0x800Cu / 4u] = gX1EDispccSavedMdp & ~1u;
        if ((gX1EDispccSavedAhb & 1u) != 0u) d[0x80A8u / 4u] = gX1EDispccSavedAhb & ~1u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // 置 MDSS_GDSC HW_CTRL (bit 1)，保留 RETAIN_FF，允许硬件随 MMCX/CX 塌陷
    d[0x9000u / 4u] = gX1EDispccSavedGdsc | (1u << 1);
    __asm__ volatile("dsb sy" ::: "memory");
    gX1EDispccSavedValid = true;
    dmm->release();
    IOLog("[x1e-dispcc] PreSleep(mode=%u) gdsc=%#x mdp=%#x ahb=%#x\n",
          mode, gX1EDispccSavedGdsc, gX1EDispccSavedMdp, gX1EDispccSavedAhb);
}

static void x1eDispccExitSleep()
{
    if (!gX1EDispccSavedValid)
        return;
    IODeviceMemory *dm = IODeviceMemory::withRange(0x0AF00000ULL, 0x10000ULL);
    if (!dm) return;
    IOMemoryMap *dmm = dm->map(kIOMapAnywhere | kIOMapInhibitCache);
    dm->release();
    if (!dmm) return;
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(dmm->getVirtualAddress());
    d[0x9000u / 4u] = gX1EDispccSavedGdsc;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t t = 0u; t < 200u; ++t) {
        if ((d[0x9000u / 4u] & (1u << 31)) != 0u) break;
        IODelay(10);
    }
    if ((gX1EDispccSavedAhb & 1u) != 0u) d[0x80A8u / 4u] = gX1EDispccSavedAhb | 1u;
    if ((gX1EDispccSavedMdp & 1u) != 0u) d[0x800Cu / 4u] = gX1EDispccSavedMdp | 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t t = 0u; t < 200u; ++t) {
        if ((d[0x800Cu / 4u] & (1u << 31)) == 0u) break;
        IODelay(5);
    }
    gX1EDispccSavedValid = false;
    dmm->release();
    IOLog("[x1e-dispcc] PostWake restored gdsc=%#x\n", gX1EDispccSavedGdsc);
}

static int x1eDispccSleepModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EDispccSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gX1EDispccSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("[x1e-dispcc] debug.x1e_dispcc_sleep_mode -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dispcc_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eDispccSleepModeSysctl, "I",
                  "X1E R4.0: DISPCC sleep gate (0=off, 1=MDSS_GDSC HW_CTRL, 2=+gate MDP/AHB CBCR)");

static bool gX1EUsb4Enabled = false; // boot-arg x1e-usb4

// A Type-C port drives a display: its combo PHY and the display clocks stay on.
static bool x1eDpInUse()
{
    const auto *dp = __atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE);
    return dp && (dp->pipeActive || dp->route.saved || dp->retimerSaved);
}

static void x1eBoardGdscEnterSleep(bool dpInUse)
{
    memset(&gX1EBoardGdscLast, 0, sizeof(gX1EBoardGdscLast));
    gX1ECxsdSnap.valid = false;
    const uint32_t mode = __atomic_load_n(&gX1EBoardGdscMode, __ATOMIC_ACQUIRE);
    if (mode == 0u && __atomic_load_n(&gX1EDispccSleepMode, __ATOMIC_ACQUIRE) == 0u)
        return;
    IODeviceMemory *mem = IODeviceMemory::withRange(x1e_board_pwr::kGccPhysBase, x1e_board_pwr::kGccPhysSize);
    if (!mem) return;
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return;
    void *base = reinterpret_cast<void *>(map->getVirtualAddress());
    x1e_board_pwr::MmioBus gcc = { base, x1eGccRd32, x1eGccWr32, x1eGccDelayUs };
    const uint32_t skip = x1e_board_pwr::gdscSkipMask(gX1EUsb4Enabled);
    x1e_board_pwr::gdscEnterSleep(gcc, mode, skip, gX1EBoardGdscLast);
    if (!dpInUse)
        x1eDispccEnterSleep();
    x1eCaptureCxsdSnap(gX1ECxsdSnap, base);
    map->release();
    __atomic_add_fetch(&gX1EBoardGdscSleepCnt, 1ULL, __ATOMIC_RELAXED);
    IOLog("[x1e-gdsc] PreSleep(mode=%u) active_before=%#x kept=%#x collapsed=%#x already_off=%#x to=%#x pcie=%#x\n",
          mode, gX1EBoardGdscLast.activeMaskBefore, skip, gX1EBoardGdscLast.collapsedMask,
          gX1EBoardGdscLast.alreadyOffMask, gX1EBoardGdscLast.timeoutMask, gX1ECxsdSnap.gccPcieMask);
}

static void x1eBoardGdscExitSleep()
{
    x1eDispccExitSleep();
    if (gX1EBoardGdscLast.collapsedMask == 0u)
        return;
    IODeviceMemory *mem = IODeviceMemory::withRange(x1e_board_pwr::kGccPhysBase, x1e_board_pwr::kGccPhysSize);
    if (!mem) return;
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return;
    void *base = reinterpret_cast<void *>(map->getVirtualAddress());
    x1e_board_pwr::MmioBus gcc = { base, x1eGccRd32, x1eGccWr32, x1eGccDelayUs };
    x1e_board_pwr::gdscExitSleep(gcc, gX1EBoardGdscLast);
    map->release();
    IOLog("[x1e-gdsc] PostWake restored=%#x to=%#x\n",
          gX1EBoardGdscLast.restoredMask, gX1EBoardGdscLast.timeoutMask);
}

// The last thing before the cores stop and the first after they are back (IOPlatformSleepAction, IOPlatformWakeAction). Every
// driver is suspended in between, so nothing uses the controllers, clocks and power domains that go down here.
static void x1ePlatformSleepAction(bool sleep)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (sleep) {
        const bool dpInUse = x1eDpInUse();
        if (auto usbFn = shared ? __atomic_load_n(&shared->usbPreSleepFn, __ATOMIC_ACQUIRE) : nullptr) {
            __atomic_store_n(&shared->usbPhyDrivesDisplay, dpInUse, __ATOMIC_RELEASE);
            usbFn();
        }
        x1eBoardGdscEnterSleep(dpInUse);
    } else {
        x1eBoardGdscExitSleep();
        if (auto usbFn = shared ? __atomic_load_n(&shared->usbPostWakeFn, __ATOMIC_ACQUIRE) : nullptr)
            usbFn();
    }
}

static int x1eBoardGdscModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EBoardGdscMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gX1EBoardGdscMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("[x1e-gdsc] debug.x1e_board_gdsc_mode -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_board_gdsc_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eBoardGdscModeSysctl, "I",
                  "X1E Campaign B1: GCC GDSC sleep gate (0=off, 1=UFS+USB4, 2=+Tunnel)");

static int x1eBoardGdscStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    uint32_t liveMask = 0u;
    if (IODeviceMemory *mem = IODeviceMemory::withRange(x1e_board_pwr::kGccPhysBase, x1e_board_pwr::kGccPhysSize)) {
        if (IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            void *base = reinterpret_cast<void *>(map->getVirtualAddress());
            x1e_board_pwr::MmioBus gcc = { base, x1eGccRd32, x1eGccWr32, x1eGccDelayUs };
            liveMask = x1e_board_pwr::gdscProbeActiveMask(gcc);
            map->release();
        }
        mem->release();
    }
    char buf[512] = {};
    int p = snprintf(buf, sizeof(buf),
                     "mode=%u sleeps=%llu live=%#x last(before=%#x coll=%#x rest=%#x to=%#x) on:",
                     __atomic_load_n(&gX1EBoardGdscMode, __ATOMIC_ACQUIRE),
                     static_cast<unsigned long long>(__atomic_load_n(&gX1EBoardGdscSleepCnt, __ATOMIC_RELAXED)),
                     liveMask, gX1EBoardGdscLast.activeMaskBefore, gX1EBoardGdscLast.collapsedMask,
                     gX1EBoardGdscLast.restoredMask, gX1EBoardGdscLast.timeoutMask);
    if (p < 0) p = 0;
    for (uint32_t i = 0u; i < x1e_board_pwr::kX1EGdscCount && static_cast<size_t>(p) + 24u < sizeof(buf); ++i) {
        if (liveMask & (1u << i)) {
            int n = snprintf(buf + p, sizeof(buf) - static_cast<size_t>(p), " %s", x1e_board_pwr::kX1EGdscs[i].name);
            if (n > 0) p += n;
        }
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_board_gdsc_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eBoardGdscStatsSysctl, "A",
                  "X1E Campaign B1: GCC 18-GDSC live power status and sleep gating telemetry");

static int x1eEdpD3ModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EEdpD3Mode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 3) return EINVAL;
    if (val == 3) {
        (void)x1eEdpRunSelfTest();
        __atomic_store_n(&gX1EEdpD3Mode, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&gX1EEdpD3Mode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    gX1EEdpD3Enable = (val >= 2) ? 1u : 0u;
    IOLog("XnuDisplay: debug.x1e_edp_d3_mode -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_d3_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpD3ModeSysctl, "I",
                  "X1E Campaign B3: eDP D3+Retrain (0=off, 1=probe, 2=sleep D3+retrain, 3=awake self-test)");

static int x1eEdpD3StatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    x1e_edp_link::EdpSnapshot live = {};
    uint8_t ls[6] = {};
    if (!gX1EEdpAuxLock) gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock) IOLockLock(gX1EEdpAuxLock);
    IOMemoryMap *dpMap = nullptr, *phyMap = nullptr;
    X1EEdpHwCtx ctx = {};
    if (x1eEdpMapPair(&dpMap, &phyMap, ctx)) {
        x1e_edp_link::EdpOps ops = {
            &ctx, x1eEdpDpRd32, x1eEdpDpWr32, x1eEdpPhyRd32, x1eEdpPhyWr32,
            x1eEdpDpcdRd, x1eEdpDpcdWr, x1eEdpDelayUsCtx
        };
        (void)x1e_edp_link::captureSnapshot(ops, live);
        (void)x1eEdpDpcdRd(&ctx, 0x202u, ls, 6u);
        if (phyMap) phyMap->release();
        if (dpMap) dpMap->release();
    }
    if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);

    char buf[384] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u d3=%llu ok=%llu fail=%llu live(ok=%d bw=%#x/%uM x%u cap=%02x.%02x.%02x.%02x ml=%#x st=%#x cfg=%#x ls=%02x.%02x.%02x tx0=%#x/%#x/%#x) last(rc=%d stg=%u cr=%u eq=%u tps=%u rdy=%#x)",
             __atomic_load_n(&gX1EEdpD3Mode, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpD3Count, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpRetrainOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpRetrainFail, __ATOMIC_RELAXED)),
             live.valid ? 1 : 0, live.bwCode, live.mbps, live.lanes,
             live.caps[0], live.caps[1], live.caps[2], live.caps[3],
             live.origMainlinkCtrl, live.origStateCtrl, live.origConfigCtrl,
             ls[0], ls[1], ls[2], live.origTx0Drv, live.origTx0Emp, live.origTx0Ldo,
             gX1EEdpLastRep.rc, gX1EEdpLastRep.stage, gX1EEdpLastRep.crLoops,
             gX1EEdpLastRep.eqLoops, gX1EEdpLastRep.tpsUsed, gX1EEdpLastRep.mainlinkReady);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_d3_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpD3StatsSysctl, "A",
                  "X1E Campaign B3: 3K OLED eDP D3 & Link Retrain live probe and telemetry");

static int x1eAlsInjectSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    int val = -1;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (!gX1EAlsDev || val < 0) return EINVAL;
    const uint32_t luxCentis = static_cast<uint32_t>(val) * 100u;
    IOReturn kr = gX1EAlsDev->deliverSample(luxCentis, 6500u, 3127u, 3290u, 2u);
    IOLog("[x1e-als] diag inject lux=%d kr=0x%x\n", val, (unsigned)kr);
    return (kr == kIOReturnSuccess) ? 0 : EIO;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_als_inject, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eAlsInjectSysctl, "I",
            "X1E 5.16: Diagnostic single-sample ALS lux injection (verifies CoreBrightness OLED curve)");

static void x1eFrpcPumpGlinkCb(void *)
{
    x1eBattPollStepLocked();
}

static thread_call_t gX1EAlsFastRpcCall = nullptr;

static void x1eAlsFastRpcStart(thread_call_param_t, thread_call_param_t)
{
    if (!gX1EBattRunning || !gX1EBattLock || !x1e_frpc::gFrpc.autoStartEnabled) return;
    const X1EPlatformShared *shared = x1ePlatformShared();
    bool found = false;
    if (shared && __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE)) {
        // Nothing is started across system sleep.
    } else if (x1e_frpc::gFrpc.sessionHeld) {
        // Only a restart of the DSP helps, and that clears the flag.
    } else if (x1e_frpc::gFrpc.threadStarted && !x1e_frpc::gFrpc.running) {
        IOLog("[x1e-als] FastRPC listener is still exiting; retrying\n");
    } else {
        const int rc = x1e_frpc::startListener(&gX1EGlink, gX1EBattLock, x1eFrpcPumpGlinkCb, nullptr);
        if (rc != 0 || !x1e_frpc::gFrpc.running) {
            IOLog("[x1e-als] FastRPC start rc=%d; retrying\n", rc);
        } else if (x1e_frpc::gFrpc.stage >= 4 && IOLockTryLock(gX1EBattLock)) {
            // The sensors register one after another once their registry is read, so the first lookup may find none.
            found = x1e_sns::lightSensorFound(&gX1ESnsState);
            if (!found && gX1ESnsState.probes < x1e_sns::kMaxProbes)
                (void)x1e_sns::runProbe(&gX1EQrtrState, &gX1ESnsState);
            IOLockUnlock(gX1EBattLock);
        }
    }
    if (gX1EAlsFastRpcCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(found || x1e_frpc::gFrpc.sessionHeld ? 30000 : 5000, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1EAlsFastRpcCall, dl);
    }
}

static int x1eFastRpcStartSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
    int val = x1e_frpc::gFrpc.running ? 1 : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val == 0) {
        x1e_frpc::gFrpc.autoStartEnabled = false;
        if (gX1EAlsFastRpcCall) thread_call_cancel(gX1EAlsFastRpcCall);
        x1e_frpc::stopListener();
        return 0;
    }
    if (val != 1) return EINVAL;
    x1e_frpc::gFrpc.autoStartEnabled = true;
    x1e_frpc::gFrpc.sessionHeld = false;
    if (!gX1EBattRunning) return ENODEV;
    int rc = x1e_frpc::startListener(&gX1EGlink, gX1EBattLock, x1eFrpcPumpGlinkCb, nullptr);
    if (rc == 0 && gX1EAlsFastRpcCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1EAlsFastRpcCall, dl);
    }
    return rc == 0 ? 0 : EIO;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_fastrpc_start, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eFastRpcStartSysctl, "I",
            "X1E 5.21: Start/stop ADSP FastRPC SMQ v2 apps_std reverse file service for sensor_pd (1=start, 0=stop)");

static int x1eFastRpcStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[512];
    const size_t n = x1e_frpc::formatStatus(out, sizeof(out));
    if (gX1EDisplay) gX1EDisplay->setProperty("X1EFastRpc", out);
    return SYSCTL_OUT(req, out, n + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_fastrpc_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eFastRpcStatusSysctl, "A",
            "X1E 5.21: ADSP FastRPC SMQ v2 + apps_std reverse file service status");

static int x1eVtpvStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[256];
    x1e_vtpv::formatStatus(out, sizeof(out));
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vtpv_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eVtpvStatusSysctl, "A",
            "X1E VideoToolbox paravirtualization bridge status");

static int x1eVtpvEnableSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&x1e_vtpv::gState.enabled, __ATOMIC_ACQUIRE) ? 1 : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        __atomic_store_n(&x1e_vtpv::gState.enabled, val ? 1u : 0u, __ATOMIC_RELEASE);
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vtpv_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eVtpvEnableSysctl, "I",
            "X1E VideoToolbox paravirtualization bridge enable (1=on, 0=fallback empty)");

static int x1eVtpvArmIoCompatSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&x1e_vtpv::gState.armIoCompat, __ATOMIC_ACQUIRE) ? 1 : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        x1e_vtpv::setArmIoParavirtCompat(val != 0);
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vtpv_armio_compat, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eVtpvArmIoCompatSysctl, "I",
            "X1E VideoToolbox /arm-io compatible=arm-io,vmapple toggle (1=on, 0=off)");

static int x1eVpuStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[320];
    x1e_vpu33::formatStatus(out, sizeof(out));
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vpu_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eVpuStatusSysctl, "A",
            "X1E 5.32: Qualcomm Iris VPU33 hardware encoder status");

static int x1eVpuCtrlSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = x1e_vpu33::currentStage();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        (void)x1e_vpu33::handleSysctlCtrl(val);
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vpu_ctrl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eVpuCtrlSysctl, "I",
            "X1E 5.39: VPU33 control (0=close sessions, 1=RO probe, 2=boot+SYS_INIT, 3=HEVC selftest, 4=AVC selftest, 20-22=dec selftest, 98=power-off)");

static int x1eVideoIdleSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&x1e_vpu33::gVideoIdleMs, __ATOMIC_RELAXED));
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 600000) return EINVAL;
    __atomic_store_n(&x1e_vpu33::gVideoIdleMs, static_cast<uint32_t>(value), __ATOMIC_RELAXED);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_video_idle_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eVideoIdleSysctl, "I",
            "VPU33 power-off delay after the last session (0=never)");

static int x1eVpuSleepModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = static_cast<int>(x1e_vpu33::getSleepMode());
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    x1e_vpu33::setSleepMode(static_cast<uint32_t>(val));
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vpu_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eVpuSleepModeSysctl, "I",
                  "X1E: VPU33 sleep power-off mode (0=off, 1=power off on sleep, open sessions go on after it)");

static int x1eVpuSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[400] = {};
    x1e_vpu33::formatSleepStats(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_vpu_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eVpuSleepStatsSysctl, "A",
                  "X1E: VPU33 sleep power-off telemetry");

static int x1eAdspPwrLmtsModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EPwrLmtsMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    __atomic_store_n(&gX1EPwrLmtsMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_pwr_lmts_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAdspPwrLmtsModeSysctl, "I",
                  "X1E: ADSP power-limits Modern Standby GLINK notify (0=off, 1=on)");

static int x1eAdspPwrLmtsStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[192] = {};
    snprintf(buf, sizeof(buf), "mode=%u up=%d rx=%u sleep_ok=%llu wake_ok=%llu fail=%llu",
             __atomic_load_n(&gX1EPwrLmtsMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EPwrLmtsUp, __ATOMIC_ACQUIRE) ? 1 : 0,
             __atomic_load_n(&gX1EPwrLmtsRxCount, __ATOMIC_RELAXED),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EPwrLmtsSleepOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EPwrLmtsWakeOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EPwrLmtsFail, __ATOMIC_RELAXED)));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_pwr_lmts_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAdspPwrLmtsStatsSysctl, "A",
                  "X1E: ADSP power-limits Modern Standby GLINK telemetry");

static int x1eEcSleepModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EEcSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    __atomic_store_n(&gX1EEcSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ec_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEcSleepModeSysctl, "I",
                  "X1E: Lenovo Yoga Slim 7x IT8987 EC reg 0x23 Modern Standby notify (0=off, 1=on)");

static int x1eEcSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[160] = {};
    snprintf(buf, sizeof(buf), "mode=%u sleep_ok=%llu wake_ok=%llu fail=%llu last_rc=%d",
             __atomic_load_n(&gX1EEcSleepMode, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEcSleepOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEcWakeOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEcSleepFail, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EEcLastRc, __ATOMIC_ACQUIRE));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ec_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEcSleepStatsSysctl, "A",
                  "X1E: IT8987 EC Modern Standby notify telemetry");

// ============================================================================
// R2: AOSS QMP CXSD-only 控制开关 (防 AOSD 61 分钟 PSHOLD 硬重启)
// ============================================================================
static IOLock *gX1EAossQmpLock = nullptr;
static IOMemoryMap *gX1EAossRamMap = nullptr;
static IOMemoryMap *gX1EAossIpccMap = nullptr;
static volatile uint32_t *gX1EAossRamVa = nullptr;
static volatile uint32_t *gX1EAossIpccVa = nullptr;
static volatile uint32_t gX1EAossCxsdOnly = 0u;
static volatile uint32_t gX1EAossApplied = 0u;
static volatile uint64_t gX1EAossSendOk = 0ULL;
static volatile uint64_t gX1EAossSendFail = 0ULL;
static volatile int32_t  gX1EAossLastState = 0;
static volatile int32_t  gX1EAossLastRc = 0;

static void x1eAossKickAop(void *)
{
    if (gX1EAossIpccVa) {
        /* IPCC client=0 (AOP), signal=0 (QMP), 偏移 0x000C = IPCC_SEND_ID */
        gX1EAossIpccVa[0x000Cu / 4u] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static bool x1eAossEnsureMappedLocked()
{
    if (gX1EAossRamVa && gX1EAossIpccVa)
        return true;
    if (!gX1EAossRamVa) {
        if (IODeviceMemory *m = IODeviceMemory::withRange(0x0C300000ULL, 0x00000400u)) {
            gX1EAossRamMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (gX1EAossRamMap)
                gX1EAossRamVa = reinterpret_cast<volatile uint32_t *>(gX1EAossRamMap->getVirtualAddress());
        }
    }
    if (!gX1EAossIpccVa) {
        if (IODeviceMemory *m = IODeviceMemory::withRange(0x00408000ULL, 0x00010000u)) {
            gX1EAossIpccMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (gX1EAossIpccMap)
                gX1EAossIpccVa = reinterpret_cast<volatile uint32_t *>(gX1EAossIpccMap->getVirtualAddress());
        }
    }
    return gX1EAossRamVa != nullptr && gX1EAossIpccVa != nullptr;
}

static int x1eAossSetCxsdOnly(bool disableAosd)
{
    if (!gX1EAossQmpLock)
        return ENODEV;
    IOLockLock(gX1EAossQmpLock);
    if (!x1eAossEnsureMappedLocked()) {
        __atomic_add_fetch(&gX1EAossSendFail, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&gX1EAossLastRc, -ENODEV, __ATOMIC_RELEASE);
        IOLockUnlock(gX1EAossQmpLock);
        return ENODEV;
    }
    QcomQmp qmp{};
    qcom_qmp_init(&qmp, gX1EAossRamVa, 0x00000400u, x1eAossKickAop, nullptr);
    for (unsigned t = 0u; t < 200u && qcom_qmp_step(&qmp) > 0 && qmp.state != QcomQmpOpen; ++t)
        IOSleep(5);
    int rc = ETIMEDOUT;
    if (qmp.state == QcomQmpOpen) {
        const char *msg = disableAosd
            ? "{class: aoss_slp, res: sleep, val: disable}"
            : "{class: aoss_slp, res: sleep, val: enable}";
        const int sr = qcom_qmp_send(&qmp, msg);
        if (sr == QcomQmpSending) {
            for (unsigned t = 0u; t < 200u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t)
                IOSleep(5);
            if (qmp.state == QcomQmpOpen) {
                rc = 0;
            } else {
                qcom_qmp_abandon(&qmp);
                rc = ETIMEDOUT;
            }
        } else {
            rc = EBUSY;
        }
    }
    __atomic_store_n(&gX1EAossLastState, static_cast<int32_t>(qmp.state), __ATOMIC_RELEASE);
    __atomic_store_n(&gX1EAossLastRc, -rc, __ATOMIC_RELEASE);
    if (rc == 0) {
        __atomic_store_n(&gX1EAossApplied, disableAosd ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gX1EAossSendOk, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-aoss] QMP aoss_slp=%s ok\n", disableAosd ? "disable (CXSD-only)" : "enable (AOSD)");
    } else {
        __atomic_add_fetch(&gX1EAossSendFail, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-aoss] QMP aoss_slp=%s failed rc=%d state=%d\n",
              disableAosd ? "disable" : "enable", rc, qmp.state);
    }
    IOLockUnlock(gX1EAossQmpLock);
    return rc;
}

static int x1eAossCxsdOnlySysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EAossCxsdOnly, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    __atomic_store_n(&gX1EAossCxsdOnly, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return x1eAossSetCxsdOnly(val != 0);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_aoss_cxsd_only,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAossCxsdOnlySysctl, "I",
                  "X1E R2: Disable AOSS AOSD via QMP so system sleep stops at CXSD (0=AOSD allowed, 1=CXSD-only)");

static int x1eAossQmpStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[192] = {};
    snprintf(buf, sizeof(buf), "cxsd_only=%u applied=%u ok=%llu fail=%llu last_state=%d last_rc=%d",
             __atomic_load_n(&gX1EAossCxsdOnly, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAossApplied, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EAossSendOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EAossSendFail, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EAossLastState, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAossLastRc, __ATOMIC_ACQUIRE));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_aoss_qmp_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAossQmpStatsSysctl, "A",
                  "X1E R2: AOSS QMP CXSD-only telemetry");

// ============================================================================
// R3-1: 三星 OLED VREG_EDP_3P3 (TLMM GPIO 70) 睡眠断电 sysctl
// ============================================================================
static int x1eEdpPwrSleepSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EEdpPwrSleep, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gX1EEdpPwrSleep, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("XnuDisplay: debug.x1e_edp_pwr_sleep -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_pwr_sleep,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpPwrSleepSysctl, "I",
                  "X1E R3.1: Samsung OLED sleep power gate (0=off, 1=EL_ON3+GPIO70, 2=EL_ON3_only)");

static int x1eEdpPwrStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    uint32_t cfg = 0u, io = 0u;
    const bool gok = x1eEdpReadGpio70(&cfg, &io);
    X1EElOn3Info el{};
    const bool elOk = x1eEdpProbeElOn3(el);
    uint8_t d720[8] = {};
    uint8_t d10a = 0u;
    bool d720Ok = false, d10aOk = false;
    if (__atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE) == 0u) {
        if (!gX1EEdpAuxLock) gX1EEdpAuxLock = IOLockAlloc();
        if (gX1EEdpAuxLock) IOLockLock(gX1EEdpAuxLock);
        if (IODeviceMemory *m = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize)) {
            if (IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache)) {
                volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
                if (x1e_edp_aux::dpcdRead(base, 0x0720u, d720, 8u, x1eAuxDelayUs).rc == 0)
                    d720Ok = true;
                if (x1e_edp_aux::dpcdRead(base, 0x010Au, &d10a, 1u, x1eAuxDelayUs).rc == 0)
                    d10aOk = true;
                mm->release();
            }
            m->release();
        }
        if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);
    }
    char buf[448] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u is_off=%u/%u gpio70(ok=%d cfg=%#x io=%#x) el_on3(ok=%d apid=%d own=%u t=%#x/%#x m=%#x src=%#x en=%#x) dpcd10a(ok=%d %#x) dpcd720(ok=%d %02x.%02x.%02x.%02x.%02x) g70(%llu/%llu fail=%llu rdy=%ums rc=%d) el(%llu/%llu fail=%llu rc=%d)",
             __atomic_load_n(&gX1EEdpPwrSleep, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EEdpElOn3IsOff, __ATOMIC_ACQUIRE),
             gok ? 1 : 0, cfg, io,
             elOk ? 1 : 0, el.apid, el.owner, el.type, el.subtype, el.mode, el.digOutSrc, el.enCtl,
             d10aOk ? 1 : 0, d10a,
             d720Ok ? 1 : 0, d720[0], d720[1], d720[2], d720[3], d720[4],
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpPwrOffOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpPwrOnOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpPwrFail, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EEdpPwrLastReadyMs, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EEdpPwrLastRc, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpElOn3OffOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpElOn3OnOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EEdpElOn3Fail, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EEdpElOn3LastRc, __ATOMIC_ACQUIRE));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_pwr_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpPwrStatsSysctl, "A",
                  "X1E R3-1: OLED VREG_EDP_3P3 (GPIO 70) power gating live probe and telemetry");

// R3.2/R3.4: 纯只读 eDP 全量寄存器 (0x400..0x760) + EL_ON3 SPMI + HPD + INTF_5 + 扩展 DPCD 全段快照
static int x1eEdpDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    // Allocated per read: the KC packs every self-built __DATA into gaps between Apple's, and 8 KiB of static buffer does not fit
    constexpr size_t kDiagBytes = 8192u;
    char *const diag = static_cast<char *>(IOMalloc(kDiagBytes));
    if (!diag) return ENOMEM;
    if (!gX1EEdpAuxLock) gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock) IOLockLock(gX1EEdpAuxLock);

    diag[0] = '\0';
    size_t pos = 0u;
    auto append = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (pos + 2u >= kDiagBytes) return;
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(diag + pos, kDiagBytes - pos, fmt, ap);
        va_end(ap);
        if (n > 0) {
            pos += (static_cast<size_t>(n) < kDiagBytes - pos) ? static_cast<size_t>(n) : (kDiagBytes - pos - 1u);
        }
    };

    // 1. DPU INTF_5 实时帧计数与使能
    if (IODeviceMemory *mDpu = IODeviceMemory::withRange(0x0AE01000ULL + x1e_dpu::kDpuIntf5Off, 0x1000ULL)) {
        if (IOMemoryMap *mm = mDpu->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *intf = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
            append("intf5: en=%#x fc=%u lc=%#x\n",
                   intf[0x00u / 4u], intf[0xACu / 4u], intf[0xB0u / 4u]);
            mm->release();
        }
        mDpu->release();
    }

    // 1b. EL_ON3 (PMC8380 gpio4) 完整 SPMI 寄存器含 RT_STS (0x10)
    X1EElOn3Info elInfo{};
    if (x1eEdpProbeElOn3(elInfo)) {
        uint8_t rt = 0u, vin = 0u, pull = 0u, inCtl = 0u, outCtl = 0u;
        (void)x1eEdpSpmiReadReg(elInfo.apid, 0x10u, &rt);
        (void)x1eEdpSpmiReadReg(elInfo.apid, 0x41u, &vin);
        (void)x1eEdpSpmiReadReg(elInfo.apid, 0x42u, &pull);
        (void)x1eEdpSpmiReadReg(elInfo.apid, 0x43u, &inCtl);
        (void)x1eEdpSpmiReadReg(elInfo.apid, 0x45u, &outCtl);
        append("el_spmi: apid=%d rt=%#x m=%#x vin=%#x pull=%#x in=%#x src=%#x out=%#x en=%#x\n",
               elInfo.apid, rt, elInfo.mode, vin, pull, inCtl, elInfo.digOutSrc, outCtl, elInfo.enCtl);
    }

    // 2. eDP 控制器 0x0AEA0000 寄存器 (含 0x400..0x760 全部非零值与扩展 DPCD)
    if (IODeviceMemory *m = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize)) {
        if (IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress());
            auto rd = [&](uint32_t off) -> uint32_t { return x1e_edp_aux::rd32(base, off); };
            append("ahb: ver=%#x r10=%#x r1c=%#x intr=%#x intr2=%#x\n",
                   rd(0x00u), rd(0x10u), rd(0x1Cu), rd(0x20u), rd(0x24u));
            append("hpd: ctrl=%#x ist=%#x imsk=%#x ref=%#x ev0=%#x ev1=%#x auxc=%#x auxs=%#x\n",
                   rd(0x200u), rd(0x204u), rd(0x20Cu), rd(0x210u), rd(0x214u), rd(0x218u), rd(0x230u), rd(0x24Cu));
            append("lnk: ml=%#x st=%#x cfg=%#x mv=%#x nv=%#x tot=%#x sta=%#x act=%#x map=%#x rdy=%#x tu=%#x\n",
                   rd(0x400u), rd(0x404u), rd(0x408u), rd(0x410u), rd(0x414u),
                   rd(0x41Cu), rd(0x420u), rd(0x42Cu), rd(0x438u), rd(0x440u), rd(0x484u));
            append("lnk_nz:");
            for (uint32_t off = 0x400u; off <= 0x760u; off += 4u) {
                const uint32_t v = rd(off);
                if (v != 0u) append(" %x=%x", off, v);
            }
            append("\n");
            if (__atomic_load_n(&gX1EEdpPwrIsOff, __ATOMIC_ACQUIRE) == 0u) {
                static constexpr struct { const char *tag; uint32_t base; uint32_t len; } kRanges[] = {
                    { "000", 0x0000u, 0x80u },
                    { "100", 0x0100u, 0x100u },
                    { "200", 0x0200u, 0x20u },
                    { "300", 0x0300u, 0x200u },
                    { "600", 0x0600u, 0x10u },
                    { "700", 0x0700u, 0x100u },
                };
                for (size_t ri = 0u; ri < sizeof(kRanges) / sizeof(kRanges[0]); ++ri) {
                    append("dpcd_%s:", kRanges[ri].tag);
                    bool anyNz = false;
                    for (uint32_t off = 0u; off < kRanges[ri].len; off += 16u) {
                        uint8_t tmp[16] = {};
                        auto r = x1e_edp_aux::dpcdRead(base, kRanges[ri].base + off, tmp, 16u, x1eAuxDelayUs);
                        if (r.rc != 0) {
                            append(" [%#x:err=%d]", kRanges[ri].base + off, r.rc);
                            continue;
                        }
                        for (uint32_t j = 0u; j < 16u; ++j) {
                            if (tmp[j] != 0u) {
                                append(" %x=%02x", kRanges[ri].base + off + j, tmp[j]);
                                anyNz = true;
                            }
                        }
                    }
                    if (!anyNz) append(" (all0)");
                    append("\n");
                }
            }
            mm->release();
        }
        m->release();
    }
    const int ret = SYSCTL_OUT(req, diag, pos + 1u);
    if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);
    IOFree(diag, kDiagBytes);
    return ret;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_diag,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpDiagSysctl, "A",
                  "X1E R3.4: Read-only full eDP link/SDP/HPD/EL_ON3/INTF_5 and extended DPCD dump");

// R3.3/R3.4: 可调修复位掩码（默认 0x1F：0x1=160ms+preStop, 0x2=HPD ACK, 0x4=DPCD 0x300, 0x8=DPCD 0x720=1, 0x10=UPDATE_SDP）
static int x1eEdpPwrFlagsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EEdpPwrFlags, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 0xFF) return EINVAL;
    __atomic_store_n(&gX1EEdpPwrFlags, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("XnuDisplay: debug.x1e_edp_pwr_flags -> %#x\n", static_cast<unsigned>(val));
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_pwr_flags,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpPwrFlagsSysctl, "I",
                  "X1E R3.4: Samsung OLED cold-power fix flags (0x1=seq160ms 0x2=hpdAck 0x4=dpcd300 0x8=dpcd720En 0x10=updateSdp)");

// R3.3/R3.4: 在线无合盖实验触发器（1=HPD ACK, 2=DPCD 0x300, 3=DPCD 0x720, 4=冷断电全周期, 5=EL_ON3脉冲, 6=UPDATE_SDP, 7=仅D3+Retrain不断电, 8=Linux严格顺序冷周期, 9=清除VSC_SDP位, 10=仅重跑Retrain+UPDATE_SDP）
static int x1eEdpPwrKickSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr || val == 0) return err;
    if (val < 1 || val > 10) return EINVAL;

    if (val == 4) {
        // 在线模拟完整冷下电 -> T12(520ms) -> 冷上电（不断 Wi-Fi、无需合盖）
        x1eEdpPreStopElOn3(1u);
        IODeviceMemory *mDpu = IODeviceMemory::withRange(0x0AE01000ULL + x1e_dpu::kDpuIntf5Off, 0x1000ULL);
        IOMemoryMap *mmDpu = mDpu ? mDpu->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mDpu) mDpu->release();
        volatile uint32_t *intf = mmDpu ? reinterpret_cast<volatile uint32_t *>(mmDpu->getVirtualAddress()) : nullptr;
        if (intf) {
            intf[0] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        (void)x1eEdpSetPanelPower(false, 1u);
        IOSleep(520);
        if (intf) {
            intf[0] = 1u;
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(1000u);
        }
        if (mmDpu) mmDpu->release();
        const int rc = x1eEdpSetPanelPower(true, 1u);
        const uint16_t raw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
        (void)x1eEdpSetRaw(raw, false);
        IOLog("XnuDisplay: R3.4 online cold-cycle test rc=%d\n", rc);
        return rc;
    }
    if (val == 5) {
        const int r0 = x1eEdpSetElOn3(false);
        IOSleep(50);
        const int r1 = x1eEdpSetElOn3(true);
        IOLog("XnuDisplay: R3.4 online EL_ON3 pulse off=%d on=%d\n", r0, r1);
        return (r0 == 0 && r1 == 0) ? 0 : EIO;
    }
    if (val == 7) {
        // 在线仅跑 INTF_5 停启 + D3 + Retrain（不动 GPIO 70 与 EL_ON3），验证 Retrain 本身是否正常
        IODeviceMemory *mDpu = IODeviceMemory::withRange(0x0AE01000ULL + x1e_dpu::kDpuIntf5Off, 0x1000ULL);
        IOMemoryMap *mmDpu = mDpu ? mDpu->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mDpu) mDpu->release();
        volatile uint32_t *intf = mmDpu ? reinterpret_cast<volatile uint32_t *>(mmDpu->getVirtualAddress()) : nullptr;
        if (intf) {
            intf[0] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        (void)x1eEdpSetPanelPower(false, 0u);
        IOSleep(100);
        if (intf) {
            intf[0] = 1u;
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(1000u);
        }
        if (mmDpu) mmDpu->release();
        const int rc = x1eEdpSetPanelPower(true, 0u);
        IOLog("XnuDisplay: R3.4 online D3+Retrain (no gpio70/el_on3) rc=%d\n", rc);
        return rc;
    }
    if (val == 8) {
        // 严格对齐 Linux drm/msm/dp + atna33xc20 顺序：先 Retrain+SEND_VIDEO+UPDATE_SDP，再启 INTF_5，最后等满 420ms 拉高 EL_ON3
        x1eEdpPreStopElOn3(1u);
        IODeviceMemory *mDpu = IODeviceMemory::withRange(0x0AE01000ULL + x1e_dpu::kDpuIntf5Off, 0x1000ULL);
        IOMemoryMap *mmDpu = mDpu ? mDpu->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mDpu) mDpu->release();
        volatile uint32_t *intf = mmDpu ? reinterpret_cast<volatile uint32_t *>(mmDpu->getVirtualAddress()) : nullptr;
        if (intf) {
            intf[0] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        (void)x1eEdpSetPanelPower(false, 1u);
        IOSleep(520);
        // 先冷上电、HPD、Retrain、SEND_VIDEO、UPDATE_SDP（此时 INTF_5 暂关）
        const int rc = x1eEdpSetPanelPower(true, 1u);
        if (intf) {
            intf[0] = 1u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (mmDpu) mmDpu->release();
        IOSleep(30);
        const uint16_t raw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
        (void)x1eEdpSetRaw(raw, false);
        IOLog("XnuDisplay: R3.4 online Linux-order cold-cycle rc=%d\n", rc);
        return rc;
    }
    if (!gX1EEdpAuxLock) gX1EEdpAuxLock = IOLockAlloc();
    if (gX1EEdpAuxLock) IOLockLock(gX1EEdpAuxLock);
    int rc = ENOMEM;
    IOMemoryMap *dpMap = nullptr, *phyMap = nullptr;
    X1EEdpHwCtx ctx = {};
    if (x1eEdpMapPair(&dpMap, &phyMap, ctx)) {
        if (val == 1) {
            x1eEdpDpWr32(&ctx, 0x208u, 0xFu);
            __asm__ volatile("dsb sy" ::: "memory");
            rc = 0;
        } else if (val == 2) {
            x1eEdpRestoreDpcd300Locked(ctx);
            rc = 0;
        } else if (val == 3) {
            const uint8_t bitCnt = 0x0Bu;
            const uint8_t mode721 = 0x02u;
            const uint8_t blEn = 0x01u;
            const uint16_t raw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
            const uint8_t br[2] = {
                static_cast<uint8_t>((raw >> 8) & 0xFFu),
                static_cast<uint8_t>(raw & 0xFFu)
            };
            (void)x1eEdpDpcdWr(&ctx, 0x0724u, &bitCnt, 1u);
            (void)x1eEdpDpcdWr(&ctx, 0x0721u, &mode721, 1u);
            (void)x1eEdpDpcdWr(&ctx, 0x0722u, br, 2u);
            rc = (x1eEdpDpcdWr(&ctx, 0x0720u, &blEn, 1u) == 0) ? 0 : EIO;
        } else if (val == 6) {
            // 立即触发 MMSS_DP_SDP_CFG3 (0x64C) UPDATE_SDP 脉冲重发 VSC SDP
            x1eEdpDpWr32(&ctx, 0x64Cu, 0x1u);
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(100u);
            x1eEdpDpWr32(&ctx, 0x64Cu, 0x0u);
            __asm__ volatile("dsb sy" ::: "memory");
            rc = 0;
        } else if (val == 9) {
            // 清除 DP_MISC1_VSC_SDP (0x42C bit14) 与 DP_CFG_SEND_VSC (0x408 bit7) 测试
            const uint32_t misc = x1eEdpDpRd32(&ctx, 0x42Cu) & ~0x4000u;
            const uint32_t cfg = x1eEdpDpRd32(&ctx, 0x408u) & ~0x80u;
            x1eEdpDpWr32(&ctx, 0x42Cu, misc);
            x1eEdpDpWr32(&ctx, 0x408u, cfg);
            __asm__ volatile("dsb sy" ::: "memory");
            rc = 0;
        } else if (val == 10) {
            // 不断电重新执行 Retrain + UPDATE_SDP
            x1e_edp_link::EdpOps ops = {
                &ctx, x1eEdpDpRd32, x1eEdpDpWr32, x1eEdpPhyRd32, x1eEdpPhyWr32,
                x1eEdpDpcdRd, x1eEdpDpcdWr, x1eEdpDelayUsCtx
            };
            if (!gX1EEdpSnap.valid)
                (void)x1e_edp_link::captureSnapshot(ops, gX1EEdpSnap);
            gX1EEdpLastRep = x1e_edp_link::exitD0AndRetrain(ops, gX1EEdpSnap);
            x1eEdpDpWr32(&ctx, 0x64Cu, 0x1u);
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(100u);
            x1eEdpDpWr32(&ctx, 0x64Cu, 0x0u);
            __asm__ volatile("dsb sy" ::: "memory");
            rc = (gX1EEdpLastRep.rc == 0) ? 0 : EIO;
        }
        if (phyMap) phyMap->release();
        if (dpMap) dpMap->release();
    }
    if (gX1EEdpAuxLock) IOLockUnlock(gX1EEdpAuxLock);
    IOLog("XnuDisplay: R3.4 debug.x1e_edp_pwr_kick=%d rc=%d\n", val, rc);
    return rc;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_edp_pwr_kick,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEdpPwrKickSysctl, "I",
                  "X1E R3.4: Online OLED cold-power rescue/test trigger (1..10)");

// ============================================================================
// R3-2: ADSP SMP2P "sleepstate" bit 12 (0x1000=醒, 0x0000=睡) 开关（默认 0）
// ============================================================================
static volatile uint32_t gX1EAdspSmp2pSleep  = 0u;
static volatile int32_t  gX1EAdspSmp2pIdx    = -1;
static volatile uint32_t gX1EAdspSmp2pVal    = 0u;
static volatile uint64_t gX1EAdspSmp2pSlpOk  = 0ULL;
static volatile uint64_t gX1EAdspSmp2pWakOk  = 0ULL;
static volatile uint64_t gX1EAdspSmp2pFail   = 0ULL;
static volatile int32_t  gX1EAdspSmp2pLastRc = 0;

static void x1eAdspSmp2pSetAwake(bool awake)
{
    if (__atomic_load_n(&gX1EAdspSmp2pSleep, __ATOMIC_ACQUIRE) == 0u)
        return;
    int32_t idx = -1;
    uint32_t cur = 0u;
    const int rc = x1e_adsp_pas::setSmp2pSleepState(awake, &idx, &cur);
    __atomic_store_n(&gX1EAdspSmp2pLastRc, rc, __ATOMIC_RELEASE);
    if (rc == 0) {
        __atomic_store_n(&gX1EAdspSmp2pIdx, idx, __ATOMIC_RELEASE);
        __atomic_store_n(&gX1EAdspSmp2pVal, cur, __ATOMIC_RELEASE);
        if (awake) __atomic_add_fetch(&gX1EAdspSmp2pWakOk, 1ULL, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&gX1EAdspSmp2pSlpOk, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-adsp-smp2p] sleepstate idx=%d -> %#x (%s) OK\n", idx, cur, awake ? "awake" : "sleep");
    } else {
        __atomic_add_fetch(&gX1EAdspSmp2pFail, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-adsp-smp2p] sleepstate (%s) failed rc=%d\n", awake ? "awake" : "sleep", rc);
    }
}

static int x1eAdspSmp2pSleepSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gX1EAdspSmp2pSleep, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 1) return EINVAL;
    __atomic_store_n(&gX1EAdspSmp2pSleep, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    if (val == 1) {
        // 对齐 Windows qcsubsys8380.sys：启用时先置位 0x1000 表示 APSS 当前在线
        x1eAdspSmp2pSetAwake(true);
    }
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_smp2p_sleep,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAdspSmp2pSleepSysctl, "I",
                  "X1E R3-2: ADSP SMP2P sleepstate bit12 notify (0=off, 1=0x1000 awake / 0x0000 sleep)");

static int x1eAdspSmp2pStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char probe[256] = {};
    (void)x1e_adsp_pas::probeSmp2pOutbound(probe, sizeof(probe));
    char buf[448] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u idx=%d val=%#x sleep_ok=%llu wake_ok=%llu fail=%llu last_rc=%d out(%s)",
             __atomic_load_n(&gX1EAdspSmp2pSleep, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAdspSmp2pIdx, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAdspSmp2pVal, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EAdspSmp2pSlpOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EAdspSmp2pWakOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gX1EAdspSmp2pFail, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EAdspSmp2pLastRc, __ATOMIC_ACQUIRE),
             probe);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_adsp_smp2p_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eAdspSmp2pStatsSysctl, "A",
                  "X1E R3-2: ADSP SMP2P sleepstate live probe and telemetry");

// ============================================================================
// R3-3: DDR / CXSD 阻断源纯只读诊断（DISPCC GDSC + GPIO70 + cmd-db 0x40504 反查）
// ============================================================================
static int x1eCxsdBlockersSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    uint32_t mdssGdsc = 0u, mdssInt2Gdsc = 0u;
    bool dispccOk = false;
    if (IODeviceMemory *m = IODeviceMemory::withRange(0x0AF00000ULL, 0x10000ULL)) {
        if (IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
            mdssGdsc = base[0x9000u / 4u];
            mdssInt2Gdsc = base[0xB000u / 4u];
            dispccOk = true;
            mm->release();
        }
        m->release();
    }
    uint32_t g70Cfg = 0u, g70Io = 0u;
    const bool g70Ok = x1eEdpReadGpio70(&g70Cfg, &g70Io);

    // 纯 32-bit volatile 安全只读遍历 AOP cmd-db (0x81C60000) 反查 0x40504 (基址 0x40500) 对应的 VRM 资源名
    char vrm40504[24] = "not_found";
    if (IODeviceMemory *cm = IODeviceMemory::withRange(0x81C60000ULL, 0x20000ULL)) {
        if (IOMemoryMap *cmm = cm->map(kIOMapAnywhere | kIOMapInhibitCache)) {
            const volatile uint32_t *w = reinterpret_cast<const volatile uint32_t *>(cmm->getVirtualAddress());
            auto rd32 = [&](size_t off) -> uint32_t {
                return (off + 4u <= 0x20000u) ? w[off >> 2] : 0u;
            };
            auto rd16 = [&](size_t off) -> uint16_t {
                return static_cast<uint16_t>((rd32(off & ~3u) >> ((off & 3u) * 8u)) & 0xFFFFu);
            };
            if (rd32(4u) == 0x0C0330DBu) {
                for (uint32_t s = 0u; s < 8u; ++s) {
                    const size_t slvOff = 8u + static_cast<size_t>(s) * 16u;
                    const uint16_t slvId = rd16(slvOff + 0u);
                    if (slvId != 4u) continue; // SLV_ID 4 = VRM
                    const size_t hdrOff = 144u + static_cast<size_t>(rd16(slvOff + 2u));
                    const size_t cnt = static_cast<size_t>(rd16(slvOff + 6u));
                    if (hdrOff > 0x20000u || cnt * 24u > 0x20000u - hdrOff) continue;
                    for (size_t e = 0u; e < cnt; ++e) {
                        const size_t eOff = hdrOff + e * 24u;
                        const uint32_t addr = rd32(eOff + 16u);
                        if (addr == 0x40504u || (addr & ~0xFu) == 0x40500u) {
                            char nm[9] = {};
                            for (size_t k = 0u; k < 8u; ++k)
                                nm[k] = static_cast<char>((rd32((eOff + k) & ~3u) >> (((eOff + k) & 3u) * 8u)) & 0xFFu);
                            nm[8] = '\0';
                            snprintf(vrm40504, sizeof(vrm40504), "%s(%#x)", nm, addr);
                            break;
                        }
                    }
                }
            }
            cmm->release();
        }
        cm->release();
    }

    X1ECxsdSleepSnap liveSnap = {};
    x1eCaptureCxsdSnap(liveSnap, nullptr);

    char buf[768] = {};
    int p = snprintf(buf, sizeof(buf),
             "dispcc(ok=%d mdss_gdsc=%#x[on=%u,sw=%u,hw=%u] int2=%#x[on=%u] mdp=%#x ahb=%#x ng=%#x) "
             "gpucc(gx=%#x cx=%#x ahb=%#x gmu=%#x smmu=%#x) gcc_pcie=%#x "
             "gpio70(ok=%d cfg=%#x io=%#x) vrm_0x40504=%s edp_pwr=%u dispcc_slp=%u aoss_cxsd=%u/%u smp2p=%u",
             dispccOk ? 1 : 0,
             mdssGdsc, (mdssGdsc >> 31) & 1u, mdssGdsc & 1u, (mdssGdsc >> 1) & 1u,
             mdssInt2Gdsc, (mdssInt2Gdsc >> 31) & 1u,
             liveSnap.dispMdp, liveSnap.dispAhb, liveSnap.dispNgAhb,
             liveSnap.gpuGx, liveSnap.gpuCx, liveSnap.gpuAhb, liveSnap.gpuGmu, liveSnap.gpuSmmu,
             liveSnap.gccPcieMask,
             g70Ok ? 1 : 0, g70Cfg, g70Io,
             vrm40504,
             __atomic_load_n(&gX1EEdpPwrSleep, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EDispccSleepMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAossCxsdOnly, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAossApplied, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gX1EAdspSmp2pSleep, __ATOMIC_ACQUIRE));
    if (p > 0 && static_cast<size_t>(p) + 160u < sizeof(buf) && gX1ECxsdSnap.valid) {
        snprintf(buf + p, sizeof(buf) - static_cast<size_t>(p),
                 " | sleep_snap(pcie=%#x gpu[gx=%#x cx=%#x ahb=%#x gmu=%#x smmu=%#x] disp[gdsc=%#x mdp=%#x ahb=%#x ng=%#x])",
                 gX1ECxsdSnap.gccPcieMask,
                 gX1ECxsdSnap.gpuGx, gX1ECxsdSnap.gpuCx, gX1ECxsdSnap.gpuAhb, gX1ECxsdSnap.gpuGmu, gX1ECxsdSnap.gpuSmmu,
                 gX1ECxsdSnap.dispGdsc, gX1ECxsdSnap.dispMdp, gX1ECxsdSnap.dispAhb, gX1ECxsdSnap.dispNgAhb);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cxsd_blockers,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eCxsdBlockersSysctl, "A",
                  "X1E R3-3: Read-only CXSD/DDR blocker diagnostics (DISPCC GDSC, GPIO70, cmd-db VRM)");

#if X1E_USB4_HANDOFF
// 采样和采集状态必须在同一把锁下读取。睡眠前以及唤醒前的缓存均作废。
static bool x1eReservedPanLocked(x1e_usb4::ReservedPan &sample)
{
    const auto *pan = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE);
    const bool online = gX1EBattRunning && gX1EPmicUp && pan &&
        !x1e_usb4::panReplyExpired(mach_absolute_time(), pan->panReplyDeadline) &&
        __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_ACQUIRE) == 3 &&
        !__atomic_load_n(&gX1ECpuGovSleeping, __ATOMIC_ACQUIRE);
    if (online) sample = gUsb4Pan;
    return online;
}

static bool x1eReservedPanSnapshot(x1e_usb4::ReservedPan &sample)
{
    if (!gX1EBattLock || !gX1EDpConnectors.reserved) return false;
    IOLockLock(gX1EBattLock);
    const bool online = x1eReservedPanLocked(sample);
    IOLockUnlock(gX1EBattLock);
    return online;
}

static void x1eInvalidateReservedPan()
{
    if (!gX1EBattLock || !gX1EDpConnectors.reserved) return;
    IOLockLock(gX1EBattLock);
    gUsb4Pan.invalidate();
    IOLockUnlock(gX1EBattLock);
}
#endif

#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
// The single-port USB4 lease is not a predicate for this three-port feed.
static void x1eInvalidateTypecSnapshotsForPower()
{
    if (!gX1EBattLock) return;
    IOLockLock(gX1EBattLock);
    gTypecSnapshots.invalidateAll();
    IOLockUnlock(gX1EBattLock);
}
#endif
static int x1eTypecStatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[768];
    auto *tp = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE);
    if (!tp) {
        snprintf(out, sizeof(out), "en=%d pmic=%d idle",
                 __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED), gX1EPmicUp ? 1 : 0);
    } else {
        snprintf(out, sizeof(out),
            "en=%d pmic=%d sent=%d rx=%u op=0x%x ack=%u p0(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x,ext=0x%02x) p1(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x,ext=0x%02x) p2(v=%d,o=%u,m=%u,pin=%u,hpd=%d,svid=0x%x,ext=0x%02x) ucsi(st=%u,v=%d,ver=0x%x,cci=0x%x,len=%u,n=%u,nc=%u,attr=0x%x,c1[%d:pf=%x,pt=%u,sv=%04x/%04x,mid=%08x],c2[%d:pf=%x,pt=%u,sv=%04x/%04x,mid=%08x],c3[%d:pf=%x,pt=%u,sv=%04x/%04x,mid=%08x])",
            __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED), gX1EPmicUp ? 1 : 0,
            tp->enableSent ? 1 : 0, tp->rxTotal, tp->lastOpcode, tp->acksSent,
            tp->ports[0].valid ? 1 : 0, tp->ports[0].orientation, tp->ports[0].mux, tp->ports[0].pinAssign, tp->ports[0].hpd ? 1 : 0, tp->ports[0].svid, tp->ports[0].extByte,
            tp->ports[1].valid ? 1 : 0, tp->ports[1].orientation, tp->ports[1].mux, tp->ports[1].pinAssign, tp->ports[1].hpd ? 1 : 0, tp->ports[1].svid, tp->ports[1].extByte,
            tp->ports[2].valid ? 1 : 0, tp->ports[2].orientation, tp->ports[2].mux, tp->ports[2].pinAssign, tp->ports[2].hpd ? 1 : 0, tp->ports[2].svid, tp->ports[2].extByte,
            tp->ucsi.step, tp->ucsi.version ? 1 : 0, tp->ucsi.version, tp->ucsi.cci, tp->ucsi.rxLen, tp->ucsi.notifies, tp->ucsi.numConn, tp->ucsi.capAttr,
            tp->ucsi.conn[0].connected ? 1 : 0, tp->ucsi.conn[0].partnerFlags, tp->ucsi.conn[0].partnerType, tp->ucsi.conn[0].altSvid[0], tp->ucsi.conn[0].altSvid[1], tp->ucsi.conn[0].altMid[0],
            tp->ucsi.conn[1].connected ? 1 : 0, tp->ucsi.conn[1].partnerFlags, tp->ucsi.conn[1].partnerType, tp->ucsi.conn[1].altSvid[0], tp->ucsi.conn[1].altSvid[1], tp->ucsi.conn[1].altMid[0],
            tp->ucsi.conn[2].connected ? 1 : 0, tp->ucsi.conn[2].partnerFlags, tp->ucsi.conn[2].partnerType, tp->ucsi.conn[2].altSvid[0], tp->ucsi.conn[2].altSvid[1], tp->ucsi.conn[2].altMid[0]);
    }
#if X1E_USB4_HANDOFF
    if (gX1EBattLock && gX1EDpConnectors.reserved) {
        x1e_usb4::ReservedPan sample{};
        const bool online = x1eReservedPanSnapshot(sample);
        const auto cable = sample.cable();
        const size_t n = strlen(out);
        snprintf(out + n, sizeof(out) - n,
                 " u4p%u(gen=%llu,n=%u,online=%u,probe=%u,candidate_eudo=0x%08x)", x1e_usb4::kReservedPort,
                 (unsigned long long)sample.generation, sample.samples, unsigned(online),
                 unsigned(online && sample.probeCandidate()), cable.eudo);
    }
#endif
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_typec_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eTypecStatusSysctl, "A",
            "X1E 5.40a: Type-C PMIC GLINK PAN + UCSI status");

static int x1eFlipStatusSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (!gX1EBattLock) return ENXIO;
    char out[1024] = {};
    size_t used = 0;
    IOLockLock(gX1EBattLock);
    for (uint32_t index = 0; index < x1e_typec_dp::kPortCount; ++index) {
        const auto &port = gX1EUsbRoutes[index];
        const auto &t = port.trace;
        uint32_t cmd = 0, sts = 0, usb2 = 0, usb3 = 0, select = 0, pipe = 0, pcs[3] = {};
        X1EUsbRouteBus bus(index);
        if (!__atomic_load_n(&gX1ECpuGovSleeping, __ATOMIC_ACQUIRE) && bus.powered()) {
            cmd = bus.rootRd(0x20u);
            sts = bus.rootRd(0x24u);
            usb2 = bus.rootRd(0x420u);
            usb3 = bus.rootRd(0x430u);
            select = bus.phyRd(x1e_usb_route::kPhyTypec);
            pipe = bus.pipe();
            pcs[0] = bus.phyRd(x1e_usb_route::kPcsReset);
            pcs[1] = bus.phyRd(x1e_usb_route::kPcsStart);
            pcs[2] = bus.phyRd(x1e_usb_route::kPcsStatus);
        }
        const int count = snprintf(out + used, sizeof(out) - used,
            "%sp%u o=%u m=%u wait=%u %s tries=%u started=%u bad=%x restored=%u us=%u reset=%d ps=%02x.%02x.%02x>%02x.%02x.%02x "
            "now cmd=%x sts=%x usb2=%x usb3=%x sel=%x pipe=%x pcs=%x,%x,%x",
            index ? "\n" : "", index, port.plug.orientation, port.plug.mux, unsigned(port.pending), x1e_usb_route::name(port.last),
            port.tries, port.started, t.bad, t.restored, t.waitedUs, t.reset, t.before[0], t.before[1], t.before[2], t.after[0], t.after[1],
            t.after[2], cmd, sts, usb2, usb3, select & 0xffu, pipe, pcs[0] & 0xffu, pcs[1] & 0xffu, pcs[2] & 0xffu);
        if (count < 0 || size_t(count) >= sizeof(out) - used) break;
        used += size_t(count);
    }
    IOLockUnlock(gX1EBattLock);
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_flip_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eFlipStatusSysctl, "A", "USB3 per Type-C port: last change, and the live registers of root port and PHY");

static int x1eTypecLogSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[768];
    auto *tp = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE);
    if (!tp || tp->logCount == 0u) {
        snprintf(out, sizeof(out), "empty");
        return SYSCTL_OUT(req, out, strlen(out) + 1u);
    }
    const uint32_t cnt = tp->logCount > 8u ? 8u : tp->logCount;
    const uint32_t head = tp->logHead;
    size_t pos = 0;
    for (uint32_t i = 0; i < cnt && pos + 80u < sizeof(out); ++i) {
        const uint32_t idx = (head - cnt + i) % 8u;
        const auto &e = tp->log[idx];
        const int w = snprintf(out + pos, sizeof(out) - pos,
            "%s#%u op=0x%08x len=%u d12=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
            (i == 0u) ? "" : " | ", e.seq, e.opcode, e.len,
            e.payload[0], e.payload[1], e.payload[2], e.payload[3],
            e.payload[4], e.payload[5], e.payload[6], e.payload[7],
            e.payload[8], e.payload[9], e.payload[10], e.payload[11]);
        if (w <= 0) break;
        pos += (size_t)w;
    }
    if (pos >= sizeof(out)) pos = sizeof(out) - 1u;
    out[pos] = '\0';
    return SYSCTL_OUT(req, out, pos + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_typec_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eTypecLogSysctl, "A",
            "X1E 5.40a: Last 8 raw PMIC GLINK 0x800c PAN messages");

static int x1eTypecPanSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = __atomic_load_n(&gX1ETypecPanEnable, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val < 0) val = 0;
        if (val > 3) val = 3;
        auto *lock = gX1EBattLock;
        if (lock) IOLockLock(lock);
#if X1E_USB4_HANDOFF
        // 同锁提交模式和代数，避免 2 -> 3 的读者看见上一次会话的通知。
        if (lock && gX1EDpConnectors.reserved) gUsb4Pan.invalidate();
#endif
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
        if (lock && val != __atomic_load_n(&gX1ETypecPanEnable,__ATOMIC_RELAXED))
            gTypecSnapshots.invalidateAll();
#endif
        __atomic_store_n(&gX1ETypecPanEnable, val, __ATOMIC_RELEASE);
        if (val && lock) {
            gX1EUcsiDeferred = false;
            if (auto *pan = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE)) {
                pan->panRefreshDeadline = 0;
                if (val >= 2 && (pan->ucsi.step == x1e_batt::UcsiSession::Failed ||
                    (pan->ucsi.step == x1e_batt::UcsiSession::Version && !pan->ucsi.reading)))
                    pan->ucsi = {};
            }
        }
        if (lock) IOLockUnlock(lock);
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_typec_pan, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eTypecPanSysctl, "I",
            "X1E 5.40b: PMIC GLINK Type-C probe (0=off, 1=PAN, 2=UCSI RO read, 3=UCSI 1.2 probe)");

static int x1eDp0StatusSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[512];
    x1e_typec_dp::getStatus(out, sizeof(out));
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0StatusSysctl, "A",
            "X1E Type-C DP Alt Mode mirror status (DP0, DP1 or DP2)");

static int x1eDp0CtrlSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = 0;
    if (auto *st = __atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE))
        val = st->lastCtrl;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        if (val == 13 || val == 14 || val == 15)
            err = gX1EDisplay ? gX1EDisplay->dp0MirrorCtl(val) : ENODEV;
        else
            err = x1e_typec_dp::runCtrl(val, gX1EDpConnectors);
        if (err == 0 && gX1EDisplay) {
            char dbuf[512];
            x1e_typec_dp::getStatus(dbuf, sizeof(dbuf));
            gX1EDisplay->setProperty("X1EDp0Status", dbuf);
        }
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_ctrl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0CtrlSysctl, "I",
            "X1E DP0 (10=GCC,11=GPIO10,12=DISPCC,1=diag,2=PS8830,20=PS8830-RO,3=AUX/EDID,4/5/6=train HBR2/HBR/RBR,7=TPG,8=stop,13=start,14=stop,15=dump,16=preferred,17=120 Hz,18=144 Hz,19=release port)");

static int x1eDp0EdidSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    char out[520];
    x1e_typec_dp::getEdidHex(out, sizeof(out));
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_edid, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0EdidSysctl, "A",
            "X1E 5.43: Port 0 raw EDID (hex, block 0 + 1) captured by ctrl=3");

static int x1eDp0DpuDumpSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    auto *state = x1e_typec_dp::dp0State();
    if (!state) return ENOMEM;
    IOLockLock(state->lock);
    const char *snapshot = gX1EDp0DpuDump ? gX1EDp0DpuDump : "no dump (sysctl debug.x1e_dp0_ctrl=15)";
    const int result = SYSCTL_OUT(req, snapshot, strlen(snapshot) + 1u);
    IOLockUnlock(state->lock);
    return result;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_dpudump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0DpuDumpSysctl, "A", "X1E 5.43: DPU pipeline snapshot (CTL/LM/SSPP/INTF/VBIF)");
// In-kext handler like every other knob here: a static oid whose handler points straight at the kernel's
// sysctl_handle_int (SYSCTL_INT) hung 5.43's boot at sysctl registration (twice, research/2026-12-12-x1e-543).
static int x1eDp0MirrorOptSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int value = __atomic_load_n(&gX1EDp0MirrorOpt, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error == 0 && req->newptr != USER_ADDR_NULL) {
        if (value < 0 || value >= (1 << 22)) return EINVAL;
        __atomic_store_n(&gX1EDp0MirrorOpt, value, __ATOMIC_RELEASE);
    }
    return error;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_mirror_opt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            x1eDp0MirrorOptSysctl, "I",
            "X1E DP0 mirror flags (default 0x2fd300, see X1ETypecDp.h)");

static int x1eDp0AutoSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = __atomic_load_n(&gX1EDp0Auto, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (!error && req->newptr != USER_ADDR_NULL) {
        if (value < 0 || value > 3) return EINVAL;
        __atomic_store_n(&gX1EDp0Auto, value, __ATOMIC_RELEASE);
    }
    return error;
}
static int x1eExtendSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    auto *option = static_cast<int *>(arg1);
    int value = __atomic_load_n(option, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (!error && req->newptr != USER_ADDR_NULL) {
        if (value < 0 || value > 1 || (value && !gX1ESecondPort)) return EINVAL;
        if (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE)) return EBUSY;
        __atomic_store_n(option, value, __ATOMIC_RELEASE);
    }
    return error;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_extend, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gX1EExtend, 0, x1eExtendSysctl, "I", "Use a separate IOMFB for compatible DP sinks (change while stopped)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_irq, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gX1EExternalIrq, 0, x1eExtendSysctl, "I", "Use DP vsync for the external IOMFB (change while stopped)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_rates, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gX1EExternalRates, 0, x1eExtendSysctl, "I", "Publish validated DP refresh rates (change while stopped)");
static int x1eDpFastSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = __atomic_load_n(&x1e_typec_dp::gDpFastMode, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (!error && req->newptr != USER_ADDR_NULL) {
        if (value < 0 || value > 1 || (value && !gX1ESecondPort)) return EINVAL;
        if (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE)) return EBUSY;
        __atomic_store_n(&x1e_typec_dp::gDpFastMode, value, __ATOMIC_RELEASE);
        if (auto *state = x1e_typec_dp::dp0State()) {
            IOLockLock(state->lock);
            state->fastFailed = false;
            IOLockUnlock(state->lock);
        }
    }
    return error;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_fast, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpFastSysctl, "I", "HBR3 external modes: 0=off, 1=EDID timing, 2=shorter blank (change while stopped)");
static int x1eDpTouchSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    auto *shared = x1ePlatformShared();
    if (!shared) return ENODEV;
    int value = __atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (!error && req->newptr != USER_ADDR_NULL) {
        if (value < 0 || value > 2) return EINVAL;
        __atomic_store_n(&shared->displayTouchMode, value, __ATOMIC_RELEASE);
    }
    return error;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_touch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpTouchSysctl, "I", "USB display touch enumeration mode on next connection");
extern "C" void x1eSignalUsbPort(IOService *, uint32_t)
    __asm("__ZN16AppleUSBHostPort15signalInterruptEj");

static bool signalDisplayUsbHub(uint32_t bus, uint32_t interrupt)
{
    OSDictionary *matching = IOService::serviceMatching("AppleUSB20XHCIPort");
    if (!matching) return false;
    OSIterator *ports = IOService::getMatchingServices(matching);
    matching->release();
    if (!ports) return false;
    bool signalled = false;
    while (auto *service = OSDynamicCast(IOService, ports->getNextObject())) {
        auto *location = OSDynamicCast(OSNumber, service->getProperty("locationID"));
        if (!location || location->unsigned32BitValue() != ((bus << 24) | 0x100000u) ||
            service->isInactive()) continue;
        OSIterator *children = service->getChildIterator(gIOServicePlane);
        if (!children) break;
        const bool empty = !children->getNextObject() && children->isValid();
        children->release();
        if (!empty) break;
        x1eSignalUsbPort(service, interrupt);
        signalled = true;
        break;
    }
    ports->release();
    return signalled;
}

static int x1eDpUsbSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    using namespace x1e_typec_dp;
    Dp0State *link = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    auto *shared = x1ePlatformShared();
    if (!link || !shared || !link->lock) return ENODEV;
    IOLockLock(link->lock);
#if X1E_USB4_HANDOFF
    if (gX1EDpConnectors.excludes(link->portIndex)) {
        IOLockUnlock(link->lock);
        return EBUSY;
    }
#endif
    const uint32_t bus = displayUsbBus(link->portIndex);
    const bool allowed = bus && link->pipeActive && link->edidSum.product == 0xbc5au &&
        !strcmp(link->edidSum.mfg, "CYS") && link->generation == gX1EDpConnectors.changes() &&
        gX1EDpConnectors.candidate() == link->portIndex &&
        (__atomic_load_n(&shared->displayHubSeen, __ATOMIC_ACQUIRE) & (1u << (bus - 1u)));
    int result = ENODEV;
    if (allowed) {
        static constexpr uint32_t bases[] = {0xa000000u, 0xa600000u, 0xa800000u};
        volatile uint8_t *base = nullptr;
        IOMemoryMap *mapping = mapPhys(bases[bus - 1], 4096, &base);
        if (mapping) {
            const uint32_t length = mmioRd32(base, 0) & 255u;
            if (length == 0x20 && (mmioRd32(base, length) & 1u)) {
                const uint32_t off = length + 0x400u;
                const uint32_t status = mmioRd32(base, off);
                int value = int(status);
                result = sysctl_handle_int(oidp, &value, 0, req);
                if (!result && req->newptr != USER_ADDR_NULL) {
                    if (value != 1 || !__atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE) ||
                        !displayUsbNeedsReset(status) || mmioRd32(base, off) != status ||
                        link->generation != gX1EDpConnectors.changes()) {
                        result = EBUSY;
                    } else {
                        uint32_t current = status;
                        const uint32_t interrupts[] = {0u, 2u};
                        for (uint32_t interrupt : interrupts) {
                            if (!displayUsbPolling(current) || mmioRd32(base, off) != current ||
                                link->generation != gX1EDpConnectors.changes() ||
                                gX1EDpConnectors.candidate() != link->portIndex ||
                                !signalDisplayUsbHub(bus, interrupt)) break;
                            for (unsigned sample = 0; sample < 20; ++sample) {
                                IOSleep(100);
                                current = mmioRd32(base, off);
                                if (displayUsbEnabled(current) || !(current & 1u) || (current & 0x100008u) ||
                                    link->generation != gX1EDpConnectors.changes()) break;
                            }
                            IOLog("X1EUsbTouch: bus=%u USB2 interrupt=%u %x -> %x\n", bus, interrupt, status, current);
                        }
                        if (!displayUsbEnabled(current) || link->generation != gX1EDpConnectors.changes()) result = EIO;
                    }
                }
            }
            mapping->release();
        }
    }
    IOLockUnlock(link->lock);
    return result;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_usb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpUsbSysctl, "I", "USB2 PORTSC on the known display hub, write 1 to replay pending connect");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0AutoSysctl, "I", "X1E DP policy (0=manual, 1=preferred, 2=120 Hz, 3=144 Hz with fallback)");

static int x1eDp0PortSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(gX1EDpConnectors.request());
    const uint32_t options = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE);
    if (options) value |= 0x100;
    if (options & x1e_typec_dp::kRetiming) {
        auto *link = __atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE);
        if (link && link->lock && IOLockTryLock(link->lock)) {
            if (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE) & x1e_typec_dp::kRetiming) value |= 0x200;
            IOLockUnlock(link->lock);
        }
    }
    return SYSCTL_OUT(req, &value, sizeof(value));
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_port, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0PortSysctl, "I", "Four-lane DP request (1/2 DP0, 3/4 DP1, 5/6 DP2, bit 8 streaming, bit 9 needs reconnect)");

static int x1eDp0ChangesSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const uint32_t value = gX1EDpConnectors.changes() + __atomic_load_n(&gX1EDpRecoveries, __ATOMIC_ACQUIRE);
    return SYSCTL_OUT(req, &value, sizeof(value));
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp0_changes, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            nullptr, 0, x1eDp0ChangesSysctl, "I", "Selected Type-C port configuration and HPD transitions");

static int x1eDpClocksSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    using namespace x1e_typec_dp;
    volatile uint8_t *gcc = nullptr;
    IOMemoryMap *mapping = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mapping) return ENOMEM;
    char buffer[768] = {};
    size_t used = 0;
    for (uint32_t index = 0; index < kPortCount; ++index) {
        const DpHardware &hw = kDpPorts[index];
        const GccSnapshot clocks = readGccSnapshot(gcc, hw);
        DispCcSnapshot display{};
        const int error = readDispCcIfClocked(gcc, display, nullptr, hw);
        const int count = snprintf(buffer + used, sizeof(buffer) - used,
            "port=%u intf=%u qup=%x,%x,%x usb=%x aux=%x,%x reset=%x,%x disp(%d)=%x,%x,%x,%x,%x,%x\n",
            index, hw.intf, clocks.qMAhb, clocks.qSAhb, clocks.qS3, clocks.uGdsc, clocks.pAux, clocks.pCom,
            clocks.pRst0, clocks.pRst1, error, display.mdssGdsc, display.dAhb, display.dAux,
            display.dLnk, display.dLnkIntf, display.dPix);
        if (count < 0 || static_cast<size_t>(count) >= sizeof(buffer) - used) break;
        used += static_cast<size_t>(count);
    }
    volatile uint8_t *dispcc = nullptr;
    IOMemoryMap *displayClocks = (mmioRd32(gcc, kGccDispAhbCbcr) & kClkOffBit) ? nullptr :
                                 mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (displayClocks) {
        KernMmioCtx context{dispcc};
        const MdpClock mdp = readMdpClock(MmioOps{&context, kernRd32, kernWr32, kernDelayUs});
        const int count = snprintf(buffer + used, sizeof(buffer) - used, "mdp=%u kHz cfg=%x l=%x alpha=%x mode=%x op=%x\n",
                                   mdp.khz(), mdp.cfg, mdp.l, mdp.alpha, mdp.mode, mdp.opmode);
        if (count > 0 && static_cast<size_t>(count) < sizeof(buffer) - used) used += static_cast<size_t>(count);
        displayClocks->release();
    }
    mapping->release();
    return SYSCTL_OUT(req, buffer, used + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_dp_clocks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, x1eDpClocksSysctl, "A", "Read DP0/1/2 GCC and DISP_CC without enabling clocks");

static bool gX1ECursorSysctlsRegistered = false;
static thread_call_t gX1ECursorSysctlCall = nullptr;

// SYSCTL_OID_MANUAL, not SYSCTL_PROC: this file is built with the kernel's private sys/sysctl.h, where SYSCTL_OID makes a
// CTLFLAG_PERMANENT, __security_const_late oid with a startup entry, and sysctl_register_oid() panics on it
// ("Use sysctl_register_oid_early to register permanent nodes", 4.23 R1 boots 1 and 2, 2026-12-03). Registered from a
// thread call some seconds after start() so that a failure here cannot keep the framebuffer from coming up.
// Yoga Slim 7x 上 GPIO 71 与 GPIO 92 物理桥接；默认 GPIO 71 为 output-high 锁死 GPIO 92，须禁用输出并上拉释放
static constexpr uint64_t kX1ELidPullGpioPhys = 0x0F147000ULL; // TLMM GPIO 71
static constexpr uint64_t kX1ELidGpioPhys     = 0x0F15C000ULL; // TLMM GPIO 92 (active-low: 1=open, 0=closed)
static constexpr uint32_t kX1ETlmmPullMask    = 0x3u;
static constexpr uint32_t kX1ETlmmPullUp      = 0x3u;
static constexpr uint32_t kX1ETlmmFuncMask    = (0xFu << 2);
static constexpr uint32_t kX1ETlmmGpioOe      = (1u << 9);
static IOMemoryMap *gX1ELidPullMap = nullptr;
static volatile uint32_t *gX1ELidPullReg = nullptr;
static IOMemoryMap *gX1ELidMap = nullptr;
static volatile uint32_t *gX1ELidReg = nullptr;
static bool gX1ELidGpioLogged = false;
static uint32_t gX1ELidPullCfgBefore = 0u;
static uint32_t gX1ELidPullIoBefore = 0u;
static thread_call_t gX1ELidPollCall = nullptr;
static IONotifier *gX1ESleepNotifier = nullptr;
static volatile int32_t gX1ELidOpenCached = 1;
static bool gX1ELidPublished = false;
static int32_t gX1ELidReportedState = -1;
static int32_t gX1ELidCandState = -1;
static uint32_t gX1ELidCandStreak = 0u;
static bool gX1ELidSysctlRegistered = false;

static void x1eEnsureLidGpiosConfigured()
{
    if (!gX1ELidPullReg) {
        if (IODeviceMemory *m = IODeviceMemory::withRange(kX1ELidPullGpioPhys, 0x1000ULL)) {
            gX1ELidPullMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (gX1ELidPullMap)
                gX1ELidPullReg = reinterpret_cast<volatile uint32_t *>(gX1ELidPullMap->getVirtualAddress());
        }
    }
    if (!gX1ELidReg) {
        if (IODeviceMemory *m = IODeviceMemory::withRange(kX1ELidGpioPhys, 0x1000ULL)) {
            gX1ELidMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (gX1ELidMap)
                gX1ELidReg = reinterpret_cast<volatile uint32_t *>(gX1ELidMap->getVirtualAddress());
        }
    }

    bool changed = false;
    const uint32_t old71 = gX1ELidPullReg ? gX1ELidPullReg[0] : 0u;
    const uint32_t old92 = gX1ELidReg ? gX1ELidReg[0] : 0u;
    if (gX1ELidPullReg && !gX1ELidPullCfgBefore) {
        gX1ELidPullCfgBefore = old71;
        gX1ELidPullIoBefore = gX1ELidPullReg[1];
    }

    if (gX1ELidPullReg) {
        const uint32_t want71 = (old71 & ~(kX1ETlmmPullMask | kX1ETlmmFuncMask | kX1ETlmmGpioOe)) | kX1ETlmmPullUp;
        if (want71 != old71) {
            gX1ELidPullReg[0] = want71;
            changed = true;
        }
    }
    if (gX1ELidReg) {
        const uint32_t want92 = old92 & ~(kX1ETlmmPullMask | kX1ETlmmFuncMask | kX1ETlmmGpioOe);
        if (want92 != old92) {
            gX1ELidReg[0] = want92;
            changed = true;
        }
    }
    if (changed) {
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(100);
    }
    if (!gX1ELidGpioLogged && gX1ELidPullReg && gX1ELidReg) {
        gX1ELidGpioLogged = true;
        IOLog("[x1e-sleep] Lid GPIO init: gpio71 ctl=%#x->%#x io=%#x gpio92 ctl=%#x->%#x io=%#x\n",
              old71, gX1ELidPullReg[0], gX1ELidPullReg[1],
              old92, gX1ELidReg[0], gX1ELidReg[1]);
    } else if (changed) {
        IOLog("[x1e-sleep] Lid GPIO reconfigured: gpio71 ctl=%#x->%#x gpio92 ctl=%#x->%#x\n",
              old71, gX1ELidPullReg ? gX1ELidPullReg[0] : 0u,
              old92, gX1ELidReg ? gX1ELidReg[0] : 0u);
    }
}

static int x1eReadLidOpenRaw()
{
    x1eEnsureLidGpiosConfigured();
    if (!gX1ELidReg)
        return 1; // 映射失败时按开盖兜底
    return (gX1ELidReg[1] & 1u) != 0u ? 1 : 0;
}

static int x1eLidOpenSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1; (void)arg2;
    int val = x1eReadLidOpenRaw();
    __atomic_store_n(&gX1ELidOpenCached, val, __ATOMIC_RELEASE);
    return sysctl_handle_int(oidp, &val, 0, req);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_lid_open, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eLidOpenSysctl, "I",
                  "X1E G-2b: Lenovo Yoga Slim 7x clamshell hall sensor GPIO 92 (1=open, 0=closed)");

static int x1eLidDiagSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp; (void)arg1; (void)arg2;
    (void)x1eReadLidOpenRaw();
    char buf[160];
    uint32_t cfg92 = gX1ELidReg ? gX1ELidReg[0] : 0u;
    uint32_t io92  = gX1ELidReg ? gX1ELidReg[1] : 0u;
    uint32_t cfg71 = gX1ELidPullReg ? gX1ELidPullReg[0] : 0u;
    uint32_t io71  = gX1ELidPullReg ? gX1ELidPullReg[1] : 0u;
    snprintf(buf, sizeof(buf),
             "m92=%d cfg92=0x%08x io92=0x%08x m71=%d cfg71=0x%08x->0x%08x io71=0x%08x->0x%08x bit0=%u",
             gX1ELidReg ? 1 : 0, cfg92, io92,
             gX1ELidPullReg ? 1 : 0, gX1ELidPullCfgBefore, cfg71, gX1ELidPullIoBefore, io71,
             io92 & 1u);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_lid_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eLidDiagSysctl, "A",
                  "X1E read-only TLMM GPIO 92/71 CFG/IN_OUT diagnostic");

static void x1eLidPollTick(thread_call_param_t, thread_call_param_t)
{
    const int curOpen = x1eReadLidOpenRaw();
    __atomic_store_n(&gX1ELidOpenCached, curOpen, __ATOMIC_RELEASE);
    X1EPlatformShared *shared = x1ePlatformShared();
    if (shared)
        __atomic_store_n(&shared->lidOpen, curOpen ? 1u : 0u, __ATOMIC_RELEASE);

    const bool sleeping = shared && __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE) != 0u;
    if (x1e_sleep_enabled() && (!sleeping || curOpen != 0)) {
        if (IOPMrootDomain *rd = IOService::getPMRootDomain()) {
            if (!gX1ELidPublished && !sleeping) {
                gX1ELidPublished = true;
                gX1ELidReportedState = curOpen;
                gX1ELidCandState = curOpen;
                gX1ELidCandStreak = 0u;
                rd->receivePowerNotification(kIOPMEnableClamshell |
                                             (curOpen ? kIOPMClamshellOpened : kIOPMClamshellClosed));
                IOLog("[x1e-sleep] Clamshell monitor initialized (GPIO92 lid=%d)\n", curOpen);
            } else if (gX1ELidPublished && curOpen != gX1ELidReportedState && (!sleeping || curOpen != 0)) {
                if (curOpen == gX1ELidCandState) {
                    if (++gX1ELidCandStreak >= 3u) { // 150 ms debounce (3 * 50 ms)
                        gX1ELidReportedState = curOpen;
                        gX1ELidCandStreak = 0u;
                        if (curOpen) {
                            rd->receivePowerNotification(kIOPMEnableClamshell | kIOPMClamshellOpened | kIOPMSetValue);
                            IOLog("[x1e-sleep] Lid OPENED -> notifying IOPMrootDomain\n");
                        } else {
                            rd->receivePowerNotification(kIOPMEnableClamshell | kIOPMClamshellClosed);
                            IOLog("[x1e-sleep] Lid CLOSED -> notifying IOPMrootDomain (triggering sleep)\n");
                        }
                    }
                } else {
                    gX1ELidCandState = curOpen;
                    gX1ELidCandStreak = 1u;
                }
            } else {
                gX1ELidCandState = curOpen;
                gX1ELidCandStreak = 0u;
            }
        }
    }

    if (gX1ELidPollCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(50u, kMillisecondScale, &dl);
        thread_call_enter_delayed(gX1ELidPollCall, dl);
    }
}

static bool gX1EMemlatSleepStopped = false;

static inline uint64_t x1eSleepCoordNowMs()
{
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000000ULL;
}

static IOReturn x1eSystemSleepWakeHandler(void *, void *, UInt32 messageType, IOService *,
                                          void *messageArgument, vm_size_t)
{
    X1EPlatformShared *shared = x1ePlatformSharedInit();
    switch (messageType) {
    case kIOMessageCanSystemSleep:
        if (messageArgument)
            acknowledgeSleepWakeNotification(messageArgument);
        return kIOReturnSuccess;
    case kIOMessageSystemWillSleep: {
        const uint64_t tStart = x1eSleepCoordNowMs();
        uint64_t hidMs = 0, gpuMs = 0, cpuMs = 0;
        IOLog("[x1e-sleep] Driver PreSleep coordinator entering\n");
        x1e_klog_sleep_entry(true);
        // A logged power loss had the CPUCP stop answering in the steps below, and only happened with cluster retention on: keep the cores out of it
        x1e_cpuidle_pause();
        x1eSleepStep("deep idle paused");
        if (shared) {
            __atomic_store_n(&shared->systemSleeping, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_or(&shared->sleepQuiesceMask, 1u << 0, __ATOMIC_RELEASE);
            if (auto hidFn = __atomic_load_n(&shared->hidPreSleepFn, __ATOMIC_ACQUIRE)) {
                const uint64_t t0 = x1eSleepCoordNowMs();
                hidFn();
                hidMs = x1eSleepCoordNowMs() - t0;
            }
            x1eSleepStep("hid done");
            if (auto gpuFn = __atomic_load_n(&shared->gpuPreSleepFn, __ATOMIC_ACQUIRE)) {
                const uint64_t t0 = x1eSleepCoordNowMs();
                gpuFn();
                gpuMs = x1eSleepCoordNowMs() - t0;
            }
            x1eSleepStep("gpu done");
            if (auto wifiFn = __atomic_load_n(&shared->wifiPreSleepFn, __ATOMIC_ACQUIRE))
                wifiFn();
        }
        x1e_vpu33::prepareForSystemSleep();
        x1eSleepStep("video done");
        x1e_audio::prepareForSystemSleep();
        x1eSleepStep("audio done");
        x1eAdspPwrLmtsSetStandby(true);
        x1eSleepStep("adsp standby sent");
        x1eAdspSmp2pSetAwake(false);
        x1eSleepStep("adsp sleep state sent");
        __atomic_store_n(&gX1ECpuGovSleeping, 1, __ATOMIC_RELEASE);
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
        x1eInvalidateTypecSnapshotsForPower();
#endif
#if X1E_USB4_HANDOFF
        x1eInvalidateReservedPan();
#endif
        if (gX1ECpuGovCall)
            thread_call_cancel(gX1ECpuGovCall);
        if (gX1ECpuFreqReady) {
            const uint64_t t0 = x1eSleepCoordNowMs();
            int cpuRc = 0;
            for (int i = 0; i < 3; ++i) {
                if (i) IOSleep(20);
                if (x1eCpuFreqSetAllClustersKhz(kX1EOppKhz[0], &cpuRc) == 0) break;
                x1eSleepStep("cpu speed not set, scmi=%d", cpuRc);
            }
            cpuMs = x1eSleepCoordNowMs() - t0;
        }
        x1eSleepStep("cpu at the lowest speed");
        int memlatStopped = 0;
        if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
        if (gX1EMemlatState.running && x1eCpuFreqEnsureMappedLocked()) {
            (void)x1e_memlat::setGroupMinFreqKhz(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                                 x1e_memlat::kHwDdr, 4u, 200000u,
                                                 gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
            for (int i = 0; i < 3 && !memlatStopped; ++i) {
                if (i) IOSleep(20);
                if (x1e_memlat::stopHamoa(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                          gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState) == 0) {
                    gX1EMemlatSleepStopped = true;
                    memlatStopped = 1;
                } else {
                    x1eSleepStep("memory governor not stopped, scmi=%d status=%d",
                                 gX1EMemlatState.lastRc, (int)gX1EMemlatState.lastScmiStatus);
                }
            }
        }
        if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
        if (__atomic_load_n(&gX1EAossCxsdOnly, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&gX1EAossApplied, __ATOMIC_ACQUIRE) == 0u) {
            (void)x1eAossSetCxsdOnly(true);
        }
        x1eSleepStep("memory governor stopped=%d", memlatStopped);
        x1eEcReportSleep(true);
        IOLog("[x1e-sleep] Driver PreSleep coordinator done (total=%llu ms hid=%llu gpu=%llu cpu=%llu memlat_stop=%d)\n",
              x1eSleepCoordNowMs() - tStart, hidMs, gpuMs, cpuMs, memlatStopped);
        x1e_klog_flush_now();
        if (messageArgument)
            acknowledgeSleepWakeNotification(messageArgument);
        return kIOReturnSuccess;
    }
    case kIOMessageSystemWillPowerOn: {
        const uint64_t tStart = x1eSleepCoordNowMs();
        uint64_t cpuMs = 0, gpuMs = 0, hidMs = 0;
        IOLog("[x1e-sleep] Driver PostWake coordinator resuming\n");
        x1eEcReportSleep(false);
        __atomic_store_n(&gX1EBattWakeReapply, 1, __ATOMIC_RELEASE);
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
        x1eInvalidateTypecSnapshotsForPower();
#endif
#if X1E_USB4_HANDOFF
        x1eInvalidateReservedPan();
#endif
        __atomic_store_n(&gX1ECpuGovSleeping, 0, __ATOMIC_RELEASE);
        if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
        if (gX1EMemlatSleepStopped && x1eCpuFreqEnsureMappedLocked()) {
            if (x1e_memlat::startHamoa(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                       gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState) == 0 &&
                gX1EMemlatDdrMinKhz > 200000u) {
                (void)x1e_memlat::setGroupMinFreqKhz(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                                     x1e_memlat::kHwDdr, 4u, gX1EMemlatDdrMinKhz,
                                                     gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
            }
            gX1EMemlatSleepStopped = false;
        }
        if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
        const int gov = __atomic_load_n(&gX1ECpuFreqGov, __ATOMIC_ACQUIRE);
        if (gX1ECpuFreqReady && gov >= 1) {
            const uint64_t t0 = x1eSleepCoordNowMs();
            (void)x1eCpuFreqSetAllClustersKhz(gov == 2 ? gX1ECpuMaxKhz : 2515200u);
            cpuMs = x1eSleepCoordNowMs() - t0;
        }
        if (shared) {
            if (auto gpuFn = __atomic_load_n(&shared->gpuPostWakeFn, __ATOMIC_ACQUIRE)) {
                const uint64_t t0 = x1eSleepCoordNowMs();
                gpuFn();
                gpuMs = x1eSleepCoordNowMs() - t0;
            }
            if (auto hidFn = __atomic_load_n(&shared->hidPostWakeFn, __ATOMIC_ACQUIRE)) {
                const uint64_t t0 = x1eSleepCoordNowMs();
                hidFn();
                hidMs = x1eSleepCoordNowMs() - t0;
            }
            if (auto wifiFn = __atomic_load_n(&shared->wifiPostWakeFn, __ATOMIC_ACQUIRE))
                wifiFn();
            x1eAdspSmp2pSetAwake(true);
            x1eAdspPwrLmtsSetStandby(false);
            x1e_audio::resumeFromSystemSleep();
            x1e_vpu33::resumeFromSystemSleep();
            __atomic_fetch_and(&shared->sleepQuiesceMask, ~(1u << 0), __ATOMIC_RELEASE);
            __atomic_store_n(&shared->systemSleeping, 0u, __ATOMIC_RELEASE);
        }
        if (gov >= 1 && gX1ECpuGovCall) {
            uint64_t dl = 0;
            clock_interval_to_deadline(20u, kMillisecondScale, &dl);
            thread_call_enter_delayed(gX1ECpuGovCall, dl);
        }
        x1e_cpuidle_resume();
        IOLog("[x1e-sleep] Driver PostWake coordinator done (total=%llu ms cpu=%llu gpu=%llu hid=%llu)\n",
              x1eSleepCoordNowMs() - tStart, cpuMs, gpuMs, hidMs);
        x1e_klog_sleep_entry(false);
        if (messageArgument)
            acknowledgeSleepWakeNotification(messageArgument);
        return kIOReturnSuccess;
    }
    case kIOMessageSystemHasPoweredOn: {
        const int lidOpen = x1eReadLidOpenRaw();
        __atomic_store_n(&gX1ELidOpenCached, lidOpen, __ATOMIC_RELEASE);
        if (shared)
            __atomic_store_n(&shared->lidOpen, lidOpen ? 1u : 0u, __ATOMIC_RELEASE);
        if (x1e_sleep_enabled()) {
            if (IOPMrootDomain *rd = IOService::getPMRootDomain()) {
                gX1ELidPublished = true;
                gX1ELidReportedState = lidOpen;
                gX1ELidCandState = lidOpen;
                gX1ELidCandStreak = 0u;
                if (lidOpen) {
                    rd->receivePowerNotification(kIOPMEnableClamshell | kIOPMClamshellOpened | kIOPMSetValue);
                } else {
                    rd->receivePowerNotification(kIOPMEnableClamshell | kIOPMClamshellClosed);
                }
            }
        }
        return kIOReturnSuccess;
    }
    case kIOMessageCanSystemPowerOff:
    case kIOMessageSystemWillPowerOff:
    case kIOMessageSystemWillRestart:
        if (messageArgument)
            acknowledgeSleepWakeNotification(messageArgument);
        return kIOReturnSuccess;
    default:
        return kIOReturnSuccess;
    }
}

static void x1eRegisterCursorSysctls(thread_call_param_t, thread_call_param_t)
{
    if (gX1ECursorSysctlsRegistered)
        return;
    IOLog("XnuDisplay: R1 registering cursor sysctls...\n");
    sysctl_register_oid(&sysctl__debug_x1e_cursor_model);
    sysctl_register_oid(&sysctl__debug_x1e_cursor_test);
    sysctl_register_oid(&sysctl__debug_x1e_cursor_regs);
    sysctl_register_oid(&sysctl__debug_x1e_cursor_fix);
    sysctl_register_oid(&sysctl__debug_x1e_cursor_pipe);
    sysctl_register_oid(&sysctl__debug_x1e_present_latch);
    sysctl_register_oid(&sysctl__debug_x1e_swapwait_release);
    sysctl_register_oid(&sysctl__debug_x1e_relbuf_info);
    sysctl_register_oid(&sysctl__debug_x1e_ftrace_period);
    sysctl_register_oid(&sysctl__debug_x1e_ftrace_publish);
    sysctl_register_oid(&sysctl__debug_x1e_ftrace_enable);
    sysctl_register_oid(&sysctl__debug_x1e_arm64_mm_regs);
    sysctl_register_oid(&sysctl__debug_x1e_input_boost);
    sysctl_register_oid(&sysctl__debug_x1e_io_boost);
    sysctl_register_oid(&sysctl__debug_x1e_dpu_90hz);
    sysctl_register_oid(&sysctl__debug_x1e_dpu_ubwc);
    sysctl_register_oid(&sysctl__debug_x1e_dpu_10bit_test);
    sysctl_register_oid(&sysctl__debug_x1e_surface_fence);
    sysctl_register_oid(&sysctl__debug_x1e_vbl_log);
    if (!gX1EWdogLock) gX1EWdogLock = IOLockAlloc();
    sysctl_register_oid(&sysctl__debug_x1e_boot_wdog);
    sysctl_register_oid(&sysctl__debug_x1e_hb_wdog);
    sysctl_register_oid(&sysctl__debug_x1e_hw_wdog);
    sysctl_register_oid(&sysctl__debug_x1e_edp_aux);
    sysctl_register_oid(&sysctl__debug_x1e_brightness);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_probe);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_khz);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_gov);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_clusters);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_c0_khz);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_c1_khz);
    sysctl_register_oid(&sysctl__debug_x1e_cpufreq_c2_khz);
    sysctl_register_oid(&sysctl__debug_x1e_memlat);
    sysctl_register_oid(&sysctl__debug_x1e_memlat_status);
    sysctl_register_oid(&sysctl__debug_x1e_memlat_ddr_min);
    sysctl_register_oid(&sysctl__debug_x1e_tsens);
    sysctl_register_oid(&sysctl__debug_x1e_tsens_max_mc);
    sysctl_register_oid(&sysctl__debug_x1e_thermal_limit_c);
    gX1EEcLock = IOLockAlloc();
    sysctl_register_oid(&sysctl__debug_x1e_ec_fan);
    sysctl_register_oid(&sysctl__debug_x1e_ec_temp);
    sysctl_register_oid(&sysctl__debug_x1e_ec_mode);
    sysctl_register_oid(&sysctl__debug_x1e_smem_probe);
    sysctl_register_oid(&sysctl__debug_x1e_batt);
    sysctl_register_oid(&sysctl__debug_x1e_batt_limit);
    sysctl_register_oid(&sysctl__debug_x1e_batt_pack);
    sysctl_register_oid(&sysctl__debug_x1e_batt_raw);
    sysctl_register_oid(&sysctl__debug_x1e_smc);
    sysctl_register_oid(&sysctl__debug_x1e_qrtr_probe);
    sysctl_register_oid(&sysctl__debug_x1e_qrtr_services);
    sysctl_register_oid(&sysctl__debug_x1e_qrtr_servloc);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_pas);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_pas_status);
    sysctl_register_oid(&sysctl__debug_x1e_sns_probe);
    sysctl_register_oid(&sysctl__debug_x1e_sns_status);
    sysctl_register_oid(&sysctl__debug_x1e_als_status);
    sysctl_register_oid(&sysctl__debug_x1e_als_inject);
    sysctl_register_oid(&sysctl__debug_x1e_audio_status);
    sysctl_register_oid(&sysctl__debug_x1e_audio_ctrl);
    sysctl_register_oid(&sysctl__debug_x1e_audio_chmask);
    sysctl_register_oid(&sysctl__debug_x1e_audio_regs);
    sysctl_register_oid(&sysctl__debug_x1e_audio_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_audio_sleep_stats);
    sysctl_register_oid(&sysctl__debug_x1e_dpu_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_dpu_sleep_stats);
    sysctl_register_oid(&sysctl__debug_x1e_sleep_quiesce);
    sysctl_register_oid(&sysctl__debug_x1e_board_gdsc_mode);
    sysctl_register_oid(&sysctl__debug_x1e_board_gdsc_stats);
    sysctl_register_oid(&sysctl__debug_x1e_edp_d3_mode);
    sysctl_register_oid(&sysctl__debug_x1e_edp_d3_stats);
    {
        uint32_t dpuSleepArg = x1epower::sleepDefault(1u);
        PE_parse_boot_argn("x1e-dpu-sleep-mode", &dpuSleepArg, sizeof(dpuSleepArg));
        if (dpuSleepArg <= 1u)
            __atomic_store_n(&gX1EDpuSleepMode, dpuSleepArg, __ATOMIC_RELEASE);
        uint32_t gdscArg = x1epower::sleepDefault(2u);
        PE_parse_boot_argn("x1e-board-gdsc", &gdscArg, sizeof(gdscArg));
        if (gdscArg <= 2u)
            __atomic_store_n(&gX1EBoardGdscMode, gdscArg, __ATOMIC_RELEASE);
        uint32_t edpD3Arg = x1epower::sleepDefault(2u);
        PE_parse_boot_argn("x1e-edp-d3", &edpD3Arg, sizeof(edpD3Arg));
        if (edpD3Arg <= 2u) {
            __atomic_store_n(&gX1EEdpD3Mode, edpD3Arg, __ATOMIC_RELEASE);
            gX1EEdpD3Enable = (edpD3Arg >= 2u) ? 1u : 0u;
        }
    }
    x1e_audio::startIfEnabled();
    sysctl_register_oid(&sysctl__debug_x1e_vtpv_status);
    sysctl_register_oid(&sysctl__debug_x1e_vtpv_enable);
    sysctl_register_oid(&sysctl__debug_x1e_vtpv_armio_compat);
    sysctl_register_oid(&sysctl__debug_x1e_vpu_status);
    sysctl_register_oid(&sysctl__debug_x1e_vpu_ctrl);
    sysctl_register_oid(&sysctl__debug_x1e_vpu_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_vpu_sleep_stats);
    sysctl_register_oid(&sysctl__debug_x1e_video_idle_ms);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_pwr_lmts_mode);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_pwr_lmts_stats);
    sysctl_register_oid(&sysctl__debug_x1e_ec_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_ec_sleep_stats);
    if (!gX1EAossQmpLock)
        gX1EAossQmpLock = IOLockAlloc();
    {
        uint32_t aossCxsdArg = 0u;
        if (PE_parse_boot_argn("x1e-aoss-cxsd-only", &aossCxsdArg, sizeof(aossCxsdArg)) && aossCxsdArg <= 1u)
            __atomic_store_n(&gX1EAossCxsdOnly, aossCxsdArg, __ATOMIC_RELEASE);
    }
    sysctl_register_oid(&sysctl__debug_x1e_aoss_cxsd_only);
    sysctl_register_oid(&sysctl__debug_x1e_aoss_qmp_stats);
    {
        uint32_t edpPwrArg = 1u;
        if (PE_parse_boot_argn("x1e-edp-pwr-sleep", &edpPwrArg, sizeof(edpPwrArg)) && edpPwrArg <= 2u)
            __atomic_store_n(&gX1EEdpPwrSleep, edpPwrArg, __ATOMIC_RELEASE);
        uint32_t smp2pArg = x1epower::sleepDefault(1u);
        PE_parse_boot_argn("x1e-adsp-smp2p-sleep", &smp2pArg, sizeof(smp2pArg));
        if (smp2pArg <= 1u)
            __atomic_store_n(&gX1EAdspSmp2pSleep, smp2pArg, __ATOMIC_RELEASE);
        uint32_t dispccSleepArg = x1epower::sleepDefault(2u);
        PE_parse_boot_argn("x1e-dispcc-sleep-mode", &dispccSleepArg, sizeof(dispccSleepArg));
        if (dispccSleepArg <= 2u)
            __atomic_store_n(&gX1EDispccSleepMode, dispccSleepArg, __ATOMIC_RELEASE);
        __atomic_store_n(&gX1EPwrLmtsMode, x1epower::sleepDefault(1u), __ATOMIC_RELEASE);
        if (x1epower::sleepDefault(1u))
            x1e_vpu33::setSleepMode(1u);
    }
    sysctl_register_oid(&sysctl__debug_x1e_edp_pwr_sleep);
    sysctl_register_oid(&sysctl__debug_x1e_edp_pwr_stats);
    sysctl_register_oid(&sysctl__debug_x1e_edp_diag);
    sysctl_register_oid(&sysctl__debug_x1e_edp_pwr_flags);
    sysctl_register_oid(&sysctl__debug_x1e_edp_pwr_kick);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_smp2p_sleep);
    sysctl_register_oid(&sysctl__debug_x1e_adsp_smp2p_stats);
    sysctl_register_oid(&sysctl__debug_x1e_cxsd_blockers);
    sysctl_register_oid(&sysctl__debug_x1e_dispcc_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_typec_status);
    sysctl_register_oid(&sysctl__debug_x1e_typec_log);
    sysctl_register_oid(&sysctl__debug_x1e_flip_status);
    sysctl_register_oid(&sysctl__debug_x1e_typec_pan);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_status);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_ctrl);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_edid);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_dpudump);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_mirror_opt);
    int dpAuto = 0;
    if (PE_parse_boot_argn("x1e-dp-auto", &dpAuto, sizeof(dpAuto)) && dpAuto >= 1 && dpAuto <= 3)
        __atomic_store_n(&gX1EDp0Auto, dpAuto, __ATOMIC_RELEASE);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_port);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_changes);
    sysctl_register_oid(&sysctl__debug_x1e_dp_clocks);
    sysctl_register_oid(&sysctl__debug_x1e_dp0_auto);
    sysctl_register_oid(&sysctl__debug_x1e_dp_extend);
    sysctl_register_oid(&sysctl__debug_x1e_dp_irq);
    sysctl_register_oid(&sysctl__debug_x1e_dp_rates);
    sysctl_register_oid(&sysctl__debug_x1e_dp_fast);
    sysctl_register_oid(&sysctl__debug_x1e_dp_touch);
    sysctl_register_oid(&sysctl__debug_x1e_dp_usb);
    {
        uint32_t typecPan = 0;
        PE_parse_boot_argn("x1e-typec-pan", &typecPan, sizeof(typecPan));
        if (typecPan > 3u) typecPan = 2u;
        gX1EUcsiDeferred = typecPan == 3u;
        __atomic_store_n(&gX1ETypecPanEnable, static_cast<int32_t>(typecPan), __ATOMIC_RELEASE);
    }
    x1e_vtpv::publish();
    sysctl_register_oid(&sysctl__debug_x1e_fastrpc_start);
    sysctl_register_oid(&sysctl__debug_x1e_fastrpc_status);
    x1eAlsPublishStart();
    sysctl_register_oid(&sysctl__debug_x1e_lid_open);
    sysctl_register_oid(&sysctl__debug_x1e_lid_diag);
    gX1ELidSysctlRegistered = true;
    (void)x1eReadLidOpenRaw();
    if (!gX1ESleepNotifier)
        gX1ESleepNotifier = registerPrioritySleepWakeInterest(x1eSystemSleepWakeHandler, nullptr, nullptr);
    if (!gX1ELidPollCall)
        gX1ELidPollCall = thread_call_allocate(x1eLidPollTick, nullptr);
    if (gX1ELidPollCall)
        x1eLidPollTick(nullptr, nullptr);
    {
        uint32_t battMode = 0;
        uint32_t qrtrProbe = 0;
        uint32_t qrtrServloc = 1;
        uint32_t adspPas = 0;
        PE_parse_boot_argn("x1e-batt", &battMode, sizeof(battMode));
        PE_parse_boot_argn("x1e-qrtr-probe", &qrtrProbe, sizeof(qrtrProbe));
        PE_parse_boot_argn("x1e-qrtr-servloc", &qrtrServloc, sizeof(qrtrServloc));
        PE_parse_boot_argn("x1e-adsp-pas", &adspPas, sizeof(adspPas));
        __atomic_store_n(&gX1EQrtrServloc, qrtrServloc ? 1 : 0, __ATOMIC_RELEASE);
        x1e_adsp_pas::registerCallbacks(x1eAdspPauseGlinkCb, x1eAdspResumeGlinkCb, nullptr);
        if (qrtrProbe >= 1u) {
            gX1EQrtrEnabled = true;
        }
        if (battMode >= 1u || qrtrProbe >= 1u) {
            if (!gX1EBattLock) gX1EBattLock = IOLockAlloc();
            if (gX1EBattLock) IOLockLock(gX1EBattLock);
            int brc = x1eBattStartLocked();
            if (gX1EBattLock) IOLockUnlock(gX1EBattLock);
            IOLog("X1EBattery: boot-init rc=%d (qrtrProbe=%u servloc=%u)\n", brc, qrtrProbe, qrtrServloc);
            if (brc == 0) x1e_frpc::gFrpc.autoStartEnabled = true;
            if (brc == 0 && !gX1EAlsFastRpcCall)
                gX1EAlsFastRpcCall = thread_call_allocate(x1eAlsFastRpcStart, nullptr);
            if (brc == 0 && gX1EAlsFastRpcCall) {
                uint64_t dl = 0;
                clock_interval_to_deadline(3000, kMillisecondScale, &dl);
                thread_call_enter_delayed(gX1EAlsFastRpcCall, dl);
            }
        }
        if (adspPas == 1u || adspPas == 2u) {
            int prc = x1e_adsp_pas::triggerMode(static_cast<int>(adspPas));
            IOLog("[x1e-adsp-pas] boot-init mode=%u rc=%d\n", adspPas, prc);
        }
    }
    {
        uint32_t ib = 1u;
        PE_parse_boot_argn("x1e-input-boost", &ib, sizeof(ib));
        __atomic_store_n(&gX1EInputBoost, (ib != 0u) ? 1 : 0, __ATOMIC_RELEASE);
        if (X1EPlatformShared *shared = x1ePlatformSharedInit()) {
            __atomic_store_n(&shared->inputBoostDisabled, (ib != 0u) ? 0u : 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->wakeCpuGovFn, x1eWakeCpuGovAsync, __ATOMIC_RELEASE);
        }
    }
    {
        uint32_t cfMode = 0;
        PE_parse_boot_argn("x1e-cpufreq", &cfMode, sizeof(cfMode));
        if (cfMode >= 1u) {
            if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
            if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
            char cfBuf[384] = {};
            int cfrc = x1eCpuFreqProbeLocked(cfBuf, sizeof(cfBuf));
            if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
            if (gX1EDisplay) gX1EDisplay->setProperty("X1ECpuFreqProbe", cfBuf);
            IOLog("X1ECpuFreq: boot-init rc=%d %s\n", cfrc, cfBuf);
            if (cfrc == 0 && (cfMode == 1u || cfMode == 2u || cfMode == 3u)) {
                if (cfMode == 2u || cfMode == 1u)
                    (void)x1eCpuFreqSetAllClustersKhz(gX1ECpuMaxKhz);
                __atomic_store_n(&gX1ECpuFreqGov, static_cast<int>(cfMode), __ATOMIC_RELEASE);
                if (!gX1ECpuGovCall)
                    gX1ECpuGovCall = thread_call_allocate(x1eCpuGovTick, nullptr);
                if (gX1ECpuGovCall) {
                    uint64_t dl = 0;
                    clock_interval_to_deadline((cfMode == 3u) ? 50u : 500u, kMillisecondScale, &dl);
                    thread_call_enter_delayed(gX1ECpuGovCall, dl);
                }
            }
        }
    }
    {
        uint32_t mlMode = 0u;
        PE_parse_boot_argn("x1e-memlat", &mlMode, sizeof(mlMode));
        if (!gX1ECpuFreqLock) gX1ECpuFreqLock = IOLockAlloc();
        if (gX1ECpuFreqLock) IOLockLock(gX1ECpuFreqLock);
        int mlrc = 0;
        char mlBuf[384] = {};
        if (x1eCpuFreqEnsureMappedLocked()) {
            if (mlMode >= 1u) {
                mlrc = x1e_memlat::startHamoa(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                              gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState,
                                              x1e_memlat::kSampleMsDefault, x1eDetectedTopology().physMask);
                if (mlrc == 0) {
                    (void)x1e_memlat::queryAllCurFreqs(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                                       gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
                }
            } else {
                mlrc = x1e_memlat::probeVersion(gX1ECpucpTxBase, gX1EScmiShmemBase,
                                                gX1EScmiToken, x1eAuxDelayUs, gX1EMemlatState);
            }
        } else {
            mlrc = ENOMEM;
        }
        x1eMemlatFormatStatusLocked(mlBuf, sizeof(mlBuf));
        if (gX1ECpuFreqLock) IOLockUnlock(gX1ECpuFreqLock);
        if (gX1EDisplay) gX1EDisplay->setProperty("X1EMemlat", mlBuf);
        IOLog("X1EMemlat: boot-init mode=%u rc=%d %s\n", mlMode, mlrc, mlBuf);
    }
    gX1ECursorSysctlsRegistered = true;
    IOLog("XnuDisplay: R1 cursor sysctls registered (debug.x1e_cursor_model / _test / _regs / x1e_dpu_90hz)\n");
}

static void x1eDpu90HzThreadCall(thread_call_param_t p0, thread_call_param_t p1)
{
    auto *display = static_cast<XnuDisplay *>(p0);
    if (display)
        display->runDpu90HzSwitchAsync(reinterpret_cast<uintptr_t>(p1) != 0);
}

bool x1e_typec_dp::raiseDisplayRails()
{
    using namespace x1e_vpu33;
    X1ERpmhLockGuard guard;
    MmioWin database{}, rsc{};
    if (!database.open(kCmdDbPhys, kCmdDbSize, kIOMapInhibitCache)) return false;
    auto *copy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
    if (!copy) { database.close(); return false; }
    for (uint32_t at = 0; at < kCmdDbSize; at += 4u) {
        const uint32_t word = database.rd32(at);
        memcpy(copy + at, &word, 4u);
    }
    database.close();
    static const char *const names[2] = {"mxc.lvl", "mmcx.lvl"};
    uint32_t addresses[2] = {}, levels[2] = {};
    bool found = true;
    for (uint32_t index = 0; index < 2u; ++index) {
        QcomRpmhResource rail{};
        found = found && !qcom_cmd_db_find(copy, kCmdDbSize, names[index], &rail) &&
                !qcom_rpmh_level_index(&rail, 0xFFFFFFFFu, &levels[index]);
        addresses[index] = rail.address;
    }
    IOFree(copy, kCmdDbSize);
    if (!found || !rsc.open(kAppsRscPhys, kAppsRscSize, kIOMapInhibitCache)) return false;
    const bool done = sendRpmhActiveBatch(rsc, qcom_rsc_layout(rsc.rd32(0)), 1u, addresses, levels, 2u);
    rsc.close();
    IOLog("X1EDp: display rails mxc=%u mmcx=%u done=%d\n", levels[0], levels[1], done ? 1 : 0);
    return done;
}

#include "X1EExternalDisplay.h"

bool XnuDisplay::start(IOService *provider)
{
    if (fPanel) return startExternalHead(provider);
#if X1E_USB4_HANDOFF
    uint32_t portMask = 0;
    PE_parse_boot_argn("x1e-usb4", &portMask, sizeof(portMask));
    gX1EUsb4Enabled = portMask != 0u;
    gX1EDpConnectors.reserved = x1e_usb4::reserveAtBoot(portMask);
    // 旧的单口实验保留到重启。多口模式下由 USB4 驱动在接管某个口时申请、关闭后归还（X1EUsb4PortClaimV1），
    // 其余时间该口可以走 DP Alt Mode。以前这里把掩码内的口永久划走，三口 USB4 一开，外接显示器就全部失效。
    gX1EDpConnectors.reservedMask = gX1EDpConnectors.reserved ? portMask : 0u;
    setProperty("X1EUsb4PortArbitration", gX1EDpConnectors.reserved ? "reserved" : "dynamic");
    if (gX1EDpConnectors.reserved || gX1EDpConnectors.reservedMask != 0u) {
        setProperty("X1EUsb4DisplayReserved", true);
        setProperty("X1EUsb4DisplayPort", (unsigned long long)x1e_usb4::kReservedPort, 32);
        setProperty("X1EUsb4DisplayReservedMask", (unsigned long long)gX1EDpConnectors.reservedMask, 32);
    }
#endif
    (void)x1ePlatformSharedInit();
    fRefreshHz = 90;
    PE_parse_boot_argn("droidvm-display-hz", &fRefreshHz, sizeof(fRefreshHz));
    if (fRefreshHz < 30 || fRefreshHz > 240)
        fRefreshHz = 90;
    fHostMaxHz = fRefreshHz;
    PE_parse_boot_argn("x1e-dpu-90hz", &fDpu90HzMode, sizeof(fDpu90HzMode));
    PE_parse_boot_argn("x1e-dpu-90hz-min-mhz", &fDpu90HzMinMilliHz, sizeof(fDpu90HzMinMilliHz));
    PE_parse_boot_argn("x1e-dpu-90hz-max-mhz", &fDpu90HzMaxMilliHz, sizeof(fDpu90HzMaxMilliHz));
    if (fDpu90HzMinMilliHz > fDpu90HzMaxMilliHz) {
        fDpu90HzMinMilliHz = 89900u;
        fDpu90HzMaxMilliHz = 90100u;
    }
    fDpuCtlLock = IOLockAlloc();
    fDpu90HzCall = thread_call_allocate(x1eDpu90HzThreadCall, this);
    if (fDpu90HzMode == 1u)
        fDpu90HzPending = true;
    fVBLHold = 0;
    PE_parse_boot_argn("xnudisplay-vbl-hold", &fVBLHold, sizeof(fVBLHold));
    {
        uint32_t early = 0;   // PE_parse_boot_argn stores a number's value, not its text
        fWaitSeed = PE_parse_boot_argn("xcm-early-scheduled", &early, sizeof(early)) && early == 1;
        uint32_t zero = 0;
        fZeroCopy = fWaitSeed && PE_parse_boot_argn("xcm-zero-copy", &zero, sizeof(zero)) && zero == 1;
        uint32_t inval = 0;
        fInvalLines = PE_parse_boot_argn("x1e-disp-inval", &inval, sizeof(inval)) && inval == 1;
        IOLog("XnuDisplay: zero-copy scanout %s (src-inval %s)\n",
              fZeroCopy ? "on (frames XnuCpuMetal publishes go to the host as GPU buffers)" : "off",
              fInvalLines ? "on" : "off/coherent");
        IOLog("XnuDisplay: main frames copied %s\n", fWaitSeed ? "once their surface is written back (xcm-early-scheduled)" : "at the swap");
    }
    IOLog("XnuDisplay: swap info of early main frames %s\n", fVBLHold ? "held to the next VBL" : "sent at once");
    {
        uint32_t trace = 0;
        PE_parse_boot_argn("x1e-ftrace", &trace, sizeof(trace));
        if (trace) {
            fTrace = static_cast<FrameTraceRecord *>(IOMalloc(kTraceRecords * sizeof(FrameTraceRecord)));
            if (fTrace)
                bzero(fTrace, kTraceRecords * sizeof(FrameTraceRecord));
            fTraceOn = fTrace != nullptr;
        }
        int tracePeriod = 0;
        if (PE_parse_boot_argn("x1e-ftrace-period", &tracePeriod, sizeof(tracePeriod)) &&
            tracePeriod >= 0 && tracePeriod <= 60) {
            gX1EFtracePeriod = tracePeriod;
        }
        if (gX1EFtracePeriod > 0) {
            IOLog("XnuDisplay: frame trace %s (auto-publish every %d s)\n",
                  fTraceOn ? "on (X1EFrameTrace)" : "off", gX1EFtracePeriod);
        } else {
            IOLog("XnuDisplay: frame trace %s (on-demand via sysctl debug.x1e_ftrace_publish=1)\n",
                  fTraceOn ? "on (X1EFrameTrace)" : "off");
        }
    }
    if (getPlatform()->getConsoleInfo(&fVideo) != kIOReturnSuccess || !fVideo.v_baseAddr || fVideo.v_depth != 32) {
        IOLog("XnuDisplay: no 32-bit boot framebuffer (base %#lx depth %lu)\n", fVideo.v_baseAddr, fVideo.v_depth);
        return false;
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(fVideo.v_baseAddr & ~3UL, fVideo.v_rowBytes * fVideo.v_height,
                                                                         kIODirectionInOut);
    if (memory) {
        // Bare-metal X1E80100 UEFI GOP framebuffer: write-only Write-Combining mapping.
        // Gunyah EL2 maps 0xe4800000 non-cacheable, so never read from fScanout; diff against
        // cacheable RAM fShadow and write only changed pixel spans to fScanout.
        fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        memory->release();
    }
    if (!fScanoutMap) {
        IOLog("XnuDisplay: cannot map the framebuffer at %#lx\n", fVideo.v_baseAddr);
        return false;
    }
    fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
    uint32_t scale = 2;
    PE_parse_boot_argn("x1e-scale", &scale, sizeof(scale));
    if (scale != 2 || fVideo.v_width < 1600 || (fVideo.v_width & 1) || (fVideo.v_height & 1))
        scale = 1;
    fRenderScale = scale;
    fRenderWidth = static_cast<uint32_t>(fVideo.v_width / fRenderScale);
    fRenderHeight = static_cast<uint32_t>(fVideo.v_height / fRenderScale);
    PE_parse_boot_argn("x1e-notch-mode", &fNotchMode, sizeof(fNotchMode));
    fPanelWidth = fRenderWidth;
    fPanelHeight = fRenderHeight;
    if (fNotchMode == 1u && fRenderWidth == 2944u && fRenderHeight == 1840u) {
        fPanelWidth = 2944u;
        fPanelHeight = 1934u;
    } else if (fNotchMode == 2u && fRenderWidth == 2944u && fRenderHeight == 1840u) {
        fPanelWidth = 3024u;
        fPanelHeight = 1986u;
    }
    IOLog("XnuDisplay: notch-mode=%u -> panel %ux%u (phys render %ux%u)\n",
          fNotchMode, fPanelWidth, fPanelHeight, fRenderWidth, fRenderHeight);
    fShadowSize = static_cast<size_t>(fRenderWidth) * static_cast<size_t>(fRenderHeight) * 4u;
    fShadow = static_cast<uint8_t *>(IOMalloc(fShadowSize));
    fSwCursor = static_cast<uint32_t *>(IOMalloc(128u * 128u * 4u));
    fScanoutLock = IOLockAlloc();
    IOLog("XnuDisplay: scanout %#lx %lux%lu row %lu -> render %ux%u (scale %ux, WC + %s + sw-cursor)\n",
          fVideo.v_baseAddr, fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes,
          fRenderWidth, fRenderHeight, fRenderScale, fShadow ? "RAM shadow dirty-span" : "direct");
    // Clear to a solid colour until the first frame: the boot console's text goes away and the screen shows that this mapping reaches it.
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = 0xff203050;
    }
    if (fShadow) {
        auto *spx = reinterpret_cast<uint32_t *>(fShadow);
        for (size_t i = 0, n = static_cast<size_t>(fRenderWidth) * fRenderHeight; i < n; i++)
            spx[i] = 0xff203050;
    }
    __builtin_arm_dsb(0xf);
    unsigned useGpu = 0;   // bare-metal GOP scanout: no virtio-gpu
    PE_parse_boot_argn("droidvm-display-virtio-gpu", &useGpu, sizeof(useGpu));
    if (useGpu) {
        const char *why = fGpu.start();
        if (!why && (fGpu.features() & 0x48) != 0x48)
            why = "no guest-handle blobs";
        if (!why)
            fEntries = static_cast<VirtioGpuEntry *>(IOMalloc(VirtioGpu::kMaxEntries * sizeof(VirtioGpuEntry)));
        if (!why && !fEntries)
            why = "no page list";
        IOLog("XnuDisplay: virtio-gpu scanout %s%s (features %#llx)\n", why ? "off: " : "on", why ? why : "", fGpu.features());
        if (why)
            fGpu = VirtioGpu();
        DroidVMVirtioGpu::selftest3D();   // vgpu-selftest=1: one DRM context through the host's drm2kgsl
    }
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    if (!fCopyLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        IOLog("XnuDisplay: no copy thread\n");
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        OSSafeReleaseNULL(fDpuMap);
    fDpuMdp = nullptr;
    fDpuVsyncActive = false;
    OSSafeReleaseNULL(fScanoutMap);
        return false;
    }
    {
        thread_precedence_policy_data_t policy = { 31 };
        thread_policy_set(copier, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy), THREAD_PRECEDENCE_POLICY_COUNT);
    }
    thread_deallocate(copier);
    fStripeLock = IOLockAlloc();
    if (fStripeLock && fRenderWidth > 0 && fRenderHeight > 0) {
        const uint32_t maxSrcW = (fPanelWidth > fVideo.v_width) ? fPanelWidth : static_cast<uint32_t>(fVideo.v_width);
        fWorkerSrcLineBytes = static_cast<size_t>(maxSrcW) * sizeof(uint32_t);
        fRowDirtyX0 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        fRowDirtyX1 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        fPendingDirtyX0 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        fPendingDirtyX1 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        fFlushDirtyX0 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        fFlushDirtyX1 = static_cast<uint16_t *>(IOMalloc(static_cast<size_t>(fRenderHeight) * sizeof(uint16_t)));
        if (fPendingDirtyX0 && fPendingDirtyX1) {
            bzero(fPendingDirtyX0, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
            bzero(fPendingDirtyX1, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        }
        bool allocOk = (fRowDirtyX0 != nullptr && fRowDirtyX1 != nullptr &&
                        fPendingDirtyX0 != nullptr && fPendingDirtyX1 != nullptr &&
                        fFlushDirtyX0 != nullptr && fFlushDirtyX1 != nullptr);
        for (uint32_t i = 0; i < kCopyStripes; i++) {
            fWorkerRowBuf[i] = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(fRenderWidth) * sizeof(uint64_t)));
            fWorkerLine[i] = static_cast<uint32_t *>(IOMalloc(static_cast<size_t>(fRenderWidth) * sizeof(uint32_t)));
            fWorkerSrcLine[i] = static_cast<uint32_t *>(IOMalloc(fWorkerSrcLineBytes));
            if (!fWorkerRowBuf[i] || !fWorkerLine[i] || !fWorkerSrcLine[i])
                allocOk = false;
        }
        if (allocOk) {
            for (uint32_t i = 1; i < kCopyStripes; i++) {
                fStripeArgs[i] = { this, i };
                thread_t wt = nullptr;
                if (kernel_thread_start(stripeWorkerMain, &fStripeArgs[i], &wt) == KERN_SUCCESS) {
                    thread_precedence_policy_data_t policy = { 15 };
                    thread_policy_set(wt, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy), THREAD_PRECEDENCE_POLICY_COUNT);
                    thread_deallocate(wt);
                    fStripeWorkersRunning++;
                }
            }
            IOLog("XnuDisplay: parallel WC scanout enabled (%u stripes, L1 burst src cache)\n", fStripeWorkersRunning + 1u);
        }
    }
    // Only expose an independent hardware cursor plane when virtio-gpu is active.
    // On bare-metal GOP scanout, omit CursorPlane so WindowServer composites the cursor into the main surface.
    if (useGpu)
        setProperty("CursorPlane", 1ULL, 32);
    // Read when the service is registered, which the superclass does; see x1ePlatformSleepAction().
    setProperty("IOPlatformSleepAction", 1ULL, 32);
    setProperty("IOPlatformWakeAction", 1ULL, 32);
    if (!IOMobileFramebufferLegacy::start(provider)) {
        IOLog("XnuDisplay: IOMobileFramebufferLegacy::start failed\n");
        stopCopies();
        OSSafeReleaseNULL(fDpuMap);
    fDpuMdp = nullptr;
    fDpuVsyncActive = false;
    OSSafeReleaseNULL(fScanoutMap);
        return false;
    }
    IOLog("XnuDisplay: started, display %ux%u at %u Hz\n", display_width(), display_height(), fRefreshHz);
    initDpuVsync();
    {
        int model = 0, test = 0, fix = 0;
        if (PE_parse_boot_argn("x1e-cursor-model", &model, sizeof(model)) && model >= 0 && model <= 4)
            gX1ECursorModel = model;
        if (PE_parse_boot_argn("x1e-cursor-fix", &fix, sizeof(fix)) && fix >= 0 && fix <= 127)
            gX1ECursorFix = fix;
        if (PE_parse_boot_argn("x1e-cursor-test", &test, sizeof(test)) && test >= 0 && test <= 2)
            gX1ECursorTest = test;
        int latch = 1;
        if (PE_parse_boot_argn("x1e-present-latch", &latch, sizeof(latch)) && latch >= 0 && latch <= 1)
            gX1EPresentLatch = latch;
        int relbuf = 1;
        if (PE_parse_boot_argn("x1e-relbuf-info", &relbuf, sizeof(relbuf)) && relbuf >= 0 && relbuf <= 1)
            gX1ERelbufInfo = relbuf;
        int surfFence = 1;
        if (PE_parse_boot_argn("x1e-surface-fence", &surfFence, sizeof(surfFence)) && surfFence >= 0 && surfFence <= 1)
            gX1ESurfaceFence = surfFence;
        int vblLog = 0;
        if (PE_parse_boot_argn("x1e-vbl-log", &vblLog, sizeof(vblLog)) && vblLog >= 0 && vblLog <= 1)
            gX1EVblLog = vblLog;
        if (gX1ERelbufInfo)
            setProperty("SupportRelbufInfoCb", 1ULL, 32);
        IOLog("XnuDisplay: R2 present latch %s, RelbufInfo %s\n",
              gX1EPresentLatch ? "on (main swaps complete once their DPU flip latched)" : "off",
              gX1ERelbufInfo ? "on" : "off");
        gX1EDisplay = this;
        if (!gX1ECursorSysctlCall)
            gX1ECursorSysctlCall = thread_call_allocate(x1eRegisterCursorSysctls, nullptr);
        if (gX1ECursorSysctlCall && !gX1ECursorSysctlsRegistered) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(20, kSecondScale, &deadline);
            thread_call_enter_delayed(gX1ECursorSysctlCall, deadline);
        }
        if (gX1ECursorTest)
            cursorKnobChanged();
        IOLog("XnuDisplay: R1 cursor knobs: debug.x1e_cursor_model=%d debug.x1e_cursor_test=%d\n", gX1ECursorModel, gX1ECursorTest);
    }
    if (gX1ESecondPort && !createExternalHead(provider)) {
        provider->setProperty("DisplayPortCount", 1ULL, 32);
        gX1ESecondPort = false;
        __atomic_store_n(&gX1EExtend, 0, __ATOMIC_RELEASE);
        IOLog("XnuDisplay: external head unavailable, using mirror\n");
    }
    if (IORegistryEntry *gpuNode = IORegistryEntry::fromPath("/arm-io/gpu", gIODTPlane)) {
        OSData *compat = OSDynamicCast(OSData, gpuNode->getProperty("compatible"));
        IOLog("XnuDisplay: DT /arm-io/gpu found, compat=%s\n",
              (compat && compat->getLength() > 0) ? static_cast<const char *>(compat->getBytesNoCopy()) : "<none>");
        gpuNode->release();
    } else {
        IOLog("XnuDisplay: DT /arm-io/gpu NOT FOUND in gIODTPlane!\n");
    }
    return true;
}

void XnuDisplay::stop(IOService *provider)
{
    if (fExternalHead) {
        fExternalHead->terminate(kIOServiceSynchronous);
        OSSafeReleaseNULL(fExternalHead);
    }
    X1EBacklight *bl = __atomic_exchange_n(&fBacklight, (X1EBacklight *)nullptr, __ATOMIC_ACQ_REL);
    if (bl) {
        bl->terminate();
        bl->release();
    }
    if (gX1EDisplay == this) {
        if (gX1ECursorSysctlCall)
            thread_call_cancel_wait(gX1ECursorSysctlCall);
        if (gX1ECursorSysctlsRegistered) {
            sysctl_unregister_oid(&sysctl__debug_x1e_cursor_model);
            sysctl_unregister_oid(&sysctl__debug_x1e_cursor_test);
            sysctl_unregister_oid(&sysctl__debug_x1e_cursor_regs);
            sysctl_unregister_oid(&sysctl__debug_x1e_cursor_fix);
            sysctl_unregister_oid(&sysctl__debug_x1e_cursor_pipe);
            sysctl_unregister_oid(&sysctl__debug_x1e_present_latch);
            sysctl_unregister_oid(&sysctl__debug_x1e_swapwait_release);
            sysctl_unregister_oid(&sysctl__debug_x1e_relbuf_info);
            sysctl_unregister_oid(&sysctl__debug_x1e_ftrace_period);
            sysctl_unregister_oid(&sysctl__debug_x1e_ftrace_publish);
            sysctl_unregister_oid(&sysctl__debug_x1e_ftrace_enable);
            sysctl_unregister_oid(&sysctl__debug_x1e_arm64_mm_regs);
            sysctl_unregister_oid(&sysctl__debug_x1e_input_boost);
            sysctl_unregister_oid(&sysctl__debug_x1e_io_boost);
            sysctl_unregister_oid(&sysctl__debug_x1e_dpu_90hz);
            sysctl_unregister_oid(&sysctl__debug_x1e_surface_fence);
            sysctl_unregister_oid(&sysctl__debug_x1e_vbl_log);
            if (gX1ELidSysctlRegistered) {
                sysctl_unregister_oid(&sysctl__debug_x1e_lid_open);
                sysctl_unregister_oid(&sysctl__debug_x1e_lid_diag);
                gX1ELidSysctlRegistered = false;
            }
            gX1ECursorSysctlsRegistered = false;
        }
        if (gX1ELidPollCall) {
            thread_call_cancel_wait(gX1ELidPollCall);
            thread_call_free(gX1ELidPollCall);
            gX1ELidPollCall = nullptr;
        }
        gX1ELidPullReg = nullptr;
        OSSafeReleaseNULL(gX1ELidPullMap);
        gX1ELidReg = nullptr;
        OSSafeReleaseNULL(gX1ELidMap);
        if (gX1ESleepNotifier) {
            gX1ESleepNotifier->remove();
            gX1ESleepNotifier = nullptr;
        }
        gX1EDisplay = nullptr;
    }
    if (fDpu90HzCall) {
        thread_call_cancel_wait(fDpu90HzCall);
        thread_call_free(fDpu90HzCall);
        fDpu90HzCall = nullptr;
    }
    if (fDpuCtlLock && !fPanel) {
        IOLockFree(fDpuCtlLock);
        fDpuCtlLock = nullptr;
    }
    OSSafeReleaseNULL(fDpuVbifMap);
    IOMobileFramebufferLegacy::stop(provider);
    stopCopies();
    releaseSurfaceMaps();
    OSSafeReleaseNULL(fDrm);
    for (ScanoutResource &resource : fResources)
        releaseResource(resource);
    if (fEntries)
        IOFree(fEntries, VirtioGpu::kMaxEntries * sizeof(VirtioGpuEntry));
    fEntries = nullptr;
    if (fHalfToByte)
        IOFree(fHalfToByte, 16384);
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, fVideo.v_width * 4);
    if (fXMap)
        IOFree(fXMap, fVideo.v_width * 4);
    fHalfToByte = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fXMap = nullptr;
    fXMapSourceWidth = 0;
    if (fShown)
        reinterpret_cast<OSObject *>(fShown)->release();
    fShown = nullptr;
    if (fCursorResource) {
        DroidVMVirtioGpu::cursor(0, 0, 0, 0, 0, true);
        DroidVMVirtioGpu::unref(fCursorResource);
    }
    OSSafeReleaseNULL(fCursorPixels);
    if (fCursorSurface)
        reinterpret_cast<OSObject *>(fCursorSurface)->release();
    fCursorSurface = nullptr;
    OSSafeReleaseNULL(fDpuMap);
    fDpuMdp = nullptr;
    fDpuVsyncActive = false;
    OSSafeReleaseNULL(fScanoutMap);
    fScanout = nullptr;
    if (fShadow) {
        IOFree(fShadow, fShadowSize);
        fShadow = nullptr;
        fShadowSize = 0;
    }
    if (fSwCursor) {
        IOFree(fSwCursor, 128u * 128u * 4u);
        fSwCursor = nullptr;
    }
    fTraceOn = false;
    if (fTrace) {
        IOFree(fTrace, kTraceRecords * sizeof(FrameTraceRecord));
        fTrace = nullptr;
    }
    if (fScanoutLock) {
        IOLockFree(fScanoutLock);
        fScanoutLock = nullptr;
    }
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool XnuDisplay::start_hardware()
{
    if (!createDisplayAttributes())
        return false;
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        IOLog("XnuDisplay: Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    fVBL->enable();
    fDpuVblSource = IOInterruptEventSource::interruptEventSource(this, vblIrqAction);
    if (fDpuVblSource) {
        if (getWorkLoop()->addEventSource(fDpuVblSource) == kIOReturnSuccess) {
            fDpuVblSource->enable();
        } else {
            OSSafeReleaseNULL(fDpuVblSource);
        }
    }
    fDpuRefreshGate = IOCommandGate::commandGate(this);
    if (fDpuRefreshGate) {
        if (getWorkLoop()->addEventSource(fDpuRefreshGate) == kIOReturnSuccess) {
            fDpuRefreshGate->enable();
        } else {
            OSSafeReleaseNULL(fDpuRefreshGate);
        }
    }
    if (fWaitSeed) {
        fSeedPoll = IOTimerEventSource::timerEventSource(this, seedPollFired);
        if (!fSeedPoll || getWorkLoop()->addEventSource(fSeedPoll) != kIOReturnSuccess)
            OSSafeReleaseNULL(fSeedPoll);   // without it the VBL tick checks alone
        else
            fSeedPoll->enable();
    }
    scheduleNextVBL();
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers), as
    // AppleParavirtDisplay does when the host reports its display. Unplugged (0), WindowServer kept this display disabled and composited
    // a virtual one as the main display ("get_hotplug_state - not active").
    hotPlug_notify(fPanel ? 0 : 1);
    if (fBacklightEnabled && !fBacklight) {
        X1EBacklight *bl = X1EBacklight::create(this);
        __atomic_store_n(&fBacklight, bl, __ATOMIC_RELEASE);
    }
    IOLog("XnuDisplay: hardware started\n");
    return true;
}

IOReturn XnuDisplay::stop_hardware_gated()
{
    flushSwapInfoRing_gated();
    if (fSeedPoll) {
        fSeedPoll->cancelTimeout();
        getWorkLoop()->removeEventSource(fSeedPoll);
        OSSafeReleaseNULL(fSeedPoll);
    }
    if (fDpuIrqActive && fDpuMdp) {
        fDpuMdp[0x10u / 4u] &= ~(fPanel ? fExternalIrqBit : 1u << 23);
        __asm__ volatile("dsb sy" ::: "memory");
        fDpuIrqActive = false;
    }
    if (fDpuRefreshGate) {
        fDpuRefreshGate->disable();
        getWorkLoop()->removeEventSource(fDpuRefreshGate);
        OSSafeReleaseNULL(fDpuRefreshGate);
    }
    if (fDpuVblSource) {
        fDpuVblSource->disable();
        getWorkLoop()->removeEventSource(fDpuVblSource);
        OSSafeReleaseNULL(fDpuVblSource);
    }
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
        OSSafeReleaseNULL(fVBL);
    }
    return kIOReturnSuccess;
}

void XnuDisplay::flushSwapInfoRing_gated()
{
    for (; fSwapInfoRead != fSwapInfoWrite; fSwapInfoRead = (fSwapInfoRead + 1) % kSwapInfoRing) {
        SwapInfo &item = fSwapInfo[fSwapInfoRead];
        item.words[4] = 0;
        iomfbSwapInfoDispatch(this, &item);
    }
}

// A pending main frame's copy (xcm-early-scheduled): started once its surface's seed moved (written back), or when the first pending
// frame is kSeedWaitTicks refreshes old. Returns whether a copy is still pending.
bool XnuDisplay::checkPendingCopy_gated(bool atVBL)
{
    if (!fPendingCopy || !fShown)
        return false;
    const bool written = ioSurfaceUnlockSeed(fShown) != fPendingSeed;
    if (fZeroCopy) {
        xnudrm_scanout e;
        if (lookupScanout(fPendingSid, &e) && e.published >= fPendingSwapTime) {
            fPendingCopy = false;
            fLastWasScanout = true;
            fScanouts++;
            struct linux64_fb_update upd = {};
            upd.op = LINUX64_FB_SCANOUT;
            upd.x = static_cast<int>(e.client);
            upd.y = static_cast<int>(e.handle);
            upd.hot_x = static_cast<unsigned>(e.offset);
            upd.hot_y = static_cast<unsigned>(e.offset >> 32);
            upd.stride = e.bytes_per_row;
            upd.w = e.width;
            upd.h = e.height;
            upd.visible = 0x34325241;   // DRM_FORMAT_ARGB8888 ('AR24'): BGRA bytes
            upd.refresh_hz = fRefreshHz;
            linux64_fb_update(&upd);
            if (fScanouts == 1 || fScanouts % 1000 == 0)
                IOLog("XnuDisplay: %llu frames handed to the host as GPU buffers (%llu copied): IOSurface %u at client %u handle %u +%llu\n",
                      fScanouts, fScanoutCopies, e.iosurface_id, e.client, e.handle, e.offset);
            return false;
        }
        if (written) {   // written back: its publication follows at once, if it comes
            const uint64_t now = mach_absolute_time();
            if (!fWrittenSince)
                fWrittenSince = now;
            uint64_t waited = 0;
            absolutetime_to_nanoseconds(now - fWrittenSince, &waited);
            if (waited < kPublishWaitNs)
                return true;
        }
    }
    bool expired = false;
    if (!written) {
        const uint32_t hz = (fRefreshHz >= 30 && fRefreshHz <= 240) ? fRefreshHz : 60;
        uint64_t age = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fPendingSince, &age);
        expired = age >= kSeedWaitTicks * (1000000000ULL / hz);
    }
    if (!written && !expired)
        return true;
    fPendingCopy = false;
    if (written)
        fSeedWaitCopies++;
    else
        fSeedWaitTimeouts++;
    requestCopy(fShown, false, fPendingWork);
    fLastWasScanout = false;
    if (fZeroCopy)
        fScanoutCopies++;
    (void)atVBL;
    return false;
}

// XnuDrm's scanout table (callPlatformFunction "XnuDrmScanout"): where the IOSurface's last published frame is.
bool XnuDisplay::lookupScanout(uint32_t sid, xnudrm_scanout *out)
{
    if (!sid)
        return false;
    if (!fDrm) {
        OSDictionary *match = IOService::serviceMatching("XnuDrm");
        fDrm = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!fDrm)
            return false;
    }
    return fDrm->callPlatformFunction("XnuDrmScanout", false, reinterpret_cast<void *>(static_cast<uintptr_t>(sid)), out, nullptr,
                                      nullptr) == kIOReturnSuccess;
}

uint64_t XnuDisplay::adrenoLastFence()
{
    if (!fAdrenoSvc) {
        OSDictionary *match = IOService::serviceMatching("NativeAdrenoGpuPublished");
        fAdrenoSvc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!fAdrenoSvc)
            return 0;
    }
    uint64_t fence = 0;
    if (fAdrenoSvc->callPlatformFunction("X1EGpuLastFence", false, &fence, nullptr, nullptr, nullptr) == kIOReturnSuccess)
        return fence;
    return 0;
}

uint32_t XnuDisplay::adrenoFreqMHz()
{
    if (!fAdrenoSvc)
        return 0;
    uint32_t mhz = 0;
    if (fAdrenoSvc->callPlatformFunction("X1EGpuFreqMHz", false, &mhz, nullptr, nullptr, nullptr) == kIOReturnSuccess)
        return mhz;
    return 0;
}

// F0-1 (2026-12-04): tell the GPU service which buffer the DPU scans (mode 1: flipped to `pa`; mode 2: that flip latched,
// the previous buffer is off screen). Counters only; see X1EScanoutSync in NativeAdrenoGpuPublished.
void XnuDisplay::adrenoScanMark(uint64_t pa, uint32_t mode)
{
    if (fPanel || !fAdrenoSvc)
        return;
    fAdrenoSvc->callPlatformFunction("X1EGpuScanMark", false, reinterpret_cast<void *>(static_cast<uintptr_t>(pa)),
                                     reinterpret_cast<void *>(static_cast<uintptr_t>(mode)), nullptr, nullptr);
}

bool XnuDisplay::adrenoWaitFence(uint64_t fence, uint64_t timeoutNs, uint32_t *outWaitUs)
{
    if (!fence || !fAdrenoSvc)
        return true;
    const uint64_t begin = mach_absolute_time();
    IOReturn ret = fAdrenoSvc->callPlatformFunction("X1EGpuWaitFence", false,
                                                    reinterpret_cast<void *>(static_cast<uintptr_t>(fence)),
                                                    reinterpret_cast<void *>(static_cast<uintptr_t>(timeoutNs)),
                                                    nullptr, nullptr);
    uint64_t took = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - begin, &took);
    if (outWaitUs)
        *outWaitUs += static_cast<uint32_t>(took / 1000ULL);
    if (took > 20000ULL) {
        fGpuWaits++;
        fGpuWaitNs += took;
        if (took > fGpuWaitMaxNs)
            fGpuWaitMaxNs = took;
        if (ret != kIOReturnSuccess)
            fGpuLate++;
    }
    return ret == kIOReturnSuccess;
}

bool XnuDisplay::adrenoQuerySurfaceFence(uint64_t firstPa, x1e_gpu::X1ESurfaceFenceReply *out)
{
    if (!out || !fAdrenoSvc)
        return false;
    return fAdrenoSvc->callPlatformFunction("X1EGpuSurfaceFence", false,
                                            reinterpret_cast<void *>(static_cast<uintptr_t>(firstPa)),
                                            out, nullptr, nullptr) == kIOReturnSuccess;
}

bool XnuDisplay::adrenoLookupScanoutUbwc(uint32_t sid, x1e_gpu::X1EScanoutUbwcLookup *out)
{
    if (!out || !sid || !fAdrenoSvc) {
        if (out) memset(out, 0, sizeof(*out));
        return false;
    }
    return fAdrenoSvc->callPlatformFunction("X1EGpuLookupScanoutUbwc", false,
                                            reinterpret_cast<void *>(static_cast<uintptr_t>(sid)),
                                            out, nullptr, nullptr) == kIOReturnSuccess && out->matched;
}

void XnuDisplay::adrenoSetScanoutUbwc(bool enabled)
{
    if (!fAdrenoSvc)
        return;
    (void)fAdrenoSvc->callPlatformFunction("X1EGpuSetScanoutUbwc", false,
                                           reinterpret_cast<void *>(static_cast<uintptr_t>(enabled ? 1u : 0u)),
                                           nullptr, nullptr, nullptr);
}

void XnuDisplay::setDpuUbwcMode(int mode)
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    const int prev = __atomic_exchange_n(&gX1EDpuUbwc, mode, __ATOMIC_ACQ_REL);
    const bool wantFlag = (mode >= 2) && (fDpuFlipMode >= 2u) && fDpuSmmuReady;
    adrenoSetScanoutUbwc(wantFlag);
    fDpuUbwcSynced = wantFlag;
    if (mode > 0 && prev == 0)
        fDpuUbwcUnderrunBase = fDpuUnderrunCount;
    if (fShown && mode != prev)
        requestCopy(fShown, true, 0ULL);
    IOLog("XnuDisplay: G4e UBWC mode %d -> %d (flag=%u)\n", prev, mode, wantFlag ? 1u : 0u);
}

uint64_t XnuDisplay::lookupDpuSlotPa(IOSurface *surface)
{
    if (!surface)
        return 0ULL;
    const auto *memory = ioSurfaceMemory(surface);
    uint64_t base = ioSurfaceBaseOffset(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    if ((format == 'b3a8' || format == '&BGA') && ioSurfacePlaneCount(surface))
        base += ioSurfacePlaneOffset(surface, 0);
    for (uint32_t s = 0; s < kDpuSmmuSlots; ++s) {
        if (fDpuSlots[s].surface == surface && !fDpuSlots[s].isUbwc &&
            fDpuSlots[s].mem == memory && fDpuSlots[s].base == base && fDpuSlots[s].pa0)
            return fDpuSlots[s].pa0;
    }
    return 0ULL;
}

void XnuDisplay::seedPollFired(OSObject *owner, IOTimerEventSource *timer)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    if (display->checkPendingCopy_gated(false))
        timer->setTimeoutUS(kSeedPollUs);
}

void XnuDisplay::scheduleNextVBL()
{
    if (!fVBL)
        return;
    const uint64_t now = mach_absolute_time();
    if (__atomic_load_n(&fDpuIrqActive, __ATOMIC_ACQUIRE) && !__atomic_load_n(&fDpuIrqTripped, __ATOMIC_ACQUIRE)) {
        // G3: Hardware INTF_5 vsync IRQ drives VBL; keep fVBL as a 500 ms safety watchdog.
        uint64_t wd = 0;
        nanoseconds_to_absolutetime(fPanel ? 50000000ULL : 500000000ULL, &wd);
        fVBL->wakeAtTime(now + wd);
        return;
    }
    uint64_t period = 0;
    const uint32_t hz = (fRefreshHz >= 30 && fRefreshHz <= 240) ? fRefreshHz : 60;
    nanoseconds_to_absolutetime((1000000000ULL + hz / 2) / hz, &period);
    uint64_t locked = 0, panelPeriod = period;
    if (fDpuMilliHz)
        nanoseconds_to_absolutetime(1000000000000ULL / fDpuMilliHz, &panelPeriod);
    if (period && (!fVBLDue || now >= fVBLDue) && dpuNextVBL(now, panelPeriod, &locked)) {
        fVBLDue = locked;   // the panel's own blanking, so the grid never drifts against the scanout
    } else if (!period) {
        fVBLDue = now;
    } else if (!fVBLDue || (now > fVBLDue && now - fVBLDue > 8 * period)) {
        fVBLDue = now + period;
    } else if (now >= fVBLDue) {
        fVBLDue += ((now - fVBLDue) / period + 1) * period;
    }
    fVBL->wakeAtTime(fVBLDue);
}

void XnuDisplay::vblIrqAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    if (!__atomic_load_n(&display->fDpuIrqActive, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&display->fDpuIrqTripped, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (!display->fWorkLoopPrioSet) {
        display->fWorkLoopPrioSet = true;
        thread_precedence_policy_data_t policy = { 31 };
        thread_policy_set(current_thread(), THREAD_PRECEDENCE_POLICY,
                          reinterpret_cast<thread_policy_t>(&policy), THREAD_PRECEDENCE_POLICY_COUNT);
    }
    const uint64_t irqTs = __atomic_load_n(&display->fDpuIrqLastTs, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    if (irqTs && now >= irqTs) {
        uint64_t latNs = 0;
        absolutetime_to_nanoseconds(now - irqTs, &latNs);
        const uint64_t latUs = latNs / 1000u;
        display->fDpuIrqLatSumUs += latUs;
        display->fDpuIrqLatSamples++;
        if (latUs > display->fDpuIrqLatMaxUs)
            display->fDpuIrqLatMaxUs = latUs;
    }
    display->vblTick(irqTs);
}

void XnuDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    if (__atomic_load_n(&display->fDpuIrqActive, __ATOMIC_ACQUIRE)) {
        const bool tripped = __atomic_load_n(&display->fDpuIrqTripped, __ATOMIC_ACQUIRE);
        if (display->fDpuMdp) {
            display->fDpuMdp[0x10u / 4u] &= ~(display->fPanel ? display->fExternalIrqBit : 1u << 23);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        __atomic_store_n(&display->fDpuIrqActive, false, __ATOMIC_RELEASE);
        IOLog("XnuDisplay: DPU vsync IRQ %s (count=%llu stray=%llu) -> fallback to software timer\n",
              tripped ? "STORM GUARD TRIPPED" : "WATCHDOG TIMEOUT (>50 ms)",
              (unsigned long long)__atomic_load_n(&display->fDpuIrqCount, __ATOMIC_RELAXED),
              (unsigned long long)__atomic_load_n(&display->fDpuIrqStray, __ATOMIC_RELAXED));
        display->setProperty("X1EDpuIrqEnabled", kOSBooleanFalse);
    }
    display->vblTick(0);
}

void XnuDisplay::vblTick(uint64_t hwTs)
{
    auto *display = this;
    const uint32_t tickHz = (display->fRefreshHz >= 30 && display->fRefreshHz <= 240) ? display->fRefreshHz : 60;
    const uint64_t vblTs = hwTs ? hwTs : mach_absolute_time();
    uint64_t nominalPeriod = 0;
    nanoseconds_to_absolutetime((1000000000ULL + tickHz / 2) / tickHz, &nominalPeriod);
    if (display->fPrevVblTs && vblTs > display->fPrevVblTs)
        display->fPeriodEst.observe(vblTs, display->fPrevVblTs, nominalPeriod);
    display->fPrevVblTs = vblTs;
    if (hwTs)
        display->fVBLDue = hwTs;
    // Release any latched flip & kCurrentSwap BEFORE notifying WindowServer of VBL so its immediate
    // post-VBL swap_wait(timeout=0) on another core does not collide with the outgoing frame's latch.
    if (display->fLatchPending)
        display->checkPresentLatch_gated(hwTs);
    // This tick is the display's VBL (hardware INTF_5 IRQ when active, else scheduleNextVBL's grid): the family's count, time and interval follow it.
    uint64_t measuredNs = 0;
    if (display->fPeriodEst.measured)
        absolutetime_to_nanoseconds(display->fPeriodEst.measured, &measuredNs);
    const uint32_t vblPeriodNs = x1e_display_pacing::clampedVblPeriodNs(measuredNs, tickHz);
    iomfbNoteVBL(display, vblPeriodNs);
    if (display->fTicks == 2400) {
        IOLog("XnuDisplay: diag@40s ticks=%llu sub=%llu frames=%llu sysPwr=%u apiPwr=%u on=%u reg=%u\n",
              display->fTicks, display->fSubmitted, display->fFrames,
              at<uint32_t>(display, kSystemPowerState), at<uint32_t>(display, kAPIPowerState),
              display->fDisplayOn, display->getState() & kIOServiceRegisteredState ? 1u : 0u);
        if (OSIterator *it = display->getChildIterator(gIOServicePlane)) {
            unsigned n = 0;
            while (IORegistryEntry *ch = OSDynamicCast(IORegistryEntry, it->getNextObject())) {
                IOLog("XnuDisplay: diag child[%u] name=%s class=%s\n", n++, ch->getName(), ch->getMetaClass()->getClassName());
            }
            if (n == 0) IOLog("XnuDisplay: diag children=0 (no user client attached!)\n");
            it->release();
        }
        if (OSDictionary *m = IOService::serviceMatching("IOMobileFramebuffer")) {
            if (OSIterator *it = IOService::getMatchingServices(m)) {
                unsigned n = 0;
                while (IOService *s = OSDynamicCast(IOService, it->getNextObject())) {
                    IOLog("XnuDisplay: diag match IOMobileFramebuffer[%u] name=%s class=%s\n", n++, s->getName(), s->getMetaClass()->getClassName());
                }
                IOLog("XnuDisplay: diag match IOMobileFramebuffer total=%u\n", n);
                it->release();
            }
            m->release();
        }
        if (OSDictionary *m = IOService::serviceMatching("IOAccelerator")) {
            if (OSIterator *it = IOService::getMatchingServices(m)) {
                unsigned n = 0;
                while (IOService *s = OSDynamicCast(IOService, it->getNextObject())) {
                    unsigned cn = 0;
                    if (OSIterator *cit = s->getChildIterator(gIOServicePlane)) {
                        while (cit->getNextObject()) cn++;
                        cit->release();
                    }
                    IOLog("XnuDisplay: diag match IOAccelerator[%u] name=%s class=%s children=%u\n",
                          n++, s->getName(), s->getMetaClass()->getClassName(), cn);
                }
                it->release();
            }
            m->release();
        }
    }
    const uint64_t now = mach_absolute_time();
    display->fLastTickTime = now;
    uint64_t late = 0;
    if (display->fVBLDue && now > display->fVBLDue)
        absolutetime_to_nanoseconds(now - display->fVBLDue, &late);
    if (late > 20000000) {
        display->fVBLLate++;
        if (late > display->fVBLLateMaxNs)
            display->fVBLLateMaxNs = late;
    }
    // Dispatch queued early SwapInfo notifications strictly on the 90 Hz VBL grid so WindowServer & CADisplayLink
    // receive rock-solid 1/fRefreshHz presentation deltas without ever stalling swap_submit or swap_wait.
    if (!at<uint16_t>(display, kSwapInfoHeld) && display->fSwapInfoRead != display->fSwapInfoWrite) {
        const uint32_t hz = (display->fRefreshHz >= 30 && display->fRefreshHz <= 240) ? display->fRefreshHz : 90;
        uint64_t period = 0;
        nanoseconds_to_absolutetime((1000000000ULL + hz / 2) / hz, &period);
        bool dispatchedMain = false;
        while (display->fSwapInfoRead != display->fSwapInfoWrite) {
            SwapInfo &item = display->fSwapInfo[display->fSwapInfoRead];
            const bool isMain = item.words[4] != 0;
            if (isMain && dispatchedMain)
                break;   // release at most one main frame per VBL tick for 1:1 VSync pacing
            if (isMain) {
                if (period && display->fLastVSyncStamp && now >= display->fLastVSyncStamp &&
                    now - display->fLastVSyncStamp < 3 * period) {
                    display->fLastVSyncStamp += period;
                } else {
                    display->fLastVSyncStamp = display->fVBLDue ? display->fVBLDue : now;
                }
                const uint64_t nowCont = mach_continuous_time();
                item.words[0] = x1e_display_pacing::absToContinuous(display->fLastVSyncStamp, now, nowCont);
                item.words[4] = 0;
                dispatchedMain = true;
            }
            display->fSwapInfoRead = (display->fSwapInfoRead + 1) % kSwapInfoRing;
            iomfbSwapInfoDispatch(display, &item);
        }
    }
    display->checkPendingCopy_gated(true);
    uint64_t framesBefore = display->fFrames;
    display->swap_begin_gated();
    if (display->fLatchPending) {
        // R2: a held main swap's flip is on its way; a refresh flip now would only re-arm CTL_FLUSH and delay its latch
    } else if (display->fFrames == framesBefore && display->fShown && display->fRefreshLeft && !display->fPendingCopy &&
        !display->fLastWasScanout) {
        --display->fRefreshLeft;
        if (ioSurfaceUnlockSeed(display->fShown) != display->fLastCopiedSeed)
            display->requestCopy(display->fShown, true);
    } else if (display->fFrames == framesBefore && display->fShown && display->fGpu.ready() && display->fTicks % display->fRefreshHz == 0) {
        display->requestCopy(display->fShown, true);
    }
    if (at<IOMFBSwapIORequest *>(display, kSwapQueueFirst))
        display->fStalled++;
    const uint64_t tickNum = ++display->fTicks;
    const bool due2s = display->fTimingFrames && (tickNum % (2 * display->fRefreshHz) == 0);
    const bool due10s = (tickNum % (10 * display->fRefreshHz) == 0) &&
                        (display->fSubmitted + display->fFrames + display->fDropped + display->fStalled != display->fReported);
    if (display->fRefreshHz && (tickNum % display->fRefreshHz == 0)) {
        if (fPanel) {
            setProperty("X1EExternalTicks", tickNum, 64);
            setProperty("X1EExternalIrqs", __atomic_load_n(&fDpuIrqCount, __ATOMIC_RELAXED), 64);
            // externalLinkGated pairs each VSYNC bit with the adjacent sticky underrun bit.
            // Sample it without clearing the evidence used by the link and rate checks.
            const uint32_t underrun = __atomic_load_n(&fExternalIrqBit, __ATOMIC_ACQUIRE) >> 1u;
            if (fDpuMdp && underrun) {
                const uint32_t status = fDpuMdp[x1e_typec_dp::kMdpIntrStatus / 4u];
                setProperty("X1EExternalUnderrun", (status & underrun) != 0u);
            }
            setProperty("X1EExternalWaits", fWaitLatchHeld, 64);
            setProperty("X1EDpuFlips", fDpuFlips, 64);
            setProperty("X1EExternalSwaps", fFrames, 64);
            setProperty("X1EDpuFlipFallbacks", fDpuFlipFallbacks, 64);
            setProperty("X1EExternalLatchTimeouts", fLatchTimeouts, 64);
            setProperty("X1EExternalSkips", fGpuFrameSkips, 64);
            setProperty("X1EExternalCursor", fDpuHwCursorUpdates, 64);
            setProperty("X1EExternalFetch", (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE) &
                        x1e_typec_dp::kIndependentFetch) != 0u);
        }
        if (display->fTraceOn &&
            x1e_display_pacing::shouldAutoPublishTrace(tickNum, display->fRefreshHz, gX1EFtracePeriod)) {
            display->tracePublish(tickNum % (10 * display->fRefreshHz) == 0);
        }
        if (display->fDpuVsyncActive) {
            if (x1e_display_pacing::shouldPublishDiagTick(tickNum, display->fRefreshHz, 5u))
                display->publishDpuDiagProperties_gated();
            display->updateG5RateAndUnderrun_gated();
            if (display->fDpu90HzPending && display->fDisplayOn && display->fFrames >= 60 && tickNum >= 900) {
                display->fDpu90HzPending = false;
                IOLog("[x1e-g5-3] desktop stable (frames=%llu ticks=%llu), triggering 90 Hz switch\n",
                      display->fFrames, tickNum);
                display->triggerDpu90HzSwitch(true);
            }
        }
    }
    display->scheduleNextVBL();
    if (due2s) {
        if (gX1EVblLog) {
            const uint32_t *g = display->fGapTicks, *p = display->fPhase2ms;
            IOLog("XnuDisplay: timing %u Hz, %u main frames; ticks between frames 0:%u 1:%u 2:%u 3:%u 4:%u 5+:%u; arrival in tick (2 ms "
                  "bins) %u %u %u %u %u %u %u %u %u; swap_wait %llu calls, %llu busy, %llu blocking mean %llu us max %llu us\n",
                  display->fRefreshHz, display->fTimingFrames, g[0], g[1], g[2], g[3], g[4], g[5], p[0], p[1], p[2], p[3], p[4], p[5], p[6],
                  p[7], p[8], display->fWaitCalls, display->fWaitBusy, display->fWaitBlocking,
                  display->fWaitBlocking ? display->fWaitBlockingNs / display->fWaitBlocking / 1000 : 0, display->fWaitBlockingMaxNs / 1000);
            if (display->fWaitSeed)
                IOLog("XnuDisplay: timing: %llu frames copied once written back, %llu after %u ticks without it\n",
                      display->fSeedWaitCopies, display->fSeedWaitTimeouts, kSeedWaitTicks);
        }
        display->fSeedWaitCopies = display->fSeedWaitTimeouts = 0;
        bzero(display->fGapTicks, sizeof(display->fGapTicks));
        bzero(display->fPhase2ms, sizeof(display->fPhase2ms));
        display->fTimingFrames = 0;
        display->fWaitCalls = display->fWaitBusy = display->fWaitBlocking = display->fWaitBlockingNs = display->fWaitBlockingMaxNs = 0;
    }
    if (due10s) {
        display->fReported = display->fSubmitted + display->fFrames + display->fDropped + display->fStalled;
        if (gX1EVblLog) {
            IOLog("XnuDisplay: %llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu lit centre %#llx; "
                  "%llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, %llu waits released\n",
                  display->fSubmitted, display->fFrames, display->fDropped, display->fStalled,
                  at<IOMFBSwapIORequest *>(display, kCurrentSwap), display->fLastLit, display->fLastCenter,
                  display->fCopies, display->fCopies ? display->fCopyNs / display->fCopies / 1000 : 0,
                  display->fCopies ? display->fPrepareNs / display->fCopies / 1000 : 0,
                  display->fCopies ? display->fReadNs / display->fCopies / 1000 : 0,
                  display->fCopies ? display->fConvertNs / display->fCopies / 1000 : 0,
                  display->fCopies ? display->fWriteNs / display->fCopies / 1000 : 0,
                  display->fCopyMaxNs / 1000, display->fWaitReleased);
            if (display->fCopiesSkipped)
                IOLog("XnuDisplay: %llu copies skipped for newer ones\n", display->fCopiesSkipped);
            if (display->fFlushes)
                IOLog("XnuDisplay: %llu virtio-gpu flushes mean %llu us max %llu us, %llu commands; %llu frame gaps of 50-500 ms, longest %llu ms\n",
                      display->fFlushes, display->fFlushNs / display->fFlushes / 1000, display->fFlushMaxNs / 1000,
                      display->fGpu.commands(), display->fHitches, display->fFrameGapMaxNs / 1000000);
            if (display->fCursorUpdates)
                IOLog("XnuDisplay: cursor %ux%u, %llu image updates, %llu moves, position %d,%d\n",
                      display->fCursorWidth, display->fCursorHeight, display->fCursorUpdates, display->fCursorMoves,
                      display->fCursorOffsetX, display->fCursorOffsetY);
            IOLog("XnuDisplay: at most %llu frames in a second\n", display->fPeakFps);
            if (display->fFenceWaits)
                IOLog("XnuDisplay: %llu swaps from submit to programmed mean %llu us max %llu us\n", display->fFenceWaits,
                      display->fFenceWaitNs / display->fFenceWaits / 1000, display->fFenceWaitMaxNs / 1000);
            if (display->fGpuWaits)
                IOLog("XnuDisplay: %llu frames waited for their GPU work, mean %llu us max %llu us, %llu given up\n",
                      display->fGpuWaits, display->fGpuWaitNs / display->fGpuWaits / 1000, display->fGpuWaitMaxNs / 1000, display->fGpuLate);
            IOLog("XnuDisplay: scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
                  display->fWakeLate, display->fWakeMaxNs / 1000000, display->fVBLLate, display->fVBLLateMaxNs / 1000000);
            if (display->fDpuVsyncActive) {
                const uint64_t irqCnt = __atomic_load_n(&display->fDpuIrqCount, __ATOMIC_RELAXED);
                const uint64_t irqStray = __atomic_load_n(&display->fDpuIrqStray, __ATOMIC_RELAXED);
                const uint64_t latMean = display->fDpuIrqLatSamples ? (display->fDpuIrqLatSumUs / display->fDpuIrqLatSamples) : 0;
                IOLog("XnuDisplay: DPU: %llu beam waits (%llu us total), %llu phase-locked ticks, %llu bad line reads; "
                      "vsync-irq=%u count=%llu stray=%llu lat mean=%llu max=%llu us; "
                      "g4b-smmu=%u flips=%llu maps=%llu fb=%llu fsr=%#x\n",
                      display->fDpuWaits, display->fDpuWaitUs, display->fDpuPllTicks, display->fDpuPllBadReads,
                      __atomic_load_n(&display->fDpuIrqActive, __ATOMIC_RELAXED) ? 1u : 0u,
                      irqCnt, irqStray, latMean, display->fDpuIrqLatMaxUs,
                      display->fDpuSmmuReady ? 1u : 0u, display->fDpuFlips, display->fDpuFlipMaps,
                      display->fDpuFlipFallbacks, display->fDpuCb ? display->fDpuCb[0x58u / 4u] : 0u);
            }
        }
        display->fFenceWaits = display->fFenceWaitNs = display->fFenceWaitMaxNs = 0;
        display->fGpuWaits = display->fGpuWaitNs = display->fGpuWaitMaxNs = display->fGpuLate = 0;
        display->fPeakFps = 0;
        display->fDpuWaits = display->fDpuWaitUs = display->fDpuPllTicks = display->fDpuPllBadReads = 0;
        display->fDpuIrqLatSumUs = display->fDpuIrqLatMaxUs = display->fDpuIrqLatSamples = 0;
        display->fFlushes = display->fFlushNs = display->fFlushMaxNs = display->fHitches = display->fFrameGapMaxNs = 0;
        display->fWakeLate = display->fWakeMaxNs = display->fVBLLate = display->fVBLLateMaxNs = 0;
        display->fCopies = display->fCopyNs = display->fCopyMaxNs = display->fPrepareNs = display->fReadNs =
            display->fConvertNs = display->fWriteNs = 0;
    }
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool XnuDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return false;
    if (dropObsoleteSwaps_gated())
        return false;
    dropNoOpSwaps_gated();
    dropAbortedSwaps_gated(false);
    dropDummySwaps_gated();
    return at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
}

// AppleParavirtDisplay::swap_begin_gated: called when a swap is submitted and on each VBL tick after completing the prior swap.
// Never cancel or reset fVBL here: keeping fVBL phase-locked to its monotonic grid gives true hardware VSync pacing.
void XnuDisplay::drainBacklightSwap_gated()
{
    uint32_t rej = __atomic_load_n(&fSwapNitsRejected, __ATOMIC_RELAXED);
    if (!(__atomic_load_n(&fSwapNits, __ATOMIC_RELAXED) & x1e_bl::kSwapNitsPending) && rej == fSwapNitsRejectedSeen)
        return;
    uint64_t v = __atomic_exchange_n(&fSwapNits, 0ULL, __ATOMIC_ACQUIRE);
    uint32_t newlyRej = rej - fSwapNitsRejectedSeen;
    fSwapNitsRejectedSeen = rej;
    X1EBacklight *bl = __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE);
    if (!bl) return;
    if (newlyRej) bl->noteSwapRejected(newlyRej);
    if (v & x1e_bl::kSwapNitsPending)
        bl->requestNits(v & ~x1e_bl::kSwapNitsPending, X1EBacklight::kSourceSwap);
}

IOReturn XnuDisplay::set_brightness_gated(int value)
{
    static uint32_t logged = 0;
    X1EBacklight *bl = __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE);
    if (logged < 8) {
        logged++;
        IOLog("XnuDisplay: set_brightness_gated(%d / 0x%x) bl=%p\n", value, (uint32_t)value, bl);
    }
    if (!bl) return kIOReturnUnsupported;
    return bl->requestNits(value > 0 ? (uint64_t)value : 0ULL, X1EBacklight::kSourceIOMFB);
}

IOReturn XnuDisplay::swap_begin_gated()
{
    if (!fVBL)
        return kIOReturnNotReady;
    drainBacklightSwap_gated();
    while (clean_queue_gated()) {
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
        iomfbUpdateSwapInfoState(this, swap, 2);
        IOMFBSwapIORequest *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
        IOMFBSwapIORequest **prev = at<IOMFBSwapIORequest **>(swap, kSwapPrev);
        if (next)
            at<IOMFBSwapIORequest **>(next, kSwapPrev) = prev;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = prev;
        *prev = next;
        if ((at<uint32_t>(swap, kSwapDropReasons) & ~8u) == 0) {
            program_hardware_gated();
        } else {
            dropSwap_gated(swap, false);
            fDropped++;
        }
    }
    return kIOReturnSuccess;
}

// CoreAnimation asks swap_wait, without blocking (timeout == 0, options 0 or 0x80000001), whether its last swaps are done
// before it composes the next frame (IOMFBDisplay::can_update_); after three busy replies WindowServer marks the display
// unready for good. Always answer kIOReturnSuccess for non-blocking readiness checks when no swap is queued behind it.
IOReturn XnuDisplay::swap_wait(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    const uint64_t waitStart = mach_absolute_time();
    IOReturn result = IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);
    fWaitCalls++;
    if (timeout) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - waitStart, &waited);
        fWaitBlocking++;
        fWaitBlockingNs += waited;
        if (waited > fWaitBlockingMaxNs)
            fWaitBlockingMaxNs = waited;
    }
    if (result == kIOReturnBusy)
        fWaitBusy++;
    if (timeout == 0)
        fWaitNonBlock++;
    if (result == kIOReturnBusy && timeout == 0) {
        const bool onScreen = swapID == at<uint32_t>(this, kOnScreenSwapID) ||
                              (!at<IOMFBSwapIORequest *>(this, kCurrentSwap) && !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst));
        if (onScreen) {
            fWaitReleased++;
            return kIOReturnSuccess;
        }
        if (fLatchPending) {   // R2: a swap held for its latch must not read as a stuck display (F0-1b: switchable)
            if (gX1ESwapWaitRelease) {
                fWaitReleased++;
                fWaitLatchReleased++;
                return kIOReturnSuccess;
            }
            fWaitLatchHeld++;
        }
    }
    if (result != kIOReturnSuccess && (++fWaitFailures <= 20 || fWaitFailures % 1000 == 0))
        IOLog("XnuDisplay: swap_wait(%u, 0x%x, %u) = 0x%x (%llu failures): onScreen %u power %u/%u powered %u started 0x%x current %p queue %p\n",
              swapID, options, timeout, result, fWaitFailures, at<uint32_t>(this, kOnScreenSwapID), at<uint32_t>(this, kSystemPowerState),
              at<uint32_t>(this, kAPIPowerState), at<uint32_t>(this, kHardwarePowered), at<uint8_t>(this, kHardwareStarted),
              at<IOMFBSwapIORequest *>(this, kCurrentSwap), at<IOMFBSwapIORequest *>(this, kSwapQueueFirst));
    return result;
}

static volatile uint64_t gX1EIomfb273Swaps = 0;

#ifndef X1E_IOMFB_26C60
extern "C" IOReturn iomfbOrigSSwapSubmit(OSObject *target, void *reference, IOExternalMethodArguments *args)
    __asm("__ZN29IOMobileFramebufferUserClient13s_swap_submitEPS_PvP25IOExternalMethodArguments");

// macOS 27.3 WindowServer passes a 2096-byte IOMFBSwapRec to selector 5 (s_swap_submit),
// whereas the 27.2 IOMobileGraphicsFamily expects 1760 bytes. Translate 2096 -> 1760 on a
// stack copy and forward to IOMobileFramebufferUserClient::s_swap_submit.
extern "C" __attribute__((used)) IOReturn x1e_iomfb_s_swap_submit_compat(
    OSObject *target, void *reference, IOExternalMethodArguments *args)
{
    if (!args || !args->structureInput)
        return iomfbOrigSSwapSubmit(target, reference, args);

    if (args->structureInputSize == x1e_iomfb::kIomfbSwapRecSize272)
        return iomfbOrigSSwapSubmit(target, reference, args);

    if (args->structureInputSize != x1e_iomfb::kIomfbSwapRecSize273) {
        static uint32_t badSizeLogs = 0;
        if (badSizeLogs++ < 8)
            IOLog("XnuDisplay: IOMFB selector 5 unexpected structureInputSize=%u\n",
                  args->structureInputSize);
        return kIOReturnBadArgument;
    }

    uint8_t translated[x1e_iomfb::kIomfbSwapRecSize272];
    x1e_iomfb::x1eTranslateSwapRec2096To1760(
        static_cast<const uint8_t *>(args->structureInput), translated);

    IOExternalMethodArguments compatArgs = *args;
    compatArgs.structureInput = translated;
    compatArgs.structureInputSize = x1e_iomfb::kIomfbSwapRecSize272;

    const uint64_t count = __atomic_add_fetch(&gX1EIomfb273Swaps, 1u, __ATOMIC_RELAXED);
    if (count == 1u)
        IOLog("XnuDisplay: IOMFB 27.3 swap_submit compat active (2096 -> 1760)\n");

    return iomfbOrigSSwapSubmit(target, reference, &compatArgs);
}
#endif

// Diagnostic: when each swap arrives. Never sleep in swap_submit: blocking WindowServer's submission thread in hosted
// timers risks overshooting VBL deadlines; VSync pacing is driven non-blockingly via SwapInfo notifications on fVBL.
IOReturn XnuDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    static bool logged = false;
    if (!logged) {
        logged = true;
        IOLog("XnuDisplay: swap_submit() called (client=%p)\n", client);
    }
    if (rec)
    {
#ifdef X1E_IOMFB_26C60
        __atomic_add_fetch(&gX1EIomfb273Swaps, 1u, __ATOMIC_RELAXED);
#endif
        const unsigned idx = at<uint32_t>(rec, kSwapRecordID) % 16;
        fSubmitTime[idx] = mach_absolute_time();
        fSubmitWork[idx] = fGpu.ready() ? droidvm_virtgpu_submitted() : adrenoLastFence();
    }
    const uint8_t *r = reinterpret_cast<const uint8_t *>(rec);
    if (r && __atomic_load_n(&fBacklight, __ATOMIC_RELAXED) && r[x1e_bl::kSwapBrightnessPresent + kBrightnessOffsetDelta]) {
        uint64_t bits = 0, q16 = 0;
        __builtin_memcpy(&bits, r + x1e_bl::kSwapBrightnessNits + kBrightnessOffsetDelta, sizeof(bits));
        if (x1e_bl::doubleBitsToQ16(bits, (uint64_t)x1e_bl::kMaxNitsDefault << 16, &q16) == 0) {
            __atomic_store_n(&fSwapNits, q16 | x1e_bl::kSwapNitsPending, __ATOMIC_RELEASE);
            static uint32_t blSwapLogs = 0;
            if (blSwapLogs < 8) {
                blSwapLogs++;
                IOLog("XnuDisplay: swap_submit brightness bits=0x%016llx -> %llu.%03llu nits\n",
                      (unsigned long long)bits, (unsigned long long)(q16 >> 16),
                      (unsigned long long)x1e_bl::q16ToMilli(q16 & 0xFFFFu));
            }
        } else {
            __atomic_add_fetch(&fSwapNitsRejected, 1u, __ATOMIC_RELAXED);
        }
    }
    return IOMobileFramebufferLegacy::swap_submit(rec, client, out);
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification, which CoreAnimation waits for before it swaps.
IOReturn XnuDisplay::do_power_state_change_gated()
{
    uint32_t sysPwr = at<uint32_t>(this, kSystemPowerState);
    uint32_t apiPwr = at<uint32_t>(this, kAPIPowerState);
    static uint32_t pwrLogCount = 0;
    if (pwrLogCount < 64) {
        pwrLogCount++;
        IOLog("XnuDisplay: do_power_state_change_gated sys=%u api=%u fDisplayOn=%u\n", sysPwr, apiPwr, fDisplayOn);
    }
    bool on = sysPwr && apiPwr;
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    if (!on) {
        if (fLatchPending) {
            fLatchPending = false;
            __atomic_store_n(&fActiveCopySeq, 0u, __ATOMIC_RELEASE);
            fLatchCompleting = true;
            fCurrentSwapIsMain = true;
            fSwapDoneTime = mach_absolute_time();
            swap_complete_gated();
            fCurrentSwapIsMain = false;
            fLatchCompleting = false;
        }
        flushSwapInfoRing_gated();
    }
    fDisplayOn = on;
    at<uint32_t>(this, kHardwarePowered) = on;
    if (fPanel) {
        setExternalVsync(on && __atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE));
        if (on) {
            fPrevVblTs = fVBLDue = fLastVSyncStamp = 0;
            scheduleNextVBL();
        } else if (fVBL) {
            fVBL->cancelTimeout();
        }
        powerstate_notify(true, on);
        return kIOReturnSuccess;
    }
    if (X1EPlatformShared *shared = x1ePlatformShared())
        __atomic_store_n(&shared->displayOff, on ? 0u : 1u, __ATOMIC_RELEASE);
    IOLog("XnuDisplay: display %s\n", on ? "on" : "off");
    if (!on) {
        if (gX1EBrightnessRaw > 0u)
            gX1EBrightnessSavedRaw = gX1EBrightnessRaw;
        if (X1EBacklight *bl = __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE))
            bl->setDisplayPower(false, 0u);
        if (fDpuIrqActive && fDpuMdp) {
            fDpuMdp[0x10u / 4u] &= ~(1u << 23);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (fVBL) fVBL->cancelTimeout();
        (void)x1eEdpSetRaw(0u, false);
        // R3.3: 严格按 panel-samsung-atna33xc20.c 顺序，在停 DPU 视频流前先拉低 EL_ON3 并等 25 ms
        x1eEdpPreStopElOn3();
        if (__atomic_load_n(&gX1EDpuSleepMode, __ATOMIC_ACQUIRE) >= 1u && fDpuMdp && fDpuIntfOff != 0u &&
            __atomic_load_n(&gX1EDpuIntfPaused, __ATOMIC_ACQUIRE) == 0u) {
            /* M3 灰度：先关闭 DPU INTF_5 Timing Engine 停止帧缓冲扫描，再视灰度开关进 eDP D3 */
            fDpuMdp[fDpuIntfOff / 4u] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_store_n(&gX1EDpuIntfPaused, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gX1EDpuPauseOk, 1ULL, __ATOMIC_RELAXED);
            IOLog("XnuDisplay: DPU INTF@%#x timing engine paused for sleep\n", fDpuIntfOff);
        }
        (void)x1eEdpSetPanelPower(false);
    } else {
        /* Campaign B3 修复：必须先拉起 DPU INTF_5 提供帧同步时序再跑 eDP D0+Retrain（否则 TPS1 Ready 超时 rdy=0x8001） */
        if (__atomic_load_n(&gX1EDpuIntfPaused, __ATOMIC_ACQUIRE) != 0u && fDpuMdp && fDpuIntfOff != 0u) {
            fDpuMdp[fDpuIntfOff / 4u] = 1u;
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_store_n(&gX1EDpuIntfPaused, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gX1EDpuResumeOk, 1ULL, __ATOMIC_RELAXED);
            IOLog("XnuDisplay: DPU INTF@%#x timing engine resumed\n", fDpuIntfOff);
            IODelay(1000u);
        }
        (void)x1eEdpSetPanelPower(true);
        fPrevVblTs = 0;
        fVBLDue = 0;
        fLastVSyncStamp = 0;
        if (__atomic_load_n(&fDpuIrqActive, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&fDpuIrqTripped, __ATOMIC_ACQUIRE) && fDpuMdp) {
            fDpuMdp[0x18u / 4u] = (1u << 23);
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_store_n(&fDpuIrqConsecStray, 0u, __ATOMIC_RELEASE);
            fDpuMdp[0x10u / 4u] |= (1u << 23);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        scheduleNextVBL();
        const uint16_t wakeRaw = gX1EBrightnessSavedRaw > 0u ? gX1EBrightnessSavedRaw : 1024u;
        (void)x1eEdpSetRaw(wakeRaw, true);
        if (X1EBacklight *bl = __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE))
            bl->setDisplayPower(true, wakeRaw);
        if (fPccEnabled && fPccActive) {
            applyPccLocked(true);
        }
        if (fShown && !fPendingCopy)
            requestCopy(fShown, true, 0ULL);
    }
    powerstate_notify(true, on);
    return kIOReturnSuccess;
}

IOReturn XnuDisplay::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                          void *param1, void *param2, void *param3, void *param4)
{
    if (functionName) {
        const bool toSleep = functionName->isEqualTo("IOPlatformSleepAction");
        if (toSleep || functionName->isEqualTo("IOPlatformWakeAction")) {
            x1ePlatformSleepAction(toSleep);
            return kIOReturnSuccess;
        }
#if X1E_USB4_HANDOFF && !X1E_USB4_PORT2
        if (functionName->isEqualTo("X1ETypecPanSnapshotV1")) {
            const uintptr_t port = reinterpret_cast<uintptr_t>(param1);
            if (port >= 3u || !param2) return kIOReturnBadArgument;
            auto &out = *static_cast<x1e_typec::PanSnapshot *>(param2);
            const bool valid = gTypecSnapshots.copy(unsigned(port),out);
            if (isInactive() || __atomic_load_n(&gX1ECpuGovSleeping,__ATOMIC_ACQUIRE)) {
                out = {};
                return kIOReturnNotReady;
            }
            return valid ? kIOReturnSuccess : kIOReturnNotReady;
        }
#endif
#if X1E_USB4_HANDOFF
        if (functionName->isEqualTo(x1e_usb4::kPanFunction)) {
            if (!param1) return kIOReturnBadArgument;
            const bool valid = x1eReservedPanSnapshot(*static_cast<x1e_usb4::ReservedPan *>(param1));
            return valid ? kIOReturnSuccess : kIOReturnNotReady;
        }
        // 完整版 ADSP 接管进度（<0 失败，0 未开始，12 完成）：接管前 Type-C 口一律报非 USB4，不能据此判断
        if (functionName->isEqualTo("X1EAdspStageV1")) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<int32_t *>(param1) = __atomic_load_n(&x1e_adsp_pas::gPas.stage, __ATOMIC_ACQUIRE);
            return kIOReturnSuccess;
        }
        // param1 = 口号，param2 = 1 申请 / 0 归还。DP 仍占用该口的 PHY 或重定时器时拒绝，调用方稍后重试。
        if (functionName->isEqualTo("X1EUsb4PortClaimV1")) {
            const uintptr_t index = reinterpret_cast<uintptr_t>(param1);
            if (index >= x1e_typec_dp::kPortCount) return kIOReturnBadArgument;
            if (!gX1EBattLock) return kIOReturnNotReady;
            IOLockLock(gX1EBattLock);
            bool ok = true;
            if (!param2) {
                gX1EDpConnectors.release(uint32_t(index));
                gX1EUsbRoutes[index].recheck();
            } else {
                auto *link = __atomic_load_n(&x1e_typec_dp::gDp0State, __ATOMIC_ACQUIRE);
                const bool locked = link && link->lock && IOLockTryLock(link->lock);
                if (link && (!locked || x1eDpHoldsPort(link, uint32_t(index)))) ok = false;
                if (ok) ok = gX1EDpConnectors.claim(uint32_t(index));
                if (ok) {
                    // Before the owner resets the PHY. Nothing to stop if the USB domain is off.
                    x1e_usb_route::Trace trace;
                    (void)x1eUsbPark(uint32_t(index), trace);
                }
                // Optional output for the new owner. Keep the history until a successful claim.
                if (ok && locked && param3) {
                    *static_cast<bool *>(param3) = link->retimerUsedForDp[index];
                    link->retimerUsedForDp[index] = false;
                }
                if (locked) IOLockUnlock(link->lock);
            }
            const uint32_t claimed = __atomic_load_n(&gX1EDpConnectors.claimed, __ATOMIC_ACQUIRE);
            IOLockUnlock(gX1EBattLock);
            setProperty("X1EUsb4ClaimedPorts", (unsigned long long)claimed, 32);
            return ok ? kIOReturnSuccess : kIOReturnBusy;
        }
        if (functionName->isEqualTo("X1EUsb4PanPortV1")) {
            const uintptr_t portIdx = reinterpret_cast<uintptr_t>(param1);
            if (portIdx >= 3u || !param2 || !param3) return kIOReturnBadArgument;
            auto *tp = __atomic_load_n(&gX1ETypecPan, __ATOMIC_ACQUIRE);
            if (!tp) return kIOReturnNotReady;
            const auto &p = tp->ports[portIdx];
            if (!p.valid) return kIOReturnNotReady;
            *static_cast<uint32_t *>(param2) = x1e_typec_dp::packPort(p.orientation, p.mux, p.pinAssign, p.svid, p.hpd);
            *static_cast<uint32_t *>(param3) = uint32_t(p.extByte);
            return kIOReturnSuccess;
        }
#if !X1E_USB4_PORT2
        if (functionName->isEqualTo(x1e_usb4::kDisplayLease)) {
            if (!param1 || !gX1EBattLock) return kIOReturnNotReady;
            const auto &request = *static_cast<const x1e_usb4::LeaseRequest *>(param1);
            auto *shared = x1ePlatformShared();
            x1e_usb4::PanSnapshot now{};
            IOLockLock(gX1EBattLock);
            const bool available = shared && !__atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE) &&
                gX1EDpConnectors.excludes(0) && gX1EDpConnectors.candidate() != 0 &&
                x1eReservedPanLocked(now) && request.initial.unchanged(now);
            const bool ok = gUsb4DisplayLease.process(request, available);
            IOLockUnlock(gX1EBattLock);
            return ok ? kIOReturnSuccess : kIOReturnNotReady;
        }
#endif
#endif
        if (functionName->isEqualTo("X1EBrightnessStep")) {
            int delta = static_cast<int>(reinterpret_cast<intptr_t>(param1));
            return x1eEdpStep(delta) == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        if (functionName->isEqualTo("X1EBrightnessSet")) {
            int pct = static_cast<int>(reinterpret_cast<intptr_t>(param1));
            return x1eEdpSetPercent(pct) == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        if (functionName->isEqualTo("X1EBrightnessGet") && param1) {
            *static_cast<int *>(param1) = __atomic_load_n(&gX1EBrightnessPct, __ATOMIC_ACQUIRE);
            return kIOReturnSuccess;
        }
    }
    return IOMobileFramebufferLegacy::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// AppleParavirtDisplay's private parameter -1 carries timestamp, x, y and visibility in four uint64_t words.
IOReturn XnuDisplay::set_parameter(IOMFBParameterName name, const unsigned long long *values, unsigned int count)
{
    if (static_cast<uint32_t>(name) != UINT32_MAX)
        return IOMobileFramebufferLegacy::set_parameter(name, values, count);
    if (count != 4 || !values)
        return kIOReturnBadArgument;
    if (!fGpu.ready() && fScanoutLock) {
        IOLockLock(fScanoutLock);
        fCursorX = static_cast<int16_t>(values[1]);
        fCursorY = static_cast<int16_t>(values[2]);
        fCursorVisible = !!values[3];
        fCursorMoves++;
        fCursorParamCount++;
        fCursorLastSrc = 1;
        blitSwCursorLocked();
        IOLockUnlock(fScanoutLock);
        x1eNoteUserInteraction();
        return kIOReturnSuccess;
    }
    fCursorX = static_cast<int16_t>(values[1]);
    fCursorY = static_cast<int16_t>(values[2]);
    bool changed = fCursorVisible != !!values[3];
    fCursorVisible = !!values[3];
    fCursorMoves++;
    x1eNoteUserInteraction();
    return moveCursor(changed);
}

void XnuDisplay::writeScaledRowBuf(uint32_t ry, uint32_t x0, uint32_t x1, uint64_t *rowBuf)
{
    if (!fScanout || !fShadow || ry >= fRenderHeight || x0 >= x1 || x1 > fRenderWidth)
        return;
    const uint32_t *src = reinterpret_cast<const uint32_t *>(fShadow) + static_cast<size_t>(ry) * fRenderWidth;
    if (fRenderScale == 1) {
        memcpy(fScanout + static_cast<size_t>(ry) * fVideo.v_rowBytes + x0 * 4u, src + x0, (x1 - x0) * 4u);
        return;
    }
    uint8_t *row0 = fScanout + static_cast<size_t>(ry * 2u) * fVideo.v_rowBytes;
    uint8_t *row1 = fScanout + static_cast<size_t>(ry * 2u + 1u) * fVideo.v_rowBytes;
    const uint32_t n = x1 - x0;
    if (rowBuf) {
        // Double the entire dirty span in cacheable RAM, then stream row0 contiguously
        // followed by row1 contiguously to maximize ARM64 Write-Combine burst efficiency.
        for (uint32_t i = 0; i < n; i++) {
            uint64_t px = src[x0 + i];
            rowBuf[i] = px | (px << 32);
        }
        const size_t physOff = static_cast<size_t>(x0) * 8u;
        const size_t physBytes = static_cast<size_t>(n) * 8u;
        memcpy(row0 + physOff, rowBuf, physBytes);
        memcpy(row1 + physOff, rowBuf, physBytes);
        return;
    }
    uint64_t chunk[128];
    for (uint32_t x = x0; x < x1; ) {
        uint32_t cn = x1 - x;
        if (cn > 128u) cn = 128u;
        for (uint32_t i = 0; i < cn; i++) {
            uint64_t px = src[x + i];
            chunk[i] = px | (px << 32);
        }
        const size_t physOff = static_cast<size_t>(x) * 8u;
        const size_t physBytes = static_cast<size_t>(cn) * 8u;
        memcpy(row0 + physOff, chunk, physBytes);
        memcpy(row1 + physOff, chunk, physBytes);
        x += cn;
    }
}

void XnuDisplay::writeScaledRow(uint32_t ry, uint32_t x0, uint32_t x1)
{
    writeScaledRowBuf(ry, x0, x1, fWorkerRowBuf[0]);
}

static inline void x1eInvalidateCleanLines(const void *addr, size_t len)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    __asm__ volatile("dsb ish" ::: "memory");
}

void XnuDisplay::copyStripe(uint32_t stripeIdx)
{
    const uint32_t totalStripes = fStripeWorkersRunning + 1u;
    const uint32_t yStart = (fRenderHeight * stripeIdx) / totalStripes;
    const uint32_t yEnd = (fRenderHeight * (stripeIdx + 1u)) / totalStripes;
    const size_t lineBytes = static_cast<size_t>(fRenderWidth) * 4u;
    const size_t n64 = lineBytes / 8u;
    uint32_t *lineBuf = fWorkerLine[stripeIdx];
    uint32_t *srcLine = fWorkerSrcLine[stripeIdx];
    bool dirty = false;

    // Phase 1 (parallel): read IOSurface into L1, scale if needed, diff & update fShadow,
    // and record per-row dirty bounds [x0, x1). Do NOT write fScanout concurrently across
    // stripes to avoid horizontal band tearing; Phase 2 flushes fScanout top-to-bottom.
    if (!fStripeScaled) {
        uint64_t readAbs = 0;
        for (uint32_t y = yStart; y < yEnd; y++) {
            const uint8_t *rawSrc = fStripeSrc + static_cast<size_t>(y) * fStripeRowBytes;
            const uint8_t *src = rawSrc;
            if (srcLine && lineBytes <= fWorkerSrcLineBytes) {
                uint64_t t0 = (stripeIdx == 0) ? mach_absolute_time() : 0;
                if (fInvalLines)
                    x1eInvalidateCleanLines(rawSrc, lineBytes);
                memcpy(srcLine, rawSrc, lineBytes);
                if (stripeIdx == 0) readAbs += mach_absolute_time() - t0;
                if (fStripeB3A8) {
                    for (uint32_t x = 0; x < fRenderWidth; x++) {
                        uint32_t bgr = srcLine[x];
                        srcLine[x] = 0xff000000u | (static_cast<uint32_t>(kXr10ToByte.bytes[(bgr >> 20) & 1023u]) << 16) |
                                     (static_cast<uint32_t>(kXr10ToByte.bytes[(bgr >> 10) & 1023u]) << 8) |
                                     static_cast<uint32_t>(kXr10ToByte.bytes[bgr & 1023u]);
                    }
                }
                src = reinterpret_cast<const uint8_t *>(srcLine);
            }
            uint8_t *shd = fShadow + static_cast<size_t>(y) * lineBytes;
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(src);
            uint64_t *h64 = reinterpret_cast<uint64_t *>(shd);
            size_t first = 0;
            while (first < n64 && s64[first] == h64[first])
                first++;
            if (first < n64) {
                size_t last = n64 - 1u;
                while (last > first && s64[last] == h64[last])
                    last--;
                const size_t off = first * 8u;
                const size_t span = (last - first + 1u) * 8u;
                memcpy(shd + off, src + off, span);
                if (fRowDirtyX0 && fRowDirtyX1) {
                    fRowDirtyX0[y] = static_cast<uint16_t>(first * 2u);
                    fRowDirtyX1[y] = static_cast<uint16_t>((last + 1u) * 2u);
                }
                dirty = true;
            } else if (fRowDirtyX0 && fRowDirtyX1) {
                fRowDirtyX0[y] = 0;
                fRowDirtyX1[y] = 0;
            }
        }
        if (stripeIdx == 0 && readAbs) {
            uint64_t rns = 0;
            absolutetime_to_nanoseconds(readAbs, &rns);
            fReadNs += rns;
        }
    } else if (lineBuf && fXMap) {
        const size_t srcCopyBytes = static_cast<size_t>(fStripeSrcWidth) * 4u;
        uint32_t prevSy = UINT32_MAX;
        uint64_t readAbs = 0;
        for (uint32_t y = yStart; y < yEnd; y++) {
            const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(y) * fStripeSrcHeight) / fRenderHeight);
            const uint32_t *source = nullptr;
            if (srcLine && srcCopyBytes <= fWorkerSrcLineBytes) {
                if (sy != prevSy) {
                    uint64_t t0 = (stripeIdx == 0) ? mach_absolute_time() : 0;
                    const uint8_t *rawRow = fStripeSrc + static_cast<size_t>(sy) * fStripeRowBytes;
                    if (fInvalLines)
                        x1eInvalidateCleanLines(rawRow, srcCopyBytes);
                    memcpy(srcLine, rawRow, srcCopyBytes);
                    if (stripeIdx == 0) readAbs += mach_absolute_time() - t0;
                    if (fStripeB3A8) {
                        for (uint32_t x = 0; x < fStripeSrcWidth; x++) {
                            uint32_t bgr = srcLine[x];
                            srcLine[x] = 0xff000000u | (static_cast<uint32_t>(kXr10ToByte.bytes[(bgr >> 20) & 1023u]) << 16) |
                                         (static_cast<uint32_t>(kXr10ToByte.bytes[(bgr >> 10) & 1023u]) << 8) |
                                         static_cast<uint32_t>(kXr10ToByte.bytes[bgr & 1023u]);
                        }
                    }
                    prevSy = sy;
                }
                source = srcLine;
            } else {
                source = reinterpret_cast<const uint32_t *>(fStripeSrc + static_cast<size_t>(sy) * fStripeRowBytes);
            }
            for (uint32_t x = 0; x < fRenderWidth; x++)
                lineBuf[x] = source[fXMap[x]];
            uint8_t *shd = fShadow + static_cast<size_t>(y) * lineBytes;
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(lineBuf);
            uint64_t *h64 = reinterpret_cast<uint64_t *>(shd);
            size_t first = 0;
            while (first < n64 && s64[first] == h64[first])
                first++;
            if (first < n64) {
                size_t last = n64 - 1u;
                while (last > first && s64[last] == h64[last])
                    last--;
                const size_t off = first * 8u;
                const size_t span = (last - first + 1u) * 8u;
                memcpy(shd + off, reinterpret_cast<const uint8_t *>(lineBuf) + off, span);
                if (fRowDirtyX0 && fRowDirtyX1) {
                    fRowDirtyX0[y] = static_cast<uint16_t>(first * 2u);
                    fRowDirtyX1[y] = static_cast<uint16_t>((last + 1u) * 2u);
                }
                dirty = true;
            } else if (fRowDirtyX0 && fRowDirtyX1) {
                fRowDirtyX0[y] = 0;
                fRowDirtyX1[y] = 0;
            }
        }
        if (stripeIdx == 0 && readAbs) {
            uint64_t rns = 0;
            absolutetime_to_nanoseconds(readAbs, &rns);
            fReadNs += rns;
        }
    }
    if (dirty)
        __atomic_store_n(&fStripeDirty, 1u, __ATOMIC_RELEASE);
}

void XnuDisplay::stripeWorkerMain(void *arg, wait_result_t)
{
    auto *wa = static_cast<StripeWorkerArg *>(arg);
    XnuDisplay *self = wa->self;
    const uint32_t idx = wa->idx;
    uint32_t seenGen = 0;
    IOLockLock(self->fStripeLock);
    for (;;) {
        while (!self->fStripeStop && self->fStripeGen == seenGen)
            IOLockSleep(self->fStripeLock, &self->fStripeGen, THREAD_UNINT);
        if (self->fStripeStop)
            break;
        seenGen = self->fStripeGen;
        IOLockUnlock(self->fStripeLock);
        self->copyStripe(idx);
        IOLockLock(self->fStripeLock);
        uint32_t done = __atomic_add_fetch(&self->fStripeDone, 1u, __ATOMIC_RELEASE);
        if (done >= self->fStripeWorkersRunning)
            IOLockWakeup(self->fStripeLock, const_cast<uint32_t *>(&self->fStripeDone), true);
    }
    self->fStripeWorkersRunning--;
    IOLockWakeup(self->fStripeLock, &self->fStripeWorkersRunning, true);
    IOLockUnlock(self->fStripeLock);
    thread_terminate(current_thread());
}

// The panel pixel where the cursor glyph's top-left goes (glyph = the cropped, non-transparent part of the cursor surface).
void XnuDisplay::cursorOriginLocked(int32_t &cx, int32_t &cy)
{
    int32_t bx, by;
    switch (gX1ECursorModel) {
    case 1:
        bx = fCursorLastSrc ? fCursorX : fCursorOffsetX;
        by = fCursorLastSrc ? fCursorY : fCursorOffsetY;
        break;
    case 2:
        bx = fCursorOffsetX;
        by = fCursorOffsetY;
        break;
    case 3:
        bx = fCursorX;
        by = fCursorY;
        break;
    case 4:
        if (fCursorDeltaValid && fCursorLastSrc) {
            bx = fCursorX + fCursorDeltaX;
            by = fCursorY + fCursorDeltaY;
        } else {
            bx = fCursorOffsetX;
            by = fCursorOffsetY;
        }
        break;
    default:
        bx = fCursorX + fCursorOffsetX;
        by = fCursorY + fCursorOffsetY;
        break;
    }
    cx = bx + static_cast<int32_t>(fCursorCropX);
    cy = by + static_cast<int32_t>(fCursorCropY);
    if (fPanelWidth > 0 && fPanelHeight > 0 && fRenderWidth > 0 && fRenderHeight > 0 &&
        (fPanelWidth != fRenderWidth || fPanelHeight != fRenderHeight)) {
        cx = static_cast<int32_t>((static_cast<int64_t>(cx) * static_cast<int64_t>(fRenderWidth)) / static_cast<int64_t>(fPanelWidth));
        cy = static_cast<int32_t>((static_cast<int64_t>(cy) * static_cast<int64_t>(fRenderHeight)) / static_cast<int64_t>(fPanelHeight));
    }
}

// A swap brought the cursor surface's origin (+97/+101).
void XnuDisplay::noteCursorSwapPosLocked(int32_t x, int32_t y)
{
    fCursorOffsetX = x;
    fCursorOffsetY = y;
    fCursorLastSrc = 0;
    fCursorSwapPosCount++;
    if (fCursorParamCount) {
        fCursorDeltaX = x - fCursorX;
        fCursorDeltaY = y - fCursorY;
        fCursorDeltaValid = true;
    }
}


// Reload the DPU cursor buffer (the real glyph, or the opaque test square) and place it again.
void XnuDisplay::cursorKnobChanged()
{
    if (!fScanoutLock)
        return;
    IOLockLock(fScanoutLock);
    if (fDpuCursorReady && fDpuCursorVa) {
        bzero(fDpuCursorVa, 128u * 128u * 4u);
        if (gX1ECursorTest) {
            for (uint32_t row = 0; row < 64u; row++)
                for (uint32_t col = 0; col < 64u; col++) {
                    const bool edge = row < 4u || row >= 60u || col < 4u || col >= 60u;
                    fDpuCursorVa[row * 128u + col] = edge ? 0xFFFFFFFFu : 0xFFFF0000u;   // white frame, opaque red ('BGRA')
                }
        } else if (fSwCursor && fSwCursorW && fSwCursorH) {
            uploadHwCursorGlyphLocked();
        }
        const uint8_t *cp = reinterpret_cast<const uint8_t *>(fDpuCursorVa);
        for (size_t off = 0; off < 128u * 128u * 4u; off += 64u)
            __asm__ volatile("dc civac, %0" :: "r"(cp + off) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOLog("XnuDisplay: cursor knobs model=%d test=%d (param %d,%d n=%llu, swap %d,%d n=%llu, crop %u,%u %ux%u)\n",
          gX1ECursorModel, gX1ECursorTest, fCursorX, fCursorY, fCursorParamCount, fCursorOffsetX, fCursorOffsetY,
          fCursorSwapPosCount, fCursorCropX, fCursorCropY, fSwCursorW, fSwCursorH);
    blitSwCursorLocked();
    IOLockUnlock(fScanoutLock);
    publishCursorDiag();
}

// One-line cursor state for ioreg: both position sources, the placement, and the DPU registers read back.
void XnuDisplay::publishCursorDiag()
{
    char buf[512];
    static uint32_t r[12] = {};   // DMA words (0-5) keep the last one-shot read
    if (fDpuMdp && fDpuCursorReady) {
        if (gX1ECursorRegs == 1) {
            gX1ECursorRegs = 0;
            IOLog("XnuDisplay: R1 reading DMA_0/DMA_1 registers...\n");
            r[0] = fDpuMdp[(0x24000u + 0x00u) / 4u];   // DMA_0 SRC_SIZE
            r[1] = fDpuMdp[(0x24000u + 0x10u) / 4u];   // DMA_0 OUT_XY
            r[2] = fDpuMdp[(0x24000u + 0x14u) / 4u];   // DMA_0 SRC0_ADDR
            r[3] = fDpuMdp[(0x24000u + 0x30u) / 4u];   // DMA_0 SRC_FORMAT
            r[4] = fDpuMdp[(0x26000u + 0x00u) / 4u];   // DMA_1 SRC_SIZE
            r[5] = fDpuMdp[(0x26000u + 0x10u) / 4u];   // DMA_1 OUT_XY
            IOLog("XnuDisplay: R1 DMA_0 size=%#x xy=%#x addr=%#x fmt=%#x DMA_1 size=%#x xy=%#x\n",
                  r[0], r[1], r[2], r[3], r[4], r[5]);
            static constexpr uint32_t kCmp[] = {0x34u, 0x38u, 0x48u, 0x60u, 0x64u, 0x68u, 0x6Cu, 0x70u, 0x108u, 0x134u, 0x170u, 0x330u, 0x334u};
            for (uint32_t off : kCmp)
                IOLog("XnuDisplay: R1 sspp+%#05x VIG_0=%#010x DMA_0=%#010x DMA_1=%#010x VIG_2=%#010x\n", off,
                      fDpuMdp[(0x4000u + off) / 4u], fDpuMdp[(0x24000u + off) / 4u], fDpuMdp[(0x26000u + off) / 4u],
                      fDpuMdp[(0x8000u + off) / 4u]);
            if (volatile uint32_t *v = dpuVbif()) {
                static constexpr uint32_t kVbif[] = {0x000u, 0x008u, 0x00Cu, 0x0B0u, 0x0B4u, 0x0B8u, 0x0D0u, 0x160u, 0x164u,
                                                     0x190u, 0x194u, 0x200u, 0x204u, 0x550u, 0x554u, 0x590u, 0x594u};
                for (uint32_t off : kVbif)
                    IOLog("XnuDisplay: R1 vbif+%#05x = %#010x\n", off, v[off / 4u]);
            }
        }
        r[6] = fDpuMdp[(0x15000u + 0x00u) / 4u];   // CTL_0 LAYER(LM_0)
        r[7] = fDpuMdp[(0x15000u + 0x04u) / 4u];   // CTL_0 LAYER(LM_1)
        r[8] = fDpuMdp[(0x15000u + 0xFCu) / 4u];   // CTL_0 FETCH_PIPE_ACTIVE
        r[9] = fDpuMdp[(0x15000u + 0x18u) / 4u];   // CTL_0 FLUSH (pending bits)
        r[10] = fDpuMdp[(0x44000u + 0x80u) / 4u];  // LM_0 BLEND4_OP
        r[11] = fDpuMdp[(0x45000u + 0x80u) / 4u];  // LM_1 BLEND4_OP
    }
    snprintf(buf, sizeof(buf),
             "model=%d test=%d regs=%d fix=%d pipe=%d vis=%d src=%s param=%d,%d n=%llu swap=%d,%d n=%llu delta=%d,%d%s crop=%u,%u glyph=%ux%u "
             "placed=%d,%d L=%d R=%d | dma0 size=%#x xy=%#x addr=%#x fmt=%#x dma1 size=%#x xy=%#x ctl l0=%#x l1=%#x "
             "fetch=%#x flush=%#x lm0b4=%#x lm1b4=%#x ctlfl=%u",
             gX1ECursorModel, gX1ECursorTest, gX1ECursorRegs, gX1ECursorFix, gX1ECursorPipe, fCursorVisible ? 1 : 0, fCursorLastSrc ? "param" : "swap",
             fCursorX, fCursorY, fCursorParamCount, fCursorOffsetX, fCursorOffsetY, fCursorSwapPosCount,
             fCursorDeltaX, fCursorDeltaY, fCursorDeltaValid ? "" : "(none)", fCursorCropX, fCursorCropY, fSwCursorW, fSwCursorH,
             fCursorLastCx, fCursorLastCy, fDpuCursorLeftOn ? 1 : 0, fDpuCursorRightOn ? 1 : 0,
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], fDpuCtlFlushes);
    setProperty("X1ECursorDiag", buf);
    setProperty("X1ECursorSwapRaw", fCursorSwapRaw, sizeof(fCursorSwapRaw));
    setProperty("X1ECursorSurfSize", (static_cast<uint64_t>(fCursorSurfW) << 32) | fCursorSurfH, 64);
}

void XnuDisplay::restoreSwCursorLocked()
{
    if (!fDrawnCursorValid || !fShadow || !fScanout) {
        fDrawnCursorValid = false;
        return;
    }
    int32_t x0 = fDrawnCursorX;
    int32_t y0 = fDrawnCursorY;
    int32_t x1 = x0 + static_cast<int32_t>(fDrawnCursorW);
    int32_t y1 = y0 + static_cast<int32_t>(fDrawnCursorH);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > static_cast<int32_t>(fRenderWidth)) x1 = static_cast<int32_t>(fRenderWidth);
    if (y1 > static_cast<int32_t>(fRenderHeight)) y1 = static_cast<int32_t>(fRenderHeight);
    if (x0 < x1 && y0 < y1) {
        for (int32_t y = y0; y < y1; y++)
            writeScaledRow(static_cast<uint32_t>(y), static_cast<uint32_t>(x0), static_cast<uint32_t>(x1));
    }
    fDrawnCursorValid = false;
}

void XnuDisplay::drawSwCursorLocked()
{
    if (fDpuFlipMode >= 2u && fDpuSmmuReady && fDpuCursorReady) {
        dpuUpdateHwCursorLocked();
        return;
    }
    if (!fCursorVisible || !fSwCursor || !fSwCursorW || !fSwCursorH || !fShadow || !fScanout)
        return;
    int32_t cx = 0, cy = 0;
    cursorOriginLocked(cx, cy);
    int32_t x0 = cx < 0 ? 0 : cx;
    int32_t y0 = cy < 0 ? 0 : cy;
    int32_t x1 = cx + static_cast<int32_t>(fSwCursorW);
    int32_t y1 = cy + static_cast<int32_t>(fSwCursorH);
    if (x1 > static_cast<int32_t>(fRenderWidth)) x1 = static_cast<int32_t>(fRenderWidth);
    if (y1 > static_cast<int32_t>(fRenderHeight)) y1 = static_cast<int32_t>(fRenderHeight);
    if (x0 >= x1 || y0 >= y1)
        return;
    uint32_t rowBuf[128];
    uint64_t scaledBuf[128];
    const uint32_t span = static_cast<uint32_t>(x1 - x0);
    for (int32_t y = y0; y < y1; y++) {
        const uint32_t *bg = reinterpret_cast<const uint32_t *>(fShadow) + static_cast<size_t>(y) * fRenderWidth + x0;
        const uint32_t *fg = fSwCursor + static_cast<size_t>(y - cy) * fSwCursorW + (x0 - cx);
        for (uint32_t i = 0; i < span; i++) {
            uint32_t s = fg[i];
            uint32_t a = s >> 24;
            if (a == 0) {
                rowBuf[i] = bg[i];
            } else if (a == 255) {
                rowBuf[i] = s;
            } else {
                uint32_t inv = 255u - a;
                uint32_t d = bg[i];
                uint32_t rb = (s & 0x00ff00ffu) + ((((d & 0x00ff00ffu) * inv) >> 8) & 0x00ff00ffu);
                uint32_t g = ((s >> 8) & 0xffu) + (((((d >> 8) & 0xffu) * inv) >> 8) & 0xffu);
                if (rb > 0x00ff00ffu) {
                    if ((rb & 0xffffu) > 0xffu) rb = (rb & ~0xffffu) | 0xffu;
                    if ((rb >> 16) > 0xffu) rb = (rb & 0xffffu) | 0x00ff0000u;
                }
                if (g > 0xffu) g = 0xffu;
                rowBuf[i] = 0xff000000u | (rb & 0x00ff00ffu) | (g << 8);
            }
        }
        if (fRenderScale == 1) {
            memcpy(fScanout + static_cast<size_t>(y) * fVideo.v_rowBytes + static_cast<size_t>(x0) * 4u, rowBuf, span * 4u);
        } else {
            for (uint32_t i = 0; i < span; i++) {
                uint64_t px = rowBuf[i];
                scaledBuf[i] = px | (px << 32);
            }
            const size_t physOff = static_cast<size_t>(x0) * 8u;
            const size_t physBytes = static_cast<size_t>(span) * 8u;
            memcpy(fScanout + static_cast<size_t>(y * 2) * fVideo.v_rowBytes + physOff, scaledBuf, physBytes);
            memcpy(fScanout + static_cast<size_t>(y * 2 + 1) * fVideo.v_rowBytes + physOff, scaledBuf, physBytes);
        }
    }
    fDrawnCursorX = x0;
    fDrawnCursorY = y0;
    fDrawnCursorW = span;
    fDrawnCursorH = static_cast<uint32_t>(y1 - y0);
    fDrawnCursorValid = true;
}

void XnuDisplay::blitSwCursorLocked()
{
    if (fDpuFlipMode >= 2u && fDpuSmmuReady && fDpuCursorReady) {
        dpuUpdateHwCursorLocked();
        return;
    }
    restoreSwCursorLocked();
    drawSwCursorLocked();
}

IOReturn XnuDisplay::moveCursor(bool image)
{
    int32_t x = fCursorX + fCursorOffsetX, y = fCursorY + fCursorOffsetY;
    if (!fGpu.ready()) {
        if (fScanoutLock) {
            IOLockLock(fScanoutLock);
            blitSwCursorLocked();
            IOLockUnlock(fScanoutLock);
        }
        return kIOReturnSuccess;
    }
    if (!fCursorResource)
        return kIOReturnSuccess;
    x += fCursorCropX;
    y += fCursorCropY;
    IOReturn status = DroidVMVirtioGpu::cursor(fCursorVisible ? fCursorResource : 0,
        x, y, 0, 0, image || !fCursorVisible);
    if (status)
        IOLog("XnuDisplay: cursor command failed %#x\n", status);
    return status;
}

// 8-bit BGRA, 16-bit half-float RGBA, and 'b3a8': two planes, 10-bit extended-range BGR in 32 bits and 8-bit alpha (QuartzCore's
// four_cc_to_mtl_format: Metal's format 550), what WindowServer draws with a deep framebuffer (CADeviceUseCIF10).
static constexpr uint32_t kFormatBGRA = 'BGRA', kFormatRGhA = 'RGhA', kFormatB3A8 = 'b3a8', kFormatLosslessBGRA = '&BGA';

// '&BGA' plane 0 comes in two forms: WindowServer's framebuffers carry plain BGRA rows (bytes per element 4, linear row bytes),
// while surfaces whose plane is described by the compressed accounting report one 16-line tile row (16 x the 16-pixel-aligned
// width x 4) as their row bytes. Nothing here compresses, so both hold linear BGRA: the second form's rows are bpr / 16 apart
// (the Metal driver views them the same way, tools/stage4-native-metal/patch-bga-linear.py).
static constexpr bool losslessValidBpe(uint64_t bpe)
{
    return bpe == 4u || bpe == 1u || bpe == 1024u;
}

static uint64_t losslessLinearRowBytes(uint64_t planeRowBytes, uint64_t width)
{
    const uint64_t linear = planeRowBytes / 16u;
    if (width && (planeRowBytes % 16u) == 0 && linear >= width * 4u && linear < ((width + 15u) & ~15ULL) * 4u + 64u)
        return linear;
    return planeRowBytes;
}

void XnuDisplay::updateCursor(IOSurface *surface, int32_t x, int32_t y)
{
    if (!surface) {
        if (!fGpu.ready() && fScanoutLock) {
            IOLockLock(fScanoutLock);
            fCursorVisible = false;
            if (fDpuFlipMode >= 2u && fDpuSmmuReady && fDpuCursorReady)
                dpuUpdateHwCursorLocked();
            else
                restoreSwCursorLocked();
            IOLockUnlock(fScanoutLock);
            return;
        }
        fCursorVisible = false;
        moveCursor(true);
        return;
    }
    uint32_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    uint32_t fmt = ioSurfacePixelFormat(surface);
    bool isLosslessBgra = (fmt == kFormatLosslessBGRA);
    if (!memory || (fmt != kFormatBGRA && !isLosslessBgra) || !width || !height || width > 256 || height > 256)
        return;
    if (isLosslessBgra && (ioSurfacePlaneCount(surface) < 1u || !losslessValidBpe(ioSurfacePlaneBytesPerElement(surface, 0u))))
        return;
    uint32_t seed = ioSurfaceUnlockSeed(surface);
    if (surface == fCursorSurface && seed == fCursorSeed) {
        if (!fGpu.ready() && fScanoutLock) {
            IOLockLock(fScanoutLock);
            noteCursorSwapPosLocked(x, y);
            fCursorVisible = true;
            fCursorMoves++;
            blitSwCursorLocked();
            IOLockUnlock(fScanoutLock);
            x1eNoteUserInteraction();
            return;
        }
        fCursorOffsetX = x;
        fCursorOffsetY = y;
        bool hidden = !fCursorVisible;
        fCursorVisible = true;
        fCursorMoves++;
        x1eNoteUserInteraction();
        moveCursor(hidden);
        return;
    }
    uint64_t cursorOffset = ioSurfaceBaseOffset(surface);
    uint64_t stride = ioSurfaceBytesPerRow(surface);
    if (isLosslessBgra) {
        cursorOffset += ioSurfacePlaneOffset(surface, 0u);
        stride = losslessLinearRowBytes(ioSurfacePlaneBytesPerRow(surface, 0u), width);
    }
    if (!fGpu.ready()) {
        if (memory->prepare() != kIOReturnSuccess)
            return;
        IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
        if (!map) {
            memory->complete();
            return;
        }
        const uint8_t *source = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + cursorOffset;
        uint32_t left = width, top = height, right = 0, bottom = 0;
        for (uint32_t row = 0; row < height; row++) {
            const uint8_t *rp = source + row * stride;
            for (uint32_t col = 0; col < width; col++) {
                if (rp[col * 4 + 3]) {
                    if (col < left) left = col;
                    if (row < top) top = row;
                    if (col + 1 > right) right = col + 1;
                    if (row + 1 > bottom) bottom = row + 1;
                }
            }
        }
        if (right <= left || bottom <= top) {
            left = 0; top = 0; right = 1; bottom = 1;
        }
        uint32_t cw = right - left, ch = bottom - top;
        if (cw > 128) cw = 128;
        if (ch > 128) ch = 128;
        reinterpret_cast<OSObject *>(surface)->retain();
        if (fCursorSurface)
            reinterpret_cast<OSObject *>(fCursorSurface)->release();
        fCursorSurface = surface;
        fCursorSeed = seed;
        fCursorUpdates++;
        if (fScanoutLock && fSwCursor) {
            IOLockLock(fScanoutLock);
            restoreSwCursorLocked();
            noteCursorSwapPosLocked(x, y);
            fCursorCropX = left;
            fCursorCropY = top;
            fCursorWidth = cw;
            fCursorHeight = ch;
            fCursorVisible = true;
            fSwCursorW = cw;
            fSwCursorH = ch;
            for (uint32_t row = 0; row < ch; row++)
                memcpy(fSwCursor + static_cast<size_t>(row) * cw, source + (top + row) * stride + left * 4u, cw * 4u);
            if (fDpuCursorReady && fDpuCursorVa && !gX1ECursorTest) {   // the test square stays while the knob is on
                uploadHwCursorGlyphLocked();
                const uint8_t *cp = reinterpret_cast<const uint8_t *>(fDpuCursorVa);
                for (size_t off = 0; off < 128u * 128u * 4u; off += 64u)
                    __asm__ volatile("dc civac, %0" :: "r"(cp + off) : "memory");
                __asm__ volatile("dsb sy" ::: "memory");
            }
            drawSwCursorLocked();
            IOLockUnlock(fScanoutLock);
        }
        map->release();
        memory->complete();
        return;
    }
    fCursorOffsetX = x;
    fCursorOffsetY = y;
    // The Android app displays a 64x64 cursor view. macOS supplies a 128x128 canvas with the glyph inside transparent padding;
    // send the glyph at its original pixel scale and account for the removed padding in its position.
    constexpr uint32_t cursorSize = 64;
    if (!fCursorResource) {
        OSSafeReleaseNULL(fCursorPixels);
        fCursorPixels = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | kIODirectionInOut, cursorSize * cursorSize * 4, 0xfffffffffffff000ULL);
        if (!fCursorPixels)
            return;
        uint32_t id = DroidVMVirtioGpu::resourceId();
        struct { VirtioGpuHeader h; uint32_t id, format, width, height; }
            create = {{0x101, 0, 0, 0, 0, {}}, id, 1 /* B8G8R8A8_UNORM */, cursorSize, cursorSize};
        if (fGpu.command(&create, sizeof(create)))
            return;
        IOByteCount length;
        VirtioGpuEntry entry = {fCursorPixels->getPhysicalSegment(0, &length), cursorSize * cursorSize * 4, 0};
        struct { VirtioGpuHeader h; uint32_t id, count; } attach = {{0x106, 0, 0, 0, 0, {}}, id, 1};
        if (fGpu.command(&attach, sizeof(attach), &entry, sizeof(entry))) {
            DroidVMVirtioGpu::unref(id);
            return;
        }
        fCursorResource = id;
        fCursorWidth = cursorSize;
        fCursorHeight = cursorSize;
    }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map)
        return;
    const uint8_t *source = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + cursorOffset;
    uint32_t left = width, top = height;
    for (uint32_t row = 0; row < height; row++)
        for (uint32_t column = 0; column < width; column++)
            if (source[row * stride + column * 4 + 3]) {
                if (column < left) left = column;
                if (row < top) top = row;
            }
    auto *pixels = static_cast<uint8_t *>(fCursorPixels->getBytesNoCopy());
    bzero(pixels, cursorSize * cursorSize * 4);
    uint32_t copyWidth = width - left < cursorSize ? width - left : cursorSize;
    uint32_t copyHeight = height - top < cursorSize ? height - top : cursorSize;
    for (uint32_t row = 0; row < copyHeight; row++)
        memcpy(pixels + row * cursorSize * 4, source + (row + top) * stride + left * 4, copyWidth * 4);
    map->release();
    fCursorCropX = left;
    fCursorCropY = top;
    struct { VirtioGpuHeader h; VirtioGpuRect rect; uint64_t offset; uint32_t id, padding; }
        transfer = {{0x105, 0, 0, 0, 0, {}}, {0, 0, cursorSize, cursorSize}, 0, fCursorResource, 0};
    if (fGpu.command(&transfer, sizeof(transfer)))
        return;
    reinterpret_cast<OSObject *>(surface)->retain();
    if (fCursorSurface)
        reinterpret_cast<OSObject *>(fCursorSurface)->release();
    fCursorSurface = surface;
    fCursorSeed = seed;
    fCursorVisible = true;
    fCursorUpdates++;
    moveCursor(true);
}

// Show the desktop and cursor layers independently, then complete the swap.
void XnuDisplay::program_hardware_gated()
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const unsigned swapIdx = at<uint32_t>(swap, kSwapRequestID) % 16;
    uint64_t &submitted = fSubmitTime[swapIdx];
    const uint64_t work = fSubmitWork[swapIdx];
    const uint64_t submittedAt = submitted;   // kept for the frame trace: the fence statistics below clear it
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        submitted = 0;
        fFenceWaits++;
        fFenceWaitNs += waited;
        if (waited > fFenceWaitMaxNs)
            fFenceWaitMaxNs = waited;
    }
    // Layer 1 is the independent cursor. The largest surface is the desktop; cursor-only swaps leave its scanout unchanged.
    uint8_t layers = at<uint8_t>(swap, kSwapLayers);
    if (layers & 2) {
        memcpy(fCursorSwapRaw, swap, sizeof(fCursorSwapRaw));
        if (IOSurface *cs = at<IOSurface *>(swap, kSwapMainSurface + 8)) {
            fCursorSurfW = static_cast<uint32_t>(ioSurfaceWidth(cs));
            fCursorSurfH = static_cast<uint32_t>(ioSurfaceHeight(cs));
        }
        updateCursor(at<IOSurface *>(swap, kSwapMainSurface + 8), at<int32_t>(swap, 97), at<int32_t>(swap, 101));
    }
    IOSurface *surface = nullptr;
    uint64_t area = 0, shape = layers;
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        IOSurface *candidate = (layers >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
        if (!candidate)
            continue;
        uint64_t width = ioSurfaceWidth(candidate), height = ioSurfaceHeight(candidate);
        shape = shape * 31 + width * 65537 + height;
        if (width * height > area) {
            area = width * height;
            surface = candidate;
        }
    }
    uint32_t maskBit = 1u << (layers & 15u);
    if (!(fSeenLayerMasks & maskBit)) {   // log each layer mask once per boot instead of spamming on alternating cursor/desktop swaps
        fSeenLayerMasks |= maskBit;
        fLayerShape = shape;
        IOLog("XnuDisplay: swap layers %#x:", layers);
        for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
            IOSurface *candidate = (layers >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
            if (candidate)
                IOLog(" %u: %llux%llu %#x", layer, ioSurfaceWidth(candidate), ioSurfaceHeight(candidate), ioSurfacePixelFormat(candidate));
        }
        IOLog("\n");
    }
    // 4.78: a sixteenth of the panel at least (was a quarter). Scaled modes hand over desktops as small as 800x500; 1344x840 is
    // under a quarter of 2944x1840, so its frames were ignored and the screen froze on the previous mode. Cursor surfaces are
    // at most 256x256 (65,536 px), far below 2944*1840/16 = 338,560 px.
    if (surface && area * 16 >= static_cast<uint64_t>(fRenderWidth) * fRenderHeight) {
        if (!fFrames++ && !fPanel)
            PE_initialize_console(nullptr, kPEDisableScreen);
        uint64_t now = mach_absolute_time(), gap = 0;
        if (fLastFrameTime)
            absolutetime_to_nanoseconds(now - fLastFrameTime, &gap);
        fLastFrameTime = now;
        uint64_t vblOffNs = 0;
        {
            const uint64_t ticks = fTicks - fLastMainTick;
            fLastMainTick = fTicks;
            fGapTicks[ticks < 5 ? ticks : 5]++;
            if (fLastTickTime && now >= fLastTickTime)
                absolutetime_to_nanoseconds(now - fLastTickTime, &vblOffNs);
            const uint64_t phase = vblOffNs / 2000000ULL;
            fPhase2ms[phase < 8 ? phase : 8]++;
            fTimingFrames++;
        }
        uint64_t second = 0;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
        if (fTraceOn)
            traceProgram(submittedAt, now, static_cast<uint32_t>(vblOffNs / 1000ULL));
        if (gap >= 50000000 && gap < 500000000) {
            fHitches++;
            if (gap > fFrameGapMaxNs)
                fFrameGapMaxNs = gap;
        }
        if (surface != fShown) {   // before the capture below: a refresh copy of the old surface then sees it replaced
            reinterpret_cast<OSObject *>(surface)->retain();
            if (fShown)
                reinterpret_cast<OSObject *>(fShown)->release();
            fShown = surface;
        }
        if (fWaitSeed) {
            if (!fPendingCopy)
                fPendingSince = mach_absolute_time();
            fPendingCopy = true;
            fPendingSeed = ioSurfaceUnlockSeed(surface);
            fPendingSid = ioSurfaceID(surface);
            fPendingSwapTime = mach_absolute_time();
            fWrittenSince = 0;
            fPendingTicks = 0;
            fPendingWork = work;
            if (fSeedPoll)
                fSeedPoll->setTimeoutUS(kSeedPollUs);
        } else if (!(fDpuFlipMode >= 2u && fDpuSmmuReady) &&
                   !fGpu.ready() && fShadow && fPendingDirtyX0 && fPendingDirtyX1 &&
                   captureSurfacePhase1(surface, work)) {
            // Phase 1 already snapshotted IOSurface into fShadow after GPU fence completion,
            // so WindowServer can safely reuse this IOSurface once swap_complete_gated() fires
            // without any racing overwrite / window-drag ghosting.
            if (fTraceOn)
                traceReady(true);
            IOLockLock(fCopyLock);
            fFlushPending = true;
            IOLockWakeup(fCopyLock, &fCopyNext, true);
            IOLockUnlock(fCopyLock);
        } else {
            if (fTraceOn)
                traceReady(false);
            const bool latch = gX1EPresentLatch && fDpuFlipMode >= 2u && fDpuSmmuReady;
            if (latch) {
                fLatchSeq = fLatchSeq + 1u ? fLatchSeq + 1u : 1u;
                fLatchSeqToCopy = fLatchSeq;
                __atomic_store_n(&fActiveCopySeq, fLatchSeq, __ATOMIC_RELEASE);
            }
            requestCopy(surface, false, work);
            if (latch) {
                // R2: keep this swap current (the family programs no other) until the VBL tick sees its flip latched.
                fRefreshLeft = kRefreshTicks;
                fLatchPending = true;
                fLatchTicks = 0;
                fLatchHandledTicks = 0;
                fLatchArmed = mach_absolute_time();
                return;
            }
        }
        fRefreshLeft = kRefreshTicks;
        fCurrentSwapIsMain = true;
        fSwapDoneTime = mach_absolute_time();
        swap_complete_gated();
        fCurrentSwapIsMain = false;
        return;
    }
    // Cursor-only or auxiliary swaps complete immediately for zero-latency hardware cursor tracking.
    fCurrentSwapIsMain = false;
    fSwapDoneTime = mach_absolute_time();
    swap_complete_gated();
}

// A half float's value in [0, 1] as a byte, in integer arithmetic (no floating point in the kernel).
static uint8_t halfToByte(uint16_t half)
{
    unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;
    if (half & 0x8000 || (exponent == 31 && mantissa))   // negative or NaN
        return 0;
    if (exponent >= 15)                                  // 1.0 and above
        return 255;
    uint32_t scaled = (exponent ? 1024 + mantissa : mantissa) * 255;   // value * 255 = scaled * 2^(exponent - 25), subnormals 2^-24
    unsigned shift = exponent ? 25 - exponent : 24;
    return static_cast<uint8_t>((scaled + (1u << (shift - 1))) >> shift);
}

void XnuDisplay::requestCopy(IOSurface *surface, bool refresh, uint64_t work)
{
    reinterpret_cast<OSObject *>(surface)->retain();
    IOLockLock(fCopyLock);
    IOSurface *skipped = fCopyNext;
    if (skipped && refresh && !fCopyRefresh) {   // a swap's surface waiting is newer than the one on screen
        IOLockUnlock(fCopyLock);
        reinterpret_cast<OSObject *>(surface)->release();
        return;
    }
    fCopyNext = surface;
    fCopyRefresh = refresh;
    fCopyWork = work;
    fCopySeq = refresh ? 0u : fLatchSeqToCopy;
    fLatchSeqToCopy = 0;
    fCopyRequestTime = mach_absolute_time();
    IOLockWakeup(fCopyLock, &fCopyNext, true);
    IOLockUnlock(fCopyLock);
    if (skipped) {
        fCopiesSkipped++;
        reinterpret_cast<OSObject *>(skipped)->release();
    }
}

void XnuDisplay::copyThreadMain(void *owner, wait_result_t)
{
    static_cast<XnuDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

void XnuDisplay::copyLoop()
{
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        if (fFlushPending) {
            fFlushPending = false;
            IOLockUnlock(fCopyLock);
            flushDirtyToScanout();
            IOLockLock(fCopyLock);
            continue;
        }
        IOSurface *surface = fCopyNext;
        if (!surface) {
            IOLockSleep(fCopyLock, &fCopyNext, THREAD_UNINT);
            continue;
        }
        bool refresh = fCopyRefresh;
        const uint64_t work = fCopyWork;
        const uint32_t seq = fCopySeq;
        fCopySeq = 0;
        fCopyNext = nullptr;
        uint64_t waited = 0;
        const uint64_t requestedAt = fCopyRequestTime;
        absolutetime_to_nanoseconds(mach_absolute_time() - requestedAt, &waited);
        IOLockUnlock(fCopyLock);
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        uint32_t frameGpuWaitUs = 0;
        bool frameLateWork = false;
        x1e_gpu::X1EScanoutUbwcLookup preUbwc{};
        const int curUbwcMode = fPanel ? 0 : __atomic_load_n(&gX1EDpuUbwc, __ATOMIC_ACQUIRE);
        if (!fGpu.ready() && fDpuFlipMode >= 2u && fDpuSmmuReady && fAdrenoSvc) {
            const bool wantUbwcFlag = (curUbwcMode >= 2);
            if (wantUbwcFlag != fDpuUbwcSynced) {
                adrenoSetScanoutUbwc(wantUbwcFlag);
                fDpuUbwcSynced = wantUbwcFlag;
            }
            if (curUbwcMode >= 2)
                (void)adrenoLookupScanoutUbwc(ioSurfaceID(surface), &preUbwc);
        }
        auto releasePreUbwc = [&]() {
            if (preUbwc.matched && preUbwc.md) {
                static_cast<IOMemoryDescriptor *>(preUbwc.md)->release();
                preUbwc.md = nullptr;
                preUbwc.matched = false;
            }
        };
        if (preUbwc.matched && (!preUbwc.firstPa || preUbwc.width != fVideo.v_width ||
                               preUbwc.height != fVideo.v_height || !preUbwc.totalBytes ||
                               preUbwc.totalBytes > kDpuSmmuSlotBytes))
            releasePreUbwc();
        if (fGpu.ready()) {
            if (!droidvm_virtgpu_finished(work)) {
                const uint64_t begin = mach_absolute_time();
                const bool drawn = droidvm_virtgpu_wait_finished(work, 200000);
                uint64_t took = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - begin, &took);
                frameGpuWaitUs += static_cast<uint32_t>(took / 1000ULL);
                fGpuWaits++;
                fGpuWaitNs += took;
                if (took > fGpuWaitMaxNs)
                    fGpuWaitMaxNs = took;
                if (!drawn)
                    fGpuLate++;
            }
        } else if (work || fAdrenoSvc) {
            uint64_t firstPa = 0;
            if (gX1ESurfaceFence && fDpuFlipMode >= 2u && fDpuSmmuReady)
                firstPa = preUbwc.matched && preUbwc.firstPa ? preUbwc.firstPa : lookupDpuSlotPa(surface);
            x1e_gpu::X1ESurfaceFenceReply sf{};
            const bool queried = adrenoQuerySurfaceFence(firstPa, &sf);
            if (!refresh) {
                if (queried && sf.matched) {
                    fSurfFenceHits++;
                    if (sf.targetFence < sf.globalFence || sf.ringFence[0] == 0ULL || sf.ringFence[1] == 0ULL)
                        fSurfFenceSaved++;
                } else {
                    fSurfFenceMisses++;
                }
            }
            const uint32_t rate = fRefreshHz >= 30 && fRefreshHz <= 240 ? fRefreshHz : 60;
            const auto elapsedNs = [requestedAt]() {
                uint64_t elapsed = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - requestedAt, &elapsed);
                return elapsed;
            };
            const auto waitFence = [&](uint64_t target, uint64_t remaining) {
                const uint32_t before = frameGpuWaitUs;
                const bool ok = adrenoWaitFence(target, remaining, &frameGpuWaitUs);
                if (target > work && frameGpuWaitUs - before > 50u && !refresh && !frameLateWork) {
                    ++fGpuLateWork;
                    frameLateWork = true;
                }
                return ok;
            };
            bool waitedOk = false;
            if (queried && !seq) {
                const uint64_t budget = refresh ? 1000000000ULL / (4u * rate) : 100000000ULL;
                waitedOk = x1e_gpu::waitForScanout(sf, work, budget, elapsedNs, waitFence);
            } else if (queried) {
                const x1e_gpu::SwapWait outcome = x1e_gpu::waitForSwap(sf, work, elapsedNs, waitFence, [&]() {
                    return !__atomic_load_n(&fCopyStop, __ATOMIC_ACQUIRE) &&
                           __atomic_load_n(&fActiveCopySeq, __ATOMIC_ACQUIRE) == seq;
                });
                waitedOk = outcome == x1e_gpu::SwapWait::Ready;
                const uint64_t heldNs = elapsedNs();
                if (heldNs > x1e_gpu::kSwapWaitSliceNs) {
                    fGpuSlowFrames++;
                    if (heldNs / 1000ULL > fGpuSlowMaxUs)
                        fGpuSlowMaxUs = static_cast<uint32_t>(heldNs / 1000ULL);
                }
                if (outcome == x1e_gpu::SwapWait::GaveUp && ++fGpuGaveUp <= 20u)
                    IOLog("XnuDisplay: frame not drawn after %llu us, completed without a flip\n", heldNs / 1000ULL);
            }
            const uint32_t active = __atomic_load_n(&fActiveCopySeq, __ATOMIC_ACQUIRE);
            if (!waitedOk || (seq && active != seq) || (refresh && active)) {
                fGpuFrameSkips++;
                if (!refresh && (!seq || active == seq) && fTraceOn)
                    traceSkipped(frameGpuWaitUs, kTraceFlagGpuTimeout);
                if (seq && active == seq) {
                    __atomic_store_n(&fFlipDoneHw, 0u, __ATOMIC_RELAXED);
                    __atomic_store_n(&fFlipDoneSeq, seq, __ATOMIC_RELEASE);
                }
                releasePreUbwc();
                reinterpret_cast<OSObject *>(surface)->release();
                IOLockLock(fCopyLock);
                continue;
            }
        }
        if (!refresh && fTraceOn)
            traceReadyAtFlip(frameGpuWaitUs);
        bool flipped = false;
        bool needsLatch = false;
        bool presented = scanOut(surface);
        if (!presented) {
            bool retry = false;
            flipped = dpuDirectFlip(surface, refresh, &preUbwc, retry);
            if (!flipped && retry && !refresh && (!seq || __atomic_load_n(&fActiveCopySeq, __ATOMIC_ACQUIRE) == seq))
                flipped = dpuDirectFlip(surface, refresh, &preUbwc, retry);
            needsLatch = flipped;
            presented = flipped || (!fPanel && copySurface(surface, refresh));
            if (!fPanel && presented && !flipped && fDpuFlipMode >= 2u && fDpuSmmuReady && fDpuMdp &&
                (!seq || __atomic_load_n(&fActiveCopySeq, __ATOMIC_ACQUIRE) == seq)) {
                needsLatch = !fDpuOnBootFb;
                dpuShowBootFbForCopy(static_cast<uint32_t>(ioSurfaceWidth(surface)),
                                     static_cast<uint32_t>(ioSurfaceHeight(surface)));
            }
        }
        releasePreUbwc();
        const bool current = !seq || __atomic_load_n(&fActiveCopySeq, __ATOMIC_ACQUIRE) == seq;
        if (seq && current) {
            __atomic_store_n(&fFlipDoneHw, needsLatch ? 1u : 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&fFlipDoneSeq, seq, __ATOMIC_RELEASE);
        }
        if (current && !refresh && fTraceOn) {
            if (presented)
                tracePresent(flipped, frameLateWork, frameGpuWaitUs);
            else
                traceSkipped(frameGpuWaitUs, kTraceFlagCopyFailed);
        }
        reinterpret_cast<OSObject *>(surface)->release();
        IOLockLock(fCopyLock);
    }
    if (fDpuStagedMap) {
        IOFree(fDpuStagedMap, (slotBytes() >> 12) * sizeof(uint64_t));
        fDpuStagedMap = nullptr;
    }
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

bool XnuDisplay::captureSurfacePhase1(IOSurface *surface, uint64_t gpuFence, bool refresh, bool ready)
{
    if (!surface || !fShadow || !fScanout || !fRowDirtyX0 || !fRowDirtyX1 || !fPendingDirtyX0 || !fPendingDirtyX1)
        return false;
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), rowBytes = ioSurfaceBytesPerRow(surface);
    uint64_t base = ioSurfaceBaseOffset(surface);
    uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    bool isB3A8 = false;
    if (format == kFormatLosslessBGRA) {
        if (ioSurfacePlaneCount(surface) < 1 || !losslessValidBpe(ioSurfacePlaneBytesPerElement(surface, 0)))
            return false;
        base += ioSurfacePlaneOffset(surface, 0);
        rowBytes = losslessLinearRowBytes(ioSurfacePlaneBytesPerRow(surface, 0), width);
        format = kFormatBGRA;
    } else if (format == kFormatB3A8) {
        if (ioSurfacePlaneCount(surface) < 1 || ioSurfacePlaneBytesPerElement(surface, 0) != 4)
            return false;
        base += ioSurfacePlaneOffset(surface, 0);
        rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        isB3A8 = true;
    }
    if ((format != kFormatBGRA && !isB3A8) || !memory || !width || !height ||
        width > rowBytes / 4u || base > memory->getLength() || height > (memory->getLength() - base) / rowBytes)
        return false;

    if (!ready && (gpuFence || fAdrenoSvc)) {
        x1e_gpu::X1ESurfaceFenceReply reply{};
        const uint64_t begin = mach_absolute_time();
        if (!adrenoQuerySurfaceFence(0, &reply) ||
            !x1e_gpu::waitForScanout(reply, gpuFence, 15000000ULL, [begin]() {
                uint64_t elapsed = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - begin, &elapsed);
                return elapsed;
            }, [&](uint64_t target, uint64_t remaining) { return adrenoWaitFence(target, remaining); }))
            return false;
    }
    __asm__ volatile("dsb ish" ::: "memory");

    // The scanout lock also guards fSurfaceMaps (surfaceBytes), shared by the swap path and the copy thread's refreshes.
    if (fScanoutLock)
        IOLockLock(fScanoutLock);
    auto bail = [&](bool prepared) {
        if (prepared)
            memory->complete();
        if (fScanoutLock)
            IOLockUnlock(fScanoutLock);
        return false;
    };
    // A refresh of a surface a newer swap has replaced (fShown moves before that swap's capture) would put an old frame back.
    if (refresh && surface != fShown)
        return bail(false);
    if (memory->prepare() != kIOReturnSuccess)
        return bail(false);
    const uint8_t *bytes = surfaceBytes(surface, memory);
    if (!bytes)
        return bail(true);

    const bool exact = (width == fRenderWidth && height == fRenderHeight);
    if (!exact) {
        if (!fXMap)
            fXMap = static_cast<uint32_t *>(IOMalloc(fVideo.v_width * 4));
        if (!fXMap)
            return bail(true);
        if (fXMapSourceWidth != width) {
            for (uint32_t x = 0; x < fRenderWidth; x++)
                fXMap[x] = static_cast<uint32_t>((static_cast<uint64_t>(x) * width) / fRenderWidth);
            fXMapSourceWidth = width;
        }
    }

    const uint64_t began = mach_absolute_time();
    fStripeSrc = bytes + base;
    fStripeRowBytes = rowBytes;
    fStripeSrcWidth = width;
    fStripeSrcHeight = height;
    fStripeScaled = !exact;
    fStripeB3A8 = isB3A8;
    __atomic_store_n(&fStripeDirty, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&fStripeDone, 0u, __ATOMIC_RELAXED);
    const uint32_t workers = fStripeWorkersRunning;
    if (workers > 0 && fStripeLock) {
        IOLockLock(fStripeLock);
        fStripeGen++;
        IOLockWakeup(fStripeLock, &fStripeGen, false);
        IOLockUnlock(fStripeLock);
    }
    copyStripe(0);
    if (workers > 0 && fStripeLock) {
        IOLockLock(fStripeLock);
        while (__atomic_load_n(&fStripeDone, __ATOMIC_ACQUIRE) < workers)
            IOLockSleep(fStripeLock, const_cast<uint32_t *>(&fStripeDone), THREAD_UNINT);
        IOLockUnlock(fStripeLock);
    }
    if (__atomic_load_n(&fStripeDirty, __ATOMIC_ACQUIRE)) {
        for (uint32_t y = 0; y < fRenderHeight; y++) {
            uint16_t x0 = fRowDirtyX0[y], x1 = fRowDirtyX1[y];
            if (x0 < x1) {
                if (fPendingDirtyX0[y] >= fPendingDirtyX1[y]) {
                    fPendingDirtyX0[y] = x0;
                    fPendingDirtyX1[y] = x1;
                } else {
                    if (x0 < fPendingDirtyX0[y]) fPendingDirtyX0[y] = x0;
                    if (x1 > fPendingDirtyX1[y]) fPendingDirtyX1[y] = x1;
                }
            }
        }
    }
    if (fRenderHeight > 0 && fRenderWidth > 0) {
        uint32_t cpx = *reinterpret_cast<const uint32_t *>(fShadow + static_cast<size_t>(fRenderHeight / 2) * fRenderWidth * 4u + (fRenderWidth / 2) * 4u);
        fLastCenter = cpx;
        fLastLit = (cpx & 0xffffffu) != 0 ? 1 : 0;
    }
    fLastCopiedSeed = ioSurfaceUnlockSeed(surface);
    memory->complete();
    if (fScanoutLock)
        IOLockUnlock(fScanoutLock);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    fPrepareNs += ns;
    return true;
}

// X1E80100 MDSS DPU 9.2 INTF timing-engine registers (offsets from each INTF block; register layout from the public DPU
// documentation of the Linux msm driver, used as a specification only).
static constexpr uint32_t kIntfTimingEngineEn = 0x000, kIntfHsyncCtl = 0x008, kIntfVsyncPeriodF0 = 0x00C,
                          kIntfDisplayVStartF0 = 0x01C, kIntfFrameLineCountEn = 0x0A8, kIntfFrameCount = 0x0AC,
                          kIntfLineCount = 0x0B0;

// ---- G0 frame trace (x1e-ftrace=1) ----
static uint64_t traceNowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static uint32_t traceBin(uint64_t ns, uint32_t bins)
{
    const uint64_t bin = ns / 250000u;   // 0.25 ms
    return bin < bins ? static_cast<uint32_t>(bin) : bins - 1u;
}

// The value (in us, the middle of its bin) under which pct percent of the samples fall; 0 without samples.
static uint32_t traceBinPercentile(const uint32_t *bins, uint32_t count, uint32_t pct)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; i++)
        total += bins[i];
    if (!total)
        return 0;
    const uint64_t want = (total * pct + 99u) / 100u;
    uint64_t seen = 0;
    for (uint32_t i = 0; i < count; i++) {
        seen += bins[i];
        if (seen >= want)
            return i * 250u + 125u;
    }
    return (count - 1u) * 250u + 125u;
}

// Work loop: a main frame is programmed (its swap is the current one).
void XnuDisplay::traceProgram(uint64_t submitted, uint64_t now, uint32_t vblOffsetUs)
{
    if (!traceEnabled() || !fTrace)
        return;
    const uint32_t seq = ++fTraceSeq;
    const uint32_t idx = (seq - 1u) % kTraceRecords;
    FrameTraceRecord &rec = fTrace[idx];
    uint64_t submitNs = 0, nowNs = 0;
    absolutetime_to_nanoseconds(submitted ? submitted : now, &submitNs);
    absolutetime_to_nanoseconds(now, &nowNs);
    rec.seq = seq;
    rec.tick = static_cast<uint32_t>(fTicks);
    rec.submitNs = submitNs;
    rec.programUs = nowNs > submitNs ? static_cast<uint32_t>((nowNs - submitNs) / 1000u) : 0;
    rec.readyUs = 0;
    rec.presentUs = 0;
    rec.hwFrame = 0;
    rec.vblOffsetUs = vblOffsetUs;
    rec.gpuWaitUs = 0;
    rec.gpuMHz = 0;
    rec.flags = 0;
    rec.vblPeriodUs = fRefreshHz ? static_cast<uint32_t>(1000000u / fRefreshHz) : 0u;
    fTraceCurrent = idx;
}

// Work loop: the frame programmed last is ready for the scanout (captured into the shadow after its GPU fence, or handed to
// the copy thread). A frame still waiting from before is now merged into this one: it never reaches the panel on its own.
void XnuDisplay::traceReady(bool captured)
{
    if (!traceEnabled() || !fTrace || fTraceCurrent == kTraceNoPending)
        return;
    FrameTraceRecord &rec = fTrace[fTraceCurrent];
    if (captured) {
        const uint64_t nowNs = traceNowNs();
        rec.readyUs = nowNs > rec.submitNs ? static_cast<uint32_t>((nowNs - rec.submitNs) / 1000u) : 1u;
    }
    const uint32_t previous = __atomic_exchange_n(&fTracePending, fTraceCurrent, __ATOMIC_ACQ_REL);
    if (previous != kTraceNoPending && previous != fTraceCurrent)
        fTraceMerged++;
    fTraceCurrent = kTraceNoPending;
}

// Copy thread: GPU fences for the pending zero-copy/flip frame have completed; fill readyUs if not already set.
void XnuDisplay::traceReadyAtFlip(uint32_t gpuWaitUs)
{
    if (!traceEnabled() || !fTrace)
        return;
    const uint32_t idx = __atomic_load_n(&fTracePending, __ATOMIC_ACQUIRE);
    if (idx == kTraceNoPending || idx >= kTraceRecords)
        return;
    FrameTraceRecord &rec = fTrace[idx];
    if (rec.readyUs == 0) {
        const uint64_t nowNs = traceNowNs();
        rec.readyUs = nowNs > rec.submitNs ? static_cast<uint32_t>((nowNs - rec.submitNs) / 1000u) : 1u;
    }
    rec.gpuWaitUs = gpuWaitUs;
}

void XnuDisplay::traceSkipped(uint32_t gpuWaitUs, uint16_t reason)
{
    if (!traceEnabled() || !fTrace)
        return;
    const uint32_t idx = __atomic_exchange_n(&fTracePending, kTraceNoPending, __ATOMIC_ACQ_REL);
    if (idx == kTraceNoPending || idx >= kTraceRecords)
        return;
    FrameTraceRecord &rec = fTrace[idx];
    rec.gpuWaitUs = gpuWaitUs;
    rec.flags |= reason;
}

// Copy thread: the rows of the frame waiting are on the scanout (or DPU flip programmed).
void XnuDisplay::tracePresent(bool flipped, bool lateWork, uint32_t gpuWaitUs)
{
    if (!traceEnabled() || !fTrace)
        return;
    const uint32_t idx = __atomic_exchange_n(&fTracePending, kTraceNoPending, __ATOMIC_ACQ_REL);
    if (idx == kTraceNoPending)
        return;
    const uint64_t nowNs = traceNowNs();
    FrameTraceRecord &rec = fTrace[idx];
    const uint64_t latency = nowNs > rec.submitNs ? nowNs - rec.submitNs : 0;
    rec.presentUs = latency >= 1000u ? static_cast<uint32_t>(latency / 1000u) : 1u;
    uint32_t hw = 0;
    if (fDpuMdp && fDpuVsyncActive)
        hw = fDpuMdp[(fDpuIntfOff + kIntfFrameCount) / 4u];
    rec.hwFrame = hw;
    rec.gpuWaitUs = gpuWaitUs;
    rec.gpuMHz = static_cast<uint16_t>(adrenoFreqMHz());
    uint16_t fl = 0;
    if (flipped) fl |= kTraceFlagFlipped;
    if (lateWork) fl |= kTraceFlagLateWork;
    rec.flags |= fl;
    __atomic_add_fetch(&fTraceLatencyBins[traceBin(latency, kTraceBins)], 1u, __ATOMIC_RELAXED);
    if (fTraceLastPresentNs && nowNs > fTraceLastPresentNs)
        __atomic_add_fetch(&fTraceIntervalBins[traceBin(nowNs - fTraceLastPresentNs, kTraceBins)], 1u, __ATOMIC_RELAXED);
    if (hw && fTraceLastHwFrame) {
        const uint32_t frames = hw - fTraceLastHwFrame;
        __atomic_add_fetch(&fTraceHwFrames[frames < 5u ? frames : 5u], 1u, __ATOMIC_RELAXED);
    }
    fTraceLastPresentNs = nowNs;
    fTraceLastHwFrame = hw;
}

// Work loop, on-demand or periodic: publish the ring as "X1EFrameTrace" using <= 2 contiguous appendBytes spans.
void XnuDisplay::tracePublish(bool summary)
{
    if (!fTrace)
        return;
    if (fTraceSeq != fTracePublishedSeq) {
        const x1e_display_pacing::RingCopySpans spans =
            x1e_display_pacing::computeRingCopySpans(fTraceSeq, kTraceRecords);
        const uint32_t count = spans.firstCount + spans.secondCount;
        const size_t bytes = sizeof(FrameTraceHeader) + static_cast<size_t>(count) * sizeof(FrameTraceRecord);
        if (OSData *data = OSData::withCapacity(static_cast<unsigned>(bytes))) {
            FrameTraceHeader header = {};
            header.magic = 'X1FT';
            header.version = 2;
            header.recordSize = sizeof(FrameTraceRecord);
            header.refreshHz = fRefreshHz;
            header.panelMilliHz = fDpuMilliHz;
            header.count = count;
            header.lastSeq = fTraceSeq;
            header.merged = fTraceMerged;
            bool ok = data->appendBytes(&header, sizeof(header));
            if (ok && spans.firstCount)
                ok = data->appendBytes(&fTrace[spans.firstIndex],
                                       static_cast<unsigned>(spans.firstCount * sizeof(FrameTraceRecord)));
            if (ok && spans.secondCount)
                ok = data->appendBytes(&fTrace[0],
                                       static_cast<unsigned>(spans.secondCount * sizeof(FrameTraceRecord)));
            if (ok)
                setProperty("X1EFrameTrace", data);
            data->release();
        }
        __atomic_store_n(&fTracePublishedSeq, fTraceSeq, __ATOMIC_RELAXED);
    }
    if (!summary)
        return;
    uint32_t intervalBins[kTraceBins];
    uint32_t latencyBins[kTraceBins];
    uint32_t hwFrames[6];
    uint64_t presents = 0;
    for (uint32_t i = 0; i < kTraceBins; i++) {
        intervalBins[i] = __atomic_exchange_n(&fTraceIntervalBins[i], 0u, __ATOMIC_RELAXED);
        latencyBins[i] = __atomic_exchange_n(&fTraceLatencyBins[i], 0u, __ATOMIC_RELAXED);
        presents += intervalBins[i];
    }
    for (uint32_t i = 0; i < 6; i++)
        hwFrames[i] = __atomic_exchange_n(&fTraceHwFrames[i], 0u, __ATOMIC_RELAXED);
    if (presents) {
        IOLog("XnuDisplay: ftrace 10s: %llu present intervals p50 %u p95 %u p99 %u us; submit->present p50 %u p99 %u us; "
              "panel frames per present 0:%u 1:%u 2:%u 3:%u 4:%u 5+:%u; %u merged since boot (panel %u mHz)\n",
              presents, traceBinPercentile(intervalBins, kTraceBins, 50), traceBinPercentile(intervalBins, kTraceBins, 95),
              traceBinPercentile(intervalBins, kTraceBins, 99), traceBinPercentile(latencyBins, kTraceBins, 50),
              traceBinPercentile(latencyBins, kTraceBins, 99), hwFrames[0], hwFrames[1], hwFrames[2], hwFrames[3],
              hwFrames[4], hwFrames[5], fTraceMerged, fDpuMilliHz);
    }
}

void XnuDisplay::publishDpuDiagProperties_gated()
{
    if (!fDpuVsyncActive)
        return;
    setProperty("X1EDpuIrqEnabled", __atomic_load_n(&fDpuIrqActive, __ATOMIC_RELAXED) ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("X1EDpuIrqCount", __atomic_load_n(&fDpuIrqCount, __ATOMIC_RELAXED), 64);
    setProperty("X1EDpuIrqStray", __atomic_load_n(&fDpuIrqStray, __ATOMIC_RELAXED), 64);
    setProperty("X1EDpuIrqLatMaxUs", fDpuIrqLatMaxUs, 64);
    setProperty("X1EDpuSmmuReady", fDpuSmmuReady ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("X1EDpuFlipMode", fDpuFlipMode, 32);
    setProperty("X1EDpuFlips", fDpuFlips, 64);
    setProperty("X1EDpuFlipMaps", fDpuFlipMaps, 64);
    setProperty("X1EDpuFlipFallbacks", fDpuFlipFallbacks, 64);
    setProperty("X1EIomfb273Swaps", __atomic_load_n(&gX1EIomfb273Swaps, __ATOMIC_RELAXED), 64);
    {
        char sbuf[160];
        const uint32_t ff = fDpuLastFbFmt;
        snprintf(sbuf, sizeof(sbuf), "on=%d src=%ux%u enters=%llu frames=%llu lastRefused=%ux%u/%c%c%c%c",
                 fDpuOnBootFb ? 1 : 0, fDpuScaledW, fDpuScaledH, (unsigned long long)fDpuScaledEnters,
                 (unsigned long long)fDpuScaledFrames, fDpuLastFbW, fDpuLastFbH,
                 ff ? static_cast<char>(ff >> 24) : '-', ff ? static_cast<char>(ff >> 16) : '-',
                 ff ? static_cast<char>(ff >> 8) : '-', ff ? static_cast<char>(ff) : '-');
        setProperty("X1EDpuScaled", sbuf);
    }
    setProperty("X1EDpuHwCursorReady", fDpuCursorReady ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("X1EDpuHwCursorUpdates", fDpuHwCursorUpdates, 64);
    publishCursorDiag();
    {
        char lb[320];
        snprintf(lb, sizeof(lb), "on=%d done=%llu t1=%llu t2=%llu t3+=%llu max=%llu timeouts=%llu noflip=%llu pending=%d gpuskip=%llu late=%llu "
                 "slow=%llu slowmax=%u gaveup=%llu",
                 gX1EPresentLatch, fLatchDone, fLatchHist[1], fLatchHist[2], fLatchHist[3],
                 fLatchMaxTicks, fLatchTimeouts, fLatchNoFlip, fLatchPending ? 1 : 0, fGpuFrameSkips, fGpuLateWork,
                 fGpuSlowFrames, fGpuSlowMaxUs, fGpuGaveUp);
        setProperty("X1EPresentLatch", lb);
        snprintf(lb, sizeof(lb), "release=%d calls=%llu nonblock=%llu busy=%llu released=%llu latchReleased=%llu latchHeld=%llu relbuf=%llu",
                 gX1ESwapWaitRelease, fWaitCalls, fWaitNonBlock, fWaitBusy, fWaitReleased,
                 fWaitLatchReleased, fWaitLatchHeld, fRelbufSent);
        setProperty("X1ESwapWait", lb);
        setProperty("X1ERelbufInfoSent", fRelbufSent, 64);
        snprintf(lb, sizeof(lb), "on=%d hits=%llu misses=%llu saved=%llu",
                 gX1ESurfaceFence, fSurfFenceHits, fSurfFenceMisses, fSurfFenceSaved);
        setProperty("X1ESurfFence", lb);
        const uint32_t err0 = fDpuMdp ? fDpuMdp[(0x4000u + 0x138u) / 4u] : 0u;
        const uint32_t err1 = fDpuMdp ? fDpuMdp[(0x6000u + 0x138u) / 4u] : 0u;
        const uint32_t fetch0 = fDpuMdp ? fDpuMdp[(0x4000u + 0x48u) / 4u] : 0u;
        snprintf(lb, sizeof(lb), "mode=%d synced=%u active=%u ubwcFlips=%llu linFlips=%llu hits=%llu misses=%llu fb=%llu err0=%#x err1=%#x fetch0=%#x",
                 __atomic_load_n(&gX1EDpuUbwc, __ATOMIC_RELAXED),
                 fDpuUbwcSynced ? 1u : 0u, fDpuVigIsUbwc ? 1u : 0u,
                 fDpuUbwcFlips, fDpuLinearFlips, fDpuUbwcHits, fDpuUbwcMisses, fDpuUbwcFallbacks,
                 err0, err1, fetch0);
        setProperty("X1EDpuUbwc", lb);
    }
    if (fDpuCb)
        setProperty("X1EDpuSmmuFsr", static_cast<uint64_t>(fDpuCb[0x58u / 4u]), 32);
}

IOReturn XnuDisplay::tracePublishGated(OSObject *owner, void *arg0, void *, void *, void *)
{
    auto *display = OSDynamicCast(XnuDisplay, owner);
    if (!display)
        return kIOReturnBadArgument;
    const int mode = static_cast<int>(reinterpret_cast<uintptr_t>(arg0));
    if (mode == 1 || mode == 2) {
        if (display->traceEnabled())
            display->tracePublish(mode == 2);
    }
    display->publishDpuDiagProperties_gated();
    return kIOReturnSuccess;
}

IOReturn XnuDisplay::triggerTracePublish(int mode)
{
    if (!fDpuRefreshGate)
        return kIOReturnNotReady;
    return fDpuRefreshGate->runAction(tracePublishGated,
                                      reinterpret_cast<void *>(static_cast<uintptr_t>(mode)));
}

IOReturn XnuDisplay::traceEnableGated(OSObject *owner, void *arg0, void *, void *, void *)
{
    auto *display = OSDynamicCast(XnuDisplay, owner);
    if (!display)
        return kIOReturnBadArgument;
    const bool enable = (reinterpret_cast<uintptr_t>(arg0) != 0);
    if (enable) {
        if (!display->fTrace) {
            display->fTrace = static_cast<FrameTraceRecord *>(
                IOMalloc(kTraceRecords * sizeof(FrameTraceRecord)));
        }
        if (!display->fTrace)
            return kIOReturnNoMemory;
        bzero(display->fTrace, kTraceRecords * sizeof(FrameTraceRecord));
        display->fTraceSeq = 0;
        display->fTraceCurrent = kTraceNoPending;
        __atomic_store_n(&display->fTracePending, kTraceNoPending, __ATOMIC_RELEASE);
        display->fTraceLastPresentNs = 0;
        display->fTraceLastHwFrame = 0;
        display->fTraceMerged = 0;
        display->fTracePublishedSeq = 0;
        bzero(display->fTraceIntervalBins, sizeof(display->fTraceIntervalBins));
        bzero(display->fTraceLatencyBins, sizeof(display->fTraceLatencyBins));
        bzero(display->fTraceHwFrames, sizeof(display->fTraceHwFrames));
        __atomic_store_n(&display->fTraceOn, true, __ATOMIC_RELEASE);
        IOLog("XnuDisplay: runtime frame trace ENABLED (X1EFrameTrace)\n");
    } else {
        __atomic_store_n(&display->fTraceOn, false, __ATOMIC_RELEASE);
        __atomic_store_n(&display->fTracePending, kTraceNoPending, __ATOMIC_RELEASE);
        display->fTraceCurrent = kTraceNoPending;
        IOLog("XnuDisplay: runtime frame trace DISABLED\n");
    }
    return kIOReturnSuccess;
}

IOReturn XnuDisplay::setTraceEnabled(bool enable)
{
    if (!fDpuRefreshGate)
        return kIOReturnNotReady;
    return fDpuRefreshGate->runAction(traceEnableGated,
                                      reinterpret_cast<void *>(static_cast<uintptr_t>(enable ? 1u : 0u)));
}

void XnuDisplay::initDpuVsync()
{
    uint32_t enable = 1;
    PE_parse_boot_argn("x1e-dpu-vsync", &enable, sizeof(enable));
    if (!enable)
        return;
    // X1E80100 MDSS DPU MDP block at 0xAE01000 (0x8f000 bytes). Only the INTF frame/line counters are touched.
    IODeviceMemory *mem = IODeviceMemory::withRange(0x0AE01000ULL, 0x8F000ULL);
    if (!mem)
        return;
    fDpuMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!fDpuMap)
        return;
    fDpuMdp = reinterpret_cast<volatile uint32_t *>(fDpuMap->getVirtualAddress());
    uint32_t mdpVer = fDpuMdp[0];
    if (mdpVer == 0 || mdpVer == 0xFFFFFFFFu) {
        IOLog("XnuDisplay: DPU 0xAE01000 unreadable (ver=%#x), beam sync off\n", mdpVer);
        OSSafeReleaseNULL(fDpuMap);
        fDpuMdp = nullptr;
        return;
    }
    auto rd = [&](uint32_t off) -> uint32_t { return fDpuMdp[off / 4u]; };
    // x1e-dpu-linecnt=0: never write INTF_FRAME_LINE_COUNT_EN (the Linux driver sets it to 3 whenever it programs a timing engine).
    uint32_t allowEnable = 1;
    PE_parse_boot_argn("x1e-dpu-linecnt", &allowEnable, sizeof(allowEnable));
    // Scan INTF_0..8 (0x34000 + 0x1000 * i) for the running timing engine whose line counter moves.
    for (uint32_t i = 0; i < 9 && !fDpuVsyncActive; i++) {
        const uint32_t off = 0x34000u + i * 0x1000u;
        const uint32_t te = rd(off + kIntfTimingEngineEn);
        if (!(te & 1u))
            continue;
        const uint32_t hctl = rd(off + kIntfHsyncCtl), hper = hctl >> 16;
        const uint32_t vperPix = rd(off + kIntfVsyncPeriodF0), vstartPix = rd(off + kIntfDisplayVStartF0);
        uint32_t cntEn = rd(off + kIntfFrameLineCountEn);
        uint32_t l0 = rd(off + kIntfLineCount);
        IODelay(300);
        uint32_t l1 = rd(off + kIntfLineCount);
        if (l0 == l1 && (cntEn & 3u) != 3u && allowEnable) {
            fDpuMdp[(off + kIntfFrameLineCountEn) / 4u] = 3u;
            __asm__ volatile("dsb sy" ::: "memory");
            IODelay(300);
            l0 = rd(off + kIntfLineCount);
            IODelay(300);
            l1 = rd(off + kIntfLineCount);
            IOLog("XnuDisplay: DPU INTF_%u line/frame counters were off (en=%#x), enabled\n", i, cntEn);
            cntEn = rd(off + kIntfFrameLineCountEn);
        }
        const uint32_t vtotal = hper ? vperPix / hper : 0, vstart = hper ? vstartPix / hper : 0;
        IOLog("XnuDisplay: DPU ver=%#x INTF_%u (off=%#x) timing engine on: hsync period %u, vtotal %u, v start %u, line %u->%u, cnt-en %#x\n",
              mdpVer, i, off, hper, vtotal, vstart, l0, l1, cntEn);
        if (l0 == l1)
            continue;
        // Measure the panel's real refresh from the frame counter over ~200 ms.
        const uint32_t f0 = rd(off + kIntfFrameCount);
        const uint64_t t0 = mach_absolute_time();
        IOSleep(200);
        const uint32_t f1 = rd(off + kIntfFrameCount);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        fDpuMilliHz = ns ? static_cast<uint32_t>(static_cast<uint64_t>(f1 - f0) * 1000000000000ULL / ns) : 0;
        fDpuIntfOff = off;
        fDpuVTotal = (vtotal > fVideo.v_height && vtotal < 8192u) ? vtotal : static_cast<uint32_t>(fVideo.v_height + 40u);
        fDpuVStart = (vstart <= fDpuVTotal - fVideo.v_height) ? vstart : 0;
        fDpuVsyncActive = true;
        IOLog("XnuDisplay: DPU INTF_%u panel refresh %u.%03u Hz measured (%u frames / %llu us), VBL grid %u Hz%s\n", i,
              fDpuMilliHz / 1000, fDpuMilliHz % 1000, f1 - f0, ns / 1000, fRefreshHz,
              (fDpuMilliHz && (fDpuMilliHz + 1500 < fRefreshHz * 1000u || fDpuMilliHz > fRefreshHz * 1000u + 1500))
                  ? " -- MISMATCH: set droidvm-display-hz to the panel rate" : "");
    }
    // Read-only dump of active VIG/DMA pipes & CTLs for the zero-copy dpu-scanout=2 bring-up.
    static constexpr uint32_t kPipes[10] = {0x4000, 0x6000, 0x8000, 0xA000, 0x24000, 0x26000, 0x28000, 0x2A000, 0x2C000, 0x2E000};
    for (uint32_t p = 0; p < 10; p++) {
        uint32_t sz = rd(kPipes[p] + 0x00u), addr = rd(kPipes[p] + 0x14u), stride = rd(kPipes[p] + 0x24u);
        if (sz && addr) {
            uint32_t sxy = rd(kPipes[p] + 0x08u), osz = rd(kPipes[p] + 0x0Cu), fmt = rd(kPipes[p] + 0x30u);
            IOLog("XnuDisplay: DPU pipe[%u]@%#x sz=%#x xy=%#x out=%#x addr=%#x stride=%#x fmt=%#x\n",
                  p, kPipes[p], sz, sxy, osz, addr, stride, fmt);
        }
    }
    for (uint32_t c = 0; c < 6; c++) {
        const uint32_t cb = 0x15000u + c * 0x1000u;
        const uint32_t intfAct = rd(cb + 0xF4u), fetchAct = rd(cb + 0xFCu), top = rd(cb + 0x14u);
        if (intfAct || fetchAct) {
            IOLog("XnuDisplay: DPU ctl[%u]@%#x intf_act=%#x fetch_act=%#x top=%#x flush=%#x active=%#x\n",
                  c, cb, intfAct, fetchAct, top, rd(cb + 0x18u), rd(cb + 0x110u));
        }
    }
    if (!fDpuVsyncActive) {
        IOLog("XnuDisplay: DPU ver=%#x no live INTF line counter found, beam sync off\n", mdpVer);
        OSSafeReleaseNULL(fDpuMap);
        fDpuMdp = nullptr;
        return;
    }
    // x1e-dpu-pll=0: keep the free-running timer VBL grid. Otherwise lock the grid's phase to the panel when its rate matches.
    uint32_t pll = 1;
    PE_parse_boot_argn("x1e-dpu-pll", &pll, sizeof(pll));
    fDpuPll = pll && fDpuMilliHz + 1500 >= fRefreshHz * 1000u && fDpuMilliHz <= fRefreshHz * 1000u + 1500;
    IOLog("XnuDisplay: DPU beam sync on (INTF off %#x, vtotal %u, v start %u), VBL phase lock %s\n", fDpuIntfOff, fDpuVTotal,
          fDpuVStart, fDpuPll ? "on" : "off");
    dumpDpuEdpTimingReadOnly();
    probeDisplaySmmuReadOnly();
    initDpuSmmuStage1();
    initDpuVsyncIrq();
    if (fDpu90HzMode >= 2u) {
        IOLog("[x1e-g5-5] boot-time default 90 Hz switch (x1e-dpu-90hz=%u)\n", fDpu90HzMode);
        runDpu90HzSwitchAsync(true);
    }
}

// G5-1: Read-only dump of DPU INTF_5 and eDP controller (0x0AEA0000) timing/MSA registers (zero MMIO writes).
void XnuDisplay::dumpDpuEdpTimingReadOnly()
{
    uint32_t wantDump = 1;
    PE_parse_boot_argn("x1e-dpu-g51-dump", &wantDump, sizeof(wantDump));
    if (!wantDump || !fDpuMdp || !fDpuIntfOff)
        return;

    auto rdIntf = [&](uint32_t regOff) -> uint32_t {
        return fDpuMdp[(fDpuIntfOff + regOff) / 4u];
    };
    const uint32_t i00 = rdIntf(0x00u), i04 = rdIntf(0x04u), i08 = rdIntf(0x08u), i0c = rdIntf(0x0Cu);
    const uint32_t i14 = rdIntf(0x14u), i1c = rdIntf(0x1Cu), i24 = rdIntf(0x24u), i2c = rdIntf(0x2Cu);
    const uint32_t i34 = rdIntf(0x34u), i3c = rdIntf(0x3Cu), i40 = rdIntf(0x40u), i48 = rdIntf(0x48u);
    const uint32_t i50 = rdIntf(0x50u), i60 = rdIntf(0x60u), i64 = rdIntf(0x64u), i8c = rdIntf(0x8Cu);
    const uint32_t i90 = rdIntf(0x90u), i94 = rdIntf(0x94u), ia8 = rdIntf(0xA8u), iac = rdIntf(0xACu);
    const uint32_t ib0 = rdIntf(0xB0u), i170 = rdIntf(0x170u), i1d8 = rdIntf(0x1D8u), i1dc = rdIntf(0x1DCu);
    const uint32_t i224 = rdIntf(0x224u), i234 = rdIntf(0x234u), i25c = rdIntf(0x25Cu), i26c = rdIntf(0x26Cu);

    IOLog("[x1e-g5-1] INTF(off=%#x mHz=%u): 0x00=%#x 0x04=%#x HSYNC(0x08)=%#x VPER(0x0c)=%#x VPW(0x14)=%#x VSTART(0x1c)=%#x VEND(0x24)=%#x ACT_VS(0x2c)=%#x ACT_VE(0x34)=%#x\n",
          fDpuIntfOff, fDpuMilliHz, i00, i04, i08, i0c, i14, i1c, i24, i2c, i34);
    IOLog("[x1e-g5-1] INTF2: DHCTL(0x3c)=%#x AHCTL(0x40)=%#x 0x48=%#x 0x50=%#x 0x60=%#x 0x64=%#x 0x8c=%#x 0x90=%#x 0x94=%#x 0xa8=%#x 0xac=%#x 0xb0=%#x 0x170=%#x 0x1d8=%#x 0x1dc=%#x 0x224=%#x 0x234=%#x 0x25c=%#x 0x26c=%#x\n",
          i3c, i40, i48, i50, i60, i64, i8c, i90, i94, ia8, iac, ib0, i170, i1d8, i1dc, i224, i234, i25c, i26c);

    IODeviceMemory *edpMem = IODeviceMemory::withRange(0x0AEA0000ULL, 0x2000ULL);
    if (!edpMem) {
        IOLog("[x1e-g5-1] eDP 0x0AEA0000: IODeviceMemory::withRange failed\n");
        return;
    }
    IOMemoryMap *edpMap = edpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    edpMem->release();
    if (!edpMap) {
        IOLog("[x1e-g5-1] eDP 0x0AEA0000: map failed\n");
        return;
    }
    const volatile uint32_t *edp = reinterpret_cast<const volatile uint32_t *>(edpMap->getVirtualAddress());
    auto rdEdp = [&](uint32_t off) -> uint32_t { return edp[off / 4u]; };

    const uint32_t hwVer = rdEdp(0x00u);
    if (hwVer == 0u || hwVer == 0xFFFFFFFFu) {
        IOLog("[x1e-g5-1] eDP 0x0AEA0000 unreadable (HW_VERSION=%#x)\n", hwVer);
        OSSafeReleaseNULL(edpMap);
        return;
    }

    const uint32_t ahb10 = rdEdp(0x10u), ahb1c = rdEdp(0x1Cu);
    auto rdLink = [&](uint32_t off) -> uint32_t { return rdEdp(0x400u + off); };
    const uint32_t l00 = rdLink(0x00u), l04 = rdLink(0x04u), l08 = rdLink(0x08u), l10 = rdLink(0x10u);
    const uint32_t l18 = rdLink(0x18u), l1c = rdLink(0x1Cu), l20 = rdLink(0x20u), l24 = rdLink(0x24u);
    const uint32_t l28 = rdLink(0x28u), l2c = rdLink(0x2Cu), l30 = rdLink(0x30u), l34 = rdLink(0x34u);
    const uint32_t l38 = rdLink(0x38u), l40 = rdLink(0x40u), l44 = rdLink(0x44u), l48 = rdLink(0x48u), l4c = rdLink(0x4Cu);
    const uint32_t l100 = rdLink(0x100u), l108 = rdLink(0x108u);
    const uint32_t l120 = rdLink(0x120u), l124 = rdLink(0x124u), l128 = rdLink(0x128u), l12c = rdLink(0x12Cu);
    const uint32_t l130 = rdLink(0x130u), l134 = rdLink(0x134u), l138 = rdLink(0x138u), l13c = rdLink(0x13Cu);

    auto rdP0 = [&](uint32_t off) -> uint32_t { return rdEdp(0x1000u + off); };
    const uint32_t p10 = rdP0(0x10u), p14 = rdP0(0x14u), p64 = rdP0(0x64u), p68 = rdP0(0x68u);
    const uint32_t p6c = rdP0(0x6Cu), p74 = rdP0(0x74u), p78 = rdP0(0x78u), p80 = rdP0(0x80u);
    OSSafeReleaseNULL(edpMap);

    IOLog("[x1e-g5-1] dp_ahb: ver=%#x 0x10=%#x 0x1c=%#x | dp_p0: 0x10=%#x 0x14=%#x 0x64=%#x 0x68=%#x 0x6c=%#x 0x74=%#x 0x78=%#x 0x80=%#x\n",
          hwVer, ahb10, ahb1c, p10, p14, p64, p68, p6c, p74, p78, p80);
    IOLog("[x1e-g5-1] dp_link: 0x00=%#x 0x04=%#x 0x08=%#x 0x10=%#x 0x18=%#x TOT(0x1c)=%#x ST(0x20)=%#x 0x24=%#x ACT(0x28)=%#x POL(0x2c)=%#x 0x30=%#x 0x34=%#x 0x38=%#x 0x40=%#x\n",
          l00, l04, l08, l10, l18, l1c, l20, l24, l28, l2c, l30, l34, l38, l40);
    IOLog("[x1e-g5-1] dp_link2: 0x44=%#x 0x48=%#x 0x4c=%#x 0x100=%#x 0x108=%#x 0x120=%#x 0x124=%#x 0x128=%#x 0x12c=%#x 0x130=%#x 0x134=%#x 0x138=%#x 0x13c=%#x\n",
          l44, l48, l4c, l100, l108, l120, l124, l128, l12c, l130, l134, l138, l13c);

    char prop[512];
    snprintf(prop, sizeof(prop),
             "mHz=%u intf(08=%#x 0c=%#x 14=%#x 1c=%#x 24=%#x 2c=%#x 34=%#x 3c=%#x 40=%#x) "
             "ahb(00=%#x) link(00=%#x 08=%#x 1c=%#x 20=%#x 24=%#x 28=%#x 2c=%#x 30=%#x 34=%#x 40=%#x 120=%#x 124=%#x 128=%#x 12c=%#x 130=%#x 134=%#x 138=%#x 13c=%#x) "
             "p0(10=%#x 14=%#x 64=%#x 68=%#x 6c=%#x 74=%#x 78=%#x 80=%#x)",
             fDpuMilliHz, i08, i0c, i14, i1c, i24, i2c, i34, i3c, i40,
             hwVer, l00, l08, l1c, l20, l24, l28, l2c, l30, l34, l40,
             l120, l124, l128, l12c, l130, l134, l138, l13c,
             p10, p14, p64, p68, p6c, p74, p78, p80);
    setProperty("X1EG51TimingDump", prop);
}

bool XnuDisplay::triggerDpu90HzSwitch(bool to90)
{
    if (!fDpuVsyncActive || !fDpuMdp || !fDpu90HzCall)
        return false;
    int expected = __atomic_load_n(&fDpu90HzState, __ATOMIC_ACQUIRE);
    if (expected == 1)
        return false;
    if (to90 && expected == -1)
        return false; // locked at 60 Hz after auto-revert this boot
    if (!__atomic_compare_exchange_n(&fDpu90HzState, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    thread_call_enter1(fDpu90HzCall, reinterpret_cast<thread_call_param_t>(to90 ? 1 : 0));
    return true;
}

IOReturn XnuDisplay::applyActiveRefreshGated(OSObject *owner, void *arg0, void *arg1, void *, void *)
{
    auto *d = OSDynamicCast(XnuDisplay, owner);
    if (!d)
        return kIOReturnBadArgument;
    const uint32_t targetHz = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg0));
    const uint32_t measuredMilliHz = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg1));
    if (targetHz == 90u) {
        d->fDpuVTotal = 1920u;
        d->fDpuVStart = 80u;
    } else {
        d->fDpuVTotal = 2880u;
        d->fDpuVStart = 1040u;
    }
    if (measuredMilliHz)
        d->fDpuMilliHz = measuredMilliHz;
    d->fRefreshHz = targetHz;
    uint32_t pll = 1;
    PE_parse_boot_argn("x1e-dpu-pll", &pll, sizeof(pll));
    d->fDpuPll = pll && d->fDpuMilliHz + 1500 >= targetHz * 1000u && d->fDpuMilliHz <= targetHz * 1000u + 1500;
    d->fVBLDue = 0;
    d->fLastVSyncStamp = 0;
    d->fPrevVblTs = 0;
    d->fPeriodEst.reset();
    d->fDpuRateWinStartNs = 0;
    d->fDpuRateWinStartFrame = 0;
    if (d->fVBL) {
        d->fVBL->cancelTimeout();
        d->scheduleNextVBL();
    }
    iomfbSetDisplayRefreshProperties(d);
    d->setProperty("X1EDpuPanelMilliHz", d->fDpuMilliHz, 32);
    for (unsigned i = 0; i < d->fTimingCount; i++) {
        if (d->fTimingHz[i] == targetHz) {
            d->setProperty("DPTimingModeId", static_cast<uint64_t>(kTimingID + i), 32);
            break;
        }
    }
    IOLog("[x1e-g5-3] active display timing updated to %u Hz (measured %u.%03u Hz, vtotal=%u vstart=%u pll=%s)\n",
          targetHz, d->fDpuMilliHz / 1000u, d->fDpuMilliHz % 1000u, d->fDpuVTotal, d->fDpuVStart, d->fDpuPll ? "on" : "off");
    return kIOReturnSuccess;
}

void XnuDisplay::runDpu90HzSwitchAsync(bool to90)
{
    if (!fDpuMdp || !fDpuVsyncActive) {
        __atomic_store_n(&fDpu90HzState, 0, __ATOMIC_RELEASE);
        return;
    }
    int cur = __atomic_load_n(&fDpu90HzState, __ATOMIC_ACQUIRE);
    if (cur == -1 && to90) {
        return;
    }
    __atomic_store_n(&fDpu90HzState, 1, __ATOMIC_RELEASE);

    IODeviceMemory *edpMem = IODeviceMemory::withRange(x1e_dpu::kEdpPhysBase, x1e_dpu::kEdpPhysSize);
    if (!edpMem) {
        __atomic_store_n(&fDpu90HzState, 0, __ATOMIC_RELEASE);
        setProperty("X1EG5Status", "edp-range-failed");
        return;
    }
    IOMemoryMap *edpMap = edpMem->map(kIOMapAnywhere | kIOMapInhibitCache);
    edpMem->release();
    if (!edpMap) {
        __atomic_store_n(&fDpu90HzState, 0, __ATOMIC_RELEASE);
        setProperty("X1EG5Status", "edp-map-failed");
        return;
    }

    struct KernelTimingCtx {
        XnuDisplay *self;
        volatile uint32_t *edp;
    } kctx = { this, reinterpret_cast<volatile uint32_t *>(edpMap->getVirtualAddress()) };

    x1e_dpu::X1EDpuTimingOps ops = {};
    ops.ctx = &kctx;
    ops.rdMdp = [](void *c, uint32_t off) -> uint32_t {
        return static_cast<KernelTimingCtx *>(c)->self->fDpuMdp[off / 4u];
    };
    ops.wrMdp = [](void *c, uint32_t off, uint32_t val) {
        static_cast<KernelTimingCtx *>(c)->self->fDpuMdp[off / 4u] = val;
    };
    ops.rdEdp = [](void *c, uint32_t off) -> uint32_t {
        return static_cast<KernelTimingCtx *>(c)->edp[off / 4u];
    };
    ops.wrEdp = [](void *c, uint32_t off, uint32_t val) {
        static_cast<KernelTimingCtx *>(c)->edp[off / 4u] = val;
    };
    ops.nowNs = [](void *) -> uint64_t {
        return traceNowNs();
    };
    ops.delayUs = [](void *, uint32_t us) {
        IODelay(us);
    };
    ops.sleepMs = [](void *, uint32_t ms) {
        IOSleep(ms);
    };
    ops.lockCtl = [](void *c) {
        auto *self = static_cast<KernelTimingCtx *>(c)->self;
        if (self->fDpuCtlLock)
            IOLockLock(self->fDpuCtlLock);
    };
    ops.unlockCtl = [](void *c) {
        auto *self = static_cast<KernelTimingCtx *>(c)->self;
        if (self->fDpuCtlLock)
            IOLockUnlock(self->fDpuCtlLock);
    };
    ops.irqCount = [](void *c) -> uint64_t {
        return __atomic_load_n(&static_cast<KernelTimingCtx *>(c)->self->fDpuIrqCount, __ATOMIC_ACQUIRE);
    };
    ops.irqActive = [](void *c) -> bool {
        return __atomic_load_n(&static_cast<KernelTimingCtx *>(c)->self->fDpuIrqActive, __ATOMIC_ACQUIRE);
    };

    const x1e_dpu::X1EDpuSwitchResult r = x1e_dpu::x1eSwitchDpuEdpTiming(
        ops, fDpuIntfOff, to90, fDpu90HzMinMilliHz, fDpu90HzMaxMilliHz);
    OSSafeReleaseNULL(edpMap);

    char status[256];
    snprintf(status, sizeof(status),
             "to=%u ok=%u reverted=%u revOk=%u reason=%s mHz=%u revMHz=%u latchUs=%u ur=%#x irqDelta=%llu pf=%#x",
             to90 ? 90u : 60u, r.ok ? 1u : 0u, r.reverted ? 1u : 0u, r.revertOk ? 1u : 0u,
             r.reason ? r.reason : "?", r.measuredMilliHz, r.revertMilliHz, r.latchUs,
             r.underrunMask, static_cast<unsigned long long>(r.irqDelta), r.progFetch);
    setProperty("X1EG5Status", status);
    IOLog("[x1e-g5-3] %s\n", status);

    if (r.ok) {
        const uint32_t newHz = to90 ? 90u : 60u;
        __atomic_store_n(&fDpu90HzState, to90 ? 2 : 0, __ATOMIC_RELEASE);
        if (fDpuRefreshGate) {
            fDpuRefreshGate->runAction(applyActiveRefreshGated,
                                       reinterpret_cast<void *>(static_cast<uintptr_t>(newHz)),
                                       reinterpret_cast<void *>(static_cast<uintptr_t>(r.measuredMilliHz)),
                                       nullptr, nullptr);
        }
    } else if (r.reverted) {
        __atomic_store_n(&fDpu90HzState, -1, __ATOMIC_RELEASE);
        if (r.revertMilliHz) {
            if (fDpuRefreshGate) {
                fDpuRefreshGate->runAction(applyActiveRefreshGated,
                                           reinterpret_cast<void *>(static_cast<uintptr_t>(60u)),
                                           reinterpret_cast<void *>(static_cast<uintptr_t>(r.revertMilliHz)),
                                           nullptr, nullptr);
            }
        }
    } else {
        __atomic_store_n(&fDpu90HzState, to90 ? 0 : 2, __ATOMIC_RELEASE);
        if (to90 && fRefreshHz != 60u && fDpuRefreshGate) {
            fDpuRefreshGate->runAction(applyActiveRefreshGated,
                                       reinterpret_cast<void *>(static_cast<uintptr_t>(60u)),
                                       nullptr, nullptr, nullptr);
        }
    }
}

void XnuDisplay::updateG5RateAndUnderrun_gated()
{
    if (!fDpuMdp || !fDpuVsyncActive)
        return;

    const int state = __atomic_load_n(&fDpu90HzState, __ATOMIC_ACQUIRE);
    if (state != 1) {
        const uint32_t stat = fDpuMdp[x1e_dpu::kMdpIntrStatOff / 4u];
        if (stat & x1e_dpu::kIntf5UnderrunBit) {
            fDpuMdp[x1e_dpu::kMdpIntrClrOff / 4u] = x1e_dpu::kIntf5UnderrunBit;
            __asm__ volatile("dsb sy" ::: "memory");
            fDpuUnderrunCount++;
            fDpuUnderrunPropInit = true;
            setProperty("X1EDpuUnderrunCount", fDpuUnderrunCount, 64);
            if (fDpuUnderrunCount <= 16ULL || (fDpuUnderrunCount % 100ULL) == 0ULL) {
                IOLog("[x1e-g5-4] INTF_5 runtime underrun #%llu (stat=%#x hz=%u)\n",
                      static_cast<unsigned long long>(fDpuUnderrunCount), stat, fRefreshHz);
            }
            if (__atomic_load_n(&gX1EDpuUbwc, __ATOMIC_RELAXED) > 0 && fDpuVigIsUbwc &&
                fDpuUnderrunCount >= fDpuUbwcUnderrunBase + 3ULL) {
                __atomic_store_n(&gX1EDpuUbwc, 0, __ATOMIC_RELEASE);
                adrenoSetScanoutUbwc(false);
                fDpuUbwcSynced = false;
                fDpuUbwcFallbacks++;
                if (fShown)
                    requestCopy(fShown, true, 0ULL);
                IOLog("XnuDisplay: G4e UBWC auto-reverted to linear after 3 underruns (count=%llu)\n",
                      static_cast<unsigned long long>(fDpuUnderrunCount));
            }
        } else if (!fDpuUnderrunPropInit) {
            fDpuUnderrunPropInit = true;
            setProperty("X1EDpuUnderrunCount", 0ULL, 64);
        }
    }

    const uint32_t curFrame = fDpuMdp[(fDpuIntfOff + kIntfFrameCount) / 4u];
    const uint64_t nowNs = traceNowNs();
    if (fDpuRateWinStartNs == 0ULL || curFrame <= fDpuRateWinStartFrame) {
        fDpuRateWinStartNs = nowNs;
        fDpuRateWinStartFrame = curFrame;
        return;
    }
    const uint64_t dtNs = nowNs - fDpuRateWinStartNs;
    if (dtNs >= 10000000000ULL) {
        const uint32_t df = curFrame - fDpuRateWinStartFrame;
        const uint32_t mHz = x1e_dpu::x1eComputeMilliHz(df, dtNs);
        if (mHz) {
            fDpuPrecise10sMilliHz = mHz;
            fDpuMilliHz = mHz;
            setProperty("X1EDpuPanelMilliHz", mHz, 32);
            if (!fDpu10sLogged) {
                fDpu10sLogged = true;
                IOLog("[x1e-g5-2] 10s precise panel refresh: %u.%03u Hz (%u frames / %llu us)\n",
                      mHz / 1000u, mHz % 1000u, df, static_cast<unsigned long long>(dtNs / 1000ULL));
            }
        }
        fDpuRateWinStartNs = nowNs;
        fDpuRateWinStartFrame = curFrame;
    }
}

// G4-0: Read-only survey of APPS SMMU (0x15000000) MDSS stream slots & context banks (zero MMIO writes).
void XnuDisplay::probeDisplaySmmuReadOnly()
{
    uint32_t wantProbe = 0;
    PE_parse_boot_argn("x1e-dpu-smmu-probe", &wantProbe, sizeof(wantProbe));
    if (!wantProbe)
        return;

    static constexpr IOPhysicalAddress kAppsSmmuPhys = 0x15000000ULL;
    IODeviceMemory *hdrMem = IODeviceMemory::withRange(kAppsSmmuPhys, 0x10000ULL);
    if (!hdrMem) {
        IOLog("XnuDisplay: G4-0 APPS SMMU header range unavailable\n");
        return;
    }
    IOMemoryMap *hdrMap = hdrMem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    hdrMem->release();
    if (!hdrMap) {
        IOLog("XnuDisplay: G4-0 APPS SMMU header map failed\n");
        return;
    }
    volatile const uint32_t *smmu = reinterpret_cast<volatile const uint32_t *>(hdrMap->getVirtualAddress());
    const uint32_t cr0  = smmu[0x00u / 4u];
    const uint32_t idr0 = smmu[0x20u / 4u];
    const uint32_t idr1 = smmu[0x24u / 4u];
    const uint32_t idr2 = smmu[0x28u / 4u];
    const uint32_t stride   = (idr1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t numPages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t numSmrg  = idr0 & 0xFFu;
    const uint32_t numCb    = idr1 & 0xFFu;
    IOLog("XnuDisplay: G4-0 APPS SMMU (0x15000000, RO): CR0=%#x IDR0=%#x IDR1=%#x IDR2=%#x stride=%#x pages=%u smrg=%u cb=%u\n",
          cr0, idr0, idr1, idr2, stride, numPages, numSmrg, numCb);

    uint32_t validSmr = 0;
    uint32_t mdssCbs[8];
    uint32_t mdssCbCount = 0;
    for (uint32_t i = 0; i < numSmrg && i < 128u; i++) {
        const uint32_t smr  = smmu[(0x800u + i * 4u) / 4u];
        const uint32_t s2cr = smmu[(0xC00u + i * 4u) / 4u];
        if (!(smr & 0x80000000u))
            continue;
        validSmr++;
        const uint32_t sid  = smr & 0x7FFFu;
        const uint32_t mask = (smr >> 16) & 0x7FFFu;
        const uint32_t type = (s2cr >> 16) & 0x3u; // 0=Translation, 1=Bypass, 2=Fault
        const uint32_t cb   = s2cr & 0xFFu;
        if ((sid & 0x1F00u) == 0x1C00u) {
            IOLog("XnuDisplay: G4-0 MDSS SMR[%u]=%#x (sid=%#x mask=%#x) S2CR[%u]=%#x (type=%u cb=%u)\n",
                  i, smr, sid, mask, i, s2cr, type, cb);
            if (type == 0u && cb < numCb) {
                bool dup = false;
                for (uint32_t k = 0; k < mdssCbCount; k++) {
                    if (mdssCbs[k] == cb) { dup = true; break; }
                }
                if (!dup && mdssCbCount < 8u)
                    mdssCbs[mdssCbCount++] = cb;
            }
        }
    }
    IOLog("XnuDisplay: G4-0 APPS SMMU scan done: %u valid SMRs, %u MDSS translation CB(s)\n", validSmr, mdssCbCount);
    hdrMap->release();

    if (mdssCbCount == 0u || stride == 0u)
        return;

    const uint64_t totalBytes = static_cast<uint64_t>(numPages + numCb) * stride;
    if (totalBytes > 0x400000ULL) {
        IOLog("XnuDisplay: G4-0 APPS SMMU size %#llx exceeds 4 MiB RO cap, skipping CB dump\n", (unsigned long long)totalBytes);
        return;
    }
    IODeviceMemory *fullMem = IODeviceMemory::withRange(kAppsSmmuPhys, totalBytes);
    if (!fullMem)
        return;
    IOMemoryMap *fullMap = fullMem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    fullMem->release();
    if (!fullMap)
        return;
    volatile const uint8_t *base8 = reinterpret_cast<volatile const uint8_t *>(fullMap->getVirtualAddress());
    auto r32 = [&](uint64_t off) -> uint32_t {
        return *reinterpret_cast<volatile const uint32_t *>(base8 + off);
    };
    auto r64 = [&](uint64_t off) -> uint64_t {
        uint32_t lo = r32(off), hi = r32(off + 4u);
        return (static_cast<uint64_t>(hi) << 32) | lo;
    };
    const uint64_t gr1 = stride;
    for (uint32_t k = 0; k < mdssCbCount; k++) {
        const uint32_t cb = mdssCbs[k];
        const uint32_t cbar  = r32(gr1 + cb * 4u);
        const uint32_t cba2r = r32(gr1 + 0x800u + cb * 4u);
        const uint64_t cbOff = static_cast<uint64_t>(numPages + cb) * stride;
        const uint32_t sctlr = r32(cbOff + 0x00u);
        const uint32_t tcr2  = r32(cbOff + 0x10u);
        const uint64_t ttbr0 = r64(cbOff + 0x20u);
        const uint64_t ttbr1 = r64(cbOff + 0x28u);
        const uint32_t tcr   = r32(cbOff + 0x30u);
        const uint32_t fsr   = r32(cbOff + 0x58u);
        IOLog("XnuDisplay: G4-0 MDSS CB%u: CBAR=%#x CBA2R=%#x SCTLR=%#x TCR=%#x TCR2=%#x TTBR0=%#llx TTBR1=%#llx FSR=%#x\n",
              cb, cbar, cba2r, sctlr, tcr, tcr2,
              (unsigned long long)ttbr0, (unsigned long long)ttbr1, fsr);
    }
    fullMap->release();
}

// G4b helpers: cache clean + CB TLB invalidate (inspired by BSD-2-Clause-Patent UniXNU-j716f J716fDpuScanout.cpp)
static void dpuCacheClean(const void *ptr, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(ptr);
    for (size_t off = 0; off < len; off += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(p + off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool dpuCbTlbFlush(volatile uint32_t *cb)
{
    cb[0x618u / 4u] = 0u; // TLBIALL
    cb[0x7F0u / 4u] = 0u; // TLBSYNC
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned spin = 0; spin < 100000u; ++spin) {
        if ((cb[0x7F4u / 4u] & 1u) == 0u) // TLBSTATUS.SACTIVE == 0
            return true;
    }
    return false;
}

void XnuDisplay::revertDpuSmmuToBypass(const char *reason, uint32_t fsr)
{
    // Restore VIG_0 / VIG_1 back to boot GOP scanout and detach DMA_0/DMA_1 hw cursor first.
    if (fDpuMdp) {
        if (fDpuCursorReady) {
            fDpuMdp[(0x15000u + 0x00u) / 4u] = fDpuCtlLayer0Orig;
            fDpuMdp[(0x15000u + 0x04u) / 4u] = fDpuCtlLayer1Orig;
            fDpuMdp[(0x15000u + 0xFCu) / 4u] = fDpuCtlFetchActOrig;
            fDpuCtlLayer0Cur = fDpuCtlLayer0Orig;
            fDpuCtlLayer1Cur = fDpuCtlLayer1Orig;
            fDpuCtlFetchActCur = fDpuCtlFetchActOrig;
            fDpuCursorReady = false;
            fDpuCursorLeftOn = fDpuCursorRightOn = false;
        }
        programVig01LinearLocked(fDpuBootAddr, fDpuBootStride);
        fDpuVigIsUbwc = false;
        __asm__ volatile("dsb sy" ::: "memory");
        // CTL_0 FLUSH VIG_0|VIG_1|VIG_2|LM_0|LM_1|DMA_0|DMA_1 and the CTL itself (bit 17), so the restored CTL_LAYER takes effect
        fDpuMdp[(0x15000u + 0x18u) / 4u] = 0x7u | (1u << 6) | (1u << 7) | (1u << 11) | (1u << 12) | (1u << 17);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (fDpuCb) {
        const uint32_t farLo  = fDpuCb[0x60u / 4u];
        const uint32_t farHi  = fDpuCb[0x64u / 4u];
        const uint32_t fsynr0 = fDpuCb[0x68u / 4u];
        fDpuCb[0x00u / 4u] = fDpuCbSavedSctlr;
        __asm__ volatile("dsb sy; isb" ::: "memory");
        fDpuCb[0x20u / 4u] = fDpuCbSavedRegs[0];
        fDpuCb[0x24u / 4u] = fDpuCbSavedRegs[1];
        fDpuCb[0x10u / 4u] = fDpuCbSavedRegs[2];
        fDpuCb[0x30u / 4u] = fDpuCbSavedRegs[3];
        fDpuCb[0x38u / 4u] = fDpuCbSavedRegs[4];
        if (fsr & (1u << 30))
            fDpuCb[0x08u / 4u] = 1u; // RESUME (terminate stalled txn)
        if (fsr & kDpuSmmuFaultMask)
            fDpuCb[0x58u / 4u] = fsr;
        (void)dpuCbTlbFlush(fDpuCb);
        IOLog("XnuDisplay: G4b REVERTED to bypass (%s): fsr=%#x far=%#x:%08x fsynr0=%#x\n",
              reason, fsr, farHi, farLo, fsynr0);
    } else {
        IOLog("XnuDisplay: G4b REVERTED (%s): fsr=%#x\n", reason, fsr);
    }
    fDpuSmmuReady = false;
    setProperty("X1EDpuSmmuReady", kOSBooleanFalse);
}

// G4b: In-place Stage-1 translation on APPS SMMU CB4 (never touches SMR/S2CR!).
// Controlled by boot-arg x1e-dpu-flip: 0=off, 1=CB4 Stage-1 identity only, 2=zero-copy VIG_0/VIG_1 flip.
void XnuDisplay::initDpuSmmuStage1()
{
    fDpuFlipMode = 0;
    PE_parse_boot_argn("x1e-dpu-flip", &fDpuFlipMode, sizeof(fDpuFlipMode));
    if (fDpuFlipMode == 0u || !fDpuMdp)
        return;

    // Record live boot GOP scanout parameters from VIG_0 for guaranteed revert.
    const uint32_t bootAddr = fDpuMdp[(0x4000u + 0x14u) / 4u];
    const uint32_t bootStride = fDpuMdp[(0x4000u + 0x24u) / 4u] & 0xFFFFu;
    if (bootAddr) fDpuBootAddr = bootAddr;
    if (bootStride) fDpuBootStride = bootStride;
    fDpuVigOrigFmt    = fDpuMdp[(0x4000u + 0x30u) / 4u];
    fDpuVigOrigUnpack = fDpuMdp[(0x4000u + 0x34u) / 4u];
    fDpuVigOrigOp     = fDpuMdp[(0x4000u + 0x38u) / 4u];
    fDpuVigOrigUbwc   = fDpuMdp[(0x4000u + 0x44u) / 4u];
    fDpuVigOrigFetch  = fDpuMdp[(0x4000u + 0x48u) / 4u];
    uint32_t wantUbwc = 0u;
    PE_parse_boot_argn("x1e-dpu-ubwc", &wantUbwc, sizeof(wantUbwc));
    if (wantUbwc > 2u) wantUbwc = 2u;
    __atomic_store_n(&gX1EDpuUbwc, static_cast<int>(wantUbwc), __ATOMIC_RELEASE);

    static constexpr IOPhysicalAddress kAppsSmmuPhys = 0x15000000ULL;
    // First map 0xD0000 bytes (covers GR0 + GR1 + CB0..CB73 on X1E80100: (128+74)*0x1000 = 0xCA000).
    IODeviceMemory *mem = IODeviceMemory::withRange(kAppsSmmuPhys, 0xD0000ULL);
    if (!mem) {
        IOLog("XnuDisplay: G4b APPS SMMU range unavailable\n");
        return;
    }
    fDpuSmmuMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!fDpuSmmuMap) {
        IOLog("XnuDisplay: G4b APPS SMMU map failed\n");
        return;
    }
    volatile uint32_t *smmu = reinterpret_cast<volatile uint32_t *>(fDpuSmmuMap->getVirtualAddress());
    const uint32_t idr0 = smmu[0x20u / 4u];
    const uint32_t idr1 = smmu[0x24u / 4u];
    const uint32_t idr2 = smmu[0x28u / 4u];
    const uint32_t stride   = (idr1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t numPages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t numSmrg  = idr0 & 0xFFu;
    const uint32_t numCb    = idr1 & 0xFFu;
    if (stride != 0x1000u || (numPages + numCb) * stride > 0xD0000u) {
        IOLog("XnuDisplay: G4b unexpected SMMU geometry stride=%#x pages=%u cb=%u\n", stride, numPages, numCb);
        OSSafeReleaseNULL(fDpuSmmuMap);
        return;
    }

    // Locate the active MDSS stream slot (SID 0x1c00) and verify preconditions before any write.
    uint32_t mdssCb = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < numSmrg && i < 128u; i++) {
        const uint32_t smr = smmu[(0x800u + i * 4u) / 4u];
        if (!(smr & 0x80000000u)) continue;
        const uint32_t sid = smr & 0x7FFFu;
        if ((sid & 0x1F00u) == 0x1C00u) {
            const uint32_t s2cr = smmu[(0xC00u + i * 4u) / 4u];
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) < numCb) {
                mdssCb = s2cr & 0xFFu;
                break;
            }
        }
    }
    if (mdssCb == 0xFFFFFFFFu) {
        IOLog("XnuDisplay: G4b MDSS translation CB not found\n");
        OSSafeReleaseNULL(fDpuSmmuMap);
        return;
    }

    const uint32_t cbar  = smmu[(stride + mdssCb * 4u) / 4u];
    const uint32_t cba2r = smmu[(stride + 0x800u + mdssCb * 4u) / 4u];
    volatile uint32_t *cb = smmu + ((numPages + mdssCb) * stride) / 4u;
    const uint32_t oldSctlr = cb[0x00u / 4u];
    if (((cbar >> 16) & 3u) != 1u || (cba2r & 1u) == 0u || (oldSctlr & 1u) != 0u) {
        IOLog("XnuDisplay: G4b CB%u precondition failed cbar=%#x cba2r=%#x sctlr=%#x\n",
              mdssCb, cbar, cba2r, oldSctlr);
        OSSafeReleaseNULL(fDpuSmmuMap);
        return;
    }

    // Allocate 66 contiguous 4 KiB pages (264 KiB): page 0=L1, page 1=L2, pages 2..65=L3 (4 x 32 MiB slots).
    const size_t ptBytes = (kDpuSmmuTotalPages + (gX1ESecondPort ? kExternalTables : 0u)) * 4096u;
    fDpuPtDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone),
        ptBytes, 4096u);
    if (!fDpuPtDesc) {
        IOLog("XnuDisplay: G4b page-table alloc failed\n");
        OSSafeReleaseNULL(fDpuSmmuMap);
        return;
    }
    fDpuPtVa = static_cast<uint64_t *>(fDpuPtDesc->getBytesNoCopy());
    IOByteCount segLen = 0;
    fDpuPtPa = static_cast<uint64_t>(fDpuPtDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
    if (!fDpuPtVa || !fDpuPtPa || (fDpuPtPa & 0xFFFULL) != 0ULL || segLen < ptBytes) {
        IOLog("XnuDisplay: G4b page-table PA invalid pa=%#llx seg=%llu\n",
              (unsigned long long)fDpuPtPa, (unsigned long long)segLen);
        OSSafeReleaseNULL(fDpuPtDesc);
        OSSafeReleaseNULL(fDpuSmmuMap);
        return;
    }

    // Build 3-level ARMv8 4K Stage-1 tables (T0SZ=32 -> 4 GiB IOVA space):
    //   L1[0] -> L2 (covers 0x00000000..0x3FFFFFFF); L2[128..191] -> 64 L3 tables (0x10000000..0x17FFFFFF)
    //   L1[2] = 1 GiB identity block 0x80000000..0xBFFFFFFF
    //   L1[3] = 1 GiB identity block 0xC0000000..0xFFFFFFFF (covers UEFI GOP 0xE4800000!)
    static constexpr uint64_t kPteAttrs = (1ULL << 10) | (1ULL << 6); // AF=1, AP[1]=1 (RW), AttrIdx=0 (NC)
    bzero(fDpuPtVa, ptBytes);
    uint64_t *l1 = fDpuPtVa;
    uint64_t *l2 = fDpuPtVa + 512u;
    l1[0] = (fDpuPtPa + 4096ULL) | 3ULL;
    l1[2] = 0x80000000ULL | kPteAttrs | 1ULL;
    l1[3] = 0xC0000000ULL | kPteAttrs | 1ULL;
    const uint32_t l2Base = kDpuSmmuWindow >> 21; // 128
    for (uint32_t t = 0; t < kDpuSmmuSlots * kDpuSmmuSlotL3s; ++t) {
        l2[l2Base + t] = (fDpuPtPa + static_cast<uint64_t>(2u + t) * 4096ULL) | 3ULL;
    }
    if (gX1ESecondPort)
        for (uint32_t table = 0; table < kExternalTables; ++table)
            l2[(kExternalWindow >> 21) + table] = (fDpuPtPa + uint64_t(kDpuSmmuTotalPages + table) * 4096ULL) | 3ULL;

    // G4c: Allocate permanent 64 KiB cursor buffer (128x128 BGRA8) and map at IOVA 0x18000000 (L2[192] -> page 66).
    uint32_t wantCursor = (fDpuFlipMode >= 2u) ? 1u : 0u;
    PE_parse_boot_argn("x1e-dpu-cursor", &wantCursor, sizeof(wantCursor));
    if (wantCursor) {
        const uint32_t cursorBytes = gX1ESecondPort ? 131072u : 65536u;
        fDpuCursorDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
            cursorBytes, 4096u);
        if (fDpuCursorDesc) {
            IOByteCount curSeg = 0;
            fDpuCursorVa = static_cast<uint32_t *>(fDpuCursorDesc->getBytesNoCopy());
            fDpuCursorPa = static_cast<uint64_t>(fDpuCursorDesc->getPhysicalSegment(0, &curSeg, kIOMemoryMapperNone));
            if (fDpuCursorVa && fDpuCursorPa && (fDpuCursorPa & 0xFFFULL) == 0ULL && curSeg >= cursorBytes) {
                bzero(fDpuCursorVa, cursorBytes);
                dpuCacheClean(fDpuCursorVa, cursorBytes);
                const uint32_t cursorL3Page = 2u + kDpuSmmuSlots * kDpuSmmuSlotL3s; // page 66
                l2[kDpuCursorIova >> 21] = (fDpuPtPa + static_cast<uint64_t>(cursorL3Page) * 4096ULL) | 3ULL;
                uint64_t *l3Cur = fDpuPtVa + static_cast<size_t>(cursorL3Page) * 512u;
                for (uint32_t p = 0; p < cursorBytes / 4096u; ++p)
                    l3Cur[p] = (fDpuCursorPa + static_cast<uint64_t>(p) * 4096ULL) | kPteAttrs | 3ULL;
            } else {
                OSSafeReleaseNULL(fDpuCursorDesc);
                fDpuCursorVa = nullptr;
                fDpuCursorPa = 0;
            }
        }
    }
    dpuCacheClean(fDpuPtVa, ptBytes);

    // Save original CB registers for guaranteed rollback.
    fDpuCb = cb;
    fDpuCbSavedSctlr   = oldSctlr;
    fDpuCbSavedRegs[0] = cb[0x20u / 4u]; // TTBR0_LO
    fDpuCbSavedRegs[1] = cb[0x24u / 4u]; // TTBR0_HI
    fDpuCbSavedRegs[2] = cb[0x10u / 4u]; // TCR2
    fDpuCbSavedRegs[3] = cb[0x30u / 4u]; // TCR
    fDpuCbSavedRegs[4] = cb[0x38u / 4u]; // MAIR0

    const uint32_t oas = (idr2 >> 4) & 7u;
    const uint32_t wantTcr2 = oas | (7u << 15);    // PASIZE=OAS (40-bit), SEP=7
    const uint32_t wantTcr  = 32u | (1u << 23);    // T0SZ=32, 4 KiB, NC table walk, EPD1=1

    cb[0x20u / 4u] = static_cast<uint32_t>(fDpuPtPa);
    cb[0x24u / 4u] = static_cast<uint32_t>(fDpuPtPa >> 32);
    cb[0x10u / 4u] = wantTcr2;
    cb[0x30u / 4u] = wantTcr;
    cb[0x38u / 4u] = 0x44u; // MAIR0 idx0 = Normal Non-Cacheable
    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t rbTtbr0 = cb[0x20u / 4u];
    const uint32_t rbTcr   = cb[0x30u / 4u];
    if (rbTtbr0 != static_cast<uint32_t>(fDpuPtPa) || rbTcr != wantTcr) {
        revertDpuSmmuToBypass("readback-mismatch", cb[0x58u / 4u]);
        return;
    }

    // Clear stale FSR bits and flush CB TLB before enabling M=1.
    cb[0x58u / 4u] = 0xFFFFFFFFu;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!dpuCbTlbFlush(cb)) {
        revertDpuSmmuToBypass("tlb-flush-timeout", cb[0x58u / 4u]);
        return;
    }

    // Enable Stage-1 translation: M | CFRE | CFIE (terminate faults cleanly instead of stalling DPU).
    cb[0x00u / 4u] = 1u | (1u << 5) | (1u << 6);
    __asm__ volatile("dsb sy; isb" ::: "memory");

    // Watch live 60 Hz GOP scanout for 50 ms (~3 frames); revert immediately on any fault.
    uint32_t fsr = 0;
    for (uint32_t us = 0; us < 50000u; us += 500u) {
        fsr = cb[0x58u / 4u];
        if (fsr & kDpuSmmuFaultMask) {
            revertDpuSmmuToBypass("50ms-watch-fault", fsr);
            return;
        }
        IODelay(500);
    }

    fDpuSmmuReady = true;
    setProperty("X1EDpuSmmuReady", kOSBooleanTrue);
    setProperty("X1EDpuFlipMode", fDpuFlipMode, 32);
    IOLog("XnuDisplay: *** G4b SMMU CB%u STAGE-1 ACTIVE (mode=%u pa=%#llx oas=%u fsr=%#x, 50ms clean, boot=%#x/%#x) ***\n",
          mdssCb, fDpuFlipMode, (unsigned long long)fDpuPtPa, oas, fsr, fDpuBootAddr, fDpuBootStride);

    if (fDpuFlipMode >= 2u && fDpuCursorVa && fDpuCursorPa) {
        fDpuCtlLayer0Orig   = fDpuMdp[(0x15000u + 0x00u) / 4u];
        fDpuCtlLayer1Orig   = fDpuMdp[(0x15000u + 0x04u) / 4u];
        fDpuCtlFetchActOrig = fDpuMdp[(0x15000u + 0xFCu) / 4u];
        fDpuCtlLayer0Cur    = fDpuCtlLayer0Orig;
        fDpuCtlLayer1Cur    = fDpuCtlLayer1Orig;
        fDpuCtlFetchActCur  = fDpuCtlFetchActOrig;
        fDpuCursorFmt       = fDpuMdp[(0x4000u + 0x30u) / 4u] | (1u << 8); // ensure ALPHA_ENABLE bit 8
        fDpuCursorUnpack    = fDpuMdp[(0x4000u + 0x34u) / 4u];
        const uint32_t lm0Out = fDpuMdp[(0x44000u + 0x04u) / 4u];
        const uint32_t lm1Out = fDpuMdp[(0x45000u + 0x04u) / 4u];
        // UEFI GOP places VIG_0/VIG_1 at Stage 3 (ctlL0=0x100002d -> 5|(5<<3)), so put DMA_0/DMA_1 cursor at Stage 4 (6).
        // Configure LM_0 and LM_1 Stage 4 (0x20 + 4*0x18 = 0x80) for premultiplied BGRA over: FG * 1 + BG * (1 - FG_alpha).
        fDpuMdp[(0x44000u + 0x80u) / 4u] = 0x00000600u; // LM_0 BLEND4_OP
        fDpuMdp[(0x44000u + 0x84u) / 4u] = 0x00FF0000u; // LM_0 BLEND4_CONST_ALPHA
        fDpuMdp[(0x45000u + 0x80u) / 4u] = 0x00000600u; // LM_1 BLEND4_OP
        fDpuMdp[(0x45000u + 0x84u) / 4u] = 0x00FF0000u; // LM_1 BLEND4_CONST_ALPHA
        __asm__ volatile("dsb sy" ::: "memory");
        fDpuCursorReady = true;
        setProperty("X1EDpuHwCursorReady", kOSBooleanTrue);
        IOLog("XnuDisplay: *** G4c HW CURSOR READY (DMA0/DMA1 @0x18000000 ctlL0=%#x ctlL1=%#x fetch=%#x fmt=%#x unpack=%#x lm0=%#x lm1=%#x) ***\n",
              fDpuCtlLayer0Orig, fDpuCtlLayer1Orig, fDpuCtlFetchActOrig,
              fDpuCursorFmt, fDpuCursorUnpack, lm0Out, lm1Out);
    }
    probeDpuUbwcRegs();
}

// G4e-0: Read-only hardware probe of MDSS top UBWC globals and VIG_0/VIG_1 SSPP UBWC registers.
void XnuDisplay::probeDpuUbwcRegs()
{
    if (!fDpuMdp)
        return;
    IOMemoryMap *tmpMap = nullptr;
    volatile uint32_t *mdss = fMdssBase;
    if (!mdss) {
        IODeviceMemory *mem = IODeviceMemory::withRange(0x0AE00000ULL, 0x1000ULL);
        if (mem) {
            tmpMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
            mem->release();
            if (tmpMap)
                mdss = reinterpret_cast<volatile uint32_t *>(tmpMap->getVirtualAddress());
        }
    }
    const uint32_t mdssStatic = mdss ? mdss[0x144u / 4u] : 0xFFFFFFFFu;
    const uint32_t mdssCtrl2  = mdss ? mdss[0x150u / 4u] : 0xFFFFFFFFu;
    const uint32_t mdssPred   = mdss ? mdss[0x154u / 4u] : 0xFFFFFFFFu;
    if (tmpMap)
        tmpMap->release();

    const uint32_t v0Fmt    = fDpuMdp[(0x4000u + 0x30u) / 4u];
    const uint32_t v0Unpack = fDpuMdp[(0x4000u + 0x34u) / 4u];
    const uint32_t v0Op     = fDpuMdp[(0x4000u + 0x38u) / 4u];
    const uint32_t v0Ubwc   = fDpuMdp[(0x4000u + 0x44u) / 4u];
    const uint32_t v0Fetch  = fDpuMdp[(0x4000u + 0x48u) / 4u];
    const uint32_t v0ImgSz  = fDpuMdp[(0x4000u + 0x04u) / 4u];
    const uint32_t v0Err    = fDpuMdp[(0x4000u + 0x138u) / 4u];
    const uint32_t v1Fmt    = fDpuMdp[(0x6000u + 0x30u) / 4u];
    const uint32_t v1Unpack = fDpuMdp[(0x6000u + 0x34u) / 4u];
    const uint32_t v1Op     = fDpuMdp[(0x6000u + 0x38u) / 4u];
    const uint32_t v1Ubwc   = fDpuMdp[(0x6000u + 0x44u) / 4u];
    const uint32_t v1Fetch  = fDpuMdp[(0x6000u + 0x48u) / 4u];
    const uint32_t v1Err    = fDpuMdp[(0x6000u + 0x138u) / 4u];

    char ubuf[320];
    snprintf(ubuf, sizeof(ubuf),
             "mdss(static=%#x ctrl2=%#x pred=%#x) vig0(fmt=%#x unp=%#x op=%#x ubwc=%#x fetch=%#x img=%#x err=%#x) vig1(fmt=%#x unp=%#x op=%#x ubwc=%#x fetch=%#x err=%#x)",
             mdssStatic, mdssCtrl2, mdssPred,
             v0Fmt, v0Unpack, v0Op, v0Ubwc, v0Fetch, v0ImgSz, v0Err,
             v1Fmt, v1Unpack, v1Op, v1Ubwc, v1Fetch, v1Err);
    setProperty("X1EDpuUbwcProbe", ubuf);
    IOLog("XnuDisplay: G4e-0 UBWC probe: %s\n", ubuf);
}

// 4.76: copy the cropped cursor (fSwCursor, fSwCursorW x fSwCursorH, in the mode's pixels) into the 128x128 DMA cursor buffer,
// nearest-neighbour scaled by panel / source size when a scaled mode is on (1x otherwise), clipped to 128x128.
void XnuDisplay::uploadHwCursorGlyphLocked()
{
    if (!fDpuCursorVa)
        return;
    const uint32_t pW = static_cast<uint32_t>(fVideo.v_width), pH = static_cast<uint32_t>(fVideo.v_height);
    const uint32_t sW = ((fDpuOnBootFb || fPanel) && fDpuScaledW) ? fDpuScaledW : pW;
    const uint32_t sH = ((fDpuOnBootFb || fPanel) && fDpuScaledH) ? fDpuScaledH : pH;
    fHwGlyphSrcW = sW;
    fHwGlyphSrcH = sH;
    bzero(fDpuCursorVa, 128u * 128u * 4u);
    if (!fSwCursor || !fSwCursorW || !fSwCursorH || !sW || !sH) {
        fHwGlyphW = fHwGlyphH = 0;
    } else {
        uint32_t gw = static_cast<uint32_t>((static_cast<uint64_t>(fSwCursorW) * pW + sW - 1u) / sW);
        uint32_t gh = static_cast<uint32_t>((static_cast<uint64_t>(fSwCursorH) * pH + sH - 1u) / sH);
        if (gw > 128u) gw = 128u;
        if (gh > 128u) gh = 128u;
        for (uint32_t r = 0; r < gh; r++) {
            const uint32_t sr = static_cast<uint32_t>((static_cast<uint64_t>(r) * sH) / pH);
            if (sr >= fSwCursorH)
                break;
            const uint32_t *srow = fSwCursor + static_cast<size_t>(sr) * fSwCursorW;
            uint32_t *drow = fDpuCursorVa + static_cast<size_t>(r) * 128u;
            for (uint32_t c = 0; c < gw; c++) {
                const uint32_t sc = static_cast<uint32_t>((static_cast<uint64_t>(c) * sW) / pW);
                drow[c] = sc < fSwCursorW ? srow[sc] : 0u;
            }
        }
        fHwGlyphW = gw;
        fHwGlyphH = gh;
    }
    const uint8_t *cp = reinterpret_cast<const uint8_t *>(fDpuCursorVa);
    for (size_t off = 0; off < 128u * 128u * 4u; off += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(cp + off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

void XnuDisplay::dpuUpdateHwCursorLocked()
{
    if (!fDpuMdp || !fDpuSmmuReady || !fDpuCursorReady)
        return;

    const int32_t screenW = static_cast<int32_t>(fVideo.v_width);
    const int32_t screenH = static_cast<int32_t>(fVideo.v_height);
    const int32_t halfW   = screenW / 2; // 1472: LM_0 covers [0..1471], LM_1 covers [1472..2943]

    int32_t cx = 0, cy = 0;
    cursorOriginLocked(cx, cy);
    if ((fDpuOnBootFb || fPanel) && fDpuScaledW && fDpuScaledH) {
        // 4.77: the swap's cursor position is already in panel pixels (WindowServer scales it, since IOMFBScalingLimits says the
        // display scales; measured 1600x1000: mouse 511,226 -> swap 929,407), and its hotspot is scaled too. Only the glyph is
        // in the mode's pixels: scale the crop offset into the cursor surface with it (4.75 scaled the whole position: 2x off).
        cx += static_cast<int32_t>((static_cast<int64_t>(fCursorCropX) * (screenW - static_cast<int32_t>(fDpuScaledW))) /
                                   static_cast<int64_t>(fDpuScaledW));
        cy += static_cast<int32_t>((static_cast<int64_t>(fCursorCropY) * (screenH - static_cast<int32_t>(fDpuScaledH))) /
                                   static_cast<int64_t>(fDpuScaledH));
    }
    uint32_t glyphW = fSwCursorW, glyphH = fSwCursorH;
    if (!gX1ECursorTest && fDpuCursorVa) {   // 4.76: glyph scaled with the mode, re-uploaded when the mode changes
        const uint32_t sW = ((fDpuOnBootFb || fPanel) && fDpuScaledW) ? fDpuScaledW : static_cast<uint32_t>(screenW);
        const uint32_t sH = ((fDpuOnBootFb || fPanel) && fDpuScaledH) ? fDpuScaledH : static_cast<uint32_t>(screenH);
        if (sW != fHwGlyphSrcW || sH != fHwGlyphSrcH)
            uploadHwCursorGlyphLocked();
        glyphW = fHwGlyphW;
        glyphH = fHwGlyphH;
    }
    bool want = fCursorVisible;
    if (gX1ECursorTest) {   // R1 test square: 64x64 opaque, at a fixed place (1) or where the cursor would go (2)
        glyphW = glyphH = 64u;
        want = true;
        if (gX1ECursorTest == 1) {
            cx = 1440;
            cy = 880;
        }
    }
    fCursorLastCx = cx;
    fCursorLastCy = cy;
    int32_t x0 = cx < 0 ? 0 : cx;
    int32_t y0 = cy < 0 ? 0 : cy;
    int32_t x1 = cx + static_cast<int32_t>(glyphW);
    int32_t y1 = cy + static_cast<int32_t>(glyphH);
    if (x1 > screenW) x1 = screenW;
    if (y1 > screenH) y1 = screenH;

    const bool vis = want && glyphW > 0 && glyphH > 0 && x0 < x1 && y0 < y1;
    if (fPanel) {
        using namespace x1e_typec_dp;
        IOLockLock(fDpuCtlLock);
        const uint32_t options = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE);
        if ((options & kIndependentFetch) && !(options & kRetiming) &&
            __atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE)) {
            if (vis) {
                const uint32_t size = (uint32_t(y1 - y0) << 16) | uint32_t(x1 - x0);
                volatile uint32_t *pipe = fDpuMdp + kMdpDma1 / 4u;
                const volatile uint32_t *inner = fDpuMdp + 0x24000u / 4u;
                pipe[kSsppClkCtrl / 4u] = inner[kSsppClkCtrl / 4u];
                for (uint32_t off : kSsppQosRegs) pipe[off / 4u] = inner[off / 4u];
                pipe[kSsppSrcSize / 4u] = size;
                pipe[kSsppOutSize / 4u] = size;
                pipe[kSsppImgSize / 4u] = (128u << 16) | 128u;
                pipe[kSsppSrcXy / 4u] = (uint32_t(y0 - cy) << 16) | uint32_t(x0 - cx);
                pipe[kSsppOutXy / 4u] = (uint32_t(y0) << 16) | uint32_t(x0);
                pipe[0x14u / 4u] = kDpuCursorIova + 65536u;
                pipe[0x24u / 4u] = 512u;
                pipe[0x30u / 4u] = fDpuCursorFmt;
                pipe[0x34u / 4u] = fDpuCursorUnpack;
                pipe[0x38u / 4u] = 1u << 31;
                for (uint32_t channel = 0; channel < 3; ++channel)
                    pipe[(0x108u + channel * 0x10u) / 4u] = size;
            }
            dpuExternalCursorLayer(fDpuMdp, options, vis);
            __asm__ volatile("dsb sy" ::: "memory");
            fDpuHwCursorUpdates++;
        }
        IOLockUnlock(fDpuCtlLock);
        return;
    }
    const int32_t lx0 = x0;
    const int32_t lx1 = x1 < halfW ? x1 : halfW;
    const bool wantL = vis && (lx0 < lx1);

    const int32_t rx0 = x0 > halfW ? x0 : halfW;
    const int32_t rx1 = x1;
    const bool wantR = vis && (rx0 < rx1);

    if (gX1ECursorFix & 8) {   // R1 bit 3: source split, one DMA_0 rectangle in panel coordinates on LM_0 and LM_1
        // DMA_0: SSPP 0x24000, CTL_LAYER bits 20:18, flush bit 11, fetch bit 0; VIG_2: 0x8000, bits 8:6, flush 2, fetch 18
        const bool vig2 = gX1ECursorPipe == 1;
        const uint32_t kDma0s = vig2 ? 0x8000u : 0x24000u;
        const uint32_t shift = vig2 ? 6u : 18u, flushBit = vig2 ? 2u : 11u, fetchBit = vig2 ? 18u : 0u;
        const uint32_t clear = (7u << 18) | (7u << 21) | (7u << 6);
        uint32_t l0 = fDpuCtlLayer0Orig & ~clear;
        uint32_t l1 = fDpuCtlLayer1Orig & ~clear;
        uint32_t fa = fDpuCtlFetchActOrig & ~(0x3u | (1u << 18));
        uint32_t fl = (1u << 6) | (1u << 7) | (1u << 11) | (1u << 2);   // both mixers, and whichever pipe leaves
        if (fDpuCursorRightOn)
            fl |= 1u << 12;   // DMA_1 leaves
        if (vis) {
            const uint32_t w = static_cast<uint32_t>(x1 - x0);
            const uint32_t h = static_cast<uint32_t>(y1 - y0);
            const uint32_t sx = static_cast<uint32_t>(x0 - cx);
            const uint32_t sy = static_cast<uint32_t>(y0 - cy);
            fDpuMdp[(kDma0s + 0x00u) / 4u] = (h << 16) | w;
            fDpuMdp[(kDma0s + 0x04u) / 4u] = (128u << 16) | 128u;
            fDpuMdp[(kDma0s + 0x08u) / 4u] = (sy << 16) | sx;
            fDpuMdp[(kDma0s + 0x0Cu) / 4u] = (h << 16) | w;
            fDpuMdp[(kDma0s + 0x10u) / 4u] = (static_cast<uint32_t>(y0) << 16) | static_cast<uint32_t>(x0);
            fDpuMdp[(kDma0s + 0x14u) / 4u] = kDpuCursorIova;
            fDpuMdp[(kDma0s + 0x24u) / 4u] = 128u * 4u;
            fDpuMdp[(kDma0s + 0x30u) / 4u] = fDpuCursorFmt;
            fDpuMdp[(kDma0s + 0x34u) / 4u] = fDpuCursorUnpack;
            dpuCursorPipeExtrasLocked(kDma0s, w, h);
            l0 |= 6u << shift;
            l1 |= 6u << shift;
            fa |= 1u << fetchBit;
            fl |= 1u << flushBit;
        }
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        if (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE) & x1e_typec_dp::kMirOptDualFetch)
            fl &= ~(1u << 2);
        fl |= dpuCursorCtlLocked(l0, l1, fa);
        fDpuMdp[(0x15000u + 0x18u) / 4u] = fl;
        if (const uint32_t mirror = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE))
            x1e_typec_dp::dpuMirrorCursor(fDpuMdp, mirror);
        __asm__ volatile("dsb sy" ::: "memory");
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        fDpuCursorLeftOn = vis;
        fDpuCursorRightOn = false;
        fDpuHwCursorUpdates++;
        return;
    }

    uint32_t layer0   = fDpuCtlLayer0Orig & ~(7u << 18); // clear DMA_0 field (bits 20:18)
    uint32_t layer1   = fDpuCtlLayer1Orig & ~(7u << 21); // clear DMA_1 field (bits 23:21)
    uint32_t fetchAct = fDpuCtlFetchActOrig & ~0x3u;     // clear DMA_0 (bit 0) & DMA_1 (bit 1)
    uint32_t flush    = 0u;

    if (wantL) {
        const uint32_t w = static_cast<uint32_t>(lx1 - lx0);
        const uint32_t h = static_cast<uint32_t>(y1 - y0);
        const uint32_t sx = static_cast<uint32_t>(lx0 - cx);
        const uint32_t sy = static_cast<uint32_t>(y0 - cy);
        static constexpr uint32_t kDma0 = 0x24000u;
        fDpuMdp[(kDma0 + 0x00u) / 4u] = (h << 16) | w;
        fDpuMdp[(kDma0 + 0x04u) / 4u] = (128u << 16) | 128u;
        fDpuMdp[(kDma0 + 0x08u) / 4u] = (sy << 16) | sx;
        fDpuMdp[(kDma0 + 0x0Cu) / 4u] = (h << 16) | w;
        fDpuMdp[(kDma0 + 0x10u) / 4u] = (static_cast<uint32_t>(y0) << 16) | static_cast<uint32_t>(lx0);
        fDpuMdp[(kDma0 + 0x14u) / 4u] = kDpuCursorIova;
        fDpuMdp[(kDma0 + 0x24u) / 4u] = 128u * 4u;
        fDpuMdp[(kDma0 + 0x30u) / 4u] = fDpuCursorFmt;
        fDpuMdp[(kDma0 + 0x34u) / 4u] = fDpuCursorUnpack;
        dpuCursorPipeExtrasLocked(kDma0, w, h);
        layer0   |= (6u << 18); // Stage 4 on LM_0 (above VIG_0 at Stage 3)
        fetchAct |= (1u << 0);  // DMA_0 active
        flush    |= (1u << 11) | (1u << 6); // DMA_0 | LM_0
    } else if (fDpuCursorLeftOn) {
        flush    |= (1u << 6); // LM_0 detach DMA_0
    }

    if (wantR) {
        const uint32_t w = static_cast<uint32_t>(rx1 - rx0);
        const uint32_t h = static_cast<uint32_t>(y1 - y0);
        const uint32_t sx = static_cast<uint32_t>(rx0 - cx);
        const uint32_t sy = static_cast<uint32_t>(y0 - cy);
        const uint32_t dx = static_cast<uint32_t>(rx0 - halfW);
        static constexpr uint32_t kDma1 = 0x26000u;
        fDpuMdp[(kDma1 + 0x00u) / 4u] = (h << 16) | w;
        fDpuMdp[(kDma1 + 0x04u) / 4u] = (128u << 16) | 128u;
        fDpuMdp[(kDma1 + 0x08u) / 4u] = (sy << 16) | sx;
        fDpuMdp[(kDma1 + 0x0Cu) / 4u] = (h << 16) | w;
        fDpuMdp[(kDma1 + 0x10u) / 4u] = (static_cast<uint32_t>(y0) << 16) | dx;
        fDpuMdp[(kDma1 + 0x14u) / 4u] = kDpuCursorIova;
        fDpuMdp[(kDma1 + 0x24u) / 4u] = 128u * 4u;
        fDpuMdp[(kDma1 + 0x30u) / 4u] = fDpuCursorFmt;
        fDpuMdp[(kDma1 + 0x34u) / 4u] = fDpuCursorUnpack;
        dpuCursorPipeExtrasLocked(kDma1, w, h);
        layer1   |= (6u << 21); // Stage 4 on LM_1 (above VIG_1 at Stage 3)
        fetchAct |= (1u << 1);  // DMA_1 active
        flush    |= (1u << 12) | (1u << 7); // DMA_1 | LM_1
    } else if (fDpuCursorRightOn) {
        flush    |= (1u << 7); // LM_1 detach DMA_1
    }

    if (flush) {
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        flush |= dpuCursorCtlLocked(layer0, layer1, fetchAct);
        fDpuMdp[(0x15000u + 0x18u) / 4u] = flush;
        __asm__ volatile("dsb sy" ::: "memory");
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        fDpuCursorLeftOn  = wantL;
        fDpuCursorRightOn = wantR;
        fDpuHwCursorUpdates++;
    }
}

// R2: on each VBL tick, complete the main swap held by program_hardware_gated once its frame is on screen: the copy thread has
// handled it and, for a DPU flip, CTL_FLUSH no longer holds VIG_0/VIG_1 (the flush latched at a vsync). Then the family may
// release the previous swap's surfaces to WindowServer without it drawing into the buffer the DPU still scans out.
void XnuDisplay::checkPresentLatch_gated(uint64_t hwTs)
{
    fLatchTicks++;
    bool ready = false;
    if (__atomic_load_n(&fFlipDoneSeq, __ATOMIC_ACQUIRE) == fLatchSeq) {
        fLatchHandledTicks++;
        if (!__atomic_load_n(&fFlipDoneHw, __ATOMIC_RELAXED)) {
            fLatchNoFlip++;
            ready = true;
        } else {
            const uint32_t control = fPanel ? x1e_typec_dp::kMdpCtl1 : x1e_typec_dp::kMdpCtl0;
            const uint32_t pipes = fPanel ? x1e_typec_dp::mirrorPipeFlush(x1e_typec_dp::kMirOptDualFetch) : 3u;
            ready = !fDpuMdp || !(fDpuMdp[(control + x1e_typec_dp::kCtlFlush) / 4u] & pipes);
            if (ready)
                adrenoScanMark(0, 2u);   // F0-1: the previous buffer is off screen now
        }
    }
    if (!ready) {
        uint64_t heldNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fLatchArmed, &heldNs);
        if (!x1e_gpu::presentLatchExpired(fLatchHandledTicks, heldNs))
            return;
        fLatchTimeouts++;
    }
    fLatchDone++;
    fLatchHist[fLatchTicks < 4 ? fLatchTicks : 3]++;
    if (fLatchTicks > fLatchMaxTicks)
        fLatchMaxTicks = fLatchTicks;
    fLatchPending = false;
    __atomic_store_n(&fActiveCopySeq, 0u, __ATOMIC_RELEASE);
    fLatchCompleting = true;
    fCurrentSwapIsMain = true;
    fSwapDoneTime = hwTs ? hwTs : mach_absolute_time();
    swap_complete_gated();
    fCurrentSwapIsMain = false;
    fLatchCompleting = false;
}

// R1: CTL_LAYER / FETCH_PIPE_ACTIVE are double-buffered and only reach the hardware with CTL_FLUSH bit 17 (the CTL itself);
// without it the cursor pipe was never staged (4.23b). Flushing the CTL on every cursor move dims the whole panel while the
// cursor moves (4.23c, photographed), so the CTL is written and flushed only when the staging actually changes. Returns the
// extra CTL_FLUSH bits.
uint32_t XnuDisplay::dpuCursorCtlLocked(uint32_t layer0, uint32_t layer1, uint32_t fetchAct)
{
    const uint32_t fix = static_cast<uint32_t>(gX1ECursorFix);
    const bool changed = layer0 != fDpuCtlLayer0Cur || layer1 != fDpuCtlLayer1Cur || fetchAct != fDpuCtlFetchActCur;
    if (!changed && !(fix & 32u))
        return 0u;
    fDpuMdp[(0x15000u + 0x00u) / 4u] = layer0;
    fDpuMdp[(0x15000u + 0x04u) / 4u] = layer1;
    fDpuMdp[(0x15000u + 0xFCu) / 4u] = fetchAct;
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuCtlLayer0Cur = layer0;
    fDpuCtlLayer1Cur = layer1;
    fDpuCtlFetchActCur = fetchAct;
    fDpuCtlFlushes++;
    return (1u << 17) | ((fix & 64u) ? 0x3u : 0u);
}

// The MDP's VBIF (X1E80100 DT mdss_mdp reg "vbif": 0x0aeb0000, 0x2008), mapped on first use.
volatile uint32_t *XnuDisplay::dpuVbif()
{
    if (!fDpuVbifMap) {
        IODeviceMemory *mem = IODeviceMemory::withRange(0x0AEB0000ULL, 0x2008ULL);
        if (!mem)
            return nullptr;
        fDpuVbifMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!fDpuVbifMap)
            return nullptr;
    }
    return reinterpret_cast<volatile uint32_t *>(fDpuVbifMap->getVirtualAddress());
}

// R1: the DMA pipe setup msm does for every pipe and UEFI left at reset for DMA_0/DMA_1 (see gX1ECursorFix).
void XnuDisplay::dpuCursorPipeExtrasLocked(uint32_t base, uint32_t w, uint32_t h)
{
    const uint32_t fix = static_cast<uint32_t>(gX1ECursorFix);
    if (!fix || !fDpuMdp)
        return;
    volatile uint32_t *p = fDpuMdp + base / 4u;
    const volatile uint32_t *vig = fDpuMdp + 0x4000u / 4u;
    if (fix & 1u) {
        p[0x38u / 4u] = 1u << 31;                            // SRC_OP_MODE: PE_OVERRIDE (no flips, no BWC)
        for (uint32_t c = 0; c < 3u; c++) {                  // C0, C1C2, C3: no extension, fetch the rectangle as is
            p[(0x100u + 0x10u * c) / 4u] = 0u;               // SW_PIX_EXT_Cn_LR
            p[(0x104u + 0x10u * c) / 4u] = 0u;               // SW_PIX_EXT_Cn_TB
            p[(0x108u + 0x10u * c) / 4u] = (h << 16) | w;    // SW_PIX_EXT_Cn_REQ_PIXELS
        }
    }
    if (fix & 2u) {
        static constexpr uint32_t kQos[] = {0x48u, 0x60u, 0x64u, 0x68u, 0x6Cu, 0x74u, 0x78u, 0x134u};
        for (uint32_t off : kQos)
            p[off / 4u] = vig[off / 4u];
    }
    if (fix & 4u)
        p[0x330u / 4u] = vig[0x330u / 4u];                   // SSPP_CLK_CTRL
    if ((fix & 16u) && !fDpuVbifFixDone) {
        fDpuVbifFixDone = true;
        if (volatile uint32_t *v = dpuVbif()) {
            const uint32_t halt = v[0x200u / 4u], lim0 = v[0xB0u / 4u], lim1 = v[0xB4u / 4u];
            uint32_t nlim0 = lim0, nlim1 = lim1;
            if (!(lim0 & 0xFF00u))
                nlim0 |= (lim0 & 0xFFu) << 8;                // xin 1 (DMA_0) <- xin 0 (VIG_0)
            if (!(lim1 & 0xFF00u))
                nlim1 |= (lim1 & 0xFFu) << 8;                // xin 5 (DMA_1) <- xin 4 (VIG_1)
            v[0xB0u / 4u] = nlim0;
            v[0xB4u / 4u] = nlim1;
            v[0x200u / 4u] = halt & ~((1u << 1) | (1u << 5));
            __asm__ volatile("dsb sy" ::: "memory");
            IOLog("XnuDisplay: R1 VBIF fix: HALT_CTRL0 %#x -> %#x, IN_RD_LIM_CONF0 %#x -> %#x, CONF1 %#x -> %#x\n",
                  halt, v[0x200u / 4u], lim0, v[0xB0u / 4u], lim1, v[0xB4u / 4u]);
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void XnuDisplay::programVig01LinearLocked(uint32_t iova, uint32_t stride, uint32_t srcFmt, uint32_t unpack)
{
    const uint32_t fmt = srcFmt ? srcFmt : fDpuVigOrigFmt;
    const uint32_t unp = unpack ? unpack : fDpuVigOrigUnpack;
    static constexpr uint32_t kPipes[2] = {0x4000u, 0x6000u};
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint32_t pipe = kPipes[i] + (fPanel ? 0x4000u : 0u);
        fDpuMdp[(pipe + 0x14u) / 4u] = iova;
        fDpuMdp[(pipe + 0x1Cu) / 4u] = 0u;
        fDpuMdp[(pipe + 0x24u) / 4u] = stride;
        fDpuMdp[(pipe + 0x28u) / 4u] = 0u;
        fDpuMdp[(pipe + 0x30u) / 4u] = fmt;
        fDpuMdp[(pipe + 0x34u) / 4u] = unp;
        fDpuMdp[(pipe + 0x38u) / 4u] = fDpuVigOrigOp;
        fDpuMdp[(pipe + 0x44u) / 4u] = fDpuVigOrigUbwc;
        fDpuMdp[(pipe + 0x48u) / 4u] = fDpuVigOrigFetch;
    }
    fDpuVigCurFmt = fmt;
    fDpuVigCurUnpack = unp;
}

bool XnuDisplay::ensureFp16ScanoutBufs()
{
    if (fDpuFp16Desc[0] && fDpuFp16Desc[1])
        return true;
    const size_t bytes = static_cast<size_t>(fVideo.v_width) * static_cast<size_t>(fVideo.v_height) * 4u;
    for (int i = 0; i < 2; ++i) {
        if (fDpuFp16Desc[i]) continue;
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, 4096u);
        if (!d) return false;
        if (d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            d->release();
            return false;
        }
        fDpuFp16Desc[i] = d;
        fDpuFp16Va[i] = static_cast<uint8_t *>(d->getBytesNoCopy());
    }
    return true;
}

void XnuDisplay::publishDpu10BitState()
{
    if (!fDpuMdp) return;
    const uint32_t rbFmt = fDpuMdp[(0x4000u + 0x30u) / 4u];
    const uint32_t rbUnp = fDpuMdp[(0x4000u + 0x34u) / 4u];
    char buf[160];
    snprintf(buf, sizeof(buf),
             "en=%d curFmt=%#x curUnp=%#x xr10=%d flips10=%llu flipsXr10=%llu flipsFp16=%llu rbFmt=%#x rbUnp=%#x",
             fDpu10BitEnabled ? 1 : 0, fDpuVigCurFmt, fDpuVigCurUnpack, fDpuVigIsXr10 ? 1 : 0,
             (unsigned long long)fDpu10BitFlips, (unsigned long long)fDpuXr10Flips,
             (unsigned long long)fDpuFp16Flips, rbFmt, rbUnp);
    setProperty("X1EDpu10Bit", buf);
}

int XnuDisplay::runDpu10BitSelfTest(int mode)
{
    if (!fDpuMdp || !fDpuSmmuReady || !fDpu10BitEnabled)
        return -1;
    if (!ensureFp16ScanoutBufs())
        return -2;

    // Pick a safe test IOVA using active/boot address to validate VIG0/1 + PCC hardware registers without touching SMMU slots
    const uint32_t savedFmt = fDpuVigCurFmt;
    const uint32_t savedUnp = fDpuVigCurUnpack;
    const bool savedXr10 = fDpuVigIsXr10;
    const uint32_t savedAddr0 = fDpuMdp[(0x4000u + 0x14u) / 4u];
    const uint32_t savedStride0 = fDpuMdp[(0x4000u + 0x24u) / 4u];
    const uint64_t undBefore = fDpuUnderrunCount;

    uint32_t testFmt = x1e_10bit::kSrcFmtAr30;
    uint32_t testUnp = x1e_10bit::kUnpackBgra;
    bool testXr10 = false;
    uint32_t fp16CheckPx = 0;

    if (mode == 1) {
        // 10-bit BGR10A2 (AR30)
        testFmt = x1e_10bit::kSrcFmtAr30;
        testUnp = x1e_10bit::kUnpackBgra;
    } else if (mode == 2) {
        // XR10 (b3a8 / w30r): XR30 + DSPP PCC affine decode
        testFmt = x1e_10bit::kSrcFmtXr30;
        testUnp = x1e_10bit::kUnpackBgra;
        testXr10 = true;
    } else if (mode == 3) {
        // RGBA16Float (RGhA) -> 10-bit BGR10A2 conversion verification (0.5, 1.0, 0.25 -> 512, 1023, 256)
        uint16_t sample[4] = {0x3800u, 0x3C00u, 0x3400u, 0x3C00u}; // (0.5, 1.0, 0.25, 1.0) in FP16
        uint32_t outPx = 0;
        x1e_10bit::convertRghaToL10r(reinterpret_cast<const uint8_t *>(sample), 8u,
                                     reinterpret_cast<uint8_t *>(&outPx), 4u, 1u, 1u);
        fp16CheckPx = outPx;
        testFmt = x1e_10bit::kSrcFmtAr30;
        testUnp = x1e_10bit::kUnpackBgra;
    }

    uint32_t rbFmt0 = 0, rbFmt1 = 0, rbUnp0 = 0, rbPccR = 0, rbPccC = 0;
    bool pccOk = true;
    if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
    programVig01LinearLocked(savedAddr0, savedStride0, testFmt, testUnp);
    if (testXr10) {
        pccOk = x1e_pcc::programBothHalves(fDpuMdp, fPccMat, true, &rbPccR, true, &rbPccC);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(0x15000u + 0x18u) / 4u] = 0x3u;
    __asm__ volatile("dsb sy" ::: "memory");
    rbFmt0 = fDpuMdp[(0x4000u + 0x30u) / 4u];
    rbFmt1 = fDpuMdp[(0x6000u + 0x30u) / 4u];
    rbUnp0 = fDpuMdp[(0x4000u + 0x34u) / 4u];
    if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);

    IOSleep(15); // let 1 VSYNC frame latch on 90 Hz panel

    if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
    programVig01LinearLocked(savedAddr0, savedStride0, savedFmt, savedUnp);
    fDpuVigIsXr10 = savedXr10;
    if (testXr10) {
        x1e_pcc::programBothHalves(fDpuMdp, fPccMat, fPccActive, nullptr, savedXr10);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(0x15000u + 0x18u) / 4u] = 0x3u;
    __asm__ volatile("dsb sy" ::: "memory");
    if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);

    const uint32_t fsr = fDpuCb ? fDpuCb[0x58u / 4u] : 0u;
    const uint64_t undDelta = fDpuUnderrunCount - undBefore;
    const bool ok = (rbFmt0 == testFmt) && (rbFmt1 == testFmt) && (rbUnp0 == testUnp) &&
                    pccOk && ((fsr & kDpuSmmuFaultMask) == 0u) && (undDelta == 0u);
    char buf[220];
    snprintf(buf, sizeof(buf),
             "mode=%d ok=%d fmt0=%#x fmt1=%#x unp=%#x pccR=%#x pccC=%#x fp16px=%#x fsr=%#x und=%llu",
             mode, ok ? 1 : 0, rbFmt0, rbFmt1, rbUnp0, rbPccR, rbPccC, fp16CheckPx, fsr,
             (unsigned long long)undDelta);
    setProperty("X1EDpu10BitTest", buf);
    IOLog("XnuDisplay: 10bit self-test %s\n", buf);
    publishDpu10BitState();
    return ok ? 0 : -3;
}

void XnuDisplay::programVig01UbwcLocked(uint32_t iova, uint32_t pixelOffset, uint32_t pixelStride, uint32_t metaStride)
{
    const uint32_t ubwcFmt   = (fDpuVigOrigFmt & ~(3u << 30)) | (2u << 30); // 0x800237FF (UBWC AR24)
    const uint32_t ubwcOp    = fDpuVigOrigOp | 1u;                          // 0x80000001 (BWC_EN)
    const uint32_t ubwcFetch = (fDpuVigOrigFetch & ~(7u << 18)) | (4u << 18); // HBB=16 -> 16-12=4 -> 0x00100087
    static constexpr uint32_t kPipes[2] = {0x4000u, 0x6000u};
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint32_t pipe = kPipes[i];
        fDpuMdp[(pipe + 0x14u) / 4u] = iova + pixelOffset;
        fDpuMdp[(pipe + 0x1Cu) / 4u] = iova;
        fDpuMdp[(pipe + 0x24u) / 4u] = pixelStride;
        fDpuMdp[(pipe + 0x28u) / 4u] = metaStride;
        fDpuMdp[(pipe + 0x30u) / 4u] = ubwcFmt;
        fDpuMdp[(pipe + 0x34u) / 4u] = 0x03010002u; // WZYX / RGBA (NativeMetal TILE6_3/UBWC channel order)
        fDpuMdp[(pipe + 0x38u) / 4u] = ubwcOp;
        fDpuMdp[(pipe + 0x44u) / 4u] = 0x40000000u; // SSPP_UBWC_STATIC_CTRL: UBWC 4.0 RGB BIT(30)
        fDpuMdp[(pipe + 0x48u) / 4u] = ubwcFetch;   // SSPP_FETCH_CONFIG: HBB bits[20:18] = 4 (0x00100087)
    }
}

bool XnuDisplay::ensureUbwcTestBuffer()
{
    if (fDpuUbwcTestDesc)
        return true;
    static constexpr uint32_t kFlagBytes  = 0x16000u;    // 90112 B (22 pages)
    static constexpr uint32_t kPixelBytes = 0x14AA000u;  // 21667840 B (1840 * 11776)
    static constexpr uint32_t kTotalBytes = kFlagBytes + kPixelBytes; // 21757952 B (5312 pages)
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut),
        kTotalBytes, 4096u);
    if (!desc)
        return false;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return false;
    }
    IOMemoryMap *map = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map) {
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }
    uint8_t *va = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
    memset(va, 0xFF, kFlagBytes);
    // 3-band metadata probe across 464 flag rows (192 B each): top=0x00, mid=0xFF, bot=0x08
    static constexpr uint32_t kFlagRows = 464u;
    static constexpr uint32_t kMetaStride = 0xC0u;
    for (uint32_t mr = 0; mr < kFlagRows; ++mr) {
        const uint8_t val = (mr < 154u) ? 0x00u : (mr < 309u) ? 0xFFu : 0x08u;
        memset(va + static_cast<size_t>(mr) * kMetaStride, val, kMetaStride);
    }
    // WZYX byte order [R, G, B, A] = little-endian 0xAABBGGRR: top=Red, mid=Green, bot=Blue
    const uint32_t bandColors[3] = { 0xFF1020E0u, 0xFF10D020u, 0xFFE02010u };
    const uint32_t h = static_cast<uint32_t>(fVideo.v_height);
    const uint32_t w = static_cast<uint32_t>(fVideo.v_width);
    uint32_t *px = reinterpret_cast<uint32_t *>(va + kFlagBytes);
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t col = bandColors[(y * 3u) / h];
        uint32_t *row = px + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x)
            row[x] = col;
    }
    dpuCacheClean(va, kTotalBytes);
    map->release();
    desc->complete(kIODirectionInOut);
    fDpuUbwcTestDesc = desc;
    return true;
}

// 4.75: point VIG_0 / VIG_1 back at the GOP framebuffer (identity-mapped by the CB4 L1 block 0xC0000000-0xFFFFFFFF) so the
// CPU copy path's scaled frames are what the panel shows. The next panel-sized surface flips straight back (dpuDirectFlip
// rewrites the VIG address on every flip).
void XnuDisplay::dpuShowBootFbForCopy(uint32_t srcW, uint32_t srcH)
{
    fDpuScaledFrames++;
    if (fDpuOnBootFb && fDpuScaledW == srcW && fDpuScaledH == srcH)
        return;
    fDpuScaledW = srcW;
    fDpuScaledH = srcH;
    if (fDpuOnBootFb || !fDpuMdp)
        return;
    if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
    programVig01LinearLocked(fDpuBootAddr, fDpuBootStride);
    fDpuVigIsUbwc = false;
    if (fDpuVigIsXr10) {
        fDpuVigIsXr10 = false;
        x1e_pcc::programBothHalves(fDpuMdp, fPccMat, fPccActive, nullptr, false);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(0x15000u + 0x18u) / 4u] = 0x3u; // CTL_0 FLUSH: VIG_0 | VIG_1
    __asm__ volatile("dsb sy" ::: "memory");
    if (const uint32_t mirror = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE))
        x1e_typec_dp::dpuMirrorSyncFetch(fDpuMdp, mirror);
    if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
    if (fDpuActiveSlot >= 0)
        fDpuPrevSlot = fDpuActiveSlot;
    fDpuActiveSlot = -1;
    fDpuOnBootFb = true;
    fDpuScaledEnters++;
    IOLog("[x1e-4.75] scaled mode: surface %ux%u on a %lux%lu panel -> CPU-scaled copy into the GOP framebuffer\n",
          srcW, srcH, fVideo.v_width, fVideo.v_height);
}

bool XnuDisplay::dpuDirectFlip(IOSurface *surface, bool refresh, const x1e_gpu::X1EScanoutUbwcLookup *prelooked,
                              bool &retry)
{
    retry = false;
    if (fPanel && (!__atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE) || !fPanel->fDpuSmmuReady)) return false;
    if (fDpuFlipMode < 2u || !fDpuSmmuReady || !fDpuMdp || !fDpuCb || !fDpuPtVa || !surface)
        return false;

    // Continuous hardware fault guard: revert immediately on any SMMU CB4 fault.
    const uint32_t fsr = fDpuCb[0x58u / 4u];
    if (fsr & kDpuSmmuFaultMask) {
        if (fPanel) {
            fDpuFlipFallbacks++;
            return false;
        }
        if (fDpuVigIsUbwc || __atomic_load_n(&gX1EDpuUbwc, __ATOMIC_RELAXED) > 0) {
            __atomic_store_n(&gX1EDpuUbwc, 0, __ATOMIC_RELEASE);
            adrenoSetScanoutUbwc(false);
            fDpuUbwcSynced = false;
            fDpuUbwcFallbacks++;
        }
        revertDpuSmmuToBypass("runtime-flip-fault", fsr);
        fDpuFlipFallbacks++;
        return false;
    }

    const int ubwcMode = fPanel ? 0 : __atomic_load_n(&gX1EDpuUbwc, __ATOMIC_ACQUIRE);
    IOMemoryDescriptor *mem = nullptr;
    bool ownsMemRef = false;
    bool isUbwc = false;
    uint64_t rowBytes = 0ULL;
    uint64_t base = 0ULL;
    uint64_t totalBytes = 0ULL;
    uint32_t pixelOffset = 0u;
    uint32_t metaStride = 0u;
    IOSurface *slotSurface = surface;

    auto releaseOwnedMem = [&]() {
        if (ownsMemRef && mem) {
            mem->release();
            mem = nullptr;
            ownsMemRef = false;
        }
    };

    if (ubwcMode == 1 && ensureUbwcTestBuffer()) {
        mem = fDpuUbwcTestDesc;
        mem->retain();
        ownsMemRef = true;
        isUbwc = true;
        slotSurface = nullptr;
        rowBytes = 0x2E00u;
        pixelOffset = 0x16000u;
        metaStride = 0xC0u;
        totalBytes = 0x14C0000ULL;
    } else if (ubwcMode >= 2) {
        const auto *u = prelooked;
        if (u && u->matched && u->md) {
            mem = static_cast<IOMemoryDescriptor *>(u->md);
            mem->retain();
            ownsMemRef = true;
            isUbwc = true;
            rowBytes = u->pixelStride;
            pixelOffset = u->pixelOffset;
            metaStride = u->metaStride;
            totalBytes = u->totalBytes;
            fDpuUbwcHits++;
        } else {
            fDpuUbwcMisses++;
        }
    }

    x1e_10bit::ScanoutFormatInfo fmtInfo;
    if (!isUbwc) {
        const uint32_t fmt = ioSurfacePixelFormat(surface);
        const uint64_t w = ioSurfaceWidth(surface);
        const uint64_t h = ioSurfaceHeight(surface);
        fmtInfo = x1e_10bit::classifyFormat(fmt, fDpu10BitEnabled);
        const bool sizeValid = fPanel ? x1e_typec_dp::dpuExternalSourceFits(w, h, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height)) &&
                                        (!__atomic_load_n(&fExternalFast, __ATOMIC_ACQUIRE) ||
                                         x1e_typec_dp::dpuFastSourceFits(w, h, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height)))
                                      : (w == fVideo.v_width && h == fVideo.v_height);
        if (fmtInfo.kind == x1e_10bit::kScanUnsupported || !sizeValid) {
            fDpuLastFbW = static_cast<uint32_t>(w);
            fDpuLastFbH = static_cast<uint32_t>(h);
            fDpuLastFbFmt = fmt;
            fDpuFlipFallbacks++;
            return false;
        }
        if (fmtInfo.kind == x1e_10bit::kScanFp16To10) {
            // RGBA16Float ('RGhA'): pure-integer half-float -> 10-bit BGR10A2 into double-buffered SMMU scanout
            IOMemoryDescriptor *srcMem = ioSurfaceMemory(surface);
            const uint64_t srcRowBytes = ioSurfaceBytesPerRow(surface);
            const uint64_t srcBase = ioSurfaceBaseOffset(surface);
            if (!srcMem || srcRowBytes < w * 8u || !ensureFp16ScanoutBufs()) {
                fDpuFlipFallbacks++;
                return false;
            }
            if (srcMem->prepare(kIODirectionOut) != kIOReturnSuccess) {
                fDpuFlipFallbacks++;
                return false;
            }
            IOMemoryMap *srcMap = srcMem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
            if (!srcMap) {
                srcMem->complete(kIODirectionOut);
                fDpuFlipFallbacks++;
                return false;
            }
            const uint32_t idx = (fDpuFp16BufIdx ^= 1u);
            const uint32_t dstStride = static_cast<uint32_t>(w * 4u);
            x1e_10bit::convertRghaToL10r(
                reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress()) + srcBase,
                static_cast<uint32_t>(srcRowBytes),
                fDpuFp16Va[idx], dstStride,
                static_cast<uint32_t>(w), static_cast<uint32_t>(h));
            dpuCacheClean(fDpuFp16Va[idx], static_cast<size_t>(dstStride) * static_cast<size_t>(h));
            srcMap->release();
            srcMem->complete(kIODirectionOut);
            mem = fDpuFp16Desc[idx];
            slotSurface = nullptr;
            rowBytes = dstStride;
            base = 0ULL;
            totalBytes = static_cast<uint64_t>(dstStride) * h;
        } else {
            if (fmt == x1e_10bit::kFourccB3A8 && ioSurfacePlaneCount(surface) >= 1u) {
                rowBytes = ioSurfacePlaneBytesPerRow(surface, 0u);
                base = ioSurfaceBaseOffset(surface) + ioSurfacePlaneOffset(surface, 0u);
            } else if (fmt == kFormatLosslessBGRA && ioSurfacePlaneCount(surface) >= 1u &&
                       losslessValidBpe(ioSurfacePlaneBytesPerElement(surface, 0u))) {
                rowBytes = losslessLinearRowBytes(ioSurfacePlaneBytesPerRow(surface, 0u), w);
                base = ioSurfaceBaseOffset(surface) + ioSurfacePlaneOffset(surface, 0u);
            } else {
                rowBytes = ioSurfaceBytesPerRow(surface);
                base = ioSurfaceBaseOffset(surface);
            }
            mem = ioSurfaceMemory(surface);
            if (rowBytes < w * 4u || rowBytes > 0xFFFFu || (base & 0xFFFULL) != 0ULL || !mem) {
                fDpuFlipFallbacks++;
                return false;
            }
            totalBytes = rowBytes * h;
        }
    }

    if (!totalBytes || totalBytes > slotBytes()) {
        releaseOwnedMem();
        fDpuFlipFallbacks++;
        return false;
    }

    // Check 4-slot cache first (99.9% hit rate for WindowServer triple-buffered surfaces).
    int slot = -1;
    for (uint32_t s = 0; s < kDpuSmmuSlots; ++s) {
        if (fDpuSlots[s].mem == mem && fDpuSlots[s].isUbwc == isUbwc &&
            fDpuSlots[s].base == base && fDpuSlots[s].size == totalBytes &&
            fDpuSlots[s].surface == slotSurface && fDpuSlots[s].rowBytes == rowBytes &&
            fDpuSlots[s].pixelOffset == pixelOffset && fDpuSlots[s].metaStride == metaStride) {
            slot = static_cast<int>(s);
            break;
        }
    }

    if (slot < 0) {
        // Pick LRU slot that is neither currently scanning out nor the previous frame.
        uint64_t oldest = ~0ULL;
        for (uint32_t s = 0; s < kDpuSmmuSlots; ++s) {
            if (static_cast<int>(s) == fDpuActiveSlot || static_cast<int>(s) == fDpuPrevSlot)
                continue;
            if (!fDpuSlots[s].mem) {
                slot = static_cast<int>(s);
                break;
            }
            if (fDpuSlots[s].lastUsed < oldest) {
                oldest = fDpuSlots[s].lastUsed;
                slot = static_cast<int>(s);
            }
        }
        if (slot < 0) {
            releaseOwnedMem();
            fDpuFlipFallbacks++;
            return false;
        }

        // Wire backing pages before reading physical segments (prevents IOGMD: not wired panic).
        if (mem->prepare(kIODirectionOut) != kIOReturnSuccess) {
            releaseOwnedMem();
            retry = slotSurface != nullptr;
            fDpuFlipFallbacks++;
            return false;
        }

        const uint32_t slotPages = slotBytes() >> 12;
        const size_t mapBytes = slotPages * sizeof(uint64_t);
        if (!fDpuStagedMap)
            fDpuStagedMap = static_cast<uint64_t *>(IOMalloc(mapBytes));
        auto *staged = fDpuStagedMap;
        const bool mapped = x1e_display::buildSlotMap(
            staged, slotPages, mem->getLength(), base, totalBytes,
            [mem](uint64_t offset, uint64_t &span) -> uint64_t {
                IOByteCount available = 0;
                const auto physical = mem->getPhysicalSegment(offset, &available, kIOMemoryMapperNone);
                span = available;
                return physical;
            });
        if (!mapped) {
            mem->complete(kIODirectionOut);
            releaseOwnedMem();
            retry = slotSurface != nullptr;
            fDpuFlipFallbacks++;
            return false;
        }
        const uint64_t firstPa = staged[0] & ~0xFFFULL;
        const uint32_t firstTable = fPanel ? kDpuSmmuTotalPages : 2u;
        uint64_t *l3 = fDpuPtVa + firstTable * 512u + static_cast<uint32_t>(slot) * slotPages;
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        memcpy(l3, staged, mapBytes);

        dpuCacheClean(l3, mapBytes);
        const bool flushed = dpuCbTlbFlush(fDpuCb);
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        if (!flushed) {
            mem->complete(kIODirectionOut);
            releaseOwnedMem();
            if (!fPanel) revertDpuSmmuToBypass("slot-tlb-timeout", fDpuCb[0x58u / 4u]);
            fDpuFlipFallbacks++;
            return false;
        }

        if (fDpuSlots[slot].mem) {
            fDpuSlots[slot].mem->complete(kIODirectionOut);
            if (fDpuSlots[slot].ownsMemRef)
                fDpuSlots[slot].mem->release();
            fDpuSlots[slot].mem = nullptr;
            fDpuSlots[slot].ownsMemRef = false;
        }
        if (fDpuSlots[slot].surface)
            reinterpret_cast<OSObject *>(fDpuSlots[slot].surface)->release();
        if (slotSurface)
            reinterpret_cast<OSObject *>(slotSurface)->retain();
        fDpuSlots[slot].surface     = slotSurface;
        fDpuSlots[slot].mem         = mem;
        fDpuSlots[slot].ownsMemRef  = ownsMemRef;
        fDpuSlots[slot].isUbwc      = isUbwc;
        fDpuSlots[slot].iova        = (fPanel ? kExternalWindow : kDpuSmmuWindow) + static_cast<uint32_t>(slot) * slotBytes();
        fDpuSlots[slot].rowBytes    = static_cast<uint32_t>(rowBytes);
        fDpuSlots[slot].pixelOffset = pixelOffset;
        fDpuSlots[slot].metaStride  = metaStride;
        fDpuSlots[slot].base        = base;
        fDpuSlots[slot].size        = totalBytes;
        fDpuSlots[slot].pa0         = firstPa;
        ownsMemRef = false; // ownership transferred to slot
        fDpuFlipMaps++;
    } else {
        releaseOwnedMem();
    }

    fDpuSlots[slot].lastUsed = ++fDpuSlotClock;
    const uint32_t iova = fDpuSlots[slot].iova;
    if (fPanel) {
        const uint32_t width = static_cast<uint32_t>(ioSurfaceWidth(surface));
        const uint32_t height = static_cast<uint32_t>(ioSurfaceHeight(surface));
        IOLockLock(fDpuCtlLock);
        const bool shown = flipExternalLocked(iova, static_cast<uint32_t>(rowBytes), fmtInfo.srcFmt,
                                              fmtInfo.unpack, width, height);
        IOLockUnlock(fDpuCtlLock);
        if (!shown) return false;
        if (width != fDpuScaledW || height != fDpuScaledH) {
            IOLockLock(fScanoutLock);
            fDpuScaledW = width;
            fDpuScaledH = height;
            dpuUpdateHwCursorLocked();
            IOLockUnlock(fScanoutLock);
        }
        if (slot != fDpuActiveSlot) {
            fDpuPrevSlot = fDpuActiveSlot;
            fDpuActiveSlot = slot;
        }
        fDpuFlips++;
        fLastCopiedSeed = ioSurfaceUnlockSeed(surface);
        return true;
    }

    // Atomic hardware flip: update VIG_0 (left half) and VIG_1 (right half), then CTL_0 FLUSH.
    if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
    if (isUbwc) {
        programVig01UbwcLocked(iova, pixelOffset, static_cast<uint32_t>(rowBytes), metaStride);
        fDpuVigIsUbwc = true;
        fDpuUbwcFlips++;
    } else {
        const bool needReprog = fDpuVigIsUbwc ||
                                (fmtInfo.srcFmt != fDpuVigCurFmt) ||
                                (fmtInfo.unpack != fDpuVigCurUnpack);
        const bool wantXr10 = (fmtInfo.kind == x1e_10bit::kScanXr10);
        if (needReprog) {
            programVig01LinearLocked(iova, static_cast<uint32_t>(rowBytes), fmtInfo.srcFmt, fmtInfo.unpack);
            fDpuVigIsUbwc = false;
        } else {
            fDpuMdp[(0x4000u + 0x14u) / 4u] = iova;
            fDpuMdp[(0x4000u + 0x24u) / 4u] = static_cast<uint32_t>(rowBytes);
            fDpuMdp[(0x6000u + 0x14u) / 4u] = iova;
            fDpuMdp[(0x6000u + 0x24u) / 4u] = static_cast<uint32_t>(rowBytes);
        }
        if (wantXr10 != fDpuVigIsXr10) {
            fDpuVigIsXr10 = wantXr10;
            x1e_pcc::programBothHalves(fDpuMdp, fPccMat, fPccActive, nullptr, fDpuVigIsXr10);
        }
        fDpuLinearFlips++;
        if (fmtInfo.kind == x1e_10bit::kScan10Bit) fDpu10BitFlips++;
        else if (fmtInfo.kind == x1e_10bit::kScanXr10) fDpuXr10Flips++;
        else if (fmtInfo.kind == x1e_10bit::kScanFp16To10) fDpuFp16Flips++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(0x15000u + 0x18u) / 4u] = 0x3u; // CTL_0 FLUSH: BIT(0)=VIG_0 | BIT(1)=VIG_1
    __asm__ volatile("dsb sy" ::: "memory");
    if (const uint32_t mirror = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE))
        x1e_typec_dp::dpuMirrorSyncFetch(fDpuMdp, mirror);
    if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);

    if (slot != fDpuActiveSlot) {
        fDpuPrevSlot = fDpuActiveSlot;
        fDpuActiveSlot = slot;
    }
    adrenoScanMark(fDpuSlots[slot].pa0, 1u);
    if (fDpuOnBootFb) {
        fDpuOnBootFb = false;
        fDpuScaledW = fDpuScaledH = 0;
        IOLog("[x1e-4.75] native-size surface: back to zero-copy flips\n");
    }
    fDpuFlips++;
    fLastCopiedSeed = ioSurfaceUnlockSeed(surface);
    if (!refresh && fTraceOn)
        traceReady(true);
    return true;
}


// 5.43: DP0 mirror through the second DPU path. Requires 5.42 ctrl=2,3,4,7 (link trained, MSA/TU programmed, stream on).
int XnuDisplay::dp0MirrorCtl(int cmd)
{
    using namespace x1e_typec_dp;
    Dp0State *st = dp0State();
    if (!st) return ENOMEM;
    if (!fDpuMdp) {
        snprintf(st->status, sizeof(st->status), "mirror err=no_dpu_map");
        return ENODEV;
    }
    if (st->lock) IOLockLock(st->lock);
#if X1E_USB4_HANDOFF
    if (gX1EDpConnectors.excludes(st->portIndex)) {
        IOLockUnlock(st->lock);
        return EBUSY;
    }
#endif
    if (cmd == 13 && (gX1EDpConnectors.candidate() != st->portIndex ||
                      gX1EDpConnectors.changes() != st->generation ||
                      !desktopPort(gX1EDpConnectors.info(st->portIndex)))) {
        IOLockUnlock(st->lock);
        return ENODEV;
    }
    const DpHardware &hw = st->hardware();
    const uint32_t intfBase = hw.intfBase();
    volatile uint32_t *vbif = dpuVbif();
    if (!gX1EDp0DpuDump) {
        gX1EDp0DpuDump = static_cast<char *>(IOMalloc(kX1EDp0DpuDumpCap));
        if (gX1EDp0DpuDump) gX1EDp0DpuDump[0] = 0;
    }
    char *dumpBuf = gX1EDp0DpuDump;
    int rc = 0;
    const bool on = st->pipeActive;
    auto snapshot = [&](bool active) {
        if (!dumpBuf) return;
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        const size_t length = dpuPipelineDump(fDpuMdp, vbif, active, dumpBuf, kX1EDp0DpuDumpCap, hw);
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        if (st->linkTrained && length < kX1EDp0DpuDumpCap)
            dp0RegsString(dumpBuf + length, kX1EDp0DpuDumpCap - length, hw);
    };
    auto detach = [&]() {
        if (!st->pipeActive) return;
        if (fExternalHead && fExternalHead->fDpuRefreshGate &&
            __atomic_load_n(&fExternalHead->fExternalOnline, __ATOMIC_ACQUIRE))
            fExternalHead->fDpuRefreshGate->runAction(externalLinkGated);
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        __atomic_store_n(&gX1EDp0Mirror, 0u, __ATOMIC_RELEASE);
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        dp0WriteStateCtrl(hw, 0x100u);
        IOSleep(32);
        dp0WriteStateCtrl(hw, 0u);
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        dpuMirrorDisable(fDpuMdp, hw);
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        IOSleep(40);
        if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
        dpuMirrorDetach(fDpuMdp, st->activeOptions, hw);
        if (st->linkMbps == 8100u) dpuExternalDither(fDpuMdp, false);
        if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
        st->pipeActive = st->streamReady = st->desktopPrepared = false;
        st->activeOptions = 0u;
        restoreMdpClockLocked(st);
    };
    if (cmd == 15) {
        snapshot(on);
        if (!on) snprintf(st->status, sizeof(st->status), "dpudump mirror=0");
    } else if (cmd == 14) {
        detach();
        restoreMdpClockLocked(st);      // also when the stream was prepared but never started
        snprintf(st->status, sizeof(st->status), "mirror off");
    } else {
        char err[128] = {};
        uint32_t opts = static_cast<uint32_t>(__atomic_load_n(&gX1EDp0MirrorOpt, __ATOMIC_ACQUIRE));
        const bool extend = __atomic_load_n(&gX1EExtend, __ATOMIC_ACQUIRE) && fExternalHead &&
            fExternalHead->fDpuRefreshGate && externalModeFits(st->mode, st->linkMbps, st->linkLanes) &&
            opts == kDesktopOptions;
        if ((extend || st->mode.pclkKhz > 300000u) && (opts & kMirOptScale) && (opts & kMirOptSplit) &&
            !(opts & (kMirOptDma1 | kMirOptBorderOnly))) opts |= kMirOptDualFetch;
        const uint32_t control = mirrorCtl(opts);
        const uint32_t internalFetch = fDpuMdp[(kMdpCtl0 + kCtlFetchActive) / 4u];
        const bool conflict = ((opts & (kMirOptDma1 | kMirOptCursor)) && (!(gX1ECursorFix & 8) ||
                              (internalFetch & 2u))) || ((opts & (kMirOptDualFetch | kMirOptCursor)) &&
                              gX1ECursorPipe == 1) || ((opts & kMirOptDualFetch) && (internalFetch & (1u << 18)));
        // 扩展模式不要求与内屏同比例：首帧到来之前先 1:1 显示内屏的一部分，之后由外屏自己的画面接管。
        const bool supported = extend || (st->mode.hdisplay <= 2560u && st->mode.vdisplay <= 1840u &&
            (!(opts & kMirOptScale) || dpuMirrorFit(fVideo.v_width, fVideo.v_height, st->mode.hdisplay, st->mode.vdisplay)));
        rc = (on || conflict) ? EBUSY : (!supported ? EINVAL : dp0PrepDpuSourceLocked(st, err, sizeof(err), opts));
        if (rc != 0) {
            snprintf(st->status, sizeof(st->status), "mirror %s", on ? "err=already_on" : conflict ?
                     "err=pipe_busy" : !supported ? "err=unsupported_mode" : err);
        } else {
            const uint64_t undInt0 = fDpuUnderrunCount;
            MirrorReport rep{};
            if (opts & kMirOptEarlySend) dp0WriteStateCtrl(hw, kDpStateSendVideo);
            fDpuMdp[kMdpIntrClear / 4u] = hw.underrun;
            if (fDpuCtlLock) IOLockLock(fDpuCtlLock);
            if (st->linkMbps == 8100u) dpuExternalDither(fDpuMdp, st->bpp == 18u);
            dpuMirrorEnable(fDpuMdp, (opts & kMirOptNoVbif) ? nullptr : vbif, st->mode, opts, rep, hw);
            __asm__ volatile("dsb sy" ::: "memory");
            if (!(opts & kMirOptBorderOnly)) {
                __atomic_store_n(&gX1EDp0Mirror, opts | 0x80000000u, __ATOMIC_RELEASE);
                dpuMirrorCursor(fDpuMdp, opts);
            }
            if (fDpuCtlLock) IOLockUnlock(fDpuCtlLock);
            st->activeOptions = opts;
            st->pipeActive = true;
            if (!(opts & kMirOptEarlySend) && (st->desktopPrepared || (opts & kMirOptRetrigger))) {
                dp0WriteStateCtrl(hw, kDpStateSendVideo);
            }
            st->desktopPrepared = false;
            st->streamReady = true;
            IOSleep(100);
            const uint32_t f0 = fDpuMdp[(intfBase + x1e_typec_dp::kIntfFrameCount) / 4u];
            const uint32_t l0 = fDpuMdp[(intfBase + x1e_typec_dp::kIntfLineCount) / 4u];
            fDpuMdp[kMdpIntrClear / 4u] = hw.underrun;
            IOSleep(1000);
            const uint32_t f1 = fDpuMdp[(intfBase + x1e_typec_dp::kIntfFrameCount) / 4u];
            const uint32_t l1 = fDpuMdp[(intfBase + x1e_typec_dp::kIntfLineCount) / 4u];
            const uint32_t intr = fDpuMdp[kMdpIntrStatus / 4u];
            const uint32_t te = fDpuMdp[(intfBase + kIntfTimingEn) / 4u];
            const uint32_t flush = fDpuMdp[(control + kCtlFlush) / 4u];
            const uint32_t fsr = fDpuCb ? fDpuCb[0x58u / 4u] : 0u;
            char dh[96] = {};
            const bool linkHealthy = dp0HealthString(dh, sizeof(dh), st->linkLanes, hw);
            const bool pixels = !(opts & kMirOptMisr) ||
                ((fDpuMdp[(intfBase + 0x180u) / 4u] & fDpuMdp[(kMdpLm2 + 0x310u) / 4u] & 0x200u) != 0);
            const uint32_t expected = static_cast<uint32_t>((uint64_t(st->mode.pclkKhz) * 1000u +
                uint32_t(st->mode.htotal) * st->mode.vtotal / 2u) / (uint32_t(st->mode.htotal) * st->mode.vtotal));
            const bool valid = linkHealthy && pixels && te && f1 - f0 + 3u >= expected &&
                               f1 - f0 <= expected + 5u && !(intr & hw.underrun) &&
                               gX1EDpConnectors.changes() == st->generation &&
                               !(fsr & kDpuSmmuFaultMask) && fDpuUnderrunCount == undInt0;
            snprintf(st->status, sizeof(st->status),
                     "mirror %s port=%u intf=%u opt=0x%x te=%u frames/s=%u line=%u->%u und0=%d intr=0x%x flush=0x%x fsr=0x%x undInt=%llu "
                     "src=%ux%u+%u+%u img=0x%x ctl0L=0x%x extL=0x%x lmOp=0x%x cfg=0x%x fmt=0x%x vbif(lim %x->%x halt %x->%x) %s %s",
                     valid ? "on" : "failed", st->portIndex, hw.intf, opts, te, f1 - f0, l0, l1, (intr & hw.underrun) ? 1 : 0, intr, flush, fsr,
                     (unsigned long long)(fDpuUnderrunCount - undInt0), rep.w, rep.h, rep.sx, rep.sy, rep.imgSize,
                     rep.ctl0Layer, rep.ctlLayer, rep.lmOp, rep.intfCfg, rep.panelFmt, rep.vbifLimBefore, rep.vbifLimAfter,
                     rep.vbifHaltBefore, rep.vbifHaltAfter, dh, err);
            snapshot(true);
            IOLog("XnuDisplay: DP0 %s\n", st->status);
            if (!valid) {
                if (externalIsFast(st->mode)) st->failFast();
                detach();
                rc = EIO;
            } else if (extend) {
                const IOReturn result = fExternalHead->fDpuRefreshGate->runAction(externalLinkGated, st);
                if (result == kIOReturnSuccess)
                    memcpy(st->status, "extend", 6);
                else
                    IOLog("X1EExternal: link notification failed %#x, keeping mirror\n", result);
            }
        }
    }
    st->lastCtrl = cmd;
    st->lastRc = rc;
    if (st->lock) IOLockUnlock(st->lock);
    setProperty("X1EDp0Status", st->status);
    return rc;
}

// G3: Hard-IRQ handler for MDSS GIC SPI 83 (INTID 115), DPU 9.2 INTF_5 vsync (MDP_SSPP_TOP0_INTR bit 23).
void XnuDisplay::dpuVsyncIrqHandler(void *ctx)
{
    auto *d = static_cast<XnuDisplay *>(ctx);
    if (!d || !d->fDpuMdp)
        return;
    static constexpr uint32_t kIntf5VsyncBit = (1u << 23);
    const uint32_t mdpStat = d->fDpuMdp[0x14u / 4u];
    XnuDisplay *other = __atomic_load_n(&d->fExternalHead, __ATOMIC_ACQUIRE);
    const uint32_t externalBit = other ? __atomic_load_n(&other->fExternalIrqBit, __ATOMIC_ACQUIRE) : 0;
    if (mdpStat & externalBit) {
        d->fDpuMdp[0x18u / 4u] = externalBit;
        __asm__ volatile("dsb sy" ::: "memory");
        if (__atomic_load_n(&other->fDpuIrqActive, __ATOMIC_ACQUIRE) && other->fDpuVblSource) {
            __atomic_store_n(&other->fDpuIrqLastTs, mach_absolute_time(), __ATOMIC_RELEASE);
            __atomic_add_fetch(&other->fDpuIrqCount, 1ULL, __ATOMIC_RELAXED);
            other->fDpuVblSource->interruptOccurred(nullptr, other, 0);
        }
        if (!(mdpStat & kIntf5VsyncBit)) return;
    }
    if (mdpStat & kIntf5VsyncBit) {
        d->fDpuMdp[0x18u / 4u] = kIntf5VsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&d->fDpuIrqLastTs, mach_absolute_time(), __ATOMIC_RELEASE);
        __atomic_store_n(&d->fDpuIrqLastHwFrame, d->fDpuMdp[(d->fDpuIntfOff + kIntfFrameCount) / 4u], __ATOMIC_RELAXED);
        __atomic_add_fetch(&d->fDpuIrqCount, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&d->fDpuIrqConsecStray, 0u, __ATOMIC_RELAXED);
        if (d->fDpuVblSource && __atomic_load_n(&d->fDpuIrqActive, __ATOMIC_ACQUIRE))
            d->fDpuVblSource->interruptOccurred(nullptr, d, 0);
        return;
    }
    __atomic_add_fetch(&d->fDpuIrqStray, 1ULL, __ATOMIC_RELAXED);
    if (__atomic_add_fetch(&d->fDpuIrqConsecStray, 1u, __ATOMIC_RELAXED) > 10000u) {
        d->fDpuMdp[0x10u / 4u] &= ~kIntf5VsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&d->fDpuIrqTripped, true, __ATOMIC_RELEASE);
    }
}

void XnuDisplay::initDpuVsyncIrq()
{
    uint32_t wantIrq = 0;
    PE_parse_boot_argn("x1e-dpu-irq", &wantIrq, sizeof(wantIrq));
    if (!wantIrq)
        return;
    if (!fDpuVsyncActive || !fDpuMdp || !fDpuVblSource) {
        IOLog("XnuDisplay: G3 DPU vsync IRQ skipped (DPU/WorkLoop not ready)\n");
        return;
    }

    static constexpr IOPhysicalAddress kMdssPhys = 0x0AE00000ULL;
    static constexpr uint32_t kMdssSpiIntid = 115u; // GIC SPI 83 + 32
    static constexpr uint32_t kIntf5VsyncBit = (1u << 23);

    IODeviceMemory *mem = IODeviceMemory::withRange(kMdssPhys, 0x1000ULL);
    if (!mem)
        return;
    fMdssMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!fMdssMap)
        return;
    fMdssBase = reinterpret_cast<volatile uint32_t *>(fMdssMap->getVirtualAddress());

    const uint32_t mdssVer  = fMdssBase[0x00u / 4u];
    const uint32_t mdssStat = fMdssBase[0x10u / 4u];
    const uint32_t mdpEn0   = fDpuMdp[0x10u / 4u];
    const uint32_t mdpStat0 = fDpuMdp[0x14u / 4u];
    IOLog("XnuDisplay: G3 MDSS ver=%#x HW_INTR_STATUS=%#x MDP INTR_EN=%#x INTR_STATUS=%#x\n",
          mdssVer, mdssStat, mdpEn0, mdpStat0);

    // Clear any stale INTF_5 vsync bit before enabling
    if (mdpStat0 & kIntf5VsyncBit) {
        fDpuMdp[0x18u / 4u] = kIntf5VsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (mdssStat & ~1u) {
        IOLog("XnuDisplay: G3 non-MDP MDSS IRQ pending (%#x), keeping software timer\n", mdssStat);
        return;
    }

    uint32_t readback = 0;
    uint64_t router = ~0ULL;
    IOReturn rc = armcpu_spi_attach(kMdssSpiIntid, false, dpuVsyncIrqHandler, this, &readback, &router);
    if (rc != kIOReturnSuccess) {
        IOLog("XnuDisplay: G3 MDSS SPI %u attach FAILED rc=%#x -> software timer\n", kMdssSpiIntid, rc);
        return;
    }

    // Enable INTF_5 vsync interrupt (bit 23) and self-test for up to 60 ms (expect >= 2 ticks at 60 Hz)
    __atomic_store_n(&fDpuIrqCount, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&fDpuIrqStray, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&fDpuIrqConsecStray, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fDpuIrqTripped, false, __ATOMIC_RELEASE);
    fDpuMdp[0x10u / 4u] = mdpEn0 | kIntf5VsyncBit;
    __asm__ volatile("dsb sy" ::: "memory");

    for (unsigned i = 0; i < 60u; i++) {
        if (__atomic_load_n(&fDpuIrqCount, __ATOMIC_ACQUIRE) >= 2ULL ||
            __atomic_load_n(&fDpuIrqTripped, __ATOMIC_ACQUIRE)) {
            break;
        }
        IOSleep(1);
    }

    const uint64_t seen = __atomic_load_n(&fDpuIrqCount, __ATOMIC_ACQUIRE);
    const uint64_t stray = __atomic_load_n(&fDpuIrqStray, __ATOMIC_ACQUIRE);
    const bool tripped = __atomic_load_n(&fDpuIrqTripped, __ATOMIC_ACQUIRE);
    if (seen >= 2ULL && !tripped) {
        __atomic_store_n(&fDpuIrqActive, true, __ATOMIC_RELEASE);
        setProperty("X1EDpuIrqEnabled", kOSBooleanTrue);
        scheduleNextVBL(); // replace prior 16.67 ms timer with 500 ms safety watchdog immediately
        IOLog("XnuDisplay: *** G3 DPU VSYNC IRQ ACTIVE: INTID=%u rb=%#x router=%#llx seen=%llu stray=%llu ***\n",
              kMdssSpiIntid, readback, (unsigned long long)router,
              (unsigned long long)seen, (unsigned long long)stray);
    } else {
        fDpuMdp[0x10u / 4u] = mdpEn0 & ~kIntf5VsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        setProperty("X1EDpuIrqEnabled", kOSBooleanFalse);
        IOLog("XnuDisplay: G3 DPU VSYNC IRQ self-test FAILED (seen=%llu stray=%llu tripped=%u mdss=%#x mdp=%#x) -> software timer\n",
              (unsigned long long)seen, (unsigned long long)stray, tripped ? 1u : 0u,
              fMdssBase[0x10u / 4u], fDpuMdp[0x14u / 4u]);
    }
}

// The panel row the beam is on, or fVideo.v_height while it is in vertical blanking.
uint32_t XnuDisplay::dpuActiveRow(uint32_t line) const
{
    if (line < fDpuVStart)
        return static_cast<uint32_t>(fVideo.v_height);
    const uint32_t row = line - fDpuVStart;
    return row < fVideo.v_height ? row : static_cast<uint32_t>(fVideo.v_height);
}

// The VBL tick's time locked to the end of the panel's active area (the start of vertical blanking), from the INTF line counter.
bool XnuDisplay::dpuNextVBL(uint64_t now, uint64_t period, uint64_t *due)
{
    if (!fDpuPll || !fDpuMdp || !fDpuVTotal || !period)
        return false;
    const uint32_t line = fDpuMdp[(fDpuIntfOff + kIntfLineCount) / 4u];
    if (line >= fDpuVTotal) {
        fDpuPllBadReads++;
        return false;
    }
    const uint32_t target = fDpuVStart + static_cast<uint32_t>(fVideo.v_height);   // first line after the active area
    uint32_t lines = (target + fDpuVTotal - line) % fDpuVTotal;
    if (lines < fDpuVTotal / 4u)   // just past a tick (or right before one): the next blanking, a whole frame later
        lines += fDpuVTotal;
    *due = now + period * lines / fDpuVTotal;
    fDpuPllTicks++;
    return true;
}

void XnuDisplay::waitDpuSafeBeam(uint32_t dirtyY0, uint32_t dirtyY1)
{
    if (!fDpuVsyncActive || !fDpuMdp || dirtyY0 > dirtyY1)
        return;
    const uint32_t physY0 = dirtyY0 * fRenderScale;
    const uint32_t physY1 = (dirtyY1 + 1u) * fRenderScale;
    const uint32_t margin = 64u;
    const uint32_t dangerLo = (physY0 > margin) ? (physY0 - margin) : 0u;
    const uint32_t dangerHi = physY1;
    uint32_t row = dpuActiveRow(fDpuMdp[(fDpuIntfOff + kIntfLineCount) / 4u]);
    if (row >= fVideo.v_height || row < dangerLo || row > dangerHi)
        return;
    // The beam is over the dirty rows: writing now would show the frame's top half old and bottom half new. Wait (at most 4 ms)
    // until the beam has passed them or is in vertical blanking.
    const uint64_t t0 = mach_absolute_time();
    for (unsigned i = 0; i < 80u; i++) {
        IODelay(50);
        row = dpuActiveRow(fDpuMdp[(fDpuIntfOff + kIntfLineCount) / 4u]);
        if (row >= fVideo.v_height || row > dangerHi || row < dangerLo)
            break;
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    fDpuWaits++;
    fDpuWaitUs += ns / 1000u;
}

bool XnuDisplay::flushDirtyToScanout(bool publish)
{
    if (!fScanout || !fShadow || !fPendingDirtyX0 || !fPendingDirtyX1 || !fFlushDirtyX0 || !fFlushDirtyX1)
        return false;
    const uint64_t began = mach_absolute_time();
    if (fScanoutLock)
        IOLockLock(fScanoutLock);
    bool any = false;
    uint32_t dirtyY0 = fRenderHeight, dirtyY1 = 0;
    for (uint32_t y = 0; y < fRenderHeight; y++) {
        uint16_t x0 = fPendingDirtyX0[y], x1 = fPendingDirtyX1[y];
        fFlushDirtyX0[y] = x0;
        fFlushDirtyX1[y] = x1;
        fPendingDirtyX0[y] = 0;
        fPendingDirtyX1[y] = 0;
        if (x0 < x1) {
            if (y < dirtyY0) dirtyY0 = y;
            if (y > dirtyY1) dirtyY1 = y;
            any = true;
        }
    }
    if (any) {
        waitDpuSafeBeam(dirtyY0, dirtyY1);
        for (uint32_t y = dirtyY0; y <= dirtyY1; y++) {
            uint32_t x0 = fFlushDirtyX0[y], x1 = fFlushDirtyX1[y];
            if (x0 < x1)
                writeScaledRowBuf(y, x0, x1, fWorkerRowBuf[0]);
        }
        blitSwCursorLocked();
    }
    if (fScanoutLock)
        IOLockUnlock(fScanoutLock);
    if (publish && fTraceOn)
        tracePresent();   // also when nothing changed: the frame is on the panel as of now
    if (any) {
        struct linux64_fb_update upd = {};
        upd.op = LINUX64_FB_FRAME;
        upd.refresh_hz = fRefreshHz;
        linux64_fb_update(&upd);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
        fWriteNs += ns;
        fCopies++;
        fCopyNs += ns;
        if (ns > fCopyMaxNs)
            fCopyMaxNs = ns;
    }
    return true;
}

// The kernel address of a surface's memory, mapped once for the next copies.
const uint8_t *XnuDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.map->getMemoryDescriptor() == memory) {
            entry.used = ++fSurfaceMapClock;
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface) {
        slot->map->release();
        reinterpret_cast<OSObject *>(slot->surface)->release();
        *slot = {};
    }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
    if (!map)
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    if (!map)
        return nullptr;
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, map, ++fSurfaceMapClock};
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

void XnuDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fCopyStop = true;
    IOLockWakeup(fCopyLock, &fCopyNext, true);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    IOSurface *left = fCopyNext;
    fCopyNext = nullptr;
    IOLockUnlock(fCopyLock);
    if (left)
        reinterpret_cast<OSObject *>(left)->release();
    if (fStripeLock) {
        IOLockLock(fStripeLock);
        fStripeStop = true;
        IOLockWakeup(fStripeLock, &fStripeGen, false);
        while (fStripeWorkersRunning > 0)
            IOLockSleep(fStripeLock, &fStripeWorkersRunning, THREAD_UNINT);
        IOLockUnlock(fStripeLock);
        IOLockFree(fStripeLock);
        fStripeLock = nullptr;
    }
    for (uint32_t i = 0; i < kCopyStripes; i++) {
        if (fWorkerRowBuf[i]) {
            IOFree(fWorkerRowBuf[i], static_cast<size_t>(fRenderWidth) * sizeof(uint64_t));
            fWorkerRowBuf[i] = nullptr;
        }
        if (fWorkerLine[i]) {
            IOFree(fWorkerLine[i], static_cast<size_t>(fRenderWidth) * sizeof(uint32_t));
            fWorkerLine[i] = nullptr;
        }
        if (fWorkerSrcLine[i]) {
            IOFree(fWorkerSrcLine[i], fWorkerSrcLineBytes);
            fWorkerSrcLine[i] = nullptr;
        }
    }
    if (fRowDirtyX0) {
        IOFree(fRowDirtyX0, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fRowDirtyX0 = nullptr;
    }
    if (fRowDirtyX1) {
        IOFree(fRowDirtyX1, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fRowDirtyX1 = nullptr;
    }
    if (fPendingDirtyX0) {
        IOFree(fPendingDirtyX0, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fPendingDirtyX0 = nullptr;
    }
    if (fPendingDirtyX1) {
        IOFree(fPendingDirtyX1, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fPendingDirtyX1 = nullptr;
    }
    if (fFlushDirtyX0) {
        IOFree(fFlushDirtyX0, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fFlushDirtyX0 = nullptr;
    }
    if (fFlushDirtyX1) {
        IOFree(fFlushDirtyX1, static_cast<size_t>(fRenderHeight) * sizeof(uint16_t));
        fFlushDirtyX1 = nullptr;
    }
    OSSafeReleaseNULL(fAdrenoSvc);
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
}

void XnuDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (!entry.surface)
            continue;
        entry.map->release();
        reinterpret_cast<OSObject *>(entry.surface)->release();
        entry = {};
    }
}

// virtio-gpu formats: crosvm's B8G8R8X8, and its half-float RGBA ('RGhA', DRM_FORMAT_ABGR16161616F on the host).
static constexpr uint32_t kVirtioFormatBGRX = 2, kVirtioFormatRGhA = 0x52476841;

bool XnuDisplay::releaseResource(ScanoutResource &resource)
{
    if (!resource.surface)
        return true;
    struct {VirtioGpuHeader h; uint32_t id, padding;} unref = {{0x102, 0, 0, 0, 0, {}}, resource.id, 0};
    if (fGpu.command(&unref, sizeof(unref)))
        return false;   // the host may still read the pages: they stay prepared
    if (fScanoutResource == resource.id)
        fScanoutResource = 0;
    resource.memory->complete();
    reinterpret_cast<OSObject *>(resource.surface)->release();
    resource = {};
    return true;
}

// The blob resource of a surface: its pages as a guest-handle blob (RESOURCE_CREATE_BLOB, VIRTIO_GPU_BLOB_MEM_GUEST).
XnuDisplay::ScanoutResource *XnuDisplay::scanoutResource(IOSurface *surface, uint32_t format)
{
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), stride = ioSurfaceBytesPerRow(surface);
    uint64_t offset = ioSurfaceBaseOffset(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    for (ScanoutResource &resource : fResources) {
        if (resource.surface == surface && resource.memory == memory && resource.format == format && resource.width == width &&
            resource.height == height && resource.stride == stride && resource.offset == offset) {
            resource.used = ++fResourceClock;
            return &resource;
        }
    }
    ScanoutResource *slot = nullptr;   // a free one, else the least recently used one not on screen
    for (ScanoutResource &resource : fResources) {
        if (!resource.surface) {
            slot = &resource;
            break;
        }
        if (resource.id != fScanoutResource && (!slot || resource.used < slot->used))
            slot = &resource;
    }
    if (!slot || !releaseResource(*slot))
        return nullptr;
    uint64_t pixelBytes = format == kVirtioFormatRGhA ? 8 : 4;
    uint64_t bytes = (offset + stride * height + 4095) & ~4095ULL;
    if (!memory || !width || !height || width > 16384 || height > 16384 || stride < width * pixelBytes || stride > 65536 ||
        bytes > memory->getLength() || memory->prepare() != kIOReturnSuccess)
        return nullptr;
    uint32_t count = 0;
    for (uint64_t at = 0; at < bytes;) {
        IOByteCount length = 0;
        uint64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        if (length > bytes - at)
            length = bytes - at;
        if (count && fEntries[count - 1].address + fEntries[count - 1].length == pa && fEntries[count - 1].length + length <= UINT32_MAX) {
            fEntries[count - 1].length += static_cast<uint32_t>(length);   // physically contiguous with the last entry
        } else {
            if (!pa || !length || length > UINT32_MAX || count == VirtioGpu::kMaxEntries || ((pa | length) & 4095)) {
                memory->complete();
                return nullptr;
            }
            fEntries[count++] = {pa, static_cast<uint32_t>(length), 0};
        }
        at += length;
    }
    uint32_t id = DroidVMVirtioGpu::resourceId();   // the 3D contexts' blobs take theirs from the same counter
    struct {VirtioGpuHeader h; uint32_t id, memory, flags, count; uint64_t blob, size;}
        create = {{0x10c, 0, 0, 0, 0, {}}, id, 1 /* VIRTIO_GPU_BLOB_MEM_GUEST */, 8 /* crosvm: a guest handle */, count, 0, bytes};
    if (IOReturn status = fGpu.command(&create, sizeof(create), fEntries, count * sizeof(VirtioGpuEntry))) {
        IOLog("XnuDisplay: virtio-gpu blob of %llu bytes in %u entries: %#x\n", bytes, count, status);
        memory->complete();
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, memory, offset, ++fResourceClock, id, format, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
             static_cast<uint32_t>(stride)};
    IOLog("XnuDisplay: scanout resource %u: %llux%llu row %llu offset %llu format %#x, %llu bytes in %u entries\n", id, width,
          height, stride, offset, format, bytes, count);
    return slot;
}

// Stage 2: the host shows the surface (SET_SCANOUT_BLOB when it changes) and blits it now (RESOURCE_FLUSH). False: copy it instead.
bool XnuDisplay::scanOut(IOSurface *surface)
{
    if (!fGpu.ready() || fScanoutFailures >= 8)
        return false;
    uint32_t pixelFormat = ioSurfacePixelFormat(surface);
    uint32_t format = pixelFormat == kFormatBGRA ? kVirtioFormatBGRX : pixelFormat == kFormatRGhA ? kVirtioFormatRGhA : 0;
    if (!format)
        return false;
    uint64_t began = mach_absolute_time();
    ScanoutResource *resource = scanoutResource(surface, format);
    IOReturn status = resource ? kIOReturnSuccess : kIOReturnNoResources;
    uint32_t width = resource ? (resource->width < fVideo.v_width ? resource->width : static_cast<uint32_t>(fVideo.v_width)) : 0;
    uint32_t height = resource ? (resource->height < fVideo.v_height ? resource->height : static_cast<uint32_t>(fVideo.v_height)) : 0;
    if (resource && fScanoutResource != resource->id) {
        struct {VirtioGpuHeader h; VirtioGpuRect rect; uint32_t scanout, id, width, height, format, padding, strides[4], offsets[4];}
            scanout = {{0x10d, 0, 0, 0, 0, {}}, {0, 0, width, height}, 0, resource->id, resource->width, resource->height, format, 0,
                       {resource->stride}, {static_cast<uint32_t>(resource->offset)}};
        status = fGpu.command(&scanout, sizeof(scanout), nullptr, 0, false);
        if (!status)
            fScanoutResource = resource->id;
    }
    if (!status) {
        struct {VirtioGpuHeader h; VirtioGpuRect rect; uint32_t id, padding;} flush = {{0x104, 0, 0, 0, 0, {}}, {0, 0, width, height}, resource->id, 0};
        // Unfenced: waiting for the host's blit (5 ms on average, 25 at worst) held this thread while newer swaps arrived, and the
        // frames it had no time for were skipped -- the hitches of a window drag. The host reads a surface WindowServer does not
        // draw into before a later swap replaces it.
        status = fGpu.command(&flush, sizeof(flush), nullptr, 0, false);
    }
    if (status) {
        if (++fScanoutFailures == 8)
            IOLog("XnuDisplay: virtio-gpu scanout failed 8 times (last %#x); copying from now on\n", status);
        return false;
    }
    if (pixelFormat != fSurfaceFormat) {
        IOLog("XnuDisplay: virtio-gpu scanout of format %#x\n", pixelFormat);
        fSurfaceFormat = pixelFormat;
    }
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    fFlushes++;
    fFlushNs += ns;
    if (ns > fFlushMaxNs)
        fFlushMaxNs = ns;
    return true;
}

bool XnuDisplay::copySurface(IOSurface *surface, bool refresh)
{
    if (refresh && surface == fShown && ioSurfaceUnlockSeed(surface) == fLastCopiedSeed)
        return false;
    // GOP scanout with a RAM shadow: every copy (the VBL refreshes too) goes through the 4-stripe capture, which scales to the
    // render size, converts 'b3a8' (WindowServer's deep framebuffer) and '&BGA', and writes only the rows that changed. The
    // single-threaded paths below wrote 'b3a8' rows unscaled (1472 px into the 2944 px scanout) in ~10 ms under the scanout lock.
    {
        const uint32_t f = ioSurfacePixelFormat(surface);
        if (!fGpu.ready() && fShadow && fPendingDirtyX0 && fPendingDirtyX1 &&
            (f == kFormatBGRA || f == kFormatLosslessBGRA || f == kFormatB3A8)) {
            if (refresh && surface != fShown)
                return false;
            return captureSurfacePhase1(surface, 0, refresh, true) && flushDirtyToScanout(false);
        }
    }
    uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface), rowBytes = ioSurfaceBytesPerRow(surface);
    uint64_t base = ioSurfaceBaseOffset(surface);
    uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (format != fSurfaceFormat || !fFrames) {
        IOLog("XnuDisplay: surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, base, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            IOLog("XnuDisplay:  plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    // xnulinux: WindowServer's framebuffers are '&BGA' (Apple's lossless-compressed 32-bit BGRA). The CPU Metal device never
    // compresses: plane 0 holds plain BGRA rows (the surface's own row bytes are those of the compressed layout).
    if (format == kFormatLosslessBGRA) {
        if (ioSurfacePlaneCount(surface) < 1 || !losslessValidBpe(ioSurfacePlaneBytesPerElement(surface, 0)))
            return false;
        base += ioSurfacePlaneOffset(surface, 0);
        rowBytes = losslessLinearRowBytes(ioSurfacePlaneBytesPerRow(surface, 0), width);
        format = kFormatBGRA;
    }
    if (format == kFormatB3A8) {   // the colour plane; alpha is not shown
        if (ioSurfacePlaneCount(surface) < 1 || ioSurfacePlaneBytesPerElement(surface, 0) != 4)
            return false;
        base += ioSurfacePlaneOffset(surface, 0);
        rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
    }
    uint64_t pixelBytes = format == kFormatRGhA ? 8 : 4;
    if (!memory || !fScanout || !width || !height || width > rowBytes / pixelBytes ||
        base > memory->getLength() || height > (memory->getLength() - base) / rowBytes ||
        (format != kFormatBGRA && format != kFormatRGhA && format != kFormatB3A8))
        return false;
    uint64_t copyWidth = width < fVideo.v_width ? width : fVideo.v_width;
    uint64_t copyHeight = height < fVideo.v_height ? height : fVideo.v_height;
    if (!fLine) {
        fRowBytes = fVideo.v_width * 8;
        fRow = static_cast<uint16_t *>(IOMalloc(fRowBytes));
        fLine = static_cast<uint32_t *>(IOMalloc(fVideo.v_width * 4));
        fHalfToByte = static_cast<uint8_t *>(IOMalloc(16384));
        if (!fRow || !fLine || !fHalfToByte) {
            if (fRow)
                IOFree(fRow, fRowBytes);
            if (fLine)
                IOFree(fLine, fVideo.v_width * 4);
            if (fHalfToByte)
                IOFree(fHalfToByte, 16384);
            fRow = nullptr;
            fLine = nullptr;
            fHalfToByte = nullptr;
            return false;
        }
        // Indexed by the half float >> 2 (16 KiB, in the L1 cache where all 64 KiB were not): 8 bits of mantissa left, finer than
        // a byte's step anywhere in [0, 1].
        for (uint32_t index = 0; index < 16384; index++)
            fHalfToByte[index] = halfToByte(static_cast<uint16_t>(index << 2 | 2));
    }
    uint64_t began = mach_absolute_time(), mark = began, now;
    auto lap = [&](uint64_t &total) {
        now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        total += ns;
        mark = now;
    };
    if (memory->prepare() != kIOReturnSuccess)
        return false;
    const uint8_t *bytes = surfaceBytes(surface, memory);
    lap(fPrepareNs);
    if (!bytes) {
        memory->complete();
        return false;
    }
    uint64_t lit = 0, raw = 0, center = 0;
    bool sample = !refresh;   // bring-up: the first frames and every 50th are logged, the last one goes into the periodic report
    if (fScanoutLock)
        IOLockLock(fScanoutLock);
    if (format == kFormatBGRA && fShadow && width == fRenderWidth && height == fRenderHeight) {
        // Parallel 4-stripe fast path: diff 1472x920 against cacheable RAM fShadow and
        // stream contiguous row0 + row1 Write-Combine bursts across 4 Oryon cores.
        fStripeSrc = bytes + base;
        fStripeRowBytes = rowBytes;
        fStripeSrcWidth = width;
        fStripeSrcHeight = height;
        fStripeScaled = false;
        __atomic_store_n(&fStripeDirty, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fStripeDone, 0u, __ATOMIC_RELAXED);
        const uint32_t workers = fStripeWorkersRunning;
        if (workers > 0 && fStripeLock) {
            IOLockLock(fStripeLock);
            fStripeGen++;
            IOLockWakeup(fStripeLock, &fStripeGen, false);
            IOLockUnlock(fStripeLock);
        }
        copyStripe(0);
        if (workers > 0 && fStripeLock) {
            IOLockLock(fStripeLock);
            while (__atomic_load_n(&fStripeDone, __ATOMIC_ACQUIRE) < workers)
                IOLockSleep(fStripeLock, const_cast<uint32_t *>(&fStripeDone), THREAD_UNINT);
            IOLockUnlock(fStripeLock);
        }
        if (__atomic_load_n(&fStripeDirty, __ATOMIC_ACQUIRE)) {
            // Phase 2 (single-threaded, strictly top-to-bottom): flush only dirty rows to
            // fScanout in scanout order so there are zero horizontal stripe-boundary tears.
            if (fRowDirtyX0 && fRowDirtyX1) {
                for (uint32_t y = 0; y < fRenderHeight; y++) {
                    uint32_t x0 = fRowDirtyX0[y], x1 = fRowDirtyX1[y];
                    if (x0 < x1)
                        writeScaledRowBuf(y, x0, x1, fWorkerRowBuf[0]);
                }
            }
            blitSwCursorLocked();
        }
        if (fRenderHeight > 0 && fRenderWidth > 0) {
            uint32_t cpx = *reinterpret_cast<const uint32_t *>(bytes + base + (fRenderHeight / 2) * rowBytes + (fRenderWidth / 2) * 4u);
            center = cpx;
            lit = (cpx & 0xffffffu) != 0 ? 1 : 0;
        }
        lap(fWriteNs);
    } else if (format == kFormatBGRA) {
        if (fShadow && width && height &&
            (fXMap || (fXMap = static_cast<uint32_t *>(IOMalloc(fVideo.v_width * 4))))) {
            if (fXMapSourceWidth != width) {
                for (uint32_t x = 0; x < fRenderWidth; x++)
                    fXMap[x] = static_cast<uint32_t>((static_cast<uint64_t>(x) * width) / fRenderWidth);
                fXMapSourceWidth = width;
            }
            fStripeSrc = bytes + base;
            fStripeRowBytes = rowBytes;
            fStripeSrcWidth = width;
            fStripeSrcHeight = height;
            fStripeScaled = true;
            __atomic_store_n(&fStripeDirty, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&fStripeDone, 0u, __ATOMIC_RELAXED);
            const uint32_t workers = fStripeWorkersRunning;
            if (workers > 0 && fStripeLock) {
                IOLockLock(fStripeLock);
                fStripeGen++;
                IOLockWakeup(fStripeLock, &fStripeGen, false);
                IOLockUnlock(fStripeLock);
            }
            copyStripe(0);
            if (workers > 0 && fStripeLock) {
                IOLockLock(fStripeLock);
                while (__atomic_load_n(&fStripeDone, __ATOMIC_ACQUIRE) < workers)
                    IOLockSleep(fStripeLock, const_cast<uint32_t *>(&fStripeDone), THREAD_UNINT);
                IOLockUnlock(fStripeLock);
            }
            if (__atomic_load_n(&fStripeDirty, __ATOMIC_ACQUIRE)) {
                if (fRowDirtyX0 && fRowDirtyX1) {
                    for (uint32_t y = 0; y < fRenderHeight; y++) {
                        uint32_t x0 = fRowDirtyX0[y], x1 = fRowDirtyX1[y];
                        if (x0 < x1)
                            writeScaledRowBuf(y, x0, x1, fWorkerRowBuf[0]);
                    }
                }
                blitSwCursorLocked();
            }
            if (!fScaledCopies++)
                IOLog("XnuDisplay: fast-shadow scaling %llux%llu -> %ux%u -> %lux%lu (%u stripes)\n",
                      width, height, fRenderWidth, fRenderHeight, fVideo.v_width, fVideo.v_height, workers + 1u);
        } else {
            for (uint64_t y = 0; y < copyHeight; y++)
                memcpy(fScanout + y * fVideo.v_rowBytes, bytes + base + y * rowBytes, copyWidth * 4);
        }
        lap(fWriteNs);
    } else {
        for (uint64_t y = 0; y < copyHeight; y++) {
            uint8_t *line = fScanout + y * fVideo.v_rowBytes;
            const uint8_t *source = bytes + base + y * rowBytes;
            if (format == kFormatB3A8) {   // blue in the low bits, as BGR10A2
                memcpy(fLine, source, copyWidth * 4);
                lap(fReadNs);
                for (uint64_t x = 0; x < copyWidth; x++) {
                    uint32_t bgr = fLine[x];
                    fLine[x] = 0xff000000u | kXr10ToByte.bytes[bgr >> 20 & 1023] << 16 | kXr10ToByte.bytes[bgr >> 10 & 1023] << 8 | kXr10ToByte.bytes[bgr & 1023];
                    if (sample) {
                        lit += (fLine[x] & 0xffffff) != 0;
                        raw += bgr != 0;
                        if (y == copyHeight / 2 && x == copyWidth / 2)
                            center = bgr;
                    }
                }
                lap(fConvertNs);
                memcpy(line, fLine, copyWidth * 4);
                lap(fWriteNs);
                continue;
            }
            memcpy(fRow, source, copyWidth * 8);
            lap(fReadNs);
            const uint64_t *pixels = reinterpret_cast<const uint64_t *>(fRow);
            for (uint64_t x = 0; x < copyWidth; x++) {
                uint64_t rgba = pixels[x];
                fLine[x] = 0xff000000u | fHalfToByte[rgba >> 2 & 0x3fff] << 16 | fHalfToByte[rgba >> 18 & 0x3fff] << 8 |
                           fHalfToByte[rgba >> 34 & 0x3fff];
                if (sample) {
                    lit += (fLine[x] & 0xffffff) != 0;
                    raw += rgba != 0;
                    if (y == copyHeight / 2 && x == copyWidth / 2)
                        center = rgba;
                }
            }
            lap(fConvertNs);
            memcpy(line, fLine, copyWidth * 4);
            lap(fWriteNs);
        }
    }
    if (fScanoutLock)
        IOLockUnlock(fScanoutLock);
    fLastCopiedSeed = ioSurfaceUnlockSeed(surface);
    memory->complete();
    {
        struct linux64_fb_update upd = {};
        upd.op = LINUX64_FB_FRAME;
        upd.refresh_hz = fRefreshHz;
        linux64_fb_update(&upd);
    }
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    if (refresh)
        return true;
    fLastLit = lit;
    fLastCenter = center;
    if (format != kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
        IOLog("XnuDisplay: frame %llu: %llu pixels lit, %llu nonzero, centre %#llx\n", fFrames, lit, raw, center);
    return true;
}

static bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

static bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

static bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

static OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

// AppleParavirtDisplay::createDisplayAttributes, with the display of the boot framebuffer: publishes the boot refresh rate first
// followed by standard high-refresh rates (120, 110, 90, 60 Hz) so macOS runs at the host panel's native refresh rate and lets
// the user switch refresh rates in System Settings -> Displays.
bool XnuDisplay::createDisplayAttributes()
{
    uint32_t width = fPanelWidth ? fPanelWidth : (fRenderWidth ? fRenderWidth : static_cast<uint32_t>(fVideo.v_width));
    uint32_t height = fPanelHeight ? fPanelHeight : (fRenderHeight ? fRenderHeight : static_cast<uint32_t>(fVideo.v_height));
    const uint32_t maxHz = fHostMaxHz ? fHostMaxHz : fRefreshHz;
    if (fPanel) {
        fTimingCount = fExternalTimings.count ? fExternalTimings.count : 1u;
        for (uint32_t index = 0; index < fTimingCount; ++index)
            fTimingHz[index] = fExternalTimings.count ? fExternalTimings.hz(index) : fRefreshHz;
    } else {
        fTimingCount = x1e_dpu::x1eBuildPanelTimings(fRefreshHz, fDpu90HzMode, fGpu.ready(), maxHz, fTimingHz, kMaxTimings);
    }
    if (fTimingCount > 1u) {
        IOLog("[x1e-g5-2] TimingElements (%u modes, 90hz_mode=%u): %u/%u Hz\n",
              fTimingCount, fDpu90HzMode, fTimingHz[0], fTimingHz[1]);
    } else {
        IOLog("[x1e-g5-2] TimingElements (1 mode, 90hz_mode=%u): %u Hz\n",
              fDpu90HzMode, fTimingCount > 0u ? fTimingHz[0] : 0u);
    }
    const x1e_typec_dp::ExternalIdentity *sink = fPanel && fExternalId.mfg[0] ? &fExternalId : nullptr;
    const bool sinkColors = sink && sink->red[0] && sink->green[1] && sink->blue[0] && sink->blue[1] && sink->white[1];
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3), *whitePoint = sinkColors ?
        point(sink->white[0], sink->white[1]) : point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(fTimingCount), *timingColors = OSArray::withCapacity(1);
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    const uint32_t hTotal = width + 160, vTotal = height + 23;
    // Keep serial & IOMFBUUID tied to the physical render framebuffer size (2944x1840) so WindowServer digitizer
    // displayUUID binding remains invariant across x1e-notch-mode 0/1/2.
    const uint32_t serialW = fRenderWidth ? fRenderWidth : static_cast<uint32_t>(fVideo.v_width);
    const uint32_t serialH = fRenderHeight ? fRenderHeight : static_cast<uint32_t>(fVideo.v_height);
    const uint32_t displaySerial = sink ? sink->serial : fPanel ? 0x01010125u :
        ((serialW == 1280 && serialH == 800) ? 0 : (serialW << 16 | serialH));
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !colors ||
            !timings || !timingColors || !color || !fTimingCount)
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        bool timingsOk = true;
        for (unsigned i = 0; i < fTimingCount; i++) {
            uint32_t hz = fTimingHz[i];
            const auto *mode = fPanel && fExternalTimings.count ? &fExternalTimings.modes[i] : nullptr;
            uint8_t timingData[80] = {};
            at<uint32_t>(timingData, 4) = mode ? mode->htotal : hTotal;
            at<uint32_t>(timingData, 8) = width;
            at<uint32_t>(timingData, 12) = mode ? mode->hsyncEnd - mode->hsyncStart : 32u;
            at<uint32_t>(timingData, 16) = mode ? mode->htotal - mode->hsyncEnd : 80u;
            at<uint32_t>(timingData, 20) = mode ? mode->hsyncStart - mode->hdisplay : 48u;
            at<uint32_t>(timingData, 28) = !mode || !mode->hNeg;
            at<uint32_t>(timingData, 36) = mode ? mode->vtotal : fPanel ? 1645u : vTotal;
            at<uint32_t>(timingData, 40) = height;
            at<uint32_t>(timingData, 44) = mode ? mode->vsyncEnd - mode->vsyncStart : fPanel ? 5u : 6u;
            at<uint32_t>(timingData, 48) = mode ? mode->vtotal - mode->vsyncEnd : fPanel ? 36u : 14u;
            at<uint32_t>(timingData, 52) = mode ? mode->vsyncStart - mode->vdisplay : fPanel ? 4u : 3u;
            at<uint32_t>(timingData, 56) = hz << 16;
            at<uint32_t>(timingData, 60) = mode && !mode->vNeg;
            at<uint32_t>(timingData, 68) = mode ? mode->pclkKhz * 1000u : fPanel ? 644290000u : hTotal * vTotal * hz;
            OSObject *timing = ioavTimingWithData(timingData, 2, 4);
            if (!timing) { timingsOk = false; break; }
            at<uint64_t>(timing, kElementID) = kTimingID + i;
            at<uint32_t>(timing, kElementScore) = 2000 - i * 100;
            ioavTimingSetColorElements(timing, timingColors);
            if (!timings->setObject(timing)) timingsOk = false;
            timing->release();
            if (!timingsOk) break;
        }
        if (!timingsOk)
            break;
        if (!(appendString(product, "ManufacturerID", sink ? sink->mfg : fPanel ? "CYS" : "APP") &&
              appendNumber(product, "ProductID", sink ? sink->product : fPanel ? 0xbc5a : 0xa068) &&
              appendNumber(product, "SerialNumber", displaySerial) &&
              appendString(product, "ProductName", sink ? sink->name : fPanel ? "TYPEC" : "Built-in PROLED XDR Display") &&
              appendNumber(product, "WeekOfManufacture", sink ? sink->week : fPanel ? 5 : 42) &&
              appendNumber(product, "YearOfManufacture", sink ? sink->year : fPanel ? 2023 : 2026)))
            break;
        // Native Samsung OLED SDC ATNA45DC02-0 hardware EDID chromaticity (100% DCI-P3 / 10-bit):
        // Measured from /sys/class/drm/card0-eDP-1/edid:
        //   R=(0.6836, 0.3164), G=(0.2402, 0.7139), B=(0.1396, 0.0439), W=(0.3125, 0.3291), gamma=2.20
        if (!(appendDictionary(chromaticity, "Red", sinkColors ? point(sink->red[0], sink->red[1]) : point(44800, 20736)) &&
              appendDictionary(chromaticity, "Green", sinkColors ? point(sink->green[0], sink->green[1]) : point(15744, 46784)) &&
              appendDictionary(chromaticity, "Blue", sinkColors ? point(sink->blue[0], sink->blue[1]) : point(9152, 2880))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))   // 2.2
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", sink ? (sink->widthMm + 5) / 10 : fPanel ? 34u : (kWidthMM + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", sink ? (sink->heightMm + 5) / 10 : fPanel ? 22u : (kHeightMM + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", width) && appendNumber(attributes, "NativeFormatVerticalPixels", height) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(width) << 16) / height)))
            break;
        if (!(appendString(transport, "Upstream", fPanel ? "DisplayPort" : "Other") &&
              appendString(transport, "Downstream", fPanel ? "DisplayPort" : "Other")))
            break;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", sink ? (fExternalFast ? width : x1e_typec_dp::kExternalMaxSrcWidth) : 8192) && appendNumber(sourceLimits, "MaxSrcRectTotal", 0) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", 4) && appendNumber(scalingLimits, "RGBLayer_MaxScale", 4)))
            break;
        {
            char uuid[40];
            snprintf(uuid, sizeof(uuid), "44726F69-6456-4D00-0000-%012x", displaySerial ? displaySerial : 1u);
            setProperty("IOMFBUUID", uuid);
        }
        if (OSDictionary *prefs = OSDictionary::withCapacity(0)) {   // paravirtualized for WindowServer (see the class registration)
            setProperty("ParavirtDisplayPrefs", prefs);
            prefs->release();
        }
        uint32_t blEn = 0;
        PE_parse_boot_argn("x1e-backlight", &blEn, sizeof(blEn));
        fBacklightEnabled = !fPanel && (blEn != 0);
        setProperty("external", fBacklightEnabled ? false : true);
        IOLog("XnuDisplay: display external=%d (x1e-backlight=%u)\n", fBacklightEnabled ? 0 : 1, blEn);
        uint32_t pccEn = 0;
        PE_parse_boot_argn("x1e-dpu-pcc", &pccEn, sizeof(pccEn));
        if (fPanel) pccEn = 0;
        fPccMode = pccEn;
        fPccEnabled = (pccEn != 0);
        IOLog("XnuDisplay: DPU PCC mode=%u (1=gamma2.2, 2=raw, x1e-dpu-pcc)\n", pccEn);
        uint32_t dpu10En = 0;
        PE_parse_boot_argn("x1e-dpu-10bit", &dpu10En, sizeof(dpu10En));
        fDpu10BitEnabled = !fPanel && (dpu10En != 0);
        if (fDpu10BitEnabled) {
            if (OSObject *color10 = ioavColorWithCapabilities(2, 10, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr)) {
                at<uint64_t>(color10, kElementID) = kColorID + 1u;
                at<uint32_t>(color10, kElementScore) = kColorID + 10u;
                colors->setObject(color10);
                timingColors->setObject(color10);
                color10->release();
            }
        }
        IOLog("XnuDisplay: DPU 10-bit/XR10/FP16 scanout=%u (x1e-dpu-10bit)\n", dpu10En);
        uint32_t iomfbHwScale = 1u;
        PE_parse_boot_argn("x1e-iomfb-hwscale", &iomfbHwScale, sizeof(iomfbHwScale));
        if (iomfbHwScale == 2u) {
            // Mode 2: advertise 1:1 hardware scaling so SkyLight enumerates full HiDPI scale-resolutions
            // while WindowServer composites/scales via Metal GPU into native 2944x1840 zero-copy flip!
            scalingLimits->flushCollection();
            if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", 1) &&
                  appendNumber(scalingLimits, "RGBLayer_MaxScale", 1)))
                break;
        }
        IOLog("XnuDisplay: IOMFBScalingLimits mode=%u (x1e-iomfb-hwscale: 0=omit, 1=4x, 2=1x-gpu-scale)\n", iomfbHwScale);
        setProperty("primary", fPanel ? 1ULL : 0ULL, 32);
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
            setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
            setProperty("IOMFBMaxSrcPixels", sourceLimits) &&
            (iomfbHwScale ? setProperty("IOMFBScalingLimits", scalingLimits) : true);
        // x1e-fb-bgra=1: tell CoreAnimation this display does no ICC colour management in hardware (true for the GOP / DPU path).
        // QuartzCore 26B131's IOMFBDisplay::framebuffer_pixel_format() picks the 10-bit 'b3a8' framebuffer only when
        // supports_icc_color_management() and universal buffer compression (MobileGestalt IOSurfaceFormatDictionary) are both
        // true; without the property it is taken as supported (Apple's AppleCLCD2 publishes Yes). With No it falls back to 8-bit
        // BGRA, which the DPU can scan out (docs/handbook/08-gpu-display.md G1/G4).
        uint32_t fbBgra = 0;
        if (done && PE_parse_boot_argn("x1e-fb-bgra", &fbBgra, sizeof(fbBgra)) && fbBgra) {
            setProperty("IOMFBSupportsICC", kOSBooleanFalse);
            IOLog("XnuDisplay: IOMFBSupportsICC = No (x1e-fb-bgra=1)\n");
        }
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    if (!done || set_digital_out_mode(kColorID, kTimingID) != kIOReturnSuccess) {
        IOLog("XnuDisplay: createDisplayAttributes failed\n");
        return false;
    }
    const bool refreshPub = iomfbSetDisplayRefreshProperties(this);
    IOLog("XnuDisplay: IOMFBDisplayRefresh %s for %u Hz\n", refreshPub ? "published" : "not published", fRefreshHz);
    return true;
}

IOReturn XnuDisplay::get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *attributes, bool) const
{
    static bool logged = false;
    if (!logged) {
        logged = true;
        IOLog("XnuDisplay: get_timing_attributes_gated() called\n");
    }
    uint64_t *words = reinterpret_cast<uint64_t *>(attributes);
    if (!words || fRefreshHz < 30 || fRefreshHz > 240)
        return 0;
    const uint64_t fixed = (uint64_t(1) << 32) / fRefreshHz;
    uint64_t abs = 0;
    nanoseconds_to_absolutetime(1000000000ULL / fRefreshHz, &abs);
    words[0] = fixed;   // min fixed (32.32 s)
    words[1] = abs;     // min mach absolute time
    words[2] = fixed;   // max fixed (32.32 s)
    words[3] = abs;     // max mach absolute time
    words[4] = 0;       // step fixed
    words[5] = 0;       // step mach absolute time
    return 1;
}

// The mode of a color and a timing element (the IDs published above); AppleParavirtDisplay's block takes the timing's active size.
IOReturn XnuDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    const bool validColor = (colorID == kColorID) || (fDpu10BitEnabled && colorID == kColorID + 1u);
    if (!validColor || timingID < kTimingID || timingID >= kTimingID + fTimingCount)
        return kIOReturnBadArgument;
    uint32_t hz = fTimingHz[timingID - kTimingID];
    if (fPanel) {
        if (__atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE) & x1e_typec_dp::kRetiming) return kIOReturnNotReady;
        if (hz != fRefreshHz) {
            const IOReturn result = switchExternalRate(hz);
            if (result != kIOReturnSuccess) return result;
        }
    } else if (fDpuVsyncActive && fDpuMdp && fDpu90HzMode >= 1u && (hz == 60u || hz == 90u)) {
        const int curState = dpu90HzState();
        if (hz == 90u && curState == -1) {
            IOLog("[x1e-g5-6] set_digital_out_mode(90 Hz) ignored: locked at 60 Hz after auto-revert\n");
            return kIOReturnSuccess;
        }
        const bool needSwitch = (hz == 90u && curState != 2) || (hz == 60u && curState == 2);
        if (needSwitch) {
            IOLog("[x1e-g5-6] set_digital_out_mode(%u Hz, timing %u) triggering hardware switch\n", hz, timingID);
            triggerDpu90HzSwitch(hz == 90u);
        } else if (hz != fRefreshHz) {
            fRefreshHz = hz;
            fVBLDue = 0;
            fLastVSyncStamp = 0;
            flushSwapInfoRing_gated();
            if (fVBL) {
                fVBL->cancelTimeout();
                scheduleNextVBL();
            }
            iomfbSetDisplayRefreshProperties(this);
        }
    } else if (hz != fRefreshHz) {
        fRefreshHz = hz;
        fVBLDue = 0;
        fLastVSyncStamp = 0;
        flushSwapInfoRing_gated();
        if (fVBL) {
            fVBL->cancelTimeout();
            scheduleNextVBL();
        }
        iomfbSetDisplayRefreshProperties(this);
        IOLog("XnuDisplay: refresh rate switched to %u Hz (timing %u)\n", fRefreshHz, timingID);
    }
    const uint32_t dispW = fPanelWidth ? fPanelWidth : (fRenderWidth ? fRenderWidth : static_cast<uint32_t>(fVideo.v_width));
    const uint32_t dispH = fPanelHeight ? fPanelHeight : (fRenderHeight ? fRenderHeight : static_cast<uint32_t>(fVideo.v_height));
    at<uint32_t>(this, kDisplayWidth) = dispW;
    at<uint32_t>(this, kDisplayHeight) = dispH;
    setProperty("DisplayWidth", static_cast<uint64_t>(dispW), 32);
    setProperty("DisplayHeight", static_cast<uint64_t>(dispH), 32);
    setProperty("DPTimingModeId", timingID, 32);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay: dots per inch from the physical width (IOMobileFramebufferLegacy's reads "dot-pitch" of the AppleARMIODevice).
IOReturn XnuDisplay::get_dot_pitch(unsigned int *pitch)
{
    const uint32_t dispW = fPanelWidth ? fPanelWidth : (fRenderWidth ? fRenderWidth : static_cast<uint32_t>(fVideo.v_width));
    *pitch = static_cast<unsigned int>(dispW * 25.46 / (fPanel ? (fExternalId.mfg[0] && fExternalId.widthMm ? fExternalId.widthMm : 344u) : kWidthMM) + 0.5);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's hooks with nothing to do on a CPU-copied scanout: the swap and its layers need no mapping, there is no
// gamma or color hardware (the family's defaults are unsupported, AppleParavirtDisplay accepts them).
IOReturn XnuDisplay::verify_swap(IOMFBSwapIORequest *)   // AppleParavirtDisplay returns 1 (IOMobileFramebufferLegacy: 0)
{
    if (!fSubmitted++)
        IOLog("XnuDisplay: first swap submitted\n");
    return 1;
}
IOReturn XnuDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn XnuDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn XnuDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn XnuDisplay::set_display_device(unsigned int dev)
{
    static bool logged = false;
    if (!logged) {
        logged = true;
        IOLog("XnuDisplay: set_display_device(%u) called\n", dev);
    }
    return kIOReturnSuccess;
}
IOReturn XnuDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}
IOReturn XnuDisplay::set_gamma_table(IOMFBGammaTable *) {return kIOReturnSuccess;}
IOReturn XnuDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn XnuDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
void XnuDisplay::applyPccLocked(bool enable)
{
    if (!fDpuMdp) return;
    uint32_t rb0 = 0;
    bool ok = x1e_pcc::programBothHalves(fDpuMdp, fPccMat, enable, &rb0, fDpuVigIsXr10);
    fPccActive = enable && ok;
    char buf[160];
    snprintf(buf, sizeof(buf), "en=%d mode=%u ok=%d lin=%05x/%05x/%05x diag=%05x/%05x/%05x rb0=%05x",
             enable ? 1 : 0, fPccMode, ok ? 1 : 0,
             fPccLinDiag[0], fPccLinDiag[1], fPccLinDiag[2],
             fPccMat[0][0], fPccMat[1][1], fPccMat[2][2], rb0);
    setProperty("X1EDpuPcc", buf);
    static uint32_t pccLogs = 0;
    if (!ok || pccLogs < 12) {
        pccLogs++;
        IOLog("XnuDisplay: DPU PCC %s\n", buf);
    }
}

IOReturn XnuDisplay::get_matrix(unsigned int loc, unsigned long long (*mat)[3][3]) const
{
    (void)loc;
    if (!mat) return kIOReturnBadArgument;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            (*mat)[r][c] = fStoredMatrix[r][c];
    return kIOReturnSuccess;
}

IOReturn XnuDisplay::set_matrix(unsigned int loc, unsigned long long const (*mat)[3][3])
{
    if (!mat) return kIOReturnBadArgument;
    static uint32_t matLogs = 0;
    uint64_t d0 = (*mat)[0][0], d1 = (*mat)[1][1], d2 = (*mat)[2][2];
    if (matLogs < 12) {
        matLogs++;
        IOLog("XnuDisplay: set_matrix loc=%u diag=0x%llx 0x%llx 0x%llx pccMode=%u\n",
              loc, (unsigned long long)d0, (unsigned long long)d1, (unsigned long long)d2,
              fPccMode);
    }
    if (loc != 9u)
        return kIOReturnSuccess;

    uint64_t raw[3][3];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
            fStoredMatrix[r][c] = (*mat)[r][c];
            raw[r][c] = (*mat)[r][c];
        }

    if (!fPccEnabled || !fDpuMdp)
        return kIOReturnSuccess;

    // Detect Q32.32 (unit ~ 0x1_0000_0000) vs Q16.16 (unit ~ 0x1_0000)
    bool isQ32 = (d0 >= 0x1000000ULL || d1 >= 0x1000000ULL || d2 >= 0x1000000ULL);
    bool gammaComp = (fPccMode == 1u);
    bool isIdentity = x1e_pcc::linearToGamma22Pcc(raw, isQ32, gammaComp, fPccMat, fPccLinDiag);
    applyPccLocked(!isIdentity);
    return kIOReturnSuccess;
}

IOReturn XnuDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *mat, IOMFBColorMatrixFunction fn, unsigned int flags)
{
    static uint32_t cmLogs = 0;
    if (cmLogs < 12) {
        cmLogs++;
        const uint32_t *w = reinterpret_cast<const uint32_t *>(mat);
        if (w) {
            IOLog("XnuDisplay: swap_set_color_matrix fn=%u flags=0x%x w[0..5]=%08x %08x %08x %08x %08x %08x\n",
                  (unsigned)fn, flags, w[0], w[1], w[2], w[3], w[4], w[5]);
        } else {
            IOLog("XnuDisplay: swap_set_color_matrix fn=%u flags=0x%x mat=null\n", (unsigned)fn, flags);
        }
    }
    return kIOReturnSuccess;
}

// The slots IOMobileFramebufferLegacy leaves pure, as AppleParavirtDisplay implements them.
IOReturn XnuDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    at<uint32_t>(request, 120) = mask;
    return kIOReturnSuccess;
}
IOReturn XnuDisplay::supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) {return kIOReturnUnsupported;}
IOReturn XnuDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn XnuDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn XnuDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) {return kIOReturnSuccess;}

// AppleParavirtDisplay::notify_swap_done_gated: the family calls it as the current swap completes; the swap info goes to the
// clients (swap_info_notify_dispatch_gated, which calls do_swap_info_notify_gated per request) unless notifications are held.
IOReturn XnuDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    if (!swap || at<uint32_t>(swap, kSwapDropReasons))
        return kIOReturnUnsupported;
    uint64_t ts = fSwapDoneTime;
    if (!ts)
        ts = mach_absolute_time();
    if (swapID && gX1ERelbufInfo) {
        (void)iomfbRelbufInfoDispatch(this, swapID, ts, ts);
        fRelbufSent++;
    }
    const unsigned nextWrite = (fSwapInfoWrite + 1) % kSwapInfoRing;
    if (at<uint16_t>(this, kSwapInfoHeld)) {
        if (nextWrite != fSwapInfoRead) {
            fSwapInfo[fSwapInfoWrite] = {swapID, {ts, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
            fSwapInfoWrite = nextWrite;
        }
        return kIOReturnSuccess;
    }
    if (fCurrentSwapIsMain && fDisplayOn) {
        const uint32_t hz = (fRefreshHz >= 30 && fRefreshHz <= 240) ? fRefreshHz : 90;
        uint64_t period = fPeriodEst.measured;
        if (!period)
            nanoseconds_to_absolutetime((1000000000ULL + hz / 2) / hz, &period);
        const uint64_t now = mach_absolute_time();
        const uint64_t nowCont = mach_continuous_time();
        // If this desktop frame arrived significantly before the next VBL grid tick (or an earlier frame is still
        // queued for VBL), hold its SwapInfo notification in the ring so vblFired dispatches it right on the VBL edge.
        // If it arrived on time or slightly late (>= 7/8 period since last VSync), dispatch immediately with zero lag!
        const bool ringHasPending = !fLatchCompleting && (fSwapInfoRead != fSwapInfoWrite);
        const bool arrivedEarly = !fLatchCompleting && fVBLHold && period && fLastVSyncStamp && now > fLastVSyncStamp &&
                                  (now - fLastVSyncStamp) + (period >> 3) < period;
        if ((ringHasPending || arrivedEarly) && nextWrite != fSwapInfoRead) {
            fSwapInfo[fSwapInfoWrite] = {swapID, {ts, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 1}};
            fSwapInfoWrite = nextWrite;
            return kIOReturnSuccess;
        }
        flushSwapInfoRing_gated();
        if (fLatchCompleting)   // R2: the frame went on screen at this vsync
            fLastVSyncStamp = ts;
        else if (period && fLastVSyncStamp && now >= fLastVSyncStamp && now - fLastVSyncStamp < 2 * period)
            fLastVSyncStamp += period;
        else
            fLastVSyncStamp = now;
        const uint64_t contStamp = x1e_display_pacing::absToContinuous(fLastVSyncStamp, now, nowCont);
        SwapInfo info = {swapID, {contStamp, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
        iomfbSwapInfoDispatch(this, &info);
        return kIOReturnSuccess;
    }
    // Cursor/auxiliary swap: preserve ordering if main frames are queued in the ring, otherwise dispatch immediately.
    if (fSwapInfoRead != fSwapInfoWrite && nextWrite != fSwapInfoRead) {
        fSwapInfo[fSwapInfoWrite] = {swapID, {ts, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
        fSwapInfoWrite = nextWrite;
        return kIOReturnSuccess;
    }
    flushSwapInfoRing_gated();
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t contTs = x1e_display_pacing::absToContinuous(ts, nowAbs, mach_continuous_time());
    SwapInfo info = {swapID, {contTs, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
    iomfbSwapInfoDispatch(this, &info);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay::do_swap_info_notify_gated: the request's async result is the mask, the swap ID and the words it asks for.
IOReturn XnuDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    uint32_t mask = at<uint32_t>(request, kNotifyMask);
    io_user_reference_t args[12] = {mask, info->swapID};
    unsigned count = 2;
    for (unsigned word = 0; word < 5; word++) {
        if (!(mask >> word & 1))
            continue;
        uint64_t value = word == 1 ? info->words[0] - at<uint64_t>(request, kNotifyLastTime) : info->words[word];
        unsigned need = mask >> 31 ? 2 : 1;
        if (count + need > 12) {
            IOLog("IOMFB Packer put: ran out of space\n");
            continue;
        }
        if (need == 2) {
            args[count++] = static_cast<uint32_t>(value);
            args[count++] = value >> 32;
        } else {
            args[count++] = value;
        }
    }
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    return userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess, args, count,
                                     kIOUserNotifyOptionCanDrop);
}
IOReturn XnuDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool XnuDisplay::are_timings_enabled() const {return false;}

// Module start/stop for the collection's kext entry (as DroidVM's NativeKextGlue.cpp); the driver starts through IOKit matching.
#include <mach/kmod.h>
extern "C" {
kern_return_t x1e_gop_display_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_gop_display_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
