// SPDX-License-Identifier: GPL-3.0-or-later
// Kestrel hosts Kodi: see kodi_host.hpp. Everything Wayland runs on the host's
// own thread; the engine only takes finished frames, sends keys and says
// whether the menus are shown, through the small shared state below.
#include "io/kodi_host.hpp"

#include "core/log.hpp"
#include "io/kodi_input.hpp"
#include "io/source.hpp"

#include "linux-dmabuf-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#include <libplacebo/utils/upload.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <set>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace kestrel {

namespace {

double mono_now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t now_ms() { return uint32_t(int64_t(mono_now() * 1000.0)); }

constexpr uint32_t fourcc(char a, char b, char c, char d) { return shm_fourcc(a, b, c, d); }

// A GPU buffer Kodi created (zwp_linux_buffer_params_v1). Shared between the
// wl_buffer resource and the frames made from it; the fd closes with the last.
struct DmaBuf {
    int fd = -1;
    uint32_t offset = 0, stride = 0, format = 0;
    uint64_t modifier = 0;
    int w = 0, h = 0;
    bool y_invert = false;
    wl_resource *res = nullptr;     // host thread only
    std::atomic<bool> alive{true};  // false once the client destroyed it
    ~DmaBuf()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

// Shared between the host thread and frames held by the engine.
struct Shared {
    std::mutex m;
    std::vector<std::shared_ptr<DmaBuf>> release; // frames done with these buffers
    std::vector<std::pair<int, bool>> keys;
    int efd = -1; // wakes the host thread
    void wake()
    {
        uint64_t one = 1;
        if (efd >= 0 && ::write(efd, &one, sizeof one) < 0) {
        }
    }
};

// One picture from Kodi. Kept as the current picture (a compositor keeps
// showing the last one) and shared by every frame that shows it; a GPU buffer
// goes back to Kodi when the last of them lets go.
struct Picture {
    std::vector<uint8_t> pixels; // shared memory: a copy taken at commit
    uint32_t stride = 0;
    ShmLayout layout;
    std::shared_ptr<DmaBuf> dma; // GPU buffer: imported when mapped
    std::shared_ptr<Shared> shared;
    int w = 0, h = 0;
    ~Picture()
    {
        if (dma && shared) {
            std::lock_guard<std::mutex> lk(shared->m);
            shared->release.push_back(std::move(dma));
            shared->wake();
        }
    }
};

class HostFrame final : public SourceFrame {
public:
    std::shared_ptr<Picture> pic;

    bool map(pl_gpu gpu, pl_frame *out) override
    {
        *out = {};
        const Picture &p = *pic;
        if (p.dma) {
            pl_fmt fmt = pl_find_fourcc(gpu, p.dma->format);
            if (!fmt)
                return false;
            pl_tex_params tp{};
            tp.w = p.dma->w;
            tp.h = p.dma->h;
            tp.format = fmt;
            tp.sampleable = true;
            tp.import_handle = PL_HANDLE_DMA_BUF;
            tp.shared_mem.handle.fd = p.dma->fd; // libplacebo dup()s it
            const off_t size = lseek(p.dma->fd, 0, SEEK_END);
            tp.shared_mem.size = size > 0 ? size_t(size) : 0;
            tp.shared_mem.offset = p.dma->offset;
            tp.shared_mem.drm_format_mod = p.dma->modifier;
            tp.shared_mem.stride_w = p.dma->stride; // bytes (row pitch)
            tex_ = pl_tex_create(gpu, &tp);
            if (!tex_) {
                static std::atomic<bool> warned{false};
                if (!warned.exchange(true))
                    KLOGW("kodi", "cannot import Kodi's GPU buffer (format 0x%08x, modifier 0x%llx)", p.dma->format,
                          (unsigned long long)p.dma->modifier);
                return false;
            }
            out->planes[0].texture = tex_;
            out->planes[0].components = 3;
            for (int c = 0; c < 3; c++)
                out->planes[0].component_mapping[c] = fmt->sample_order[c];
            out->planes[0].flipped = p.dma->y_invert;
        } else {
            pl_plane_data pd{};
            pd.type = PL_FMT_UNORM;
            pd.width = p.w;
            pd.height = p.h;
            pd.pixel_stride = 4;
            pd.row_stride = p.stride;
            for (int c = 0; c < 3; c++) {
                pd.component_size[c] = 8;
                pd.component_map[c] = p.layout.map[c];
            }
            pd.pixels = p.pixels.data();
            if (!pl_upload_plane(gpu, &out->planes[0], &tex_, &pd))
                return false;
        }
        out->num_planes = 1;
        out->repr = pl_color_repr_rgb;
        // Kodi draws its menus for a TV: video gamma, passed through unchanged
        // on a BT.1886 display (as in kodi_source.cpp).
        out->color = pl_color_space_bt709;
        out->crop = {0, 0, float(p.w), float(p.h)};
        return true;
    }

    void unmap(pl_gpu gpu, pl_frame *) override { pl_tex_destroy(gpu, &tex_); }

private:
    pl_tex tex_ = nullptr;
};

class Host;

struct Surface {
    Host *host = nullptr;
    wl_resource *res = nullptr;
    wl_resource *pending_buffer = nullptr;
    bool buffer_attached = false; // attach since the last commit (null = detach)
    wl_listener buffer_gone{};
    bool listening = false;
    std::vector<wl_resource *> pending_cb;
    bool toplevel = false;
    struct XdgSurface *xdg = nullptr; // its xdg_surface role, if any
};

struct XdgSurface {
    Host *host = nullptr;
    Surface *surface = nullptr;
    wl_resource *res = nullptr;
    wl_resource *toplevel = nullptr;
};

class Host final : public KodiHost, public std::enable_shared_from_this<Host> {
public:
    Host(std::string path, int w, int h) : path_(std::move(path)), w_(w), h_(h) {}

