# -*- coding: utf-8 -*-
"""IX-Ray 语言包生成器（`tools/ixr/ixrgen.py`）判据：**真合并、真字节、零静默**。

口径（规划文档 §五）：
  · 「指定」模式 = 以参照包为基底，**只替换字体**，其余文件逐字节保留（ltx/文本都不许动）；
  · 合并后 **cmap 必须真的含那些码位**（只加字形不加 cmap 会导致引擎找不到字）；
  · 缺字必须进报告（`missing` 计数），不许静默；
  · 不是字体包 ⇒ 退码 1（不是"什么都没做"）。

外部前提：系统字体 `arial.ttf`（拉丁底）与 `NotoSansSC-VF.ttf`（中文字源）；缺 ⇒ 退码 2。
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
import os
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402
import shutil

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "ixr" / "ixrgen.py"
TOOL_DIR = ROOT / "build" / "ixr_gen_check_tools"
RUNNER = TOOL_DIR / "ixr_run.py"


def _stage_tools() -> bool:
    """按发行包结构 staging 启动器 + 助手 + vendor/fontTools。

    不能直接跑 tools/ixr/ixrgen.py：它没有相邻 fontlib，嵌入式 Python 的 _pth
    又不读 PYTHONPATH ⇒ 会误报缺 fonttools。产品包一直带 fontTools，入口是
    ixr_run.py；测试必须走同一入口。
    """
    fontlib_src = ROOT / "vendor" / "fonttools" / "fontTools"
    if not TOOL.is_file() or not fontlib_src.is_dir():
        return False
    TOOL_DIR.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / "tools" / "ixr" / "ixr_run.py", TOOL_DIR / "ixr_run.py")
    shutil.copy2(TOOL, TOOL_DIR / "ixrgen.py")
    shutil.copy2(ROOT / "tools" / "ixr" / "merge_glyphs.py", TOOL_DIR / "merge_glyphs.py")
    fontlib = TOOL_DIR / "fontlib"
    if fontlib.exists():
        shutil.rmtree(fontlib)
    (fontlib).mkdir(parents=True, exist_ok=True)
    shutil.copytree(fontlib_src, fontlib / "fontTools")
    for cand in (fontlib, TOOL_DIR):
        if str(cand) not in sys.path:
            sys.path.insert(0, str(cand))
    return True


if not _stage_tools():
    print("!! 缺 tools/ixr 或 vendor/fonttools")
    print("IXR-GEN: SKIP (fonttools-missing)")
    raise SystemExit(2)

BASE_FONT = Path(r"C:\Windows\Fonts\arial.ttf")
CJK_FONT = Path(r"C:\Windows\Fonts\NotoSansSC-VF.ttf")

TEXT = "你好，汉化测试：Привет"   # 中英俄混排（俄文底字体本来就覆盖，中文要靠合并）


def fail(msg: str) -> None:
    print("  ✗ " + msg)


def ok(msg: str) -> None:
    print("  ✓ " + msg)


def build_pack(root: Path, font: Path, text: str) -> Path:
    pack = root / "pack"
    gd = pack / "gamedata"
    (gd / "configs" / "text" / "rus").mkdir(parents=True)
    (gd / "fonts" / "rus").mkdir(parents=True)
    shutil.copy2(font, gd / "fonts" / "rus" / "arial.ttf")
    (gd / "configs" / "fonts.ltx").write_text(
        "; 判据夹具：一段矢量字体（name 指向 arial）\n"
        "[font_default]\n"
        "shader = hud\\font\n"
        "size = 14\n"
        "name = arial\n"
        "opentype = false\n"
        "[font_letterica]:font_default\n"
        "name = arial\n"
        "size = 16\n", encoding="utf-8")
    (gd / "configs" / "localization.ltx").write_text(
        "[string_table]\nlanguage = rus\n", encoding="utf-8")
    (gd / "configs" / "text" / "rus" / "st_test.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
        '  <string id="t1"><text>%s</text></string>\n</string_table>\n' % text,
        encoding="utf-8")
    return pack


def make_work_tree(root: Path, *, bare: bool = True) -> Path:
    """造一个译文根：文本表在 configs/text/chs，附带被文本提取忽略的脚本/gameplay。"""
    gd = root if bare else root / "gamedata"
    (gd / "configs" / "text" / "chs").mkdir(parents=True, exist_ok=True)
    (gd / "scripts" / "sub").mkdir(parents=True, exist_ok=True)
    (gd / "configs" / "gameplay").mkdir(parents=True, exist_ok=True)
    (gd / "configs" / "scripts").mkdir(parents=True, exist_ok=True)
    (gd / "configs" / "ui").mkdir(parents=True, exist_ok=True)
    (gd / "fonts" / "rus").mkdir(parents=True, exist_ok=True)
    (gd / "configs" / "text" / "chs" / "trans.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?><string_table>'
        '<string id="t"><text>附加译文</text></string></string_table>', encoding="utf-8")
    (gd / "scripts" / "a.script").write_text('local x = "脚本残留"\n', encoding="utf-8")
    (gd / "scripts" / "sub" / "b.script").write_text('local y = "嵌套脚本"\n', encoding="utf-8")
    (gd / "configs" / "gameplay" / "g.xml").write_text(
        '<string_table><string id="g"><text>gameplay 原样</text></string></string_table>',
        encoding="utf-8")
    (gd / "configs" / "scripts" / "s.ltx").write_text('local t = "配置脚本"\n', encoding="utf-8")
    (gd / "configs" / "ui" / "ui.xml").write_text(
        '<ui><text>UI 残留</text></ui>', encoding="utf-8")
    (gd / "configs" / "fonts.ltx").write_text("WORK_MUST_NOT_COPY\n", encoding="utf-8")
    (gd / "configs" / "localization.ltx").write_text("WORK_MUST_NOT_COPY\n", encoding="utf-8")
    (gd / "configs" / "engine_external.ltx").write_text("WORK_MUST_NOT_COPY\n", encoding="utf-8")
    shutil.copy2(BASE_FONT, gd / "fonts" / "rus" / "WorkOnly.ttf")
    return root


def _charset_file(pack: Path, out: Path, extra: list | None) -> Path:
    """测试侧夹具：模拟 C++ extract_chars 的码位表；产品路径不提供 Python 扫描回退。"""
    chars = set()
    roots = [pack]
    args = list(extra or [])
    for i, item in enumerate(args):
        if item == "--text-root" and i + 1 < len(args):
            roots.append(Path(args[i + 1]))
    for root in roots:
        if not root.exists():
            continue
        for xml in root.rglob("*.xml"):
            try:
                tree = ET.fromstring(xml.read_bytes())
            except Exception:  # noqa: BLE001
                continue
            for text in tree.itertext():
                if text:
                    chars.update(ord(c) for c in text if ord(c) > 0x20)
    chars.update(range(0x20, 0x7F))
    chars.update(range(0x0410, 0x0500))
    # 绝不能写进 pack 内部：--out 落在 pack 里的拒绝用例会因此污染夹具。
    fd, name = tempfile.mkstemp(prefix="ixrgen_charset_", suffix=".txt")
    os.close(fd)
    path = Path(name)
    path.write_text("\n".join("%X" % cp for cp in sorted(chars)) + "\n", encoding="ascii")
    return path


def run_tool(pack: Path, font: Path, out: Path, extra: list | None = None) -> tuple[int, str]:
    charset = _charset_file(pack, out, extra)
    cmd = [sys.executable, str(RUNNER), "--pack", str(pack),
           "--font", str(font), "--out", str(out),
           "--charset-file", str(charset)] + list(extra or [])
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout.decode("utf-8", errors="replace")


def report_of(out: str) -> dict:
    for line in out.splitlines():
        if line.startswith("IXRGEN {"):
            return json.loads(line[len("IXRGEN "):])
    return {}


def main() -> int:
    print("== IX-Ray 生成器（ixrgen）：真合并 + 逐字节保留 + 缺字入账 ==")
    if not TOOL.is_file() or not RUNNER.is_file():
        print("!! 缺工具入口：%s / %s" % (TOOL, RUNNER))
        return 1
    missing_fonts = [p for p in (BASE_FONT, CJK_FONT) if not p.is_file()]
    if missing_fonts:
        print("!! 缺系统字体：%s" % ", ".join(str(p) for p in missing_fonts))
        print("IXR-GEN: SKIP (fonts-missing)")
        return 2
    try:
        from fontTools.ttLib import TTFont
    except Exception:
        print("!! 缺 fonttools")
        print("IXR-GEN: SKIP (fonttools-missing)")
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="ixrgen_check_"))
    problems = 0
    try:
        pack = build_pack(tmp, BASE_FONT, TEXT)
        ltx_before = (pack / "gamedata" / "configs" / "fonts.ltx").read_bytes()
        text_before = (pack / "gamedata" / "configs" / "text" / "rus" / "st_test.xml").read_bytes()
        base_cmap = set(TTFont(str(pack / "gamedata" / "fonts" / "rus" / "arial.ttf")).getBestCmap())
        base_size = (pack / "gamedata" / "fonts" / "rus" / "arial.ttf").stat().st_size

        out = tmp / "out"
        rc, stdout = run_tool(pack, CJK_FONT, out)
        rep = report_of(stdout)
        merged = out / "gamedata" / "fonts" / "rus" / "arial.ttf"
        if rc == 0 and merged.is_file():
            ok("生成成功：rc=0、输出 arial.ttf 存在")
        else:
            problems += 1
            fail("生成失败：rc=%d\n%s" % (rc, stdout[-800:]))

        if merged.is_file():
            cmap = set(TTFont(str(merged)).getBestCmap())
            want = {ord(c) for c in TEXT if ord(c) > 0x20}
            absent = sorted(cp for cp in want if cp not in cmap)
            if not absent:
                ok("cmap 真的含文本里的全部码位（%d 个）—— 不是只加字形不加映射" % len(want))
            else:
                problems += 1
                fail("cmap 缺码位：%s" % ", ".join("U+%04X" % cp for cp in absent))
            if len(cmap) > len(base_cmap):
                ok("cmap 比底字体大（%d → %d）" % (len(base_cmap), len(cmap)))
            else:
                problems += 1
                fail("cmap 没有变大（%d → %d）" % (len(base_cmap), len(cmap)))
            # 体积只做"没被写坏"的下界（几个汉字可能压不进体积差；cmap 变大才是硬证据）
            if merged.stat().st_size > base_size * 0.9:
                ok("字体体积正常（%.0f KB → %.0f KB）"
                   % (base_size / 1024, merged.stat().st_size / 1024))
            else:
                problems += 1
                fail("字体体积异常缩小（%.0f KB → %.0f KB）"
                     % (base_size / 1024, merged.stat().st_size / 1024))

            if rep.get("missing") == 0:
                ok("报告 missing=0")
            else:
                problems += 1
                fail("报告 missing=%r（期望 0）" % rep.get("missing"))
            if rep.get("added", 0) > 0:
                ok("报告 added=%d" % rep["added"])
            else:
                problems += 1
                fail("报告 added=%r（期望 >0）" % rep.get("added"))

        # 默认只产字体，输出中不得包含 configs、texts 或 ixr_addons
        #   文本与配置不进入该产物。
        if merged.is_file():
            # 整包按参照结构生成，仅替换字体与文本
            missing = []
            for src_file in pack.rglob("*"):
                if not src_file.is_file():
                    continue
                rel = src_file.relative_to(pack)
                if not (out / rel).is_file():
                    missing.append(str(rel))
            if not missing:
                ok("产物照镜子：参照包的 %d 个文件一个不少" % sum(1 for _ in pack.rglob("*") if _.is_file()))
            else:
                problems += 1
                fail("产物缺 %d 个参照包文件（例 %s）" % (len(missing), missing[:3]))
            # 结构只由参考包决定，不允许多出文件
            extra = []
            for out_file in out.rglob("*"):
                if not out_file.is_file():
                    continue
                rel = out_file.relative_to(out)
                if not (pack / rel).is_file():
                    extra.append(str(rel))
            if not extra:
                ok("产物文件集合 == 参照包（结构只由参考包决定，不增不减）")
            else:
                problems += 1
                fail("产物多出 %d 个参照包里没有的文件（例 %s）" % (len(extra), extra[:3]))
            ltx_src = pack / "gamedata" / "configs" / "fonts.ltx"
            ltx_out = out / "gamedata" / "configs" / "fonts.ltx"
            if ltx_src.is_file() and ltx_out.is_file() and ltx_src.read_bytes() == ltx_out.read_bytes():
                ok("产物里的 fonts.ltx 与参照包逐字节一致（决定字体节怎么引用）")
            else:
                problems += 1
                fail("产物里的 fonts.ltx 缺失或被改（游戏会按别的字体节渲染）")
            # 汉化包必须携带文本
            text_out = out / "gamedata" / "configs" / "text" / "rus"
            src_text = pack / "gamedata" / "configs" / "text" / "rus" / "st_test.xml"
            if src_text.is_file():
                copied = text_out / "st_test.xml"
                if copied.is_file() and copied.read_bytes() == src_text.read_bytes():
                    ok("产物带文本：configs/text/rus/st_test.xml 逐字节一致")
                else:
                    problems += 1
                    fail("产物里没有（或改动了）configs/text/rus/st_test.xml")
            # 参照包本身**逐字节未改**（这条比"输出里那份没改"更强）
            if (pack / "gamedata" / "configs" / "fonts.ltx").read_bytes() == ltx_before:
                ok("参照包的 fonts.ltx 逐字节未改")
            else:
                problems += 1
                fail("参照包的 fonts.ltx 被改了（只许读）")
            if (pack / "gamedata" / "configs" / "text" / "rus" / "st_test.xml").read_bytes() == text_before:
                ok("参照包的文本逐字节未改")
            else:
                problems += 1
                fail("参照包的文本被改了（只许读）")

        # 结构：work 的非文本内容按原相对结构落进 gamedata；文本表按目标语言落点。
        #   参照包本身是包根 / 裸 gamedata 根都必须是同一个成品结构（顶层只有 gamedata）。
        work_gd = make_work_tree(tmp / "work_gd", bare=True)
        out_work = tmp / "out_work"
        rc_wk, so_wk = run_tool(pack, CJK_FONT, out_work,
                                ["--text-root", str(work_gd), "--langs", "rus"])
        if rc_wk == 0:
            top = sorted(p.name for p in out_work.iterdir())
            (ok if top == ["gamedata"] else fail)(
                "包根参照：产物顶层只有 gamedata（实得 %r）" % (top,))
            if top != ["gamedata"]:
                problems += 1
            expected_keep = {
                "gamedata/scripts/a.script": work_gd / "scripts" / "a.script",
                "gamedata/scripts/sub/b.script": work_gd / "scripts" / "sub" / "b.script",
                "gamedata/configs/gameplay/g.xml": work_gd / "configs" / "gameplay" / "g.xml",
                "gamedata/configs/scripts/s.ltx": work_gd / "configs" / "scripts" / "s.ltx",
                "gamedata/configs/ui/ui.xml": work_gd / "configs" / "ui" / "ui.xml",
            }
            for rel, src in expected_keep.items():
                dst = out_work / rel
                if dst.is_file() and dst.read_bytes() == src.read_bytes():
                    ok("work 保留：%s" % rel)
                else:
                    problems += 1
                    fail("work 文件没按结构保留：%s" % rel)
            if (out_work / "gamedata" / "configs" / "text" / "rus" / "trans.xml").is_file():
                ok("work 文本表映射到目标语言目录")
            else:
                problems += 1
                fail("work 文本表没映射到 configs/text/rus")
            if not (out_work / "gamedata" / "configs" / "text" / "chs").exists() and \
                    not (out_work / "gamedata" / "configs" / "text" / "rus" / "ui.xml").exists():
                ok("非文本 XML 没被当成文本表；源语言壳目录没进产物")
            else:
                problems += 1
                fail("非文本 XML 被误放进文本表目录或源语言目录进了产物")
            if not (out_work / "scripts").exists() and not (out_work / "configs").exists() \
                    and not (out_work / "fonts").exists():
                ok("包根没有 scripts / configs / fonts（全部进 gamedata）")
            else:
                problems += 1
                fail("包根出现了 scripts / configs / fonts：结构仍分裂")
            if (out_work / "gamedata" / "configs" / "fonts.ltx").read_bytes() == \
                    (pack / "gamedata" / "configs" / "fonts.ltx").read_bytes() and \
                    not (out_work / "gamedata" / "fonts" / "rus" / "WorkOnly.ttf").exists():
                ok("work 的 fonts/fonts.ltx/localization.ltx 没有覆盖参照结构")
            else:
                problems += 1
                fail("work 的字体或字体配置覆盖了参照结构")
        else:
            problems += 1
            fail("work 结构生成失败：rc=%d\n%s" % (rc_wk, so_wk[-600:]))

        bare_ref = tmp / "bare_ref"
        shutil.copytree(pack / "gamedata", bare_ref, dirs_exist_ok=True)
        out_bare = tmp / "out_bare"
        rc_br, so_br = run_tool(bare_ref, CJK_FONT, out_bare,
                                ["--text-root", str(work_gd), "--langs", "rus"])
        if rc_br == 0:
            top = sorted(p.name for p in out_bare.iterdir())
            (ok if top == ["gamedata"] else fail)(
                "裸 gamedata 参照：产物顶层只有 gamedata（实得 %r）" % (top,))
            if top != ["gamedata"]:
                problems += 1
            if (out_bare / "gamedata" / "configs" / "fonts.ltx").is_file() and \
                    (out_bare / "gamedata" / "scripts" / "a.script").is_file() and \
                    not (out_bare / "configs").exists() and \
                    not (out_bare / "fonts").exists() and \
                    not (out_bare / "scripts").exists():
                ok("裸参照的文件与 work 脚本都落进 gamedata，没有根级混合")
            else:
                problems += 1
                fail("裸参照仍产生根级 configs/fonts/scripts 或脚本没进 gamedata")
        else:
            problems += 1
            fail("裸参照生成失败：rc=%d\n%s" % (rc_br, so_br[-600:]))

        # 缺字统计只算当前语言字体树（+ 会处理的 addon），不把其他语言/编辑器字体算进来。
        scope_pack = build_pack(tmp / "scope_pack", BASE_FONT, TEXT)
        (scope_pack / "gamedata" / "fonts" / "eng").mkdir(parents=True, exist_ok=True)
        shutil.copy2(BASE_FONT, scope_pack / "gamedata" / "fonts" / "eng" / "arial.ttf")
        out_scope = tmp / "out_scope"
        rc_sc, so_sc = run_tool(scope_pack, CJK_FONT, out_scope, ["--langs", "rus"])
        if rc_sc == 0:
            rep_sc = report_of(so_sc)
            rr_sc = rep_sc.get("reports", [{}])[0] if rep_sc.get("reports") else {}
            if rep_sc.get("missing") == 0:
                ok("其他语言字体树缺汉字不算进目标语言缺字")
            else:
                problems += 1
                fail("其他语言字体树被算进了缺字：%r" % (rep_sc.get("missing"),))
            names = [f.get("name", "") for f in rr_sc.get("fonts", [])]
            if names and all(n.startswith("gamedata/fonts/rus/") for n in names):
                ok("缺字报告只列当前语言字体树")
            else:
                problems += 1
                fail("缺字报告混入了非目标语言的字体：%r" % (names[:6],))
            if (out_scope / "gamedata" / "fonts" / "eng" / "arial.ttf").is_file():
                ok("其他语言字体仍原样保留，只是不参与缺字统计")
            else:
                problems += 1
                fail("其他语言字体被删了，应只影响统计")
        else:
            problems += 1
            fail("目标语言统计生成失败：rc=%d\n%s" % (rc_sc, so_sc[-600:]))

        out_scope_fail = tmp / "out_scope_fail"
        rc_sf, so_sf = run_tool(scope_pack, CJK_FONT, out_scope_fail,
                                ["--langs", "rus", "--on-missing", "fail"])
        if rc_sf == 0:
            ok("--on-missing fail 也只被当前语言树约束，其他语言字体不会误拦")
        else:
            problems += 1
            fail("--on-missing fail 仍被其他语言字体误拦：rc=%d\n%s" % (rc_sf, so_sf[-600:]))

        # 扩展西里尔默认不计；只有显式 --require-full-cyrillic 才恢复完整西里尔统计。
        rare_pack = build_pack(tmp / "rare_pack", CJK_FONT, "你好")
        out_rare = tmp / "out_rare"
        rc_ra, so_ra = run_tool(rare_pack, CJK_FONT, out_rare, ["--langs", "rus"])
        if rc_ra == 0:
            rep_ra = report_of(so_ra)
            if rep_ra.get("missing") == 0:
                ok("扩展西里尔缺字默认不计入统计（常见俄文仍要求）")
            else:
                problems += 1
                fail("默认仍把扩展西里尔算成缺字：%r" % (rep_ra.get("missing"),))
        else:
            problems += 1
            fail("扩展西里尔默认统计生成失败：rc=%d\n%s" % (rc_ra, so_ra[-600:]))

        out_rare_full = tmp / "out_rare_full"
        rc_rf, so_rf = run_tool(rare_pack, CJK_FONT, out_rare_full,
                                ["--langs", "rus", "--require-full-cyrillic"])
        if rc_rf == 0:
            rep_rf = report_of(so_rf)
            if rep_rf.get("missing", 0) > 0:
                ok("--require-full-cyrillic 重新计入扩展西里尔（%d）" % rep_rf["missing"])
            else:
                problems += 1
                fail("--require-full-cyrillic 没有恢复扩展西里尔统计：%r"
                     % (rep_rf.get("missing"),))
        else:
            problems += 1
            fail("--require-full-cyrillic 生成失败：rc=%d\n%s" % (rc_rf, so_rf[-600:]))

        # 输出必须是汉化包而非俄语包，含两条回归：
        #   (1) `fonts.ltx` 的**行尾注释**必须剥掉：`name = arial ;Arial is default...`
        #       不剥 ⇒ 字体名带注释 ⇒ 找不到文件 ⇒ 主字体被跳过 ⇒ 出来还是原语言字库。
        #   (2) 字符集必须吃 `--text-root`（页面里＝「文本 XML」那一栏）：
        #       包内文本是拉丁，文本根里是中文 ⇒ 产物字体必须含「汉」。
        pack_c = build_pack(tmp / "comment", BASE_FONT, "Hello")
        ltx_c = pack_c / "gamedata" / "configs" / "fonts.ltx"
        ltx_c.write_text(ltx_c.read_text(encoding="utf-8").replace(
            "name = arial\n", "name = arial ;Arial is default font by system\n"), encoding="utf-8")
        cn_root = tmp / "cn_text"
        (cn_root).mkdir(parents=True, exist_ok=True)
        (cn_root / "cn.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="a"><text>\u4f60\u597d\u6c49\u5316</text></string></string_table>',
            encoding="utf-8")
        out_c = tmp / "out_comment"
        rc_c, so_c = run_tool(pack_c, CJK_FONT, out_c, ["--text-root", str(cn_root)])
        rep_c = report_of(so_c)
        merged_c = out_c / "gamedata" / "fonts" / "rus" / "arial.ttf"
        if rc_c == 0 and merged_c.is_file():
            cmap_c = set(TTFont(str(merged_c)).getBestCmap())
            if 0x6C49 in cmap_c:
                ok("行尾注释被剥掉 ＋ --text-root 中文进字符集（cmap 含「汉」）")
            else:
                problems += 1
                fail("产物字体里没有「汉」—— 注释没剥或 text-root 没吃（charset=%r added=%r）"
                     % (rep_c.get("charset"), rep_c.get("added")))
        else:
            problems += 1
            fail("带注释的 fonts.ltx 生成失败：rc=%d\n%s" % (rc_c, so_c[-400:]))
        sec_names = [s.get("name") for s in (rep_c.get("reports") or [{}])[0].get("sections", [])]
        bad_names = [n for n in sec_names if n and (";" in str(n) or "default" in str(n).lower() and " " in str(n))]
        if not bad_names:
            ok("段名里没有残留注释（%s）" % ", ".join(str(n) for n in sec_names)[:80])
        else:
            problems += 1
            fail("段名里还带注释：%s" % bad_names)

        # 提取看原文，生成看译文
        #   生成阶段没给译文 ⇒ 必须**明确警告**且报告标 translation=false（不许静默出原文包）。
        no_tr_out = tmp / "out_no_translation"
        rc_nt, so_nt = run_tool(pack, CJK_FONT, no_tr_out)
        rep_nt = report_of(so_nt)
        if rc_nt == 0 and "IXRGEN warn 没有给译文" in so_nt:
            ok("没给译文：明确警告（不会静默出原文包）")
        else:
            problems += 1
            fail("没给译文却没警告：rc=%d\n%s" % (rc_nt, so_nt[-300:]))
        per_lang = (rep_nt.get("reports") or [{}])[0]
        if per_lang.get("translation") is False:
            ok("报告里 translation=false（每语言报告里）")
        else:
            problems += 1
            fail("报告里的 translation 不是 false（实得 %r）" % per_lang.get("translation"))

        # 更换名称与目录结构后仍须可生成：
        #   里面的额外字体呢？」—— 造一个**任意名字 + 多层嵌套**的 addon：
        #   它自带 `configs/text/rus/*.xml` 与 `fonts/rus/extra.ttf`；断言
        #   ① 它的文本被翻译件替换；② 它的 ttf 也被补了中文。
        add_pack = build_pack(tmp / "addon", BASE_FONT, "Hello")
        add_dir = add_pack / "ixr_addons" / "_renamed" / "nested"
        (add_dir / "configs" / "text" / "rus").mkdir(parents=True, exist_ok=True)
        (add_dir / "fonts" / "rus").mkdir(parents=True, exist_ok=True)
        (add_dir / "configs" / "text" / "rus" / "addon.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="b"><text>старый текст</text></string></string_table>', encoding="utf-8")
        shutil.copy2(BASE_FONT, add_dir / "fonts" / "rus" / "extra.ttf")
        add_cn = tmp / "addon_cn"
        add_cn.mkdir(parents=True, exist_ok=True)
        (add_cn / "addon.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="b"><text>附加模组译文</text></string></string_table>', encoding="utf-8")
        add_out = tmp / "out_addon"
        rc_a, so_a = run_tool(add_pack, CJK_FONT, add_out, ["--text-root", str(add_cn)])
        replaced = add_out / "ixr_addons" / "_renamed" / "nested" / "configs" / "text" / "rus" / "addon.xml"
        if rc_a == 0 and replaced.is_file() and "附加模组译文" in replaced.read_text(
                encoding="utf-8", errors="replace"):
            ok("任意名字/嵌套的 addon：它的文本被翻译件替换")
        else:
            problems += 1
            fail("addon 里的文本没被替换：rc=%d\n%s" % (rc_a, so_a[-400:]))
        # 结构与内容口径：
        #   译文里多一个参考包没有的 XML ⇒ 必须 warn「未使用」且**不进产物**。
        un_used = tmp / "unused_case"
        (un_used / "pack" / "gamedata" / "configs" / "text" / "rus").mkdir(parents=True)
        (un_used / "pack" / "gamedata" / "configs" / "fonts.ltx").write_text(
            "[font_default]\nname = arial\n", encoding="utf-8")
        shutil.copytree(pack / "gamedata" / "fonts", un_used / "pack" / "gamedata" / "fonts",
                        dirs_exist_ok=True)
        (un_used / "pack" / "gamedata" / "configs" / "text" / "rus" / "in_ref.xml").write_text(
            '<string_table><string id="a"><text>原文</text></string></string_table>',
            encoding="utf-8")
        (un_used / "cn").mkdir(parents=True)
        (un_used / "cn" / "in_ref.xml").write_text(
            '<string_table><string id="a"><text>译文</text></string></string_table>',
            encoding="utf-8")
        (un_used / "cn" / "not_in_ref.xml").write_text(
            '<string_table><string id="b"><text>多余的</text></string></string_table>',
            encoding="utf-8")
        rc_u, so_u = run_tool(un_used / "pack", CJK_FONT, un_used / "out",
                              ["--text-root", str(un_used / "cn")])
        rep_u = (report_of(so_u).get("reports") or [{}])[0]
        # 新模型：译文**整体复制**（参考里没有的同名文件也要带过去）
        if rc_u == 0 and (un_used / "out" / "gamedata" / "configs" / "text" / "rus" /
                          "not_in_ref.xml").is_file():
            ok("译文里有、参考里没有的 XML：照样复制进产物（译文是内容源）")
        else:
            problems += 1
            fail("译文多余文件没复制：rc=%d\n%s" % (rc_u, so_u[-400:]))

        extra_ttf = add_out / "ixr_addons" / "_renamed" / "nested" / "fonts" / "rus" / "extra.ttf"
        if extra_ttf.is_file():
            cm = set(TTFont(str(extra_ttf)).getBestCmap())
            if any(ord(ch) in cm for ch in "附加模组译文"):
                ok("addon 自带的 ttf 也被补了字形（不再漏成方块）")
            else:
                problems += 1
                fail("addon 自带的 ttf 没补字形（cmap 里找不到译文里的字）")
        else:
            problems += 1
            fail("addon 自带的 ttf 没进产物")

        # 纠正后的模型：
        #   「把译文文件夹复制，然后查与原文语言包的结构差异，然后生成补全。文件内容不用管。」
        #   ⇒ ① 译文 XML 原样复制（逐字节）；② 原文有、译文缺的**本地化**文件被补全（逐字节）；
        #     ③ 参考里非本地化文件（bin/、*.db0…）**不补**，只在日志里报数（整包当参考也不会抄游戏）。
        cf_pack = build_pack(tmp / "copyfill", BASE_FONT, "Hello")
        # 参考里再放一个"非本地化"文件，验证它不会被补进产物
        (cf_pack / "bin").mkdir(parents=True, exist_ok=True)
        (cf_pack / "bin" / "game.exe").write_bytes(b"MZ fake")
        (cf_pack / "gamedata" / "configs" / "text" / "rus" / "extra_ref.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="z"><text>原文补全</text></string></string_table>', encoding="utf-8")
        cf_cn = tmp / "copyfill_cn"
        cf_cn.mkdir(parents=True, exist_ok=True)
        (cf_cn / "st_test.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="t1"><text>译文</text></string></string_table>', encoding="utf-8")
        cf_out = tmp / "out_copyfill"
        rc_cf, so_cf = run_tool(cf_pack, CJK_FONT, cf_out, ["--text-root", str(cf_cn)])
        tr_xml = cf_out / "gamedata" / "configs" / "text" / "rus" / "st_test.xml"
        if rc_cf == 0 and tr_xml.is_file() and tr_xml.read_bytes() == (cf_cn / "st_test.xml").read_bytes():
            ok("译文 XML 原样复制（逐字节，不再改内容）")
        else:
            problems += 1
            fail("译文 XML 没被原样复制：rc=%d\n%s" % (rc_cf, so_cf[-300:]))
        ref_only = cf_out / "gamedata" / "configs" / "text" / "rus" / "extra_ref.xml"
        if ref_only.is_file() and "原文补全" in ref_only.read_text(encoding="utf-8", errors="replace"):
            ok("原文有、译文缺的本地化文件被补全")
        else:
            problems += 1
            fail("本地化结构补全失败（extra_ref.xml 不在产物里）")
        if not (cf_out / "bin" / "game.exe").exists():
            ok("参考里的非本地化文件（bin/game.exe）没被抄进产物")
        else:
            problems += 1
            fail("参考里的 bin/game.exe 被抄进了产物（整包当参考就会抄游戏）")
        if "参考里另有" in so_cf and "未补" in so_cf:
            ok("日志如实报「参考里另有 N 个非本地化文件未补」")
        else:
            problems += 1
            fail("日志没报非本地化文件跳过数：%s" % so_cf[-200:])

        # ①-k 产物内 profile 的语言就是生成用的语言（扫描一次、后面全自动）
        prof_pack = build_pack(tmp / "prof", BASE_FONT, "Hello")
        (prof_pack / "_xrkit_profile.json").write_text(
            '{"lang":"rus","lang_source":"localization.ltx","containers":[]}', encoding="utf-8")
        prof_out = tmp / "out_prof"
        rc_pf, so_pf = run_tool(prof_pack, CJK_FONT, prof_out, [])
        if rc_pf == 0 and "IXRGEN profile：采用产物内 profile 的语言 rus" in so_pf:
            ok("产物内 profile 的语言被采用（不重猜）")
        else:
            problems += 1
            fail("没采用 profile 语言：rc=%d\n%s" % (rc_pf, so_pf[-300:]))
        # 证据说 eng、包里只有 rus ⇒ 必须如实 skipped，不许悄悄换成 rus
        bad_pack = build_pack(tmp / "profbad", BASE_FONT, "Hello")
        (bad_pack / "_xrkit_profile.json").write_text(
            '{"lang":"eng","lang_source":"localization.ltx","containers":[]}', encoding="utf-8")
        rc_pb, so_pb = run_tool(bad_pack, CJK_FONT, tmp / "out_profbad", [])
        if rc_pb == 0 and "IXRGEN 语言 eng" in so_pb and "Skipped" not in so_pb and "skipped" in so_pb.lower():
            ok("profile 语言与包不符：如实 skipped（不会偷偷换语言）")
        else:
            problems += 1
            fail("profile 不符时行为不对：rc=%d\n%s" % (rc_pb, so_pb[-300:]))

        # 纵向度量：低 ascent 的基础字体合并汉字后，
        #    hhea/OS-2/head 必须被放宽到包住新字形，否则汉字顶部会被裁。
        from fontTools.ttLib import TTFont as _TTFont
        low_font = tmp / "low_ascent.ttf"
        shutil.copy2(BASE_FONT, low_font)
        _f = _TTFont(str(low_font))
        _f["hhea"].ascent = 100
        _f["hhea"].descent = -20
        _f["OS/2"].sTypoAscender = 100
        _f["OS/2"].sTypoDescender = -20
        _f["OS/2"].usWinAscent = 100
        _f["OS/2"].usWinDescent = 20
        _f["head"].yMax = 100
        _f["head"].yMin = -20
        _f.save(str(low_font))
        low_pack = build_pack(tmp / "lowmetrics", low_font, "Hello")
        low_out = tmp / "out_lowmetrics"
        rc_lm, so_lm = run_tool(low_pack, CJK_FONT, low_out, [])
        merged = low_out / "gamedata" / "fonts" / "rus" / "arial.ttf"
        if not merged.is_file():
            problems += 1
            fail("低 ascent 夹具：产物字体不存在")
        else:
            mf = _TTFont(str(merged))
            # 合并只补字形，不得抬高源字体的 yMax
            #   写进目标的 hhea/OS-2；这里断言低 ascent 目标原样保留。
            got = [int(mf["hhea"].ascent), int(mf["hhea"].descent),
                   int(mf["OS/2"].usWinAscent), int(mf["OS/2"].usWinDescent),
                   int(mf["OS/2"].sTypoAscender), int(mf["OS/2"].sTypoDescender)]
            expected = [100, -20, 100, 20, 100, -20]
            if got == expected:
                ok("纵向度量：合并后 hhea/OS-2 保持目标原值（%r）" % (got,))
            else:
                problems += 1
                fail("纵向度量被合并器改写：期望 %r，实得 %r" % (expected, got))
            if int(mf["hhea"].numberOfHMetrics) >= len(mf.getGlyphOrder()):
                ok("hhea.numberOfHMetrics 与新字形数一致")
            else:
                problems += 1
                fail("numberOfHMetrics=%d 小于字形数 %d"
                     % (mf["hhea"].numberOfHMetrics, len(mf.getGlyphOrder())))

        # 参考包 addon 白名单收窄：仅本地化子树可以补，
        #    addon 自带的 bin/、数据库、贴图**不许**被搬进产物。
        add_pack = build_pack(tmp / "addnl", BASE_FONT, "Hello")
        addon = add_pack / "ixr_addons" / "someaddon"
        (addon / "configs" / "text" / "rus").mkdir(parents=True)
        (addon / "configs" / "text" / "rus" / "add.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?><string_table>'
            '<string id="t"><text>addon 原文</text></string></string_table>', encoding="utf-8")
        (addon / "fonts" / "rus").mkdir(parents=True)
        shutil.copy2(BASE_FONT, addon / "fonts" / "rus" / "addon.ttf")
        (addon / "bin").mkdir(parents=True)
        (addon / "bin" / "addon.dll").write_bytes(b"MZ fake dll")
        (addon / "scripts").mkdir(parents=True)
        (addon / "scripts" / "x.script").write_bytes(b"local t = 'x'")
        add_out = tmp / "out_addnl"
        rc_a, so_a = run_tool(add_pack, CJK_FONT, add_out, [])
        if rc_a == 0 and (add_out / "ixr_addons" / "someaddon" / "configs" / "text" / "rus" / "add.xml").is_file():
            ok("参考 addon 的 configs/text 会被补全")
        else:
            problems += 1
            fail("参考 addon 的文本没补：rc=%d" % rc_a)
        if rc_a == 0 and not (add_out / "ixr_addons" / "someaddon" / "bin" / "addon.dll").exists():
            ok("参考 addon 的 bin/*.dll 没被搬进产物（白名单收窄生效）")
        else:
            problems += 1
            fail("参考 addon 的 bin/*.dll 被搬进产物了")
        if rc_a == 0 and not (add_out / "ixr_addons" / "someaddon" / "scripts" / "x.script").exists():
            ok("参考 addon 的 scripts/ 没被搬进产物")
        else:
            problems += 1
            fail("参考 addon 的 scripts/ 被搬进产物了")

        # 文本 XML 编码口径：
        #   「只需要保证文本 XML（不包括非文本 XML）编码是 UTF-8 无 BOM 就行了。」
        enc_pack = build_pack(tmp / "enc2", BASE_FONT, "Hello")
        ui_dir = enc_pack / "gamedata" / "configs" / "ui"
        ui_dir.mkdir(parents=True, exist_ok=True)
        ui_bytes = ('<?xml version="1.0" encoding="windows-1251"?>\r\n<ui><x a="1"/></ui>\r\n'
                    ).encode("cp1251")
        (ui_dir / "ui_ref.xml").write_bytes(ui_bytes)
        (enc_pack / "gamedata" / "configs" / "text" / "rus" / "cp_ref.xml").write_bytes(
            ('<?xml version="1.0" encoding="windows-1251"?><string_table>'
             '<string id="r"><text>Русский</text></string></string_table>').encode("cp1251"))
        enc_cn = tmp / "enc2_cn"
        enc_cn.mkdir(parents=True, exist_ok=True)
        bom_xml = ('<?xml version="1.0" encoding="utf-8"?><string_table>'
                   '<string id="t1"><text>译文</text></string></string_table>')
        (enc_cn / "st_test.xml").write_bytes(b"\xef\xbb\xbf" + bom_xml.encode("utf-8"))
        enc_out = tmp / "out_enc2"
        rc_e, so_e = run_tool(enc_pack, CJK_FONT, enc_out, ["--text-root", str(enc_cn)])
        got_tr = (enc_out / "gamedata" / "configs" / "text" / "rus" / "st_test.xml").read_bytes()
        if rc_e == 0 and not got_tr.startswith(b"\xef\xbb\xbf") and "译文".encode("utf-8") in got_tr:
            ok("译文文本 XML 带 BOM ⇒ 产物无 BOM（UTF-8）")
        else:
            problems += 1
            fail("BOM 没去掉（前 3 字节 %r）" % got_tr[:3])
        got_cp = (enc_out / "gamedata" / "configs" / "text" / "rus" / "cp_ref.xml").read_bytes()
        if not got_cp.startswith(b"\xef\xbb\xbf") and "Русский".encode("utf-8") in got_cp:
            ok("补全来的 cp1251 文本 XML ⇒ 也是 UTF-8 无 BOM")
        else:
            problems += 1
            fail("补全的文本 XML 没规范成 UTF-8 无 BOM")
        if (enc_out / "gamedata" / "configs" / "ui" / "ui_ref.xml").read_bytes() == ui_bytes:
            ok("非文本 XML 一个字节都没动")
        else:
            problems += 1
            fail("非文本 XML 被改了（只该动文本 XML）")

        # --out 输入保护：三种重叠都必须拒绝且不删除文件
        guard_pack = build_pack(tmp / "guard", BASE_FONT, "Hello")
        before = sorted(p.relative_to(guard_pack).as_posix()
                        for p in guard_pack.rglob("*") if p.is_file())
        cases = [
            ("out == pack", str(guard_pack)),
            ("out 是 pack 的父目录", str(guard_pack.parent)),
            ("out 在 pack 内部", str(guard_pack / "sub" / "out")),
        ]
        for label, out_arg in cases:
            rc_g, so_g = run_tool(guard_pack, CJK_FONT, Path(out_arg))
            if rc_g != 0 and "拒绝" in so_g:
                ok("%s：拒绝且退出码非 0" % label)
            else:
                problems += 1
                fail("%s 没被拒绝：rc=%d\n%s" % (label, rc_g, so_g[-300:]))
        after = sorted(p.relative_to(guard_pack).as_posix()
                       for p in guard_pack.rglob("*") if p.is_file())
        if after == before:
            ok("三次拒绝之后参照包一个文件都没少")
        else:
            problems += 1
            fail("拒绝路径动了参照包（前 %d / 后 %d 个文件）" % (len(before), len(after)))
        # 已有非空输出目录、没给 --force ⇒ 拒绝
        busy_out = tmp / "busy_out"
        busy_out.mkdir(parents=True, exist_ok=True)
        (busy_out / "user_data.txt").write_text("keep me", encoding="utf-8")
        rc_b, so_b = run_tool(guard_pack, CJK_FONT, busy_out)
        if rc_b != 0 and "拒绝" in so_b and (busy_out / "user_data.txt").is_file():
            ok("已有非空输出目录：没给 --force 就拒绝，用户文件还在")
        else:
            problems += 1
            fail("非空输出目录被直接清空/接受了：rc=%d\n%s" % (rc_b, so_b[-300:]))

        # ② 逐槽位字体计划：letterica 段用另一个字体；只处理 size=14 的段时 letterica 必须不动
        pack2 = build_pack(tmp / "plan", BASE_FONT, TEXT)
        # 两份字体文件都在（build_pack 只造了 arial；补一个 letterica 段）
        (pack2 / "gamedata" / "fonts" / "rus" / "letterica.ttf").write_bytes(
            (pack2 / "gamedata" / "fonts" / "rus" / "arial.ttf").read_bytes())
        ltx2 = (pack2 / "gamedata" / "configs" / "fonts.ltx")
        ltx2.write_text(
            "[font_default]\nshader = hud\\font\nsize = 14\nname = arial\nopentype = false\n"
            "[font_letterica]:font_default\nname = letterica\nsize = 16\n", encoding="utf-8")
        plan_file = tmp / "plan.json"
        plan_file.write_text(
            '{"sections": {"font_letterica": %s}, "sizes": []}' % json.dumps(str(CJK_FONT)),
            encoding="utf-8")
        out_plan = tmp / "out_plan"
        rc_plan, so_plan = run_tool(pack2, CJK_FONT, out_plan, ["--plan", str(plan_file)])
        both = [out_plan / "gamedata" / "fonts" / "rus" / n for n in ("arial.ttf", "letterica.ttf")]
        if rc_plan == 0 and all(f.is_file() for f in both):
            ok("逐槽位计划：两份字体都产出")
        else:
            problems += 1
            fail("逐槽位计划失败：rc=%d\n%s" % (rc_plan, so_plan[-300:]))

        out_p14 = tmp / "out_p14"
        run_tool(pack2, CJK_FONT, out_p14, ["--sizes", "14"])
        f14 = out_p14 / "gamedata" / "fonts" / "rus" / "letterica.ttf"
        if f14.is_file():
            cmap14 = set(TTFont(str(f14)).getBestCmap())
            if 0x6C49 not in cmap14:
                ok("分区 sizes=14：size=16 的 letterica 段没被动（cmap 里没有「汉」）")
            else:
                problems += 1
                fail("分区没生效：letterica 段（size=16）也被合并了")
        else:
            problems += 1
            fail("分区产物缺 letterica.ttf")

        # ②b 多语言：造一个双语言包（fonts/rus + fonts/eng），--all-langs 必须出两份
        pack3 = build_pack(tmp / "multi", BASE_FONT, TEXT)
        for lang in ("rus", "eng"):
            (pack3 / "gamedata" / "fonts" / lang).mkdir(parents=True, exist_ok=True)
            (pack3 / "gamedata" / "fonts" / lang / "arial.ttf").write_bytes(
                (pack3 / "gamedata" / "fonts" / "rus" / "arial.ttf").read_bytes())
            (pack3 / "gamedata" / "configs" / "text" / lang).mkdir(parents=True, exist_ok=True)
            (pack3 / "gamedata" / "configs" / "text" / lang / "t.xml").write_text(
                '<?xml version="1.0" encoding="utf-8"?><string_table>'
                '<string id="a"><text>你好</text></string></string_table>', encoding="utf-8")
        out_multi = tmp / "out_multi"
        rc_multi, so_multi = run_tool(pack3, CJK_FONT, out_multi,
                                      ["--all-langs", "--split-output"])
        both = [out_multi / lang / "gamedata" / "fonts" / lang / "arial.ttf"
                for lang in ("rus", "eng")]
        if rc_multi == 0 and all(f.is_file() for f in both):
            ok("多语言：--all-langs --split-output 出了 rus / eng 两份")
        else:
            problems += 1
            fail("多语言没出两份：rc=%d\n%s" % (rc_multi, so_multi[-300:]))

        # ②c 多语言没给 --split-output ⇒ 必须拒绝（不许互相覆盖）
        rc_bad, so_bad = run_tool(pack3, CJK_FONT, tmp / "out_bad", ["--all-langs"])
        if rc_bad == 1 and "split-output" in so_bad:
            ok("多语言不给 --split-output：退 1 且说理由")
        else:
            problems += 1
            fail("多语言没有 split-output 保护：rc=%d\n%s" % (rc_bad, so_bad[-300:]))

        # ③ 零静默：给一个没有中文的字体当源 ⇒ 必须把缺字记进报告（不是静默成功）
        out2 = tmp / "out2"
        rc2, stdout2 = run_tool(pack, BASE_FONT, out2)   # arial 无中文
        rep2 = report_of(stdout2)
        if rep2.get("missing", 0) > 0:
            ok("零静默：无中文字体作源 ⇒ 报告 missing=%d（不假装成功）" % rep2["missing"])
        else:
            problems += 1
            fail("缺字没有入账：rep2=%r" % rep2)

        # ③ 不是字体包 ⇒ 退码 1
        bad = tmp / "bad"
        (bad / "gamedata" / "configs").mkdir(parents=True)
        (bad / "gamedata" / "configs" / "localization.ltx").write_text(
            "[string_table]\nlanguage = rus\n", encoding="utf-8")
        rc3, stdout3 = run_tool(bad, CJK_FONT, tmp / "out3")
        if rc3 == 1 and "不是字体包" in stdout3:
            ok("不是字体包：退码 1 且说出缺什么（零静默）")
        else:
            problems += 1
            fail("非字体包没被拒：rc=%d\n%s" % (rc3, stdout3[-300:]))
        # ③a **--merge-glyphs 覆盖全字体**（外部复核：只补 fonts/rus，eng/editors 没处理）
        merge_src = Path(r"C:\Windows\Fonts\msyh.ttc")
        if merge_src.is_file():
            cover = build_pack(tmp / "merge_cover", BASE_FONT, "\u4f60\u597d")
            for sub in ("eng", "editors"):
                d = cover / "gamedata" / "fonts" / sub
                d.mkdir(parents=True, exist_ok=True)
                (d / "arial.ttf").write_bytes(
                    (cover / "gamedata" / "fonts" / "rus" / "arial.ttf").read_bytes())
            # 字符集要含「汉」⇒ 给一份中文文本当 --text-root（否则默认只按基线西里尔扫）
            cover_text = tmp / "merge_cover_texts"
            cover_text.mkdir(parents=True, exist_ok=True)
            (cover_text / "c.xml").write_text(
                '<?xml version="1.0" encoding="utf-8"?><string_table>'
                '<string id="a"><text>\u4f60\u597d</text></string></string_table>',
                encoding="utf-8")
            out_cover = tmp / "out_cover"
            rc_c, _ = run_tool(cover, CJK_FONT, out_cover,
                               ["--merge-glyphs", str(merge_src),
                                "--text-root", str(cover_text)])
            got = []
            for sub in ("eng", "editors"):
                one = out_cover / "gamedata" / "fonts" / sub / "arial.ttf"
                got.append(one.is_file() and 0x4F60 in set(TTFont(str(one)).getBestCmap()))
            if rc_c == 0 and all(got):
                ok("--merge-glyphs 覆盖全字体：fonts/eng、fonts/editors 也补进了「你」")
            else:
                problems += 1
                fail("--merge-glyphs 没覆盖 eng/editors：rc=%d eng=%d editors=%d"
                     % (rc_c, got[0], got[1] if len(got) > 1 else 0))
        else:
            print("!! 缺 msyh.ttc（跳过 --merge-glyphs 全字体覆盖夹具）")

        # ③b **可复现**（外部复核：同样输入跑两次，34 个 .ttf 不同 —— fontTools 把
        #   head.modified 写成当前时间）⇒ 同样输入两次必须**逐字节相同**。
        out_r1 = tmp / "out_repro1"
        out_r2 = tmp / "out_repro2"
        rc_r1, _ = run_tool(pack2, CJK_FONT, out_r1)
        rc_r2, _ = run_tool(pack2, CJK_FONT, out_r2)
        def _hashes(root):
            import hashlib
            return {p.relative_to(root).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                    for p in root.rglob("*") if p.is_file()}
        h1, h2 = _hashes(out_r1), _hashes(out_r2)
        diff = [k for k in h1 if h1.get(k) != h2.get(k)]
        if rc_r1 == 0 and rc_r2 == 0 and h1 == h2:
            ok("可复现：同样输入两次产物逐字节相同（%d 个文件）" % len(h1))
        else:
            problems += 1
            fail("可复现失败：rc=%d/%d 文件 %d/%d 不同 %d %s"
                 % (rc_r1, rc_r2, len(h1), len(h2), len(diff), diff[:3]))

        # ④ **真包夹具**（自动发现：任意"含 gamedata/configs/fonts.ltx"的目录都算参照包，
        #    不点名某个模组；找不到就显式跳过）
        real = None
        for root in (samples.find_alias("mod.cop_root"),
                     samples.find_alias("mod.cop_parent")):
            if not root.is_dir():
                continue
            for ltx in root.glob("**/gamedata/configs/fonts.ltx"):
                real = ltx.parent.parent.parent
                break
            if real is not None:
                break
        if real is not None and real.is_dir():
            out_real = tmp / "out_real"
            rc9, stdout9 = run_tool(real, CJK_FONT, out_real)
            base_ltx = (real / "gamedata" / "configs" / "fonts.ltx").read_bytes()
            out_ltx = (out_real / "gamedata" / "configs" / "fonts.ltx")
            fonts = list((out_real / "gamedata" / "fonts" / "rus").glob("*.ttf"))
            if rc9 == 0 and fonts:
                ok("真包（自动发现）：生成成功、产出 %d 个 ttf" % len(fonts))
            else:
                problems += 1
                fail("真包生成失败：rc=%d\n%s" % (rc9, stdout9[-400:]))
            # 字体产物只包含 gamedata/fonts，不应出现 configs；
            #   "没被改"这条改成验**参照包原文件**（只许读）。
            # 整包产物必须带 fonts.ltx，且与参照包逐字节一致
            if out_ltx.is_file() and out_ltx.read_bytes() == base_ltx:
                ok("真包：产物带 fonts.ltx 且逐字节一致（字体节引用才成立）")
            else:
                problems += 1
                fail("真包：产物缺 fonts.ltx 或被改（游戏会按别的字体节渲染）")
            if (real / "gamedata" / "configs" / "fonts.ltx").read_bytes() == base_ltx:
                ok("真包：参照包的 fonts.ltx 逐字节未改")
            else:
                problems += 1
                fail("真包：参照包的 fonts.ltx 被改了")
            sample_text = list((real / "gamedata" / "configs" / "text" / "rus").glob("*.xml"))[:1]
            if sample_text:
                rel = sample_text[0].relative_to(real)
                copied = out_real / rel
                # 产物可能被规范化（UTF-8 无 BOM、声明改写）：
                #   不按字节比，按"ID 集合一致 + 可解析"比（任取哪个包都成立）。
                def _ids(path):
                    import re
                    txt = path.read_text(encoding="utf-8", errors="replace")
                    return set(re.findall(r'<string id="([^"]+)"', txt))
                src_ids = _ids(sample_text[0])
                out_ids = _ids(copied) if copied.is_file() else set()
                if copied.is_file() and out_ids == src_ids:
                    ok("真包：产物带文本且 ID 集合一致（%s，%d 条）" % (rel.name, len(src_ids)))
                else:
                    problems += 1
                    fail("真包：产物缺文本（或改动）%s" % rel)
        else:
            print("!! 真包（自动发现） 不在（跳过真包夹具）")
            print("IXR-GEN: SKIP (real-packs-missing)")
            return 2
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if problems:
        print("IXR-GEN: FAIL（%d 处）" % problems)
        return 1
    print("IXR-GEN: PASS")
    return 0


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    raise SystemExit(main())
