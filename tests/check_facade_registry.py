# -*- coding: utf-8 -*-
"""门面声明、登记与判定三份事实必须一致。

结构体字段集合须与 kMethodNames 和 has_impl 分支集合双向相等，
并满足 Ui、Engine 与 Host 的计数下限。
缺失登记会导致能力恒不可用或 has 恒为假。
自检以五种错误形状验证报红，以一份正确形状验证报绿。

输出 FACADE-REG ok 或 fail；退出码 0/1。
"""

import sys
from pathlib import Path

# Windows 控制台默认 GBK，输出改用 UTF-8 以避免脚本崩溃
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

sys.path.insert(0, str(Path(__file__).resolve().parent))

import _facade_tables as ft  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent


def audit(header_text, impl_text, struct_name, min_fields):
    """返回 (problems, counts)。problems 为空 = 这份门面三点闭环。"""
    fields = ft.struct_function_fields(header_text, struct_name)
    kmethods = ft.k_method_names(impl_text)
    hasimpl = ft.has_impl_names(impl_text)
    counts = {"field": len(fields), "kmethods": len(kmethods), "hasimpl": len(hasimpl)}
    problems = []

    if not fields:
        problems.append("结构体 `%s` 一个 `std::function` 字段都没解析到（解析器与源码脱节？）"
                        % struct_name)
    if len(fields) < min_fields:
        problems.append("结构体字段只有 %d 项，低于下限 %d（空集不算通过）"
                        % (len(fields), min_fields))

    field_set, k_set, h_set = set(fields), set(kmethods), set(hasimpl)

    only_field_k = [n for n in fields if n not in k_set]
    if only_field_k:
        problems.append("字段有、kMethodNames **没有**（⇒ 该能力恒不可用）：%s" % only_field_k)
    only_k = [n for n in kmethods if n not in field_set]
    if only_k:
        problems.append("kMethodNames 多出、结构体里**没有**（⇒ 悬空名）：%s" % only_k)

    only_field_h = [n for n in fields if n not in h_set]
    if only_field_h:
        problems.append("字段有、has_impl **没有分支**（⇒ `*_facade_has` 恒 false）：%s"
                        % only_field_h)
    only_h = [n for n in hasimpl if n not in field_set]
    if only_h:
        problems.append("has_impl 多出、结构体里**没有**（⇒ 分支指向不存在的字段）：%s" % only_h)
    return problems, counts


# ── 反例自证 ────────────────────────────────────────────────────────────
_SYN_HEADER = """
struct SynFacade {
    std::function<void()> alpha;
    std::function<void()> beta;
};
"""

_SYN_OK = """
const char* const kMethodNames[] = { "alpha", "beta" };
bool has_impl(const SynFacade& f, const std::string& name) {
    if (name == "alpha") return static_cast<bool>(f.alpha);
    if (name == "beta") return static_cast<bool>(f.beta);
    return false;
}
"""


def _syn_impl(kmethods, branches):
    ks = ", ".join('"%s"' % n for n in kmethods)
    bs = "".join('    if (name == "%s") return static_cast<bool>(f.%s);\n' % (n, n)
                 for n in branches)
    return ("const char* const kMethodNames[] = { %s };\n"
            "bool has_impl(const SynFacade& f, const std::string& name) {\n"
            "%s    return false;\n}\n" % (ks, bs))


def selfcheck():
    """五种坏形状必须报红、一份好形状必须报绿。返回 (ok, 逐条结果列表)。"""
    cases = [
        ("好形状（alpha+beta 齐全）", _SYN_HEADER, _SYN_OK, 2, False),
        ("登记少一项（beta 漏登记）", _SYN_HEADER, _syn_impl(["alpha"], ["alpha", "beta"]), 2, True),
        ("登记多一项（gamma 悬空）", _SYN_HEADER, _syn_impl(["alpha", "beta", "gamma"],
                                                     ["alpha", "beta"]), 2, True),
        ("分支少一条（beta 无分支）", _SYN_HEADER, _syn_impl(["alpha", "beta"], ["alpha"]), 2, True),
        ("分支多一条（gamma 无字段）", _SYN_HEADER, _syn_impl(["alpha", "beta"],
                                                     ["alpha", "beta", "gamma"]), 2, True),
        ("低于计数下限（下限 3，只有 2 项）", _SYN_HEADER, _SYN_OK, 3, True),
    ]
    results = []
    ok = True
    for label, header, impl, min_fields, want_red in cases:
        problems, _counts = audit(header, impl, "SynFacade", min_fields)
        got_red = bool(problems)
        good = (got_red == want_red)
        ok &= good
        results.append((label, want_red, got_red, good, problems))
    return ok, results


def main() -> int:
    print("== 门面三份事实（声明 / kMethodNames / has_impl）三点闭环核对器 ==")
    print()
    print("-- 反例自证（五种坏形状必须报红）--")
    self_ok, results = selfcheck()
    for label, want_red, got_red, good, problems in results:
        print("   %s %-34s 期望=%s 实得=%s"
              % ("✓" if good else "✗", label,
                 "红" if want_red else "绿", "红" if got_red else "绿"))
        if not good:
            for p in problems:
                print("        · %s" % p)
    if not self_ok:
        print()
        print("FACADE-REG fail 反例自证不通过（本锁自己不可信，先修它）")
        return 1
    print("   ✓ 反例自证 6/6（坏形状全红、好形状全绿）")
    print()

    facades = [
        ("Ui", "UiFacade",
         ROOT / "include" / "xrkit" / "engine" / "plugin" / "widget_facade.h",
         ROOT / "src" / "engine" / "plugin" / "widget_facade.cpp", 90),
        ("Engine", "EngineFacade",
         ROOT / "include" / "xrkit" / "engine" / "plugin" / "engine_facade.h",
         ROOT / "src" / "engine" / "plugin" / "engine_facade.cpp", 70),
        ("Host", "HostFacade",
         ROOT / "include" / "xrkit" / "engine" / "plugin" / "host_facade.h",
         ROOT / "src" / "engine" / "plugin" / "host_facade.cpp", 5),
    ]

    print("-- 三门面三点闭环 --")
    all_problems = 0
    summary = []
    for label, struct_name, header, impl, min_fields in facades:
        if not header.exists() or not impl.exists():
            # 仓库自带文件缺失 = FAIL（照本仓纪律：绝不 SKIP）
            print("   ✗ %-7s 仓库自带文件缺失：%s / %s" % (label, header.name, impl.name))
            all_problems += 1
            summary.append("%s=缺失" % label)
            continue
        problems, counts = audit(header.read_text(encoding="utf-8"),
                                 impl.read_text(encoding="utf-8"), struct_name, min_fields)
        print("   == %-7s %s（%s）  field=%d kmethods=%d hasimpl=%d"
              % (label, struct_name, impl.name, counts["field"], counts["kmethods"],
                 counts["hasimpl"]))
        if problems:
            for p in problems:
                print("      ✗ %s" % p)
            all_problems += len(problems)
        else:
            print("      ✓ 三点闭环")
        summary.append("%s=%d/%d/%d" % (label, counts["field"], counts["kmethods"],
                                       counts["hasimpl"]))
    print()
    if all_problems:
        print("FACADE-REG fail %d 项不成立（%s）" % (all_problems, " ".join(summary)))
        return 1
    print("FACADE-REG ok field=kmethods=hasimpl 三点闭环（%s）" % " ".join(summary))
    return 0


if __name__ == "__main__":
    sys.exit(main())
