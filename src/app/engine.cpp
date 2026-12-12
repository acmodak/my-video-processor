// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/engine.hpp"

#include "core/color.hpp"
#include "core/cpu_work.hpp"
#include "core/log.hpp"
#include "io/remote_keys.hpp"
#ifdef KESTREL_WITH_WAYLAND
#include "io/kodi_host.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>

namespace kestrel {

using json = nlohmann::json;
using clk = std::chrono::steady_clock;

namespace {

double ms_since(clk::time_point t0)
{
    return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
}

int64_t steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(clk::now().time_since_epoch()).count();
}

// Exponential average for timings.
void avg(double &acc, double v) { acc = acc == 0 ? v : acc * 0.9 + v * 0.1; }

const char *clock_name(ClockMode m)
{
    switch (m) {
    case ClockMode::Virtual: return "virtual";
    case ClockMode::Audio: return "audio";
    case ClockMode::Wall: return "wall";
    case ClockMode::Live: return "live";
    }
    return "?";
}

InterpMode interp_mode(const InterpSettings &s)
{
    if (!s.enabled) return InterpMode::Repeat;
    if (s.mode == "blend") return InterpMode::Blend;
    if (s.mode == "flow") return InterpMode::Flow;
    return InterpMode::Repeat;
}

// Portable float map (PFM): lossless, opens in most image tools, keeps HDR values.
bool write_pfm(const std::string &path, int w, int h, const std::vector<float> &rgb3)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f, "PF\n%d %d\n-1.0\n", w, h);
    for (int y = h - 1; y >= 0; y--) // PFM rows run bottom to top
        std::fwrite(&rgb3[size_t(y) * w * 3], sizeof(float), size_t(w) * 3, f);
    std::fclose(f);
    return true;
}

} // namespace

Engine::Engine(const Settings &s, EngineOptions o) : settings_(s), pending_(s), opt_(std::move(o))
{
    // What is in the config file now (command-line overrides are not saved).
    Settings file;
    saved_ = !opt_.config_path.empty() && load_settings(opt_.config_path, file) ? persistable(file) : persistable(s);
}

// Changes since the last save (live-only choices such as patterns do not count).
bool Engine::unsaved_locked() const { return json(persistable(pending_)) != json(saved_); }

Engine::~Engine()
{
    {
        std::lock_guard<std::mutex> lk(flow_m_);
        stop_ = true;
        flow_cv_.notify_all();
    }
    if (flow_thread_.joinable())
        flow_thread_.join();
    if (trace_)
        std::fclose(trace_);
    if (ctx_ && ctx_->gpu()) {
        pl_gpu gpu = ctx_->gpu();
        pl_gpu_finish(gpu);
        for (auto &r : recs_) {
            pl_tex_destroy(gpu, &r->working.tex);
            r->gpu_flow.destroy(gpu);
        }
        for (auto &w : pool_)
            pl_tex_destroy(gpu, &w.tex);
        pl_tex_destroy(gpu, &synth_out_.tex);
        if (source_)
            source_->release_gpu(gpu);
    }
    recs_.clear();
    source_.reset();
    sink_.reset();
    synth_.reset();
    analyzer_.reset();
    pipeline_.reset();
}

double Engine::now() const
{
    static const auto t0 = clk::now();
    return std::chrono::duration<double>(clk::now() - t0).count();
}

// ---- setup ---------------------------------------------------------------------

bool Engine::open_source()
{
    const auto &in = settings_.input;
    const bool realtime = settings_.output.sink == "display" || settings_.output.sink == "window" ||
                          settings_.output.sink == "null-paced";
    if (in.source == "file") {
#ifdef KESTREL_WITH_FFMPEG
        source_ = make_ffmpeg_source(in.path, in.loop, realtime ? &settings_.audio : nullptr, in.hwdec,
                                     &settings_.subtitles);
#else
        KLOGE("engine", "built without FFmpeg: no file playback");
        return false;
#endif
    } else if (in.source == "idle") {
        source_.reset();
        src_info_ = {};
        src_info_.description = "idle";
        open_input_ = in;
        return true;
    } else if (in.source == "decklink") {
#ifdef KESTREL_WITH_DECKLINK
        source_ = make_decklink_source(in.decklink_device);
#else
        KLOGE("engine", "built without the DeckLink SDK: no capture");
        return false;
#endif
    } else if (in.source == "v4l2") {
#ifdef KESTREL_WITH_V4L2
        source_ = make_v4l2_source(in.v4l2_device, in.capture_signal);
#else
        KLOGE("engine", "built without V4L2: no capture");
        return false;
#endif
    } else if (in.source == "testcapture") {
        double a = 1e9, b = 1e9;
        std::sscanf(in.path.c_str(), "%lf-%lf", &a, &b);
        source_ = make_testcapture_source(a, b);
    } else if (in.source == "kodi") {
#ifdef KESTREL_WITH_WAYLAND
        if (in.kodi_host == "kestrel") {
            update_kodi_host();
            if (!kodi_host_)
                return false;
            source_ = make_kodi_host_source(kodi_host_);
        } else {
            source_ = make_kodi_source(in.kodi_display);
        }
#else
        KLOGE("engine", "built without Wayland: no Kodi input");
        return false;
#endif
    } else if (in.source == "patterns") {
        source_ = make_setup_pattern_source(settings_.display.width, settings_.display.height, in.pattern,
                                            in.pattern_signal == "hdr10", in.pattern_level);
    } else {
        source_ = make_testpattern_source(1920, 1080, 24000.0 / 1001.0, 0);
    }
    if (!source_ || !source_->open())
        return false;
    src_info_ = source_->info();
    open_input_ = in;
    if (realtime && src_info_.has_audio)
        source_->set_paused(true); // start audio with the first picture
    return true;
}

bool Engine::init()
{
    set_log_level(parse_log_level(settings_.log_level));
    if (log_level() == LogLevel::Debug)
        debug_since_ = clk::now();
    ctx_ = std::make_unique<GpuContext>();
    const auto &out = settings_.output;
    DisplayMode want{settings_.display.width, settings_.display.height,
                     settings_.display.refresh_hz > 0 ? settings_.display.refresh_hz : 60.0};

    if (out.sink == "display") {
        if (!ctx_->create_instance(display_instance_extensions()))
            return false;
        auto d = prepare_display(*ctx_, out.display_index, want);
        if (!d)
            return false;
        if (!ctx_->create_device(display_surface(d.get()), opt_.allow_software_gpu, opt_.gpu_name,
                                 display_device(d.get())))
            return false;
        if (!finish_display(d.get()))
            return false;
        sink_ = std::move(d);
    } else if (out.sink == "window") {
#ifdef KESTREL_WITH_X11
        if (!ctx_->create_instance(window_instance_extensions()))
            return false;
        auto w = prepare_window(*ctx_);
        if (!w || !ctx_->create_device(window_surface(w.get()), opt_.allow_software_gpu, opt_.gpu_name))
            return false;
        if (!finish_window(w.get()))
            return false;
        sink_ = std::move(w);
#else
        KLOGE("engine", "built without X11: no window output");
        return false;
#endif
    } else {
        if (!ctx_->create_instance({}) || !ctx_->create_device(VK_NULL_HANDLE, opt_.allow_software_gpu,
                                                               opt_.gpu_name))
            return false;
    }

    pipeline_ = std::make_unique<Pipeline>(*ctx_);
    analyzer_ = std::make_unique<Analyzer>(*ctx_);
    synth_ = std::make_unique<Synthesizer>(*ctx_);

    if (!open_source()) {
        if (out.sink != "display" && out.sink != "window" && out.sink != "null-paced")
            return false;
        // On a screen, a black idle picture until another input is chosen; the
        // headless sinks (tests, benchmarks) keep the moving test pattern.
        const char *fallback = out.sink == "null-paced" ? "testpattern" : "idle";
        KLOGW("engine", "input not available; starting with %s", fallback);
        settings_.input.source = pending_.input.source = fallback;
        if (!open_source())
            return false;
    }

    // Output rate: the source rate, or an exact multiple near the interpolation
    // target. Output size: the source's own unless upscaling (choose_mode).
    const double fps = snap_frame_rate(src_info_.fps > 0 ? src_info_.fps : 24.0);
    double target = settings_.display.refresh_hz > 0 ? settings_.display.refresh_hz
                    : settings_.interp.enabled       ? settings_.interp.target_hz
                                                     : 0.0;
    if (sink_) {
        sink_->set_mode(choose_mode(settings_.interp.enabled));
        out_hz_ = sink_->mode().refresh;
    } else {
        out_hz_ = target > 0 ? fps * std::max(1.0, std::round(target / fps)) : fps;
        DisplayMode m{want.width, want.height, out_hz_};
        sink_ = out.sink == "y4m" ? make_y4m_sink(*ctx_, out.path, m)
                                  : make_null_sink(*ctx_, m, out.sink == "null-paced");
    }
    KLOGI("engine", "source %.3f fps -> output %.3f Hz (%s)", fps, out_hz_, sink_->name());
    rate_for_fps_ = src_info_.fps;
    rate_for_refresh_ = settings_.display.refresh_hz;
    rate_for_target_ = settings_.interp.target_hz;
    rate_for_interp_ = settings_.interp.enabled;
    rate_for_upscale_ = settings_.scaling.upscale;
    rate_for_w_ = src_info_.width;
    rate_for_h_ = src_info_.height;

    applied_version_ = 0; // force apply
    apply_settings_if_changed();

    flow_thread_ = std::thread([this] { flow_worker(); });
    return true;
}

void Engine::reselect_subtitles()
{
    const auto &s = settings_.subtitles;
    TrackList tl = source_->tracks();
    std::string alang;
    for (const auto &t : tl.audio)
        if (t.id == tl.audio_current)
            alang = t.lang;
    int id = s.track == -2 ? -1 : s.track >= 0 ? s.track : choose_subtitle(tl.subtitles, s.mode, s.languages, alang);
    if (source_->select_subtitle(id) && source_->can_seek()) {
        seek_to_ = position_.load(); // read the track's earlier packets again
        seek_req_ = true;
    }
    refresh_tracks_json();
}

void Engine::refresh_tracks_json()
{
    json j = json::object();
    if (source_) {
        TrackList tl = source_->tracks();
        auto list = [](const std::vector<TrackInfo> &v) {
            json a = json::array();
            for (const auto &t : v)
                a.push_back({{"id", t.id}, {"lang", t.lang}, {"title", t.title}, {"codec", t.codec},
                             {"forced", t.forced}, {"default", t.is_default}, {"sdh", t.sdh},
                             {"text", t.text}, {"external", t.external}, {"channels", t.channels}});
            return a;
        };
        j = {{"audio", list(tl.audio)}, {"subtitles", list(tl.subtitles)},
             {"audio_current", tl.audio_current}, {"subtitle_current", tl.subtitle_current}};
    }
    std::lock_guard<std::mutex> lk(status_m_);
    tracks_json_ = j;
}

void Engine::update_subtitles(double t)
{
    if (!source_)
        return;
    const auto &ss = settings_.subtitles;
    const DisplayMode m = sink_->mode();
    SubLayout L;
    L.out_w = m.width;
    L.out_h = m.height;
    L.src = placement_.src;
    L.dst = placement_.dst;
    L.video_w = src_info_.width;
    L.video_h = src_info_.height;
    L.scale = ss.scale;
    L.margin = ss.margin;
    L.pixel_aspect = std::max(settings_.aspect.anamorphic_factor, 1.0f);
    // The area subtitles stay inside: the picture, or the whole screen; never
    // under a mask.
    RectF a = ss.placement == "picture" ? placement_.dst : placement_.screen;
    const auto &as = settings_.aspect;
    a.x0 = std::max({a.x0, 0.0f, as.mask_left * m.width});
    a.x1 = std::min({a.x1, float(m.width), m.width - as.mask_right * m.width});
    a.y0 = std::max({a.y0, 0.0f, as.mask_top * m.height});
    a.y1 = std::min({a.y1, float(m.height), m.height - as.mask_bottom * m.height});
    L.area = a;
    SubImage img;
    if (source_->subtitles(t, L, &img))
        pipeline_->set_subtitles(img);
}

int Engine::tracker_memory_frames() const
{
    const double fps = src_info_.fps > 0 ? src_info_.fps : 24.0;
    return int(std::lround(std::max(settings_.tonemap.scene_memory_s, 0.0f) * fps));
}

float Engine::tracker_target_speed() const
{
    const double fps = src_info_.fps > 0 ? src_info_.fps : 24.0;
    return float(std::max(settings_.tonemap.target_speed, 0.0f) / fps);
}