    ~Host() override
    {
        stop_ = true;
        shared_->wake();
        if (thread_.joinable())
            thread_.join();
        if (dpy_) {
            wl_display_destroy_clients(dpy_);
            wl_display_destroy(dpy_);
        }
        if (shared_->efd >= 0)
            ::close(shared_->efd);
        if (table_fd_ >= 0)
            ::close(table_fd_);
        if (xkb_state_)
            xkb_state_unref(xkb_state_);
        if (xkb_km_)
            xkb_keymap_unref(xkb_km_);
        if (xkb_ctx_)
            xkb_context_unref(xkb_ctx_);
        ::unlink(path_.c_str());
    }

    bool start(pl_gpu gpu)
    {
        shared_->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        dpy_ = wl_display_create();
        if (!dpy_ || shared_->efd < 0)
            return false;
        // Our own listening socket, so it can live anywhere (/run/kestrel).
        ::unlink(path_.c_str());
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        if (fd < 0 || path_.size() >= sizeof a.sun_path) {
            if (fd >= 0)
                ::close(fd);
            KLOGE("kodi", "cannot make Kodi's socket %s", path_.c_str());
            return false;
        }
        std::strcpy(a.sun_path, path_.c_str());
        if (::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0 || ::listen(fd, 8) < 0) {
            KLOGE("kodi", "cannot listen on %s: %s", path_.c_str(), std::strerror(errno));
            ::close(fd);
            return false;
        }
        chmod(path_.c_str(), 0660); // the kestrel group (Kodi runs as kestrel)
        if (wl_display_add_socket_fd(dpy_, fd) < 0) {
            ::close(fd);
            return false;
        }
        wl_display_init_shm(dpy_);
        wl_display_add_shm_format(dpy_, WL_SHM_FORMAT_XBGR8888);
        wl_display_add_shm_format(dpy_, WL_SHM_FORMAT_ABGR8888);
        wl_global_create(dpy_, &wl_compositor_interface, 4, this, bind_compositor);
        wl_global_create(dpy_, &wl_seat_interface, 5, this, bind_seat);
        wl_global_create(dpy_, &wl_subcompositor_interface, 1, this, bind_subcompositor);
        wl_global_create(dpy_, &wl_data_device_manager_interface, 3, this, bind_ddm);
        wl_global_create(dpy_, &wl_output_interface, 3, this, bind_output);
        wl_global_create(dpy_, &xdg_wm_base_interface, 3, this, bind_wm_base);
        setup_dmabuf(gpu);
        make_keymap();
        wl_event_loop *loop = wl_display_get_event_loop(dpy_);
        wl_event_loop_add_fd(loop, shared_->efd, WL_EVENT_READABLE, on_wake, this);
        timer_ = wl_event_loop_add_timer(loop, on_tick, this);
        wl_event_source_timer_update(timer_, 16);
        thread_ = std::thread([this] { run(); });
        KLOGI("kodi", "hosting Kodi on %s (%dx%d%s)", path_.c_str(), w_, h_,
              dmabuf_ ? ", GPU buffers" : ", shared memory only");
        return true;
    }

    // ---- engine side -----------------------------------------------------

    // Kodi sends a picture only when its screen changes; in between the last
    // one is repeated ten times a second, so the engine never takes Kodi's
    // still menus for a lost signal.
    std::unique_ptr<SourceFrame> take_frame(int timeout_ms) override
    {
        std::unique_lock<std::mutex> lk(q_m_);
        q_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !q_.empty(); });
        std::shared_ptr<Picture> pic;
        const double now = mono_now();
        if (!q_.empty()) {
            pic = std::move(q_.front());
            q_.pop_front();
        } else if (current_ && now - last_given_ >= 0.1) {
            pic = current_;
        } else {
            return nullptr;
        }
        last_given_ = now;
        auto f = std::make_unique<HostFrame>();
        f->pic = std::move(pic);
        f->pts = now;
        return f;
    }

    void set_active(bool a) override
    {
        if (active_.exchange(a) != a)
            shared_->wake();
    }

    void key(int code, bool pressed) override
    {
        std::lock_guard<std::mutex> lk(shared_->m);
        if (shared_->keys.size() < 128)
            shared_->keys.push_back({code, pressed});
        shared_->wake();
    }

    bool has_window() const override { return window_; }
    int width() const override { return w_; }
    int height() const override { return h_; }
    std::string socket_path() const override { return path_; }

private:
    // ---- host thread -----------------------------------------------------

    void run()
    {
        wl_event_loop *loop = wl_display_get_event_loop(dpy_);
        while (!stop_) {
            wl_event_loop_dispatch(loop, 100);
            wl_display_flush_clients(dpy_);
        }
    }

    static int on_wake(int fd, uint32_t, void *data)
    {
        uint64_t n;
        if (::read(fd, &n, sizeof n) < 0) {
        }
        auto *h = static_cast<Host *>(data);
        std::vector<std::shared_ptr<DmaBuf>> rel;
        std::vector<std::pair<int, bool>> keys;
        {
            std::lock_guard<std::mutex> lk(h->shared_->m);
            rel.swap(h->shared_->release);
            keys.swap(h->shared_->keys);
        }
        for (auto &b : rel)
            if (b->alive && b->res)
                wl_buffer_send_release(b->res);
        for (auto &[code, down] : keys)
            h->send_key(code, down);
        if (h->active_ != h->was_active_) { // pace at once on a change
            h->was_active_ = h->active_;
            wl_event_source_timer_update(h->timer_, 1);
            if (h->active_)
                h->refocus();
        }
        return 0;
    }

