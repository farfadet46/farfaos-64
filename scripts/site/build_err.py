#!/usr/bin/env python3
"""Build the FarfaOS 64 boot-error pages for GitHub Pages.

The bootloader's error screen shows (and encodes in its QR code) the address
https://farfadet46.github.io/farfaos-64/err/<code>, where <code> is the four
hex digits of the BOOT_ERR_* value (src/boot/uefi/efi.h). This writes one page
per code listed in gh-pages/err/errors.js, the list of all codes, and a small
home page, into the output folder (default: _site), ready for the
actions/deploy-pages step of .github/workflows/farfa-pages.yml.

    python3 scripts/site/build_err.py [--out _site]
"""
import argparse
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "gh-pages"
SITE_URL = "https://farfadet46.github.io/farfaos-64"
REPO_URL = "https://github.com/farfadet46/farfaos-64"

HOME = """<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>FarfaOS 64</title>
<link rel="icon" type="image/png" href="icon.png">
<link rel="stylesheet" href="err/style.css">
</head>
<body>
<main id="content"><div class="container" style="max-width:760px;margin:4rem auto;padding:0 1.5rem">
<h1><img src="logo.svg" alt="" width="40" height="40" style="vertical-align:middle"> FarfaOS 64</h1>
<p>Système d'exploitation 64 bits pour PC UEFI.</p>
<ul>
<li><a href="{repo}/releases">Télécharger (releases)</a></li>
<li><a href="err/">Codes d'erreur du démarrage</a></li>
<li><a href="{repo}">Code source sur GitHub</a></li>
</ul>
</div></main>
</body>
</html>
"""


def fill(text: str, code: str = "") -> str:
    out = (text.replace("{{analytics_head}}", "")
               .replace("{{site_url}}", SITE_URL)
               .replace("{{repo_url}}", REPO_URL)
               .replace("{{code}}", code)
               .replace("{{CODE}}", code.upper()))
    left = re.findall(r"\{\{[a-z_]+\}\}", out)
    if left:
        sys.exit(f"build_err: placeholder(s) not filled: {sorted(set(left))}")
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="_site")
    out = Path(ap.parse_args().out)
    if out.exists():
        shutil.rmtree(out)
    (out / "err").mkdir(parents=True)

    errors_js = (SRC / "err" / "errors.js").read_text(encoding="utf-8")
    codes = re.findall(r"^    '([0-9a-f]{4})': \{", errors_js, re.M)
    efi = (ROOT / "src" / "boot" / "uefi" / "efi.h").read_text(encoding="utf-8")
    defined = {f"{int(v, 16):04x}" for v in re.findall(r"#define BOOT_ERR_\w+\s+0x([0-9A-Fa-f]+)", efi)}
    missing = sorted(defined - set(codes))
    if missing:
        sys.exit(f"build_err: no page text in errors.js for code(s) {missing} (efi.h has them)")

    template = (SRC / "err" / "code-page.tmpl").read_text(encoding="utf-8")
    for code in codes:
        page = out / "err" / code
        page.mkdir()
        (page / "index.html").write_text(fill(template, code), encoding="utf-8")
    (out / "err" / "index.html").write_text(fill((SRC / "err" / "index.html").read_text(encoding="utf-8")),
                                            encoding="utf-8")
    shutil.copy(SRC / "err" / "errors.js", out / "err" / "errors.js")
    shutil.copy(SRC / "err" / "style.css", out / "err" / "style.css")
    for asset in ("logo.svg", "icon.png", "apple-touch-icon.png", "favicon.ico"):
        shutil.copy(SRC / asset, out / asset)
    (out / "index.html").write_text(HOME.format(repo=REPO_URL), encoding="utf-8")
    (out / ".nojekyll").write_text("", encoding="utf-8")
    print(f"build_err: {len(codes)} error pages in {out}/err")
    return 0


if __name__ == "__main__":
    sys.exit(main())
