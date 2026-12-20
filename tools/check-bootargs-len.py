#!/usr/bin/env python3
"""Validate that UniXNU entry boot-args fit within XNU BOOT_LINE_LENGTH (1024 bytes incl. NUL)."""
import re
import sys
from pathlib import Path

MAX_BOOTARGS_BYTES = 1023  # XNU BOOT_LINE_LENGTH (1024) minus trailing NUL


def parse_entries(text: str):
    try:
        import tomllib
        data = tomllib.loads(text)
        entries = []
        for idx, entry in enumerate(data.get("entry", []), 1):
            if "args" in entry and isinstance(entry["args"], str):
                entries.append((str(entry.get("id") or f"entry-{idx}"), entry["args"]))
        return entries
    except ModuleNotFoundError:
        pass

    entries = []
    cur_id = None
    in_entry = False
    idx = 0
    for raw in text.splitlines():
        line = raw.strip()
        if line == "[[entry]]":
            in_entry = True
            idx += 1
            cur_id = f"entry-{idx}"
            continue
        if line.startswith("["):
            in_entry = False
            continue
        if not in_entry:
            continue
        m_id = re.match(r'^id\s*=\s*"([^"]*)"', line)
        if m_id:
            cur_id = m_id.group(1)
            continue
        m_args = re.match(r'^args\s*=\s*"(.*)"$', line)
        if m_args:
            val = m_args.group(1).replace('\\"', '"').replace("\\\\", "\\")
            entries.append((cur_id, val))
    return entries


def check_file(path: Path, max_bytes: int = MAX_BOOTARGS_BYTES):
    text = path.read_text(encoding="utf-8")
    entries = parse_entries(text)
    if not entries:
        raise ValueError(f"{path}: no [[entry]] with args found")
    errors = []
    max_seen = 0
    for entry_id, args in entries:
        nbytes = len(args.encode("utf-8"))
        if nbytes > max_seen:
            max_seen = nbytes
        if nbytes > max_bytes:
            errors.append(
                f"{path}: entry '{entry_id}' args is {nbytes} bytes (limit {max_bytes}; XNU BOOT_LINE_LENGTH=1024)"
            )
    return len(entries), max_seen, errors


def main(argv=None) -> int:
    args = argv if argv is not None else sys.argv[1:]
    target = Path(args[0]) if args else Path(__file__).resolve().parents[1] / "config" / "unixnu.toml"
    count, max_seen, errors = check_file(target)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    print(f"OK: {target.name}: {count} entries checked, max {max_seen}/{MAX_BOOTARGS_BYTES} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
