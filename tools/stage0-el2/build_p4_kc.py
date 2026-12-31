#!/usr/bin/env python3
"""Builds the P4 minimal USB desktop kernel collection (macOS 27.3 / 26C60):
- Reuses build/xnu-v4 kernel (no 0038, no X1E_ANE_COMPAT, with EL2 monitor patches)
- P3 minimal Apple login-screen closure + USB xHCI, USB HID keyboard/mouse, and RTL8156 NCM ethernet stack
- 7 clean-room native kexts: P3's 6 + X1EUsbXhci (with CBAR-safe SMMU bank selection, readback verify, per-SID status & rollback)
- X1EGopDisplay compiled with -DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1 (no 10-frame auto-disarm; manual sysctl only)
- Hard build-time assertions: NO GPU, Wi-Fi, Bluetooth, Camera, USB4/TBT, ADSP, CDSP/NPU, Audio hardware, SCSI/MassStorage drivers.
- Output isolated to build/el2-p4/ (never touches build/el2-p3/ or build/el2-p3-passed/).
"""
import importlib.util
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess as sp
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
TREE = ROOT / "build/xnu-v4"
WORK = TREE / "build/xnu-x1e/26C60"
OUT = ROOT / "build/el2-p4"
DVM = pathlib.Path(os.environ.get("DVM_DIR", ROOT.parent / "xnulinux-dvm"))
APPLE = ROOT / "build/26C60/kc-26C60-vma2.bin"
APPLE_SHA = "96d4d0ca6f528aebf92d6ed4cd6c0abce454d044f85d0c89cb117187ff771c3c"
SDK_KERN_INC = DVM / "toolchains/sdks/MacOSX26.1.sdk/System/Library/Frameworks/Kernel.framework/Headers"
K8K9_TC = pathlib.Path(os.environ.get("K8K9_TC", str(ROOT / "build/k8k9-stage/kc-xnu-k8k9.macho.trustcache")))
USB_ABI_SRC = ROOT / "build/xnu-x1e/26C60/native-kexts/X1EUsbXhci/OriginalUsbXhciABI.h"
USB_ABI_JSON = ROOT / "refs/lenzhang_UniXNU-xiaomipad8pro/data/usb-xhci/abi-26C5035r-mac17j.json"

NVME_DEFINES = [
    "-DX1E_NVME_SAFE_FIRST=345077760ULL",
    "-DX1E_NVME_SAFE_LAST=1996314623ULL",
    "-DX1E_NVME_LOG_RING_LBA=1996312576ULL",
    '-DX1E_APFS_CONTAINER_UUID=""',
]

# P3 closure + minimal USB xHCI, HID keyboard/mouse, and RTL8156 NCM ethernet stack.
KEEP = [
    "com.apple.security.AppleImage4",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.sandbox",
    "com.apple.security.quarantine",
    "com.apple.AppleSystemPolicy",
    "com.apple.kec.pthread",
    "com.apple.filesystems.apfs",
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.AppleFSCompression.AppleFSCompressionTypeDataless",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.driver.AppleMultitouchDriver",
    "com.apple.driver.AppleTopCaseHIDEventDriver",
    "com.apple.iokit.IOSurface",
    "com.apple.iokit.IOGraphicsFamily",
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IOAVFamily",
    "com.apple.filesystems.lifs",
    "com.apple.filesystems.hfs.kext",
    "com.apple.driver.AppleVirtualPlatform",
    "com.apple.driver.AppleVPCredentialManager",
    "com.apple.driver.AppleVPKeyStore",
    "com.apple.driver.FairPlayIOKit",
    # Required by WindowServer / QuartzCore (TSDClockManager.shared -> clocksyncd -> built-in en0)
    "com.apple.iokit.IOTimeSyncFamily",
    "com.apple.plugin.IOgPTPPlugin",
    # USB host & hub
    "com.apple.driver.usb.AppleUSBCommon",
    "com.apple.iokit.IOUSBHostFamily",
    "com.apple.driver.usb.AppleUSBXHCI",
    "com.apple.driver.usb.AppleUSBHub",
    "com.apple.driver.usb.AppleUSBHostCompositeDevice",
    "com.apple.driver.usb.AppleUSBHostDeviceSupport",
    # USB keyboard & mouse
    "com.apple.driver.usb.IOUSBHostHIDDevice",
    "com.apple.driver.AppleHIDKeyboard",
    "com.apple.driver.AppleHIDMouse",
    "com.apple.driver.AppleUSBHIDMouse",
    # USB Ethernet (RTL8156 NCM + macOS USB ethernet host)
    "com.apple.iokit.IONetworkingFamily",
    "com.apple.driver.usb.networking",
    "com.apple.driver.usb.cdc",
    "com.apple.driver.usb.cdc.ncm",
    "com.apple.iokit.IOUserEthernet",
    "com.apple.macos.driver.AppleUSBEthernetHost",
    "com.apple.driver.AppleUSBHostMergeProperties",
]

