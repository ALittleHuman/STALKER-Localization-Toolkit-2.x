#pragma once
// 插件 api.ui 的 Qt 实现。
// 插件只持有不透明句柄 stk_widget*，不直接访问 Qt 对象。
// 方法名和参数名与插件契约一致。
// ask_yes_no、ask_open_file 和 ask_save_file 会阻塞，仅由用户操作触发。

#include "xrkit/engine/plugin/facade_api.h"

#include <functional>
#include <string>

// 前置声明 QWidget，本头文件不引入 Qt 头。
class QWidget;

namespace xrkit::shell {

const stk_ui* qt_plugin_ui();

// 安装控件门面，由外壳装配时调用一次。
// log_sink 非空时启用 log_append；只有主线程装配才设置 sink。
// 装配时登记 owner，清理时只清除属于该 owner 的 sink。
void install_qt_ui_facade(std::function<void(const std::string&)> log_sink,
                          const void* owner = nullptr);
void clear_qt_ui_facade_log_sink(const void* owner);

// 判断当前线程是否为 UI 线程
bool qt_ui_facade_on_ui_thread();

// page_trace 统一入口，写入页面构建诊断记录。
void trace_page_event(const std::string& kind, const std::string& detail);

// 外壳侧 page_trace 的轻量追加和退出前落盘。
void append_shell_page_trace(const std::string& page, const std::string& kind,
                             const std::string& detail);
void flush_shell_page_trace();

// 转发引擎侧诊断记录的落盘操作
void flush_engine_page_trace();

// 菜单就绪钩子，在 actions 装完、弹出前通知，page 由调用点传入。
void set_menu_ready_hook(
    std::function<void(const char* menu_id, int actions, const char* page)> hook);
void notify_menu_ready(const char* menu_id, int actions, const char* page);

// 读取控件当前文本，支持 QLabel、QPushButton、QLineEdit 和 QPlainTextEdit。
std::string qt_plugin_widget_text(stk_widget* widget);

// 将宿主新创建的页容器登记为有效句柄，覆盖过期条目。
void adopt_host_widget(void* widget);

// 宿主创建的句柄控件统一使用该工厂：new QWidget 并登记句柄。
QWidget* make_host_widget();

}  // namespace xrkit::shell
