# Vendored third-party libraries -- provenance

Upstream source, version, and license for every third-party library vendored
under `src/libs/`. Versions are the values embedded in each library's own
headers (authoritative and re-checkable in-tree). All licenses are compatible
with the project's GPL-3.0-only license.

Reviewed and approved as load-bearing on 2026-07-16 (CLAUDE.md dependency gate).

| Library | Version (embedded macro) | Upstream | License | Vendored in |
| --- | --- | --- | --- | --- |
| LZ4 | 1.10.0 (`LZ4_VERSION_{MAJOR,MINOR,RELEASE}`) | https://github.com/lz4/lz4 | BSD-2-Clause | `38525b91` (2026-06-20) |
| miniz | 11.0.2 (`MZ_VERSION`) | https://github.com/richgel999/miniz | MIT | `38525b91` (2026-06-20) |
| Mbed TLS | 3.6.2 (`MBEDTLS_VERSION_NUMBER 0x03060200`) | https://github.com/Mbed-TLS/mbedtls | Apache-2.0 OR GPL-2.0-or-later | `38525b91` (2026-06-20) |
| Lua | 5.4.7 (`LUA_VERSION_MAJOR/MINOR/RELEASE` in `lua.h`), tag `v5.4.7`, commit `1ab3208a1fceb12fca8f24ba57d6e13c5bff15e3` | https://github.com/lua/lua | MIT | 2026-12-22, vendored at `src/libs/lua/` (core and the base, coroutine, string, table, math and utf8 libraries, unmodified); its small C library is FarfaOS's own, `src/libs/lua_port/` |
| QuickJS | 2026-06-04 (`VERSION`), commit `6daaa0f12ac4614ffe81376f6f86cc962d4693e7` (2026-12-16) | https://github.com/bellard/quickjs | MIT | 2026-12-23, vendored at `src/libs/quickjs/` (the engine only: `quickjs.c`, `dtoa.c`, `libregexp.c`, `libunicode.c`, `cutils.c` and their headers, unmodified; no `quickjs-libc.c`, `qjs.c` or `qjsc.c`); its small C library is FarfaOS's own, `src/libs/qjs_port/` |
| h264bsd | no version macro; commit `42bcb5d753ad86d84903354bf3c68423c28adb7b` (2022-04-26) | https://github.com/oneam/h264bsd | Apache-2.0 (AOSP decoder) AND MIT (wrappers) | 2026-12-24, vendored at `src/libs/h264bsd/` (the decoder, `src/*.c` and `*.h`, unmodified, with `LICENSE.md`); its small C library is FarfaOS's own, `src/libs/media_port/` |
| FAAD2 | 2.11.4 (`PACKAGE_VERSION`, `properties.json`), commit `a335040022e14ff9b6c54bbd459590d4c7edffe8` (2026-10-23) | https://github.com/knik0/faad2 | GPL-2.0-or-later | 2026-12-24, vendored at `src/libs/faad2/` (`libfaad/` and `include/neaacdec.h`, unmodified, with `COPYING`, `AUTHORS`, `README.md`; no `frontend/`); built against `src/libs/media_port/` |
| cJSON | 1.7.18 (`CJSON_VERSION_{MAJOR,MINOR,PATCH}`) | https://github.com/DaveGamble/cJSON | MIT | `389812e6` (2026-03-27) |
| ACPICA | 20260408 (`ACPI_CA_VERSION`) | https://github.com/acpica/acpica | Intel ACPI CA OR BSD-3-Clause OR GPL-2.0 (BSD arm taken) | `077d74a4` (2026-08-17), vendored at `src/kernel/acpica/` |
| Monocypher | 4.0.2 (source header banner; no version macro) | https://monocypher.org | BSD-2-Clause OR CC0-1.0 | `99910014` (2026-06-12) |
| markdown-it-py | 3.0.0 (`markdown_it.__version__`) | https://github.com/executablebooks/markdown-it-py (PyPI wheel) | MIT | 2026-09-27, vendored at `tools/vendor/markdown_it/` (host tool, not in the image) |
| mdurl | 0.1.2 (`mdurl.__version__`) | https://github.com/executablebooks/mdurl (PyPI wheel) | MIT | 2026-09-27, vendored at `tools/vendor/mdurl/` (host tool, not in the image) |
| Codex plugin for Claude Code (companion) | 1.0.4 (`.claude-plugin/plugin.json` `version`), commit `807e03ac9d5aa23bc395fdec8c3767500a86b3cf` | https://github.com/openai/codex-plugin-cc (`plugins/codex/`) | Apache-2.0 | 2026-11-23, vendored at `tools/vendor/codex-companion/` (host tool, not in the image), with `--effort` on `adversarial-review` (`PATCHES.md`) |
| Python (Windows embeddable, amd64) | 3.14.10 (`sys.version`) | https://www.python.org/ftp/python/3.14.10/python-3.14.10-embed-amd64.zip | PSF-2.0 | not vendored: pinned by SHA-256 in `scripts/inventory/runtime.json` (2026-11-14) and installed only into the Windows 11 reference VM by `ref-vm.ps1`; never in the repository or an image |
| comtypes | 1.5.0 (`comtypes.__version__`) | https://github.com/enthought/comtypes (PyPI wheel) | MIT | not vendored: pinned by SHA-256 in `scripts/inventory/runtime.json` (2026-11-14) and installed only into the Windows 11 reference VM by `ref-vm.ps1`; never in the repository or an image |
| Mozilla CA certificate store | Ubuntu `ca-certificates` 20261130ubuntu0.24.04.1 (112 roots) | https://wiki.mozilla.org/CA/Included_Certificates | MPL-2.0 | data, not code: 2026-12-21 at `resources/certs/mozilla-roots.pem`; `tools/farfaos/gen_ca_roots.py` builds it into the kernel for HTTPS certificate checks |
| Unicode Character Database (`UnicodeData.txt`) | 17.0.0, SHA-256 `2e1efc1dcb59c575eedf5ccae60f95229f706ee6d031835247d843c11d96470c` | https://www.unicode.org/Public/17.0.0/ucd/UnicodeData.txt | Unicode-3.0 | not vendored: `tools/gen_upcase_table.py` refuses any other file and writes `src/kernel/nt/nt_upcase_table.h` (2026-12-16) |

