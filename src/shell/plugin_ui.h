#pragma once

#include "xrkit/engine/plugin/facade_api.h"

#include <functional>
#include <string>

class QWidget;

namespace xrkit::shell {

const stk_ui* qt_plugin_ui();

void install_qt_ui_facade(std::function<void(const std::string&)> log_sink,
                          const void* owner = nullptr);
void clear_qt_ui_facade_log_sink(const void* owner);

bool qt_ui_facade_on_ui_thread();

void trace_page_event(const std::string& kind, const std::string& detail);

void append_shell_page_trace(const std::string& page, const std::string& kind,
                             const std::string& detail);
void flush_shell_page_trace();

void flush_engine_page_trace();

void set_menu_ready_hook(
    std::function<void(const char* menu_id, int actions, const char* page)> hook);
void notify_menu_ready(const char* menu_id, int actions, const char* page);

std::string qt_plugin_widget_text(stk_widget* widget);

void adopt_host_widget(void* widget);

QWidget* make_host_widget();

}  // namespace xrkit::shell
