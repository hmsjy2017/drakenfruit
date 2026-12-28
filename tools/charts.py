#!/usr/bin/env python3
"""charts.py: draws docs/img/*.svg from the numbers of docs/benchmarks.md, for the light and dark themes of GitHub."""
from pathlib import Path

OUT = Path(__file__).resolve().parents[1] / 'docs/img'
THEMES = {'light': dict(ink='#191919', soft='#666666', line='#c2c2c2', mac='#257de0', linux='#f47230'),
          'dark': dict(ink='#efefef', soft='#9c9c9c', line='#474747', mac='#338ced', linux='#e76624')}
# group: (test, unit, macOS, Linux)
CHARTS = {
    'compute': ('CPU and memory, longer is better', [
        ('7-Zip, 1 thread', 'MIPS', 6431, 6386), ('7-Zip, 8 threads', 'MIPS', 46210, 48174),
        ('CoreMark, 1 thread', '', 28355, 28447), ('CoreMark, 8 threads', '', 196415, 182815),
        ('Memory, STREAM Copy', 'GB/s', 36.8, 35.2), ('Memory, STREAM Triad', 'GB/s', 35.8, 34.7)]),
    'disk': ('NVMe drive, longer is better', [
        ('Sequential read, 1 MiB', 'MB/s', 3060, 3156), ('Sequential write, 1 MiB', 'MB/s', 2043, 2177),
        ('Random read, 4 KiB, 1 thread', 'IOPS', 8390, 17029), ('Random read, 4 KiB, 8 threads', 'IOPS', 45781, 82770),
        ('Random write, 4 KiB, 1 thread', 'IOPS', 4227, 59407), ('Random write, 4 KiB, 8 threads', 'IOPS', 20776, 228482)]),
    'power': ('Power from the wall, shorter is better', [
        ('Idle desktop, upper reading', 'W', 12, 9), ('Full CPU and GPU load, upper reading', 'W', 44, 45)]),
}
LEFT, WIDTH, BAR, ROW, TOTAL = 270, 400, 11, 44, 800


def bar(x, y, width, color):
    r = min(4, width / 2)
    return (f'<path d="M{x} {y}h{width - r:.1f}q{r} 0 {r} {r}v{BAR - 2 * r}q0 {r} -{r} {r}h-{width - r:.1f}z" fill="{color}"/>')


for name, (title, tests) in CHARTS.items():
    height = 64 + ROW * len(tests)
    for theme, c in THEMES.items():
        s = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {TOTAL} {height}" width="{TOTAL}" height="{height}" role="img" '
             f'aria-label="{title}" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif" font-size="14">',
             f'<text x="0" y="20" font-size="16" font-weight="600" fill="{c["ink"]}">{title}</text>',
             f'<rect x="{LEFT}" y="31" width="10" height="10" rx="2" fill="{c["mac"]}"/><text x="{LEFT + 16}" y="40" font-size="13" fill="{c["soft"]}">macOS</text>',
             f'<rect x="{LEFT + 76}" y="31" width="10" height="10" rx="2" fill="{c["linux"]}"/><text x="{LEFT + 92}" y="40" font-size="13" fill="{c["soft"]}">Linux</text>']
        for index, (label, unit, *values) in enumerate(tests):
            y = 58 + ROW * index
            s.append(f'<text x="{LEFT - 14}" y="{y + 17}" text-anchor="end" fill="{c["ink"]}">{label}</text>')
            for n, (value, color) in enumerate(zip(values, (c['mac'], c['linux']))):
                width, top = WIDTH * value / max(values), y + n * (BAR + 2)
                text = f'{value:,}'.replace(',', ' ') + (f' {unit}' if unit else '')
                s.append(bar(LEFT, top, width, color))
                s.append(f'<text x="{LEFT + width + 8:.1f}" y="{top + 10}" font-size="12" fill="{c["soft"]}">{text}</text>')
            s.append(f'<path d="M{LEFT - .5} {y - 3}v{2 * BAR + 8}" stroke="{c["line"]}"/>')
        (OUT / f'{name}-{theme}.svg').write_text('\n'.join(s) + '\n</svg>\n')
