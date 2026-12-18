// SPDX-License-Identifier: APSL-2.0
// Bare-metal X1E80100 adaptation of xnulinux's XnuCpuMetal (APSL-2.0).
// XnuCpuMetal: Metal device registry entry for Mesa lavapipe CPU Metal (/Library/GPUBundles/XnuCpuMetal.bundle).
// Metal.framework finds GPUs by watching IOServiceMatching("IOAccelerator") and loads the plugin bundle named by the service's
// MetalPluginName from /Library/GPUBundles, taking MetalPluginClassName (an IOGPUMetalDevice subclass) as the device class.
// XnuCpuMetalDevice runs its work in the calling process (Metal -> metal2vulkan -> Mesa lavapipe on the CPU), so the service
// is only a registry entry: no user client, no hardware. It matches IOResources, so no device tree node is needed.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

// IOGraphicsFamily's abstract accelerator class; kc-build fills the subclass's vtable from it (the JSON's "vtable").
class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};

class XnuCpuMetalAccelerator : public IOAccelerator {
	OSDeclareDefaultStructors(XnuCpuMetalAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **handler) override;
private:
	static void perfTimerFired(OSObject *owner, IOTimerEventSource *sender);
	void updatePerfStats();
	IOWorkLoop *fPerfWL = nullptr;
	IOTimerEventSource *fPerfTimer = nullptr;
	IOService *fAdrenoSvc = nullptr;
	uint64_t fLastPerfAbs = 0;
	uint64_t fLastBusyNs = 0;
	uint32_t fLastUtilPct = 0xFFFFFFFFu;
	uint64_t fLastAllocBytes = 0xFFFFFFFFFFFFFFFFULL;
};

class X1EAcceleratorChild : public IOService {
	OSDeclareDefaultStructors(X1EAcceleratorChild)
};

class IOMobileFramebufferShim : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebufferShim)
};

OSDefineMetaClassAndStructors(X1EAcceleratorChild, IOService)
OSDefineMetaClassAndStructors(IOMobileFramebufferShim, IOService)
OSDefineMetaClassAndStructors(XnuCpuMetalAccelerator, IOAccelerator)

static void publishPerfStats(IOService *svc, uint32_t utilPct, uint64_t allocBytes)
{
	OSDictionary *d = OSDictionary::withCapacity(6);
	if (!d) return;
	auto put = [&](const char *k, uint64_t v, unsigned bits) {
		if (OSNumber *n = OSNumber::withNumber(v, bits)) {
			d->setObject(k, n);
			n->release();
		}
	};
	if (utilPct <= 100u) put("Device Utilization %", utilPct, 32);
	put("In use system memory", allocBytes, 64);
	put("In use system memory (driver)", 0, 64);
	put("Alloc system memory", allocBytes, 64);
	svc->setProperty("PerformanceStatistics", d);
	d->release();
}

bool XnuCpuMetalAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	// System Information (SPDisplaysReporter) discovers Apple Silicon GPUs via IOServiceNameMatching("sgx") and
	// requires an "AAPL,phandle" OSData property plus "model" and "gpu-core-count" on that service. Naming this
	// IOAccelerator "sgx" satisfies SPDisplaysReporter and aligns MTLDevice.registryID directly with the GPU node
	// so Metal family support and online CGS displays are populated under Graphics/Displays.
	setName("sgx");
	uint32_t phandle = 0x58475055u; // 'XGPU'
	setProperty("AAPL,phandle", &phandle, sizeof(phandle));
	static char kDeviceTypeSgx[] = "sgx";
	setProperty("device_type", kDeviceTypeSgx, sizeof(kDeviceTypeSgx));
	uint32_t useNativeMetal = 0;
	PE_parse_boot_argn("x1e-native-metal", &useNativeMetal, sizeof(useNativeMetal));
	if (useNativeMetal) {
		setProperty("MetalPluginName", "NativeAdrenoMetalV2");
		setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
	} else {
		setProperty("MetalPluginName", "XnuCpuMetal");
		setProperty("MetalPluginClassName", "XnuCpuMetalDevice");
	}

	const char *modelStr = "Apple M5 Pro GPU (Adreno X1-85)";
	char modelBuf[96] = {};
	uint32_t gpuCores = 12;
	if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
		if (OSData *md = OSDynamicCast(OSData, chosen->getProperty("gpu-model"))) {
			size_t len = md->getLength();
			if (len > 0 && len < sizeof(modelBuf)) {
				memcpy(modelBuf, md->getBytesNoCopy(), len);
				modelBuf[len] = '\0';
				if (modelBuf[0]) modelStr = modelBuf;
			}
		}
		if (OSData *cd = OSDynamicCast(OSData, chosen->getProperty("gpu-core-count"))) {
			if (cd->getLength() >= sizeof(uint32_t)) {
				uint32_t v = 0;
				memcpy(&v, cd->getBytesNoCopy(), sizeof(v));
				if (v > 0 && v <= 256) gpuCores = v;
			}
		}
		chosen->release();
	}
	// No "Removable" / "SafeEjectRequested": Metal (-[MTLIOAccelService initWithAcceleratorPort:deviceClass:]) skips
	// a service on which either is present at all, whatever the value.
	setProperty("model", modelStr);
	setProperty("gpu-core-count", gpuCores, 32);
	// The GPU bridge's user client (kexts/XnuDrm) hangs off this service: the sandbox's system-graphics rules let
	// processes that draw open user clients of an IOAccelerator ((iokit-connection "IOAccelerator")), whatever their class.
	setProperty("IOUserClientClass", "AGXDeviceUserClient");
	setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
	setProperty("NativeSandboxGrantProcess", "*");
	setProperty("X1EUtilizationSource", "GMU XO busy ticks");
	publishPerfStats(this, 0xFFFFFFFFu, 0);
	registerService();
	// SPDisplaysReporter (macOS 27) checks IORegistryEntryGetChildEntry(sgx, "IOService") == 0
	// before accepting an "sgx" GPU node into System Information -> Graphics/Displays.
	// Attach a lightweight child IOService so SPDisplaysDataType populates GPU & Display info.
	if (X1EAcceleratorChild *child = OSTypeAlloc(X1EAcceleratorChild)) {
		if (child->init()) {
			child->setName("AGXAccelerator");
			child->setProperty("model", modelStr);
			if (child->attach(this)) {
				child->registerService();
			}
		}
		child->release();
	}
	if (IOMobileFramebufferShim *fbShim = OSTypeAlloc(IOMobileFramebufferShim)) {
		if (fbShim->init()) {
			fbShim->setName("IOMobileFramebufferShim");
			if (fbShim->attach(this)) {
				fbShim->registerService();
			}
		}
		fbShim->release();
	}
	IOLog("xnucpumetal: Metal accelerator (sgx, %u cores, %s) published on %s\n", gpuCores, modelStr, provider->getName());
	fPerfWL = IOWorkLoop::workLoop();
	if (fPerfWL) {
		fPerfTimer = IOTimerEventSource::timerEventSource(this, &XnuCpuMetalAccelerator::perfTimerFired);
		if (fPerfTimer && fPerfWL->addEventSource(fPerfTimer) == kIOReturnSuccess) {
			fPerfTimer->setTimeoutMS(500);
		}
	}
	return true;
}