ALLOWED_NATIVE = {
    "com.x1e.driver.SoftwareAES",
    "com.x1e.driver.EAN",
    "com.x1e.driver.NVMeBlock",
    "com.x1e.driver.GopDisplay",
    "com.x1e.driver.CpuMetal",
    "com.x1e.driver.I2CHID",
    "com.x1e.driver.Ethernet",
    "com.x1e.driver.UsbXhci",
}

# Pure Apple dependency-closure libraries (verified empty personalities in P3; no hardware drivers)
ALLOWED_APPLE_DEP_LIBS = {
    "com.apple.driver.AppleAudioClockLibs",
    "com.apple.iokit.IOAudio2Family",
    "com.apple.iokit.IOUSBDeviceFamily",
}

GOP_EXTRA_DEFINES = []

FORBIDDEN_MEMBER_SUBSTRINGS = (
    "Bluetooth", "Wifi", "WiFi", "Ath12k", "Adreno", "GPU",
    "Camera", "Cdsp", "CDSP", "NPU", "Adsp", "ADSP",
    "Usb4", "USB4", "Thunderbolt", "Tbt",
    "Audio", "SCSI", "MassStorage", "DiskImages",
    "X1EWifi", "X1EBluetooth", "X1EAudio", "X1ECamera", "X1EUsb4",
)


def sha256_file(p):
    import hashlib
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def make_compiler():
    recipe_path = WORK / "obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    record = json.JSONDecoder().raw_decode(recipe_path.read_text())[0]
    disp_inc = TREE / "tools/stage1-kc/native-display"
    aes_inc = TREE / "tools/stage1-kc/native-aes"

    def compile_obj(src_path, obj_path, extra_flags=(), is_c=False):
        cmd, args, idx = [], record["arguments"], 0
        while idx < len(args):
            val = args[idx]
            if val == record["file"]:
                if is_c:
                    cmd += ["-x", "c", "-std=gnu11"]
                cmd.append(str(src_path))
            elif val == "-o":
                cmd += ["-o", str(obj_path)]
                idx += 1
            elif val in ("-MF", "-MJ", "-MT", "-MQ"):
                idx += 1
            elif val == "-Xclang" and args[idx + 1].startswith("-W"):
                idx += 1
            elif is_c and (
                val.startswith("-std=")
                or val in ("-fapple-kext", "-fno-exceptions", "-fno-rtti", "-fcheck-new", "-fno-use-cxa-atexit", "-faligned-allocation")
                or val.startswith("-stdlib=")
            ):
                pass
            elif is_c and val == "-x":
                idx += 1
            elif val not in ("-MD", "-MMD", "-MP", "-g") and not val.startswith("-W"):
                cmd.append(val)
            idx += 1
        cmd += [
            "-I", str(aes_inc),
            "-I", str(disp_inc),
            "-isystem", str(SDK_KERN_INC),
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
            "-Wno-c99-designator", "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
            "-Wno-missing-designated-field-initializers", "-Wno-unused-but-set-global",
            "-Wno-unknown-warning-option",
            *extra_flags,
        ]
        env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers")
        res = sp.run(cmd, cwd=record["directory"], capture_output=True, text=True, env=env)
        if res.returncode != 0:
            sys.stderr.write(f"FAILED compiling {src_path}:\n" + res.stdout + res.stderr)
            sys.exit(res.returncode)
        print(f"  compiled {pathlib.Path(src_path).name} -> {obj_path}")

    return compile_obj


