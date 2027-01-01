#!/usr/bin/env python3
# Stage 5 W4: compile UniXNU Ath12kWifi (Linux ath12k + mac80211 + cfg80211 + MHI + QRTR; GPL-2.0, used as an
# independent component under its own license) into XNU arm64e kernel objects on the Linux host.
#
# Input : build/ath12k/src = copy of refs/UniXNU_Ath12kWifi after tools/fetch-sources.py + tools/prepare.sh
#         (kernel.org timed out here: the copy's source-lock.json points Linux at the GitHub stable mirror;
#          the locked commit is still verified).
# Output: build/ath12k/obj/*.o, objects.json, undefined.txt (symbols the board / XNU must still provide).
#
# Source prefixes follow upstream tools/test-mainline-runtime.py: mac80211/cfg80211/crypto -> out/<tree>/,
# generated -> out/, ath12k -> out/ath12k-src/, mhi -> out/mhi-src/, qmi -> out/os-src/.
import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "build/ath12k/src"
OBJ = ROOT / "build/ath12k/obj"
CLANG = os.environ.get("CLANG") or shutil.which("clang-22") or shutil.which("clang-23") or shutil.which("clang") or "clang-23"
AWDL_UNIT = "src/nw_awdl_bridge.c"
AWDL_MAC_UNIT = "ath12k:mac.c"
WMI_UNIT = "ath12k:wmi.c"
AWDL_RESTART = Path(__file__).with_name("ath12k_awdl_restart.py")
WMI_SCAN_PRIORITY = Path(__file__).with_name("ath12k_wmi_scan_priority.py")
AWDL_FIX = ROOT / "patches/drivers/Ath12kWifi-awdl-ba-deadline.patch"
AWDL_SESSION = ROOT / "patches/drivers/Ath12kWifi-awdl-ba-session.patch"

resource = subprocess.check_output([CLANG, "-print-resource-dir"], text=True).strip()
FLAGS = [
    "--target=arm64e-apple-ios26.0", "-mkernel", "-march=armv8.5a+crypto", "-O2",
    "-fno-builtin", "-fno-common", "-fno-strict-aliasing", "-fwrapv", "-ffunction-sections",
    "-fptrauth-function-pointer-type-discrimination",
    "-nostdinc", "-isystem", str(SRC / "shim/libc"), "-isystem", f"{resource}/include",
    "-std=gnu11", "-w", "-g0", "-Wno-incompatible-pointer-types", "-Wno-pointer-sign", "-Wno-macro-redefined",
    "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1", "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0",
    '-DCONFIG_MAC80211_RC_DEFAULT=""', "-DCONFIG_ATH12K_DEBUG",
    "-include", "lx_pci.h",
]
for d in ("shim/include", "include", "src", "out/pinned", "out"):
    FLAGS += ["-I", str(SRC / d)]


