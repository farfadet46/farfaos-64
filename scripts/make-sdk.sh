#!/usr/bin/env bash
# make-sdk.sh -- build the application kits: build/farfaos64-kit.tar.gz (C),
# and build/farfaos64-kit-lua.zip (Lua, below). The C kit holds
# the headers an application includes, libfarfa, the start code, the link
# script, farfapack.py, the example and its guide. The example is built from
# the unpacked kit to check it is complete. Run by "make sdk".
set -euo pipefail
cd "$(dirname "$0")/.."

CC=${CC:-clang-19}
OUT=build/kit/farfaos64-kit
LIB=build/user/farfa
rm -rf build/kit
mkdir -p "$OUT/lib" "$OUT/include"

for f in "$LIB/libfarfa.a" "$LIB/crt.o"; do
    [ -f "$f" ] || { echo "make-sdk: $f is missing (run make first)" >&2; exit 1; }
done

# Every header en-tetes.c reaches, under the mirror of each include root it
# lies in (same -I order as the build, so each name resolves the same way).
roots=("include:inc" "src/kernel:noyau" "build/generated:gen" "src:src" "build:build" "user/farfa/include:farfa")
deps=$("$CC" --target=x86_64-elf -ffreestanding -nostdinc -std=gnu11 -DCONFIG_SMP -DFARFA_USER \
        -Iinclude -Isrc/kernel -Ibuild/generated -Isrc -Ibuild -Iuser/farfa/include \
        -M -MT x sdk/en-tetes.c | tr -d '\\' | tr ' ' '\n' | grep '\.h$' | sort -u)
n=0
for d in $deps; do
    d=$(realpath --relative-to=. "$d")
    for r in "${roots[@]}"; do
        dir=${r%%:*}; name=${r##*:}
        case "$d" in
            "$dir"/*) rel=${d#"$dir"/}; mkdir -p "$OUT/include/$name/$(dirname "$rel")"
                      cp "$d" "$OUT/include/$name/$rel";;
        esac
    done
    n=$((n + 1))
done

cp "$LIB/libfarfa.a" "$LIB/crt.o" user/farfa/app.ld "$OUT/lib/"
cp tools/farfaos/farfapack.py sdk/farfa-app.mk "$OUT/"
cp -r sdk/exemple "$OUT/exemple"
cp docs/guides/kit-c.md "$OUT/LISEZMOI.md"
cp LICENSE "$OUT/LICENCE.txt"
VERSION=$(git describe --tags --match 'farfa-v*' 2>/dev/null || echo dev)
echo "$VERSION" > "$OUT/VERSION"

# The example, built from the kit alone.
rm -rf build/kit/essai && cp -r "$OUT" build/kit/essai
MAKEFLAGS= make -s -C build/kit/essai/exemple paquet >/dev/null
[ -s build/kit/essai/exemple/bonjour.fapp ] || { echo "make-sdk: the example did not build" >&2; exit 1; }
cp build/kit/essai/exemple/bonjour.fapp build/kit/bonjour.fapp
rm -rf build/kit/essai

tar -C build/kit -czf build/farfaos64-kit.tar.gz farfaos64-kit
echo "make-sdk: build/farfaos64-kit.tar.gz ($n headers, version $VERSION)"

# The Lua kit: the guide, the Atelier's examples and farfapack.py, as a zip
# (Windows users open it as it is). Every example must make a package.
LUA=build/kit/farfaos64-kit-lua
mkdir -p "$LUA/exemples"
cp resources/lua/exemples/*.lua "$LUA/exemples/"
cp tools/farfaos/farfapack.py "$LUA/"
cp docs/guides/kit-lua.md "$LUA/LISEZMOI.md"
cp docs/guides/creer-une-application.md "$LUA/GUIDE.md"
cp LICENSE "$LUA/LICENCE.txt"
echo "$VERSION" > "$LUA/VERSION"
rm -rf build/kit/essai-lua && mkdir -p build/kit/essai-lua
for f in "$LUA"/exemples/*.lua; do
    python3 "$LUA/farfapack.py" "$f" "build/kit/essai-lua/$(basename "$f" .lua).fapp" >/dev/null
done
rm -rf build/kit/essai-lua
rm -f build/farfaos64-kit-lua.zip
python3 - <<'PY'
import os, zipfile
root = "build/kit"
with zipfile.ZipFile("build/farfaos64-kit-lua.zip", "w", zipfile.ZIP_DEFLATED) as z:
    for d, _, files in os.walk(os.path.join(root, "farfaos64-kit-lua")):
        for f in sorted(files):
            p = os.path.join(d, f)
            z.write(p, os.path.relpath(p, root))
PY
echo "make-sdk: build/farfaos64-kit-lua.zip ($(ls "$LUA"/exemples | wc -l) examples)"