def check_p4_gop_obj(obj_path):
    nm_out = sp.check_output(["llvm-nm", "--demangle", str(obj_path)], text=True)
    for bad in ("x1e_hw_wdog", "x1eGwdtMapLocked", "x1eSetHardwareWatchdogLocked", "x1eHwWdogSysctl"):
        if bad in nm_out:
            sys.exit(f"P4-GOP VIOLATION: forbidden symbol '{bad}' in {obj_path}")
    strs = sp.check_output(["strings", str(obj_path)], text=True)
    for bad_s in ("x1e_hw_wdog", "[X1E-HW-WDOG]", "auto-disarming x1e_boot_wdog"):
        if bad_s in strs:
            sys.exit(f"P4-GOP VIOLATION: forbidden string '{bad_s}' in {obj_path}")
    if "x1e_boot_wdog" not in strs:
        sys.exit("P4-GOP VIOLATION: debug.x1e_boot_wdog sysctl missing!")
    print("P4-GOP asserts OK (no GWDT, no 10-frame auto-disarm, manual debug.x1e_boot_wdog present)")


def compile_natives(compile_obj):
    kdir = TREE / "tools/stage1-kc"
    nroot = OUT / "native"
    manifests = []

    def emit(name, bundle, objs, start, stop, libs, personalities, vtable=None, stands_in_for=None, patch_personalities=None):
        d = nroot / name
        d.mkdir(parents=True, exist_ok=True)
        oj = d / "objects.json"
        oj.write_text(json.dumps([str(o) for o in objs], indent=2) + "\n")
        m = {
            "name": name, "bundle": bundle, "version": "1.0.0",
            "objects": str(oj), "start": start, "stop": stop,
            "libraries": libs, "personalities": personalities,
        }
        if vtable is not None:
            m["vtable"] = vtable
        if stands_in_for is not None:
            m["stands_in_for"] = stands_in_for
        if patch_personalities is not None:
            m["patch_personalities"] = patch_personalities
        mp = d / f"{name}.json"
        mp.write_text(json.dumps(m, indent=2) + "\n")
        manifests.append(mp)

    # 1. X1ESoftwareAES
    d = nroot / "X1ESoftwareAES"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1ESoftwareAES.o"
    compile_obj(kdir / "native-aes/X1ESoftwareAES.cpp", o)
    emit("X1ESoftwareAES", "com.x1e.driver.SoftwareAES", [o], "_x1e_native_aes_start", "_x1e_native_aes_stop",
         {"com.apple.iokit.IOCryptoAcceleratorFamily": "1.0.0", "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0",
          "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"X1ESoftwareAES": {"CFBundleIdentifier": "com.x1e.driver.SoftwareAES", "IOClass": "X1ESoftwareAES", "IOProviderClass": "IOResources",
                             "IOResourceMatch": "IOBSD", "IOProbeScore": 1000, "IOMatchCategory": "X1ESoftwareAES"}},
         vtable={"class": "X1ESoftwareAES", "base": "IOAESAccelerator", "base_kext": "com.apple.iokit.IOCryptoAcceleratorFamily", "slots": 285, "ignore_slots": [16]})

    # 2. X1EEAN
    d = nroot / "X1EEAN"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1EEAN.o"
    compile_obj(kdir / "native-aes/X1EEAN.cpp", o)
    emit("X1EEAN", "com.x1e.driver.EAN", [o], "_x1e_ean_start", "_x1e_ean_stop",
         {"com.apple.iokit.AppleVirtIOStorage": "1.0.0", "com.apple.driver.AppleVirtualPlatform": "1.0.0", "com.apple.kpi.bsd": "18.0.0",
          "com.apple.kpi.iokit": "18.0.0", "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0",
          "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"X1E ReadOnly SysCfg": {"CFBundleIdentifier": "com.x1e.driver.EAN", "IOClass": "AppleDiagnosticDataAccessReadOnly",
                                  "IOProviderClass": "IOResources", "IOResourceMatch": "IOKit", "IOMatchCategory": "AppleDiagnosticDataAccessReadOnly"},
          "X1EEAN": {"CFBundleIdentifier": "com.x1e.driver.EAN", "IOClass": "X1EEAN", "IOProviderClass": "IOResources",
                     "IOResourceMatch": "IOKit", "IOMatchCategory": "X1EEAN"}})

    # 3. X1ENVMeBlock
    d = nroot / "X1ENVMeBlock"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1ENVMeBlock.o"
    compile_obj(kdir / "native-nvme/X1ENVMeBlock.cpp", o, extra_flags=NVME_DEFINES)
    emit("X1ENVMeBlock", "com.x1e.driver.NVMeBlock", [o], "_x1e_nvme_block_start", "_x1e_nvme_block_stop",
         {"com.apple.iokit.IOStorageFamily": "1.0.0", "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0",
          "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"X1ENVMeBlock": {"CFBundleIdentifier": "com.x1e.driver.NVMeBlock", "IOClass": "X1ENVMeBlock", "IOProviderClass": "IOResources",
                           "IOResourceMatch": "IOKit", "IOMatchCategory": "X1ENVMeBlock"}})

    # 4. X1EGopDisplay (-DX1E_V4_MINIMAL_GOP=1 -DX1E_V4_MANUAL_WDOG=1 -DX1E_IOMFB_26C60=1)
    d = nroot / "X1EGopDisplay"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1EGopDisplay.o"
    compile_obj(kdir / "native-display/X1EGopDisplay.cpp", o,
                extra_flags=["-DX1E_V4_MINIMAL_GOP=1", "-DX1E_V4_MANUAL_WDOG=1", "-DX1E_IOMFB_26C60=1", *GOP_EXTRA_DEFINES])
    check_p4_gop_obj(o)
    disp_objs = [o]
    for c_name in ("QcomGlink.c", "QcomMdt.c", "QcomQmp.c", "QcomRpmh.c", "QcomSmem.c", "QcomSmp2p.c", "QcomQrtr.c", "X1EAdspFw.c", "X1EFastRpcCore.c"):
        co = d / (pathlib.Path(c_name).stem + ".o")
        compile_obj(kdir / "native-display" / c_name, co, is_c=True)
        disp_objs.append(co)
    for c_name in ("X1EGpr.c", "X1EAudioReach.c"):
        co = d / (pathlib.Path(c_name).stem + ".o")
        compile_obj(kdir / "native-audio" / c_name, co, is_c=True)
        disp_objs.append(co)
    co = d / "X1EVpu33Hfi.o"
    compile_obj(kdir / "native-video/X1EVpu33Hfi.c", co, is_c=True)
    disp_objs.append(co)
    emit("X1EGopDisplay", "com.x1e.driver.GopDisplay", disp_objs, "_x1e_gop_display_start", "_x1e_gop_display_stop",
         {"com.apple.iokit.IOAVFamily": "1.0.0", "com.apple.iokit.IOHIDFamily": "2.0.0", "com.apple.iokit.IOMobileGraphicsFamily": "1.0.0",
          "com.apple.iokit.IOSurface": "1.0", "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0",
          "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"AppleParavirtGPU": {"CFBundleIdentifier": "com.x1e.driver.GopDisplay", "IOClass": "AppleParavirtGPU", "IOProviderClass": "IOPlatformDevice", "IONameMatch": "paravirtualizedgraphics,gpu"},
          "XnuDisplay": {"CFBundleIdentifier": "com.x1e.driver.GopDisplay", "IOClass": "AppleParavirtDisplay", "IOProviderClass": "AppleParavirtGPU"},
          # The HID service above the light sensor. Without it CoreBrightness finds no sensor and hides automatic brightness.
          "X1EAmbientLightService": {"CFBundleIdentifier": "com.x1e.driver.GopDisplay", "IOClass": "X1EAmbientLightService", "IOProviderClass": "IOHIDInterface",
                                     "PrimaryUsagePage": 32, "PrimaryUsage": 65, "VendorID": 1452, "HIDServiceSupport": True,
                                     "IOCFPlugInTypes": {"0516B563-B15B-11DA-96EB-0014519758EF": "AppleHIDALSService.kext/Contents/PlugIns/AppleHIDALS.plugin"}}},
         vtable={"class": "XnuDisplay", "base": "IOMobileFramebufferLegacy", "base_kext": "com.apple.iokit.IOMobileGraphicsFamily", "slots": 483, "ignore_slots": [16]},
         stands_in_for=["com.apple.driver.AppleSMC"])

    # 5. X1ECpuMetal
    d = nroot / "X1ECpuMetal"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1ECpuMetal.o"
    compile_obj(kdir / "native-display/X1ECpuMetal.cpp", o)
    emit("X1ECpuMetal", "com.x1e.driver.CpuMetal", [o], "_x1e_cpumetal_start", "_x1e_cpumetal_stop",
         {"com.apple.iokit.IOGraphicsFamily": "1.0.0b1", "com.apple.kpi.iokit": "18.0.0", "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0"},
         {"X1ECpuMetal": {"CFBundleIdentifier": "com.x1e.driver.CpuMetal", "IOClass": "XnuCpuMetalAccelerator", "IOProviderClass": "IOResources",
                          "IOResourceMatch": "IOKit", "IOMatchCategory": "IOAccelerator", "MetalPluginName": "XnuCpuMetal", "MetalPluginClassName": "XnuCpuMetalDevice"}},
         vtable={"class": "XnuCpuMetalAccelerator", "base": "IOAccelerator", "base_kext": "com.apple.iokit.IOGraphicsFamily", "slots": 272, "ignore_slots": [16]})

    # 6. X1EI2CHID
    d = nroot / "X1EI2CHID"; d.mkdir(parents=True, exist_ok=True)
    hid_dir = kdir / "native-input"
    hflags = ["-I", str(hid_dir), "-I", str(hid_dir / "include"), "-Wno-sign-compare", "-Wno-missing-field-initializers"]
    ho = d / "SnapI2CHID.o"
    compile_obj(hid_dir / "SnapI2CHID.cpp", ho, extra_flags=hflags + ["-DSNAP_I2C_HID_LATENCY=1"])
    hobjs = [ho]
    for cn in ("geni-i2c", "hid-rdesc", "i2c-hid", "hid-keyboard", "hid-pointer", "hid-ptp", "hid-mt2"):
        co = d / f"{cn}.o"
        compile_obj(hid_dir / f"{cn}.c", co, extra_flags=hflags, is_c=True)
        hobjs.append(co)
    emit("X1EI2CHID", "com.x1e.driver.I2CHID", hobjs, "_x1e_i2c_hid_start", "_x1e_i2c_hid_stop",
         {"com.apple.iokit.IOHIDFamily": "2.0.0", "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0",
          "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"SnapI2CHIDBus": {"CFBundleIdentifier": "com.x1e.driver.I2CHID", "IOClass": "SnapI2CHIDBus",
                            "IOProviderClass": "IOPlatformDevice", "IONameMatch": "snapintosh,geni-i2c-hid"}})

    # 6b. X1EEthernet (pure software built-in en0 required for IOTimeSyncClockManager / WindowServer)
    net_hdrs = ROOT / "build/IONetworkingFamily-188"
    assert (net_hdrs / "IOEthernetController.h").exists(), f"Missing {net_hdrs}/IOEthernetController.h"
    net_inc = WORK / "inc-net"
    net_link = net_inc / "IOKit/network"
    net_link.parent.mkdir(parents=True, exist_ok=True)
    if net_link.is_symlink() or net_link.exists():
        if net_link.resolve() != net_hdrs.resolve():
            net_link.unlink()
            net_link.symlink_to(net_hdrs)
    else:
        net_link.symlink_to(net_hdrs)
    d = nroot / "X1EEthernet"; d.mkdir(parents=True, exist_ok=True)
    o = d / "X1EEthernet.o"
    compile_obj(kdir / "native-display/X1EEthernet.cpp", o,
                extra_flags=["-I", str(net_inc), "-DX1E_LAA_PREFIX=0x02,0x58,0x31,0x45"])
    emit("X1EEthernet", "com.x1e.driver.Ethernet", [o], "_x1e_ethernet_start", "_x1e_ethernet_stop",
         {"com.apple.iokit.IONetworkingFamily": "1.0.0b1", "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0",
          "com.apple.kpi.libkern": "18.0.0", "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"X1EEthernet": {"CFBundleIdentifier": "com.x1e.driver.Ethernet", "IOClass": "X1EEthernet",
                          "IOProviderClass": "IOResources", "IOResourceMatch": "IOBSD", "IOMatchCategory": "X1EEthernet"}},
         vtable=[
             {"class": "X1EEthernet", "base": "IOEthernetController", "base_kext": "com.apple.iokit.IONetworkingFamily", "slots": 400, "ignore_slots": [16]},
             {"class": "X1EWifiInterface", "base": "IOEthernetInterface", "base_kext": "com.apple.iokit.IONetworkingFamily", "slots": 346, "ignore_slots": [16]},
         ],
         patch_personalities={"com.apple.iokit.IOTimeSyncFamily": {"IOTimeSyncRootService": {"IOResourceMatch": "X1EEthernet"}}})

    # 7. X1EUsbXhci (with safe SMMU bank selection, readback verify & rollback)
    assert USB_ABI_SRC.exists(), f"Missing {USB_ABI_SRC}"
    assert USB_ABI_JSON.exists(), f"Missing {USB_ABI_JSON}"
    d = nroot / "X1EUsbXhci"; d.mkdir(parents=True, exist_ok=True)
    usb_abi = USB_ABI_SRC.read_text()
    for opaque, named in (("virtual void opaque418_122748();", "virtual uint32_t regRead32(uint64_t, uint32_t);"),
                          ("virtual void opaque420_269576();", "virtual void regWrite32(uint64_t, uint32_t, uint32_t);")):
        if usb_abi.count(opaque) == 1:
            usb_abi = usb_abi.replace(opaque, named)
        elif usb_abi.count(named) != 1:
            sys.exit(f"Unrecognized AppleUSBXHCI ABI slot: {opaque}")
    device_slot = "virtual void opaque299_340410();"
    if usb_abi.count(device_slot) != 1:
        sys.exit("Unrecognized AppleUSBXHCI device ABI")
    usb_abi = usb_abi.replace(device_slot, "virtual IOUSBHostDevice *opaque299_226219(unsigned int, unsigned short, unsigned int);")
    (d / "X1EUsbXhciABI.h").write_text(usb_abi)
    usb_obj = d / "X1EUsbXhci.o"
    usb_dir = kdir / "native-usb"
    compile_obj(usb_dir / "X1EUsbXhci.cpp", usb_obj, extra_flags=["-I", str(d), "-I", str(usb_dir), "-Wno-deprecated-declarations"])
    abi_data = json.loads(USB_ABI_JSON.read_text())
    nm_out = sp.check_output(["llvm-nm", "-u", str(usb_obj)], text=True)
    svc_remap = {}
    for _, _, real_sym in abi_data["slots"]:
        if real_sym.startswith("__ZN22AppleUSBHostController"):
            svc_remap["__ZN12AppleUSBXHCI" + real_sym[len("__ZN22AppleUSBHostController"):]] = real_sym
        elif real_sym.startswith("__ZNK22AppleUSBHostController"):
            svc_remap["__ZNK12AppleUSBXHCI" + real_sym[len("__ZNK22AppleUSBHostController"):]] = real_sym
    redefs = []
    for line in nm_out.splitlines():
        sym = line.strip()
        m = re.search(r"opaque(\d+)_", sym)
        if m:
            redefs.append(f"{sym} {abi_data['slots'][int(m.group(1))][2]}\n")
        elif sym in svc_remap:
            redefs.append(f"{sym} {svc_remap[sym]}\n")
    redef_file = d / "redefs.txt"
    redef_file.write_text("".join(redefs))
    sp.check_call(["llvm-objcopy", f"--redefine-syms={redef_file}", str(usb_obj)])
    print(f"  remapped {len(redefs)} AppleUSBXHCI/AppleUSBHostController vtable symbols")
    emit("X1EUsbXhci", "com.x1e.driver.UsbXhci", [usb_obj], "_x1e_usb_xhci_start", "_x1e_usb_xhci_stop",
         {"com.apple.driver.usb.AppleUSBXHCI": "1.2", "com.apple.iokit.IOHIDFamily": "2.0.0",
          "com.apple.kpi.bsd": "18.0.0", "com.apple.kpi.iokit": "18.0.0", "com.apple.kpi.libkern": "18.0.0",
          "com.apple.kpi.mach": "18.0.0", "com.apple.kpi.private": "18.0.0", "com.apple.kpi.unsupported": "18.0.0"},
         {"X1EUsbManager": {"CFBundleIdentifier": "com.x1e.driver.UsbXhci", "IOClass": "X1EUsbManager",
                            "IOProviderClass": "IOResources", "IOResourceMatch": "IOBSD", "IOMatchCategory": "X1EUsbManager"},
          "X1EUsbXhci": {"CFBundleIdentifier": "com.x1e.driver.UsbXhci", "IOClass": "X1EUsbXhci",
                         "IOProviderClass": "X1EUsbXhciNub", "IOProbeScore": 1000,
                         # VBUS stays on in S2Idle: let AppleUSBHostPort keep devices suspended instead of powering them off.
                         "kUSBSleepSupported": True, "kUSBSleepPortCurrentLimit": 900},
          "X1EUsbTouchNative": {"CFBundleIdentifier": "com.x1e.driver.UsbXhci", "IOClass": "X1EUsbTouchNative",
                                "IOProviderClass": "IOHIDInterface",
                                "IOPropertyMatch": {"VendorID": 0x32d7, "ProductID": 0x10, "PrimaryUsagePage": 13, "PrimaryUsage": 4, "MaxInputReportSize": 64},
                                "IOProbeScore": 100000},
          "X1EGenericUSBHID": {"CFBundleIdentifier": "com.apple.driver.usb.IOUSBHostHIDDevice", "IOClass": "IOUSBHostHIDDevice",
                               "IOProviderClass": "IOUSBHostInterface", "bInterfaceClass": 3, "IOProbeScore": 10000}},
         vtable=[{"class": "X1EUsbXhci", "base": "AppleUSBXHCI", "base_kext": "com.apple.driver.usb.AppleUSBXHCI", "slots": 427, "ignore_slots": [16]},
                 {"class": "X1EUsbTouchDevice", "base": "IOUSBHostDevice", "base_kext": "com.apple.iokit.IOUSBHostFamily", "slots": 420, "ignore_slots": [16]},
                 {"class": "X1EUsbTouchNative", "base": "IOHIDDevice", "base_kext": "com.apple.iokit.IOHIDFamily", "slots": 334, "ignore_slots": [16]}])

    return manifests


