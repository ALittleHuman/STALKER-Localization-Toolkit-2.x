#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""生成 xrkit::engine::font 的**字符集分组**与**ltx 模板**（`.inc`）—— 生成器 + `--check` 锁。

为什么也走生成器：这两块是参照实现 font_pack.py 里的字面量
（四个字符集、每个游戏各一份的 ltx 模板、GAMES 表）。手抄的风险：
  · 字符集中包含 40 个生僻汉字与 40 个西里尔字母，抄错会导致重复字形且无报错；
  · ltx 模板中的双反斜杠、制表符和空行抄错一处就无法逐字节一致。
因此从参照模块程序化取出，把来源 sha256 写入文件头，并由 --check 逐字节锁定。

生成物：
  src/engine/font/charset_groups.inc   kAsciiChars / kCyrillicBlock* / kAnsiBridge /
                                       kFontgenExtra / kLostCyrillic
  src/engine/font/ltx_templates.inc    kGames / kFontsLtx / kLocalizationLtx

用法：
    python tools/gen_font_templates.py           # 生成/刷新
    python tools/gen_font_templates.py --check    # 只校验（门禁用）
"""

from __future__ import annotations

import os
import argparse
import hashlib
import importlib.util
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "src" / "engine" / "font"
# 不写死本机路径：XRKIT_TOOLKIT_1X 优先，否则按仓库相对位置推导
TOOLKIT_1X = Path(os.environ.get("XRKIT_TOOLKIT_1X")
                  or (ROOT.parent / "STALKER_Toolkit"))
FONT_PACK_PY = TOOLKIT_1X / "font_pack" / "font_pack.py"


def load_reference():
    """按文件路径装载参照模块，避免同名命名空间包遮蔽 import。"""
    spec = importlib.util.spec_from_file_location("font_pack_1x", FONT_PACK_PY)
    if spec is None or spec.loader is None:
        raise SystemExit("!! 装载失败：%s" % FONT_PACK_PY)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def cxx_string(text: str, indent: str = "    ") -> str:
    r"""转成 C++ 字符串字面量：数据**逐字符转义**，只在转义边界折行。

    两个注意事项：
      1. 折行只影响源码可读性，相邻字符串字面量在 C++ 中直接拼接，
         不会引入数据字符；数据中的换行必须写成 \n 转义。
      2. 不要给折行额外补 \n，否则字符集里会多出 U+000A。
    """
    escapes = {"\\": "\\\\", '"': '\\"', "\n": "\\n", "\r": "\\r", "\t": "\\t"}
    tokens = [escapes.get(ch, ch) for ch in text]
    lines = []
    cur = ""
    for tok in tokens:
        if len(cur) + len(tok) > 100:
            lines.append(cur)
            cur = ""
        cur += tok
    lines.append(cur)
    return "\n".join('%s"%s"' % (indent, seg) for seg in lines)


def group_text(value) -> str:
    """分组可能是 set 或 str；统一按码位升序拼接，保证输出确定。"""
    if isinstance(value, str):
        return value
    return "".join(sorted(value))


def emit_groups(fp) -> str:
    sha = hashlib.sha256(FONT_PACK_PY.read_bytes()).hexdigest()
    lines = []
    lines.append("// 本文件由 tools/gen_font_templates.py 生成，请勿手改。\n")
    lines.append("// 数据源：参照实现 font_pack/font_pack.py（sha256 %s）\n" % sha)
    lines.append("//\n")
    lines.append("// 字符集分组字面量：手抄错一个字符会产生重复字形且没有报错。\n\n")
    lines.append("// ASCII 与俄语基础字符\n")
    lines.append("static const char* const kAsciiChars =\n%s;\n\n"
                 % cxx_string(group_text(fp.ASCII_CHARS)))
    cps = sorted(ord(c) for c in fp.CYRILLIC_BLOCK)
    lines.append("// 完整西里尔块（U+%04X..U+%04X 连续）\n" % (cps[0], cps[-1]))
    lines.append("static const uint32_t kCyrillicBlockFrom = 0x%04Xu;\n" % cps[0])
    lines.append("static const uint32_t kCyrillicBlockTo = 0x%04Xu;\n\n" % cps[-1])
    lines.append("// ANSI 桥接：这些字节会映射到对应槽位\n")
    lines.append("static const char* const kAnsiBridge = %s;\n\n"
                 % '"%s"' % group_text(fp.ANSI_BRIDGE).replace("\\", "\\\\").replace('"', '\\"'))
    lines.append("// 原版 Char.txt 编码缺陷丢失的生僻汉字\n")
    lines.append("static const char* const kFontgenExtra = %s;\n\n"
                 % '"%s"' % group_text(fp.FONTGEN_EXTRA).replace("\\", "\\\\").replace('"', '\\"'))
    lines.append("// 原版 CharAdder 编码缺陷丢失的西里尔字符\n")
    lines.append("// 仅在 full_cyrillic=False 时剔除，默认保留\n")
    lines.append("static const char* const kLostCyrillic = %s;\n"
                 % '"%s"' % group_text(fp.LOST_CYRILLIC).replace("\\", "\\\\").replace('"', '\\"'))
    return "".join(lines)


def emit_templates(fp) -> str:
    sha = hashlib.sha256(FONT_PACK_PY.read_bytes()).hexdigest()
    lines = []
    lines.append("// 本文件由 tools/gen_font_templates.py 生成，请勿手改。\n")
    lines.append("// 数据源：参照实现 font_pack/font_pack.py（sha256 %s）\n" % sha)
    lines.append("//\n")
    lines.append("// ltx 模板中的制表符、双反斜杠与空行必须原样保留，否则无法逐字节一致。\n")
    lines.append("// localization.ltx 中的 _#LANG# 与 #LANG# 是字体后缀和加载语言占位符。\n\n")
    lines.append("struct GameTemplate {\n")
    lines.append("    const char* game;\n")
    lines.append("    const char* cfg_dir;\n")
    lines.append("    const char* dds_fmt;\n")
    lines.append("    const char* fonts_ltx;\n")
    lines.append("    const char* localization_ltx;\n")
    lines.append("};\n\n")
    lines.append("static const GameTemplate kGameTemplates[%d] = {\n" % len(fp.GAMES))
    for game, cfg in fp.GAMES.items():
        lines.append("    {\n")
        lines.append('        "%s", "%s", "%s",\n' % (game, cfg["cfg_dir"], cfg["dds"]))
        lines.append("%s,\n" % cxx_string(fp.FONTS_LTX[game], "        "))
        lines.append("%s,\n" % cxx_string(fp.LOCALIZATION_LTX[game], "        "))
        lines.append("    },\n")
    lines.append("};\n\n")
    lines.append("// 字号表：槽位名与是否超采样；渲染字号为槽位名加 offset，\n")
    lines.append("// 文件名与 ltx 仍使用槽位名。\n")
    lines.append("struct FontSize {\n    int size;\n    int x2;\n};\n\n")
    lines.append("static const FontSize kFontSizes[%d] = {\n" % len(fp.SIZES))
    for size, x2 in fp.SIZES:
        lines.append("    {%d, %d},\n" % (size, x2))
    lines.append("};\n")
    return "".join(lines)


def build():
    fp = load_reference()
    files = {
        OUT_DIR / "charset_groups.inc": emit_groups(fp),
        OUT_DIR / "ltx_templates.inc": emit_templates(fp),
    }
    print("    字符集分组：ASCII %d / 西里尔块 %d / 桥接 %d / 生僻补 %d / 丢失西里尔 %d"
          % (len(fp.ASCII_CHARS), len(fp.CYRILLIC_BLOCK), len(fp.ANSI_BRIDGE),
             len(fp.FONTGEN_EXTRA), len(fp.LOST_CYRILLIC)))
    print("    ltx 模板：%s" % ", ".join(fp.GAMES))
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description="生成/校验字库的字符集分组与 ltx 模板")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    if not FONT_PACK_PY.is_file():
        print("!! 找不到参照实现文件：%s" % FONT_PACK_PY)
        print("GEN-FONT-TEMPLATES: FAIL")
        return 1

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    files = build()

    if args.check:
        bad = 0
        for path, content in files.items():
            if not path.exists():
                print("  !! 缺文件：%s" % path.relative_to(ROOT))
                bad += 1
            elif path.read_bytes() != content.encode("utf-8"):
                print("  !! 与参照字面量不一致：%s" % path.relative_to(ROOT))
                bad += 1
            else:
                print("  ok %s（%d 字节）"
                      % (path.relative_to(ROOT), len(content.encode("utf-8"))))
        print("GEN-FONT-TEMPLATES: %s" % ("FAIL" if bad else "PASS"))
        return 1 if bad else 0

    for path, content in files.items():
        path.write_bytes(content.encode("utf-8"))
        print("  已写 %s（%d 字节）" % (path.relative_to(ROOT), len(content.encode("utf-8"))))
    print("GEN-FONT-TEMPLATES: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
