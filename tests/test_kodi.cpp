// SPDX-License-Identifier: GPL-3.0-or-later
// Kodi input: settings, shared-memory pixel layouts, socket choice.
#include "core/settings.hpp"
#include "io/kodi_input.hpp"
#include "io/remote_keys.hpp"
#include "io/source.hpp"
#include "test.hpp"

using namespace kestrel;

TEST(kodi_settings)
{
    Settings d;
    CHECK(d.input.home == "auto"); // Kodi's menus after a film when Kodi is connected
    CHECK(d.input.kodi_display == "/run/kestrel-kodi");
    Settings s = merge_settings(Settings{}, {{"input", {{"source", "kodi"}, {"home", "kodi"},
                                                       {"kodi_display", "/run/user/1000/wayland-1"}}}});
    CHECK(s.input.source == "kodi");
    CHECK(s.input.home == "kodi");
    CHECK(s.input.kodi_display == "/run/user/1000/wayland-1");
    Settings b = merge_settings(s, {{"input", {{"home", "file"}}}});
    CHECK(b.input.home == "auto"); // only auto, idle or kodi
    auto sc = settings_schema();
    CHECK(sc["input.home"]["type"] == "choice");
    CHECK(sc["input.kodi_display"]["type"] == "string");
    // Kodi is a live input: arrival-timed clock, game mode can apply.
    CHECK(is_capture_source("kodi"));
}

TEST(kodi_shm_layouts)
{
    // XRGB8888 / ARGB8888 are B, G, R, X in memory.
    ShmLayout x = shm_layout(kShmXrgb8888);
    CHECK(x.ok);
    CHECK(x.map[0] == 2 && x.map[1] == 1 && x.map[2] == 0);
    CHECK(shm_layout(kShmArgb8888).ok);
    // XBGR8888 / ABGR8888 are R, G, B, X.
    ShmLayout b = shm_layout(kShmXbgr8888);
    CHECK(b.ok);
    CHECK(b.map[0] == 0 && b.map[1] == 1 && b.map[2] == 2);
    CHECK(shm_layout(kShmAbgr8888).ok);
    CHECK(kShmXbgr8888 == 0x34324258u); // DRM fourcc 'XB24'
    // 10-bit and other formats are not read.
    CHECK(!shm_layout(shm_fourcc('X', 'R', '3', '0')).ok);
    CHECK(!shm_layout(shm_fourcc('R', 'G', '1', '6')).ok);
}

TEST(kodi_picks_lowest_wayland_socket)
{
    CHECK(pick_wayland_socket({".", "..", "sway-ipc.0.1.sock", "wayland-1.lock", "wayland-1"}) == "wayland-1");
    CHECK(pick_wayland_socket({"wayland-10", "wayland-2", "wayland-2.lock"}) == "wayland-2");
    CHECK(pick_wayland_socket({"wayland-", "wayland-x", "pipewire-0"}).empty());
    CHECK(pick_wayland_socket({}).empty());
}

TEST(remote_keys_for_kestrel)
{
    CHECK(kestrel_action_for_key(KEY_UP) == "key:up");
    CHECK(kestrel_action_for_key(KEY_OK) == "key:ok");      // MCE remote
    CHECK(kestrel_action_for_key(KEY_ENTER) == "key:ok");   // keyboard, FLIRC
    CHECK(kestrel_action_for_key(KEY_BACK) == "key:back");
    CHECK(kestrel_action_for_key(KEY_ESC) == "key:back");
    CHECK(kestrel_action_for_key(KEY_CONTEXT_MENU) == "key:menu");
    CHECK(kestrel_action_for_key(KEY_PLAYPAUSE) == "pause");
    CHECK(kestrel_action_for_key(KEY_STOP) == "stop");
    CHECK(kestrel_action_for_key(KEY_FASTFORWARD) == "seek:+10");
    CHECK(kestrel_action_for_key(KEY_A).empty());
    CHECK(kestrel_key_repeats(KEY_LEFT) && !kestrel_key_repeats(KEY_ENTER));
}

TEST(remote_keys_for_kodi)
{
    // Remote-only keys become the keyboard keys Kodi's default keymap knows.
    CHECK(kodi_key_for(KEY_OK) == KEY_ENTER);
    CHECK(kodi_key_for(KEY_BACK) == KEY_BACKSPACE);
    CHECK(kodi_key_for(KEY_EXIT) == KEY_BACKSPACE);
    CHECK(kodi_key_for(KEY_CONTEXT_MENU) == KEY_C);
    CHECK(kodi_key_for(KEY_INFO) == KEY_I);
    // Everything else as it is (letters for searching, media keys).
    CHECK(kodi_key_for(KEY_A) == KEY_A);
    CHECK(kodi_key_for(KEY_PLAYPAUSE) == KEY_PLAYPAUSE);
    CHECK(kodi_key_for(KEY_UP) == KEY_UP);
    // Web remote names.
    CHECK(kodi_key_for_name("ok") == KEY_ENTER);
    CHECK(kodi_key_for_name("back") == KEY_BACKSPACE);
    CHECK(kodi_key_for_name("menu") == KEY_C);
    CHECK(kodi_key_for_name("nonsense") == 0);
}

TEST(remote_device_choice)
{
    auto keyboard = [](int c) { return c == KEY_UP || c == KEY_DOWN || c == KEY_LEFT || c == KEY_RIGHT || c == KEY_ENTER; };
    auto mce = [](int c) { return c == KEY_UP || c == KEY_DOWN || c == KEY_LEFT || c == KEY_RIGHT || c == KEY_OK; };
    auto power_button = [](int c) { return c == KEY_POWER; };
    auto volume_knob = [](int c) { return c == KEY_VOLUMEUP || c == KEY_VOLUMEDOWN || c == KEY_ENTER; };
    CHECK(looks_like_remote(keyboard));
    CHECK(looks_like_remote(mce));
    CHECK(!looks_like_remote(power_button));
    CHECK(!looks_like_remote(volume_knob));
    Settings s;
    CHECK(s.input.remote == "auto");
    CHECK(merge_settings(s, {{"input", {{"remote", "bogus"}}}}).input.remote == "auto");
    CHECK(merge_settings(s, {{"input", {{"remote", "off"}}}}).input.remote == "off");
}

TEST(kodi_host_settings)
{
    Settings d;
    CHECK(d.input.kodi_host == "kestrel"); // Kestrel hosts Kodi unless told otherwise
    CHECK(d.input.kodi_socket == "/run/kestrel/kodi-wayland");
    CHECK(merge_settings(d, {{"input", {{"kodi_host", "sway"}}}}).input.kodi_host == "sway");
    CHECK(merge_settings(d, {{"input", {{"kodi_host", "weston"}}}}).input.kodi_host == "kestrel");
    auto sc = settings_schema();
    CHECK(sc["input.kodi_host"]["type"] == "choice");
    CHECK(sc["input.kodi_socket"]["type"] == "string");
}