## License notes

- **LZ4** ships dual-licensed upstream: the `lib/` sources are BSD-2-Clause,
  the `programs/` sources are GPL-2.0-or-later. Only `lib/` files are vendored
  here (`lz4.c`, `lz4hc.c`, `lz4frame.c`, `xxhash.c` and their headers), so the
  effective license for our copy is **BSD-2-Clause**. Each library ships its
  upstream `LICENSE` file alongside the source; cJSON's MIT text lives in
  `src/libs/cjson/LICENSE`.
- **Mbed TLS** and cJSON provide their own `LICENSE` files in-tree.
- **Lua** ships its MIT notice at the end of `lua.h`; `src/libs/lua/LICENSE` repeats it. Only the files that FarfaOS compiles are vendored (no `lua.c`, `luac.c`, `liolib.c`, `loslib.c`, `loadlib.c` or `ldblib.c`): programs reach files and the system only through the FarfaOS functions of `src/desktop/lua/lua_host.c`.
- **QuickJS** ships its MIT notice in `src/libs/quickjs/LICENSE`. Only the engine is vendored: scripts reach nothing but the page, through the functions of `src/desktop/js/js_host.c` (no files, no network of their own). `src/libs/qjs_port/include/fqjs.h` undefines `__x86_64__` for these files so that QuickJS stores pointers in full (its NaN-boxed values only hold 47-bit addresses, too short for the kernel's).
- **h264bsd** ships `src/libs/h264bsd/LICENSE.md`: the decoder taken from the Android Open Source Project is Apache-2.0, Sam Leitch's wrappers are MIT; both are compatible with GPL-3.0-only (Apache-2.0 with GPL version 3, not version 2). It decodes H.264 **Baseline** only (no CABAC, no B pictures): `src/desktop/apps/media.c` refuses the picture of Main and High profile files and says so.
- **FAAD2** files all say "either version 2 of the License, or (at your option) any later version": FarfaOS takes version 3. `COPYING` adds that non-GPL use needs Nero's commercial licence, which does not concern a GPL program. Only the library is vendored (no `frontend/`, no `fuzz/`).
- **media_port** (`src/libs/media_port/`) is FarfaOS's own code: the one-line standard headers the two decoders include, their heap, and `media_glue.c`, which puts both decoders behind the plain functions of `fmedia_glue.h`.
- **ACPICA** is TRIPLE-licensed: the Intel ACPI Component Architecture license, a BSD-3-Clause-style license, OR GPL-2.0. We take the **BSD-3-Clause arm**, which is compatible with GPL-3.0-only; the GPL-2.0 arm is NOT (see CREDITS.md). `04-drivers-hardware/TODO-03` recorded it as Apache-2.0, which was wrong and is corrected there.
- **ACPICA** lives under `src/kernel/acpica/` rather than `src/libs/`, because the TODO that owns it specified that path and the OS Services Layer sits beside it in `src/kernel/`. It is the only vendored library outside `src/libs/`; a license sweep must cover both roots.
- **Monocypher** is dual-licensed BSD-2-Clause OR CC0-1.0 and ships its license text as `LICENCE.md` (British spelling). A license sweep globbing `LICENSE*` will not match it; check for both spellings.

User-facing attribution for every entry in this table lives in [CREDITS.md](../../CREDITS.md) at the repository root, which is the notice set that must accompany a redistributed binary image. Update both files in the same commit.

## Local additions (NOT upstream)

- `src/libs/lz4/lz4_merge.ld` -- project linker glue for merging LZ4 sections
  into the kernel image. Authored here, not part of upstream LZ4.
- `src/kernel/acpica/include/platform/acimpossible.h` -- the platform header
  ACPICA requires per host OS. Authored here, modelled on upstream `aczephyr.h`.
- `src/kernel/acpica/include/platform/acenv.h` -- ONE upstream line changed: an
  `#elif defined(__IMPOSSIBLE_OS__)` branch added to the platform dispatch
  chain, which otherwise ends in `#error Unknown target environment`. This is
  the entire delta against upstream ACPICA; everything else is verbatim.

Excluded from the ACPICA build (see the Makefile for the measured reasons):
`components/debugger`, `components/disassembler`, `source/tools`,
`source/os_specific` (we supply our own OSL), plus `rsdump.c` (debug-only, its
descriptor tables compile out) and `utprint.c` (defines snprintf/vsnprintf
unconditionally, colliding with the kernel formatter).

## Updating a vendored library

Re-drop the upstream `lib/` (or equivalent) tree, keep the upstream `LICENSE`
file, preserve any local additions listed above, and update the version + commit
row here in the same commit.

A re-drop is reviewed like any import: Claude reads the changed upstream code and the pinned review passes (Astra, `.conclave/reviewers.toml`) review it before it lands, not only the integration seam.
