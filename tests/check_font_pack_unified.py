# -*- coding: utf-8 -*-
"""最小统一判据（--font-pack）：段表来源、writer 选择、缺字策略、状态隔离。

覆盖：
  ① `--ref builtin` ⇒ `SEGMENTS source=builtin n=15` + `writer=bitmap` + 出包；
  ② `--ref <参照包>` ⇒ `SEGMENTS source=ref n=36`（段表来自扫描，不是内置模板）；
  ③ 状态隔离：跑完 ref 之后，builtin 产物与之前逐字节相同（共享核心不得串状态）；
  ④ `--on-missing fail`（默认）语料缺字 ⇒ rc≠0；`warn` ⇒ rc=0 且打 `MISSING used=N`。
"""
from __future__ import annotations

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
CJK = Path(r"C:\Windows\Fonts\NotoSansSC-VF.ttf")
DENG = Path(r"C:\Windows\Fonts\Dengb.ttf")
NO_CJK = Path(r"C:\Windows\Fonts\arial.ttf")
LATIN = Path(r"C:\Windows\Fonts\arial.ttf")
def _find_packs():
    """任意"含 gamedata/configs/fonts.ltx 的目录"都算参照包（**不点名某个模组**）。"""
    roots = [samples.find_alias("mod.cop_root")]
    found = []
    for root in roots:
        if not root.is_dir():
            continue
        for ltx in root.glob("*/MODS/*/gamedata/configs/fonts.ltx"):
            found.append(ltx.parent.parent.parent)
        for ltx in root.glob("*/MODS/*/*/gamedata/configs/fonts.ltx"):
            found.append(ltx.parent.parent.parent)
        for ltx in root.glob("MODS/*/gamedata/configs/fonts.ltx"):
            found.append(ltx.parent.parent.parent)
    return found[:1]


PACKS = _find_packs()
PROBLEMS = []


def ok(m):
    print("  \u2713 " + m)


def fail(m):
    print("  \u2717 " + m)
    PROBLEMS.append(m)


