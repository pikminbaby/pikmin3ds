# Bottom-screen art for the 3DS port: original artwork, rendered at 4x and filtered down.
import math, random, json
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageChops

S = 4                      # supersampling
W, H = 320, 240
import os, sys
_HERE = os.path.dirname(os.path.abspath(__file__))
FONT = os.path.join(_HERE, 'fonts', 'fredoka-latin-700-normal.woff')
FONT6 = os.path.join(_HERE, 'fonts', 'fredoka-latin-600-normal.woff')
sys.path.insert(0, os.path.join(_HERE, '..', 'cia'))
rnd = random.Random(7)

def font(px, f=FONT): return ImageFont.truetype(f, int(px * S))
def rgba(h, a=255):
    h = h.lstrip('#'); return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16), a)
def canvas(w=W, h=H, c=(0, 0, 0, 0)): return Image.new('RGBA', (w * S, h * S), c)
def down(im): return im.resize((im.width // S, im.height // S), Image.LANCZOS)
def blur(im, r): return im.filter(ImageFilter.GaussianBlur(r * S))
def over(dst, src, xy=(0, 0)):
    dst.alpha_composite(src, (int(xy[0]), int(xy[1])))

def vgrad(w, h, top, bot):
    t = np.linspace(0, 1, h)[:, None, None]
    a = np.array(top, float)[None, None, :]; b = np.array(bot, float)[None, None, :]
    arr = (a * (1 - t) + b * t) * np.ones((h, w, 1))
    return Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')

def mask_rrect(w, h, box, r):
    m = Image.new('L', (w, h), 0)
    ImageDraw.Draw(m).rounded_rectangle([c * S for c in box], radius=r * S, fill=255)
    return m

def shadow(base, m, off=(0, 2), rad=3, alpha=0.45):
    sh = Image.new('RGBA', base.size, (6, 20, 8, 0))
    a = m.point(lambda v: int(v * alpha))
    sh.putalpha(a)
    sh = blur(sh, rad)
    over(base, sh, (off[0] * S, off[1] * S))

def leaf_poly(cx, cy, length, width, ang, bend=0.15, n=40):
    pts_l, pts_r = [], []
    for i in range(n + 1):
        t = i / n
        x = (t - 0.5) * length
        wv = math.sin(math.pi * t) ** 0.9 * width / 2
        yb = bend * length * (t - 0.5) ** 2 * 2
        pts_l.append((x, yb - wv)); pts_r.append((x, yb + wv))
    pts = pts_l + pts_r[::-1]
    ca, sa = math.cos(ang), math.sin(ang)
    return [((cx + px * ca - py * sa) * S, (cy + px * sa + py * ca) * S) for px, py in pts]

def draw_leaf(im, cx, cy, length, width, ang, col, vein=None, bend=0.15, shade=True):
    layer = Image.new('RGBA', im.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    d.polygon(leaf_poly(cx, cy, length, width, ang, bend), fill=col)
    if shade:   # lighter upper half
        hl = Image.new('RGBA', im.size, (0, 0, 0, 0))
        ImageDraw.Draw(hl).polygon(leaf_poly(cx - math.sin(ang) * width * 0.12, cy + math.cos(ang) * width * -0.12, length * 0.92, width * 0.55, ang, bend),
                                   fill=(255, 255, 230, 38))
        layer.alpha_composite(hl)
    if vein:
        ca, sa = math.cos(ang), math.sin(ang)
        p0 = (cx - ca * length * 0.46, cy - sa * length * 0.46); p1 = (cx + ca * length * 0.46, cy + sa * length * 0.46)
        d.line([(p0[0] * S, p0[1] * S), (p1[0] * S, p1[1] * S)], fill=vein, width=max(1, int(0.8 * S)))
        for k in range(1, 5):
            t = -0.35 + k * 0.17
            bx, by = cx + ca * length * t, cy + sa * length * t
            for sgn in (-1, 1):
                ex = bx + ca * length * 0.09 - sa * sgn * width * 0.32
                ey = by + sa * length * 0.09 + ca * sgn * width * 0.32
                d.line([(bx * S, by * S), (ex * S, ey * S)], fill=vein, width=max(1, int(0.55 * S)))
    im.alpha_composite(layer)

def text(im, xy, s, px, col, anchor='la', f=FONT, stroke=0, stroke_col=None, emboss=None):
    d = ImageDraw.Draw(im)
    fo = font(px, f)
    x, y = xy[0] * S, xy[1] * S
    if emboss:
        d.text((x, y + emboss[1] * S), s, font=fo, fill=emboss[0], anchor=anchor, stroke_width=int(stroke * S), stroke_fill=emboss[0])
    d.text((x, y), s, font=fo, fill=col, anchor=anchor, stroke_width=int(stroke * S), stroke_fill=stroke_col)

# ---------------------------------------------------------------- layout (screen px)
TOP = (6, 4, 314, 34)
RAD_C = (95.0, 124.0); RAD_R = 82.0; GLASS_R = 69.0
RIGHT = (186, 42, 314, 206)
BOT = (6, 212, 314, 236)
SUN_TRACK = (78, 13, 232, 25)
HEALTH = (36, 219, 124, 229)
LAYOUT = {}

# ---------------------------------------------------------------- background
def background():
    im = vgrad(W * S, H * S, rgba('#2f6a35'), rgba('#10301a'))
    # warm light from the top left
    yy, xx = np.mgrid[0:H * S, 0:W * S]
    d = np.sqrt((xx - 40 * S) ** 2 + (yy + 30 * S) ** 2) / (260 * S)
    glow = np.clip(1 - d, 0, 1) ** 2 * 120
    arr = np.array(im).astype(float)
    arr[..., 0] += glow * 0.55; arr[..., 1] += glow * 0.75; arr[..., 2] += glow * 0.25
    im = Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')
    # far foliage: big soft leaves
    far = canvas()
    for _ in range(26):
        cx, cy = rnd.uniform(-20, 340), rnd.uniform(-20, 260)
        L = rnd.uniform(60, 120)
        draw_leaf(far, cx, cy, L, L * rnd.uniform(0.32, 0.42), rnd.uniform(0, math.pi * 2),
                  (rnd.randint(10, 30), rnd.randint(45, 80), rnd.randint(18, 35), 150), shade=False, bend=rnd.uniform(-0.2, 0.2))
    over(im, blur(far, 4))
    # bokeh
    bk = canvas()
    d = ImageDraw.Draw(bk)
    for _ in range(34):
        cx, cy, r = rnd.uniform(0, 320), rnd.uniform(0, 240), rnd.uniform(3, 14)
        c = rnd.choice([(220, 255, 150), (255, 240, 170), (170, 230, 140)])
        d.ellipse([(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S], fill=c + (rnd.randint(14, 40),))
    over(im, blur(bk, 1.6))
    # near leaves around the edges, sharp and veined
    near = canvas()
    for (cx, cy, L, a, c) in [(-6, 70, 70, 0.35, '#2c6a2a'), (8, 230, 80, -0.6, '#245a24'), (330, 120, 78, 2.9, '#2a6428'),
                              (300, 245, 70, -2.3, '#2f702c'), (190, -8, 62, 0.2, '#2a6026'), (-10, 150, 56, 0.9, '#32762f')]:
        draw_leaf(near, cx, cy, L, L * 0.38, a, rgba(c, 235), vein=rgba('#1b4419', 200))
    over(im, blur(near, 0.4))
    # grain + vignette
    arr = np.array(im).astype(float)
    n = np.random.default_rng(3).normal(0, 4.0, (H * S, W * S, 1))
    arr[..., :3] += n
    v = ((xx / (W * S) - 0.5) ** 2 * 1.3 + (yy / (H * S) - 0.5) ** 2) 
    arr[..., :3] *= (1 - np.clip(v, 0, 1)[..., None] * 0.55)
    im = Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')
    return im

def panel(im, box, r, fill_top='#fffbe9', fill_bot='#efe5c4', border='#7cb342', alpha=246):
    m = mask_rrect(im.width, im.height, box, r)
    shadow(im, m, (0, 2), 3, 0.55)
    g = vgrad(im.width, im.height, rgba(fill_top, alpha), rgba(fill_bot, alpha))
    layer = Image.new('RGBA', im.size, (0, 0, 0, 0)); layer.paste(g, (0, 0), m)
    over(im, layer)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([c * S for c in box], radius=r * S, outline=rgba(border), width=int(2 * S))
    inner = (box[0] + 2, box[1] + 2, box[2] - 2, box[3] - 2)
    d.rounded_rectangle([c * S for c in inner], radius=(r - 2) * S, outline=(255, 255, 255, 120), width=int(1 * S))

def sprout(im, cx, cy, size, col, dark):
    # a seedling: a curved stem with one big leaf and a small one (generic)
    d = ImageDraw.Draw(im)
    pts = []
    for i in range(21):
        t = i / 20
        pts.append(((cx + math.sin(t * 2.2) * size * 0.07) * S, (cy + size * 0.42 - t * size * 0.62) * S))
    d.line(pts, fill=rgba(col), width=int(max(1.2, size * 0.085) * S), joint='curve')
    tipx, tipy = cx + math.sin(2.2) * size * 0.07, cy - size * 0.20
    draw_leaf(im, tipx + size * 0.20, tipy - size * 0.16, size * 0.58, size * 0.27, math.radians(-38), rgba(col), vein=rgba(dark, 90), bend=-0.12)
    draw_leaf(im, cx - size * 0.17, cy + size * 0.06, size * 0.36, size * 0.17, math.radians(-158), rgba(col), vein=rgba(dark, 90), bend=0.12)

def cog(im, cx, cy, r, col):
    d = ImageDraw.Draw(im)
    pts = []
    for i in range(48):
        a = i / 48 * math.pi * 2
        rr = r if (i // 3) % 2 == 0 else r * 0.78
        pts.append(((cx + math.cos(a) * rr) * S, (cy + math.sin(a) * rr) * S))
    d.polygon(pts, fill=rgba(col))
    d.ellipse([(cx - r * 0.38) * S, (cy - r * 0.38) * S, (cx + r * 0.38) * S, (cy + r * 0.38) * S], fill=rgba('#f6efd6'))

def heart(im, cx, cy, r, col):
    d = ImageDraw.Draw(im)
    pts = []
    for i in range(80):
        t = i / 80 * math.pi * 2
        x = 16 * math.sin(t) ** 3
        y = -(13 * math.cos(t) - 5 * math.cos(2 * t) - 2 * math.cos(3 * t) - math.cos(4 * t))
        pts.append(((cx + x * r / 17) * S, (cy + y * r / 17) * S))
    d.polygon(pts, fill=rgba(col))
    d.ellipse([(cx - r * 0.55) * S, (cy - r * 0.55) * S, (cx - r * 0.15) * S, (cy - r * 0.2) * S], fill=(255, 255, 255, 110))

def radar_frame(im):
    cx, cy = RAD_C
    d = ImageDraw.Draw(im)
    def circ(r): return [(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S]
    m = Image.new('L', im.size, 0); ImageDraw.Draw(m).ellipse(circ(RAD_R), fill=255)
    shadow(im, m, (0, 3), 4, 0.6)
    # ring body: cream with a soft bevel
    ring = canvas()
    rd = ImageDraw.Draw(ring)
    rd.ellipse(circ(RAD_R), fill=rgba('#f3ebcf'))
    rd.ellipse(circ(RAD_R - 1.5), fill=rgba('#fffbea'))
    rd.ellipse(circ(GLASS_R + 3.5), fill=rgba('#7cb342'))
    rd.ellipse(circ(GLASS_R + 1.2), fill=rgba('#3d6b26'))
    rd.ellipse(circ(GLASS_R), fill=(0, 0, 0, 0))
    over(im, ring)
    d.ellipse(circ(RAD_R), outline=rgba('#6a9a3a'), width=int(1.6 * S))
    # tick marks on the ring
    for i in range(24):
        a = i / 24 * math.pi * 2 - math.pi / 2
        r0, r1 = GLASS_R + 5.5, GLASS_R + (8.5 if i % 6 == 0 else 7)
        d.line([((cx + math.cos(a) * r0) * S, (cy + math.sin(a) * r0) * S), ((cx + math.cos(a) * r1) * S, (cy + math.sin(a) * r1) * S)],
               fill=rgba('#9fbf73') if i % 6 else rgba('#5c8f30'), width=int((1.4 if i % 6 == 0 else 1.0) * S))
    # the forward notch at the top
    d.polygon([((cx - 6) * S, (cy - RAD_R + 0.5) * S), ((cx + 6) * S, (cy - RAD_R + 0.5) * S), (cx * S, (cy - GLASS_R - 1) * S)], fill=rgba('#e0492f'))
    # leaves resting on the ring
    draw_leaf(im, cx - 66, cy - 52, 34, 14, math.radians(-40), rgba('#5aa437'), vein=rgba('#2f6b1e', 200))
    draw_leaf(im, cx - 54, cy - 66, 26, 11, math.radians(-75), rgba('#7cc24a'), vein=rgba('#3c7a24', 200))
    draw_leaf(im, cx + 64, cy + 58, 30, 12, math.radians(140), rgba('#5aa437'), vein=rgba('#2f6b1e', 200))
    d.ellipse([(cx - 61) * S, (cy - 61) * S, (cx - 55) * S, (cy - 55) * S], fill=rgba('#ffd84a'))   # a little bud

def glass(im):
    cx, cy = RAD_C
    r = GLASS_R
    yy, xx = np.mgrid[0:im.height, 0:im.width]
    dd = np.sqrt((xx - cx * S) ** 2 + (yy - cy * S) ** 2) / (r * S)
    inside = dd <= 1.0
    c0 = np.array([36, 92, 70.]); c1 = np.array([12, 40, 32.])
    t = np.clip(dd, 0, 1)[..., None]
    col = c0 * (1 - t) + c1 * t
    arr = np.array(im).astype(float)
    arr[inside, :3] = col[inside]
    arr[inside, 3] = 255
    im2 = Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')
    d = ImageDraw.Draw(im2)
    for rr in (r * 0.34, r * 0.67):
        d.ellipse([(cx - rr) * S, (cy - rr) * S, (cx + rr) * S, (cy + rr) * S], outline=(140, 210, 160, 60), width=int(0.8 * S))
    d.line([((cx - r) * S, cy * S), ((cx + r) * S, cy * S)], fill=(140, 210, 160, 40), width=int(0.6 * S))
    d.line([(cx * S, (cy - r) * S), (cx * S, (cy + r) * S)], fill=(140, 210, 160, 40), width=int(0.6 * S))
    return im2

def build_bg():
    im = background()
    im = glass(im)
    radar_frame(im)
    # top bar
    panel(im, TOP, 15)
    text(im, (19, 19), 'DAY', 9.5, rgba('#5b8f2c'), anchor='lm')
    # sun meter track
    m = mask_rrect(im.width, im.height, SUN_TRACK, 6)
    tr = vgrad(im.width, im.height, rgba('#d9cba0'), rgba('#e9ddb6')); lay = Image.new('RGBA', im.size, (0, 0, 0, 0)); lay.paste(tr, (0, 0), m); over(im, lay)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([c * S for c in SUN_TRACK], radius=6 * S, outline=rgba('#b9a874'), width=int(1 * S))
    for i in range(7):
        x = SUN_TRACK[0] + 8 + i * (SUN_TRACK[2] - SUN_TRACK[0] - 16) / 6
        y = (SUN_TRACK[1] + SUN_TRACK[3]) / 2
        d.ellipse([(x - 1.6) * S, (y - 1.6) * S, (x + 1.6) * S, (y + 1.6) * S], fill=rgba('#b9a874'))
    # moon at the end of the track
    mx, my = SUN_TRACK[2] + 6, (SUN_TRACK[1] + SUN_TRACK[3]) / 2
    d.ellipse([(mx - 5) * S, (my - 5) * S, (mx + 5) * S, (my + 5) * S], fill=rgba('#7f8fb8'))
    d.ellipse([(mx - 2.5) * S, (my - 6.5) * S, (mx + 7.5) * S, (my + 3.5) * S], fill=rgba('#fbf6e2'))
    gyro_button(im, GYRO_BTN[0], GYRO_BTN[1], False)   # tap target: gyro aiming on / off
    # right panel: field counts
    panel(im, RIGHT, 14)
    text(im, ((RIGHT[0] + RIGHT[2]) / 2, RIGHT[1] + 11), 'IN THE FIELD', 8.5, rgba('#5b8f2c'), anchor='mm')
    d = ImageDraw.Draw(im)
    rows = []
    top, bot = RIGHT[1] + 20, RIGHT[3] - 4
    hrow = (bot - top) / 3
    cols = [('#e5432d', '#8c1f12'), ('#f2c418', '#8a6a06'), ('#3a7fe0', '#163e7c')]   # red, yellow, blue
    for i, (c, dk) in enumerate(cols):
        y0 = top + i * hrow
        cy = y0 + hrow / 2
        if i:
            for x in range(int(RIGHT[0] + 10), int(RIGHT[2] - 10), 4):
                d.ellipse([x * S, (y0 - 0.5) * S, (x + 1.4) * S, (y0 + 0.9) * S], fill=rgba('#cbbd8c'))
        # coloured badge with a sprout
        bx = RIGHT[0] + 24
        d.ellipse([(bx - 17) * S, (cy - 17) * S, (bx + 17) * S, (cy + 17) * S], fill=rgba(dk, 60))
        d.ellipse([(bx - 15.5) * S, (cy - 15.5) * S, (bx + 15.5) * S, (cy + 15.5) * S], fill=rgba(c))
        d.arc([(bx - 13) * S, (cy - 13) * S, (bx + 13) * S, (cy + 13) * S], 195, 265, fill=(255, 255, 255, 120), width=int(1.6 * S))
        sprout(im, bx, cy + 1, 24, '#fdfbe8', dk)
        rows.append([RIGHT[2] - 10, cy])
    LAYOUT['rows'] = rows
    # bottom bar
    panel(im, BOT, 12)
    heart(im, 22, 224, 8, '#e5432d')
    m = mask_rrect(im.width, im.height, HEALTH, 5)
    tr = vgrad(im.width, im.height, rgba('#d9cba0'), rgba('#e9ddb6')); lay = Image.new('RGBA', im.size, (0, 0, 0, 0)); lay.paste(tr, (0, 0), m); over(im, lay)
    ImageDraw.Draw(im).rounded_rectangle([c * S for c in HEALTH], radius=5 * S, outline=rgba('#b9a874'), width=int(1 * S))
    text(im, (138, 224), 'SQUAD', 9, rgba('#5b8f2c'), anchor='lm')
    text(im, (226, 224), 'TOTAL', 9, rgba('#5b8f2c'), anchor='lm')
    LAYOUT['squad'] = [214, 224]; LAYOUT['total'] = [306, 224]
    LAYOUT['day'] = [42, 19]; LAYOUT['parts'] = [308, 19]
    LAYOUT['sun_track'] = SUN_TRACK; LAYOUT['health'] = HEALTH
    LAYOUT['radar'] = [RAD_C[0], RAD_C[1], GLASS_R, RAD_R]
    return im

# ---------------------------------------------------------------- overlay: the frame around the glass, with a hole
def build_overlay(bg_full):
    cx, cy = RAD_C
    x0, y0 = int(cx - RAD_R - 4), int(cy - RAD_R - 4)
    size = int(2 * (RAD_R + 4)) + 1
    crop = bg_full.crop((x0 * S, y0 * S, (x0 + size) * S, (y0 + size) * S))
    # glare and rim shade over the map
    yy, xx = np.mgrid[0:size * S, 0:size * S]
    lcx, lcy = (cx - x0) * S, (cy - y0) * S
    dd = np.sqrt((xx - lcx) ** 2 + (yy - lcy) ** 2) / (GLASS_R * S)
    arr = np.array(crop).astype(float)
    a = arr[..., 3]
    inside = dd < 1.0
    # rim shade: dark towards the edge of the glass
    shade = np.clip((dd - 0.80) / 0.20, 0, 1) ** 1.6 * 0.55
    # glare: a soft white crescent at the upper left
    g1 = np.sqrt((xx - (lcx - 0.30 * GLASS_R * S)) ** 2 + (yy - (lcy - 0.38 * GLASS_R * S)) ** 2) / (0.62 * GLASS_R * S)
    g2 = np.sqrt((xx - (lcx - 0.18 * GLASS_R * S)) ** 2 + (yy - (lcy - 0.22 * GLASS_R * S)) ** 2) / (0.62 * GLASS_R * S)
    glare = np.clip(1 - g1, 0, 1) * (g2 > 0.92) * 0.20
    col = np.zeros_like(arr)
    alpha_in = np.maximum(shade, glare)
    col[..., 0] = np.where(glare > shade, 255, 4); col[..., 1] = np.where(glare > shade, 255, 18); col[..., 2] = np.where(glare > shade, 245, 12)
    arr[inside, :3] = col[inside, :3]
    arr[inside, 3] = alpha_in[inside] * 255
    # soft edge outside the ring: fade to transparent so the crop blends with the background below it
    ring_out = np.sqrt((xx - lcx) ** 2 + (yy - lcy) ** 2) / S
    fade = np.clip((RAD_R + 3.5 - ring_out) / 2.5, 0, 1)
    outside = ~inside
    arr[outside, 3] = a[outside] * fade[outside]
    ov = Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')
    LAYOUT['overlay_xy'] = [x0, y0, size]
    return down(ov)

# ---------------------------------------------------------------- sprites
def glyphs(px, col, emb, chars='0123456789/'):
    out = []
    fo = font(px)
    for ch in chars:
        bb = fo.getbbox(ch)
        w = (bb[2] - bb[0]) // S + 3
        h = int(px * 1.25) + 2
        im = Image.new('RGBA', (w * S, h * S), (0, 0, 0, 0))
        d = ImageDraw.Draw(im)
        d.text((1 * S - bb[0], 1 * S + emb[1] * S), ch, font=fo, fill=emb[0])
        d.text((1 * S - bb[0], 1 * S), ch, font=fo, fill=col)
        out.append((ch, down(im)))
    return out

def sun_sprite():
    r = 11
    im = Image.new('RGBA', ((2 * r + 2) * S, (2 * r + 2) * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    c = r + 1
    for i in range(12):
        a = i / 12 * math.pi * 2
        p = [((c + math.cos(a) * 6.5) * S, (c + math.sin(a) * 6.5) * S),
             ((c + math.cos(a + 0.18) * 10.8) * S, (c + math.sin(a + 0.18) * 10.8) * S),
             ((c + math.cos(a - 0.18) * 10.8) * S, (c + math.sin(a - 0.18) * 10.8) * S)]
        d.polygon(p, fill=rgba('#ffb02e'))
    d.ellipse([(c - 7) * S, (c - 7) * S, (c + 7) * S, (c + 7) * S], fill=rgba('#ff9a1f'))
    d.ellipse([(c - 6) * S, (c - 6) * S, (c + 6) * S, (c + 6) * S], fill=rgba('#ffd23f'))
    d.ellipse([(c - 4.5) * S, (c - 5) * S, (c + 0.5) * S, (c - 1) * S], fill=(255, 255, 255, 140))
    return down(im)

def pip(on):
    im = Image.new('RGBA', (8 * S, 8 * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.ellipse([0.5 * S, 0.5 * S, 7.5 * S, 7.5 * S], fill=rgba('#3d6b26'))
    d.ellipse([1.5 * S, 1.5 * S, 6.5 * S, 6.5 * S], fill=rgba('#c6f07a') if on else rgba('#6f8f55'))
    return down(im)

def dot(col, r=4.0, ring='#ffffff'):
    n = int(2 * r + 3)
    im = Image.new('RGBA', (n * S, n * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    c = n / 2
    d.ellipse([(c - r - 0.8) * S, (c - r - 0.8) * S, (c + r + 0.8) * S, (c + r + 0.8) * S], fill=(0, 0, 0, 120))
    d.ellipse([(c - r) * S, (c - r) * S, (c + r) * S, (c + r) * S], fill=rgba(ring))
    d.ellipse([(c - r + 1.2) * S, (c - r + 1.2) * S, (c + r - 1.2) * S, (c + r - 1.2) * S], fill=rgba(col))
    return down(im)


def marker():
    n = 22
    im = Image.new('RGBA', (n * S, n * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    c = n / 2
    def e(r, col, dy=0): d.ellipse([(c - r) * S, (c - r + dy) * S, (c + r) * S, (c + r + dy) * S], fill=col)
    e(8.6, (0, 0, 0, 90), 1.0)
    e(8.0, rgba('#2f5d1e'))
    e(6.9, rgba('#fffbe9'))
    # arrow pointing up (the way the captain faces)
    tri = [(c * S, (c - 6.2) * S), ((c + 4.6) * S, (c + 4.2) * S), (c * S, (c + 2.0) * S), ((c - 4.6) * S, (c + 4.2) * S)]
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0)); ImageDraw.Draw(sh).polygon([(x, y + 0.8 * S) for x, y in tri], fill=(80, 10, 0, 120))
    im.alpha_composite(blur(sh, 0.5))
    d.polygon(tri, fill=rgba('#e8452c'))
    d.polygon([tri[0], tri[2], tri[3]], fill=rgba('#ff6a45'))
    return down(im)

def cone():
    n = 64
    a = np.zeros((n * S, n * S), float)
    yy, xx = np.mgrid[0:n * S, 0:n * S].astype(float)
    cx, cy = n * S / 2, n * S
    dx, dy = xx - cx, cy - yy
    r = np.hypot(dx, dy); ang = np.abs(np.arctan2(dx, dy))
    half = 0.42
    edge = np.clip((half - ang) / 0.12, 0, 1)
    fade = np.clip(1 - r / (n * S * 0.98), 0, 1) ** 1.3
    a = edge * fade * 0.55
    rgb = np.zeros((n * S, n * S, 4)); rgb[..., 0] = 255; rgb[..., 1] = 250; rgb[..., 2] = 215; rgb[..., 3] = a * 255
    return down(Image.fromarray(rgb.astype(np.uint8), 'RGBA'))

def pulse():
    n = 34
    im = Image.new('RGBA', (n * S, n * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    c = n / 2
    d.ellipse([(c - 15) * S, (c - 15) * S, (c + 15) * S, (c + 15) * S], outline=(255, 252, 225, 255), width=int(2.2 * S))
    return blur(im, 0.35).resize((n, n), Image.LANCZOS)

def bar(w, h, stops, gloss=True):
    im = Image.new('RGBA', (w * S, h * S), (0, 0, 0, 0))
    xs = np.linspace(0, 1, w * S)
    cols = np.zeros((w * S, 3))
    for i in range(len(stops) - 1):
        (t0, c0), (t1, c1) = stops[i], stops[i + 1]
        m = (xs >= t0) & (xs <= t1)
        k = ((xs[m] - t0) / max(t1 - t0, 1e-6))[:, None]
        cols[m] = np.array(rgba(c0)[:3]) * (1 - k) + np.array(rgba(c1)[:3]) * k
    arr = np.zeros((h * S, w * S, 4))
    ys = np.linspace(0, 1, h * S)[:, None]
    shade = 1.08 - 0.28 * ys
    arr[..., :3] = np.clip(cols[None, :, :] * shade[..., None], 0, 255)
    if gloss:
        g = np.clip(1 - np.abs(ys - 0.28) / 0.2, 0, 1) * 0.45
        arr[..., :3] = arr[..., :3] * (1 - g[..., None]) + 255 * g[..., None]
    arr[..., 3] = 255
    body = Image.fromarray(arr.astype(np.uint8), 'RGBA')
    m = Image.new('L', im.size, 0); ImageDraw.Draw(m).rounded_rectangle([0, 0, w * S - 1, h * S - 1], radius=h * S // 2, fill=255)
    im.paste(body, (0, 0), m)
    return down(im)

GYRO_BTN = (257, 19)   # centre of the gyro button in the top bar

def gyro_button(im, cx, cy, on, w=30, h=14):
    """A small 'GYRO' pill: grey in the background, lit green (atlas sprite) while gyro aiming is on."""
    box = (cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2)
    m = mask_rrect(im.width, im.height, box, h / 2)
    top, bot = ('#5cb85c', '#2e7d32') if on else ('#a3ad9f', '#7d8879')
    g = vgrad(im.width, im.height, rgba(top), rgba(bot))
    layer = Image.new('RGBA', im.size, (0, 0, 0, 0)); layer.paste(g, (0, 0), m)
    over(im, layer)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([c * S for c in box], radius=h / 2 * S, outline=(255, 255, 255, 170), width=int(1 * S))
    text(im, (cx, cy + 0.6), 'GYRO', 7.5, (255, 255, 255, 255), anchor='mm', emboss=((0, 0, 0, 80), 0.6))

def gyro_btn_on():
    im = canvas(34, 18)
    gyro_button(im, 17, 9, True)
    return down(im)

def toast(label, top, bot, w=112, h=18):
    """A small pill message (the gyro toggle's feedback), with a soft shadow."""
    im = canvas(w + 4, h + 4)
    box = (2, 1, w + 2, h + 1)
    m = mask_rrect(im.width, im.height, box, h / 2)
    shadow(im, m, (0, 1), 1.5, 0.5)
    g = vgrad(im.width, im.height, rgba(top), rgba(bot))
    layer = Image.new('RGBA', im.size, (0, 0, 0, 0)); layer.paste(g, (0, 0), m)
    over(im, layer)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([c * S for c in box], radius=h / 2 * S, outline=(255, 255, 255, 150), width=int(1 * S))
    text(im, (w / 2 + 2, h / 2 + 1.5), label, 9, (255, 255, 255, 255), anchor='mm', emboss=((0, 0, 0, 90), 0.8))
    return down(im)

def build_atlas(overlay):
    A = Image.new('RGBA', (512, 256), (0, 0, 0, 0))
    rects = {}
    A.alpha_composite(overlay, (0, 0)); rects['overlay'] = [0, 0, overlay.width, overlay.height]
    x, y, rowh = overlay.width + 2, 0, 0
    def put(name, im):
        nonlocal x, y, rowh
        if x + im.width > 512: x = overlay.width + 2; y += rowh + 1; rowh = 0
        A.alpha_composite(im, (x, y)); rects[name] = [x, y, im.width, im.height]
        x += im.width + 1; rowh = max(rowh, im.height)
    for ch, g in glyphs(17, rgba('#2e4a1c'), ((255, 255, 255, 170), 1)): put('big' + ch, g)
    x = overlay.width + 2; y += rowh + 2; rowh = 0
    for ch, g in glyphs(23, rgba('#2e4a1c'), ((255, 255, 255, 170), 1.2), '0123456789'): put('hug' + ch, g)
    x = overlay.width + 2; y += rowh + 2; rowh = 0
    for ch, g in glyphs(11.5, rgba('#2e4a1c'), ((255, 255, 255, 170), 0.8)): put('sml' + ch, g)
    x = overlay.width + 2; y += rowh + 2; rowh = 0
    put('sun', sun_sprite()); put('pip1', pip(True)); put('pip0', pip(False))
    put('dot_r', dot('#e5432d')); put('dot_y', dot('#f2c418')); put('dot_b', dot('#3a7fe0')); put('dot_s', dot('#c9b48a', 3.0, '#5a4a2a'))
    put('dot_e', dot('#a23bd0', 4.2, '#2a0a33'))
    x = overlay.width + 2; y += rowh + 2; rowh = 0
    put('cone', cone()); put('marker', marker()); put('pulse', pulse())
    t = LAYOUT['sun_track']; hh = LAYOUT['health']
    put('sunfill', bar(int(t[2] - t[0] - 2), int(t[3] - t[1] - 2), [(0, '#ff8a3c'), (0.45, '#ffc93c'), (1, '#ffe08a')]))
    put('hpfill', bar(int(hh[2] - hh[0] - 2), int(hh[3] - hh[1] - 2), [(0, '#f4f4f4'), (1, '#ffffff')]))
    import gen_brand
    put('credit', gen_brand.credit_sprite())   # the publisher tag (standby screen)
    # gyro aiming toggle (the cog in the top bar): its lit cog and the three messages
    x = overlay.width + 2; y += rowh + 2; rowh = 0
    put('gyro_on', toast('GYRO CAMERA: ON', '#5cb85c', '#2e7d32'))
    put('gyro_off', toast('GYRO CAMERA: OFF', '#9aa69a', '#6b776b'))
    put('gyro_hold', toast('HOLD STILL...', '#f7b733', '#d98a0b'))
    put('gyro_btn', gyro_btn_on())
    return A, rects

if __name__ == '__main__':
    bgfull = build_bg()
    bg = down(bgfull).convert('RGB')
    ov = build_overlay(bgfull)
    atlas, rects = build_atlas(ov)
    bg.save('/tmp/art/bg.png'); atlas.save('/tmp/art/atlas.png')
    LAYOUT['rects'] = rects
    json.dump(LAYOUT, open('/tmp/art/layout.json', 'w'), indent=1)
    print('ok', rects.get('big0'), LAYOUT['overlay_xy'])

def export(bg, atlas, out_dir):
    import numpy as np
    b = np.array(bg.convert('RGB')).astype(np.uint32)
    v565 = ((b[..., 0] >> 3) << 11) | ((b[..., 1] >> 2) << 5) | (b[..., 2] >> 3)
    a = np.array(atlas.convert('RGBA')).astype(np.uint32)
    v32 = a[..., 0] | (a[..., 1] << 8) | (a[..., 2] << 16) | (a[..., 3] << 24)
    with open(out_dir + '/ctr_bottom_art.cpp', 'w') as f:
        f.write('// Generated by tools/bottom_art/gen.py: the bottom-screen artwork (original art). Do not edit by hand.\n')
        f.write('#include <stdint.h>\n#include "ctr_bottom_art.h"\n\n')
        f.write('const uint16_t kBotBg565[%d] = {\n' % v565.size)
        flat = v565.flatten()
        for i in range(0, len(flat), 24): f.write(','.join('0x%04x' % x for x in flat[i:i + 24]) + ',\n')
        f.write('};\n\nconst uint32_t kBotAtlas[%d] = {\n' % v32.size)
        flat = v32.flatten()
        for i in range(0, len(flat), 12): f.write(','.join('0x%08x' % x for x in flat[i:i + 12]) + ',\n')
        f.write('};\n')
    R = LAYOUT['rects']
    with open(out_dir + '/ctr_bottom_art.h', 'w') as f:
        f.write('// Generated by tools/bottom_art/gen.py. Positions are bottom-screen pixels (320x240).\n#pragma once\n#include <stdint.h>\n\n')
        f.write('enum { BOT_BG_W = 320, BOT_BG_H = 240, BOT_ATLAS_W = %d, BOT_ATLAS_H = %d };\n' % atlas.size)
        f.write('extern const uint16_t kBotBg565[BOT_BG_W * BOT_BG_H];\nextern const uint32_t kBotAtlas[BOT_ATLAS_W * BOT_ATLAS_H];\n\n')
        f.write('struct BotRect { int16_t x, y, w, h; };\n')
        rc, rcy, gr, rr = LAYOUT['radar']
        f.write('static const float kBotRadarCX = %.1ff, kBotRadarCY = %.1ff, kBotGlassR = %.1ff, kBotRingR = %.1ff;\n' % (rc, rcy, gr, rr))
        ox, oy, osz = LAYOUT['overlay_xy']
        f.write('static const int kBotOverlayX = %d, kBotOverlayY = %d, kBotOverlaySize = %d;\n' % (ox, oy, osz))
        for k in ('day', 'parts', 'squad', 'total'):
            f.write('static const float kBot_%s[2] = { %.1ff, %.1ff };\n' % (k, LAYOUT[k][0], LAYOUT[k][1]))
        f.write('static const float kBotRows[3][2] = { %s };\n' % ', '.join('{ %.1ff, %.1ff }' % (x, y) for x, y in LAYOUT['rows']))
        t = LAYOUT['sun_track']; h = LAYOUT['health']
        f.write('static const float kBotSunTrack[4] = { %d, %d, %d, %d };\n' % tuple(t))
        f.write('static const float kBotHealth[4] = { %d, %d, %d, %d };\n' % tuple(h))
        def r(n): x, y, w, hh = R[n]; return '{ %d, %d, %d, %d }' % (x, y, w, hh)
        f.write('static const BotRect kBotOverlayRect = %s;\n' % r('overlay'))
        for pre, chars in (('big', '0123456789/'), ('sml', '0123456789/'), ('hug', '0123456789')):
            f.write('static const BotRect kBotGlyph_%s[%d] = { %s };\n' % (pre, len(chars), ', '.join(r(pre + c) for c in chars)))
        for n in ('sun', 'pip1', 'pip0', 'dot_r', 'dot_y', 'dot_b', 'dot_s', 'dot_e', 'cone', 'marker', 'pulse', 'sunfill', 'hpfill', 'credit', 'gyro_on', 'gyro_off', 'gyro_hold', 'gyro_btn'):
            f.write('static const BotRect kBot_%s = %s;\n' % (n, r(n)))

if __name__ == '__main__':
    import sys
    if len(sys.argv) > 1:
        export(Image.open('/tmp/art/bg.png'), Image.open('/tmp/art/atlas.png'), sys.argv[1])
        print('exported')
