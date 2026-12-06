#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""`--bench`：三条真实 I/O 路径的计时（口径见 docs/构建与发版.md）。

在**测试侧**计时：直接跑既有 CLI 动作，不需要给引擎加 API；数字与命令都打印，便于复核。
样本缺失退 2（按外部前提处理）。
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
MANIFEST = HERE / "golden" / "manifest.json"
CORPUS = HERE / "golden" / "text_decode.json"
# 性能锁使用的真机整镜像（14,147,584 B，14,861 条目，解出 102,074,692 B）。
# 该样本不在 manifest 中，找不到时记 SKIP；可用 XRKIT_BENCH_UNPACK_IMAGE 替换。
NS_OGSR = samples.find_alias("mod.ogsm_root")

# 门禁只设置防数量级回归的宽松上界。
# unpack_ms 测量 200 条 --only 解包；上界 60000 ms 仅用于拦截量级回归。
LIMITS = {"dump_ms": 60000, "extract_mbps": 1.0, "text_decode_ms": 20000,
          "unpack_ms": 60000,
          # 整镜像 --unpack-tree 使用宽松上界，仅拦截重复遍历或逐条重开镜像等量级事故。
          # 默认档与读回档的差异由 main.cpp 的行为型锁断言，不由耗时判定。
          "unpack_full_ms": 600000,
          # 同一镜像开 `--verify-readback`：同样只守数量级（它本来就该 ≥ 默认档）。
          "unpack_readback_ms": 600000}


