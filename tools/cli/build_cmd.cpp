#include "build_cmd.h"

#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif
#include <chrono>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <iostream>
#include <iterator>
#include <thread>
#include <vector>

#include "xrkit/core/build_version.h"
#include "xrkit/core/sha256.h"
#include "xrkit/core/atomic_write.h"
#include "xrkit/core/version.h"

namespace xrkit_cli {
namespace {

constexpr int kOk = 0;
constexpr int kFail = 1;
constexpr int kUsage = 3;

}  // namespace


namespace {

// 仓库根：从 exe 所在目录向上查找包含 scripts/build.ps1 的目录。
// GUI 双击启动时工作目录是 exe 所在层，不能依赖相对路径。
std::filesystem::path repo_root() {
    std::error_code ec;
#ifdef _WIN32
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path dir = (n > 0 && n < MAX_PATH) ? std::filesystem::path(buf).parent_path()
                                                        : std::filesystem::current_path(ec);
#else
    std::filesystem::path dir = std::filesystem::current_path(ec);
#endif
    for (int i = 0; i < 8 && !dir.empty(); ++i) {
        if (std::filesystem::exists(dir / "scripts" / "build.ps1", ec)) return dir;
        if (!dir.has_parent_path()) break;
        dir = dir.parent_path();
    }
    return std::filesystem::current_path(ec);  // 兜底：维持现状（就当是老行为）
}

}  // namespace

#ifdef _WIN32
namespace {

// 使用 CreateProcessW 和 CREATE_NO_WINDOW 启动命令，避免 GUI 中闪出控制台窗口。
int run_windowless_utf8(const std::string& command) {
    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
    if (wide_len <= 0) return -1;
    std::wstring wide(static_cast<size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), wide_len);

    std::wstring line = L"cmd.exe /c ";
    line += wide;  // CreateProcessW 需要一个可写的命令行缓冲

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi) == FALSE) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = static_cast<DWORD>(-1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

}  // namespace
#endif

// 打包链不能假设 python 可用。按 XRKIT_PYTHON、py -3、python 的顺序探测，
// 每个候选都实际执行 import sys 验证可用性。
static std::string python_prefix() {
    static std::string cached;
    if (!cached.empty()) return cached;
    const char* env = std::getenv("XRKIT_PYTHON");
    std::vector<std::string> candidates;
    if (env != nullptr && env[0] != '\0') candidates.emplace_back(env);
    candidates.emplace_back("py -3");
    candidates.emplace_back("python");
    for (const std::string& cand : candidates) {
        const std::string probe = cand + " -c \"import sys\" >nul 2>&1";
        if (run_windowless_utf8(probe) == 0) {
            cached = cand;
            return cached;
        }
    }
    cached = "python";   // 全部探测失败时回退，让上游保留真实错误码
    return cached;
}


int run_write_version(const std::vector<std::string>& operands) {
    if (operands.size() < 2) {
        std::cerr << "BUILDPKG error reason=用法：--write-version <版本> <标记> [通道内序号]\n";
        return kUsage;
    }
    // 第三个参数是通道内序号，只用于 dist 落点；身份由 version.json 的 build_counter 决定。
    // `-` 是空标记占位（PowerShell 会丢掉空字符串，正式版需要空通道）。
    const std::string pre = operands[1] == "-" ? std::string() : operands[1];
    const int idx = operands.size() >= 3 ? std::atoi(operands[2].c_str()) : 0;
    std::string err;
    xrkit::core::VersionStore store;
    if (!xrkit::core::load_version_store("version.json", store, err)) {
        std::cerr << "BUILDPKG error reason=读 version.json 失败：" << err << "\n";
        return kFail;
    }
    const int build_no = store.build_counter + 1;
    store.build_counter = build_no;
    store.current_version = operands[0];
    store.current_prerelease = pre;
    store.current_index = idx > 0 ? idx : build_no;
    if (!xrkit::core::save_version_store("version.json", store, err)) {
        std::cerr << "BUILDPKG error reason=写 version.json 失败：" << err << "\n";
        return kFail;
    }
    // kChannel 只放**通道名**；版本串由 version.cpp 拼成 `x.y.z.<build>`
    const std::string full = pre;
    if (!xrkit::core::save_version_header("include/xrkit/core/version.h", operands[0], full,
                                          build_no, err)) {
        std::cerr << "BUILDPKG error reason=写 version.h 失败：" << err << "\n";
        return kFail;
    }
    // 使用无窗口启动器，避免弹出控制台
    const std::string cmd = "chcp 65001 >nul && " + python_prefix() +
                            " tools\\gen_winres.py >nul 2>&1";
    const int gen_rc = run_windowless_utf8(cmd);
    if (gen_rc != 0) {
        std::cerr << "BUILDPKG error reason=重生成 .rc 失败（gen_winres.py）\n";
        return kFail;
    }
    std::cout << "BUILDPKG wrote-version " << full << " build=" << build_no << "\n";
    return kOk;
}

