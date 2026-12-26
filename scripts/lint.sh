#!/usr/bin/env bash
# ============================================================================
# lint.sh -- contrôles de style et de sûreté du code de FarfaOS 64
#
#   bash scripts/lint.sh            tout src/ et include/
#   bash scripts/lint.sh src/libc   un seul dossier
#
# Sort 0 sans erreur, 1 sinon. Les bibliothèques tierces (src/libs, ACPICA) et
# les en-têtes générés gardent leur propre style et ne sont pas lus.
# ============================================================================
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
R=$'\033[0;31m'; Y=$'\033[1;33m'; G=$'\033[0;32m'; N=$'\033[0m'
ERRORS=0
WARNINGS=0

error() { echo "${R}error${N}: $1"; ERRORS=$((ERRORS + 1)); }
warn()  { echo "${Y}warn${N}: $1"; WARNINGS=$((WARNINGS + 1)); }

# Un contrôle externe : une ligne d'erreur s'il sort autrement que par 0.
run_check() {   # nom, commande...
    local name="$1" out rc=0
    shift
    out="$("$@" 2>&1)" || rc=$?
    [ "$rc" -eq 0 ] && return 0
    printf '%s\n' "$out" | head -20 | sed 's/^/  /'
    error "$name (code $rc)"
}

