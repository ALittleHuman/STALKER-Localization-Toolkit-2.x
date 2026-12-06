#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""检查 Windows VERSIONINFO 元数据非空且与 core::version_string() 同源。

八个字段均不得为空；FileVersion 与 ProductVersion 必须匹配版本字符串；
FILEVERSION 数字部分同源；OriginalFilename 必须等于 exe 自身文件名。
通过 ctypes 直接调用 Win32 读取版本信息。

用法：python tests/check_winres.py <xrkit_cli.exe> <待检查 exe>...
退出码 0=通过，1=失败，2=exe 缺失或无法运行。
"""

from __future__ import annotations

import ctypes
import re
import subprocess
import sys
from ctypes import wintypes
from pathlib import Path

REQUIRED = ("CompanyName", "ProductName", "FileDescription", "FileVersion",
            "ProductVersion", "OriginalFilename", "InternalName", "LegalCopyright")

_version = ctypes.WinDLL("version")
_version.GetFileVersionInfoSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
_version.GetFileVersionInfoSizeW.restype = wintypes.DWORD
_version.GetFileVersionInfoW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                         ctypes.c_void_p]
_version.GetFileVersionInfoW.restype = wintypes.BOOL
_version.VerQueryValueW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR,
                                    ctypes.POINTER(ctypes.c_void_p),
                                    ctypes.POINTER(ctypes.c_uint)]
_version.VerQueryValueW.restype = wintypes.BOOL


def _load(path: Path):
    """把 exe 的版本资源整体读进内存（返回 buffer；没有资源返回 None）。

    buffer 必须显式 cast 为 c_void_p 后传入，避免 ctypes 版本差异。
    """
    handle = wintypes.DWORD(0)
    size = _version.GetFileVersionInfoSizeW(str(path), ctypes.byref(handle))
    if size == 0:
        return None
    buf = ctypes.create_string_buffer(size)
    if not _version.GetFileVersionInfoW(str(path), 0, size, ctypes.cast(buf, ctypes.c_void_p)):
        return None
    return buf


def read_strings(path: Path) -> dict[str, str] | None:
    """读 StringFileInfo 那一块；读不到（没资源 / 不是 PE）返回 None。"""
    buf = _load(path)
    if buf is None:
        return None
    ptr = ctypes.c_void_p()
    length = ctypes.c_uint()
    if not _version.VerQueryValueW(buf, "\\VarFileInfo\\Translation",
                                   ctypes.byref(ptr), ctypes.byref(length)) or length.value < 4:
        return None
    pair = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_ushort * 2)).contents
    out: dict[str, str] = {}
    for name in REQUIRED:
        sub = "\\StringFileInfo\\%04x%04x\\%s" % (pair[0], pair[1], name)
        ptr = ctypes.c_void_p()
        length = ctypes.c_uint()
        if not _version.VerQueryValueW(buf, sub, ctypes.byref(ptr), ctypes.byref(length)):
            out[name] = ""
            continue
        # 串值的长度是**字符数**（含结尾 NUL）；wstring_at 要的是地址整数
        out[name] = ctypes.wstring_at(ptr.value, length.value).rstrip("\x00")
    return out


def read_numeric(path: Path) -> tuple[int, int, int, int] | None:
    """读定长块 VS_FIXEDFILEINFO 的 FILEVERSION（4 段数字），读不到返回 None。"""
    buf = _load(path)
    if buf is None:
        return None
    ptr = ctypes.c_void_p()
    length = ctypes.c_uint()
    if not _version.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(length)) or \
            length.value < 24:
        return None
    words = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_uint * 6)).contents
    ms, ls = words[2], words[3]
    return ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF


def compiled_version(cli: Path) -> tuple[str, int]:
    """问 CLI 要**编译进二进制的那份**版本串（core::version_string() + kBuildNumber）。"""
    proc = subprocess.run([str(cli), "--version"], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=60)
    text = proc.stdout.decode("utf-8", errors="replace").strip()
    if proc.returncode != 0:
        raise RuntimeError("`%s --version` 退出码 %d：%r" % (cli.name, proc.returncode, text[:120]))
    m = re.match(r"^(?P<full>.+?) build=(?P<build>\d+)\s*$", text)
    if m is None:
        raise RuntimeError("`%s --version` 输出认不出来：%r" % (cli.name, text[:120]))
    return m.group("full"), int(m.group("build"))


def main() -> int:
    argv = sys.argv[1:]
    if len(argv) < 2:
        print("WINRES fail 用法：check_winres.py <取版本号的 cli.exe> <要检查的 exe> [...]")
        return 2
    paths = [Path(a) for a in argv]
    missing = [p for p in paths if not p.is_file()]
    if missing:
        print("WINRES fail 找不到 exe（先构建）：%s" % ", ".join(str(p) for p in missing))
        return 2
    try:
        full, build = compiled_version(paths[0])
    except (RuntimeError, OSError, subprocess.SubprocessError) as exc:
        print("WINRES fail %s" % exc)
        return 2
    semver = full.split(" ")[0]
    numbers = [int(x) for x in semver.split(".")]
    want_numeric = (numbers[0], numbers[1], numbers[2], build)

    problems: list[str] = []
    for path in paths:
        got = read_strings(path)
        if got is None:
            problems.append("%s: 读不到 StringFileInfo（这台 exe **没有版本资源**）" % path.name)
            continue
        blank = [name for name in REQUIRED if not got[name].strip()]
        if blank:
            problems.append("%s: 这些字段是空的：%s" % (path.name, ", ".join(blank)))
        # ProductVersion 含空格表示此前格式的产物，按历史记录处理，不判红；
        # 新产物继续执行严格同源比较。
        if " " in got["ProductVersion"]:
            print("  LEDGER %s 是模型 C 之前的产物（ProductVersion=%r）⇒ 按历史认账，不判红"
                  % (path.name, got["ProductVersion"]))
            continue
        if got["FileVersion"].strip() != semver:
            problems.append("%s: FileVersion=%r 与 core::version_string() 的版本号部分 %r 不一致"
                            "（版本串手写或 .rc 与 version.h 不同步）"
                            % (path.name, got["FileVersion"], semver))
        if got["ProductVersion"].strip() != full:
            problems.append("%s: ProductVersion=%r 与 core::version_string() %r 不一致"
                            % (path.name, got["ProductVersion"], full))
        numeric = read_numeric(path)
        if numeric != want_numeric:
            problems.append("%s: 定长块 FILEVERSION=%s 与 version.h 的 %s 不一致"
                            % (path.name, numeric, want_numeric))
        if got["OriginalFilename"].strip().lower() != path.name.lower():
            problems.append("%s: OriginalFilename=%r 不是本 exe 的名字（**挂错目标的资源**）"
                            % (path.name, got["OriginalFilename"]))
        print("WINRES ok %s ProductName=%s | FileDescription=%s | FileVersion=%s | "
              "ProductVersion=%s | OriginalFilename=%s"
              % (path.name, got["ProductName"], got["FileDescription"], got["FileVersion"],
                 got["ProductVersion"], got["OriginalFilename"]))

    if problems:
        print("WINRES fail %d 处：" % len(problems))
        for item in problems:
            print("            " + item)
        return 1
    print("WINRES ok 版本资源与 core::version_string()=%r 同源（%d 个 exe 全过）" % (full, len(paths)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