def page_shift_slot(kc):
    kernel = kc.macho("com.apple.kernel")
    amfi = kc.macho("com.apple.driver.AppleMobileFileIntegrity")
    targets = {v for n, _, sect, _, v in kc.symbols(kernel) if n == "_PAGE_SHIFT_CONST" and sect and v}
    c = next(s for s in amfi["segments"] if s["name"] == "__DATA_CONST")
    slots = [site for site, _, target, *_ in kc.chained_sites() if target in targets and c["va"] <= site < c["va"] + c["size"]]
    assert len(slots) == 1, slots
    return slots[0]


def build_kc(image, seg, manifests, out):
    spec = importlib.util.spec_from_file_location("kc_build", DVM / "scripts/kc-build.py")
    src = pathlib.Path(spec.origin).read_text()
    m = importlib.util.module_from_spec(spec)
    sys.modules["kc_build"] = m
    sys.path.insert(0, str(DVM / "scripts"))
    sys.dont_write_bytecode = True
    exec(compile(src[:src.rindex("\nmain()")], spec.origin, "exec"), m.__dict__)
    j = json.loads(seg.read_text())
    m.DATA_CONST_START = j["DATA_CONST_START"]
    m.DATA_START = j["DATA_START"]
    m.KEPT_POINTER_REBINDS = [(page_shift_slot(m.fileset_kc.Kernelcache(APPLE.read_bytes())), "_k27_amfi_page_shift")]
    m.kc_native.PLACEMENT.setdefault(("__TEXT", "__ustring"), ("__TEXT", "__const"))
    orig_dumps = m.plistlib.dumps
    drop_codeless = {
        "com.apple.driver.AppleTopCaseDriverV2",
        "com.apple.driver.USBStorageDeviceSpecifics",
    }
    def compact_dumps(v, *a, **kw):
        if isinstance(v, dict) and "_PrelinkInfoDictionary" in v:
            v = dict(v)
            v["_PrelinkInfoDictionary"] = [
                e for e in v["_PrelinkInfoDictionary"]
                if e.get("CFBundleIdentifier") not in drop_codeless
            ]
        return re.sub(rb">\s+<", b"><", orig_dumps(v, *a, **kw))
    m.plistlib.dumps = compact_dumps
    sys.argv = ["kc-build", str(APPLE), str(image), str(out), "--keep", *KEEP, "--native", *[str(p) for p in manifests]]
    m.main()
    sp.run([sys.executable, ROOT / "tools/stage1-kc/kc_fix_subtype.py", out], check=True)