    // Frame callbacks: Kodi draws when told its last frame is done.
    static int on_tick(void *data)
    {
        auto *h = static_cast<Host *>(data);
        const uint32_t t = now_ms();
        std::vector<wl_resource *> armed;
        armed.swap(h->armed_);
        for (wl_resource *cb : armed)
            if (h->callbacks_.count(cb)) {
                wl_callback_send_done(cb, t);
                wl_resource_destroy(cb);
            }
        wl_event_source_timer_update(h->timer_, h->active_ ? 16 : 500);
        return 0;
    }

    // -- keyboard

    void make_keymap()
    {
        xkb_ctx_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_rule_names names{"evdev", "pc105", "us", "", ""};
        xkb_km_ = xkb_ctx_ ? xkb_keymap_new_from_names(xkb_ctx_, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
        if (char *text = xkb_km_ ? xkb_keymap_get_as_string(xkb_km_, XKB_KEYMAP_FORMAT_TEXT_V1) : nullptr) {
            keymap_ = text;
            free(text);
            xkb_state_ = xkb_state_new(xkb_km_); // Shift, Ctrl, Alt, Caps Lock as the keys go by
        } else {
            KLOGW("kodi", "cannot build a keymap (xkeyboard-config missing?): keys will not reach Kodi");
        }
    }

    // The modifier state (Shift, Ctrl, Alt, Caps Lock...) as xkb serialises it.
    struct Mods {
        uint32_t depressed = 0, latched = 0, locked = 0, group = 0;
        bool operator==(const Mods &) const = default;
    };
    Mods mods() const
    {
        if (!xkb_state_)
            return {};
        return {xkb_state_serialize_mods(xkb_state_, XKB_STATE_MODS_DEPRESSED),
                xkb_state_serialize_mods(xkb_state_, XKB_STATE_MODS_LATCHED),
                xkb_state_serialize_mods(xkb_state_, XKB_STATE_MODS_LOCKED),
                xkb_state_serialize_layout(xkb_state_, XKB_STATE_LAYOUT_EFFECTIVE)};
    }
    void send_mods(wl_resource *kb, const Mods &m)
    {
        wl_keyboard_send_modifiers(kb, wl_display_next_serial(dpy_), m.depressed, m.latched, m.locked, m.group);
    }

    void send_keymap(wl_resource *kb)
    {
        if (keymap_.empty())
            return;
        const size_t size = keymap_.size() + 1;
        int fd = memfd_create("kestrel-keymap", MFD_CLOEXEC);
        if (fd >= 0 && ::write(fd, keymap_.c_str(), size) == ssize_t(size))
            wl_keyboard_send_keymap(kb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, uint32_t(size));
        if (fd >= 0)
            ::close(fd);
    }

    void focus(wl_resource *kb)
    {
        if (!focus_ || wl_resource_get_client(kb) != wl_resource_get_client(focus_->res))
            return;
        wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(kb, wl_display_next_serial(dpy_), focus_->res, &keys);
        wl_array_release(&keys);
        send_mods(kb, mods());
    }

    // A key, then the modifiers if it changed them (as compositors do), so
    // Shift+a is "A" and Ctrl/Alt shortcuts work. Kept even without focus, so
    // a Shift held while Kodi's window opens is still known.
    // Kodi's menus are back on screen (after a film): tell Kodi its window is
    // the active one again and give it the keyboard afresh, as a desktop does
    // when you switch back to a window. Kodi hides itself while an external
    // player runs, and without this kept ignoring the keyboard afterwards.
    void refocus()
    {
        if (!focus_)
            return;
        for (wl_resource *kb : keyboards_)
            if (wl_resource_get_client(kb) == wl_resource_get_client(focus_->res)) {
                wl_keyboard_send_leave(kb, wl_display_next_serial(dpy_), focus_->res);
                focus(kb);
            }
        if (focus_->xdg && focus_->xdg->toplevel)
            configure_toplevel(focus_->xdg);
    }

    void send_key(int code, bool down)
    {
        const Mods before = mods();
        if (xkb_state_)
            xkb_state_update_key(xkb_state_, xkb_keycode_t(code + 8), down ? XKB_KEY_DOWN : XKB_KEY_UP);
        const Mods after = mods();
        if (!focus_)
            return;
        for (wl_resource *kb : keyboards_)
            if (wl_resource_get_client(kb) == wl_resource_get_client(focus_->res)) {
                wl_keyboard_send_key(kb, wl_display_next_serial(dpy_), now_ms(), uint32_t(code),
                                     down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
                if (!(after == before))
                    send_mods(kb, after);
            }
    }

    // -- commit: a new picture from Kodi's window

    void commit(Surface *s)
    {
        // Frame callbacks fire on the next tick.
        for (wl_resource *cb : s->pending_cb)
            if (callbacks_.count(cb))
                armed_.push_back(cb);
        s->pending_cb.clear();
        if (!s->buffer_attached)
            return;
        s->buffer_attached = false;
        wl_resource *buf = s->pending_buffer;
        if (s->listening) {
            wl_list_remove(&s->buffer_gone.link);
            s->listening = false;
        }
        s->pending_buffer = nullptr;
        if (!buf)
            return;
        std::shared_ptr<Picture> f;
        if (s->toplevel)
            f = std::make_shared<Picture>();
        if (wl_shm_buffer *shm = wl_shm_buffer_get(buf)) {
            if (f) {
                const ShmLayout layout = shm_layout(wl_shm_buffer_get_format(shm));
                const int w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
                const int32_t stride = wl_shm_buffer_get_stride(shm);
                if (layout.ok && w > 0 && h > 0 && stride >= w * 4) {
                    wl_shm_buffer_begin_access(shm);
                    const auto *p = static_cast<const uint8_t *>(wl_shm_buffer_get_data(shm));
                    f->pixels.assign(p, p + size_t(stride) * size_t(h));
                    wl_shm_buffer_end_access(shm);
                    f->layout = layout;
                    f->stride = uint32_t(stride);
                    f->w = w;
                    f->h = h;
                } else {
                    f.reset();
                }
            }
            wl_buffer_send_release(buf); // copied: Kodi may draw into it again
        } else if (auto *holder = dma_holder(buf)) {
            if (f) {
                f->dma = *holder;
                f->shared = shared_;
                f->w = (*holder)->w;
                f->h = (*holder)->h;
            } else {
                wl_buffer_send_release(buf);
            }
        } else {
            wl_buffer_send_release(buf);
            f.reset();
        }
        if (!f)
            return;
        next_index_++;
        window_ = true;
        if (focus_ != s) { // the window is shown: it gets the keys
            focus_ = s;
            for (wl_resource *kb : keyboards_)
                focus(kb);
        }
        if (f->w != last_w_ || f->h != last_h_) {
            KLOGI("kodi", "Kodi's picture %dx%d (%s)", f->w, f->h, f->dma ? "GPU buffer" : "shared memory");
            last_w_ = f->w;
            last_h_ = f->h;
        }
        std::lock_guard<std::mutex> lk(q_m_);
        while (q_.size() >= 2)
            q_.pop_front(); // the engine fell behind: keep the newest (a GPU buffer goes back to Kodi)
        current_ = f;
        q_.push_back(std::move(f));
        q_cv_.notify_one();
    }

    // -- globals and their requests

    static Host *host_of(wl_resource *r) { return static_cast<Host *>(wl_resource_get_user_data(r)); }
    static void destroy_req(wl_client *, wl_resource *r) { wl_resource_destroy(r); }

    // wl_region: nothing to keep.
    static void region_add(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static constexpr struct wl_region_interface region_impl = {destroy_req, region_add, region_add};

    // wl_surface
    static Surface *surf(wl_resource *r) { return static_cast<Surface *>(wl_resource_get_user_data(r)); }
    static void s_attach(wl_client *, wl_resource *r, wl_resource *buffer, int32_t, int32_t)
    {
        Surface *s = surf(r);
        if (s->listening) {
            wl_list_remove(&s->buffer_gone.link);
            s->listening = false;
        }
        s->pending_buffer = buffer;
        s->buffer_attached = true;
        if (buffer) {
            s->buffer_gone.notify = [](wl_listener *l, void *) {
                Surface *sf = wl_container_of(l, sf, buffer_gone);
                sf->pending_buffer = nullptr;
                wl_list_remove(&l->link);
                sf->listening = false;
            };
            wl_resource_add_destroy_listener(buffer, &s->buffer_gone);
            s->listening = true;
        }
    }
    static void s_damage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void s_frame(wl_client *c, wl_resource *r, uint32_t id)
    {
        Surface *s = surf(r);
        wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
        if (!cb) {
            wl_client_post_no_memory(c);
            return;
        }
        Host *h = s->host;
        wl_resource_set_implementation(cb, nullptr, h, [](wl_resource *res) {
            Host *hh = host_of(res);
            hh->callbacks_.erase(res);
            hh->armed_.erase(std::remove(hh->armed_.begin(), hh->armed_.end(), res), hh->armed_.end());
        });
        h->callbacks_.insert(cb);
        s->pending_cb.push_back(cb);
    }
    static void s_region(wl_client *, wl_resource *, wl_resource *) {}
    static void s_commit(wl_client *, wl_resource *r) { surf(r)->host->commit(surf(r)); }
    static void s_int(wl_client *, wl_resource *, int32_t) {}
    static void s_offset(wl_client *, wl_resource *, int32_t, int32_t) {}
    static constexpr struct wl_surface_interface surface_impl = {destroy_req, s_attach, s_damage, s_frame, s_region,
                                                          s_region, s_commit, s_int, s_int, s_damage, s_offset};
    static void surface_gone(wl_resource *r)
    {
        Surface *s = surf(r);
        if (s->listening)
            wl_list_remove(&s->buffer_gone.link);
        if (s->host->focus_ == s)
            s->host->focus_ = nullptr;
        if (s->xdg)
            s->xdg->surface = nullptr;
        if (s->toplevel) { // Kodi's window is gone (Kodi quit): no picture to repeat
            std::lock_guard<std::mutex> lk(s->host->q_m_);
            s->host->current_.reset();
            s->host->window_ = false;
            KLOGI("kodi", "Kodi's window closed");
        }
        delete s;
    }

    // wl_compositor
    static void c_surface(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        auto *s = new Surface;
        s->host = host_of(r);
        s->res = res;
        wl_resource_set_implementation(res, &surface_impl, s, surface_gone);
    }
    static void c_region(wl_client *c, wl_resource *, uint32_t id)
    {
        wl_resource *res = wl_resource_create(c, &wl_region_interface, 1, id);
        if (res)
            wl_resource_set_implementation(res, &region_impl, nullptr, nullptr);
    }
    static constexpr struct wl_compositor_interface compositor_impl = {c_surface, c_region};
    static void bind_compositor(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        wl_resource *r = wl_resource_create(c, &wl_compositor_interface, int(std::min(version, 4u)), id);
        if (r)
            wl_resource_set_implementation(r, &compositor_impl, data, nullptr);
    }

    // wl_subcompositor: accepted (some clients need it), sub-surfaces are not
    // drawn; Kodi draws everything in its one window.
    static void sub_pos(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void sub_place(wl_client *, wl_resource *, wl_resource *) {}
    static void sub_none(wl_client *, wl_resource *) {}
    static constexpr struct wl_subsurface_interface subsurface_impl = {destroy_req, sub_pos, sub_place, sub_place,
                                                                       sub_none, sub_none};
    static void subc_get(wl_client *c, wl_resource *r, uint32_t id, wl_resource *, wl_resource *)
    {
        wl_resource *res = wl_resource_create(c, &wl_subsurface_interface, wl_resource_get_version(r), id);
        if (res)
            wl_resource_set_implementation(res, &subsurface_impl, nullptr, nullptr);
    }
    static constexpr struct wl_subcompositor_interface subcompositor_impl = {destroy_req, subc_get};
    static void bind_subcompositor(wl_client *c, void *data, uint32_t, uint32_t id)
    {
        wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
        if (r)
            wl_resource_set_implementation(r, &subcompositor_impl, data, nullptr);
    }

    // wl_data_device_manager: no clipboard, but some clients refuse to start
    // without the global.
    static void ds_offer(wl_client *, wl_resource *, const char *) {}
    static void ds_actions(wl_client *, wl_resource *, uint32_t) {}
    static constexpr struct wl_data_source_interface data_source_impl = {ds_offer, destroy_req, ds_actions};
    static void dd_drag(wl_client *, wl_resource *, wl_resource *, wl_resource *, wl_resource *, uint32_t) {}
    static void dd_selection(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
    static constexpr struct wl_data_device_interface data_device_impl = {dd_drag, dd_selection, destroy_req};
    static void ddm_source(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *res = wl_resource_create(c, &wl_data_source_interface, wl_resource_get_version(r), id);
        if (res)
            wl_resource_set_implementation(res, &data_source_impl, nullptr, nullptr);
    }
    static void ddm_device(wl_client *c, wl_resource *r, uint32_t id, wl_resource *)
    {
        wl_resource *res = wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(r), id);
        if (res)
            wl_resource_set_implementation(res, &data_device_impl, nullptr, nullptr);
    }
    static constexpr struct wl_data_device_manager_interface ddm_impl = {ddm_source, ddm_device};
    static void bind_ddm(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, int(std::min(version, 3u)), id);
        if (r)
            wl_resource_set_implementation(r, &ddm_impl, data, nullptr);
    }

    // wl_seat: a keyboard only (pointer and touch resources are inert).
    static void inert_cursor(wl_client *, wl_resource *, uint32_t, wl_resource *, int32_t, int32_t) {}
    static constexpr struct wl_pointer_interface pointer_impl = {inert_cursor, destroy_req};
    static constexpr struct wl_keyboard_interface keyboard_impl = {destroy_req};
    static constexpr struct wl_touch_interface touch_impl = {destroy_req};
    static void seat_pointer(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *p = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
        if (p)
            wl_resource_set_implementation(p, &pointer_impl, nullptr, nullptr);
    }
    static void seat_touch(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *p = wl_resource_create(c, &wl_touch_interface, wl_resource_get_version(r), id);
        if (p)
            wl_resource_set_implementation(p, &touch_impl, nullptr, nullptr);
    }
    static void seat_keyboard(wl_client *c, wl_resource *r, uint32_t id)
    {
        Host *h = host_of(r);
        wl_resource *kb = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
        if (!kb)
            return;
        wl_resource_set_implementation(kb, &keyboard_impl, h, [](wl_resource *res) {
            Host *hh = host_of(res);
            hh->keyboards_.erase(std::remove(hh->keyboards_.begin(), hh->keyboards_.end(), res), hh->keyboards_.end());
        });
        h->keyboards_.push_back(kb);
        h->send_keymap(kb);
        if (wl_resource_get_version(kb) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
            wl_keyboard_send_repeat_info(kb, 25, 600);
        h->focus(kb);
    }
    static constexpr struct wl_seat_interface seat_impl = {seat_pointer, seat_keyboard, seat_touch, destroy_req};
    static void bind_seat(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        wl_resource *r = wl_resource_create(c, &wl_seat_interface, int(std::min(version, 5u)), id);
        if (!r)
            return;
        wl_resource_set_implementation(r, &seat_impl, data, nullptr);
        wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD);
        if (wl_resource_get_version(r) >= WL_SEAT_NAME_SINCE_VERSION)
            wl_seat_send_name(r, "kestrel");
    }

    // wl_output: one mode, Kodi's size at 60 Hz.
    static constexpr struct wl_output_interface output_impl = {destroy_req};
    static void bind_output(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        Host *h = static_cast<Host *>(data);
        wl_resource *r = wl_resource_create(c, &wl_output_interface, int(std::min(version, 3u)), id);
        if (!r)
            return;
        wl_resource_set_implementation(r, &output_impl, h, nullptr);
        wl_output_send_geometry(r, 0, 0, 1600, 900, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Kestrel", "Kodi screen",
                                WL_OUTPUT_TRANSFORM_NORMAL);
        wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, h->w_, h->h_, 60000);
        if (wl_resource_get_version(r) >= WL_OUTPUT_SCALE_SINCE_VERSION)
            wl_output_send_scale(r, 1);
        if (wl_resource_get_version(r) >= WL_OUTPUT_DONE_SINCE_VERSION)
            wl_output_send_done(r);
    }

    // xdg_wm_base: every window is full screen at the host's size.
    static void configure_toplevel(XdgSurface *x)
    {
        wl_array states;
        wl_array_init(&states);
        for (uint32_t st : {uint32_t(XDG_TOPLEVEL_STATE_FULLSCREEN), uint32_t(XDG_TOPLEVEL_STATE_ACTIVATED)}) {
            auto *p = static_cast<uint32_t *>(wl_array_add(&states, sizeof(uint32_t)));
            *p = st;
        }
        xdg_toplevel_send_configure(x->toplevel, x->host->w_, x->host->h_, &states);
        wl_array_release(&states);
        xdg_surface_send_configure(x->res, wl_display_next_serial(x->host->dpy_));
    }
    static XdgSurface *xs(wl_resource *r) { return static_cast<XdgSurface *>(wl_resource_get_user_data(r)); }
    static void t_parent(wl_client *, wl_resource *, wl_resource *) {}
    static void t_str(wl_client *, wl_resource *, const char *) {}
    static void t_menu(wl_client *, wl_resource *, wl_resource *, uint32_t, int32_t, int32_t) {}
    static void t_move(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
    static void t_resize(wl_client *, wl_resource *, wl_resource *, uint32_t, uint32_t) {}
    static void t_size(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void t_reconfigure(wl_client *, wl_resource *r)
    {
        if (XdgSurface *x = xs(r))
            configure_toplevel(x);
    }
    static void t_fullscreen(wl_client *, wl_resource *r, wl_resource *)
    {
        if (XdgSurface *x = xs(r))
            configure_toplevel(x);
    }
    static void t_none(wl_client *, wl_resource *) {}
    static constexpr struct xdg_toplevel_interface toplevel_impl = {
        destroy_req, t_parent,      t_str,        t_str,         t_menu,     t_move, t_resize,
        t_size,      t_size,        t_reconfigure, t_reconfigure, t_fullscreen, t_reconfigure, t_none};

    static void x_toplevel(wl_client *c, wl_resource *r, uint32_t id)
    {
        XdgSurface *x = xs(r);
        wl_resource *t = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
        if (!t)
            return;
        x->toplevel = t;
        wl_resource_set_implementation(t, &toplevel_impl, x, [](wl_resource *res) {
            if (XdgSurface *xx = xs(res)) {
                xx->toplevel = nullptr;
                if (xx->surface)
                    xx->surface->toplevel = false;
            }
        });
        if (x->surface)
            x->surface->toplevel = true; // keyboard focus once it shows its first picture
        KLOGI("kodi", "Kodi's window is open");
        configure_toplevel(x);
    }
    static void popup_grab(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
    static void popup_reposition(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
    static constexpr struct xdg_popup_interface popup_impl = {destroy_req, popup_grab, popup_reposition};
    static void x_popup(wl_client *c, wl_resource *r, uint32_t id, wl_resource *, wl_resource *)
    {
        // Kodi draws its own menus; a popup window is dismissed at once.
        wl_resource *p = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(r), id);
        if (!p)
            return;
        wl_resource_set_implementation(p, &popup_impl, nullptr, nullptr);
        xdg_popup_send_popup_done(p);
    }
    static void x_geometry(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void x_ack(wl_client *, wl_resource *, uint32_t) {}
    static constexpr struct xdg_surface_interface xdg_surface_impl = {destroy_req, x_toplevel, x_popup, x_geometry, x_ack};

    static void pos_int2(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void pos_rect(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void pos_u(wl_client *, wl_resource *, uint32_t) {}
    static void pos_none(wl_client *, wl_resource *) {}
    static constexpr struct xdg_positioner_interface positioner_impl = {destroy_req, pos_int2, pos_rect, pos_u, pos_u,
                                                                 pos_u,       pos_int2, pos_none, pos_int2, pos_u};
    static void wm_positioner(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *p = wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(r), id);
        if (p)
            wl_resource_set_implementation(p, &positioner_impl, nullptr, nullptr);
    }
    static void wm_xdg_surface(wl_client *c, wl_resource *r, uint32_t id, wl_resource *surface)
    {
        wl_resource *res = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
        if (!res)
            return;
        auto *x = new XdgSurface;
        x->host = host_of(r);
        x->surface = surf(surface);
        x->surface->xdg = x;
        x->res = res;
        wl_resource_set_implementation(res, &xdg_surface_impl, x, [](wl_resource *rr) {
            XdgSurface *xx = xs(rr);
            if (xx->toplevel)
                wl_resource_set_user_data(xx->toplevel, nullptr);
            if (xx->surface) {
                xx->surface->xdg = nullptr;
                xx->surface->toplevel = false;
            }
            delete xx;
        });
    }
    static void wm_pong(wl_client *, wl_resource *, uint32_t) {}
    static constexpr struct xdg_wm_base_interface wm_base_impl = {destroy_req, wm_positioner, wm_xdg_surface, wm_pong};
    static void bind_wm_base(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, int(std::min(version, 3u)), id);
        if (r)
            wl_resource_set_implementation(r, &wm_base_impl, data, nullptr);
    }

    // -- linux-dmabuf: GPU buffers from Kodi

    struct Params {
        Host *host = nullptr;
        int fd = -1;
        uint32_t offset = 0, stride = 0;
        uint64_t modifier = 0;
        int planes = 0;
        bool used = false;
        ~Params()
        {
            if (fd >= 0)
                ::close(fd);
        }
    };
    static Params *pr(wl_resource *r) { return static_cast<Params *>(wl_resource_get_user_data(r)); }

    static constexpr struct wl_buffer_interface dma_buffer_impl = {destroy_req};
    static std::shared_ptr<DmaBuf> *dma_holder(wl_resource *buf)
    {
        if (!wl_resource_instance_of(buf, &wl_buffer_interface, &dma_buffer_impl))
            return nullptr;
        return static_cast<std::shared_ptr<DmaBuf> *>(wl_resource_get_user_data(buf));
    }

    static void p_add(wl_client *, wl_resource *r, int32_t fd, uint32_t plane, uint32_t offset, uint32_t stride,
                      uint32_t mod_hi, uint32_t mod_lo)
    {
        Params *p = pr(r);
        p->planes++;
        if (plane != 0 || p->fd >= 0) { // the formats offered have one plane
            ::close(fd);
            return;
        }
        p->fd = fd;
        p->offset = offset;
        p->stride = stride;
        p->modifier = uint64_t(mod_hi) << 32 | mod_lo;
    }

    // Makes the wl_buffer; nullptr (and the params are told) when not usable.
    static wl_resource *make_buffer(wl_client *c, wl_resource *r, uint32_t id, int32_t w, int32_t h, uint32_t format,
                                    uint32_t flags)
    {
        Params *p = pr(r);
        Host *host = p->host;
        if (p->used) {
            wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "params already used");
            return nullptr;
        }
        p->used = true;
        const bool known = std::any_of(host->formats_.begin(), host->formats_.end(),
                                       [&](const auto &f) { return f.first == format && f.second == p->modifier; });
        if (p->fd < 0 || p->planes != 1 || w <= 0 || h <= 0 || !known)
            return nullptr;
        wl_resource *buf = wl_resource_create(c, &wl_buffer_interface, 1, id);
        if (!buf)
            return nullptr;
        auto d = std::make_shared<DmaBuf>();
        d->fd = p->fd;
        p->fd = -1;
        d->offset = p->offset;
        d->stride = p->stride;
        d->format = format;
        d->modifier = p->modifier;
        d->w = w;
        d->h = h;
        d->y_invert = flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT;
        d->res = buf;
        wl_resource_set_implementation(buf, &dma_buffer_impl, new std::shared_ptr<DmaBuf>(d), [](wl_resource *res) {
            auto *holder = static_cast<std::shared_ptr<DmaBuf> *>(wl_resource_get_user_data(res));
            (*holder)->alive = false;
            (*holder)->res = nullptr;
            delete holder;
        });
        return buf;
    }
    static void p_create(wl_client *c, wl_resource *r, int32_t w, int32_t h, uint32_t format, uint32_t flags)
    {
        if (wl_resource *buf = make_buffer(c, r, 0, w, h, format, flags))
            zwp_linux_buffer_params_v1_send_created(r, buf);
        else if (wl_resource_get_client(r))
            zwp_linux_buffer_params_v1_send_failed(r);
    }
    static void p_create_immed(wl_client *c, wl_resource *r, uint32_t id, int32_t w, int32_t h, uint32_t format,
                               uint32_t flags)
    {
        if (!make_buffer(c, r, id, w, h, format, flags))
            wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                   "buffer cannot be used (format, modifier or planes)");
    }
    static constexpr struct zwp_linux_buffer_params_v1_interface params_impl = {destroy_req, p_add, p_create,
                                                                         p_create_immed};

    static constexpr struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {destroy_req};
    void send_feedback(wl_resource *fb)
    {
        zwp_linux_dmabuf_feedback_v1_send_format_table(fb, table_fd_, uint32_t(formats_.size() * 16));
        wl_array dev;
        wl_array_init(&dev);
        *static_cast<dev_t *>(wl_array_add(&dev, sizeof(dev_t))) = render_dev_;
        zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &dev);
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb, &dev);
        wl_array_release(&dev);
        wl_array idx;
        wl_array_init(&idx);
        for (size_t i = 0; i < formats_.size(); i++)
            *static_cast<uint16_t *>(wl_array_add(&idx, sizeof(uint16_t))) = uint16_t(i);
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb, &idx);
        wl_array_release(&idx);
        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb, 0);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
        zwp_linux_dmabuf_feedback_v1_send_done(fb);
    }
    static void d_params(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *p = wl_resource_create(c, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(r), id);
        if (!p)
            return;
        auto *params = new Params;
        params->host = host_of(r);
        wl_resource_set_implementation(p, &params_impl, params, [](wl_resource *res) { delete pr(res); });
    }
    static void d_feedback(wl_client *c, wl_resource *r, uint32_t id)
    {
        wl_resource *fb = wl_resource_create(c, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(r), id);
        if (!fb)
            return;
        wl_resource_set_implementation(fb, &feedback_impl, nullptr, nullptr);
        host_of(r)->send_feedback(fb);
    }
    static void d_surface_feedback(wl_client *c, wl_resource *r, uint32_t id, wl_resource *) { d_feedback(c, r, id); }
    static constexpr struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {destroy_req, d_params, d_feedback,
                                                                  d_surface_feedback};
    static void bind_dmabuf(wl_client *c, void *data, uint32_t version, uint32_t id)
    {
        Host *h = static_cast<Host *>(data);
        wl_resource *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, int(std::min(version, h->dmabuf_ver_)), id);
        if (!r)
            return;
        wl_resource_set_implementation(r, &dmabuf_impl, h, nullptr);
        if (wl_resource_get_version(r) < 4) // older clients learn formats from events
            for (auto &[fmt, mod] : h->formats_)
                zwp_linux_dmabuf_v1_send_modifier(r, fmt, uint32_t(mod >> 32), uint32_t(mod & 0xffffffffu));
    }

    // Formats and modifiers the GPU can import, and its render node.
    void setup_dmabuf(pl_gpu gpu)
    {
        if (!gpu || !(gpu->import_caps.tex & PL_HANDLE_DMA_BUF)) {
            KLOGI("kodi", "the GPU cannot import buffers: Kodi hands over shared memory");
            return;
        }
        for (uint32_t f : {fourcc('X', 'R', '2', '4'), fourcc('A', 'R', '2', '4'), fourcc('X', 'B', '2', '4'),
                           fourcc('A', 'B', '2', '4'), fourcc('X', 'R', '3', '0'), fourcc('A', 'R', '3', '0'),
                           fourcc('X', 'B', '3', '0'), fourcc('A', 'B', '3', '0')}) {
            pl_fmt fmt = pl_find_fourcc(gpu, f);
            if (!fmt || !(fmt->caps & PL_FMT_CAP_SAMPLEABLE))
                continue;
            for (int i = 0; i < fmt->num_modifiers; i++)
                formats_.push_back({f, fmt->modifiers[i]});
        }
        if (formats_.empty()) {
            KLOGI("kodi", "no importable buffer formats: Kodi hands over shared memory");
            return;
        }
        table_fd_ = memfd_create("kestrel-dmabuf-formats", MFD_CLOEXEC);
        for (auto &[fmt, mod] : formats_) {
            struct {
                uint32_t format, pad;
                uint64_t modifier;
            } e{fmt, 0, mod};
            if (::write(table_fd_, &e, sizeof e) != ssize_t(sizeof e)) {
                formats_.clear();
                return;
            }
        }
        render_dev_ = find_render_node(gpu);
        dmabuf_ver_ = render_dev_ ? 4 : 3;
        wl_global_create(dpy_, &zwp_linux_dmabuf_v1_interface, int(dmabuf_ver_), this, bind_dmabuf);
        dmabuf_ = true;
    }

    static dev_t find_render_node(pl_gpu gpu)
    {
        struct stat st{};
        char path[96];
        std::snprintf(path, sizeof path, "/dev/dri/by-path/pci-%04x:%02x:%02x.%u-render", gpu->pci.domain,
                      gpu->pci.bus, gpu->pci.device, gpu->pci.function);
        if ((gpu->pci.bus || gpu->pci.device) && stat(path, &st) == 0)
            return st.st_rdev;
        if (DIR *d = opendir("/dev/dri")) { // no PCI address: the first render node
            while (dirent *e = readdir(d))
                if (std::strncmp(e->d_name, "renderD", 7) == 0 &&
                    stat((std::string("/dev/dri/") + e->d_name).c_str(), &st) == 0) {
                    closedir(d);
                    return st.st_rdev;
                }
            closedir(d);
        }
        return 0;
    }

    std::string path_;
    int w_, h_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> window_{false};
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    // host thread
    wl_display *dpy_ = nullptr;
    wl_event_source *timer_ = nullptr;
    bool was_active_ = false;
    std::set<wl_resource *> callbacks_;
    std::vector<wl_resource *> armed_;
    std::vector<wl_resource *> keyboards_;
    Surface *focus_ = nullptr;
    std::string keymap_;
    xkb_context *xkb_ctx_ = nullptr;
    xkb_keymap *xkb_km_ = nullptr;
    xkb_state *xkb_state_ = nullptr;
    std::vector<std::pair<uint32_t, uint64_t>> formats_;
    int table_fd_ = -1;
    dev_t render_dev_ = 0;
    uint32_t dmabuf_ver_ = 3;
    bool dmabuf_ = false;
    int last_w_ = 0, last_h_ = 0;
    int64_t next_index_ = 0;
    // shared with the engine
    std::mutex q_m_;
    std::condition_variable q_cv_;
    std::deque<std::shared_ptr<Picture>> q_;
    std::shared_ptr<Picture> current_; // the picture on Kodi's screen now
    double last_given_ = 0;
};