def pick_unpack_image() -> Path | None:
    """整镜像解包的性能锁用哪枚镜像。

    口径（按顺序找，找不到就 SKIP）：
      ① `XRKIT_BENCH_UNPACK_IMAGE`（环境变量，便于换样本）；
      ② manifest 中每个样本目录下的 gamedata.sq_base_configs
      ③ 已知真机目录 `NS_OGSR` 下的同名文件；
      ④ 默认基准镜像同目录下的同名文件。
    找不到 ⇒ None（本条记 SKIP，不影响其它指标）。
    """
    env = os.environ.get("XRKIT_BENCH_UNPACK_IMAGE")
    if env:
        p = Path(env)
        return p if p.exists() else None
    name = "gamedata.sq_base_configs"
    dirs: list[Path] = [NS_OGSR]
    if MANIFEST.exists():
        try:
            data = json.loads(MANIFEST.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            data = {}
        items = data if isinstance(data, list) else (data.get("entries") or data.get("items") or [])
        for item in items:
            p = Path(item.get("path", ""))
            if str(p):
                dirs.append(p.parent)
    base = pick_image()
    if base is not None:
        dirs.append(base.parent)
    seen: set[Path] = set()
    for d in dirs:
        cand = d / name
        if cand in seen:
            continue
        seen.add(cand)
        if cand.exists():
            return cand
    return None


def unpack_once(image: Path, outdir: Path, extra: list[str] | None = None) -> tuple[int, int, float, str]:
    """跑一整趟 `--unpack-tree`（可选 `--verify-readback`）。

    返回 (退出码, 盘上文件数, 毫秒, 收尾行)。`ms` 取 **CLI 自报的 engine 内耗时**（`ms=`）——
    那才是引擎内部的墙钟；外面再套一层子进程启动/输出收集会引入与本改动无关的噪声。
    """
    if outdir.exists():
        shutil.rmtree(outdir)
    outdir.mkdir(parents=True)
    argv = ["--unpack-tree", str(image), str(outdir), *(extra or [])]
    t0 = time.perf_counter()
    rc, out = run(argv)
    wall_ms = (time.perf_counter() - t0) * 1000.0
    files = sum(1 for p in outdir.rglob("*") if p.is_file()) if outdir.exists() else 0
    inner = 0.0
    last = ""
    for line in out.splitlines():
        if line.startswith("UNPACK ok"):
            last = line.strip()
            for tok in line.split():
                if tok.startswith("ms="):
                    try:
                        inner = float(tok[3:])
                    except ValueError:
                        inner = 0.0
    return rc, files, (inner or wall_ms), last


def pick_image() -> Path | None:
    env = os.environ.get("XRKIT_BENCH_IMAGE")
    if env:
        p = Path(env)
        return p if p.exists() else None
    if not MANIFEST.exists():
        return None
    data = json.loads(MANIFEST.read_text(encoding="utf-8"))
    items = data if isinstance(data, list) else (data.get("entries") or data.get("items") or [])
    best: tuple[int, Path] | None = None
    for item in items:
        p = Path(item.get("path", ""))
        # 明文 SquashFS 镜像：manifest 里 id 含 sqz/sqzy（加密的 sq_base 不在这条链路上）
        if p.exists() and ("sqz" in item.get("id", "") or "sqz" in p.name):
            size = p.stat().st_size
            if best is None or size < best[0]:
                best = (size, p)
    return best[1] if best else None


def run(argv: list[str]) -> tuple[int, str]:
    proc = subprocess.run([str(CLI), *argv], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def main() -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass
    if not CLI.exists():
        print("!! 找不到 %s（先跑 python tests/run_ci.py --only build）" % CLI)
        print("BENCH skip reason=cli-missing")
        return 2
    image = pick_image()
    if image is None:
        print("!! 找不到基准镜像（设 XRKIT_BENCH_IMAGE 或准备 tests/golden/manifest.json）")
        print("BENCH skip reason=no-image")
        return 2

    metrics: dict[str, float] = {}
    # 正确性信号与样本缺失必须分开：只有样本缺失算跳过；
    # 产物不符或退出码非零一律判失败。
    correctness: list[str] = []

    t0 = time.perf_counter()
    rc, out = run(["--dump", str(image)])
    ms = (time.perf_counter() - t0) * 1000.0
    entries = sum(1 for line in out.splitlines() if line.startswith(("f\t", "d\t")))
    if rc != 0:
        correctness.append("dump_ms rc=%d" % rc)
        print("BENCH FAIL metric=dump_ms reason=%s（正确性失败，不是 skip）" % out.strip()[:120])
    else:
        metrics["dump_ms"] = ms
        print("BENCH metric=dump_ms value=%.1f entries=%d image=%s"
              % (ms, entries, image.name))

    # 抽 16 个普通文件（取 --dump 的前 16 条文件行）
    rels = [line.split("\t")[1] for line in out.splitlines()
            if line.startswith("f\t")][:16]
    if rels:
        import tempfile
        total = 0
        failed_extracts = 0
        with tempfile.TemporaryDirectory(prefix="xrkit_bench_") as tmp:
            t0 = time.perf_counter()
            for rel in rels:
                dst = Path(tmp) / "out.bin"
                rc, _ = run(["--extract", str(image), rel, str(dst)])
                if rc == 0 and dst.exists():
                    total += dst.stat().st_size
                else:
                    failed_extracts += 1
            sec = max(1e-6, time.perf_counter() - t0)
        mbps = (total / 1048576.0) / sec
        metrics["extract_mbps"] = mbps
        # files 报告成功条数；全部失败说明测到的是失败延迟，属于正确性失败
        print("BENCH metric=extract_mbps value=%.2f files=%d failed=%d bytes=%d"
              % (mbps, len(rels) - failed_extracts, failed_extracts, total))
        if failed_extracts >= len(rels):
            correctness.append("extract_mbps 16 条全失败（测到的是失败延迟）")
            print("BENCH FAIL metric=extract_mbps reason=all-extracts-failed（不是 skip）")
    else:
        print("BENCH skip metric=extract_mbps reason=no-file-entries")

    if CORPUS.exists():
        corpus = json.loads(CORPUS.read_text(encoding="utf-8"))
        # schema 是 {"note":..., "entries":[{"id","path","size","sha256"}...]}（实测，别猜）
        if isinstance(corpus, list):
            raw = [str(x) for x in corpus]
        elif isinstance(corpus, dict):
            entries = corpus.get("entries") or corpus.get("files") or []
            raw = [str(e.get("path", "")) if isinstance(e, dict) else str(e) for e in entries]
        else:
            raw = []
        files = [Path(f) for f in raw if f]
        files = [f for f in files if f.exists()][:20]
        if files:
            import tempfile
            t0 = time.perf_counter()
            ok = 0
            with tempfile.TemporaryDirectory(prefix="xrkit_bench_t_") as tmp:
                for i, src in enumerate(files):
                    rc, _ = run(["--decode-text", str(src), str(Path(tmp) / ("o%d.txt" % i))])
                    ok += 1 if rc == 0 else 0
            ms = (time.perf_counter() - t0) * 1000.0
            metrics["text_decode_ms"] = ms
            print("BENCH metric=text_decode_ms value=%.1f files=%d ok=%d" % (ms, len(files), ok))
            # 全部解码失败时测到的是失败延迟，必须判红
            if ok < len(files):
                correctness.append("text_decode_ms ok=%d/%d" % (ok, len(files)))
                print("BENCH FAIL metric=text_decode_ms reason=ok=%d/%d（不是 skip："
                      "样本都在，解不出来就是缺陷）" % (ok, len(files)))
    if "text_decode_ms" not in metrics:
        print("BENCH skip metric=text_decode_ms reason=no-corpus")

    # --unpack-tree 的缩放锁：抽取固定 N 条走 --only，报告总耗时与单条耗时。
    # 任何逐条重开镜像的回归都会按数量级抬高单条耗时。
    unpack_n = 200
    if rels:
        import tempfile
        sel = rels[:unpack_n]
        with tempfile.TemporaryDirectory(prefix="xrkit_bench_u_") as tmp:
            listfile = Path(tmp) / "only.txt"
            listfile.write_text("\n".join(sel), encoding="utf-8")
            outdir = Path(tmp) / "out"
            t0 = time.perf_counter()
            rc_u, out_u = run(["--unpack-tree", str(image), str(outdir),
                               "--only", str(listfile)])
            ms_u = (time.perf_counter() - t0) * 1000.0
            got = sum(1 for _ in outdir.rglob("*") if _.is_file()) if outdir.exists() else 0
        if rc_u != 0 or got != len(sel):
            # 解出文件数不符属于正确性失败，不能记为跳过
            correctness.append("unpack_ms rc=%d files=%d/%d" % (rc_u, got, len(sel)))
            print("BENCH FAIL metric=unpack_ms reason=rc%d files=%d/%d（正确性失败，不是 skip）%s"
                  % (rc_u, got, len(sel), out_u.strip()[:100]))
        else:
            metrics["unpack_ms"] = ms_u
            print("BENCH metric=unpack_ms value=%.1f files=%d per_file_ms=%.3f image=%s"
                  % (ms_u, len(sel), ms_u / max(1, len(sel)), image.name))
    else:
        print("BENCH skip metric=unpack_ms reason=no-file-entries")

    # 整镜像 --unpack-tree 性能锁：默认档连跑三次，报告耗时与离散度；
    # 再以 --verify-readback 跑一次对照，两者产物必须逐字节一致。
    unpack_image = pick_unpack_image()
    if unpack_image is None:
        print("BENCH skip metric=unpack_full_ms reason=no-unpack-image"
              "（设 XRKIT_BENCH_UNPACK_IMAGE，或让基准镜像同目录里有 gamedata.sq_base_configs）")
        print("BENCH skip metric=unpack_readback_ms reason=no-unpack-image")
    else:
        import hashlib
        import statistics
        import tempfile

        def tree_digest(root: Path) -> str:
            h = hashlib.sha256()
            for p in sorted(root.rglob("*")):
                if not p.is_file():
                    continue
                h.update(p.relative_to(root).as_posix().encode("utf-8"))
                h.update(b"\0")
                data = p.read_bytes()
                h.update(str(len(data)).encode("ascii"))
                h.update(b"\0")
                h.update(data)
            return h.hexdigest()

        with tempfile.TemporaryDirectory(prefix="xrkit_bench_full_") as tmp:
            workdir = Path(tmp)
            shots: list[float] = []
            digests: list[str] = []
            files_seen: list[int] = []
            for i in range(3):
                rc, files, ms, last = unpack_once(unpack_image, workdir / ("run%d" % i))
                if rc != 0:
                    # 整镜像退出码非零属于正确性失败
                    correctness.append("unpack_full_ms run=%d rc=%d" % (i + 1, rc))
                    print("BENCH FAIL metric=unpack_full_ms reason=rc%d run=%d（正确性失败，"
                          "不是 skip）%s" % (rc, i + 1, last[:120]))
                    shots = []
                    break
                shots.append(ms)
                files_seen.append(files)
                digests.append(tree_digest(workdir / ("run%d" % i)))
            if shots:
                med = statistics.median(shots)
                spread = (max(shots) - min(shots)) / med * 100.0 if med else 0.0
                metrics["unpack_full_ms"] = med
                print("BENCH metric=unpack_full_ms value=%.1f runs=%s files=%s median=%.1f "
                      "spread=%.1f%% image=%s"
                      % (med, ",".join("%.1f" % v for v in shots),
                         "/".join(str(f) for f in files_seen), med, spread, unpack_image.name))
                if len(set(digests)) != 1:
                    print("BENCH ✗ 同一镜像连跑 3 次产物不逐字节一致（性能锁的前提不成立）")
                    metrics["unpack_full_ms"] = 1e9   # 直接判红（这条比"快慢"重要）
                else:
                    print("     产物逐字节一致（3 次连跑同一 sha256 前缀 %s）" % digests[0][:16])

                # 对照：--verify-readback 的产物必须与默认档一致
                rc_v, files_v, ms_v, last_v = unpack_once(
                    unpack_image, workdir / "readback", ["--verify-readback"])
                if rc_v != 0:
                    # 对照组无法运行同样属于正确性失败
                    correctness.append("unpack_readback_ms rc=%d" % rc_v)
                    print("BENCH FAIL metric=unpack_readback_ms reason=rc%d（正确性失败，"
                          "不是 skip）%s" % (rc_v, last_v[:120]))
                else:
                    dig_v = tree_digest(workdir / "readback")
                    metrics["unpack_readback_ms"] = ms_v
                    print("BENCH metric=unpack_readback_ms value=%.1f files=%d (对照：默认档 %.1f ms)"
                          % (ms_v, files_v, med))
                    if dig_v != digests[0]:
                        print("BENCH ✗ `--verify-readback` 的产物与默认档不一致"
                              "（读回开关改变了落盘内容 —— 这是硬缺陷）")
                        metrics["unpack_readback_ms"] = 1e9
                    else:
                        print("     产物与默认档逐字节一致（sha256 前缀 %s）" % dig_v[:16])


    failures = 0
    for name, limit in LIMITS.items():
        if name not in metrics:
            continue
        value = metrics[name]
        bad = value > limit if name != "extract_mbps" else value < limit
        print("  %s %s=%s（门禁上界 %s）" % ("✗" if bad else "ok", name, round(value, 2), limit))
        failures += 1 if bad else 0

    print("")
    if correctness:
        print("BENCH FAIL metrics=%d failed=%d correctness=%d"
              % (len(metrics), failures, len(correctness)))
        for item in correctness:
            print("  正确性失败：%s" % item)
        return 1
    print("BENCH %s metrics=%d failed=%d" % ("FAIL" if failures else "PASS", len(metrics), failures))
    return 1 if failures else (0 if metrics else 2)


if __name__ == "__main__":
    sys.exit(main())
