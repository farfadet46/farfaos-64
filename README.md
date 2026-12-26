<!-- FarfaOS 64 -->
<div align="center">

<img src="resources/logo/os_logo_128.png" alt="Logo FarfaOS 64" width="96">

# FarfaOS 64

**Un système d'exploitation bâti à partir d'Impossible OS, aux couleurs de [FarfaOS](https://github.com/farfadet46/FARFAOS)** (le système 32 bits d'origine) : bureau à barre centrée en français, Explorateur de fichiers, navigateur web, Bloc-notes, Gestionnaire des tâches, et une pile réseau TCP/DNS/HTTP portée dans le noyau 64 bits.

[![CI](https://github.com/farfadet46/farfaos-64/actions/workflows/farfa-ci.yml/badge.svg?branch=main)](https://github.com/farfadet46/farfaos-64/actions/workflows/farfa-ci.yml)
[![Release](https://github.com/farfadet46/farfaos-64/actions/workflows/farfa-release.yml/badge.svg)](https://github.com/farfadet46/farfaos-64/actions/workflows/farfa-release.yml)
[![Latest release](https://img.shields.io/github/v/release/farfadet46/farfaos-64?include_prereleases&sort=date&label=release)](https://github.com/farfadet46/farfaos-64/releases)
[![Last commit](https://img.shields.io/github/last-commit/farfadet46/farfaos-64?label=last%20commit)](https://github.com/farfadet46/farfaos-64/commits/main)
[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)
[![x86-64](https://img.shields.io/badge/arch-x86--64-0078D4)](#architecture)
[![UEFI](https://img.shields.io/badge/boot-UEFI-00979D)](docs/boot/boot-protocol.md)

<br>

<img src="resources/brand/farfa-desktop-preview.jpg" alt="Bureau FarfaOS 64 : menu Démarrer centré ouvert, applications épinglées en français" width="860">

<sub>Bureau FarfaOS 64 (1920x1080) : menu Démarrer centré et applications épinglées en français, sur le fond d’écran « Lueur » (existent aussi « Aurore » et « Crépuscule », en clair et en sombre — Paramètres › Personnalisation).</sub>

</div>

## Télécharger FarfaOS 64

La dernière version est sur la page [Releases](https://github.com/farfadet46/farfaos-64/releases). Chaque release contient :

- **`system-disk.img`** — image disque GPT brute, pour QEMU (`make run-only` depuis les sources, ou le guide dans l'archive) ou une clé USB ;
- **`SHA256SUMS`** — empreintes SHA-256 des images, à vérifier avec `sha256sum -c SHA256SUMS` ;
- une archive `.zip` regroupant images, guide QEMU et journal de build.

Les releases sont publiées depuis un tag `farfa-vX.Y.Z` (workflow [`.github/workflows/farfa-release.yml`](.github/workflows/farfa-release.yml) : build complet, tests QEMU headless, reconstruction au propre, puis publication). La CI de chaque commit ([`farfa-ci.yml`](.github/workflows/farfa-ci.yml)) se limite à la compilation complète (pas de boot QEMU) ; les tests headless (`bash scripts/test.sh`, soit `make test`) se lancent en local et bloquent la publication d'une release. Le lint complet (`scripts/lint.sh`) n'est pas encore une gate CI : les contrôles documentaires, eux, passent (`python3 scripts/site/build.py --check`, avec `project.json` aligné sur le fork) — reste à valider le lint complet en CI avant de le réactiver dans `farfa-ci.yml`.

## Construire et lancer

```bash
git clone https://github.com/farfadet46/farfaos-64.git
cd farfaos-64
bash scripts/setup.sh          # installe la toolchain (clang-19, NASM, QEMU…)
bash scripts/build.sh run      # build, puis démarrage dans QEMU
bash scripts/build.sh          # build seul (image : build/system-disk.img)
```

## Ajouts FarfaOS 64

- **Réseau** : TCP client (porté de FarfaOS), résolveur DNS, client HTTP/1.1, correction du pilote RTL8139 (`src/kernel/net/tcp.c`, `dns.c`, `http.c`, `url.c`).
- **Style FarfaOS** : logo, fonds d'écran Lueur / Aurore / Crépuscule (`tools/farfaos/genbrand.py`), barre des tâches centrée, menu Démarrer centré façon maquette (`src/desktop/shell.c`) avec recherche, grille « Épinglées », « Recommandés » et applications épinglées ; interface en français, horloge 24 h, texte UTF-8, icônes FarfaOS (`tools/farfaos/genicons64.py`).
- **Applications** (menu Démarrer), sur une couche « fenêtres d'application » (`src/desktop/appwin.c`) : **Explorateur de fichiers** (nouveau dossier/fichier, couper/copier/coller, renommer F2, Supprimer vers la **Corbeille** avec Restaurer/Vider, suppression définitive Maj+Suppr, sélection multiple, menu clic droit, Propriétés ; copies en tâche de fond — `src/desktop/apps/fileops.c`) et **Navigateur** web (HTTP, fichiers locaux, moteur HTML maison `src/desktop/apps/html.c`).
- **Paramètres** (`src/desktop/apps/settings.c`) : Système, Personnalisation (fond d'écran à chaud, couleur d'accentuation), Réseau et Internet, Heure et langue (fuseau horaire, **clavier français AZERTY** avec AltGr et accents ^ ¨), Stockage, À propos.
- **Gestionnaire des tâches** (`src/desktop/apps/taskmgr.c`, Ctrl+Maj+Échap) et **fenêtres redimensionnables** par les bords et les coins.
- **Bloc-notes** (`src/desktop/apps/notepad.c`) : éditeur UTF-8 (fins de ligne Windows conservées, numéros de ligne, annuler/rétablir, rechercher, indentation automatique, confirmation avant fermeture d'un document modifié).
- **Registre persisté sur disque** (`C:\FarfaOS\System\Config\Registry\*.hive`, relu au démarrage ; chemin interne historique conservé pour compatibilité avec les disques existants), **presse-papiers** partagé (`src/desktop/clipboard.c`), choix des fenêtres ouvertes au démarrage.
- Molette de la souris (tablette virtio).

Prochaines étapes : HTTPS (mbedTLS est fourni dans `src/libs/`, pas encore câblé au build), puis les autres applications FarfaOS.

---

## Le projet d'origine

> FarfaOS 64 reprend le code d'[Impossible OS](https://github.com/rizonesoft/impossible-os), distribué sous licence GPL-3.0, (c) Rizonetech (Pty) Ltd (voir [LICENSE](LICENSE)). L'attribution complète figure dans Paramètres › À propos et dans [CREDITS.md](CREDITS.md) ; tout ce qui suit décrit ce projet d'origine.

**Documentation:** [`docs/`](docs/index.md) · **Design system:** [`docs/design/`](docs/design/index.md)

> [!NOTE]
> **Statut : pre-alpha.** FarfaOS 64 démarre sur QEMU et sur du matériel réel, mais n'est pas prêt pour un usage quotidien. Les releases `farfa-v*` sont publiées après build complet et tests QEMU headless (voir [Télécharger FarfaOS 64](#télécharger-farfaos-64)). Le projet amont vise une première release publique le <!-- project:release_date_long -->August 8, 2028<!-- /project --> ; le code compte <!-- project:stat_test_suites -->4,524<!-- /project --> suites de tests (<!-- project:stat_test_assertions -->27,048<!-- /project --> assertions), lançables en local via `bash scripts/test.sh`.

## Contents

- [Télécharger FarfaOS 64](#télécharger-farfaos-64)
- [Construire et lancer](#construire-et-lancer)
- [Ajouts FarfaOS 64](#ajouts-farfaos-64)
- [Why FarfaOS 64](#why-farfaos-64)
- [Features](#features)
- [Quick start](#quick-start)
- [Architecture](#architecture)
- [Testing](#testing)
- [Documentation](#documentation)
- [FAQ](#faq)
- [Contributing](#contributing)
- [Acknowledgements](#acknowledgements)
- [License](#license)

## Why FarfaOS 64

**FarfaOS** is a free operating system developed by farfadet46, first in 32 bits. **FarfaOS 64** brings that work — French interface, applications and visual identity — onto a 64-bit base: a custom UEFI bootloader, a 64-bit SMP kernel and a compositing desktop inherited from the upstream project, with the network stack (TCP/DNS/HTTP) and the FarfaOS applications added in the fork.

- **Windows 11 where it matters.** Win32 is the native API and the desktop follows Windows 11 closely, with a slightly frostier glass. Internal paths keep the historical `C:\FarfaOS\System32\` prefix for compatibility with existing disks.
- **Linux where it widens reach.** Linux programs run through a compatibility layer (`src/kernel/linux`), Chromium included: it is downloaded at its first start.
- **Bare metal first.** Virtual machines are for fast iteration. A feature is done when it works on real hardware.
- **SMP from day one.** Per-CPU data, real locking and atomics everywhere, with no big kernel lock to remove later.

## Features

Legend: ✅ shipped · 🚧 in progress · 📋 planned

| Area | Status | What you get |
| --- | :---: | --- |
| Custom UEFI bootloader | ✅ | Hand-written PE/COFF application with a versioned `boot_info` ABI, A/B rollback and a boot menu. No GRUB. |
| Secure Boot | 🚧 | Shim chain-loading is implemented; no shim is pinned while the Microsoft UEFI CA 2011 transition settles. |
| 64-bit SMP kernel | ✅ | Long mode, APIC timers, per-CPU data, guard-paged stacks, and structured exception handling in the kernel. |
| Preemptive multitasking | ✅ | Flat round-robin scheduler across all runnable threads, mutexes, semaphores and seqlocks. |
| Virtual memory | ✅ | Four-level paging, swap and pagefile, `mmap`, clock page replacement. |
| Storage and filesystems | ✅ | AHCI and VirtIO with DMA, GPT and MBR, FAT32, and IXFS (our own filesystem) behind a VFS. |
| Compositing desktop | ✅ | Dirty-rectangle compositor with acrylic and mica materials, drop shadows and TrueType text. |
| Networking | ✅ | RTL8139, Ethernet, ARP, IPv4, ICMP, UDP, DHCP, TCP client, DNS resolver and HTTP/1.1 client (FarfaOS). |
| Win32 Registry | ✅ | Hierarchical key-value store with disk persistence. |
| ACPI | ✅ | Vendored ACPICA with a kernel OS services layer. |
| TPM measured boot | 🚧 | TPM 2.0 transport, PCR measurement, sealing and attestation. |
| Win32 API surface | 🚧 | Native API through the SSDT, with `ntdll` and the Win32 subsystem on top. |
| Windows 11 shell | ✅ | Centred taskbar and Start menu (FarfaOS shell: search, pinned apps, recommendations), system icons in the [design system](docs/design/index.md). |
| FarfaOS applications | ✅ | File Explorer (recycle bin, background copies), web browser (HTTP), Notepad, Settings (AZERTY keyboard, live wallpapers) and Task Manager (Ctrl+Shift+Esc). |

## Quick start

Clone, build and boot in QEMU: see [Construire et lancer](#construire-et-lancer) above.

<details open>
<summary><strong>Supported build hosts</strong></summary>

| Tier | Hosts |
| --- | --- |
| Fully supported | Ubuntu or Debian 24.04+, WSL2 with Ubuntu, GitHub Actions `ubuntu-latest`, the committed `.devcontainer` |
| Best effort | Fedora and Arch (need the LLVM-19 and OVMF shim described in the [host bootstrap contract](docs/infrastructure/development-tooling.md#host-bootstrap-contract)) |
| Unsupported | Native Windows (use WSL2) and macOS |

`bash scripts/setup.sh --verify` re-checks a host at any time, and `bash scripts/setup.sh --versions` prints the version floors.

</details>

<details>
<summary><strong>Build commands</strong></summary>

| Command | What it does |
| --- | --- |
| `bash scripts/build.sh` | Incremental build |
| `bash scripts/build.sh clean` | Full clean build |
| `bash scripts/build.sh run` | Incremental build, then boot in QEMU |
| `bash scripts/build.sh clean run` | Clean build, then boot in QEMU |

Always build through `scripts/build.sh`, never raw `make`. A good build ends with `=== BUILD OK ===` in `build/build.log`.

</details>

### Try the demo

Download the newest FarfaOS 64 archive from the [Releases](https://github.com/farfadet46/farfaos-64/releases) page and follow the [QEMU guide](docs/getting-started/qemu.md). The archive holds a raw GPT `system-disk.img` for QEMU or a USB stick, and `SHA256SUMS` to verify the images (`sha256sum -c SHA256SUMS`).

Releases are published from `farfa-v*` tags: the image is built, tested headless in QEMU (`scripts/test.sh`), rebuilt clean and checksummed before publication. It is a pre-alpha preview — give the VM 2 GB of RAM and UEFI firmware without Secure Boot.

## Architecture

```mermaid
flowchart LR
    FW["UEFI firmware"] --> BL["BOOTX64.EFI<br/>custom bootloader"]
    BL -- "boot_info at 0x10000" --> K["kernel.exe (ELF)"]
    subgraph Kernel
      K --> MM["PMM, VMM, heap"]
      K --> SCHED["SMP scheduler"]
      K --> OB["Object manager, registry"]
      K --> IO["VFS, AHCI, VirtIO, NIC"]
      K --> GFX["Compositor, acrylic and mica"]
    end
    OB --> NT["Native API (SSDT)"]
    NT --> W32["Win32 subsystem"]
    GFX --> SHELL["Desktop shell: taskbar, Start, icons"]
    W32 --> APPS["Applications"]
```

<details>
<summary><strong>Boot chain, memory model and storage stack</strong></summary>

1. **UEFI firmware** initialises the hardware and provides the GOP framebuffer.
2. **BOOTX64.EFI** loads the kernel ELF and hands over a validated `boot_info` structure ([boot protocol](docs/boot/boot-protocol.md)).
3. **The kernel** brings up the GDT, IDT, APIC, memory managers, VFS and drivers, then starts the application processors.
4. **The desktop shell** starts the compositor, the taskbar and the terminal.

Memory flows from the physical page allocator through the page tables to `kmalloc` for small objects (4 KiB and under); anything larger comes from `pmm_alloc_contiguous()`. Storage runs AHCI or VirtIO, then the block layer, then GPT or MBR, then FAT32 or IXFS, then the VFS that presents `C:\`.

</details>

<details>
<summary><strong>Repository layout</strong></summary>

| Path | Contents |
| --- | --- |
| `src/boot/uefi/` | UEFI bootloader |
| `src/kernel/` | Kernel core: memory, scheduler, drivers, filesystems, graphics, networking, SMP |
| `src/desktop/` | Window manager, compositor, desktop shell, terminal |
| `include/` | Headers, mirroring `src/` |
| `user/` | User-mode programs, including `cmd.exe` |
| `resources/` | Fonts, icons, cursors, wallpapers, brand assets |
| `docs/` | Documentation (entry point: [`docs/index.md`](docs/index.md)) |
| `scripts/` | Build, test, lint and the error-code site |

</details>

## Testing

| Platform | How |
| --- | --- |
| QEMU (KVM or TCG) | `bash scripts/build.sh run` for everyday iteration |
| Unit tests | `bash scripts/test.sh`, or one category with `SUITE=mm` |
| Boot smoke test | `bash scripts/test-smoke.sh` |
| Real hardware | Write `build/system-disk.img` to USB with `bash scripts/deploy/write-usb.sh` |

Before a commit: `bash scripts/lint.sh`. Serial output lands in `build/serial.log`.

## Documentation

The documentation lives in [`docs/`](docs/index.md) in this repository.

## FAQ

<details>
<summary><strong>FarfaOS 64, c'est quoi exactement ?</strong></summary>

Un fork francophone d'Impossible OS (GPL-3.0) : même base 64 bits (bootloader UEFI, noyau SMP, bureau composité), plus la couche FarfaOS — bureau en français, réseau TCP/DNS/HTTP, Explorateur de fichiers, navigateur, Bloc-notes, Paramètres et Gestionnaire des tâches.

</details>

<details>
<summary><strong>Est-ce utilisable au quotidien ?</strong></summary>

Non, pas encore : c'est une pre-alpha. Attendez-vous à des bugs, voire à des plantages du noyau. Les releases `farfa-v*` sont construites et testées en QEMU avant publication, mais seul un usage curieux est recommandé pour le moment.

</details>

<details>
<summary><strong>Comment compiler et tester ?</strong></summary>

Voir [Construire et lancer](#construire-et-lancer) ci-dessus. La CI compile chaque commit ; les tests complets se lancent en local avec `bash scripts/test.sh` (QEMU headless).

</details>

<details>
<summary><strong>Quand ce sera « fini » ?</strong></summary>

Il n'y a pas de date : FarfaOS 64 avance par releases `farfa-vX.Y.Z`. Prochaines étapes connues : HTTPS (mbedTLS est fourni dans `src/libs/`, pas encore câblé), puis davantage d'applications FarfaOS.

</details>

## Contributing

Start with [CONTRIBUTING.md](CONTRIBUTING.md). Report security issues privately as described in [SECURITY.md](SECURITY.md), and follow the [code of conduct](CODE_OF_CONDUCT.md). Hardware reports are especially welcome: the bug tracker has a template for them.

## Acknowledgements

FarfaOS 64 stands on excellent open source work, including [ACPICA](https://github.com/acpica/acpica), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [LZ4](https://github.com/lz4/lz4), [miniz](https://github.com/richgel999/miniz), [cJSON](https://github.com/DaveGamble/cJSON), [Monocypher](https://monocypher.org), [stb](https://github.com/nothings/stb), [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons), [Inter](https://rsms.me/inter/), [Selawik](https://github.com/microsoft/Selawik), [OVMF/EDK2](https://github.com/tianocore/edk2) and the [OSDev Wiki](https://wiki.osdev.org/). The full list with licenses is in [CREDITS.md](CREDITS.md).

## License

FarfaOS 64 is licensed under **GPL-3.0-only**, like [Impossible OS](https://github.com/rizonesoft/impossible-os) (c) Rizonetech (Pty) Ltd, on which it is based. See [LICENSE](LICENSE).

<div align="center">
<sub>FarfaOS 64 — fork par farfadet46, sous licence GPL-3.0. Voir [LICENSE](LICENSE) et [CREDITS.md](CREDITS.md) pour l'attribution du projet d'origine.</sub>
</div>
