#!/usr/bin/env python3
"""Host regression tests for boot-panic observability (0045 vcputc_lock trylock)
and 0043 ABI-drift / git-apply build guards."""

from pathlib import Path
import json
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def simulate_panic_output(
    use_trylock: bool,
    lock_held_by_halted_cpu: bool,
    max_debugger_entry_count: int = 5,
) -> tuple[str, int]:
    """Model XNU paniclog_append_noflush -> console_write_unbuffered -> vcputc_options."""
    klog: list[str] = []
    nested_count = 0

    def emit_string(s: str) -> bool:
        for ch in s:
            # 0019 console_write_unbuffered records ch into x1e_klog_buf BEFORE _cnputc(ch, true).
            klog.append(ch)
            # vcputc_options(ch, poll=true)
            if lock_held_by_halted_cpu:
                if not use_trylock:
                    # Blocking lck_ticket_lock(&vcputc_lock) times out and triggers nested panic.
                    return False
                # Patched 0045: lck_ticket_lock_try() fails cleanly and returns without panicking.
        return True

    # Entry 1: primary panic banner
    entry = 1
    if not emit_string("panic(cpu 3 caller 0xfffffff007123456): test primary panic\n"):
        # Entries 2..max_debugger_entry_count: check_and_handle_nested_panic
        while entry < max_debugger_entry_count:
            entry += 1
            nested_count += 1
            if entry < max_debugger_entry_count:
                msg = f"Nested panic detected - entry count: {entry}\n"
            else:
                msg = f"Nested panic count exceeds limit {max_debugger_entry_count}\n"
            if emit_string(msg):
                break
        # Stage 2 bailout (!panicDebugging) calls kdp_machine_reboot_type -> klog flush.
    return "".join(klog), nested_count


def test_pnnnn_repro_and_0045_fix() -> None:
    # Unpatched vcputc_options with vcputc_lock held by a halted CPU reproduces exact "pNNNN".
    unpatched_log, unpatched_nested = simulate_panic_output(
        use_trylock=False, lock_held_by_halted_cpu=True
    )
    assert unpatched_log == "pNNNN", f"expected exact pNNNN reproduction, got {unpatched_log!r}"
    assert unpatched_nested == 4, f"expected 4 nested panics, got {unpatched_nested}"

    # Patched 0045 vcputc_options preserves 100% of the primary panic string with 0 nested panics.
    patched_log, patched_nested = simulate_panic_output(
        use_trylock=True, lock_held_by_halted_cpu=True
    )
    assert "panic(cpu 3 caller 0xfffffff007123456): test primary panic" in patched_log
    assert patched_nested == 0, f"expected 0 nested panics, got {patched_nested}"

    # Verify patch 0045 exists, is ordered after 0019 in series, and uses lck_ticket_lock_try.
    series = (ROOT / "patches/xnu-x1e/series").read_text().splitlines()
    assert "0045-x1e-vcputc-panic-trylock.patch" in series, "0045 missing from series"
    assert series.index("0019-x1e-klog-ring-and-flush-hook.patch") < series.index(
        "0045-x1e-vcputc-panic-trylock.patch"
    ), "0045 must apply after 0019"

    p45 = (ROOT / "patches/xnu-x1e/0045-x1e-vcputc-panic-trylock.patch").read_text()
    assert "poll || kernel_debugger_entry_count > 0" in p45
    assert "lck_ticket_lock_try(&vcputc_lock, &vconsole_lck_grp)" in p45


