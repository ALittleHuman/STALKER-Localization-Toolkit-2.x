#include "theme.h"

#include "screen_scale.h"   // 启动序列要用 apply_screen_ui_scale()（H-1 把它搬进函数）

#include <QApplication>
#include <QByteArray>
#include <QColor>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QPointF>
#include <QPolygonF>
#include <QProxyStyle>
#include <QStyle>
#include <QStyleFactory>
#include <QStyleOption>
#include <QWidget>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <dwmapi.h>
#include <windows.h>
#endif

namespace xrkit::shell {
namespace {

// 角色 → 颜色（令牌缺失就退回一个中性值，绝不崩）
QColor role(const char* name, const char* fallback = "#000000") {
    const char* hex = xrkit::core::theme_color_current(name);
    const QColor color(QString::fromUtf8(hex != nullptr ? hex : fallback));
    return color.isValid() ? color : QColor(QString::fromUtf8(fallback));
}

#if defined(_WIN32)
COLORREF to_colorref(const QColor& color) {
    // DWM 要的是 0x00BBGGRR（BGR 顺序）
    return static_cast<COLORREF>((color.blue() << 16) | (color.green() << 8) | color.red());
}
#endif

}  // namespace

int px(int value) { return xrkit::core::px(value); }

namespace {

// 勾选框由本类绘制，颜色全部来自主题调色板。
// QSS 不配置 indicator 尺寸和背景，否则 Qt 会接管指示器绘制。
class CheckMarkStyle : public QProxyStyle {
public:
    explicit CheckMarkStyle(QStyle* base) : QProxyStyle(base) {}

    // 下拉箭头颜色由 apply_theme 注入，不在本文件写死。
    // SH_ComboBox_Popup 返回 0，使弹出层按列表方式贴在 combo 下方。
    int styleHint(StyleHint hint, const QStyleOption* option, const QWidget* widget,
                  QStyleHintReturn* return_data) const override {
        if (hint == QStyle::SH_ComboBox_Popup) return 0;
        return QProxyStyle::styleHint(hint, option, widget, return_data);
    }

    void set_arrow_color(const QColor& color) { arrow_color_ = color; }
    void set_arrow_colors(const QColor& arrow, const QColor& slot, const QColor& edge) {
        arrow_color_ = arrow;
        slot_color_ = slot;
        edge_color_ = edge;
    }

