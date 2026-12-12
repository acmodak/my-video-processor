// SPDX-License-Identifier: GPL-3.0-or-later
// All user settings. Serialised as JSON (config file, web API, profiles).
#pragma once

#include <nlohmann/json.hpp>
#include <map>
#include <string>
#include <vector>

namespace kestrel {

struct DisplaySettings {
    float peak_nits = 100.0f;          // measured white of the display
    float black_nits = 0.005f;         // measured black
    std::string output = "sdr_bt2020"; // sdr_bt709 | sdr_bt2020 | hdr10
    std::string gamma = "bt1886";      // bt1886 | 2.2 | 2.4 (SDR outputs)
    std::string primaries = "bt2020";  // gamut the display is calibrated to: bt709 | p3 | bt2020
    int width = 3840;
    int height = 2160;
    float refresh_hz = 0.0f;           // 0: chosen from the source (see interp.target_hz)
};

struct ToneMapSettings {
    bool enabled = true;
    std::string curve = "kestrel";     // kestrel (own) | spline | bt2390 | bt2446a | st2094_40 | reinhard | mobius | hable | clip
    float percentile = 99.99f;         // histogram percentile used as the frame peak
    float min_peak_nits = 100.0f;      // never treat a frame as dimmer than this
    float max_peak_nits = 4000.0f;     // cap: brighter specular extremes are clipped (10000: none)
    float smoothing_frames = 60.0f;    // release time constant of the peak follower (~2.5 s at 24p)
    float scene_low = 1.0f;            // scene change: blend toward the frame from here (% PQ)...
    float scene_high = 3.0f;           // ...fully at this difference
    float scene_window_frames = 12.0f; // ...from the average of about this many recent frames (~0.5 s at 24p)
    int lookahead_frames = 8;          // frames held back so the curve knows what comes next (~0.33 s rise at 24p)
    float scene_memory_s = 20.0f;      // a cut back to a shot seen this recently keeps the scene's peak (0 off)
    float contrast_recovery = 0.0f;    // libplacebo contrast recovery (0 off; changes the graded contrast)
    float knee_offset = 1.0f;          // bt2390 knee (libplacebo tone constant)
    // Kestrel curve (analysis/tone_curve.hpp); the other curves ignore these.
    float knee = 0.5f;                 // highlight compression starts at this share of the display peak
    float steepness = 0.25f;           // 0 shallow (detail kept up to the peak) .. 1 steep
    float scene_target = 50.0f;        // scene brightness target strength: bright scenes rendered darker (0 off)
    float bright_area_limit = 1.5f;    // a flat bright area (sky) counts at most this x the average (0 off)
    float target_speed = 0.5f;         // stops per second the target may move within a scene
    float brightness = 0.0f;           // exposure offset in stops applied to the target peak
};

// Taste controls on the display-referred picture (analysis/look.hpp).
// Every one at 0 is an exact no-op.
struct LookSettings {
    float shadows = 0.0f;          // -1..1: shadow detail; + spreads dark steps apart, black stays black
    float contrast = 0.0f;         // -1..1: around mid grey; black, mid grey and white stay put
    float saturation = 0.0f;       // -1..1: colour x0.5 .. x1.5, hue kept
    float highlight_desat = 0.0f;  // 0..1: the brightest highlights fade toward white
    float gamut_compress = 0.8f;   // 0..1: how strongly colours outside the display's gamut are pulled in
                                   // (libplacebo perceptual strength; 0.8 is its default)
    bool any_adjust() const { return shadows != 0 || contrast != 0 || saturation != 0 || highlight_desat != 0; }
};

struct AspectSettings {
    bool auto_detect = true;
    float screen_aspect = 16.0f / 9.0f;  // physical screen shape (2.35, 2.40 for scope)
    std::string mode = "fit";            // fit | fill_height | fill_width | nls | crop_fill
    float nls_strength = 0.5f;           // 0..1 share of the expansion done non-linearly
    float nls_center = 0.6f;             // protected (linear) centre fraction, both axes
    float nls_squeeze = 0.3f;            // 0..1 share of the shape change done by squeezing the other axis
    float nls_crop = 0.0f;               // 0..0.25 share of the picture cut off (zoom) before stretching
    float anamorphic_factor = 1.0f;      // horizontal squeeze for an A-lens (1.33, 1.25, 1.5)
    std::string vertical_anchor = "center"; // center | top | bottom (CIW shift)
    float mask_top = 0, mask_bottom = 0, mask_left = 0, mask_right = 0; // fractions of output
    float detect_threshold = 0.04f;      // bar luma threshold (PQ)
    int detect_hold_frames = 6;          // a narrower shape must persist this long (wider: at once)
    float dark_frame_nits = 8.0f;        // frames with nothing brighter than this keep the shape (0 off)
    bool keep_subtitles = true;          // move subtitles in the bars into the visible picture
};

struct GeometrySettings {
    bool enabled = false;
    // 8-point keystone: corner and edge-midpoint offsets in output fractions.
    // Order: TL, T, TR, R, BR, B, BL, L. Each is {dx, dy}.
    float points[8][2] = {};
    // Lens distortion around a centre that can sit above or below the middle
    // (projectors with lens shift): r' = r (1 + barrel r^2 + barrel_k2 r^4).
    float barrel = 0.0f;                 // radial k1 (negative = pincushion)
    float barrel_k2 = 0.0f;              // radial k2 (corrects the far corners)
    float lens_center_y = 0.0f;          // distortion centre, fraction of height from the middle (+ down)
    // Curved (cylindrical) screen.
    float curve_edge_height = 0.0f;      // + makes the picture taller at the sides, - shorter
    float curve_smile = 0.0f;            // + bends horizontal lines down at the sides
    // Fine warp: a cols x rows grid of control points spread evenly over the
    // whole output, each moved by {dx, dy} (output fractions), interpolated
    // smoothly between points. 0 x 0 = off.
    int grid_cols = 0, grid_rows = 0;    // 3..17 each when on
    std::vector<float> grid;             // rows * cols * 2, row-major
    // Panel convergence: shift of red and blue against green, in output pixels.
    float red_x = 0, red_y = 0, blue_x = 0, blue_y = 0;
    // Zone convergence: a cols x rows grid of extra {red dx, red dy, blue dx,
    // blue dy} shifts (output pixels) spread over the screen, interpolated
    // between points and added to the whole-picture shift. 0 x 0 = off.
    int conv_cols = 0, conv_rows = 0;    // 3..9 each when on
    std::vector<float> conv;             // rows * cols * 4, row-major
    // Alignment pattern drawn through the warp, replacing the picture:
    // off | grid | points | convergence.
    std::string pattern = "off";
    int pattern_focus = -1;              // highlighted point: 0..7 keystone, 100 + k grid point k,
                                         // 1000 + k convergence zone point k

