// SPDX-License-Identifier: GPL-3.0-or-later
// Kestrel hosts Kodi itself: a small Wayland server (one full-screen client)
// that Kodi connects to (kodi --windowing=wayland, WAYLAND_DISPLAY = the
// socket). Kodi draws on the GPU and hands over its buffers (linux-dmabuf);
// Kestrel imports them straight into its Vulkan pipeline, with no copy and no
// compositor in between. Clients that draw on the CPU (Mesa's software GL)
// hand over shared memory instead, which is copied once.
//
// Why: a headless wlroots compositor (sway) offers no GPU buffer sharing on
// NVIDIA's driver, so Kodi's window never appeared there (blank menus on
// kestrel2, 11 Dec 2026).
//
// What it offers Kodi: wl_compositor, wl_shm, xdg_wm_base (always full
// screen at the host's size), wl_output (one 60 Hz mode), wl_seat with a
// keyboard (the remote's keys, US keymap), zwp_linux_dmabuf_v1 (v4, formats
// and modifiers the GPU can import, main device = its render node).
//
// Pacing: while the menus are shown (set_active) Kodi is asked for 60 frames a
// second; otherwise 2, so it stays responsive but costs almost nothing during
// a film.
#pragma once

#include <libplacebo/gpu.h>

#include <memory>
#include <string>

namespace kestrel {

class SourceFrame;

class KodiHost {
public:
    virtual ~KodiHost() = default;
    // Newest picture Kodi committed since the last call, or nullptr after
    // timeout_ms.
    virtual std::unique_ptr<SourceFrame> take_frame(int timeout_ms) = 0;
    virtual void set_active(bool active) = 0;
    // A key for Kodi (Linux input key code), pressed or released.
    virtual void key(int code, bool pressed) = 0;
    // Size of Kodi's picture.
    // Kodi's window is open and has shown a picture (Kodi is running).
    virtual bool has_window() const = 0;
    virtual int width() const = 0;
    virtual int height() const = 0;
    virtual std::string socket_path() const = 0;
};

// Listens on `socket_path` (removed and re-created). `gpu` decides which GPU
// buffer formats are offered. nullptr when the socket cannot be made.
std::shared_ptr<KodiHost> make_kodi_host(const std::string &socket_path, pl_gpu gpu, int width, int height);

// The `kodi` input when Kestrel hosts Kodi.
class VideoSource;
std::unique_ptr<VideoSource> make_kodi_host_source(std::shared_ptr<KodiHost> host);

} // namespace kestrel