void XnuCpuMetalAccelerator::stop(IOService *provider)
{
	if (fPerfTimer) {
		fPerfTimer->cancelTimeout();
		if (fPerfWL) fPerfWL->removeEventSource(fPerfTimer);
		OSSafeReleaseNULL(fPerfTimer);
	}
	OSSafeReleaseNULL(fPerfWL);
	OSSafeReleaseNULL(fAdrenoSvc);
	IOService::stop(provider);
}

IOReturn XnuCpuMetalAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                               OSDictionary *properties, IOUserClient **handler)
{
	// Forward UniXNU NativeMetal 0x4147 ('AG') tunnel opens directly to NativeAdrenoGpuPublished.
	if (type == 0x4147u) {
		if (!fAdrenoSvc) {
			if (OSDictionary *match = IOService::serviceMatching("NativeAdrenoGpuPublished")) {
				fAdrenoSvc = IOService::copyMatchingService(match);
				match->release();
			}
		}
		if (!fAdrenoSvc) return kIOReturnNotReady;
		return fAdrenoSvc->callPlatformFunction("X1EGpuNewUserClient", false,
		                                        reinterpret_cast<void *>(owningTask),
		                                        securityID,
		                                        reinterpret_cast<void *>(static_cast<uintptr_t>(type)),
		                                        handler);
	}
	return IOService::newUserClient(owningTask, securityID, type, properties, handler);
}

void XnuCpuMetalAccelerator::perfTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
	if (auto *self = OSDynamicCast(XnuCpuMetalAccelerator, owner)) {
		self->updatePerfStats();
		if (sender) sender->setTimeoutMS(500);
	}
}

void XnuCpuMetalAccelerator::updatePerfStats()
{
	if (!fAdrenoSvc) {
		if (OSDictionary *match = IOService::serviceMatching("NativeAdrenoGpuPublished")) {
			fAdrenoSvc = IOService::copyMatchingService(match);
			match->release();
		}
	}
	if (!fAdrenoSvc) return;

	uint64_t busyNs = 0, allocBytes = 0;
	bool valid = false;
	if (fAdrenoSvc->callPlatformFunction("X1EGpuReadPerfStats", false, &busyNs, &allocBytes, &valid, nullptr) != kIOReturnSuccess)
		return;

	const uint64_t now = mach_absolute_time();
	uint32_t utilPct = 0xFFFFFFFFu;
	if (valid && fLastPerfAbs && now > fLastPerfAbs && busyNs >= fLastBusyNs) {
		uint64_t dtNs = 0;
		absolutetime_to_nanoseconds(now - fLastPerfAbs, &dtNs);
		const uint64_t delta = busyNs - fLastBusyNs;
		if (dtNs)
			utilPct = delta >= dtNs ? 100u : static_cast<uint32_t>((delta * 100ULL + dtNs / 2ULL) / dtNs);
	}
	fLastPerfAbs = valid ? now : 0;
	fLastBusyNs = busyNs;
	if (utilPct != fLastUtilPct || allocBytes != fLastAllocBytes) {
		fLastUtilPct = utilPct;
		fLastAllocBytes = allocBytes;
		publishPerfStats(this, utilPct, allocBytes);
	}
}

extern "C" {
kern_return_t x1e_cpumetal_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_cpumetal_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