int run_build_package(const std::vector<std::string>& operands) {
    if (operands.size() < 4) {
        std::cerr << "BUILDPKG error reason=用法：--build-package <version.json> <版本> <标记> <序号>\n";
        return kUsage;
    }
    // 先切换到仓库根，确保 build.ps1 与 dist 落点正确。
    {
        std::error_code root_ec;
        const std::filesystem::path root = repo_root();
        std::filesystem::current_path(root, root_ec);
        if (root_ec) {
            std::cout << "BUILDPKG error reason=切不到仓库根：" << root.string() << "\n";
            return kFail;
        }
    }
    const std::string store_path = operands[0];
    const std::string want_version = operands[1];
    const std::string want_prerelease = operands[2] == "-" ? std::string() : operands[2];
    const int want_index = std::atoi(operands[3].c_str());
    // --prebuilt：版本与两档产物已由驱动脚本准备，本动作只做哈希、打包和收尾。
    bool prebuilt = false;
    for (std::size_t i = 4; i < operands.size(); ++i) {
        if (operands[i] == "--prebuilt") {
            prebuilt = true;
        } else {
            std::cerr << "BUILDPKG error reason=未知参数 " << operands[i] << "\n";
            return kUsage;
        }
    }

    xrkit::core::VersionStore store;
    std::string err;
    if (!xrkit::core::load_version_store(store_path, store, err)) {
        std::cout << "BUILDPKG error reason=" << err << "\n";
        return kFail;
    }

    // ① 备份 + 存版本（"每次开始构建时自动存，并保留上一次的备份"）
    const std::string backup = xrkit::core::version_backup_path(store_path);
    if (!xrkit::core::backup_version_store(store_path, backup, err)) {
        std::cout << "BUILDPKG error reason=备份失败：" << err << "\n";
        return kFail;
    }
    // P-806：current 在产物落地并校验通过后才写；中途失败时 version.json 不前进。
    // 身份串为 x.y.z.<全局构建号>，通道名不进入版本串。
    const int identity_build = store.build_counter > 0 ? store.build_counter : want_index;
    const std::string full = want_version + (want_prerelease.empty() ? std::string()
                                                                   : "." + std::to_string(identity_build));

    // CLI 自身版本必须与目标版本一致，否则拒绝打包；发版应走 scripts/release.ps1。
    {
        const std::string self_version = xrkit::core::version_string();
        if (self_version != full) {
            std::cout << "BUILDPKG error reason=CLI 自身版本不匹配（self=" << self_version
                      << " / target=" << full
                      << "）⇒ 拒绝把版本不符的 CLI 打进包；请用 scripts\\release.ps1 发包"
                         "（先 --write-version、重编 msvc-shell+msvc-release，再 --build-package --prebuilt）\n";
            return kFail;
        }
    }

    // 版本号派生写回：version.json 的 tree 是真来源，version.h 由它派生，
    // 必须在 build.ps1 之前写好；写入使用原子写并在失败时回滚。
    // 同号重打守卫：pending 与 INCOMPLETE 标记用于识别半成品，真实包则拒绝重打。
    // 正式版不用数字序号：落点固定为 dist/<版本>/Release。
    const std::string pkg_dir_rel = want_prerelease.empty()
        ? (std::filesystem::path("dist") / want_version / "Release").generic_string()
        : (std::filesystem::path("dist") / want_version / want_prerelease /
           std::to_string(want_index)).generic_string();
    const std::string marker_rel = pkg_dir_rel + "/INCOMPLETE";
    const std::string pending_rel = pkg_dir_rel + ".pending";
    {
        namespace stdfs = std::filesystem;
        std::error_code ec;
        const auto stamp_now = [] {
            char stamp[48] = {};
            std::time_t now = std::time(nullptr);
            std::tm tm_buf{};
            localtime_s(&tm_buf, &now);
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm_buf);
            return std::string(stamp);
        };
        const bool has_pending = stdfs::exists(pending_rel, ec);
        const bool has_marker = stdfs::exists(marker_rel, ec);
        const bool looks_real = stdfs::exists(pkg_dir_rel + "/version.txt", ec) &&
                                stdfs::exists(pkg_dir_rel + "/xrkit_app.exe", ec);
        const bool dir_exists = stdfs::exists(pkg_dir_rel, ec);
        if (dir_exists && !has_marker && !has_pending && looks_real) {
            std::cout << "BUILDPKG error reason=序号已存在，拒绝重打：" << pkg_dir_rel
                      << "（有 version.txt+exe 且无 INCOMPLETE/.pending ⇒ 视为已发布的包）\n";
            return kFail;
        }
        if (dir_exists && (has_marker || has_pending || !looks_real)) {
            const stdfs::path stale = stdfs::path("dist") / "FAIL" /
                                      ("stale_" + std::to_string(want_index) + "_" +
                                       std::to_string(GetCurrentProcessId()) + "_" + stamp_now());
            stdfs::create_directories(stale.parent_path(), ec);
            stdfs::rename(pkg_dir_rel, stale, ec);
            if (ec) {
                std::cout << "BUILDPKG error reason=半成品挪不动（" << ec.message()
                          << "）：" << pkg_dir_rel << " —— 请手动删除后重打\n";
                return kFail;
            }
            std::cout << "BUILDPKG stale-moved " << stale.generic_string()
                      << "（识别到半成品标记，已留现场）\n";
        }
        // 意图文件：**先写它**，再建目录（强杀也不会堵序号）
        stdfs::create_directories(stdfs::path(pending_rel).parent_path(), ec);
        {
            std::ofstream pending(pending_rel, std::ios::binary);
            pending << "pending build " << want_index << "\n";
        }
        stdfs::create_directories(pkg_dir_rel, ec);
        std::ofstream marker(marker_rel, std::ios::binary);
        marker << "INCOMPLETE build " << want_index << "\n";
    }
    // FAIL/ 是"证据"，但证据会涨到吃满盘 ⇒ 超上限只提示，不自动删
    {
        namespace stdfs = std::filesystem;
        std::error_code ec;
        const stdfs::path fail_root = stdfs::path("dist") / "FAIL";
        std::size_t count = 0;
        unsigned long long total = 0;
        if (stdfs::is_directory(fail_root, ec)) {
            for (const auto& e : stdfs::directory_iterator(fail_root, ec)) {
                if (!e.is_directory(ec)) continue;
                ++count;
                for (const auto& sub : stdfs::recursive_directory_iterator(e.path(), ec)) {
                    if (sub.is_regular_file(ec)) total += sub.file_size(ec);
                }
            }
        }
        if (count > 5 || total > 500ull * 1024 * 1024) {
            std::cout << "BUILDPKG note FAIL 归档已有 " << count << " 项 / "
                      << (total / (1024 * 1024)) << " MB，请手动清理：dist/FAIL/\n";
        }
    }

    // 留原字节（回滚用）：读不到原文件 ⇒ 明确失败（不去猜）
    std::string header_before;
    std::string rc_before;
    {
        std::ifstream header_in("include/xrkit/core/version.h", std::ios::binary);
        std::ifstream rc_in("assets/xrkit_winres.rc", std::ios::binary);
        if (!header_in || !rc_in) {
            std::cout << "BUILDPKG error reason=读不到 version.h 或 .rc（写回与回滚都需要它们）\n";
            return kFail;
        }
        header_before.assign(std::istreambuf_iterator<char>(header_in),
                             std::istreambuf_iterator<char>());
        rc_before.assign(std::istreambuf_iterator<char>(rc_in), std::istreambuf_iterator<char>());
    }
    const std::string header_path = "include/xrkit/core/version.h";
    const std::string rc_path = "assets/xrkit_winres.rc";
    // kBuildNumber 使用全局构建号，kChannel 只放通道名，版本串由 version.cpp 拼接
    const int global_build = store.build_counter > 0 ? store.build_counter : want_index;
    const std::string want_prerelease_full = want_prerelease;
    if (!xrkit::core::save_version_header(header_path, want_version, want_prerelease_full,
                                          global_build, err)) {
        std::cout << "BUILDPKG error reason=写回 version.h 失败：" << err << "\n";
        return kFail;
    }
    std::cout << "BUILDPKG wrote-header prerelease=" << want_prerelease_full
              << " build=" << want_index << "\n";
    // `.rc` 必须与 version.h 同源（否则门禁的 `gen_winres.py --check` 会红）⇒ 立刻重生成。
    {
        const int gen_rc =
            run_windowless_utf8("chcp 65001 >nul && " + python_prefix() + " tools\\gen_winres.py >nul 2>&1");
        if (gen_rc != 0) {
            // 失败时回滚 version.h 与 .rc，避免版本串不一致
            std::string rollback_err;
            const bool h_ok = xrkit::core::write_file_atomic(
                header_path, std::vector<uint8_t>(header_before.begin(), header_before.end()), true,
                rollback_err);
            const bool rc_ok = xrkit::core::write_file_atomic(
                rc_path, std::vector<uint8_t>(rc_before.begin(), rc_before.end()), true,
                rollback_err);
            std::cout << "BUILDPKG error reason=重生成 " << rc_path << " 失败（退出码 " << gen_rc
                      << "）—— 已回滚 version.h/.rc（" << (h_ok ? "h=ok" : "h=fail")
                      << " " << (rc_ok ? "rc=ok" : "rc=fail") << "）\n";
            return kFail;
        }
    }

    // ② 真编译 + 打包（日志落 dist\；GUI 侧只是调本动作，不自己拼参数）
    // 构建日志不再散在 dist 根：统一进 dist\logs\（dist 根只留版本树 + FAIL）
    // 构建日志统一写入 build/logs，dist 只保留版本树和 FAIL
    const std::string log = "build\\logs\\build_pkg_" + std::to_string(want_index) + ".log";
    // 日志目录先建出来（重定向到不存在的目录会直接失败）
    {
        std::error_code mk_ec;
        std::filesystem::create_directories("build\\logs", mk_ec);
    }
    std::string cmd;
    // 先把控制台代码页切 UTF-8（`chcp 65001`）⇒ 子进程 PowerShell 写进日志的中文不再乱码
    cmd += "chcp 65001 >nul && powershell -NoProfile -ExecutionPolicy Bypass -File scripts\\build.ps1";
    cmd += " -Preset msvc-shell > \"";
    cmd += log;
    cmd += "\" 2>&1";
    std::cout << "BUILDPKG start version=" << full << " log=" << log << "\n";
    std::cout.flush();

