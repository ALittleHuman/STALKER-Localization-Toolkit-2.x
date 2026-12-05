#pragma once

#include <QString>
#include <QStringList>

namespace xrkit::shell {

struct SmokeResult {
    int checks = 0;
    int failed = 0;
    int not_covered = 0;
    QStringList failures;
    QStringList notes;  // 实测值等证据（无论成败都打印，供人核对；如拖动一步的 ms）
};

// 跑全部自检项。调用方负责先建 QApplication（用 offscreen 平台）。
SmokeResult run_smoke();

}  // namespace xrkit::shell
