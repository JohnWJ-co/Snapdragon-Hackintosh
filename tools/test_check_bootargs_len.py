#!/usr/bin/env python3
"""Host unit tests for tools/check-bootargs-len.py."""
import importlib.util
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("check_bootargs_len", ROOT / "tools" / "check-bootargs-len.py")
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def test_repo_unixnu_toml():
    count, max_seen, errors = MOD.check_file(ROOT / "config" / "unixnu.toml")
    assert count >= 3, f"expected >= 3 entries, got {count}"
    assert not errors, f"unexpected errors: {errors}"
    assert 0 < max_seen <= MOD.MAX_BOOTARGS_BYTES


def test_boundary_1023_vs_1024():
    with tempfile.TemporaryDirectory() as td:
        p_ok = Path(td) / "ok.toml"
        p_ok.write_text(
            '[[entry]]\nid = "edge-ok"\nargs = "' + ("a" * 1023) + '"\n',
            encoding="utf-8",
        )
        count, max_seen, errors = MOD.check_file(p_ok)
        assert count == 1 and max_seen == 1023 and not errors

        p_bad = Path(td) / "bad.toml"
        p_bad.write_text(
            '[[entry]]\nid = "edge-bad"\nargs = "' + ("a" * 1024) + '"\n',
            encoding="utf-8",
        )
        count, max_seen, errors = MOD.check_file(p_bad)
        assert count == 1 and max_seen == 1024 and len(errors) == 1
        assert "edge-bad" in errors[0] and "1024 bytes" in errors[0]


if __name__ == "__main__":
    test_repo_unixnu_toml()
    test_boundary_1023_vs_1024()
    print("test_check_bootargs_len: PASS")
