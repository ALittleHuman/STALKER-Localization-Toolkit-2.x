#include "xrkit/engine/video/ffmpeg.h"

#include "xrkit/engine/process/run.h"

#include "xrkit/core/runtime.h"

#include "probe_decls.h"

#include "xrkit/core/path.h"
#include "xrkit/core/theme.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <chrono>
#include <mutex>
#include <map>

namespace xrkit::engine::video {
namespace {

namespace stdfs = std::filesystem;

bool is_file(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return stdfs::is_regular_file(core::path_from_utf8(path), ec);
}

std::string join_exe(const std::string& app_dir, const char* name) {
    if (app_dir.empty()) return name;
    std::string base = app_dir;
    if (base.back() != '/' && base.back() != '\\') base += '/';
    return base + name;
}

}  // namespace

FfmpegPaths find_ffmpeg(const std::string& app_dir, const FfmpegConfig& config) {
    FfmpegPaths out;
    // 配置中的路径必须实际存在才算数。
    const bool manual_ffmpeg = is_file(config.path);
    const bool manual_probe = is_file(config.probe);
    const std::string local_ffmpeg = join_exe(app_dir, "ffmpeg.exe");
    const std::string local_probe = join_exe(app_dir, "ffprobe.exe");
    // 查找顺序：配置中的显式路径 → runtime 路由 → 程序根目录 → bin 目录。
    // 不搜索 PATH。程序根目录优先于 bin，历史包和手动放置的 exe 仍可使用。
    const xrkit::core::RuntimeDep rt_ffmpeg = xrkit::core::resolve_runtime_dep(
        app_dir, "ffmpeg", "bin/ffmpeg.exe", "bin/ffmpeg.exe");
    const xrkit::core::RuntimeDep rt_probe = xrkit::core::resolve_runtime_dep(
        app_dir, "ffprobe", "bin/ffprobe.exe", "bin/ffprobe.exe");
    const std::string bin_ffmpeg = join_exe(app_dir, "bin/ffmpeg.exe");
    const std::string bin_probe = join_exe(app_dir, "bin/ffprobe.exe");
    const bool local_ffmpeg_ok = is_file(local_ffmpeg);
    const bool local_probe_ok = is_file(local_probe);
    const bool bin_ffmpeg_ok = is_file(bin_ffmpeg);
    const bool bin_probe_ok = is_file(bin_probe);

    if (manual_ffmpeg) {
        out.ffmpeg = config.path;
        out.ffmpeg_from_config = true;
    } else if (!rt_ffmpeg.path.empty() &&
               rt_ffmpeg.source != xrkit::core::RuntimeSource::AppDefault) {
        // runtime 路由优先
        out.ffmpeg = rt_ffmpeg.path;
    } else if (local_ffmpeg_ok) {
        out.ffmpeg = local_ffmpeg;  // 自动找到的路径不写回配置
    } else if (bin_ffmpeg_ok) {
        out.ffmpeg = bin_ffmpeg;
    }
    if (manual_probe) {
        out.ffprobe = config.probe;
        out.ffprobe_from_config = true;
    } else if (!rt_probe.path.empty() &&
               rt_probe.source != xrkit::core::RuntimeSource::AppDefault) {
        out.ffprobe = rt_probe.path;   // runtime 路由结果
    } else if (local_probe_ok) {
        out.ffprobe = local_probe;
    } else if (bin_probe_ok) {
        out.ffprobe = bin_probe;
    }
    out.found = !out.ffmpeg.empty();
    out.has_probe = !out.ffprobe.empty();
    // 取一次 ffmpeg -version 作为版本判断输入；启动失败只使 version 为空，不影响 found。
    if (out.found) {
        // 版本探测按路径、大小和写入时间做进程内缓存，每个进程只探测一次。
        static std::mutex cache_mutex;
        static std::map<std::string, std::string> version_cache;
        // 两次文件系统调用分别使用 error_code，避免错误状态互相覆盖。
        std::error_code stamp_ec;
        std::error_code size_ec;
        const auto stamp = std::filesystem::last_write_time(core::path_from_utf8(out.ffmpeg), stamp_ec);
        const auto bytes = std::filesystem::file_size(core::path_from_utf8(out.ffmpeg), size_ec);
        const std::string cache_key = out.ffmpeg + "|" + std::to_string(size_ec ? 0 : bytes) + "|" +
                                     std::to_string(stamp_ec ? 0 : static_cast<long long>(stamp.time_since_epoch().count()));
        {
            std::lock_guard<std::mutex> guard(cache_mutex);
            const auto hit = version_cache.find(cache_key);
            if (hit != version_cache.end()) {
                out.version = hit->second;
                return out;
            }
        }
        process::RunOptions run_options;
        run_options.program = out.ffmpeg;
        run_options.args = {"-hide_banner", "-version"};
        std::string captured;
        run_options.on_stdout = [&captured](const std::string& line) {
            if (captured.size() < 512) captured += line + "\n";
        };
        // 外部 exe 的版本探测必须有超时，避免坏文件让 UI 线程挂起。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        run_options.should_stop = [deadline] {
            return std::chrono::steady_clock::now() > deadline;
        };
        const process::RunResult rr = process::run(run_options);
        // 取消/超时 ⇒ 半截 stdout 不算版本（下一轮会重试；失败也不入缓存）
        if (rr.started && !rr.cancelled && !rr.cancel_timeout && !captured.empty()) {
            out.version = captured;
        }
        // 失败或空结果不写入缓存，避免一次临时故障影响整个进程生命周期。
        if (!out.version.empty()) {
            std::lock_guard<std::mutex> guard(cache_mutex);
            version_cache[cache_key] = out.version;
        }
    }
    return out;
}

