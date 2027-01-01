#!/usr/bin/env python3
"""charts.py: draws docs/img/*.svg from the numbers of docs/benchmarks.md, for the light and dark themes of GitHub."""
from pathlib import Path

OUT = Path(__file__).resolve().parents[1] / 'docs/img'
THEMES = {'light': dict(ink='#191919', soft='#666666', line='#c2c2c2', mac='#257de0', linux='#f47230', vulkan='#1a9e77'),
          'dark': dict(ink='#efefef', soft='#9c9c9c', line='#474747', mac='#338ced', linux='#e76624', vulkan='#1fa37c')}
SERIES = [('macOS', 'mac'), ('Linux', 'linux')]
# group: (test, unit, macOS, Linux)
CHARTS = {
    'compute': ('CPU and memory, longer is better', [
        ('7-Zip, 1 thread', 'MIPS', 6329, 6378), ('7-Zip, 8 threads', 'MIPS', 48007, 47619),
        ('CoreMark, 1 thread', '', 28464, 28531), ('CoreMark, 8 threads', '', 196681, 182868),
        ('Memory, STREAM Copy', 'GB/s', 38.1, 34.2), ('Memory, STREAM Triad', 'GB/s', 36.6, 33.9)]),
    'disk': ('NVMe drive, longer is better', [
        ('Sequential read, 1 MiB', 'MB/s', 3099, 3164), ('Sequential write, 1 MiB', 'MB/s', 2005, 2290),
        ('Random read, 4 KiB, 1 thread', 'IOPS', 13510, 17118), ('Random read, 4 KiB, 8 threads', 'IOPS', 80159, 91725),
        ('Random read, 16 KiB, 1 thread', 'IOPS', 9817, 12528), ('Random read, 16 KiB, 8 threads', 'IOPS', 60683, 57185),
        ('Random write, 4 KiB, 1 thread', 'IOPS', 6073, 51470), ('Random write, 4 KiB, 8 threads', 'IOPS', 23410, 231619),
        ('Random write, 16 KiB, 1 thread', 'IOPS', 32123, 42859), ('Random write, 16 KiB, 8 threads', 'IOPS', 73483, 87195)]),
    'video': ('Hardware video decoding, longer is better', [
        ('H.264 1080p', 'fps', 675, 572), ('H.264 4K', 'fps', 137, 167), ('HEVC 10 bits 1080p', 'fps', 726, 760),
        ('HEVC 10 bits 4K', 'fps', 213, 246), ('VP9 4K', 'fps', 227, 249)]),
    'encode': ('Hardware video encoding, longer is better', [
        ('H.264 1080p', 'fps', 611, 564), ('H.264 4K', 'fps', 164, 155), ('HEVC 1080p', 'fps', 585, 553), ('HEVC 4K', 'fps', 166, 156)]),
    'power': ('Power from the wall, shorter is better', [
        ('Idle desktop', 'W', 10, 8), ('Full CPU and GPU load, upper reading', 'W', 44, 45)]),
}
# (test, unit, macOS with the native driver, macOS through Vulkan, Linux)
DRIVERS = [('macOS, native Metal', 'mac'), ('macOS, Metal through Vulkan', 'vulkan'), ('Linux', 'linux')]
CHARTS['graphics'] = ('Graphics and browsers, longer is better', [
    ('GravityMark', '', 2037, 1688, 2298), ('MotionMark, Firefox', '', 814, 230, 1093), ('MotionMark, Safari', '', 1690, 1437, None),
    ('Speedometer, Firefox', '', 16.2, 14.7, 15.8), ('Speedometer, Safari', '', 16.0, 15.1, None),
    ('JetStream, Firefox', '', 153, 154, 168), ('JetStream, Safari', '', 191, 190, None)])
LEFT, WIDTH, BAR, TOTAL = 270, 400, 11, 800


def bar(x, y, width, color):
    r = min(4, width / 2)
    return (f'<path d="M{x} {y}h{width - r:.1f}q{r} 0 {r} {r}v{BAR - 2 * r}q0 {r} -{r} {r}h-{width - r:.1f}z" fill="{color}"/>')


for name, (title, tests) in CHARTS.items():
    series = DRIVERS if name == 'graphics' else SERIES
    row = 18 + (BAR + 2) * len(series)
    height = 64 + row * len(tests)
    for theme, c in THEMES.items():
        s = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {TOTAL} {height}" width="{TOTAL}" height="{height}" role="img" '
             f'aria-label="{title}" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif" font-size="14">',
             f'<text x="0" y="20" font-size="16" font-weight="600" fill="{c["ink"]}">{title}</text>']
        x = LEFT
        for title_, key in series:
            s.append(f'<rect x="{x}" y="31" width="10" height="10" rx="2" fill="{c[key]}"/><text x="{x + 16}" y="40" font-size="13" fill="{c["soft"]}">{title_}</text>')
            x += 40 + round(7.2 * len(title_))
        for index, (label, unit, *values) in enumerate(tests):
            y = 58 + row * index
            s.append(f'<text x="{LEFT - 14}" y="{y + 4 + (BAR + 2) * len(series) // 2}" text-anchor="end" fill="{c["ink"]}">{label}</text>')
            for n, (value, color) in enumerate(zip(values, [c[key] for _, key in series])):
                if value is None:
                    continue
                width, top = WIDTH * value / max(v for v in values if v), y + n * (BAR + 2)
                text = f'{value:,}'.replace(',', ' ') + (f' {unit}' if unit else '')
                s.append(bar(LEFT, top, width, color))
                s.append(f'<text x="{LEFT + width + 8:.1f}" y="{top + 10}" font-size="12" fill="{c["soft"]}">{text}</text>')
            s.append(f'<path d="M{LEFT - .5} {y - 3}v{(BAR + 2) * len(series) + 4}" stroke="{c["line"]}"/>')
        (OUT / f'{name}-{theme}.svg').write_text('\n'.join(s) + '\n</svg>\n')
