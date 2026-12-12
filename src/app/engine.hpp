// SPDX-License-Identifier: GPL-3.0-or-later
// The engine: ties sources, analysis, interpolation, rendering and output together.
//
// Lanes (see docs/architecture.md):
//   ingest   per source frame: decode/capture -> working format -> measurements
//   analysis per frame pair, on a worker thread: motion estimation (+ future ML)
//   present  per output refresh: cadence -> synthesis -> render -> warp -> present
//
// Algorithms only exchange data through FrameRecords. The present lane never
// waits in real-time mode: anything not ready falls back and is counted.
#pragma once

#include "analysis/bars.hpp"
#include "analysis/peak_tracker.hpp"
#include "analysis/waveform.hpp"
#include "control/pattern_gen.hpp"
#include "control/projector.hpp"
#include "osd/menu.hpp"
#include "osd/osd_render.hpp"
#include "core/cpu_work.hpp"
#include "core/realtime.hpp"
#include "core/settings.hpp"
#include "geometry/placement.hpp"
#include "gpu/analyzer.hpp"
#include "gpu/gpu_context.hpp"
#include "gpu/pipeline.hpp"
#include "gpu/synth.hpp"
#include "interp/cadence.hpp"
#include "interp/clock_sync.hpp"
#include "interp/flow.hpp"
#include "io/remote_input.hpp"
#include "io/sink.hpp"
#include "io/source.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace kestrel {

struct EngineOptions {
    std::string config_path;
    bool allow_software_gpu = true;
    std::string gpu_name;
    // Offline captures: tap `stage` to `path` once `frames` frames have been shown.
    std::string tap_stage, tap_path;
    int64_t tap_after = 0;
    // CPU wake-up latency limit (microseconds) held while showing a picture on
    // a display; -1: no limit. See core/realtime.hpp.
    int cpu_latency_us = 50;
};

// Everything known about one source frame, filled in by the lanes over time.
struct FrameRecord {
    int64_t index = 0;
    double pts = 0;
    bool hdr = false;
    WorkingFrame working;                 // ingest
    // Small copies on their way back from the GPU (ingest starts them,
    // analyse_pending() collects them in order).
    Readback rb_measure, rb_flow, rb_preview;
    bool analysed = false;                // stats, area and flow job done
    double ingest_ms = 0;                 // CPU time of the ingest step
    FrameStats stats;                     // analysis
    ActiveArea area;                      // analysis (bar detector, with hysteresis)
    std::optional<ToneDecision> tone;     // look-ahead tracker (arrives later)
    std::shared_ptr<FlowImage> flow_img;  // ingest, for the pair with the next frame
    bool flow_requested = false;          // pair (this, next) sent to the worker
    std::shared_ptr<FlowField> flow;      // analysis lane: motion to the next frame
    GpuFlow gpu_flow;                     // uploaded on first use
};

// Debug switches (control: {"cmd":"bypass", ...}).
struct Bypass {
    bool tonemap = false, interp = false, warp = false, lut = false;
};

struct StageTimes {
    // CPU wall time of each step on its thread (the GPU work it queues is not in it).
    // wait: the screen handing over a buffer (pacing, not work).
    double ingest = 0, analysis = 0, flow = 0, synth = 0, wait = 0, render = 0, present = 0, frame = 0;
    // Putting motion on the GPU (ahead, after presenting, or on the spot when
    // it wasn't ready ahead), per refresh.
    double upload = 0;
    // Parts of `render`: libplacebo building LUTs and shaders (compile,
    // pipeline, re-specialise) on this thread, and the warp/overlay pass. The
    // rest is the main render call itself (recording, submitting, any wait
    // inside the driver).
    double render_lut = 0, render_shader = 0, render_post = 0;
    // GPU time per stage: upload and measure per source frame, the rest per
    // output frame.
    double gpu[int(GpuStage::Count)] = {};
};

class Engine {
public:
    explicit Engine(const Settings &s, EngineOptions o);
    ~Engine();

    bool init();
    int run();          // until stop() or end of input
    void stop() { stop_ = true; }