// The `kodi` input reading from the host.
class HostSource final : public VideoSource {
public:
    explicit HostSource(std::shared_ptr<KodiHost> host) : host_(std::move(host)) {}
    bool open() override
    {
        info_.live = true;
        info_.width = host_->width();
        info_.height = host_->height();
        info_.fps = 60.0;
        info_.description = "Kodi (hosted)";
        return true;
    }
    SourceInfo info() const override { return info_; }
    std::unique_ptr<SourceFrame> read(int timeout_ms, bool *eof) override
    {
        *eof = false;
        auto f = host_->take_frame(timeout_ms);
        if (f)
            f->index = next_++;
        return f;
    }
    bool send_key(int code, bool pressed) override
    {
        host_->key(code, pressed);
        return true;
    }

private:
    std::shared_ptr<KodiHost> host_;
    SourceInfo info_;
    int64_t next_ = 0;
};

} // namespace

std::shared_ptr<KodiHost> make_kodi_host(const std::string &socket_path, pl_gpu gpu, int width, int height)
{
    auto h = std::make_shared<Host>(socket_path, width, height);
    if (!h->start(gpu))
        return nullptr;
    return h;
}

std::unique_ptr<VideoSource> make_kodi_host_source(std::shared_ptr<KodiHost> host)
{
    return std::make_unique<HostSource>(std::move(host));
}

} // namespace kestrel