void Engine::apply_settings_if_changed()
{
    uint64_t v = settings_version_.load();
    if (v == applied_version_)
        return;
    bool interp_wanted = false;
    {
        std::lock_guard<std::mutex> lk(settings_m_);
        if (pending_.log_level != settings_.log_level) {
            set_log_level(parse_log_level(pending_.log_level));
            debug_since_ = log_level() == LogLevel::Debug ? clk::now() : clk::time_point{};
            KLOGI("engine", "log level: %s", log_level_name(log_level()));
        }
        settings_ = pending_;
        interp_wanted = settings_.interp.enabled; // before the debug bypass: a bypass is an A/B, not a new rate
        // Debug bypasses act on an effective copy.
        if (bypass_.tonemap) settings_.tonemap.enabled = false;
        if (bypass_.lut) settings_.calibration.enabled = false;
        if (bypass_.interp) settings_.interp.enabled = false;
        if (bypass_.warp) {
            settings_.geometry.enabled = false;
            if (settings_.aspect.mode == "nls") settings_.aspect.mode = "fit";
        }
        // Set-up patterns fill the frame and must stay exact: no bar detection
        // (a black background is not a letterbox) and no detail enhancement.
        if (settings_.input.source == "patterns") {
            settings_.aspect.auto_detect = false;
            settings_.tonemap.contrast_recovery = 0.0f;
        }
        // Kodi's menus: shown whole and as they are drawn. No bar detection
        // (dark menus are not letterboxes), no stretching to the screen shape,
        // no motion, no look-ahead (menus must answer the remote at once).
        if (settings_.input.source == "kodi") {
            settings_.aspect.auto_detect = false;
            settings_.aspect.mode = "fit";
            settings_.tonemap.contrast_recovery = 0.0f;
            settings_.tonemap.lookahead_frames = 0;
            settings_.interp.enabled = false;
            interp_wanted = false;
        }
        // A new film: its tracks are chosen afresh.
        if (pending_.input.path != open_input_.path || pending_.input.source != open_input_.source) {
            pending_.audio.track = settings_.audio.track = -1;
            pending_.subtitles.track = settings_.subtitles.track = -1;
        }
    }
    applied_version_ = v;
    update_remote();
    update_kodi_host();
    // Game mode: no look-ahead and no interpolation, so the picture leaves as
    // soon as it arrives. Auto: capture input above 30 fps (consoles, PCs).
    {
        const auto &gm = settings_.input.game_mode;
        const bool live_fast = is_capture_source(settings_.input.source) && src_info_.fps > 30.5;
        bool game = gm == "on" || (gm == "auto" && live_fast);
        if (game != game_active_)
            KLOGI("engine", "game mode %s", game ? "on" : "off");
        game_active_ = game;
        if (game) {
            settings_.tonemap.lookahead_frames = 0;
            settings_.interp.enabled = false;
            interp_wanted = false;
        }
        // Motion turned on or off, Output rate / Refresh / Upscale changed while
        // a film plays, or a capture source changed its rate or size: the
        // display mode follows.
        if (source_ && rate_for_interp_ >= 0 &&
            (int(interp_wanted) != rate_for_interp_ || settings_.display.refresh_hz != rate_for_refresh_ ||
             src_info_.fps != rate_for_fps_ || int(settings_.scaling.upscale) != rate_for_upscale_ ||
             src_info_.width != rate_for_w_ || src_info_.height != rate_for_h_ ||
             (interp_wanted && settings_.interp.target_hz != rate_for_target_))) {
            const double before = out_hz_;
            const DisplayMode was = sink_->mode();
            pick_output_rate(interp_wanted);
            const DisplayMode now_mode = sink_->mode();
            if (std::fabs(out_hz_ - before) > 0.001 || now_mode.width != was.width || now_mode.height != was.height) {
                KLOGI("engine", "output %dx%d @ %.3f -> %dx%d @ %.3f Hz (motion %s, upscale %s)", was.width,
                      was.height, before, now_mode.width, now_mode.height, out_hz_, interp_wanted ? "on" : "off",
                      settings_.scaling.upscale ? "on" : "off");
                first_present_ = true; // restart the clock and refresh timing at the new mode
            }
        }
        // Display queue: frames rendered ahead of their refresh. Game mode keeps
        // the shortest that still double-buffers.
        const int depth = game ? 2 : settings_.output.queue_frames;
        if (sink_ && depth != queue_depth_) {
            sink_->set_queue_depth(depth);
            queue_depth_ = depth;
        }
    }
    // Track changes on the open film.
    if (source_ && open_input_.source == "file" && !reopen_) {
        const auto &a = settings_.audio, &b = applied_audio_;
        if (a.track != b.track || a.languages != b.languages) {
            reopen_ = true; // a new audio decoder: reopen and continue where we were
            resume_at_ = position_.load();
        }
        const auto &s = settings_.subtitles, &o = applied_subs_;
        if (s.track != o.track || s.mode != o.mode || s.languages != o.languages)
            reselect_subtitles();
    }
    applied_subs_ = settings_.subtitles;
    applied_audio_ = settings_.audio;
    {
        const auto &a = settings_.input, &b = open_input_;
        if (source_ && (a.source != b.source || a.path != b.path || a.decklink_device != b.decklink_device ||
                        a.v4l2_device != b.v4l2_device || a.capture_signal != b.capture_signal ||
                        a.kodi_display != b.kodi_display || a.kodi_host != b.kodi_host ||
                        a.kodi_socket != b.kodi_socket))
            reopen_ = true;
        // Set-up patterns are drawn at the output size for one signal.
        if (source_ && a.source == "patterns" &&
            (a.pattern != b.pattern || a.pattern_signal != b.pattern_signal || a.pattern_level != b.pattern_level ||
             src_info_.width != settings_.display.width || src_info_.height != settings_.display.height))
            reopen_ = true;
    }
    pipeline_->configure(settings_);
    sink_->set_color(pipeline_->output_color());
    projector_.configure(settings_.projector);
    generator_.configure(settings_.calibration.generator == "resolve", settings_.calibration.generator_host,
                         settings_.calibration.generator_port);

    const auto &t = settings_.tonemap;
    PeakTrackerParams pp;
    pp.percentile = t.percentile;
    pp.min_peak_nits = t.min_peak_nits;
    pp.max_peak_nits = t.max_peak_nits;
    pp.smoothing_frames = t.smoothing_frames;
    pp.scene_low = t.scene_low;
    pp.scene_high = t.scene_high;
    pp.scene_window_frames = t.scene_window_frames;
    pp.lookahead = t.lookahead_frames;
    pp.brightness_stops = t.brightness;
    pp.memory_frames = tracker_memory_frames();
    // The scene target only means something to the Kestrel curve.
    pp.display_peak_nits = settings_.display.peak_nits;
    pp.target_strength = t.enabled && t.curve == "kestrel" ? t.scene_target : 0.0f;
    pp.bright_area_limit = t.bright_area_limit;
    pp.target_speed_stops = tracker_target_speed();
    tracker_.set_params(pp);

    BarDetectorParams bp;
    bp.threshold_pq = settings_.aspect.detect_threshold;
    bp.hold_frames = settings_.aspect.detect_hold_frames;
    bp.min_peak_pq = settings_.aspect.dark_frame_nits > 0 ? pq_from_nits(settings_.aspect.dark_frame_nits) : 0.0f;
    bars_.set_params(bp);

    {
        std::lock_guard<std::mutex> lk(flow_m_);
        const std::string backend = settings_.interp.flow_backend + "|" + settings_.interp.model_path + "|" +
                                    settings_.interp.ncnn_model_path;
        if (flow_backend_ != backend) {
            flow_backend_ = backend;
            flow_rebuild_ = true; // the worker rebuilds it before the next pair
        }
    }
    placed_ = false; // recompute placement
}

// ---- ingest lane ---------------------------------------------------------------

WorkingFrame Engine::take_working()
{
    if (pool_.empty())
        return {};
    WorkingFrame w = pool_.back();
    pool_.pop_back();
    return w;
}

void Engine::recycle(WorkingFrame &w)
{
    if (w.tex && pool_.size() < 8)
        pool_.push_back(w);
    else
        pl_tex_destroy(ctx_->gpu(), &w.tex);
    w = {};
}

FrameRecord *Engine::find(int64_t idx)
{
    for (auto &r : recs_)
        if (r->index == idx)
            return r.get();
    return nullptr;
}

bool Engine::ingest_one(bool block)
{
    if (eof_)
        return false;
    auto t0 = clk::now();
    bool eof = false;
    auto frame = source_->read(block ? 100 : 0, &eof);
    if (!frame) {
        if (eof) {
            eof_ = true;
            analyse_pending(true); // every frame measured before the look-ahead empties
            while (auto d = tracker_.flush())
                if (FrameRecord *r = find(int64_t(d->index)))
                    r->tone = *d;
        }
        return false;
    }

    auto rec = std::make_unique<FrameRecord>();
    rec->index = frame->index;
    rec->pts = frame->pts;
    rec->hdr = frame->hdr;
    pl_frame pf{};
    if (!frame->map(ctx_->gpu(), &pf)) {
        KLOGW("engine", "cannot map frame %lld", (long long)rec->index);
        counters_.dropped++;
        return true;
    }
    if (rec->hdr) {
        // What the stream says about itself (shown in the status; the curve
        // uses Kestrel's own measurement, not these).
        const pl_hdr_metadata &h = pf.color.hdr;
        if (h.max_luma != src_meta_.max_luma || h.max_cll != src_meta_.max_cll || h.max_fall != src_meta_.max_fall) {
            {
                std::lock_guard<std::mutex> lk(status_m_);
                src_meta_ = h;
            }
            KLOGI("engine", "HDR metadata: mastering %.0f nits, MaxCLL %.0f, MaxFALL %.0f (for information: "
                            "tone mapping measures each frame)", h.max_luma, h.max_cll, h.max_fall);
        }
    }
    rec->working = take_working();
    bool ok = pipeline_->make_working(pf, rec->working);
    frame->unmap(ctx_->gpu(), &pf);
    frame.reset();
    if (!ok) {
        counters_.render_errors++;
        recycle(rec->working);
        return true;
    }
    if (is_capture_source(settings_.input.source)) {
        clock_.observe_arrival(rec->pts, now());
        last_arrival_ = clk::now();
        no_signal_shown_ = false;
        // The source changed format (resolution, rate, HDR): status, game mode
        // and the display rate follow, and the clock starts again.
        const SourceInfo si = source_->info();
        if (si.width != src_info_.width || si.height != src_info_.height || std::fabs(si.fps - src_info_.fps) > 0.001 ||
            src_info_.hdr != rec->hdr) {
            KLOGI("engine", "%s: now %dx%d %.3f Hz %s", si.description.c_str(), si.width, si.height, si.fps,
                  rec->hdr ? "HDR" : "SDR");
            const bool rate_changed = std::fabs(si.fps - src_info_.fps) > 0.001;
            const bool size_changed = si.width != src_info_.width || si.height != src_info_.height;
            {
                std::lock_guard<std::mutex> lk(status_m_);
                src_info_ = si;
                src_info_.hdr = rec->hdr;
            }
            if (rate_changed || size_changed)
                settings_version_++; // re-evaluates game mode and the output mode
        }
        if (signal_lost_.exchange(false)) {
            const SourceInfo si = source_->info();
            KLOGI("engine", "%s: signal back: %dx%d %.3f Hz %s", si.description.c_str(), si.width, si.height,
                  si.fps, rec->hdr ? "HDR" : "SDR");
        }
    }

    // Small copies for measurement, motion and the web UI's picture. They come
    // back from the GPU while the loop goes on; analyse_pending() uses them.
    const int aw = 384, ah = std::max(2, int(std::lround(384.0 * rec->working.height / rec->working.width)));
    analyzer_->start(Analyzer::Kind::Measure, rec->working, aw, ah, rec->rb_measure);
    if (settings_.interp.enabled && settings_.interp.mode == "flow") {
        const int fw = settings_.interp.flow_width & ~1;
        const int fh = std::max(16, int(std::lround(double(fw) * rec->working.height / rec->working.width)) & ~1);
        analyzer_->start(Analyzer::Kind::Flow, rec->working, fw, fh, rec->rb_flow);
    }
    {
        const int64_t now = steady_ms();
        const int pw = preview_w_.load();
        if (pw > 0 && now - preview_asked_ms_.load() < 3000 && now - preview_done_ms_ >= preview_every_ms_.load()) {
            const int ph = std::max(2, int(std::lround(double(pw) * rec->working.height / rec->working.width)));
            if (analyzer_->start(Analyzer::Kind::Preview, rec->working, pw, ph, rec->rb_preview))
                preview_done_ms_ = now;
        }
    }
    rec->ingest_ms = ms_since(t0);
    recs_.push_back(std::move(rec));
    analyse_pending(false);
    return true;
}

bool Engine::analyse_pending(bool wait)
{
    bool any = false;
    for (auto &rp : recs_) {
        FrameRecord *rec = rp.get();
        if (rec->analysed)
            continue;
        // In order: the bar detector and the peak tracker see frames one by one.
        if (!wait && !(analyzer_->ready(rec->rb_measure) && analyzer_->ready(rec->rb_flow) &&
                       analyzer_->ready(rec->rb_preview)))
            break;
        analyse(*rec);
        any = true;
    }
    return any;
}

void Engine::analyse(FrameRecord &r)
{
    FrameRecord *rec = &r;
    rec->analysed = true;
    auto t1 = clk::now();

    // Measurements.
    AnalysisImage img;
    std::vector<float> px;
    const int mw = rec->rb_measure.width(), mh = rec->rb_measure.height(); // take() clears them
    if (analyzer_->take(rec->rb_measure, px)) {
        img.width = mw;
        img.height = mh;
        img.rgba = std::move(px);
        rec->stats = measure_frame(img);
        rec->stats.index = uint64_t(rec->index);
    }
    rec->area = settings_.aspect.auto_detect ? bars_.update(rec->stats) : ActiveArea{};
    // Measure the picture only: black bars (and subtitles in them) would dilute
    // the average and let fewer bright pixels set the peak.
    if (img.width > 0 && (rec->area.top > 0 || rec->area.bottom > 0 || rec->area.left > 0 || rec->area.right > 0)) {
        MeasureOptions mo;
        mo.bar_top = rec->area.top;
        mo.bar_bottom = rec->area.bottom;
        mo.bar_left = rec->area.left;
        mo.bar_right = rec->area.right;
        measure_picture(img, mo, rec->stats);
    }
    if (tracker_.params().memory_frames != tracker_memory_frames() ||
        tracker_.params().target_speed_stops != tracker_target_speed()) { // the source's rate changed
        PeakTrackerParams tp = tracker_.params();
        tp.memory_frames = tracker_memory_frames();
        tp.target_speed_stops = tracker_target_speed();
        tracker_.set_params(tp);
    }
    if (auto d = tracker_.push(rec->stats)) {
        if (d->index == uint64_t(rec->index))
            rec->tone = *d;
        else if (FrameRecord *r2 = find(int64_t(d->index)))
            r2->tone = *d;
    }

    // Motion copy: pair it with the previous frame.
    if (rec->rb_flow.pending()) {
        const int fw = rec->rb_flow.width(), fh = rec->rb_flow.height();
        // Both reused frame to frame (see flow_img_spare_): new multi-MB buffers
        // every frame meant mmap/munmap and page faults every frame.
        static thread_local std::vector<float> fpx;
        std::shared_ptr<FlowImage> fi;
        {
            std::lock_guard<std::mutex> lk(flow_m_);
            if (!flow_img_spare_.empty()) {
                fi = std::move(flow_img_spare_.back());
                flow_img_spare_.pop_back();
            }
        }
        if (!fi)
            fi = std::make_shared<FlowImage>();
        if (analyzer_->take(rec->rb_flow, fpx)) {
            Analyzer::flow_from_rgba(fpx, fw, fh, *fi);
            rec->flow_img = fi;
            FrameRecord *prev = nullptr;
            for (auto &q : recs_)
                if (q->index + 1 == rec->index)
                    prev = q.get();
            if (prev && prev->flow_img && !prev->flow_requested) {
                std::lock_guard<std::mutex> lk(flow_m_);
                if (prev->flow_img->width == fi->width && prev->flow_img->height == fi->height) {
                    flow_jobs_.push_back({prev->index, prev->flow_img, fi});
                    flow_pending_++;
                } else {
                    // Across a flow_width change (or a new film shape) the previous
                    // copy is the old size, and estimators read both pictures at the
                    // size of the first. That pair gets no motion, as if its estimate
                    // had failed, so nothing waits for it: it shows real frames.
                    flow_done_[prev->index] = nullptr;
                    flow_cv_.notify_all();
                }
                prev->flow_requested = true;
                prev->flow_img.reset();
                flow_cv_.notify_one();
            }
        }
    }

    // The web UI's picture.
    AnalysisImage preview;
    if (rec->rb_preview.pending()) {
        preview.width = rec->rb_preview.width();
        preview.height = rec->rb_preview.height();
        if (!analyzer_->take(rec->rb_preview, preview.rgba)) // after reading the size: take() clears it
            preview = {};
    }
    double t_analysis = ms_since(t1);

    {
        std::lock_guard<std::mutex> lk(status_m_);
        counters_.ingested++;
        avg(times_.ingest, rec->ingest_ms);
        avg(times_.analysis, t_analysis);
        for (GpuStage g : {GpuStage::Upload, GpuStage::Measure})
            avg(times_.gpu[int(g)], ctx_->take_gpu_ns(g) / 1e6);
        last_stats_ = rec->stats;
        last_img_ = img;
        if (preview.width > 0)
            last_preview_ = std::move(preview);
    }
}

