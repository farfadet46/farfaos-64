#!/usr/bin/env python3
"""make_iso.py -- a bootable UEFI ISO from a FAT boot image (FarfaOS 64).

Usage: make_iso.py EFI.IMG OUT.ISO [--label NAME] [--readme FILE] [--file NAME=PATH]...

No dependency (the CI image has no xorriso). It writes:
  - ISO 9660 (level 1): a root directory with EFIBOOT.IMG (the boot image),
    LISEZMOI.TXT if given, and each --file (an 8.3 upper-case NAME);
  - El Torito: one no-emulation entry for the UEFI platform (0xEF) whose
    image is EFIBOOT.IMG, so firmware boots it from a CD or DVD;
  - an MBR with one partition of type 0xEF over the same bytes, so the same
    file written to a USB stick boots too (UEFI takes an MBR 0xEF partition
    as a system partition).
El Torito counts the image in 512-byte units on 16 bits: the image must be
under 32 MiB (scripts/make-iso.sh keeps it so).
"""
import struct
import sys
import time

SECTOR = 2048


def both16(v):
    return struct.pack('<H', v) + struct.pack('>H', v)


def both32(v):
    return struct.pack('<I', v) + struct.pack('>I', v)


def dstr(s, n):
    """d-characters, space padded."""
    return s.upper().encode('ascii')[:n].ljust(n, b' ')


def rec_date(t):
    return bytes([t.tm_year - 1900, t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, 0])


def vd_date(t):
    return time.strftime('%Y%m%d%H%M%S', t).encode() + b'00' + b'\x00'


def dir_record(name, lba, size, is_dir, t):
    n = len(name)
    length = 33 + n + (33 + n) % 2                 # records have an even length
    r = bytes([length, 0]) + both32(lba) + both32(size) + rec_date(t)
    r += bytes([2 if is_dir else 0, 0, 0]) + both16(1) + bytes([n]) + name
    return r.ljust(length, b'\x00')


def sectors(nbytes):
    return (nbytes + SECTOR - 1) // SECTOR


