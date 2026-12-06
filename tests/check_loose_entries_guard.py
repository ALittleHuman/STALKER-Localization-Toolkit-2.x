# -*- coding: utf-8 -*-
"""散装层条目表守卫：不得跟随软链接或 junction，并且必须有深度与条数上限。

is_directory 会跟随链接，可能导致走出根目录或因自指链接无限递归。
下列判据实际创建 junction 验证行为。
判据覆盖普通目录基线、自指 junction、根外链接三种情况。
无法创建 junction 时按跳过处理并返回 2。

输出：`LOOSE-GUARD ok …` / `… fail …`；退出码 0=绿 / 1=红 / 2=skip。
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
TIMEOUT_S = 25

PROBLEMS: list = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   ✓ %s%s" % (label, ("（%s）" % detail) if detail else ""))
        return True
    PROBLEMS.append("%s%s" % (label, ("（%s）" % detail) if detail else ""))
    print("   ✗ %s%s" % (label, ("（%s）" % detail) if detail else ""))
    return False


def make_junction(link: Path, target: Path) -> bool:
    """Windows：`cmd /c mklink /J`（junction **不需要管理员**，符号链接才需要）。"""
    if sys.platform != "win32":
        return False
    proc = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                          capture_output=True, timeout=60)
    return proc.returncode == 0 and link.exists()


def probe(cli: Path, root: Path) -> tuple:
    """跑探针：返回 (rc, 条目路径列表, 首行, 是否超时)。"""
    try:
        proc = subprocess.run([str(cli), "--loose-entries", str(root)],
                              capture_output=True, timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return (None, [], "TIMEOUT", True)
    text = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace")
    lines = [l.strip() for l in text.splitlines() if l.strip().startswith("LOOSE")]
    entries = [l.split(" ", 2)[2].split(" dir=")[0] for l in lines if l.startswith("LOOSE entry ")]
    return (proc.returncode, entries, (lines[0] if lines else ""), False)


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== 散装层条目表：不进入链接且有上限 ==")
    if not cli.is_file():
        print("!! 缺构建产物：%s" % cli)
        print("LOOSE-GUARD skip 缺 CLI")
        return 2

    with tempfile.TemporaryDirectory(prefix="loose_guard_") as tmp:
        base = Path(tmp) / "root"
        (base / "sub").mkdir(parents=True)
        (base / "empty").mkdir()
        (base / "a.txt").write_text("A", encoding="utf-8")
        (base / "sub" / "b.txt").write_text("B", encoding="utf-8")

        # ① 基线
        rc, entries, first, timed_out = probe(cli, base)
        want(not timed_out and rc == 0, "① 基线：普通目录能在超时内跑完", first[:80])
        want(entries == ["a.txt", "empty", "sub", "sub/b.txt"],
             "① 基线条目正确（与既有口径一致）", ",".join(entries))

        # ② 自指 junction
        self_link = base / "self"
        if not make_junction(self_link, base):
            print("   ⚠ 造不出 junction（非 Windows / 无权限）⇒ 如实 skip")
            print("LOOSE-GUARD skip 造不出 junction")
            return 2
        rc, entries, first, timed_out = probe(cli, base)
        want(not timed_out,
             "② 自指 junction 下能在超时内返回",
             "TIMEOUT(%ds)" % TIMEOUT_S if timed_out else "")
        if timed_out:
            print()
            print("LOOSE-GUARD fail 跟随自指链接递归，未终止")
            return 1
        want(len(entries) < 20, "② 条目数不爆炸", "%d 条" % len(entries))
        want("self" in entries, "② 链接本身作为条目列出")
        escaped = [e for e in entries if e.startswith("self/")]
        want(not escaped, "② 链接不得被递归进入", "逃逸条目 %d 条" % len(escaped))
        self_link.rmdir()

        # ③ 指向根外的 junction
        outside = Path(tmp) / "outside"
        outside.mkdir()
        (outside / "secret.txt").write_text("X", encoding="utf-8")
        out_link = base / "out"
        if make_junction(out_link, outside):
            rc, entries, first, timed_out = probe(cli, base)
            want(not timed_out and rc == 0, "③ 指向根外的 junction 下能跑完", first[:80])
            leaked = [e for e in entries if e.startswith("out/")]
            want(not leaked, "③ 根外目录内容不得被列入",
                 "泄漏条目 " + ",".join(leaked) if leaked else "")
            want("out" in entries, "③ 根外链接本身仍作为条目列出")
        else:
            print("   ⚠ 造不出第二个 junction ⇒ ③ 格如实跳过")

        # 退出码契约：正常目录返回 0，不存在的根返回非零，缺操作数返回用法码
        rc_ok, _, _, _ = probe(cli, base)
        want(rc_ok == 0, "④ 正常目录 ⇒ 退出码 0", "rc=%s" % rc_ok)
        rc_missing, _, first_missing, _ = probe(cli, base / "definitely-not-here")
        want(rc_missing is not None and rc_missing != 0,
             "④ 不存在的根返回非零退出码", "rc=%s" % rc_missing)
        want("不存在" in first_missing or "散装层" in first_missing,
             "④ 且理由可见（零静默）", first_missing[:90])
        # 缺操作数：直接手跑（`probe` 会塞一个路径）
        usage = subprocess.run([str(cli), "--loose-entries"], capture_output=True, timeout=60)
        want(usage.returncode != 0, "④ 缺操作数 ⇒ 用法码（非 0）", "rc=%s" % usage.returncode)

        # 截断必须使用结构化标志：引擎写入 LooseInfo，CLI 输出该标志，GUI 读取同一标志
        engine_src = (ROOT / "src" / "engine" / "fs" / "overlay.cpp").read_text(
            encoding="utf-8", errors="replace")
        cli_src = (ROOT / "tools" / "cli" / "main.cpp").read_text(
            encoding="utf-8", errors="replace")
        gui_src = (ROOT / "src" / "shell" / "pages" / "fs_page.cpp").read_text(
            encoding="utf-8", errors="replace")
        want('error = "条目表已截断' not in engine_src,
             "⑤ 引擎**不许**把「截断」写进 `error`（那是失败通道）",
             "还在写" if 'error = "条目表已截断' in engine_src else "")
        want("truncated_reason" in engine_src and "LooseInfo" in engine_src,
             "⑤ 引擎提供 `LooseInfo.truncated` / `truncated_reason`（结构化）")
        want('rfind("条目表已截断"' not in cli_src,
             "⑤ CLI **退役**了中文前缀判语义（`rfind(...)` 已消失）",
             "还在用前缀" if 'rfind("条目表已截断"' in cli_src else "")
        want("truncated=" in cli_src,
             "⑤ CLI 把标志**报出来**（`truncated=<0|1>`）")
        want("loose_info.truncated" in gui_src,
             "⑤ GUI 读的是**同一个标志**（不是「非空 error 就拒载」）",
             "GUI 没读标志" if "loose_info.truncated" not in gui_src else "")

        # 链接判定使用名字代理位 0x20000000，而不是列举两个重解析标签。
        # 本机未安装 WSL，LX_* 族无法实测，代码注释需说明该边界。
        link_src = (ROOT / "include" / "xrkit" / "engine" / "fs" / "link_check.h").read_text(
            encoding="utf-8", errors="replace")
        want("0x20000000" in link_src and "kNameSurrogate" in link_src,
             "⑥ `is_link_or_junction` 用**名字代理位**判（不是两个标签的白名单）")
        want("== IO_REPARSE_TAG_MOUNT_POINT" not in link_src
             and "== IO_REPARSE_TAG_SYMLINK" not in link_src,
             "⑥ 两个标签的**白名单比较已退役**（替换，不并存）",
             "还在列标签" if ("== IO_REPARSE_TAG_MOUNT_POINT" in link_src
                             or "== IO_REPARSE_TAG_SYMLINK" in link_src) else "")
        want(("LX" in link_src or "WSL" in link_src),
             "⑥ 注释点名了这条要覆盖的那族（WSL `LX_*`）")
        want("没装 WSL" in link_src or "无法实测" in link_src,
             "⑥ 并**如实标注**了「本机量不到 `LX_*`」这条边界",
             "没写边界" if ("没装 WSL" not in link_src and "无法实测" not in link_src) else "")

        # 头文件不得引入命名空间别名，也不得留下空 #if 块
        # 判据先剥离注释，再匹配真实的别名声明形状
        link_code = "\n".join(l for l in link_src.splitlines() if not l.lstrip().startswith("//"))
        alias_decls = [l.strip() for l in link_code.splitlines()
                       if re.match(r"\s*namespace\s+\w+\s*=", l)]
        want(not alias_decls,
             "⑦ `link_check.h` 不引命名空间别名（不泄漏到包含它的 TU）",
             "还在引：" + "; ".join(alias_decls[:2]) if alias_decls else "")
        want("std::filesystem::path" in link_src,
             "⑦ 改用全名 `std::filesystem::`（不靠别名）")
        ext_src = (ROOT / "src" / "engine" / "text" / "extract.cpp").read_text(
            encoding="utf-8", errors="replace")
        empty_if = []
        lines = ext_src.splitlines()
        for k, line in enumerate(lines):
            if not line.strip().startswith("#if"):
                continue
            depth = 0
            for j in range(k, min(len(lines), k + 60)):
                s = lines[j].strip()
                if s.startswith("#if"):
                    depth += 1
                elif s.startswith("#endif"):
                    depth -= 1
                    if depth == 0:
                        break
                elif j > k and s and not s.startswith("//"):
                    break
            else:
                continue
            body = [b.strip() for b in lines[k + 1:j]
                    if b.strip() and not b.strip().startswith("//")]
            if not body:
                empty_if.append(k + 1)
        want(not empty_if,
             "⑦ `extract.cpp` 没有空 `#if` 块（空的平台徏是误导）",
             "空块行号 " + ",".join(str(x) for x in empty_if) if empty_if else "")

    print("-" * 66)
    if PROBLEMS:
        print("LOOSE-GUARD fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("LOOSE-GUARD ok %d 项全绿（基线、自指终止、不递归链接、不走出根）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