// ---- analysis lane ---------------------------------------------------------------

void Engine::flow_worker()
{
    constexpr size_t kSpareFields = 4;
    constexpr size_t kSpareImages = 4;
    std::vector<std::shared_ptr<FlowField>> retired;
    for (;;) {
        FlowJob job;
        bool rebuild = false;
        {
            std::unique_lock<std::mutex> lk(flow_m_);
            flow_cv_.wait(lk, [&] { return stop_ || !flow_jobs_.empty() || !flow_retired_.empty(); });
            if (stop_)
                break;
            retired.swap(flow_retired_);
            if (flow_jobs_.empty()) {
                // Only motion to let go of (a seek or a stop handed back a batch).
                lk.unlock();
                retired.clear();
                continue;
            }
            // Behind? Drop pairs the picture has already passed (real time only).
            const int64_t from = flow_needed_from_.load();
            int skipped = 0;
            while (from >= 0 && flow_jobs_.size() > 1 && flow_jobs_.front().index < from) {
                flow_jobs_.pop_front();
                flow_pending_--;
                skipped++;
            }
            if (skipped) {
                flow_skipped_ += skipped;
                KLOGD("flow", "skipped %d pair(s) already shown", skipped);
            }
            job = flow_jobs_.front();
            flow_jobs_.pop_front();
            rebuild = flow_rebuild_;
            flow_rebuild_ = false;
        }
        // Motion the picture has passed: keep a few fields to fill again, free
        // the rest here, never on the present thread.
        for (auto &f : retired) {
            if (f.use_count() > 1)
                f.reset(); // another holder is in this batch (or still on screen)
            else if (flow_spare_.size() < kSpareFields)
                flow_spare_.push_back(std::move(f));
        }
        retired.clear();
        // Fixed-size estimators (RIFE on TensorRT / ncnn) reject other sizes, so a
        // new film with another shape, or a new flow_width, needs a new one too.
        if (!flow_est_ || rebuild || job.a->width != flow_est_w_ || job.a->height != flow_est_h_) {
            InterpSettings is;
            {
                std::lock_guard<std::mutex> sl(settings_m_);
                is = pending_.interp;
            }
            // A pair copied before a flow_width change is the old size. Building
            // for it would pair the new model with the old size (a fixed-size
            // engine refuses it and falls back to the CPU estimator), then build
            // again for the next pair. Give it no motion and build once, for the
            // first pair at the new width.
            if (job.a->width != (is.flow_width & ~1)) {
                std::lock_guard<std::mutex> lk(flow_m_);
                flow_done_[job.index] = nullptr;
                flow_rebuild_ = flow_rebuild_ || rebuild;
                flow_pending_--;
                flow_cv_.notify_all();
                continue;
            }
            // Built without holding flow_m_: loading a model can take seconds and
            // the ingest lane must keep queueing pairs meanwhile.
            flow_est_.reset();
            flow_est_ = make_flow_estimator(is, job.a->width, job.a->height);
            flow_est_w_ = job.a->width;
            flow_est_h_ = job.a->height;
            KLOGI("flow", "motion estimator: %s at %dx%d", flow_est_->name(), flow_est_w_, flow_est_h_);
        }
        auto t0 = clk::now();
        std::shared_ptr<FlowField> field;
        if (!flow_spare_.empty()) {
            field = std::move(flow_spare_.back());
            flow_spare_.pop_back();
            // Empty but keeping capacity: estimators resize() what they fill, and
            // one that fills less (cpu-lk has no mid/mask) must not leave old motion.
            field->width = field->height = 0;
            for (auto *v : {&field->fwd, &field->bwd, &field->mid0, &field->mid1, &field->mask})
                v->clear();
        } else {
            field = std::make_shared<FlowField>();
        }
        bool ok = flow_est_->estimate(*job.a, *job.b, *field);
        PairMotion pm;
        if (ok) {
            const FlowStats st = measure_flow(*field);
            pm.inconsistent = st.inconsistent;
            pm.widths_per_frame = field->width > 0 ? st.speed / float(field->width) : 0.0f;
            pm.match = motion_match(*job.a, *job.b, *field);
            KLOGD("flow", "pair %lld: %.1f%% inconsistent, speed %.2f flow px, match %.2f", (long long)job.index,
                  100.0 * st.inconsistent, st.speed, pm.match);
        }
        double ms = ms_since(t0);
        if (!ok && flow_spare_.size() < kSpareFields)
            flow_spare_.push_back(std::move(field));
        std::lock_guard<std::mutex> lk(flow_m_);
        flow_done_[job.index] = ok ? std::move(field) : nullptr;
        if (ok)
            flow_stats_[job.index] = pm;
        // The pair's first picture is done with (the second is the next pair's
        // first): hand it back to analyse() to fill again.
        if (job.a.use_count() == 1 && flow_img_spare_.size() < kSpareImages)
            flow_img_spare_.push_back(std::move(job.a));
        flow_pending_--;
        flow_ms_ = flow_ms_ == 0 ? ms : flow_ms_ * 0.9 + ms * 0.1;
        flow_cv_.notify_all();
    }
    flow_spare_.clear();
    // Destroyed on the thread that made it (GPU runtimes such as CUDA prefer it).
    flow_est_.reset();
}

void Engine::retire_flow(std::shared_ptr<FlowField> &f)
{
    if (f)
        flow_retired_.push_back(std::move(f));
    f.reset();
}

// ---- present lane ----------------------------------------------------------------

void Engine::drop_before(int64_t idx)
{
    std::unique_lock<std::mutex> lk(flow_m_, std::defer_lock);
    while (!recs_.empty() && recs_.front()->index < idx) {
        auto &r = recs_.front();
        recycle(r->working);
        r->gpu_flow.destroy(ctx_->gpu());
        if (r->flow) {
            if (!lk.owns_lock())
                lk.lock();
            retire_flow(r->flow);
        }
        recs_.pop_front();
    }
    if (!lk.owns_lock())
        lk.lock();
    for (auto it = flow_done_.begin(); it != flow_done_.end();) {
        if (it->first < idx) {
            retire_flow(it->second);
            it = flow_done_.erase(it);
        } else {
            ++it;
        }
    }
    // Keep a few earlier pairs: adaptive smoothness looks back to ramp out after a pan.
    for (auto it = flow_stats_.begin(); it != flow_stats_.end();)
        it = it->first < idx - 8 ? flow_stats_.erase(it) : std::next(it);
}

double Engine::upload_ahead(int64_t from, bool wanted)
{
    if (!wanted) {
        upload_credit_ = 0;
        return 0;
    }
    // Pairs from the one on screen up to a few ahead: their motion is usually
    // ready long before (look-ahead), so a texture or so per refresh keeps up
    // without any one refresh carrying a whole pair's worth (about 10 MB at
    // 960x540). The rate has to cover the source: at 24 -> 60 a pair lasts
    // 2.5 refreshes and needs 3 textures with RIFE's mask, so one a refresh
    // falls half a texture behind every pair. Send what the source needs plus
    // a quarter (at least one when any is waiting), never more than two in
    // one refresh.
    constexpr int kAhead = 3;
    const bool want_mid = settings_.interp.occlusion_mask;
    const double fps = src_info_.fps > 0 ? src_info_.fps : 24.0;
    const double per_refresh = out_hz_ > 0 ? 1.25 * (want_mid ? 3 : 2) * fps / out_hz_ : 1.0;
    upload_credit_ = std::min(upload_credit_ + per_refresh, std::max(2.0, std::ceil(per_refresh)));
    // At least one a refresh whenever something is waiting (the motion may
    // only just have arrived); the rate decides when a second one goes too.
    int budget = std::max(1, int(upload_credit_));
    double ms = 0;
    for (int64_t i = from; i <= from + kAhead && budget > 0; i++) {
        FrameRecord *r = find(i);
        if (!r)
            continue;
        if (!r->flow) {
            std::lock_guard<std::mutex> lk(flow_m_);
            auto it = flow_done_.find(i);
            if (it == flow_done_.end())
                break; // in order: later pairs aren't ready either
            r->flow = it->second;
        }
        if (!r->flow || !r->flow->valid())
            continue;
        auto t0 = clk::now();
        int sent = 0;
        upload_flow(*ctx_, *r->flow, r->gpu_flow, want_mid, budget, &sent);
        if (sent) {
            ms += ms_since(t0);
            budget -= sent;
            upload_credit_ = std::max(0.0, upload_credit_ - sent);
        }
    }
    return ms;
}

bool Engine::honours_cut(const PairMotion *motion) const
{
    const float need = settings_.interp.cut_match;
    if (need >= 1.0f || !motion || !std::isfinite(motion->match))
        return true;
    return motion->match < need;
}

float Engine::adaptive_strength(int64_t a, double fps)
{
    constexpr int R = 3; // pairs: an eighth of a second at 24 fps, each side
    constexpr int T = 2; // distrust spreads less far: a third of a frame per pair
    const float fail = settings_.interp.flow_fail / 100.0f;
    const bool adapt = settings_.interp.adapt_seconds > 0;
    std::vector<float> f(2 * R + 1, -1.0f), tr(2 * T + 1, -1.0f);
    std::lock_guard<std::mutex> lk(flow_m_);
    // Frame i starts a new shot (pair i - 1 ends on it).
    auto is_cut = [&](int64_t i) {
        const FrameRecord *r = find(i);
        if (!r || !r->tone || !r->tone->scene_cut)
            return false;
        auto it = flow_stats_.find(i - 1);
        return honours_cut(it != flow_stats_.end() ? &it->second : nullptr);
    };
    auto factor = [&](int64_t p) -> float {
        auto it = flow_stats_.find(p);
        if (it == flow_stats_.end() || (fail < 1.0f && it->second.inconsistent > fail))
            return -1.0f;
        return adapt_factor(float(it->second.widths_per_frame * fps), settings_.interp.adapt_seconds);
    };
    auto trust = [&](int64_t p) -> float {
        auto it = flow_stats_.find(p);
        return it == flow_stats_.end() ? -1.0f : trust_factor(it->second.inconsistent, fail);
    };
    // Outward from the current pair, never past a cut (pair p ends at frame p + 1).
    f[R] = factor(a);
    tr[T] = trust(a);
    for (int k = 1; k <= R && !is_cut(a + k); k++) {
        f[size_t(R + k)] = factor(a + k);
        if (k <= T)
            tr[size_t(T + k)] = trust(a + k);
    }
    for (int k = 1; k <= R && !is_cut(a - k + 1); k++) {
        f[size_t(R - k)] = factor(a - k);
        if (k <= T)
            tr[size_t(T - k)] = trust(a - k);
    }
    return (adapt ? ramp_factor(f, R) : 1.0f) * distrust_ramp(tr, T);
}