FfmpegPaths find_ffmpeg_default() {
    FfmpegConfig config;
    config.path = core::load_user_value("ffmpeg", "path");
    config.probe = core::load_user_value("ffmpeg", "probe");
    return find_ffmpeg(core::app_dir(), config);
}

int major_version(const std::string& version_output) {
    // 认这些形态：`ffmpeg version 7.1-essentials_build`、`ffmpeg version n8.0`、
    // `ffmpeg version 8.0.1 Copyright`。取 "version" 之后的第一串数字。
    const std::string lowered_text = [&version_output] {
        std::string text = version_output;
        for (char& c : text) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        return text;
    }();
    size_t pos = lowered_text.find("version");
    if (pos == std::string::npos) return -1;
    pos += 7;
    while (pos < lowered_text.size() &&
           !std::isdigit(static_cast<unsigned char>(lowered_text[pos]))) {
        // 跳过空白、'n'、'v' 之类的修饰（`version n8.0`）
        if (std::isalpha(static_cast<unsigned char>(lowered_text[pos])) == 0 &&
            std::isspace(static_cast<unsigned char>(lowered_text[pos])) == 0 &&
            lowered_text[pos] != '-') {
            break;
        }
        ++pos;
    }
    if (pos >= lowered_text.size() ||
        std::isdigit(static_cast<unsigned char>(lowered_text[pos])) == 0) {
        return -1;
    }
    int value = 0;
    while (pos < lowered_text.size() &&
           std::isdigit(static_cast<unsigned char>(lowered_text[pos])) != 0) {
        value = value * 10 + (lowered_text[pos] - '0');
        ++pos;
    }
    return value;
}

bool version_rejected(const std::string& version_output) {
    // 8.6：8.x 的 theora 编码器对 STALKER OGM 有 bug ⇒ 显式拒绝
    // 认不出版本或主版本为 8 时拒绝（fail-closed）。
    const int major = major_version(version_output);
    return major < 0 || major == 8;
}

const FfmpegPaths& FfmpegLocator::ensure() {
    if (state_ != ProbeState::NotProbed) return paths_;  // 惰性：探过一次就不再来
    ++probe_count_;
    FfmpegConfig config;
    config.path = core::load_user_value("ffmpeg", "path");
    config.probe = core::load_user_value("ffmpeg", "probe");
    paths_ = find_ffmpeg(app_dir_.empty() ? core::app_dir() : app_dir_, config);
    // 8.2：**失败也置位** —— 否则"没找到"这个结论不会被记住，每点一次按钮重弹一次窗
    state_ = paths_.found ? ProbeState::Found : ProbeState::Missing;
    return paths_;
}

bool FfmpegLocator::set_manual(const std::string& ffmpeg, const std::string& ffprobe,
                               std::string& error) {
    error.clear();
    if (!is_file(ffmpeg)) {
        error = "指定的 ffmpeg 不存在：" + ffmpeg;
        return false;
    }
    if (!ffprobe.empty() && !is_file(ffprobe)) {
        error = "指定的 ffprobe 不存在：" + ffprobe;
        return false;
    }
    // 8.7：**手动指定的**记进 user.ltx（自动找到的不写盘）
    if (!core::save_user_value("ffmpeg", "path", ffmpeg)) {
        error = "写不进 user.ltx 的 [ffmpeg] path";
        return false;
    }
    if (!ffprobe.empty() && !core::save_user_value("ffmpeg", "probe", ffprobe)) {
        error = "写不进 user.ltx 的 [ffmpeg] probe";
        return false;
    }
    invalidate();
    return true;
}

void FfmpegLocator::invalidate() { state_ = ProbeState::NotProbed; }

}  // namespace xrkit::engine::video

// 模块在编探针。
// 本模块被摘掉 ⇒ 链接失败，而不是 `status_line()` 里少报一个数字。
extern "C" const char* xrkit_engine_probe_video_tag() { return "xrkit-engine-module-video"; }

namespace xrkit::engine {
const char* probe_video() { return xrkit_engine_probe_video_tag(); }
}  // namespace xrkit::engine

