#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_lv_font.py - LVGL 字体 C 文件生成器

包装 NXP/官方 `lv_font_conv` (Node.js) 工具,生成与
components/uidesign/main_design/guider_fonts/ 中现有字体格式一致的 C 文件
(lv_font_fmt_txt_dsc_t, bpp=4, 含 kern_classes / cmaps)。

前置条件:
  - Node.js (>= 14)
  - lv_font_conv: `npm install -g lv_font_conv` 或直接通过 `npx lv_font_conv` 调用

示例:
  python gen_lv_font.py \
      --font C:/WINDOWS/Fonts/simhei.ttf \
      --size 16 \
      --symbols-file glyphs.txt \
      --out ../../components/uidesign/main_design/guider_fonts/lv_font_SourceHanSerifSC_Regular_16.c \
      --name lv_font_SourceHanSerifSC_Regular_16

  python gen_lv_font.py \
      --font C:/WINDOWS/Fonts/simhei.ttf \
      --size 24 \
      --symbols-file glyphs.txt \
      --out ../../components/uidesign/main_design/guider_fonts/lv_font_SourceHanSerifSC_Regular_24.c \
      --name lv_font_SourceHanSerifSC_Regular_24
"""

import argparse
import os
import subprocess
import sys


def find_lv_font_conv():
    """优先使用 npx,其次全局 lv_font_conv。返回命令列表(首元素 + 参数前缀)。"""
    # npx 会自动下载并缓存 lv_font_conv,无需全局安装
    return ["npx", "--yes", "lv_font_conv"]


def read_symbols(path):
    """读取字形文件,返回去重后的字符串(仅保留非空白字符)。"""
    with open(path, "r", encoding="utf-8") as f:
        raw = f.read()
    # 去除空白/换行,去重保序
    seen = set()
    chars = []
    for ch in raw:
        if ch.isspace():
            continue
        if ch in seen:
            continue
        seen.add(ch)
        chars.append(ch)
    return "".join(chars)


def run(cmd):
    print("[run]", " ".join(cmd))
    # Windows 上 npx 是 npx.cmd,subprocess 直接调用会找不到,需 shell=True
    use_shell = os.name == "nt"
    result = subprocess.run(cmd, capture_output=True, text=True,
                            encoding="utf-8", shell=use_shell)
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit(f"lv_font_conv 失败 (exit {result.returncode})")
    if result.stderr:
        sys.stderr.write(result.stderr)
    return result


def main():
    p = argparse.ArgumentParser(description="生成 LVGL 字体 C 文件")
    p.add_argument("--font", required=True, help="源字体文件路径 (.ttf/.otf/.ttc)")
    p.add_argument("--size", type=int, required=True, help="字号 (像素)")
    p.add_argument("--bpp", type=int, default=4, choices=[1, 2, 3, 4, 8], help="每像素位数")
    p.add_argument("--range", default="0x20-0x7E", help="ASCII 范围 (默认 0x20-0x7E)")
    p.add_argument("--symbols-file", default=None, help="中文字形文件 (一行或多行 UTF-8)")
    p.add_argument("--symbols", default=None, help="直接指定字形字符串 (与 --symbols-file 二选一)")
    p.add_argument("--out", required=True, help="输出 .c 文件路径")
    p.add_argument("--name", required=True, help="C 变量名 (如 lv_font_SourceHanSerifSC_Regular_16)")
    p.add_argument("--no-compress", action="store_true", default=True, help="禁用内置 RLE 压缩")
    p.add_argument("--no-kerning", action="store_true", default=False, help="丢弃字距信息以减小体积")
    p.add_argument("--lv-include", default=None, help="自定义 lvgl.h 路径")
    args = p.parse_args()

    if not os.path.isfile(args.font):
        raise SystemExit(f"字体文件不存在: {args.font}")

    # 收集字形
    symbols = args.symbols
    if args.symbols_file:
        if symbols:
            raise SystemExit("--symbols 与 --symbols-file 不可同时使用")
        symbols = read_symbols(args.symbols_file)
    if symbols is None:
        symbols = ""

    # 输出目录
    out_abs = os.path.abspath(args.out)
    os.makedirs(os.path.dirname(out_abs), exist_ok=True)

    cmd = find_lv_font_conv()
    cmd += [
        "--font", args.font,
        "--size", str(args.size),
        "--bpp", str(args.bpp),
        "--format", "lvgl",
        "--lv-font-name", args.name,
        "--output", out_abs,
        "-r", args.range,
    ]
    if symbols:
        cmd += ["--symbols", symbols]
    if args.no_compress:
        cmd.append("--no-compress")
    if args.no_kerning:
        cmd.append("--no-kerning")
    if args.lv_include:
        cmd += ["--lv-include", args.lv_include]

    run(cmd)

    # 校验输出
    if not os.path.isfile(out_abs):
        raise SystemExit(f"输出文件未生成: {out_abs}")
    with open(out_abs, "r", encoding="utf-8") as f:
        content = f.read()
    if "lv_font_fmt_txt_dsc_t" not in content and "lv_font_t" not in content:
        raise SystemExit(f"输出文件格式异常,未找到 lv_font 描述符: {out_abs}")

    size_kb = os.path.getsize(out_abs) / 1024
    print(f"[ok] 生成 {out_abs} ({size_kb:.1f} KB, 字号 {args.size}, 字形数 {len(symbols) + 95})")


if __name__ == "__main__":
    main()
