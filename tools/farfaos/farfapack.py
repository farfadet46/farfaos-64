#!/usr/bin/env python3
"""farfapack.py -- make a FarfaOS application package (.fapp).

    python3 tools/farfaos/farfapack.py programme.lua [sortie.fapp]
    python3 tools/farfaos/farfapack.py programme.exe manifeste.txt [sortie.fapp]

A C program (made with the kit, linked by its app.ld) comes with a manifest
file holding the same lines, with or without the leading "--":

    @nom: Mon application
    @id: mon-application

The program starts with its manifest, as in the Atelier Lua:

    -- @nom: Mon application
    -- @id: mon-application        (a-z, 0-9 and '-', 31 characters at most)
    -- @version: 1.0
    -- @auteur: Moi
    -- @description: Ce que fait mon application.
    -- @icone: icone.png           (optional: PNG or JPEG next to the program)

Same format as FarfaOS 2 (format 2 = Lua, format 3 = an x86-64 program at a
4 KiB boundary) and as Programme > Créer l'application in the Atelier: see
src/desktop/lua/fapp.c for the layout.
"""
import os
import struct
import sys
import zlib

HDR = 512
PKG_MAX = 32 << 20
NATIVE_MAX = 16 << 20       # EXEC_MAX_IMAGE_SIZE
NATIVE_SLACK = 2 << 20      # header and icon (FAPP_NATIVE_SLACK)
APP_BASE = 0x40000000       # USER_APP_BASE


def erreur(msg):
    sys.exit('farfapack : ' + msg)


def manifeste(code, fichier=False):
    m = {}
    for ligne in code.decode('utf-8').splitlines():
        t = ligne.strip()
        if not t or (fichier and t.startswith('#')):
            continue
        if not t.startswith('--') and not fichier:
            break
        if t.startswith('--'):
            t = t[2:].strip()
        if t.startswith('@') and ':' in t:
            k, v = t[1:].split(':', 1)
            m[k.strip().lower()] = v.strip()
    return m


def champ(texte, taille, nom):
    b = texte.encode('utf-8')
    if len(b) >= taille:
        erreur(f'« {nom} » est trop long ({len(b)} octets, {taille - 1} au plus)')
    return b.ljust(taille, b'\0')


def numero(version):
    try:
        p = [int(x) for x in version.split('.')]
        if not 1 <= len(p) <= 3:
            raise ValueError
        a, b, c = p + [0] * (3 - len(p))
    except ValueError:
        erreur('« version » doit s\'écrire comme 1.0 ou 1.2.3')
    if not (0 <= a < 1000 and 0 <= b < 100 and 0 <= c < 100):
        erreur('« version » : nombres trop grands')
    return a * 10000 + b * 100 + c


def programme_c(exe):
    if exe[:4] != b'\x7fELF':
        erreur('le programme n\'est pas un exécutable ELF')
    if exe[4] != 2 or exe[5] != 1 or struct.unpack_from('<H', exe, 18)[0] != 62:
        erreur('le programme doit être un exécutable x86-64 (64 bits)')
    if struct.unpack_from('<H', exe, 16)[0] != 2:
        erreur('le programme doit être un exécutable statique (pas une bibliothèque)')
    if struct.unpack_from('<Q', exe, 24)[0] < APP_BASE:
        erreur('le programme doit être lié avec le app.ld du kit (adresse 0x40000000)')
    if len(exe) > NATIVE_MAX:
        erreur(f'le programme dépasse {NATIVE_MAX >> 20} Mo')


def lire_icone(dossier, nom):
    if not nom:
        return b''
    p = os.path.join(dossier, nom)
    try:
        icone = open(p, 'rb').read()
    except OSError:
        erreur(f'icône introuvable : {p}')
    if icone[:8] != b'\x89PNG\r\n\x1a\n' and icone[:3] != b'\xff\xd8\xff':
        erreur('l\'icône doit être une image PNG ou JPEG')
    return icone


def main():
    args = sys.argv[1:]
    natif = len(args) in (2, 3) and args[0].endswith('.exe')
    if not natif and not (len(args) in (1, 2) and args[0].endswith('.lua')):
        sys.exit(__doc__)
    src = args[0]
    code = open(src, 'rb').read()
    texte = open(args[1], 'rb').read() if natif else code
    if texte.startswith(b'\xef\xbb\xbf'):
        texte = texte[3:]
        if not natif:
            code = texte
    try:
        m = manifeste(texte, fichier=natif)
    except UnicodeDecodeError:
        erreur('le manifeste doit être enregistré en UTF-8')
    if natif:
        programme_c(code)
    elif code[:1] == b'\x1b':
        erreur('le code Lua précompilé n\'est pas accepté : donnez le texte du programme')
    for k in ('nom', 'id'):
        if not m.get(k):
            erreur(f'il manque la ligne « @{k}: ... » dans le manifeste')
    ident = m['id']
    if len(ident) > 31 or not all(c.islower() and c.isascii() or c.isdigit() or c == '-' for c in ident):
        erreur('« id » : minuscules sans accents, chiffres et tirets, 31 caractères au plus')
    version = m.get('version', '1.0')
    dossier = os.path.dirname(os.path.abspath(args[1] if natif else src))
    icone = lire_icone(dossier, m.get('icone'))
    debut = HDR + len(icone)
    if natif:
        debut = (debut + 4095) & ~4095
        if debut > NATIVE_SLACK:
            erreur(f'l\'icône est trop grande ({len(icone)} octets)')
    corps = icone + b'\0' * (debut - HDR - len(icone)) + code
    if HDR + len(corps) > PKG_MAX:
        erreur(f'le paquet dépasse {PKG_MAX >> 20} Mo')
    h = bytearray(HDR)
    h[0:4] = b'FAPP'
    struct.pack_into('<HHII', h, 4, 3 if natif else 2, HDR, 1, numero(version))
    h[16:48] = champ(ident, 32, 'id')
    h[48:96] = champ(m['nom'], 48, 'nom')
    h[96:112] = champ(version, 16, 'version')
    h[112:160] = champ(m.get('auteur', ''), 48, 'auteur')
    h[160:176] = champ(m.get('categorie', 'bureautique'), 16, 'categorie')
    h[224:480] = champ(m.get('description', ''), 256, 'description')
    struct.pack_into('<5I', h, 480, HDR if icone else 0, len(icone), debut, len(code),
                     zlib.crc32(corps))
    fin = args[2] if natif and len(args) == 3 else args[1] if not natif and len(args) == 2 else None
    sortie = fin or os.path.join(os.path.dirname(src) or '.', ident + '.fapp')
    with open(sortie, 'wb') as f:
        f.write(bytes(h) + corps)
    print(f'{sortie} : {m["nom"]} {version} ({HDR + len(corps)} octets)')


if __name__ == '__main__':
    main()
