<!-- FarfaOS 64 -->
<div align="center">

<img src="resources/logo/os_logo_128.png" alt="Logo FarfaOS 64" width="96">

# FarfaOS 64

**Un fork francophone d'[Impossible OS](https://github.com/rizonesoft/impossible-os), aux couleurs de [FarfaOS](https://github.com/farfadet46/FARFAOS)** (le système 32 bits d'origine) : bureau à barre centrée en français, Explorateur de fichiers, navigateur web, Bloc-notes, Gestionnaire des tâches, et une pile réseau TCP/DNS/HTTP portée dans le noyau 64 bits.

[![CI](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-ci.yml/badge.svg?branch=main)](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-ci.yml)
[![Release](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-release.yml/badge.svg)](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-release.yml)
[![Latest release](https://img.shields.io/github/v/release/farfadet46/impossible-os?include_prereleases&sort=date&label=release)](https://github.com/farfadet46/impossible-os/releases)
[![Last commit](https://img.shields.io/github/last-commit/farfadet46/impossible-os?label=last%20commit)](https://github.com/farfadet46/impossible-os/commits/main)
[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)
[![x86-64](https://img.shields.io/badge/arch-x86--64-0078D4)](#architecture)
[![UEFI](https://img.shields.io/badge/boot-UEFI-00979D)](docs/boot/boot-protocol.md)

<br>

<img src="resources/backgrounds/farfaos-lueur-clair.jpg" alt="Fond d'écran FarfaOS « Lueur »" width="860">

<sub>Fond d'écran FarfaOS « Lueur » — existent aussi « Aurore » et « Crépuscule », en clair et en sombre (Paramètres › Personnalisation).</sub>

</div>

## Télécharger FarfaOS 64

La dernière version est sur la page [Releases](https://github.com/farfadet46/impossible-os/releases). Chaque release contient :

- **`system-disk.img`** — image disque GPT brute, pour QEMU (`make run-only` depuis les sources, ou le guide dans l'archive) ou une clé USB ;
- **`system-disk.vdi`** — format natif VirtualBox, import direct ;
- **`SHA256SUMS`** — empreintes SHA-256 des images, à vérifier avec `sha256sum -c SHA256SUMS` ;
- une archive `.zip` regroupant images, guides QEMU/VirtualBox et journal de build.

Les releases sont publiées depuis un tag `farfa-vX.Y.Z` (workflow [`.github/workflows/farfa-release.yml`](.github/workflows/farfa-release.yml) : build complet, tests QEMU headless, reconstruction au propre, puis publication). La CI de chaque commit ([`farfa-ci.yml`](.github/workflows/farfa-ci.yml)) se limite à la compilation complète (pas de boot QEMU) ; les tests headless (`bash scripts/test.sh`, soit `make test`) se lancent en local et bloquent la publication d'une release. Le lint complet upstream (`scripts/lint.sh`) n'est pas encore une gate sur ce fork : il suppose `project.json` et les liens de `docs/` adaptés à l'owner du fork, ce qui reste à faire.

## Construire et lancer

```bash
git clone https://github.com/farfadet46/impossible-os.git
cd impossible-os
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
- **Registre persisté sur disque** (`C:\Impossible\System\Config\Registry\*.hive`, relu au démarrage), **presse-papiers** partagé (`src/desktop/clipboard.c`), choix des fenêtres ouvertes au démarrage.
- Molette de la souris (tablette virtio).

Prochaines étapes : HTTPS (mbedTLS est fourni dans `src/libs/`, pas encore câblé au build), puis les autres applications FarfaOS.

---

## Le projet d'origine : Impossible OS

> **FarfaOS 64** est un fork d'Impossible OS par [farfadet46](https://github.com/farfadet46). Le code d'Impossible OS reste sous licence GPL-3.0, (c) Rizonetech (Pty) Ltd ; tout ce qui suit décrit le projet d'origine.

<div align="center">

<br>

<a href="https://impossibleos.co/">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="resources/brand/wordmark-dark-bg.png">
    <source media="(prefers-color-scheme: light)" srcset="resources/brand/wordmark-light-bg.png">
    <img alt="Impossible OS" src="resources/brand/wordmark-light-bg.png" width="420">
  </picture>
</a>

<br>
<br>

<p><strong>A 64-bit operating system built from scratch for modern x86-64 hardware.</strong><br>UEFI boot, an SMP kernel, a frosted-glass compositing desktop, and a native Win32 API. No Linux kernel, no borrowed foundations.</p>

[![Build](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-ci.yml/badge.svg?branch=main)](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-ci.yml)
[![Release](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-release.yml/badge.svg)](https://github.com/farfadet46/impossible-os/actions/workflows/farfa-release.yml)
[![Latest release](https://img.shields.io/github/v/release/farfadet46/impossible-os?include_prereleases&sort=date&label=release)](https://github.com/farfadet46/impossible-os/releases)
[![Last commit](https://img.shields.io/github/last-commit/farfadet46/impossible-os?label=last%20commit)](https://github.com/farfadet46/impossible-os/commits/main)
<br>
[![License: GPL-3.0-only](https://img.shields.io/badge/license-GPL--3.0--only-blue.svg)](LICENSE)
[![x86-64](https://img.shields.io/badge/arch-x86--64-0078D4)](#architecture)
[![UEFI](https://img.shields.io/badge/boot-UEFI-00979D)](docs/boot/boot-protocol.md)
[![clang-19](https://img.shields.io/badge/clang-19-262D3A?logo=llvm&logoColor=white)](docs/infrastructure/development-tooling.md)
[![NASM](https://img.shields.io/badge/asm-NASM-5A4FCF)](https://www.nasm.us/)
<!-- COUNT-BADGE:START (auto-generated by .githooks/post-commit from COUNT.md; do not hand-edit) -->
  <img src="https://img.shields.io/badge/lines-1%2C698%2C165-blueviolet" alt="Lines of Code" />
<!-- COUNT-BADGE:END -->

<br>

<img src="resources/brand/desktop-preview.png" alt="The Impossible OS desktop: a frosted-glass taskbar centred along the bottom edge, an open Start menu with pinned apps, and desktop icons for This PC and the Recycle Bin" width="860">

</div>

**Website:** [impossibleos.co](https://impossibleos.co/) · **Documentation:** [impossibleos.co/docs](https://impossibleos.co/docs/), generated from [`docs/`](docs/index.md) · **Design system:** [`docs/design/`](docs/design/index.md) · **Live design mockup:** [impossibleos.co/design](https://impossibleos.co/design/)

> [!NOTE]
> **Status: pre-alpha, targeting a first public release on <!-- project:release_date_long -->August 8, 2028<!-- /project -->.** It boots on real hardware and runs a desktop, but it is not ready for daily use. The roadmap spans <!-- project:stat_todo_files -->243<!-- /project --> planning files across <!-- project:stat_todo_domains -->18<!-- /project --> domains, and <!-- project:stat_test_suites -->4,499<!-- /project --> kernel test suites (<!-- project:stat_test_assertions -->26,875<!-- /project --> assertion sites) run after every commit.

## Contents

- [Why Impossible OS](#why-impossible-os)
- [Features](#features)
- [Quick start](#quick-start)
- [Architecture](#architecture)
- [Programs and SDK](#programs-and-sdk)
- [Testing](#testing)
- [Documentation](#documentation)
- [Roadmap](#roadmap)
- [FAQ](#faq)
- [Contributing](#contributing)
- [Acknowledgements](#acknowledgements)
- [License](#license)

## Why Impossible OS

*"It always seems impossible until it's done."* Nelson Mandela

They said building a fully functional, feature-rich operating system from scratch was impossible, so we named it after the challenge. Everything is written from the ground up: a custom UEFI bootloader, a 64-bit SMP kernel, a compositing desktop, and everything in between.

- **Windows 11 where it matters.** Win32 is the native API, paths look like `C:\Impossible\System32\`, and the desktop follows Windows 11 closely, with a slightly frostier glass.
- **Linux where it widens reach.** Linux binaries are planned through a compatibility layer, not a renamed POSIX API.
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
| Networking | ✅ | RTL8139, Ethernet, ARP, IPv4, ICMP, UDP and DHCP. |
| Win32 Registry | ✅ | Hierarchical key-value store with disk persistence. |
| ACPI | ✅ | Vendored ACPICA with a kernel OS services layer. |
| TPM measured boot | 🚧 | TPM 2.0 transport, PCR measurement, sealing and attestation. |
| Win32 API surface | 🚧 | Native API through the SSDT, with `ntdll` and the Win32 subsystem on top. |
| Windows 11 shell | 🚧 | Centered taskbar, Start menu and system icons redesigned in the [design system](docs/design/index.md). |
| NTFS, TCP, USB | 📋 | Planned; each has its own roadmap file under [`todo/`](todo/TODO-00-INDEX.md). |

## Quick start

```bash
git clone https://github.com/farfadet46/impossible-os.git
cd impossible-os
bash scripts/setup.sh          # install the toolchain and emulators
bash scripts/build.sh run      # build, then boot in QEMU
```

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

Download the newest FarfaOS 64 archive from the [Releases](https://github.com/farfadet46/impossible-os/releases) page and follow the [QEMU guide](docs/getting-started/qemu.md). The archive holds a raw GPT `system-disk.img` for QEMU or a USB stick, and a `system-disk.vdi` for [VirtualBox](docs/getting-started/virtualbox.md), plus `SHA256SUMS` to verify the images (`sha256sum -c SHA256SUMS`).

> [!IMPORTANT]
> **The March 2026 upstream demo (`v26.3.18-alpha.821`) needs 1 CPU.** Use `-smp 1` in QEMU, or 1 vCPU in virt-manager. With 2 or more CPUs and an AHCI (SATA) disk it stops at "Timer: sleeping 1 second" ([issue 6](https://github.com/rizonesoft/impossible-os/issues/6)). Demos published after it are booted with 1, 2 and 4 CPUs before they are published.

FarfaOS 64 releases are published from `farfa-v*` tags (see [Télécharger FarfaOS 64](#télécharger-farfaos-64) above): the image is built, tested headless in QEMU (`scripts/test.sh`), rebuilt clean and checksummed before publication.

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
| `docs/` | Documentation, published to [impossibleos.co/docs](https://impossibleos.co/docs/) |
| `todo/` | The roadmap: one planning file per subsystem |
| `scripts/` | Build, test, lint and site generation |

</details>

## Programs and SDK

<a href="https://github.com/rizonesoft/ImpossibleSDK">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/rizonesoft/ImpossibleSDK/main/brand/wordmark-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="https://raw.githubusercontent.com/rizonesoft/ImpossibleSDK/main/brand/wordmark-light.png">
    <img alt="Impossible SDK" src="https://raw.githubusercontent.com/rizonesoft/ImpossibleSDK/main/brand/wordmark-light.png" width="340">
  </picture>
</a>

Many of the programs of Impossible OS are built beside it with [Impossible SDK](https://github.com/rizonesoft/ImpossibleSDK), a small MIT-licensed C kit. They run on Windows first, and are imported here at a pinned commit when the OS can run them. The controls of Windows 11 come from the kit; the engines, drivers and every Windows function are built here. What a program needs of the OS becomes a section of the [roadmap](todo/10-platform-services/TODO-13-program-needs.md) by itself, and a change made to an imported program goes back to its repository as a pull request.

| Repository | What it is |
| --- | --- |
| [Impossible SDK](https://github.com/rizonesoft/ImpossibleSDK) | The kit: the list of Windows functions, Impossible UI, shared parts |
| [Command](https://github.com/rizonesoft/Command) | Command line tools |
| [Heliograph](https://github.com/rizonesoft/Heliograph) | Messages between the sessions that build all of this |

What is imported, and how: [imported programs and parts](docs/apps/imported-programs.md).

## Testing

| Platform | How |
| --- | --- |
| QEMU (KVM or TCG) | `bash scripts/build.sh run` for everyday iteration |
| Unit tests | `bash scripts/test.sh`, or one category with `SUITE=mm` |
| Boot smoke matrix | `bash scripts/test-smoke-matrix.sh` boots TCG and KVM at 1 and 2 CPUs |
| VirtualBox | A 64-bit EFI VM, or `scripts/machines/run-vbox.bat` on Windows |
| Real hardware | Write `build/system-disk.img` to USB with `bash scripts/deploy/write-usb.sh` |

Install the local git hooks (lint on commit, line counts and README sync after commit) with `bash scripts/install-hooks.sh`. Serial output lands in `build/serial.log`. The full launcher matrix is in the [machine matrix](docs/infrastructure/machine-matrix.md), and local git hooks are covered in [local CI hooks](docs/infrastructure/development-tooling.md#local-ci-hooks).

## Documentation

The documentation site at [impossibleos.co/docs](https://impossibleos.co/docs/) is generated from the Markdown in [`docs/`](docs/index.md) by [`scripts/site/build.py`](scripts/site/build.py) on every push. The same generator keeps the website and this README honest: project facts come from [`project.json`](project.json), and a drift check fails the commit on a dead link, a stale fact or an undocumented new roadmap file. <!-- project:stat_docs_covered -->243<!-- /project --> of the roadmap files are documented so far; the [coverage page](https://impossibleos.co/docs/coverage.html) tracks the rest.

## Roadmap

Development is planned in [`todo/`](todo/TODO-00-INDEX.md): <!-- project:stat_todo_files -->243<!-- /project --> planning files across <!-- project:stat_todo_domains -->18<!-- /project --> domains, from boot and the kernel core through drivers, the desktop, applications and the installer. Each file breaks its subsystem into sections with tests, a verification plan, and a comparison against Windows 11 and Linux.

## FAQ

<details>
<summary><strong>Is it actually possible to write an OS entirely from scratch?</strong></summary>

Technically, no. Practically, also no. We are doing it anyway.

</details>

<details>
<summary><strong>Can a solo developer compete with a 500-person engineering team?</strong></summary>

Absolutely not. But why let a little thing like impossible odds get in the way?

</details>

<details>
<summary><strong>Will it work like Windows 11?</strong></summary>

That is the goal for the parts people touch every day: the taskbar, the Start menu, File Explorer and the Win32 API. Some corners will take longer than others.

</details>

<details>
<summary><strong>Is it stable enough for daily use?</strong></summary>

If daily use means kernel panics and debugging C at 3 AM, it is perfect. Otherwise, wait for the release.

</details>

<details>
<summary><strong>When will it be finished?</strong></summary>

The first public release is planned for <!-- project:release_date_long -->August 8, 2028<!-- /project -->. Good software takes time; impossible software takes a little longer.

</details>

## Contributing

Start with [CONTRIBUTING.md](CONTRIBUTING.md). Report security issues privately as described in [SECURITY.md](SECURITY.md), and follow the [code of conduct](CODE_OF_CONDUCT.md). Hardware reports are especially welcome: the bug tracker has a template for them.

## Acknowledgements

Impossible OS stands on excellent open source work, including [ACPICA](https://github.com/acpica/acpica), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [LZ4](https://github.com/lz4/lz4), [miniz](https://github.com/richgel999/miniz), [cJSON](https://github.com/DaveGamble/cJSON), [Monocypher](https://monocypher.org), [stb](https://github.com/nothings/stb), [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons), [Inter](https://rsms.me/inter/), [Selawik](https://github.com/microsoft/Selawik), [OVMF/EDK2](https://github.com/tianocore/edk2) and the [OSDev Wiki](https://wiki.osdev.org/). The full list with licenses is in [CREDITS.md](CREDITS.md).

## License

Impossible OS is licensed under **GPL-3.0-only**. See [LICENSE](LICENSE).

<div align="center">
<sub>Made in the open by <a href="https://rizonetech.com">Rizonetech (Pty) Ltd</a> · <a href="https://impossibleos.co/">impossibleos.co</a> · <a href="https://www.paypal.com/donate/?hosted_button_id=YKAQFQPPNJEZQ">Donate</a> · <a href="https://github.com/sponsors/rizonesoft">Sponsor</a></sub>
</div>
