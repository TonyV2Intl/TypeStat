#!/usr/bin/env python3
"""TypeStat 应用图标生成器。

两套几何参数各出一版矢量，再渲染 9 档位图打包成多尺寸 ICO：
  * regular（>=32px）：完整留白 + 柔光渐变
  * compact（16/20/24px）：铺满像素网格、柱体加粗、拉开间距（小尺寸单独调形）

产物写到 assets/icon/，并同步 src/app.ico（由 src/app.rc 编进 exe，资源 ID 1）。

用法（仓库根目录）：python3 tools/gen_icon.py
依赖：cairosvg、Pillow
"""
import os
import shutil
import sys

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "assets", "icon")
PNG = os.path.join(OUT, "png")

# ---- 设计参数（256 网格）----
TILE_INSET_R = 8      # regular 外留白
TILE_INSET_C = 0      # compact 铺满，避免 16px 出现半透明边晕
RADIUS_R = 56
RADIUS_C = 52

BARS_R = dict(w=34, gap=20, base=186, h=(54, 90, 126), op=(0.60, 0.84, 1.0))
BARS_C = dict(w=40, gap=18, base=190, h=(48, 78, 106), op=(0.85, 0.95, 1.0))


def svg(compact: bool) -> str:
    p = BARS_C if compact else BARS_R
    inset = TILE_INSET_C if compact else TILE_INSET_R
    rad = RADIUS_C if compact else RADIUS_R
    side = 256 - inset * 2
    bars = []
    total = p["w"] * 3 + p["gap"] * 2
    x0 = (256 - total) / 2
    for i, h in enumerate(p["h"]):
        bars.append(
            f'<rect x="{x0 + i * (p["w"] + p["gap"])}" y="{p["base"] - h:.1f}" '
            f'width="{p["w"]}" height="{h}" rx="{p["w"] / 2}" '
            f'fill="#FFFFFF" fill-opacity="{p["op"][i]}"/>'
        )
    body = "\n  ".join(bars)
    sheen = 0.10 if compact else 0.18
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <defs>
    <linearGradient id="g" x1="0" y1="0" x2="0.5" y2="1">
      <stop offset="0" stop-color="#4C88FB"/>
      <stop offset="0.52" stop-color="#2A62E8"/>
      <stop offset="1" stop-color="#173BB2"/>
    </linearGradient>
    <linearGradient id="sheen" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#FFFFFF" stop-opacity="{sheen}"/>
      <stop offset="0.42" stop-color="#FFFFFF" stop-opacity="0.02"/>
      <stop offset="1" stop-color="#000000" stop-opacity="0.12"/>
    </linearGradient>
  </defs>
  <rect x="{inset}" y="{inset}" width="{side}" height="{side}" rx="{rad}" fill="url(#g)"/>
  <rect x="{inset}" y="{inset}" width="{side}" height="{side}" rx="{rad}" fill="url(#sheen)"/>
  <rect x="{inset + 2.5}" y="{inset + 2.5}" width="{side - 5}" height="{side - 5}" rx="{rad - 2.5}"
        fill="none" stroke="#FFFFFF" stroke-opacity="0.18" stroke-width="2"/>
  {body}
</svg>'''


SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def main() -> int:
    try:
        import cairosvg
    except ImportError:
        print("需要 cairosvg：pip3 install cairosvg", file=sys.stderr)
        return 1
    os.makedirs(PNG, exist_ok=True)
    open(os.path.join(OUT, "app-regular.svg"), "w").write(svg(False))
    open(os.path.join(OUT, "app-compact.svg"), "w").write(svg(True))
    shutil.copyfile(os.path.join(OUT, "app-regular.svg"), os.path.join(OUT, "app.svg"))  # 256 母版

    for s in SIZES:
        src = "app-compact.svg" if s <= 24 else "app-regular.svg"
        cairosvg.svg2png(url=os.path.join(OUT, src), write_to=os.path.join(PNG, f"{s}.png"),
                         output_width=s, output_height=s)

    imgs = [Image.open(os.path.join(PNG, f"{s}.png")).convert("RGBA") for s in SIZES]
    imgs[-1].save(os.path.join(OUT, "app.ico"), format="ICO",
                  sizes=[(s, s) for s in SIZES], append_images=imgs[:-1])
    shutil.copyfile(os.path.join(PNG, "256.png"), os.path.join(OUT, "app-256.png"))
    shutil.copyfile(os.path.join(OUT, "app.ico"), os.path.join(ROOT, "src", "app.ico"))
    print("已生成:", ", ".join(f"{s}px" for s in SIZES))
    print("  →", os.path.join(OUT, "app.ico"))
    print("  →", os.path.join(ROOT, "src", "app.ico"), "(构建时编进 exe)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
