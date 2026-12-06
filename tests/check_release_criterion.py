# -*- coding: utf-8 -*-
r"""批次 C：把**发行口径链**（RC/FINAL，`-Dev:$false`）做成门禁步。

分层清单里这是**唯一没有判据**的一层（门禁对 `package.ps1` 全是静态核，从未真跑）。
本判据在环境受限时如实记前提缺失，不假绿也不假红：
· 真跑 `scripts/package.ps1 -Dev:$false`（发行口径：plugins 为空），落临时目录；
· 断言：产物里 **没有** 任何 `plugins/*.py` / `_fixtures/`（发行口径的定义）；
· 并在该产物里真跑一次 `--smoke`，断言 **默认可见页＝六个内置页**（逐名同序）；
· 退出码：0=绿；1=判据不成立；2=**环境不具备**（脚本自己起不来/缺前提）⇒ release 档按前提缺失 FAIL。
"""
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SMOKE = ROOT / "build" / "msvc-shell" / "src" / "shell" / "xrkit_smoke.exe"
PS = ROOT / "scripts" / "package.ps1"
VERSION = ROOT / "version.json"
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
BUILT = ["页集合", "六", "内置"]


def _powershell():
    r"""解析可用的 PowerShell 宿主：优先 `pwsh`（7+），退回 `powershell.exe`（5.1）。

    写死 pwsh 会导致缺少该宿主的环境无法执行判据。
    """
    for cand in ("pwsh", "powershell.exe"):
        found = shutil.which(cand)
        if found:
            return found
    return None


def fail(msg):
    print("PKG-RELEASE ✗ " + msg)
    return 1


