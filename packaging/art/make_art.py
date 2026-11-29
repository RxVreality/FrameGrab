"""FrameGrab's icon and Steam library pictures, all from one drawing: a hand lifting a screen frame by its top edge.

Each picture is a small HTML page with the drawing as SVG and the name in Barlow (third_party/fonts), shot by headless
Chrome at its exact size. The PNGs are kept in this folder, so a build never needs Chrome; run this again only to
change the art:  python packaging/art/make_art.py  [path to chrome]

  icon.png      256x256   the app's icon (Steam shortcut, desktop entry)
  capsule.png   600x900   Steam library tile
  wide.png      920x430   Steam library tile, wide (recent games row)
  hero.png      3840x1240 banner across the top of FrameGrab's page in the library
  logo.png      1280x320  the name drawn over that banner (transparent)
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FONTS = os.path.join(HERE, '..', '..', 'third_party', 'fonts', 'Barlow')
CHROME = sys.argv[1] if len(sys.argv) > 1 else next(
    (p for p in (r"C:\Program Files\Google\Chrome\Application\chrome.exe",
                 r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
                 "/usr/bin/google-chrome", "/usr/bin/chromium") if os.path.exists(p)), "chrome")

BG, AMBER, WHITE, SCREEN = '#12141a', '#fab833', '#f2f2f5', '#1b1f29'  # panel.cpp's kBg and kAccent


def glyph(fade=False):
    """The drawing in a 256 box, tilted as if being lifted. The arm runs far up out of the box, so whatever holds the
    drawing cuts it off; with fade=True it fades out above the wrist instead."""
    arm_mask = 'mask="url(#armfade)"' if fade else ''
    return f'''
  <g transform="rotate(-8 128 108)">
    <rect x="30" y="108" width="196" height="116" rx="18" fill="{SCREEN}" stroke="{AMBER}" stroke-width="18"/>
    <g fill="{WHITE}" stroke="{BG}" stroke-width="6" stroke-linejoin="round" paint-order="stroke">
      <path {arm_mask} d="M100 -600 L160 -600 L162 40 C176 52 178 70 176 92 L82 96 C80 70 86 50 98 40 Z"/>
      <rect x="80"  y="82" width="24" height="50" rx="12"/>
      <rect x="104" y="84" width="24" height="56" rx="12"/>
      <rect x="128" y="84" width="24" height="54" rx="12"/>
      <rect x="152" y="82" width="22" height="46" rx="11"/>
    </g>
  </g>'''


DEFS = f'''<defs>
  <clipPath id="round"><rect x="0" y="0" width="256" height="256" rx="56"/></clipPath>
  <linearGradient id="fadeg" x1="0" y1="-20" x2="0" y2="40" gradientUnits="userSpaceOnUse">
    <stop offset="0" stop-color="#000"/><stop offset="1" stop-color="#fff"/></linearGradient>
  <mask id="armfade" maskUnits="userSpaceOnUse" x="-100" y="-700" width="500" height="900">
    <rect x="-100" y="-700" width="500" height="900" fill="url(#fadeg)"/></mask>
  <radialGradient id="glow"><stop offset="0" stop-color="{AMBER}" stop-opacity="0.16"/>
    <stop offset="1" stop-color="{AMBER}" stop-opacity="0"/></radialGradient>
</defs>'''


def file_url(path):
    return 'file:///' + os.path.abspath(path).replace('\\', '/')


FONT_CSS = (f'@font-face{{font-family:Barlow;font-weight:600;src:url("{file_url(os.path.join(FONTS, "Barlow-SemiBold.ttf"))}")}}'
            f'@font-face{{font-family:Barlow;font-weight:400;src:url("{file_url(os.path.join(FONTS, "Barlow-Regular.ttf"))}")}}')


def word(size, extra=''):
    return (f'<div style="font:600 {size}px Barlow;letter-spacing:-0.01em;color:{WHITE};{extra}">'
            f'Frame<span style="color:{AMBER}">Grab</span></div>')


def svg_at(x, y, scale, w, h, inner):
    return (f'<svg style="left:0;top:0" width="{w}" height="{h}" viewBox="0 0 {w} {h}">{DEFS}'
            f'<g transform="translate({x} {y}) scale({scale})">{inner}</g></svg>')


def page(tmp, name, w, h, body, transparent=False):
    bg = 'transparent' if transparent else 'linear-gradient(180deg,#191c25,#0b0c10)'
    html = (f'<html><head><style>{FONT_CSS}html,body{{margin:0;width:{w}px;height:{h}px;overflow:hidden;'
            f'background:{bg}}}svg{{position:absolute;overflow:visible}}</style></head><body>{body}</body></html>')
    src = os.path.join(tmp, name + '.html')
    with open(src, 'w') as f:
        f.write(html)
    out = os.path.join(HERE, name + '.png')
    cmd = [CHROME, '--headless=new', '--mute-audio', '--disable-gpu', '--hide-scrollbars',
           '--force-device-scale-factor=1', '--virtual-time-budget=2000', f'--user-data-dir={os.path.join(tmp, "c")}',
           f'--screenshot={out}', f'--window-size={w},{h}']
    if transparent:
        cmd.append('--default-background-color=00000000')
    subprocess.run(cmd + [file_url(src)], check=True, capture_output=True)
    print(out)


def main():
    glow = '<ellipse cx="128" cy="170" rx="150" ry="110" fill="url(#glow)"/>'
    with tempfile.TemporaryDirectory() as tmp:
        page(tmp, 'icon', 256, 256, svg_at(0, 0, 1, 256, 256,
             f'<rect width="256" height="256" rx="56" fill="{BG}"/><g clip-path="url(#round)">{glyph()}</g>'),
             transparent=True)
        page(tmp, 'capsule', 600, 900,
             svg_at(44, 150, 2.0, 600, 900, glow + glyph(True)) +
             word(118, 'position:absolute;left:0;right:0;top:640px;text-align:center') +
             '<div style="position:absolute;left:0;right:0;top:790px;text-align:center;font:400 34px Barlow;'
             'color:#a8adb8">Capture card viewer</div>')
        page(tmp, 'wide', 920, 430,
             svg_at(36, 20, 1.42, 920, 430, glow + glyph(True)) +
             word(96, 'position:absolute;left:428px;top:158px'))
        page(tmp, 'hero', 3840, 1240, svg_at(2560, 60, 4.0, 3840, 1240, glow + glyph(True)))
        page(tmp, 'logo', 1280, 320, word(230, 'position:absolute;left:0;right:0;top:20px;text-align:center'),
             transparent=True)


if __name__ == '__main__':
    main()