    bool any_correction() const;         // something besides the pattern changes the picture
};

// Resizing to the output (libplacebo's scalers). Allowed names: settings.cpp.
struct ScalingSettings {
    // Off: the display is switched to the source's own size (a 1080p film is
    // sent as 1080p; the display scales it). On: always display.width x height,
    // the picture enlarged here with `upscaler`.
    bool upscale = false;
    std::string upscaler = "ewa_lanczossharp"; // enlarging (e.g. 1080p film on a 4K output)
    std::string downscaler = "mitchell";       // shrinking (e.g. 4K film on a 1080p output)
    float antiringing = 0.6f;                  // 0..1: suppresses halos next to sharp edges
    bool deband = true;                        // smooths banding in gradients
};

struct InterpSettings {
    bool enabled = false;
    std::string mode = "flow";           // repeat | blend | flow
    // auto: TensorRT if it works on this GPU (RTX 20xx and newer), else ncnn
    // on Vulkan (any GPU, e.g. GTX 10xx), else the CPU estimator.
    std::string flow_backend = "auto";   // auto | cpu | tensorrt | ncnn | nvof
    std::string model_path;              // TensorRT engine (.engine) for tensorrt
    std::string ncnn_model_path;         // ncnn model (.ncnn.param, .bin next to it) for ncnn
    int flow_width = 480;                // resolution motion is estimated at
    float target_hz = 120.0f;            // output rate when interpolating (0: display refresh)
    float strength = 1.0f;               // 1: full motion; lower keeps frames nearer the originals
    float confidence = 0.5f;             // below this, pixels fall back to the nearest frame (RIFE: to the surrounding motion; 0 = off)
    float scene_cut = 6.0f;              // % PQ average jump treated as a cut (no blending)
    // Still areas (titles, logos, a locked-off background) keep the real frame:
    // where motion around a pixel is below this many source pixels per frame,
    // the nearer real frame is shown instead of a made one. 0: off.
    float still_px = 0.5f;
    // When the motion estimate fails over more than this % of the picture (a whip
    // pan or flash that jumps in one frame), the pair is treated like a cut; over
    // the 15 points below it, smoothing fades out (see trust_factor). 100: off.
    float flow_fail = 80.0f;
    // A cut found by brightness alone (the tone tracker's scene change) is
    // ignored for motion when the two frames still match at least this well
    // once the motion is applied (correlation, analysis lane): a flash, a
    // strobe or a light switched on changes brightness, not the picture. Only
    // with a motion estimate. 1: off (every brightness cut stops interpolation).
    float cut_match = 0.6f;
    // Motion-adaptive smoothness: full `strength` only for motion at least as fast
    // as crossing the screen in this many seconds, fading to none at a quarter of
    // that speed; the look-ahead ramps it in before a pan and out after. 0: off.
    float adapt_seconds = 0.0f;
    // Use the estimator's occlusion mask where it has one (RIFE): each made
    // pixel comes from the frame where it is visible, not a mix of both (which
    // shows as a double image around anything being covered or uncovered).
    bool occlusion_mask = true;
};

struct CalibrationSettings {
    bool enabled = false;
    std::string lut3d_path;              // .cube for SDR outputs (and HDR10 when lut3d_path_hdr is empty)
    std::string lut3d_path_hdr;          // .cube for the HDR10 output
    // Network pattern generator for calibration software (Calman, ColourSpace,
    // HCFR, DisplayCAL): "resolve" connects to the software, which sends patches.
    std::string generator = "off";       // off | resolve
    std::string generator_host;          // the computer running the calibration software
    int generator_port = 20002;
    bool lut_on_patterns = false;        // apply the 3D LUT to patches (to check a calibration)
};

struct InputSettings {
    std::string source = "idle";         // idle | testpattern | file | decklink | v4l2 | kodi | patterns
    std::string path;                    // file to play
    int decklink_device = 0;
    std::string v4l2_device = "/dev/video0"; // V4L2 capture device (e.g. the RK3588 HDMI input)
    // What a capture input carries: auto = what the device reports; sdr,
    // hdr10, hlg override it (for receivers that do not report HDR).
    std::string capture_signal = "auto";
    // A capture input with no frames for this long shows black and reports
    // "no signal"; shorter gaps (a source switching between SDR and HDR, a
    // resolution change) keep the last picture.
    float signal_grace_s = 2.0f;
    // The user's names for capture inputs, keyed by CapturePort::id
    // ("decklink:0", "v4l2:/dev/video0"), e.g. "Apple TV".
    std::map<std::string, std::string> port_names;
    // How Kodi's menus reach Kestrel. kestrel: Kestrel hosts Kodi itself (a
    // small Wayland server on kodi_socket; Kodi's GPU buffers are used
    // directly). sway: Kodi runs in a headless sway and its output is copied
    // (kodi_display); does not work on NVIDIA's driver.
    std::string kodi_host = "kestrel";
    std::string kodi_socket = "/run/kestrel/kodi-wayland";
    // For kodi_host = sway: the Wayland socket of the headless compositor, or
    // its runtime directory.
    std::string kodi_display = "/run/kestrel-kodi";
    // What the screen goes back to when a film stops (remote's Stop, the end of
    // kestrel-play): auto (Kodi's menus when Kodi is connected to Kestrel,
    // else black), idle (black) or kodi (Kodi's menus).
    std::string home = "auto";
    // The remote control read straight from /dev/input (USB IR receivers,
    // MCE remotes, keyboards): auto = with the direct display output (no
    // desktop to deliver keys), on, off.
    std::string remote = "auto";
    bool loop = false;
    std::string hwdec = "auto";          // auto | cuda | vaapi | vulkan | v4l2request | no
    // Low latency for games: no look-ahead, no interpolation, shortest queue.
    // auto: on for capture input above 30 fps.
    std::string game_mode = "auto";      // off | on | auto
    // Built-in set-up patterns (source "patterns"), drawn at the output size and
    // sent through the whole chain (tone mapping, LUT, geometry), like a test disc.
    std::string pattern = "black_clipping"; // see io/setup_patterns.hpp
    std::string pattern_signal = "sdr";  // sdr (BT.709) | hdr10 (PQ, BT.2020)
    float pattern_level = 50.0f;         // % signal, for window and full_field
};

struct SubtitleSettings {
    std::string mode = "auto";           // off | forced | auto | on (see subs/tracks.hpp)
    std::string languages = "en";        // preferred, in order, e.g. "en, fr"
    int track = -1;                      // -1: choose by mode and language; -2: off; else a track id
    float scale = 1.0f;                  // text size
    float nits = 80.0f;                  // brightness of white subtitles
    std::string placement = "screen";    // picture | screen: the area subtitles are kept inside
    float margin = 0.04f;                // gap above the bottom of that area (fraction of its height)
};

struct AudioSettings {
    std::string device = "default";      // ALSA device, e.g. "hdmi:CARD=NVidia,DEV=0"
    bool passthrough = true;             // send DD / DD+ / DTS / TrueHD / DTS-HD as bitstream
    float delay_ms = 0;                  // lip sync: positive delays the sound
    std::string languages;               // preferred audio languages, e.g. "en, ja" ("" = the file's default)
    int track = -1;                      // -1: choose by language; else a track id
};

// Projector control (lens memories). See control/projector.hpp.
struct ProjectorSettings {
    std::string type = "none";           // none | jvc | sony
    std::string host;                    // IP address or name
    int port = 0;                        // 0: the maker's default (JVC 20554, Sony 53484)
    std::string password;                // JVC network password / Sony PJ Talk community
    std::string follow = "film";         // off | film (only widen within a film) | always
    float hold_seconds = 5.0f;           // a new shape must last this long
    int memory_narrow = 0;               // shapes below 1.9 (16:9, 1.85); 0 = leave the lens
    int memory_medium = 0;               // 1.9 to 2.2 (2.00, 2.20); 0 = use memory_wide
    int memory_wide = 0;                 // 2.2 and wider (scope)
    // Picture mode chosen by the content, sent when a film or signal starts
    // and when it changes between SDR and HDR ("" = leave the projector's).
    // JVC: two hex characters ("0C" = User 1); Sony: preset number ("1").
    std::string picture_mode_sdr;
    std::string picture_mode_hdr;
};

struct OutputSettings {
    std::string sink = "display";        // display | y4m | null
    std::string path;                    // y4m output path
    int display_index = 0;
    int max_frames = 0;                  // stop after this many output frames (0: never)
    // Finished frames the display queue holds: each frame is rendered this many
    // refreshes ahead, so a slow frame is absorbed instead of shown late. Each
    // one adds a refresh of delay (3 at 120 Hz: 25 ms). Game mode uses 2.
    int queue_frames = 3;
};

struct ServerSettings {
    bool enabled = true;
    std::string bind = "0.0.0.0";
    int port = 8080;
};

struct Settings {
    DisplaySettings display;
    ToneMapSettings tonemap;
    LookSettings look;
    AspectSettings aspect;
    GeometrySettings geometry;
    ScalingSettings scaling;
    InterpSettings interp;
    CalibrationSettings calibration;
    InputSettings input;
    AudioSettings audio;
    SubtitleSettings subtitles;
    ProjectorSettings projector;
    OutputSettings output;
    ServerSettings server;
    std::string log_level = "info";
    // Debug logging writes a lot (every motion pair): it turns itself back to
    // info after this many hours. 0: stays on.
    float log_debug_hours = 24.0f;

    // Clamp every value into its valid range. Returns the names of fields changed.
    std::vector<std::string> sanitize();
};

void to_json(nlohmann::json &j, const Settings &s);
void from_json(const nlohmann::json &j, Settings &s);

// The settings as they are written to the config file: live-only choices
// (alignment and calibration patterns, per-film track numbers) reset.
Settings persistable(const Settings &s);

// Merge a partial JSON object (e.g. from the web UI) into settings.
Settings merge_settings(const Settings &base, const nlohmann::json &patch);

bool load_settings(const std::string &path, Settings &out, std::string *err = nullptr);
bool save_settings(const std::string &path, const Settings &s, std::string *err = nullptr);

// Ranges and choices for every field, for clients that draw their own UI.
nlohmann::json settings_schema();

// Resample a cols x rows grid of {dx, dy} offsets to ncols x nrows (bilinear).
std::vector<float> resample_grid(const std::vector<float> &g, int cols, int rows, int ncols, int nrows);
// The same for any number of values per point.
std::vector<float> resample_grid_n(const std::vector<float> &g, int comps, int cols, int rows, int ncols, int nrows);

} // namespace kestrel
