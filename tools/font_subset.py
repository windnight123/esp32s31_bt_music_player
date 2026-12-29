#!/usr/bin/env python3
"""按需子集化 main/font_ui_cn.c（LVGL 16px 4bpp compressed CJK 回退字库）。

字符集 = player_ui.c 用到的非 ASCII 字符 ∪ font_library_titles.txt 的标题字符。
（只覆盖当前界面文案 + 当前 SD 曲库；换了曲库后重跑本脚本即可。）

用法（在工程根目录）：
    python tools/font_subset.py
    python tools/font_subset.py --titles tools/font_library_titles.txt --dry-run
依赖：Node.js + lv_font_conv（默认找
.artifacts/st7789-cst816-lvgl/fonttool/node_modules/lv_font_conv/lv_font_conv.js，
或用 --lv-font-conv / 环境变量 FONT_CONV 指定）。
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CONV = ROOT / '.artifacts' / 'st7789-cst816-lvgl' / 'fonttool' / 'node_modules' / 'lv_font_conv' / 'lv_font_conv.js'
DEFAULT_FONT = Path(r'C:\Windows\Fonts\NotoSansSC-VF.ttf')


def collect_chars(ui_path: Path, titles_path: Path) -> tuple[str, dict[str, int]]:
    ui = ui_path.read_text(encoding='utf-8')
    titles = titles_path.read_text(encoding='utf-8')
    chars: set[str] = set()
    counts: dict[str, int] = {}
    for ch in ui + titles:
        if ord(ch) > 0x7F and not ch.isspace():
            chars.add(ch)
            counts[ch] = counts.get(ch, 0) + 1
    # keep a deterministic order: UI/title order is not needed for the font; sort by codepoint
    return ''.join(sorted(chars, key=ord)), counts


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description='Rebuild font_ui_cn.c as an on-demand subset')
    ap.add_argument('--ui', default=str(ROOT / 'main' / 'player_ui.c'))
    ap.add_argument('--titles', default=str(ROOT / 'tools' / 'font_library_titles.txt'))
    ap.add_argument('--font', default=str(DEFAULT_FONT))
    ap.add_argument('--out', default=str(ROOT / 'main' / 'font_ui_cn.c'))
    ap.add_argument('--lv-font-conv', default=os.environ.get('FONT_CONV', str(DEFAULT_CONV)))
    ap.add_argument('--charset-out', default=str(ROOT / 'tools' / 'font_charset.txt'))
    ap.add_argument('--backup-dir', default=str(ROOT / '.artifacts' / 'font-subset'))
    ap.add_argument('--dry-run', action='store_true')
    args = ap.parse_args(argv)

    conv = Path(args.lv_font_conv)
    out = Path(args.out)
    chars, counts = collect_chars(Path(args.ui), Path(args.titles))
    print(f'charset: {len(chars)} non-ASCII chars from UI + titles')
    print(''.join(chars))
    if not conv.exists():
        print(f'lv_font_conv not found: {conv} (see docstring)', file=sys.stderr)
        return 2
    if not Path(args.font).exists():
        print(f'font not found: {args.font}', file=sys.stderr)
        return 2
    if args.dry_run:
        return 0

    # keep a backup of the previous generated font (never delete originals)
    backup_dir = Path(args.backup_dir)
    backup_dir.mkdir(parents=True, exist_ok=True)
    if out.exists():
        prev_size = out.stat().st_size
        backup = backup_dir / f'font_ui_cn_prev_{prev_size}.c'
        if not backup.exists():
            shutil.copy2(out, backup)
            print(f'backed up previous font -> {backup} ({prev_size} bytes)')

    cmd = ['node', str(conv), '--size', '16', '--bpp', '4', '--font', args.font,
           '--symbols', chars, '--format', 'lvgl', '--lv-include', 'lvgl.h', '--lv-font-name', 'font_ui_cn', '-o', str(out)]
    print('running lv_font_conv ...')
    subprocess.run(cmd, check=True)
    text = out.read_text(encoding='utf-8', errors='ignore')
    if 'lv_font_t font_ui_cn' not in text or 'FONT_UI_CN' not in text:
        print('ERROR: generated file lacks font_ui_cn / FONT_UI_CN symbols', file=sys.stderr)
        return 3
    have = {int(m, 16) for m in __import__('re').findall(r'U\+([0-9A-Fa-f]{4,6})', text)}
    missing = [c for c in chars if ord(c) not in have]
    if missing:
        print(f'ERROR: {len(missing)} charset chars missing in generated font: ' + ''.join(missing[:60]), file=sys.stderr)
        return 4
    Path(args.charset_out).write_text(chars, encoding='utf-8')
    print(f'OK: {out} ({out.stat().st_size} bytes), {len(chars)} chars covered')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