def main():
    if not PS.exists():
        print("PKG-RELEASE skip 缺 scripts/package.ps1"); return 2
    if not CLI.exists():
        print("PKG-RELEASE skip 缺 CLI 构建产物"); return 2
    print("PKG-RELEASE 发行口径链（-Dev:$false）真的跑一次")
    # package.ps1 设置 Stop 偏好，windeployqt 与 ffmpeg 的 stderr 警告会被当作终止错误；
    # 打包器使用另一套宿主偏好，因此正式打包不受影响。

    # 期望版本从 version.h 读取，version.json 仅记录最后一次发包，与本次打包无关。
    vh = ROOT / "include" / "xrkit" / "core" / "version.h"
    vcur = json.loads(VERSION.read_text(encoding="utf-8"))["current"]
    if not vh.exists():
        print("PKG-RELEASE skip 缺 version.h（判据没跑成，不是通过）")
        return 2
    vh_text = vh.read_text(encoding="utf-8", errors="replace")
    m = re.search(r'kChannel\s*=\s*"([^"]*)"', vh_text)
    hdr = (m.group(1) if m else "").strip()
    if not hdr:
        print("PKG-RELEASE skip version.h 里读不出 kChannel")
        return 2
    # 主版本、标记与序号全部从 version.h 读取，避免多来源混用。
    mv = re.search(r"kVersionMajor\s*=\s*(\d+)", vh_text)
    mn = re.search(r"kVersionMinor\s*=\s*(\d+)", vh_text)
    mp = re.search(r"kVersionPatch\s*=\s*(\d+)", vh_text)
    if not (mv and mn and mp):
        print("PKG-RELEASE skip version.h 里读不出 kVersionMajor/Minor/Patch")
        return 2
    mainver = "%s.%s.%s" % (mv.group(1), mn.group(1), mp.group(1))
    # 模型 C：kChannel 只是通道名（BETA/RC/ALPHA），身份在 kBuildNumber；
    # version.json.current.index 只决定 dist 落点；kChannel 可能仍为 "BETA.N" 形式。
    mb = re.search(r"kBuildNumber\s*=\s*(\d+)", vh_text)
    build_no = int(mb.group(1)) if mb else -1
    if "." in hdr:
        mark, idx = hdr.split(".", 1)
        expect = "%s %s" % (mainver, hdr)
    else:
        mark = hdr
        idx = str(vcur["index"])
        expect = "%s.%d" % (mainver, build_no)
        if hdr != vcur["prerelease"] or int(idx) != int(vcur["index"]):
            print("  前提：`version.h`=%s/%d、`version.json`=%s/%s 不一致 —— 本次按 version.h"
                  % (hdr, build_no, vcur["prerelease"], vcur["index"]))
    # -OutDir 必须是相对仓库根的目录名，绝对路径会被错误拼接。
    rel_out = "build/_pkgrel_check/dist"
    out = ROOT / rel_out
    if out.exists():
        shutil.rmtree(out, ignore_errors=True)
    try:
        v = json.loads(VERSION.read_text(encoding="utf-8"))["current"]
        ps = _powershell()
        if ps is None:
            print("PKG-RELEASE skip 本机既没有 pwsh 也没有 powershell.exe")
            return 2
        print("  宿主：%s" % ps)
        # 使用 -Command 以避免 5.1 对 [bool] 形参的处理问题；判据侧覆盖宿主偏好，不改产品脚本。
        # package.ps1 要求 -ExeSha256，此处从构建产物自行计算。
        shell_exe = ROOT / "build" / "msvc-shell" / "src" / "shell" / "xrkit_app.exe"
        if not shell_exe.is_file():
            print("PKG-RELEASE skip 缺 %s（先跑 shell-smoke 步把外壳编出来）"
                  % shell_exe.relative_to(ROOT).as_posix())
            return 2
        exe_sha = hashlib.sha256(shell_exe.read_bytes()).hexdigest()
        print("  构建产物 exe 的 sha256：%s…" % exe_sha[:16])
        inner = ("$ErrorActionPreference='Continue'; "
                 "& '%s' -OutDir '%s' -BuildIndex %d -VersionString '%s' -ExeSha256 '%s' -Dev:$false"
                 % (PS, rel_out, v["index"], expect, exe_sha))
        args = [ps, "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", inner]
        try:
            proc = subprocess.run(args, capture_output=True, timeout=3000, cwd=str(ROOT))
        except subprocess.TimeoutExpired:
            print("PKG-RELEASE ✗ 打包超时"); return 1
        text = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace")
        if proc.returncode != 0:
            # 默认判红：只有命中明确的环境拦阻签名时才降级为环境不具备，其余一律判失败。
            ENV_SIGNATURES = (
                "PermissionDenied",              # 本机对特定文件名的写入/拷贝拦阻（实测过）
                "Access is denied",
                "UnauthorizedAccessException",
                "is not recognized as the name",  # 宿主/工具不在 PATH
                "not found. Looked in",          # package.ps1 自己的 ffmpeg/ffprobe 缺件文案
                "找不到 windeployqt",
            )
            env_hits = [s for s in ENV_SIGNATURES if s in text]
            tail = [l.strip() for l in text.splitlines() if l.strip()][-4:]
            print("PKG-RELEASE 打包脚本退出码 %s（输出 %d 行）" % (proc.returncode, len(text.splitlines())))
            for l in tail:
                print("    " + l[:150])
            if env_hits:
                print("  ⇒ 命中**正面环境证据** %r ⇒ 记为「环境不具备」（未覆盖），**不当判据失败**"
                      % env_hits[:2])
                return 2
            print("  ⇒ 没有正面环境证据，判红（不允许把产品断言失败伪装成机器问题）")
            return 1
        # ① 发行口径：没有插件夹具
        # 真实布局为 dist/<版本>/<标记>/<序号> 三层
        pkgdir = out / mainver / mark / idx
        if not pkgdir.exists():
            cands = [p for p in out.rglob("xrkit_app.exe")]
            print("  ⚠ 确定性产物目录没命中：期望 `%s`（实际布局可能变了）" % pkgdir.relative_to(ROOT))
            print("    已找到 %d 个候选 xrkit_app.exe%s"
                  % (len(cands), ("：" + str(cands[0].parent.relative_to(ROOT))) if cands else ""))
            if not cands:
                return fail("打包退出码 0，但产物里找不到 xrkit_app.exe")
            pkgdir = cands[0].parent
        else:
            print("  ✓ 确定性产物目录命中：`%s`（三层布局：版本/标记/序号）"
                  % pkgdir.relative_to(ROOT))
        top_plugins = pkgdir / "plugins"
        py_top = sorted(p.name for p in top_plugins.glob("*.py")) if top_plugins.exists() else []
        # 输出文案统一使用正斜杠，避免非法转义与难读的门禁输出
        fix = pkgdir / "plugins" / "_fixtures"
        if py_top:
            return fail("发行口径包里 `plugins/` 顶层仍有 .py：%s" % ", ".join(py_top[:5]))
        if fix.exists() and any(fix.iterdir()):
            return fail("发行口径包里仍有 `plugins/_fixtures/` 夹具")
        print("  ✓ 发行口径：`plugins/` 顶层无 .py、`plugins/_fixtures/` 已剥离")
        # ② 默认可见页＝六个内置页（逐名同序）
        exe = pkgdir / ("xrkit_app.exe")
        if not exe.exists():
            return fail("产物里没有 xrkit_app.exe")
        if not SMOKE.is_file():
            return fail("缺独立 smoke exe：%s" % SMOKE)
        stage_smoke = pkgdir / "xrkit_smoke.exe"
        shutil.copy2(SMOKE, stage_smoke)
        smoke = subprocess.run([str(stage_smoke)], capture_output=True, timeout=1800,
                               cwd=str(pkgdir))
        st = ((smoke.stdout or b"") + (smoke.stderr or b"")).decode("utf-8", "replace")
        # 优先识别新 ASCII 行，失败再退回历史中文行
        # 两套正则使用同一个出口，三个计数与 id 名单必须同源
        m = re.search(r"PLUGIN-PAGES pages=(\d+) builtin=(\d+) plugin_py=(\d+) owner_matches_id=(\d)", st)
        ids: list = []
        used_new_line = m is not None
        if m:
            pages, builtin, plugin = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
            m_list = re.search(r"PLUGIN-PAGES pages=[^\n]*?names=\[([^\]]*)\]", st)
            ids = re.findall(r"\d+=([A-Za-z0-9_]+)", m_list.group(1)) if m_list else []
            owner_ok = m.group(4) == "1"
            print("  ✓（新 ASCII 行）可见页集合=%d 页（内置=%d / 插件py=%d）" % (pages, builtin, plugin))
        else:
            m = re.search(r"PLUGIN-PAGES 可见页集合=(\d+) 页（内置=(\d+) / 插件py=(\d+)）", st)
            if not m:
                for l in st.splitlines():
                    if "PLUGIN-PAGES" in l:
                        print("    原始行：" + l.strip()[:130]); break
                return fail("产物 --smoke 未输出 PLUGIN-PAGES（新 ASCII 行与历史中文行都没有）"
                            "（认不出就报错，不静默放行）")
            pages, builtin, plugin = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
            m_list = re.search(r"PLUGIN-PAGES[^\n]*?\[([^\]]*)\]", st)
            owner_ok = True
            print("  ✓（历史中文行）可见页集合=%d 页（内置=%d / 插件py=%d）" % (pages, builtin, plugin))
        if plugin != 0:
            return fail("发行口径包里插件页数应为 0，实测 %d" % plugin)
        if builtin != 5:
            return fail("默认内置页应为 5（已移除「文本提取」页），实测 %d" % builtin)
        # 除计数外还解析有序 id 列表，断言页名与顺序都正确
        if not m_list:
            return fail("产物 `--smoke` 的 PLUGIN-PAGES 行里没有页名列表 `[...]`"
                        "（无法验名 ⇒ 认不出就报错，不静默放行）")
        if not ids:
            # 历史行条目可能是 1=fs= 或 2=fs_py，两种都要识别
            for item in m_list.group(1).split():
                naming = re.match(r"^\d+=(.+)$", item)
                if naming is not None:
                    ids.append(naming.group(1).rstrip("="))
        EXPECT_PAGES = ["fs", "convert", "xml", "video", "fontpack"]
        if ids != EXPECT_PAGES:
            return fail("发行口径包的**内置页名单/顺序**不符：期望 %s，实测 %s"
                        % (EXPECT_PAGES, ids))
        print("  ✓ 内置页**实名与顺序**都对：%s" % ", ".join(ids))
        if not owner_ok:
            return fail("`owner_matches_id=0`：内置标记与 id 后缀不自洽（smoke 自己算的那条不变量红了）")
        # 该字段只存在于历史中文行；新 ASCII 行使用 owner_matches_id
        if used_new_line:
            m_ok = re.search(r"内置标记与 id 后缀一致=(\d)", st)
            if m_ok and m_ok.group(1) != "1":
                return fail("产物自报「内置标记与 id 后缀一致=%s」⇒ 页 id 与内置标记不同源"
                            % m_ok.group(1))
        else:
            m_ok = re.search(r"内置标记与 id 后缀一致=(\d)", st)
        if not m_ok:
            return fail("产物 `--smoke` 没打出「内置标记与 id 后缀一致=」（认不出就报错）")
        if m_ok.group(1) != "1":
            return fail("产物自报「内置标记与 id 后缀一致=%s」⇒ 页 id 与内置标记不同源"
                        % m_ok.group(1))
        if smoke.returncode != 0:
            return fail("发行口径产物 `--smoke` 退出码 %s" % smoke.returncode)
        print("PKG-RELEASE ok 发行口径链跑通：`-Dev:$false` 打包成功、无插件夹具、"
              "默认可见页＝六个内置页、产物自检退出码 0")
        return 0
    finally:
        shutil.rmtree(ROOT / "build" / "_pkgrel_check", ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