def job(line):
    tree, _, name = line.partition(":") if ":" in line else ("", "", line)
    extra = []
    if tree in ("mac80211", "cfg80211", "crypto"):
        source = SRC / "out" / tree / name
    elif tree == "generated":
        source = SRC / "out" / name
    elif tree == "ath12k":
        source = SRC / "out/ath12k-src" / name
        extra += ["-I", str(SRC / "out/ath12k-src"), "-I", str(SRC / "out/ath12k-src/wifi7")]
    elif tree == "mhi":
        source = SRC / "out/mhi-src" / name
        extra += ["-I", str(SRC / "out/mhi-src")]
    elif tree == "qmi":
        source = SRC / "out/os-src" / name
    else:
        source = SRC / name
    if tree in ("mac80211", "cfg80211"):
        extra += ["-I", str(SRC / "out" / tree)]
    if tree == "crypto" or name == "src/nw_crypto_mac80211.c":
        extra += ["-I", str(SRC / "shim/crypto"), "-I", str(SRC / "out/crypto")]
    if name in ("src/nw_fils.c", "src/nw_crypto_mac80211.c"):
        extra += ["-I", str(SRC / "out/mac80211")]
    if name.startswith("src/nw_cfg80211_") or name == "src/nw_awdl_bridge.c":
        extra += ["-I", str(SRC / "out/cfg80211")]
    if name.startswith("src/nw_mhi") or name == "shim/src/mhi_hook.c" or name.startswith("src/nw_qrtr"):
        extra += ["-I", str(SRC / "out/mhi-src")]
    if name == "src/nw_wifi.c":
        # nw_wifi_start() zeroes ath12k_debug_mask; send that store to a board-owned sink so X1EWifi can
        # enable BOOT/QMI/PCI/HTC/MAC debug lines during bring-up (x1e-wifi-debug).
        extra += ["-Dath12k_debug_mask=nw_board_debug_mask_sink"]
    if name.startswith("src/") and not name.startswith("src/nw_cfg80211_") and name not in ("src/nw_awdl_bridge.c", "src/nw_fils.c", "src/nw_crypto_mac80211.c"):
        extra += ["-I", str(SRC / "out/ath12k-src"), "-I", str(SRC / "out/ath12k-src/wifi7")]
    if tree == "crypto" and name == "aes-siv.c":
        extra += ["-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
    stem = name.replace("/", "_").removesuffix(".c")
    dest = OBJ / ((tree + "_" if tree else "") + stem + ".o")
    return source, dest, extra


def patched_bridge(source):
    return source.read_text()


def compile_one(j):
    source, dest, extra = j
    unit = [str(source)]
    contents = None
    if source in (SRC / AWDL_UNIT, SRC / "out/ath12k-src/mac.c", SRC / "out/ath12k-src/wmi.c"):
        try:
            if source == SRC / AWDL_UNIT:
                contents = patched_bridge(source)
            elif source == SRC / "out/ath12k-src/mac.c":
                contents = patched_mac(source)
            else:
                contents = patched_wmi(source)
        except ValueError as error:
            return str(error)
        unit = ["-x", "c", "-"]
    cmd = [CLANG, "-c", *extra, *FLAGS, *unit, "-o", str(dest)]
    r = subprocess.run(cmd, input=contents, capture_output=True, text=True, cwd=SRC)
    if r.returncode:
        return f"{source.relative_to(SRC)}:\n" + "\n".join(l for l in r.stderr.splitlines() if "error" in l)[:1500]
    return None


def patch_bhie_hooks():
    # W4e: board hooks around the BHIe doorbell in the generated copy of MHI boot.c (GPL component copy under
    # build/, regenerated by prepare.sh): log the vector table, then let the board hold off all BAR access.
    p = SRC / "out/mhi-src/boot.c"
    s = p.read_text()
    if "nw_board_bhie" in s:
        return
    old = "\tret = mhi_write_reg_field(mhi_cntrl, base, BHIE_TXVECDB_OFFS,"
    assert s.count(old) == 1, "bhie doorbell mark"
    s = s.replace(old, "\t{ extern void nw_board_bhie(const void *, unsigned long long, unsigned long); "
                       "nw_board_bhie(mhi_buf->buf, mhi_buf->dma_addr, mhi_buf->len); }\n" + old, 1)
    old = "\tread_unlock_bh(pm_lock);\n\n\tif (ret)\n\t\treturn ret;\n\n\t/* Wait for the image download to complete */"
    assert s.count(old) == 1, "bhie quiet mark"
    s = s.replace(old, old.replace("/* Wait for", "{ extern void nw_board_bhie_quiet(void); nw_board_bhie_quiet(); }\n\t/* Wait for"), 1)
    p.write_text(s)


def patch_reg_freq_range():
    # W4m: after a regulatory update ath12k recomputes ar->freq_range and filters the WMI scan channel list with it
    # (ath12k_reg_update_chan_list). A pdev with supports_6ghz skips the 5 GHz branch and takes 5 GHz from the
    # 6 GHz rules only; for a country without 6 GHz rules (11d -> CN, 4.31l) the range shrinks to 2402-2482 MHz and
    # the firmware never scans 5 GHz again. WCN7850 is single_pdev_only (2/5/6 GHz on one pdev): add the 5 GHz range
    # for it too (update_freq_range takes the union). Edits only the generated copy under build/ (the out/ symlink is
    # replaced by a patched file; prepare.sh recreates the link).
    p = SRC / "out/ath12k-src/reg.c"
    s = p.read_text()
    if "W4m" in s:
        return
    old = "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {"
    assert s.count(old) == 1, "reg 5 GHz branch mark"
    s = s.replace(old, "\t/* W4m (X1E board build): single-pdev chips also need the 5 GHz range */\n"
                       "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP &&\n"
                       "\t    (!ar->supports_6ghz || ab->hw_params->single_pdev_only)) {", 1)
    if p.is_symlink():
        p.unlink()
    p.write_text(s)


def patch_dp_peer_id_zero():
    # W11: WCN7850 firmware validly assigns peer_id 0 on radio power/reconnect rotation;
    # ath12k_dp_peer_find_by_peerid() mistakenly rejected !peer_id as invalid, dropping all RX/TX data-plane frames.
    p = SRC / "out/ath12k-src/dp_peer.c"
    s = p.read_text()
    if "W11 (X1E board build)" in s:
        return
    old = "\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)\n\t\treturn NULL;"
    if old not in s and "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)\n\t\treturn NULL;" in s:
        return
    assert s.count(old) == 1, "dp_peer_find_by_peerid !peer_id mark"
    s = s.replace(
        old,
        "\t/* W11 (X1E board build): peer_id 0 is valid on WCN7850 firmware */\n"
        "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)\n"
        "\t\treturn NULL;",
        1,
    )
    if p.is_symlink():
        p.unlink()
    p.write_text(s)


def patch_crash_recovery():
    # W16: ath12k cuts the power as soon as the firmware has crashed, while the firmware is still writing its RAM dump to
    # host memory (measured: 0.2 s); upstream waits for the dump only with CONFIG_ATH12K_COREDUMP. It also ignores the
    # result of the power up, for which it allows 90 s, and its power down does nothing until the firmware is fully up. So a
    # restart that is interrupted or fails once leaves MHI set up, and every later one fails with -EINVAL (measured). Wait
    # for the dump, log where the firmware asserted, clean up before a power up and try it three times, 10 s each.
    def edit(name, *pairs):
        p = SRC / "out/ath12k-src" / name
        s = p.read_text()
        if "W16 (X1E board build)" in s:
            return
        for old, new in pairs:
            assert s.count(old) == 1, f"crash recovery mark in {name}"
            s = s.replace(old, new, 1)
        if p.is_symlink():
            p.unlink()
        p.write_text(s)

    edit("mhi.c",
         ("\tab_pci->mhi_ctrl->timeout_ms = MHI_TIMEOUT_DEFAULT_MS;\n",
          "\tab_pci->mhi_ctrl->timeout_ms = test_bit(ATH12K_FLAG_RECOVERY, &ab_pci->ab->dev_flags) ?\n"
          "\t\t\t\t\t10000 : MHI_TIMEOUT_DEFAULT_MS;\n"),
         ("\tmhi_download_rddm_image(mhi_ctrl, in_panic);\n}\n", """\tmhi_download_rddm_image(mhi_ctrl, in_panic);
}

/* W16 (X1E board build): let the crashed firmware finish its RAM dump, and log where it asserted */
void ath12k_mhi_finish_rddm(struct ath12k_base *ab);
void ath12k_mhi_finish_rddm(struct ath12k_base *ab)
{
	struct mhi_controller *mhi_ctrl = ath12k_pci_priv(ab)->mhi_ctrl;
	struct image_info *img = mhi_ctrl->rddm_image;
	const char *p;
	size_t i, n;
	int ret;

	if (!img || !img->entries)
		return;
	mhi_ctrl->timeout_ms = 2000;
	ret = mhi_download_rddm_image(mhi_ctrl, false);
	ath12k_warn(ab, "firmware RAM dump: %d\\n", ret);
	if (ret)
		return;
	p = img->mhi_buf[0].buf;
	n = min_t(size_t, img->mhi_buf[0].len, 1024);
	for (i = 1; i + 2 < n; i++) {
		if (p[i] != '.' || p[i + 1] != 'c' || p[i + 2] != ':')
			continue;
		while (i && p[i - 1] > 0x20 && p[i - 1] < 0x7f)
			i--;
		ath12k_warn(ab, "firmware asserted at %.*s\\n", (int)min_t(size_t, n - i, 100), p + i);
		return;
	}
}
"""))
    edit("pci.c",
         ("\tab_pci->register_window = 0;\n\tclear_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);\n\tath12k_pci_sw_reset(ab_pci->ab, true);\n",
          """\t/* W16 (X1E board build): what a power up that did not get as far as ath12k_pci_start() left behind */
	if (ab_pci->mhi_state) {
		ath12k_warn(ab, "unfinished power up, mhi state 0x%lx\\n", ab_pci->mhi_state);
		set_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);
		ath12k_pci_power_down(ab, false);
	}

	ab_pci->register_window = 0;
	clear_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);
	ath12k_pci_sw_reset(ab_pci->ab, true);
"""))
    edit("core.c",
         ("\tath12k_coredump_collect(ab);\n\tath12k_core_pre_reconfigure_recovery(ab);\n",
          "\t{ extern void ath12k_mhi_finish_rddm(struct ath12k_base *ab); ath12k_mhi_finish_rddm(ab); }\n"
          "\tath12k_coredump_collect(ab);\n\tath12k_core_pre_reconfigure_recovery(ab);\n"),
         ("\t\tath12k_hif_power_up(ab);\n\t\tath12k_dbg(ab, ATH12K_DBG_BOOT, \"reset started\\n\");\n",
          """\t\t/* W16 (X1E board build) */
		for (int tries = 1; (time_left = ath12k_hif_power_up(ab)) != 0; tries++) {
			ath12k_err(ab, "firmware restart %d failed: %ld\\n", tries, time_left);
			if (tries == 3)
				break;
			msleep(100);
		}
		ath12k_dbg(ab, ATH12K_DBG_BOOT, "reset started\\n");
"""))


def patched_mac(source):
    # Patch in memory so a generated symlink can never modify upstream sources.
    spec = importlib.util.spec_from_file_location("ath12k_awdl_restart", AWDL_RESTART)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.patch(source.read_text())


def patched_wmi(source):
    # Patch in memory so a generated symlink can never modify upstream sources.
    spec = importlib.util.spec_from_file_location("ath12k_wmi_scan_priority", WMI_SCAN_PRIORITY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.patch(source.read_text())


def awdl_signature(source, extra):
    digest = hashlib.sha256()
    digest.update(json.dumps([CLANG, *extra, *FLAGS]).encode())
    digest.update(subprocess.check_output([CLANG, "--version"]))
    if source == SRC / AWDL_UNIT:
        patches = (AWDL_FIX, AWDL_SESSION)
    elif source == SRC / "out/ath12k-src/mac.c":
        patches = (AWDL_RESTART,)
    else:
        patches = (WMI_SCAN_PRIORITY,)
    for path in (source, *patches, Path(__file__)):
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def refresh_awdl_unit(unit):
    source, dest, extra = job(unit)
    signature = awdl_signature(source, extra)
    stamp = dest.with_suffix(".sha256")
    if dest.is_file() and stamp.is_file():
        if stamp.read_text().split() == [signature, hashlib.sha256(dest.read_bytes()).hexdigest()]:
            return 0
    with tempfile.TemporaryDirectory(dir=OBJ) as directory:
        candidate = Path(directory) / dest.name
        error = compile_one((source, candidate, extra))
        if error:
            print(error, file=sys.stderr)
            return 1
        if signature != awdl_signature(source, extra):
            raise RuntimeError("编译期间 AWDL 输入改变，保留旧对象")
        updated = Path(directory) / stamp.name
        updated.write_text(f"{signature} {hashlib.sha256(candidate.read_bytes()).hexdigest()}\n")
        candidate.replace(dest)
        updated.replace(stamp)
    print(f"AWDL rebuilt {dest.name}")
    return 0


def build(incremental):
    lines = [line.strip() for line in (SRC / "tools/sources.txt").read_text().splitlines()]
    jobs = [job(line) for line in lines if line and not line.startswith("#")]
    manifest = OBJ / "objects.json"
    objects = [str(dest) for _, dest, _ in jobs]
    if incremental and manifest.is_file() and json.loads(manifest.read_text()) == objects:
        if all(dest.is_file() or source == SRC / AWDL_UNIT for source, dest, _ in jobs):
            return (
                refresh_awdl_unit(AWDL_UNIT)
                or refresh_awdl_unit(AWDL_MAC_UNIT)
                or refresh_awdl_unit(WMI_UNIT)
            )
    patch_bhie_hooks()
    patch_reg_freq_range()
    patch_dp_peer_id_zero()
    patch_crash_recovery()
    with tempfile.TemporaryDirectory(dir=OBJ) as directory:
        staging = Path(directory)
        staged = [(source, staging / dest.name, extra) for source, dest, extra in jobs]
        with ThreadPoolExecutor(os.cpu_count() or 8) as pool:
            errors = [error for error in pool.map(compile_one, staged) if error]
        for error in errors:
            print(error, file=sys.stderr)
        print(f"compiled {len(jobs) - len(errors)}/{len(jobs)} units, {len(errors)} failed")
        if errors:
            return 1
        missing = missing_symbols([dest for _, dest, _ in staged])
        (staging / "undefined.txt").write_text("\n".join(missing) + "\n")
        (staging / "objects.json").write_text(json.dumps(objects, indent=2) + "\n")
        for _, dest, _ in jobs:
            (staging / dest.name).replace(dest)
        (staging / "undefined.txt").replace(OBJ / "undefined.txt")
        (staging / "objects.json").replace(manifest)
    print(f"{len(missing)} symbols left for board / XNU -> {OBJ / 'undefined.txt'}")
    return 0


def missing_symbols(objs):
    nm = os.environ.get("NM", "llvm-nm")
    defined, undefined = set(), set()
    for o in objs:
        for l in subprocess.check_output([nm, "-g", o], text=True).splitlines():
            p = l.split()
            if len(p) >= 2 and p[-2] == "U":
                undefined.add(p[-1])
            elif len(p) >= 3:
                defined.add(p[-1])
    return sorted(undefined - defined)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--incremental-awdl", action="store_true")
    args = parser.parse_args()
    OBJ.mkdir(parents=True, exist_ok=True)
    with (OBJ / ".build.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        return build(args.incremental_awdl)


if __name__ == "__main__":
    sys.exit(main())
