#pragma once

#include "../page_host.h"

#include <QString>

#include <string>

class QWidget;

namespace xrkit::shell {

class PageBase;

// 内置页：id 是稳定标识（插件槽位 / 日志 / 替换都按它走），title 是界面上的名字。
struct PageInfo {
    const char* id;
    const char* title;
    const char* subtitle = "";  // 一句话说明本页能干什么（六页当前全空，见 page_factory.cpp）
    int order = 0;
};

int builtin_page_count();
const PageInfo& builtin_page(int index);

// 把内置六页注册进注册表（Hub 构造时调一次；owner = `kBuiltinPageOwner`）。
// 注册诊断（被拒的理由等）由调用方从 `PageRegistry::take_diagnostics()` 取走报出。
void register_builtin_pages(PageRegistry& pages);

// 按 id 造一页的内置实现（注册表用的 builder 形态）。id 不认识 ⇒ 返回 `PageBase` 兜底页；
// 造不出来才返回 nullptr。
QWidget* create_builtin_page_widget(const std::string& id, QWidget* parent);

PageBase* create_page(int index, QWidget* parent = nullptr);

}  // namespace xrkit::shell
