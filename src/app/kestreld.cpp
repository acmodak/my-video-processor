// SPDX-License-Identifier: GPL-3.0-or-later
// kestreld: the Kestrel video processor service.
#include "app/engine.hpp"
#include "control/control_socket.hpp"
#include "core/log.hpp"
#include "core/realtime.hpp"

#ifdef KESTREL_WITH_FFMPEG
#include "io/source.hpp"
#include "io/spdif.hpp"
extern "C" {
#include <libavformat/avformat.h>
#include <malloc.h>
}
#endif

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

using namespace kestrel;

static Engine *g_engine = nullptr;

static void on_signal(int)
{
    if (g_engine)
        g_engine->stop();
}

#ifdef KESTREL_WITH_FFMPEG
// Test helper: pack a file's audio track as IEC 61937 (what goes to the receiver).
static int pack_audio(const char *in, const char *out)
{
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, in, nullptr, nullptr) < 0 || avformat_find_stream_info(fmt, nullptr) < 0)
        return 1;
    int ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    SpdifPacker pk;
    if (ai < 0 || !pk.open(fmt->streams[ai]->codecpar)) {
        std::fprintf(stderr, "no audio track that can be passed through\n");
        avformat_close_input(&fmt);
        return 1;
    }
    FILE *f = std::fopen(out, "wb");
    AVPacket *p = av_packet_alloc();
    std::vector<uint8_t> buf;
    size_t total = 0;
    int packets = 0;
    while (av_read_frame(fmt, p) >= 0) {
        if (p->stream_index == ai && pk.pack(p, buf)) {
            std::fwrite(buf.data(), 1, buf.size(), f);
            total += buf.size();
            packets++;
            buf.clear();
        }
        av_packet_unref(p);
    }
    av_packet_free(&p);
    std::fclose(f);
    const auto &sf = pk.format();
    double secs = double(total) / (2.0 * sf.channels * sf.rate);
    std::printf("%s: %d packets -> %zu bytes, %d Hz x %d ch = %.3f s\n", sf.codec.c_str(), packets, total,
                sf.rate, sf.channels, secs);
    avformat_close_input(&fmt);
    return 0;
}
#endif

static void usage()
{
    std::fprintf(stderr,
                 "kestreld - real-time HDR video processor\n\n"
                 "usage: kestreld [options]\n"
                 "  -c, --config FILE      settings (JSON); default /etc/kestrel/kestrel.json\n"
                 "  -i, --input SPEC       testpattern | patterns:NAME | file:PATH | decklink[:N]\n"
                 "                         | v4l2[:/dev/videoN] | kodi (hosted) | kodi:SOCKET (sway)\n"
                 "                         | testcapture[:START-END] (test: live, no frames START..END s)\n"
                 "  -o, --output SPEC      display[:N] | window | y4m:PATH | null | null-paced\n"
                 "  -n, --frames N         stop after N output frames\n"
                 "  -s, --set JSON         settings patch, e.g. '{\"interp\":{\"enabled\":true}}'\n"
                 "      --socket PATH      control socket (default /run/kestrel/kestreld.sock, '' = off)\n"
                 "      --gpu NAME         Vulkan device name to use\n"
                 "      --no-software      refuse software Vulkan drivers\n"
                 "      --no-realtime      keep every thread at normal priority\n"
                 "      --cpu-latency-us N CPU wake-up limit while showing a picture\n"
                 "                         (default 50; 'off' = no limit)\n"
                 "  -V, --version          print the version and exit\n"
                 "  -v, --verbose          debug logging\n"
                 "      --print-settings   print the effective settings and exit\n"
                 "      --tap STAGE:PATH[@N]  save a debug capture after N frames (working, synth,\n"
                 "                         synthset, flow, final; see docs/debugging.md)\n");
}

int main(int argc, char **argv)
{
    std::string config = "/etc/kestrel/kestrel.json";
    std::string socket_path = "/run/kestrel/kestreld.sock";
    std::string input, output, patch;
    int frames = -1;
    bool verbose = false, print = false;
    EngineOptions eo;
    install_ffmpeg_log();

    // Keep big per-frame and per-pair buffers (motion fields, flow images,
    // RIFE tensors: several MB each, freed every pair) in the heap and don't
    // trim it. With glibc's defaults, freeing them unmapped memory (a whole
    // 64 MB arena heap, or an mmap chunk) 1-4 ms at a time under mmap_lock,
    // which made ~1.5 late refreshes/s at TensorRT 960.
    mallopt(M_MMAP_THRESHOLD, 256 << 20);
    mallopt(M_TRIM_THRESHOLD, 1024 << 20);

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", a.c_str());
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "-c" || a == "--config") config = next();
        else if (a == "-i" || a == "--input") input = next();
        else if (a == "-o" || a == "--output") output = next();
        else if (a == "-n" || a == "--frames") frames = std::stoi(next());
        else if (a == "-s" || a == "--set") patch = next();
        else if (a == "--socket") socket_path = next();
        else if (a == "--gpu") eo.gpu_name = next();
        else if (a == "--no-software") eo.allow_software_gpu = false;
        else if (a == "--no-realtime") set_realtime_enabled(false);
        else if (a == "--cpu-latency-us") {
            std::string v = next();
            eo.cpu_latency_us = v == "off" ? -1 : std::max(0, std::stoi(v));
        }
        else if (a == "-v" || a == "--verbose") verbose = true;
        else if (a == "--print-settings") print = true;
        else if (a == "--tap") {
            // STAGE:PATH[@N]  e.g. synthset:/tmp/s@30
            std::string v = next();
            auto colon = v.find(':'), at = v.rfind('@');
            if (colon == std::string::npos) { usage(); return 1; }
            eo.tap_stage = v.substr(0, colon);
            eo.tap_path = v.substr(colon + 1, at == std::string::npos || at < colon ? std::string::npos : at - colon - 1);
            if (at != std::string::npos && at > colon) eo.tap_after = std::stoll(v.substr(at + 1));
        }
