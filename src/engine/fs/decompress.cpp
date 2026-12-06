#include "xrkit/engine/fs/decompress.h"

#include <mutex>
#include <string>

#include <lz4.h>
#include <lzma.h>
#include <zlib.h>
#include <zstd.h>

#include "minilzo.h"

namespace xrkit::engine::fs {
namespace {

std::once_flag g_lzo_once;
bool g_lzo_ok = false;

void ensure_lzo() {
    std::call_once(g_lzo_once, []() { g_lzo_ok = (lzo_init() == LZO_E_OK); });
}

// 解码器内存上限：输出容量的 64 倍，最低 8 MiB，最高 256 MiB。
// 超过上限时明确报错，不依赖 bad_alloc。
constexpr uint64_t kDecoderMemLimitFloor = 8ull * 1024 * 1024;     // 8 MiB
constexpr uint64_t kDecoderMemLimitCap = 256ull * 1024 * 1024;     // 256 MiB

uint64_t decode_mem_limit(size_t out_capacity) {
    const uint64_t wanted = static_cast<uint64_t>(out_capacity) * 64ull;
    return wanted < kDecoderMemLimitFloor
               ? kDecoderMemLimitFloor
               : (wanted > kDecoderMemLimitCap ? kDecoderMemLimitCap : wanted);
}

}  // namespace

const char* compression_name(Compression c) {
    switch (c) {
        case Compression::Gzip: return "gzip";
        case Compression::Lzma: return "lzma";
        case Compression::Lzo: return "lzo";
        case Compression::Xz: return "xz";
        case Compression::Lz4: return "lz4";
        case Compression::Zstd: return "zstd";
        case Compression::Unknown: break;
    }
    return "unknown";
}

bool decompress_block(Compression comp, const uint8_t* src, size_t src_len, size_t out_capacity,
                      std::vector<uint8_t>& out, std::string& err) {
    if (out_capacity == 0 || src_len == 0) {
        err = "解压参数非法（容量或输入为 0）";
        return false;
    }
    out.assign(out_capacity, 0);

    switch (comp) {
        case Compression::Gzip: {
            uLongf dst_len = static_cast<uLongf>(out_capacity);
            const int rc = uncompress(out.data(), &dst_len, src, static_cast<uLong>(src_len));
            if (rc != Z_OK) {
                err = "zlib 解压失败（rc=" + std::to_string(rc) + "）";
                return false;
            }
            out.resize(static_cast<size_t>(dst_len));
            return true;
        }
        case Compression::Xz: {
            // 使用与块语义匹配的内存上限；超限时 liblzma 返回 LZMA_MEMLIMIT_ERROR。
            uint64_t memlimit = decode_mem_limit(out_capacity);
            size_t in_pos = 0;
            size_t out_pos = 0;
            const lzma_ret rc = lzma_stream_buffer_decode(&memlimit, 0, nullptr, src, &in_pos,
                                                          src_len, out.data(), &out_pos,
                                                          out_capacity);
            if (rc != LZMA_OK) {
                if (rc == LZMA_MEMLIMIT_ERROR) {
                    err = "xz 解码内存超过上限（块头声明的字典过大）：块声明的字典需要 " +
                          std::to_string(memlimit) + " 字节以上，上限=" +
                          std::to_string(decode_mem_limit(out_capacity)) + " 字节";
                    return false;
                }
                err = "xz 解压失败（code=" + std::to_string(static_cast<int>(rc)) + "）";
                return false;
            }
            out.resize(out_pos);
            return true;
        }
        case Compression::Lz4: {
            const int rc = LZ4_decompress_safe(reinterpret_cast<const char*>(src),
                                               reinterpret_cast<char*>(out.data()),
                                               static_cast<int>(src_len),
                                               static_cast<int>(out_capacity));
            if (rc < 0) {
                err = "lz4 块解压失败（rc=" + std::to_string(rc) + "）";
                return false;
            }
            out.resize(static_cast<size_t>(rc));
            return true;
        }
        case Compression::Zstd: {
            // zstd 使用与 xz 相同的预算，并显式设置 windowLogMax。
            const uint64_t budget = decode_mem_limit(out_capacity);
            unsigned window_log_max = 10;
            while (window_log_max < 31 && ((1ull << window_log_max) < budget)) ++window_log_max;
            ZSTD_DCtx* dctx = ZSTD_createDCtx();
            if (dctx == nullptr) {
                err = "zstd 上下文分配失败（内存不足？）";
                return false;
            }
            ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, static_cast<int>(window_log_max));
            const size_t rc = ZSTD_decompressDCtx(dctx, out.data(), out_capacity, src, src_len);
            ZSTD_freeDCtx(dctx);
            if (ZSTD_isError(rc)) {
                err = std::string("zstd 解压失败：") + ZSTD_getErrorName(rc) +
                      "（窗口上限 2^" + std::to_string(window_log_max) + " 字节）";
                return false;
            }
            out.resize(rc);
            return true;
        }
        case Compression::Lzo: {
            ensure_lzo();
            if (!g_lzo_ok) {
                err = "lzo_init 失败";
                return false;
            }
            lzo_uint dst_len = static_cast<lzo_uint>(out_capacity);
            const int rc = lzo1x_decompress_safe(src, static_cast<lzo_uint>(src_len), out.data(),
                                                 &dst_len, nullptr);
            if (rc != LZO_E_OK) {
                err = "lzo 解压失败（code=" + std::to_string(rc) + "）";
                return false;
            }
            out.resize(static_cast<size_t>(dst_len));
            return true;
        }
        case Compression::Lzma:
            // 不实现缺少样本验证的 lzma 解码。
            err = "SquashFS lzma（id=2）未实现：无样本可验证";
            return false;
        case Compression::Unknown:
            break;
    }
    err = "未知压缩 id=" + std::to_string(static_cast<unsigned>(comp));
    return false;
}

}  // namespace xrkit::engine::fs
