#!/usr/bin/env python3
"""Give every self-built kext in the collection an LC_UUID that follows from its contents.

The kext linker derives the UUID from the bundle, so a rebuilt driver keeps the one it had. macOS files the log strings of a kext
under its UUID and reads them again from there: after booting a new collection `log show` decodes the messages of a changed driver
with the strings of the old one and prints "<decode: mismatch for ...>" or, worse, another message. Apple's kexts and the kernel are
left alone. The collection is not signed, and nothing else in it refers to these UUIDs. Idempotent.

Usage: kc_member_uuids.py <kc.macho>
"""
import hashlib
import struct
import sys
from pathlib import Path

LC_SEGMENT_64 = 0x19
LC_UUID = 0x1B
LC_FILESET_ENTRY = 0x80000035


def commands(data, start):
    ncmds, = struct.unpack_from("<I", data, start + 16)
    at = start + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, at)
        if size < 8:
            sys.exit("kc_member_uuids: malformed load command")
        yield cmd, at, size
        at += size


def content_uuid(data, start):
    """The offset of a member's UUID, the UUID it has and the one its segments give. __LINKEDIT is shared by the whole collection."""
    at = next((at + 8 for cmd, at, _ in commands(data, start) if cmd == LC_UUID), None)
    if at is None:
        return None
    digest = hashlib.sha256()
    for cmd, seg, _ in commands(data, start):
        if cmd != LC_SEGMENT_64:
            continue
        name = data[seg + 8:seg + 24]
        fileoff, filesize = struct.unpack_from("<QQ", data, seg + 40)
        if name.rstrip(b"\0") == b"__LINKEDIT":
            continue
        contents = bytearray(data[fileoff:fileoff + filesize])
        if fileoff <= at < fileoff + filesize:
            contents[at - fileoff:at - fileoff + 16] = bytes(16)
        digest.update(name + struct.pack("<Q", filesize) + contents)
    new = bytearray(digest.digest()[:16])
    new[6] = new[6] & 0x0F | 0x80  # RFC 9562 version 8, variant 10
    new[8] = new[8] & 0x3F | 0x80
    return at, bytes(data[at:at + 16]), bytes(new)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = Path(sys.argv[1])
    data = bytearray(path.read_bytes())
    magic, cputype, _, filetype = struct.unpack_from("<4I", data, 0)
    if magic != 0xFEEDFACF or cputype != 0x0100000C or filetype != 12:
        sys.exit("kc_member_uuids: not an arm64 MH_FILESET")
    changed = members = 0
    for cmd, at, size in list(commands(data, 0)):
        if cmd != LC_FILESET_ENTRY:
            continue
        fileoff, name_off = struct.unpack_from("<QI", data, at + 16)
        name = bytes(data[at + name_off:at + size]).split(b"\0", 1)[0].decode()
        if name.startswith("com.apple."):
            continue
        found = content_uuid(data, fileoff)
        if found is None:
            sys.exit(f"kc_member_uuids: {name} has no LC_UUID")
        members += 1
        offset, old, new = found
        if old != new:
            data[offset:offset + 16] = new
            changed += 1
    if changed:
        path.write_bytes(data)
    print(f"kc_member_uuids: {changed} of {members} self-built kexts updated")


if __name__ == "__main__":
    main()
