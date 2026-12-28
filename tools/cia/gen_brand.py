# Branding art for the Pikmin 3DS port, published by @ungernsternberglover: boot splash (both screens), HOME Menu
# icon and banner, banner jingle. Original artwork (leaves, sprout, lettering); rendered at 4x and filtered down.
#   python3 gen_brand.py <out_dir_for_pngs> <ctr_port_dir>
import math, random, sys, os, wave, struct
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = os.path.join(HERE, '..', 'bottom_art', 'fonts', 'fredoka-latin-700-normal.woff')
FONT6 = os.path.join(HERE, '..', 'bottom_art', 'fonts', 'fredoka-latin-600-normal.woff')
S = 4
CREDIT = '@ungernsternberglover'

def font(px, f=FONT): return ImageFont.truetype(f, int(px * S))
def rgba(h, a=255):
    h = h.lstrip('#'); return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16), a)
def down(im): return im.resize((im.width // S, im.height // S), Image.LANCZOS)
def blur(im, r): return im.filter(ImageFilter.GaussianBlur(r * S))

def vgrad(w, h, top, bot):
    t = np.linspace(0, 1, h)[:, None, None]
    a = np.array(top, float)[None, None, :]; b = np.array(bot, float)[None, None, :]
    return Image.fromarray(((a * (1 - t) + b * t) * np.ones((h, w, 1))).clip(0, 255).astype(np.uint8), 'RGBA')

def leaf_poly(cx, cy, length, width, ang, bend=0.15, n=40):
    L, R = [], []
    for i in range(n + 1):
        t = i / n
        x = (t - 0.5) * length
        wv = math.sin(math.pi * t) ** 0.9 * width / 2
        yb = bend * length * (t - 0.5) ** 2 * 2
        L.append((x, yb - wv)); R.append((x, yb + wv))
    ca, sa = math.cos(ang), math.sin(ang)
    return [((cx + px * ca - py * sa) * S, (cy + px * sa + py * ca) * S) for px, py in L + R[::-1]]

def draw_leaf(im, cx, cy, length, width, ang, col, vein=None, bend=0.15, shade=True):
    layer = Image.new('RGBA', im.size, (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    d.polygon(leaf_poly(cx, cy, length, width, ang, bend), fill=col)
    if shade:
        hl = Image.new('RGBA', im.size, (0, 0, 0, 0))
        ImageDraw.Draw(hl).polygon(leaf_poly(cx - math.sin(ang) * width * 0.12, cy - math.cos(ang) * width * 0.12, length * 0.92, width * 0.55, ang, bend),
                                   fill=(255, 255, 230, 40))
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

def sprout(im, cx, cy, size, col, dark):
    d = ImageDraw.Draw(im)
    pts = [((cx + math.sin(i / 20 * 2.2) * size * 0.07) * S, (cy + size * 0.42 - i / 20 * size * 0.62) * S) for i in range(21)]
    d.line(pts, fill=rgba(col), width=int(max(1.2, size * 0.085) * S), joint='curve')
    tipx, tipy = cx + math.sin(2.2) * size * 0.07, cy - size * 0.20
    draw_leaf(im, tipx + size * 0.20, tipy - size * 0.16, size * 0.58, size * 0.27, math.radians(-38), rgba(col), vein=rgba(dark, 90), bend=-0.12)
    draw_leaf(im, cx - size * 0.17, cy + size * 0.06, size * 0.36, size * 0.17, math.radians(-158), rgba(col), vein=rgba(dark, 90), bend=0.12)

def background(W, H, seed, dark=0.0):
    rnd = random.Random(seed)
    im = vgrad(W * S, H * S, rgba('#356f37'), rgba('#10301a'))
    yy, xx = np.mgrid[0:H * S, 0:W * S]
    d = np.sqrt((xx - W * 0.2 * S) ** 2 + (yy + 30 * S) ** 2) / (W * 0.85 * S)
    glow = np.clip(1 - d, 0, 1) ** 2 * 130
    arr = np.array(im).astype(float)
    arr[..., 0] += glow * 0.6; arr[..., 1] += glow * 0.8; arr[..., 2] += glow * 0.25
    im = Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')
    far = Image.new('RGBA', im.size, (0, 0, 0, 0))
    for _ in range(int(26 * W * H / 76800)):
        cx, cy = rnd.uniform(-20, W + 20), rnd.uniform(-20, H + 20)
        L = rnd.uniform(60, 120) * min(1.0, H / 240 + 0.3)
        draw_leaf(far, cx, cy, L, L * rnd.uniform(0.32, 0.42), rnd.uniform(0, math.pi * 2),
                  (rnd.randint(10, 30), rnd.randint(45, 80), rnd.randint(18, 35), 150), shade=False, bend=rnd.uniform(-0.2, 0.2))
    im.alpha_composite(blur(far, 4))
    bk = Image.new('RGBA', im.size, (0, 0, 0, 0))
    dd = ImageDraw.Draw(bk)
    for _ in range(int(34 * W * H / 76800) + 6):
        cx, cy, r = rnd.uniform(0, W), rnd.uniform(0, H), rnd.uniform(3, 14)
        c = rnd.choice([(220, 255, 150), (255, 240, 170), (170, 230, 140)])
        dd.ellipse([(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S], fill=c + (rnd.randint(14, 40),))
    im.alpha_composite(blur(bk, 1.6))
    near = Image.new('RGBA', im.size, (0, 0, 0, 0))
    for _ in range(7):
        side = rnd.choice(['l', 'r', 't', 'b'])
        if side == 'l': cx, cy, a = rnd.uniform(-12, 4), rnd.uniform(0, H), rnd.uniform(-0.8, 0.8)
        elif side == 'r': cx, cy, a = rnd.uniform(W - 4, W + 12), rnd.uniform(0, H), math.pi + rnd.uniform(-0.8, 0.8)
        elif side == 't': cx, cy, a = rnd.uniform(0, W), rnd.uniform(-12, 2), math.pi / 2 + rnd.uniform(-0.7, 0.7)
        else: cx, cy, a = rnd.uniform(0, W), rnd.uniform(H - 2, H + 12), -math.pi / 2 + rnd.uniform(-0.7, 0.7)
        L = rnd.uniform(56, 82) * min(1.0, H / 240 + 0.35)
        draw_leaf(near, cx, cy, L, L * 0.38, a, rgba(rnd.choice(['#2c6a2a', '#245a24', '#2a6428', '#2f702c', '#32762f']), 235), vein=rgba('#1b4419', 200))
    im.alpha_composite(blur(near, 0.4))
    arr = np.array(im).astype(float)
    arr[..., :3] += np.random.default_rng(seed).normal(0, 4.0, (H * S, W * S, 1))
    v = ((xx / (W * S) - 0.5) ** 2 * 1.3 + (yy / (H * S) - 0.5) ** 2)
    arr[..., :3] *= (1 - np.clip(v, 0, 1)[..., None] * 0.55) * (1 - dark)
    return Image.fromarray(arr.clip(0, 255).astype(np.uint8), 'RGBA')

def title(im, cx, cy, px, s='PIKMIN', track=0.0):
    """Big rounded lettering: cream fill, thick dark-green outline, soft shadow, light top sheen."""
    fo = font(px)
    # draw letter by letter for tracking
    widths = [fo.getlength(c) for c in s]
    total = sum(widths) + track * S * (len(s) - 1)
    x0 = cx * S - total / 2
    def layer(fill, stroke, sw, dy=0, blur_r=0):
        L = Image.new('RGBA', im.size, (0, 0, 0, 0))
        d = ImageDraw.Draw(L)
        x = x0
        for c, w in zip(s, widths):
            d.text((x, cy * S + dy * S), c, font=fo, fill=fill, anchor='lm', stroke_width=int(sw * S), stroke_fill=stroke)
            x += w + track * S
        return blur(L, blur_r) if blur_r else L
    im.alpha_composite(layer((5, 25, 8, 150), (5, 25, 8, 150), px * 0.13, dy=px * 0.08, blur_r=px * 0.05))
    im.alpha_composite(layer(rgba('#1f4a1a'), rgba('#1f4a1a'), px * 0.12))
    im.alpha_composite(layer(rgba('#7cc242'), rgba('#7cc242'), px * 0.06))
    body = layer(rgba('#fffbe9'), None, 0)
    # sheen: lighter top half, warmer bottom
    g = vgrad(im.width, im.height, rgba('#ffffff'), rgba('#f3e2b0'))
    a = body.split()[3]
    top = int((cy - px * 0.55) * S); bot = int((cy + px * 0.45) * S)
    g2 = vgrad(im.width, max(1, bot - top), rgba('#ffffff'), rgba('#f0dca6'))
    gl = Image.new('RGBA', im.size, (0, 0, 0, 0)); gl.paste(g2, (0, top))
    gl.putalpha(a)
    im.alpha_composite(gl)

def pill(im, box, fill, border=None, r=None):
    d = ImageDraw.Draw(im)
    x0, y0, x1, y1 = box
    r = r if r is not None else (y1 - y0) / 2
    d.rounded_rectangle([x0 * S, y0 * S, x1 * S, y1 * S], radius=r * S, fill=fill, outline=border, width=int(1 * S) if border else 0)

def text(im, xy, s, px, col, anchor='mm', f=FONT, stroke=0, stroke_col=None, shadow=None):
    d = ImageDraw.Draw(im)
    fo = font(px, f)
    if shadow:
        d.text((xy[0] * S, (xy[1] + shadow[1]) * S), s, font=fo, fill=shadow[0], anchor=anchor, stroke_width=int(stroke * S), stroke_fill=shadow[0])
    d.text((xy[0] * S, xy[1] * S), s, font=fo, fill=col, anchor=anchor, stroke_width=int(stroke * S), stroke_fill=stroke_col)

def credit_tag(im, x_right, y_bottom, px=9.0, pad=5):
    """The publisher tag: a dark translucent pill with a small sprout and the handle, anchored bottom-right."""
    fo = font(px, FONT6)
    w = fo.getlength(CREDIT) / S
    h = px * 1.55
    x1, y1 = x_right, y_bottom
    x0, y0 = x1 - w - pad * 2 - h * 0.9, y1 - h
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0))
    pill(sh, (x0, y0 + 1, x1, y1 + 1), (0, 0, 0, 110))
    im.alpha_composite(blur(sh, 1.0))
    pill(im, (x0, y0, x1, y1), (14, 40, 18, 200), border=(150, 200, 110, 160))
    sprout(im, x0 + pad + h * 0.35, (y0 + y1) / 2 + h * 0.04, h * 0.85, '#bfe97a', '#2e5a1c')
    text(im, (x0 + pad + h * 0.85, (y0 + y1) / 2 + 0.3), CREDIT, px, rgba('#fffbe9'), anchor='lm', f=FONT6)

# ------------------------------------------------------------------------------------------------- the pieces

def splash_top():
    W, H = 400, 240
    im = background(W, H, 11)
    # a soft light pool behind the title
    glow = Image.new('RGBA', im.size, (0, 0, 0, 0))
    ImageDraw.Draw(glow).ellipse([70 * S, 40 * S, 330 * S, 190 * S], fill=(255, 250, 200, 70))
    im.alpha_composite(blur(glow, 22))
    sprout(im, 200, 52, 46, '#c8f080', '#2e5a1c')
    title(im, 200, 118, 70, track=3)
    pill(im, (138, 152, 262, 172), (255, 251, 233, 235), border=rgba('#7cb342'))
    text(im, (200, 162.5), 'NEW 3DS PORT', 11.5, rgba('#2e4a1c'))
    credit_tag(im, W - 8, H - 7, px=10)
    return down(im).convert('RGB')

def badge(im, cx, cy, r, col, dark):
    """A coloured sprout badge, like the radar panel's."""
    d = ImageDraw.Draw(im)
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0))
    ImageDraw.Draw(sh).ellipse([(cx - r) * S, (cy - r + 2) * S, (cx + r) * S, (cy + r + 2) * S], fill=(0, 0, 0, 90))
    im.alpha_composite(blur(sh, 1.5))
    d.ellipse([(cx - r - 1.5) * S, (cy - r - 1.5) * S, (cx + r + 1.5) * S, (cy + r + 1.5) * S], fill=rgba(dark))
    g = vgrad(int(2 * r * S), int(2 * r * S), tuple(min(255, c + 40) for c in rgba(col)[:3]) + (255,), rgba(col))
    m = Image.new('L', g.size, 0); ImageDraw.Draw(m).ellipse([0, 0, g.size[0] - 1, g.size[1] - 1], fill=255)
    im.paste(g, (int((cx - r) * S), int((cy - r) * S)), m)
    d.arc([(cx - r * 0.78) * S, (cy - r * 0.8) * S, (cx + r * 0.78) * S, (cy + r * 0.76) * S], 200, 300, fill=(255, 255, 255, 150), width=int(1.3 * S))
    sprout(im, cx, cy + r * 0.08, r * 1.45, '#ffffff', dark)

def splash_bottom():
    """Bottom boot screen: a field guide card to the three Pikmin types (no credit here; it is on the top screen)."""
    W, H = 320, 240
    im = background(W, H, 23, dark=0.15)
    card = (14, 30, 306, 204)
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0))
    pill(sh, (card[0], card[1] + 3, card[2], card[3] + 3), (0, 20, 5, 140), r=16)
    im.alpha_composite(blur(sh, 4))
    pill(im, card, rgba('#fffbe9', 246), r=16)
    pill(im, (card[0] + 3, card[1] + 3, card[2] - 3, card[3] - 3), None, border=rgba('#7cb342'), r=13)
    # header tab
    pill(im, (96, 18, 224, 42), rgba('#5fb83a'), border=rgba('#2f6a2a'))
    text(im, (160, 30.5), 'FIELD GUIDE', 12, rgba('#fffbe9'), shadow=((31, 74, 26, 200), 1.0))
    cols = [(62, 'RED', '#e5432d', '#7a1c10', ['Fireproof', 'The strongest', 'fighters']),
            (160, 'YELLOW', '#f2c418', '#7a5a08', ['Thrown highest', 'Carries', 'bomb-rocks']),
            (258, 'BLUE', '#3a7fe0', '#163f78', ['Waterproof', 'Can wade into', 'deep water'])]
    d = ImageDraw.Draw(im)
    for x, name, col, dark, lines in cols:
        badge(im, x, 84, 25, col, dark)
        text(im, (x, 124), name, 13, rgba(dark))
        for k, line in enumerate(lines):
            text(im, (x, 145 + k * 14), line, 9.5, rgba('#4a6630'), f=FONT6)
    for x in (111, 209):
        d.line([(x * S, 62 * S), (x * S, 188 * S)], fill=rgba('#d9e4bf'), width=int(1.2 * S))
    # loading line
    text(im, (160, 222), 'Getting ready for landing...', 10, rgba('#e9f7c8', 230), f=FONT6, shadow=((0, 20, 5, 160), 1.0))
    return down(im).convert('RGB')

