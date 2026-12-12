// SPDX-License-Identifier: GPL-3.0-or-later
// Which source frames, and at what point between them, each output refresh shows.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace kestrel {

struct CadenceStep {
    int64_t a = -1;     // index of the earlier source frame
    int64_t b = -1;     // index of the later source frame (== a when showing a as-is)
    float t = 0;        // 0 = a, 1 = b
    bool synthesize() const { return b != a && t > 0; }
};

enum class InterpMode { Repeat, Blend, Flow };

struct CadenceParams {
    InterpMode mode = InterpMode::Repeat;
    float strength = 1.0f; // < 1 pulls t toward the nearer real frame
};

// Given a presentation time on the source timeline and the source frame times
// (ascending), choose what to show.
CadenceStep plan_step(double time, const std::vector<double> &frame_times,
                      const std::vector<int64_t> &frame_indices, const CadenceParams &p);

// Phase lock. On a display, each refresh's time comes from the playback clock,
// which has an arbitrary phase against the film's frames: at 23.976 -> 59.94
// the positions can come out as 0.15, 0.35, ... so no refresh ever shows a real
// frame. cadence_points(src, out) is how many evenly spaced positions a clean
// ratio uses per source frame (2x: 2; 2.5x: 5, i.e. 0, 0.2 ... 0.8), 0 when the
// ratio isn't clean (23.976 -> 60.000: the phase drifts through anyway).
int cadence_points(double src_fps, double out_hz);
// Seconds to add to `time` to land on the nearest of those positions, between
// the frames around it (ft: frame times, sorted). 0 when outside ft.
double phase_residual(double time, const std::vector<double> &ft, int points);
// The phase lock's offset after one more refresh: follows the residual
// smoothly (a tenth of the way each refresh, ~0.2 s at 60 Hz), across the
// wrap between two grid points, and stays within half a grid step.
double track_phase(double offset, double residual, double grid);


// The same step with another strength: `s` must have been planned at strength 1.
// Used when the strength depends on the frame pair (motion-adaptive smoothness).
CadenceStep with_strength(const CadenceStep &s, float strength);

// Motion-adaptive smoothness for one pair: 1 for motion at least as fast as
// crossing the picture in `adapt_seconds`, 0 at a quarter of that speed, smooth
// in between. `widths_per_s`: motion in picture widths per second.
float adapt_factor(float widths_per_s, float adapt_seconds);

// Spread the factors of neighbouring pairs so smoothing starts before a pan
// and ends after it. `f` holds 2 * radius + 1 factors, the current pair in the
// middle; a negative entry is unknown (not measured, or across a cut). Returns
// the largest factor, each reduced by its distance: 1 - d / (radius + 1).
float ramp_factor(const std::vector<float> &f, int radius);

// How far one pair's motion can be trusted, from the share of the picture
// whose motion fails the forward/backward check: 1 up to `fail` - 0.15, 0 at
// `fail` and above, smooth in between. `fail` >= 1 (off): always 1.
float trust_factor(float inconsistent, float fail);

// Spread distrust to neighbouring pairs, so a run of half-failed pairs (a car
// whipping past) is shown as real frames throughout instead of flicking between
// made and real ones, and an isolated bad pair fades out and back in. `f` holds
// 2 * radius + 1 trust factors, the current pair in the middle; a negative
// entry is unknown and ignored. Returns the smallest 1 - (1 - f) * (1 - d / (radius + 1)).
float distrust_ramp(const std::vector<float> &f, int radius);

// Common frame rates, recognised from an approximate value (23.976 etc.).
double snap_frame_rate(double fps);

// True when interpolation has nothing worth making: the output runs at the
// source rate (1:1, exact or within half a percent), or a hair off a higher
// multiple (24.000 fps at 2 x 23.976 Hz). Bridging such drift would synthesise
// frame after frame for no visible gain, so the engine shows real frames and
// lets one repeat or skip now and then.
bool rate_slips(double source_fps, double output_hz);

// Choose the display refresh from the modes the display offers, as close as
// possible to `target_hz` (or to 60 when 0). Without a target (no
// interpolation): whole multiples of the source only. With one: also any
// standard rate (standard_rate) from 2x the source up, whole multiples and
// then half steps preferred when about as close.
bool standard_rate(double hz);
double choose_refresh(double source_fps, double target_hz, const std::vector<double> &available);

// Choose the output size. With `upscale`: the configured display size (the
// picture is enlarged here, e.g. a 1080p film on a 4K output). Without: the
// smallest size the display offers that holds the whole source and is no
// larger than the configured size, so the display gets the film at its own
// resolution (1920x800 -> 1920x1080). The configured size when the source is
// larger than every such mode, its size is not known (0), or no modes are listed.
struct OutputSize {
    int width = 0, height = 0;
    bool operator==(const OutputSize &o) const { return width == o.width && height == o.height; }
};
OutputSize choose_output_size(int source_w, int source_h, OutputSize configured, bool upscale,
                              const std::vector<OutputSize> &available);

// The ideal sequence of steps for a constant source rate and refresh, for tests
// and for the status page ("24 -> 120: 5 steps per frame").
std::vector<CadenceStep> ideal_cadence(double source_fps, double refresh_hz, int steps,
                                       const CadenceParams &p);

} // namespace kestrel
