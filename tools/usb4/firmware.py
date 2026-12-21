#!/usr/bin/env python3
"""只读提取 U0 核对过的 1.0.4458.2600 固件。输出仅供本机使用。"""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEST = ROOT / 'build/usb4/x1e-usb4-uc.bin'
OFFSET = 0x4B9C0
SIZE = 40816
DIGEST = 'cd4f5929b51f2dbb0b583693ff8d024521c87f0d2e45c7adc142fed976650b99'


def verified(image):
    if len(image) != SIZE:
        raise ValueError('固件长度不符')
    cursor = 0
    for address, words in ((0, 7840), (0x8000, 2360)):
        if struct.unpack_from('<II', image, cursor) != (address, words):
            raise ValueError(f'固件段头不符，偏移 0x{cursor:x}')
        cursor += 8 + 4 * words
    if cursor != SIZE or hashlib.sha256(image).hexdigest() != DIGEST:
        raise ValueError('拒绝未知固件 SHA-256')
    return image


def extract(stream):
    head = stream.read(OFFSET)
    if len(head) != OFFSET or head[:2] != b'MZ':
        raise ValueError('不是预期的 Windows 驱动')
    return verified(stream.read(SIZE))


def save(image):
    verified(image)
    if DEST.parent.resolve() != DEST.parent or DEST.is_symlink():
        raise ValueError('拒绝符号链接输出')
    DEST.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=DEST.parent, delete=False) as tmp:
        try:
            tmp.write(image)
            tmp.flush()
            os.fsync(tmp.fileno())
            os.replace(tmp.name, DEST)
        finally:
            Path(tmp.name).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('driver', help='只读挂载下的 QcUsb4Filter8380.sys，或 - 从标准输入读取')
    parser.add_argument('--check-only', action='store_true')
    args = parser.parse_args()
    try:
        if args.driver == '-':
            image = extract(sys.stdin.buffer)
        else:
            with open(args.driver, 'rb') as src:
                image = extract(src)
        if not args.check_only:
            save(image)
        print('校验通过', SIZE, DIGEST, '仅检查' if args.check_only else DEST)
    except (OSError, ValueError) as exc:
        parser.exit(1, f'未提取：{exc}\n')


if __name__ == '__main__':
    main()