    // 在 PE_IndicatorArrowDown 中绘制下拉箭头槽和三角。
    // QSS 不写 ::drop-down 规则，否则 Qt 会接管整个 combo 绘制；槽底和箭头都在这里画。
    // 尺寸按槽宽计算，保证箭头清晰可见。
    void drawPrimitive(PrimitiveElement element, const QStyleOption* option, QPainter* painter,
                       const QWidget* widget) const override {
        if (element != PE_IndicatorArrowDown || option == nullptr || painter == nullptr) {
            draw_check_or_base(element, option, painter, widget);
            return;
        }
        const QRect r = option->rect;
        if (r.width() <= 2 || r.height() <= 2) {
            draw_check_or_base(element, option, painter, widget);
            return;
        }
        const QColor slot_fill =
            slot_color_.isValid() ? slot_color_ : option->palette.color(QPalette::Button);
        const QColor edge = edge_color_.isValid() ? edge_color_ : option->palette.color(QPalette::Mid);
        const QColor fill = arrow_color_.isValid() ? arrow_color_ : option->palette.color(QPalette::Text);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, false);   // 保持硬边
        painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
        // ① 槽底填充与 1px 分隔线
        painter->fillRect(r, slot_fill);
        painter->setPen(QPen(edge, 1));
        painter->drawLine(r.topLeft(), r.bottomLeft());
        // ② 三角箭头，尺寸按槽宽和高度计算
        const qreal base = std::max<qreal>(6.0, std::min<qreal>(r.width() * 0.8, r.height() * 0.6));
        const qreal height = base * 0.6;
        const QPointF c = QRectF(r).center();
        const QPolygonF tri({QPointF(c.x() - base / 2.0, c.y() - height / 2.0),
                             QPointF(c.x() + base / 2.0, c.y() - height / 2.0),
                             QPointF(c.x(), c.y() + height / 2.0)});
        painter->setPen(Qt::NoPen);
        painter->setBrush(fill);
        painter->drawPolygon(tri);
        painter->restore();
    }

private:
    // 勾选框那一笔（其余 primitive 原样委托给基类）——从 `drawPrimitive` 里拆出来，
    // 让箭头那一条分支能共用同一个出口。
    void draw_check_or_base(PrimitiveElement element, const QStyleOption* option, QPainter* painter,
                            const QWidget* widget) const {
        if (element != PE_IndicatorCheckBox || option == nullptr || painter == nullptr) {
            QProxyStyle::drawPrimitive(element, option, painter, widget);
            return;
        }
        const auto* button = qstyleoption_cast<const QStyleOptionButton*>(option);
        const bool partial = button != nullptr && (button->state & State_NoChange) != 0;
        const bool on = button != nullptr && (button->state & State_On) != 0 && !partial;
        const QRectF box = QRectF(option->rect).adjusted(0.5, 0.5, -0.5, -0.5);
        const QColor fill = option->palette.color(on ? QPalette::Button : QPalette::Base);
        QColor edge = option->palette.color(QPalette::Mid);
        edge.setAlpha(on ? 255 : 160);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        // 方框：输入控件的样子（未选中 = 空框；选中 = 灰底）——"勾就勾"，不多加东西
        painter->setPen(QPen(edge, 1.0));
        painter->setBrush(fill);
        painter->drawRoundedRect(box, 2.0, 2.0);
        if (on) {
            QColor mark_color = option->palette.color(QPalette::Text);
            if (widget != nullptr) mark_color = widget->palette().color(QPalette::Text);
            QPen pen(mark_color);
            pen.setWidthF(std::max(1.6, option->rect.height() / 8.0));
            pen.setCapStyle(Qt::RoundCap);
            pen.setJoinStyle(Qt::RoundJoin);
            painter->setPen(pen);
            const double u = option->rect.width() / 14.0;
            const double ox = option->rect.left();
            const double oy = option->rect.top();
            painter->drawPolyline(QPolygonF({QPointF(ox + 3.0 * u, oy + 7.6 * u),
                                             QPointF(ox + 5.9 * u, oy + 10.4 * u),
                                             QPointF(ox + 11.0 * u, oy + 4.0 * u)}));
        } else if (partial) {
            // 三态中间态：方框里画一条横线，不能看起来和未选中一样。
            QColor mark_color = option->palette.color(QPalette::Text);
            if (widget != nullptr) mark_color = widget->palette().color(QPalette::Text);
            QPen pen(mark_color);
            pen.setWidthF(std::max(1.6, option->rect.height() / 8.0));
            pen.setCapStyle(Qt::RoundCap);
            painter->setPen(pen);
            const double u = option->rect.width() / 14.0;
            const double ox = option->rect.left();
            const double cy = option->rect.center().y() + 0.5;
            painter->drawLine(QPointF(ox + 3.5 * u, cy), QPointF(ox + 10.5 * u, cy));
        }
        painter->restore();
    }

    QColor arrow_color_;   // 主题令牌 `text_dim`（箭头本体）
    QColor slot_color_;    // 主题令牌 `surface2`（箭头槽底）
    QColor edge_color_;    // 主题令牌 `border`（槽与主体之间的 1px 分隔）
};

// 进程内复用的 CheckMarkStyle 实例。
// 设置样式表后 QApplication::style() 返回包装对象，不能依赖 dynamic_cast 识别。
CheckMarkStyle* g_check_mark_style = nullptr;

}  // namespace

