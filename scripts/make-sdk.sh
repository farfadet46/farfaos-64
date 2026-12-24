#!/usr/bin/env bash
# make-sdk.sh -- build the application kit, build/farfaos64-kit.tar.gz:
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
