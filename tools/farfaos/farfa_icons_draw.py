#!/usr/bin/env python3
"""Dessins des icônes de FarfaOS (copie de FarfaOS tools/genicons.py, MPL-2.0, même auteur).
Utilisé par genicons64.py ; ne produit rien seul.

Origine : icônes RGBA originales (16, 24, 32 px) et pointeur de souris.
Chaque icône est dessinée en 256x256 puis réduite (rendu lissé)."""
import sys, os, math
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from PIL import Image, ImageDraw, ImageFont

S = 256
FONT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'resources', 'fonts', 'Inter-Bold.ttf')


def canvas():
    return Image.new('RGBA', (S, S), (0, 0, 0, 0))


def vgrad(size, c1, c2):
    """dégradé vertical"""
    im = Image.new('RGBA', size)
    w, h = size
    px = im.load()
    for y in range(h):
        t = y / max(1, h - 1)
        c = tuple(int(c1[i] + (c2[i] - c1[i]) * t) for i in range(4))
        for x in range(w):
            px[x, y] = c
    return im


def rounded(im, box, r, fill_img=None, fill=None):
    mask = Image.new('L', (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle(box, r, fill=255)
    if fill_img is None:
        fill_img = Image.new('RGBA', (S, S), fill)
    else:
        full = Image.new('RGBA', (S, S), (0, 0, 0, 0))
        full.paste(fill_img, (int(box[0]), int(box[1])))
        fill_img = full
    im.alpha_composite(Image.composite(fill_img, Image.new('RGBA', (S, S), (0, 0, 0, 0)), mask))


def shadow(im, box, r, alpha=50):
    sh = canvas()
    ImageDraw.Draw(sh).rounded_rectangle((box[0], box[1] + 8, box[2], box[3] + 8), r, fill=(0, 0, 0, alpha))
    from PIL import ImageFilter
    sh = sh.filter(ImageFilter.GaussianBlur(8))
    im.alpha_composite(sh)


def folder(im):
    shadow(im, (24, 56, 232, 216), 18)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((24, 44, 120, 100), 16, fill=(230, 160, 20, 255))
    rounded(im, (24, 70, 232, 216), 18, vgrad((209, 147), (255, 214, 90, 255), (247, 178, 30, 255)))
    d.rounded_rectangle((24, 70, 232, 86), 8, fill=(255, 230, 140, 255))


def page(im, top=(255, 255, 255, 255), bottom=(238, 240, 245, 255), lines=(170, 178, 190, 255)):
    shadow(im, (52, 20, 204, 236), 16)
    rounded(im, (52, 20, 204, 236), 16, vgrad((153, 217), top, bottom))
    d = ImageDraw.Draw(im)
    for i, y in enumerate(range(76, 200, 28)):
        d.rounded_rectangle((80, y, 176 - (40 if i == 4 else 0), y + 10), 5, fill=lines)


def ic_files(im):
    folder(im)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((60, 120, 196, 136), 8, fill=(255, 255, 255, 120))


def ic_notepad(im):
    shadow(im, (40, 24, 216, 236), 22)
    rounded(im, (40, 24, 216, 236), 22, vgrad((177, 213), (64, 156, 255, 255), (0, 103, 192, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((64, 56, 192, 212), 12, fill=(255, 255, 255, 255))
    for i, y in enumerate(range(84, 200, 26)):
        d.rounded_rectangle((82, y, 174 - (44 if i == 4 else 0), y + 10), 5, fill=(120, 150, 190, 255))
    for x in (88, 128, 168):
        d.rounded_rectangle((x - 7, 32, x + 7, 70), 7, fill=(230, 240, 255, 255))


def ic_terminal(im):
    shadow(im, (20, 36, 236, 220), 26)
    rounded(im, (20, 36, 236, 220), 26, vgrad((217, 185), (60, 64, 72, 255), (24, 26, 30, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((20, 36, 236, 70), 26, fill=(80, 86, 96, 255))
    d.rectangle((20, 56, 236, 70), fill=(80, 86, 96, 255))
    d.line([(60, 104), (104, 136), (60, 168)], fill=(255, 255, 255, 255), width=18, joint='curve')
    d.rounded_rectangle((122, 160, 190, 176), 8, fill=(97, 214, 140, 255))


def ic_calc(im):
    shadow(im, (44, 20, 212, 236), 24)
    rounded(im, (44, 20, 212, 236), 24, vgrad((169, 217), (74, 78, 88, 255), (40, 42, 48, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((64, 40, 192, 90), 10, fill=(185, 220, 255, 255))
    for r in range(3):
        for c in range(3):
            x, y = 64 + c * 46, 106 + r * 40
            col = (0, 120, 215, 255) if (c == 2 and r == 2) else (215, 218, 226, 255)
            d.rounded_rectangle((x, y, x + 36, y + 30), 8, fill=col)


def ic_settings(im):
    from PIL import ImageFilter
    sh = canvas()
    ImageDraw.Draw(sh).ellipse((36, 44, 220, 228), fill=(0, 0, 0, 60))
    im.alpha_composite(sh.filter(ImageFilter.GaussianBlur(8)))
    g = canvas()
    d = ImageDraw.Draw(g)
    cx = cy = 128
    pts = []
    for i in range(16):
        a = i * math.pi / 8
        for k, rr in ((-0.22, 104), (0.22, 104)) if i % 2 == 0 else ((-0.18, 84), (0.18, 84)):
            pts.append((cx + rr * math.cos(a + k), cy + rr * math.sin(a + k)))
    d.polygon(pts, fill=(255, 255, 255, 255))
    d.ellipse((cx - 86, cy - 86, cx + 86, cy + 86), fill=(255, 255, 255, 255))
    grad = vgrad((S, S), (140, 150, 168, 255), (88, 96, 112, 255))
    im.alpha_composite(Image.composite(grad, canvas(), g.split()[3]))
    d = ImageDraw.Draw(im)
    d.ellipse((cx - 36, cy - 36, cx + 36, cy + 36), fill=(0, 0, 0, 0))
    hole = canvas()
    ImageDraw.Draw(hole).ellipse((cx - 38, cy - 38, cx + 38, cy + 38), fill=(255, 255, 255, 255))
    a = im.split()[3].point(lambda v: v)
    m = hole.split()[3]
    a = Image.composite(Image.new('L', (S, S), 0), a, m)
    im.putalpha(a)
    ImageDraw.Draw(im).ellipse((cx - 40, cy - 40, cx + 40, cy + 40), outline=(60, 66, 80, 255), width=8)


def ic_clock(im):
    from PIL import ImageFilter
    sh = canvas()
    ImageDraw.Draw(sh).ellipse((24, 32, 232, 240), fill=(0, 0, 0, 70))
    im.alpha_composite(sh.filter(ImageFilter.GaussianBlur(8)))
    d = ImageDraw.Draw(im)
    d.ellipse((24, 24, 232, 232), fill=(0, 103, 192, 255))
    d.ellipse((44, 44, 212, 212), fill=(255, 255, 255, 255))
    for i in range(12):
        a = i * math.pi / 6
        r1, r2 = (66, 78) if i % 3 else (58, 78)
        d.line([(128 + r1 * math.cos(a), 128 + r1 * math.sin(a)), (128 + r2 * math.cos(a), 128 + r2 * math.sin(a))],
               fill=(120, 130, 150, 255), width=6)
    d.line([(128, 128), (128, 70)], fill=(30, 30, 40, 255), width=14)
    d.line([(128, 128), (172, 150)], fill=(30, 30, 40, 255), width=12)
    d.ellipse((116, 116, 140, 140), fill=(0, 103, 192, 255))


def ic_info(im):
    d = ImageDraw.Draw(im)
    d.ellipse((20, 20, 236, 236), fill=(0, 120, 212, 255))
    d.ellipse((112, 54, 144, 86), fill=(255, 255, 255, 255))
    d.rounded_rectangle((112, 104, 144, 200), 14, fill=(255, 255, 255, 255))


def ic_folder(im):
    folder(im)


def ic_doc(im):
    page(im)
    d = ImageDraw.Draw(im)
    d.polygon([(160, 20), (204, 64), (160, 64)], fill=(205, 212, 225, 255))


def ic_start(im):
    # logo FarfaOS : orbe en dégradé bleu-violet avec un « F » blanc
    g = vgrad((S, S), (56, 182, 255, 255), (104, 64, 230, 255))
    m = Image.new('L', (S, S), 0)
    ImageDraw.Draw(m).rounded_rectangle((16, 16, 240, 240), 64, fill=255)
    im.alpha_composite(Image.composite(g, canvas(), m))
    d = ImageDraw.Draw(im)
    d.line([(178, 72), (86, 72), (86, 190)], fill=(255, 255, 255, 255), width=28, joint='curve')     # « F »
    d.line([(86, 130), (160, 130)], fill=(255, 255, 255, 255), width=26)


def ic_power(im):
    d = ImageDraw.Draw(im)
    d.arc((44, 52, 212, 220), -60, 240, fill=(60, 60, 70, 255), width=20)
    d.rounded_rectangle((118, 28, 138, 134), 10, fill=(60, 60, 70, 255))


def ic_restart(im):
    d = ImageDraw.Draw(im)
    d.arc((44, 44, 212, 212), 20, 300, fill=(60, 60, 70, 255), width=20)
    d.polygon([(168, 32), (214, 86), (150, 100)], fill=(60, 60, 70, 255))


def ic_user(im):
    d = ImageDraw.Draw(im)
    d.ellipse((8, 8, 248, 248), fill=(0, 103, 192, 255))
    d.ellipse((88, 52, 168, 132), fill=(255, 255, 255, 255))
    d.pieslice((52, 142, 204, 298), 180, 360, fill=(255, 255, 255, 255))
    m = Image.new('L', (S, S), 0)
    ImageDraw.Draw(m).ellipse((8, 8, 248, 248), fill=255)
    a = Image.composite(im.split()[3], Image.new('L', (S, S), 0), m)
    im.putalpha(a)


def ic_search(im):
    d = ImageDraw.Draw(im)
    d.ellipse((40, 40, 170, 170), outline=(60, 60, 70, 255), width=22)
    d.line([(150, 150), (214, 214)], fill=(60, 60, 70, 255), width=26)


def ic_paint(im):
    # palette de peintre avec pinceau
    shadow(im, (28, 44, 228, 220), 90)
    pal = canvas()
    d = ImageDraw.Draw(pal)
    d.ellipse((28, 44, 228, 220), fill=(255, 255, 255, 255))
    d.ellipse((150, 140, 196, 186), fill=(0, 0, 0, 0))
    grad = vgrad((S, S), (250, 236, 210, 255), (226, 196, 150, 255))
    im.alpha_composite(Image.composite(grad, canvas(), pal.split()[3]))
    d = ImageDraw.Draw(im)
    for (x, y), c in zip([(70, 84), (116, 66), (166, 80), (64, 136), (100, 174)],
                         [(232, 64, 60), (250, 190, 40), (60, 170, 90), (40, 120, 220), (150, 80, 200)]):
        d.ellipse((x - 17, y - 17, x + 17, y + 17), fill=c + (255,))
    d.line([(132, 150), (226, 26)], fill=(120, 80, 50, 255), width=16)
    d.polygon([(118, 150), (146, 164), (124, 198), (100, 196)], fill=(60, 60, 70, 255))


def ic_taskmgr(im):
    shadow(im, (28, 36, 228, 220), 24)
    rounded(im, (28, 36, 228, 220), 24, vgrad((201, 185), (255, 255, 255, 255), (232, 238, 246, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((28, 36, 228, 76), 20, fill=(34, 120, 70, 255))
    d.rectangle((28, 60, 228, 76), fill=(34, 120, 70, 255))
    pts = [(48, 180), (82, 150), (108, 166), (140, 104), (170, 136), (206, 96)]
    poly = pts + [(206, 204), (48, 204)]
    d.polygon(poly, fill=(120, 210, 150, 255))
    d.line(pts, fill=(20, 140, 70, 255), width=10, joint='curve')


def ic_calendar(im):
    shadow(im, (32, 32, 224, 228), 26)
    rounded(im, (32, 32, 224, 228), 26, vgrad((193, 197), (255, 255, 255, 255), (236, 240, 246, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((32, 32, 224, 92), 26, fill=(0, 103, 192, 255))
    d.rectangle((32, 66, 224, 92), fill=(0, 103, 192, 255))
    for r in range(3):
        for c in range(4):
            x, y = 56 + c * 40, 112 + r * 34
            col = (232, 64, 60, 255) if (r == 1 and c == 2) else (150, 160, 175, 255)
            d.rounded_rectangle((x, y, x + 24, y + 20), 5, fill=col)


def _bin(im, full):
    shadow(im, (52, 60, 204, 236), 18)
    body = canvas()
    ImageDraw.Draw(body).polygon([(54, 70), (202, 70), (186, 232), (70, 232)], fill=(255, 255, 255, 255))
    grad = vgrad((S, S), (226, 236, 248, 255), (176, 196, 222, 255))
    im.alpha_composite(Image.composite(grad, canvas(), body.split()[3]))
    d = ImageDraw.Draw(im)
    for x in (98, 128, 158):
        d.line([(x, 96), (x - (x - 128) * 0.15, 208)], fill=(120, 140, 170, 255), width=8)
    if full:
        d.polygon([(62, 74), (84, 10), (140, 26), (124, 80)], fill=(255, 255, 255, 255), outline=(150, 160, 180, 255))
        d.polygon([(120, 76), (150, 16), (204, 40), (180, 84)], fill=(255, 214, 90, 255), outline=(200, 150, 30, 255))
        d.line([(92, 34), (126, 44)], fill=(0, 120, 215, 255), width=8)
        d.line([(88, 50), (120, 60)], fill=(0, 120, 215, 255), width=8)
    else:
        d.rounded_rectangle((44, 58, 212, 78), 8, fill=(140, 160, 190, 255))


def ic_trash(im):
    _bin(im, False)


def ic_trash_full(im):
    _bin(im, True)


def ic_image(im):
    shadow(im, (36, 44, 220, 212), 20)
    rounded(im, (36, 44, 220, 212), 20, vgrad((185, 169), (130, 200, 255, 255), (60, 140, 230, 255)))
    d = ImageDraw.Draw(im)
    d.polygon([(36, 190), (100, 116), (150, 170), (178, 140), (220, 190), (220, 196), (36, 196)], fill=(60, 170, 90, 255))
    d.ellipse((150, 70, 186, 106), fill=(255, 220, 80, 255))


def ic_usb(im):
    # clé USB couchée en diagonale
    key = canvas()
    d = ImageDraw.Draw(key)
    d.rounded_rectangle((60, 92, 176, 164), 18, fill=(255, 255, 255, 255))
    grad = vgrad((S, S), (90, 100, 115, 255), (45, 52, 62, 255))
    body = Image.composite(grad, canvas(), key.split()[3])
    conn = canvas()
    dc = ImageDraw.Draw(conn)
    dc.rectangle((176, 104, 226, 152), fill=(205, 210, 218, 255))
    dc.rectangle((190, 116, 202, 126), fill=(120, 126, 136, 255))
    dc.rectangle((210, 116, 220, 126), fill=(120, 126, 136, 255))
    dc.rectangle((190, 130, 202, 140), fill=(120, 126, 136, 255))
    dc.rectangle((210, 130, 220, 140), fill=(120, 126, 136, 255))
    lay = canvas(); lay.alpha_composite(conn); lay.alpha_composite(body)
    ImageDraw.Draw(lay).ellipse((76, 118, 96, 138), fill=(0, 140, 255, 255))
    lay = lay.rotate(35, resample=Image.BICUBIC, center=(128, 128))
    shadow(im, (60, 70, 200, 190), 30)
    im.alpha_composite(lay)


def ic_drive(im):
    shadow(im, (30, 86, 226, 186), 18)
    rounded(im, (30, 86, 226, 186), 18, vgrad((197, 101), (236, 240, 246, 255), (190, 198, 210, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((44, 150, 212, 172), 8, fill=(120, 130, 146, 255))
    d.ellipse((186, 104, 202, 120), fill=(60, 190, 90, 255))


def ic_install(im):
    # disque dur et flèche bleue descendante : installer sur le disque
    shadow(im, (30, 118, 226, 214), 18)
    rounded(im, (30, 118, 226, 214), 18, vgrad((197, 97), (236, 240, 246, 255), (190, 198, 210, 255)))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((44, 178, 212, 198), 8, fill=(120, 130, 146, 255))
    d.ellipse((186, 134, 202, 150), fill=(60, 190, 90, 255))
    d.rounded_rectangle((104, 18, 152, 92), 10, fill=(0, 103, 192, 255))
    d.polygon([(70, 80), (186, 80), (128, 140)], fill=(0, 103, 192, 255))


def ic_web(im):
    # globe : disque bleu, méridiens et parallèles
    shadow(im, (28, 28, 228, 228), 100)
    d = ImageDraw.Draw(im)
    rounded(im, (28, 28, 228, 228), 100, vgrad((201, 201), (64, 170, 255, 255), (0, 96, 200, 255)))
    w = (255, 255, 255, 200)
    d.ellipse((28, 28, 228, 228), outline=w, width=8)
    d.ellipse((88, 28, 168, 228), outline=w, width=8)
    d.line((128, 28, 128, 228), fill=w, width=8)
    d.line((28, 128, 228, 128), fill=w, width=8)
    d.arc((40, 50, 216, 110), 180, 360, fill=w, width=7)
    d.arc((40, 146, 216, 206), 0, 180, fill=w, width=7)


def ic_photos(im):
    # Photos : paysage dans un cadre aux couleurs vives
    shadow(im, (24, 40, 232, 216), 26)
    rounded(im, (24, 40, 232, 216), 26, vgrad((209, 177), (255, 196, 120, 255), (255, 120, 140, 255)))
    d = ImageDraw.Draw(im)
    lay = canvas(); dl = ImageDraw.Draw(lay)
    dl.polygon([(24, 216), (24, 176), (96, 104), (150, 160), (184, 128), (232, 176), (232, 216)], fill=(120, 60, 160, 255))
    dl.polygon([(24, 216), (24, 196), (110, 150), (232, 200), (232, 216)], fill=(80, 40, 120, 255))
    mask = Image.new('L', (S, S), 0); ImageDraw.Draw(mask).rounded_rectangle((24, 40, 232, 216), 26, fill=255)
    im.alpha_composite(Image.composite(lay, canvas(), mask))
    d.ellipse((160, 62, 202, 104), fill=(255, 245, 200, 255))


def ic_media(im):
    # Lecteur multimédia : disque orange et triangle de lecture
    shadow(im, (28, 28, 228, 228), 100)
    rounded(im, (28, 28, 228, 228), 100, vgrad((201, 201), (255, 150, 60, 255), (230, 70, 40, 255)))
    d = ImageDraw.Draw(im)
    d.polygon([(100, 78), (100, 178), (186, 128)], fill=(255, 255, 255, 255))


def ic_mines(im):
    # Démineur : case grise et mine
    shadow(im, (28, 28, 228, 228), 24)
    rounded(im, (28, 28, 228, 228), 24, vgrad((201, 201), (220, 226, 236, 255), (170, 180, 196, 255)))
    d = ImageDraw.Draw(im)
    for a in range(0, 360, 45):
        x, y = 128 + 78 * math.cos(math.radians(a)), 136 + 78 * math.sin(math.radians(a))
        d.line([(128, 136), (x, y)], fill=(40, 44, 52, 255), width=14)
    d.ellipse((72, 80, 184, 192), fill=(40, 44, 52, 255))
    d.ellipse((96, 100, 124, 128), fill=(255, 255, 255, 220))


def ic_2048(im):
    # 2048 : tuile dorée
    shadow(im, (28, 28, 228, 228), 28)
    rounded(im, (28, 28, 228, 228), 28, vgrad((201, 201), (250, 210, 90, 255), (236, 170, 40, 255)))
    d = ImageDraw.Draw(im)
    f = ImageFont.truetype(FONT, 74)
    w = d.textlength('2048', font=f)
    d.text((128 - w / 2, 84), '2048', font=f, fill=(255, 255, 255, 255))


def ic_snake(im):
    # Serpent : serpent vert sur fond sombre, et une pomme
    shadow(im, (28, 28, 228, 228), 28)
    rounded(im, (28, 28, 228, 228), 28, vgrad((201, 201), (40, 52, 70, 255), (20, 28, 40, 255)))
    d = ImageDraw.Draw(im)
    pts = [(60, 190), (60, 140), (120, 140), (120, 90), (190, 90)]
    d.line(pts, fill=(80, 210, 110, 255), width=34, joint='curve')
    d.ellipse((172, 72, 208, 108), fill=(80, 210, 110, 255))
    d.ellipse((186, 80, 196, 90), fill=(20, 28, 40, 255))
    d.ellipse((160, 160, 200, 200), fill=(235, 70, 60, 255))


def ic_audio(im):
    # fichier son : page et note de musique
    page(im, lines=(246, 247, 250, 255))
    d = ImageDraw.Draw(im)
    d.ellipse((84, 162, 124, 196), fill=(230, 90, 40, 255))
    d.rectangle((114, 80, 126, 180), fill=(230, 90, 40, 255))
    d.polygon([(114, 76), (170, 92), (170, 120), (126, 106)], fill=(230, 90, 40, 255))


def ic_video(im):
    # fichier vidéo : page et pellicule
    page(im, lines=(246, 247, 250, 255))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((70, 92, 186, 182), 10, fill=(60, 70, 90, 255))
    for y in (100, 166):
        for x in range(80, 180, 20):
            d.rectangle((x, y, x + 10, y + 8), fill=(255, 255, 255, 255))
    d.polygon([(112, 118), (112, 156), (146, 137)], fill=(255, 150, 60, 255))


def ic_mail(im):
    # Courrier : enveloppe bleue
    shadow(im, (24, 52, 232, 204), 22)
    rounded(im, (24, 52, 232, 204), 22, vgrad((209, 153), (90, 180, 255, 255), (20, 110, 220, 255)))
    d = ImageDraw.Draw(im)
    w = (255, 255, 255, 255)
    d.line([(40, 72), (128, 140), (216, 72)], fill=w, width=14, joint='curve')
    d.line([(40, 188), (104, 124)], fill=(255, 255, 255, 150), width=10)
    d.line([(216, 188), (152, 124)], fill=(255, 255, 255, 150), width=10)


def ic_apps(im):
    """Applications : quatre tuiles arrondies de couleur"""
    shadow(im, (36, 36, 220, 220), 28)
    cols = [((66, 133, 244, 255), (25, 103, 210, 255)), ((52, 168, 83, 255), (24, 128, 56, 255)),
            ((251, 188, 5, 255), (234, 134, 0, 255)), ((234, 67, 53, 255), (197, 34, 31, 255))]
    for k, (c1, c2) in enumerate(cols):
        x, y = 36 + (k % 2) * 96, 36 + (k // 2) * 96
        rounded(im, (x, y, x + 88, y + 88), 22, vgrad((89, 89), c1, c2))


def crescent(im, cx, cy, r, cut, fill):
    """croissant de lune : disque moins un disque décalé vers le haut à droite"""
    m = Image.new('L', (S, S), 0)
    d = ImageDraw.Draw(m)
    d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=255)
    d.ellipse((cx - r + cut, cy - r - cut * 0.6, cx + r + cut, cy + r - cut * 0.6), fill=0)
    im.alpha_composite(Image.composite(Image.new('RGBA', (S, S), fill), Image.new('RGBA', (S, S), (0, 0, 0, 0)), m))


def ic_lua(im):
    """Atelier Lua (et fichiers .lua) : carré bleu nuit, croissant de lune et lignes de code"""
    shadow(im, (28, 28, 228, 228), 40)
    rounded(im, (28, 28, 228, 228), 40, vgrad((201, 201), (52, 84, 196, 255), (24, 36, 120, 255)))
    crescent(im, 156, 96, 44, 30, (255, 214, 90, 255))
    d = ImageDraw.Draw(im)
    for k, (x, w) in enumerate(((60, 70), (84, 92), (84, 60), (60, 104))):
        y = 132 + k * 22
        d.rounded_rectangle((x, y, x + w, y + 11), 5, fill=(160, 200, 255, 255) if k != 1 else (255, 255, 255, 255))


def ic_pdf(im):
    """Lecteur PDF (et documents .pdf) : page, bandeau rouge « PDF »"""
    page(im)
    d = ImageDraw.Draw(im)
    d.polygon([(160, 20), (204, 64), (160, 64)], fill=(205, 212, 225, 255))
    for y in (84, 104):
        d.rounded_rectangle((84, y, 172, y + 8), 4, fill=(190, 198, 212, 255))
    shadow(im, (34, 128, 222, 196), 14)
    rounded(im, (34, 128, 222, 196), 14, vgrad((189, 69), (236, 72, 64, 255), (196, 32, 32, 255)))
    try:
        from PIL import ImageFont
        f = ImageFont.truetype('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf', 50)
        ImageDraw.Draw(im).text((128, 162), 'PDF', font=f, fill=(255, 255, 255, 255), anchor='mm')
    except OSError:
        pass


def ic_luaapp(im):
    """icône par défaut d'une application écrite en Lua"""
    shadow(im, (24, 24, 232, 232), 48)
    rounded(im, (24, 24, 232, 232), 48, vgrad((209, 209), (132, 94, 247, 255), (82, 48, 182, 255)))
    crescent(im, 120, 136, 70, 46, (255, 255, 255, 255))
    d = ImageDraw.Draw(im)
    d.ellipse((168, 62, 196, 90), fill=(255, 214, 90, 255))


GLYPH = (176, 104, 0, 255)


def ufolder(im, kind):
    """dossier personnel : dossier jaune + pictogramme sur sa face avant"""
    folder(im)
    d = ImageDraw.Draw(im)
    c = GLYPH
    cx, cy = 128, 152
    if kind == 'desk':                       # écran
        d.rounded_rectangle((cx - 44, cy - 36, cx + 44, cy + 22), 8, outline=c, width=12)
        d.rectangle((cx - 8, cy + 22, cx + 8, cy + 36), fill=c)
        d.rounded_rectangle((cx - 30, cy + 32, cx + 30, cy + 44), 6, fill=c)
    elif kind == 'docs':                     # page
        d.rounded_rectangle((cx - 32, cy - 44, cx + 32, cy + 44), 8, outline=c, width=11)
        for y in (-16, 4, 22):
            d.rounded_rectangle((cx - 16, cy + y - 4, cx + 16, cy + y + 4), 4, fill=c)
    elif kind == 'pics':                     # paysage
        d.rounded_rectangle((cx - 48, cy - 38, cx + 48, cy + 38), 9, outline=c, width=11)
        d.polygon([(cx - 36, cy + 28), (cx - 8, cy - 6), (cx + 14, cy + 28)], fill=c)
        d.polygon([(cx, cy + 28), (cx + 20, cy + 4), (cx + 38, cy + 28)], fill=c)
        d.ellipse((cx + 14, cy - 26, cx + 32, cy - 8), fill=c)
    elif kind == 'music':                    # note
        d.ellipse((cx - 40, cy + 8, cx - 8, cy + 36), fill=c)
        d.rectangle((cx - 18, cy - 44, cx - 6, cy + 24), fill=c)
        d.polygon([(cx - 18, cy - 46), (cx + 34, cy - 28), (cx + 34, cy - 10), (cx - 6, cy - 22)], fill=c)
    elif kind == 'videos':                   # film + lecture
        d.rounded_rectangle((cx - 48, cy - 34, cx + 48, cy + 34), 9, outline=c, width=11)
        d.polygon([(cx - 14, cy - 18), (cx - 14, cy + 18), (cx + 18, cy)], fill=c)
    elif kind == 'dl':                       # flèche vers le bas
        d.rectangle((cx - 8, cy - 46, cx + 8, cy + 6), fill=c)
        d.polygon([(cx - 30, cy - 6), (cx + 30, cy - 6), (cx, cy + 24)], fill=c)
        d.rounded_rectangle((cx - 42, cy + 32, cx + 42, cy + 44), 6, fill=c)


ICONS = [('files', ic_files), ('notepad', ic_notepad), ('terminal', ic_terminal), ('calc', ic_calc),
         ('settings', ic_settings), ('clock', ic_clock), ('info', ic_info), ('folder', ic_folder),
         ('doc', ic_doc), ('start', ic_start), ('power', ic_power), ('restart', ic_restart),
         ('user', ic_user), ('search', ic_search), ('paint', ic_paint), ('taskmgr', ic_taskmgr),
         ('calendar', ic_calendar), ('trash', ic_trash), ('trash_full', ic_trash_full), ('image', ic_image),
         ('usb', ic_usb), ('drive', ic_drive), ('install', ic_install), ('web', ic_web),
         ('photos', ic_photos), ('media', ic_media), ('mines', ic_mines), ('g2048', ic_2048),
         ('snake', ic_snake), ('audio', ic_audio), ('video', ic_video), ('mail', ic_mail)] + \
        [('f_' + k, (lambda k: lambda im: ufolder(im, k))(k)) for k in ('desk', 'docs', 'pics', 'music', 'videos', 'dl')] + \
        [('apps', ic_apps), ('lua', ic_lua), ('pdf', ic_pdf), ('luaapp', ic_luaapp)]


