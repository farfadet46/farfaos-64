#!/usr/bin/env bash
# make-iso.sh -- build/farfaos64.iso, a bootable live image of FarfaOS 64.
#
# Usage: bash scripts/make-iso.sh [DISK] [ISO]
#   DISK  the system disk to take the system from (default build/system-disk.img)
#   ISO   the image to write (default build/farfaos64.iso)
#
# scripts/build.sh runs it after the system disk, on every build.
#
# UEFI only (like the system disk). The ISO carries one FAT boot image, as
# El Torito for CDs and DVDs and as an MBR partition for USB sticks, so the
# same file can be burned, written to a stick or given to a virtual machine.
# On it:
#   - the loader and the kernel, copied from the system disk's ESP;
#   - resources/boot/boot.conf;
#   - \boot\live.img: the whole C: volume, built from build/sysroot, in
#     1 MiB LZ4 chunks (include/boot/live_image.h), so the boot image stays
#     well under the 32 MiB El Torito can describe;
#   - a boot.conf that has the loader read live.img into memory (initrd=).
# With no system disk, the kernel unpacks that image and mounts it as C: from
# RAM (src/kernel/fs/partition.c, mount_live_root): everything works, nothing
# is kept after shutdown. The live desktop has "Installer"
# (resources/live/installeur.lua, src/desktop/installer.c): from memory only
# (whatever booted the ISO: a CD, a stick, Ventoy), it writes the disk
# skeleton (\boot\install.skl), kernel.exe (both loaded as module=) and the
# live C: (without the installer) onto a disk of the PC. Needs mtools, python3 and a host C compiler, like
# the system disk; no xorriso (tools/farfaos/make_iso.py writes the ISO).
set -euo pipefail

cd "$(dirname "$0")/.."
DISK="${1:-build/system-disk.img}"
ISO="${2:-build/farfaos64.iso}"
WORK="build/iso"
HOST_CC="${HOST_CC:-cc}"

for tool in mformat mcopy python3 "${HOST_CC%% *}"; do
    command -v "$tool" >/dev/null 2>&1 || { echo "make-iso: $tool missing (bash scripts/setup-deps.sh)" >&2; exit 1; }
done
[ -f "$DISK" ] && [ -f "$DISK.info" ] || { echo "make-iso: $DISK (and its .info) missing: build first" >&2; exit 1; }
# What the installer writes besides the live C:: the disk's skeleton, made
# when the disk was, before any VM booted it (Makefile, system-disk recipe).
SKEL="${DISK%.img}.skl"
[ -f "$SKEL" ] || { echo "make-iso: $SKEL missing: build the system disk again" >&2; exit 1; }
# The live C: has the size of an IXFS slot: the installer copies it into both.
SLOT_SIZE=$(. "$DISK.info"; echo "$IXFS_SIZE")
[ -d build/sysroot ] && [ -x build/tools/mkfs-ixfs ] \
    || { echo "make-iso: build/sysroot or mkfs-ixfs missing" >&2; exit 1; }

rm -rf "$WORK"
mkdir -p "$WORK/esp"

# 1. The loader, the kernel and the rest of the ESP, as the disk has them.
EFI_OFFSET=$(. "$DISK.info"; echo "$EFI_OFFSET")
mcopy -s -n -i "$DISK@@$EFI_OFFSET" ::/ "$WORK/esp/"
[ -f "$WORK/esp/EFI/BOOT/BOOTX64.EFI" ] && [ -f "$WORK/esp/boot/kernel.exe" ] \
    || { echo "make-iso: the system disk's ESP has no loader or kernel" >&2; exit 1; }

# 2. The C: volume: the system's files plus the installer (the live system
#    only: it deletes itself from what it installs), the size of an IXFS
#    slot, compressed (its free space costs nothing).
cp -a build/sysroot "$WORK/sysroot"
rm -rf "$WORK/sysroot/FarfaOS/Tests"          # the test programs: 4 MiB nobody runs there
mkdir -p "$WORK/sysroot/FarfaOS/Live"
python3 tools/farfaos/farfapack.py resources/live/installeur.lua \
    "$WORK/sysroot/FarfaOS/Live/installeur.fapp" >/dev/null
build/tools/mkfs-ixfs -o "$WORK/live.ixfs" -s "$SLOT_SIZE" -l "FarfaOS 64" \
    --populate "$WORK/sysroot" >/dev/null
LIVE_MB=$(( SLOT_SIZE / 1048576 ))
$HOST_CC -O2 -o build/tools/make-live-image tools/make-live-image.c \
    src/libs/lz4/lz4.c src/libs/lz4/lz4hc.c
build/tools/make-live-image "$WORK/live.ixfs" "$WORK/esp/boot/live.img"

# 3. boot.conf: the one in the sources (the disk's may carry a test run's
#    patch, scripts/patch-boot-conf.sh), with the live image to load.
CONF="$WORK/esp/EFI/FarfaOS/boot.conf"
mkdir -p "$(dirname "$CONF")"
grep -v '^initrd=' resources/boot/boot.conf > "$CONF"
printf '\n# Live ISO (scripts/make-iso.sh): C: is this image, in RAM.\ninitrd=\\boot\\live.img\n' >> "$CONF"
# The installer's: kernel.exe as a file, and the disk skeleton.
printf 'module=\\boot\\kernel.exe\nmodule=\\boot\\install.skl\n' >> "$CONF"
cp "$SKEL" "$WORK/esp/boot/install.skl"

# 4. The FAT boot image: the files plus 2 MiB, at least 16 MiB. FAT12/16:
#    under 32 MiB a valid FAT32 is impossible (it needs 65525 clusters), and
#    UEFI allows FAT12/16 on removable media (the loader checks it).
ESP_MB=$(( ( $(du -sk "$WORK/esp" | cut -f1) + 1023 ) / 1024 + 2 ))
[ "$ESP_MB" -ge 16 ] || ESP_MB=16
[ "$ESP_MB" -le 31 ] || { echo "make-iso: the boot image needs ${ESP_MB} MiB (31 at most)" >&2; exit 1; }
truncate -s "${ESP_MB}M" "$WORK/efi.img"
mformat -i "$WORK/efi.img" -v FARFAOS64 ::
mcopy -s -i "$WORK/efi.img" "$WORK/esp/"* ::/

# 5. The ISO.
printf '%s\r\n' "FarfaOS 64 - image live" "" \
    "Demarrage UEFI uniquement (CD, DVD, cle USB ou machine virtuelle)." \
    "Le systeme tourne entierement en memoire : les changements sont perdus" \
    "a l'arret. Prevoir au moins 2 Go de RAM." > "$WORK/LISEZMOI.TXT"
rm -f "$ISO.new"
python3 tools/farfaos/make_iso.py "$WORK/efi.img" "$ISO.new" --label FARFAOS64 --readme "$WORK/LISEZMOI.TXT"
mv -f "$ISO.new" "$ISO"
rm -rf "$WORK"
echo "[ISO] $ISO ($(( $(stat -c %s "$ISO") / 1048576 )) MiB, C: live ${LIVE_MB} MiB)"