bool Engine::present_one()
{
    auto t_frame = clk::now();
    // Debug logging left on goes back to info after log_debug_hours.
    if (debug_since_ != clk::time_point{} && settings_.log_debug_hours > 0 &&
        t_frame - debug_since_ > std::chrono::duration<double>(settings_.log_debug_hours * 3600.0)) {
        debug_since_ = {};
        KLOGI("engine", "debug logging on for %g h: back to info (log_debug_hours)", settings_.log_debug_hours);
        std::lock_guard<std::mutex> lk(settings_m_);
        pending_.log_level = "info";
        settings_version_++;
    }
    apply_settings_if_changed();
    // A capture asked for on the command line (offline runs are too quick for the socket).
    if (!opt_.tap_stage.empty() && !tap_cli_done_ && counters_.presented >= opt_.tap_after) {
        tap_stage_ = opt_.tap_stage;
        tap_path_ = opt_.tap_path;
        tap_pending_ = true;
        tap_cli_done_ = true;
    }
    const bool realtime = sink_->realtime();
    const double fps = snap_frame_rate(src_info_.fps > 0 ? src_info_.fps : 24.0);

    auto newest_decided = [&]() -> const FrameRecord * {
        for (auto it = recs_.rbegin(); it != recs_.rend(); ++it)
            if ((*it)->tone)
                return it->get();
        return nullptr;
    };

    // Start: fill the look-ahead before the first picture. A capture input on a
    // display may have no signal: don't block the loop waiting for one.
    const bool live_capture = realtime && is_capture_source(settings_.input.source);
    if (first_present_ && live_capture && !newest_decided() && !wait_for_signal())
        return true;
    if (first_present_) {
        while (!newest_decided() && !eof_ && !stop_) {
            ingest_one(true);
            analyse_pending(true); // starting: waiting for the GPU is fine
        }
        const FrameRecord *f = nullptr;
        for (auto &r : recs_)
            if (r->tone) { f = r.get(); break; }
        if (!f) {
            KLOGD("engine", "start: no decided frame (eof=%d stop=%d recs=%zu)", int(eof_), int(stop_.load()), recs_.size());
            return false;
        }
        ClockMode mode = !realtime                                  ? ClockMode::Virtual
                         : is_capture_source(settings_.input.source) ? ClockMode::Live
                         : src_info_.has_audio                      ? ClockMode::Audio
                                                                    : ClockMode::Wall;
        double latency = (game_active_ ? 1 : settings_.tonemap.lookahead_frames + 2) / fps;
        clock_.reset(mode, f->pts, now(), out_hz_, latency);
        refresh_.reset();
        phase_off_ = 0;
        KLOGI("engine", "clock: %s", clock_name(mode));
    }

    double t = clock_.source_time(now(), source_->clock());
    // On a display, each frame is shown `queue_depth_ - 1` refreshes after it is
    // rendered (the queue is full in steady state). With the sound as master,
    // aim at the sound that will be heard then; and time every frame for its
    // own refresh rather than for the loop's wake-up (RefreshClock).
    if (realtime && clock_.mode() != ClockMode::Virtual && !clock_.paused() && !frozen_ && out_hz_ > 0) {
        if (clock_.mode() == ClockMode::Audio && queue_depth_ > 1)
            t += (queue_depth_ - 1) / out_hz_;
        t = refresh_.next(t, 1.0 / out_hz_);
    } else {
        refresh_.reset();
    }
    static double frozen_t = 0;
    if (frozen_) {
        if (step_requests_ > 0) {
            step_requests_--;
            frozen_t += 1.0 / out_hz_;
        }
        t = frozen_t;
    } else {
        frozen_t = t;
    }

    // Keep decided frames ahead of the clock.
    const double need = t + 1.5 / fps;
    for (int i = 0; !stop_; i++) {
        // Measurements whose GPU copies have arrived. Offline runs take every
        // copy at once (same frames, same order: deterministic); in real time
        // the loop waits for the GPU only when the frame due now has no tone
        // decision yet.
        const FrameRecord *nd = newest_decided();
        analyse_pending(!realtime || !nd || nd->pts < t);
        nd = newest_decided();
        if (nd && nd->pts >= need)
            break;
        if (eof_)
            break;
        if (realtime && i >= 4)
            break; // don't stall the refresh; count it below if we fell behind
        if (!ingest_one(!realtime || !nd) && !realtime && !eof_)
            continue;
    }

    std::vector<double> times;
    std::vector<int64_t> idx;
    for (auto &r : recs_)
        if (r->tone) {
            times.push_back(r->pts);
            idx.push_back(r->index);
        }
    if (times.empty())
        return !eof_;
    if (eof_ && t > times.back() + 1.0 / fps && !frozen_)
        return false; // played everything
    // Capture gone quiet: within the grace time the last picture stays (a
    // source renegotiating HDR or its resolution); after it, start over as at
    // opening, which shows black and waits without blocking the loop.
    if (live_capture && !frozen_ && t > times.back() + 2.0 / fps &&
        std::chrono::duration<double>(clk::now() - last_arrival_).count() >= settings_.input.signal_grace_s) {
        flush_frames();
        tracker_.reset();
        bars_.reset();
        first_present_ = true;
        last_shown_ = -1;
        wait_for_signal();
        return true;
    }

    CadenceParams cp;
    cp.mode = interp_mode(settings_.interp);
    cp.strength = settings_.interp.strength;
    if (rate_slips(fps, out_hz_))
        cp.mode = InterpMode::Repeat; // a clock mismatch: real frames, an occasional repeat or skip
    // Phase lock (real time): shift the cadence by at most half a grid step
    // (2.5x: a tenth of a frame, ~4 ms) so real frames land on refreshes. The
    // offset follows the measured residual smoothly, so a small steady offset
    // (seen: +0.025 of a frame, leaving many real frames at t ~ 0.03) is taken
    // out too, and a slow clock drift is followed without jumps.
    double t_plan = t;
    if (realtime && !frozen_ && cp.mode != InterpMode::Repeat && clock_.mode() != ClockMode::Virtual) {
        if (const int pts_per = cadence_points(fps, out_hz_); pts_per > 1) {
            const double grid = 1.0 / (fps * pts_per);
            phase_off_ = track_phase(phase_off_, phase_residual(t, times, pts_per), grid);
            t_plan = t + phase_off_;
        }
    }
    CadenceStep step;
    float strength = cp.strength;
    if (cp.mode != InterpMode::Repeat && (settings_.interp.adapt_seconds > 0 || settings_.interp.flow_fail < 100)) {
        // Plan at full strength to learn the pair, then pull the step toward the
        // real frame as much as that pair's motion asks (motion-adaptive), and as
        // far as the motion around it can't be trusted (flow_fail's fade).
        CadenceParams full = cp;
        full.strength = 1.0f;
        step = plan_step(t_plan, times, idx, full);
        if (step.synthesize()) {
            if (!realtime) {
                // Offline runs must not depend on timing: wait for the motion of
                // every pair queued so far (the look-ahead), as synthesis does.
                std::unique_lock<std::mutex> lk(flow_m_);
                flow_cv_.wait_for(lk, std::chrono::seconds(30), [&] { return flow_pending_ <= 0 || stop_.load(); });
            }
            strength = cp.strength * adaptive_strength(step.a, fps);
            step = with_strength(step, strength);
        }
    } else {
        step = plan_step(t_plan, times, idx, cp);
    }
    FrameRecord *A = find(step.a), *B = find(step.b);
    if (!A)
        return !eof_;
    if (step.a > last_shown_ + 1 && last_shown_ >= 0 && !step.synthesize())
        counters_.dropped += step.a - last_shown_ - 1;

    // Interpolate?
    const char *fallback = nullptr;
    bool synth = step.synthesize() && B && B != A;
    // A brightness cut stops interpolation at once unless the motion estimate
    // can show it was only light (interp.cut_match): then wait for it below.
    const bool cut_candidate = synth && B->tone && B->tone->scene_cut;
    const bool cut_checkable = cut_candidate && cp.mode == InterpMode::Flow && settings_.interp.cut_match < 1.0f;
    if (cut_candidate && !cut_checkable) {
        synth = false;
        fallback = "scene-cut";
    }
    bool cut_ignored = false;
    bool flow_used = false;
    double t_upload_now = 0; // motion uploaded on the spot because it wasn't ahead
    if (synth && cp.mode == InterpMode::Flow) {
        if (!A->flow) {
            std::unique_lock<std::mutex> lk(flow_m_);
            auto ready = [&] { return flow_done_.count(A->index) > 0; };
            if (!realtime)
                flow_cv_.wait_for(lk, std::chrono::seconds(30), [&] { return ready() || stop_.load(); });
            if (ready())
                A->flow = flow_done_[A->index];
        }
        if (A->flow && A->flow->valid()) {
            // Usually uploaded ahead (upload_ahead); whatever is left goes now.
            auto t_up = clk::now();
            int sent = 0;
            flow_used = upload_flow(*ctx_, *A->flow, A->gpu_flow, settings_.interp.occlusion_mask, 0, &sent);
            if (sent)
                t_upload_now = ms_since(t_up);
        }
        if (!flow_used) {
            synth = false;
            fallback = "flow-late";
            counters_.flow_late++;
        }
    }
    // Motion that could not be followed (a whip pan, a flash): like a cut.
    std::optional<PairMotion> motion;
    if (flow_used) {
        std::lock_guard<std::mutex> lk(flow_m_);
        if (auto it = flow_stats_.find(A->index); it != flow_stats_.end())
            motion = it->second;
    }
    if (cut_checkable) {
        if (synth && motion && !honours_cut(&*motion)) {
            cut_ignored = true;
            counters_.cuts_ignored++;
        } else {
            synth = false;
            fallback = "scene-cut"; // also when the motion came late: it was a cut either way
        }
    }
    if (synth && motion && settings_.interp.flow_fail < 100 &&
        motion->inconsistent * 100.0f > settings_.interp.flow_fail) {
        synth = false;
        fallback = "flow-fail";
        counters_.flow_failed++;
    }

    const FrameRecord *nearest = (step.t < 0.5f || !B) ? A : B;
    const WorkingFrame *show = &nearest->working;
    ToneDecision tone = nearest->tone ? *nearest->tone : ToneDecision{};
    double t_synth = 0;
    float still_used = 0; // flow pixels, for the synthset capture
    if (synth) {
        auto t0 = clk::now();
        SynthParams sp;
        sp.t = step.t;
        sp.confidence = settings_.interp.confidence;
        sp.use_mask = settings_.interp.occlusion_mask;
        sp.use_flow = cp.mode == InterpMode::Flow;
        // Still areas keep the real frame (threshold in flow pixels).
        if (flow_used && A->working.width > 0)
            sp.still = settings_.interp.still_px * float(A->gpu_flow.width) / float(A->working.width);
        still_used = sp.still;
        if (synth_->run(A->working, B->working, flow_used ? &A->gpu_flow : nullptr, sp, synth_out_)) {
            show = &synth_out_;
            if (A->tone && B->tone) {
                tone.target_peak_nits = A->tone->target_peak_nits +
                                        (B->tone->target_peak_nits - A->tone->target_peak_nits) * step.t;
                if (A->tone->scene_target_nits > 0 && B->tone->scene_target_nits > 0) // in stops
                    tone.scene_target_nits =
                        std::exp2(std::log2(A->tone->scene_target_nits) +
                                  (std::log2(B->tone->scene_target_nits) - std::log2(A->tone->scene_target_nits)) * step.t);
                tone.frame_peak_nits = A->tone->frame_peak_nits;
            }
            counters_.synthesized++;
        } else {
            counters_.render_errors++;
        }
        t_synth = ms_since(t0);
    }

    // Placement (only recomputed when the picture shape or settings change).
    if (!placed_ || !(nearest->area == placed_area_) || placed_version_ != applied_version_) {
        PlacementInput pin;
        pin.src_w = show->width;
        pin.src_h = show->height;
        pin.out_w = sink_->mode().width;
        pin.out_h = sink_->mode().height;
        pin.active = nearest->area;
        placement_ = compute_placement(pin, settings_.aspect, settings_.geometry);
        // Always kept current: subtitles can need the post pass at any time.
        pipeline_->update_warp(placement_, settings_.geometry, pin.out_w, pin.out_h);
        placed_area_ = nearest->area;
        placed_version_ = applied_version_;
        placed_ = true;
    }

    // Debug taps of intermediate stages.
    if (tap_pending_) {
        if (tap_stage_ == "working")
            do_tap("working", nearest->working.tex, nearest->working.width, nearest->working.height);
        else if (tap_stage_ == "synth" && synth)
            do_tap("synth", synth_out_.tex, synth_out_.width, synth_out_.height);
        else if (tap_stage_ == "synthset" && synth && flow_used && A->flow && A->flow->valid() && B) {
            // Everything one synthesis step used, for checking a reimplementation
            // (tools/train/kestrel_synth.py): <path>.{a,b,out,fwd,bwd}.pfm + .json,
            // and {mid0,mid1,mask}.pfm when RIFE's mask was used
            const FlowField &f = *A->flow;
            auto flow_pfm = [&](const std::vector<float> &v, const std::string &p) {
                std::vector<float> rgb(size_t(f.width) * f.height * 3, 0.0f);
                for (size_t i = 0; i < size_t(f.width) * f.height; i++) {
                    rgb[i * 3] = v[i * 2];
                    rgb[i * 3 + 1] = v[i * 2 + 1];
                }
                return write_pfm(p, f.width, f.height, rgb);
            };
            const std::string &base = tap_path_;
            bool ok = save_tex(base + ".a.pfm", A->working.tex, A->working.width, A->working.height) &&
                      save_tex(base + ".b.pfm", B->working.tex, B->working.width, B->working.height) &&
                      save_tex(base + ".out.pfm", synth_out_.tex, synth_out_.width, synth_out_.height) &&
                      flow_pfm(f.fwd, base + ".fwd.pfm") && flow_pfm(f.bwd, base + ".bwd.pfm");
            // RIFE's midpoint motion and occlusion mask, when the synthesis used them.
            const bool mid = f.has_mid() && settings_.interp.occlusion_mask && A->gpu_flow.has_mid;
            if (mid) {
                std::vector<float> m2(f.mask.size() * 2, 0.0f);
                for (size_t i = 0; i < f.mask.size(); i++)
                    m2[i * 2] = f.mask[i];
                ok = ok && flow_pfm(f.mid0, base + ".mid0.pfm") && flow_pfm(f.mid1, base + ".mid1.pfm") &&
                     flow_pfm(m2, base + ".mask.pfm");
            }
            if (FILE *j = std::fopen((base + ".json").c_str(), "w")) {
                std::fprintf(j, "{\"t\": %.9g, \"confidence\": %.9g, \"mid_confidence\": %.9g, \"flow_linear\": %s, \"still\": %.9g, \"mid\": %s}\n",
                             step.t, std::max(settings_.interp.confidence, 1e-3f),
                             std::clamp(settings_.interp.confidence, 0.0f, 1.0f),
                             ctx_->flow_linear() ? "true" : "false", still_used, mid ? "true" : "false");
                std::fclose(j);
            }
            KLOGI("debug", "tap synthset (t=%.3f) -> %s.*: %s", step.t, base.c_str(), ok ? "ok" : "failed");
            tap_pending_ = false;
        }
        else if (tap_stage_ == "flow" && A->flow && A->flow->valid()) {
            const FlowField &f = *A->flow;
            std::vector<float> rgb(size_t(f.width) * f.height * 3, 0.0f);
            for (size_t i = 0; i < size_t(f.width) * f.height; i++) {
                rgb[i * 3] = f.fwd[i * 2];
                rgb[i * 3 + 1] = f.fwd[i * 2 + 1];
                rgb[i * 3 + 2] = std::hypot(f.fwd[i * 2] + f.bwd[i * 2], f.fwd[i * 2 + 1] + f.bwd[i * 2 + 1]);
            }
            bool ok = write_pfm(tap_path_, f.width, f.height, rgb);
            KLOGI("debug", "tap flow -> %s (%s; R,G = motion px, B = inconsistency)", tap_path_.c_str(),
                  ok ? "ok" : "failed");
            tap_pending_ = false;
        }
    }

    update_subtitles(t);
    update_osd();
    // Lens memory for the film's shape (sent on another thread).
    if (realtime && settings_.projector.type != "none")
        if (int mem = lens_.update(settings_.projector, placement_.content_aspect, now()))
            projector_.recall(mem);
    // Picture mode for the content: SDR or HDR, sent when the content type,
    // the choice or the projector changes (not again for every film).
    if (realtime && settings_.projector.type != "none") {
        const auto &pp = settings_.projector;
        const std::string want = src_info_.hdr ? pp.picture_mode_hdr : pp.picture_mode_sdr;
        const std::string key = pp.type + "|" + pp.host + "|" + want;
        if (!want.empty() && key != mode_sent_key_) {
            projector_.picture_mode(want);
            mode_sent_key_ = key;
        }
    }

    // Render and present.
    // `wait` is the time the screen took to hand over a buffer (on a display,
    // up to a refresh: that is pacing, not work); `render` is the work after it.
    auto t_w = clk::now();
    pl_frame target{};
    bool ok = sink_->begin(&target);
    double t_wait = ms_since(t_w);
    auto t_r = clk::now();
    if (ok && sink_->realtime())
        fit_target_color(target);
    take_cpu_work(); // count only what the render call does
    ok = ok && pipeline_->render(*show, nearest->hdr, tone, placement_, target);
    double t_render = ms_since(t_r);
    const CpuWorkTally work = take_cpu_work();
    const double t_post = pipeline_->last_post_ms();
    note_slow_render(t_render, work, t_post);
    if (ok && tap_pending_ && tap_stage_ == "final")
        tap_final(target);
    auto t_p = clk::now();
    ok = ok && sink_->present();
    double t_present = ms_since(t_p);
    ctx_->end_frame();
    if (!ok)
        counters_.render_errors++;

    if (first_present_) {
        first_present_ = false;
        source_->set_paused(false);
    }
    if (!frozen_)
        clock_.advance_frame();
    // The next pairs' motion, a texture at a time, while this refresh is on screen.
    const double t_upload_ahead = upload_ahead(step.a, cp.mode == InterpMode::Flow && settings_.interp.enabled);
    if (!step.synthesize() || !synth)
        last_shown_ = nearest->index;
    else
        last_shown_ = A->index;
    if (realtime)
        flow_needed_from_ = step.a;

    {
        std::lock_guard<std::mutex> lk(status_m_);
        counters_.presented++;
        counters_.late_refreshes = refresh_.late();
        if (nearest->tone && nearest->tone->scene_cut && nearest->index != last_step_.a)
            counters_.scene_cuts++;
        avg(times_.synth, t_synth);
        avg(times_.wait, t_wait);
        avg(times_.render, t_render);
        avg(times_.render_lut, work.lut_ms);
        avg(times_.render_shader, work.shader_ms);
        avg(times_.render_post, t_post);
        avg(times_.present, t_present);
        avg(times_.upload, t_upload_now + t_upload_ahead);
        if (t_upload_now > 0)
            counters_.uploads_late++;
        avg(times_.frame, ms_since(t_frame));
        for (GpuStage g : {GpuStage::Synth, GpuStage::Render, GpuStage::Warp})
            avg(times_.gpu[int(g)], ctx_->take_gpu_ns(g) / 1e6);
        times_.flow = flow_ms_;
        last_tone_ = tone;
        position_ = nearest->pts;
        last_area_ = nearest->area;
        last_step_ = step;
    }
    if (trace_)
        trace_frame(step, tone, synth, flow_used, strength, motion ? &*motion : nullptr, fallback, cut_ignored);

    drop_before(A->index);
    if (settings_.output.max_frames > 0 && counters_.presented >= settings_.output.max_frames)
        return false;
    return true;
}

