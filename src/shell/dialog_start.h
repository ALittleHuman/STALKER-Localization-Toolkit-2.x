#pragma once
// 选择对话框的默认起点规则：
// ① 字段已有值时沿用上次选择；
// ② 对应的输入目录唯一时使用该目录；
// ③ 输入为空或有多个时使用工具所在目录。
// 工具目录通过 applicationDirPath() 获取，不依赖当前工作目录。
// 本组件不做目录存在性检查，起点仅作为预填建议。

#include <QString>
#include <QStringList>

namespace xrkit::shell {

// 一个"选择"调用点的起点判据。页面**声明**判据，起点由 `resolve_dialog_start` 统一算。
struct DialogStart {
    // ① 上次的选择 / 已有值（页面负责给：通常就是该字段当前的文本）
    QString inherited;
    // ② 对应的**唯一**输入目录（没有这种语义的字段给空串）
    QString input_dir;
};

// 单个目录路径的规范化：空/无效 ⇒ 空串；否则统一成 '/' 分隔的本地路径。
QString canonical_dialog_dir(const QString& path);

// **唯一一份**"求默认起点"。空返回值不会出现（最差也有 exe 目录）。
QString resolve_dialog_start(const DialogStart& spec);

// 自检用记录器（判"页面到底调没调这一份"，见 smoke.cpp 的 ② 组）。空串 = 没记过。
void reset_last_dialog_start();
QString last_dialog_start_dir();
int last_dialog_start_calls();

// 常用判据构造：某个**输入目录**字段（目录，多值 ⇒ 不算唯一）
DialogStart dialog_start_for_input_dir(const QString& inherited, const QStringList& input_dirs);
// 常用判据构造：某个**文件**输入（取它所在目录；唯一才用）
DialogStart dialog_start_for_input_file(const QString& inherited, const QStringList& input_files);

// 页面侧的统一入口：`inputs` = 该字段**对应的输入**（0 个 ⇒ 没有输入；≥2 个 ⇒ "多元"）。
// `input_is_file` = 这份输入是**包/视频这类文件**（起点取它所在目录）还是**目录本身**。
// 唯一性判据只有这一个函数，页面**不许自己数**（数法一分叉，"多元"那条规则就会漏）。
DialogStart dialog_start_for(const QString& inherited, const QStringList& inputs,
                             bool input_is_file = true);

}  // namespace xrkit::shell
