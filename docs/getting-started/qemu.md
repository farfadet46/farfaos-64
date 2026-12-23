# Running FarfaOS 64 in QEMU

QEMU is the fastest way to run FarfaOS 64. It supports UEFI boot via OVMF
firmware and AHCI storage out of the box.

> [!IMPORTANT]
> **Running the March 2026 demo (`v26.3.18-alpha.821`)? Use 1 CPU.** In the QEMU command below, change `-smp 2` to `-smp 1`, or set 1 vCPU in virt-manager. Tested on QEMU 10.2 with KVM and with software emulation (TCG). To keep 2 CPUs instead, replace the `-device ahci` and `-device ide-hd` lines with `-device virtio-blk-pci,drive=disk,disable-modern=on`. With 2 or more CPUs and an AHCI (SATA) disk, that build stops at "Timer: sleeping 1 second" ([issue 6](https://github.com/rizonesoft/impossible-os/issues/6)). Later builds boot with several CPUs.

---

## Prerequisites

### Ubuntu / Debian / WSL 2

```bash
sudo apt install qemu-system-x86 ovmf
```

### Fedora

```bash
sudo dnf install qemu-system-x86 edk2-ovmf
```

### Arch Linux

```bash
sudo pacman -S qemu-system-x86 edk2-ovmf
```

### macOS (Homebrew)

```bash
brew install qemu
```

> [!NOTE]
> On macOS, OVMF firmware is bundled with QEMU. No separate install needed.

---

## Quick Start

UEFI firmware comes in two files: a read-only CODE file and a VARS file where the firmware keeps its settings. Give QEMU your own copy of VARS, then pass both as pflash drives (the paths below are Ubuntu and Debian; other distros are in [Common OVMF Paths](#common-ovmf-paths)):

```bash
cp /usr/share/OVMF/OVMF_VARS_4M.fd ./OVMF_VARS.fd

qemu-system-x86_64 \
    -machine q35 \
    -smp 2 \
    -m 2G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file=./OVMF_VARS.fd \
    -drive if=none,id=disk,file=system-disk.img,format=raw \
    -device ahci,id=ahci \
    -device ide-hd,drive=disk,bus=ahci.0 \
    -serial file:serial.log
```

`-smp` is the number of CPUs: use `-smp 1` for the March 2026 demo. On Linux, add `-accel kvm -cpu host` to run at full speed.

Older guides use `-bios /usr/share/OVMF/OVMF_CODE.fd`. Current Ubuntu releases no longer ship that file, so QEMU reports that it cannot find the firmware. Use the `_4M` files above.

The project's interactive launchers (`bash scripts/build.sh run`, `bash scripts/run-qemu.sh`, `make run`) default to a 1920x1080 display with `gtk,zoom-to-fit=on`, so the QEMU window fits your screen. Override with `QEMU_RES=1280x720 bash scripts/build.sh run` or `--res 2560x1440` on `run-qemu.sh` (the display backend itself can be overridden with `QEMU_DISPLAY`). The launchers prefer the `_4M` firmware pair and fall back to the plain `OVMF_CODE.fd` / `OVMF_VARS.fd` pair when only those are installed.

---

## Live ISO

Every build also writes `build/farfaos64.iso` (`bash scripts/make-iso.sh`), and each release publishes it. The ISO boots the same system with no disk at all: the whole C: drive is loaded into memory, so everything works but nothing is kept after shutdown. It boots with UEFI only, from a CD or DVD, from a USB stick (write it whole, for example with `dd`, Rufus in DD mode or Ventoy), or in a virtual machine. Give the machine at least 1 GiB of RAM.

```bash
cp /usr/share/OVMF/OVMF_VARS_4M.fd ./OVMF_VARS.fd

qemu-system-x86_64 \
    -machine q35 \
    -smp 2 \
    -m 2G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file=./OVMF_VARS.fd \
    -drive if=none,id=cd,file=farfaos64.iso,format=raw,media=cdrom,readonly=on \
    -device ahci,id=ahci \
    -device ide-cd,drive=cd,bus=ahci.0 \
    -serial file:serial.log
```

In VirtualBox, VMware or Hyper-V, enable EFI in the machine's settings and mount the ISO as an optical drive.

To install FarfaOS 64 on the machine, open **Installer** on the live desktop: it lists the machine's disks, asks for confirmation (the chosen disk is erased), builds a 768 MiB system disk on it from memory (the build's disk layout, its kernel and the live C:, from which the installer removes itself), and offers to restart. It reads nothing from the boot media, so it works however the ISO was booted, Ventoy included. To try it in QEMU, add an empty disk next to the ISO (`truncate -s 2G disk.img`, then `-drive if=none,id=hd,file=disk.img,format=raw -device ide-hd,drive=hd,bus=ahci.1`), install, then boot `disk.img` alone.

---

## virt-manager (libvirt)

1. Create a new VM, choose **Import existing disk image** and select `system-disk.img`.
2. For the operating system, pick **Generic** or **Generic Linux**, not Windows 11. The Windows 11 template adds Hyper-V enlightenments, a TPM and Secure Boot, and disables HPET.
3. Tick **Customize configuration before install**. Under **Overview**, set Chipset to **Q35** and Firmware to the UEFI entry **without** `secboot` in its name.
4. Under the disk, set the bus to **SATA** (AHCI).
5. Under **CPUs**, set 1 vCPU for the March 2026 demo. Under **Memory**, set 2048 MiB.
6. Add a **Serial** device with **Device type: Output to a file**, so the boot log is saved if anything goes wrong.

## Recommended Settings

| Setting | Value | Why |
|---------|-------|-----|
| RAM | `-m 2G` | The smallest size a boot was measured at is `-m 96M` (KVM and TCG, 2026-11-24). Builds from before that date halt at 1 GiB or less |
| CPUs | `-smp 2` | Use `-smp 1` for the March 2026 demo |
| Storage | AHCI (`-device ahci`) | FarfaOS 64 uses AHCI DMA -- no IDE/PIO |
| Firmware | OVMF CODE + VARS (`-drive if=pflash`) | UEFI required -- legacy BIOS will NOT boot |
| Display | Default SDL or `-display gtk` | VGA framebuffer via GOP |
| Serial | `-serial file:serial.log` | Captures boot log for debugging |
| Network | `-netdev user,id=net0 -device rtl8139,netdev=net0` | RTL8139 driver (`e1000`, `e1000e` or `igb` instead: the Intel driver) |

---

## Common OVMF Paths

| Distro | CODE file | VARS file to copy |
|--------|-----------|-------------------|
| Ubuntu 22.04+ / Debian 12+ | `/usr/share/OVMF/OVMF_CODE_4M.fd` | `/usr/share/OVMF/OVMF_VARS_4M.fd` |
| Fedora | `/usr/share/edk2/ovmf/OVMF_CODE.fd` | `/usr/share/edk2/ovmf/OVMF_VARS.fd` |
| Arch | `/usr/share/edk2/x64/OVMF_CODE.4m.fd` | `/usr/share/edk2/x64/OVMF_VARS.4m.fd` |
| macOS (Homebrew) | `$(brew --prefix)/share/qemu/edk2-x86_64-code.fd` | `$(brew --prefix)/share/qemu/edk2-i386-vars.fd` |

File names change between distro releases. If a path is missing, list what your package installed: `ls /usr/share/OVMF /usr/share/edk2/*/`.

---

## Full Example (Networking + VirtIO Tablet)

```bash
qemu-system-x86_64 \
    -machine q35 \
    -smp 2 \
    -m 2G \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
    -drive if=pflash,format=raw,file=./OVMF_VARS.fd \
    -drive if=none,id=disk,file=system-disk.img,format=raw \
    -device ahci,id=ahci \
    -device ide-hd,drive=disk,bus=ahci.0 \
    -netdev user,id=net0 \
    -device rtl8139,netdev=net0 \
    -device virtio-tablet-pci \
    -serial file:serial.log \
    -display gtk
```

---

## Troubleshooting

| Issue | Solution |
|-------|----------|
| "Could not open" the firmware file | The path is wrong for your distro; see [Common OVMF Paths](#common-ovmf-paths) |
| Black screen | Verify both OVMF files exist and that the VARS copy is writable |
| Boot stops at "Timer test (1s sleep)" | On the March 2026 demo: use 1 CPU (`-smp 1`). On a later build: attach `serial.log` to an issue |
| "HHDM: identity vs direct-map readback mismatch" | On a build from before 2026-11-24, the VM has 1 GiB of RAM or less: use `-m 2G` or a newer build. On a newer build, the loader found its memory map wrong: open an issue with the build and `serial.log` |
| No disk detected | Must use `-device ahci` + `-device ide-hd`. Legacy `-hda` won't work |
| Mouse stuck in corner | Add `-device virtio-tablet-pci` for absolute positioning |
| Kernel panic on boot | Check `serial.log` for the full stack trace |
| "No bootable device" | UEFI requires GPT + EFI System Partition. Verify disk image integrity |
