#include "xrkit/core/atomic_write.h"

#include "xrkit/core/path.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

namespace xrkit::core {
namespace {

namespace stdfs = std::filesystem;

// 流式哈希：写入时顺带计算 FNV-1a 64 位校验。
// 这里只用于发现自身写路径错误，不用于对抗性校验。
// 字节数另有独立校验；需要逐字节确认时使用 WriteVerify::Readback。
constexpr uint64_t kFnvOffset = 14695981039346656037ULL;   // FNV-1a 64 位 basis
constexpr uint64_t kFnvPrime = 1099511628211ULL;

uint64_t fnv1a(const uint8_t* p, size_t n, uint64_t h = kFnvOffset) {
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= kFnvPrime;
    }
    return h;
}

// 分片大小：与 `ofstream` 的缓冲无关（我们显式分片写，为了"边写边算"能落在同一遍循环里）。
// 1 MiB 是"每次 write 的调用次数"与"栈外缓冲区大小"之间的折中。
constexpr size_t kChunk = 1u << 20;

// 探针是**进程级**的，但只在显式设置时非空（默认零注入）。
WriteProbe g_write_probe;

// 删除临时文件；Windows 上句柄未释放时可能短暂失败，因此进行短重试。
// 最终失败必须写入 error，不能静默留下临时文件。
bool remove_with_retry(const stdfs::path& p, std::string& error) {
    std::error_code ec;
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (stdfs::remove(p, ec)) return true;      // 删掉了
        if (!stdfs::exists(p, ec)) return true;     // 本来就不在（幂等）
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::error_code last_ec;
    stdfs::remove(p, last_ec);
    if (stdfs::exists(p, last_ec)) {
        error += std::string(error.empty() ? "" : "；") + "清临时文件失败：" +
                 (last_ec ? last_ec.message() : std::string("仍存在"));
        return false;
    }
    return true;
}

}  // namespace

WriteProbe set_write_probe(const WriteProbe& probe) {
    const WriteProbe old = g_write_probe;
    g_write_probe = probe;
    return old;
}

bool is_windows_reserved_name(const std::string& utf8_name) {
    // 只检查主名，不区分大小写；CON.txt、con、Com1.log 非法，console.txt、CON_X、COM0 合法。
    std::string stem = utf8_name;
    const size_t dot = stem.find('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    // 去掉可能存在的尾随空格（Windows 会把 `CON ` 也当设备名）
    while (!stem.empty() && (stem.back() == ' ' || stem.back() == '\t')) stem.pop_back();
    if (stem.empty()) return false;
    std::string upper;
    upper.reserve(stem.size());
    for (char ch : stem) {
        upper.push_back(static_cast<char>(::toupper(static_cast<unsigned char>(ch))));
    }
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL" ||
        upper == "CONIN$" || upper == "CONOUT$") {
        return true;
    }
    if (upper.size() == 4 && (upper.compare(0, 3, "COM") == 0 || upper.compare(0, 3, "LPT") == 0)) {
        return upper[3] >= '1' && upper[3] <= '9';
    }
    return false;
}