def icon():
    n = 48
    im = Image.new('RGBA', (n * S, n * S), (0, 0, 0, 0))
    g = vgrad(n * S, n * S, rgba('#79cf47'), rgba('#2b7a24'))
    m = Image.new('L', im.size, 0)
    ImageDraw.Draw(m).rounded_rectangle([1 * S, 1 * S, (n - 1) * S, (n - 1) * S], radius=9 * S, fill=255)
    im.paste(g, (0, 0), m)
    # light from the top left
    hl = Image.new('RGBA', im.size, (0, 0, 0, 0))
    ImageDraw.Draw(hl).ellipse([-10 * S, -14 * S, 34 * S, 22 * S], fill=(255, 255, 220, 70))
    hl = blur(hl, 4); hl.putalpha(Image.fromarray(np.minimum(np.array(hl.split()[3]), np.array(m))))
    im.alpha_composite(hl)
    sh = Image.new('RGBA', im.size, (0, 0, 0, 0))
    sprout(sh, 24.5, 26.5, 38, '#0e3a0e', '#0e3a0e')
    sh = blur(sh, 1.0)
    sh.putalpha(sh.split()[3].point(lambda v: v * 0.5))
    im.alpha_composite(sh)
    sprout(im, 24, 25, 38, '#fffbe9', '#2e5a1c')
    ImageDraw.Draw(im).rounded_rectangle([1 * S, 1 * S, (n - 1) * S, (n - 1) * S], radius=9 * S, outline=rgba('#e9f7c8', 200), width=int(1.2 * S))
    return down(im)