def test_0045_patch_applies_cleanly_to_vcputc_context() -> None:
    # Verify 0019 + 0045 apply with 0 fuzz together against stock xnu-12377.121.6 vcputc_options.
    p19 = (ROOT / "patches/xnu-x1e/0019-x1e-klog-ring-and-flush-hook.patch").read_text()
    p45 = (ROOT / "patches/xnu-x1e/0045-x1e-vcputc-panic-trylock.patch").read_text()
    vc19 = p19[
        p19.index("diff --git i/osfmk/console/video_console.c"):
        p19.index("diff --git i/pexpert/arm/pe_init.c")
    ]
    sample = (
        "\n" * 1228
        + "void\n"
        + "vcputc_options(char c, __unused bool poll)\n"
        + "{\n"
        + "\tif (gc_initialized && gc_enabled) {\n"
        + "\t\tVCPUTC_LOCK_LOCK();\n"
        + "\t\tif (gc_enabled) {\n"
        + "\t\t\tgc_hide_cursor(gc_x, gc_y);\n"
        + "\t\t\tgc_putchar(c);\n"
        + "\t\t\tgc_show_cursor(gc_x, gc_y);\n"
        + "\t\t}\n"
        + "#if SCHED_HYGIENE_DEBUG\n"
        + "\t\tabandon_preemption_disable_measurement();\n"
        + "#endif /* SCHED_HYGIENE_DEBUG */\n"
        + "\t\tVCPUTC_LOCK_UNLOCK();\n"
        + "\t}\n"
        + "}\n\n"
        + "void\n"
        + "vcputc(char c)\n"
        + "{\n"
        + "\tvcputc_options(c, false);\n"
        + "}\n\n"
    )
    with tempfile.TemporaryDirectory() as td:
        vc = Path(td) / "osfmk/console/video_console.c"
        vc.parent.mkdir(parents=True)
        vc.write_text(sample)
        r1 = subprocess.run(
            ["patch", "-p1", "-F0", "-d", td], input=vc19, text=True, capture_output=True
        )
        assert r1.returncode == 0, f"0019 video_console hunk failed: {r1.stdout}\n{r1.stderr}"
        r2 = subprocess.run(
            ["patch", "-p1", "-F0", "-d", td], input=p45, text=True, capture_output=True
        )
        assert r2.returncode == 0, f"0045 video_console hunk failed: {r2.stdout}\n{r2.stderr}"
        patched = vc.read_text()
        assert "lck_ticket_lock_try(&vcputc_lock, &vconsole_lck_grp)" in patched
        assert "x1e_klog_putc(c);" in patched


def test_git_apply_ceiling_inside_enclosing_repo() -> None:
    """Verify GIT_CEILING_DIRECTORIES=$WORK prevents git apply from walking up to an enclosing .git."""
    p45 = ROOT / "patches/xnu-x1e/0045-x1e-vcputc-panic-trylock.patch"
    sample = (
        "\n" * 1228
        + "void\n"
        + "vcputc_options(char c, __unused bool poll)\n"
        + "{\n"
        + "\tif (gc_initialized && gc_enabled) {\n"
        + "\t\tVCPUTC_LOCK_LOCK();\n"
        + "\t\tif (gc_enabled) {\n"
        + "\t\t\tgc_hide_cursor(gc_x, gc_y);\n"
        + "\t\t\tgc_putchar(c);\n"
        + "\t\t\tgc_show_cursor(gc_x, gc_y);\n"
        + "\t\t}\n"
        + "\t\tVCPUTC_LOCK_UNLOCK();\n"
        + "\t}\n"
        + "}\n"
    )
    with tempfile.TemporaryDirectory() as td:
        repo = Path(td)
        subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
        work = repo / "build/xnu-x1e"
        xnu = work / "xnu"
        vc = xnu / "osfmk/console/video_console.c"
        vc.parent.mkdir(parents=True)
        vc.write_text(sample)

        # Without GIT_CEILING_DIRECTORIES, git walks up to repo/.git and silently skips
        # applying the patch to $WORK/xnu (or fails), leaving video_console.c unpatched.
        subprocess.run(
            ["git", "apply", "-p1", str(p45)],
            cwd=xnu,
            capture_output=True,
            text=True,
        )
        assert "lck_ticket_lock_try(&vcputc_lock, &vconsole_lck_grp)" not in vc.read_text(), (
            "expected bare git apply inside enclosing repo to skip patching without GIT_CEILING_DIRECTORIES"
        )

        # With GIT_CEILING_DIRECTORIES=$WORK, git apply operates strictly on $WORK/xnu.
        r_ceiling = subprocess.run(
            ["bash", "-c", f'GIT_CEILING_DIRECTORIES="{work}" git apply -p1 "{p45}"'],
            cwd=xnu,
            capture_output=True,
            text=True,
        )
        assert r_ceiling.returncode == 0, f"ceiled git apply failed: {r_ceiling.stderr}"
        assert "lck_ticket_lock_try(&vcputc_lock, &vconsole_lck_grp)" in vc.read_text()


