# FarfaOS 64 -- repères pour travailler sur le dépôt

Fork de rizonesoft/impossible-os (GPL-3.0, attribution conservée dans `CREDITS.md`).

| Commande | Rôle |
| --- | --- |
| `bash scripts/setup.sh` | installe la chaîne de construction (clang-19, NASM, QEMU...) |
| `bash scripts/build.sh` | construit `build/system-disk.img` |
| `bash scripts/lint.sh` | style et règles du noyau : 0 erreur attendu |
| `bash scripts/host-gates.sh` | tests hôte du chargeur et de la carte mémoire (5 s) |
| `bash scripts/test-smoke.sh` | démarre l'image et lit le journal série |
| `TIMEOUT=300 bash scripts/test.sh QUIET=1` | tests du noyau et du mode utilisateur dans QEMU |

- `src/kernel` le noyau, `src/kernel/linux` la compatibilité Linux, `src/desktop` le bureau et
  ses applications, `src/boot` le chargeur UEFI, `user` les programmes, `src/libs` les bibliothèques tierces.
- Un sujet par commit, message en français.
- Une release se fait en poussant un tag `farfa-vX.Y.Z`, rien d'autre.
- « Impossible OS » n'apparaît que dans Paramètres > À propos et dans les crédits.
- Pas de code sous GPL-2.0 seule.