void Engine::flush_frames()
{
    pl_gpu gpu = ctx_->gpu();
    pl_gpu_finish(gpu);
    std::lock_guard<std::mutex> lk(flow_m_);
    while (!recs_.empty()) {
        recycle(recs_.front()->working);
        recs_.front()->gpu_flow.destroy(gpu);
        retire_flow(recs_.front()->flow);
        recs_.pop_front();
    }
    flow_pending_ -= int(flow_jobs_.size()); // a running job still counts itself down
    flow_jobs_.clear();
    for (auto &kv : flow_done_)
        retire_flow(kv.second);
    flow_done_.clear();
    flow_cv_.notify_all();
    flow_stats_.clear();
}

// Capture on a display, nothing decided to show yet (just opened, or the
// signal went away): wait a little, keep the loop responsive (settings,
// remote keys, another input), and after the grace time show black and say
// "no signal" once. Returns true as soon as a frame has a tone decision.
bool Engine::wait_for_signal()
{
    for (int i = 0; i < 2 && !stop_; i++) {
        ingest_one(true); // up to 100 ms each
        analyse_pending(true);
        for (auto &r : recs_)
            if (r->tone)
                return true;
    }
    const double gone = std::chrono::duration<double>(clk::now() - last_arrival_).count();
    if (gone >= settings_.input.signal_grace_s && !no_signal_shown_) {
        if (!signal_lost_)
            KLOGI("engine", "%s: no signal for %.1f s: black screen until it is back",
                  src_info_.description.c_str(), gone);
        signal_lost_ = true;
        no_signal_shown_ = true;
        show_black();
    }
    return false;
}

void Engine::restart_source()
{
    flush_frames();
    pl_gpu gpu = ctx_->gpu();
    if (source_)
        source_->release_gpu(gpu);
    source_.reset();
    pipeline_->set_subtitles({});
    lens_.reset();
    tracker_.reset();
    bars_.reset();
    eof_ = false;
    first_present_ = true;
    last_shown_ = -1;
    reopen_ = false;
    {
        std::lock_guard<std::mutex> lk(status_m_);
        src_meta_ = {};
    }
    last_arrival_ = clk::now(); // the grace time counts from opening
    signal_lost_ = false;
    no_signal_shown_ = false;
    if (!open_source()) {
        // A file that will not open is not tried again until the input changes
        // (a capture card that is not there yet is retried every 2 s).
        failed_file_ = settings_.input.source == "file" ? settings_.input.path : std::string();
        KLOGE("engine", "cannot open the new input (%s%s%s); black until another is chosen",
              settings_.input.source.c_str(), settings_.input.source == "file" ? ": " : "",
              settings_.input.source == "file" ? settings_.input.path.c_str() : "");
        source_.reset();
        // Black, not the last picture: a frozen Kodi menu looked like Kodi had
        // stopped answering.
        if (sink_ && sink_->realtime())
            show_black();
        return;
    }
    applied_subs_ = settings_.subtitles;
    applied_audio_ = settings_.audio;
    refresh_tracks_json();
    settings_version_++; // re-evaluate game mode for the new source
    if (!source_) {
        // Idle: nothing is drawn any more, so the menu goes too. (A loop or a
        // new audio track reopens the same film and keeps it open.)
        menu_.close();
        pipeline_->set_osd({});
        osd_shown_ = false;
        return;
    }
    if (resume_at_ > 0 && source_->can_seek()) {
        seek_to_ = resume_at_;
        seek_req_ = true;
    }
    resume_at_ = -1;
    // Follow the new source's frame rate.
    pick_output_rate(settings_.interp.enabled);
    const DisplayMode om = sink_->mode();
    KLOGI("engine", "input switched: %s (%dx%d %.3f fps -> %dx%d %.3f Hz, upscale %s)", src_info_.description.c_str(),
          src_info_.width, src_info_.height, snap_frame_rate(src_info_.fps > 0 ? src_info_.fps : 24.0), om.width,
          om.height, out_hz_, settings_.scaling.upscale ? "on" : "off");
}

void Engine::pick_output_rate(bool interp_on)
{
    rate_for_fps_ = src_info_.fps;
    rate_for_refresh_ = settings_.display.refresh_hz;
    rate_for_target_ = settings_.interp.target_hz;
    rate_for_interp_ = interp_on;
    rate_for_upscale_ = settings_.scaling.upscale;
    rate_for_w_ = src_info_.width;
    rate_for_h_ = src_info_.height;
    if (!sink_ || !sink_->realtime() || !source_)
        return;
    DisplayMode want = choose_mode(interp_on);
    // Kodi's menus have no rate of their own: keep the display's refresh, so
    // going back to the menus after a film does not switch it. The size still
    // follows Kodi's picture (1920x1080, or the configured size when
    // upscaling): after a small film the menus must not stay at, say, 640x480.
    if (open_input_.source == "kodi") {
        const DisplayMode cur = sink_->mode();
        for (const DisplayMode &m : sink_->modes())
            if (m.width == want.width && m.height == want.height && std::fabs(m.refresh - cur.refresh) < 0.01) {
                want.refresh = m.refresh;
                break;
            }
    }
    const DisplayMode cur = sink_->mode();
    if (want.width != cur.width || want.height != cur.height || std::fabs(want.refresh - cur.refresh) > 0.001)
        sink_->set_mode(want);
    out_hz_ = sink_->mode().refresh;
}

// The display mode for the current source: its own size unless upscaling (see
// choose_output_size), at the refresh choose_refresh picks among that size's rates.
DisplayMode Engine::choose_mode(bool interp_on) const
{
    const double fps = snap_frame_rate(src_info_.fps > 0 ? src_info_.fps : 24.0);
    const double target = settings_.display.refresh_hz > 0 ? settings_.display.refresh_hz
                          : interp_on                       ? settings_.interp.target_hz
                                                            : 0.0;
    const std::vector<DisplayMode> modes = sink_->modes();
    std::vector<OutputSize> sizes;
    for (const DisplayMode &m : modes)
        if (std::find(sizes.begin(), sizes.end(), OutputSize{m.width, m.height}) == sizes.end())
            sizes.push_back({m.width, m.height});
    const OutputSize size = choose_output_size(src_info_.width, src_info_.height,
                                               {settings_.display.width, settings_.display.height},
                                               settings_.scaling.upscale, sizes);
    std::vector<double> rates;
    for (const DisplayMode &m : modes)
        if (m.width == size.width && m.height == size.height)
            rates.push_back(m.refresh);
    return {size.width, size.height, choose_refresh(fps, target, rates)};
}

// A screen's swapchain reports a generic colour space (usually sRGB). What goes
// down the cable must follow the user's display settings instead: gamma,
// primaries and the measured peak. HDR10 needs an HDR-capable swapchain.
void Engine::note_slow_render(double render_ms, const CpuWorkTally &work, double post_ms)
{
    const double budget = 1000.0 / std::max(out_hz_, 1.0);
    if (render_ms <= 0.5 * budget || !sink_->realtime())
        return;
    const int64_t now_ms = steady_ms();
    if (slow_render_logged_ms_ && now_ms - slow_render_logged_ms_ < 10000)
        return;
    slow_render_logged_ms_ = now_ms;
    const double rest = std::max(render_ms - work.lut_ms - work.shader_ms - post_ms, 0.0);
    KLOGW("engine",
          "slow render step %.1f ms (refresh %.1f ms): LUTs %.1f ms (%d), shader builds %.1f ms (%d), "
          "overlay pass %.1f ms, main render call %.1f ms",
          render_ms, budget, work.lut_ms, work.luts, work.shader_ms, work.shaders, post_ms, rest);
}

void Engine::fit_target_color(pl_frame &target)
{
    const pl_color_space want = pipeline_->output_color();
    const bool want_hdr = want.transfer == PL_COLOR_TRC_PQ;
    const bool have_hdr = target.color.transfer == PL_COLOR_TRC_PQ;
    if (want_hdr && !have_hdr) {
        static bool warned = false;
        if (!warned)
            KLOGW("engine", "the display path did not accept HDR10; sending SDR BT.2020 instead");
        warned = true;
        target.color = want;
        target.color.transfer = PL_COLOR_TRC_BT_1886;
        return;
    }
    target.color = want;
}

// The remote: read from /dev/input when input.remote says so ("auto": with
// the direct display output, where no desktop delivers keys).
void Engine::update_remote()
{
    const auto &r = settings_.input.remote;
    const bool want = r == "on" || (r == "auto" && settings_.output.sink == "display");
    if (want && !remote_)
        remote_ = std::make_unique<RemoteInput>();
    else if (!want && remote_)
        remote_.reset();
}

// Keys go to Kodi while its menus are shown, unless Kestrel's own menu is open.
// Kestrel hosts Kodi whenever input.kodi_host = kestrel, whatever the input:
// Kodi stays connected while films and captures play. (Closing the host when
// a film started cut Kodi off: it crashed, taking kestrel-play with it.) The
// socket exists from start-up, so kestrel-kodi.service can connect any time.
void Engine::update_kodi_host()
{
#ifdef KESTREL_WITH_WAYLAND
    const auto &in = settings_.input;
    // On the box's display always; elsewhere (tests, a window) only while Kodi
    // is the input or the screen to go back to.
    const bool in_use = settings_.output.sink == "display" || in.source == "kodi" || in.home == "kodi";
    const bool want = in.kodi_host == "kestrel" && in_use && ctx_ && ctx_->gpu();
    if (!want) {
        kodi_host_.reset();
        kodi_host_socket_.clear();
        return;
    }
    if (kodi_host_ && kodi_host_socket_ == in.kodi_socket)
        return;
    kodi_host_.reset(); // the old socket goes first
    kodi_host_ = make_kodi_host(in.kodi_socket, ctx_->gpu(), 1920, 1080);
    kodi_host_socket_ = kodi_host_ ? in.kodi_socket : std::string();
#endif
}

std::string Engine::home_source() const
{
    const std::string &h = pending_.input.home;
    if (h == "kodi")
        return "kodi";
    if (h == "auto" && kodi_window_)
        return "kodi";
    return "idle";
}

bool Engine::keys_to_kodi() const
{
    return source_ && open_input_.source == "kodi" && !menu_.open();
}

void Engine::route_remote_key(const RemoteKey &k)
{
    // A release goes where its press went.
    auto down = kodi_down_.find(k.code);
    if (down != kodi_down_.end()) {
        if (k.value == 0) {
            if (source_)
                source_->send_key(down->second, false);
            kodi_down_.erase(down);
        }
        return; // repeats: Kodi repeats held keys itself
    }
    if (k.value == 1 && keys_to_kodi()) {
        const int code = kodi_key_for(k.code);
        if (source_->send_key(code, true))
            kodi_down_[k.code] = code;
        return;
    }
    if (k.value == 1 || (k.value == 2 && kestrel_key_repeats(k.code))) {
        const std::string a = kestrel_action_for_key(k.code);
        if (!a.empty())
            do_action(a);
    }
}