    // Control interface (thread-safe).
    nlohmann::json handle(const nlohmann::json &req);

private:
    // lanes
    bool ingest_one(bool block);
    // Finish the measurements of ingested frames, oldest first: stop at the
    // first whose GPU copies have not arrived, unless `wait`. true: any done.
    nlohmann::json gpu_timings() const;
    bool analyse_pending(bool wait);
    void analyse(FrameRecord &rec);
    void flow_worker();
    bool present_one();

    // helpers
    void apply_settings_if_changed();
    // Output rate for the open source from the display's modes; again when
    // Motion is turned on or off, or Output rate / Refresh change.
    void pick_output_rate(bool interp_on);
    DisplayMode choose_mode(bool interp_on) const;
    int tracker_memory_frames() const; // tonemap.scene_memory_s in frames of the source
    float tracker_target_speed() const; // tonemap.target_speed in stops per source frame
    double now() const;
    FrameRecord *find(int64_t idx);
    void drop_before(int64_t idx);
    void recycle(WorkingFrame &w);
    WorkingFrame take_working();
    bool open_source();
    nlohmann::json status_json();
    nlohmann::json scopes_json(int preview_w, const WaveformParams &wf, int analysis_w = 0, int preview_every_ms = 200);
    // How far each pair's motion can be trusted, and how fast it is (picture
    // widths per source frame): decides flow failure and adaptive smoothness.
    struct PairMotion {
        float inconsistent = 0, widths_per_frame = 0;
        // motion_match() of the pair: NaN when it can't tell.
        float match = std::numeric_limits<float>::quiet_NaN();
    };
    // A brightness cut (tone tracker) at the start of pair `a`'s second frame
    // that interpolation should honour: not when the pair still matches once
    // its motion is applied (interp.cut_match). Caller holds flow_m_ when
    // passing `motion` from flow_stats_.
    bool honours_cut(const PairMotion *motion) const;
    // Uploads motion textures for the pairs from `from` a few ahead (present
    // lane, after presenting), at the rate the source needs them plus a
    // margin: one or two a refresh. Returns the time it took (ms).
    double upload_ahead(int64_t from, bool wanted);
    double upload_credit_ = 0; // textures upload_ahead may still send (present lane)
    // Smoothness for the pair starting at frame `a` (motion-adaptive mode).
    float adaptive_strength(int64_t a, double fps);
    void trace_frame(const CadenceStep &st, const ToneDecision &d, bool synth, bool flow_used,
                     float strength, const PairMotion *motion,
                     const char *fallback, bool cut_ignored);
    void do_tap(const std::string &stage, pl_tex tex, int w, int h);

    Settings settings_;            // applied (render thread)
    Settings pending_;             // latest from control
    Settings saved_;               // as in the config file (under settings_m_)
    bool unsaved_locked() const;   // pending_ differs from saved_ (hold settings_m_)
    std::atomic<uint64_t> settings_version_{1};
    // When debug logging was turned on (for log_debug_hours); zero when it is off.
    std::chrono::steady_clock::time_point debug_since_{};
    uint64_t applied_version_ = 0;
    std::mutex settings_m_;
    EngineOptions opt_;

    std::unique_ptr<GpuContext> ctx_;
    std::unique_ptr<Pipeline> pipeline_;
    std::unique_ptr<Analyzer> analyzer_;
    std::unique_ptr<Synthesizer> synth_;
    std::unique_ptr<OutputSink> sink_;
    std::unique_ptr<VideoSource> source_;
    CpuLatencyHold cpu_latency_;   // held while a source plays on a display
    SourceInfo src_info_;

    PeakTracker tracker_;
    BarDetector bars_;
    ClockSync clock_;
    double out_hz_ = 60;
    double phase_off_ = 0; // phase lock: seconds added to the clock for the cadence
    // What the output rate was last picked for: refresh_hz, interp on, target_hz.
    float rate_for_refresh_ = -1, rate_for_target_ = -1;
    double rate_for_fps_ = -1;
    int rate_for_interp_ = -1;
    int rate_for_upscale_ = -1, rate_for_w_ = -1, rate_for_h_ = -1;