QString stylesheet_for(xrkit::core::ThemeMode mode) {
    // 使用命名令牌替换生成 QSS，避免链式 arg 在编号不连续时错位。
    xrkit::core::ThemeMode saved = xrkit::core::theme_mode();
    xrkit::core::set_theme_mode(mode);

    std::vector<std::pair<QString, QString>> tokens;
    tokens.reserve(24);
    // 颜色令牌名称与 core 的角色名一致
    const auto color = [&tokens](const char* name) {
        const char* hex = xrkit::core::theme_color_current(name);
        tokens.emplace_back(QStringLiteral("@{") + QString::fromUtf8(name) + QStringLiteral("}"),
                            QString::fromUtf8(hex != nullptr ? hex : "#000000"));
    };
    // 尺寸令牌按 96 DPI 设计值经过 px() 转换
    const auto size = [&tokens](const char* name, int value) {
        tokens.emplace_back(QStringLiteral("@{") + QString::fromUtf8(name) + QStringLiteral("}"),
                            QString::number(px(value)) + QStringLiteral("px"));
    };
    // 等宽字体族从主题表的 font_mono 角色获取。
    const auto font_family = [&tokens](const char* token_name, const char* role) {
        for (int i = 0; i < xrkit::core::theme_font_count(); ++i) {
            const xrkit::core::ThemeFontSpec& spec = xrkit::core::theme_font(i);
            if (spec.role != nullptr && role != nullptr && std::strcmp(spec.role, role) == 0) {
                tokens.emplace_back(QStringLiteral("@{") + QString::fromUtf8(token_name) +
                                        QStringLiteral("}"),
                                    QString::fromUtf8(spec.family != nullptr ? spec.family : ""));
                return;
            }
        }
        // 找不到角色 ⇒ **不许静默**：留一个**必然判红**的令牌（生成样式表里会出现未替换的 `@{`）
        tokens.emplace_back(QStringLiteral("@{") + QString::fromUtf8(token_name) + QStringLiteral("}"),
                            QStringLiteral("@{missing-role:") + QString::fromUtf8(role) +
                                QStringLiteral("}"));
    };
    color("bg");
    color("surface");
    color("surface2");
    color("border");
    color("text");
    color("text_dim");
    color("text_bright");
    color("accent");
    color("accent_hover");
    color("entry_bg");
    color("selected");
    color("sash");
    size("pad2", 2);
    size("pad4", 4);
    size("pad8", 8);
    size("pad10", 10);
    size("pad14", 14);
    // 菜单项右侧为子菜单箭头预留的空间
    size("pad24", 24);
    size("r3", 3);
    size("r2", 2);
    size("ind14", 14);
    // 勾选框的勾由 CheckMarkStyle 绘制，不使用 QSS 图片。
    // 控件高度经过整体收紧。
    size("ctl", 24);
    // 内容区（包列表/包内树/日志）字号：比界面正文大一档，且走 px() ⇒ 跟着界面大小缩
    size("font_content", 16);;
    // 下拉箭头槽和箭头的尺寸
    size("arrow12", 12);
    // 等宽字体族令牌取自主题表的 font_mono
    font_family("font_mono", "font_mono");
    xrkit::core::set_theme_mode(saved);

    // 强调色只用于主按钮、当前标签项和进度条，其余交互使用中性色。
    QString sheet = QStringLiteral(
               // QWidget 基础规则同时用于维持调色板 Window 的底色口径。
               // 字段行和面板等裸容器单独设为透明，避免叠加出深灰底板。
               "QWidget { background: @{bg}; color: @{text}; }"
               "QWidget#field_row { background: transparent; }"
               "QWidget#fs_package_pane, QWidget#fs_entry_pane,"
               " QWidget#fs_package_bar, QWidget#fs_entry_bar { background: @{surface2}; }"
               "QWidget#xml_detail_panel { background: @{surface2}; }"
               "QWidget#font_ixr_scan_row { background: @{surface2}; }"
               // fontpack 的参照包行走 property（不能改 objectName，否则会命中泛化规则）
               "QWidget[ixr_pack_row=\"true\"] { background: @{surface2}; }"
               // 任务面板保持透明
               "QWidget#task_panel { background: transparent; }"
               "QLabel { background: transparent; }"
               // 复选框和单选框保持透明背景，避免文字周围出现底色。
               "QCheckBox, QRadioButton { background: transparent; }"
               // 页面视口/画布与卡片同层灰：不再让窗口底色在底部/四周露成黑边。
               "QWidget#page_body, QWidget#page_viewport { background: @{surface2}; }"
               // 所有页根 + 页头行/底部操作栏：同一个共同点，统一透明/同层灰。
               // 之前它们都是裸 QWidget，被泛化规则涂成 bg（#1e2124）⇒ 每条底栏都是一条黑带。
               "QWidget[page_root=\"true\"] { background: @{surface2}; }"
               "QWidget[ui_surface=\"true\"] { background: @{surface2}; }"
               "QWidget#page_header_row, QWidget#page_actions { background: transparent; }"
               "QLabel#status_label { color: @{text_dim}; }"
               "QLabel#page_header { color: @{text_bright}; }"
               "QLabel#page_subtitle { color: @{text_dim}; }"
               // 折叠日志：折叠按钮（一行、透明、左对齐）+ 清空小按钮
               "QPushButton#log_toggle { background: transparent; border: 0; color: @{text_dim};"
               "  padding: @{pad4} @{pad8}; text-align: left; }"
               "QPushButton#log_toggle:hover { color: @{text}; }"
               "QPushButton#log_clear { padding: @{pad2} @{pad8}; }"
               // 顶部标签条（方案一）：横向铺开、当前页 accent 下划线 + 高亮
               "QTabBar#page_tabs { background: @{surface}; border: 0;"
               "  border-bottom: 1px solid @{border}; }"
               "QTabBar#page_tabs::tab { background: transparent; color: @{text_dim};"
               "  padding: @{pad8} @{pad8}; border: 0; border-bottom: @{r2} solid transparent;"
               "  margin-right: @{pad2}; }"
               "QTabBar#page_tabs::tab:hover { color: @{text}; }"
               "QTabBar#page_tabs::tab:selected { color: @{text};"
               "  border-bottom: @{r2} solid @{accent}; }"
               // FS 页：标签页的空白底不该用窗口色（否则列表上方/周围是一块黑底）；
               // 页容器透明，底色由 pane 的 surface2 提供，和卡片同一层灰。
               // QTabWidget 的内部 stack/tabbar 也是裸 QWidget：只改 pane 不够，
               // 它们会继续用窗口底色（用户截图里 FS 顶部/工具行周围的黑色）。
               "QTabWidget::pane { background: @{surface2}; border: 0; }"
               "QTabWidget QStackedWidget, QTabWidget QTabBar { background: @{surface2}; }"
               // QStackedWidget 和 QHeaderView 使用 surface2 背景
               "QStackedWidget, QHeaderView { background: @{surface2}; }"
               "QTabWidget#fs_tabs::pane { background: @{surface2}; border: 0; }"
               "QWidget#fs_unpack_page, QWidget#fs_pack_page { background: transparent; }"
               // 卡片和分组框
               "QFrame#card, QGroupBox { background: @{surface2}; border: 1px solid @{border};"
               "  border-radius: @{r3}; }"
               "QFrame#card { padding: @{pad8}; }"
               "QGroupBox { margin-top: @{pad4}; padding: @{pad8}; }"
               "QGroupBox::title { subcontrol-origin: margin; left: @{pad8}; padding: 0 @{pad4};"
               "  color: @{text_dim}; }"
               // 列表项使用灰色选中背景，不使用蓝色高亮
               "QListWidget, QListView, QTreeView { background: @{surface}; border: 1px solid @{border};"
               "  border-radius: @{r3}; outline: none; }"
               // viewport 固定使用 surface，避免被泛化的 QWidget 规则涂成窗口底色
               "QListView::viewport, QTreeView::viewport { background: @{surface}; }"
               "QTreeView QWidget#qt_scrollarea_viewport,"
               " QListView QWidget#qt_scrollarea_viewport { background: @{surface}; }"
               "QListWidget::item, QListView::item, QTreeView::item { padding: @{pad4} @{pad8};"
               "  border-radius: @{r2}; }"
               "QListWidget::item:hover, QListView::item:hover, QTreeView::item:hover"
               "  { background: @{surface2}; }"
               "QListWidget::item:selected, QListView::item:selected, QTreeView::item:selected"
               "  { background: @{selected}; color: @{text_bright}; }"
               "QHeaderView::section { background: @{surface2}; color: @{text_dim}; border: 0;"
               "  border-bottom: 1px solid @{border}; padding: @{pad4} @{pad8}; }"
               // 日志/文本区
               "QPlainTextEdit, QTextEdit { background: @{entry_bg}; color: @{text}; border: 1px solid @{border};"
               "  border-radius: @{r3}; font-family: @{font_mono}; }"
               // 按钮：三态 + 主按钮（objectName=primary）用 accent 实心 —— accent 的三处之一
               "QPushButton { background: @{surface2}; color: @{text}; border: 1px solid @{border};"
               "  border-radius: @{r3}; padding: @{pad4} @{pad8}; }"
               "QPushButton:hover { background: @{surface}; border-color: @{border}; }"
               "QPushButton:pressed { background: @{bg}; }"
               "QPushButton:disabled { color: @{text_dim}; border-color: @{border}; background: @{surface2}; }"
               "QPushButton#primary { background: @{accent}; color: @{text_bright}; border: 1px solid @{accent_hover}; }"
               "QPushButton#primary:hover { background: @{accent_hover}; }"
               "QPushButton#primary:pressed { background: @{accent}; }"
               // 下拉 / 输入：与按钮同一套边界与圆角；hover 用中性色 + 提亮的底（不刷蓝）
               "QComboBox, QLineEdit, QSpinBox { background: @{entry_bg}; color: @{text};"
               "  border: 1px solid @{border}; border-radius: @{r3}; padding: @{pad4} @{pad8}; }"
               "QComboBox:hover, QLineEdit:hover { border-color: @{border}; background: @{surface2}; }"
               "QComboBox:disabled, QLineEdit:disabled { color: @{text_dim}; }"
               // 这里不写 QComboBox::drop-down 规则；箭头槽和三角由 CheckMarkStyle 绘制。
               // down-arrow 只保留几何尺寸。
               "QComboBox::down-arrow { width: @{arrow12}; height: @{arrow12}; }"
               // 下拉弹层使用与输入框相同的令牌和几何
               "QComboBox QAbstractItemView { background: @{entry_bg}; color: @{text};"
               "  border: 1px solid @{border}; border-radius: 0; outline: none;"
               "  padding: @{pad2}; selection-background-color: @{selected};"
               "  selection-color: @{text_bright}; }"
               "QComboBox QAbstractItemView::item { padding: @{pad4} @{pad8};"
               "  border-radius: @{r2}; min-height: @{ctl}; }"
               // 勾选框和单选框的方框与勾由 CheckMarkStyle 绘制。
               // QSS 只设置指示器尺寸，不设置背景和边框。
               "QCheckBox, QRadioButton { spacing: @{pad4}; }"
               // 尺寸令牌仍由 Qt 读（`ind14`），自绘时用的是 QSS 算出来的这个矩形
               "QCheckBox::indicator, QRadioButton::indicator { width: @{ind14};"
               "  height: @{ind14}; }"
               // 滚动条：细、圆角、hover 变亮（用中性色，不用 accent）
               "QScrollBar:vertical { background: @{surface}; width: @{pad10}; margin: 0; }"
               "QScrollBar:horizontal { background: @{surface}; height: @{pad10}; margin: 0; }"
               "QScrollBar::handle { background: @{border}; border-radius: @{r2}; }"
               "QScrollBar::handle:hover { background: @{text_dim}; }"
               "QScrollBar::add-line, QScrollBar::sub-line { height: 0; width: 0; }"
               "QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }"
               // 分栏 / 停靠 / 提示
               "QSplitter::handle { background: @{sash}; }"
               "QDockWidget::title { background: @{surface2}; padding: @{pad4}; }"
               "QMainWindow::separator { background: @{border}; width: @{pad4}; height: @{pad4}; }"
               "QToolTip { background: @{surface2}; color: @{text}; border: 1px solid @{border};"
               "  border-radius: @{r3}; padding: @{pad4}; }"
               // 菜单使用 surface2 背景、无立体边框，选中态使用中性灰。
               "QMenu { background: @{surface2}; border: 1px solid @{border}; relief: flat; }"
    // 菜单项右侧预留子菜单箭头空间，并给箭头显式尺寸。
    "QMenu::item { color: @{text}; padding: @{pad4} @{pad24} @{pad4} @{pad8}; }"
    "QMenu::right-arrow { width: @{pad8}; height: @{pad8}; margin-right: @{pad4}; }"
               "QMenu::item:selected { background: @{selected}; color: @{text_bright}; }"
               "QMenu::separator { height: 1px; background: @{border}; margin: @{pad2} 0; }"
               "QProgressBar { background: @{entry_bg}; border: 1px solid @{border}; border-radius: @{r3};"
               "  text-align: center; color: @{text}; }"
               "QProgressBar::chunk { background: @{accent}; border-radius: @{r3}; }"
"QTabWidget::pane { border: 1px solid @{border}; border-radius: @{r2}; }"
               // QTabWidget 页签使用 entry_bg 和 surface，不添加蓝色强调。
               "QTabWidget::tab-bar { left: 0; }"
               "QTabBar::tab { background: @{entry_bg}; color: @{text_dim};"
               "  border: 1px solid @{border}; border-bottom: none;"
               "  border-top-left-radius: @{r2}; border-top-right-radius: @{r2};"
               "  padding: @{pad4} @{pad8}; }"
               "QTabBar::tab:hover { color: @{text}; }"
               "QTabBar::tab:selected { background: @{surface}; color: @{text}; }"
               // 内容区字号单独放大
               "QTreeWidget, QTreeView, QListView { font-size: @{font_content}; }"
               // 控件最小高度和内边距统一使用命名令牌。
               // 输入控件的内边距保持扁平的 pad4 pad8。
               "QComboBox, QLineEdit, QSpinBox { min-height: @{ctl}; padding: @{pad4} @{pad8}; }"
               "QListWidget::item, QListView::item, QTreeView::item { min-height: @{ctl}; }"
               // 表头使用与内容相同的字号，减少上下内边距以避免文字被裁切。
               "QHeaderView::section { font-size: @{font_content}; min-height: @{font_content};"
               "  padding: @{pad4} @{pad10}; }"
               "QLabel#page_header { padding: @{pad8} 0; }"
               // 拖放悬停高亮使用中性色，不改变布局。
               "*[drop_hover=\"true\"] { background: @{surface};"
               "  border: 1px solid @{selected}; }");

    for (const auto& kv : tokens) sheet.replace(kv.first, kv.second);
    return sheet;
}