def banner():
    W, H = 256, 128
    im = background(W, H, 31)
    glow = Image.new('RGBA', im.size, (0, 0, 0, 0))
    ImageDraw.Draw(glow).ellipse([40 * S, 10 * S, 216 * S, 110 * S], fill=(255, 250, 200, 70))
    im.alpha_composite(blur(glow, 14))
    sprout(im, 128, 26, 28, '#c8f080', '#2e5a1c')
    title(im, 128, 62, 44, track=2)
    pill(im, (88, 84, 168, 98), (255, 251, 233, 235), border=rgba('#7cb342'))
    text(im, (128, 91.3), 'NEW 3DS PORT', 8, rgba('#2e4a1c'))
    credit_tag(im, W - 5, H - 4, px=7.5, pad=4)
    return down(im)

def credit_sprite():
    """For the bottom screen's standby picture (atlas sprite)."""
    W, H = 132, 16
    im = Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))
    credit_tag(im, W - 1, H - 1, px=8.6, pad=4)
    return down(im)

def jingle(path, sr=32000):
    """Short, soft three-note chime with a leafy shaker: original, 2.4 s."""
    dur = 2.4
    t = np.arange(int(sr * dur)) / sr
    out = np.zeros_like(t)
    notes = [(0.00, 783.99), (0.16, 987.77), (0.32, 1174.66), (0.56, 1567.98)]
    for start, f in notes:
        tt = t - start
        on = tt >= 0
        env = np.where(on, np.exp(-np.clip(tt, 0, None) * 3.2) * (1 - np.exp(-np.clip(tt, 0, None) * 180)), 0)
        tone = np.sin(2 * np.pi * f * tt) + 0.35 * np.sin(2 * np.pi * f * 2.01 * tt) + 0.12 * np.sin(2 * np.pi * f * 3.98 * tt)
        out += env * tone * 0.22
    # gentle shaker ticks
    rng = np.random.default_rng(5)
    for k, start in enumerate([0.0, 0.16, 0.32, 0.56]):
        tt = t - start
        env = np.where(tt >= 0, np.exp(-np.clip(tt, 0, None) * 40), 0)
        out += env * rng.normal(0, 1, t.shape) * 0.03
    fade = np.clip((dur - t) / 0.4, 0, 1)
    out *= fade
    out /= max(1e-6, np.abs(out).max() / 0.8)
    pcm = (out * 32767).astype('<i2')
    with wave.open(path, 'wb') as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
        w.writeframes(pcm.tobytes())

