#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""静态判据共用工具：从 C++ 源码提取活代码并保留行号。

按行首符号判断注释会误删解引用赋值与续行表达式；
不去注释则会把说明中引用的代码误判为实际使用。
因此注释必须剥离，活代码必须完整保留。
"""

from __future__ import annotations


def strip_comments(source: str) -> str:
    """去掉 `//` 与 `/* */` 注释；换行照数（行号可与原文件对齐）。"""
    out: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        c = source[i]
        if c == "/" and i + 1 < n and source[i + 1] == "/":
            while i < n and source[i] != "\n":
                i += 1
            continue
        if c == "/" and i + 1 < n and source[i + 1] == "*":
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        if c in ('"', "'"):
            quote = c
            out.append(c)
            i += 1
            while i < n and source[i] != quote:
                if source[i] == "\\" and i + 1 < n:
                    out.append(source[i])
                    i += 1
                out.append(source[i])
                i += 1
            if i < n:
                out.append(source[i])
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def function_body(source: str, name: str) -> str:
    """粗切一个函数体：从 `name` 起，按花括号配对到闭合（找不到返回空串）。"""
    start = source.find(name)
    if start < 0:
        return ""
    open_at = source.find("{", start)
    if open_at < 0:
        return ""
    depth = 0
    for i in range(open_at, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[open_at:i + 1]
    return ""
