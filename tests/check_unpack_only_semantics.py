#!/usr/bin/env python
# -*- coding: utf-8 -*-
r"""only（解包选中）语义只允许一份实现，未命中时必须可见。

判据：勾选 N 项的落点路径后 files_written 必须为 N；镜像内路径写法仍可用；
未匹配路径必须给出理由；落点内容与源逐字节一致。

输出：`✓`/`✗` 行 + 收尾行 `UNPACK-ONLY ok …` / `UNPACK-ONLY fail …`；退出码 0/1/2。
夹具一律建在 `%TEMP%`；**不碰真机语料/游戏目录**。
"""
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"

PROBLEMS = []
CHECKS = 0


def want(cond, label, detail=""):
    global CHECKS
    CHECKS += 1
    if cond:
        print("  \u2713 " + label)
    else:
        print("  \u2717 " + label + ("\u2014\u2014" + detail if detail else ""))
        PROBLEMS.append(label)


def run(argv):
    p = subprocess.run([str(CLI)] + argv, cwd=str(ROOT), stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=300)
    return p.returncode, p.stdout.decode("utf-8", errors="replace")


def field(out, key):
    """从 `k=v` 串里取值（收尾行的值不带空格）。"""
    for tok in out.replace("\n", " ").split():
        if tok.startswith(key + "="):
            return tok[len(key) + 1:]
    return None


def main() -> int:
    if not CLI.exists():
        print("UNPACK-ONLY fail reason=构建产物缺失（先跑门禁的 build 步骤）：%s" % CLI)
        return 2

    work = pathlib.Path(tempfile.mkdtemp(prefix="xrkit_unpack_only_"))
    try:
        # ── 夹具：**不自带壳**的包（包内路径就是 `a.txt` / `sub/b.txt`）──────────
        src = work / "src"
        (src / "sub").mkdir(parents=True, exist_ok=True)
        (src / "a.txt").write_bytes(b"AAAA\n")
        (src / "sub" / "b.txt").write_bytes(b"BBBBBB\n")
        pack = work / "bare.db0"
        rc, out = run(["--pack-db", str(pack), "xdb", str(src)])
        want(rc == 0 and pack.exists(), "夹具包造出来了（--pack-db xdb）", out.strip()[:200])
        if not pack.exists():
            return 1
        rc, out = run(["--dump", str(pack)])
        want(rc == 0 and "a.txt" in out, "--dump 能列出条目", out.strip()[:200])

        # 落点路径与镜像内路径一致，外层壳不保留
        out_root = work / "out_shell"
        out_root.mkdir()
        only = work / "only_shell.txt"
        shell = ""
        only.write_text("a.txt\nsub/b.txt\n", encoding="utf-8")
        rc, out = run(["--unpack-package", str(pack), str(out_root), "--only", str(only)])
        written = field(out, "files")
        want(written == "2",
             "\u2460 勾选 2 项落点路径后 files_written 必须为 2",
             "实测 files=%s；输出=%s" % (written, out.strip()[:300]))
        got_a = out_root / "a.txt"
        got_b = out_root / "sub" / "b.txt"
        want(got_a.exists() and got_a.read_bytes() == b"AAAA\n",
             "\u2462 落点产物 a.txt 与源逐字节一致", str(got_a))
        want(got_b.exists() and got_b.read_bytes() == b"BBBBBB\n",
             "\u2462 落点产物 sub/b.txt 与源逐字节一致", str(got_b))

        # 镜像内路径写法（参照 --cat 与既有 CLI 调用点）同样可用
        out_root2 = work / "out_inner"
        out_root2.mkdir()
        only2 = work / "only_inner.txt"
        only2.write_text("a.txt\n", encoding="utf-8")
        rc, out = run(["--unpack-package", str(pack), str(out_root2), "--only", str(only2)])
        want(field(out, "files") == "1",
             "\u2461 镜像内路径写法（a.txt）仍然命中 1 项",
             "实测 files=%s；输出=%s" % (field(out, "files"), out.strip()[:300]))

        # 未匹配路径必须可见：引擎逐条记录 failures，CLI 生产路径不得静默成功
        out_root3 = work / "out_bad"
        out_root3.mkdir()
        only3 = work / "only_bad.txt"
        only3.write_text("nope/zzz.txt\nno_such_entry.txt\n", encoding="utf-8")
        rc, out = run(["--unpack-package", str(pack), str(out_root3), "--only", str(only3)])
        want("一条都没命中" in out,
             "\u2462 未匹配清单必须打出台账原因",
             "输出=%s" % out.strip()[:300])
        want(field(out, "files") == "0",
             "\u2462 对不上的清单 ⇒ 产物数如实为 0（不谎报）",
             "files=%s" % field(out, "files"))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    verdict = "ok" if not PROBLEMS else "fail"
    print("UNPACK-ONLY %s (checks=%d failed=%d)" % (verdict, CHECKS, len(PROBLEMS)))
    return 0 if not PROBLEMS else 1


if __name__ == "__main__":
    sys.exit(main())
