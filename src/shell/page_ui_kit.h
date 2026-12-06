#pragma once
// 页面骨架共用组件。
// 容器默认不绘制背景；只有 SurfacePanel 和 ResultPane 使用背景。
// ResultPane 只保留一个拉伸目标；工具行和页脚固定高度。

#include <QWidget>

class QVBoxLayout;

namespace xrkit::shell::ui {

class SurfacePanel : public QWidget {
public:
    explicit SurfacePanel(QWidget* parent = nullptr);
};

class ResultPane : public SurfacePanel {
public:
    explicit ResultPane(QWidget* parent = nullptr);

    void add_header(QWidget* widget, int stretch = 0);
    void add_content(QWidget* widget, int stretch = 1);
    void add_footer(QWidget* widget, int stretch = 0);

    QVBoxLayout* content_layout() const { return layout_; }

private:
    QVBoxLayout* layout_ = nullptr;
};

// 透明的“行”容器：仍保留 field_row 的 QSS 约定，但不再依赖全局 QWidget 底色。
QWidget* make_transparent_row(QWidget* parent = nullptr);

}  // namespace xrkit::shell::ui