def members(d):
    n, off, names = struct.unpack_from("<I", d, 16)[0], 32, []
    for _ in range(n):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == 0x80000035:
            s = struct.unpack_from("<I", d, off + 24)[0]
            names.append(d[off + s:off + size].split(b"\0")[0].decode())
        off += size
    return names


def main():
    assert APPLE.exists() and sha256_file(APPLE) == APPLE_SHA, f"bad 26C60 apple KC: {APPLE}"
    image, seg = WORK / "kernel-p3.macho", WORK / "p3-segaddrs.json"
    assert image.exists() and seg.exists(), f"Missing P3 kernel/segaddrs: {image}"
    OUT.mkdir(parents=True, exist_ok=True)
    compile_obj = make_compiler()
    manifests = compile_natives(compile_obj)
    out = OUT / "kc-p4.macho"
    build_kc(image, seg, manifests, out)
    have = members(out.read_bytes())
    print(f"members ({len(have)}):")
    for mname in sorted(have):
        print(" ", mname)
    got_native = {x for x in have if x.startswith("com.x1e.")}
    if got_native != ALLOWED_NATIVE:
        sys.exit(f"native kext mismatch: got={sorted(got_native)} want={sorted(ALLOWED_NATIVE)}")
    bad = [x for x in have if x not in ALLOWED_APPLE_DEP_LIBS and any(s in x for s in FORBIDDEN_MEMBER_SUBSTRINGS)]
    if bad:
        sys.exit(f"FORBIDDEN hardware kexts in P4 KC: {bad}")
    if K8K9_TC.exists():
        shutil.copyfile(K8K9_TC, f"{out}.trustcache")
        print(f"copied 26C60 trustcache -> {out}.trustcache")
    sp.run([
        sys.executable, ROOT / "tools/stage1-kernel/build_x1e_adt.py",
        "--el2", "--for-kc", "--no-ramdisk", "--window-gib", "8",
        "--lp-sip0", "0x802", "--identity", "Mac17,11",
        "--output", f"{out}.adt",
    ], check=True)
    print(f"P4 KC + 8 GiB --el2 ADT READY: {out}")


if __name__ == "__main__":
    main()