bool write_file_atomic(const std::string& path, const std::vector<uint8_t>& data, bool atomic,
                       std::string& error, WriteVerify verify) {
    error.clear();
    const stdfs::path target = path_from_utf8(path);
    // 先拦截 Windows 保留设备名，避免内容被设备吞掉而调用方误以为写入成功。
    {
        const std::filesystem::path leaf_path = target.filename();
        const std::string leaf = leaf_path.empty() ? std::string() : path_to_utf8(leaf_path);
        if (is_windows_reserved_name(leaf)) {
            error = "Windows 保留设备名，不能作为文件名：" + leaf +
                    "（写入会被设备吞掉、内容静默丢失；请改名，例如前面加下划线）";
            return false;
        }
    }
    std::error_code ec;
    const stdfs::path dir = target.parent_path();
    if (!dir.empty()) {
        stdfs::create_directories(dir, ec);
        if (ec) {
            error = "建目录失败：" + ec.message();
            return false;
        }
    }
    // 临时文件路径保持原生宽字符串；不要经 Path::string() 窄化。
    // 使用 += L".part" 保留宽字符路径。
    stdfs::path temp = target;
    if (atomic) temp += L".part";

    // 内存里那份数据的哈希：**一次**算完，之后零额外 I/O。
    // `tamper_expected_hash` 只改**比对用的期望值**（自检注入；默认 0 = 不注入）——
    // 真实输出一个字节都不动，所以"没写对就不 rename / 清 `.part`"能被老实观测到。
    uint64_t expect_hash = fnv1a(data.data(), data.size());
    if (atomic && verify == WriteVerify::Streamed && g_write_probe.tamper_expected_hash != 0) {
        expect_hash = g_write_probe.tamper_expected_hash;
    }

    // ── 写（**边写边算**：写出的同一遍字节喂进哈希，同时数实际写出字节数）──
    uint64_t written = 0;
    uint64_t got_hash = kFnvOffset;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "打不开输出文件";
            return false;
        }
        bool io_bad = false;
        for (size_t off = 0; off < data.size();) {
            const size_t n = (std::min)(kChunk, data.size() - off);
            out.write(reinterpret_cast<const char*>(data.data() + off),
                      static_cast<std::streamsize>(n));
            if (!out) {
                io_bad = true;
                break;
            }
            got_hash = fnv1a(data.data() + off, n, got_hash);
            written += n;
            off += n;
        }
        out.close();
        // 流状态不可完全信任，实际判据是写出字节数和内容哈希。
        if (io_bad || !out) {
            error = "写盘失败（磁盘满/被占用）：实写 " + std::to_string(written) + " / 应写 " +
                    std::to_string(data.size()) + " 字节";
            if (atomic) remove_with_retry(temp, error);
            return false;
        }
    }

    if (!atomic) return true;

    // 记录本次实际使用的校验档位；该记录与校验结果无关。
    if (g_write_probe.record != nullptr) g_write_probe.record(path, verify);

    // 测试探针：模拟磁盘层短写；默认未设置，生产环境不注入。
    if (g_write_probe.truncate_temp_file != nullptr) {
        g_write_probe.truncate_temp_file(path_to_utf8(temp));
    }

    // 测试探针：读回校验前修改临时文件；只在 Readback 模式触发。
    if (verify == WriteVerify::Readback && g_write_probe.tamper_temp_file != nullptr) {
        g_write_probe.tamper_temp_file(path_to_utf8(temp));
    }

    if (verify == WriteVerify::Readback) {
        // ── 读回逐字节复核（`WriteVerify::Readback`）──
        // 写盘被截断（磁盘满、被占用）只在**读回**时看得见；这条路的判据不靠哈希。
        std::vector<uint8_t> back;
        {
            std::ifstream in(temp, std::ios::binary);
            if (!in) {
                error = "复核读不回临时文件";
                remove_with_retry(temp, error);
                return false;
            }
            back.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }   // 先关闭句柄，再删除临时文件
        if (back.size() != data.size() ||
            (data.size() != 0 && std::memcmp(back.data(), data.data(), data.size()) != 0)) {
            // 逐条原因：长度对不上要给两个数，长度一样就是内容不同。
            if (back.size() != data.size()) {
                error = "复核不一致（临时文件 " + std::to_string(back.size()) + " 字节 ≠ 待写 " +
                        std::to_string(data.size()) + " 字节）";
            } else {
                error = "复核不一致（临时文件与待写内容不同）";
            }
            remove_with_retry(temp, error);
            return false;
        }
    } else {
        // ── 默认：流式哈希自校验（零额外 I/O）──
        if (written != data.size()) {
            error = "自校验不一致（实写 " + std::to_string(written) + " 字节 ≠ 待写 " +
                    std::to_string(data.size()) + " 字节）";
            remove_with_retry(temp, error);
            return false;
        }
        if (got_hash != expect_hash) {
            error = "自校验不一致（写出的字节哈希与待写内容不同）";
            remove_with_retry(temp, error);
            return false;
        }
        // 写后检查落点大小，捕获磁盘层短写。
        // 本档没有 fsync，只检测并报错，不承诺断电或崩溃场景。
        std::error_code size_ec;
        const std::uintmax_t on_disk = stdfs::file_size(temp, size_ec);
        if (size_ec) {
            error = "自校验失败（读不出落点大小：" + size_ec.message() +
                    "；本档未 flush，不承诺断电场景）";
            remove_with_retry(temp, error);
            return false;
        }
        if (on_disk != static_cast<std::uintmax_t>(data.size())) {
            error = "自校验不一致（落点 " + std::to_string(on_disk) + " 字节 ≠ 待写 " +
                    std::to_string(data.size()) +
                    " 字节；本档未 flush，**不承诺断电场景**）";
            remove_with_retry(temp, error);
            return false;
        }
    }

    // 同盘 rename：原文件保留或由新文件完整替换。
    stdfs::rename(temp, target, ec);
    if (ec) {
        error = "替换目标文件失败：" + ec.message();
        remove_with_retry(temp, error);
        return false;
    }
    return true;
}

}  // namespace xrkit::core