namespace {
double g_base_font_pt = 0.0;   // 首次调用时的基准（之后缩放都相对它，避免连乘）
}  // namespace

double ui_size_base_font_pt() {
    if (g_base_font_pt <= 0.0) g_base_font_pt = QApplication::font().pointSizeF();
    return g_base_font_pt;
}

const std::vector<UiSizeChoice>& ui_size_choices() {
    // 尺寸档位固定为 0.9、1.0、1.1、1.2，对应标签为默认、大、特大、超大。
    static const std::vector<UiSizeChoice> kChoices = {{"默认", 0.9}, {"大", 1.0},
                                                       {"特大", 1.1}, {"超大", 1.2}};
    return kChoices;
}

void apply_ui_size(QApplication& app, double scale) {
    if (scale <= 0.0) return;
    const double base = ui_size_base_font_pt();
    xrkit::core::set_ui_scale(scale);   // 控件尺寸（px() 全部按它算）
    // 字体由 `apply_theme` 统一按 ui_scale 设（见那边的 setPointSizeF）；这里只重套主题。
    Q_UNUSED(base);
    // 主题模式从 core 获取，不读取应用属性。
    apply_theme(app, xrkit::core::theme_mode());
}

// 启动时应用 user.ltx 中的主题和界面大小。
// 先应用主题，再按屏幕缩放和保存值设置 ui_scale，最后重新应用主题使字体与几何一致。
xrkit::core::ThemeMode apply_startup_ui(QApplication& app) {
    const xrkit::core::ThemeMode mode = xrkit::core::load_theme_mode();
    apply_theme(app, mode);
    const double screen_scale = apply_screen_ui_scale();
    const double saved_scale = xrkit::core::load_ui_scale();
    if (saved_scale > 0.0) {
        xrkit::core::set_ui_scale(saved_scale);
    } else {
        // 没有保存值时使用 0.9 乘以屏幕缩放系数。
        xrkit::core::set_ui_scale(screen_scale > 1.0 ? screen_scale * 0.9 : 0.9);
    }
    apply_theme(app, mode);
    return mode;
}

