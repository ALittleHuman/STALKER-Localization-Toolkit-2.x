# -*- coding: utf-8 -*-
"""P-739、P-745 与 P-770 的一行级回归锁。

覆盖版本闸门空壳、越界索引与回退路径自循环。
P-739 与 P-745 同时执行语法编译检查。
判据为源码锚点加语法编译，不驱动运行期 UI 行为。
"""
import py_compile
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROBLEMS = []


def ok(msg):
    print("  \u2713 " + msg)


def fail(msg):
    print("  \u2717 " + msg)
    PROBLEMS.append(msg)


def main() -> int:
    print("== 一行级缺陷红锁：P-739 / P-745 / P-770 ==")
    video = (ROOT / "plugins" / "video_page.py").read_text(encoding="utf-8", errors="replace")
    fontpack = (ROOT / "plugins" / "fontpack_page.py").read_text(encoding="utf-8", errors="replace")
    build = (ROOT / "tools" / "cli" / "build_cmd.cpp").read_text(encoding="utf-8", errors="replace")

    # 输入链必须连通，未知版本必须 fail-closed；
    # 直接探测主版本，探测代码位于 return 之后会得到 major=-1 并判红。
    cli = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
    # 找一个**真的带 ffmpeg** 的目录：优先最新打包产物，其次仓库 bin/
    probe_dir = None
    dist = ROOT / "dist" / "2.0.0"
    for cand in sorted(dist.glob("BETA/*/bin/ffmpeg.exe"), reverse=True) if dist.is_dir() else []:
        probe_dir = cand.parent.parent
        break
    if probe_dir is None and (ROOT / "bin" / "ffmpeg.exe").is_file():
        probe_dir = ROOT
    if not cli.is_file() or probe_dir is None:
        fail("P-739：缺 xrkit_cli.exe 或带 ffmpeg 的目录，无法做行为判据")
    else:
        proc = subprocess.run([str(cli), "--video-ffmpeg-probe", str(probe_dir)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        text = proc.stdout.decode("utf-8", errors="replace")
        major = -2
        for token in text.split():
            if token.startswith("version_major="):
                try:
                    major = int(token.split("=", 1)[1])
                except ValueError:
                    pass
        if proc.returncode == 0 and major > 0:
            ok("P-739 行为：真 ffmpeg 的 version_major=%d（探测不是死代码）" % major)
        else:
            fail("P-739 行为：探测拿不到版本（major=%d，rc=%d）——死代码或找不到 ffmpeg"
                 % (major, proc.returncode))

    if "if not engine.video_version_rejected(" not in video and "video_version_rejected(version_text)" in video:
        ok("P-739：版本闸门不再是空壳（rejected 决定是否继续）")
    else:
        fail("P-739：版本闸门仍是 `if not rejected(...): pass`")
    if "len(SIZES) + 1" not in fontpack:
        ok("P-745：suffix_value 不再用 len(SIZES)+1 判自定义")
    else:
        fail("P-745：`len(SIZES) + 1` 还在（自定义永远走错分支）")
    # 只许"阶段失败 ⇒ 归档"的 goto；回退失败那条必须消失。
    # 注意：注释里会提到 `goto fail_archive`（说明历史），所以只认**代码行**。
    import re as _re
    rollback_region = build[build.find("回退失败") : build.find("回退失败") + 600]
    code_goto = _re.search(r"(?m)^\s*goto fail_archive;", rollback_region)
    if code_goto is None:
        ok("P-770：回退失败后不再 goto（自循环消除；注释里的历史说明不算）")
    else:
        fail("P-770：回退失败后仍有 goto fail_archive")

    # OGM 只认 Theora，断言不得回退到 mpeg4 或 libxvid
    src = (ROOT / "src" / "engine" / "video" / "transcode.cpp").read_text(
        encoding="utf-8", errors="replace")
    pick_start = src.find("std::string pick_video_encoder(")
    pick_end = src.find("\n}", pick_start)
    pick_body = src[pick_start:pick_end] if pick_start >= 0 else ""
    # 只看**代码行**（注释里写"libxvid / mpeg4"是在解释历史，不算回退）
    code_lines = [ln for ln in pick_body.splitlines() if not ln.strip().startswith("//")]
    code_body = "\n".join(code_lines)
    if 'contains(available, "libtheora")' in code_body and "libxvid" not in code_body and \
            "mpeg4" not in code_body:
        ok("P-782 纯函数锁：pick_video_encoder 只认 libtheora（无 libxvid/mpeg4 回退）")
    else:
        fail("P-782 纯函数锁：pick_video_encoder 仍可能回退到 libxvid/mpeg4")

    # 插件页必须有 ffprobe 降级，且解析通过门面完成
    vp = (ROOT / "plugins" / "video_page.py").read_text(encoding="utf-8", errors="replace")
    if "video_parse_ffmpeg_i" in vp and "ffmpeg -i 也拿不到参数" in vp:
        ok("P-798 插件页：有 ffmpeg -i 降级且解析走 video_parse_ffmpeg_i")
    else:
        fail("P-798 插件页：缺降级分支或没有走门面解析")
    if "-hide_banner" in vp and '"-nostdin"' in vp:
        ok("P-798 插件页：降级探测用 -hide_banner -nostdin（与产品页同形）")
    else:
        fail("P-798 插件页：降级探测参数不对")

    for rel in ("plugins/video_page.py", "plugins/fontpack_page.py"):
        try:
            py_compile.compile(str(ROOT / rel), doraise=True)
            ok("%s 语法编译通过" % rel)
        except Exception as exc:  # noqa: BLE001
            fail("%s 编译失败：%r" % (rel, exc))

    if PROBLEMS:
        print("PLUGIN-ONELINERS: FAIL（%d 处）" % len(PROBLEMS))
        return 1
    print("PLUGIN-ONELINERS: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
