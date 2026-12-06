# -*- coding: utf-8 -*-
"""封包时空目录不得静默消失。

引擎收集侧统计 skipped_empty_dirs，CLI 与官方 fs 页报告该计数。
--pack-db 保留空目录并报告 0；--pack-sqfs 未带 --pack-dirs 时报告跳过数，
带 --pack-dirs 时为 0。另验证产物可用与静态接线。

退出码 0=通过，1=失败，2=缺前提。
"""

from __future__ import annotations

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
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
OVERLAY_H = ROOT / "include" / "xrkit" / "engine" / "fs" / "overlay.h"
OVERLAY_CPP = ROOT / "src" / "engine" / "fs" / "overlay.cpp"
FS_PAGE = ROOT / "src" / "shell" / "pages" / "fs_page.cpp"

PROBLEMS: list = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   \u2713 " + label + (("\uff08%s\uff09" % detail) if detail else ""))
        return True
    print("   \u2717 " + label + (("\uff08%s\uff09" % detail) if detail else ""))
    PROBLEMS.append(label + (("\uff08%s\uff09" % detail) if detail else ""))
    return False


def cli(args: list, timeout: int = 600) -> tuple:
    proc = subprocess.run([str(CLI)] + args, capture_output=True, timeout=timeout)
    text = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace")
    return proc.returncode, text


def make_tree(base: Path, with_empty: bool) -> Path:
    tree = base / ("tree_empty" if with_empty else "tree_plain")
    (tree / "sub" / "deeper").mkdir(parents=True)
    (tree / "a.txt").write_bytes(b"alpha\n")
    (tree / "sub" / "b.txt").write_bytes(b"beta\n")
    if with_empty:
        (tree / "empty").mkdir()
    else:
        (tree / "sub" / "deeper").rmdir()
    return tree


