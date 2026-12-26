# Contributing to FarfaOS 64

Thank you for your interest in contributing to FarfaOS 64! This guide covers
everything you need to get started.

---

## 🚀 Getting Started

### Prerequisites

- **Fully supported:** Ubuntu/Debian 24.04+ (native or WSL 2), GitHub Actions
  `ubuntu-latest`, or the committed `.devcontainer` (Ubuntu base image)
- **Best-effort:** Fedora or Arch Linux (needs the LLVM-19 + OVMF shim from the
  Host Profiles doc below)
- **Unsupported:** native Windows (use WSL 2) and macOS
- Git

### Development Environment Setup

```bash
git clone https://github.com/farfadet46/farfaos-64.git
cd farfaos-64
bash scripts/setup.sh          # Installs Clang-19, NASM, QEMU, OVMF, mtools, gcc, python3, etc.
bash scripts/build.sh run      # Build + boot in QEMU to verify everything works
```

`setup.sh` handles all dependencies automatically. If you're on an unsupported
distro, run `bash scripts/setup.sh --help` for the required-tool list, then
install manually. The canonical [Host Bootstrap Contract](docs/infrastructure/development-tooling.md#host-bootstrap-contract)
and [Supported Host Profiles](docs/infrastructure/development-tooling.md#supported-host-profiles-and-reproducible-environments)
document distros, sentinel tools, minimum versions, the devcontainer profile,
idempotence, and scope boundaries. Re-check with `bash scripts/setup.sh --verify`;
see version floors with `bash scripts/setup.sh --versions`.

**Reproducible environment:** open the repo in VS Code with the Dev
Containers extension installed and "Reopen in Container" -- the devcontainer
runs `bash scripts/setup.sh` on first start.

### Before a commit

```bash
bash scripts/lint.sh          # 0 error expected
bash scripts/test-smoke.sh    # boots the image
```

---

## 📐 Code Style

FarfaOS 64 is written in **C** and **x86-64 Assembly (NASM)**. Follow these
conventions to keep the codebase consistent.

### Naming

| Element | Convention | Example |
|---------|-----------|---------|
| Functions | `snake_case` | `pmm_alloc_frame()` |
| Variables | `snake_case` | `frame_count` |
| Macros / Constants | `UPPER_CASE` | `PAGE_SIZE`, `MAX_THREADS` |
| Types / Structs | `snake_case_t` | `task_t`, `vfs_node_t` |

### Formatting

- **Line length:** ≤ 120 characters
- **Function length:** < 50 lines (split into helpers if longer)
- **Include guards:** Use `#pragma once`
- **Indentation:** 4 spaces (no tabs)

### Headers

- One header per source file (e.g., `pmm.c` → `include/mm/pmm.h`)
- All headers live in `include/` -- never in `src/`
- Only freestanding headers allowed: `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`, `<stdarg.h>`
- **Never** include `<stdio.h>`, `<stdlib.h>`, `<string.h>`, or any user-space headers

### Hardware Interactions

Comment all non-obvious port I/O, MMIO, and register manipulation:

```c
// Send EOI to Local APIC -- must be done AFTER reading the ISR,
// otherwise the interrupt may fire again before we handle it
lapic_write(LAPIC_EOI, 0);
```

### Memory Allocation

This is the most common source of bugs. **Read carefully:**

| Allocation | When to Use | Max Size |
|------------|------------|----------|
| `kmalloc()` | Small kernel bookkeeping: VFS nodes, task structs, linked-list nodes | ≤ 4 KB |
| `pmm_alloc_contiguous()` | Everything else: buffers, images, font data, framebuffers | No limit |

> [!CAUTION]
> The kernel heap is only **2 MiB**. Using `kmalloc()` for anything larger than
> a few KB causes silent heap exhaustion. When in doubt, use PMM.

### Documentation Pages

Pages follow the [Documentation Page Contract](docs/contributing/docs-page-contract.md): start from [the template](docs/contributing/_template.md) and put the page in its domain's folder.

---

## 💬 Commit Messages

We use **conventional commits** with scope prefixes:

```
scope: short description
```

### Common Scopes

| Scope | Usage |
|-------|-------|
| `kernel` | Kernel core (memory, scheduler, syscalls) |
| `boot` | UEFI bootloader |
| `desktop` | Window manager, compositor, shell |
| `drivers` | Hardware drivers (AHCI, NIC, keyboard, etc.) |
| `gfx` | Graphics library (rendering, fonts, effects) |
| `fs` | Filesystem (VFS, FAT32, IXFS) |
| `net` | Networking (Ethernet, TCP/IP, DHCP) |
| `build` | Build system, Makefile, scripts |
| `docs` | Documentation, README, TODO updates |
| `agent` | Agent skills, workflows, rules |

### Examples

```
kernel: add seqlock synchronization primitive
drivers: implement RTL8139 receive interrupt handler
desktop: dirty rectangle compositor for drag optimization
build: migrate from GCC to Clang-19 + LLD
docs: professional README with feature table
```

### AI-Assisted Commit Policy (zero trailer)

FarfaOS 64 uses Claude Code and Antigravity CLI (`agy`) as interchangeable writers orchestrated under one doctrine (see docs/infrastructure/ai-system.md Authority Hierarchy). AI assistance is implicit in the project's identity, not a per-commit attribution concern. Commits in this repo therefore:

- **Do NOT carry `Co-Authored-By: Claude` or similar attribution trailers.** Every commit here comes from a human operator working with either writer (`claude` or `agy`) or from a lane the operator started (see [CLAUDE.md "Two engines, one gate set"](CLAUDE.md#two-engines-one-gate-set)); that authorship is the repo's default mode of operation, not a special case per commit.
- **Do NOT carry `Assisted-by: TOOL:MODEL` trailers** (the Linux kernel 2025-12 convention from [Documentation/process/coding-assistants.rst](https://docs.kernel.org/process/coding-assistants.html), Sasha Levin / Jonathan Corbet; Fedora adopted a similar policy in October 2025). FarfaOS 64's divergence from that convention is deliberate, not an oversight. See the stance-change condition below.
- **The screening bar for AI slop is the existing review workflow**, not a commit-trailer check. `/implement-todo-section` and `/review-todo-section` review every section through the passes the reviewer schedule in `.conclave/reviewers.toml` names (a plan pass before the code, then round, performance and completion passes on the committed candidate, with reconciliation after a completion that returned gaps); the scope-gap protocol, domain code-quality gates, and `superpowers:receiving-code-review` discipline catch phantom helpers, pointless refactors "for consistency", and stub-behind-stamp patterns before they reach `main`. If a commit looks like AI slop in review, the review pipeline was skipped; the fix is to re-run it, not to add a trailer.


---

## 🔄 How a Change Lands

Changes land on `main` from the run and from attended sessions ([CLAUDE.md "Two engines, one gate set"](CLAUDE.md#two-engines-one-gate-set)), committed straight on `main` with no feature branch and no pull request ([CLAUDE.md "Branching"](CLAUDE.md#branching----develop-straight-on-main)). External pull requests are not taken while that holds; the stance-change condition above says what changes when it does.

1. **Implement** the change following the code style above, in the primary tree, or in a worktree beside a live run.
2. **Test** before committing:
   ```bash
   bash scripts/build.sh             # Must show "=== BUILD OK ===" in build/build.log
   bash scripts/test.sh              # Run all kernel unit tests (headless QEMU)
   bash scripts/build.sh run         # Boot in QEMU to verify visually
   ```
   See [Wrapper Contract](docs/infrastructure/development-tooling.md#wrapper-contract)
   for the full command reference including `--help`, `SUITE=<cat>`, and `QUIET=1` modes.
3. **Commit** on `main` with a `"scope: description"` message.
4. **Push** to `main` once the section is reviewed and stamped; pre-push and CI gate it.

**Imported code is reviewed in full.** An external pull request, when one is taken, and any code imported from another repository or a vendored upstream, is read by either writer (`claude` or `agy`) and reviewed through the pinned review passes (Astra, `.conclave/reviewers.toml`) before it merges. Green CI is not enough, and neither is reviewing only the seam where it meets this code ([CLAUDE.md "Vendor-First Evaluation"](CLAUDE.md#vendor-first-evaluation----prefer-a-mature-upstream-over-a-fresh-implementation)).

### Commit Checklist

- [ ] Code compiles without warnings (`-Wall -Wextra -Werror`)
- [ ] Tested in QEMU -- boots and runs correctly
- [ ] No new `kmalloc()` calls for buffers > 4 KB
- [ ] Serial output checked for new warnings/errors
- [ ] Commit message follows `"scope: description"` format

---

## 🗺️ Finding Work Items

All development is tracked in the TODO system:

- **Each TODO file** contains detailed sections with implementation prompts
- **Status markers:** `[ ]` uncompleted, `[/]` in progress, `[x]` completed
- **Look for** sections marked with priority: 🔴 P0, 🟠 P1, 🟡 P2, 🟢 P3

### Good First Issues

If you're new to OS development, look for:
- Documentation improvements
- Adding missing kernel log messages
- Small driver enhancements
- Test coverage gaps

---

## ⚠️ Important Rules

1. **Always use `bash scripts/build.sh`** -- never raw `make` commands
2. **APIC-only interrupts** -- do NOT write 8259 PIC routing code
3. **DMA-only storage** -- do NOT use legacy IDE/ATA PIO polling
4. **UEFI GOP framebuffer** -- do NOT write VGA text mode (0xB8000) code
5. **No standard library** -- this is a freestanding kernel, not user-space
6. **Use `printk()`** for output, not `printf()`

---

## 🏷️ Release Tags

We use annotated tags for releases, matching our **CalVer** (`YY.M.D`) scheme:

| Format | Example | Usage |
|--------|---------|-------|
| `v{YY}.{M}.{D}` | `v26.3.18`, `v26.4.1` | Stable releases |
| `v{YY}.{M}.{D}-alpha.{n}` | `v26.3.18-alpha.1` | Early testing |
| `v{YY}.{M}.{D}-beta.{n}` | `v26.3.18-beta.1` | Feature-complete testing |
| `v{YY}.{M}.{D}-rc.{n}` | `v26.3.18-rc.1` | Release candidates |
| `demo-{YY}.{M}.{D}` | `demo-26.11.29` | Weekly demos, tagged by the release workflow, never by hand |

Version tags (`v*`) are always annotated:

```bash
git tag -a v26.3.18 -m "Release v26.3.18"
git push origin v26.3.18
```

Pushing a `v*` tag triggers the automated release CI workflow, which builds
the disk image and publishes a GitHub Release with the auto-generated changelog.
The same workflow publishes a demo of `main` every Sunday at 00:00 South African
time, only when every check on that commit is green and the packaged image boots.

---

## 📄 License

By contributing, you agree that your contributions will be licensed under the
[GPL-3.0-only license](LICENSE).
