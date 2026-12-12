// SPDX-License-Identifier: GPL-3.0-or-later
// Every settings page, grouped as the rail shows them.
import type { ReactNode } from "react";
import { Calibration } from "./Calibration";
import { Debug } from "./Debug";
import { GroupsPage, Remote } from "./Generic";
import { CaptureInputs } from "./Inputs";
import { Logs } from "./Logs";
import { Geometry } from "./Geometry";
import { Patterns } from "./Patterns";
import { Profiles } from "./Profiles";
import { Projector } from "./Projector";
import { Room } from "./Room";
import { Security } from "./Security";
import { Subtitles } from "./Subtitles";

export interface Page {
  id: string;
  title: string;
  section: string;
  render: () => ReactNode;
}

export const PAGES: Page[] = [
  { id: "tone", title: "Tone mapping", section: "Picture", render: () => (
    <GroupsPage groups={[
      ["Curve", ["tonemap.enabled", "tonemap.curve", "tonemap.brightness", "tonemap.scene_target", "tonemap.knee", "tonemap.steepness", "tonemap.contrast_recovery", "tonemap.knee_offset"]],
      ["Look", ["look.shadows", "look.contrast", "look.saturation", "look.highlight_desat", "look.gamut_compress"]],
      ["Measuring", ["tonemap.percentile", "tonemap.min_peak_nits", "tonemap.max_peak_nits", "tonemap.bright_area_limit"]],
      ["Timing", ["tonemap.lookahead_frames", "tonemap.smoothing_frames", "tonemap.target_speed", "tonemap.scene_low", "tonemap.scene_high", "tonemap.scene_window_frames", "tonemap.scene_memory_s"]],
    ]} />) },
  { id: "shape", title: "Picture shape", section: "Picture", render: () => (
    <GroupsPage groups={[
      ["Screen", ["aspect.screen_aspect", "aspect.anamorphic_factor", "aspect.mode", "aspect.vertical_anchor"]],
      ["Detection", ["aspect.auto_detect", "aspect.detect_threshold", "aspect.detect_hold_frames", "aspect.dark_frame_nits", "aspect.keep_subtitles"]],
      ["Non-linear stretch", ["aspect.nls_strength", "aspect.nls_center", "aspect.nls_squeeze", "aspect.nls_crop"]],
      ["Masks", ["aspect.mask_top", "aspect.mask_bottom", "aspect.mask_left", "aspect.mask_right"]],
    ]} />) },
  { id: "motion", title: "Motion", section: "Picture", render: () => (
    <GroupsPage groups={[
      ["Interpolation", ["interp.enabled", "interp.mode", "interp.target_hz", "interp.strength", "interp.adapt_seconds"]],
      ["Motion estimation", ["interp.flow_backend", "interp.model_path", "interp.ncnn_model_path", "interp.flow_width", "interp.occlusion_mask", "interp.confidence", "interp.scene_cut"]],
      ["Safeguards", ["interp.still_px", "interp.flow_fail", "interp.cut_match"]],
    ]} />) },
  { id: "display", title: "Display", section: "Picture", render: () => (
    <GroupsPage groups={[
      ["Display", ["display.output", "display.peak_nits", "display.black_nits", "display.gamma", "display.primaries"]],
      ["Mode", ["display.width", "display.height", "display.refresh_hz", "output.queue_frames"]],
      ["Scaling", ["scaling.upscale", "scaling.upscaler", "scaling.downscaler", "scaling.antiringing", "scaling.deband"]],
    ]} />) },
  { id: "geometry", title: "Geometry", section: "Screen and room", render: () => <Geometry /> },
  { id: "projector", title: "Projector", section: "Screen and room", render: () => <Projector /> },
  { id: "room", title: "Room", section: "Screen and room", render: () => <Room /> },
  { id: "input", title: "Input", section: "Sources", render: () => (
    <GroupsPage groups={[
      ["Source", ["input.source", "input.path", "input.loop", "input.hwdec", "input.home"]],
      ["Kodi", ["input.kodi_host", "input.kodi_socket", "input.kodi_display"]],
      ["Remote", ["input.remote"]],
      ["Capture", ["input.decklink_device", "input.v4l2_device", "input.capture_signal", "input.signal_grace_s"]],
      ["Latency", ["input.game_mode"]],
    ]}>
      <CaptureInputs />
      <Remote />
    </GroupsPage>) },
  { id: "audio", title: "Audio", section: "Sources", render: () => (
    <GroupsPage groups={[["Output", ["audio.device", "audio.passthrough", "audio.delay_ms"]], ["Language", ["audio.languages"]]]} />) },
  { id: "subs", title: "Subtitles", section: "Sources", render: () => <Subtitles /> },
  { id: "patterns", title: "Patterns", section: "Sources", render: () => <Patterns /> },
  { id: "cal", title: "Calibration", section: "Set-up", render: () => <Calibration /> },
  { id: "profiles", title: "Profiles & backups", section: "Set-up", render: () => <Profiles /> },
  { id: "security", title: "Security", section: "Set-up", render: () => <Security /> },
  { id: "logs", title: "Logs", section: "Set-up", render: () => <Logs /> },
  { id: "debug", title: "Debug", section: "Set-up", render: () => <Debug /> },
];