    std::deque<std::unique_ptr<FrameRecord>> recs_;
    std::vector<WorkingFrame> pool_;
    bool eof_ = false;
    int64_t last_shown_ = -1;
    // Real time: the first frame of the pair now on screen. The motion worker
    // skips queued pairs before it: their moment has passed, and working on
    // them would only make every later pair late too. -1: offline, skip nothing.
    std::atomic<int64_t> flow_needed_from_{-1};
    WorkingFrame synth_out_;

    // analysis lane
    struct FlowJob {
        int64_t index;
        std::shared_ptr<FlowImage> a, b;
    };
    std::thread flow_thread_;
    std::mutex flow_m_;
    std::condition_variable flow_cv_;
    std::deque<FlowJob> flow_jobs_;
    int flow_pending_ = 0; // jobs queued or running (under flow_m_)
    std::map<int64_t, std::shared_ptr<FlowField>> flow_done_;
    std::map<int64_t, PairMotion> flow_stats_;
    // Motion the present lane is done with, handed back to the flow worker
    // (under flow_m_). A FlowField is ~18 MB at 960 and comes from the flow
    // thread's malloc arena: dropping the last one on the present thread made
    // glibc unmap a whole 64 MB arena heap there, 1-4 ms in the middle of a
    // refresh, about once a second. The worker frees them or reuses them.
    std::vector<std::shared_ptr<FlowField>> flow_retired_;
    void retire_flow(std::shared_ptr<FlowField> &f); // caller holds flow_m_
    // A few fields kept for the next pairs, their buffers already mapped
    // (flow worker only).
    std::vector<std::shared_ptr<FlowField>> flow_spare_;
    // Motion copies (~6 MB at 960) the flow worker is done with, for analyse()
    // to fill again instead of allocating one per frame (under flow_m_).
    std::vector<std::shared_ptr<FlowImage>> flow_img_spare_;
    // Owned by the flow worker alone: created, used and destroyed on its thread,
    // so a backend change can never free it in the middle of estimate().
    std::unique_ptr<FlowEstimator> flow_est_;
    int flow_est_w_ = 0, flow_est_h_ = 0; // pair size it was built for
    bool flow_rebuild_ = false;           // backend or model changed (under flow_m_)
    std::string flow_backend_;
    std::atomic<double> flow_ms_{0};
    std::atomic<int64_t> flow_skipped_{0}; // pairs dropped because the picture had passed them

    // placement cache
    Placement placement_;
    ActiveArea placed_area_;
    uint64_t placed_version_ = 0;
    bool placed_ = false;

    // debug / status
    std::mutex status_m_;
    Bypass bypass_;
    StageTimes times_;
    struct Counters {
        int64_t ingested = 0, presented = 0, synthesized = 0, flow_late = 0, flow_failed = 0, cuts_ignored = 0, uploads_late = 0,
                dropped = 0, scene_cuts = 0, render_errors = 0;
        int64_t late_refreshes = 0; // the display queue ran dry (RefreshClock::late)
    } counters_;
    ToneDecision last_tone_;
    pl_hdr_metadata src_meta_{}; // the source's own HDR10 metadata, last seen (under status_m_)
    ActiveArea last_area_;
    FrameStats last_stats_;
    AnalysisImage last_img_;
    // The web UI's picture: rendered by the ingest lane only while someone
    // asks for it (scopes), at most 5 times a second.
    AnalysisImage last_preview_;            // under status_m_
    std::atomic<int> preview_w_{0};
    std::atomic<int64_t> preview_asked_ms_{0};
    std::atomic<int> preview_every_ms_{200};  // 0: every frame (recording the demo)
    int64_t preview_done_ms_ = 0;           // ingest lane only
    CadenceStep last_step_;
    FILE *trace_ = nullptr;      // under status_m_
    std::string trace_path_;
    long long trace_bytes_ = 0, trace_max_ = 0; // a trace stops by itself at trace_max_
    std::string tap_stage_, tap_path_;
    std::atomic<bool> tap_pending_{false};
    std::atomic<bool> frozen_{false};
    std::atomic<int> step_requests_{0};