def main(argv):
    args = argv[1:]
    label, readme = 'FARFAOS64', None
    if '--label' in args:
        i = args.index('--label'); label = args[i + 1]; del args[i:i + 2]
    if '--readme' in args:
        i = args.index('--readme'); readme = args[i + 1]; del args[i:i + 2]
    extra = []
    while '--file' in args:
        i = args.index('--file')
        name, _, path = args[i + 1].partition('=')
        extra.append((name.upper(), path))
        del args[i:i + 2]
    if len(args) != 2:
        sys.stderr.write(__doc__)
        return 2
    efi = open(args[0], 'rb').read()
    if len(efi) % 512 or len(efi) // 512 > 0xFFFF:
        sys.stderr.write('make_iso: the boot image must be a multiple of 512 bytes, under 32 MiB\n')
        return 1
    text = open(readme, 'rb').read() if readme else b''
    t = time.gmtime(int(__import__('os').environ.get('SOURCE_DATE_EPOCH', time.time())))

    # Layout, in 2048-byte sectors.
    PVD, BOOTREC, TERM, LPATH, MPATH, ROOT, CATALOG = 16, 17, 18, 19, 20, 21, 22
    text_lba = 23
    efi_lba = text_lba + max(1, sectors(len(text)))
    nxt = efi_lba + sectors(len(efi))
    placed = []
    for name, path in extra:
        size = __import__('os').path.getsize(path)
        placed.append((name, path, nxt, size))
        nxt += max(1, sectors(size))
    total = (nxt + 31) // 32 * 32 + 32            # room past the files, whole 64 KiB

    files = [(b'EFIBOOT.IMG;1', efi_lba, len(efi))]
    for name, path, lba, size in placed:
        files.append(((name + ';1').encode('ascii'), lba, size))
    if readme:
        files.append((b'LISEZMOI.TXT;1', text_lba, len(text)))
    files.sort()
    root = dir_record(b'\x00', ROOT, SECTOR, True, t) + dir_record(b'\x01', ROOT, SECTOR, True, t)
    for name, lba, size in files:
        root += dir_record(name, lba, size, False, t)
    assert len(root) <= SECTOR
    root = root.ljust(SECTOR, b'\x00')

    path_l = bytes([1, 0]) + struct.pack('<I', ROOT) + struct.pack('<H', 1) + b'\x00\x00'
    path_m = bytes([1, 0]) + struct.pack('>I', ROOT) + struct.pack('>H', 1) + b'\x00\x00'

    pvd = bytearray(SECTOR)
    pvd[0:8] = b'\x01CD001\x01\x00'
    pvd[8:40] = dstr('', 32)
    pvd[40:72] = dstr(label, 32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(SECTOR)
    pvd[132:140] = both32(len(path_l))
    pvd[140:144] = struct.pack('<I', LPATH)
    pvd[148:152] = struct.pack('>I', MPATH)
    pvd[156:190] = dir_record(b'\x00', ROOT, SECTOR, True, t)
    pvd[190:318] = dstr('', 128)
    pvd[318:446] = dstr('FARFAOS 64', 128)
    pvd[446:574] = dstr('', 128)
    pvd[574:702] = dstr('FARFAOS 64 SCRIPTS/MAKE-ISO.SH', 128)
    pvd[702:813] = dstr('', 111)
    pvd[813:830] = vd_date(t)
    pvd[830:847] = vd_date(t)
    pvd[847:864] = b'0' * 16 + b'\x00'
    pvd[864:881] = b'0' * 16 + b'\x00'
    pvd[881] = 1

    bootrec = bytearray(SECTOR)
    bootrec[0:7] = b'\x00CD001\x01'
    bootrec[7:39] = b'EL TORITO SPECIFICATION'.ljust(32, b'\x00')
    bootrec[71:75] = struct.pack('<I', CATALOG)

    term = bytearray(SECTOR)
    term[0:7] = b'\xffCD001\x01'

    # Boot catalog: validation entry (UEFI), then the default entry.
    val = bytearray(32)
    val[0] = 1
    val[1] = 0xEF
    val[4:28] = b'FARFAOS 64'.ljust(24, b'\x00')
    val[30], val[31] = 0x55, 0xAA
    s = sum(struct.unpack('<16H', bytes(val))) & 0xFFFF
    val[28:30] = struct.pack('<H', (-s) & 0xFFFF)
    ent = bytearray(32)
    ent[0] = 0x88                                  # bootable
    ent[1] = 0                                     # no emulation
    ent[6:8] = struct.pack('<H', len(efi) // 512)
    ent[8:12] = struct.pack('<I', efi_lba)
    catalog = bytes(val + ent).ljust(SECTOR, b'\x00')

    # MBR: one 0xEF partition over EFIBOOT.IMG (512-byte LBAs).
    mbr = bytearray(512)
    start, count = efi_lba * 4, len(efi) // 512
    part = bytes([0x00, 0xFE, 0xFF, 0xFF, 0xEF, 0xFE, 0xFF, 0xFF]) + struct.pack('<II', start, count)
    mbr[446:462] = part
    mbr[440:444] = struct.pack('<I', int(time.mktime(t)) & 0xFFFFFFFF)
    mbr[510], mbr[511] = 0x55, 0xAA

    with open(args[1], 'wb') as f:
        f.write(bytes(mbr).ljust(16 * SECTOR, b'\x00'))
        for blk in (pvd, bootrec, term, path_l, path_m, root, catalog):
            f.write(bytes(blk).ljust(SECTOR, b'\x00'))
        f.write(text.ljust(max(1, sectors(len(text))) * SECTOR, b'\x00'))
        f.write(efi.ljust(sectors(len(efi)) * SECTOR, b'\x00'))
        for name, path, lba, size in placed:
            f.seek(lba * SECTOR)
            with open(path, 'rb') as src:
                while True:
                    buf = src.read(1 << 20)
                    if not buf:
                        break
                    f.write(buf)
        f.truncate(total * SECTOR)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
