"""Draws the app icon as SVG: tools/icon.py > icon.svg"""
S, IN, R, GAP = 1024, 100, 186, 14
W = S - 2 * IN
# x, y, w, h in hundredths of the tile, and a color.
CELLS = [
    (0, 0, 56, 62, "#5B8DEF"), (0, 62, 31, 38, "#7A74E8"), (31, 62, 25, 38, "#A2A9B8"),
    (56, 0, 44, 36, "#36B39A"), (56, 36, 26, 34, "#F0A63C"), (82, 36, 18, 34, "#E57BA8"),
    (56, 70, 19, 30, "#4FB3D4"), (75, 70, 25, 14, "#B06BD8"), (75, 84, 25, 16, "#D9C04A"),
]
out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{S}" height="{S}" viewBox="0 0 {S} {S}">',
       f'<defs><clipPath id="t"><rect x="{IN}" y="{IN}" width="{W}" height="{W}" rx="{R}"/></clipPath></defs>',
       f'<g clip-path="url(#t)"><rect x="{IN}" y="{IN}" width="{W}" height="{W}" fill="#FBFBFC"/>']
g = GAP / 2
for x, y, w, h, c in CELLS:
    x0, y0, x1, y1 = (IN + v * W / 100 for v in (x, y, x + w, y + h))
    l, t = x0 + (g if x else 0), y0 + (g if y else 0)
    r, b = x1 - (g if x + w < 100 else 0), y1 - (g if y + h < 100 else 0)
    out.append(f'<rect x="{l:.1f}" y="{t:.1f}" width="{r - l:.1f}" height="{b - t:.1f}" fill="{c}"/>')
print("\n".join(out + ["</g></svg>"]))