def test_build_scripts_and_abi_guards() -> None:
    prep = (ROOT / "tools/stage1-kernel/prepare-tree.sh").read_text()
    build_xnu = (ROOT / "tools/stage1-kernel/build-xnu-x1e.sh").read_text()

    # Syntax check both shell scripts with bash -n.
    for rel in (
        "tools/stage1-kernel/prepare-tree.sh",
        "tools/stage1-kernel/build-xnu-x1e.sh",
    ):
        r = subprocess.run(["bash", "-n", str(ROOT / rel)], capture_output=True, text=True)
        assert r.returncode == 0, f"bash -n failed for {rel}: {r.stderr}"

    # 0043 keeps main's default (enabled=1) in prepare-tree.sh with X1E_ENABLE_0043=0 escape hatch.
    assert 'X1E_ENABLE_0043="${X1E_ENABLE_0043:-1}"' in prep
    assert "0043-x1e-dev-no-assertions.patch" in prep
    assert prep.count('GIT_CEILING_DIRECTORIES="$WORK" git apply') == 4, (
        'prepare-tree.sh must pin GIT_CEILING_DIRECTORIES="$WORK" on both check and apply '
        "for xnu and platform"
    )

    # build-xnu-x1e.sh must detect MACH_ASSERT, PROC_REF_DEBUG, IOASSERT drift & rebuild console objs.
    assert "mach_assert.h" in build_xnu
    assert "proc_ref_debug.h" in build_xnu
    assert "-DIOASSERT=0" in build_xnu
    assert "CFLAGS_DEVELOPMENT" in build_xnu
    assert 'if [ "$WORK/platform" != "$PLAT" ]; then' in build_xnu
    assert "osfmk/${KCONF}/video_console.o" in build_xnu
    assert "osfmk/${KCONF}/serial_console.o" in build_xnu


def _extract_abi_drift_guard() -> str:
    src = (ROOT / "tools/stage1-kernel/build-xnu-x1e.sh").read_text()
    start = src.index("# BEGIN_ABI_DRIFT_GUARD")
    end = src.index("# END_ABI_DRIFT_GUARD") + len("# END_ABI_DRIFT_GUARD")
    return src[start:end]


