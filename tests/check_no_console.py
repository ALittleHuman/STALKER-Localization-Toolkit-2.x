#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""无控制台窗口门禁。

产品代码不得使用 std::system，也不得创建未设置 CREATE_NO_WINDOW 的 QProcess。
产品 exe 的 PE 子系统必须为 GUI(2)，直接读取 PE 头判断；
xrkit_cli 按设计保持 Console(3)，不检查。
离屏测试夹具中的 QProcess 豁免。

输出 NOCONSOLE ok 或 fail；退出码 0/1。
"""
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# 测试夹具：离屏自检里起的 ffmpeg/CLI，用户看不到窗口 ⇒ 允许不带标志
ALLOW_FILES_NO_FLAG = {"src/shell/smoke.cpp"}

# 头文件同样会编入产品，因此按完整 C++ 源码文件集检查，
# 包含 .cpp、.cc、.cxx、.h、.hpp、.hh、.hxx、.inl 与 .ipp。
SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".h", ".hpp", ".hh", ".hxx", ".inl", ".ipp")


def active_code(text: str) -> str:
    """只留活代码：去掉行尾 `//` 注释（与其它静态锁同口径）。

    块注释同样剥离，避免头文件文档注释中的示例被误判为实际使用。
    """
    out = []
    depth = 0
    for line in text.splitlines():
        code = line
        kept = []
        i = 0
        while i < len(code):
            two = code[i:i + 2]
            if depth > 0:
                if two == "*/":
                    depth -= 1
                    i += 2
                    continue
                i += 1
                continue
            if two == "/*":
                depth += 1
                i += 2
                continue
            if two == "//":
                break
            # 字符串 / 字符字面量的**内容**屏蔽成空格（分隔符保留）：
            # 里面的 `/*`／`std::system(` 都不是代码，判据不许拿它当证据。
            if code[i] in "\"'":
                quote = code[i]
                kept.append(quote)
                i += 1
                while i < len(code):
                    if code[i] == "\\":
                        kept.append(" ")
                        if i + 1 < len(code):
                            kept.append(" ")
                            i += 2
                            continue
                        i += 1
                        continue
                    if code[i] == quote:
                        kept.append(quote)
                        i += 1
                        break
                    kept.append(" ")
                    i += 1
                continue
            kept.append(code[i])
            i += 1
        out.append("".join(kept))
    return "\n".join(out)


def scan() -> list:
    offenders = []
    roots = [ROOT / "src", ROOT / "tools"]
    files = []
    for r in roots:
        files += [p for p in r.rglob("*") if p.suffix.lower() in SOURCE_SUFFIXES]
    for src in sorted(files):
        rel = str(src.relative_to(ROOT)).replace("\\", "/")
        code = active_code(src.read_text(encoding="utf-8", errors="replace"))
        if re.search(r"\bstd::system\s*\(", code):
            offenders.append("%s: 用了 std::system( ⇒ 会弹 cmd 窗口" % rel)
        if "new QProcess(" in code and "setCreateProcessArgumentsModifier" not in code:
            if rel not in ALLOW_FILES_NO_FLAG:
                offenders.append("%s: new QProcess( 但没有 setCreateProcessArgumentsModifier" % rel)
    return offenders


def pe_subsystem(path: Path):
    """读 PE 可选头的 Subsystem（2=Windows GUI / 3=Console）。取不到返回 None。"""
    try:
        data = path.read_bytes()[:0x600]
    except OSError:
        return None
    if data[:2] != b"MZ":
        return None
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        return None
    opt = pe + 4 + 20
    return struct.unpack_from("<H", data, opt + 0x44)[0]


def scan_exes() -> list:
    """产品 exe 的子系统判据：GUI 程序的 exe 必须是 2（用户看不见黑框才算数）。"""
    offenders = []
    checked = []
    for name in ("xrkit_app.exe", "xrkit_build_gui.exe"):
        for preset in ("msvc-shell", "msvc-release"):
            p = ROOT / "build" / preset / "src" / "shell" / name
            if not p.exists():
                continue
            sub = pe_subsystem(p)
            checked.append("%s=%s" % (name, sub))
            if sub != 2:
                offenders.append("%s: PE 子系统=%s（GUI 程序必须是 2，否则双击弹黑框）"
                                 % (p.relative_to(ROOT), sub))
    if not checked:
        offenders.append("一个产品 exe 都没找到（先构建 msvc-shell 预设）—— 这条判据没被满足")
    return offenders, checked


def main() -> int:
    offenders = scan()
    exe_offenders, checked = scan_exes()
    offenders += exe_offenders
    if offenders:
        print("NOCONSOLE fail %d 处会弹控制台窗口：" % len(offenders))
        for o in offenders[:8]:
            print("             " + o)
        return 1
    print("NOCONSOLE ok 子进程启动无控制台窗口；产品 exe 子系统 %s（豁免 %d 个测试夹具文件）"
          % (", ".join(checked), len(ALLOW_FILES_NO_FLAG)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
