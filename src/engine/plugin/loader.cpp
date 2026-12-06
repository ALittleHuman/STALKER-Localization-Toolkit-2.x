#include "xrkit/engine/plugin/loader.h"

// 插件加载入口只处理 Python 插件，具体实现位于 py_host。
#include "xrkit/engine/plugin/py_host.h"

#include <string>
#include <vector>

// C 插件 ABI 已移除；本文件保留唯一的扫描入口，并把加载错误统一返回。

namespace xrkit::plugin {

std::vector<RegistrationError> load_all_plugins_from_dir(const std::string& dir, Registry& registry) {
    // 只加载 .py 插件；错误统一进入 registry.registration_errors 并原样返回。
    return load_python_plugins_from_dir(dir, registry);
}

}  // namespace xrkit::plugin