#ifdef KESTREL_WITH_FFMPEG
        else if (a == "--pack-audio" && i + 2 < argc) return pack_audio(argv[i + 1], argv[i + 2]);
#endif
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (a == "-V" || a == "--version") {
            std::string capture;
#ifdef KESTREL_WITH_DECKLINK
            capture += "DeckLink";
#endif
#ifdef KESTREL_WITH_V4L2
            capture += capture.empty() ? "V4L2" : ", V4L2";
#endif
            std::printf("kestreld %s (capture: %s)\n", KESTREL_VERSION, capture.empty() ? "none" : capture.c_str());
            return 0;
        }
        else { usage(); return 1; }
    }

    Settings s;
    std::string err;
    if (!config.empty()) {
        if (load_settings(config, s, &err))
            KLOGI("main", "settings from %s", config.c_str());
        else
            KLOGW("main", "%s (using defaults)", err.c_str());
    }
    eo.config_path = config;

    // Command-line overrides.
    if (!input.empty()) {
        if (input == "testpattern") s.input.source = "testpattern";
        else if (input.rfind("testcapture", 0) == 0) { // testcapture[:START-END]: a live input with a signal gap
            s.input.source = "testcapture";
            s.input.path = input.size() > 12 ? input.substr(12) : std::string();
        }
        else if (input.rfind("patterns:", 0) == 0) { s.input.source = "patterns"; s.input.pattern = input.substr(9); }
        else if (input.rfind("file:", 0) == 0) { s.input.source = "file"; s.input.path = input.substr(5); }
        else if (input.rfind("decklink", 0) == 0) {
            s.input.source = "decklink";
            if (input.size() > 9) s.input.decklink_device = std::stoi(input.substr(9));
        } else if (input.rfind("v4l2", 0) == 0) {
            s.input.source = "v4l2";
            if (input.size() > 5) s.input.v4l2_device = input.substr(5);
        } else if (input.rfind("kodi", 0) == 0) {
            s.input.source = "kodi";
            if (input.size() > 5) { // kodi:SOCKET = a headless sway's output (the older way)
                s.input.kodi_host = "sway";
                s.input.kodi_display = input.substr(5);
            }
        } else { std::fprintf(stderr, "bad --input\n"); return 1; }
    }
    if (!output.empty()) {
        if (output.rfind("display", 0) == 0) {
            s.output.sink = "display";
            if (output.size() > 8) s.output.display_index = std::stoi(output.substr(8));
        } else if (output.rfind("y4m:", 0) == 0) { s.output.sink = "y4m"; s.output.path = output.substr(4); }
        else if (output == "null") s.output.sink = "null";
        else if (output == "null-paced") s.output.sink = "null-paced";
        else if (output == "window") s.output.sink = "window";
        else { std::fprintf(stderr, "bad --output\n"); return 1; }
    }
    if (frames >= 0)
        s.output.max_frames = frames;
    if (!patch.empty()) {
        try {
            s = merge_settings(s, nlohmann::json::parse(patch));
        } catch (const std::exception &e) {
            std::fprintf(stderr, "bad --set: %s\n", e.what());
            return 1;
        }
    }
    if (verbose)
        s.log_level = "debug";
    for (auto &f : s.sanitize())
        KLOGW("main", "setting %s was out of range and was corrected", f.c_str());
    if (print) {
        std::printf("%s\n", nlohmann::json(s).dump(2).c_str());
        return 0;
    }

    Engine engine(s, eo);
    g_engine = &engine;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    if (!engine.init()) {
        KLOGE("main", "initialisation failed");
        return 1;
    }

    ControlServer ctl;
    if (!socket_path.empty())
        ctl.start(socket_path, [&](const nlohmann::json &req) { return engine.handle(req); });

    int rc = engine.run();
    flush_log();
    ctl.stop();
    return rc;
}