// Keys / remote from the output window, the control socket and /dev/input.
void Engine::handle_actions()
{
#ifdef KESTREL_WITH_WAYLAND
    // Kodi draws at full rate only while its menus are on screen.
    if (kodi_host_)
        kodi_host_->set_active(source_ && open_input_.source == "kodi" && open_input_.kodi_host == "kestrel");
    kodi_window_ = kodi_host_ && kodi_host_->has_window();
#endif
    std::vector<RemoteKey> codes;
    std::vector<std::string> acts, names;
    for (std::string &a : sink_->take_actions()) {
        if (a.rfind("key:", 0) == 0)
            names.push_back(a.substr(4)); // window keys: to Kodi too, when its menus are shown
        else
            acts.push_back(std::move(a));
    }
    {
        std::lock_guard<std::mutex> lk(keys_m_);
        names.insert(names.end(), injected_keys_.begin(), injected_keys_.end());
        injected_keys_.clear();
        codes.swap(injected_codes_);
    }
    for (auto &k : names) {
        // The web remote and automation keys work Kodi's menus too.
        const int code = kodi_key_for_name(k);
        if (code && keys_to_kodi() && source_->send_key(code, true)) {
            source_->send_key(code, false);
            continue;
        }
        acts.push_back("key:" + k);
    }
    if (kodi_down_.size() && (!source_ || open_input_.source != "kodi"))
        kodi_down_.clear(); // Kodi's connection went with its source: nothing is held there now
    for (const RemoteKey &k : codes)
        route_remote_key(k);
    if (remote_)
        for (const RemoteKey &k : remote_->take())
            route_remote_key(k);
    for (const std::string &a : acts)
        do_action(a);
}

void Engine::do_action(const std::string &a)
{
    KLOGD("engine", "action %s", a.c_str());
    if (a.rfind("key:", 0) == 0) {
        const std::string k = a.substr(4);
        // The menu takes the key when it is open (or being opened during playback).
        if (source_ || menu_.open()) {
            json patch;
            json cur;
            {
                std::lock_guard<std::mutex> lk(settings_m_);
                cur = pending_;
            }
            json st;
            {
                std::lock_guard<std::mutex> lk(status_m_);
                st = {{"tracks", tracks_json_}};
            }
            if (menu_.key(k, cur, settings_schema(), st, &patch)) {
                osd_last_key_ = now();
                if (!patch.is_null()) {
                    std::lock_guard<std::mutex> lk(settings_m_);
                    pending_ = merge_settings(pending_, patch);
                    settings_version_++;
                }
                return;
            }
        }
        static const std::map<std::string, std::string> playback = {
            {"left", "seek:-10"}, {"right", "seek:+10"}, {"up", "seek:+60"}, {"down", "seek:-60"},
            {"ok", "pause"},      {"back", "stop"}};
        auto it = playback.find(k);
        if (it != playback.end())
            do_action(it->second);
        return;
    }
    if (a == "pause") {
        pause_req_ = !pause_req_.load();
    } else if (a.rfind("seek:", 0) == 0) {
        seek_to_ = std::max(0.0, position_.load() + std::stod(a.substr(5)));
        seek_req_ = true;
    } else if ((a == "subs:next" || a == "audio:next") && source_) {
        // Cycle through the tracks; subtitles go round through "off".
        TrackList tl = source_->tracks();
        const bool subs = a == "subs:next";
        std::vector<int> ids;
        if (subs)
            ids.push_back(-2);
        for (const auto &t : subs ? tl.subtitles : tl.audio)
            ids.push_back(t.id);
        int cur = subs ? (tl.subtitle_current < 0 ? -2 : tl.subtitle_current) : tl.audio_current;
        auto it = std::find(ids.begin(), ids.end(), cur);
        if (ids.size() > 1) {
            int next = it == ids.end() || it + 1 == ids.end() ? ids.front() : *(it + 1);
            std::lock_guard<std::mutex> lk(settings_m_);
            (subs ? pending_.subtitles.track : pending_.audio.track) = next;
            settings_version_++;
        }
    } else if (a == "stop") {
        // Back / Stop first clears an alignment pattern left on the screen;
        // only the next press stops playback.
        std::lock_guard<std::mutex> lk(settings_m_);
        if (pending_.geometry.pattern != "off") {
            pending_.geometry.pattern = "off";
            pending_.geometry.pattern_focus = -1;
        } else {
            pending_.input.source = home_source();
        }
        settings_version_++;
    }
}

// Redraw the menu when it changed, the settings changed, or (information page)
// twice a second; close it after 30 s without a key.
void Engine::update_osd()
{
    const double t = now();
    if (menu_.open() && t - osd_last_key_ > 30.0)
        menu_.close();
    if (!menu_.open()) {
        if (osd_shown_) {
            pipeline_->set_osd({});
            osd_shown_ = false;
        }
        return;
    }
    if (osd_shown_ && menu_.revision() == osd_drawn_rev_ && settings_version_.load() == osd_drawn_settings_ &&
        t - osd_drawn_at_ < 0.5)
        return;
    json cur;
    {
        std::lock_guard<std::mutex> lk(settings_m_);
        cur = pending_;
    }
    json st = status_json();
    MenuView v = menu_.view(cur, settings_schema(), st);
    const DisplayMode m = sink_->mode();
    RectF area = placement_.screen;
    const auto &as = settings_.aspect;
    area.x0 = std::max({area.x0, 0.0f, as.mask_left * m.width});
    area.x1 = std::min({area.x1, float(m.width), m.width - as.mask_right * m.width});
    area.y0 = std::max({area.y0, 0.0f, as.mask_top * m.height});
    area.y1 = std::min({area.y1, float(m.height), m.height - as.mask_bottom * m.height});
    if (area.empty())
        area = {0, 0, float(m.width), float(m.height)};
    pipeline_->set_osd(osd_.render(v, area, std::max(settings_.aspect.anamorphic_factor, 1.0f)));
    osd_shown_ = true;
    osd_drawn_rev_ = menu_.revision();
    osd_drawn_settings_ = settings_version_.load();
    osd_drawn_at_ = t;
}

void Engine::show_black()
{
    pl_frame target{};
    if (sink_->begin(&target)) {
        pl_frame_clear_rgba(ctx_->gpu(), &target, (const float[4]){0, 0, 0, 1});
        sink_->present();
    }
}

