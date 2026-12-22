#!/usr/bin/env python3
"""farfapack.py -- make a FarfaOS application package (.fapp) from a Lua program.

    python3 tools/farfaos/farfapack.py programme.lua [sortie.fapp]

The program starts with its manifest, as in the Atelier Lua:

    -- @nom: Mon application
    -- @id: mon-application        (a-z, 0-9 and '-', 31 characters at most)
    -- @version: 1.0
    -- @auteur: Moi
    -- @description: Ce que fait mon application.
    -- @icone: icone.png           (optional: PNG or JPEG next to the program)

Same format as FarfaOS 2 (format 2 = Lua) and as Programme > Créer
l'application in the Atelier: see src/desktop/lua/fapp.c for the layout.
"""
import os
import struct
import sys
import zlib

HDR = 512
PKG_MAX = 32 << 20


def erreur(msg):
    sys.exit('farfapack : ' + msg)


def manifeste(code):
    m = {}
    for ligne in code.decode('utf-8').splitlines():
        t = ligne.strip()
        if not t:
            continue
        if not t.startswith('--'):
            break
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


def main():
    if len(sys.argv) not in (2, 3) or not sys.argv[1].endswith('.lua'):
        sys.exit(__doc__)
    src = sys.argv[1]
    code = open(src, 'rb').read()
    if code.startswith(b'\xef\xbb\xbf'):
        code = code[3:]
    try:
        m = manifeste(code)
    except UnicodeDecodeError:
        erreur('le programme doit être enregistré en UTF-8')
    if code[:1] == b'\x1b':
        erreur('le code Lua précompilé n\'est pas accepté : donnez le texte du programme')
    for k in ('nom', 'id'):
        if not m.get(k):
            erreur(f'il manque la ligne « -- @{k}: ... » au début du programme')
    ident = m['id']
    if len(ident) > 31 or not all(c.islower() and c.isascii() or c.isdigit() or c == '-' for c in ident):
        erreur('« id » : minuscules sans accents, chiffres et tirets, 31 caractères au plus')
    version = m.get('version', '1.0')
    icone = b''
    if m.get('icone'):
        p = os.path.join(os.path.dirname(os.path.abspath(src)), m['icone'])
        icone = open(p, 'rb').read()
        if icone[:8] != b'\x89PNG\r\n\x1a\n' and icone[:3] != b'\xff\xd8\xff':
            erreur('l\'icône doit être une image PNG ou JPEG')
    corps = icone + code
    if HDR + len(corps) > PKG_MAX:
        erreur(f'le paquet dépasse {PKG_MAX >> 20} Mo')
    h = bytearray(HDR)
    h[0:4] = b'FAPP'
    struct.pack_into('<HHII', h, 4, 2, HDR, 1, numero(version))
    h[16:48] = champ(ident, 32, 'id')
    h[48:96] = champ(m['nom'], 48, 'nom')
    h[96:112] = champ(version, 16, 'version')
    h[112:160] = champ(m.get('auteur', ''), 48, 'auteur')
    h[160:176] = champ(m.get('categorie', 'bureautique'), 16, 'categorie')
    h[224:480] = champ(m.get('description', ''), 256, 'description')
    struct.pack_into('<5I', h, 480, HDR if icone else 0, len(icone), HDR + len(icone), len(code),
                     zlib.crc32(corps))
    sortie = sys.argv[2] if len(sys.argv) == 3 else os.path.join(os.path.dirname(src) or '.', ident + '.fapp')
    with open(sortie, 'wb') as f:
        f.write(bytes(h) + corps)
    print(f'{sortie} : {m["nom"]} {version} ({HDR + len(corps)} octets)')


if __name__ == '__main__':
    main()
