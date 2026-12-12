// SPDX-License-Identifier: GPL-3.0-or-later
// File player: FFmpeg demux + decode, audio to ALSA, frames mapped into
// libplacebo with pl_map_avframe (HDR10, HLG and Dolby Vision metadata included).
//
// Threads: demux -> {video decode -> frame queue}, {audio decode -> sink}.
// Subtitle packets are decoded on the demux thread (cheap) into a renderer
// the present lane asks for the current image.
// Hardware decoding (input.hwdec): CUDA, VA-API, Vulkan, or V4L2 request
// (RK3588 and other ARM boards; needs an FFmpeg built with it). Decoded
// frames are copied to memory and uploaded; Rockchip's packed 10-bit output
// (nv15, nv20) is unpacked to p010 / p210 on the way.
#include "core/log.hpp"
#include "core/realtime.hpp"
#include "io/audio.hpp"
#include "io/source.hpp"
#include "io/spdif.hpp"
#include "io/v4l2_format.hpp"

extern "C" {
#include <iterator>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libavutil/log.h>
}
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace kestrel {

namespace {

// Rockchip's packed 10-bit formats, which only FFmpeg builds with the V4L2
// request decoders know (so they are looked up by name): nv15 -> p010,
// nv20 -> p210. libplacebo cannot upload 4-samples-in-5-bytes data.
// Returns nullptr for every other format.
AVFrame *unpack_rockchip_10bit(const AVFrame *f, bool *failed)
{
    *failed = false;
    const char *name = av_get_pix_fmt_name(AVPixelFormat(f->format));
    if (!name)
        return nullptr;
    const bool nv15 = !std::strcmp(name, "nv15"), nv20 = !std::strcmp(name, "nv20");
    if (!nv15 && !nv20)
        return nullptr;
    const AVPixelFormat to = av_get_pix_fmt(nv15 ? "p010le" : "p210le");
    AVFrame *o = av_frame_alloc();
    o->format = to;
    o->width = f->width;
    o->height = f->height;
    if (to == AV_PIX_FMT_NONE || av_frame_get_buffer(o, 0) < 0 || av_frame_copy_props(o, f) < 0) {
        av_frame_free(&o);
        *failed = true;
        return nullptr;
    }
    const int crows = nv15 ? (f->height + 1) / 2 : f->height;
    const size_t csamples = size_t((f->width + 1) / 2) * 2;
    for (int y = 0; y < f->height; y++)
        unpack_packed10(f->data[0] + size_t(y) * f->linesize[0], size_t(f->width),
                        reinterpret_cast<uint16_t *>(o->data[0] + size_t(y) * o->linesize[0]));
    for (int y = 0; y < crows; y++)
        unpack_packed10(f->data[1] + size_t(y) * f->linesize[1], csamples,
                        reinterpret_cast<uint16_t *>(o->data[1] + size_t(y) * o->linesize[1]));
    return o;
}

// Bounded queue of owned FFmpeg objects.
template <typename T, void (*Free)(T **)>
class Queue {
public:
    explicit Queue(size_t cap) : cap_(cap) {}
    ~Queue() { clear(); }
    // Returns false if aborted. While `may_exceed()` holds (polled: it looks at
    // another queue), the queue may grow past its capacity up to `hard_cap`.
    bool push(T *v, const std::atomic<bool> &abort, const std::function<bool()> &may_exceed = {},
              size_t hard_cap = 0)
    {
        std::unique_lock<std::mutex> lk(m_);
        if (may_exceed) {
            while (!(q_.size() < cap_ || abort || (q_.size() < hard_cap && may_exceed())))
                cv_.wait_for(lk, std::chrono::milliseconds(10));
        } else {
            cv_.wait(lk, [&] { return q_.size() < cap_ || abort; });
        }
        if (abort) {
            Free(&v);
            return false;
        }
        q_.push_back(v);
        cv_.notify_all();
        return true;
    }
    // nullptr on timeout / abort / closed-and-empty.
    T *pop(int timeout_ms, const std::atomic<bool> &abort, bool *closed_empty)
    {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                     [&] { return !q_.empty() || closed_ || abort; });
        *closed_empty = q_.empty() && closed_;
        if (q_.empty() || abort)
            return nullptr;
        T *v = q_.front();
        q_.pop_front();
        cv_.notify_all();
        return v;
    }
    void close()
    {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = true;
        cv_.notify_all();
    }
    void reopen()
    {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = false;
    }
    void wake() { cv_.notify_all(); }
    void clear()
    {
        std::lock_guard<std::mutex> lk(m_);
        for (T *v : q_)
            Free(&v);
        q_.clear();
    }
    size_t size()
    {
        std::lock_guard<std::mutex> lk(m_);
        return q_.size();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<T *> q_;
    size_t cap_;
    bool closed_ = false;
};

using PacketQ = Queue<AVPacket, av_packet_free>;
using FrameQ = Queue<AVFrame, av_frame_free>;

class AvSourceFrame final : public SourceFrame {
public:
    AvSourceFrame(AVFrame *f, pl_tex *tex) : f_(f), tex_(tex) {}
    ~AvSourceFrame() override { av_frame_free(&f_); }
    bool map(pl_gpu gpu, pl_frame *out) override
    {
        pl_avframe_params p{};
        p.frame = f_;
        p.tex = tex_;
        p.map_dovi = true;
        return pl_map_avframe_ex(gpu, out, &p);
    }
    void unmap(pl_gpu gpu, pl_frame *f) override { pl_unmap_avframe(gpu, f); }

private:
    AVFrame *f_;
    pl_tex *tex_;
};

class FfmpegSource final : public VideoSource {
public:
    FfmpegSource(std::string path, bool loop, const AudioSettings *audio, const SubtitleSettings *subs)
        : path_(std::move(path)), loop_(loop), want_audio_(audio != nullptr), vpq_(256), apq_(1024),
          vfq_(12)
    {
        if (audio)
            audio_ = *audio;
        if (subs)
            subset_ = *subs;
    }
    ~FfmpegSource() override
    {
        abort_ = true;
        vpq_.wake();
        apq_.wake();
        vfq_.wake();
        {
            // A sound track still held paused (no picture yet) waits here.
            std::lock_guard<std::mutex> lk(pause_m_);
            pause_cv_.notify_all();
        }
        for (std::thread *t : {&demux_, &vdec_, &adec_})
            if (t->joinable())
                t->join();
        avcodec_free_context(&vctx_);
        av_buffer_pool_uninit(&sw_pool_);
        avcodec_free_context(&actx_);
        avcodec_free_context(&sctx_);
        avformat_close_input(&fmt_);
        swr_free(&swr_);
    }

    bool open() override
    {
        if (int err = avformat_open_input(&fmt_, path_.c_str(), nullptr, nullptr); err < 0) {
            char why[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(err, why, sizeof why);
            KLOGE("ffmpeg", "cannot open %s: %s", path_.c_str(), why);
            return false;
        }
        if (avformat_find_stream_info(fmt_, nullptr) < 0)
            return false;
        vidx_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vidx_ < 0) {
            KLOGE("ffmpeg", "%s has no video", path_.c_str());
            return false;
        }
        if (!open_codec(vidx_, &vctx_, /*video=*/true))
            return false;
        AVStream *vs = fmt_->streams[vidx_];
        AVRational fr = av_guess_frame_rate(fmt_, vs, nullptr);
        info_.fps = fr.num && fr.den ? av_q2d(fr) : 24.0;
        info_.width = vctx_->width;
        info_.height = vctx_->height;
        info_.hdr = vctx_->color_trc == AVCOL_TRC_SMPTE2084 || vctx_->color_trc == AVCOL_TRC_ARIB_STD_B67;
        info_.description = path_;

        list_tracks();
        if (want_audio_) {
            aidx_ = pick_audio();
#ifdef KESTREL_WITH_ALSA
            // Bitstream when possible: the receiver decodes Dolby / DTS itself.
            if (aidx_ >= 0 && audio_.passthrough) {
                packer_ = std::make_unique<SpdifPacker>();
                if (packer_->open(fmt_->streams[aidx_]->codecpar)) {
                    sink_ = make_alsa_sink(audio_.device);
                    const SpdifFormat &sf = packer_->format();
                    if (sink_->open(sf.rate, sf.channels, true)) {
                        info_.has_audio = true;
                        bitstream_ = true;
                    } else {
                        KLOGW("ffmpeg", "the audio device refused the %s bitstream; decoding instead",
                              sf.codec.c_str());
                        sink_.reset();
                    }
                }
                if (!bitstream_)
                    packer_.reset();
            }
            if (aidx_ >= 0 && !bitstream_ && open_codec(aidx_, &actx_)) {
                sink_ = make_alsa_sink(audio_.device);
                // Not every screen takes surround PCM (a monitor usually takes
                // stereo only): try the film's layout, then a stereo downmix,
                // then stereo at 48 kHz. The resampler does the downmix and the
                // rate change.
                const int src_ch = std::min(actx_->ch_layout.nb_channels, 8);
                const int src_rate = actx_->sample_rate;
                const std::pair<int, int> tries[] = {{src_rate, src_ch}, {src_rate, 2}, {48000, 2}};
                for (size_t i = 0; i < std::size(tries) && !info_.has_audio; i++) {
                    const auto [rate, ch] = tries[i];
                    if (i > 0 && rate == tries[i - 1].first && ch == tries[i - 1].second)
                        continue;
                    if (!sink_->open(rate, ch))
                        continue;
                    AVChannelLayout out_layout;
                    av_channel_layout_default(&out_layout, ch);
                    swr_free(&swr_);
                    if (swr_alloc_set_opts2(&swr_, &out_layout, AV_SAMPLE_FMT_S32, rate, &actx_->ch_layout,
                                            actx_->sample_fmt, src_rate, 0, nullptr) >= 0 &&
                        swr_init(swr_) >= 0) {
                        out_channels_ = ch;
                        info_.has_audio = true;
                        if (ch != src_ch || rate != src_rate)
                            KLOGI("ffmpeg", "audio: %d ch %d Hz sent as %d ch %d Hz (what the device takes)",
                                  src_ch, src_rate, ch, rate);
                    }
                }
                if (!info_.has_audio)
                    sink_.reset();
            }
#endif
        }
        KLOGI("ffmpeg", "%s: %dx%d @ %.3f fps, %s, audio %s", path_.c_str(), info_.width, info_.height,
              info_.fps, info_.hdr ? "HDR" : "SDR", info_.has_audio ? "on" : "off");
        {
            int sid = subset_.track == -2 ? -1
                      : subset_.track >= 0 ? subset_.track
                                           : choose_subtitle(tracks_.subtitles, subset_.mode, subset_.languages,
                                                             current_audio_lang());
            std::lock_guard<std::mutex> lk(sub_m_);
            open_subtitle_locked(sid);
        }

        demux_ = std::thread([this] { demux_loop(); });
        vdec_ = std::thread([this] { video_loop(); });
        if (info_.has_audio)
            adec_ = std::thread([this] { audio_loop(); });
        return true;
    }

    SourceInfo info() const override { return info_; }

    TrackList tracks() const override
    {
        std::lock_guard<std::mutex> lk(sub_m_);
        TrackList t = tracks_;
        t.audio_current = info_.has_audio ? aidx_ : -1;
        t.subtitle_current = sid_;
        return t;
    }

    bool select_subtitle(int id) override
    {
        std::lock_guard<std::mutex> lk(sub_m_);
        if (id == sid_)
            return false;
        open_subtitle_locked(id);
        // An embedded track's earlier packets were already read: read them again.
        return sid_ >= 0 && sid_ < kExternalBase;
    }

    bool subtitles(double t, const SubLayout &L, SubImage *out) override
    {
        std::shared_ptr<SubtitleRenderer> r;
        {
            std::lock_guard<std::mutex> lk(sub_m_);
            r = subr_;
        }
        if (!r) {
            if (had_subs_) { // the track was switched off: clear once
                had_subs_ = false;
                *out = {};
                return true;
            }
            return false;
        }
        had_subs_ = true;
        return r->render(t, L, out);
    }
    void set_hwdec(const std::string &h) { hwdec_ = h; }

    std::unique_ptr<SourceFrame> read(int timeout_ms, bool *eof) override
    {
        for (;;) {
            bool closed_empty = false;
            AVFrame *f = vfq_.pop(timeout_ms, abort_, &closed_empty);
            *eof = closed_empty && vgen_done_ == gen_.load();
            if (!f)
                return nullptr;
            // Frames decoded before the latest seek are stale.
            if (reinterpret_cast<intptr_t>(f->opaque) != gen_.load()) {
                av_frame_free(&f);
                continue;
            }
            AVStream *vs = fmt_->streams[vidx_];
            int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
            double pts = ts != AV_NOPTS_VALUE ? ts * av_q2d(vs->time_base) - start_seconds() : 0.0;
            // After a seek the decoder starts at the keyframe before the target.
            if (pts < skip_until_) {
                av_frame_free(&f);
                continue;
            }
            auto out = std::make_unique<AvSourceFrame>(f, tex_);
            out->pts = pts;
            out->index = frame_count_++;
            out->hdr = f->color_trc == AVCOL_TRC_SMPTE2084 || f->color_trc == AVCOL_TRC_ARIB_STD_B67 ||
                       av_frame_get_side_data(f, AV_FRAME_DATA_DOVI_METADATA) != nullptr;
            position_ = pts;
            return out;
        }
    }

    double clock() const override
    {
        if (!sink_)
            return -1.0;
        double c = sink_->clock();
        // Positive delay: the picture waits for the sound (lip sync).
        return c < 0 ? c : c - audio_.delay_ms / 1000.0;
    }
    double duration() const override
    {
        return fmt_ && fmt_->duration != AV_NOPTS_VALUE ? double(fmt_->duration) / AV_TIME_BASE : 0.0;
    }
    bool can_seek() const override { return true; }

    bool seek(double seconds) override
    {
        seconds = std::max(0.0, duration() > 0 ? std::min(seconds, duration() - 0.5) : seconds);
        {
            std::lock_guard<std::mutex> lk(seek_m_);
            seek_to_ = seconds;
            seek_pending_ = true;
        }
        skip_until_ = seconds - 0.5 / std::max(info_.fps, 1.0);
        gen_++;            // everything decoded from now on until the seek lands is stale...
        vpq_.clear();
        apq_.clear();
        vpq_.reopen();
        apq_.reopen();
        vfq_.clear();
        vfq_.reopen();
        if (sink_)
            sink_->drop();
        vpq_.wake();
        apq_.wake();
        vfq_.wake();
        seek_cv_.notify_all();
        return true;
    }

    void release_gpu(pl_gpu gpu) override
    {
        for (pl_tex &t : tex_)
            pl_tex_destroy(gpu, &t);
    }
    void set_paused(bool p) override
    {
        paused_ = p;
        if (sink_)
            sink_->pause(p);
        pause_cv_.notify_all();
    }

private:
    // Common zero for audio and video: the container's start time.
    double start_seconds() const
    {
        return fmt_->start_time != AV_NOPTS_VALUE ? double(fmt_->start_time) / AV_TIME_BASE : 0.0;
    }

    // Hardware decoding: the GPU's decoder (NVDEC via CUDA, VA-API, or Vulkan
    // video), frames copied once to system memory for the render path.
    static enum AVPixelFormat pick_hw_format(AVCodecContext *ctx, const enum AVPixelFormat *fmts)
    {
        auto *self = static_cast<FfmpegSource *>(ctx->opaque);
        for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++)
            if (*p == self->hw_pix_fmt_)
                return *p;
        if (!self->hw_warned_.exchange(true))
            KLOGW("ffmpeg", "hardware decoder cannot handle this stream; decoding on the CPU");
        return fmts[0] == self->hw_pix_fmt_ && fmts[1] != AV_PIX_FMT_NONE ? fmts[1] : fmts[0];
    }

    bool setup_hwdec(const AVCodec *dec, AVCodecContext *ctx)
    {
        if (hwdec_ == "no")
            return false;
        std::vector<AVHWDeviceType> want;
        if (hwdec_ == "auto")
            // Nvidia first; V4L2 request (ARM boards) only exists in FFmpeg
            // builds that carry it, and is skipped elsewhere.
            want = {AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_VULKAN,
                    av_hwdevice_find_type_by_name("v4l2request")};
        else {
            want = {av_hwdevice_find_type_by_name(hwdec_.c_str())};
            if (want[0] == AV_HWDEVICE_TYPE_NONE)
                KLOGW("ffmpeg", "this FFmpeg build has no %s decoding (%s)", hwdec_.c_str(),
                      hwdec_ == "v4l2request" ? "it needs FFmpeg with the V4L2 request API patches, see docs/build.md"
                                              : "rebuild FFmpeg with it");
        }
        for (AVHWDeviceType type : want) {
            if (type == AV_HWDEVICE_TYPE_NONE)
                continue;
            for (int i = 0;; i++) {
                const AVCodecHWConfig *c = avcodec_get_hw_config(dec, i);
                if (!c)
                    break;
                if (!(c->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) || c->device_type != type)
                    continue;
                AVBufferRef *dev = nullptr;
                if (av_hwdevice_ctx_create(&dev, type, nullptr, nullptr, 0) < 0)
                    break; // this kind of device is not present
                ctx->hw_device_ctx = dev;
                ctx->opaque = this;
                ctx->get_format = pick_hw_format;
                hw_pix_fmt_ = c->pix_fmt;
                KLOGI("ffmpeg", "hardware decoding: %s (%s)", av_hwdevice_get_type_name(type), dec->name);
                return true;
            }
        }
        KLOGI("ffmpeg", "no hardware decoder available; decoding on the CPU");
        return false;
    }

    bool open_codec(int idx, AVCodecContext **ctx, bool video = false)
    {
        AVStream *st = fmt_->streams[idx];
        const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec)
            return false;
        *ctx = avcodec_alloc_context3(dec);
        avcodec_parameters_to_context(*ctx, st->codecpar);
        (*ctx)->thread_count = 0; // auto
        (*ctx)->pkt_timebase = st->time_base;
        if (video)
            setup_hwdec(dec, *ctx);
        if (avcodec_open2(*ctx, dec, nullptr) < 0) {
            KLOGE("ffmpeg", "cannot open decoder %s", dec->name);
            avcodec_free_context(ctx);
            return false;
        }
        return true;
    }

    // ---- tracks and subtitles ----------------------------------------------------

    static std::string tag(AVDictionary *m, const char *k)
    {
        AVDictionaryEntry *e = av_dict_get(m, k, nullptr, 0);
        return e && e->value ? e->value : "";
    }

    void list_tracks()
    {
        for (unsigned i = 0; i < fmt_->nb_streams; i++) {
            AVStream *st = fmt_->streams[i];
            const AVCodecParameters *cp = st->codecpar;
            TrackInfo t;
            t.id = int(i);
            t.lang = normalize_lang(tag(st->metadata, "language"));
            if (t.lang == "und")
                t.lang.clear();
            t.title = tag(st->metadata, "title");
            t.codec = avcodec_get_name(cp->codec_id);
            t.is_default = st->disposition & AV_DISPOSITION_DEFAULT;
            std::string tl = t.title;
            std::transform(tl.begin(), tl.end(), tl.begin(), ::tolower);
            if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
                t.channels = cp->ch_layout.nb_channels;
                tracks_.audio.push_back(t);
            } else if (cp->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                const AVCodecDescriptor *d = avcodec_descriptor_get(cp->codec_id);
                if (!d || !avcodec_find_decoder(cp->codec_id))
                    continue;
                t.text = d->props & AV_CODEC_PROP_TEXT_SUB;
                if (!(d->props & (AV_CODEC_PROP_TEXT_SUB | AV_CODEC_PROP_BITMAP_SUB)))
                    continue;
                t.forced = (st->disposition & AV_DISPOSITION_FORCED) || tl.find("forced") != std::string::npos;
                t.sdh = (st->disposition & AV_DISPOSITION_HEARING_IMPAIRED) || tl.find("sdh") != std::string::npos;
                tracks_.subtitles.push_back(t);
            } else if (cp->codec_type == AVMEDIA_TYPE_ATTACHMENT && cp->extradata_size > 0) {
                std::string mime = tag(st->metadata, "mimetype");
                std::string name = tag(st->metadata, "filename");
                if (mime.find("font") != std::string::npos || mime.find("opentype") != std::string::npos ||
                    name.find(".ttf") != std::string::npos || name.find(".otf") != std::string::npos ||
                    name.find(".TTF") != std::string::npos || name.find(".OTF") != std::string::npos)
                    fonts_.push_back(int(i));
            }
        }
        for (auto &t : find_sidecar_subtitles(path_))
            tracks_.subtitles.push_back(t);
    }

    int pick_audio()
    {
        if (audio_.track >= 0)
            for (const auto &t : tracks_.audio)
                if (t.id == audio_.track)
                    return t.id;
        if (!audio_.languages.empty())
            return choose_audio(tracks_.audio, audio_.languages);
        return av_find_best_stream(fmt_, AVMEDIA_TYPE_AUDIO, -1, vidx_, nullptr, 0);
    }

    std::string current_audio_lang() const
    {
        for (const auto &t : tracks_.audio)
            if (t.id == aidx_)
                return t.lang;
        return "";
    }

    // Switch to subtitle track id (-1: none). Caller holds sub_m_.
    void open_subtitle_locked(int id)
    {
        avcodec_free_context(&sctx_);
        subr_.reset();
        sid_ = -1;
        const TrackInfo *t = nullptr;
        for (const auto &x : tracks_.subtitles)
            if (x.id == id)
                t = &x;
        if (!t)
            return;
        auto r = std::make_shared<SubtitleRenderer>();
        if (t->external) {
            if (!load_sidecar(*t, *r))
                return;
            r->set_persistent(true);
        } else {
            AVStream *st = fmt_->streams[t->id];
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            AVCodecContext *ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
            if (!ctx)
                return;
            avcodec_parameters_to_context(ctx, st->codecpar);
            ctx->pkt_timebase = st->time_base;
            if (avcodec_open2(ctx, dec, nullptr) < 0) {
                avcodec_free_context(&ctx);
                return;
            }
            if (t->text) {
                if (!r->text_available()) {
                    KLOGW("subs", "built without libass: text subtitles cannot be shown");
                    avcodec_free_context(&ctx);
                    return;
                }
                std::string header = ctx->subtitle_header
                                         ? std::string(reinterpret_cast<char *>(ctx->subtitle_header),
                                                       size_t(ctx->subtitle_header_size))
                                         : std::string();
                r->begin_text(header, info_.width, info_.height);
                for (int fi : fonts_) {
                    AVStream *fs = fmt_->streams[fi];
                    r->add_font(tag(fs->metadata, "filename"), fs->codecpar->extradata,
                                size_t(fs->codecpar->extradata_size));
                }
            } else {
                int cw = st->codecpar->width > 0 ? st->codecpar->width : info_.width;
                int ch = st->codecpar->height > 0 ? st->codecpar->height : info_.height;
                r->begin_bitmap(cw, ch);
            }
            sctx_ = ctx;
        }
        subr_ = std::move(r);
        sid_ = id;
        KLOGI("subs", "subtitles: %s%s%s (%s%s)", t->lang.empty() ? "unknown language" : t->lang.c_str(),
              t->forced ? ", forced" : "", t->sdh ? ", SDH" : "", t->codec.c_str(),
              t->external ? ", file" : "");
    }

    // Decode one subtitle packet into the renderer. Caller holds sub_m_.
    void decode_subtitle_locked(AVPacket *pkt, AVStream *st, SubtitleRenderer *into = nullptr,
                                AVCodecContext *ctx = nullptr, double zero = -1)
    {
        if (!into) into = subr_.get();
        if (!ctx) ctx = sctx_;
        if (!into || !ctx)
            return;
        if (zero < 0)
            zero = start_seconds();
        AVSubtitle s{};
        int got = 0;
        if (avcodec_decode_subtitle2(ctx, &s, &got, pkt) < 0 || !got)
            return;
        int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        double base = ts != AV_NOPTS_VALUE ? ts * av_q2d(st->time_base) - zero : 0.0;
        double start = base + s.start_display_time / 1000.0;
        bool has_end = s.end_display_time > s.start_display_time && s.end_display_time != UINT32_MAX;
        double dur = has_end ? (s.end_display_time - s.start_display_time) / 1000.0
                     : pkt->duration > 0 ? pkt->duration * av_q2d(st->time_base)
                                         : -1.0;
        if (into->text_available() && ctx->codec_descriptor &&
            (ctx->codec_descriptor->props & AV_CODEC_PROP_TEXT_SUB)) {
            for (unsigned i = 0; i < s.num_rects; i++)
                if (s.rects[i]->ass)
                    into->add_text(start, dur > 0 ? dur : 5.0, s.rects[i]->ass);
        } else {
            SubBitmapEvent ev;
            ev.start = start;
            ev.end = dur > 0 ? start + dur : -1.0;
            for (unsigned i = 0; i < s.num_rects; i++) {
                const AVSubtitleRect *r = s.rects[i];
                if (r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
                    continue;
                SubBitmapRect b;
                b.x = r->x; b.y = r->y; b.w = r->w; b.h = r->h;
                b.rgba.resize(size_t(r->w) * r->h * 4);
                const uint32_t *pal = reinterpret_cast<const uint32_t *>(r->data[1]);
                for (int y = 0; y < r->h; y++)
                    for (int x = 0; x < r->w; x++) {
                        uint32_t c = pal[r->data[0][y * r->linesize[0] + x]]; // 0xAARRGGBB
                        uint8_t *o = &b.rgba[(size_t(y) * r->w + x) * 4];
                        o[0] = (c >> 16) & 255; o[1] = (c >> 8) & 255; o[2] = c & 255; o[3] = c >> 24;
                    }
                ev.rects.push_back(std::move(b));
            }
            into->add_bitmap(std::move(ev)); // no rectangles: clears the screen
        }
        avsubtitle_free(&s);
    }

    // A sidecar file is small: read and decode all of it now.
    bool load_sidecar(const TrackInfo &t, SubtitleRenderer &r)
    {
        AVFormatContext *f = nullptr;
        if (avformat_open_input(&f, t.path.c_str(), nullptr, nullptr) < 0) {
            KLOGW("subs", "cannot open %s", t.path.c_str());
            return false;
        }
        bool ok = false;
        AVCodecContext *ctx = nullptr;
        if (avformat_find_stream_info(f, nullptr) >= 0 && f->nb_streams > 0) {
            AVStream *st = f->streams[0];
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
            if (ctx) {
                avcodec_parameters_to_context(ctx, st->codecpar);
                ctx->pkt_timebase = st->time_base;
                // Sidecar text is usually UTF-8; fall back for older files.
                av_opt_set(ctx, "sub_charenc", "UTF-8", 0);
                if (avcodec_open2(ctx, dec, nullptr) >= 0 && r.text_available()) {
                    std::string header = ctx->subtitle_header
                                             ? std::string(reinterpret_cast<char *>(ctx->subtitle_header),
                                                           size_t(ctx->subtitle_header_size))
                                             : std::string();
                    r.begin_text(header, info_.width, info_.height);
                    AVPacket *pkt = av_packet_alloc();
                    while (av_read_frame(f, pkt) >= 0) {
                        if (pkt->stream_index == 0)
                            decode_subtitle_locked(pkt, st, &r, ctx, 0.0);
                        av_packet_unref(pkt);
                    }
                    av_packet_free(&pkt);
                    ok = true;
                }
            }
        }
        avcodec_free_context(&ctx);
        avformat_close_input(&f);
        return ok;
    }

    // Demuxer: reads packets; on seek, repositions and starts a new generation.
    // At the end of the file it waits (a seek may come) instead of exiting.
    void demux_loop()
    {
        AVPacket *pkt = av_packet_alloc();
        bool at_end = false;
        while (!abort_) {
            {
                std::unique_lock<std::mutex> lk(seek_m_);
                if (at_end && !seek_pending_)
                    seek_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return seek_pending_ || abort_.load(); });
                if (seek_pending_) {
                    seek_pending_ = false;
                    int64_t ts = int64_t((seek_to_ + start_seconds()) * AV_TIME_BASE);
                    if (av_seek_frame(fmt_, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
                        KLOGW("ffmpeg", "seek to %.1f s failed", seek_to_);
                    vpq_.clear();
                    apq_.clear();
                    vpq_.reopen();
                    apq_.reopen();
                    demux_gen_ = gen_.load();
                    at_end = false;
                    std::lock_guard<std::mutex> sl(sub_m_);
                    if (sctx_)
                        avcodec_flush_buffers(sctx_);
                    if (subr_)
                        subr_->flush();
                }
            }
            if (at_end)
                continue;
            int r = av_read_frame(fmt_, pkt);
            if (r < 0) {
                // End of file (or read error): let the decoders drain, then wait.
                eof_gen_ = demux_gen_;
                vpq_.close();
                apq_.close();
                at_end = true;
                continue;
            }
            if (pkt->stream_index == sid_) {
                std::lock_guard<std::mutex> sl(sub_m_);
                if (pkt->stream_index == sid_)
                    decode_subtitle_locked(pkt, fmt_->streams[sid_]);
            }
            AVPacket *c = nullptr;
            if (pkt->stream_index == vidx_ || (pkt->stream_index == aidx_ && info_.has_audio)) {
                c = av_packet_clone(pkt);
                c->opaque = reinterpret_cast<void *>(intptr_t(demux_gen_));
                if (pkt->stream_index == vidx_)
                    vpq_.push(c, abort_);
                else
                    // The sound is held paused until the first picture, which
                    // needs several frames. TrueHD sends ~1200 packets a second
                    // (and remuxes often run the audio ahead): a full audio
                    // queue must not stop the demuxer while the video is short
                    // of packets, or the first picture never comes.
                    apq_.push(c, abort_, [this] { return vpq_.size() < kVideoLowPackets; }, kAudioHardCap);
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        vpq_.close();
        apq_.close();
    }

    // A CPU copy of a hardware-decoded frame, in a buffer from a pool. Left to
    // libav, every frame is a fresh ~25 MB allocation at 4K, freed later on the
    // ingest thread: this thread's malloc arena maps and unmaps whole heaps for
    // it, ~11,000 page faults/s whose mmap_lock stalls make refreshes late.
    // nullptr when the frame cannot go in a pooled buffer.
    AVFrame *download_pooled(const AVFrame *f)
    {
        const auto *hfc = reinterpret_cast<const AVHWFramesContext *>(f->hw_frames_ctx->data);
        AVPixelFormat *fmts = nullptr;
        if (av_hwframe_transfer_get_formats(f->hw_frames_ctx, AV_HWFRAME_TRANSFER_DIRECTION_FROM, &fmts, 0) < 0 || !fmts)
            return nullptr;
        const AVPixelFormat fmt = fmts[0]; // what libav itself would pick
        av_freep(&fmts);
        if (fmt == AV_PIX_FMT_NONE)
            return nullptr;
        int ls[4] = {};
        if (av_image_fill_linesizes(ls, fmt, hfc->width) < 0)
            return nullptr;
        ptrdiff_t lsp[4];
        for (int i = 0; i < 4; i++) {
            ls[i] = FFALIGN(ls[i], 64);
            lsp[i] = ls[i];
        }
        size_t sizes[4] = {};
        if (av_image_fill_plane_sizes(sizes, fmt, hfc->height, lsp) < 0)
            return nullptr;
        size_t total = sizes[0] + sizes[1] + sizes[2] + sizes[3];
        if (!sw_pool_ || total != sw_pool_size_) {
            av_buffer_pool_uninit(&sw_pool_); // frames still out return to the old pool, then it goes
            sw_pool_ = av_buffer_pool_init(total, nullptr);
            sw_pool_size_ = total;
            if (!sw_pool_)
                return nullptr;
        }
        AVFrame *sw = av_frame_alloc();
        if (!sw)
            return nullptr;
        sw->buf[0] = av_buffer_pool_get(sw_pool_);
        sw->format = fmt;
        sw->width = hfc->width;
        sw->height = hfc->height;
        if (!sw->buf[0] || av_image_fill_pointers(sw->data, fmt, hfc->height, sw->buf[0]->data, ls) < 0) {
            av_frame_free(&sw);
            return nullptr;
        }
        for (int i = 0; i < 4; i++)
            sw->linesize[i] = ls[i];
        if (av_hwframe_transfer_data(sw, f, 0) < 0 || av_frame_copy_props(sw, f) < 0) {
            av_frame_free(&sw);
            return nullptr;
        }
        sw->width = f->width; // the pool is sized for the decoder's surfaces
        sw->height = f->height;
        return sw;
    }

    void video_loop()
    {
        AVFrame *f = av_frame_alloc();
        int64_t gen = gen_.load();
        bool drained = false;
        while (!abort_) {
            if (gen != gen_.load()) {
                avcodec_flush_buffers(vctx_);
                gen = gen_.load();
                drained = false;
            }
            bool closed = false;
            AVPacket *p = vpq_.pop(50, abort_, &closed);
            // An end-of-file marker only counts for the generation that reached it
            // (a seek may have been requested after the demuxer hit the end).
            if (closed && eof_gen_ != gen) {
                if (!p)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                closed = false;
            }
            if (!p && !closed)
                continue;
            if (!p && drained) {
                vgen_done_ = gen; // end of stream reached for this generation
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (p && reinterpret_cast<intptr_t>(p->opaque) != gen) {
                av_packet_free(&p); // from before the seek
                continue;
            }
            avcodec_send_packet(vctx_, p); // nullptr flushes at the end
            av_packet_free(&p);
            while (!abort_) {
                if (avcodec_receive_frame(vctx_, f) != 0)
                    break;
                if (f->format == hw_pix_fmt_ && f->hw_frames_ctx) {
                    AVFrame *sw = download_pooled(f);
                    if (!sw) { // not a layout the pool knows: let libav allocate
                        sw = av_frame_alloc();
                        if (av_hwframe_transfer_data(sw, f, 0) < 0 || av_frame_copy_props(sw, f) < 0) {
                            av_frame_free(&sw);
                            av_frame_unref(f);
                            continue;
                        }
                    }
                    av_frame_unref(f);
                    av_frame_move_ref(f, sw);
                    av_frame_free(&sw);
                }
                bool unpack_failed = false;
                if (AVFrame *u = unpack_rockchip_10bit(f, &unpack_failed)) {
                    if (!unpacked_logged_.exchange(true))
                        KLOGI("ffmpeg", "unpacking %s (Rockchip 10-bit) on the CPU", av_get_pix_fmt_name(AVPixelFormat(f->format)));
                    av_frame_unref(f);
                    av_frame_move_ref(f, u);
                    av_frame_free(&u);
                } else if (unpack_failed) {
                    av_frame_unref(f);
                    continue;
                }
                AVFrame *c = av_frame_clone(f);
                c->opaque = reinterpret_cast<void *>(intptr_t(gen));
                vfq_.push(c, abort_);
                av_frame_unref(f);
            }
            if (closed) {
                drained = true;
                vfq_.close();
            }
        }
        av_frame_free(&f);
        vfq_.close();
    }

    void audio_loop()
    {
        // Feeds the receiver: an underrun is an audible click.
        if (sink_)
            make_thread_realtime(RtRole::Audio);
        AVFrame *f = av_frame_alloc();
        std::vector<int32_t> buf;
        AVStream *as = fmt_->streams[aidx_];
        int64_t gen = gen_.load();
        while (!abort_) {
            {
                std::unique_lock<std::mutex> lk(pause_m_);
                pause_cv_.wait(lk, [&] { return !paused_ || abort_; });
            }
            if (gen != gen_.load()) {
                if (actx_)
                    avcodec_flush_buffers(actx_);
                if (bitstream_) { // TrueHD's MAT framing must restart cleanly
                    packer_ = std::make_unique<SpdifPacker>();
                    packer_->open(fmt_->streams[aidx_]->codecpar);
                }
                gen = gen_.load();
            }
            bool closed = false;
            AVPacket *p = apq_.pop(50, abort_, &closed);
            if (!p) {
                if (closed) // end of file: wait for a seek
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (reinterpret_cast<intptr_t>(p->opaque) != gen) {
                av_packet_free(&p);
                continue;
            }
            if (bitstream_) {
                int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
                double pts = ts != AV_NOPTS_VALUE ? ts * av_q2d(as->time_base) - start_seconds() : 0.0;
                if (pts >= skip_until_ - 0.05 && packer_->pack(p, iec_) && !iec_.empty()) {
                    const int frame_bytes = 2 * packer_->format().channels;
                    sink_->write(iec_.data(), int(iec_.size() / frame_bytes), pts);
                }
                iec_.clear();
                av_packet_free(&p);
                continue;
            }
            avcodec_send_packet(actx_, p);
            av_packet_free(&p);
            while (!abort_ && avcodec_receive_frame(actx_, f) == 0) {
                int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
                double pts = ts != AV_NOPTS_VALUE ? ts * av_q2d(as->time_base) - start_seconds() : 0.0;
                if (gen != gen_.load() || pts < skip_until_ - 0.05) {
                    av_frame_unref(f); // stale, or before the seek target
                    continue;
                }
                int max_out = swr_get_out_samples(swr_, f->nb_samples);
                buf.resize(size_t(max_out) * out_channels_);
                uint8_t *outp = reinterpret_cast<uint8_t *>(buf.data());
                int n = swr_convert(swr_, &outp, max_out, (const uint8_t **)f->extended_data, f->nb_samples);
                if (n > 0)
                    sink_->write(buf.data(), n, pts);
                av_frame_unref(f);
            }
        }
        av_frame_free(&f);
    }

    std::string path_;
    bool loop_, want_audio_;
    AVFormatContext *fmt_ = nullptr;
    AVCodecContext *vctx_ = nullptr, *actx_ = nullptr;
    SwrContext *swr_ = nullptr;
    int vidx_ = -1, aidx_ = -1, out_channels_ = 2;
    SourceInfo info_;
    PacketQ vpq_, apq_;
    // Audio may overrun its queue (to kAudioHardCap: ~7 s of TrueHD, a few MB)
    // while the video has fewer packets than this waiting.
    static constexpr size_t kVideoLowPackets = 16;
    static constexpr size_t kAudioHardCap = 8192;
    FrameQ vfq_;
    std::thread demux_, vdec_, adec_;
    std::atomic<bool> abort_{false};
    int64_t frame_count_ = 0;
    pl_tex tex_[4] = {};
    std::unique_ptr<AudioSink> sink_;
    AudioSettings audio_;
    std::string hwdec_ = "auto";
    enum AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
    AVBufferPool *sw_pool_ = nullptr; // video thread only
    size_t sw_pool_size_ = 0;
    std::atomic<bool> hw_warned_{false};
    std::atomic<bool> unpacked_logged_{false};
    std::unique_ptr<SpdifPacker> packer_;
    bool bitstream_ = false;
    std::vector<uint8_t> iec_;
    std::mutex pause_m_;
    std::condition_variable pause_cv_;
    std::atomic<bool> paused_{false};
    // seeking
    std::mutex seek_m_;
    std::condition_variable seek_cv_;
    bool seek_pending_ = false;
    double seek_to_ = 0;
    std::atomic<int64_t> gen_{0};
    int64_t demux_gen_ = 0;
    std::atomic<int64_t> vgen_done_{-1};
    std::atomic<int64_t> eof_gen_{-1};
    std::atomic<double> skip_until_{-1e9};
    std::atomic<double> position_{0};
    // tracks and subtitles
    SubtitleSettings subset_;
    TrackList tracks_;
    std::vector<int> fonts_;
    mutable std::mutex sub_m_;
    AVCodecContext *sctx_ = nullptr;
    std::shared_ptr<SubtitleRenderer> subr_;
    std::atomic<int> sid_{-1};
    bool had_subs_ = false;
};

} // namespace

std::unique_ptr<VideoSource> make_ffmpeg_source(const std::string &path, bool loop, const AudioSettings *audio,
                                                const std::string &hwdec, const SubtitleSettings *subs)
{
    auto s = std::make_unique<FfmpegSource>(path, loop, audio, subs);
    s->set_hwdec(hwdec);
    return s;
}

namespace {
void ffmpeg_log(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_VERBOSE)
        return;
    // FFmpeg reports routine things as errors (each hardware decoder it probes
    // and rejects, a damaged packet it conceals); Kestrel warns about the
    // consequences itself ("decoding on the CPU"). So only fatal ones warn.
    const LogLevel kl = level <= AV_LOG_FATAL ? LogLevel::Warn : level <= AV_LOG_ERROR ? LogLevel::Info
                                                                                        : LogLevel::Debug;
    // FFmpeg may send one line in pieces: collect them per thread until the newline.
    thread_local std::string pending;
    thread_local int print_prefix = 1;
    char part[1024];
    av_log_format_line2(avcl, level, fmt, vl, part, sizeof part, &print_prefix);
    pending += part;
    if (pending.empty() || pending.back() != '\n') {
        if (pending.size() < 4096)
            return;
    }
    if (kl >= log_level())
        log_msg(kl, "libav", "%s", pending.c_str());
    pending.clear();
}
} // namespace

void install_ffmpeg_log()
{
    av_log_set_callback(ffmpeg_log);
}

} // namespace kestrel
