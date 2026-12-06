#pragma once
// xrkit::shell —— 独立 xrkit_smoke.exe 的离屏自检（RC2 起从本体拆出）。
//
// 为什么外壳也要自检：M2 的判据是"行为口径对照表 15 组逐条重验 + 拖动性能不低于试点"，
// 而界面行为**在离屏（offscreen）下也能量**（Qt 的 `-platform offscreen` 能构造真实的
// 控件树）。所以外壳从一开始就带一个**能在门禁里跑**的 ASCII 自检入口，而不是靠人眼截图
// （用户说过"这个不好截屏"—— 那就把结论做成可判定的最小验证）。

#include <QString>
#include <QStringList>

namespace xrkit::shell {

struct SmokeResult {
    int checks = 0;
    int failed = 0;
    // 未覆盖的判据单独计数，既不算通过也不算失败。
    // 收尾行输出 not_covered，由消费方决定容忍度。
    int not_covered = 0;
    QStringList failures;
    QStringList notes;  // 实测值等证据（无论成败都打印，供人核对；如拖动一步的 ms）
};

// 跑全部自检项。调用方负责先建 QApplication（用 offscreen 平台）。
SmokeResult run_smoke();

}  // namespace xrkit::shell
