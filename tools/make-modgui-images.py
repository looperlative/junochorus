#!/usr/bin/env python3
"""Render modgui/screenshot-juno-chorus.png and modgui/thumbnail-juno-chorus.png.

The live pedal UI is drawn by the browser from stylesheet-juno-chorus.css - these
two PNGs are only what mod-ui shows in the plugin browser and the pedalboard
constructor, which cannot run CSS. They are generated rather than hand-drawn so
the geometry below can be kept in step with the stylesheet by editing one place.

If modgui:screenshot / modgui:thumbnail are missing, mod-ui falls back to its own
default pedal image (webserver.py, EffectImage.parse_url_path) - so a stale image
here is a cosmetic bug, never a broken plugin.

    python3 tools/make-modgui-images.py

Needs Pillow on the HOST only; nothing generated here is built or run on device.
"""

import math
import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install --user Pillow")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, "modgui")

# Geometry mirrors stylesheet-juno-chorus.css. Supersampled and downscaled at the
# end, because PIL has no antialiased primitives.
SS = 4
W, H = 230, 500

# Bluer than the sibling pedal, so the two are told apart at thumbnail size.
BODY_TOP = (0x6A, 0x6F, 0x88)
BODY_MID = (0x46, 0x4A, 0x63)
BODY_BOT = (0x31, 0x34, 0x4A)

# Knob centres. Row one is Mode / Tone / Mix, row two is Rate / Depth centred
# under it - the same wrap inline-block flow produces in the browser.
ROW1_Y, ROW2_Y = 53, 148
ROW1_X = (45, 115, 185)
ROW2_X = (80, 150)
KNOB_R = 27


def lerp(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def body_gradient(draw, w, h):
    """Vertical three-stop gradient, matching the CSS 0% / 46% / 100% stops."""
    for y in range(h):
        t = y / (h - 1)
        if t < 0.46:
            colour = lerp(BODY_TOP, BODY_MID, t / 0.46)
        else:
            colour = lerp(BODY_MID, BODY_BOT, (t - 0.46) / 0.54)
        draw.line([(0, y), (w, y)], fill=colour)


def rounded_mask(w, h, radius):
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, w - 1, h - 1], radius, fill=255)
    return mask


def font(size, bold=False):
    """Best-effort system font. Falls back to PIL's bitmap font, which is ugly
    but keeps the script working on a machine with no DejaVu installed."""
    names = (
        ["DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf"]
        if bold
        else ["DejaVuSans.ttf", "LiberationSans-Regular.ttf"]
    )
    for name in names:
        for root in ("/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation",
                     "/usr/share/fonts/TTF", "/usr/share/fonts"):
            path = os.path.join(root, name)
            if os.path.exists(path):
                return ImageFont.truetype(path, size)
    try:
        return ImageFont.truetype(names[0], size)
    except OSError:
        return ImageFont.load_default()


def centred(draw, y, text, fnt, fill, w):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text(((w - (box[2] - box[0])) / 2 - box[0], y), text, font=fnt, fill=fill)


def knob(draw, cx, cy, r, angle_deg):
    """Chrome cap with a pointer, matching .mod-knob-image + .mod-knob-pointer."""
    # Drop shadow, then the cap as a light-to-dark vertical ramp of arcs.
    draw.ellipse([cx - r, cy - r + 2 * SS, cx + r, cy + r + 2 * SS], fill=(0x22, 0x24, 0x33))
    for i in range(r, 0, -1):
        t = 1 - (i / r)
        draw.ellipse(
            [cx - i, cy - i, cx + i, cy + i],
            fill=lerp((0x5A, 0x5E, 0x78), (0xED, 0xEE, 0xF5), t ** 0.7),
        )

    theta = math.radians(angle_deg - 90)
    x0 = cx + math.cos(theta) * (r * 0.30)
    y0 = cy + math.sin(theta) * (r * 0.30)
    x1 = cx + math.cos(theta) * (r * 0.82)
    y1 = cy + math.sin(theta) * (r * 0.82)
    draw.line([(x0, y0), (x1, y1)], fill=(0x1D, 0x1F, 0x2B), width=max(1, round(3 * SS / 2)))


def sweep(frac):
    """CSS -135deg..+135deg for a mod-widget-rotation of 270."""
    return -135.0 + 270.0 * frac