#ifdef _WIN32
    int rc = 0;
    if (!prebuilt) {
        rc = run_windowless_utf8(cmd);  // 无控制台窗口（用户要求：不要打开 cmd）
    } else {
        std::cout << "BUILDPKG prebuilt 跳过编译（产物已由 release.ps1 准备好；版本已校验）\n";
    }
#else
    // 本项目只出 Windows 包（scripts/*.ps1 都是 PowerShell）⇒ 非 Windows 不做等价实现，
    // 直接失败。（保留 std::system 会让"无控制台窗口"静态锁永远红 —— 它就是拦这个的。）
    const int rc = -1;
#endif
    // 包内 exe 的 sha256 是硬不变量：本动作唯一写入，package.ps1 只负责核对。
    // 在编译之后、打包之前计算，此时 exe 正是要进包的那一份。
    std::string pkg_sha;
    if (rc == 0) {
        std::string sha_error;
        pkg_sha = xrkit::core::sha256_file("build\\msvc-shell\\src\\shell\\xrkit_app.exe", sha_error);
        if (pkg_sha.empty()) {
            std::cout << "BUILDPKG error reason=算包内 exe 的 sha256 失败：" << sha_error << "\n";
            rc = 1;   // 走统一失败分支（回滚三件套 + 归档现场）
        } else {
            std::cout << "BUILDPKG exe-sha256=" << pkg_sha << "\n";
            std::cout.flush();
            std::string cmd2;
            cmd2 += "chcp 65001 >nul && powershell -NoProfile -ExecutionPolicy Bypass -File scripts\\package.ps1";
            cmd2 += " -BuildIndex " + std::to_string(want_index);
            cmd2 += " -VersionString \"" + full + "\"";
            cmd2 += " -ExeSha256 \"" + pkg_sha + "\" >> \"";
            cmd2 += log;
            cmd2 += "\" 2>&1";
            rc = run_windowless_utf8(cmd2);
            if (rc == 0) {
                std::error_code mark_ec;
                std::filesystem::remove(marker_rel, mark_ec);
                std::error_code pend_ec;
                std::filesystem::remove(pending_rel, pend_ec);
                if (mark_ec || pend_ec) {
                    // 包有效但标记无法删除时判红，避免下次被误判为半成品
                    std::cout << "BUILDPKG error reason=删不掉标记（INCOMPLETE/.pending）："
                              << marker_rel << " / " << pending_rel << "\n";
                    rc = 1;
                }
            }
        }
    }