mapfile -t FILES < <(find "${@:-src}" $([ $# -eq 0 ] && echo include) -type f \( -name '*.c' -o -name '*.h' \) \
    ! -path '*src/libs/*' ! -path '*src/kernel/acpica/*' ! -name '*stb_truetype*' ! -name '*stb_image*' \
    ! -name '*cJSON*' ! -name 'build_info.h' ! -name 'os_logo.h' ! -name 'bsod_icon.h' \
    ! -name 'boot_splash_font_data.h' ! -name '*farfa_icons*' | sort)
[ ${#FILES[@]} -gt 0 ] || { echo "${R}aucun fichier source${N}"; exit 1; }
echo "FarfaOS 64 -- lint de ${#FILES[@]} fichiers"

# ---- Style : garde d'inclusion, 120 colonnes, espaces en fin de ligne -------
while IFS= read -r f; do
    grep -qE '#pragma once|#ifndef[[:space:]]+[A-Za-z0-9_]+_H' "$f" || error "$f:1: ni #pragma once ni garde d'inclusion"
done < <(printf '%s\n' "${FILES[@]}" | grep '\.h$')

# gawk compte des caractères, mawk des octets : les accents comptent pour un.
while IFS= read -r m; do error "$m"; done < <(gawk '
    length($0) > 120 && $0 !~ /^\s*(\*|\/\*|\/\/)/ { printf "%s:%d: ligne de %d caractères (120 au plus)\n", FILENAME, FNR, length($0) }
    /[[:space:]]$/ { printf "%s:%d: espace en fin de ligne\n", FILENAME, FNR }' "${FILES[@]}")

# ---- Tests du noyau : une assertion qui ne peut pas échouer -----------------
# Les fichiers d'origine en ont encore quelques-unes : avertissement seulement.
OLD_TESTS=' alpc boot_init bulletproof crashdump desktop ixfs klog nt_types peb_teb vfs '
while IFS=: read -r f l rest; do
    [ -n "$f" ] || continue
    b="${f##*/test_}"
    if [[ "$OLD_TESTS" == *" ${b%.c} "* ]]; then warn "$f:$l: $rest"; else error "$f:$l: $rest"; fi
done < <(python3 scripts/lint/check_tautological_test.py src/kernel/test/test_*.c 2>/dev/null)
run_check "raisons des tests (UTEST_RSN_*) non mesurées" python3 scripts/utest-reason-lint.py --check

# ---- Règles du noyau --------------------------------------------------------
# Chaque détecteur a son témoin (--control, --selftest) : muet, il ne prouve rien.
run_check "current_irql : un seul écrivain, irql_store()" python3 scripts/lint/check_irql_write_surface.py --root "$ROOT"
run_check "témoin de check_irql_write_surface" python3 scripts/lint/check_irql_write_surface.py --control
run_check "raison de sortie hors de TASK_EXIT_REASONS" python3 scripts/lint/check_exit_reason_table.py --root "$ROOT"
run_check "témoin de check_exit_reason_table" python3 scripts/lint/check_exit_reason_table.py --control
run_check "témoin de check_pt_cast" python3 scripts/lint/check_pt_cast.py --selftest
run_check "table de pages lue sans mm_phys_to_hhdm()" python3 scripts/lint/check_pt_cast.py "$ROOT"
run_check "témoin de check_dma_cast" python3 scripts/lint/check_dma_cast.py --selftest
run_check "adresse DMA sans mm_virt_to_dma()" python3 scripts/lint/check_dma_cast.py "$ROOT"

# ---- Chargeur UEFI ----------------------------------------------------------
# Volumes, fichiers et table de configuration passent par les fonctions
# vérifiées de bootx64.c : un micrologiciel peut rendre « succès » et NULL.
UEFI_OPEN_RE='->[[:space:]]*(OpenVolume|Open)[[:space:]]*[(]'
UEFI_OPEN_OK='^[^:]+:[0-9]+:[[:space:]]*s = (fs->OpenVolume[(]fs, out_root[)]|dir->Open[(]dir, out_file, path, mode, attrs[)]);$'
UEFI_CFG_RE='->[[:space:]]*ConfigurationTable'
UEFI_CFG_OK='^[^:]+:[0-9]+:    (if [(]!gST [|][|] !gST->ConfigurationTable [|][|] gST->NumberOfTableEntries == 0 [|][|]|if [(]!bl_phys_readable[(]gST->ConfigurationTable,|return gST->ConfigurationTable;)$'
while IFS= read -r m; do [ -n "$m" ] && error "$m : boot_open_volume_checked / boot_file_open_checked"; done \
    < <(grep -nE -- "$UEFI_OPEN_RE" src/boot/uefi/*.c | grep -vE -- "$UEFI_OPEN_OK")
while IFS= read -r m; do [ -n "$m" ] && error "$m : bl_config_entries / bl_config_table_find"; done \
    < <(grep -nE -- "$UEFI_CFG_RE" src/boot/uefi/*.c | grep -vE -- "$UEFI_CFG_OK")

# ---- Makefile ---------------------------------------------------------------
run_check "deux recettes pour une cible du Makefile" bash scripts/lint/check_make_duplicates.sh "$ROOT/Makefile"
# gen-user-abi.py lit la sortie de make : \$(info) la pollue, \$(warning) non.
while IFS= read -r m; do error "Makefile:$m : utiliser \$(warning)"; done \
    < <(grep -nE '\$[({]info([[:space:]]|[)}])' Makefile | grep -vE '^[0-9]+:[[:space:]]*#')

# ---- Secrets, Python --------------------------------------------------------
while IFS= read -r m; do error "$m : ce nom ne doit pas être suivi par git"; done \
    < <(git ls-files 2>/dev/null | grep -E '(^|/)(secret|secrets\.json|MOK\.key)$')
while IFS= read -r m; do error "$m : clé d'API dans un fichier suivi"; done \
    < <(git grep -lIE 'sk-or-v1-[a-f0-9]{48,}|sk-proj-[A-Za-z0-9_-]{40,}|sk-ant-[A-Za-z0-9_-]{40,}|gh[pousr]_[A-Za-z0-9]{36}' -- . 2>/dev/null)
if command -v ruff >/dev/null 2>&1; then
    mapfile -t PY < <(git ls-files '*.py' 2>/dev/null | while IFS= read -r p; do [ -f "$p" ] && echo "$p"; done)
    [ ${#PY[@]} -eq 0 ] || run_check "ruff (scripts Python)" ruff check --no-cache --output-format concise --config ruff.toml --force-exclude "${PY[@]}"
else
    warn "ruff absent : scripts Python non vérifiés (bash scripts/setup.sh l'installe)"
fi

echo
if [ "$ERRORS" -gt 0 ]; then
    echo "  ${R}${ERRORS} error(s)${N}, ${WARNINGS} warning(s)"
    exit 1
fi
echo "  ${G}0 error${N}, ${WARNINGS} warning(s)"