def render():
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), BODY_BOT)
    draw = ImageDraw.Draw(img)

    body_gradient(draw, w, h)

    # Corner screws
    for x in (18 * SS, w - 18 * SS):
        for y in (16 * SS, h - 16 * SS):
            draw.ellipse([x - 4 * SS, y - 4 * SS, x + 4 * SS, y + 4 * SS], fill=(0x1B, 0x1E, 0x2C))

    # Knobs at their TTL defaults. Mode 0 of 0-2 sits hard left; Tone, Mix and
    # Depth are all mid-scale; Rate 1.0 on a logarithmic 0.25-4 range is also
    # dead centre, log(1/0.25)/log(4/0.25) being exactly 0.5.
    row1 = ((ROW1_X[0], sweep(0.0)),      # Mode = I
            (ROW1_X[1], sweep(0.50)),     # Tone = 50 %
            (ROW1_X[2], sweep(0.50)))     # Mix  = 50 %
    row2 = ((ROW2_X[0], sweep(math.log(1.0 / 0.25) / math.log(4.0 / 0.25))),  # Rate
            (ROW2_X[1], sweep(0.50)))     # Depth = 100 of 0-200

    for cx_css, angle in row1:
        knob(draw, cx_css * SS, ROW1_Y * SS, KNOB_R * SS, angle)
    for cx_css, angle in row2:
        knob(draw, cx_css * SS, ROW2_Y * SS, KNOB_R * SS, angle)

    label = font(10 * SS, bold=True)
    for cx_css, text in zip(ROW1_X, ("MODE", "TONE", "MIX")):
        box = draw.textbbox((0, 0), text, font=label)
        draw.text((cx_css * SS - (box[2] - box[0]) / 2, (ROW1_Y + 32) * SS), text,
                  font=label, fill=(0xD8, 0xDE, 0xE3))
    for cx_css, text in zip(ROW2_X, ("RATE", "DEPTH")):
        box = draw.textbbox((0, 0), text, font=label)
        draw.text((cx_css * SS - (box[2] - box[0]) / 2, (ROW2_Y + 32) * SS), text,
                  font=label, fill=(0xD8, 0xDE, 0xE3))

    # The mode readout, which on the live pedal is the knob's value field.
    small = font(10 * SS)
    box = draw.textbbox((0, 0), "I", font=small)
    draw.text((ROW1_X[0] * SS - (box[2] - box[0]) / 2, (ROW1_Y + 45) * SS), "I",
              font=small, fill=(0xB6, 0xBC, 0xC6))

    # Brand plate. Unspaced: "LOOPERLATIVE" is twelve characters, and tracking it
    # the way a six-character brand can be would overrun a 230px pedal.
    brand = font(15 * SS, bold=True)
    text = "LOOPERLATIVE"
    box = draw.textbbox((0, 0), text, font=brand)
    tw, th = box[2] - box[0], box[3] - box[1]
    bx, by = (w - tw) / 2, 230 * SS
    draw.rounded_rectangle(
        [bx - 11 * SS, by - 5 * SS, bx + tw + 11 * SS, by + th + 8 * SS],
        9 * SS, outline=(0x9A, 0xA0, 0xB6), width=2 * SS,
    )
    draw.text((bx - box[0], by - box[1]), text, font=brand, fill=(0xB8, 0xBE, 0xD2))

    # Bypass light, lit
    draw.ellipse([w / 2 - 7 * SS, 293 * SS, w / 2 + 7 * SS, 307 * SS], fill=(0xE8, 0x3B, 0x3B))
    draw.ellipse([w / 2 - 3 * SS, 296 * SS, w / 2 + 3 * SS, 302 * SS], fill=(0xFF, 0xB0, 0xB0))

    # Footswitch: CSS puts it at bottom:95px, height 66, so its centre is
    # H - 95 - 33.
    fx, fy, fr = w / 2, (H - 95 - 33) * SS, 33 * SS
    draw.ellipse([fx - fr, fy - fr, fx + fr, fy + fr], fill=(0x24, 0x26, 0x36))
    draw.ellipse([fx - fr + 5 * SS, fy - fr + 4 * SS, fx + fr - 5 * SS, fy + fr - 6 * SS],
                 fill=(0x90, 0x94, 0xA8))
    draw.ellipse([fx - fr + 11 * SS, fy - fr + 9 * SS, fx + fr - 11 * SS, fy + fr - 13 * SS],
                 fill=(0xC8, 0xCB, 0xDA))

    centred(draw, 420 * SS, "Juno Chorus", font(20 * SS), (0xF2, 0xF5, 0xF7), w)

    img = img.resize((W, H), Image.LANCZOS)
    img = img.convert("RGBA")
    img.putalpha(rounded_mask(W, H, 16))
    return img


def main():
    os.makedirs(OUT, exist_ok=True)
    shot = render()

    screenshot = os.path.join(OUT, "screenshot-juno-chorus.png")
    thumbnail = os.path.join(OUT, "thumbnail-juno-chorus.png")

    shot.save(screenshot)
    # 64px tall, same aspect - the size mod-ui's own default thumbnail uses.
    shot.resize((round(W * 64 / H), 64), Image.LANCZOS).save(thumbnail)

    for path in (screenshot, thumbnail):
        print("  wrote %s (%d bytes)" % (os.path.relpath(path, HERE), os.path.getsize(path)))


if __name__ == "__main__":
    main()