def to565(img):
    a = np.array(img.convert('RGB')).astype(np.uint32)
    return ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)

def export_splash(top, bot, out_dir):
    with open(os.path.join(out_dir, 'ctr_splash_art.cpp'), 'w') as f:
        f.write('// Generated by tools/cia/gen_brand.py: the boot splash (original art). Do not edit by hand.\n')
        f.write('// Pikmin 3DS port - published by @ungernsternberglover\n#include <stdint.h>\n\n')
        for name, im in (('kSplashTop565', top), ('kSplashBot565', bot)):
            v = to565(im).flatten()
            f.write('extern const uint16_t %s[%d];\nconst uint16_t %s[%d] = {\n' % (name, v.size, name, v.size))
            for i in range(0, len(v), 24): f.write(','.join('0x%04x' % x for x in v[i:i + 24]) + ',\n')
            f.write('};\n\n')

if __name__ == '__main__':
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    top, bot = splash_top(), splash_bottom()
    top.save(os.path.join(out, 'splash_top.png')); bot.save(os.path.join(out, 'splash_bottom.png'))
    icon().save(os.path.join(out, 'icon.png'))
    banner().save(os.path.join(out, 'banner.png'))
    credit_sprite().save(os.path.join(out, 'credit.png'))
    jingle(os.path.join(out, 'banner.wav'))
    if len(sys.argv) > 2:
        export_splash(top, bot, sys.argv[2])
    print('ok')