fail_archive:;
    if (rc != 0) {
        // ③ 失败：版本/标记/序号**逐字节回退**（判据就是"与备份逐字节相同"）
        if (!xrkit::core::restore_version_store(backup, store_path, err)) {
            std::cout << "BUILDPKG error reason=回退失败：" << err << "\n";
            rc = 1;
            // 回退失败时不再 goto，记 rc=1 后继续执行回滚与失败归档
        }
        // version.h 与 .rc 按原字节回滚并校验，避免失败后序号被吃掉
        {
            std::string rollback_err;
            const bool h_ok = xrkit::core::write_file_atomic(
                header_path, std::vector<uint8_t>(header_before.begin(), header_before.end()), true,
                rollback_err);
            const bool rc_ok = xrkit::core::write_file_atomic(
                rc_path, std::vector<uint8_t>(rc_before.begin(), rc_before.end()), true,
                rollback_err);
            std::string got_prerelease;
            int got_index = -1;
            std::string read_err;
            const bool match = xrkit::core::load_version_header(header_path, got_prerelease,
                                                               got_index, read_err);
            std::cout << "BUILDPKG rollback-header "
                      << (h_ok && rc_ok && match ? "ok" : "FAIL")
                      << " prerelease=" << got_prerelease << " build=" << got_index << "\n";
        }
        // 失败时保留证据并移动到 FAIL/；移动失败则明确提示半成品仍在
        {
            namespace stdfs = std::filesystem;
            std::error_code ec;
            if (stdfs::exists(pkg_dir_rel, ec)) {
                char stamp[32] = {};
                std::time_t now = std::time(nullptr);
                std::tm tm_buf{};
                localtime_s(&tm_buf, &now);
                std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H_%M_%S", &tm_buf);
                const stdfs::path dest = stdfs::path("dist") / "FAIL" /
                                         ("build_" + std::to_string(want_index) + "_" + stamp);
                stdfs::create_directories(dest.parent_path(), ec);
                stdfs::rename(pkg_dir_rel, dest, ec);
                if (ec) {
                    std::cout << "BUILDPKG cleanup FAIL " << pkg_dir_rel
                              << " —— 半成品仍在（" << ec.message() << "），请手动删除"
                              << "；下轮 version-consistency 会判红\n";
                } else {
                    std::cout << "BUILDPKG cleanup ok moved-to=" << dest.generic_string() << "\n";
                }
            }
        }
        // 失败流：产物移入 dist/FAIL 并附加时间戳；没有产物时不建目录，日志名与目录名一致。
        namespace stdfs = std::filesystem;
        std::error_code ec;
        char stamp[32] = {};
        {
            std::time_t now = std::time(nullptr);
            std::tm tm_buf{};
            localtime_s(&tm_buf, &now);
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H_%M_%S", &tm_buf);
        }
        const std::string base = "build_" + std::to_string(want_index) + "_" + stamp;
        const stdfs::path fail_root = stdfs::path("dist") / "FAIL";
        stdfs::create_directories(fail_root, ec);
        // 舞台目录里有东西 ⇒ 说明构建出了产物但打包或自检失败 ⇒ 整个移进 FAIL 下该次目录
        const stdfs::path stage = stdfs::path("build") / "package_stage";
        const stdfs::path log_path2 = stdfs::path(log);
        bool produced = false;
        if (stdfs::is_directory(stage, ec)) {
            for (stdfs::directory_iterator it(stage, ec), end; it != end; it.increment(ec)) {
                produced = true;
                break;
            }
        }
        if (produced) {
            const stdfs::path dir = fail_root / base;
            stdfs::create_directories(dir, ec);
            if (stdfs::exists(log_path2, ec)) {
                stdfs::rename(log_path2, dir / (base + ".log"), ec);
            }
            const stdfs::path moved = dir / "package_stage";
            stdfs::rename(stage, moved, ec);
            std::cout << "BUILDPKG error reason=构建或打包失败（退出码 " << rc
                      << "）⇒ 版本已回退；失败件已归档：" << (fail_root / base).string() << "\n";
        } else {
            // 什么都没产出 ⇒ **不建目录**（spec：没有 build 出任何文件就把那个构建文件夹删掉）
            const stdfs::path only_log = fail_root / (base + ".log");
            if (stdfs::exists(log_path2, ec)) {
                stdfs::rename(log_path2, only_log, ec);
            }
            std::cout << "BUILDPKG error reason=构建失败且没有产出任何文件（退出码 " << rc
                      << "）⇒ 版本已回退、未留构建目录；日志=" << only_log.string() << "\n";
        }
        return kFail;   // 终点：失败块自己**永远返回**，不许再 goto（否则会自循环）
    }

    // ④ 成功：追加进构建史（树结构）
    xrkit::core::BuildRecord rec;
    {
        std::time_t now = std::time(nullptr);
        std::tm tm_buf{};
        localtime_s(&tm_buf, &now);
        char when[32] = {};
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm_buf);
        rec.built = when;
    }
    // 构建史里的 `commit` 要的是**源提交**（不是引擎版本串）。package.ps1 已经把
    // `commit=<短 sha>` 写进产物的 version.txt，这里直接读它 —— 保证与成品里那份**同一个值**，
    // 不再各自算一遍（找不到就退回引擎版本串，绝不写空）。
    // 从成品目录读取 commit，保证与包内 version.txt 同值；读不到时退回引擎版本串。
    rec.commit = xrkit::core::version_string();
    {
        const std::filesystem::path version_txt = std::filesystem::path("dist") / want_version /
                                                  want_prerelease / std::to_string(want_index) /
                                                  "version.txt";
        std::ifstream vf(version_txt);
        std::string line;
        while (std::getline(vf, line)) {
            const std::string key = "commit=";
            if (line.rfind(key, 0) == 0) {
                std::string value = line.substr(key.size());
                while (!value.empty() && (value.back() == '\r' || value.back() == '\n')) {
                    value.pop_back();
                }
                if (!value.empty()) rec.commit = value;
                break;
            }
        }
    }
    rec.artifacts.push_back(log);
    {
        // 主交付是可直接运行的目录，成功件名确定且不带时间戳；压缩包仅用于分发。
        // 与 package.ps1 的落盘规则一致：dist\<主版本>\<标记>\<标记>.<序号>\ （只要目录）
        const std::string dir_hint = want_prerelease.empty()
            ? "dist\\" + want_version + "\\Release"
            : "dist\\" + want_version + "\\" + want_prerelease + "\\" +
                  std::to_string(want_index);
        rec.artifacts.push_back(dir_hint);   // 可直接双击跑的目录（历史版本按序号共存）
    }
    // 包落到最终目录后核对 exe_sha256：包内 exe、version.txt 与本函数计算值必须一致。
    {
        const std::filesystem::path final_dir = want_prerelease.empty()
            ? std::filesystem::path("dist") / want_version / "Release"
            : std::filesystem::path("dist") / want_version / want_prerelease /
                  std::to_string(want_index);
        const std::filesystem::path final_exe = final_dir / "xrkit_app.exe";
        const std::filesystem::path final_txt = final_dir / "version.txt";
        std::string sha_error;
        const std::string landed_sha = xrkit::core::sha256_file(final_exe.string(), sha_error);
        if (landed_sha.empty() || landed_sha != pkg_sha) {
            std::cout << "BUILDPKG error reason=包内 exe 的 sha256 与构建产物不一致（" 
                      << (landed_sha.empty() ? sha_error : landed_sha) << " vs " << pkg_sha
                      << "）⇒ 包不可信\n";
            rc = 1;
            goto fail_archive;
        }
        // 不再改写 version.txt，避免杀软占用导致 rename 失败；改为只读核对 exe 与 version.txt
        std::ifstream in(final_txt);
        if (!in) {
            rc = 1;
            goto fail_archive;
        }
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string key = "exe_sha256=";
        const size_t at = text.find(key);
        if (at == std::string::npos) {
            std::cout << "BUILDPKG error reason=包内 version.txt 没有 exe_sha256=（package.ps1 没写？）\n";
            rc = 1;
            goto fail_archive;
        }
        const size_t eol = text.find_first_of("\r\n", at);
        const std::string got = text.substr(at + key.size(),
                                            (eol == std::string::npos ? text.size() : eol) -
                                                (at + key.size()));
        if (got != landed_sha) {
            std::cout << "BUILDPKG error reason=version.txt 的 exe_sha256=「" << got
                      << "」≠ 包内 exe 的 sha256「" << landed_sha << "」\n";
            rc = 1;
            goto fail_archive;
        }
    }

    store.append(want_version, want_prerelease, want_index, rec);
    // P-806：产物落地并校验后才同时推进 current 与 tree，失败路径不会走到这里。
    store.current_version = want_version;
    store.current_prerelease = want_prerelease;
    store.current_index = want_index;
    if (!xrkit::core::save_version_store(store_path, store, err)) {
        std::cout << "BUILDPKG error reason=写构建史失败：" << err << "\n";
        return kFail;
    }
    std::cout << "BUILDPKG ok version=" << full << " index=" << want_index << " log=" << log << "\n";
    return kOk;
}

}  // namespace xrkit_cli