bool Engine::generator_step()
{
    const double t = now();
    if (!gen_active_) {
        gen_active_ = true;
        gen_since_ = t;
        gen_drawn_seq_ = ~0ull;
        KLOGI("calib", "calibration mode: showing patches from %s:%d", settings_.calibration.generator_host.c_str(),
              settings_.calibration.generator_port);
        if (source_) { // hold the film (and its sound) where it is
            gen_saved_pause_ = pause_req_.load();
            pause_req_ = true;
            apply_transport();
        }
        menu_.close();
        sink_->set_active(true);
    }
    uint64_t seq = 0;
    Patch p = generator_.patch(&seq);
    const bool realtime = sink_->realtime();
    if (!p.valid) {
        // Waiting for the software: black on a screen; file outputs give up
        // after a while so a test run cannot hang.
        if (!realtime && t - gen_since_ > 20.0) {
            KLOGE("calib", "no patches received");
            return false;
        }
        if (realtime && gen_drawn_seq_ != 0) {
            show_black();
            gen_drawn_seq_ = 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return true;
    }
    // A screen keeps its last picture: redraw on a new patch (and now and
    // then); file outputs get a frame every step.
    if (realtime && seq == gen_drawn_seq_ && t - gen_drawn_at_ < 1.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return true;
    }
    pl_frame target{};
    bool ok = sink_->begin(&target);
    if (ok && realtime)
        fit_target_color(target);
    ok = ok && pipeline_->render_patch(target, p.fg, p.bg, p.rect, settings_.calibration.lut_on_patterns);
    if (ok && tap_pending_ && tap_stage_ == "final")
        tap_final(target);
    ok = ok && sink_->present();
    if (!ok)
        counters_.render_errors++;
    counters_.presented++;
    gen_drawn_seq_ = seq;
    gen_drawn_at_ = t;
    if (!realtime && settings_.output.max_frames > 0 && counters_.presented >= settings_.output.max_frames)
        return false;
    return true;
}

void Engine::leave_generator()
{
    gen_active_ = false;
    KLOGI("calib", "calibration mode off");
    if (source_) {
        pause_req_ = gen_saved_pause_;
        apply_transport(); // the clock resumes where it was paused
    }
    idle_shown_ = false;
    placed_ = false;
}

bool Engine::show_pattern_if_due()
{
    if (settings_.geometry.pattern == "off" || !sink_->realtime()) {
        pattern_shown_version_ = 0;
        return false;
    }
    if (pattern_shown_version_ == applied_version_)
        return true;
    pl_frame target{};
    if (!sink_->begin(&target))
        return true;
    fit_target_color(target);
    PlacementInput pin;
    pin.src_w = pin.out_w = sink_->mode().width;
    pin.src_h = pin.out_h = sink_->mode().height;
    Placement p = compute_placement(pin, settings_.aspect, settings_.geometry);
    pipeline_->update_warp(p, settings_.geometry, pin.out_w, pin.out_h);
    placed_ = false; // the film's own placement is rebuilt when it starts
    if (!pipeline_->render_pattern(p, target))
        counters_.render_errors++;
    sink_->present();
    pattern_shown_version_ = applied_version_;
    return true;
}

void Engine::apply_transport()
{
    // Pause / resume.
    bool want = pause_req_.load();
    if (want != paused_.load()) {
        paused_ = want;
        frozen_ = want;
        source_->set_paused(want);
        if (want)
            clock_.pause(now());
        else
            clock_.resume(now());
        KLOGI("engine", "%s", want ? "paused" : "playing");
    }
    // Seek: drop everything in flight and start again at the target.
    if (seek_req_.exchange(false) && source_->can_seek()) {
        double to = seek_to_.load();
        KLOGI("engine", "seek to %.2f s", to);
        flush_frames();
        source_->seek(to);
        tracker_.reset();
        eof_ = false;
        ended_ = false;
        first_present_ = true;
        last_shown_ = -1;
        position_ = to;
    }
}

int Engine::run()
{
    // This thread is the present lane: the one with a deadline every refresh.
    if (sink_->realtime())
        make_thread_realtime(RtRole::Present);
    while (!stop_) {
        apply_settings_if_changed();
        // Keep the CPU out of deep sleep only while a picture is being shown.
        cpu_latency_.hold(source_ && sink_->realtime() ? opt_.cpu_latency_us : -1);
        // A failed input (capture card absent, driver missing) is retried every 2 s.
        const auto now = std::chrono::steady_clock::now();
        const bool given_up = settings_.input.source == "file" && settings_.input.path == failed_file_;
        if (reopen_ || (!source_ && settings_.input.source != "idle" && !given_up && now >= next_open_try_)) {
            next_open_try_ = now + std::chrono::seconds(2);
            restart_source();
            ended_ = false;
            idle_shown_ = false;
            if (source_)
                sink_->set_active(true);
        }
        handle_actions();
        // Calibration: patches from the calibration software replace everything.
        if (settings_.calibration.generator != "off") {
            if (!generator_step())
                break;
            continue;
        }
        if (gen_active_)
            leave_generator();
        if (!source_) {
            // Idle: black screen (a window hides, so Kodi is visible), wait for an
            // input. An alignment pattern, if one is selected, is shown instead.
            if (sink_->realtime()) {
                if (show_pattern_if_due()) {
                    sink_->set_active(true);
                    idle_shown_ = false;
                } else if (!idle_shown_) {
                    show_black();
                    sink_->set_active(false);
                }
            }
            idle_shown_ = idle_shown_ || settings_.geometry.pattern == "off";
            if (!sink_->realtime())
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        apply_transport();
        if (present_one())
            continue;
        if (!sink_->realtime() || (settings_.output.max_frames > 0 &&
                                   counters_.presented >= settings_.output.max_frames))
            break; // file outputs: done
        // On a display the box keeps running: loop the file, or wait for a new input.
        if (settings_.input.loop && settings_.input.source == "file") {
            reopen_ = true;
        } else {
            KLOGI("engine", "end of input; waiting for a new one");
            ended_ = true;
            while (!stop_ && !reopen_ && !seek_req_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                handle_actions();
                apply_settings_if_changed();
                show_pattern_if_due(); // so alignment works with the film stopped
            }
            ended_ = false;
        }
    }
    pl_gpu_finish(ctx_->gpu());
    KLOGI("engine", "done: %lld presented, %lld synthesised, %lld flow late, %lld flow failed, %lld dropped, %lld cuts ignored, %lld uploads late",
          (long long)counters_.presented, (long long)counters_.synthesized,
          (long long)counters_.flow_late, (long long)counters_.flow_failed, (long long)counters_.dropped,
          (long long)counters_.cuts_ignored, (long long)counters_.uploads_late);
    return counters_.render_errors > 0 ? 2 : 0;
}

// ---- debug ----------------------------------------------------------------------

bool Engine::save_tex(const std::string &path, pl_tex tex, int w, int h)
{
    // Copy into a host-readable float texture without any conversion.
    pl_tex rb = ctx_->create_tex(w, h, ctx_->fmt_readback(), false, true, false);
    bool ok = false;
    if (rb) {
        WorkingFrame src{tex, w, h};
        pl_frame a = working_pl_frame(src), b = working_pl_frame({rb, w, h});
        a.color = b.color = pl_color_space{PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ};
        pl_render_params rp = pl_render_default_params;
        rp.dither_params = nullptr;
        rp.deband_params = nullptr;
        std::vector<float> rgba(size_t(w) * h * 4);
        if (pl_render_image(ctx_->renderer(), &a, &b, &rp) && tex_download(ctx_->gpu(), rb, rgba.data())) {
            std::vector<float> rgb(size_t(w) * h * 3);
            for (size_t i = 0; i < size_t(w) * h; i++)
                for (int c = 0; c < 3; c++)
                    rgb[i * 3 + c] = rgba[i * 4 + c];
            ok = write_pfm(path, w, h, rgb);
        }
        pl_tex_destroy(ctx_->gpu(), &rb);
    }
    return ok;
}

// The picture as sent to the output. A display's swapchain images usually
// can't be sampled: copy (blit) into one that can. If even that isn't
// possible, say so rather than leave the request hanging.
void Engine::tap_final(const pl_frame &target)
{
    pl_tex tex = target.planes[0].texture;
    pl_gpu gpu = ctx_->gpu();
    const int w = tex->params.w, h = tex->params.h;
    if (tex->params.sampleable) {
        do_tap("final", tex, w, h);
        return;
    }
    pl_tex copy = nullptr;
    if (tex->params.blit_src) {
        pl_tex_params tp{};
        tp.w = w;
        tp.h = h;
        tp.format = tex->params.format;
        tp.sampleable = true;
        tp.blit_dst = true;
        copy = pl_tex_create(gpu, &tp);
    }
    if (copy) {
        pl_tex_blit_params bp{};
        bp.src = tex;
        bp.dst = copy;
        pl_tex_blit(gpu, &bp);
        do_tap("final", copy, w, h);
        pl_tex_destroy(gpu, &copy);
        return;
    }
    KLOGW("debug", "tap final: the %s output's picture can't be read back here; tap synth or working instead",
          sink_->name());
    tap_pending_ = false;
}

void Engine::do_tap(const std::string &stage, pl_tex tex, int w, int h)
{
    bool ok = save_tex(tap_path_, tex, w, h);
    KLOGI("debug", "tap %s (%dx%d) -> %s: %s", stage.c_str(), w, h, tap_path_.c_str(), ok ? "ok" : "failed");
    tap_pending_ = false;
}

void Engine::trace_frame(const CadenceStep &st, const ToneDecision &d, bool synth, bool flow_used,
                         float strength, const PairMotion *motion, const char *fallback,
                         bool cut_ignored)
{
    json j = {{"out", counters_.presented},
              {"time", now()},
              {"a", st.a},
              {"b", st.b},
              {"t", st.t},
              {"synth", synth},
              {"flow", flow_used},
              {"peak", d.frame_peak_nits},
              {"target", d.target_peak_nits},
              {"cut", d.scene_cut},
              {"shot_return", d.shot_return},
              {"scene_floor", d.scene_floor_nits},
              {"scene_target", d.scene_target_nits},
              {"average", d.frame_average_nits},
              {"strength", strength},
              {"ms", {{"synth", times_.synth}, {"wait", times_.wait}, {"render", times_.render}, {"present", times_.present},
                      {"frame", times_.frame}, {"flow", times_.flow}}}};
    if (motion) {
        // Share of the motion estimate that failed its check; motion speed in
        // picture widths per second (90th percentile).
        j["inconsistent"] = motion->inconsistent;
        j["speed"] = motion->widths_per_frame * snap_frame_rate(src_info_.fps > 0 ? src_info_.fps : 24.0);
        // How well the pair matches once its motion is applied (null: can't tell).
        if (std::isfinite(motion->match))
            j["match"] = motion->match;
        else
            j["match"] = nullptr;
    }
    if (cut_ignored)
        j["cut_ignored"] = true; // a brightness cut that was only light: interpolated
    if (fallback)
        j["fallback"] = fallback;
    const std::string line = j.dump();
    std::lock_guard<std::mutex> lk(status_m_);
    if (!trace_)
        return;
    std::fprintf(trace_, "%s\n", line.c_str());
    trace_bytes_ += (long long)line.size() + 1;
    if (trace_max_ > 0 && trace_bytes_ >= trace_max_) {
        std::fclose(trace_);
        trace_ = nullptr;
        KLOGW("debug", "trace %s stopped at its size limit (%lld MB)", trace_path_.c_str(), trace_max_ >> 20);
    }
}

// GPU milliseconds per stage, and what they add up to per display refresh
// (source-frame stages spread over the refreshes each source frame covers),
// against the refresh's budget. Caller holds status_m_.
json Engine::gpu_timings() const
{
    json j;
    for (int i = 0; i < int(GpuStage::Count); i++)
        j[gpu_stage_name(GpuStage(i))] = times_.gpu[i];
    const double src_fps = src_info_.fps > 0 ? src_info_.fps : 24.0;
    const double share = out_hz_ > 0 ? std::min(1.0, src_fps / out_hz_) : 1.0;
    const double per_refresh = times_.gpu[int(GpuStage::Synth)] + times_.gpu[int(GpuStage::Render)] +
                               times_.gpu[int(GpuStage::Warp)] +
                               share * (times_.gpu[int(GpuStage::Upload)] + times_.gpu[int(GpuStage::Measure)]);
    j["per_refresh"] = per_refresh;
    j["budget"] = out_hz_ > 0 ? 1000.0 / out_hz_ : 0.0;
    return j;
}

json Engine::status_json()
{
    std::lock_guard<std::mutex> lk(status_m_);
    const auto m = sink_ ? sink_->mode() : DisplayMode{};
    auto cs = clock_.status();
    json hist = json::array();
    for (auto v : last_stats_.coarse_hist(128)) // the UI draws 128 bins
        hist.push_back(v);
    return {
        {"source", {{"description", src_info_.description}, {"width", src_info_.width},
                    {"height", src_info_.height}, {"fps", src_info_.fps}, {"hdr", src_info_.hdr},
                    {"audio", src_info_.has_audio}, {"live", src_info_.live},
                    // HDR10 static metadata as the stream gives it (0: not given).
                    {"mastering_nits", src_info_.hdr ? src_meta_.max_luma : 0.0f},
                    {"max_cll", src_info_.hdr ? src_meta_.max_cll : 0.0f},
                    {"max_fall", src_info_.hdr ? src_meta_.max_fall : 0.0f},
                    // Capture only: "locked" or "none" (after input.signal_grace_s without frames).
                    {"signal", source_ && is_capture_source(open_input_.source)
                                   ? (signal_lost_ ? "none" : "locked") : ""}}},
        {"output", {{"sink", sink_ ? sink_->name() : ""}, {"width", m.width}, {"height", m.height},
                    {"refresh", m.refresh}, {"gpu", ctx_ ? ctx_->device_name() : ""}}},
        {"clock", {{"mode", clock_name(cs.mode)}, {"drift_ppm", cs.drift_ppm}, {"latency", cs.latency}}},
        {"counters", {{"ingested", counters_.ingested}, {"presented", counters_.presented},
                      {"synthesized", counters_.synthesized}, {"flow_late", counters_.flow_late},
                      {"flow_failed", counters_.flow_failed}, {"cuts_ignored", counters_.cuts_ignored}, {"uploads_late", counters_.uploads_late}, {"dropped", counters_.dropped}, {"late_refreshes", counters_.late_refreshes}, {"scene_cuts", counters_.scene_cuts},
                      {"render_errors", counters_.render_errors}, {"flow_skipped", flow_skipped_.load()}}},
        {"tone", {{"frame_peak_nits", last_tone_.frame_peak_nits},
                  {"target_peak_nits", last_tone_.target_peak_nits},
                  {"avg_pq", last_tone_.avg_pq}, {"scene_cut", last_tone_.scene_cut},
                  {"shot_return", last_tone_.shot_return}, {"scene_floor_nits", last_tone_.scene_floor_nits},
                  {"scene_target_nits", last_tone_.scene_target_nits},
                  {"frame_average_nits", last_tone_.frame_average_nits}}},
        {"aspect", {{"top", last_area_.top}, {"bottom", last_area_.bottom}, {"left", last_area_.left},
                    {"right", last_area_.right},
                    {"ratio", last_area_.aspect(src_info_.height ? float(src_info_.width) / src_info_.height : 1.78f)},
                    {"subtitles", last_area_.has_subtitles}}},
        {"cadence", {{"a", last_step_.a}, {"b", last_step_.b}, {"t", last_step_.t}}},
        {"timings_ms", {{"ingest", times_.ingest}, {"analysis", times_.analysis}, {"flow", times_.flow},
                        {"synth", times_.synth}, {"wait", times_.wait}, {"render", times_.render}, {"present", times_.present},
                        {"upload", times_.upload}, {"frame", times_.frame}, {"gpu", gpu_timings()},
                        {"render_parts", {{"lut", times_.render_lut}, {"shader", times_.render_shader},
                                          {"post", times_.render_post}}}}},
        {"bypass", {{"tonemap", bypass_.tonemap}, {"interp", bypass_.interp}, {"warp", bypass_.warp},
                    {"lut", bypass_.lut}}},
        {"frozen", frozen_.load()},
        {"game_mode", game_active_},
        {"calibration", [&] {
             Patch p = generator_.patch();
             json j = {{"generator", settings_.calibration.generator}, {"connected", generator_.connected()},
                       {"patches", generator_.received()}, {"error", generator_.last_error()}};
             if (p.valid)
                 j["patch"] = {{"rgb", {p.fg_code[0], p.fg_code[1], p.fg_code[2]}}, {"bits", p.bits},
                               {"window", {p.rect[0], p.rect[1], p.rect[2], p.rect[3]}}};
             return j;
         }()},
        {"menu_open", menu_.open()},
        {"projector", {{"memory", projector_.last_sent()}, {"picture_mode", projector_.last_mode()},
                       {"error", projector_.last_error()}}},
        {"tracks", tracks_json_},
        {"playback", {{"state", !source_                       ? "idle"
                                : open_input_.source == "kodi" ? "menu"
                                : ended_                       ? "ended"
                                : paused_                      ? "paused"
                                                               : "playing"},
                      {"position", position_.load()},
                      {"duration", source_ ? source_->duration() : 0.0},
                      {"can_seek", source_ && source_->can_seek()},
                      {"path", source_ && open_input_.source == "file" ? open_input_.path : std::string()}}},
        {"histogram", hist},
    };
}

// Data for the UI's graphs: tone curve, waveform and a small preview picture.
static std::string base64(const std::vector<uint8_t> &d)
{
    static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((d.size() + 2) / 3 * 4);
    for (size_t i = 0; i < d.size(); i += 3) {
        uint32_t v = uint32_t(d[i]) << 16 | (i + 1 < d.size() ? uint32_t(d[i + 1]) << 8 : 0) |
                     (i + 2 < d.size() ? d[i + 2] : 0);
        o += T[v >> 18 & 63];
        o += T[v >> 12 & 63];
        o += i + 1 < d.size() ? T[v >> 6 & 63] : '=';
        o += i + 2 < d.size() ? T[v & 63] : '=';
    }
    return o;
}

json Engine::scopes_json(int pw, const WaveformParams &wfp, int analysis_w, int preview_every_ms)
{
    AnalysisImage img, pv;
    ToneDecision tone;
    Settings s;
    if (pw > 0) {
        preview_w_ = pw;
        preview_every_ms_ = preview_every_ms;
        preview_asked_ms_ = steady_ms();
    }
    {
        std::lock_guard<std::mutex> lk(status_m_);
        img = last_img_;
        pv = last_preview_;
        tone = last_tone_;
    }
    {
        std::lock_guard<std::mutex> lk(settings_m_);
        s = settings_;
    }
    json out = {{"ok", true}};

    // Tone curve: 64 log-spaced points from 0.01 nits to 10000 nits.
    std::vector<float> xs;
    for (int i = 0; i < 64; i++)
        xs.push_back(0.01f * std::pow(1e6f, i / 63.0f));
    float target = tone.target_peak_nits > 0 ? tone.target_peak_nits : 1000.0f;
    auto ys = Pipeline::sample_curve(s, target, tone.scene_target_nits, xs);
    out["curve"] = {{"in_nits", xs}, {"out_nits", ys}, {"target_peak_nits", target},
                    {"scene_target_nits", tone.scene_target_nits},
                    {"display_peak_nits", s.display.peak_nits}};

    if (img.width <= 0)
        return out;

    // Waveform scope (analysis/waveform.hpp), sent as base64 bytes.
    {
        WaveformParams wp = wfp;
        wp.display_peak_nits = s.display.peak_nits;
        if (wp.scale == "display") {
            // The same curve the tone-curve graph shows, sampled once.
            std::vector<float> xs(256);
            for (int i = 0; i < 256; i++)
                xs[i] = nits_from_pq(i / 255.0f);
            auto ys = Pipeline::sample_curve(s, target, tone.scene_target_nits, xs);
            wp.tone = [ys](float n) {
                float f = pq_from_nits(n) * 255.0f;
                int i = std::clamp(int(f), 0, 254);
                return ys[i] + (ys[i + 1] - ys[i]) * (f - i);
            };
        }
        Waveform w = compute_waveform(img, wp);
        json traces = json::array();
        for (auto &t : w.traces)
            traces.push_back(base64(t));
        out["waveform"] = {{"columns", w.columns}, {"levels", w.levels}, {"mode", w.mode}, {"scale", w.scale},
                           {"top_nits", w.top_nits}, {"traces", traces}, {"clipped", w.clipped},
                           {"black", w.black}, {"pixels_per_column", img.height * img.width / w.columns}};
        if (!w.colour.empty())
            out["waveform"]["colour"] = base64(w.colour);
    }

    // Preview: the picture through the current tone curve, shown as sRGB in
    // the browser (display nits / display peak). Drawn from its own larger
    // copy when there is one, else from the measurement copy.
    const AnalysisImage &src = pv.width > 0 ? pv : img;
    const int ph = std::max(2, pw * src.height / src.width);
    std::vector<uint8_t> rgb(size_t(pw) * ph * 3);
    {
        // The curve maps each pixel's brightest channel (as the tone mapper
        // measures it); the other channels are scaled with it, so hue and
        // saturation are kept. Both tables are over PQ codes (1024 points).
        constexpr int N = 1024;
        std::vector<float> xs(N);
        for (int i = 0; i < N; i++)
            xs[i] = nits_from_pq(i / float(N - 1));
        auto ys = Pipeline::sample_curve(s, target, tone.scene_target_nits, xs);
        const float peak = std::max(s.display.peak_nits, 1.0f);
        auto lerp = [&](const std::vector<float> &t, float pq) {
            float f = std::clamp(pq, 0.0f, 1.0f) * (N - 1);
            int i = std::min(int(f), N - 2);
            return t[i] + (t[i + 1] - t[i]) * (f - i);
        };
        // sRGB encoding table over linear 0..1.
        std::vector<uint8_t> enc(4096);
        for (int i = 0; i < 4096; i++) {
            float l = i / 4095.0f;
            float v = l <= 0.0031308f ? 12.92f * l : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
            enc[i] = uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        }
        for (int y = 0; y < ph; y++)
            for (int x = 0; x < pw; x++) {
                // Bilinear sample (the copy is usually the same size or a bit larger).
                float fx = std::clamp((x + 0.5f) * src.width / pw - 0.5f, 0.0f, float(src.width - 1));
                float fy = std::clamp((y + 0.5f) * src.height / ph - 0.5f, 0.0f, float(src.height - 1));
                int x0 = int(fx), y0 = int(fy);
                int x1 = std::min(x0 + 1, src.width - 1), y1 = std::min(y0 + 1, src.height - 1);
                float ax = fx - x0, ay = fy - y0;
                const float *a = src.px(x0, y0), *b = src.px(x1, y0), *c = src.px(x0, y1), *d = src.px(x1, y1);
                float pq[3], lin[3];
                for (int k = 0; k < 3; k++)
                    pq[k] = (a[k] * (1 - ax) + b[k] * ax) * (1 - ay) + (c[k] * (1 - ax) + d[k] * ax) * ay;
                const float mpq = std::max({pq[0], pq[1], pq[2]});
                const float mn = lerp(xs, mpq);
                const float scale = mn > 1e-6f ? lerp(ys, mpq) / (mn * peak) : 0.0f;
                for (int k = 0; k < 3; k++)
                    lin[k] = lerp(xs, pq[k]) * scale;
                // BT.2020 -> BT.709 primaries.
                float r = 1.6605f * lin[0] - 0.5876f * lin[1] - 0.0728f * lin[2];
                float g = -0.1246f * lin[0] + 1.1329f * lin[1] - 0.0083f * lin[2];
                float bl = -0.0182f * lin[0] - 0.1006f * lin[1] + 1.1187f * lin[2];
                float v[3] = {r, g, bl};
                for (int k = 0; k < 3; k++)
                    rgb[(size_t(y) * pw + x) * 3 + k] = enc[std::clamp(int(v[k] * 4095.0f + 0.5f), 0, 4095)];
            }
    }
    out["preview"] = {{"width", pw}, {"height", ph}, {"rgb_b64", base64(rgb)}, {"source_width", src.width}};
    // Optionally the measured source picture itself (PQ, BT.2020, 8 bits per
    // channel), for tools that draw their own scopes (and the web demo).
    if (analysis_w > 0) {
        const int aw = std::min(analysis_w, img.width), ah = std::max(2, aw * img.height / img.width);
        std::vector<uint8_t> a(size_t(aw) * ah * 3);
        for (int y = 0; y < ah; y++)
            for (int x = 0; x < aw; x++) {
                const float *p = img.px(x * img.width / aw, y * img.height / ah);
                for (int c = 0; c < 3; c++)
                    a[(size_t(y) * aw + x) * 3 + c] = uint8_t(std::lround(std::clamp(p[c], 0.0f, 1.0f) * 255.0f));
            }
        out["analysis"] = {{"width", aw}, {"height", ah}, {"pq_rgb", base64(a)}};
    }
    return out;
}

json Engine::handle(const json &req)
{
    const std::string cmd = req.value("cmd", "");
    // A tool acting for someone else (kestrel-debug) says so in "via"; it goes
    // to the log under "remote", which the web UI lists on its Security page.
    if (req.contains("via") && req["via"].is_string()) {
        std::string via = req["via"].get<std::string>().substr(0, 300);
        for (char &c : via)
            if (static_cast<unsigned char>(c) < 0x20)
                c = ' ';
        KLOGI("remote", "%s", via.c_str());
    }
    if (cmd == "log") {
        // Recent log lines for the web UI: those after `after` (a seq), newest last.
        const uint64_t after = req.value("after", uint64_t(0));
        const size_t max = std::min<size_t>(req.value("max", size_t(500)), 2000);
        json lines = json::array();
        for (const auto &e : recent_log(after, max))
            lines.push_back({{"seq", e.seq}, {"time", e.time}, {"level", log_level_name(e.level)},
                             {"module", e.module}, {"message", e.message}});
        return {{"ok", true}, {"lines", lines}, {"last", last_log_seq()},
                {"level", log_level_name(log_level())}};
    }
    if (cmd == "status") {
        json st = status_json();
        std::lock_guard<std::mutex> lk(settings_m_);
        st["unsaved"] = unsaved_locked();
        return {{"ok", true}, {"status", st}};
    }
    if (cmd == "inputs") {
        // Capture inputs on this box with the user's names; the one in use is
        // marked (its signal comes from the engine, not from probing the device).
        Settings cur;
        std::string active_id;
        {
            std::lock_guard<std::mutex> lk(settings_m_);
            cur = settings_;
        }
        if (cur.input.source == "decklink")
            active_id = "decklink:" + std::to_string(cur.input.decklink_device);
        else if (cur.input.source == "v4l2")
            active_id = "v4l2:" + cur.input.v4l2_device;
        std::vector<CapturePort> ports;
#ifdef KESTREL_WITH_DECKLINK
        for (auto &p : list_decklink_ports())
            ports.push_back(p);
#endif
#ifdef KESTREL_WITH_V4L2
        for (auto &p : list_v4l2_ports())
            ports.push_back(p);
#endif
        json list = json::array();
        for (auto &p : ports) {
            const bool active = p.id == active_id;
            auto nm = cur.input.port_names.find(p.id);
            int signal = p.signal;
            std::string format = p.format;
            if (active) {
                std::lock_guard<std::mutex> lk(status_m_);
                if (source_) {
                    signal = signal_lost_ ? 0 : 1;
                    if (signal) {
                        char f[96];
                        std::snprintf(f, sizeof f, "%dx%d %.3f %s", src_info_.width, src_info_.height, src_info_.fps,
                                      src_info_.hdr ? "HDR" : "SDR");
                        format = f;
                    }
                }
            }
            list.push_back({{"id", p.id}, {"kind", p.kind}, {"device", p.kind == "decklink" ? json(std::stoi(p.device)) : json(p.device)},
                            {"hw_name", p.hw_name}, {"name", nm != cur.input.port_names.end() ? nm->second : ""},
                            {"signal", signal == 1 ? "locked" : signal == 0 ? "none" : "unknown"},
                            {"format", format}, {"active", active}});
        }
        json built = json::array();
#ifdef KESTREL_WITH_DECKLINK
        built.push_back("decklink");
#endif
#ifdef KESTREL_WITH_V4L2
        built.push_back("v4l2");
#endif
        return {{"ok", true}, {"inputs", {{"ports", list}, {"kinds", built}}}};
    }
    if (cmd == "get_settings") {
        std::lock_guard<std::mutex> lk(settings_m_);
        return {{"ok", true}, {"settings", pending_}, {"unsaved", unsaved_locked()}};
    }
    if (cmd == "get_saved") {
        std::lock_guard<std::mutex> lk(settings_m_);
        return {{"ok", true}, {"settings", saved_}};
    }
    if (cmd == "revert") {
        // Back to the saved settings. Live-only choices (an alignment or
        // calibration pattern on screen, the film's tracks) stay as they are.
        std::lock_guard<std::mutex> lk(settings_m_);
        Settings back = saved_;
        back.geometry.pattern = pending_.geometry.pattern;
        back.geometry.pattern_focus = pending_.geometry.pattern_focus;
        back.calibration.generator = pending_.calibration.generator;
        back.audio.track = pending_.audio.track;
        back.subtitles.track = pending_.subtitles.track;
        pending_ = back;
        pending_.sanitize();
        settings_version_++;
        return {{"ok", true}, {"settings", pending_}, {"unsaved", unsaved_locked()}};
    }
    if (cmd == "scopes") {
        WaveformParams wp;
        wp.mode = req.value("waveform", std::string("max"));
        wp.scale = req.value("scale", std::string("source"));
        wp.colour = req.value("colour", false);
        wp.columns = std::clamp(req.value("columns", 192), 32, 384);
        wp.levels = std::clamp(req.value("levels", 128), 32, 256);
        return scopes_json(std::clamp(req.value("preview_width", 320), 64, 1280), wp,
                           std::clamp(req.value("analysis_width", 0), 0, 384),
                           std::clamp(req.value("preview_every_ms", 200), 0, 2000));
    }
    if (cmd == "schema")
        return {{"ok", true}, {"schema", settings_schema()}};
    if (cmd == "set_settings") {
        if (!req.contains("patch") || !req["patch"].is_object())
            return {{"ok", false}, {"error", "missing patch object"}};
        std::lock_guard<std::mutex> lk(settings_m_);
        pending_ = merge_settings(pending_, req["patch"]);
        settings_version_++;
        return {{"ok", true}, {"settings", pending_}};
    }
    if (cmd == "home") {
        // Back to the home input (input.home; auto = Kodi's menus when Kodi
        // is connected): what kestrel-play does when its film ends.
        std::lock_guard<std::mutex> lk(settings_m_);
        pending_.input.source = home_source();
        settings_version_++;
        return {{"ok", true}, {"source", pending_.input.source}};
    }
    if (cmd == "save") {
        std::string err;
        std::lock_guard<std::mutex> lk(settings_m_);
        if (opt_.config_path.empty() || !save_settings(opt_.config_path, pending_, &err))
            return {{"ok", false}, {"error", err.empty() ? "no config path" : err}};
        saved_ = persistable(pending_);
        return {{"ok", true}};
    }
    if (cmd == "timings") {
        auto s = status_json();
        return {{"ok", true}, {"timings_ms", s["timings_ms"]}, {"counters", s["counters"]}};
    }
    if (cmd == "key" && req.contains("code")) {
        // A raw key (Linux input key code), as if pressed on the remote or a
        // keyboard: state press, release or tap (press + release). Routed like
        // the remote: to Kodi while its menus are shown.
        const int code = req.value("code", 0);
        const std::string st = req.value("state", std::string("tap"));
        if (code <= 0 || code >= 0x300 || (st != "press" && st != "release" && st != "tap"))
            return {{"ok", false}, {"error", "code 1-767, state press | release | tap"}};
        std::lock_guard<std::mutex> lk(keys_m_);
        if (st != "release")
            injected_codes_.push_back({code, 1});
        if (st != "press")
            injected_codes_.push_back({code, 0});
        return {{"ok", true}};
    }
    if (cmd == "key") {
        // Remote keys from outside (web page, CEC bridge, home automation):
        // menu, info, up, down, left, right, ok, back.
        static const std::vector<std::string> ok = {"menu", "info", "up", "down", "left", "right", "ok", "back"};
        std::string k = req.value("name", "");
        if (std::find(ok.begin(), ok.end(), k) == ok.end())
            return {{"ok", false}, {"error", "unknown key"}};
        std::lock_guard<std::mutex> lk(keys_m_);
        injected_keys_.push_back(k);
        return {{"ok", true}};
    }
    if (cmd == "projector") {
        // Recall a lens memory now (setting up / testing), or just report.
        int mem = req.value("memory", 0);
        if (mem > 0)
            projector_.recall(mem);
        std::string pm = req.value("picture_mode", std::string());
        if (!pm.empty()) {
            std::string type;
            {
                std::lock_guard<std::mutex> lk(settings_m_);
                type = pending_.projector.type;
            }
            for (char &c : pm)
                c = char(std::toupper(uint8_t(c)));
            if (!picture_mode_valid(type, pm))
                return {{"ok", false}, {"error", type == "sony" ? "Sony presets are numbers" : "JVC modes are two hex characters"}};
            projector_.picture_mode(pm);
        }
        return {{"ok", true}, {"memory", projector_.last_sent()}, {"picture_mode", projector_.last_mode()},
                {"error", projector_.last_error()}};
    }
    if (cmd == "bypass") {
        {
            std::lock_guard<std::mutex> lk(status_m_);
            bypass_.tonemap = req.value("tonemap", bypass_.tonemap);
            bypass_.interp = req.value("interp", bypass_.interp);
            bypass_.warp = req.value("warp", bypass_.warp);
            bypass_.lut = req.value("lut", bypass_.lut);
        }
        settings_version_++;
        return {{"ok", true}};
    }
    if (cmd == "trace") {
        // One line per output frame (~40 MB an hour at 120 Hz): it stops by
        // itself at max_mb (default 256, at most 4096) so it cannot fill the disk.
        std::string path = req.value("path", "");
        const double max_mb = std::clamp(req.value("max_mb", 256.0), 0.01, 4096.0);
        std::lock_guard<std::mutex> lk(status_m_);
        if (trace_) {
            std::fclose(trace_);
            trace_ = nullptr;
        }
        if (!path.empty()) {
            trace_ = std::fopen(path.c_str(), "w");
            if (!trace_)
                return {{"ok", false}, {"error", "cannot write " + path}};
            trace_path_ = path;
            trace_bytes_ = 0;
            trace_max_ = (long long)(max_mb * 1024 * 1024);
            KLOGI("debug", "trace to %s (stops at %.0f MB)", path.c_str(), max_mb);
        }
        return {{"ok", true}, {"tracing", trace_ != nullptr}};
    }
    if (cmd == "tap") {
        std::string stage = req.value("stage", "final");
        if (stage != "working" && stage != "synth" && stage != "flow" && stage != "final" && stage != "synthset")
            return {{"ok", false}, {"error", "stage must be working, synth, synthset, flow or final"}};
        tap_stage_ = stage;
        tap_path_ = req.value("path", "/tmp/kestrel-" + stage + ".pfm");
        tap_pending_ = true;
        return {{"ok", true}, {"path", tap_path_}};
    }
    if (cmd == "freeze") {
        frozen_ = req.value("on", true);
        source_->set_paused(frozen_);
        return {{"ok", true}, {"frozen", frozen_.load()}};
    }
    if (cmd == "step") {
        step_requests_ += std::max(1, req.value("n", 1));
        return {{"ok", true}};
    }
    if (cmd == "pause") {
        pause_req_ = req.value("on", !pause_req_.load());
        return {{"ok", true}, {"paused", pause_req_.load()}};
    }
    if (cmd == "seek") {
        double to = req.contains("to") ? req["to"].get<double>() : position_.load() + req.value("by", 0.0);
        seek_to_ = std::max(0.0, to);
        seek_req_ = true;
        return {{"ok", true}, {"to", seek_to_.load()}};
    }
    if (cmd == "stop") {
        stop_ = true;
        return {{"ok", true}};
    }
    return {{"ok", false}, {"error", "unknown command '" + cmd + "'"}};
}

} // namespace kestrel
