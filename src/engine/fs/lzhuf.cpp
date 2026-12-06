#include "xrkit/engine/fs/lzhuf.h"
#include "xrkit/engine/fs/untrusted_limits.h"   // 统一的不可信尺寸上限


#include <algorithm>
#include <mutex>

// 参考实现，格式与 lzhuf_ref.c 头部说明一致
extern "C" {
int lzhuf_encode(const unsigned char* src, int src_len, unsigned char* dest, int dest_cap);
int lzhuf_decode(const unsigned char* src, int src_len, unsigned char* dest, int dest_cap);
int lzhuf_decode_size(const unsigned char* src, int src_len);
}

namespace xrkit::engine::fs {
namespace {

// 参考实现使用文件级静态状态，不可重入；这里用互斥锁串行化。
std::mutex g_lzhuf_mutex;

}  // namespace

std::vector<uint8_t> lzhuf_encode(const uint8_t* data, size_t size) {
    // 编码前先检查空指针、空输入和大小上限，避免分配尺寸回绕或窄化。
    constexpr size_t kMaxEncodeInputBytes = XRKIT_LZHUF_MAX_DECLARED_BYTES;
    if (data == nullptr || size == 0 || size > kMaxEncodeInputBytes) return {};
    std::lock_guard<std::mutex> lock(g_lzhuf_mutex);
    // 输出缓冲按最坏膨胀留出余量。
    std::vector<uint8_t> out(size * 2 + 64);
    const int written = ::lzhuf_encode(data, static_cast<int>(size), out.data(),
                                       static_cast<int>(out.size()));
    if (written < 0) return {};
    out.resize(static_cast<size_t>(written));
    return out;
}

bool lzhuf_decode(const uint8_t* src, size_t size, std::vector<uint8_t>& out, std::string& err) {
    out.clear();
    if (size < 4) {
        err = "LZHUF 输入不足 4 字节";
        return false;
    }
    const int declared = lzhuf_decode_size(src, static_cast<int>(size));
    // 上限来自 untrusted_limits.h。
    if (declared <= 0 ||
        static_cast<uint64_t>(declared) > XRKIT_LZHUF_MAX_DECLARED_BYTES) {
        err = "LZHUF 声明长度非法（" + std::to_string(declared) + "）";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_lzhuf_mutex);
    out.resize(static_cast<size_t>(declared));
    const int written = ::lzhuf_decode(src, static_cast<int>(size), out.data(), declared);
    if (written < 0) {
        out.clear();
        err = "LZHUF 解码失败";
        return false;
    }
    out.resize(static_cast<size_t>(written));
    return true;
}

}  // namespace xrkit::engine::fs