    std::atomic<bool> stop_{false};
    bool first_present_ = true;
    // Capture signal: when the last frame arrived (or the input opened), and
    // whether the grace time (input.signal_grace_s) has run out since.
    // From start-up too, so "no signal for N s" counts from when Kestrel started.
    std::chrono::steady_clock::time_point last_arrival_ = std::chrono::steady_clock::now();
    std::atomic<bool> signal_lost_{false};
    bool no_signal_shown_ = false;
    void flush_frames();             // drop every queued frame and motion job
    bool wait_for_signal();          // capture start / loss: false = still nothing
    bool reopen_ = false;          // input settings changed: switch source
    double resume_at_ = -1;
    ProjectorClient projector_;    // lens memories
    PatternGenerator generator_;   // calibration patches from the network
    bool gen_active_ = false, gen_saved_pause_ = false;
    uint64_t gen_drawn_seq_ = ~0ull;
    double gen_drawn_at_ = 0, gen_since_ = 0;
    // One step of calibration mode. Returns false when the run should end
    // (file outputs: frame limit reached or no patches arrived).
    bool generator_step();
    void leave_generator();
    Menu menu_;                    // on-screen menu (present lane only)
    OsdRenderer osd_;
    uint64_t osd_drawn_rev_ = 0, osd_drawn_settings_ = 0;
    double osd_drawn_at_ = 0, osd_last_key_ = 0;
    bool osd_shown_ = false;
    std::mutex keys_m_;
    std::vector<std::string> injected_keys_; // from the control socket
    std::vector<RemoteKey> injected_codes_;  // raw key codes from the control socket
    // The remote read from /dev/input (input.remote), and the keys pressed
    // while Kodi's menus were shown: their release goes to Kodi too.
    std::unique_ptr<RemoteInput> remote_;
    // Kodi hosted by Kestrel (input.kodi_host = kestrel); lives across inputs,
    // so Kodi stays connected while films play.
    std::shared_ptr<class KodiHost> kodi_host_;
    std::string kodi_host_socket_;
    void update_kodi_host();
    std::atomic<bool> kodi_window_{false}; // Kodi is connected to the host (for home = auto)
    // The input to go back to after a film (input.home; auto = kodi when Kodi
    // is connected). Call with settings_m_ held (reads pending_).
    std::string home_source() const;
    std::map<int, int> kodi_down_; // key code read -> key code sent to Kodi
    void update_remote();
    bool keys_to_kodi() const;
    void route_remote_key(const RemoteKey &k);
    void update_osd();
    bool save_tex(const std::string &path, pl_tex tex, int w, int h);
    void tap_final(const pl_frame &target);
    bool tap_cli_done_ = false;
    void do_action(const std::string &a);
    LensFollower lens_;
    std::string mode_sent_key_;    // projector and picture mode last sent
    bool game_active_ = false;     // low-latency mode in effect
    RefreshClock refresh_;         // display outputs: one source time per refresh
    int queue_depth_ = 0;          // display queue in effect (0: not set yet)
    SubtitleSettings applied_subs_;
    AudioSettings applied_audio_;
    nlohmann::json tracks_json_ = nlohmann::json::object(); // for status, under status_m_
    void refresh_tracks_json();
    void reselect_subtitles();
    void update_subtitles(double t);
    // transport (set from the control thread, applied on the render thread)
    std::atomic<bool> pause_req_{false}, paused_{false};
    std::atomic<bool> seek_req_{false};
    std::atomic<double> seek_to_{0};
    std::atomic<double> position_{0};
    std::atomic<bool> ended_{false};
    bool idle_shown_ = false;
    std::chrono::steady_clock::time_point next_open_try_{};
    std::string failed_file_; // a file that would not open: not retried until the input changes
    void apply_transport();
    void handle_actions();
    void fit_target_color(pl_frame &target);
    // Warns (at most every 10 s) when the render step takes over half a refresh,
    // with what libplacebo built during it.
    void note_slow_render(double render_ms, const CpuWorkTally &work, double post_ms);
    int64_t slow_render_logged_ms_ = 0;
    void show_black();
    // Alignment pattern with no picture (idle or stopped). Redrawn when the
    // settings change; returns false when no pattern is selected.
    bool show_pattern_if_due();
    uint64_t pattern_shown_version_ = 0;
    InputSettings open_input_;     // the input currently open
    void restart_source();
};

} // namespace kestrel
