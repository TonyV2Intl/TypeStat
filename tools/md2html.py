#!/usr/bin/env python3
"""Markdown → 单文件 HTML（可选内联同目录下的 SVG 图）。

用法: python3 md2html.py <in.md> <out.html> "<标题>" ["<副标题>"]
"""
import sys, pathlib, re
import markdown

src = pathlib.Path(sys.argv[1]).resolve()
out = pathlib.Path(sys.argv[2]).resolve()
title = sys.argv[3] if len(sys.argv) > 3 else src.stem
subtitle = sys.argv[4] if len(sys.argv) > 4 else ""
ROOT = src.parent

body = markdown.markdown(
    src.read_text(encoding="utf-8"),
    extensions=["tables", "fenced_code", "toc", "sane_lists", "attr_list"],
    extension_configs={"toc": {"permalink": False}},
)


def inline_img(m):
    alt, path = m.group(1), m.group(2)
    p = (ROOT / path)
    if p.suffix.lower() == ".svg" and p.exists():
        svg = p.read_text(encoding="utf-8")
        return f'<figure class="fig"><div class="figbox">{svg}</div><figcaption>{alt}</figcaption></figure>'
    return f'<figure class="fig"><img src="{path}" alt="{alt}" style="max-width:100%"><figcaption>{alt}</figcaption></figure>'


body = re.sub(r'<p><img alt="([^"]*)" src="([^"]+)"\s*/></p>', inline_img, body)

heads = re.findall(r'<h2 id="([^"]+)">(.*?)</h2>', body)
if len(heads) >= 3:
    toc = "".join(f'<li><a href="#{i}">{t}</a></li>' for i, t in heads)
    toc_html = f'<nav class="toc"><h5>目录</h5><ul>{toc}</ul></nav>'
    idx = body.find("<h2")
    body = body[:idx] + toc_html + body[idx:]

sub = f'<div class="meta">{subtitle}</div>' if subtitle else ""
# 把 Markdown 的 H1 提到页首（放在 meta 之前），避免出现"副标题在标题上方"
_m = re.search(r'<h1[^>]*>.*?</h1>', body, re.S)
if _m:
    h1block = _m.group(0)
    body = body.replace(h1block, '', 1)
else:
    h1block = f'<h1>{title}</h1>' 

html = f"""<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>{title}</title>
<style>
:root{{--ink:#1a202c;--sub:#4a5568;--mute:#718096;--line:#e2e8f0;--accent:#2b6cb0;}}
*{{box-sizing:border-box}}
body{{margin:0;background:#f1f3f6;color:var(--ink);
 font:15px/1.78 "Microsoft YaHei","PingFang SC","Noto Sans CJK SC",-apple-system,sans-serif;}}
.page{{max-width:1000px;margin:0 auto;background:#fff;padding:56px 64px 80px;
 box-shadow:0 0 0 1px var(--line);}}
h1{{font-size:27px;line-height:1.4;margin:0 0 10px;letter-spacing:.3px}}
.meta{{color:var(--mute);font-size:13px;margin:0 0 6px}}
h2{{font-size:20px;margin:46px 0 14px;padding-bottom:8px;border-bottom:2px solid var(--line)}}
h3{{font-size:16.5px;margin:30px 0 10px;color:#2d3748}}
h4{{font-size:14.5px;margin:22px 0 8px;color:var(--sub)}}
p{{margin:10px 0}}
a{{color:var(--accent);text-decoration:none}} a:hover{{text-decoration:underline}}
hr{{border:0;border-top:1px solid var(--line);margin:32px 0}}
blockquote{{margin:14px 0;padding:10px 16px;background:#f0f7ff;border-left:3px solid #63b3ed;color:#2c5282}}
blockquote p{{margin:4px 0}}
code{{font-family:ui-monospace,Consolas,"SF Mono",monospace;font-size:12.8px;background:#f1f3f5;
 padding:1px 5px;border-radius:4px;color:#b83280}}
pre{{background:#1e2430;color:#e6edf3;padding:14px 16px;border-radius:8px;overflow:auto;margin:14px 0}}
pre code{{background:none;color:inherit;padding:0;font-size:12.6px;line-height:1.6}}
table{{border-collapse:collapse;width:100%;margin:16px 0;font-size:13.4px}}
tr{{page-break-inside:avoid}}
th,td{{border:1px solid var(--line);padding:8px 10px;text-align:left;vertical-align:top;
 overflow-wrap:anywhere;word-break:break-word;min-width:84px}}
td code{{white-space:nowrap}}
th{{background:#f7fafc;font-weight:600;color:#2d3748}}
tbody tr:nth-child(even){{background:#fcfdfe}}
ul,ol{{padding-left:22px}} li{{margin:4px 0}}
.fig{{margin:26px 0 30px;text-align:center}}
.figbox{{border:1px solid var(--line);border-radius:10px;padding:8px;background:#fbfbfd}}
.figbox svg{{width:100%;height:auto;display:block}}
.fig img{{max-width:100%;height:auto;max-height:380px;display:block;margin:0 auto;border-radius:6px}}
.fig{{page-break-inside:avoid}}
figcaption{{margin-top:8px;font-size:12.5px;color:var(--mute)}}
.toc{{background:#fafbfc;border:1px solid var(--line);border-radius:10px;padding:16px 24px;margin:26px 0 6px}}
.toc h5{{margin:0 0 10px;font-size:12px;color:var(--mute);font-weight:600;letter-spacing:2px}}
.toc ul{{columns:2;column-gap:32px;margin:0;padding:0;list-style:none;font-size:13.4px}}
.toc li{{margin:3px 0}}
@media print{{body{{background:#fff}} .page{{box-shadow:none;padding:0}} pre{{white-space:pre-wrap;page-break-inside:avoid;break-inside:avoid}} h2,h3{{page-break-after:avoid}}}}
</style></head><body><div class="page">
{h1block}
{sub}
{body}
</div></body></html>"""

out.write_text(html, encoding="utf-8")
print(f"written {out} ({len(html)} bytes)")
