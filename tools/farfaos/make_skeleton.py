#!/usr/bin/env python3
"""make_skeleton.py -- the live installer's disk skeleton (include/boot/live_image.h).

Usage: make_skeleton.py DISK.img DISK.info KERNEL.exe PACKER OUT.skl

DISK is the system disk just built (never booted); DISK.info its offsets
(make-system-disk). The IXFS slots and every copy of KERNEL (the ESP's
boot\\kernel.exe and the recovery partition's kernel.bak, which must each be
stored in one piece, as mcopy does on a fresh FAT) are zeroed in a copy, the
copy is packed with PACKER (build/tools/make-live-image), and the trailer
saying where the kernel and the slots go is appended.
"""
import os
import shutil
import struct
import subprocess
import sys


def fnv64_fast(data):
    h = 0xcbf29ce484222325
    p = 0x100000001b3
    m = 0xFFFFFFFFFFFFFFFF
    for b in memoryview(data):
        h = ((h ^ b) * p) & m
    return h


def main(argv):
    if len(argv) != 6:
        sys.stderr.write(__doc__)
        return 2
    disk, info, kernel_path, packer, out = argv[1:]
    env = {}
    for line in open(info):
        if '=' in line:
            k, v = line.strip().split('=', 1)
            env[k] = int(v)
    kernel = open(kernel_path, 'rb').read()
    size = os.path.getsize(disk)
    tmp = out + '.disk'
    shutil.copyfile(disk, tmp)
    fills = []
    with open(tmp, 'r+b') as f:
        for start, length in ((env['EFI_OFFSET'], env['EFI_SIZE']), (env['RECOVERY_OFFSET'], env['RECOVERY_SIZE'])):
            f.seek(start)
            region = f.read(length)
            at = region.find(kernel)
            if at < 0:
                sys.stderr.write('make_skeleton: kernel.exe not found in one piece at %d\n' % start)
                return 1
            fills.append(start + at)
            f.seek(start + at)
            f.write(b'\0' * len(kernel))
        slots = [(env['IXFS_OFFSET'], env['IXFS_SIZE']), (env['IXFS_B_OFFSET'], env['IXFS_B_SIZE'])]
        zero = b'\0' * (1 << 20)
        for off, length in slots:
            f.seek(off)
            left = length
            while left:
                n = min(left, len(zero))
                f.write(zero[:n])
                left -= n
    subprocess.check_call([packer, tmp, out])
    os.remove(tmp)
    trailer = struct.pack('<IIQ2Q2QQQII4Q', 0x4c454b53, 1, size,
                          slots[0][0], slots[1][0], slots[0][1], slots[1][1],
                          len(kernel), fnv64_fast(kernel), len(fills), 0,
                          *(fills + [0] * (4 - len(fills))))
    with open(out, 'ab') as f:
        f.write(trailer)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