def _run_abi_drift_guard(
    *,
    legacy_shared_platform: bool,
    want_0043: bool,
    obj_mach_assert: int,
    obj_proc_ref_debug: int,
    obj_makefile_dev_ioassert: int,
    recipe_args: list[str],
) -> tuple[bool, bool, bool, bool, str]:
    """Execute the exact ABI-drift guard snippet from build-xnu-x1e.sh in an isolated temp tree.

    Returns (drift_triggered, sentinel_obj_exists, plat_cpp_exists, plat_obj_exists, stdout).
    """
    guard = _extract_abi_drift_guard()
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        x1e_source = root / "build/xnu-x1e"
        work = x1e_source if legacy_shared_platform else (x1e_source / "26C60")
        t_dir = x1e_source / "xnu"
        plat_dir = x1e_source / "platform"
        obj_dir = work / "obj"
        objdir = obj_dir / "DEVELOPMENT_ARM64_BCM2837"
        dvm = root / "dvm"

        # Source tree config files
        (t_dir / "config").mkdir(parents=True)
        if want_0043:
            master_line = "#  KERNEL_DEV =     [ KERNEL_BASE development config_xnupost ]\n"
            dev_ioassert = 0
        else:
            master_line = "#  KERNEL_DEV =     [ KERNEL_BASE development mach_assert proc_ref_debug ]\n"
            dev_ioassert = 1
        (t_dir / "config/MASTER.arm64.bcm2837").write_text(master_line)

        (t_dir / "iokit/conf").mkdir(parents=True)
        (t_dir / "iokit/conf/Makefile.template").write_text(
            "CFLAGS_RELEASE += -DIOASSERT=0\n"
            f"CFLAGS_DEVELOPMENT += -DIOASSERT={dev_ioassert}\n"
            "CFLAGS_DEBUG += -DIOASSERT=1\n"
        )

        # Platform sources + built .o/.a
        for name in ("ArmDTPlatform", "ArmCpu"):
            (plat_dir / name).mkdir(parents=True)
            (plat_dir / name / f"{name}.cpp").write_text(f"// {name} source\n")
            wp = work / "platform" / name
            wp.mkdir(parents=True, exist_ok=True)
            (wp / f"{name}.o").write_text("obj")
            (wp / f"lib{name}.a").write_text("ar")

        # Existing OBJDIR artifacts
        (objdir / "osfmk/DEVELOPMENT").mkdir(parents=True)
        (objdir / "bsd/DEVELOPMENT").mkdir(parents=True)
        (objdir / "iokit/DEVELOPMENT").mkdir(parents=True)
        (objdir / "osfmk/DEVELOPMENT/mach_assert.h").write_text(
            f"#define MACH_ASSERT {obj_mach_assert}\n"
        )
        (objdir / "bsd/DEVELOPMENT/proc_ref_debug.h").write_text(
            f"#define PROC_REF_DEBUG {obj_proc_ref_debug}\n"
        )
        (objdir / "iokit/DEVELOPMENT/Makefile").write_text(
            "CFLAGS_RELEASE += -DIOASSERT=0\n"
            f"CFLAGS_DEVELOPMENT += -DIOASSERT={obj_makefile_dev_ioassert}\n"
            "CFLAGS_DEBUG += -DIOASSERT=1\n"
        )
        (objdir / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").write_text(
            json.dumps(
                {
                    "directory": str(t_dir),
                    "file": "IOPlatformExpert.cpp",
                    "arguments": recipe_args,
                }
            )
        )
        sentinel = objdir / "osfmk/DEVELOPMENT/sentinel.o"
        sentinel.write_text("keep")

        # Dummy prebuilt iig
        (dvm / "k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT").mkdir(parents=True)
        (dvm / "k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/stub.iig.h").write_text(
            "// iig\n"
        )

        script = (
            "set -euo pipefail\n"
            f'T="{t_dir}"\n'
            f'WORK="{work}"\n'
            f'PLAT="{plat_dir}"\n'
            f'OBJ="{obj_dir}"\n'
            'KCONF="DEVELOPMENT"\n'
            'KCONF_LC="development"\n'
            f'OBJDIR="{objdir}"\n'
            f'DVM="{dvm}"\n'
            + guard
            + "\n"
        )
        r = subprocess.run(["bash", "-c", script], capture_output=True, text=True)
        assert r.returncode == 0, f"guard bash failed: {r.stdout}\n{r.stderr}"
        drift_triggered = "Detected XNU ABI option drift" in r.stdout
        return (
            drift_triggered,
            sentinel.exists(),
            (plat_dir / "ArmDTPlatform/ArmDTPlatform.cpp").exists(),
            (work / "platform/ArmDTPlatform/ArmDTPlatform.o").exists(),
            r.stdout,
        )