def run(*args):
    # 开发树里矢量路径需要显式解释器/启动器（发行包自带，才不需要）
    env = os.environ.copy()
    launcher = ROOT / "tools" / "ixr" / "ixr_run.py"
    if launcher.is_file():
        env.setdefault("XRKIT_IXR_PYTHON", sys.executable)
        env.setdefault("XRKIT_IXR_RUN", str(launcher))
    p = subprocess.run([str(CLI)] + [str(a) for a in args],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def tree_hash(root: Path) -> str:
    h = hashlib.sha256()
    for f in sorted(root.rglob("*")):
        if f.is_file():
            h.update(f.relative_to(root).as_posix().encode())
            h.update(f.read_bytes())
    return h.hexdigest()


def ink_box(dds_path: Path, ini_path: Path, cp: int):
    data = dds_path.read_bytes()
    height, width = struct.unpack_from("<II", data, 12)
    bpp = struct.unpack_from("<I", data, 88)[0] // 8
    coords = {}
    for line in ini_path.read_text(encoding="utf-8-sig").splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        if key.strip().isdigit():
            coords[int(key)] = tuple(int(v) for v in value.split(","))
    x0, y0, x1, y1 = coords[cp]
    px = data[128:]
    bounds = [x1, y1, -1, -1]
    for y in range(y0, y1):
        for x in range(x0, x1):
            if px[(y * width + x) * bpp] == 0:
                continue
            bounds[0] = min(bounds[0], x)
            bounds[1] = min(bounds[1], y)
            bounds[2] = max(bounds[2], x)
            bounds[3] = max(bounds[3], y)
    return (bounds[0] - x0, bounds[1] - y0, bounds[2] - x0 + 1, bounds[3] - y0 + 1)


def main() -> int:
    print("== 最小统一：--font-pack 段表/ writer / 缺字策略 ==")
    if not CLI.is_file():
        print("FONT-PACK-UNIFIED skip 缺 CLI")
        return 2
    if not CJK.is_file():
        print("FONT-PACK-UNIFIED skip 缺系统字体")
        return 2
    with tempfile.TemporaryDirectory(prefix="fpu_") as td:
        td = Path(td)
        xml = td / "xml"
        xml.mkdir()
        # 语料：中文 + 西里尔（位图 writer 需要 CJK 字体；NotoSansSC 有 CJK 无西里尔 ⇒ 基线警告）
        (xml / "a.xml").write_text(
            '<string_table><string id="a"><text>汉化 Привет</text></string></string_table>',
            encoding="utf-8")

        rc1, out1 = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                        "--text-root", xml, "--font", CJK, "--out", td / "b1")
        (ok if "SEGMENTS source=builtin n=15" in out1 else fail)("① builtin 段数 15")
        (ok if rc1 == 0 and "writer=bitmap" in out1 else fail)("① builtin ⇒ 位图 writer 出包")
        ini11 = td / "b1" / "gamedata" / "textures" / "ui" / "ui_font_11.ini"
        widths = {}
        if ini11.is_file():
            for line in ini11.read_text(encoding="utf-8-sig").splitlines():
                if "=" not in line:
                    continue
                key, value = line.split("=", 1)
                if key.strip().isdigit():
                    x1, _, x2, _ = (int(v) for v in value.split(","))
                    widths[int(key)] = x2 - x1
        latin_m, cyr_m = widths.get(ord("M")), widths.get(0x041C)
        (ok if latin_m and cyr_m and latin_m < 17 and cyr_m < 17 else fail)(
            "① 可变字体英文/西里尔宽度取实例 advance，不套静态参照表（M=%s / М=%s）"
            % (latin_m, cyr_m))
        if DENG.is_file():
            rc_d, out_d = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs",
                              "rus", "--text-root", xml, "--font", DENG, "--out", td / "deng")
            deng_ini = td / "deng" / "gamedata" / "textures" / "ui" / "ui_font_11.ini"
            deng_w = {}
            if rc_d == 0 and deng_ini.is_file():
                for line in deng_ini.read_text(encoding="utf-8-sig").splitlines():
                    if "=" not in line:
                        continue
                    key, value = line.split("=", 1)
                    if key.strip().isdigit():
                        x1, _, x2, _ = (int(v) for v in value.split(","))
                        deng_w[int(key)] = x2 - x1
        (ok if deng_w.get(ord("%")) == 10 else fail)(
                "① 等线粗体：静态字体与实际 advance 失配的 %% 收回 10px（实得 %s）"
                % deng_w.get(ord("%")))
        b16_dds = td / "b1" / "gamedata" / "textures" / "ui" / "ui_font_16.dds"
        b16_ini = b16_dds.with_suffix(".ini")
        if b16_dds.is_file() and b16_ini.is_file():
            a_box = ink_box(b16_dds, b16_ini, ord("A"))
            g_box = ink_box(b16_dds, b16_ini, ord("g"))
            y_box = ink_box(b16_dds, b16_ini, ord("y"))
            d_box = ink_box(b16_dds, b16_ini, 0x0414)
            aligned = (g_box[3] - a_box[3] >= 4 and y_box[3] - a_box[3] >= 4 and
                       g_box[1] - a_box[1] >= 3 and d_box[3] - a_box[3] >= 4)
            (ok if aligned else fail)(
                "① 下伸字形共享基线：A/g/y/Д 的相对位置不再逐字上移（A=%s g=%s y=%s Д=%s）"
                % (a_box, g_box, y_box, d_box))
            x2_left = {ch: ink_box(b16_dds, b16_ini, ord(ch))[0] for ch in "bhikpr"}
            (ok if all(v == 2 for v in x2_left.values()) else fail)(
                "① x2 逻辑字号左侧 bearing：b/h/i/k/p/r 不再被 2× bbox 整除截掉 1px（实得 %s）"
                % x2_left)
            j_box = ink_box(b16_dds, b16_ini, ord("j"))
            j_width = 0
            for line in b16_ini.read_text(encoding="utf-8-sig").splitlines():
                if line.startswith("00106="):
                    coords = [int(v) for v in line.split("=", 1)[1].split(",")]
                    j_width = coords[2] - coords[0]
                    break
            (ok if j_width - j_box[2] == 1 else fail)(
                "① 小写 j 的右留白补 1px（框宽 %s - 墨迹右缘 %s = %s）"
                % (j_width, j_box[2], j_width - j_box[2]))

        rc2, out2 = run("--font-pack", "--ref", PACKS[0], "--text-root", xml, "--font", CJK,
                        "--out", td / "v1", "--langs", "rus")
        gone = not PACKS[0].is_dir()
        if gone:
            print("  · 参照包不在（跳 ②③）")
        else:
            (ok if "SEGMENTS source=ref n=36" in out2 else fail)("② 参照包 ⇒ 段数 36（扫描真的生效）")
            # ②a 矢量路径不读 game：喂一个非法档位也必须照常（段表来自参照包）
            rc_g, out_g = run("--font-pack", "--ref", PACKS[0], "--game", "Bogus",
                              "--text-root", xml, "--font", CJK, "--out", td / "v_bogus",
                              "--langs", "rus")
            (ok if "SEGMENTS source=ref n=36" in out_g else fail)(
                "②a 矢量路径忽略 --game（喂 Bogus 仍 source=ref n=36）")
            # ②b 同一文本根 ⇒ CHARSET count 相同（字符集来自同一份核心）
            import re as _re
            m1 = _re.search(r"CHARSET count=(\d+)", out1)
            m2 = _re.search(r"CHARSET count=(\d+)", out2)
            # 参照路径会把参照包自带文本并进字符集，因此只要求两者都非空且 ref 不少于 builtin
            same_cs = bool(m1 and m2 and int(m1.group(1)) > 0 and
                           int(m2.group(1)) >= int(m1.group(1)))
            (ok if same_cs else fail)("②b 两路 CHARSET 均非空且 ref ≥ builtin（%s vs %s）" %
                                      (m1.group(1) if m1 else "?", m2.group(1) if m2 else "?"))
            # ③ 状态隔离：再跑一次 builtin，产物与第一次逐字节相同
            rc3, out3 = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                            "--text-root", xml, "--font", CJK, "--out", td / "b2")
            same = (rc3 == 0 and (td / "b1").is_dir() and (td / "b2").is_dir() and
                    tree_hash(td / "b1") == tree_hash(td / "b2"))
            (ok if same else fail)("③ 跑完 ref 后 builtin 产物逐字节相同（状态隔离）")

        # ⑥ JSGME 摆盘：--jsgme ⇒ <out>/MODS/<分类>/<名>/gamedata + JSGME.exe 在 <out>/
        rc_j, out_j = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                          "--text-root", xml, "--font", CJK, "--out", td / "jsgme",
                          "--jsgme", "--jsgme-name", "rus")
        js_out = td / "jsgme"
        mod = js_out / "MODS" / "rus" / "gamedata"
        (ok if rc_j == 0 and mod.is_dir() else fail)(
            "⑥ --jsgme ⇒ MODS/<分类>/<名>/gamedata（rc=%d）" % rc_j)
        (ok if (js_out / "JSGME.exe").is_file() else fail)("⑥ JSGME.exe 复制到输出根")
        (ok if not (js_out / "gamedata").exists() else fail)("⑥ 顶层 gamedata 已移入 MODS")
        (ok if any(p.suffix == ".dds" for p in mod.rglob("*")) else fail)("⑥ 字体产物在 MODS 内")

        # ⑦ 缺字必须强烈提示并给出处置办法；使用明显缺少西里尔的 arial 字体验证
        if not gone:
            # 用一个**字体确实没有**的字符（U+20BD ₽）：NotoSansSC 没有它 ⇒ 必然缺字
            warn_xml = td / "warn_xml"
            warn_xml.mkdir(parents=True, exist_ok=True)
            (warn_xml / "w.xml").write_text(
                '<string_table><string id="a"><text>\u4f60\u597d \U0001F600</text></string>'
                '</string_table>', encoding="utf-8")
            rc_w, out_w = run("--font-pack", "--ref", PACKS[0], "--text-root", warn_xml,
                              "--font", NO_CJK, "--out", td / "warn", "--langs", "rus",
                              "--on-missing", "warn")
            (ok if rc_w == 0 and "!!! 缺字" in out_w and "怎么办" in out_w and
                   "--merge-glyphs" in out_w
             else fail)("⑦ 缺字（warn 档）⇒ rc=0 且 CLI 强提示 + 三条处置（rc=%d / 有提示=%d）"
                        % (rc_w, 1 if "!!! 缺字" in out_w else 0))

        # ⑧ 矢量路径也要执行 `--on-missing fail`；失败要转发内层原因；`--force` 可重跑
        if not gone:
            wx = td / "om_xml"
            wx.mkdir(parents=True, exist_ok=True)
            (wx / "a.xml").write_text(
                '<string_table><string id="a"><text>\u4f60\u597d \U0001F600</text></string>'
                '</string_table>', encoding="utf-8")
            rc_f, out_f = run("--font-pack", "--ref", PACKS[0], "--text-root", wx,
                              "--font", NO_CJK, "--out", td / "om_fail", "--langs", "rus",
                              "--on-missing", "fail")
            (ok if rc_f != 0 and not (td / "om_fail").exists() else fail)(
                "⑧ fail 档（矢量）：缺字 ⇒ 不出包（rc=%d / 目录存在=%d）"
                % (rc_f, 1 if (td / "om_fail").exists() else 0))
            (ok if "error inner=" in out_f and "on-missing fail" in out_f else fail)(
                "⑧ 失败要转发内层原因（IXRGEN error reason）")
            rc_w2, out_w2 = run("--font-pack", "--ref", PACKS[0], "--text-root", wx,
                                "--font", NO_CJK, "--out", td / "om_warn", "--langs", "rus",
                                "--on-missing", "warn")
            rc_f2, out_f2 = run("--font-pack", "--ref", PACKS[0], "--text-root", wx,
                                "--font", NO_CJK, "--out", td / "om_warn", "--langs", "rus",
                                "--on-missing", "warn")
            rc_f3, out_f3 = run("--font-pack", "--ref", PACKS[0], "--text-root", wx,
                                "--font", NO_CJK, "--out", td / "om_warn", "--langs", "rus",
                                "--on-missing", "warn", "--force")
            (ok if rc_w2 == 0 and rc_f2 != 0 and rc_f3 == 0 else fail)(
                "⑧ --force：首次成功、重跑拒绝、带 --force 再成功（%d/%d/%d）"
                % (rc_w2, rc_f2, rc_f3))

        # ⑤ 入口：--merge-glyphs 只对矢量有效；位图传了必须**明确报错**
        rc_m, out_m = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                          "--text-root", xml, "--font", CJK, "--out", td / "mrg_bad",
                          "--merge-glyphs", CJK)
        (ok if rc_m == 3 and "只对矢量路径有效" in out_m else fail)(
            "⑤ 位图路径传 --merge-glyphs ⇒ rc=3 + 明确理由（实得 rc=%d）" % rc_m)
        rc_h, out_h = run("--help")
        (ok if "--merge-glyphs" in out_h else fail)("⑤ --help 列出 --merge-glyphs（仅矢量有效）")
        rc_a, out_a = run("--actions")
        (ok if "--merge-glyphs" in out_a else fail)("⑤ --actions 的 spec 含 --merge-glyphs")

        # ④ 缺字策略：arial（无 CJK）对中文语料
        (xml / "b.xml").write_text(
            '<string_table><string id="b"><text>汉化</text></string></string_table>', encoding="utf-8")
        rc4, out4 = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                        "--text-root", xml, "--font", LATIN, "--out", td / "m1")
        (ok if rc4 == 0 and "MISSING used=" in out4 else fail)(
            "④ 默认 warn：语料缺字 ⇒ 继续出包并打 MISSING used=N（rc=%d）" % rc4)
        rc4f, out4f = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                          "--text-root", xml, "--font", LATIN, "--out", td / "m1f",
                          "--on-missing", "fail")
        (ok if rc4f != 0 and "FONTPACK error" in out4f else fail)(
            "④ 显式 fail：语料缺字 ⇒ 不出包（rc=%d）" % rc4f)
        rc5, out5 = run("--font-pack", "--ref", "builtin", "--game", "CoP", "--langs", "rus",
                        "--text-root", xml, "--font", LATIN, "--out", td / "m2",
                        "--on-missing", "warn")
        (ok if rc5 == 0 and "MISSING used=" in out5 else fail)(
            "④ --on-missing warn：继续出包且打 MISSING used=N（rc=%d）" % rc5)

    if PROBLEMS:
        print("FONT-PACK-UNIFIED: FAIL（%d 处）" % len(PROBLEMS))
        return 1
    print("FONT-PACK-UNIFIED: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
