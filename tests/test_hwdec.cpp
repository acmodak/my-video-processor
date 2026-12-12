// SPDX-License-Identifier: GPL-3.0-or-later
// File playback through the hardware decoder. A separate binary from
// kestrel_tests: it needs FFmpeg and, to mean anything, an NVDEC GPU. Without
// one the CUDA cases are skipped (reported, not failed).
#include "core/log.hpp"
#include "core/settings.hpp"
#include "io/source.hpp"
#include "test.hpp"

#include <chrono>
#include <cstdio>
#include <string>

using namespace kestrel;

namespace {

const std::string kData = KESTREL_TEST_DATA_DIR;

bool log_has(uint64_t after, const std::string &needle)
{
    for (const LogEntry &e : recent_log(after))
        if (e.message.find(needle) != std::string::npos)
            return true;
    return false;
}

struct Played {
    int frames = 0;
    bool eof = false;
    bool pts_ascending = true;
    bool hardware = false; // the source said it decodes on the GPU
    bool audio = false;    // the sound track was opened
};

// Read the whole file as the engine would, giving up after `budget` so that a
// decoder that never hands over a frame fails instead of hanging the run.
// With `paused_audio`, the sound is decoded (to ALSA's "null" device) and held
// paused, as the engine holds it until its first picture is on screen.
Played play(const std::string &path, const std::string &hwdec, std::chrono::seconds budget,
            bool paused_audio = false)
{
    Played r;
    const uint64_t before = last_log_seq();
    AudioSettings au;
    au.device = "null";
    au.passthrough = false;
    auto src = make_ffmpeg_source(path, /*loop=*/false, paused_audio ? &au : nullptr, hwdec);
    if (!src->open())
        return r;
    if (paused_audio) {
        r.audio = src->info().has_audio;
        src->set_paused(true);
    }
    r.hardware = log_has(before, "hardware decoding: cuda");
    double last = -1e9;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        bool eof = false;
        auto f = src->read(100, &eof);
        if (f) {
            r.pts_ascending = r.pts_ascending && f->pts > last;
            last = f->pts;
            r.frames++;
        } else if (eof) {
            r.eof = true;
            break;
        }
    }
    return r;
}

bool cuda_present()
{
    const uint64_t before = last_log_seq();
    auto src = make_ffmpeg_source(kData + "/sdr_h264_1080p.mkv", false, nullptr, "cuda");
    return src->open() && log_has(before, "hardware decoding: cuda");
}

} // namespace

// 1080p 8-bit H.264 (NVDEC: NV12 on surfaces 1088 lines tall) with a TrueHD
// track, like a Blu-ray remux.
TEST(hwdec_cuda_plays_8bit_h264)
{
    const std::string clip = kData + "/sdr_h264_1080p.mkv"; // 48 frames 1920x1080 yuv420p, TrueHD 5.1
    if (!cuda_present()) {
        std::fprintf(stderr, "  skip: no CUDA decoder on this machine\n");
        return;
    }
    Played sw = play(clip, "no", std::chrono::seconds(20));
    Played hw = play(clip, "cuda", std::chrono::seconds(20));
    CHECK(sw.frames == 48);
    CHECK(sw.eof);
    CHECK(hw.hardware);
    CHECK(hw.frames == sw.frames);
    CHECK(hw.eof);
    CHECK(hw.pts_ascending);
}

// The engine keeps the sound paused until its first picture, and needs several
// frames (the tone lookahead) to make that picture. TrueHD comes in ~1200
// packets a second: a paused audio track used to fill its packet queue within
// a second, the demuxer blocked on it, and no further video ever arrived
// (Blu-ray remuxes: black screen, nothing ingested; 4K DTS-HD files played).
TEST(hwdec_cuda_8bit_h264_video_flows_while_audio_paused)
{
#ifndef KESTREL_WITH_ALSA
    std::fprintf(stderr, "  skip: built without ALSA\n");
    return;
#endif
    if (!cuda_present()) {
        std::fprintf(stderr, "  skip: no CUDA decoder on this machine\n");
        return;
    }
    const std::string clip = kData + "/sdr_h264_1080p.mkv";
    Played hw = play(clip, "cuda", std::chrono::seconds(20), /*paused_audio=*/true);
    if (!hw.audio) {
        std::fprintf(stderr, "  skip: ALSA \"null\" device not available\n");
        return;
    }
    CHECK(hw.hardware);
    CHECK(hw.frames == 48);
    CHECK(hw.eof);
    CHECK(hw.pts_ascending);
    // And the same without the hardware decoder.
    Played sw = play(clip, "no", std::chrono::seconds(20), /*paused_audio=*/true);
    CHECK(sw.frames == 48);
    CHECK(sw.eof);
}

// The 10-bit path (P010) must keep working too.
TEST(hwdec_cuda_plays_10bit_hevc)
{
    if (!cuda_present()) {
        std::fprintf(stderr, "  skip: no CUDA decoder on this machine\n");
        return;
    }
    const std::string clip = kData + "/hdr10_cut.mkv";
    Played sw = play(clip, "no", std::chrono::seconds(20));
    Played hw = play(clip, "cuda", std::chrono::seconds(20));
    CHECK(sw.frames > 0);
    CHECK(hw.hardware);
    CHECK(hw.frames == sw.frames);
    CHECK(hw.eof);
}