void apply_theme(QApplication& app, xrkit::core::ThemeMode mode) {
    xrkit::core::set_theme_mode(mode);
    // 在现有 palette 上更新，setPalette 和 setStyleSheet 会触发界面刷新。
    QPalette palette = app.palette();
    palette.setColor(QPalette::Window, role("bg"));
    palette.setColor(QPalette::WindowText, role("text"));
    palette.setColor(QPalette::Base, role("entry_bg"));
    palette.setColor(QPalette::AlternateBase, role("surface2"));
    palette.setColor(QPalette::Text, role("text"));
    palette.setColor(QPalette::Button, role("surface2"));
    palette.setColor(QPalette::ButtonText, role("text"));
    palette.setColor(QPalette::Highlight, role("selected"));
    palette.setColor(QPalette::HighlightedText, role("text_bright"));
    // 勾选框绘制只读取 palette，这里配置所需的 Base、Button 和 Mid 角色。
    palette.setColor(QPalette::Base, role("entry_bg"));
    palette.setColor(QPalette::Button, role("selected"));
    palette.setColor(QPalette::Mid, role("border"));
    palette.setColor(QPalette::ToolTipBase, role("surface2"));
    palette.setColor(QPalette::ToolTipText, role("text"));
    // 全局默认字体在基准值上放大一档。
    {
        // 字体基准只读取一次，避免切换主题时字号持续增大。
        static const double kBasePt = [] {
            const QFont f = QApplication::font();
            return f.pointSizeF() > 0 ? f.pointSizeF() : 9.0;
        }();
        QFont base = app.font();
        // 字体点数乘 ui_scale，这里是字体尺寸的唯一来源。
    base.setPointSizeF((kBasePt + 2.0) * xrkit::core::ui_scale());
        app.setFont(base);
    }
    app.setPalette(palette);
    // 使用 Fusion 样式，使控件外观完全由 QSS 决定。
    // 外层 CheckMarkStyle 只负责勾选框的勾，其余绘制委托给 Fusion。
    if (dynamic_cast<CheckMarkStyle*>(app.style()) == nullptr) {
        QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion"));
        if (fusion == nullptr) fusion = app.style();
        g_check_mark_style = new CheckMarkStyle(fusion);
        app.setStyle(g_check_mark_style);
    }
    // 每次应用主题都更新箭头颜色，使用全局样式指针而不是 app.style()。
    if (g_check_mark_style != nullptr) {
        g_check_mark_style->set_arrow_colors(role("text_dim"), role("surface2"), role("border"));
    }
    app.setStyleSheet(stylesheet_for(mode));

    for (QWidget* widget : QApplication::allWidgets()) {
        widget->style()->unpolish(widget);
        widget->style()->polish(widget);
        widget->update();
    }
}

void apply_dark_titlebar(QWidget* widget, xrkit::core::ThemeMode mode) {
#if defined(_WIN32)
    if (widget == nullptr) return;
    const HWND hwnd = reinterpret_cast<HWND>(widget->winId());
    if (hwnd == nullptr) return;
    const BOOL dark = (mode == xrkit::core::ThemeMode::Dark) ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE（Win10 1809+；早期版本为 19）
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    // 35 = DWMWA_CAPTION_COLOR（Win11），取面板色，与 QSS 一致
    const COLORREF caption = to_colorref(role("surface"));
    DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
#else
    (void)widget;
    (void)mode;
#endif
}

}  // namespace xrkit::shell
