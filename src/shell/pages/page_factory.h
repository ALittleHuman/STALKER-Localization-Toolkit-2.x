#pragma once
// 页面工厂和内置页面注册。
// 具体页面类到控件的映射集中在本文件；视口只由 PageBase 创建。
// 内置页面清单在此声明，register_builtin_pages 将其注册到 PageRegistry。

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
    const char* subtitle = "";  // 页面副标题
    int order = 0;              // 内置页面带内的排序值
};

int builtin_page_count();
const PageInfo& builtin_page(int index);

// 将内置页面注册到注册表；注册诊断由调用方通过 take_diagnostics 取出。
void register_builtin_pages(PageRegistry& pages);

// 按 id 创建内置页面；未知 id 返回兜底页，创建失败返回 nullptr。
QWidget* create_builtin_page_widget(const std::string& id, QWidget* parent);

// 按内置页索引创建页面；越界返回 nullptr。
// 主要供自检和工具单独创建页面，Hub 本身只通过注册表创建。
PageBase* create_page(int index, QWidget* parent = nullptr);

}  // namespace xrkit::shell