def test_abi_drift_guard_execution() -> None:
    # Case 1: legacy (WORK == X1E_SOURCE), 0043=0 (want_ioassert=1), IOPlatformExpert.cpo.json omits
    # -DIOASSERT=1 (real XNU behavior). Must NOT false-trigger drift or delete anything.
    drift, sentinel_ok, cpp_ok, obj_ok, out = _run_abi_drift_guard(
        legacy_shared_platform=True,
        want_0043=False,
        obj_mach_assert=1,
        obj_proc_ref_debug=1,
        obj_makefile_dev_ioassert=1,
        recipe_args=["clang++", "-DDEVELOPMENT=1", "-include", "meta_features.h"],
    )
    assert not drift, f"unexpected false drift when IOPlatformExpert.cpo.json omits -DIOASSERT=1: {out}"
    assert sentinel_ok and cpp_ok and obj_ok

    # Case 2: legacy (WORK == X1E_SOURCE), 0043=0 (want_ioassert=1), stale recipe still has -DIOASSERT=0.
    # MUST trigger drift, purge OBJDIR & built platform .o/.a, and PRESERVE ArmDTPlatform.cpp source.
    drift, sentinel_ok, cpp_ok, obj_ok, out = _run_abi_drift_guard(
        legacy_shared_platform=True,
        want_0043=False,
        obj_mach_assert=1,
        obj_proc_ref_debug=1,
        obj_makefile_dev_ioassert=1,
        recipe_args=["clang++", "-DDEVELOPMENT=1", "-DIOASSERT=0"],
    )
    assert drift, f"expected drift on stale -DIOASSERT=0 recipe: {out}"
    assert not sentinel_ok, "expected OBJDIR purge on drift"
    assert cpp_ok, "legacy drift purge must preserve ArmDTPlatform.cpp source"
    assert not obj_ok, "expected built ArmDTPlatform.o to be removed on drift"

    # Case 3: legacy (0043=1, want_ioassert=0), stale iokit Makefile has BOTH CFLAGS_RELEASE -DIOASSERT=0
    # and CFLAGS_DEVELOPMENT -DIOASSERT=1. Must detect drift and still preserve ArmDTPlatform.cpp.
    drift, sentinel_ok, cpp_ok, obj_ok, out = _run_abi_drift_guard(
        legacy_shared_platform=True,
        want_0043=True,
        obj_mach_assert=0,
        obj_proc_ref_debug=0,
        obj_makefile_dev_ioassert=1,
        recipe_args=["clang++", "-DDEVELOPMENT=1", "-DIOASSERT=0"],
    )
    assert drift and "ioassert(want=0)" in out, f"expected CFLAGS_DEVELOPMENT ioassert drift: {out}"
    assert not sentinel_ok and cpp_ok and not obj_ok

    # Case 4: 26C60 (WORK != X1E_SOURCE, WORK/platform != PLAT), drift removes WORK/platform cleanly
    # while leaving PLAT/ArmDTPlatform/ArmDTPlatform.cpp intact.
    drift, sentinel_ok, cpp_ok, obj_ok, out = _run_abi_drift_guard(
        legacy_shared_platform=False,
        want_0043=True,
        obj_mach_assert=1,
        obj_proc_ref_debug=1,
        obj_makefile_dev_ioassert=1,
        recipe_args=["clang++", "-DDEVELOPMENT=1"],
    )
    assert drift and "mach_assert(want=0)" in out and "iokit_recipe(want_ioassert=0)" in out
    assert not sentinel_ok and cpp_ok and not obj_ok


def main() -> int:
    test_pnnnn_repro_and_0045_fix()
    test_0045_patch_applies_cleanly_to_vcputc_context()
    test_git_apply_ceiling_inside_enclosing_repo()
    test_build_scripts_and_abi_guards()
    test_abi_drift_guard_execution()
    print("PASS: boot-panic 0045 trylock and ABI-drift/git-apply guard tests")
    return 0


if __name__ == "__main__":
    sys.exit(main())