def main() -> int:
    print("== B-1：封包的空目录不许静默消失（口径：如实记账，不改变包内语义）==")
    if not CLI.is_file():
        print("PACK-SKIPPED-DIRS skip 缺 CLI 构建产物")
        return 2
    for p in (OVERLAY_H, OVERLAY_CPP, FS_PAGE):
        if not p.is_file():
            print("PACK-SKIPPED-DIRS skip 缺源码 %s" % p)
            return 2

    with tempfile.TemporaryDirectory(prefix="packdirs_") as tmp:
        base = Path(tmp)
        with_empty = make_tree(base, True)
        plain = make_tree(base, False)

        rc, text = cli(["--pack-db", str(base / "e.db0"), "xdb", str(with_empty)])
        want(rc == 0 and "PACKDB skipped_dirs=0" in text,
             "A1 `--pack-db` 如实报 `skipped_dirs=0`（这条路一直带目录条目，不丢）",
             [l for l in text.splitlines() if "skipped_dirs" in l][:1])
        rc, text = cli(["--pack-db", str(base / "p.db0"), "xdb", str(plain)])
        want(rc == 0 and "PACKDB skipped_dirs=0" in text,
             "B 没有空目录的树 ⇒ 也是 `skipped_dirs=0`（防恒为 N 的假账）",
             [l for l in text.splitlines() if "skipped_dirs" in l][:1])

        rc, text = cli(["--pack-sqfs", str(base / "e.sqfs"), str(with_empty)])
        want(rc == 0 and "PACK skipped_dirs=2" in text,
             "C `--pack-sqfs`（不带 --pack-dirs）⇒ `PACK skipped_dirs=2`（**这条才真的丢**）",
             [l for l in text.splitlines() if "skipped_dirs" in l][:1])
        rc, text = cli(["--pack-sqfs", str(base / "d.sqfs"), str(with_empty), "--pack-dirs"])
        want(rc == 0 and "PACK skipped_dirs=0" in text,
             "D `--pack-sqfs --pack-dirs`（目录真的进包）⇒ 损失为 0",
             [l for l in text.splitlines() if "skipped_dirs" in l][:1])

        # 默认产物不含空目录条目，但含文件的目录仍有 d 条目；
        # 判据检查空目录不被自动加入，且 --pack-dirs 时必须出现 empty。
        rc_g1, _ = cli(["--pack-sqfs", str(base / "g_default.sqfs"), str(with_empty)])
        rc_g2, _ = cli(["--pack-sqfs", "--pack-dirs", str(base / "g_dirs.sqfs"), str(with_empty)])
        if rc_g1 == 0 and rc_g2 == 0:
            rc_d1, dump1 = cli(["--dump", str(base / "g_default.sqfs")])
            rc_d2, dump2 = cli(["--dump", str(base / "g_dirs.sqfs")])
            def names(text, kind):
                return [ln.split("\t")[1] for ln in text.splitlines()
                        if ln[:2].lower() == kind + "\t" and "\t" in ln]
            default_dirs = names(dump1, "d")
            dirs_dirs = names(dump2, "d")
            want(rc_d1 == 0 and rc_d2 == 0
                 and not any(n.rstrip("/") == "empty" for n in default_dirs)
                 and any(n.rstrip("/") == "empty" for n in dirs_dirs)
                 and any(n.rstrip("/") == "sub" for n in default_dirs),
                 "G 默认产物不含空目录条目（但保留非空目录 `sub`）、--pack-dirs 时才出现 `empty`",
                 "默认 dirs=%s / --pack-dirs dirs=%s" % (default_dirs, dirs_dirs))
        else:
            want(False, "G 打包失败（默认 rc=%d / dirs rc=%d）" % (rc_g1, rc_g2))

        # H（P-792，结构不变量 > 计数）：**同一棵树，两种喂法**的产品 sha256 必须相等 ——
        #   ※ 这条**同时锁住目录元数据**：sha 对 mode/mtime/uid/gid 敏感 ⇒ 若有人让
        #     `--pack-dirs` 的目录带上真实 mtime（很自然的"改进"），H1 立刻红——
        #     而那恰恰会破坏与 tar2sqfs 的 sha 相等（规格：mode 0755 / mtime 0 / uid gid 0）。
        #   前提是树里**没有空目录**（非空目录的显式条目是冗余的：writer/tar2sqfs 都会为
        #   父目录合成 inode）。若不等 ⇒ 写侧对显式/隐式目录处理不一致（重复条目 /
        #   inode 编号被推后）——那是真缺陷。
        #   反向：带空目录时两者 sha **必须不同**（否则"空目录真的进包"就是假的）。
        import hashlib

        def sha256_of(path: Path) -> str:
            return hashlib.sha256(path.read_bytes()).hexdigest()

        rc1, _ = cli(["--pack-sqfs", str(base / "h_plain.sqfs"), str(plain)])
        rc2, _ = cli(["--pack-sqfs", "--pack-dirs", str(base / "h_plain_dirs.sqfs"), str(plain)])
        same = rc1 == 0 and rc2 == 0 and \
            sha256_of(base / "h_plain.sqfs") == sha256_of(base / "h_plain_dirs.sqfs")
        want(same, "H1 无空目录时：`--pack-dirs` 与默认产物 sha256 相等（显式条目是冗余的，不许改字节）")

        rc3, _ = cli(["--pack-sqfs", str(base / "h_empty.sqfs"), str(with_empty)])
        rc4, _ = cli(["--pack-sqfs", "--pack-dirs", str(base / "h_empty_dirs.sqfs"), str(with_empty)])
        differ = rc3 == 0 and rc4 == 0 and \
            sha256_of(base / "h_empty.sqfs") != sha256_of(base / "h_empty_dirs.sqfs")
        want(differ, "H2 有空目录时：两者 sha256 必须不同（否则空目录进包是假的）")

        # E：DB 包确实包含空目录
        out_dir = base / "out"
        rc, text = cli(["--unpack-package", str(base / "e.db0"), str(out_dir)])
        files = [p for p in out_dir.rglob("*") if p.is_file()] if out_dir.is_dir() else []
        names = {p.name for p in files}
        want(rc == 0 and "b.txt" in names and "a.txt" in names,
             "E1 产物仍可用：DB 包能解出 a.txt / sub/b.txt", "rc=%s 解出 %s" % (rc, sorted(names)))
        empty_left = any(p.is_dir() and p.name == "empty" for p in out_dir.rglob("*")) \
            if out_dir.is_dir() else False
        want(empty_left, "A2（决定性）解包后 `empty/` **真的在** —— DB 这条路不丢空目录")

    h = OVERLAY_H.read_text(encoding="utf-8", errors="replace")
    cpp = OVERLAY_CPP.read_text(encoding="utf-8", errors="replace")
    page = FS_PAGE.read_text(encoding="utf-8", errors="replace")
    want("skipped_empty_dirs" in h, "F1 `PackCollectResult` 有 `skipped_empty_dirs`")
    want("with_files" in cpp and "skipped_empty_dirs" in cpp,
         "F2 `collect_pack_files` 真的在算它（不是只声明）")
    want("skipped_empty_dirs" in page, "F3 官方页把同一笔账打进日志（GUI 侧也不静默）")

    print("-" * 66)
    if PROBLEMS:
        print("PACK-SKIPPED-DIRS fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("PACK-SKIPPED-DIRS ok %d 项（空目录的损失**如实报数**；带 --pack-dirs 时不算损失）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
