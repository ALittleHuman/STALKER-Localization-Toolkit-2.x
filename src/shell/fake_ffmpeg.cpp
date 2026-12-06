// 离屏自检使用的假 ffmpeg。
// 模拟 -encoders、ffprobe JSON 和转码输出，用于验证进度、取消和进程清理。
// 支持通过 XRKIT_FAKE_FFMPEG_MODE=loop 进入持续输出模式。
// 仅作为构建产物，不进入发行包。

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

void emit(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}

const char* kProbeInfo =
    "Input #0, ogg, from 'IN.ogm':\n"
    "  Duration: 00:00:01.00, start: 0.000000, bitrate: 373 kb/s\n"
    "  Stream #0:0: Video: theora, yuv444p, 320x240 [SAR 1:1 DAR 4:3], 25 fps, 25 tbr, 25 tbn\n"
    "  Stream #0:1: Audio: vorbis, 44100 Hz, mono, fltp, 80 kb/s\n";

const char* kEncoders =
    "Encoders:\n"
    " V..... = Video\n"
    " A..... = Audio\n"
    " S..... = Subtitle\n"
    " ------\n"
    " V....D libtheora            libtheora (Theora)\n"
    " V....D libxvid              libxvid (Xvid)\n"
    " V....D mpeg4                MPEG-4 part 2\n"
    " A....D libvorbis            libvorbis (Vorbis)\n";

const char* kProbeJson =
    "{\"streams\":[{\"index\":0,\"codec_name\":\"theora\",\"codec_type\":\"video\","
    "\"width\":640,\"height\":480,\"avg_frame_rate\":\"25/1\",\"bit_rate\":\"800000\"},"
    "{\"index\":1,\"codec_name\":\"vorbis\",\"codec_type\":\"audio\",\"sample_rate\":\"44100\","
    "\"channels\":2,\"bit_rate\":\"128000\"}],"
    "\"format\":{\"filename\":\"OUT.ogm\",\"format_name\":\"ogg\",\"duration\":\"10.000000\","
    "\"size\":\"1048576\"}}\n";

bool has_flag(const std::vector<std::string>& args, const char* needle) {
    for (const std::string& arg : args) {
        if (arg == needle) return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    // -version 独立处理，避免被当成输出路径。
    if (has_flag(args, "-version")) {
        const char* banner = "ffmpeg version 7.1.5 Copyright (c) 2000-2026 fake-fixture\n";
        std::fwrite(banner, 1, std::strlen(banner), stdout);
        std::fflush(stdout);
        return 0;
    }
    // -i 独立处理，只打印信息并返回 1，避免把输入文件当成输出。
    if (has_flag(args, "-i") && !has_flag(args, "-f")) {
        // 测试用：`XRKIT_FAKE_FFMPEG_I_DELAY_MS` 造"探针在跑"的并发窗口
        if (const char* delay = std::getenv("XRKIT_FAKE_FFMPEG_I_DELAY_MS")) {
            const int ms = std::atoi(delay);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
        std::fwrite(kProbeInfo, 1, std::strlen(kProbeInfo), stderr);
        std::fflush(stderr);
        return 1;
    }
    if (has_flag(args, "-encoders")) {
        std::fwrite(kEncoders, 1, std::strlen(kEncoders), stdout);
        std::fflush(stdout);
        return 0;
    }
    if (has_flag(args, "-print_format")) {
        std::fwrite(kProbeJson, 1, std::strlen(kProbeJson), stdout);
        std::fflush(stdout);
        return 0;
    }

    // 转码：输出 = 最后一个参数（`plan_transcode` 的形态：… -f ogg <输出>）
    const std::string output = args.empty() ? std::string() : args.back();
    if (!output.empty()) {
        std::ofstream out(output, std::ios::binary | std::ios::trunc);
        out << "fake-ogm";
        out.flush();
    }
    const char* mode = std::getenv("XRKIT_FAKE_FFMPEG_MODE");
    const bool loop = mode != nullptr && std::strcmp(mode, "loop") == 0;
    if (mode != nullptr && std::strcmp(mode, "fail") == 0) {
        emit("boom-invalid-input: fake ffmpeg refuses this file\n");
        return 3;
    }
    char line[160];
    for (int tick = 1; loop || tick <= 8; ++tick) {
        const int centis = tick * 25;  // 每跳 0.25 秒
        std::snprintf(line, sizeof(line),
                      "frame=%d fps=25 q=0.0 size=0kB time=00:00:%02d.%02d bitrate=0.0kbits/s\n",
                      tick, centis / 100, centis % 100);
        emit(line);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    return 0;
}
