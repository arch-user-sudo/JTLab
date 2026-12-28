#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>
#include <execinfo.h>
#include <linux/input-event-codes.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <gio/gio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <libsoup/soup.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/pod.h>

#include "config.h"
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "ext-workspace-v1-client-protocol.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

static struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct wl_data_device_manager *data_device_mgr;
    struct wl_data_device *data_device;
    struct zwlr_layer_shell_v1 *layer_shell;
    uint32_t layer_shell_version;
    struct xdg_wm_base *xdg_wm_base;
    struct zwlr_foreign_toplevel_manager_v1 *toplevel_mgr;
    struct ext_workspace_manager_v1 *ext_ws_mgr;
    struct zwlr_gamma_control_manager_v1 *gamma_mgr;
    struct zwlr_screencopy_manager_v1 *screencopy_mgr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
    struct zwp_virtual_keyboard_v1 *vk;
    struct ext_image_copy_capture_manager_v1 *ext_capture_mgr;
    struct ext_foreign_toplevel_image_capture_source_manager_v1 *ext_toplevel_capture_mgr;
    struct ext_foreign_toplevel_list_v1 *ext_toplevel_list;
    uint32_t vk_mod_shift, vk_mod_ctrl, vk_mod_alt, vk_mod_super;
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    uint32_t compositor_name, shm_name, seat_name, layer_shell_name;
    uint32_t xdg_wm_base_name;
    uint32_t toplevel_mgr_name, ext_ws_mgr_name, gamma_mgr_name;
    uint32_t screencopy_mgr_name;
    uint32_t vk_mgr_name;
    uint32_t ext_capture_mgr_name;
    uint32_t ext_toplevel_capture_mgr_name;
    uint32_t ext_toplevel_list_name;
    uint32_t data_device_mgr_name;
} g_wl = { 0 };

/* JTLab never requests a cursor of its own: no wl_pointer_set_cursor
 * anywhere, so the compositor's cursor shows over its surfaces. */

struct app_entry {
    char *name;
    char *exec;
    char *icon_name;
    char *desktop_id;
    char *wm_class;
    cairo_surface_t *icon;
    int terminal;
    /* Cached shaped menu-row label, built once and reused on every
     * menu frame/open; rebuilt only when the font generation, the
     * row text width or the ellipsize mode changes (the keys below).
     * Freed with the entry in app_drop/apps_free. */
    PangoLayout *name_layout;
    unsigned layout_gen;
    int layout_width;
    int layout_ellipsize;
};

static struct {
    volatile sig_atomic_t running;  /* written from the signal handler */
    char search[64];
    int *menu_idx;
    int menu_idx_cap;
    int menu_n;
    int menu_sel;
    struct app_entry *apps;
    int n_apps;
    int apps_cap;
    int *pinned;
    int n_pinned;
    int pinned_cap;
    int *mid_pinned;
    int n_mid_pinned;
    int mid_pinned_cap;
    int apps_fd;
    int apps_wd[8];                /* inotify watch descriptors, -1 = none */
    int apps_ndirs;
    char art_url[512];
} g_app = { .running = 1 };

struct pointer_state {
    struct wl_pointer *pointer;
    double x, y;
    uint32_t last_serial;
    struct wl_surface *enter_surface;
    int hover_menu_idx;
    int hover_ctx_idx;
    int hover_mid_pinned_idx;
    int hover_pinned_idx;
    int hover_taskbar_idx;
    int hover_pill;
    int hover_bell;
    int hover_clock;
    int hover_net;
    int hover_audio;
    int hover_tray;
    int hover_ws;
    int hover_tiling;
    int hover_osk;
    int hover_show_desktop;
    int mid_drag_idx;
    int mid_drag_active;
    int mid_drag_moved;
    double mid_drag_start_x;
    double mid_drag_start_y;
    int bar_drag_idx;
    int bar_drag_moved;
    double bar_drag_start_x;
    double bar_drag_start_y;
};

static struct pointer_state g_pointer = {
    .hover_menu_idx = -1,
    .hover_ctx_idx = -1,
    .hover_mid_pinned_idx = -1,
    .hover_pinned_idx = -1,
    .hover_taskbar_idx = -1,
    .hover_tray = -1,
    .hover_ws = 0,
    .mid_drag_idx = -1,
    .bar_drag_idx = -1,
};

struct ctx_menu {
    int open;
    int target_app;
    int n_items;
    double x, y;
};

static struct ctx_menu g_ctx = { 0 };

struct toplevel_entry {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char *app_id;
    char *title;
    int pid;
    cairo_surface_t *icon;
    int activated;
    int fullscreen;
    /* No Wayland protocol exposes focus history. Stamp every 0->1 activation
     * transition with a monotonic counter so the preview panel can order by
     * last focus. Zero means the window has never been seen focused. */
    uint64_t focus_seq;
};

#define MAX_TOPLEVELS 128
static struct toplevel_entry g_toplevels[MAX_TOPLEVELS];
static int g_n_toplevels = 0;
static uint64_t g_toplevel_focus_seq = 0;

struct ext_toplevel_entry {
    struct ext_foreign_toplevel_handle_v1 *handle;
    char *app_id;
    char *title;
    /* Parsed from the identifier ("pid-<pid>-<serial>"): ext-foreign-
     * toplevel-list has no pid event of its own. */
    int pid;
};
static struct ext_toplevel_entry g_ext_toplevels[MAX_TOPLEVELS];
static int g_n_ext_toplevels = 0;

struct shm_pool {
    int fd;
    size_t size;
    void *data;
    struct wl_shm_pool *wl_pool;
    struct wl_buffer *buffer;
    /* Double buffering for animated surfaces: the mapping holds two halves
     * and each half gets its own wl_buffer, so the compositor can keep
     * presenting the previous frame while the next one is drawn. The cairo
     * surface spans both halves and each frame is drawn offset into one of
     * them (surf_half_begin), which keeps every context-keyed cache warm.
     * half == 0 means single-buffered (buffer is the only one used). */
    struct wl_buffer *buffer2;
    size_t half;
    int busy[2];      /* half still held by the compositor */
    int cur;          /* half being drawn / last presented */
};

static void
buffer_release(void *data, struct wl_buffer *wl_buffer)
{
    (void)wl_buffer;
    int *busy = data;
    *busy = 0;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void
shm_pool_cleanup(struct shm_pool *p)
{
    if (p->buffer) { wl_buffer_destroy(p->buffer); p->buffer = NULL; }
    if (p->buffer2) { wl_buffer_destroy(p->buffer2); p->buffer2 = NULL; }
    p->busy[0] = p->busy[1] = 0;
    p->cur = 0;
    p->half = 0;
    if (p->wl_pool) { wl_shm_pool_destroy(p->wl_pool); p->wl_pool = NULL; }
    if (p->data && p->data != MAP_FAILED) { munmap(p->data, p->size); p->data = NULL; }
    if (p->fd >= 0) { close(p->fd); p->fd = -1; }
}

/* Drop just the wl_buffer (the part bound to the surface being torn
 * down), keeping fd, mapping and wl_shm_pool resident for reuse by
 * the next surface. Popup surfaces use this on close so reopening
 * does not repay shm_open/mmap/fault-in on the warm path;
 * shm_pool_cleanup at teardown releases the retained mapping. */
static void
shm_pool_release_buffer(struct shm_pool *p)
{
    if (p->buffer) { wl_buffer_destroy(p->buffer); p->buffer = NULL; }
    if (p->buffer2) { wl_buffer_destroy(p->buffer2); p->buffer2 = NULL; }
    p->busy[0] = p->busy[1] = 0;
    p->cur = 0;
}

static int
shm_pool_init(struct shm_pool *p, size_t size)
{
    shm_pool_cleanup(p);
    p->fd = -1;
    p->data = MAP_FAILED;
    p->wl_pool = NULL;
    p->buffer = NULL;
    p->size = size;

    for (int i = 0; i < 100; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/jtlab-%d-%d", getpid(), i);
        p->fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (p->fd >= 0) {
            shm_unlink(name);
            if (ftruncate(p->fd, (off_t)size) == 0) break;
            close(p->fd);
            p->fd = -1;
        }
    }
    if (p->fd < 0) return -1;

    p->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0);
    if (p->data == MAP_FAILED) {
        /* Leave data NULL, not the MAP_FAILED sentinel: callers that only
         * check "non-NULL" (e.g. the preview frame-ready path) would
         * otherwise wrap an invalid pointer after a failed init. */
        p->data = NULL;
        close(p->fd);
        p->fd = -1;
        return -1;
    }
    p->wl_pool = wl_shm_create_pool(g_wl.shm, p->fd, (int32_t)size);
    if (!p->wl_pool) { shm_pool_cleanup(p); return -1; }
    return 0;
}

/* Reuse a retained pool when it is already mapped at exactly size;
 * otherwise (re)initialize it. Mirror of shm_pool_release_buffer on
 * the allocation side: same-size reopenings keep the resident
 * mapping and only re-wrap it in cairo. */
static int
shm_pool_ensure(struct shm_pool *p, size_t size)
{
    if (p->data && p->data != MAP_FAILED && p->wl_pool &&
        p->size == size) {
        shm_pool_release_buffer(p);
        return 0;
    }
    return shm_pool_init(p, size);
}

static struct wl_buffer *
shm_pool_create_buffer(struct shm_pool *p, int w, int h, int stride, uint32_t fmt)
{
    return wl_shm_pool_create_buffer(p->wl_pool, 0, w, h, stride, fmt);
}

static void
pool_cairo_init(struct shm_pool *pool, cairo_surface_t **sf, cairo_t **cr,
                int phys_w, int phys_h, int stride, int scale)
{
    if (*sf) { cairo_surface_destroy(*sf); *sf = NULL; }
    if (*cr) { cairo_destroy(*cr); *cr = NULL; }
    *sf = cairo_image_surface_create_for_data(pool->data, CAIRO_FORMAT_ARGB32,
                                              phys_w, phys_h, stride);
    if (cairo_surface_status(*sf) != CAIRO_STATUS_SUCCESS) {
        /* An error surface would pass every caller's !cr guard and yield
         * stride 0 at commit time (a compositor protocol error). */
        cairo_surface_destroy(*sf);
        *sf = NULL;
        return;
    }
    *cr = cairo_create(*sf);
    cairo_scale(*cr, scale, scale);
}

/* Double-buffered pools map two halves and the cairo surface spans both.
 * A frame is clipped to its half and translated into it, so all drawing
 * coordinates stay in logical surface space and the cairo_t never changes
 * (context-keyed caches stay warm). Returns a token for surf_half_end();
 * single-buffered pools return 0 and draw straight to the surface. */
static int
surf_half_begin(struct shm_pool *p, cairo_t *cr, int w, int h)
{
    if (!p->half) return 0;
    int half = p->cur ? 0 : 1;   /* alternate away from the last presented */
    if (p->busy[half]) half = 1 - half;
    p->cur = half;
    cairo_save(cr);
    cairo_rectangle(cr, 0, (double)half * h, w, h);
    cairo_clip(cr);
    cairo_translate(cr, 0, (double)half * h);
    return 1;
}

static void
surf_half_end(cairo_t *cr, int token)
{
    if (token) cairo_restore(cr);
}

/* Logical y of the half a frame is drawn into (0 for single buffering). */
static int
shm_pool_draw_y(const struct shm_pool *p, int h)
{
    return p->half ? p->cur * h : 0;
}

struct surf_commit {
    int ready;
    struct wl_surface *surface;
    struct shm_pool *pool;
    cairo_surface_t *cairo;
    int width, height, scale;
    /* Optional logical damage rect. Flyouts that animate only a sub-region
     * (the side sheet, the wallpaper picker) use this so the compositor does
     * not upload the whole full-screen buffer every frame. */
    int damage_valid;
    int damage_x, damage_y, damage_w, damage_h;
    struct wl_callback **frame_cb;
    int *frame_pending;
    const struct wl_callback_listener *listener;
    void *listener_data;
};

static void surf_commit(struct surf_commit *c);
static void surf_frame_pulse(struct wl_surface *surface, struct wl_callback **frame_cb,
                             int *frame_pending, gint64 *since_us,
                             const struct wl_callback_listener *listener, void *data);

/* Opaque handle for an animation ticked on the compositor frame clock. */
typedef struct anim_src AnimSrc;

/* The bar proper and the flyout strip above it are separate layer surfaces.
 * They used to be one tall buffer, which meant opening a flyout reallocated
 * the bar's shm pool and made every flyout animation frame re-upload the full
 * output width. Keeping them apart means the bar's buffer is allocated once at
 * BAR_HEIGHT and never changes, and a flyout frame only touches its own small
 * buffer. The flyout surface is shared by all nine flyouts, which is sound
 * because close_sibling_popups() guarantees only one is ever open. It is
 * created at the incoming panel's height and never resized in place: a
 * shorter panel taking over a taller surface bottom-anchors inside it
 * (bar_y_offset() is the surface height), and only a panel that does not
 * fit recreates it. No popup's height ever moves the bar's top edge. */
/* Common lifecycle state for one xdg-popup surface parented to the bar
 * (flyout strip, launcher menu, on-screen keyboard). The three instances
 * share one implementation of frame callbacks, configure handling, size
 * allocation and teardown; what genuinely differs per surface (drawing,
 * damage policy, open/close behaviour) stays in per-surface functions and
 * the on_* hooks below, wired up in each *_surface_create(). */
struct popup_surface {
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_popup *popup;
    int surf_width, surf_height, surf_configured;
    int req_width, req_height;
    int cfg_width, cfg_height;
    uint32_t reposition_token;
    int dismissed;
    int grabbed;
    struct shm_pool pool;
    cairo_surface_t *cairo;
    cairo_t *cr;
    _Atomic int needs_render;
    struct wl_callback *frame_cb;
    int frame_pending;
    gint64 frame_since_us; /* when the pending callback was requested */
    struct transition *trans;  /* open/close ease state for this surface */
    int *full_damage;          /* set on (re)alloc, read by the commit path */
    void (*on_xdg_configure)(struct popup_surface *ps);
    void (*on_popup_done)(struct popup_surface *ps);
    void (*on_free)(struct popup_surface *ps);
};

struct bar {
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    int width, height, scale, configured;

    /* Fullscreen autohide: while a toplevel is fullscreen the compositor
     * hides the TOP layer the bar normally lives on. An invisible OVERLAY
     * strip at the bottom edge (fs_strip_*) catches the pointer first;
     * hovering it promotes the bar to OVERLAY above the fullscreen window
     * (fs_revealed) until the pointer leaves the bar and its popups. */
    int fs_any;
    int fs_revealed;
    guint fs_hide_timer;
    struct wl_surface *fs_strip_surface;
    struct zwlr_layer_surface_v1 *fs_strip_layer;
    struct shm_pool fs_strip_pool;
    int fs_strip_width, fs_strip_height, fs_strip_scale, fs_strip_configured;
    struct shm_pool pool;
    cairo_surface_t *cairo;
    cairo_t *cr;
    _Atomic int needs_render;
    int anim_clock;         /* commit a tiny damage to keep frame callbacks coming */
    struct wl_callback *frame_cb;
    int frame_pending;
    gint64 frame_since_us;  /* when the pending callback was requested */
    int resize_pending;
    int size_dirty;

    struct popup_surface fly_ps;

    int menu_open;
    int menu_height;
    int menu_scroll;
    double menu_anim_px;
    double menu_scroll_target_px;
    AnimSrc *menu_anim_src;
    int mid_scroll;
    double mid_anim_px;
    double mid_scroll_target_px;
    AnimSrc *mid_anim_src;
    int prev_height;

    struct popup_surface menu_ps;

    struct popup_surface osk_ps;
};

static struct bar g_bar = { 0 };

/* The accent follows the current wallpaper. Every accent surface uses this
 * single color; ACCENT_HEX is the fallback until a wallpaper tint is derived. */
struct theme_state {
    unsigned accent;
};

static struct theme_state g_theme = {
    .accent = ACCENT_HEX,
};

static int
theme_clamp_channel(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static void
theme_set_accent(unsigned rgb)
{
    if (g_theme.accent == rgb)
        return;
    g_theme.accent = rgb;
}

/* Bumped by render_request() whenever content (not just a transition's
 * offset) changes. Open-ease snapshots compare against it to know when the
 * cached frame went stale. Atomic: render_request() also runs on the PW
 * thread. */
static _Atomic unsigned g_content_epoch;

static void
render_request(void)
{
    /* No conditional reads of menu_open/osk_popup: this runs on the PW
     * thread too, where those plain fields would race the main thread.
     * Setting the atomic dirty flags unconditionally is harmless -- the
     * render loop only draws a surface when it is actually open. */
    g_bar.needs_render = 1;
    g_bar.fly_ps.needs_render = 1;
    g_bar.menu_ps.needs_render = 1;
    g_bar.osk_ps.needs_render = 1;
    /* Real content changed (not just an ease moving pixels): an open-ease
     * snapshot taken before this point no longer matches and is dropped by
     * the render path. Atomic because this runs on the PW thread too. */
    atomic_fetch_add(&g_content_epoch, 1);
}

/* Input can change what a surface should show mid-ease through flags that
 * are set directly (hover state, button feedback) instead of through
 * render_request(); bump the epoch there as well so an open-ease snapshot
 * is dropped rather than freezing the feedback until the ease ends. */
static void
content_epoch_bump(void)
{
    atomic_fetch_add(&g_content_epoch, 1);
}

/* What a hover is over. A tagged value rather than a bare index, so a
 * pinned app and a taskbar group cannot be mistaken for each other and no
 * index range is reserved. The power-menu tooltip reuses the type with
 * HOVER_POWER. */
enum hover_kind {
    HOVER_NONE = 0,
    HOVER_PINNED,
    HOVER_GROUP,
    HOVER_POWER,
};

struct hover_target {
    enum hover_kind kind;
    int index;
};

static const struct hover_target hover_none = { HOVER_NONE, -1 };

static int
hover_target_eq(struct hover_target a, struct hover_target b)
{
    if (a.kind != b.kind) return 0;
    return a.kind == HOVER_NONE || a.index == b.index;
}

/* A negative index always means "nothing hovered", so callers can pass the
 * raw hit-test result without special-casing misses. */
static struct hover_target
hover_make(enum hover_kind kind, int index)
{
    return index < 0 ? hover_none : (struct hover_target){ kind, index };
}

struct hover_delay {
    struct hover_target target;
    int shown;
    guint timer;            /* delayed show, still a real GLib timeout */
    AnimSrc *anim_src;      /* 150ms reveal, ticked on the frame clock */
    _Atomic int *needs_render; /* surface this tooltip is drawn on */
    int64_t show_us;
    /* Optional: consume the target instead of showing a tooltip. Returns
     * nonzero when it handled the hover (e.g. opened a preview popup). */
    int (*fire)(struct hover_target target);
};

static int bar_app_tip_fire(struct hover_target target);

struct power_menu {
    int hover;
    struct hover_delay tip;
};

static struct power_menu g_pmenu = {
    .hover = -1,
    .tip = { .target = { HOVER_NONE, -1 }, .needs_render = &g_bar.menu_ps.needs_render },
};
static struct hover_delay g_bar_app_tip = {
    .target = { HOVER_NONE, -1 },
    .needs_render = &g_bar.fly_ps.needs_render,
    .fire = bar_app_tip_fire,
};

struct sys_stats {
    char player_bus[128];
    char track[160];
    char artist[160];
    char album[160];
    char track_id[256];
    char art_path[512];
    cairo_surface_t *art;
    char status[16];
    guint props_sig;
    guint owner_sig;
    uint32_t mpris_gen;           /* bumped on player change; stale replies ignored */
    int mpris_fetch_pending;      /* a GetAll call is in flight */
    int mpris_discover_pending;   /* a ListNames call is in flight */
    int64_t last_refresh_ms;
};

static struct sys_stats g_sys = { 0 };

struct bar_item {
    double x, w;
};

#define MAX_TASKBAR_GROUPS 256
#define MAX_WINDOWS_PER_GROUP 64

struct taskbar_group {
    double x, w;
    int n_windows;
    int windows[MAX_WINDOWS_PER_GROUP];
};

#define PW_MAX_DEVICES 32

struct audio_snap_item {
    char desc[160];
    int is_sink;
    int is_default;
    int dev_idx;
    uint32_t id;                 /* PW node id: stable across array shifts */
};

struct audio_snapshot {
    int n_items;                 /* entries actually filled in items[] */
    int n_sinks, n_sources;
    float sink_volume, source_volume;
    int sink_muted, source_muted;
    int has_value;
    struct audio_snap_item items[PW_MAX_DEVICES];
};

static struct {
    int sys_fd;
    struct bar_item pl[256];
    int n_pl;
    struct taskbar_group taskbar_groups[MAX_TASKBAR_GROUPS];
    int n_taskbar_groups;
    int64_t resize_at_ms;
    int64_t last_motion_at_ms;
    char time_str[24];
    int net_status;
    int audio_present;
    struct audio_snapshot vol_snap;
} g_box = { .sys_fd = -1 };

enum { GPOPUP_LIST = 0, GPOPUP_PREVIEW = 1 };

/* Live-capture state for one group-preview card slot (or one entry of
 * the background preload cache below). */
struct gpopup_preview {
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    struct shm_pool pool;
    uint32_t width, height;
    uint32_t shm_format;
    uint32_t buf_width, buf_height, buf_format;  /* dims the pool buffer
                                                    was actually created with */
    cairo_surface_t *surface;
    int pending;
    int failed;
    guint recapture_id;
    int ext_idx;
    struct ext_foreign_toplevel_handle_v1 *ext_handle;
    int preload;              /* cache-owned capture, not a popup slot */
    cairo_surface_t *thumb;   /* downscaled cache copy (preload only) */
    int64_t thumb_at_ms;
    int preload_tries;
    double anim_dx;
    double anim_dx_start;
};

/* Persistent downscaled preview cache, keyed by ext-toplevel handle.
 * Entries are captured in the background while no panel is open, so the
 * grouped/all-windows preview can draw a thumbnail on its first animated
 * frame instead of a blank placeholder while the compositor capture
 * session spins up. Only the thumbnail copy is retained; the full-size
 * capture buffer is released as soon as the copy is made. */
static struct gpopup_preview *g_preview_cache[MAX_TOPLEVELS];


struct group_popup {
    int open;
    int mode;
    int windows[MAX_WINDOWS_PER_GROUP];
    int n_windows;
    double x, y;
    int w, h;
    double scroll;      /* horizontal scroll offset in px, preview mode */
    double scroll_max;
    int hover_idx;
    int hover_close;
    int focus_on_leave_idx;
    /* Opened by hovering an app icon (not a click): takes no xdg_popup grab
     * and goes away once the pointer leaves the bar and the popup. hover_src
     * is the bar target that opened it. */
    int hover_opened;
    struct hover_target hover_src;
    guint hover_close_timer;
    struct gpopup_preview *previews[MAX_WINDOWS_PER_GROUP];
    double anim_x, anim_w, anim_h, anim_scroll;
    double anim_target_x, anim_target_w, anim_target_h, anim_target_scroll;
    double anim_start_x, anim_start_w, anim_start_h, anim_start_scroll;
    gint64 anim_start_us;
    gint64 anim_last_us;      /* previous advance, virtual clock */
    double anim_elapsed_s;   /* clamped accumulated elapsed seconds */
    int animating;
    AnimSrc *anim_src;
    int scroll_drag;
    double scroll_drag_off;
};

#define GPOPUP_PREVIEW_CARD_W 180
#define GPOPUP_PREVIEW_CARD_H 120
#define GPOPUP_PREVIEW_ICON 48
#define GPOPUP_PREVIEW_GAP 8

static struct group_popup g_gpopup = { .hover_src = { HOVER_NONE, -1 } };

struct close_popup {
    int open;
    int window_idx;
    int app_idx;
    int n_items;
    int hover;
    double x, y;
    double w, h;
};

static struct close_popup g_cpop = { 0 };

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* glibc keeps freed heap pages in its free lists instead of handing them back
 * to the kernel.  A wallpaper or album-art image is large enough that those
 * pages dominate RSS long after the image is gone, so ask the allocator to
 * return them as soon as an image is destroyed. */
static void
heap_return_pages(void)
{
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

static int
popup_coords_safe(uint32_t event_time)
{
    (void)event_time;
    if (g_bar.resize_pending) return 0;
    if (g_box.last_motion_at_ms <= g_box.resize_at_ms) return 0;
    return 1;
}

static void
time_now(char *buf, size_t n)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%I:%M %p", &tm);
}

#define clampd(v, lo, hi) \
    ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))

#define SURFACE_CLEAR(p) do { \
    if (p) { cairo_surface_destroy(p); (p) = NULL; } \
} while (0)

#define GOBJ_CLEAR(p) do { \
    if (p) { g_object_unref(p); (p) = NULL; } \
} while (0)

/* Shared interface font, read from /etc/jt/fonts.conf. The FONT_FAMILY value
 * in config.h is only the fallback when the file is missing or empty. */
static char g_font_family[128] = FONT_FAMILY;

/* Bumped whenever the family changes so every Pango description and measured
 * width that bakes in the family is rebuilt on the next use. */
static unsigned g_font_gen;

static PangoFontDescription *
font_desc_new(double pt)
{
    PangoFontDescription *fd = pango_font_description_from_string(g_font_family);
    pango_font_description_set_absolute_size(fd, pt * PANGO_SCALE);
    return fd;
}

static void
layout_set_font_size(PangoLayout *pl, double pt)
{
    PangoFontDescription *fd = font_desc_new(pt);
    pango_layout_set_font_description(pl, fd);
    pango_font_description_free(fd);
}

/* Cached Pango description, rebuilt whenever the configured family changes.
 * The caller owns the two static slots that hold the description and the font
 * generation it was built from. */
static PangoFontDescription *
cached_font(PangoFontDescription **slot, unsigned *gen, double pt)
{
    if (*gen != g_font_gen) {
        if (*slot)
            pango_font_description_free(*slot);
        *slot = NULL;
        *gen = g_font_gen;
    }
    if (!*slot)
        *slot = font_desc_new(pt);
    return *slot;
}

/* Explicit Pango font options override anything derived from the target
 * surface, so every glyph renders without antialiasing. */
static void
pango_context_no_antialias(PangoContext *ctx)
{
    cairo_font_options_t *opts = cairo_font_options_create();
    cairo_font_options_set_antialias(opts, CAIRO_ANTIALIAS_NONE);
    pango_cairo_context_set_font_options(ctx, opts);
    cairo_font_options_destroy(opts);
}

static PangoContext *g_pango_ctx;
static PangoLayout *g_clock_layout;
static cairo_t *g_clock_bound_cr;
static char g_clock_prev[24] = "";

/* One shared Pango context for every layout in the bar: created from the
 * first cairo context that needs it, with antialiasing disabled once.
 * Every layout-creating site goes through this. */
static PangoContext *
pango_ctx_get(cairo_t *cr)
{
    if (!g_pango_ctx) {
        g_pango_ctx = pango_cairo_create_context(cr);
        if (g_pango_ctx)
            pango_context_no_antialias(g_pango_ctx);
    }
    return g_pango_ctx;
}

static PangoLayout *
pango_ctx_layout(cairo_t *cr)
{
    if (!pango_ctx_get(cr)) return NULL;
    PangoLayout *pl = pango_layout_new(g_pango_ctx);
    if (!pl) return NULL;
    pango_cairo_update_layout(cr, pl);
    return pl;
}

static PangoLayout *
clock_layout(cairo_t *cr)
{
    if (!pango_ctx_get(cr)) return NULL;
    if (!g_clock_layout) {
        g_clock_layout = pango_layout_new(g_pango_ctx);
        if (!g_clock_layout) return NULL;
        layout_set_font_size(g_clock_layout, FONT_SIZE);
    }
    if (g_clock_bound_cr != cr) {
        pango_cairo_update_layout(cr, g_clock_layout);
        g_clock_bound_cr = cr;
    }
    if (strcmp(g_clock_prev, g_box.time_str) != 0) {
        pango_layout_set_text(g_clock_layout, g_box.time_str, -1);
        snprintf(g_clock_prev, sizeof(g_clock_prev), "%s", g_box.time_str);
    }
    return g_clock_layout;
}

static void
pango_cache_shutdown(void)
{
    g_clear_object(&g_clock_layout);
    g_clock_bound_cr = NULL;
    g_clock_prev[0] = '\0';
    g_clear_object(&g_pango_ctx);
}

/* Text drawn from a fractional origin gets re-hinted by cairo and its stems
 * come out visibly uneven, which reads as broken text. Every text origin goes
 * through this so it lands on a whole pixel; centring maths that divides an odd
 * number by two is off by half a pixel more often than not. */
static double
snap_px(double v)
{
    return round(v);
}

static double
text_width_px(const char *text)
{
    if (!g_bar.cr) return 0;
    PangoLayout *pl = pango_ctx_layout(g_bar.cr);
    if (!pl) return 0;
    layout_set_font_size(pl, FONT_SIZE);
    pango_layout_set_text(pl, text, -1);
    int tw, th;
    pango_layout_get_pixel_size(pl, &tw, &th);
    (void)th;
    g_object_unref(pl);
    return tw;
}

/* One-slot memoizer for text_width_px: each distinct string measured by
 * the layout gets its own cache instance. Recomputed when the text, the
 * bound cairo context, or the font generation changes. */
struct text_width_cache {
    char prev[64];
    double w;
    cairo_t *bound_cr;
    unsigned gen;
};

static double
text_width_cached(struct text_width_cache *c, const char *text)
{
    if (!g_bar.cr) return 0;
    if (c->gen != g_font_gen) {
        c->gen = g_font_gen;
        c->bound_cr = NULL;
        c->prev[0] = '\0';
    }
    if (c->bound_cr != g_bar.cr || strcmp(c->prev, text) != 0) {
        c->w = text_width_px(text);
        snprintf(c->prev, sizeof(c->prev), "%s", text);
        c->bound_cr = g_bar.cr;
    }
    return c->w;
}

static double
time_text_width(void)
{
    /* Measure the string the clock actually draws (kept current by the
     * clock tick) instead of formatting the time again on every query:
     * this runs several times per frame through the x-position helpers. */
    static struct text_width_cache cache;
    return text_width_cached(&cache, g_box.time_str);
}

/* ---------------------------------------------------------------------------
 * Shared profile configuration
 *
 * Both jtsettings and JTLab use ~/.config/jt/profile.config. jtsettings owns
 * the file (the Profile tab writes it); JTLab reads it at startup and whenever
 * jtsettings sends "reload" to the control socket. The values in config.h are
 * only fallbacks for a missing/unreadable file.
 * ------------------------------------------------------------------------- */

static struct {
    char city[96];
    char photo[512];
    double zoom;
    int fahrenheit;
    int has_coords;
    double lat, lon;
} g_profile = {
    .city = WEATHER_CITY,
    .photo = PROFILE_PHOTO,
    .zoom = 1.0,
    .fahrenheit = 0,
    .has_coords = 0,
    .lat = 0.0,
    .lon = 0.0,
};

static char *
profile_trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return s;
}

static void
profile_config_path(char *out, size_t n)
{
    const char *home = getenv("HOME");
    snprintf(out, n, "%s/.config/jt/profile.config",
             (home && home[0]) ? home : "/tmp");
}

static void
profile_config_load(void)
{
    char path[512];
    profile_config_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *s = profile_trim(line);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = profile_trim(s);
        char *val = profile_trim(eq + 1);

        if (!strcmp(key, "weather_location")) {
            if (*val)
                snprintf(g_profile.city, sizeof(g_profile.city), "%s", val);
        } else if (!strcmp(key, "weather_units")) {
            g_profile.fahrenheit = !strcmp(val, "fahrenheit") ||
                                   !strcmp(val, "f") ||
                                   !strcmp(val, "degrees") ||
                                   !strcmp(val, "°f");
        } else if (!strcmp(key, "weather_latitude")) {
            g_profile.lat = strtod(val, NULL);
            g_profile.has_coords = 1;
        } else if (!strcmp(key, "weather_longitude")) {
            g_profile.lon = strtod(val, NULL);
            g_profile.has_coords = 1;
        } else if (!strcmp(key, "profile_photo")) {
            snprintf(g_profile.photo, sizeof(g_profile.photo), "%s", val);
        } else if (!strcmp(key, "profile_zoom")) {
            double z = strtod(val, NULL);
            if (z >= 1.0 && z <= 4.0)
                g_profile.zoom = z;
        }
    }
    fclose(f);

    /* A coordinate pair only makes sense when both halves are present. */
    if (g_profile.has_coords &&
        (g_profile.lat < -90.0 || g_profile.lat > 90.0 ||
         g_profile.lon < -180.0 || g_profile.lon > 180.0))
        g_profile.has_coords = 0;
}

/* ---------------------------------------------------------------------------
 * Shared interface font
 *
 * jtsettings writes /etc/jt/fonts.conf (mode 0666) and asks the bar to reload
 * over the control socket. Accept "font=" or "font_family=", or a bare family
 * name, matching the parser jtsettings uses.
 * ------------------------------------------------------------------------- */

#define FONTS_SYSTEM_CONF "/etc/jt/fonts.conf"

static void
fonts_config_load(void)
{
    FILE *f = fopen(FONTS_SYSTEM_CONF, "r");
    if (!f)
        return;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *s = profile_trim(line);
        if (!*s || *s == '#')
            continue;

        char *eq = strchr(s, '=');
        const char *key = "";
        char *value = s;
        if (eq) {
            *eq = '\0';
            key = profile_trim(s);
            value = profile_trim(eq + 1);
        }
        if (!*value)
            continue;
        if (!*key || !g_ascii_strcasecmp(key, "font") ||
            !g_ascii_strcasecmp(key, "font_family")) {
            snprintf(g_font_family, sizeof(g_font_family), "%s", value);
            break;
        }
    }
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Weather
 *
 * Current conditions live in the bar just outside the left edge of the
 * right-hand status pill; the forecast popup hangs off a click on it. Data
 * comes from Open-Meteo, which needs no API key -- see the WEATHER_* block in
 * config.h.
 * ------------------------------------------------------------------------- */

enum {
    WX_CLEAR, WX_PARTLY, WX_CLOUDY, WX_FOG, WX_DRIZZLE,
    WX_RAIN, WX_SHOWERS, WX_SNOW, WX_STORM, WX_UNKNOWN
};

struct wx_day {
    char name[8];
    int cond;
    double tmax, tmin;
    int rain;
};

#define WX_MAX_DAYS 8

static struct {
    int have;                    /* current conditions are usable */
    int cond;
    double temp;
    double hum, wind;            /* current humidity / wind, shared with the hub */
    char place[64];
    struct wx_day day[WX_MAX_DAYS];
    int n_days;
    time_t fetched;
    time_t retry_at;             /* backoff gate after a failure */
    int pending;                 /* a request is in flight */
    double lat, lon;
    int have_loc;
    unsigned generation;         /* bumps on reload; stale replies are dropped */
    SoupSession *session;
} g_wx;

/* WMO weather interpretation codes, as published by Open-Meteo. */
static int
wx_code_to_cond(int code)
{
    if (code == 0) return WX_CLEAR;
    if (code <= 2) return WX_PARTLY;
    if (code == 3) return WX_CLOUDY;
    if (code <= 48) return WX_FOG;
    if (code <= 57) return WX_DRIZZLE;
    if (code <= 67) return WX_RAIN;
    if (code <= 77) return WX_SNOW;
    if (code <= 82) return WX_SHOWERS;
    if (code <= 86) return WX_SNOW;
    if (code <= 99) return WX_STORM;
    return WX_UNKNOWN;
}

static const char *
wx_cond_label(int cond)
{
    switch (cond) {
    case WX_CLEAR:   return "Clear";
    case WX_PARTLY:  return "Partly cloudy";
    case WX_CLOUDY:  return "Overcast";
    case WX_FOG:     return "Fog";
    case WX_DRIZZLE: return "Drizzle";
    case WX_RAIN:    return "Rain";
    case WX_SHOWERS: return "Showers";
    case WX_SNOW:    return "Snow";
    case WX_STORM:   return "Thunderstorm";
    default:         return "Unknown";
    }
}

/* Stable machine key for the shared cache read by jthub. */
static const char *
wx_cond_key(int cond)
{
    switch (cond) {
    case WX_CLEAR:   return "clear";
    case WX_PARTLY:  return "partly";
    case WX_CLOUDY:  return "cloudy";
    case WX_FOG:     return "fog";
    case WX_DRIZZLE: return "drizzle";
    case WX_RAIN:    return "rain";
    case WX_SHOWERS: return "showers";
    case WX_SNOW:    return "snow";
    case WX_STORM:   return "storm";
    default:         return "unknown";
    }
}

/* Open-Meteo always answers in Celsius; the unit choice is applied when we
 * draw so toggling it in jtsettings never needs a new fetch. */
static double
wx_display_temp(double celsius)
{
    if (g_profile.fahrenheit)
        return celsius * 9.0 / 5.0 + 32.0;
    return celsius;
}

static void
wx_deg_str(double celsius, char *out, size_t n)
{
    double t = wx_display_temp(celsius);
    snprintf(out, n, "%d°", (int)(t < 0 ? t - 0.5 : t + 0.5));
}

/* The bar item reads as a bare temperature; the unit suffix only had room in
 * the removed popup, so keep the glyph to the degree sign here. */
static void
wx_bar_text(char *out, size_t n)
{
    wx_deg_str(g_wx.temp, out, n);
}

static double
wx_text_width(void)
{
    static struct text_width_cache cache;
    char buf[16];
    wx_bar_text(buf, sizeof(buf));
    return text_width_cached(&cache, buf);
}

/* Width of the condition word that follows the temperature. Cached on its own
 * rather than sharing wx_text_width's slot, because the layout asks for both
 * every pass and one shared cache would just re-measure them both each time. */
static double
wx_cond_width(void)
{
    static struct text_width_cache cache;
    return text_width_cached(&cache, wx_cond_label(g_wx.cond));
}

static int
wx_visible(void)
{
    return WEATHER_ENABLED && g_wx.have;
}

static double
wx_width(void)
{
    if (!wx_visible()) return 0;
    return WEATHER_PAD_X * 2 + WEATHER_ICON + WEATHER_ICON_GAP
           + wx_text_width() + WEATHER_ICON_GAP + wx_cond_width();
}

enum { NET_NONE, NET_WIFI, NET_ETHERNET };

static double show_desktop_x(void);

static double
net_icon_x(void)
{
    double bell_sz = NOTIF_ICON_SIZE;
    double bell_left = show_desktop_x() - TRAY_GAP - bell_sz;
    double clock_left = bell_left - TRAY_GAP - time_text_width();
    return clock_left - TRAY_GAP - NOTIF_ICON_SIZE;
}

static int
net_iface_carrier(const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", name);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    char c = 0;
    ssize_t r = read(fd, &c, 1);
    close(fd);
    return r > 0 && c == '1';
}

static void
net_update(void)
{
    int wifi = 0, ether = 0;
    DIR *d = opendir("/sys/class/net");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *n = e->d_name;
        if (n[0] == '.') continue;
        if (strcmp(n, "lo") == 0) continue;
        if (strncmp(n, "veth", 4) == 0 || strncmp(n, "virbr", 5) == 0 ||
            strncmp(n, "docker", 6) == 0 || strncmp(n, "br-", 3) == 0 ||
            strncmp(n, "wg", 2) == 0 || strncmp(n, "tun", 3) == 0 ||
            strncmp(n, "tap", 3) == 0)
            continue;
        if (!net_iface_carrier(n)) continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", n);
        if (access(path, F_OK) == 0)
            wifi = 1;
        else
            ether = 1;
    }
    closedir(d);
    int s = ether ? NET_ETHERNET : (wifi ? NET_WIFI : NET_NONE);
    if (s != g_box.net_status) {
        g_box.net_status = s;
        render_request();
    }
}

static double
audio_icon_x(void)
{
    return net_icon_x() - TRAY_GAP - NOTIF_ICON_SIZE;
}

struct audio_dev {
    uint32_t id;
    struct pw_proxy *proxy;
    struct spa_hook node_listener;
    struct spa_hook proxy_listener;
    float volume;
    int muted;
    int channels;
    int is_sink;
    uint32_t device_id;          /* PW global id of the parent Device, 0 if none */
    int card_profile_device;     /* "card.profile.device": logical device index
                                    matching Route.device, -1 when unknown */
    char name[128];
    char desc[160];
};

/* A PW Device (e.g. an ALSA card) and the routes currently active on it.
 * WirePlumber persists a routed sink/source's volume/mute only when the
 * change arrives as a Device Route param with save=true (its
 * device/state-routes.lua hook -> ~/.local/state/wireplumber/default-routes);
 * setting the node's own Props is lost on restart for such devices. */
#define PW_MAX_HWDEVICES 32
#define PW_MAX_ROUTES 32

struct audio_route {
    int index;                   /* SPA_PARAM_ROUTE_index */
    int direction;               /* SPA_DIRECTION_INPUT/OUTPUT, -1 unknown */
    int device;                  /* SPA_PARAM_ROUTE_device, -1 unknown */
    int profile;                 /* SPA_PARAM_ROUTE_profile, -1 unknown */
    int available;               /* SPA_PARAM_AVAILABILITY_*, -1 unknown */
};

struct audio_hwdev {
    uint32_t id;
    struct pw_proxy *proxy;
    struct spa_hook dev_listener;
    struct spa_hook proxy_listener;
    struct audio_route routes[PW_MAX_ROUTES];
    int n_routes;
};

static struct {
    struct pw_thread_loop *thread_loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook registry_listener;
    struct pw_metadata *metadata;
    uint32_t metadata_id;
    uint32_t metadata_pending_id;      /* replacement announced while the
                                          old metadata is still bound */
    uint32_t metadata_pending_version;
    struct spa_hook metadata_listener;
    _Atomic int dropped_globals;       /* a global was dropped at cap;
                                          triggers a registry replay */
    struct audio_dev devices[PW_MAX_DEVICES];
    struct audio_hwdev hwdevices[PW_MAX_HWDEVICES];
    _Atomic int n_devices;
    _Atomic int n_hwdevices;
    _Atomic int n_sinks, n_sources;
    int sink_idx;
    int source_idx;
    char default_sink_json[512];
    char default_source_json[512];
    _Atomic int default_sink_valid;
    _Atomic int default_source_valid;
    struct spa_hook core_listener;
    _Atomic int connected;
    _Atomic int core_dead;
    _Atomic int pw_inited;
    int loop_started;
    int64_t retry_at_ms;
    int retry_delay_ms;
} g_pw = { 0 };

static void node_event_param(void *data, int seq, uint32_t id, uint32_t index,
                             uint32_t next, const struct spa_pod *param);
static const struct pw_node_events node_events = {
    .version = PW_VERSION_NODE_EVENTS,
    .param = node_event_param,
};

static const struct pw_proxy_events node_proxy_events = {
    .version = PW_VERSION_PROXY_EVENTS,
};

static void device_event_param(void *data, int seq, uint32_t id, uint32_t index,
                               uint32_t next, const struct spa_pod *param);
static const struct pw_device_events device_events = {
    .version = PW_VERSION_DEVICE_EVENTS,
    .param = device_event_param,
};

static const struct pw_proxy_events device_proxy_events = {
    .version = PW_VERSION_PROXY_EVENTS,
};

static int
metadata_event_property(void *data, uint32_t subject, const char *key,
                        const char *type, const char *value)
{
    (void)data; (void)subject; (void)type;
    /* A deleted property arrives with value == NULL and a cleared subject
     * with key == NULL: both must invalidate the cached defaults, or the
     * snapshot keeps matching a device that is no longer default. */
    if (!key) {
        g_pw.default_sink_valid = 0;
        g_pw.default_source_valid = 0;
        g_pw.default_sink_json[0] = '\0';
        g_pw.default_source_json[0] = '\0';
        render_request();
        return 0;
    }
    if (strcmp(key, "default.audio.sink") == 0) {
        if (!value) {
            g_pw.default_sink_valid = 0;
            g_pw.default_sink_json[0] = '\0';
        } else {
            snprintf(g_pw.default_sink_json, sizeof(g_pw.default_sink_json), "%s", value);
            g_pw.default_sink_valid = 1;
        }
        render_request();
    } else if (strcmp(key, "default.audio.source") == 0) {
        if (!value) {
            g_pw.default_source_valid = 0;
            g_pw.default_source_json[0] = '\0';
        } else {
            snprintf(g_pw.default_source_json, sizeof(g_pw.default_source_json), "%s", value);
            g_pw.default_source_valid = 1;
        }
        render_request();
    }
    return 0;
}

static const struct pw_metadata_events metadata_events = {
    .version = PW_VERSION_METADATA_EVENTS,
    .property = metadata_event_property,
};

static void
core_event_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)data; (void)id; (void)seq; (void)res; (void)message;
    g_pw.core_dead = 1;
    render_request();
}

static const struct pw_core_events core_events = {
    .version = PW_VERSION_CORE_EVENTS,
    .error = core_event_error,
};

/* Bind the "default" metadata object. If one is already bound, remember
 * the replacement instead of dropping it: globals arrive in no guaranteed
 * order, and the old object's removal is where the pending id binds. */
static void
pw_bind_metadata(uint32_t id, uint32_t version)
{
    if (g_pw.metadata) {
        if (id != g_pw.metadata_id) {
            g_pw.metadata_pending_id = id;
            g_pw.metadata_pending_version = version;
        }
        return;
    }
    g_pw.metadata = (struct pw_metadata *)pw_registry_bind(
        g_pw.registry, id, PW_TYPE_INTERFACE_Metadata,
        version < PW_VERSION_METADATA ? version : PW_VERSION_METADATA, 0);
    if (g_pw.metadata) {
        g_pw.metadata_id = id;
        spa_zero(g_pw.metadata_listener);
        pw_metadata_add_listener(g_pw.metadata, &g_pw.metadata_listener,
                                 &metadata_events, NULL);
    }
}

static void
registry_event_global(void *data, uint32_t id, uint32_t permissions,
                      const char *type, uint32_t version,
                      const struct spa_dict *props)
{
    (void)data; (void)permissions;

    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        if (!props) return;
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc) return;
        int is_sink;
        if (strcmp(mc, "Audio/Sink") == 0) is_sink = 1;
        else if (strcmp(mc, "Audio/Source") == 0) is_sink = 0;
        else return;

        /* Already bound (registry replay after a cap drop re-announces
         * every global): never double-add. An entry whose first bind
         * failed gets a retry bind here instead of being deduped away. */
        for (int i = 0; i < g_pw.n_devices; i++) {
            if (g_pw.devices[i].id != id) continue;
            struct audio_dev *e = &g_pw.devices[i];
            if (!e->proxy) {
                e->proxy = pw_registry_bind(g_pw.registry, id, type,
                    version < PW_VERSION_NODE ? version : PW_VERSION_NODE, 0);
                if (e->proxy) {
                    spa_zero(e->node_listener);
                    spa_zero(e->proxy_listener);
                    pw_proxy_add_object_listener(e->proxy, &e->node_listener,
                                                 &node_events, e);
                    pw_proxy_add_listener(e->proxy, &e->proxy_listener,
                                          &node_proxy_events, e);
                    uint32_t ids[] = { SPA_PARAM_Props };
                    pw_node_subscribe_params((struct pw_node *)e->proxy, ids, 1);
                }
            }
            return;
        }
        if (g_pw.n_devices >= PW_MAX_DEVICES) {
            g_pw.dropped_globals = 1;
            return;
        }
        struct audio_dev *d = &g_pw.devices[g_pw.n_devices];
        memset(d, 0, sizeof(*d));
        d->id = id;
        d->is_sink = is_sink;
        d->card_profile_device = -1;
        const char *dev_id = spa_dict_lookup(props, PW_KEY_DEVICE_ID);
        if (dev_id)
            d->device_id = (uint32_t)strtoul(dev_id, NULL, 10);
        /* No PW_KEY_* constant for this one; it is the logical device index
         * that SPA_PARAM_ROUTE_device on the parent Device refers to. */
        const char *cpd = spa_dict_lookup(props, "card.profile.device");
        if (cpd)
            d->card_profile_device = (int)strtol(cpd, NULL, 10);

        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        if (!desc) desc = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        if (node_name)
            snprintf(d->name, sizeof(d->name), "%s", node_name);
        else if (desc)
            snprintf(d->name, sizeof(d->name), "%s", desc);
        else
            snprintf(d->name, sizeof(d->name), "node-%u", id);
        char tdesc[160];
        if (desc)
            snprintf(tdesc, sizeof(tdesc), "%s", desc);
        else
            snprintf(tdesc, sizeof(tdesc), "%s", d->name);
        snprintf(d->desc, sizeof(d->desc), "%s", tdesc);

        d->proxy = pw_registry_bind(g_pw.registry, id, type,
                                    version < PW_VERSION_NODE ? version : PW_VERSION_NODE, 0);
        if (d->proxy) {
            spa_zero(d->node_listener);
            spa_zero(d->proxy_listener);
            pw_proxy_add_object_listener(d->proxy, &d->node_listener,
                                         &node_events, d);
            pw_proxy_add_listener(d->proxy, &d->proxy_listener,
                                  &node_proxy_events, d);
            uint32_t ids[] = { SPA_PARAM_Props };
            pw_node_subscribe_params((struct pw_node *)d->proxy, ids, 1);
        }
        g_pw.n_devices++;
        if (is_sink) g_pw.n_sinks++;
        else g_pw.n_sources++;
        render_request();
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
        if (props) {
            const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            if (mc && strcmp(mc, "Audio/Device") != 0) return;
        }
        for (int i = 0; i < g_pw.n_hwdevices; i++) {
            if (g_pw.hwdevices[i].id != id) continue;
            struct audio_hwdev *e = &g_pw.hwdevices[i];
            if (!e->proxy) {
                e->proxy = pw_registry_bind(g_pw.registry, id, type,
                    version < PW_VERSION_DEVICE ? version : PW_VERSION_DEVICE, 0);
                if (e->proxy) {
                    spa_zero(e->dev_listener);
                    spa_zero(e->proxy_listener);
                    pw_device_add_listener((struct pw_device *)e->proxy,
                                           &e->dev_listener, &device_events, e);
                    pw_proxy_add_listener(e->proxy, &e->proxy_listener,
                                          &device_proxy_events, e);
                    uint32_t ids[] = { SPA_PARAM_Route };
                    pw_device_subscribe_params((struct pw_device *)e->proxy, ids, 1);
                    pw_device_enum_params((struct pw_device *)e->proxy, 0,
                                          SPA_PARAM_Route, 0, PW_MAX_ROUTES, NULL);
                }
            }
            return;
        }
        if (g_pw.n_hwdevices >= PW_MAX_HWDEVICES) {
            g_pw.dropped_globals = 1;
            return;
        }
        struct audio_hwdev *hw = &g_pw.hwdevices[g_pw.n_hwdevices];
        memset(hw, 0, sizeof(*hw));
        hw->id = id;
        hw->proxy = pw_registry_bind(g_pw.registry, id, type,
                                     version < PW_VERSION_DEVICE ? version : PW_VERSION_DEVICE, 0);
        if (hw->proxy) {
            spa_zero(hw->dev_listener);
            spa_zero(hw->proxy_listener);
            pw_device_add_listener((struct pw_device *)hw->proxy,
                                   &hw->dev_listener, &device_events, hw);
            pw_proxy_add_listener(hw->proxy, &hw->proxy_listener,
                                  &device_proxy_events, hw);
            uint32_t ids[] = { SPA_PARAM_Route };
            pw_device_subscribe_params((struct pw_device *)hw->proxy, ids, 1);
            /* Snapshot the active routes now; subscribe alone only reports
             * later changes on some servers. */
            pw_device_enum_params((struct pw_device *)hw->proxy, 0,
                                  SPA_PARAM_Route, 0, PW_MAX_ROUTES, NULL);
        }
        g_pw.n_hwdevices++;
        return;
    }

    if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        if (!props) return;
        const char *mn = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (!mn || strcmp(mn, "default") != 0) return;
        pw_bind_metadata(id, version);
        return;
    }
}

static void
registry_event_global_remove(void *data, uint32_t id)
{
    (void)data;
    /* A metadata object can be replaced (e.g. when WirePlumber restarts).
     * Drop the old proxy here instead of leaving a stale pointer that a later
     * pw_disconnect() would destroy a second time. */
    if (g_pw.metadata && g_pw.metadata_id == id) {
        spa_hook_remove(&g_pw.metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)g_pw.metadata);
        g_pw.metadata = NULL;
        g_pw.metadata_id = 0;
        g_pw.default_sink_valid = 0;
        g_pw.default_source_valid = 0;
        /* A replacement announced while this one was still bound binds
         * now; without this it was dropped forever. */
        if (g_pw.metadata_pending_id && g_pw.metadata_pending_id != id) {
            uint32_t pid = g_pw.metadata_pending_id;
            uint32_t pver = g_pw.metadata_pending_version;
            g_pw.metadata_pending_id = 0;
            pw_bind_metadata(pid, pver);
        }
        render_request();
        return;
    }
    /* The pending replacement itself went away before the bound one:
     * forget it, or the bound one's later removal binds a dead id and
     * every future replacement piles up behind that zombie. */
    if (g_pw.metadata_pending_id == id)
        g_pw.metadata_pending_id = 0;
    /* Same array-shift dance as the node removal below: the listeners'
     * data pointers point into g_pw.hwdevices[], so every entry after the
     * removed one must have its hooks dropped before the memmove and
     * re-added against its new address. */
    for (int i = 0; i < g_pw.n_hwdevices; i++) {
        if (g_pw.hwdevices[i].id != id) continue;
        struct audio_hwdev *hw = &g_pw.hwdevices[i];
        int n_after = g_pw.n_hwdevices - i - 1;

        if (hw->proxy) {
            spa_hook_remove(&hw->dev_listener);
            spa_hook_remove(&hw->proxy_listener);
            pw_proxy_destroy(hw->proxy);
            hw->proxy = NULL;
        }
        for (int k = i + 1; k < g_pw.n_hwdevices; k++) {
            struct audio_hwdev *s = &g_pw.hwdevices[k];
            if (s->proxy) {
                spa_hook_remove(&s->dev_listener);
                spa_hook_remove(&s->proxy_listener);
            }
        }
        if (n_after > 0)
            memmove(&g_pw.hwdevices[i], &g_pw.hwdevices[i + 1],
                    (size_t)n_after * sizeof(struct audio_hwdev));
        g_pw.n_hwdevices--;

        for (int k = i; k < g_pw.n_hwdevices; k++) {
            struct audio_hwdev *s = &g_pw.hwdevices[k];
            if (s->proxy) {
                pw_device_add_listener((struct pw_device *)s->proxy,
                                       &s->dev_listener, &device_events, s);
                pw_proxy_add_listener(s->proxy, &s->proxy_listener,
                                      &device_proxy_events, s);
            }
        }
        return;
    }
    for (int i = 0; i < g_pw.n_devices; i++) {
        if (g_pw.devices[i].id != id) continue;
        struct audio_dev *d = &g_pw.devices[i];
        int n_after = g_pw.n_devices - i - 1;

        if (d->proxy) {
            spa_hook_remove(&d->node_listener);
            spa_hook_remove(&d->proxy_listener);
            pw_proxy_destroy(d->proxy);
            d->proxy = NULL;
        }
        if (d->is_sink) g_pw.n_sinks--;
        else g_pw.n_sources--;
        if (g_pw.sink_idx == i) g_pw.sink_idx = -1;
        else if (g_pw.sink_idx > i) g_pw.sink_idx--;
        if (g_pw.source_idx == i) g_pw.source_idx = -1;
        else if (g_pw.source_idx > i) g_pw.source_idx--;

        if (n_after > 0) {
            for (int k = i + 1; k < g_pw.n_devices; k++) {
                struct audio_dev *s = &g_pw.devices[k];
                if (s->proxy) {
                    spa_hook_remove(&s->node_listener);
                    spa_hook_remove(&s->proxy_listener);
                }
            }
        }

        memmove(&g_pw.devices[i], &g_pw.devices[i + 1],
                (size_t)n_after * sizeof(struct audio_dev));
        g_pw.n_devices--;

        for (int k = i; k < g_pw.n_devices; k++) {
            struct audio_dev *s = &g_pw.devices[k];
            if (s->proxy) {
                pw_proxy_add_object_listener(s->proxy, &s->node_listener,
                                             &node_events, s);
                pw_proxy_add_listener(s->proxy, &s->proxy_listener,
                                      &node_proxy_events, s);
            }
        }
        render_request();
        return;
    }
}

static const struct pw_registry_events registry_events = {
    .version = PW_VERSION_REGISTRY_EVENTS,
    .global = registry_event_global,
    .global_remove = registry_event_global_remove,
};

static void
node_event_param(void *data, int seq, uint32_t id, uint32_t index,
                 uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)index; (void)next;

    struct audio_dev *d = data;
    if (!d) return;
    if (id != SPA_PARAM_Props || !param) return;
    if (param->type != SPA_TYPE_Object) return;

    const struct spa_pod_object *obj = (const struct spa_pod_object *)param;
    if (obj->body.type != SPA_TYPE_OBJECT_Props) return;
    if (param->size <= sizeof(struct spa_pod_object_body)) return;

    const uint8_t *body = (const uint8_t *)&obj->body + sizeof(struct spa_pod_object_body);
    uint32_t body_size = (uint32_t)(param->size - sizeof(struct spa_pod_object_body));

    float volumes[64];
    int n_ch = 0;
    int muted = -1;

    uint32_t off = 0;
    while (off + sizeof(struct spa_pod_prop) <= body_size) {
        /* spa pods are 8-byte aligned; the intermediate void pointer keeps
         * -Wcast-align from treating this known-aligned cast as a bug. */
        const void *raw = body + off;
        const struct spa_pod_prop *prop = raw;
        uint32_t prop_size = SPA_POD_PROP_SIZE(prop);
        if (prop_size == 0 || prop_size > body_size - off) break;
        uint32_t padded = (uint32_t)SPA_ROUND_UP_N(prop_size, 8);
        if (padded > body_size - off) break;
        uint32_t value_size = SPA_POD_BODY_SIZE(&prop->value);
        if (value_size > prop_size) { off += padded; continue; }

        if (prop->key == SPA_PROP_channelVolumes && prop->value.type == SPA_TYPE_Array) {
            /* A truncated array pod must not make the subtraction below wrap. */
            if (value_size >= sizeof(struct spa_pod_array_body)) {
                const struct spa_pod_array_body *arr =
                    (const struct spa_pod_array_body *)SPA_POD_BODY(&prop->value);
                uint32_t child_size = arr->child.size;
                if (child_size == sizeof(float)) {
                    const void *data_ptr = (const uint8_t *)arr + sizeof(*arr);
                    uint32_t data_size = value_size - (uint32_t)sizeof(*arr);
                    int avail = (int)(data_size / child_size);
                    n_ch = avail > 64 ? 64 : avail;
                    const float *vol_data = data_ptr;
                    for (int i = 0; i < n_ch; i++)
                        volumes[i] = vol_data[i];
                }
            }
        } else if (prop->key == SPA_PROP_mute && prop->value.type == SPA_TYPE_Bool) {
            if (value_size >= sizeof(uint32_t))
                muted = *(const uint32_t *)SPA_POD_BODY(&prop->value) ? 1 : 0;
        }
        off += padded;
    }

    if (n_ch > 0) {
        float sum = 0;
        for (int i = 0; i < n_ch; i++) sum += volumes[i];
        d->volume = cbrtf(sum / (float)n_ch) * 100.0f;
        d->channels = n_ch;
    }
    if (muted >= 0) d->muted = muted;
    render_request();
}

/* Track the currently active routes on a Device from its SPA_PARAM_Route
 * params. Only the fields the volume/mute setter needs are kept: which
 * route it is (index/direction/device/profile) and its channel count. */
static void
device_event_param(void *data, int seq, uint32_t id, uint32_t index,
                   uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)index; (void)next;

    struct audio_hwdev *hw = data;
    if (!hw || !param) return;
    if (id != SPA_PARAM_Route) return;
    if (param->type != SPA_TYPE_Object) return;

    const struct spa_pod_object *obj = (const struct spa_pod_object *)param;
    if (obj->body.type != SPA_TYPE_OBJECT_ParamRoute) return;
    if (param->size <= sizeof(struct spa_pod_object_body)) return;

    const uint8_t *body = (const uint8_t *)&obj->body + sizeof(struct spa_pod_object_body);
    uint32_t body_size = (uint32_t)(param->size - sizeof(struct spa_pod_object_body));

    int r_index = -1, r_direction = -1, r_device = -1, r_profile = -1;
    int r_available = -1;

    uint32_t off = 0;
    while (off + sizeof(struct spa_pod_prop) <= body_size) {
        const void *raw = body + off;
        const struct spa_pod_prop *prop = raw;
        uint32_t prop_size = SPA_POD_PROP_SIZE(prop);
        if (prop_size == 0 || prop_size > body_size - off) break;
        uint32_t padded = (uint32_t)SPA_ROUND_UP_N(prop_size, 8);
        if (padded > body_size - off) break;
        uint32_t value_size = SPA_POD_BODY_SIZE(&prop->value);
        if (value_size > prop_size) { off += padded; continue; }

        if ((prop->key == SPA_PARAM_ROUTE_index ||
             prop->key == SPA_PARAM_ROUTE_direction ||
             prop->key == SPA_PARAM_ROUTE_device ||
             prop->key == SPA_PARAM_ROUTE_available ||
             prop->key == SPA_PARAM_ROUTE_profile) &&
            (prop->value.type == SPA_TYPE_Int || prop->value.type == SPA_TYPE_Id)) {
            if (value_size >= sizeof(uint32_t)) {
                int v = (int)*(const uint32_t *)SPA_POD_BODY(&prop->value);
                if (prop->key == SPA_PARAM_ROUTE_index) r_index = v;
                else if (prop->key == SPA_PARAM_ROUTE_direction) r_direction = v;
                else if (prop->key == SPA_PARAM_ROUTE_device) r_device = v;
                else if (prop->key == SPA_PARAM_ROUTE_available) r_available = v;
                else r_profile = v;
            }
        }
        off += padded;
    }

    if (r_index < 0) return;

    struct audio_route *r = NULL;
    for (int i = 0; i < hw->n_routes; i++) {
        if (hw->routes[i].index == r_index) {
            r = &hw->routes[i];
            break;
        }
    }
    if (!r) {
        if (hw->n_routes >= PW_MAX_ROUTES) return;
        r = &hw->routes[hw->n_routes++];
        r->index = r_index;
        r->direction = -1;
        r->device = -1;
        r->profile = -1;
        r->available = -1;
    }
    if (r_direction >= 0) r->direction = r_direction;
    if (r_device >= 0) r->device = r_device;
    if (r_profile >= 0) r->profile = r_profile;
    if (r_available >= 0) r->available = r_available;
    render_request();
}

static void
extract_json_name(const char *json, char *out, size_t outsz)
{
    out[0] = '\0';
    if (!json) return;
    const char *p = strstr(json, "\"name\"");
    if (!p) { snprintf(out, outsz, "%s", json); return; }
    const char *q = strchr(p + 6, ':');
    if (!q) return;
    q++;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '"') { snprintf(out, outsz, "%s", json); return; }
    q++;
    size_t n = 0;
    while (*q && *q != '"' && n + 1 < outsz) out[n++] = *q++;
    out[n] = '\0';
}

static void
audio_snapshot(struct audio_snapshot *snap)
{
    memset(snap, 0, sizeof(*snap));
    if (!g_pw.thread_loop) return;

    pw_thread_loop_lock(g_pw.thread_loop);

    snap->n_sinks = g_pw.n_sinks;
    snap->n_sources = g_pw.n_sources;

    char default_sink[256], default_source[256];
    if (g_pw.default_sink_valid)
        extract_json_name(g_pw.default_sink_json, default_sink, sizeof(default_sink));
    else
        default_sink[0] = '\0';
    if (g_pw.default_source_valid)
        extract_json_name(g_pw.default_source_json, default_source, sizeof(default_source));
    else
        default_source[0] = '\0';

    int best_sink = -1, best_source = -1;
    for (int i = 0; i < g_pw.n_devices; i++) {
        struct audio_dev *d = &g_pw.devices[i];
        struct audio_snap_item *it = &snap->items[i];
        snprintf(it->desc, sizeof(it->desc), "%s", d->desc);
        it->is_sink = d->is_sink;
        it->dev_idx = i;
        it->id = d->id;
        if (d->is_sink && default_sink[0] && strcmp(default_sink, d->name) == 0) {
            it->is_default = 1;
            if (best_sink < 0) best_sink = i;
        } else if (!d->is_sink && default_source[0] && strcmp(default_source, d->name) == 0) {
            it->is_default = 1;
            if (best_source < 0) best_source = i;
        }
    }
    snap->n_items = g_pw.n_devices;
    if (best_sink < 0)
        for (int i = 0; i < g_pw.n_devices; i++)
            if (g_pw.devices[i].is_sink) { best_sink = i; break; }
    if (best_source < 0)
        for (int i = 0; i < g_pw.n_devices; i++)
            if (!g_pw.devices[i].is_sink) { best_source = i; break; }

    g_pw.sink_idx = best_sink;
    g_pw.source_idx = best_source;

    if (best_sink >= 0) {
        snap->sink_volume = g_pw.devices[best_sink].volume;
        snap->sink_muted = g_pw.devices[best_sink].muted;
    }
    if (best_source >= 0) {
        snap->source_volume = g_pw.devices[best_source].volume;
        snap->source_muted = g_pw.devices[best_source].muted;
    }
    snap->has_value = (best_sink >= 0 || best_source >= 0);

    pw_thread_loop_unlock(g_pw.thread_loop);
}

static void pw_disconnect(void);

static void
pw_drop_core(void)
{
    if (g_pw.registry) {
        spa_hook_remove(&g_pw.registry_listener);
        pw_proxy_destroy((struct pw_proxy *)g_pw.registry);
        g_pw.registry = NULL;
    }
    if (g_pw.core) {
        spa_hook_remove(&g_pw.core_listener);
        pw_core_disconnect(g_pw.core);
        g_pw.core = NULL;
    }
}

static void
pw_connect(void)
{
    if (g_pw.connected && !g_pw.core_dead) return;

    if (!g_pw.thread_loop) {
        if (!g_pw.pw_inited) {
            pw_init(NULL, NULL);
            g_pw.pw_inited = 1;
        }
        g_pw.thread_loop = pw_thread_loop_new("jtlab", NULL);
        if (!g_pw.thread_loop) return;
        g_pw.context = pw_context_new(pw_thread_loop_get_loop(g_pw.thread_loop),
                                      NULL, 0);
        if (!g_pw.context) {
            pw_thread_loop_destroy(g_pw.thread_loop);
            g_pw.thread_loop = NULL;
            return;
        }
        if (pw_thread_loop_start(g_pw.thread_loop) != 0) {
            pw_context_destroy(g_pw.context);
            pw_thread_loop_destroy(g_pw.thread_loop);
            g_pw.thread_loop = NULL;
            g_pw.context = NULL;
            return;
        }
        g_pw.loop_started = 1;
    }

    pw_thread_loop_lock(g_pw.thread_loop);

    g_pw.connected = 0;

    g_pw.core = pw_context_connect(g_pw.context, NULL, 0);
    if (g_pw.core) {
        spa_zero(g_pw.core_listener);
        pw_core_add_listener(g_pw.core, &g_pw.core_listener, &core_events, NULL);
        g_pw.core_dead = 0;

        g_pw.registry = pw_core_get_registry(g_pw.core, PW_VERSION_REGISTRY, 0);
        if (g_pw.registry) {
            spa_zero(g_pw.registry_listener);
            pw_registry_add_listener(g_pw.registry, &g_pw.registry_listener,
                                     &registry_events, NULL);
            g_pw.connected = 1;
            g_pw.retry_delay_ms = 250;
        }
    }

    if (!g_pw.connected)
        pw_drop_core();

    pw_thread_loop_unlock(g_pw.thread_loop);
}

static void
pw_disconnect(void)
{
    if (!g_pw.thread_loop) return;

    pw_thread_loop_lock(g_pw.thread_loop);

    for (int i = 0; i < g_pw.n_devices; i++) {
        struct audio_dev *d = &g_pw.devices[i];
        if (d->proxy) {
            spa_hook_remove(&d->node_listener);
            spa_hook_remove(&d->proxy_listener);
            pw_proxy_destroy(d->proxy);
            d->proxy = NULL;
        }
    }
    g_pw.n_devices = 0;
    g_pw.n_sinks = 0;
    g_pw.n_sources = 0;
    g_pw.sink_idx = -1;
    g_pw.source_idx = -1;

    for (int i = 0; i < g_pw.n_hwdevices; i++) {
        struct audio_hwdev *hw = &g_pw.hwdevices[i];
        if (hw->proxy) {
            spa_hook_remove(&hw->dev_listener);
            spa_hook_remove(&hw->proxy_listener);
            pw_proxy_destroy(hw->proxy);
            hw->proxy = NULL;
        }
    }
    g_pw.n_hwdevices = 0;

    if (g_pw.metadata) {
        spa_hook_remove(&g_pw.metadata_listener);
        pw_proxy_destroy((struct pw_proxy *)g_pw.metadata);
        g_pw.metadata = NULL;
        g_pw.metadata_id = 0;
    }
    g_pw.metadata_pending_id = 0;
    g_pw.metadata_pending_version = 0;
    g_pw.dropped_globals = 0;
    pw_drop_core();

    g_pw.default_sink_valid = 0;
    g_pw.default_source_valid = 0;
    g_pw.connected = 0;
    g_pw.core_dead = 0;

    pw_thread_loop_unlock(g_pw.thread_loop);
}

/* Re-create the registry proxy so the server replays every global. Used
 * after a global had to be dropped at cap (see registry_event_global):
 * already-bound objects are deduped by id in the handlers, and the
 * dropped ones bind now that slots have freed. */
static void
pw_registry_replay(void)
{
    pw_thread_loop_lock(g_pw.thread_loop);
    if (g_pw.registry) {
        spa_hook_remove(&g_pw.registry_listener);
        pw_proxy_destroy((struct pw_proxy *)g_pw.registry);
        g_pw.registry = NULL;
    }
    if (g_pw.core) {
        g_pw.registry = pw_core_get_registry(g_pw.core, PW_VERSION_REGISTRY, 0);
        if (g_pw.registry) {
            spa_zero(g_pw.registry_listener);
            pw_registry_add_listener(g_pw.registry, &g_pw.registry_listener,
                                     &registry_events, NULL);
        } else {
            g_pw.core_dead = 1;
        }
    }
    pw_thread_loop_unlock(g_pw.thread_loop);
}

static void
pw_reconnect_check(void)
{
    if (g_pw.connected && !g_pw.core_dead) {
        if (g_pw.dropped_globals) {
            /* Cooldown: if we are genuinely over cap, the replay drops
             * again and re-arms the flag -- don't churn the registry
             * every tick (2 s) forever. */
            static int64_t last_replay = -30000;
            int64_t now = now_ms();
            if (now - last_replay >= 30000) {
                last_replay = now;
                g_pw.dropped_globals = 0;
                pw_registry_replay();
            }
        }
        return;
    }

    int64_t now = now_ms();
    if (now < g_pw.retry_at_ms) return;

    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0]) {
        char path[512];
        snprintf(path, sizeof(path), "%s/pipewire-0", rt);
        if (access(path, F_OK) != 0) {
            g_pw.retry_at_ms = now + 1000;
            return;
        }
    }

    if (g_pw.thread_loop)
        pw_disconnect();

    g_pw.retry_at_ms = now + g_pw.retry_delay_ms;
    g_pw.retry_delay_ms *= 2;
    if (g_pw.retry_delay_ms > 5000) g_pw.retry_delay_ms = 5000;
    pw_connect();
}

static void
pw_shutdown(void)
{
    if (g_pw.thread_loop) {
        if (g_pw.loop_started)
            pw_thread_loop_stop(g_pw.thread_loop);

        pw_disconnect();

        pw_context_destroy(g_pw.context);
        g_pw.context = NULL;
        pw_thread_loop_destroy(g_pw.thread_loop);
        g_pw.thread_loop = NULL;
        g_pw.loop_started = 0;
    }

    if (g_pw.pw_inited) {
        pw_deinit();
        g_pw.pw_inited = 0;
    }
}

/* Defined here, after g_pw: prefers PW's own sink/source counts so
 * PW-only devices (loopback/null sinks, invisible in /proc) count as
 * present; /proc/asound/cards is only the disconnected fallback. */
static void
audio_update(void)
{
    int present = 0;
    /* `connected` flips at registry creation, before any global has
     * arrived: briefly trusting it would blank the icon at startup.
     * Only trust PW counts once they have ever been nonzero. */
    static int pw_seen_audio;
    if (g_pw.n_sinks + g_pw.n_sources > 0)
        pw_seen_audio = 1;
    if (g_pw.connected && pw_seen_audio) {
        present = (g_pw.n_sinks + g_pw.n_sources > 0);
    } else {
        int fd = open("/proc/asound/cards", O_RDONLY);
        if (fd >= 0) {
            char buf[512];
            ssize_t r = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (r > 0) {
                buf[r] = '\0';
                present = (strchr(buf, '[') != NULL);
            }
        }
    }
    if (present != g_box.audio_present) {
        g_box.audio_present = present;
        render_request();
    }
}
#ifdef JTLAB_DEBUG
static int
trace_on(void)
{
    static int v = -1;
    if (v < 0) v = getenv("JTLAB_TRACE") ? 1 : 0;
    return v;
}
#endif

static void
pinned_recalc_layout(void)
{
    g_box.n_pl = 0;
    if (!g_bar.cr || !g_bar.configured) return;

    double px_x = 10 + MENU_PILL_W + PINNED_GAP;
    double px_max_x = g_bar.width - 10;

    for (int i = 0; i < g_app.n_pinned && g_box.n_pl < 256; i++) {
        double item_w = PINNED_ICON + PINNED_SPACING * 2;

        if (px_x + item_w > px_max_x) break;

        g_box.pl[g_box.n_pl].x = px_x;
        g_box.pl[g_box.n_pl].w = item_w;
        g_box.n_pl++;
        px_x += item_w;
    }
}

static void gpopup_close(void);
static void gpopup_hover_close_cancel(void);
static void gpopup_close_window(int idx);
static void cpop_clear_hover(void);
static void cpop_open(int app_idx, int window_idx, double x);
static void cpop_close(void);
static int cpop_hit_test(double px, double py);
static int app_match(const char *desktop_id, const char *app_id);
static int app_matches_id(const struct app_entry *a, const char *app_id);
static int app_index_by_app_id(const char *app_id);
static int windows_of_app(const struct app_entry *a, int *out, int max);
static void notif_dbus_init(void);
static void notif_shutdown(void);
static void center_taskbar_items(void);

static void
toplevel_recalc_layout(void)
{
    g_box.n_taskbar_groups = 0;
    if (!g_bar.cr || !g_bar.configured) return;

    pinned_recalc_layout();

    double x_start = 10 + MENU_PILL_W + PINNED_GAP;
    for (int i = 0; i < g_box.n_pl; i++) {
        double end = g_box.pl[i].x + g_box.pl[i].w;
        if (end > x_start) x_start = end;
    }

    double px_max_x = g_bar.width - 10;

    for (int i = 0; i < g_n_toplevels; i++) {
        const char *app_id = g_toplevels[i].app_id;
        if (!app_id) continue;

        int is_pinned = 0;
        for (int p = 0; p < g_app.n_pinned; p++) {
            if (g_app.pinned[p] < g_app.n_apps &&
                app_matches_id(&g_app.apps[g_app.pinned[p]], app_id)) {
                is_pinned = 1; break;
            }
        }
        if (is_pinned) continue;

        int gidx = -1;
        for (int j = 0; j < g_box.n_taskbar_groups; j++) {
            int first = g_box.taskbar_groups[j].windows[0];
            if (g_toplevels[first].app_id &&
                app_match(g_toplevels[first].app_id, app_id)) {
                gidx = j;
                break;
            }
        }

        if (gidx >= 0) {
            struct taskbar_group *g = &g_box.taskbar_groups[gidx];
            if (g->n_windows < MAX_WINDOWS_PER_GROUP) {
                g->windows[g->n_windows] = i;
                g->n_windows++;
            }
        } else {
            if (g_box.n_taskbar_groups >= MAX_TASKBAR_GROUPS) break;
            double item_w = TASKBAR_ICON + TASKBAR_GAP;
            if (x_start + item_w > px_max_x) break;

            struct taskbar_group *g = &g_box.taskbar_groups[g_box.n_taskbar_groups];
            g->x = x_start;
            g->w = item_w;
            g->n_windows = 1;
            g->windows[0] = i;
            g_box.n_taskbar_groups++;
            x_start += item_w;
        }
    }

    center_taskbar_items();

#ifdef JTLAB_DEBUG
    if (trace_on()) {
        fprintf(stderr, "[trace] recalc w=%d n_pl=%d n_grp=%d |", g_bar.width,
                g_box.n_pl, g_box.n_taskbar_groups);
        for (int i = 0; i < g_box.n_pl && i < 8; i++)
            fprintf(stderr, " P%d=%.0f/%.0f", i, g_box.pl[i].x, g_box.pl[i].w);
        for (int i = 0; i < g_box.n_taskbar_groups && i < 8; i++)
            fprintf(stderr, " G%d=%.0f/%.0f", i, g_box.taskbar_groups[i].x,
                    g_box.taskbar_groups[i].w);
        fputc('\n', stderr);
    }
#endif

    if (g_gpopup.open) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            if (g_gpopup.windows[i] >= g_n_toplevels) { gpopup_close(); break; }
        }
    }
    if (g_cpop.open && g_cpop.window_idx >= g_n_toplevels)
        cpop_close();
}

static double right_cluster_limit(void);
static double wx_x(void);

static void
center_taskbar_items(void)
{
    if (g_box.n_pl == 0 && g_box.n_taskbar_groups == 0) return;

    double avail_center = g_bar.width / 2.0;

    double lmost = 1e9, rmost = -1e9;
    for (int i = 0; i < g_box.n_pl; i++) {
        double x = g_box.pl[i].x, r = x + g_box.pl[i].w;
        if (x < lmost) lmost = x;
        if (r > rmost) rmost = r;
    }
    for (int i = 0; i < g_box.n_taskbar_groups; i++) {
        double x = g_box.taskbar_groups[i].x, r = x + g_box.taskbar_groups[i].w;
        if (x < lmost) lmost = x;
        if (r > rmost) rmost = r;
    }

    double block_center = (lmost + rmost) / 2.0;
    double shift = avail_center - block_center;

    {
        double min_x = 10 + MENU_PILL_W + 4;
        if (lmost + shift < min_x) shift = min_x - lmost;
    }
    {
        /* The weather item lives outside the pill on its left, so when it is
         * showing it becomes the new right-hand bound for the taskbar block. */
        double max_r = wx_visible() ? wx_x() - TRAY_GAP : right_cluster_limit();
        if (rmost + shift > max_r) shift = max_r - rmost;
    }

    for (int i = 0; i < g_box.n_pl; i++)
        g_box.pl[i].x += shift;
    for (int i = 0; i < g_box.n_taskbar_groups; i++)
        g_box.taskbar_groups[i].x += shift;

#ifdef JTLAB_DEBUG
    if (trace_on())
        fprintf(stderr,
                "[trace] center shift=%.1f lmost=%.1f rmost=%.1f max_r=%.1f\n",
                shift, lmost, rmost, right_cluster_limit());
#endif
}

static void bar_draw(struct bar *b);
static void bar_render(struct bar *b);
static void flyout_draw(cairo_t *cr, PangoLayout *pl);
static void flyout_update_size(struct bar *b);
static void osk_surface_create(struct bar *b);
static void osk_surface_destroy(struct bar *b);
static void osk_surface_close(struct bar *b);
static void osk_update_size(struct bar *b);
static void osk_x_anim_stop(void);
static const struct wl_callback_listener frame_listener;
static void bar_update_size(struct bar *b);
static double popup_place_x(double anchor_x, double w, double edge);
static int bar_y_offset(void);
static void popup_reposition_bottom_anchored(void);

/* Bottom-anchor a popup inside the shared flyout strip. Panels anchor to
 * the surface bottom (bar_y_offset() is the surface height while one is
 * mapped), so a small panel drawn at y=0 would float to the top of the
 * screen whenever the surface is taller than it -- a leftover surface from
 * a taller predecessor, or the full-height notification sheet, including
 * while it is sliding closed. Anchoring to the surface bottom keeps it
 * just above the bar, whose top edge is fixed. */
static double
popup_bottom_y(double h)
{
    int strip_h = bar_y_offset();
    double y = (double)strip_h - h;
    return y > 0.0 ? y : 0.0;
}

static void
popup_size_changed(void)
{
    /* Reposition bottom-anchored popups against the current surface height
     * before flyout_update_size() possibly recreates the surface at a new
     * height (the configure handler repositions again once it lands). */
    popup_reposition_bottom_anchored();
    /* A flyout opening or closing no longer resizes the bar -- only the strip
     * above it. The bar's own content is unaffected, so it only needs a repaint
     * when something else already asked for one. */
    if (g_bar.configured)
        flyout_update_size(&g_bar);
}
static void menu_close(struct bar *b);
static void menu_open(struct bar *b);
static int flyout_other_height(void);
static void menu_toggle_ctl(void);
/* Fullscreen autohide (defined with the pointer handlers below): opening
 * the launcher over a fullscreen window also reveals the bar above it,
 * and closing the launcher lets the bar hide again. */
static void fs_reveal_bar(void);
static void fs_hide_schedule(void);
static void fs_set_bar_layer(int overlay);
static void dismiss_for_app_focus(void);
static void ctx_close(void);
static int menu_hit_test(double px, double py);
static int pinned_running(int pinned_idx);
static void sys_tick(void);
static double menu_vert_pad(void);

static void
desktop_file_trim(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == '\n' || s[len-1] == '\r' || s[len-1] == ' '))
        s[--len] = '\0';
}

static void
app_add(const char *name, const char *exec, const char *icon, const char *desktop_id,
        const char *wm_class, int terminal)
{
    if (!name || !name[0] || !exec || !exec[0]) return;
    if (desktop_id && desktop_id[0]) {
        for (int i = 0; i < g_app.n_apps; i++) {
            if (g_app.apps[i].desktop_id &&
                strcmp(g_app.apps[i].desktop_id, desktop_id) == 0)
                return;
        }
    }
    if (g_app.n_apps >= g_app.apps_cap) {
        int new_cap = g_app.apps_cap ? g_app.apps_cap * 2 : 64;
        struct app_entry *new_apps = realloc(g_app.apps, (size_t)new_cap * sizeof(*g_app.apps));
        if (!new_apps) return;
        g_app.apps = new_apps;
        g_app.apps_cap = new_cap;
    }
    /* Build the entry off to the side so an OOM cannot publish a partially
     * initialized record — qsort()/app_compare() would then hit a NULL name. */
    char *s_name = strdup(name);
    char *s_exec = strdup(exec);
    char *s_icon = (icon && icon[0]) ? strdup(icon) : NULL;
    char *s_desktop = (desktop_id && desktop_id[0]) ? strdup(desktop_id) : NULL;
    char *s_wm = (wm_class && wm_class[0]) ? strdup(wm_class) : NULL;
    if (!s_name || !s_exec || ((icon && icon[0]) && !s_icon) ||
        ((desktop_id && desktop_id[0]) && !s_desktop) ||
        ((wm_class && wm_class[0]) && !s_wm)) {
        free(s_name);
        free(s_exec);
        free(s_icon);
        free(s_desktop);
        free(s_wm);
        return;
    }

    struct app_entry *a = &g_app.apps[g_app.n_apps];
    a->name = s_name;
    a->exec = s_exec;
    a->icon_name = s_icon;
    a->desktop_id = s_desktop;
    a->wm_class = s_wm;
    a->icon = NULL;
    a->terminal = terminal;
    /* realloc slots are uninitialized; the layout cache (and its
     * keys) must start empty for the ensure path to trust them. */
    a->name_layout = NULL;
    a->layout_gen = 0;
    a->layout_width = 0;
    a->layout_ellipsize = 0;
    g_app.n_apps++;
}

/* Update an existing entry in place (same desktop_id): inotify reloads
 * re-parse edited .desktop files, and app_add's duplicate check would
 * otherwise discard every change until restart. Returns 1 when the id
 * was found (updated, or kept on OOM) so the caller must not add it
 * again; 0 when there is no such entry. */
static int
app_update(const char *name, const char *exec, const char *icon,
           const char *desktop_id, const char *wm_class, int terminal)
{
    if (!desktop_id || !desktop_id[0] || !name || !name[0] || !exec || !exec[0])
        return 0;
    for (int i = 0; i < g_app.n_apps; i++) {
        struct app_entry *a = &g_app.apps[i];
        if (!a->desktop_id || strcmp(a->desktop_id, desktop_id) != 0)
            continue;
        char *s_name = strdup(name);
        char *s_exec = strdup(exec);
        char *s_icon = (icon && icon[0]) ? strdup(icon) : NULL;
        char *s_wm = (wm_class && wm_class[0]) ? strdup(wm_class) : NULL;
        if (!s_name || !s_exec || ((icon && icon[0]) && !s_icon) ||
            ((wm_class && wm_class[0]) && !s_wm)) {
            free(s_name);
            free(s_exec);
            free(s_icon);
            free(s_wm);
            return 1;
        }
        int icon_changed = (!a->icon_name != !s_icon) ||
            (a->icon_name && s_icon && strcmp(a->icon_name, s_icon) != 0);
        free(a->name);
        free(a->exec);
        free(a->icon_name);
        free(a->wm_class);
        /* The name may have changed: the cached layout still holds
         * the old one, so drop it (rebuilt lazily on next draw). */
        g_clear_object(&a->name_layout);
        a->name = s_name;
        a->exec = s_exec;
        a->icon_name = s_icon;
        a->wm_class = s_wm;
        a->terminal = terminal;
        if (icon_changed && a->icon) {
            /* apps_load_icons() reloads lazily on the next refresh. */
            cairo_surface_destroy(a->icon);
            a->icon = NULL;
        }
        return 1;
    }
    return 0;
}

static int
app_compare(const void *a, const void *b)
{
    return strcasecmp(((const struct app_entry *)a)->name,
                      ((const struct app_entry *)b)->name);
}

static cairo_surface_t *surface_from_pixbuf(GdkPixbuf *pb);

/* SVG icon loader via GdkPixbuf (its SVG loader handles scaling to the
 * requested size), so no separate librsvg dependency is needed. */
static cairo_surface_t *
icon_load_svg(const char *path, int target_size)
{
    GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, target_size,
                                                      target_size, TRUE, NULL);
    if (!pb) return NULL;
    cairo_surface_t *sf = surface_from_pixbuf(pb);
    g_object_unref(pb);
    return sf;
}

static cairo_surface_t *
png_load(const char *path, int target)
{
    cairo_surface_t *sf = cairo_image_surface_create_from_png(path);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    if (target <= 0) return sf;
    int w = cairo_image_surface_get_width(sf);
    int h = cairo_image_surface_get_height(sf);
    if (w <= 0 || h <= 0 || (w <= target && h <= target)) return sf;
    double sc = (double)target / (double)(w > h ? w : h);
    int nw = (int)(w * sc + 0.5);
    int nh = (int)(h * sc + 0.5);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(out);
        return sf;
    }
    cairo_t *cr = cairo_create(out);
    cairo_scale(cr, (double)nw / (double)w, (double)nh / (double)h);
    cairo_set_source_surface(cr, sf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(sf);
    return out;
}

static char g_icon_theme_cfg[128] = {0};

static void
icon_theme_config_load(void)
{
    g_icon_theme_cfg[0] = '\0';
    const char *home = getenv("HOME");
    if (!home || !*home) return;
    char path[512];
    snprintf(path, sizeof path, "%s/.config/jt/appearance.conf", home);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *end = s + strlen(s);
        while (end > s && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = s;
        char *val = eq + 1;
        char *ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = '\0';
        while (*val == ' ' || *val == '\t') val++;
        if (!strcasecmp(key, "icon_theme") && *val) {
            snprintf(g_icon_theme_cfg, sizeof g_icon_theme_cfg, "%s", val);
            break;
        }
    }
    fclose(f);
}

static char *
icon_theme_name(void)
{
    if (g_icon_theme_cfg[0]) return g_icon_theme_cfg;

    static char name[128] = {0};
    if (name[0]) return name;

    const char *config_home = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    char paths[3][512];
    int n = 0;
    if (config_home && config_home[0]) {
        snprintf(paths[n++], sizeof(paths[0]), "%s/gtk-3.0/settings.ini",
                 config_home);
        snprintf(paths[n++], sizeof(paths[0]), "%s/gtk-4.0/settings.ini",
                 config_home);
    } else if (home) {
        snprintf(paths[n++], sizeof(paths[0]),
                 "%s/.config/gtk-3.0/settings.ini", home);
        snprintf(paths[n++], sizeof(paths[0]),
                 "%s/.config/gtk-4.0/settings.ini", home);
    }
    if (home)
        snprintf(paths[n++], sizeof(paths[0]), "%s/.gtkrc-2.0", home);

    for (int i = 0; i < n && !name[0]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '=');
            if (!eq) continue;
            size_t kl = (size_t)(eq - line);
            while (kl > 0 && (line[kl-1] == ' ' || line[kl-1] == '\t')) kl--;
            if (kl == sizeof("gtk-icon-theme-name") - 1 &&
                strncmp(line, "gtk-icon-theme-name", kl) == 0) {
                char *val = eq + 1;
                while (*val == ' ' || *val == '\t') val++;
                size_t vl = strlen(val);
                while (vl > 0 && (val[vl-1] == '\n' || val[vl-1] == '\r' ||
                                  val[vl-1] == ' ' || val[vl-1] == '\t' ||
                                  val[vl-1] == '"'))
                    val[--vl] = '\0';
                while (*val == '"') { memmove(val, val + 1, vl--); }
                if (vl > 0 && vl < sizeof(name))
                    memcpy(name, val, vl + 1);
                break;
            }
        }
        fclose(f);
    }
    return name[0] ? name : NULL;
}

static cairo_surface_t *g_icon_fallback;

static cairo_surface_t *
icon_fallback(void)
{
    if (g_icon_fallback) return g_icon_fallback;
    g_icon_fallback = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 64, 64);
    cairo_t *cr = cairo_create(g_icon_fallback);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
    cairo_arc(cr, 32, 32, 22, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_destroy(cr);
    return g_icon_fallback;
}

struct icon_theme_dir {
    char name[64];
    int size;
    int scale;
    int type;
    int min_size, max_size;
};

static struct icon_theme_dir *
icon_theme_parse_raw(const char *theme_dir, char (*inherits)[64],
                     int *n_inherits, int *n_out)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/index.theme", theme_dir);
    FILE *f = fopen(path, "r");
    if (!f) return NULL;

    char *line = NULL;
    size_t cap = 0;
    int n = 0;
    int in_main = 1;
    int cur = -1;
    *n_inherits = 0;
    struct icon_theme_dir *dirs = NULL;
    while (getline(&line, &cap, f) >= 0) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || !*p || *p == '\n' || *p == '\r') continue;
        if (*p == '[') {
            char *end = strchr(p, ']');
            if (!end) continue;
            *end = '\0';
            if (strcmp(p + 1, "Icon Theme") == 0) {
                in_main = 1;
                cur = -1;
            } else {
                in_main = 0;
                cur = -1;
                for (int i = 0; i < n; i++)
                    if (strcmp(dirs[i].name, p + 1) == 0) { cur = i; break; }
            }
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p, *val = eq + 1;
        char *ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = '\0';
        while (*val == ' ' || *val == '\t') val++;
        char *ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t' ||
                            ve[-1] == '\n' || ve[-1] == '\r')) *--ve = '\0';
        char *qf = val;
        while (*qf == '"' || *qf == ' ') qf++;
        char *qe = val + strlen(val);
        while (qe > qf && (qe[-1] == '"' || qe[-1] == ' ' || qe[-1] == '\t')) qe--;
        *qe = '\0';
        if (qf != val) memmove(val, qf, (size_t)(qe - qf + 1));

        if (in_main) {
            if (strcmp(key, "Directories") == 0) {
                char *tk = val;
                while (tk && *tk) {
                    char *comma = strchr(tk, ',');
                    if (comma) *comma = '\0';
                    char *t = tk;
                    while (*t == ' ' || *t == '\t') t++;
                    char *te = t + strlen(t);
                    while (te > t && (te[-1] == ' ' || te[-1] == '\t')) *--te = '\0';
                    if (*t) {
                        struct icon_theme_dir *nd =
                            realloc(dirs, (size_t)(n + 1) * sizeof(*nd));
                        if (!nd) break;
                        dirs = nd;
                        struct icon_theme_dir *d = &dirs[n++];
                        memset(d, 0, sizeof(*d));
                        d->scale = 1;
                        snprintf(d->name, sizeof(d->name), "%s", t);
                    }
                    tk = comma ? comma + 1 : NULL;
                }
            } else if (strcmp(key, "Inherits") == 0) {
                char *tk = val;
                while (tk && *tk && *n_inherits < 4) {
                    char *comma = strchr(tk, ',');
                    if (comma) *comma = '\0';
                    char *t = tk;
                    while (*t == ' ' || *t == '\t') t++;
                    char *te = t + strlen(t);
                    while (te > t && (te[-1] == ' ' || te[-1] == '\t')) *--te = '\0';
                    if (*t)
                        snprintf(inherits[(*n_inherits)++], 64, "%s", t);
                    tk = comma ? comma + 1 : NULL;
                }
            }
            continue;
        }

        if (cur < 0) continue;
        struct icon_theme_dir *d = &dirs[cur];
        if (strcmp(key, "Size") == 0) d->size = atoi(val);
        else if (strcmp(key, "Scale") == 0) d->scale = atoi(val);
        else if (strcmp(key, "Type") == 0) {
            if (strcmp(val, "Scalable") == 0) d->type = 2;
            else if (strcmp(val, "Threshold") == 0) d->type = 1;
            else d->type = 0;
        } else if (strcmp(key, "MinSize") == 0) d->min_size = atoi(val);
        else if (strcmp(key, "MaxSize") == 0) d->max_size = atoi(val);
    }
    free(line);
    fclose(f);
    *n_out = n;
    return dirs;
}

/* index.theme is parsed once per theme directory and cached: the theme tree
 * does not change while the bar runs, and every icon load used to re-read and
 * re-parse the same handful of files. Callers get their own copy of the dir
 * array (and still free it), exactly like the uncached parser returned. */
#define ICON_THEME_CACHE_MAX 32
struct icon_theme_cache_entry {
    char *dir;
    struct icon_theme_dir *dirs;
    int n_dirs;
    int n_inherits;
    char inherits[4][64];
};
static struct icon_theme_cache_entry g_theme_cache[ICON_THEME_CACHE_MAX];
static int g_theme_cache_n;

static struct icon_theme_dir *
icon_theme_parse(const char *theme_dir, char (*inherits)[64], int *n_inherits,
                 int *n_out)
{
    for (int i = 0; i < g_theme_cache_n; i++) {
        struct icon_theme_cache_entry *e = &g_theme_cache[i];
        if (strcmp(e->dir, theme_dir) != 0) continue;
        *n_inherits = e->n_inherits;
        *n_out = e->n_dirs;
        for (int k = 0; k < e->n_inherits; k++)
            snprintf(inherits[k], 64, "%s", e->inherits[k]);
        if (e->n_dirs == 0) return NULL;
        struct icon_theme_dir *copy =
            malloc((size_t)e->n_dirs * sizeof(*copy));
        if (!copy) return NULL;
        memcpy(copy, e->dirs, (size_t)e->n_dirs * sizeof(*copy));
        return copy;
    }

    struct icon_theme_dir *dirs =
        icon_theme_parse_raw(theme_dir, inherits, n_inherits, n_out);

    if (g_theme_cache_n < ICON_THEME_CACHE_MAX) {
        char *dup = strdup(theme_dir);
        struct icon_theme_dir *cpy = NULL;
        if (*n_out > 0 && dirs) {
            cpy = malloc((size_t)*n_out * sizeof(*cpy));
            if (cpy) memcpy(cpy, dirs, (size_t)*n_out * sizeof(*cpy));
        }
        if (dup && (*n_out == 0 || cpy)) {
            struct icon_theme_cache_entry *e =
                &g_theme_cache[g_theme_cache_n++];
            e->dir = dup;
            e->dirs = cpy;
            e->n_dirs = *n_out;
            e->n_inherits = *n_inherits;
            for (int k = 0; k < *n_inherits; k++)
                memcpy(e->inherits[k], inherits[k], 64);
        } else {
            free(dup);
            free(cpy);
        }
    }
    return dirs;
}

static int icon_index_has(const char *tree, const char *path);

static cairo_surface_t *
icon_theme_search(const char *theme_dir, const struct icon_theme_dir *dirs,
                  int n, const char *base, int target)
{
    for (int prio = 4; prio >= 1; prio--) {
        for (int i = 0; i < n; i++) {
            const struct icon_theme_dir *d = &dirs[i];
            int eff = d->size * (d->scale ? d->scale : 1);
            int p = 0;
            if (d->type == 2) {
                p = 4;
            } else if (d->type == 1) {
                int lo = (d->min_size ? d->min_size : d->size) * (d->scale ? d->scale : 1);
                int hi = (d->max_size ? d->max_size : d->size) * (d->scale ? d->scale : 1);
                if (target >= lo && target <= hi) p = 3;
                else if (eff > target) p = 2;
                else p = 1;
            } else {
                if (eff == target) p = 3;
                else if (eff > target) p = 2;
                else p = 1;
            }
            if (p != prio) continue;

            char path[1024];
            const char *ctx_alt[2][2] = { { d->name, "" }, { NULL, NULL } };
            const char *slash = strchr(d->name, '/');
            char part1[64], part2[64];
            if (slash && slash[1]) {
                size_t l1 = (size_t)(slash - d->name);
                snprintf(part1, sizeof(part1), "%.*s", (int)(l1 > 63 ? 63 : l1), d->name);
                snprintf(part2, sizeof(part2), "%s", slash + 1);
                ctx_alt[1][0] = part2;
                ctx_alt[1][1] = part1;
            }

            for (int v = 0; v < 2; v++) {
                if (!ctx_alt[v][0]) break;
                /* Prefer SVG: it renders crisply at any size (panel pins are 44px). */
                for (int e = 0; e < 2; e++) {
                    int try_svg = (e == 0);
                    /* No empty path component: the index stores canonical
                     * paths without the "//" that open() silently accepts. */
                    if (ctx_alt[v][1][0])
                        snprintf(path, sizeof(path),
                                 "%.400s/%.40s/%.40s/%.200s.%s",
                                 theme_dir, ctx_alt[v][0], ctx_alt[v][1], base,
                                 try_svg ? "svg" : "png");
                    else
                        snprintf(path, sizeof(path),
                                 "%.400s/%.40s/%.200s.%s",
                                 theme_dir, ctx_alt[v][0], base,
                                 try_svg ? "svg" : "png");
                    /* Same existence index the fallback search uses: a miss
                     * costs a hash lookup instead of a failed open+decode.
                     * The search order and every successful load are
                     * unchanged, so the chosen icon cannot change. */
                    if (!icon_index_has(theme_dir, path)) continue;
                    if (try_svg) {
                        cairo_surface_t *sf = icon_load_svg(path, target);
                        if (sf) return sf;
                    } else {
                        cairo_surface_t *sf = png_load(path, target);
                        if (sf) return sf;
                    }
                }
            }
        }
    }
    return NULL;
}

/* Append a theme name to a deduplicated chain, honoring its capacity. Shared
 * by the icon search paths so the ICON_THEME -> config -> fallback ordering
 * and the dedup logic live in one place. */
static void
theme_chain_add(char (*chain)[64], int cap, int *n, const char *name)
{
    if (!name || !name[0] || *n >= cap) return;
    for (int i = 0; i < *n; i++)
        if (strcmp(chain[i], name) == 0) return;
    snprintf(chain[*n], sizeof(chain[0]), "%s", name);
    (*n)++;
}

static cairo_surface_t *
icon_theme_lookup(const char *base, int target, char (*roots)[512], int n_roots)
{
    char chain[8][64];
    int n_chain = 0;
    const char *ordered[] = { ICON_THEME, icon_theme_name(), "hicolor",
                              "default", "plasma", NULL };
    for (int i = 0; ordered[i]; i++)
        theme_chain_add(chain, 8, &n_chain, ordered[i]);

    for (int ci = 0; ci < n_chain; ci++) {
        for (int r = 0; r < n_roots; r++) {
            char dir[600];
            snprintf(dir, sizeof(dir), "%.480s/icons/%.80s", roots[r], chain[ci]);
            char inh[4][64];
            int n_inh = 0, nd = 0;
            struct icon_theme_dir *dirs =
                icon_theme_parse(dir, inh, &n_inh, &nd);
            if (!dirs) continue;
            cairo_surface_t *sf = icon_theme_search(dir, dirs, nd, base, target);
            free(dirs);
            if (sf) return sf;
            for (int k = 0; k < n_inh; k++)
                theme_chain_add(chain, 8, &n_chain, inh[k]);
        }
    }
    return NULL;
}

/* File index for the fallback search below: it probes thousands of candidate
 * paths per icon and almost all of them miss, so each tree is listed once and
 * a miss becomes a hash lookup instead of a failed open. The index only
 * answers "does this path exist" -- the search order and the loads themselves
 * are untouched, so the icon chosen for a name cannot change. */
static GHashTable *g_icon_files;    /* full path -> (gpointer)1 */
static GHashTable *g_icon_indexed;  /* tree dir already walked */

static void
icon_index_tree(const char *tree)
{
    if (!g_icon_indexed)
        g_icon_indexed = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    if (g_hash_table_contains(g_icon_indexed, tree)) return;
    g_hash_table_add(g_icon_indexed, g_strdup(tree));
    if (!g_icon_files)
        g_icon_files = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, NULL);

    GQueue pending = G_QUEUE_INIT;
    g_queue_push_tail(&pending, g_strdup(tree));
    while (!g_queue_is_empty(&pending)) {
        char *cur = g_queue_pop_head(&pending);
        DIR *d = opendir(cur);
        if (!d) {
            g_free(cur);
            continue;
        }
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char *path = g_build_filename(cur, de->d_name, NULL);
            int is_dir = de->d_type == DT_DIR;
            if (de->d_type == DT_UNKNOWN)
                is_dir = g_file_test(path, G_FILE_TEST_IS_DIR);
            if (is_dir)
                g_queue_push_tail(&pending, path);
            else
                g_hash_table_add(g_icon_files, path);
        }
        closedir(d);
        g_free(cur);
    }
}

/* The path is a candidate inside `tree`; index the tree on first probe. */
static int
icon_index_has(const char *tree, const char *path)
{
    icon_index_tree(tree);
    return g_hash_table_contains(g_icon_files, path);
}

static cairo_surface_t *
icon_load(const char *icon_name)
{
    if (!icon_name || !icon_name[0]) return NULL;

    char pathbuf[512];
    if (icon_name[0] == '$') {
        const char *home = getenv("HOME");
        if (home && strncmp(icon_name, "$HOME", 5) == 0) {
            snprintf(pathbuf, sizeof(pathbuf), "%s%s", home, icon_name + 5);
            icon_name = pathbuf;
        }
    }

    if (icon_name[0] == '/') {
        cairo_surface_t *s = png_load(icon_name, 64);
        if (s) return s;
        s = icon_load_svg(icon_name, 64);
        if (s) return s;
        return cairo_surface_reference(icon_fallback());
    }

    char base[256];
    strncpy(base, icon_name, sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    size_t blen = strlen(base);
    if (blen > 4 && strcmp(base + blen - 4, ".png") == 0)
        base[blen - 4] = '\0';

    const char *sizes[] = { "256x256", "128x128", "96x96", "64x64", "48x48",
                            "32x32", "24x24", "22x22", "16x16", "512x512",
                            NULL };
    const char *contexts[] = { "apps", "status", "devices", "actions",
                               "places", "preferences", "categories",
                               "emblems", "mimetypes", NULL };

    char themes[4][64] = {{0}};
    int n_themes = 0;
    const char *ordered[] = { ICON_THEME, icon_theme_name(), "hicolor",
                              "default", "plasma", NULL };
    for (int i = 0; ordered[i]; i++)
        theme_chain_add(themes, 4, &n_themes, ordered[i]);

    char roots[16][512];
    int n_roots = 0;
    const char *data_home = getenv("XDG_DATA_HOME");
    const char *data_dirs = getenv("XDG_DATA_DIRS");
    const char *home = getenv("HOME");

    if (data_home && data_home[0])
        snprintf(roots[n_roots++], sizeof(roots[0]), "%s", data_home);
    else if (home)
        snprintf(roots[n_roots++], sizeof(roots[0]), "%s/.local/share", home);

    if (!data_dirs || !data_dirs[0]) data_dirs = "/usr/local/share:/usr/share";
    char buf[4096];
    strncpy(buf, data_dirs, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    for (char *tok = buf; tok && tok[0] && n_roots < 12; ) {
        char *next = strchr(tok, ':');
        if (next) *next++ = '\0';
        snprintf(roots[n_roots], sizeof(roots[0]), "%.450s", tok);
        n_roots++;
        tok = next;
    }

    if (n_roots < 16)
        snprintf(roots[n_roots++], sizeof(roots[0]),
                 "/var/lib/flatpak/exports/share");
    if (n_roots < 16)
        snprintf(roots[n_roots++], sizeof(roots[0]),
                 "/usr/local/share/flatpak/exports/share");

    {
        /* Use a size large enough for both bar icons (~20px) and menu-panel
         * pinned tiles (~44px) to avoid upscaling tiny rasters. */
        cairo_surface_t *sf = icon_theme_lookup(base, 48, roots, n_roots);
        if (sf) return sf;
    }

    for (int r = 0; r < n_roots; r++) {
        for (int t = 0; t < n_themes; t++) {
            char dir[600];
            snprintf(dir, sizeof(dir), "%.480s/icons/%.80s", roots[r],
                     themes[t]);
            for (int c = 0; contexts[c]; c++) {
                for (int s = 0; sizes[s]; s++) {
                    char path[1024];
                    snprintf(path, sizeof(path), "%.480s/%.12s/%.20s/%.200s.png",
                             dir, sizes[s], contexts[c], base);
                    cairo_surface_t *sf = icon_index_has(dir, path)
                        ? png_load(path, 64) : NULL;
                    if (sf) return sf;
                    snprintf(path, sizeof(path), "%.480s/%.20s/%.12s/%.200s.png",
                             dir, contexts[c], sizes[s], base);
                    sf = icon_index_has(dir, path) ? png_load(path, 64) : NULL;
                    if (sf) return sf;
                }
                {
                    char path[1024];
                    snprintf(path, sizeof(path), "%.480s/scalable/%.20s/%.200s.svg",
                             dir, contexts[c], base);
                    cairo_surface_t *sf = icon_index_has(dir, path)
                        ? icon_load_svg(path, 64) : NULL;
                    if (sf) return sf;
                    snprintf(path, sizeof(path), "%.480s/%.20s/scalable/%.200s.svg",
                             dir, contexts[c], base);
                    sf = icon_index_has(dir, path) ? icon_load_svg(path, 64) : NULL;
                    if (sf) return sf;
                }
            }
        }
        char pdir[600];
        snprintf(pdir, sizeof(pdir), "%.500s/pixmaps", roots[r]);
        for (int ext = 0; ext < 2; ext++) {
            char path[1024];
            snprintf(path, sizeof(path), "%.500s/pixmaps/%s%s", roots[r],
                     base, ext == 0 ? ".png" : ".svg");
            if (!icon_index_has(pdir, path)) continue;
            if (ext == 0) {
                cairo_surface_t *sf = png_load(path, 64);
                if (sf) return sf;
            } else {
                cairo_surface_t *sf = icon_load_svg(path, 64);
                if (sf) return sf;
            }
        }
    }

    for (int ext = 0; ext < 2; ext++) {
        char path[512];
        snprintf(path, sizeof(path), "/usr/share/pixmaps/%s%s", base,
                 ext == 0 ? ".png" : "");
        cairo_surface_t *sf = icon_index_has("/usr/share/pixmaps", path)
            ? png_load(path, 64) : NULL;
        if (sf) return sf;
    }

    return cairo_surface_reference(icon_fallback());
}

static void
apps_load_icons(void)
{
    static int theme_loaded;
    if (!theme_loaded) { icon_theme_config_load(); theme_loaded = 1; }
    for (int i = 0; i < g_app.n_apps; i++) {
        if (g_app.apps[i].icon) continue;
        g_app.apps[i].icon = icon_load(g_app.apps[i].icon_name);
#ifdef JTLAB_DEBUG
        fprintf(stderr, "[dbg] app %-30s icon_name=%-24s desktop_id=%s wm=%s icon_ok=%d\n",
                g_app.apps[i].name, g_app.apps[i].icon_name ? g_app.apps[i].icon_name : "(none)",
                g_app.apps[i].desktop_id ? g_app.apps[i].desktop_id : "(none)",
                g_app.apps[i].wm_class ? g_app.apps[i].wm_class : "(none)",
                g_app.apps[i].icon != icon_fallback());
#endif
    }
}

static void
icon_theme_reload(void)
{
    char old[sizeof g_icon_theme_cfg];
    snprintf(old, sizeof old, "%s", g_icon_theme_cfg);
    icon_theme_config_load();
    if (!strcmp(old, g_icon_theme_cfg))
        return;

    for (int i = 0; i < g_theme_cache_n; i++) {
        free(g_theme_cache[i].dir);
        free(g_theme_cache[i].dirs);
        g_theme_cache[i].dir = NULL;
        g_theme_cache[i].dirs = NULL;
        g_theme_cache[i].n_dirs = 0;
        g_theme_cache[i].n_inherits = 0;
    }
    g_theme_cache_n = 0;

    if (g_icon_files) { g_hash_table_destroy(g_icon_files); g_icon_files = NULL; }
    if (g_icon_indexed) { g_hash_table_destroy(g_icon_indexed); g_icon_indexed = NULL; }

    for (int i = 0; i < g_app.n_apps; i++) {
        if (g_app.apps[i].icon) {
            cairo_surface_destroy(g_app.apps[i].icon);
            g_app.apps[i].icon = NULL;
        }
    }
    apps_load_icons();
    render_request();
}

static int
apps_data_dirs(const char **dirs, int max)
{
    static char home_apps[512], home_flatpak[512];
    const char *home = getenv("HOME");
    int n = 0;
    if (home) {
        snprintf(home_apps, sizeof(home_apps),
                 "%s/.local/share/applications", home);
        dirs[n++] = home_apps;
    }
    if (n < max) dirs[n++] = "/usr/share/applications";
    if (n < max) dirs[n++] = "/usr/local/share/applications";
    if (home) {
        snprintf(home_flatpak, sizeof(home_flatpak),
                 "%s/.local/share/flatpak/exports/share/applications", home);
        if (n < max) dirs[n++] = home_flatpak;
    }
    if (n < max) dirs[n++] = "/var/lib/flatpak/exports/share/applications";
    if (n < max) dirs[n++] = "/usr/local/share/flatpak/exports/share/applications";
    return n;
}

static void menu_filter_update(void);
static void menu_name_layouts_warm_all(void);
static void pinned_save(void);
static void mid_pinned_save(void);

static void
pinned_drop(int p)
{
    memmove(&g_app.pinned[p], &g_app.pinned[p + 1], (size_t)(g_app.n_pinned - p - 1) * sizeof(int));
    g_app.n_pinned--;
    pinned_save();
    pinned_recalc_layout();
    toplevel_recalc_layout();
    render_request();
}

static void
app_drop(int k)
{
    free(g_app.apps[k].name);
    free(g_app.apps[k].exec);
    free(g_app.apps[k].icon_name);
    free(g_app.apps[k].desktop_id);
    free(g_app.apps[k].wm_class);
    if (g_app.apps[k].icon) cairo_surface_destroy(g_app.apps[k].icon);
    g_clear_object(&g_app.apps[k].name_layout);
    memmove(&g_app.apps[k], &g_app.apps[k + 1], (size_t)(g_app.n_apps - k - 1) * sizeof(*g_app.apps));
    g_app.n_apps--;

    int w = 0;
    int dropped = 0;
    for (int p = 0; p < g_app.n_pinned; p++) {
        if (g_app.pinned[p] == k) { dropped++; continue; }
        if (g_app.pinned[p] > k) g_app.pinned[p]--;
        g_app.pinned[w++] = g_app.pinned[p];
    }
    g_app.n_pinned = w;

    /* mid_pinned holds the same kind of raw indices: remap it too, or
     * every pin after k points at the wrong app (and a pin on the last
     * app dangles into the freed slot past n_apps). */
    int mw = 0;
    int dropped_mid = 0;
    for (int p = 0; p < g_app.n_mid_pinned; p++) {
        if (g_app.mid_pinned[p] == k) { dropped_mid = 1; continue; }
        if (g_app.mid_pinned[p] > k) g_app.mid_pinned[p]--;
        g_app.mid_pinned[mw++] = g_app.mid_pinned[p];
    }
    g_app.n_mid_pinned = mw;
    if (dropped_mid)
        mid_pinned_save();

    /* Hover indices are positions/indices into these arrays; drop them
     * rather than highlight the wrong row until the next motion. */
    g_pointer.hover_menu_idx = -1;
    g_pointer.hover_pinned_idx = -1;
    g_pointer.hover_mid_pinned_idx = -1;

    if (g_cpop.open) {
        if (g_cpop.app_idx == k)
            cpop_close();
        else if (g_cpop.app_idx > k)
            g_cpop.app_idx--;
    }
    if (g_ctx.open) {
        if (g_ctx.target_app == k)
            g_ctx.open = 0;
        else if (g_ctx.target_app > k)
            g_ctx.target_app--;
    }

    if (dropped) {
        pinned_save();
        pinned_recalc_layout();
    }
    toplevel_recalc_layout();
    render_request();
}

static void
apps_scan_load(void)
{
    const char *dirs[8];
    int ndirs = apps_data_dirs(dirs, 8);
    /* Ids encountered this scan, with whether the file was a visible,
     * valid launcher entry. `visible` is what the prune loop keeps:
     * Hidden/NoDisplay/malformed files record an id (masking lower-
     * priority duplicates) but must not keep an old entry alive. */
    struct seen_entry {
        char id[256];
        int visible;
    };
    struct seen_entry *seen = NULL;
    int n_seen = 0, seen_cap = 0;
    int seen_ok = 1;
    for (int d = 0; d < ndirs; d++) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;

        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len < 9 || strcmp(ent->d_name + len - 8, ".desktop") != 0)
                continue;

            char path[512];
            snprintf(path, sizeof(path), "%s/%s", dirs[d], ent->d_name);
            FILE *f = fopen(path, "r");
            if (!f) continue;

            if (n_seen == seen_cap) {
                int nc = seen_cap ? seen_cap * 2 : 128;
                struct seen_entry *ns = realloc(seen, (size_t)nc * sizeof(*ns));
                if (ns) {
                    seen = ns;
                    seen_cap = nc;
                } else {
                    seen_ok = 0;
                }
            }
            char desktop_id[256];
            snprintf(desktop_id, sizeof(desktop_id), "%.*s",
                     (int)(len - 8), ent->d_name);

            char line[256];
            char name[256] = {0};
            char exec_cmd[256] = {0};
            char icon_name[256] = {0};
            char wm_class[256] = {0};
            int terminal = 0;
            int hidden = 0;
            int in_desktop_entry = 0;

            while (fgets(line, sizeof(line), f)) {
                desktop_file_trim(line);
                if (line[0] == '[') {
                    in_desktop_entry = (strcmp(line, "[Desktop Entry]") == 0);
                    if (!in_desktop_entry) break;
                    continue;
                }
                if (!in_desktop_entry) continue;

                if (strncmp(line, "Name=", 5) == 0 && !name[0])
                    strncpy(name, line + 5, sizeof(name) - 1);
                else if (strncmp(line, "Exec=", 5) == 0 && !exec_cmd[0])
                    strncpy(exec_cmd, line + 5, sizeof(exec_cmd) - 1);
                else if (strncmp(line, "Icon=", 5) == 0 && !icon_name[0])
                    strncpy(icon_name, line + 5, sizeof(icon_name) - 1);
                else if (strncmp(line, "StartupWMClass=", 15) == 0 && !wm_class[0])
                    strncpy(wm_class, line + 15, sizeof(wm_class) - 1);
                else if (strncmp(line, "NoDisplay=", 10) == 0) {
                    if (strcmp(line + 10, "true") == 0) hidden = 1;
                }
                else if (strncmp(line, "Hidden=", 7) == 0) {
                    if (strcmp(line + 7, "true") == 0) hidden = 1;
                }
                else if (strncmp(line, "Terminal=", 9) == 0) {
                    if (strcmp(line + 9, "true") == 0) terminal = 1;
                }
            }
            {
                /* First occurrence in directory-priority order wins;
                 * later duplicates in this scan are ignored entirely
                 * (including masking by a hidden higher-priority file). */
                int already = 0;
                int visible = (!hidden && name[0] && exec_cmd[0]);
                if (seen_ok) {
                    for (int k = 0; k < n_seen; k++) {
                        if (strcmp(seen[k].id, desktop_id) == 0) {
                            already = 1;
                            break;
                        }
                    }
                }
                if (!already && seen_ok && n_seen < seen_cap) {
                    snprintf(seen[n_seen].id, sizeof(seen[n_seen].id), "%s", desktop_id);
                    seen[n_seen].visible = visible;
                    n_seen++;
                }
                /* In-place edits on reload update the existing entry;
                 * app_add only for genuinely new ids. If the seen array
                 * failed to grow (seen_ok == 0) the duplicate scan above
                 * found nothing, so app_update could overwrite a
                 * higher-priority entry with a lower-priority duplicate;
                 * app_add alone is safe there (it dedupes first-wins). */
                if (visible && !already) {
                    if (!seen_ok)
                        app_add(name, exec_cmd, icon_name, desktop_id, wm_class, terminal);
                    else if (!app_update(name, exec_cmd, icon_name, desktop_id,
                                         wm_class, terminal))
                        app_add(name, exec_cmd, icon_name, desktop_id, wm_class, terminal);
                }
            }
            fclose(f);
        }
        closedir(dir);
    }

    if (seen_ok) {
        for (int i = 0; i < g_app.n_apps; i++) {
            if (!g_app.apps[i].desktop_id) continue;
            int exists = 0;
            for (int k = 0; k < n_seen; k++) {
                if (strcmp(seen[k].id, g_app.apps[i].desktop_id) == 0) {
                    exists = seen[k].visible;
                    break;
                }
            }
            if (exists) continue;
            app_drop(i);
            i--;
        }
    }
    free(seen);
}

static void
apps_scan(void)
{
    apps_scan_load();
    qsort(g_app.apps, (size_t)g_app.n_apps, sizeof(*g_app.apps), app_compare);
}

/* (Re-)arm watches for every data dir that does not currently have
 * one. Directories may not exist at startup (flatpak exports) and a
 * deleted/recreated dir loses its watch (IN_IGNORED); both cases are
 * retried here instead of being silently unwatched forever. */
static void
apps_watch_arm(void)
{
    if (g_app.apps_fd < 0) return;
    const char *dirs[8];
    int ndirs = apps_data_dirs(dirs, 8);
    g_app.apps_ndirs = ndirs;
    for (int d = 0; d < ndirs; d++) {
        if (g_app.apps_wd[d] >= 0) continue;
        g_app.apps_wd[d] = inotify_add_watch(g_app.apps_fd, dirs[d],
                          IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_TO |
                          IN_DELETE | IN_MOVED_FROM |
                          IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF);
    }
}

static void
apps_watch_init(void)
{
    for (int d = 0; d < 8; d++)
        g_app.apps_wd[d] = -1;
    g_app.apps_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_app.apps_fd < 0) return;
    apps_watch_arm();
}

static void
apps_refresh(void)
{
    apps_load_icons();
    menu_filter_update();
    /* Shape labels for newly seen/renamed apps now, so the all-apps
     * panel never shapes on its opening frames. */
    menu_name_layouts_warm_all();
    render_request();
}

static void
apps_watch_handle(void)
{
    /* Parse the events (instead of merely draining) so a dropped watch
     * (IN_IGNORED) is noticed and re-armed below. */
    char buf[4096];
    ssize_t n;
    while ((n = read(g_app.apps_fd, buf, sizeof(buf))) > 0) {
        char *p = buf;
        char *end = buf + n;
        while (p + (ssize_t)sizeof(struct inotify_event) <= end) {
            /* via void* like the pod walker: buf is suitably aligned
             * (kernel-written records), keep -Wcast-align=strict quiet. */
            const void *eraw = p;
            const struct inotify_event *ev = eraw;
            /* IN_MOVE_SELF: the watch followed the inode to its new path;
             * clear the slot so arm() re-adds at the original path (the
             * moved-away watch itself leaks until the fd closes). */
            if (ev->mask & (IN_IGNORED | IN_MOVE_SELF)) {
                for (int d = 0; d < g_app.apps_ndirs; d++)
                    if (g_app.apps_wd[d] == ev->wd)
                        g_app.apps_wd[d] = -1;
            }
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    apps_watch_arm();
    apps_scan_load();
    apps_refresh();
}


static void
apps_free(void)
{
    for (int i = 0; i < g_app.n_apps; i++) {
        free(g_app.apps[i].name);
        free(g_app.apps[i].exec);
        free(g_app.apps[i].icon_name);
        free(g_app.apps[i].desktop_id);
        free(g_app.apps[i].wm_class);
        if (g_app.apps[i].icon) cairo_surface_destroy(g_app.apps[i].icon);
        g_clear_object(&g_app.apps[i].name_layout);
    }
    free(g_app.apps);
    free(g_app.menu_idx);
    g_app.menu_idx = NULL;
    g_app.menu_idx_cap = 0;
    g_app.menu_n = 0;
    if (g_wl.xkb_state) { xkb_state_unref(g_wl.xkb_state); g_wl.xkb_state = NULL; }
    if (g_wl.xkb_keymap) { xkb_keymap_unref(g_wl.xkb_keymap); g_wl.xkb_keymap = NULL; }
    if (g_wl.xkb_ctx) { xkb_context_unref(g_wl.xkb_ctx); g_wl.xkb_ctx = NULL; }
}

static void panel_begin(cairo_t *cr, double x, double y, double w, double h,
                        double r, double sh_w, double sh_a);

static int
in_rect(double px, double py, double x, double y, double w, double h)
{
    return px >= x && px <= x + w && py >= y && py <= y + h;
}

static int
bar_icon_hit_test(double px, double py, double x, double w, double h)
{
    /* The bar's own surface is exactly BAR_HEIGHT tall, so the bar starts at
     * y=0 -- there is no flyout above it to offset by any more. */
    double cy = (BAR_HEIGHT - h) / 2.0;
    return in_rect(px, py, x, cy, w, h);
}

#define TRAY_MAX_ITEMS 16

static struct {
    GDBusConnection *dbus_conn;
    GDBusNodeInfo *node;
    guint obj_reg;
    guint owner;
    int n_tray;
    uint32_t tray_gen;
    GMainContext *glib_ctx;
    int main_epoll_fd;
    int wl_fd;
    int clock_fd;
    GSocketService *ctl_service;
    GDBusNodeInfo *notif_node;
    guint notif_obj_reg;
    guint notif_owner;
} g_sni = {
    .main_epoll_fd = -1,
    .wl_fd = -1,
    .clock_fd = -1,
};

/* The bar's private GLib context, created on first use and made the thread
 * default so sources created by libraries (GDBus, GSocketService, Soup...)
 * land on the context the main loop actually iterates. */
static void
glib_ctx_ensure(void)
{
    if (g_sni.glib_ctx) return;
    g_sni.glib_ctx = g_main_context_new();
    g_main_context_push_thread_default(g_sni.glib_ctx);
}

/* ---- frame-clocked animation driver -------------------------------------
 * Animation values used to be stepped by 16ms GLib timers, which land at
 * arbitrary phases relative to vblank. Instead, register every animation
 * here and tick them all from the bar surface's wl_surface.frame callback.
 * render_request() keeps the bar committing while anything is active, so the
 * frame callbacks keep coming at the compositor's real presentation rate. */
typedef gboolean (*anim_tick_fn)(gpointer);

struct anim_src {
    anim_tick_fn fn;
    gpointer data;
    struct anim_src *next;
    int pending_free;
};

static AnimSrc *g_anim_srcs;
static int g_anim_iterating;
static gint64 g_anim_last_tick_us;
static guint g_anim_watchdog_id;

static void anim_tick_all(void);

static void
anim_watchdog_stop(void)
{
    if (!g_anim_watchdog_id) return;
    if (g_sni.glib_ctx) {
        GSource *s = g_main_context_find_source_by_id(g_sni.glib_ctx,
                                                      g_anim_watchdog_id);
        if (s) g_source_destroy(s);
    }
    g_anim_watchdog_id = 0;
}

static void
anim_watchdog_stop_if_idle(void)
{
    if (!g_anim_srcs)
        anim_watchdog_stop();
}

/* Watchdog for frame-clock stalls. Animations are normally ticked
 * from surface frame callbacks, which the compositor only delivers
 * while it presents those surfaces. If pacing stalls -- a callback
 * pending on an occluded surface, a tail-suppressed render with no
 * other clock in flight, the bar not presented under fullscreen --
 * the main loop would park in poll with animations frozen mid-flight
 * and nothing left to wake it. This 50ms source exists only while
 * animations are alive and nudges a tick only when pacing has
 * actually stalled (no frame callback pending anywhere and no tick
 * for 40ms); healthy vsync pacing (<=33ms even at 30 Hz) never
 * triggers it, so it adds no mid-frame work in the normal case. */
static gboolean
anim_watchdog_tick(gpointer data)
{
    (void)data;
    gint64 now = g_get_monotonic_time();
    if (!g_bar.frame_pending && !g_bar.fly_ps.frame_pending &&
        !g_bar.menu_ps.frame_pending && !g_bar.osk_ps.frame_pending &&
        (!g_anim_last_tick_us || now - g_anim_last_tick_us > 40000))
        anim_tick_all();
    return G_SOURCE_CONTINUE;
}

static void
anim_watchdog_start(void)
{
    if (g_anim_watchdog_id || !g_sni.glib_ctx) return;
    GSource *src = g_timeout_source_new(50);
    g_source_set_callback(src, anim_watchdog_tick, NULL, NULL);
    g_anim_watchdog_id = g_source_attach(src, g_sni.glib_ctx);
    g_source_unref(src);
}

static AnimSrc *
anim_src_new(anim_tick_fn fn, gpointer data)
{
    AnimSrc *s = g_malloc0(sizeof *s);
    s->fn = fn;
    s->data = data;
    int was_empty = g_anim_srcs == NULL;
    s->next = g_anim_srcs;
    g_anim_srcs = s;
    if (was_empty)
        anim_watchdog_start();
    render_request();
    return s;
}

static void
anim_src_destroy(AnimSrc *s)
{
    if (!s) return;
    if (g_anim_iterating) {
        /* A tick may close a menu/transition and free sibling animations.
         * Defer the actual unlink until the sweep in anim_tick_all(). */
        s->fn = NULL;
        s->pending_free = 1;
        return;
    }
    AnimSrc **pp = &g_anim_srcs;
    while (*pp && *pp != s) pp = &(*pp)->next;
    if (*pp) *pp = s->next;
    g_free(s);
    anim_watchdog_stop_if_idle();
}

static void
anim_tick_all(void)
{
    if (!g_anim_srcs) return;
    /* Every surface's frame callback ticks all animations, so one
     * presented frame can arrive here several times within the same
     * vsync (bar + flyout + menu). All ticks are time-based, so a
     * repeat sweep <1ms later advances nothing visible -- skip it
     * instead of re-running every tick (and re-flagging renders)
     * for nothing. Real frames are >=2.7ms apart even at 360 Hz. */
    gint64 now_us = g_get_monotonic_time();
    if (g_anim_last_tick_us && now_us - g_anim_last_tick_us < 1000)
        return;
    g_anim_last_tick_us = now_us;
    g_anim_iterating++;
    for (AnimSrc *s = g_anim_srcs; s; s = s->next) {
        if (s->pending_free || !s->fn) continue;
        gboolean again = s->fn(s->data);
        if (!again) s->pending_free = 1;
    }
    g_anim_iterating--;

    AnimSrc **pp = &g_anim_srcs;
    while (*pp) {
        AnimSrc *s = *pp;
        if (s->pending_free) {
            *pp = s->next;
            g_free(s);
        } else {
            pp = &s->next;
        }
    }
    /* Keep the bar's frame clock ticking, but don't dirty every surface: each
     * active animation marks the surface it actually changes. The bar itself
     * is usually static during a flyout/menu animation, so main_loop() can
     * commit a single-pixel damage instead of repainting the whole bar. */
    if (g_anim_srcs) g_bar.anim_clock = 1;
    anim_watchdog_stop_if_idle();
}

/* Generic exponential-approach scroll animation, shared by the menu, wallpaper
 * and notification popups. Holds pointers into the owner's state so the tick
 * drives that popup's own scroll/current value. */
#define SCROLL_RATE 13.5   /* matches the old 20%/frame at 60 Hz, but time-based */

struct scroll_anim {
    double *current;        /* value currently displayed */
    double *target;         /* value animating toward */
    AnimSrc **src;          /* active frame-clocked source (NULL when idle) */
    void (*on_frame)(void); /* called after each value update (if set) */
    int (*wants_render)(void); /* if set, render only while it returns 1 */
    _Atomic int *needs_render; /* surface to dirty instead of all of them */
    gint64 last_us;         /* previous tick, for refresh-rate independence */
    double last_shown;      /* rounded value last rendered (tail suppression) */
};

static void
scroll_anim_render(struct scroll_anim *a)
{
    if (a->wants_render && !a->wants_render())
        return;
    if (a->needs_render)
        *a->needs_render = 1;
    else
        render_request();
}

static gboolean
scroll_anim_tick(void *data)
{
    struct scroll_anim *a = data;
    gint64 now = g_get_monotonic_time();
    double dt = a->last_us ? (double)(now - a->last_us) / 1000000.0
                           : 1.0 / 60.0;
    a->last_us = now;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.1) dt = 0.1;   /* don't lurch after a stall */

    double diff = *a->target - *a->current;
    if (fabs(diff) < 0.5) {
        *a->current = *a->target;
        *a->src = NULL;
        if (a->on_frame) a->on_frame();
        scroll_anim_render(a);
        return G_SOURCE_REMOVE;
    }
    /* Same exponential approach as the popup transitions, but stepped by real
     * elapsed time so a 144 Hz output eases at the same speed as a 60 Hz one. */
    double p = 1.0 - exp(-SCROLL_RATE * dt);
    if (p > 1.0) p = 1.0;
    *a->current += diff * p;
    /* Every consumer draws the rounded value, so a tick that does not
     * move it by a whole pixel would repaint the identical frame --
     * in the exponential tail that is most of the remaining ticks.
     * Skip the render (the value still converges and the terminating
     * tick above always renders the exact resting frame). */
    double shown = floor(*a->current + 0.5);
    if (fabs(shown - a->last_shown) < 0.5)
        return G_SOURCE_CONTINUE;
    a->last_shown = shown;
    if (a->on_frame) a->on_frame();
    scroll_anim_render(a);
    return G_SOURCE_CONTINUE;
}

static void
scroll_anim_start(struct scroll_anim *a)
{
    if (*a->src) return;
    a->last_us = g_get_monotonic_time();
    a->last_shown = floor(*a->current + 0.5);
    *a->src = anim_src_new(scroll_anim_tick, a);
}

static void
scroll_anim_cancel(struct scroll_anim *a)
{
    if (*a->src) {
        anim_src_destroy(*a->src);
        *a->src = NULL;
    }
}

/* Move a smooth-scrolled target by delta, clamped to [0, max], and start its
 * animation. Returns 1 when the target changed. Shared by all scroll_anim
 * users (menu, pinned panel, notification popup, wallpaper popup). */
static int
smooth_scroll_by(struct scroll_anim *a, double *target, double delta, double max)
{
    double v = *target + delta;
    if (v < 0.0) v = 0.0;
    if (v > max) v = max;
    if (fabs(v - *target) < 1e-9) return 0;
    *target = v;
    scroll_anim_start(a);
    return 1;
}

/* Move a row-based smooth-scrolled list to new_row and animate the pixel
 * target. Shared by the menu apps list and the pinned panel list. */
static void
smooth_scroll_row_to(struct scroll_anim *a, int *row, int new_row, int max_row,
                     double *target_px, double row_h)
{
    int old = *row;
    *row = clampd(new_row, 0, max_row);
    if (*row == old) return;
    double target = (*row) * row_h;
    if (smooth_scroll_by(a, target_px, target - *target_px, max_row * row_h))
        render_request();
}

/* ---------------------------------------------------------------------------
 * Popup slide/fade transitions
 *
 * The flyout strip and the launcher menu are separate layer surfaces that
 * appear just above the bar. When one is shown its content eases up from behind
 * the bar and fades in; when it is hidden it eases back down and fades out
 * before the surface is torn down.
 *
 * The closing pass animates a snapshot of the last frame. By the time a close
 * is requested the owning popup has already cleared its state, so a live redraw
 * would be blank; the snapshot is what lets the content slide away instead of
 * vanishing.
 *
 * The animation is driven by elapsed time and ticked from the compositor's
 * wl_surface.frame callback, not from a free-running 16ms timer. Every
 * position is computed from the monotonic clock, so each presented frame
 * advances by the real elapsed time and stays smooth regardless of refresh
 * rate or scheduling jitter.
 * ------------------------------------------------------------------------- */

struct transition {
    AnimSrc *src;
    int active;             /* a transition is in progress */
    int closing;            /* running toward hidden */
    int pending_open;       /* a freshly created surface should ease in */
    int horizontal;         /* ease along x instead of y */
    double y, y_target;     /* offset, logical px (x when horizontal) */
    double start_y;         /* value when the current run began */
    double last_flag_y;     /* snapped offset last flagged for render */
    gint64 adv_last_us;     /* clock of the previous advance */
    double adv_elapsed;     /* clamped virtual elapsed seconds */
    gint64 start_us;        /* monotonic start of the current run */
    cairo_surface_t *snapshot;  /* device-pixel frame being animated out */
    int snap_scale;
    cairo_surface_t *live_pending; /* not yet copied: source of the snapshot */
    int live_w, live_h;         /* device-pixel size of live_pending */
    int live_src_y;             /* device-pixel y of the presented half */
    int snapshot_pending;       /* copy live_pending before next clear */
    int open_snap;          /* snapshot is resting content for an open ease */
    int snap_blocked;       /* content changed mid-ease: draw live until done */
    unsigned snap_epoch;    /* g_content_epoch at capture */
    _Atomic int *flag;      /* the surface's needs_render flag to poke */
    void (*done)(void);     /* teardown once a close has finished */
};

static struct transition g_fly_trans;
/* The single queued-open slot: a popup open that landed while a predecessor
 * was easing out waits here until the ease finishes, then animates in (see
 * popup_ease_out_active() / popup_release_queued()). At most one open is
 * queued at a time; opening the other surface supersedes it. */
enum popup_queued { POPUP_QUEUED_NONE, POPUP_QUEUED_FLYOUT, POPUP_QUEUED_MENU };
static enum popup_queued g_popup_queued;
static struct transition g_menu_trans;
static struct transition g_osk_trans;

/* Set after a flyout buffer is (re)allocated or fully repainted, so the next
 * commit must damage the whole surface instead of an animated sub-region. */
static int g_fly_full_damage = 1;

/* Height of the tallest panel at the last flyout_update_size() with a panel
 * open. Only the close ease's travel distance: the snapshot slides down by
 * the panel's own height, not by however tall the surface happens to be
 * (a surface kept from a taller predecessor is taller than the panel).
 * Captured while a panel is open because by close time every open flag
 * is already 0. */
static int g_fly_panel_h;

/* Session-max flyout height: flyout surfaces are created at this
 * height (clamped to the output) once it has been seen, so a
 * popup-to-popup switch never recreates the surface for height
 * alone -- a recreate waits on a configure round-trip and the
 * incoming animation loses its first frame(s) to that gap. Panels
 * bottom-anchor inside a taller surface and fly_commit limits
 * damage to panel rects, so the taller buffer costs memory only. */
static int g_fly_warm_h;

/* Same idea for the menu surface: after (re)allocation the next commit must
 * be a full damage; after that, commits only damage the panel's x-range
 * (the surface is full output width, the panel is not). */
static int g_menu_full_damage = 1;

/* Exponential approach. 18/s is the continuous-time equivalent of the old
 * 25% per 16ms step: exp(-18 * 0.016) ~= 0.75. */
#define TRANS_RATE 18.0
#define HOVER_TIP_DELAY_MS 1000

static void
transition_free_snapshot(struct transition *t)
{
    t->snapshot_pending = 0;
    t->live_pending = NULL;
    t->live_w = t->live_h = 0;
    t->live_src_y = 0;
    if (t->snapshot) {
        cairo_surface_destroy(t->snapshot);
        t->snapshot = NULL;
        /* The close animation copies the whole flyout into a fresh malloc'd
         * surface. Without a trim its pages stay in glibc's free lists, so the
         * munmap of the flyout shm pool appears to have freed nothing. */
        heap_return_pages();
    }
}

/* Recompute the current position from the monotonic clock. Called both from
 * the timer and from the render path, so a frame always reflects the time it
 * is actually presented, not the time of the last timer tick. */
static void
transition_advance(struct transition *t)
{
    if (!t->active) return;
    /* Virtual clock, clamped per advance like the scroll ticks:
     * under load (frames far apart) a pure wall-clock ease jumps
     * straight to the end and skips every intermediate frame.
     * Accumulating at most 50ms per advance stretches the animation
     * instead, so intermediate frames still get shown; at normal
     * frame rates the clamp never engages and timing is identical.
     * Repeated advances within one frame accumulate ~0. */
    gint64 now = g_get_monotonic_time();
    double dt = t->adv_last_us
        ? (double)(now - t->adv_last_us) / 1000000.0 : 0.0;
    t->adv_last_us = now;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.05) dt = 0.05;
    t->adv_elapsed += dt;
    double p = 1.0 - exp(-TRANS_RATE * t->adv_elapsed);
    t->y = t->start_y + (t->y_target - t->start_y) * p;
    /* Snap to whole logical pixels: every run travels in +y only
     * (start/target are >= 0), and an integer translate is a direct
     * blit instead of a sub-pixel resample -- cheaper on low-end
     * GPUs/CPUs and free of fractional-offset blur. The terminating
     * tick still assigns the exact target for the resting frame. */
    t->y = floor(t->y + 0.5);
}

static void transition_open_finish(struct transition *t);

static gboolean
transition_tick(void *data)
{
    struct transition *t = data;
    transition_advance(t);
    if (fabs(t->y_target - t->y) < 0.5) {
        t->y = t->y_target;
        t->src = NULL;
        t->active = 0;
        if (t->flag) *t->flag = 1;   /* draw the exact resting frame */
        if (t->closing) {
            void (*done)(void) = t->done;
            t->closing = 0;
            t->done = NULL;
            transition_free_snapshot(t);
            if (done) done();
        } else {
            transition_open_finish(t);
        }
        return G_SOURCE_REMOVE;
    }
    /* Only flag a redraw when the snapped offset actually moved:
     * in the exponential tail most ticks move it by <1px and would
     * otherwise repaint the identical frame at refresh rate. (Both
     * values are whole pixels, so <0.5/>=0.5 splits moved/unmoved
     * exactly without a float-equality comparison.) */
    if (fabs(t->y - t->last_flag_y) >= 0.5) {
        t->last_flag_y = t->y;
        if (t->flag) *t->flag = 1;
    }
    return G_SOURCE_CONTINUE;
}

static void
transition_start(struct transition *t)
{
    if (t->src) return;
    t->src = anim_src_new(transition_tick, t);
}

static void
transition_stop(struct transition *t)
{
    if (t->src) { anim_src_destroy(t->src); t->src = NULL; }
    transition_free_snapshot(t);
}

static void
transition_cancel(struct transition *t)
{
    transition_stop(t);
    t->open_snap = 0;
    t->snap_blocked = 0;
    t->active = 0;
    t->closing = 0;
    t->pending_open = 0;
    t->horizontal = 0;
    t->y = 0.0;
    t->done = NULL;
    if (t->flag) *t->flag = 1;
}

/* Shared tail of every transition_begin_*(): arm the ease at the current y
 * towards its target and hand it to the frame clock. */
static void
transition_run(struct transition *t)
{
    t->start_y = t->y;
    t->last_flag_y = t->y;
    t->start_us = g_get_monotonic_time();
    t->adv_last_us = t->start_us;
    t->adv_elapsed = 0.0;
    if (t->flag) *t->flag = 1;
    transition_start(t);
}

/* Common arming of every begin: from/to place the ease, `closing` decides
 * whether completion runs the done hook (and frees the snapshot), and the
 * rest clears whatever a previous ease left behind. */
static void
transition_begin_common(struct transition *t, _Atomic int *flag,
                        void (*done)(void), int closing,
                        double from, double to)
{
    t->flag = flag;
    t->done = done;
    t->closing = closing;
    t->pending_open = 0;
    t->horizontal = 0;
    t->active = 1;
    t->y = from;
    t->y_target = to;
    transition_run(t);
}

static void
transition_begin_open(struct transition *t, double dist, _Atomic int *flag)
{
    transition_stop(t);
    t->open_snap = 0;
    t->snap_blocked = 0;
    transition_begin_common(t, flag, NULL, 0, dist, 0.0);
}

/* Ease live content back out without a snapshot. Used by a popup that owns
 * only part of the flyout strip: the rest of the strip keeps drawing, so a
 * whole-surface snapshot would freeze it. The owner animates its subtree and
 * tears it down from `done`. */
static void
transition_begin_hide(struct transition *t, double dist, _Atomic int *flag,
                      void (*done)(void))
{
    transition_stop(t);
    t->open_snap = 0;
    t->snap_blocked = 0;
    t->snapshot = NULL;
    transition_begin_common(t, flag, done, 1, 0.0, dist);
}

/* Capture the live surface and ease it out. Returns 1 when a transition was
 * started (the caller must not destroy the surface; the transition does that
 * through `done`), 0 when it could not start. */
static int
transition_begin_close(struct transition *t, cairo_surface_t *live,
                       int phys_w, int phys_h, int src_y, int scale, double dist,
                       _Atomic int *flag, void (*done)(void))
{
    if (!live || phys_w <= 0 || phys_h <= 0) return 0;

    transition_stop(t);
    /* Defer the snapshot copy to the first closing frame (made in
     * transition_capture_pending, before the render clears the live
     * surface). The common warm path -- a popup switch that cancels
     * this close in the same turn -- then never pays the full-surface
     * copy (or the heap trim that follows freeing it) at all. */
    t->snapshot = NULL;
    t->live_pending = live;
    t->live_w = phys_w;
    t->live_h = phys_h;
    t->live_src_y = src_y;
    t->snapshot_pending = 1;
    t->snap_scale = scale ? scale : 1;
    transition_begin_common(t, flag, done, 1, 0.0, dist);
    return 1;
}

/* Copy the deferred close snapshot out of the live surface. Called at
 * the top of each surface render, before the live buffer is cleared
 * for the snapshot frame. A no-op unless a close is pending capture;
 * on failure the snapshot stays NULL and the draw falls back to live
 * content (blank, since the owner already cleared its state). */
static void
transition_capture_pending(struct transition *t)
{
    if (!t->snapshot_pending) return;
    t->snapshot_pending = 0;
    cairo_surface_t *live = t->live_pending;
    int w = t->live_w, h = t->live_h;
    int src_y = t->live_src_y;
    t->live_pending = NULL;
    t->live_w = t->live_h = 0;
    t->live_src_y = 0;
    if (!live || w <= 0 || h <= 0) return;
    cairo_surface_t *snap =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(snap) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(snap);
        return;
    }
    cairo_t *sc = cairo_create(snap);
    /* The live surface is double-buffered: it spans two halves and only the
     * half presented last frame holds the frame being eased out. The caller
     * recorded that half's device-pixel y when the close began. */
    cairo_set_source_surface(sc, live, 0, -src_y);
    cairo_set_operator(sc, CAIRO_OPERATOR_SOURCE);
    cairo_paint(sc);
    cairo_destroy(sc);
    if (cairo_surface_status(snap) == CAIRO_STATUS_SUCCESS)
        t->snapshot = snap;
    else
        cairo_surface_destroy(snap);
}

/* Wrap drawing of live content: translates it under a save. Returns a
 * token for transition_end_frame, or 0 when the surface is at rest and the
 * caller can draw straight into the buffer. Drawing translated directly
 * (instead of into a cairo group) avoids allocating and compositing a
 * second full-surface buffer on every animated frame; the surface was
 * already cleared, so the result is pixel-identical (the same trick the
 * notification sheet's own slide uses). */
static int
transition_begin_frame(cairo_t *cr, struct transition *t)
{
    transition_advance(t);
    if (!t->active && fabs(t->y) < 1e-9)
        return 0;
    cairo_save(cr);
    if (t->horizontal)
        cairo_translate(cr, t->y, 0);
    else
        cairo_translate(cr, 0, t->y);
    return 1;
}

static void
transition_end_frame(cairo_t *cr, struct transition *t, int translated)
{
    if (!translated) return;
    cairo_restore(cr);
}

/* Draw the captured frame for a closing transition (in device pixels).
 * SOURCE, not OVER: the snapshot is a full-surface capture and cairo's
 * default EXTEND_NONE gives transparent samples outside it, so one SOURCE
 * paint replaces the previous "clear the whole buffer, then blend the
 * snapshot" with a single write pass that never reads the destination.
 * Pixel-identical, but the ease frame no longer pays a full-buffer read. */
static int
transition_draw_snapshot(cairo_t *cr, struct transition *t)
{
    if (!t->snapshot) return 0;
    int scale = t->snap_scale ? t->snap_scale : 1;
    transition_advance(t);
    cairo_save(cr);
    cairo_scale(cr, 1.0 / scale, 1.0 / scale);
    cairo_set_source_surface(cr, t->snapshot,
                             t->horizontal ? t->y * scale : 0,
                             t->horizontal ? 0 : t->y * scale);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_restore(cr);
    return 1;
}

/* Open-ease snapshots: the same trick the close ease uses, applied to the
 * opening slide. The panel's resting frame is drawn once, captured, and
 * every following ease frame is one blit of it at the eased offset instead
 * of a full panel redraw. A content change (render_request) bumps
 * g_content_epoch; the snapshot is then dropped and the rest of the ease
 * draws live, so hover/search feedback is never frozen behind a stale
 * frame. The transition's own ticks set only the needs_render flag, not
 * the epoch, so the ease itself never invalidates the snapshot. */

/* Capture the resting frame for an open ease. The surface must already show
 * the panel at rest (no translation applied). src_y/src_h select the half of a
 * double-buffered surface being drawn: the snapshot covers just that half. */
static void
transition_open_capture(struct transition *t, cairo_surface_t *surface,
                        int scale, int src_y, int src_h)
{
    int w = cairo_image_surface_get_width(surface);
    int h = src_h;
    if (w <= 0 || h <= 0) return;
    cairo_surface_flush(surface);
    cairo_surface_t *snap =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(snap) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(snap);
        return;
    }
    cairo_t *sc = cairo_create(snap);
    cairo_set_source_surface(sc, surface, 0, -src_y);
    cairo_set_operator(sc, CAIRO_OPERATOR_SOURCE);
    cairo_paint(sc);
    cairo_destroy(sc);
    if (cairo_surface_status(snap) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(snap);
        return;
    }
    if (t->snapshot) cairo_surface_destroy(t->snapshot);
    t->snapshot = snap;
    t->snap_scale = scale ? scale : 1;
    t->open_snap = 1;
    t->snap_epoch = atomic_load(&g_content_epoch);
}

/* Drop an open-ease snapshot whose content went stale. Returns 1 when the
 * caller should draw live instead. */
static int
transition_open_stale(struct transition *t)
{
    if (!t->open_snap || !t->snapshot) return 0;
    if (atomic_load(&g_content_epoch) == t->snap_epoch) return 0;
    cairo_surface_destroy(t->snapshot);
    t->snapshot = NULL;
    t->open_snap = 0;
    t->snap_blocked = 1;   /* no recapture until the next open */
    return 1;
}

/* Free an open-ease snapshot at the end of its ease without the heap trim
 * the close path does: an open happens on every popup show, and trimming
 * there would add a stall right when the animation settles. */
static void
transition_open_finish(struct transition *t)
{
    if (t->open_snap && t->snapshot) {
        cairo_surface_destroy(t->snapshot);
        t->snapshot = NULL;
    }
    t->open_snap = 0;
}

struct tray_item {
    char id[512];
    char bus[256];
    char path[256];
    GDBusProxy *proxy;
    guint watch_id;
    guint signal_id;
    char *icon_name;
    char *icon_theme_path;
    char *menu_path;
    GVariant *pixmap;
    cairo_surface_t *icon;
    int is_menu;
    gboolean valid;
    uint32_t gen;
};

static struct tray_item g_tray[TRAY_MAX_ITEMS];

struct tray_ref {
    uint32_t gen;
};

static struct tray_item *
tray_find_by_gen(uint32_t gen)
{
    for (int i = 0; i < g_sni.n_tray; i++)
        if (g_tray[i].valid && g_tray[i].gen == gen)
            return &g_tray[i];
    return NULL;
}

static double
tray_width(void)
{
    if (g_sni.n_tray == 0) return 0;
    return g_sni.n_tray * TRAY_ICON_SIZE + (g_sni.n_tray - 1) * TRAY_SPACING;
}

static double
tray_icon_x(int i)
{
    double right = audio_icon_x() - TRAY_CLUSTER_GAP;
    return right - tray_width() + i * (TRAY_ICON_SIZE + TRAY_SPACING);
}

static double
right_cluster_limit(void)
{
    double left;
    if (g_sni.n_tray > 0) left = tray_icon_x(0);
    else if (g_box.audio_present) left = audio_icon_x();
    else left = net_icon_x();
    /* The workspace, tiling, and on-screen-keyboard toggles share the left end
     * of the pill. Reserve them so the taskbar clamp never runs underneath. */
    return left - OSK_RIGHT_GAP - WS_ICON_SIZE - TILING_ICON_GAP -
           TILING_ICON_SIZE - OSK_ICON_GAP - OSK_ICON_SIZE - 4;
}

static double
workspace_icon_x(void)
{
    return right_cluster_limit() + 4;
}

static double
tiling_icon_x(void)
{
    return workspace_icon_x() + WS_ICON_SIZE + TILING_ICON_GAP;
}

static double
osk_icon_x(void)
{
    return tiling_icon_x() + TILING_ICON_SIZE + OSK_ICON_GAP;
}

static int
tiling_icon_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, tiling_icon_x(), TILING_ICON_SIZE,
                             TILING_ICON_SIZE);
}

static int
osk_icon_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, osk_icon_x(), OSK_ICON_SIZE,
                             OSK_ICON_SIZE);
}

/* Centre of the notification bell. The volume and notification panels anchor
 * here so they line up with the calendar, which anchors on the clock. */
static double
show_desktop_x(void)
{
    return g_bar.width - SHOW_DESKTOP_W;
}

static int
show_desktop_hit_test(double px, double py)
{
    return in_rect(px, py, show_desktop_x(), 0, SHOW_DESKTOP_W, BAR_HEIGHT);
}

static double
bell_center_x(void)
{
    return show_desktop_x() - TRAY_GAP - NOTIF_ICON_SIZE / 2.0;
}

/* Left edge of the weather item. It sits outside the status pill, so the pill
 * and everything anchored to the right edge of the bar are unaffected -- only
 * the taskbar clamp in center_taskbar_items() has to make room for it. */
static double
wx_x(void)
{
    if (!wx_visible()) return 0;
    return workspace_icon_x() - PILL_PAD_X - TRAY_GAP - wx_width();
}

static int
workspace_icon_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, workspace_icon_x(), WS_ICON_SIZE, WS_ICON_SIZE);
}

static int
tray_hit_test(double px, double py)
{
    if (g_sni.n_tray == 0) return -1;
    for (int i = 0; i < g_sni.n_tray; i++) {
        if (bar_icon_hit_test(px, py, tray_icon_x(i), TRAY_ICON_SIZE, TRAY_ICON_SIZE))
            return i;
    }
    return -1;
}

static cairo_surface_t *
tray_surface_from_pixmap(GVariant *pixmap)
{
    gint32 best_w = 0, best_h = 0;
    const guint8 *best_data = NULL;
    int best_score = 1 << 30;

    GVariantIter iter;
    g_variant_iter_init(&iter, pixmap);
    GVariant *tuple;
    while ((tuple = g_variant_iter_next_value(&iter)) != NULL) {
        GVariant *wv = g_variant_get_child_value(tuple, 0);
        GVariant *hv = g_variant_get_child_value(tuple, 1);
        GVariant *dv = g_variant_get_child_value(tuple, 2);
        gint32 w = g_variant_get_int32(wv);
        gint32 h = g_variant_get_int32(hv);
        gsize len = g_variant_get_size(dv);
        if (w > 0 && h > 0 && len >= (gsize)w * (gsize)h * 4) {
            int score = (w >= TRAY_ICON_SIZE && h >= TRAY_ICON_SIZE)
                ? (w - TRAY_ICON_SIZE) + (h - TRAY_ICON_SIZE)
                : (TRAY_ICON_SIZE - w) + (TRAY_ICON_SIZE - h) + 10000;
            if (score < best_score) {
                best_score = score;
                best_w = w;
                best_h = h;
                best_data = g_variant_get_data(dv);
            }
        }
        g_variant_unref(wv);
        g_variant_unref(hv);
        g_variant_unref(dv);
        g_variant_unref(tuple);
    }
    if (!best_data || best_w <= 0 || best_h <= 0) return NULL;

    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                     best_w, best_h);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    unsigned char *out = cairo_image_surface_get_data(sf);
    int stride = cairo_image_surface_get_stride(sf);
    const unsigned char *src = best_data;
    for (int y = 0; y < best_h; y++) {
        memcpy(out + (size_t)y * (size_t)stride, src, (size_t)best_w * 4);
        src += (size_t)best_w * 4;
    }
    cairo_surface_mark_dirty(sf);
    return sf;
}

static void tray_item_fetch_props(struct tray_item *it);
static void tray_item_destroy(struct tray_item *it);

static void
tray_item_reload_icon(struct tray_item *it)
{
    SURFACE_CLEAR(it->icon);
    if (it->pixmap) {
        it->icon = tray_surface_from_pixmap(it->pixmap);
        if (it->icon) { render_request(); return; }
    }
    if (it->icon_name && it->icon_name[0]) {
        if (it->icon_theme_path && it->icon_theme_path[0]) {
            char p[1024];
            snprintf(p, sizeof(p), "%.480s/%s.png", it->icon_theme_path,
                     it->icon_name);
            cairo_surface_t *s = png_load(p, 64);
            if (s) {
                it->icon = s;
                render_request();
                return;
            }
            snprintf(p, sizeof(p), "%.480s/%s.svg", it->icon_theme_path,
                     it->icon_name);
            s = icon_load_svg(p, 64);
            if (s) {
                it->icon = s;
                render_request();
                return;
            }
        }
        it->icon = icon_load(it->icon_name);
        if (it->icon) { render_request(); return; }
    }
    render_request();
}

static void
tray_item_signal(GDBusConnection *connection, const char *sender_name,
                 const char *object_path, const char *interface_name,
                 const char *signal_name, GVariant *parameters,
                 gpointer user_data)
{
    (void)connection; (void)sender_name; (void)object_path;
    (void)interface_name; (void)parameters;
    struct tray_ref *ref = user_data;
    if (!ref) return;
    struct tray_item *it = tray_find_by_gen(ref->gen);
    if (!it) return;
    if (strcmp(signal_name, "NewIcon") == 0)
        tray_item_fetch_props(it);
    render_request();
}

static void
tray_call_finish(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *v = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), res, &err);
    if (err) g_clear_error(&err);
    if (v) g_variant_unref(v);
}

static void
tray_item_call(struct tray_item *it, const char *method, int x, int y)
{
    if (!it || !it->proxy) return;
    g_dbus_proxy_call(it->proxy, method, g_variant_new("(ii)", x, y),
                      G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
                      tray_call_finish, NULL);
    g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
}


#define TRAY_MENU_MAX       256
#define TRAY_MENU_ROW_ICON  20
#define TRAY_MENU_SEP_H     7
#define TRAY_MENU_MAX_W     360

struct tray_menu_entry {
    gint32 id;
    int depth;
    char *label;
    int enabled;
    int is_separator;
    int is_check;
    int is_radio;
    int toggle_state;
};

struct tray_menu_row {
    int e_idx;
    double y0, y1;
};

struct tray_menu {
    int open;
    int tray_idx;
    struct tray_menu_entry e[TRAY_MENU_MAX];
    int n;
    struct tray_menu_row row[TRAY_MENU_MAX];
    int n_row;
    double x, y;
    double w;
    int height;
    int hover_row;
    guint signal_id;
    uint32_t gen;                 /* bumped on every request; stale replies ignored */
    char bus[256];
    char path[256];
};

static struct tray_menu g_tm = { 0 };

static void tray_menu_fetch(void);
static void tray_menu_close(void);

static void
tray_menu_free_entries(void)
{
    for (int i = 0; i < g_tm.n; i++) {
        g_free(g_tm.e[i].label);
    }
    g_tm.n = 0;
    g_tm.n_row = 0;
}

static void
tray_menu_layout(void)
{
    g_tm.n_row = 0;
    double y = MENU_PADDING;
    double w = 2 * MENU_PADDING + TRAY_MENU_ROW_ICON + 8 + 24;
    int any_toggle = 0;

    for (int i = 0; i < g_tm.n && g_tm.n_row < TRAY_MENU_MAX; i++) {
        struct tray_menu_entry *e = &g_tm.e[i];
        g_tm.row[g_tm.n_row].e_idx = i;
        g_tm.row[g_tm.n_row].y0 = y;
        if (e->is_separator) {
            g_tm.row[g_tm.n_row].y1 = y + TRAY_MENU_SEP_H;
            y += TRAY_MENU_SEP_H;
        } else {
            g_tm.row[g_tm.n_row].y1 = y + MENU_ROW_HEIGHT;
            y += MENU_ROW_HEIGHT;
            if (e->label && e->label[0]) {
                double need = 2 * MENU_PADDING + TRAY_MENU_ROW_ICON + 8 +
                              e->depth * 10 + text_width_px(e->label);
                if (need > w) w = need;
            }
            if (e->is_check || e->is_radio) any_toggle = 1;
        }
        g_tm.n_row++;
    }
    y += MENU_PADDING;

    if (!any_toggle) w -= 26;
    if (w > TRAY_MENU_MAX_W) w = TRAY_MENU_MAX_W;
    if (w < 120) w = 120;
    g_tm.w = w;
    g_tm.height = (int)y;

    double ix = 0;
    if (g_tm.tray_idx >= 0 && g_tm.tray_idx < g_sni.n_tray)
        ix = tray_icon_x(g_tm.tray_idx) + TRAY_ICON_SIZE / 2.0;
    g_tm.x = popup_place_x(ix, w, 0);
    g_tm.y = popup_bottom_y(g_tm.height);
}

static void tray_menu_parse_one(GVariant *tuple, gint32 parent_id, int depth);

static void
tray_menu_parse_av(GVariant *av, gint32 parent_id, int depth)
{
    GVariantIter it;
    g_variant_iter_init(&it, av);
    GVariant *sv;
    while ((sv = g_variant_iter_next_value(&it)) != NULL) {
        GVariant *child = g_variant_get_variant(sv);
        g_variant_unref(sv);
        tray_menu_parse_one(child, parent_id, depth);
        g_variant_unref(child);
        if (g_tm.n >= TRAY_MENU_MAX) break;
    }
}

static void
tray_menu_parse_one(GVariant *tuple, gint32 parent_id, int depth)
{
    if (g_tm.n >= TRAY_MENU_MAX) return;
    GVariant *props = NULL, *sub = NULL;
    gint32 id;
    if (!g_variant_is_of_type(tuple, G_VARIANT_TYPE("(ia{sv}av)"))) return;
    g_variant_get(tuple, "(i@a{sv}@av)", &id, &props, &sub);

    struct tray_menu_entry *e = &g_tm.e[g_tm.n++];
    memset(e, 0, sizeof(*e));
    e->id = id;
    e->depth = depth;
    e->enabled = 1;
    e->toggle_state = -1;

    GVariant *v;
    v = g_variant_lookup_value(props, "label", G_VARIANT_TYPE_STRING);
    if (v) {
        e->label = g_strdup(g_variant_get_string(v, NULL));
        g_variant_unref(v);
    }
    v = g_variant_lookup_value(props, "enabled", G_VARIANT_TYPE_BOOLEAN);
    if (v) {
        e->enabled = g_variant_get_boolean(v);
        g_variant_unref(v);
    }
    v = g_variant_lookup_value(props, "type", G_VARIANT_TYPE_STRING);
    if (v) {
        const char *t = g_variant_get_string(v, NULL);
        e->is_separator = (strcmp(t, "separator") == 0);
        g_variant_unref(v);
    }
    v = g_variant_lookup_value(props, "toggle-type", G_VARIANT_TYPE_STRING);
    if (v) {
        const char *t = g_variant_get_string(v, NULL);
        e->is_check = (strcmp(t, "checkmark") == 0);
        e->is_radio = (strcmp(t, "radio") == 0);
        g_variant_unref(v);
    }
    v = g_variant_lookup_value(props, "toggle-state", G_VARIANT_TYPE_INT32);
    if (v) {
        e->toggle_state = g_variant_get_int32(v);
        g_variant_unref(v);
    }
    g_variant_unref(props);

    if (sub) {
        tray_menu_parse_av(sub, id, depth + 1);
        g_variant_unref(sub);
    }
}

static void
tray_menu_parse_items(GVariant *items, gint32 parent_id, int depth)
{
    GVariantIter iter;
    g_variant_iter_init(&iter, items);
    GVariant *tuple;
    while ((tuple = g_variant_iter_next_value(&iter)) != NULL) {
        tray_menu_parse_one(tuple, parent_id, depth);
        g_variant_unref(tuple);
        if (g_tm.n >= TRAY_MENU_MAX) break;
    }
}

static void
tray_menu_fetch_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    uint32_t gen = GPOINTER_TO_UINT(user_data);
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
    if (err) {
        g_clear_error(&err);
        return;
    }

    /* A newer fetch may have been issued (menu closed/reopened, or another
     * LayoutUpdated). Its reply is the only one that should populate the menu. */
    if (!g_tm.open || gen != g_tm.gen) {
        g_variant_unref(reply);
        return;
    }

    tray_menu_free_entries();
    GVariant *root_props, *children;
    guint32 rev;
    const char *rtype = g_variant_get_type_string(reply);

    if (strcmp(rtype, "(ua{sv}a(ia{sv}av))") == 0) {
        g_variant_get(reply, "(u@a{sv}@a(ia{sv}av))", &rev, &root_props,
                      &children);
        (void)rev;
        tray_menu_parse_items(children, 0, 0);
        g_variant_unref(children);
        g_variant_unref(root_props);
    } else if (strcmp(rtype, "(u(ia{sv}av))") == 0) {
        GVariant *root_tuple;
        g_variant_get(reply, "(u@(ia{sv}av))", &rev, &root_tuple);
        (void)rev;
        gint32 rid;
        GVariant *rprops, *rsub;
        g_variant_get(root_tuple, "(i@a{sv}@av)", &rid, &rprops, &rsub);
        if (rsub) {
            tray_menu_parse_av(rsub, rid, 0);
            g_variant_unref(rsub);
        }
        g_variant_unref(rprops);
        g_variant_unref(root_tuple);
    } else {
        g_variant_unref(reply);
        return;
    }
    g_variant_unref(reply);

    tray_menu_layout();
    if (g_tm.n_row == 0) {
        tray_menu_close();
        return;
    }
    render_request();
    popup_size_changed();
}

static void
tray_menu_fetch(void)
{
    if (!g_sni.dbus_conn || !g_tm.bus[0] || !g_tm.path[0]) return;
    const char *names[] = {
        "label", "enabled", "type", "toggle-type", "toggle-state",
        "icon-name", "icon-data", NULL
    };
    GVariant *props = g_variant_new_strv(names, -1);
    GVariant *params = g_variant_new("(ii@as)", 0, -1, props);
    g_tm.gen++;
    g_dbus_connection_call(g_sni.dbus_conn, g_tm.bus, g_tm.path,
        "com.canonical.dbusmenu", "GetLayout", params,
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
        tray_menu_fetch_done, GUINT_TO_POINTER(g_tm.gen));
    g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
}

static void
tray_menu_signal(GDBusConnection *connection, const char *sender_name,
                 const char *object_path, const char *interface_name,
                 const char *signal_name, GVariant *parameters,
                 gpointer user_data)
{
    (void)connection; (void)sender_name; (void)object_path;
    (void)interface_name; (void)parameters; (void)user_data;
    if (strcmp(signal_name, "LayoutUpdated") != 0) return;
    if (!g_tm.open) return;
    tray_menu_fetch();
}

static void
tray_menu_open(struct tray_item *it, int idx)
{
    if (!it || !it->menu_path || !it->menu_path[0]) {
        return;
    }
    tray_menu_close();
    g_tm.open = 1;
    g_tm.tray_idx = idx;
    g_tm.hover_row = -1;
    g_tm.height = 0;
    snprintf(g_tm.bus, sizeof(g_tm.bus), "%s", it->bus);
    snprintf(g_tm.path, sizeof(g_tm.path), "%s", it->menu_path);
    g_tm.signal_id = g_dbus_connection_signal_subscribe(g_sni.dbus_conn,
        it->bus, "com.canonical.dbusmenu", "LayoutUpdated", it->menu_path,
        NULL, G_DBUS_SIGNAL_FLAGS_NONE, tray_menu_signal, NULL, NULL);
    tray_menu_fetch();
    popup_size_changed();
}

static void
tray_menu_close(void)
{
    if (!g_tm.open) return;
    g_tm.open = 0;
    g_tm.hover_row = -1;
    if (g_tm.signal_id) {
        g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_tm.signal_id);
        g_tm.signal_id = 0;
    }
    tray_menu_free_entries();
    g_tm.bus[0] = 0;
    g_tm.path[0] = 0;
    g_tm.height = 0;
    popup_size_changed();
}

static int
tray_menu_hit_test(double px, double py)
{
    if (!g_tm.open) return -1;
    if (!in_rect(px, py, g_tm.x, g_tm.y, g_tm.w, g_tm.height)) return -1;
    for (int i = 0; i < g_tm.n_row; i++) {
        /* Row y0/y1 are panel-relative; the panel bottom-anchors inside the
         * surface, so offset by its y (which popup_reposition may move
         * without a re-layout). */
        double ry = py - g_tm.y;
        if (ry >= g_tm.row[i].y0 && ry < g_tm.row[i].y1) return i;
    }
    return -1;
}

static void
tray_menu_event_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
    if (err) {
        g_clear_error(&err);
    }
    if (v) g_variant_unref(v);
}

static void
tray_menu_click(int row_idx)
{
    if (row_idx < 0 || row_idx >= g_tm.n_row) return;
    struct tray_menu_entry *e = &g_tm.e[g_tm.row[row_idx].e_idx];
    if (e->is_separator || !e->enabled) return;
    if (!g_tm.bus[0] || !g_tm.path[0]) return;
    GVariant *data;
    if (e->is_check || e->is_radio)
        data = g_variant_new_boolean(e->toggle_state == 1 ? FALSE : TRUE);
    else
        data = g_variant_new_boolean(TRUE);
    GVariant *args = g_variant_new("(isvu)", e->id, "clicked", data, (guint)0);
    g_dbus_connection_call(g_sni.dbus_conn, g_tm.bus, g_tm.path,
        "com.canonical.dbusmenu", "Event", args,
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, tray_menu_event_done, NULL);
    g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
}

struct tray_async {
    uint32_t gen;
};

static struct tray_async *
tray_async_new(struct tray_item *it)
{
    struct tray_async *a = g_new0(struct tray_async, 1);
    a->gen = it->gen;
    return a;
}

static void
tray_item_fetch_props_done(GObject *source, GAsyncResult *res,
                           gpointer user_data)
{
    struct tray_async *a = user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), res,
                                               &err);
    struct tray_item *it = tray_find_by_gen(a->gen);
    if (!reply || !it) {
        if (reply) g_variant_unref(reply);
        else g_clear_error(&err);
        g_free(a);
        return;
    }
    g_free(a);

    GVariant *dict = g_variant_get_child_value(reply, 0);
    if (g_variant_is_of_type(dict, G_VARIANT_TYPE("a{sv}"))) {
        GVariant *v;
        v = g_variant_lookup_value(dict, "IconName", G_VARIANT_TYPE_STRING);
        if (v) {
            g_free(it->icon_name);
            it->icon_name = g_strdup(g_variant_get_string(v, NULL));
            g_variant_unref(v);
        }
        v = g_variant_lookup_value(dict, "IconThemePath", G_VARIANT_TYPE_STRING);
        if (v) {
            g_free(it->icon_theme_path);
            it->icon_theme_path = g_strdup(g_variant_get_string(v, NULL));
            g_variant_unref(v);
        }
        if (it->pixmap) g_variant_unref(it->pixmap);
        it->pixmap = NULL;
        v = g_variant_lookup_value(dict, "IconPixmap", G_VARIANT_TYPE("a(iiay)"));
        if (v) it->pixmap = v;
        v = g_variant_lookup_value(dict, "ItemIsMenu", G_VARIANT_TYPE_BOOLEAN);
        if (v) {
            it->is_menu = g_variant_get_boolean(v);
            g_variant_unref(v);
        }
        v = g_variant_lookup_value(dict, "Menu", G_VARIANT_TYPE_OBJECT_PATH);
        if (v) {
            g_free(it->menu_path);
            it->menu_path = g_strdup(g_variant_get_string(v, NULL));
            g_variant_unref(v);
        }
    }
    g_variant_unref(dict);
    g_variant_unref(reply);
    tray_item_reload_icon(it);
    render_request();
}

static void
tray_item_fetch_props(struct tray_item *it)
{
    if (!it || !it->proxy) return;
    g_dbus_proxy_call(it->proxy, "org.freedesktop.DBus.Properties.GetAll",
                      g_variant_new("(s)", "org.kde.StatusNotifierItem"),
                      G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
                      tray_item_fetch_props_done, tray_async_new(it));
}

static void
tray_item_proxy_ready(GObject *source, GAsyncResult *res, gpointer user_data)
{
    struct tray_async *a = user_data;
    GError *err = NULL;
    GDBusProxy *proxy = g_dbus_proxy_new_finish(res, &err);
    if (!proxy) { g_clear_error(&err); g_free(a); return; }
    struct tray_item *it = tray_find_by_gen(a->gen);
    if (!it) {
        g_object_unref(proxy);
        g_free(a);
        return;
    }
    it->proxy = proxy;
    tray_item_fetch_props(it);
    g_free(a);
}

static void
tray_item_destroy(struct tray_item *it)
{
    if (it->watch_id) g_bus_unwatch_name(it->watch_id);
    if (it->signal_id) g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, it->signal_id);
    if (it->proxy) g_object_unref(it->proxy);
    if (it->icon) cairo_surface_destroy(it->icon);
    if (it->pixmap) g_variant_unref(it->pixmap);
    g_free(it->icon_name);
    g_free(it->icon_theme_path);
    g_free(it->menu_path);
    memset(it, 0, sizeof(*it));
}

static void
tray_item_vanished(GDBusConnection *connection, const char *name,
                   gpointer user_data)
{
    (void)connection; (void)name;
    struct tray_ref *ref = user_data;
    if (!ref) return;
    struct tray_item *it = tray_find_by_gen(ref->gen);
    if (!it) return;
    char id[512];
    snprintf(id, sizeof(id), "%s", it->id);
    int idx = (int)(it - g_tray);
    int old_last = g_sni.n_tray - 1;
    tray_item_destroy(it);
    if (idx < g_sni.n_tray - 1)
        g_tray[idx] = g_tray[g_sni.n_tray - 1];
    g_sni.n_tray--;
    g_pointer.hover_tray = -1;
    /* The tray menu anchors by index: follow the swap, or close it when
     * the item it belongs to is the one that vanished. */
    if (g_tm.open) {
        if (g_tm.tray_idx == idx)
            tray_menu_close();
        else if (g_tm.tray_idx == old_last)
            g_tm.tray_idx = idx;
    }
    if (g_sni.dbus_conn) {
        /* Floating variant passed straight in: emit_signal sinks it into
         * the message. Do NOT unref after the call -- the message owns
         * the (single) floating reference, and freeing it here leaves
         * the queued message serializing a dead body (the clear-all
         * crash). */
        g_dbus_connection_emit_signal(g_sni.dbus_conn, NULL, "/StatusNotifierWatcher",
            "org.kde.StatusNotifierWatcher", "StatusNotifierItemUnregistered",
            g_variant_new("(s)", id), NULL);
    }
    render_request();
}

static GVariant *
tray_ids_variant(void)
{
    GVariantBuilder *b = g_variant_builder_new(G_VARIANT_TYPE("as"));
    for (int i = 0; i < g_sni.n_tray; i++)
        g_variant_builder_add(b, "s", g_tray[i].id);
    GVariant *v = g_variant_builder_end(b);
    g_variant_builder_unref(b);
    return v;
}

static void
tray_emit_props_changed(GDBusConnection *conn)
{
    GVariantBuilder props, invalid;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&props, "{sv}", "RegisteredStatusNotifierItems",
                          tray_ids_variant());
    g_variant_builder_init(&invalid, G_VARIANT_TYPE("as"));
    /* The outer variant is floating and emit_signal sinks it into the
     * message (no unref after -- see tray_item_vanished). The builders
     * are separate: they hold refs to tray_ids_variant()'s result that
     * must be released with clear once the outer variant has copied
     * the values. */
    g_dbus_connection_emit_signal(conn, NULL, "/StatusNotifierWatcher",
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.kde.StatusNotifierWatcher",
                      &props, &invalid),
        NULL);
    g_variant_builder_clear(&props);
    g_variant_builder_clear(&invalid);
}

static const char *
tray_register(const char *sender, const char *arg)
{
    if (!g_sni.dbus_conn || !arg) return NULL;
    char bus[256], path[256];
    if (arg[0] == '/') {
        snprintf(bus, sizeof(bus), "%s", sender);
        snprintf(path, sizeof(path), "%s", arg);
    } else if (arg[0] == ':') {
        snprintf(bus, sizeof(bus), "%s", arg);
        snprintf(path, sizeof(path), "/StatusNotifierItem");
    } else {
        const char *colon = strchr(arg, ':');
        if (colon) {
            size_t n = (size_t)(colon - arg);
            if (n >= sizeof(bus)) n = sizeof(bus) - 1;
            memcpy(bus, arg, n);
            bus[n] = '\0';
            snprintf(path, sizeof(path), "%s", colon + 1);
            if (!path[0]) snprintf(path, sizeof(path), "/StatusNotifierItem");
        } else {
            snprintf(bus, sizeof(bus), "%s", arg);
            snprintf(path, sizeof(path), "/StatusNotifierItem");
        }
    }

    for (int i = 0; i < g_sni.n_tray; i++) {
        if (strcmp(g_tray[i].bus, bus) == 0 && strcmp(g_tray[i].path, path) == 0)
            return g_tray[i].id;
    }

    if (g_sni.n_tray >= TRAY_MAX_ITEMS) return NULL;

    struct tray_item *it = &g_tray[g_sni.n_tray];
    memset(it, 0, sizeof(*it));
    it->valid = TRUE;
    it->gen = ++g_sni.tray_gen;
    snprintf(it->bus, sizeof(it->bus), "%s", bus);
    snprintf(it->path, sizeof(it->path), "%s", path);
    snprintf(it->id, sizeof(it->id), "%s:%s", bus, path);

    struct tray_ref *sig_ref = g_new0(struct tray_ref, 1);
    sig_ref->gen = it->gen;
    it->signal_id = g_dbus_connection_signal_subscribe(g_sni.dbus_conn,
        bus, "org.kde.StatusNotifierItem", NULL, path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, tray_item_signal, sig_ref, g_free);

    struct tray_ref *watch_ref = g_new0(struct tray_ref, 1);
    watch_ref->gen = it->gen;
    it->watch_id = g_bus_watch_name(G_BUS_TYPE_SESSION, bus,
        G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, tray_item_vanished, watch_ref,
        g_free);

    g_sni.n_tray++;
    g_pointer.hover_tray = tray_hit_test(g_pointer.x, g_pointer.y);

    g_dbus_proxy_new(g_sni.dbus_conn, G_DBUS_PROXY_FLAGS_NONE, NULL, bus, path,
                     "org.kde.StatusNotifierItem", NULL,
                     tray_item_proxy_ready, tray_async_new(it));
    render_request();
    return it->id;
}

static void
tray_watcher_method_call(GDBusConnection *connection, const char *sender,
                         const char *object_path, const char *interface_name,
                         const char *method_name, GVariant *parameters,
                         GDBusMethodInvocation *invocation,
                         gpointer user_data)
{
    (void)object_path; (void)interface_name; (void)user_data;

    if (strcmp(method_name, "RegisterStatusNotifierItem") == 0) {
        const char *arg = NULL;
        if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(s)")))
            g_variant_get(parameters, "(&s)", &arg);
        const char *id = tray_register(sender, arg);
        if (id) {
            g_dbus_connection_emit_signal(connection, NULL, "/StatusNotifierWatcher",
                "org.kde.StatusNotifierWatcher", "StatusNotifierItemRegistered",
                g_variant_new("(s)", id), NULL);
            tray_emit_props_changed(connection);
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (strcmp(method_name, "RegisterStatusNotifierHost") == 0) {
        g_dbus_connection_emit_signal(connection, NULL, "/StatusNotifierWatcher",
            "org.kde.StatusNotifierWatcher", "StatusNotifierHostRegistered",
            NULL, NULL);
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s", method_name);
    }
}

static GVariant *
tray_watcher_get_property(GDBusConnection *connection, const char *sender,
                          const char *object_path, const char *interface_name,
                          const char *property_name, GError **error,
                          gpointer user_data)
{
    (void)connection; (void)sender; (void)object_path;
    (void)interface_name; (void)error; (void)user_data;
    if (strcmp(property_name, "RegisteredStatusNotifierItems") == 0)
        return tray_ids_variant();
    if (strcmp(property_name, "IsStatusNotifierHostRegistered") == 0)
        return g_variant_new_boolean(TRUE);
    if (strcmp(property_name, "ProtocolVersion") == 0)
        return g_variant_new_int32(0);
    return NULL;
}

static const GDBusInterfaceVTable tray_watcher_vtable = {
    .method_call = tray_watcher_method_call,
    .get_property = tray_watcher_get_property,
};

static const char tray_watcher_xml[] =
    "<node>"
    "<interface name='org.kde.StatusNotifierWatcher'>"
    "<method name='RegisterStatusNotifierItem'>"
    "<arg type='s' name='service' direction='in'/>"
    "</method>"
    "<method name='RegisterStatusNotifierHost'>"
    "<arg type='s' name='service' direction='in'/>"
    "</method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'>"
    "<arg type='s' name='service'/>"
    "</signal>"
    "<signal name='StatusNotifierItemUnregistered'>"
    "<arg type='s' name='service'/>"
    "</signal>"
    "<signal name='StatusNotifierHostRegistered'/>"
    "</interface>"
    "</node>";

static void
tray_init(void)
{
    glib_ctx_ensure();

    if (g_sni.dbus_conn)
        return;

    GError *err = NULL;
    g_sni.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!g_sni.dbus_conn) {
        g_clear_error(&err);
        return;
    }

    g_sni.node = g_dbus_node_info_new_for_xml(tray_watcher_xml, &err);
    if (!g_sni.node) {
        g_clear_error(&err);
        g_object_unref(g_sni.dbus_conn);
        g_sni.dbus_conn = NULL;
        return;
    }

    g_sni.obj_reg = g_dbus_connection_register_object(g_sni.dbus_conn,
        "/StatusNotifierWatcher",
        g_sni.node->interfaces[0], &tray_watcher_vtable, NULL, NULL, &err);
    g_clear_error(&err);

    g_sni.owner = g_bus_own_name_on_connection(g_sni.dbus_conn,
        "org.kde.StatusNotifierWatcher",
        G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
        G_BUS_NAME_OWNER_FLAGS_REPLACE,
        NULL, NULL, NULL, NULL);

    notif_dbus_init();
}

static void
tray_shutdown(void)
{
    /* Drop an open DBusMenu's subscription and entries before the connection
     * goes away. Done inline rather than via tray_menu_close() because the
     * latter pokes the (already torn down) bar surfaces through
     * popup_size_changed(). */
    if (g_tm.signal_id) {
        g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_tm.signal_id);
        g_tm.signal_id = 0;
    }
    tray_menu_free_entries();
    g_tm.open = 0;
    g_tm.bus[0] = 0;
    g_tm.path[0] = 0;

    for (int i = 0; i < g_sni.n_tray; i++)
        tray_item_destroy(&g_tray[i]);
    g_sni.n_tray = 0;
    if (g_sni.owner) g_bus_unown_name(g_sni.owner);
    g_sni.owner = 0;
    /* Before the connection goes: notif_shutdown() unregisters its
     * object on g_sni.dbus_conn and would skip that with the pointer
     * already NULL. */
    notif_shutdown();
    if (g_sni.dbus_conn) {
        if (g_sni.obj_reg)
            g_dbus_connection_unregister_object(g_sni.dbus_conn, g_sni.obj_reg);
        g_object_unref(g_sni.dbus_conn);
        g_sni.dbus_conn = NULL;
    }
    if (g_sni.node) { g_dbus_node_info_unref(g_sni.node); g_sni.node = NULL; }
    if (g_sni.glib_ctx) {
        g_main_context_pop_thread_default(g_sni.glib_ctx);
        g_main_context_unref(g_sni.glib_ctx);
        g_sni.glib_ctx = NULL;
    }
}

static void
clock_rearm(void)
{
    if (g_sni.clock_fd < 0) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t now = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    int64_t ns_per_min = 60LL * 1000000000;
    int64_t next = ((now / ns_per_min) + 1) * ns_per_min;
    int64_t delta = next - now;
    struct itimerspec its = {
        .it_value = { .tv_sec = delta / 1000000000, .tv_nsec = delta % 1000000000 },
    };
    timerfd_settime(g_sni.clock_fd, 0, &its, NULL);
}

/* True when at least one surface is configured, dirty and not waiting on a
 * frame callback. A poll that returns with this true lets the main loop draw
 * immediately instead of parking on GLib's next timeout with a frame pending. */
static int
render_due(void)
{
    return (g_bar.needs_render && g_bar.configured && !g_bar.frame_pending) ||
           (g_bar.fly_ps.needs_render && g_bar.fly_ps.surf_configured &&
            !g_bar.fly_ps.frame_pending) ||
           (g_bar.menu_ps.needs_render && g_bar.menu_ps.surf_configured &&
            !g_bar.menu_ps.frame_pending) ||
           (g_bar.osk_ps.needs_render && g_bar.osk_ps.surf_configured &&
            !g_bar.osk_ps.frame_pending);
}

/* Fds currently registered with main_epoll_fd by glib_epoll_poll().
 * GLib drops fds from its poll set when sources die; without DEL here
 * the kernel keeps those files (and stale fd numbers) alive forever.
 * Grown dynamically so registrations past any fixed cap still get DELed. */
static int *g_epoll_tracked;
static int g_epoll_tracked_n;
static int g_epoll_tracked_cap;

static int
epoll_fd_in_set(int fd, GPollFD *ufds, guint nfds)
{
    for (guint i = 0; i < nfds; i++)
        if (ufds[i].fd == fd) return 1;
    return 0;
}

static gint
glib_epoll_poll(GPollFD *ufds, guint nfds, gint timeout_ms)
{
    if (g_sni.main_epoll_fd < 0)
        return g_poll(ufds, nfds, timeout_ms);

    /* Deregister whatever GLib no longer polls, then refresh the set. */
    int kept = 0;
    for (int i = 0; i < g_epoll_tracked_n; i++) {
        int fd = g_epoll_tracked[i];
        if (epoll_fd_in_set(fd, ufds, nfds)) {
            g_epoll_tracked[kept++] = fd;
        } else {
            epoll_ctl(g_sni.main_epoll_fd, EPOLL_CTL_DEL, fd, NULL);
        }
    }
    g_epoll_tracked_n = kept;

    for (guint i = 0; i < nfds; i++) {
        uint32_t ev = 0;
        if (ufds[i].events & G_IO_IN) ev |= EPOLLIN;
        if (ufds[i].events & G_IO_OUT) ev |= EPOLLOUT;
        if (ufds[i].events & G_IO_HUP) ev |= EPOLLHUP;
        if (ufds[i].events & G_IO_ERR) ev |= EPOLLERR;
        struct epoll_event ge = { .events = ev, .data.fd = ufds[i].fd };
        int registered = 0;
        if (ufds[i].fd >= 0) {
            if (epoll_ctl(g_sni.main_epoll_fd, EPOLL_CTL_ADD, ufds[i].fd, &ge) == 0) {
                registered = 1;
            } else if (errno == EEXIST &&
                       epoll_ctl(g_sni.main_epoll_fd, EPOLL_CTL_MOD, ufds[i].fd, &ge) == 0) {
                registered = 1;
            }
        }
        /* Track only fds that actually registered: DELeting a failed ADD
         * is harmless but pointless, and tracking it would pin the
         * number against a future, unrelated fd with the same number. */
        if (registered) {
            int seen = 0;
            for (int k = 0; k < g_epoll_tracked_n; k++)
                if (g_epoll_tracked[k] == ufds[i].fd) { seen = 1; break; }
            if (!seen) {
                if (g_epoll_tracked_n == g_epoll_tracked_cap) {
                    int nc = g_epoll_tracked_cap ? g_epoll_tracked_cap * 2 : 64;
                    int *nt = realloc(g_epoll_tracked, (size_t)nc * sizeof(*nt));
                    if (!nt) {
                        /* Untracked: falls back to the pre-tracking leak
                         * for this fd only. */
                        continue;
                    }
                    g_epoll_tracked = nt;
                    g_epoll_tracked_cap = nc;
                }
                g_epoll_tracked[g_epoll_tracked_n++] = ufds[i].fd;
            }
        }
    }

    while (wl_display_prepare_read(g_wl.display) != 0)
        wl_display_dispatch_pending(g_wl.display);
    wl_display_flush(g_wl.display);

    /* prepare_read() above may have dispatched a Wayland callback that marked
     * a surface dirty after the main loop's render pass. Don't let that frame
     * sit behind a long GLib timeout; come straight back and draw it. */
    if (render_due())
        timeout_ms = 0;

    struct epoll_event evs[8];
    int n = epoll_wait(g_sni.main_epoll_fd, evs, 8, timeout_ms);

    int wl_readable = 0;
    int wl_dead = 0;
    int clock_ticked = 0;
    int sys_ticked = 0;
    int apps_ticked = 0;
    for (int i = 0; i < n; i++) {
        if (evs[i].data.fd == g_sni.wl_fd) {
            if (evs[i].events & EPOLLIN) wl_readable = 1;
            if (evs[i].events & (EPOLLHUP | EPOLLERR)) wl_dead = 1;
            continue;
        }
        if (evs[i].data.fd == g_sni.clock_fd) clock_ticked = 1;
        if (evs[i].data.fd == g_box.sys_fd) sys_ticked = 1;
        if (evs[i].data.fd == g_app.apps_fd) apps_ticked = 1;
    }

    if (clock_ticked) {
        uint64_t expirations;
        if (read(g_sni.clock_fd, &expirations, sizeof(expirations)) < 0)
            (void)0;
        net_update();
        audio_update();
        time_now(g_box.time_str, sizeof(g_box.time_str));
        render_request();
        clock_rearm();
    }

    if (sys_ticked) {
        uint64_t expirations;
        if (read(g_box.sys_fd, &expirations, sizeof(expirations)) < 0)
            (void)0;
        sys_tick();
    }

    if (apps_ticked)
        apps_watch_handle();

    if (wl_readable) {
        if (wl_display_read_events(g_wl.display) < 0)
            wl_dead = 1;
    } else {
        wl_display_cancel_read(g_wl.display);
    }

    if (wl_dead)
        g_app.running = 0;

    int ret = 0;
    for (guint i = 0; i < nfds; i++) {
        ufds[i].revents = 0;
        for (int j = 0; j < n; j++) {
            if (evs[j].data.fd == ufds[i].fd) {
                if (evs[j].events & EPOLLIN) ufds[i].revents |= G_IO_IN;
                if (evs[j].events & EPOLLOUT) ufds[i].revents |= G_IO_OUT;
                if (evs[j].events & EPOLLHUP) ufds[i].revents |= G_IO_HUP;
                if (evs[j].events & EPOLLERR) ufds[i].revents |= G_IO_ERR;
                if (ufds[i].revents) ret++;
                break;
            }
        }
    }
    return ret;
}

static char *
pinned_config_path(void)
{
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    static char path[512];
    snprintf(path, sizeof(path), "%s/.config/jtlab/pinned", home);
    return path;
}

static void
pinned_save(void)
{
    char dir[512];
    const char *home = getenv("HOME");
    snprintf(dir, sizeof(dir), "%s/.config/jtlab", home ? home : "/tmp");
    mkdir(dir, 0755);

    /* Write-then-rename: an interrupted in-place rewrite would leave a
     * truncated pin list behind. */
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s.tmp", pinned_config_path());
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_app.n_pinned; i++) {
        const char *id = g_app.apps[g_app.pinned[i]].desktop_id;
        fprintf(f, "%s\n", id ? id : g_app.apps[g_app.pinned[i]].exec);
    }
    if (fclose(f) != 0) {
        unlink(tmp);
        return;
    }
    rename(tmp, pinned_config_path());
}

/* Append an app to the pinned list, growing the backing array when needed.
 * Returns 1 on success, 0 only if the array could not be grown. */
static int
pinned_append(int app_idx)
{
    if (g_app.n_pinned >= g_app.pinned_cap) {
        int new_cap = g_app.pinned_cap ? g_app.pinned_cap * 2 : 16;
        int *new_pinned = realloc(g_app.pinned, (size_t)new_cap * sizeof(int));
        if (!new_pinned) return 0;
        g_app.pinned = new_pinned;
        g_app.pinned_cap = new_cap;
    }
    g_app.pinned[g_app.n_pinned++] = app_idx;
    return 1;
}

static void
pinned_load(void)
{
    FILE *f = fopen(pinned_config_path(), "r");
    if (!f) return;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        desktop_file_trim(line);
        if (!line[0]) continue;
        int found = -1;
        for (int i = 0; i < g_app.n_apps; i++) {
            const char *id = g_app.apps[i].desktop_id;
            if ((id && strcmp(id, line) == 0) ||
                strcmp(g_app.apps[i].exec, line) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) continue;
        if (!pinned_append(found)) break;
    }
    fclose(f);
}

static int
pinned_is(int app_idx)
{
    for (int i = 0; i < g_app.n_pinned; i++)
        if (g_app.pinned[i] == app_idx) return 1;
    return 0;
}

static void
pinned_toggle(int app_idx)
{
    for (int i = 0; i < g_app.n_pinned; i++) {
        if (g_app.pinned[i] == app_idx) {
            pinned_drop(i);
            return;
        }
    }
    if (!pinned_append(app_idx)) return;
    pinned_save();
    pinned_recalc_layout();
    toplevel_recalc_layout();
    render_request();
}

static int
mid_pinned_is(int app_idx)
{
    for (int i = 0; i < g_app.n_mid_pinned; i++)
        if (g_app.mid_pinned[i] == app_idx) return 1;
    return 0;
}

static void
mkdir_p_parents(const char *path)
{
    char tmp[512];
    size_t len;

    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (len == 0) return;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            char c = *p;
            *p = '\0';
            mkdir(tmp, 0755);
            *p = c;
        }
    }
}

/* Atomic file replace for caches: the caller opens path.tmp through
 * write_atomic_begin() and writes the whole file; only a complete, flushed
 * file is renamed into place, so a crash mid-write never leaves a torn cache
 * behind. write_atomic_end() drops the tmp file on any failure and reports
 * whether the rename landed. */
static FILE *
write_atomic_begin(const char *path, char *tmp, size_t tmpsz)
{
    snprintf(tmp, tmpsz, "%s.tmp", path);
    return fopen(tmp, "w");
}

static int
write_atomic_end(const char *path, const char *tmp, FILE *f)
{
    if (!f) return 0;
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

static char *
mid_pinned_config_path(void)
{
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    static char path[512];
    snprintf(path, sizeof(path), "%s/.cache/jt/JTLab/pinned/panel.txt", home);
    return path;
}

static void
mid_pinned_save(void)
{
    const char *path = mid_pinned_config_path();
    mkdir_p_parents(path);

    char tmp[640];
    FILE *f = write_atomic_begin(path, tmp, sizeof(tmp));
    if (!f) return;
    for (int i = 0; i < g_app.n_mid_pinned; i++) {
        const char *id = g_app.apps[g_app.mid_pinned[i]].desktop_id;
        fprintf(f, "%s\n", id ? id : g_app.apps[g_app.mid_pinned[i]].exec);
    }
    write_atomic_end(path, tmp, f);
}

static void
mid_pinned_load(void)
{
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";

    char old_path[512];
    snprintf(old_path, sizeof(old_path), "%s/.config/jtlab/midpinned", home);

    FILE *f = fopen(mid_pinned_config_path(), "r");
    if (!f) f = fopen(old_path, "r");
    if (!f) {
        /* No saved state: default to pinning all discovered apps. */
        if (g_app.n_apps > 0) {
            int *np = realloc(g_app.mid_pinned, (size_t)g_app.n_apps * sizeof(int));
            if (np) {
                g_app.mid_pinned = np;
                g_app.mid_pinned_cap = g_app.n_apps;
                g_app.n_mid_pinned = 0;
                for (int i = 0; i < g_app.n_apps; i++)
                    g_app.mid_pinned[g_app.n_mid_pinned++] = i;
                mid_pinned_save();
            }
        }
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        desktop_file_trim(line);
        if (!line[0]) continue;
        int found = -1;
        for (int i = 0; i < g_app.n_apps; i++) {
            const char *id = g_app.apps[i].desktop_id;
            if ((id && strcmp(id, line) == 0) ||
                strcmp(g_app.apps[i].exec, line) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) continue;
        if (g_app.n_mid_pinned >= g_app.mid_pinned_cap) {
            int new_cap = g_app.mid_pinned_cap ? g_app.mid_pinned_cap * 2 : 16;
            int *np = realloc(g_app.mid_pinned, (size_t)new_cap * sizeof(int));
            if (!np) break;
            g_app.mid_pinned = np;
            g_app.mid_pinned_cap = new_cap;
        }
        g_app.mid_pinned[g_app.n_mid_pinned++] = found;
    }
    fclose(f);
}

static void
mid_pinned_toggle(int app_idx)
{
    for (int i = 0; i < g_app.n_mid_pinned; i++) {
        if (g_app.mid_pinned[i] == app_idx) {
            memmove(&g_app.mid_pinned[i], &g_app.mid_pinned[i + 1],
                    (size_t)(g_app.n_mid_pinned - i - 1) * sizeof(int));
            g_app.n_mid_pinned--;
            mid_pinned_save();
            render_request();
            return;
        }
    }
    if (g_app.n_mid_pinned >= g_app.mid_pinned_cap) {
        int new_cap = g_app.mid_pinned_cap ? g_app.mid_pinned_cap * 2 : 16;
        int *np = realloc(g_app.mid_pinned, (size_t)new_cap * sizeof(int));
        if (!np) return;
        g_app.mid_pinned = np;
        g_app.mid_pinned_cap = new_cap;
    }
    g_app.mid_pinned[g_app.n_mid_pinned++] = app_idx;
    mid_pinned_save();
    render_request();
}

static void
pinned_free(void)
{
    free(g_app.pinned);
    g_app.pinned = NULL;
    g_app.n_pinned = 0;
    g_app.pinned_cap = 0;
}

static void
exec_clean(const char *src, char *dst, size_t dst_sz)
{
    size_t di = 0;
    for (size_t i = 0; src[i] && di < dst_sz - 1; ) {
        if (src[i] == '@' && src[i + 1] == '@') {
            i += 2;
            while (src[i] && src[i] != '@' && src[i] != ' ') i++;
            if (src[i] == '@') i++;
            while (src[i] == ' ') i++;
            continue;
        }
        if (src[i] == '%' && src[i + 1] && strchr("ufUFdDnNicvm", src[i + 1])) {
            i += 2;
            if (di > 0 && dst[di - 1] == ' ') di--;
            continue;
        }
        dst[di++] = src[i++];
    }
    dst[di] = '\0';
}

static void
create_desktop_shortcut(int app_idx)
{
    if (app_idx < 0 || app_idx >= g_app.n_apps) return;
    const struct app_entry *a = &g_app.apps[app_idx];

    const char *home = getenv("HOME");
    if (!home || !*home) return;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/Desktop", home);

    const char *cfg = getenv("XDG_CONFIG_HOME");
    char cfgpath[PATH_MAX];
    if (cfg && *cfg)
        snprintf(cfgpath, sizeof(cfgpath), "%s/user-dirs.dirs", cfg);
    else
        snprintf(cfgpath, sizeof(cfgpath), "%s/.config/user-dirs.dirs", home);

    FILE *cf = fopen(cfgpath, "r");
    if (cf) {
        char line[512];
        while (fgets(line, sizeof(line), cf)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "XDG_DESKTOP_DIR=", 16) != 0) continue;
            char *v = p + 16;
            while (*v == ' ' || *v == '\t') v++;
            size_t l = strlen(v);
            while (l && (v[l - 1] == '\n' || v[l - 1] == '\r' ||
                         v[l - 1] == ' ' || v[l - 1] == '\t'))
                v[--l] = '\0';
            if (l >= 2 && v[0] == '"' && v[l - 1] == '"') {
                v[l - 1] = '\0';
                v++;
                l -= 2;
            }
            if (strncmp(v, "$HOME/", 6) == 0)
                snprintf(dir, sizeof(dir), "%s/%s", home, v + 6);
            else if (strcmp(v, "$HOME") == 0)
                snprintf(dir, sizeof(dir), "%s", home);
            else if (v[0] == '/')
                snprintf(dir, sizeof(dir), "%s", v);
            break;
        }
        fclose(cf);
    }

    mkdir(dir, 0755);

    char name[256];
    if (a->desktop_id && a->desktop_id[0]) {
        snprintf(name, sizeof(name), "%s", a->desktop_id);
        size_t nl = strlen(name);
        if (nl < 8 || strcasecmp(name + nl - 8, ".desktop") != 0)
            snprintf(name, sizeof(name), "%s.desktop", a->desktop_id);
    } else {
        char base[200];
        size_t j = 0;
        for (const char *s = a->name ? a->name : "app"; *s && j + 1 < sizeof(base); s++) {
            unsigned char c = (unsigned char)*s;
            if (isalnum(c) || c == '-' || c == '_')
                base[j++] = (char)c;
            else if (j && base[j - 1] != '-')
                base[j++] = '-';
        }
        if (!j) base[j++] = 'a', base[j++] = 'p', base[j++] = 'p';
        base[j] = '\0';
        snprintf(name, sizeof(name), "%s.desktop", base);
    }

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);

    struct stat st;
    if (stat(path, &st) == 0)
        return;

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "[Desktop Entry]\nType=Application\n");
    fprintf(f, "Name=%s\n", a->name ? a->name : "App");
    fprintf(f, "Exec=%s\n", a->exec ? a->exec : "");
    if (a->icon_name && a->icon_name[0])
        fprintf(f, "Icon=%s\n", a->icon_name);
    fprintf(f, "Terminal=%s\n", a->terminal ? "true" : "false");
    fclose(f);
    chmod(path, 0755);
}

/* Run a command, optionally in a terminal. */
static void
run_cmd(const char *cmd, int terminal)
{
    if (!cmd || !cmd[0]) return;
    char clean[512];
    exec_clean(cmd, clean, sizeof(clean));
    if (!clean[0]) return;
    char buf[1024];
    if (terminal)
        snprintf(buf, sizeof(buf), "%s %s", TERMINAL_CMD, clean);
    else
        snprintf(buf, sizeof(buf), "%s", clean);

    posix_spawnattr_t attr;
    posix_spawn_file_actions_t fa;
    if (posix_spawnattr_init(&attr) != 0)
        return;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        posix_spawnattr_destroy(&attr);
        return;
    }

    short flags = POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF;
    posix_spawnattr_setflags(&attr, flags);
    sigset_t sigdefault;
    sigemptyset(&sigdefault);
    sigaddset(&sigdefault, SIGCHLD);
    posix_spawnattr_setsigdefault(&attr, &sigdefault);

    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_adddup2(&fa, 0, 1);
    posix_spawn_file_actions_adddup2(&fa, 0, 2);

    DIR *d = opendir("/proc/self/fd");
    if (d) {
        int dfd = dirfd(d);
        struct dirent *e;
        while ((e = readdir(d))) {
            char *end = NULL;
            long fd = strtol(e->d_name, &end, 10);
            if (end == e->d_name || *end) continue;
            if (fd > 2 && (int)fd != dfd)
                posix_spawn_file_actions_addclose(&fa, (int)fd);
        }
        posix_spawn_file_actions_addclose(&fa, dfd);
        closedir(d);
    }

    char sh[] = "sh";
    char dash_c[] = "-c";
    char *const argv[] = {sh, dash_c, buf, NULL};
    pid_t pid;
    int spawn_rc = posix_spawn(&pid, "/bin/sh", &fa, &attr, argv, environ);
    if (spawn_rc != 0)
        fprintf(stderr, "jtlab: failed to launch command (spawn error %d)\n",
                spawn_rc);

    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
}

/* jthub is the hub overlay; the weather item toggles it.  Its control socket
 * doubles as the liveness check: a successful connect means it is running. */
static int
jthub_ctl(const char *cmd)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char path[256];
    if (!rt || !rt[0]) rt = "/tmp";
    int n = snprintf(path, sizeof(path), "%s/jthub-ctl.sock", rt);
    if (n < 0 || (size_t)n >= sizeof(path)) return 0;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }
    if (cmd) {
        char buf[64];
        n = snprintf(buf, sizeof(buf), "%s\n", cmd);
        if (n > 0) {
            ssize_t wr = write(fd, buf, (size_t)n);
            (void)wr;
        }
    }
    close(fd);
    return 1;
}

/* While the hub overlay runs the bar is kept above it (OVERLAY), so the
 * hub does not need to know anything about the bar: the bar is simply
 * composited in front of its dark layer.  The hub is a separate process,
 * so its control socket doubles as the state probe. */
static int hub_was_running;

static void
jthub_toggle(void)
{
    if (jthub_ctl("quit")) {
        /* It exits on its own; drop the promotion right away. */
        hub_was_running = 0;
        fs_set_bar_layer(g_bar.fs_revealed);
        return;
    }
    run_cmd("jthub", 0);
    /* Its socket appears a moment later: promote now so the bar is never
     * briefly behind the hub. */
    hub_was_running = 1;
    fs_set_bar_layer(1);
}

static gboolean
hub_layer_tick(gpointer unused)
{
    (void)unused;
    int running = jthub_ctl(NULL) ? 1 : 0;

    if (running != hub_was_running) {
        hub_was_running = running;
        fs_set_bar_layer(running || g_bar.fs_revealed);
    }
    return G_SOURCE_CONTINUE;
}

/* Rainbow timer state; declared here so launch helpers can tell whether the
 * apps they start should open in rainbow mode. */
static guint rainbow_timer_id;

/* Launch one of the companion GUIs with the current wallpaper accent. The
 * color is quoted because run_cmd() hands the string to /bin/sh. When JTLab is
 * in rainbow mode the app is started with the same flag, so a freshly launched
 * window does not briefly show the static accent. The locker uses the plain
 * form below: it reads the shared boot config itself. */
static void
theme_run_app_ex(const char *cmd, int rainbow)
{
    if (!cmd || !cmd[0])
        return;
    char with_accent[768];
    int n = snprintf(with_accent, sizeof(with_accent), "%s '#%06X'",
                     cmd, g_theme.accent & 0xFFFFFF);
    if (n < 0 || (size_t)n >= sizeof(with_accent))
        return;
    if (rainbow && (size_t)n + sizeof(" rainbow") <= sizeof(with_accent))
        memcpy(with_accent + n, " rainbow", sizeof(" rainbow"));
    run_cmd(with_accent, 0);
}

static void
theme_run_app(const char *cmd)
{
    theme_run_app_ex(cmd, 0);
}

/* Send one line to a companion app's Unix socket in XDG_RUNTIME_DIR; a missing
 * socket simply means that app is not running. */
static void
theme_send_line(const char *app, const char *msg)
{
    char path[256];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(path, sizeof(path), "%s/%s-ctl.sock", rt, app);

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path))
        return;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        size_t len = strlen(msg);
        size_t sent = 0;
        while (sent < len) {
            ssize_t n = send(fd, msg + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            sent += (size_t)n;
        }
    }
    close(fd);
}

/* Send the live accent to a running companion window. */
static void
theme_send_accent(const char *app)
{
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "accent #%06X\n", g_theme.accent & 0xFFFFFF);
    theme_send_line(app, cmd);
}

static void
theme_send_wallpaper_accent(int include_settings)
{
    theme_send_accent("jtnetworks");
    theme_send_accent("jtpolkit");
    theme_send_accent("jtspeedtest");
    theme_send_accent("jtupdate");
    theme_send_accent("jarch");
    theme_send_accent("jtwpi");
    theme_send_accent("jtimv");
    /* jtsettings normally triggers the toggle; feeding the accent back to it
     * here would make it call jtlabctl again. */
    if (include_settings)
        theme_send_accent("jtsettings");
    theme_send_accent("jtfiles");
    theme_send_accent("jterm");
    /* The compositor uses the same line protocol for the SSD close button and
     * the snap overlay, so a missing socket just means jtlabwc is not up yet. */
    theme_send_accent("jtlabwc");
    /* jtcontrold relays the accent to the JT Control app on the phone. */
    theme_send_accent("jtcontrold");

    /* Persist the accent for jtgreeter/jtgreeter --lock across sessions. */
    char jtgreeterctl[128];
    snprintf(jtgreeterctl, sizeof(jtgreeterctl),
             "/usr/local/bin/jtgreeterctl '#%06X'", g_theme.accent & 0xFFFFFF);
    run_cmd(jtgreeterctl, 0);
}

static void
theme_update_open_apps(void)
{
    theme_send_wallpaper_accent(1);
}

/* Mirror a rainbow toggle to every companion that receives accents from the
 * bar. jtsettings is deliberately excluded: it is the usual source of the
 * toggle and would echo it straight back to jtlabctl. */
static void
theme_broadcast_rainbow(int on)
{
    const char *msg = on ? "rainbow on\n" : "rainbow off\n";
    theme_send_line("jtnetworks", msg);
    theme_send_line("jtpolkit", msg);
    theme_send_line("jtspeedtest", msg);
    theme_send_line("jtupdate", msg);
    theme_send_line("jarch", msg);
    theme_send_line("jtwpi", msg);
    theme_send_line("jtimv", msg);
    theme_send_line("jtfiles", msg);
    theme_send_line("jterm", msg);
    theme_send_line("jthub", msg);
    theme_send_line("jtsettings", msg);
    theme_send_line("jtlabwc", msg);
    theme_send_line("jtcontrold", msg);
    /* jtgreeter reads /etc/jt/rainbow.conf, which jtsettings owns. */
}

/* ------------------------------------------------------------------ */
/*  Rainbow accent mode (jtlabctl rainbow)                            */
/* ------------------------------------------------------------------ */

static int64_t rainbow_start_us;
static unsigned theme_pick_wallpaper_accent(void);

static unsigned
rainbow_color(double t)
{
    double phase = fmod(t, 8.0);
    if (phase < 0.0)
        phase += 8.0;
    double h = phase * 0.75;
    int i = (int)h;
    double f = h - i, q = 1.0 - f;
    double r = 0.0, g = 0.0, b = 0.0;
    switch (i) {
    case 0: r = 1.0; g = f;   b = 0.0; break;
    case 1: r = q;   g = 1.0; b = 0.0; break;
    case 2: r = 0.0; g = 1.0; b = f;   break;
    case 3: r = 0.0; g = q;   b = 1.0; break;
    case 4: r = f;   g = 0.0; b = 1.0; break;
    default:r = 1.0; g = 0.0; b = q;   break;
    }
    return ((unsigned)lround(r * 255.0) << 16) |
           ((unsigned)lround(g * 255.0) << 8) |
           (unsigned)lround(b * 255.0);
}

static gboolean
rainbow_tick(gpointer data)
{
    (void)data;
    double t = (double)(g_get_monotonic_time() - rainbow_start_us) / 1000000.0;
    unsigned rgb = rainbow_color(t);
    /* Avoid dirtying the bar, flyout, menu and OSK when the quantized hue did
     * not actually change. */
    if (g_theme.accent == rgb)
        return G_SOURCE_CONTINUE;
    theme_set_accent(rgb);
    render_request();
    return G_SOURCE_CONTINUE;
}

static void
rainbow_set(int on)
{
    int was_on = rainbow_timer_id != 0;
    if (!on) {
        if (!was_on)
            return;
        if (rainbow_timer_id && g_sni.glib_ctx) {
            GSource *s = g_main_context_find_source_by_id(g_sni.glib_ctx,
                                                           rainbow_timer_id);
            if (s)
                g_source_destroy(s);
        }
        rainbow_timer_id = 0;
        /* Wallpaper changes are ignored while rainbow owns the accent, so run
         * the wallpaper picker again here. The control handler pushes the
         * freshly picked colour to the same client list used for wallpaper
         * changes (excluding jtsettings) after broadcasting rainbow off. */
        theme_set_accent(theme_pick_wallpaper_accent());
        render_request();
        return;
    }
    /* A repeated "on" must not restart the hue wheel. */
    if (was_on)
        return;
    rainbow_start_us = g_get_monotonic_time();
    if (g_sni.glib_ctx) {
        GSource *src = g_timeout_source_new(100);
        g_source_set_callback(src, rainbow_tick, NULL, NULL);
        rainbow_timer_id = g_source_attach(src, g_sni.glib_ctx);
        g_source_unref(src);
    }
    rainbow_tick(NULL);
}

/* jtsettings writes this at boot/shared runtime so all JTLab companions start
 * in the same rainbow state. Call after the wallpaper accent has been loaded;
 * rainbow off re-runs the wallpaper picker from the same state. */
static void
rainbow_load_system(void)
{
    FILE *f = fopen("/etc/jt/rainbow.conf", "r");
    if (!f)
        return;
    char line[128];
    int on = 0;
    if (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl)
            *nl = '\0';
        static const char prefix[] = "rainbow=";
        if (!strncmp(line, prefix, sizeof(prefix) - 1))
            on = !strcmp(line + sizeof(prefix) - 1, "on");
    }
    fclose(f);
    if (on) {
        rainbow_set(1);
        /* Clients may already be running from before the bar restarted, so
         * push the persisted rainbow state out at startup too. Newly launched
         * clients also receive it via their command line. */
        theme_broadcast_rainbow(1);
    }
}

/* The scrollable app list region for a given menu body height. Single source of
 * truth for where rows are drawn and hit-tested: double vertical padding on
 * top/bottom plus the search bar below the list. */
static void
menu_list_area(double mh_body, double *top, double *bottom)
{
    double pad = menu_vert_pad();
    *top = 2 * pad;
    *bottom = mh_body - 2 * pad - MENU_SEARCH_H - 2 * pad;
}

/* Every pixel the launcher menu can touch: power column, app list and the
 * middle pinned column. The popup surface is exactly this wide (not the whole
 * output), so clearing and easing blit only the area that can change. */
static int
menu_surface_width(void)
{
    return MENU_WIDTH + POWER_COL_W + MENU_MID_GAP;
}

/* Number of full app rows that fit in the visible list region, derived from
 * the actual geometry so the list shows as many entries as fit without a
 * hand-tuned row count. */
static int
menu_vis_rows(double mh_body)
{
    double top, bottom;
    menu_list_area(mh_body, &top, &bottom);
    double list_h = bottom - top;
    if (list_h < MENU_ROW_HEIGHT) list_h = MENU_ROW_HEIGHT;
    int rows = (int)(list_h / MENU_ROW_HEIGHT);
    if (rows > g_app.menu_n) rows = g_app.menu_n;
    return rows;
}

static int
menu_max_scroll(void)
{
    double mh_body = g_bar.menu_height;
    int vis = menu_vis_rows(mh_body);
    return g_app.menu_n - vis;
}

static void
menu_clamp_scroll(void)
{
    int maxs = menu_max_scroll();
    g_bar.menu_scroll = clampd(g_bar.menu_scroll, 0, maxs);
}

static int
menu_anim_wants_render(void)
{
    return g_bar.menu_open;
}

static struct scroll_anim menu_anim = {
    .current = &g_bar.menu_anim_px,
    .target  = &g_bar.menu_scroll_target_px,
    .src     = &g_bar.menu_anim_src,
    .wants_render = menu_anim_wants_render,
    .needs_render = &g_bar.menu_ps.needs_render,
};

static void
menu_scroll_anim_cancel(void)
{
    scroll_anim_cancel(&menu_anim);
}

static void
menu_scroll_set_row(int row)
{
    smooth_scroll_row_to(&menu_anim, &g_bar.menu_scroll, row, menu_max_scroll(),
                         &g_bar.menu_scroll_target_px, (double)MENU_ROW_HEIGHT);
}

static void mid_pinned_layout_metrics(double *pad, double *cell, double *gap, int *cols);

static int
mid_pinned_max_scroll(void)
{
    double mh_body = g_bar.menu_height;
    if (mh_body <= 0) return 0;
    double pad, cell, gap;
    int cols;
    mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
    int rows = (g_app.n_mid_pinned + cols - 1) / cols;
    double content_h = rows * cell + (rows > 0 ? (rows - 1) * gap : 0);
    double view_h = mh_body - 2 * pad;
    if (view_h < 1) view_h = 1;
    double maxs_d = ceil((content_h - view_h) / (cell + gap));
    int maxs = (int)maxs_d;
    if (maxs < 0) maxs = 0;
    return maxs;
}

static void
mid_pinned_clamp_scroll(void)
{
    int maxs = mid_pinned_max_scroll();
    g_bar.mid_scroll = clampd(g_bar.mid_scroll, 0, maxs);
}

static struct scroll_anim mid_pinned_anim = {
    .current = &g_bar.mid_anim_px,
    .target  = &g_bar.mid_scroll_target_px,
    .src     = &g_bar.mid_anim_src,
    .wants_render = menu_anim_wants_render,
    .needs_render = &g_bar.menu_ps.needs_render,
};

static void
mid_pinned_scroll_anim_cancel(void)
{
    scroll_anim_cancel(&mid_pinned_anim);
}

static void
mid_pinned_scroll_set_row(int row)
{
    double pad, cell, gap;
    int cols;
    mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
    (void)pad;
    smooth_scroll_row_to(&mid_pinned_anim, &g_bar.mid_scroll, row,
                         mid_pinned_max_scroll(), &g_bar.mid_scroll_target_px,
                         cell + gap);
}

static int
menu_idx_compare(const void *a, const void *b)
{
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    return strcasecmp(g_app.apps[ia].name, g_app.apps[ib].name);
}

static void
menu_filter_update(void)
{
    if (g_app.apps_cap > g_app.menu_idx_cap) {
        int cap = g_app.apps_cap > 0 ? g_app.apps_cap : 64;
        int *ni = realloc(g_app.menu_idx, (size_t)cap * sizeof(*g_app.menu_idx));
        if (!ni) {
            /* Keep the cached index list consistent with the app array even
             * when the grow fails: stale indices could outlive a dropped app. */
            g_app.menu_n = 0;
            g_app.menu_sel = 0;
            return;
        }
        g_app.menu_idx = ni;
        g_app.menu_idx_cap = cap;
    }
    g_app.menu_n = 0;
    for (int i = 0; i < g_app.n_apps; i++) {
        if (g_app.search[0] &&
            !strcasestr(g_app.apps[i].name, g_app.search) &&
            !strcasestr(g_app.apps[i].exec, g_app.search))
            continue;
        g_app.menu_idx[g_app.menu_n++] = i;
    }
    qsort(g_app.menu_idx, (size_t)g_app.menu_n, sizeof(*g_app.menu_idx), menu_idx_compare);
    if (g_app.menu_sel >= g_app.menu_n) g_app.menu_sel = g_app.menu_n ? g_app.menu_n - 1 : 0;
    if (g_app.menu_sel < 0) g_app.menu_sel = 0;
    menu_clamp_scroll();
    menu_scroll_anim_cancel();
    g_bar.menu_anim_px = g_bar.menu_scroll * (double)MENU_ROW_HEIGHT;
    g_bar.menu_scroll_target_px = g_bar.menu_anim_px;
}

static void
menu_search_add(const char *utf8, int len)
{
    int n = (int)strlen(g_app.search);
    if (n + len >= (int)sizeof(g_app.search)) return;
    memcpy(g_app.search + n, utf8, (size_t)len);
    g_app.search[n + len] = '\0';
    menu_filter_update();
    render_request();
}

static void
menu_search_backspace(void)
{
    int n = (int)strlen(g_app.search);
    if (n == 0) return;
    n--;
    while (n > 0 && (g_app.search[n] & 0xC0) == 0x80) n--;
    g_app.search[n] = '\0';
    menu_filter_update();
    render_request();
}

static void
menu_search_clear(void)
{
    if (!g_app.search[0]) return;
    g_app.search[0] = '\0';
    menu_filter_update();
}

static void
menu_sel_move(int dir)
{
    if (g_app.menu_n == 0) return;
    int old = g_app.menu_sel;
    g_app.menu_sel += dir;
    if (g_app.menu_sel < 0) g_app.menu_sel = 0;
    if (g_app.menu_sel >= g_app.menu_n) g_app.menu_sel = g_app.menu_n - 1;
    if (g_app.menu_sel != old) {
        double mh_body = g_bar.menu_height;
        int vis = menu_vis_rows(mh_body);
        if (g_app.menu_sel < g_bar.menu_scroll)
            menu_scroll_set_row(g_app.menu_sel);
        else if (g_app.menu_sel >= g_bar.menu_scroll + vis)
            menu_scroll_set_row(g_app.menu_sel - vis + 1);
        render_request();
    }
}

static int
menu_pos_of_app(int app_idx)
{
    for (int i = 0; i < g_app.menu_n; i++)
        if (g_app.menu_idx[i] == app_idx) return i;
    return -1;
}

/* The four power actions with the lock button on top of them, plus the
 * settings and jarch buttons that sit above that section. The buttons'
 * hover/hit indices follow the actions so they share state. */
enum {
    POWER_ACTION_COUNT = 4,
    POWER_SETTINGS_IDX = POWER_ACTION_COUNT,
    POWER_JARCH_IDX,
    POWER_LOCK_IDX,
};

/* True when systemd is PID 1.  On OpenRC systems elogind provides the same
 * org.freedesktop.login1 D-Bus interface, but there is no systemctl to talk
 * to: the equivalent verbs are available through `loginctl` instead. */
static int
power_systemd_init(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;

    int systemd = 0;
    FILE *f = fopen("/proc/1/comm", "r");
    if (f) {
        char comm[32] = { 0 };
        size_t n = fread(comm, 1, sizeof(comm) - 1, f);
        fclose(f);
        if (n > 0) {
            comm[n] = '\0';
            comm[strcspn(comm, "\r\n")] = '\0';
            systemd = strcmp(comm, "systemd") == 0;
        }
    }
    cached = systemd;
    return systemd;
}

static double
menu_vert_pad(void)
{
    return MENU_PADDING;
}

static double
menu_search_area(void)
{
    return MENU_SEARCH_H + 2 * menu_vert_pad();
}

/* Top inset of the profile photo. Deliberately the same expression that
 * menu_list_area() uses for the app list's first row, so the photo lines up
 * with the top of the app rows rather than sitting closer to the panel edge. */
static double
menu_avatar_top(void)
{
    return 2 * menu_vert_pad();
}

/* Vertical band at the top of the power column that the profile photo
 * occupies: that top inset, the circle, then a gap that keeps it clear of the
 * power icons below. */
static double
menu_avatar_band(void)
{
    return menu_avatar_top() + PROFILE_PHOTO_SIZE + 12;
}

/* The settings gear occupies its own row directly below the profile photo,
 * above the four bottom-anchored power actions. */
static double
menu_settings_row_base(void)
{
    return menu_avatar_band();
}

/* First (lock) row's y offset within the menu body for the bottom section.
 * Normally bottom-anchored, but never above the settings and jarch rows so
 * they cannot overlap. */
static double
menu_power_row_base(double mh_body)
{
    double bottom = mh_body - MENU_PADDING - (POWER_ACTION_COUNT + 1) * POWER_ROW_H;
    double top = menu_settings_row_base() + 2 * POWER_ROW_H + 8;
    return bottom > top ? bottom : top;
}

static int
calc_menu_height(void)
{
    int rows = g_app.n_apps;
    double body = 0;
    for (int i = 0; i < 10; i++) {
        double apps_h = 2 * menu_vert_pad() + rows * MENU_ROW_HEIGHT
                        + 2 * menu_search_area();
        double power_h = menu_settings_row_base() + 2 * POWER_ROW_H + 8
                         + (POWER_ACTION_COUNT + 1) * POWER_ROW_H + MENU_PADDING;
        double mid_h = 0;
        if (g_app.n_mid_pinned > 0) {
            double pad, cell, gap;
            int cols;
            mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
            int mid_rows = (g_app.n_mid_pinned + cols - 1) / cols;
            /* Top/bottom padding match side padding. */
            mid_h = pad + mid_rows * cell +
                    (mid_rows > 0 ? (mid_rows - 1) * gap : 0) + pad;
        }
        double b = apps_h > power_h ? apps_h : power_h;
        if (mid_h > b) b = mid_h;
        if ((int)b & 1) b++;
        b += 2;
        if (fabs(b - body) < 0.5) { body = b; break; }
        body = b;
    }
    int h = (int)(body + 0.5);
    int max_h = POPUP_BODY_H;
    return h > max_h ? max_h : h;
}

static void
ctx_open(int app_idx, double x, double y)
{
    g_ctx.open = 1;
    g_ctx.target_app = app_idx;
    g_ctx.n_items = 4;

    double cw = CTX_WIDTH;
    double ch = g_ctx.n_items * CTX_ROW_HEIGHT;
    double mx = 0;
    double mw = menu_surface_width();
    double mh_body = g_bar.menu_height;

    double cx = x + 4;
    cx = clampd(cx, mx, mx + mw - cw);
    g_ctx.x = snap_px(cx);

    double cy = y;
    cy = clampd(cy, 0, mh_body - ch);
    g_ctx.y = snap_px(cy);
}

static void
ctx_close(void)
{
    g_ctx.open = 0;
}

static int
ctx_hit_test(double px, double py)
{
    if (!g_ctx.open) return -1;
    if (!in_rect(px, py, g_ctx.x, g_ctx.y, CTX_WIDTH,
                 g_ctx.n_items * CTX_ROW_HEIGHT)) return -1;
    int idx = (int)((py - g_ctx.y) / CTX_ROW_HEIGHT);
    if (idx >= 0 && idx < g_ctx.n_items) return idx;
    return -1;
}

static void gpopup_preview_cache_clear(void);

static void
gpopup_preview_destroy(struct gpopup_preview *p)
{
    if (!p) return;
    if (p->recapture_id) {
        GSource *s = g_main_context_find_source_by_id(g_sni.glib_ctx, p->recapture_id);
        if (s) g_source_destroy(s);
        p->recapture_id = 0;
    }
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    if (p->session) { ext_image_copy_capture_session_v1_destroy(p->session); p->session = NULL; }
    /* The cairo surface wraps pool.data without copying: destroy it
     * before the mapping it points into goes away. */
    if (p->surface) { cairo_surface_destroy(p->surface); p->surface = NULL; }
    if (p->thumb) { cairo_surface_destroy(p->thumb); p->thumb = NULL; }
    if (p->pool.buffer) { wl_buffer_destroy(p->pool.buffer); p->pool.buffer = NULL; }
    if (p->pool.wl_pool) { wl_shm_pool_destroy(p->pool.wl_pool); p->pool.wl_pool = NULL; }
    if (p->pool.data && p->pool.data != MAP_FAILED) { munmap(p->pool.data, p->pool.size); p->pool.data = NULL; }
    if (p->pool.fd >= 0) { close(p->pool.fd); p->pool.fd = -1; }
    p->pool.size = 0;
    free(p);
}

static void
gpopup_preview_slots_clear(void)
{
    for (int i = 0; i < MAX_WINDOWS_PER_GROUP; i++) {
        if (g_gpopup.previews[i]) {
            gpopup_preview_destroy(g_gpopup.previews[i]);
            g_gpopup.previews[i] = NULL;
        }
    }
}

static void
gpopup_previews_clear(void)
{
    gpopup_preview_slots_clear();
    gpopup_preview_cache_clear();
}

static struct gpopup_preview *
gpopup_preview_ensure(int idx)
{
    if (idx < 0 || idx >= MAX_WINDOWS_PER_GROUP) return NULL;
    if (!g_gpopup.previews[idx]) {
        g_gpopup.previews[idx] = calloc(1, sizeof(struct gpopup_preview));
        if (!g_gpopup.previews[idx]) return NULL;
        g_gpopup.previews[idx]->ext_idx = -1;
        g_gpopup.previews[idx]->pool.fd = -1;
    }
    return g_gpopup.previews[idx];
}

static struct gpopup_preview *
gpopup_preview_cache_find(struct ext_foreign_toplevel_handle_v1 *handle)
{
    if (!handle) return NULL;
    for (int i = 0; i < MAX_TOPLEVELS; i++) {
        struct gpopup_preview *p = g_preview_cache[i];
        if (p && p->ext_handle == handle) return p;
    }
    return NULL;
}

static cairo_surface_t *
gpopup_preview_cache_thumb(struct ext_foreign_toplevel_handle_v1 *handle)
{
    struct gpopup_preview *p = gpopup_preview_cache_find(handle);
    return p ? p->thumb : NULL;
}

static void
gpopup_preview_cache_clear(void)
{
    for (int i = 0; i < MAX_TOPLEVELS; i++) {
        if (g_preview_cache[i]) {
            gpopup_preview_destroy(g_preview_cache[i]);
            g_preview_cache[i] = NULL;
        }
    }
}

static int
gpopup_preview_ext_index_for_handle(
        struct ext_foreign_toplevel_handle_v1 *handle)
{
    if (!handle) return -1;
    for (int i = 0; i < g_n_ext_toplevels; i++)
        if (g_ext_toplevels[i].handle == handle) return i;
    return -1;
}

/* Downscale a full-size capture into the card's preview area (at the
 * output scale). The result is the only copy the cache retains. */
static cairo_surface_t *
gpopup_preview_make_thumb(cairo_surface_t *src)
{
    if (!src || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS)
        return NULL;
    int sw = cairo_image_surface_get_width(src);
    int sh = cairo_image_surface_get_height(src);
    if (sw <= 0 || sh <= 0) return NULL;
    double box_w = GPOPUP_PREVIEW_CARD_W - 12;
    double box_h = GPOPUP_PREVIEW_CARD_H - 36;
    int scale = g_bar.scale ? g_bar.scale : 1;
    double s = fmin(box_w / sw, box_h / sh);
    int dw = (int)(sw * s * scale + 0.5);
    int dh = (int)(sh * s * scale + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    cairo_surface_t *thumb =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dw, dh);
    if (cairo_surface_status(thumb) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(thumb);
        return NULL;
    }
    cairo_t *cr = cairo_create(thumb);
    cairo_scale(cr, s * scale, s * scale);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    if (cairo_surface_status(thumb) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(thumb);
        return NULL;
    }
    cairo_surface_flush(thumb);
    return thumb;
}

/* Store a downscaled copy of a captured surface in the cache. Called
 * from the live slot capture path, so one open refreshes the cache for
 * the next. */
static void
gpopup_preview_cache_store(struct ext_foreign_toplevel_handle_v1 *handle,
                           int ext_idx, cairo_surface_t *src)
{
    if (!handle || !src) return;
    struct gpopup_preview *p = gpopup_preview_cache_find(handle);
    if (!p) {
        int slot = -1;
        for (int i = 0; i < MAX_TOPLEVELS; i++) {
            if (!g_preview_cache[i]) { slot = i; break; }
        }
        if (slot < 0) return;
        p = calloc(1, sizeof(struct gpopup_preview));
        if (!p) return;
        p->ext_idx = -1;
        p->pool.fd = -1;
        p->preload = 1;
        p->ext_handle = handle;
        g_preview_cache[slot] = p;
    }
    cairo_surface_t *thumb = gpopup_preview_make_thumb(src);
    if (!thumb) return;
    if (p->thumb) cairo_surface_destroy(p->thumb);
    p->thumb = thumb;
    p->thumb_at_ms = now_ms();
    p->ext_handle = handle;
    if (ext_idx >= 0) p->ext_idx = ext_idx;
    p->failed = 0;
}

/* Drop the full-size capture state (frame/session/buffer) but keep the
 * object and any cached thumbnail. Used once a preload thumbnail has
 * been copied out, so the cache never retains window-sized buffers. */
static void
gpopup_preview_release_capture(struct gpopup_preview *p)
{
    if (!p) return;
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    if (p->session) { ext_image_copy_capture_session_v1_destroy(p->session); p->session = NULL; }
    if (p->surface) { cairo_surface_destroy(p->surface); p->surface = NULL; }
    if (p->pool.buffer) { wl_buffer_destroy(p->pool.buffer); p->pool.buffer = NULL; }
    if (p->pool.wl_pool) { wl_shm_pool_destroy(p->pool.wl_pool); p->pool.wl_pool = NULL; }
    if (p->pool.data && p->pool.data != MAP_FAILED) { munmap(p->pool.data, p->pool.size); p->pool.data = NULL; }
    if (p->pool.fd >= 0) { close(p->pool.fd); p->pool.fd = -1; }
    p->pool.size = 0;
    p->buf_width = p->buf_height = p->buf_format = 0;
    p->width = p->height = 0;
    p->pending = 0;
}

static void
gpopup_clear_hover(void)
{
    g_gpopup.hover_idx = -1;
    g_gpopup.hover_close = -1;
}

/* Left edge for a popup of width w centred on anchor_x and kept inside the
 * bar, `edge` pixels clear of whichever end it hits first. A popup wider than
 * the bar minus both edges is pinned to the left edge. Every popup goes
 * through here so they all keep the same margin, and the result is snapped to
 * a whole pixel: a half-pixel edge puts every glyph inside the popup half a
 * pixel off, which is what makes text look unevenly hinted. */
static double
popup_place_x(double anchor_x, double w, double edge)
{
    double lo = edge, hi = g_bar.width - edge - w;
    if (hi < lo) hi = lo;
    return snap_px(clampd(anchor_x - w / 2.0, lo, hi));
}

static double
gpopup_preview_inner_w(void)
{
    double max_w = g_bar.width - 2.0 * MENU_PADDING;
    if (max_w < GPOPUP_PREVIEW_CARD_W) max_w = GPOPUP_PREVIEW_CARD_W;
    return max_w;
}

static void gpopup_preview_start(int idx);

static void gpopup_preview_request_frame(struct gpopup_preview *p);

static void gpopup_preview_begin_session(struct gpopup_preview *p, int ext_idx);

static gboolean
gpopup_preview_recapture_cb(gpointer data)
{
    struct gpopup_preview *p = data;
    if (!p) return G_SOURCE_REMOVE;
    p->recapture_id = 0;
    if (p->preload) {
        /* Background cache capture: retry a bounded number of times and
         * never touch the panel -- it is only drawn once its opening
         * animation runs. */
        if (p->pending) return G_SOURCE_REMOVE;
        if (++p->preload_tries > 3) {
            gpopup_preview_release_capture(p);
            p->failed = p->thumb ? 0 : 1;
            return G_SOURCE_REMOVE;
        }
        if (p->session && p->pool.buffer)
            gpopup_preview_request_frame(p);
        else {
            if (p->session) gpopup_preview_release_capture(p);
            gpopup_preview_begin_session(p,
                gpopup_preview_ext_index_for_handle(p->ext_handle));
        }
        return G_SOURCE_REMOVE;
    }
    int idx = -1;
    for (int i = 0; i < g_gpopup.n_windows; i++) {
        if (g_gpopup.previews[i] == p) { idx = i; break; }
    }
    if (idx < 0) return G_SOURCE_REMOVE;
    if (!g_gpopup.open || g_gpopup.mode != GPOPUP_PREVIEW) return G_SOURCE_REMOVE;
    if (p->pending) return G_SOURCE_REMOVE;
    if (p->session && p->pool.buffer)
        gpopup_preview_request_frame(p);
    else
        gpopup_preview_start(idx);
    return G_SOURCE_REMOVE;
}

static void
gpopup_preview_schedule_recapture(struct gpopup_preview *p)
{
    if (p->recapture_id) return;
    GSource *s = g_timeout_source_new(1000);
    g_source_set_callback(s, gpopup_preview_recapture_cb, p, NULL);
    p->recapture_id = g_source_attach(s, g_sni.glib_ctx);
    g_source_unref(s);
}

static void
gpopup_preview_frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *frame)
{
    struct gpopup_preview *p = data;
    (void)frame;
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    p->pending = 0;
    p->failed = 0;

    if (p->pool.data && p->pool.data != MAP_FAILED &&
        p->width > 0 && p->height > 0) {
        if (p->surface) cairo_surface_destroy(p->surface);
        int stride = (int)p->width * 4;
        p->surface = cairo_image_surface_create_for_data(
            (unsigned char *)p->pool.data, CAIRO_FORMAT_ARGB32,
            (int)p->width, (int)p->height, stride);
        cairo_surface_mark_dirty(p->surface);
    }
    if (p->preload) {
        /* Background cache capture: keep only the downscaled copy and
         * release the full-size buffer. No panel render is requested --
         * the panel draws only when its animation runs. */
        if (p->surface && cairo_surface_status(p->surface) == CAIRO_STATUS_SUCCESS) {
            cairo_surface_t *thumb = gpopup_preview_make_thumb(p->surface);
            if (thumb) {
                if (p->thumb) cairo_surface_destroy(p->thumb);
                p->thumb = thumb;
                p->thumb_at_ms = now_ms();
            }
        }
        p->failed = p->thumb ? 0 : 1;
        p->preload_tries = 0;
        gpopup_preview_release_capture(p);
        return;
    }
    if (p->ext_handle && p->surface &&
        cairo_surface_status(p->surface) == CAIRO_STATUS_SUCCESS)
        gpopup_preview_cache_store(p->ext_handle, p->ext_idx, p->surface);
    if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW)
        render_request();
    gpopup_preview_schedule_recapture(p);
}

static void
gpopup_preview_frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                            uint32_t reason)
{
    struct gpopup_preview *p = data;
    (void)frame; (void)reason;
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    p->pending = 0;
    p->failed = 1;
    gpopup_preview_schedule_recapture(p);
}

static void
gpopup_preview_frame_transform(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                               uint32_t transform)
{ (void)data; (void)frame; (void)transform; }
static void
gpopup_preview_frame_damage(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)data; (void)frame; (void)x; (void)y; (void)w; (void)h; }
static void
gpopup_preview_frame_presentation(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                                  uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec)
{ (void)data; (void)frame; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec; }

static const struct ext_image_copy_capture_frame_v1_listener gpopup_preview_frame_listener = {
    .transform = gpopup_preview_frame_transform,
    .damage = gpopup_preview_frame_damage,
    .presentation_time = gpopup_preview_frame_presentation,
    .ready = gpopup_preview_frame_ready,
    .failed = gpopup_preview_frame_failed,
};

static void
gpopup_preview_request_frame(struct gpopup_preview *p)
{
    if (!p->session || !p->pool.buffer || p->pending) return;
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    p->frame = ext_image_copy_capture_session_v1_create_frame(p->session);
    ext_image_copy_capture_frame_v1_add_listener(p->frame, &gpopup_preview_frame_listener, p);
    ext_image_copy_capture_frame_v1_attach_buffer(p->frame, p->pool.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(p->frame, 0, 0, (int32_t)p->width, (int32_t)p->height);
    ext_image_copy_capture_frame_v1_capture(p->frame);
    p->pending = 1;
}

static void
gpopup_preview_session_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *session,
                                   uint32_t w, uint32_t h)
{
    struct gpopup_preview *p = data;
    (void)session;
    p->width = w;
    p->height = h;
}

static void
gpopup_preview_session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *session,
                                  uint32_t format)
{
    struct gpopup_preview *p = data;
    (void)session;
    if (format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XRGB8888)
        p->shm_format = format;
}

static void
gpopup_preview_session_dmabuf_device(void *data, struct ext_image_copy_capture_session_v1 *session,
                                     struct wl_array *device)
{ (void)data; (void)session; (void)device; }
static void
gpopup_preview_session_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *session,
                                     uint32_t format, struct wl_array *modifiers)
{ (void)data; (void)session; (void)format; (void)modifiers; }

static void
gpopup_preview_session_done(void *data, struct ext_image_copy_capture_session_v1 *session)
{
    struct gpopup_preview *p = data;
    (void)session;
    if (p->width == 0 || p->height == 0) return;
    if (p->shm_format != WL_SHM_FORMAT_ARGB8888 && p->shm_format != WL_SHM_FORMAT_XRGB8888)
        p->shm_format = WL_SHM_FORMAT_ARGB8888;

    size_t stride = (size_t)p->width * 4;
    size_t size = stride * p->height;
    /* Rebuild on any mismatch, not just growth: a window that shrinks (or
     * a session that changes format) must not keep the old-sized buffer,
     * which the protocol forbids attaching to frames of the new size. */
    if (p->pool.size < size || !p->pool.buffer ||
        p->buf_width != p->width || p->buf_height != p->height ||
        p->buf_format != p->shm_format) {
        /* A frame from the previous constraint batch may still be in
         * flight against the old buffer: cancel it before destroying
         * the buffer underneath it. */
        if (p->pending && p->frame) {
            ext_image_copy_capture_frame_v1_destroy(p->frame);
            p->frame = NULL;
            p->pending = 0;
        }
        if (p->surface) { cairo_surface_destroy(p->surface); p->surface = NULL; }
        if (p->pool.buffer) { wl_buffer_destroy(p->pool.buffer); p->pool.buffer = NULL; }
        if (p->pool.wl_pool) { wl_shm_pool_destroy(p->pool.wl_pool); p->pool.wl_pool = NULL; }
        if (p->pool.data && p->pool.data != MAP_FAILED) { munmap(p->pool.data, p->pool.size); p->pool.data = NULL; }
        if (p->pool.fd >= 0) { close(p->pool.fd); p->pool.fd = -1; }
        p->buf_width = p->buf_height = p->buf_format = 0;
        if (shm_pool_init(&p->pool, size) < 0) {
            /* No frame will be requested, so no further done arrives to
             * retry this: schedule the recapture that restarts the
             * session from scratch. */
            p->failed = 1;
            gpopup_preview_schedule_recapture(p);
            return;
        }
        p->pool.buffer = shm_pool_create_buffer(&p->pool, (int)p->width, (int)p->height,
                                                (int)stride, p->shm_format);
        if (!p->pool.buffer) {
            p->failed = 1;
            gpopup_preview_schedule_recapture(p);
            return;
        }
        p->buf_width = p->width;
        p->buf_height = p->height;
        p->buf_format = p->shm_format;
    }

    p->failed = 0;
    gpopup_preview_request_frame(p);
}

static void
gpopup_preview_session_stopped(void *data, struct ext_image_copy_capture_session_v1 *session)
{
    struct gpopup_preview *p = data;
    (void)session;
    if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
    if (p->session) { ext_image_copy_capture_session_v1_destroy(p->session); p->session = NULL; }
    p->pending = 0;
    p->failed = 1;
    gpopup_preview_schedule_recapture(p);
}

static const struct ext_image_copy_capture_session_v1_listener gpopup_preview_session_listener = {
    .buffer_size = gpopup_preview_session_buffer_size,
    .shm_format = gpopup_preview_session_shm_format,
    .dmabuf_device = gpopup_preview_session_dmabuf_device,
    .dmabuf_format = gpopup_preview_session_dmabuf_format,
    .done = gpopup_preview_session_done,
    .stopped = gpopup_preview_session_stopped,
};

static int find_ext_toplevel_for_wlr(int tl_idx, const char *used_ext);

static void
gpopup_preview_begin_session(struct gpopup_preview *p, int ext_idx)
{
    if (!p || p->pending) return;
    if (p->session) { gpopup_preview_request_frame(p); return; }
    if (ext_idx < 0 || ext_idx >= g_n_ext_toplevels)
        ext_idx = gpopup_preview_ext_index_for_handle(p->ext_handle);
    if (ext_idx < 0 || ext_idx >= g_n_ext_toplevels) {
        p->failed = 1;
        return;
    }
    if (!g_wl.ext_capture_mgr || !g_wl.ext_toplevel_capture_mgr) {
        p->failed = 1;
        gpopup_preview_schedule_recapture(p);
        return;
    }

    struct ext_image_capture_source_v1 *src =
        ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
            g_wl.ext_toplevel_capture_mgr, g_ext_toplevels[ext_idx].handle);
    if (!src) {
        p->failed = 1;
        if (p->preload) gpopup_preview_schedule_recapture(p);
        return;
    }

    p->shm_format = WL_SHM_FORMAT_ARGB8888;
    p->ext_idx = ext_idx;
    p->ext_handle = g_ext_toplevels[ext_idx].handle;
    p->session = ext_image_copy_capture_manager_v1_create_session(
        g_wl.ext_capture_mgr, src, 0);
    ext_image_capture_source_v1_destroy(src);
    if (!p->session) {
        p->failed = 1;
        if (p->preload) gpopup_preview_schedule_recapture(p);
        return;
    }
    ext_image_copy_capture_session_v1_add_listener(p->session, &gpopup_preview_session_listener, p);
}

static void
gpopup_preview_start(int idx)
{
    if (idx < 0 || idx >= g_gpopup.n_windows) return;
    struct gpopup_preview *p = gpopup_preview_ensure(idx);
    if (!p) return;
    if (p->pending) return;
    if (p->session) { gpopup_preview_request_frame(p); return; }

    int ext_idx = p->ext_idx;
    if (ext_idx < 0 || ext_idx >= g_n_ext_toplevels) {
        int tl = g_gpopup.windows[idx];
        char used_ext[MAX_TOPLEVELS];
        memset(used_ext, 0, sizeof(used_ext));
        for (int j = 0; j < g_gpopup.n_windows; j++) {
            if (j == idx) continue;
            int ei = g_gpopup.previews[j] ? g_gpopup.previews[j]->ext_idx : -1;
            if (ei >= 0 && ei < MAX_TOPLEVELS) used_ext[ei] = 1;
        }
        ext_idx = find_ext_toplevel_for_wlr(tl, used_ext);
        if (ext_idx < 0) {
            p->failed = 1;
            p->ext_idx = -1;
            p->ext_handle = NULL;
            gpopup_preview_schedule_recapture(p);
            return;
        }
    }
    gpopup_preview_begin_session(p, ext_idx);
}

static void
gpopup_preview_start_all(void)
{
    if (g_gpopup.mode != GPOPUP_PREVIEW) return;
    for (int i = 0; i < g_gpopup.n_windows; i++)
        gpopup_preview_start(i);
}

/* --- Background preview preload ---------------------------------------
 * Captures run detached from the popup slots: no panel surface is
 * created or rendered for them (the panel still draws only when its
 * opening animation runs). A successful capture keeps just the
 * downscaled thumbnail, ready for the first animated frame. */

static void
gpopup_preview_start_preload(struct gpopup_preview *p)
{
    if (!p || p->pending || p->recapture_id) return;
    if (p->session && p->pool.buffer) {
        gpopup_preview_request_frame(p);
        return;
    }
    if (p->session) return;  /* session live, waiting for its done event */
    gpopup_preview_begin_session(p,
        gpopup_preview_ext_index_for_handle(p->ext_handle));
}

static void
gpopup_preview_preload_ext(int ext_idx, int refresh_stale)
{
    if (ext_idx < 0 || ext_idx >= g_n_ext_toplevels) return;
    struct ext_foreign_toplevel_handle_v1 *handle =
        g_ext_toplevels[ext_idx].handle;
    if (!handle) return;
    /* A live slot capture for this window is already running (panel
     * open): its frames refresh the cache via cache_store(). */
    for (int i = 0; i < g_gpopup.n_windows; i++) {
        struct gpopup_preview *pv = g_gpopup.previews[i];
        if (pv && pv->ext_handle == handle) return;
    }
    struct gpopup_preview *p = gpopup_preview_cache_find(handle);
    if (p && (p->pending || p->recapture_id || p->session)) return;
    if (p && p->thumb) {
        if (!refresh_stale) return;
        if (now_ms() - p->thumb_at_ms < 2000) return;
        /* Stale thumbnail: recapture in the background, keeping the old
         * copy as the fallback until the new frame lands. */
    } else if (p && p->failed) {
        if (!refresh_stale) return;
    }
    if (!p) {
        int slot = -1;
        for (int i = 0; i < MAX_TOPLEVELS; i++) {
            if (!g_preview_cache[i]) { slot = i; break; }
        }
        if (slot < 0) return;
        p = calloc(1, sizeof(struct gpopup_preview));
        if (!p) return;
        p->ext_idx = -1;
        p->pool.fd = -1;
        p->preload = 1;
        p->ext_handle = handle;
        g_preview_cache[slot] = p;
    }
    p->preload = 1;
    p->ext_idx = ext_idx;
    p->ext_handle = handle;
    p->preload_tries = 0;
    p->failed = 0;
    gpopup_preview_start_preload(p);
}

static void
gpopup_preview_preload_all(int refresh_stale)
{
    for (int i = 0; i < g_n_ext_toplevels && i < MAX_TOPLEVELS; i++)
        gpopup_preview_preload_ext(i, refresh_stale);
}

static void
gpopup_preview_preload_wlr(int *wins, int n, int refresh_stale)
{
    char used_ext[MAX_TOPLEVELS];
    memset(used_ext, 0, sizeof(used_ext));
    for (int i = 0; i < n; i++) {
        int tl = wins[i];
        if (tl < 0 || tl >= g_n_toplevels) continue;
        int ext_idx = find_ext_toplevel_for_wlr(tl, used_ext);
        if (ext_idx < 0) continue;
        if (ext_idx < MAX_TOPLEVELS) used_ext[ext_idx] = 1;
        gpopup_preview_preload_ext(ext_idx, refresh_stale);
    }
}


static void gpopup_anim_advance(void);
static void gpopup_anim_start(double tx, double tw, double th, double ts);
static void gpopup_anim_stop(void);
static gboolean gpopup_anim_tick(gpointer data);

static uint64_t
toplevel_focus_seq(int idx)
{
    if (idx < 0 || idx >= g_n_toplevels) return 0;
    return g_toplevels[idx].focus_seq;
}

/* Sort parallel wlr/ext index arrays most-recently-focused first. Insertion
 * sort is stable, so windows that have never been focused keep their original
 * announcement order and sit at the right-hand end. */
static void
toplevel_sort_preview(int *wlr, int *ext, int n)
{
    for (int i = 1; i < n; i++) {
        int w = wlr[i], e = ext ? ext[i] : -1;
        int j = i - 1;
        while (j >= 0 && toplevel_focus_seq(wlr[j]) < toplevel_focus_seq(w)) {
            wlr[j + 1] = wlr[j];
            if (ext) ext[j + 1] = ext[j];
            j--;
        }
        wlr[j + 1] = w;
        if (ext) ext[j + 1] = e;
    }
}

static void
gpopup_fill_preview(int count, int *windows, int *ext_windows, double cx, int focus_on_leave)
{
    int n = count < MAX_WINDOWS_PER_GROUP ? count : MAX_WINDOWS_PER_GROUP;
    if (n < 0) n = 0;
    /* Pair every window with its capture handle while the arrays are still in
     * the caller's order. Both toplevel protocols announce windows in the
     * compositor's order, so windows that share a pid and a title (or have no
     * title yet) pair with the right capture here. Sorting first reordered
     * only the wlr side, so a card could draw one window's capture while its
     * close button targeted another window of the same app. */
    int ext_buf[MAX_WINDOWS_PER_GROUP];
    if (!ext_windows) {
        char used_ext[MAX_TOPLEVELS];
        memset(used_ext, 0, sizeof(used_ext));
        for (int i = 0; i < n; i++) {
            int e = find_ext_toplevel_for_wlr(windows[i], used_ext);
            ext_buf[i] = e;
            if (e >= 0 && e < MAX_TOPLEVELS) used_ext[e] = 1;
        }
        ext_windows = ext_buf;
    }
    /* Sort the caller's arrays in place so the final slot order is visible to
     * them too. Callers that map a slot back to a window (selection, close and
     * remap bookkeeping) need windows[i]/ext_windows[i] to describe slot i
     * exactly as it is stored in g_gpopup below. Sorting copies here used to
     * leave those callers working from the old order, which sent hover_idx to
     * the wrong card and paired the wrong capture buffer with a window. */
    toplevel_sort_preview(windows, ext_windows, n);

    int was_open = g_gpopup.open;
    int old_n = g_gpopup.n_windows;
    int old_ext[MAX_WINDOWS_PER_GROUP];
    struct gpopup_preview *old_previews[MAX_WINDOWS_PER_GROUP];
    int old_taken[MAX_WINDOWS_PER_GROUP];

    if (old_n > MAX_WINDOWS_PER_GROUP) old_n = MAX_WINDOWS_PER_GROUP;
    for (int i = 0; i < MAX_WINDOWS_PER_GROUP; i++) {
        old_previews[i] = g_gpopup.previews[i];
        old_taken[i] = 0;
        g_gpopup.previews[i] = NULL;
    }
    for (int i = 0; i < old_n; i++)
        old_ext[i] = old_previews[i] ? old_previews[i]->ext_idx : -1;

    g_gpopup.open = 1;
    g_gpopup.mode = GPOPUP_PREVIEW;
    g_gpopup.n_windows = count;
    if (g_gpopup.n_windows > MAX_WINDOWS_PER_GROUP)
        g_gpopup.n_windows = MAX_WINDOWS_PER_GROUP;

    int old_idx_map[MAX_WINDOWS_PER_GROUP];
    for (int i = 0; i < g_gpopup.n_windows; i++) {
        int ext_idx = ext_windows[i];
        int wlr_idx = windows[i];
        int old_i = -1;
        if (ext_idx >= 0) {
            for (int j = 0; j < old_n; j++) {
                if (!old_taken[j] && old_ext[j] == ext_idx) { old_i = j; break; }
            }
        }
        old_idx_map[i] = old_i;
        g_gpopup.windows[i] = wlr_idx;
        if (old_i >= 0 && old_previews[old_i]) {
            g_gpopup.previews[i] = old_previews[old_i];
            old_taken[old_i] = 1;
            g_gpopup.previews[i]->ext_idx = ext_idx;
            g_gpopup.previews[i]->ext_handle =
                (ext_idx >= 0 && ext_idx < g_n_ext_toplevels)
                    ? g_ext_toplevels[ext_idx].handle : NULL;
            /* Keep capture surface/session; anim_dx reset below after anim_start snapshot */
        } else {
            g_gpopup.previews[i] = calloc(1, sizeof(struct gpopup_preview));
            if (g_gpopup.previews[i]) {
                g_gpopup.previews[i]->ext_idx = ext_idx;
                g_gpopup.previews[i]->ext_handle =
                    (ext_idx >= 0 && ext_idx < g_n_ext_toplevels)
                        ? g_ext_toplevels[ext_idx].handle : NULL;
                g_gpopup.previews[i]->pool.fd = -1;
            }
        }
        if (g_gpopup.previews[i]) {
            if (old_i < 0 && was_open) {
                double stride = GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP;
                g_gpopup.previews[i]->anim_dx = stride;
                g_gpopup.previews[i]->anim_dx_start = stride;
            } else {
                g_gpopup.previews[i]->anim_dx = 0;
                g_gpopup.previews[i]->anim_dx_start = 0;
            }
        }
    }

    for (int i = 0; i < MAX_WINDOWS_PER_GROUP; i++) {
        if (old_previews[i] && !old_taken[i])
            gpopup_preview_destroy(old_previews[i]);
    }

    double inner_w = gpopup_preview_inner_w();
    double content_w = g_gpopup.n_windows * GPOPUP_PREVIEW_CARD_W +
                       (g_gpopup.n_windows - 1) * GPOPUP_PREVIEW_GAP;
    double view_w = content_w < inner_w ? content_w : inner_w;
    double new_w = view_w + 2.0 * MENU_PADDING;
    double new_x = popup_place_x(cx, new_w, 0);
    double new_h = MENU_PADDING * 2 + GPOPUP_PREVIEW_CARD_H + 10;
    double new_scroll_max = content_w > view_w ? content_w - view_w : 0;
    double new_scroll = was_open ? g_gpopup.scroll : 0;
    if (new_scroll > new_scroll_max) new_scroll = new_scroll_max;
    if (new_scroll < 0) new_scroll = 0;

    if (was_open) {
        gpopup_anim_start(new_x, new_w, new_h, new_scroll);
    } else {
        gpopup_anim_stop();
        g_gpopup.anim_x = new_x;
        g_gpopup.anim_w = new_w;
        g_gpopup.anim_h = new_h;
        g_gpopup.anim_scroll = new_scroll;
        g_gpopup.anim_target_x = new_x;
        g_gpopup.anim_target_w = new_w;
        g_gpopup.anim_target_h = new_h;
        g_gpopup.anim_target_scroll = new_scroll;
    }

    if (was_open) {
        double stride = GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP;
        int need = 0;
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            int oi = old_idx_map[i];
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (oi >= 0 && pv) {
                pv->anim_dx_start = (oi - i) * stride + pv->anim_dx_start;
                pv->anim_dx = pv->anim_dx_start;
                if (fabs(pv->anim_dx_start) >= 0.5) need = 1;
            }
        }
        if (need && !g_gpopup.anim_src) {
            g_gpopup.animating = 1;
            g_gpopup.anim_start_us = g_get_monotonic_time();
            g_gpopup.anim_last_us = g_gpopup.anim_start_us;
            g_gpopup.anim_elapsed_s = 0.0;
            g_gpopup.anim_src = anim_src_new(gpopup_anim_tick, NULL);
        }
        if (need) g_bar.fly_ps.needs_render = 1;
    }

    g_gpopup.w = (int)new_w;
    g_gpopup.x = new_x;
    g_gpopup.y = 0;
    g_gpopup.h = (int)new_h;
    g_gpopup.scroll = new_scroll;
    g_gpopup.scroll_max = new_scroll_max;
    g_gpopup.focus_on_leave_idx = focus_on_leave ? 0 : -1;
    g_gpopup.scroll_drag = 0;
    gpopup_clear_hover();
    popup_size_changed();
    gpopup_preview_start_all();
}

static void close_sibling_popups(void);
static void close_sibling_popups_keep_osk(void);
static void close_siblings_for_popup(void);
static void close_all_popups(void);

static void hover_delay_set(struct hover_delay *d, struct hover_target target, unsigned delay_ms);

static void
gpopup_open(int group_idx, double x, struct hover_target hover_src)
{
    close_siblings_for_popup();
    /* Claim hover ownership before the surface is sized/created: the strip
     * decides whether it can skip the xdg_popup grab from these flags, and a
     * grab would steal keyboard focus from the active app. */
    g_gpopup.hover_opened = hover_src.kind != HOVER_NONE;
    g_gpopup.hover_src = hover_src;
    struct taskbar_group *g = &g_box.taskbar_groups[group_idx];
    /* gpopup_fill_preview() sorts its array in place; don't reorder the
     * taskbar group's persistent window list. */
    int windows[MAX_WINDOWS_PER_GROUP];
    int n = g->n_windows < MAX_WINDOWS_PER_GROUP ? g->n_windows : MAX_WINDOWS_PER_GROUP;
    for (int i = 0; i < n; i++) windows[i] = g->windows[i];
    gpopup_fill_preview(g->n_windows, windows, NULL, x + g->w / 2.0, 0);
    hover_delay_set(&g_bar_app_tip, hover_none, 0);
}

static void
gpopup_open_pinned(int pinned_idx, double x, struct hover_target hover_src)
{
    const struct app_entry *a = &g_app.apps[g_app.pinned[pinned_idx]];
    int windows[MAX_WINDOWS_PER_GROUP];
    int count = windows_of_app(a, windows, MAX_WINDOWS_PER_GROUP);
    if (count < 1) return;
    close_siblings_for_popup();
    /* Claim hover ownership before the surface is sized/created: see
     * gpopup_open(). */
    g_gpopup.hover_opened = hover_src.kind != HOVER_NONE;
    g_gpopup.hover_src = hover_src;
    gpopup_fill_preview(count, windows, NULL, x + g_box.pl[pinned_idx].w / 2.0, 0);
    hover_delay_set(&g_bar_app_tip, hover_none, 0);
}

static void
gpopup_anim_advance(void)
{
    if (!g_gpopup.animating) return;
    /* Clamped virtual clock, same as the slide transitions: a stall
     * stretches the animation instead of jumping to its end. */
    gint64 now = g_get_monotonic_time();
    double dt = g_gpopup.anim_last_us
        ? (double)(now - g_gpopup.anim_last_us) / 1000000.0 : 0.0;
    g_gpopup.anim_last_us = now;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.05) dt = 0.05;
    g_gpopup.anim_elapsed_s += dt;
    double p = 1.0 - exp(-TRANS_RATE * g_gpopup.anim_elapsed_s);
    /* Snap to whole pixels like the slide transitions: panel/card
     * geometry lands on integer rects instead of resampling every
     * frame, and the <0.5px termination below still snaps exact. */
    g_gpopup.anim_x = floor(g_gpopup.anim_start_x + (g_gpopup.anim_target_x - g_gpopup.anim_start_x) * p + 0.5);
    g_gpopup.anim_w = floor(g_gpopup.anim_start_w + (g_gpopup.anim_target_w - g_gpopup.anim_start_w) * p + 0.5);
    g_gpopup.anim_h = floor(g_gpopup.anim_start_h + (g_gpopup.anim_target_h - g_gpopup.anim_start_h) * p + 0.5);
    g_gpopup.anim_scroll = floor(g_gpopup.anim_start_scroll + (g_gpopup.anim_target_scroll - g_gpopup.anim_start_scroll) * p + 0.5);
    if (g_gpopup.mode == GPOPUP_PREVIEW) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (pv) pv->anim_dx = floor(pv->anim_dx_start * (1.0 - p) + 0.5);
        }
    }
}

static void
gpopup_anim_stop(void)
{
    if (g_gpopup.anim_src) {
        anim_src_destroy(g_gpopup.anim_src);
        g_gpopup.anim_src = NULL;
    }
    g_gpopup.animating = 0;
}

static gboolean
gpopup_anim_tick(gpointer data)
{
    (void)data;
    if (!g_gpopup.animating || !g_gpopup.open) {
        g_gpopup.anim_src = NULL;
        g_gpopup.animating = 0;
        return G_SOURCE_REMOVE;
    }
    gpopup_anim_advance();
    g_bar.fly_ps.needs_render = 1;
    /* <= 0.5 (not <): anim values are snapped to whole pixels, so a
     * fractional target ending in .5 sits exactly 0.5 from its snapped
     * value forever and would never finish at a strict <. */
    int done = fabs(g_gpopup.anim_target_x - g_gpopup.anim_x) <= 0.5 &&
               fabs(g_gpopup.anim_target_w - g_gpopup.anim_w) <= 0.5 &&
               fabs(g_gpopup.anim_target_h - g_gpopup.anim_h) <= 0.5 &&
               fabs(g_gpopup.anim_target_scroll - g_gpopup.anim_scroll) <= 0.5;
    if (done && g_gpopup.mode == GPOPUP_PREVIEW) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (pv && fabs(pv->anim_dx) >= 0.5) { done = 0; break; }
        }
    }
    if (done) {
        g_gpopup.anim_x = g_gpopup.anim_target_x;
        g_gpopup.anim_w = g_gpopup.anim_target_w;
        g_gpopup.anim_h = g_gpopup.anim_target_h;
        g_gpopup.anim_scroll = g_gpopup.anim_target_scroll;
        g_gpopup.scroll = g_gpopup.anim_target_scroll;
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                struct gpopup_preview *pv = g_gpopup.previews[i];
                if (pv) { pv->anim_dx = 0; pv->anim_dx_start = 0; }
            }
        }
        g_gpopup.animating = 0;
        g_gpopup.anim_src = NULL;
        popup_size_changed();
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void
gpopup_anim_start(double tx, double tw, double th, double ts)
{
    if (!g_gpopup.open) return;
    if (!g_gpopup.animating) {
        g_gpopup.anim_x = g_gpopup.x;
        g_gpopup.anim_w = g_gpopup.w;
        g_gpopup.anim_h = g_gpopup.h;
        g_gpopup.anim_scroll = g_gpopup.scroll;
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                struct gpopup_preview *pv = g_gpopup.previews[i];
                if (pv) pv->anim_dx_start = pv->anim_dx;
            }
        }
    } else {
        gpopup_anim_advance();
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                struct gpopup_preview *pv = g_gpopup.previews[i];
                if (pv) pv->anim_dx_start = pv->anim_dx;
            }
        }
    }
    g_gpopup.anim_start_x = g_gpopup.anim_x;
    g_gpopup.anim_start_w = g_gpopup.anim_w;
    g_gpopup.anim_start_h = g_gpopup.anim_h;
    g_gpopup.anim_start_scroll = g_gpopup.anim_scroll;
    g_gpopup.anim_target_x = tx;
    g_gpopup.anim_target_w = tw;
    g_gpopup.anim_target_h = th;
    g_gpopup.anim_target_scroll = ts;
    g_gpopup.anim_start_us = g_get_monotonic_time();
    g_gpopup.anim_last_us = g_gpopup.anim_start_us;
    g_gpopup.anim_elapsed_s = 0.0;
    g_gpopup.animating = 1;
    int bounds_done = fabs(tx - g_gpopup.anim_x) < 0.5 &&
                      fabs(tw - g_gpopup.anim_w) < 0.5 &&
                      fabs(th - g_gpopup.anim_h) < 0.5 &&
                      fabs(ts - g_gpopup.anim_scroll) < 0.5;
    int cards_done = 1;
    if (g_gpopup.mode == GPOPUP_PREVIEW) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (pv && fabs(pv->anim_dx_start) >= 0.5) { cards_done = 0; break; }
        }
    }
    if (bounds_done && cards_done) {
        g_gpopup.anim_x = tx; g_gpopup.anim_w = tw; g_gpopup.anim_h = th;
        g_gpopup.anim_scroll = ts; g_gpopup.scroll = ts;
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                struct gpopup_preview *pv = g_gpopup.previews[i];
                if (pv) { pv->anim_dx = 0; pv->anim_dx_start = 0; }
            }
        }
        g_gpopup.animating = 0;
        return;
    }
    if (!g_gpopup.anim_src)
        g_gpopup.anim_src = anim_src_new(gpopup_anim_tick, NULL);
    g_bar.fly_ps.needs_render = 1;
}

static void
gpopup_close(void)
{
    if (!g_gpopup.open) return;
    gpopup_anim_stop();
    gpopup_hover_close_cancel();
    g_gpopup.hover_opened = 0;
    g_gpopup.hover_src = hover_none;
    g_gpopup.open = 0;
    g_gpopup.scroll_drag = 0;
    gpopup_clear_hover();
    /* Drop the live slot captures, but retain the downscaled cache:
     * the next open draws from it immediately, and its background
     * captures keep running without rendering anything while closed. */
    gpopup_preview_slots_clear();
    popup_size_changed();
}

static void
gpopup_scroll_to(int idx)
{
    if (g_gpopup.mode != GPOPUP_PREVIEW || idx < 0) return;
    double view_w = g_gpopup.w - MENU_PADDING * 2;
    double card_x = idx * (GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP);
    double cur = g_gpopup.animating ? g_gpopup.anim_target_scroll : g_gpopup.scroll;
    double target = cur;
    if (card_x < cur)
        target = card_x;
    else if (card_x + GPOPUP_PREVIEW_CARD_W > cur + view_w)
        target = card_x + GPOPUP_PREVIEW_CARD_W - view_w;
    if (target < 0) target = 0;
    if (target > g_gpopup.scroll_max) target = g_gpopup.scroll_max;
    if (fabs(target - cur) < 0.5) return;
    gpopup_anim_start(g_gpopup.animating ? g_gpopup.anim_target_x : g_gpopup.x,
                      g_gpopup.animating ? g_gpopup.anim_target_w : (double)g_gpopup.w,
                      g_gpopup.animating ? g_gpopup.anim_target_h : (double)g_gpopup.h,
                      target);
}

static void gpopup_open_jk_preview(void);

static void
gpopup_select_next(void)
{
    if (!g_gpopup.open || g_gpopup.focus_on_leave_idx < 0) {
        gpopup_open_jk_preview();
        if (!g_gpopup.open || g_gpopup.focus_on_leave_idx < 0)
            return;
        /* The preview just opened on the current window; advance once so the
         * first key press actually moves focus to the next window. */
    }
    if (g_gpopup.n_windows <= 0) return;
    int next = g_gpopup.hover_idx + 1;
    if (next >= g_gpopup.n_windows) next = 0;
    g_gpopup.hover_idx = next;
    g_gpopup.hover_close = -1;
    gpopup_scroll_to(next);
    render_request();
}

static void
gpopup_select_prev(void)
{
    if (!g_gpopup.open || g_gpopup.focus_on_leave_idx < 0) {
        gpopup_open_jk_preview();
        if (!g_gpopup.open || g_gpopup.focus_on_leave_idx < 0)
            return;
        /* The preview just opened on the current window; advance once so the
         * first key press actually moves focus to the previous window. */
    }
    if (g_gpopup.n_windows <= 0) return;
    int prev = g_gpopup.hover_idx - 1;
    if (prev < 0) prev = g_gpopup.n_windows - 1;
    g_gpopup.hover_idx = prev;
    g_gpopup.hover_close = -1;
    gpopup_scroll_to(prev);
    render_request();
}

static void
gpopup_activate_selected(void)
{
    if (!g_gpopup.open || g_gpopup.n_windows <= 0) return;
    int idx = g_gpopup.hover_idx;
    if (idx < 0) idx = 0;
    if (idx >= g_gpopup.n_windows) return;
    int tl_idx = g_gpopup.windows[idx];
    gpopup_close();
    if (tl_idx >= 0 && tl_idx < g_n_toplevels)
        zwlr_foreign_toplevel_handle_v1_activate(
            g_toplevels[tl_idx].handle, g_wl.seat);
    render_request();
}

static int find_wlr_toplevel_for_ext(int ext_idx, const char *used_wlr);

static void
gpopup_close_window(int idx)
{
    if (idx < 0 || idx >= g_gpopup.n_windows) return;
    int tl_idx = g_gpopup.windows[idx];
    if ((tl_idx < 0 || tl_idx >= g_n_toplevels) && g_gpopup.previews[idx]) {
        int ext_idx = g_gpopup.previews[idx]->ext_idx;
        if (ext_idx >= 0)
            tl_idx = find_wlr_toplevel_for_ext(ext_idx, NULL);
    }
    if (tl_idx >= 0 && tl_idx < g_n_toplevels)
        zwlr_foreign_toplevel_handle_v1_close(g_toplevels[tl_idx].handle);
}

static void
gpopup_open_jk_preview(void)
{
    int windows[MAX_WINDOWS_PER_GROUP];
    int ext_windows[MAX_WINDOWS_PER_GROUP];
    int count = 0;
    int prev_wlr = -1, prev_ext = -1;
    int was_open_all = g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW &&
                       g_gpopup.focus_on_leave_idx >= 0;
    int old_ext_wlr[MAX_TOPLEVELS];
    for (int i = 0; i < MAX_TOPLEVELS; i++) old_ext_wlr[i] = -1;
    if (was_open_all) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            int ei = g_gpopup.previews[i] ? g_gpopup.previews[i]->ext_idx : -1;
            if (ei >= 0 && ei < MAX_TOPLEVELS)
                old_ext_wlr[ei] = g_gpopup.windows[i];
        }
    }
    if (was_open_all && g_gpopup.hover_idx >= 0 && g_gpopup.hover_idx < g_gpopup.n_windows) {
        prev_wlr = g_gpopup.windows[g_gpopup.hover_idx];
        prev_ext = g_gpopup.previews[g_gpopup.hover_idx] ?
                   g_gpopup.previews[g_gpopup.hover_idx]->ext_idx : -1;
    }
    int active_tl = -1;
    for (int i = 0; i < g_n_toplevels; i++) {
        if (g_toplevels[i].activated) { active_tl = i; break; }
    }
    if (g_n_ext_toplevels > 0) {
        char used_wlr[MAX_TOPLEVELS];
        memset(used_wlr, 0, sizeof(used_wlr));
        for (int i = 0; i < g_n_ext_toplevels && count < MAX_WINDOWS_PER_GROUP; i++) {
            int wlr = -1;
            int old = (i < MAX_TOPLEVELS) ? old_ext_wlr[i] : -1;
            if (old >= 0 && old < g_n_toplevels && !used_wlr[old]) {
                int ep = g_ext_toplevels[i].pid;
                int wp = g_toplevels[old].pid;
                if (ep > 0 && wp > 0) {
                    if (ep == wp) wlr = old;
                } else {
                    const char *ea = g_ext_toplevels[i].app_id;
                    const char *wa = g_toplevels[old].app_id;
                    if (ea && wa && strcmp(ea, wa) == 0)
                        wlr = old;
                }
            }
            if (wlr < 0)
                wlr = find_wlr_toplevel_for_ext(i, used_wlr);
            if (wlr >= 0 && wlr < MAX_TOPLEVELS) used_wlr[wlr] = 1;
            ext_windows[count] = i;
            windows[count] = wlr;
            count++;
        }
    } else {
        for (int i = 0; i < g_n_toplevels && count < MAX_WINDOWS_PER_GROUP; i++) {
            windows[count] = i;
            ext_windows[count] = -1;
            count++;
        }
    }
    if (count == 0) {
        /* Last window closed under the preview: close the popup instead
         * of leaving it open on the dead window's last surface. */
        gpopup_close();
        return;
    }
    if (!(g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW &&
          g_gpopup.focus_on_leave_idx >= 0))
        close_siblings_for_popup();
    gpopup_fill_preview(count, windows, ext_windows, g_bar.width / 2.0, 1);
    /* The all-windows preview is keyboard-driven and grabbed: it is not the
     * hover preview, so drop any hover ownership a predecessor had. */
    g_gpopup.hover_opened = 0;
    g_gpopup.hover_src = hover_none;
    g_gpopup.hover_idx = 0;
    int sel = -1;
    if (prev_ext >= 0) {
        for (int i = 0; i < count; i++) {
            if (ext_windows[i] == prev_ext) { sel = i; break; }
        }
    }
    if (sel < 0 && prev_wlr >= 0) {
        for (int i = 0; i < count; i++) {
            if (windows[i] == prev_wlr) { sel = i; break; }
        }
    }
    if (sel < 0 && active_tl >= 0) {
        for (int i = 0; i < count; i++) {
            if (windows[i] == active_tl) { sel = i; break; }
        }
    }
    if (sel >= 0) g_gpopup.hover_idx = sel;
    gpopup_scroll_to(g_gpopup.hover_idx);
    render_request();
}

static const char *
cpop_label(int i)
{
    return (i == 0 && g_cpop.app_idx >= 0) ? "Open new window" : "Close window";
}

static void
cpop_open(int app_idx, int window_idx, double x)
{
    g_cpop.app_idx = app_idx;
    g_cpop.window_idx = window_idx;
    g_cpop.n_items = 0;
    if (app_idx >= 0) g_cpop.n_items++;
    if (window_idx >= 0) g_cpop.n_items++;
    if (g_cpop.n_items == 0) return;

    g_cpop.open = 1;
    cpop_clear_hover();

    double tw = 90;
    if (g_bar.cr) {
        for (int i = 0; i < g_cpop.n_items; i++) {
            double t = text_width_px(cpop_label(i)) + 20;
            if (t > tw) tw = t;
        }
    }
    g_cpop.w = tw * 1.2;
    g_cpop.x = popup_place_x(x, g_cpop.w, 0);
    g_cpop.h = MENU_PADDING * 2 + CTX_ROW_HEIGHT * g_cpop.n_items;
    g_cpop.y = popup_bottom_y(g_cpop.h);
    popup_size_changed();
}

static void
cpop_close(void)
{
    if (!g_cpop.open) return;
    g_cpop.open = 0;
    cpop_clear_hover();
    popup_size_changed();
}

static void
cpop_clear_hover(void)
{
    g_cpop.hover = -1;
}

static int
cpop_hit_test(double px, double py)
{
    if (!g_cpop.open) return -1;
    double ch = g_cpop.h;
    if (!in_rect(px, py, g_cpop.x, g_cpop.y, g_cpop.w, ch)) return -1;
    int row = (int)((py - g_cpop.y - MENU_PADDING) / CTX_ROW_HEIGHT);
    if (row < 0 || row >= g_cpop.n_items) return -1;
    return row;
}

struct vol_popup {
    int open;
    double x, y;
    double w, h;
    double mute_x, mute_y, mute_w, mute_h;
    double slider_x_min, slider_x_max, slider_y;
    int hover_mute;
    int dragging;
    int tab;
    int hover_tab;
    int hover_dev;
    double tab_y;
    double list_y;
};

static struct vol_popup g_volpop = { 0 };

static void pw_set_volume(float vol_pct);
static void pw_set_mute(int muted);
static double popup_panel_width(void);

static int
volpop_list_rows(void)
{
    int n = g_volpop.tab == 0 ? g_box.vol_snap.n_sinks : g_box.vol_snap.n_sources;
    if (n < 0) n = 0;
    return n;
}

static int
volpop_max_rows(void)
{
    int n = g_box.vol_snap.n_sinks > g_box.vol_snap.n_sources
            ? g_box.vol_snap.n_sinks : g_box.vol_snap.n_sources;
    if (n < 0) n = 0;
    return n;
}

static int
volpop_height(void)
{
    return (int)g_volpop.h;
}

static double
volpop_panel_width(void)
{
    double pw = popup_panel_width(); /* baseline/min width */
    double max_pw = pw;

    /* Cap audio panel to 25% of screen width (fallback to baseline cap). */
    if (g_bar.width > 0) {
        double cap = g_bar.width * 0.25;
        if (cap < 180.0) cap = 180.0; /* keep controls usable on tiny screens */
        if (max_pw < cap) max_pw = cap;
    } else {
        max_pw = pw * 2.0;
    }

    /* Measure device names from both tabs so width doesn't jump on tab switch. */
    double needed = pw;
    if (g_bar.cr) {
        const double side_pad = MENU_PADDING * 4.0;
        for (int i = 0; i < PW_MAX_DEVICES; i++) {
            struct audio_snap_item *it = &g_box.vol_snap.items[i];
            if (!it->desc[0] && !it->is_sink && !it->is_default && it->dev_idx == 0)
                continue;
            /* Skip obviously unused slots when snapshot is empty. */
            if (g_box.vol_snap.n_sinks + g_box.vol_snap.n_sources == 0)
                break;
            const char *name = it->desc[0] ? it->desc : "device";
            double tw = text_width_px(name);
            /* left: side padding + dot area (17px) ; right: side padding */
            double row_w = side_pad + 17.0 + tw + side_pad;
            if (row_w > needed) needed = row_w;
        }
    }

    if (needed < pw) needed = pw;
    if (needed > max_pw) needed = max_pw;
    return needed;
}

static void
volpop_recalc_layout(void)
{
    double pw = volpop_panel_width();
    /* Anchor on the bell's centre and let popup_place_x() clamp it to the
     * screen edge, same as every other panel. Handing it a pre-divided
     * right edge used to subtract pw/2 twice, which pinned the panel
     * TRAY_EDGE_PAD from the screen edge. */
    double px = popup_place_x(bell_center_x(), pw, 0);
    double tab_y = MENU_PADDING;
    double list_y = tab_y + VOL_TAB_H + 4;
    int n_rows = volpop_max_rows();
    double ctrl_y = list_y + n_rows * VOL_DEV_ROW_H + 4;
    double body_h = ctrl_y + VOL_ROW_H + MENU_PADDING;
    double yc = ctrl_y + VOL_ROW_H / 2.0;

    g_volpop.x = px;
    g_volpop.w = pw;
    g_volpop.h = body_h;
    g_volpop.y = popup_bottom_y(g_volpop.h);
    /* Sub-coordinates are absolute (surface-relative), not panel-relative:
     * the panel need not sit at y=0 when it bottom-anchors inside a taller
     * surface left over from a previous popup. tab_y/list_y above are
     * panel-relative offsets used only to derive the heights. */
    double oy = g_volpop.y;
    g_volpop.tab_y = tab_y + oy;
    g_volpop.list_y = list_y + oy;
    g_volpop.mute_x = px + MENU_PADDING;
    g_volpop.mute_y = yc - VOL_MUTE_ICON / 2.0 + oy;
    g_volpop.mute_w = VOL_MUTE_ICON;
    g_volpop.mute_h = VOL_MUTE_ICON;
    g_volpop.slider_y = yc + oy;

    char vlabel[8];
    snprintf(vlabel, sizeof(vlabel), "%d%%", 100);
    double label_w = text_width_px(vlabel);
    double label_right = px + pw - MENU_PADDING;
    double slider_right = label_right - 10 - label_w;
    g_volpop.slider_x_min = g_volpop.mute_x + VOL_MUTE_ICON + 10;
    g_volpop.slider_x_max = slider_right;
    if (g_volpop.slider_x_max < g_volpop.slider_x_min)
        g_volpop.slider_x_max = g_volpop.slider_x_min;
}

static void
volpop_clear_hover(void)
{
    g_volpop.hover_mute = 0;
    g_volpop.dragging = 0;
    g_volpop.hover_tab = -1;
    g_volpop.hover_dev = -1;
}

static void
volpop_open(void)
{
    g_volpop.open = 1;
    pw_reconnect_check();
    if (g_box.audio_present)
        audio_snapshot(&g_box.vol_snap);
    volpop_clear_hover();
    volpop_recalc_layout();
    popup_size_changed();
}

static void
volpop_close(void)
{
    if (!g_volpop.open) return;
    g_volpop.open = 0;
    volpop_clear_hover();
    popup_size_changed();
}

static int
volpop_hit_test(double px, double py)
{
    if (!g_volpop.open) return 0;
    return px >= g_volpop.x && px < g_volpop.x + g_volpop.w &&
           py >= g_volpop.y && py < g_volpop.y + g_volpop.h;
}

static int
volpop_tab_hit_test(double px, double py)
{
    if (!g_volpop.open) return -1;
    if (px < g_volpop.x || px >= g_volpop.x + g_volpop.w) return -1;
    if (py < g_volpop.tab_y || py >= g_volpop.tab_y + VOL_TAB_H) return -1;
    return (px - g_volpop.x) < g_volpop.w / 2.0 ? 0 : 1;
}

static int
volpop_dev_hit_test(double px, double py)
{
    if (!g_volpop.open) return -1;
    int n_rows = volpop_list_rows();
    if (n_rows <= 0) return -1;
    if (px < g_volpop.x || px >= g_volpop.x + g_volpop.w) return -1;
    if (py < g_volpop.list_y || py >= g_volpop.list_y + n_rows * VOL_DEV_ROW_H)
        return -1;
    int row = (int)((py - g_volpop.list_y) / VOL_DEV_ROW_H);
    if (row < 0 || row >= n_rows) return -1;
    return row;
}

static int
volpop_mute_hit_test(double px, double py)
{
    if (!g_volpop.open) return 0;
    return in_rect(px, py, g_volpop.mute_x - 4, g_volpop.mute_y - 4,
                   g_volpop.mute_w + 8, g_volpop.mute_h + 8);
}

static int
volpop_slider_hit_test(double px, double py)
{
    if (!g_volpop.open) return 0;
    if (px < g_volpop.slider_x_min || px > g_volpop.slider_x_max) return 0;
    double reach = VOL_SLIDER_H / 2.0 + 6;
    return py >= g_volpop.slider_y - reach && py <= g_volpop.slider_y + reach;
}

static void
volpop_set_from_x(double px)
{
    double range = g_volpop.slider_x_max - g_volpop.slider_x_min;
    if (range <= 0) return;
    float pct = (float)((px - g_volpop.slider_x_min) / range * VOLUME_MAX);
    if (pct < (float)VOLUME_MIN) pct = (float)VOLUME_MIN;
    if (pct > (float)VOLUME_MAX) pct = (float)VOLUME_MAX;
    pw_set_volume(pct);
    render_request();
}

static struct audio_dev *
volpop_active_dev(void)
{
    if (!g_pw.thread_loop) return NULL;
    int idx = (g_volpop.tab == 0) ? g_pw.sink_idx : g_pw.source_idx;
    struct audio_dev *d = NULL;
    if (idx >= 0 && idx < g_pw.n_devices)
        d = &g_pw.devices[idx];
    else
        for (int i = 0; i < g_pw.n_devices; i++)
            if (g_pw.devices[i].is_sink == (g_volpop.tab == 0)) {
                d = &g_pw.devices[i];
                break;
            }
    return d;
}

static void
volpop_scroll(double delta)
{
    if (!g_pw.thread_loop) return;
    pw_thread_loop_lock(g_pw.thread_loop);
    struct audio_dev *d = volpop_active_dev();
    int has_dev = (d != NULL);
    float vol = has_dev ? d->volume : 0.0f;
    pw_thread_loop_unlock(g_pw.thread_loop);
    if (!has_dev) return;
    vol += (float)delta;
    if (vol < (float)VOLUME_MIN) vol = (float)VOLUME_MIN;
    if (vol > (float)VOLUME_MAX) vol = (float)VOLUME_MAX;
    pw_set_volume(vol);
    render_request();
}

/* Try to set volume/mute via the parent Device's active Route with
 * save=true, which is the form WirePlumber records in its default-routes
 * state and reapplies at boot. The Props sub-object carries only the field
 * being changed; the device keeps the route's other props. Returns 1 when
 * the Route param was sent, 0 when no route matches this node (routeless
 * nodes, or a device whose route has not been reported) and the caller
 * should fall back to the node's own Props. Caller holds the PW lock. */
static int
pw_set_route_props(struct audio_dev *d, int have_linear, float linear, int muted)
{
    if (!d || !d->device_id) return 0;
    if (!have_linear && muted < 0) return 0;
    if (have_linear && d->channels <= 0) return 0;

    struct audio_hwdev *hw = NULL;
    for (int i = 0; i < g_pw.n_hwdevices; i++) {
        if (g_pw.hwdevices[i].id == d->device_id && g_pw.hwdevices[i].proxy) {
            hw = &g_pw.hwdevices[i];
            break;
        }
    }
    if (!hw) return 0;

    int want_direction = d->is_sink ? SPA_DIRECTION_OUTPUT : SPA_DIRECTION_INPUT;
    const struct audio_route *route = NULL;
    int candidates = 0;
    for (int i = 0; i < hw->n_routes; i++) {
        const struct audio_route *r = &hw->routes[i];
        if (r->direction != want_direction || r->device < 0) continue;
        if (r->available == SPA_PARAM_AVAILABILITY_no) continue;
        if (d->card_profile_device >= 0 &&
            r->device != d->card_profile_device)
            continue;
        route = r;
        candidates++;
    }
    if (!route || candidates != 1) return 0;

    uint8_t buffer[1024];
    struct spa_pod_builder builder;
    spa_pod_builder_init(&builder, buffer, sizeof(buffer));
    struct spa_pod_frame frame;

    spa_pod_builder_push_object(&builder, &frame,
                                SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
    spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_index, 0);
    spa_pod_builder_int(&builder, route->index);
    spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_direction, 0);
    spa_pod_builder_id(&builder, (uint32_t)route->direction);
    spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_device, 0);
    spa_pod_builder_int(&builder, route->device);
    if (route->profile >= 0) {
        spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_profile, 0);
        spa_pod_builder_int(&builder, route->profile);
    }
    spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_save, 0);
    spa_pod_builder_bool(&builder, 1);
    spa_pod_builder_prop(&builder, SPA_PARAM_ROUTE_props, 0);
    struct spa_pod_frame props_frame;
    spa_pod_builder_push_object(&builder, &props_frame,
                                SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    if (have_linear) {
        spa_pod_builder_prop(&builder, SPA_PROP_channelVolumes, 0);
        struct spa_pod_frame arr_frame;
        spa_pod_builder_push_array(&builder, &arr_frame);
        for (int i = 0; i < d->channels; i++)
            spa_pod_builder_float(&builder, linear);
        spa_pod_builder_pop(&builder, &arr_frame);
    }
    if (muted >= 0) {
        spa_pod_builder_prop(&builder, SPA_PROP_mute, 0);
        spa_pod_builder_bool(&builder, muted);
    }
    spa_pod_builder_pop(&builder, &props_frame);
    spa_pod_builder_pop(&builder, &frame);

    const struct spa_pod *pod = spa_pod_builder_deref(&builder, 0);
    if (!pod) return 0;
    pw_device_set_param((struct pw_device *)hw->proxy, SPA_PARAM_Route, 0, pod);
    return 1;
}

static void
pw_set_volume(float vol_pct)
{
    struct audio_dev *d;
    if (!g_pw.thread_loop) return;

    float linear = powf(vol_pct / 100.0f, 3.0f);
    linear = clampd(linear, 0.0f, 1.0f);

    pw_thread_loop_lock(g_pw.thread_loop);
    d = volpop_active_dev();
    if (!d || !d->proxy || d->channels == 0) {
        pw_thread_loop_unlock(g_pw.thread_loop);
        return;
    }

    if (pw_set_route_props(d, 1, linear, -1)) {
        pw_thread_loop_unlock(g_pw.thread_loop);
        return;
    }

    uint8_t buffer[1024];
    struct spa_pod_builder builder;
    spa_pod_builder_init(&builder, buffer, sizeof(buffer));
    struct spa_pod_frame frame;

    spa_pod_builder_push_object(&builder, &frame,
                                SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&builder, SPA_PROP_channelVolumes, 0);
    struct spa_pod_frame arr_frame;
    spa_pod_builder_push_array(&builder, &arr_frame);
    for (int i = 0; i < d->channels; i++)
        spa_pod_builder_float(&builder, linear);
    spa_pod_builder_pop(&builder, &arr_frame);
    spa_pod_builder_pop(&builder, &frame);

    const struct spa_pod *pod = spa_pod_builder_deref(&builder, 0);
    if (pod)
        pw_node_set_param((struct pw_node *)d->proxy,
                          SPA_PARAM_Props, 0, pod);
    pw_thread_loop_unlock(g_pw.thread_loop);
}

static void
pw_set_mute(int muted)
{
    struct audio_dev *d;
    if (!g_pw.thread_loop) return;

    pw_thread_loop_lock(g_pw.thread_loop);
    d = volpop_active_dev();
    if (!d || !d->proxy) {
        pw_thread_loop_unlock(g_pw.thread_loop);
        return;
    }

    if (pw_set_route_props(d, 0, 0.0f, muted)) {
        pw_thread_loop_unlock(g_pw.thread_loop);
        return;
    }

    uint8_t buffer[256];
    struct spa_pod_builder builder;
    spa_pod_builder_init(&builder, buffer, sizeof(buffer));
    struct spa_pod_frame frame;

    spa_pod_builder_push_object(&builder, &frame,
                                SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    spa_pod_builder_prop(&builder, SPA_PROP_mute, 0);
    spa_pod_builder_bool(&builder, muted);
    spa_pod_builder_pop(&builder, &frame);

    const struct spa_pod *pod = spa_pod_builder_deref(&builder, 0);
    if (pod)
        pw_node_set_param((struct pw_node *)d->proxy,
                          SPA_PARAM_Props, 0, pod);
    pw_thread_loop_unlock(g_pw.thread_loop);
}

/* Resolve by PW node id, not by array index: indices shift when devices
 * are added/removed, and the click path works from a snapshot taken
 * earlier. A stale index would silently persist the wrong device. */
static void
pw_set_default(uint32_t node_id)
{
    struct audio_dev *d = NULL;
    if (!g_pw.thread_loop) return;

    pw_thread_loop_lock(g_pw.thread_loop);
    for (int i = 0; i < g_pw.n_devices; i++) {
        if (g_pw.devices[i].id == node_id) {
            d = &g_pw.devices[i];
            break;
        }
    }
    if (!d) {
        pw_thread_loop_unlock(g_pw.thread_loop);
        return;
    }
    char json[640];
    snprintf(json, sizeof(json), "{\"name\":\"%s\"}", d->name);

    if (g_pw.metadata) {
        /* "default.configured.*" is the user preference: WirePlumber saves
         * it to its default-nodes state file and restores it at boot, then
         * derives the effective "default.*" from it. Setting only
         * "default.*" (as before) changed this session but was never
         * recorded anywhere. Set the configured key for persistence, then
         * the effective key so the switch applies immediately (and still
         * works under a non-WirePlumber session manager). */
        pw_metadata_set_property(g_pw.metadata, 0,
                                 d->is_sink ? "default.configured.audio.sink"
                                            : "default.configured.audio.source",
                                 "Spa:String:JSON", json);
        pw_metadata_set_property(g_pw.metadata, 0,
                                 d->is_sink ? "default.audio.sink" : "default.audio.source",
                                 "Spa:String:JSON", json);
    }
    pw_thread_loop_unlock(g_pw.thread_loop);
}

/* Row -> snapshot item index. Bounded by the snapshot's own item
 * count, not by the live device count, which may have changed since
 * the snapshot was taken. */
static int
volpop_row_to_dev(int row)
{
    int want_sink = (g_volpop.tab == 0);
    int k = 0;
    for (int i = 0; i < g_box.vol_snap.n_items; i++) {
        struct audio_snap_item *it = &g_box.vol_snap.items[i];
        if (it->is_sink != want_sink) continue;
        if (k == row) return it->dev_idx;
        k++;
    }
    return -1;
}

#define WS_MAX 9
struct workspace_state {
    char name[8];
    int active;
    struct ext_workspace_handle_v1 *handle;
};

static struct workspace_state g_workspaces[WS_MAX];

struct ws_proxy {
    struct ext_workspace_handle_v1 *handle;
    char name[64];
    uint32_t state;
    int removed;
};

static struct ws_proxy g_ws_proxies[WS_MAX];

static struct {
    int ws_count;
    int ws_proxies_n;
} g_ws = { 0 };

static struct {
    int tiling; /* 0=floating, 1=tiling for active workspace */
} g_layout = { 0 };

static void
workspaces_placeholder_init(void)
{
    for (int i = 0; i < WS_MAX; i++) {
        snprintf(g_workspaces[i].name, sizeof(g_workspaces[i].name), "%d", i + 1);
        g_workspaces[i].active = (i == 0);
        g_workspaces[i].handle = NULL;
    }
    g_ws.ws_count = WS_MAX;
}

static const struct ext_workspace_handle_v1_listener ws_handle_listener;

static void
workspaces_compact_proxies(void)
{
    int n = 0;
    for (int i = 0; i < g_ws.ws_proxies_n; i++) {
        struct ws_proxy *p = &g_ws_proxies[i];
        if (p->removed) continue;
        if (n != i) {
            g_ws_proxies[n] = *p;
            /* The proxy already has a listener installed from ws_mgr_workspace().
             * add_listener() would refuse a second one and leave user_data
             * pointing at the old (now overwritten) array slot. Update only
             * the user_data so events reach the struct at its new position. */
            wl_proxy_set_user_data((struct wl_proxy *)g_ws_proxies[n].handle,
                                   &g_ws_proxies[n]);
        }
        n++;
    }
    g_ws.ws_proxies_n = n;
}

static void
workspaces_sync_from_proxies(void)
{
    workspaces_compact_proxies();
    int n = 0;
    for (int i = 0; i < g_ws.ws_proxies_n; i++) {
        struct ws_proxy *p = &g_ws_proxies[i];
        if (p->removed) continue;
        if (n >= WS_MAX) break;
        g_workspaces[n].active = (p->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0;
        snprintf(g_workspaces[n].name, sizeof(g_workspaces[n].name), "%s", p->name);
        g_workspaces[n].handle = p->handle;
        n++;
    }
    g_ws.ws_count = n;
    render_request();
}

/* g_workspaces[] mirrors the proxy handles, but the mirror is only refreshed
 * on manager.done(). A workspace can be removed before that event arrives, so
 * clear the cached pointer the moment its handle is destroyed. */
static void
workspaces_clear_cached_handle(struct ext_workspace_handle_v1 *handle)
{
    if (!handle) return;
    for (int i = 0; i < WS_MAX; i++)
        if (g_workspaces[i].handle == handle)
            g_workspaces[i].handle = NULL;
}

static void
workspace_switch_to(int row)
{
    if (row < 0 || row >= g_ws.ws_count) return;
    if (g_wl.ext_ws_mgr && g_workspaces[row].handle) {
        ext_workspace_handle_v1_activate(g_workspaces[row].handle);
        ext_workspace_manager_v1_commit(g_wl.ext_ws_mgr);
    }
    for (int i = 0; i < g_ws.ws_count; i++)
        g_workspaces[i].active = (i == row);
    render_request();
}

/* Step one workspace forward (+1) or back (-1), clamping at the ends. Used by
 * the scroll wheel over the bar's workspace icon and the popup's button row. */
static void
workspace_scroll_step(int dir)
{
    if (g_ws.ws_count <= 0) return;
    int cur = 0;
    for (int i = 0; i < g_ws.ws_count; i++) {
        if (g_workspaces[i].active) { cur = i; break; }
    }
    int row = cur + dir;
    if (row < 0) row = 0;
    if (row >= g_ws.ws_count) row = g_ws.ws_count - 1;
    if (row != cur) workspace_switch_to(row);
}

static void
ws_handle_id(void *data, struct ext_workspace_handle_v1 *h, const char *id)
{ (void)data; (void)h; (void)id; }

static void
ws_handle_name(void *data, struct ext_workspace_handle_v1 *h, const char *name)
{
    struct ws_proxy *p = data;
    (void)h;
    snprintf(p->name, sizeof(p->name), "%s", name);
}

static void
ws_handle_coordinates(void *data, struct ext_workspace_handle_v1 *h,
    struct wl_array *coordinates)
{ (void)data; (void)h; (void)coordinates; }

static void
ws_handle_state(void *data, struct ext_workspace_handle_v1 *h, uint32_t state)
{
    struct ws_proxy *p = data;
    (void)h;
    p->state = state;
}

static void
ws_handle_capabilities(void *data, struct ext_workspace_handle_v1 *h,
    uint32_t caps)
{ (void)data; (void)h; (void)caps; }

static void
ws_handle_removed(void *data, struct ext_workspace_handle_v1 *h)
{
    struct ws_proxy *p = data;
    if (p->handle) {
        workspaces_clear_cached_handle(p->handle);
        ext_workspace_handle_v1_destroy(p->handle);
        p->handle = NULL;
    } else if (h) {
        workspaces_clear_cached_handle(h);
        ext_workspace_handle_v1_destroy(h);
    }
    p->removed = 1;
}

static const struct ext_workspace_handle_v1_listener ws_handle_listener = {
    .id = ws_handle_id,
    .name = ws_handle_name,
    .coordinates = ws_handle_coordinates,
    .state = ws_handle_state,
    .capabilities = ws_handle_capabilities,
    .removed = ws_handle_removed,
};

static void
ws_mgr_workspace_group(void *data, struct ext_workspace_manager_v1 *m,
    struct ext_workspace_group_handle_v1 *group)
{
    (void)data; (void)m;
    if (group)
        ext_workspace_group_handle_v1_destroy(group);
}

static void
ws_mgr_workspace(void *data, struct ext_workspace_manager_v1 *m,
    struct ext_workspace_handle_v1 *handle)
{
    (void)data; (void)m;
    /* Reclaim slots from already-removed handles first: a replacement
     * created in the same batch as the removal that freed its slot must
     * not be destroyed just for arriving before the next sync. */
    workspaces_compact_proxies();
    if (g_ws.ws_proxies_n >= WS_MAX) {
        if (handle)
            ext_workspace_handle_v1_destroy(handle);
        return;
    }
    struct ws_proxy *p = &g_ws_proxies[g_ws.ws_proxies_n++];
    p->handle = handle;
    p->name[0] = '\0';
    p->state = 0;
    p->removed = 0;
    ext_workspace_handle_v1_add_listener(handle, &ws_handle_listener, p);
}

static void
ws_mgr_done(void *data, struct ext_workspace_manager_v1 *m)
{
    (void)data; (void)m;
    workspaces_sync_from_proxies();
}

static void
ws_mgr_finished(void *data, struct ext_workspace_manager_v1 *m)
{
    (void)data;
    for (int i = 0; i < g_ws.ws_proxies_n; i++) {
        if (g_ws_proxies[i].handle) {
            ext_workspace_handle_v1_destroy(g_ws_proxies[i].handle);
            g_ws_proxies[i].handle = NULL;
        }
    }
    if (g_wl.ext_ws_mgr == m) g_wl.ext_ws_mgr = NULL;
    ext_workspace_manager_v1_destroy(m);
    g_ws.ws_proxies_n = 0;
    workspaces_placeholder_init();
}

static const struct ext_workspace_manager_v1_listener ws_mgr_listener = {
    .workspace_group = ws_mgr_workspace_group,
    .workspace = ws_mgr_workspace,
    .done = ws_mgr_done,
    .finished = ws_mgr_finished,
};

struct ws_popup {
    int open;
    double x, y, w, h;
    int hover_row;
};

static struct ws_popup g_wspop = { 0 };

/* Night light controls live in the notification panel's quick-actions card.
 * The state is kept here so the gamma and persistence paths stay independent
 * of whichever popup happens to be open. */
struct night_light {
    int on;
    int pct;            /* 0-100 filter intensity */
    int dragging;
    int visible;        /* laid out and interactive */
    /* Geometry of the block inside the quick-actions card, computed by
     * notifpop_recalc_layout() so drawing and hit-testing cannot drift. */
    double box_x, box_y, box_w, box_h;
    double toggle_x, toggle_y;
    double sx, sxmax, sy;   /* slider track geometry */
};

static struct night_light g_nl = { 0 };

struct gaming_mode {
    int on;
    int visible;
    double box_x, box_y, box_w, box_h;
    double toggle_x, toggle_y;
};

static struct gaming_mode g_gaming = { 0 };

static void
gaming_mode_path(char *out, size_t n)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = g_get_home_dir();
    snprintf(out, n, "%s/.config/jt/gamemode.conf", home);
}

static void
gaming_mode_load(void)
{
    char path[256];
    gaming_mode_path(path, sizeof(path));
    g_gaming.on = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;
        char *ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t' || ke[-1] == '\r' || ke[-1] == '\n')) *--ke = '\0';
        while (*val == ' ' || *val == '\t') val++;
        char *ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r' || ve[-1] == '\n')) *--ve = '\0';
        if (strcmp(key, "gaming_frame_pacing") && strcmp(key, "gaming") && strcmp(key, "gamemode"))
            continue;
        g_gaming.on = (!strcasecmp(val, "true") || !strcasecmp(val, "on") ||
                       !strcasecmp(val, "yes") || !strcmp(val, "1")) ? 1 : 0;
    }
    fclose(f);
}

static void
gaming_mode_save(void)
{
    char path[256];
    char dir[256];
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = g_get_home_dir();
    gaming_mode_path(path, sizeof(path));
    snprintf(dir, sizeof(dir), "%s/.config/jt", home);
    g_mkdir_with_parents(dir, 0755);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "gaming_frame_pacing=%s\n", g_gaming.on ? "true" : "false");
    fclose(f);
}

static void
gaming_mode_apply(void)
{
    gaming_mode_save();
    theme_send_line("jtlabwc", g_gaming.on ? "gaming on\n" : "gaming off\n");
}


static int
wspop_rows(void)
{
    return g_ws.ws_count > 0 ? g_ws.ws_count : 1;
}

static double
wspop_width(void)
{
    int n = wspop_rows();
    double ws_w = MENU_PADDING * 2 + n * WS_BTN_SIZE + (n - 1) * WS_BTN_GAP;
    return ws_w > POPUP_PANEL_MIN_W ? ws_w : POPUP_PANEL_MIN_W;
}

/* The bar's top-row popups (workspaces, volume, weather, calendar) all share
 * one width, so they line up as a single column instead of four ragged ones.
 * The workspaces popup has the most content, so its computed width is the one
 * that drives all of them; every popup derives its own internal layout from the
 * width it is handed, so nothing needs a per-popup override. */
static double
popup_panel_width(void)
{
    return wspop_width();
}

/* Content height, excluding the gap the panel adds above the bar. */
static double
wspop_body_h(void)
{
    return MENU_PADDING + WS_BTN_SIZE + MENU_PADDING;
}

static int
wspop_height(void)
{
    double h = wspop_body_h();
    return (int)h;
}

/* Row tops, all derived so drawing and hit-testing cannot drift apart. */
static double
wspop_ws_y(void)
{
    return g_wspop.y + MENU_PADDING;
}

static void
wspop_open(void)
{
    g_wspop.open = 1;
    g_wspop.hover_row = -1;

    double pw = popup_panel_width();
    double icon_center = workspace_icon_x() + WS_ICON_SIZE / 2.0;
    g_wspop.x = popup_place_x(icon_center, pw, 0);
    g_wspop.w = pw;
    g_wspop.h = wspop_body_h();
    g_wspop.y = popup_bottom_y(wspop_height());

    popup_size_changed();
}

static void
wspop_close(void)
{
    if (!g_wspop.open) return;
    g_wspop.open = 0;
    g_wspop.hover_row = -1;
    popup_size_changed();
}

static int
wspop_hit_test(double px, double py)
{
    if (!g_wspop.open) return -1;

    /* Workspace button row */
    double btn_y = wspop_ws_y();
    if (!in_rect(px, py, g_wspop.x, btn_y, g_wspop.w, WS_BTN_SIZE)) return -1;
    double step = WS_BTN_SIZE + WS_BTN_GAP;
    double rel = px - g_wspop.x - MENU_PADDING;
    int col = (int)(rel / step);
    if (col < 0 || col >= g_ws.ws_count) return -1;
    if (rel - col * step >= WS_BTN_SIZE) return -1;
    return col;
}

/* ---------------------------------------------------------------------------
 * Radio toggles (Wi-Fi / Bluetooth) in the notification panel's
 * quick-actions card.
 *
 * These are the same D-Bus calls jtnetworks makes: NetworkManager's
 * WirelessEnabled property (the property libnm sets under the hood for its
 * Wi-Fi toggle) and BlueZ Adapter1.Powered via Properties.Set. JTLab talks
 * to the system bus directly over GDBus instead of taking a libnm
 * dependency just for two properties, and follows PropertiesChanged so
 * the buttons also track toggles made elsewhere (jtnetworks, nmcli,
 * bluetoothctl, ...). State is re-read whenever the panel opens, which
 * covers anything a missed signal left behind.
 *
 * Airplane mode is NetworkManager's AirplaneMode property on the same
 * object: setting it powers down every radio NM manages at once.
 * ------------------------------------------------------------------------- */

#define RADIO_NM_SERVICE    "org.freedesktop.NetworkManager"
#define RADIO_NM_PATH       "/org/freedesktop/NetworkManager"
#define RADIO_NM_IFACE      "org.freedesktop.NetworkManager"
#define RADIO_BT_SERVICE    "org.bluez"
/* BlueZ's ObjectManager lives at the root path (adapters are object
 * paths below it, e.g. /org/bluez/hci0) -- GetManagedObjects and the
 * InterfacesAdded/Removed signals are all served from "/" there. */
#define RADIO_BT_ROOT       "/"
#define RADIO_BT_IFACE      "org.bluez.Adapter1"
#define RADIO_PROPS_IFACE   "org.freedesktop.DBus.Properties"
#define RADIO_OBJMAN_IFACE  "org.freedesktop.DBus.ObjectManager"
#define RADIO_TIMEOUT_MS    5000
#define RADIO_BT_MANAGED_OBJECTS_TYPE "(a{oa{sa{sv}}})"

enum { RADIO_WIFI = 0, RADIO_BLUETOOTH = 1, RADIO_AIRPLANE = 2, RADIO_COUNT = 3 };

struct radio_state {
    GDBusConnection *bus;           /* system bus */
    GCancellable *cancel;           /* cancels every in-flight radio call */
    guint wifi_sig;                 /* NM PropertiesChanged */
    guint bt_sig;                   /* BlueZ Adapter1 PropertiesChanged */
    guint bt_added_sig;             /* BlueZ InterfacesAdded */
    guint bt_removed_sig;           /* BlueZ InterfacesRemoved */
    int wifi_on, wifi_known;
    int bt_on, bt_known;
    int airplane_on, airplane_known;
    int wifi_pending, bt_pending, airplane_pending; /* own writes in flight */
    int bt_refresh_inflight;        /* a GetManagedObjects is outstanding */
    int bt_refresh_again;           /* ...and another was asked for meanwhile */
    /* Selected BlueZ adapter object path, "" until one is discovered.
     * Kept across refreshes (like jtnetworks) so a powered-off adapter
     * stays the toggle target instead of hopping to another adapter. */
    char bt_adapter_path[256];
};

static struct radio_state g_radio = { 0 };

static void radio_wifi_refresh(void);
static void radio_airplane_refresh(void);
static void radio_bt_refresh(void);
static void radio_set_refresh_later(int which);

static void
radio_wifi_get_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err);
    if (!reply) {
        if (err && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            /* NetworkManager is unreachable (or has no wireless): the
             * button drops to its unknown/dimmed state. */
            g_radio.wifi_known = 0;
            render_request();
        }
        g_clear_error(&err);
        return;
    }
    GVariant *inner = g_variant_get_child_value(reply, 0);
    GVariant *value = inner ? g_variant_get_variant(inner) : NULL;
    if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        /* While our own Set is in flight its optimistic value wins; a
         * Get that raced it could still read the pre-toggle state. */
        if (!g_radio.wifi_pending)
            g_radio.wifi_on = g_variant_get_boolean(value) ? 1 : 0;
        g_radio.wifi_known = 1;
        render_request();
    }
    if (value) g_variant_unref(value);
    if (inner) g_variant_unref(inner);
    g_variant_unref(reply);
}

static void
radio_airplane_get_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err);
    if (!reply) {
        if (err && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_radio.airplane_known = 0;
            render_request();
        }
        g_clear_error(&err);
        return;
    }
    GVariant *inner = g_variant_get_child_value(reply, 0);
    GVariant *value = inner ? g_variant_get_variant(inner) : NULL;
    if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        if (!g_radio.airplane_pending)
            g_radio.airplane_on = g_variant_get_boolean(value) ? 1 : 0;
        g_radio.airplane_known = 1;
        render_request();
    }
    if (value) g_variant_unref(value);
    if (inner) g_variant_unref(inner);
    g_variant_unref(reply);
}

struct radio_bt_adapter {
    char path[256];
    int powered;
};

static void
radio_bt_get_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err);
    g_radio.bt_refresh_inflight = 0;
    if (!reply) {
        if (err && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_radio.bt_known = 0;
            g_radio.bt_adapter_path[0] = 0;
            render_request();
        }
        g_clear_error(&err);
        if (g_radio.bt_refresh_again) {
            g_radio.bt_refresh_again = 0;
            radio_bt_refresh();
        }
        return;
    }

    struct radio_bt_adapter adapters[8];
    int n_adapters = 0;
    GVariantIter *objects = NULL;
    g_variant_get(reply, RADIO_BT_MANAGED_OBJECTS_TYPE, &objects);
    const char *path = NULL;
    GVariantIter *ifaces = NULL;
    while (objects && g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const char *iface = NULL;
        GVariant *props = NULL;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &iface, &props)) {
            if (!g_strcmp0(iface, RADIO_BT_IFACE) &&
                n_adapters < (int)(sizeof(adapters) / sizeof(adapters[0]))) {
                struct radio_bt_adapter *ad = &adapters[n_adapters++];
                gboolean powered = FALSE;
                snprintf(ad->path, sizeof(ad->path), "%s", path ? path : "");
                g_variant_lookup(props, "Powered", "b", &powered);
                ad->powered = powered ? 1 : 0;
            }
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    if (objects) g_variant_iter_free(objects);
    g_variant_unref(reply);

    /* Bubble sort by object path: a handful of adapters at most, and a
     * stable order keeps the "first powered adapter" pick predictable. */
    for (int i = 0; i < n_adapters; i++) {
        for (int j = i + 1; j < n_adapters; j++) {
            if (strcmp(adapters[j].path, adapters[i].path) < 0) {
                struct radio_bt_adapter tmp = adapters[i];
                adapters[i] = adapters[j];
                adapters[j] = tmp;
            }
        }
    }

    int sel = -1;
    for (int i = 0; i < n_adapters; i++) {
        if (!g_strcmp0(adapters[i].path, g_radio.bt_adapter_path)) {
            sel = i;
            break;
        }
    }
    if (sel < 0) {
        for (int i = 0; i < n_adapters; i++) {
            if (adapters[i].powered) {
                sel = i;
                break;
            }
        }
        if (sel < 0 && n_adapters > 0)
            sel = 0;
    }

    if (sel >= 0) {
        snprintf(g_radio.bt_adapter_path, sizeof(g_radio.bt_adapter_path),
                 "%s", adapters[sel].path);
        if (!g_radio.bt_pending)
            g_radio.bt_on = adapters[sel].powered;
        g_radio.bt_known = 1;
    } else {
        g_radio.bt_on = 0;
        g_radio.bt_known = 0;
        g_radio.bt_adapter_path[0] = 0;
    }
    render_request();
    if (g_radio.bt_refresh_again) {
        g_radio.bt_refresh_again = 0;
        radio_bt_refresh();
    }
}

static void
radio_wifi_refresh(void)
{
    if (!g_radio.bus) return;
    g_dbus_connection_call(g_radio.bus, RADIO_NM_SERVICE, RADIO_NM_PATH,
        RADIO_PROPS_IFACE, "Get",
        g_variant_new("(ss)", RADIO_NM_IFACE, "WirelessEnabled"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_wifi_get_cb, NULL);
}

static void
radio_airplane_refresh(void)
{
    if (!g_radio.bus) return;
    g_dbus_connection_call(g_radio.bus, RADIO_NM_SERVICE, RADIO_NM_PATH,
        RADIO_PROPS_IFACE, "Get",
        g_variant_new("(ss)", RADIO_NM_IFACE, "AirplaneMode"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_airplane_get_cb, NULL);
}

static void
radio_bt_refresh(void)
{
    if (!g_radio.bus) return;
    /* Coalesce: a discovery burst fires InterfacesAdded for every device
     * BlueZ sees, and each one used to stack another GetManagedObjects
     * round trip. One in flight is enough; the reply re-checks the flag. */
    if (g_radio.bt_refresh_inflight) {
        g_radio.bt_refresh_again = 1;
        return;
    }
    g_radio.bt_refresh_inflight = 1;
    g_dbus_connection_call(g_radio.bus, RADIO_BT_SERVICE, RADIO_BT_ROOT,
        RADIO_OBJMAN_IFACE, "GetManagedObjects", NULL,
        G_VARIANT_TYPE(RADIO_BT_MANAGED_OBJECTS_TYPE),
        G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_bt_get_cb, NULL);
}

static void
radio_set_refresh_later(int which)
{
    if (which == RADIO_WIFI)
        radio_wifi_refresh();
    else if (which == RADIO_AIRPLANE)
        radio_airplane_refresh();
    else
        radio_bt_refresh();
}

static void
radio_set_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    int which = (int)(intptr_t)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &err);
    if (reply) g_variant_unref(reply);
    int failed = err != NULL;
    int cancelled = err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&err);

    if (which == RADIO_WIFI) {
        if (g_radio.wifi_pending > 0) g_radio.wifi_pending--;
    } else if (which == RADIO_AIRPLANE) {
        if (g_radio.airplane_pending > 0) g_radio.airplane_pending--;
    } else {
        if (g_radio.bt_pending > 0) g_radio.bt_pending--;
    }
    /* A rejected write leaves the optimistic value wrong: fall back to
     * the real radio state instead of showing the toggle we asked for. */
    if (failed && !cancelled)
        radio_set_refresh_later(which);
    render_request();
}

/* PropertiesChanged on both radios: (interface, changed, invalidated).
 * user_data is the RADIO_* index of the radio the subscription follows. */
static void
radio_props_changed_cb(GDBusConnection *connection, const gchar *sender_name,
                       const gchar *object_path, const gchar *interface_name,
                       const gchar *signal_name, GVariant *parameters,
                       gpointer user_data)
{
    (void)connection; (void)sender_name; (void)interface_name;
    (void)signal_name;
    int which = (int)(intptr_t)user_data;
    const gchar *iface = NULL;
    g_variant_get_child(parameters, 0, "&s", &iface);
    const char *want = which == RADIO_WIFI ? RADIO_NM_IFACE : RADIO_BT_IFACE;
    if (!iface || strcmp(iface, want) != 0) return;

    GVariant *changed = g_variant_get_child_value(parameters, 1);
    gboolean on = FALSE;
    if (which == RADIO_WIFI) {
        int nm_changed = 0;
        if (changed && g_variant_lookup(changed, "WirelessEnabled", "b", &on)) {
            g_radio.wifi_known = 1;
            if (!g_radio.wifi_pending)
                g_radio.wifi_on = on ? 1 : 0;
            nm_changed = 1;
        }
        if (changed && g_variant_lookup(changed, "AirplaneMode", "b", &on)) {
            g_radio.airplane_known = 1;
            if (!g_radio.airplane_pending)
                g_radio.airplane_on = on ? 1 : 0;
            nm_changed = 1;
        }
        if (nm_changed) {
            /* Keep the bar's sysfs-driven network icon in step with the
             * radio state instead of waiting for its next poll. */
            net_update();
            render_request();
        }
    } else {
        if (changed && g_variant_lookup(changed, "Powered", "b", &on)) {
            g_radio.bt_known = 1;
            if (!g_radio.bt_pending)
                g_radio.bt_on = on ? 1 : 0;
            /* Adopt a signalled adapter only until a selection exists;
             * GetManagedObjects stays the authority for which adapter
             * the button toggles. */
            if (!g_radio.bt_adapter_path[0] && object_path)
                snprintf(g_radio.bt_adapter_path,
                         sizeof(g_radio.bt_adapter_path), "%s", object_path);
            render_request();
        }
    }
    if (changed) g_variant_unref(changed);
}

static void
radio_bt_objects_cb(GDBusConnection *connection, const gchar *sender_name,
                    const gchar *object_path, const gchar *interface_name,
                    const gchar *signal_name, GVariant *parameters,
                    gpointer user_data)
{
    (void)connection; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name; (void)parameters;
    (void)user_data;
    /* An adapter appeared or vanished: re-read the managed objects. */
    radio_bt_refresh();
}

static void
radio_subscribe_all(void)
{
    g_radio.wifi_sig = g_dbus_connection_signal_subscribe(
        g_radio.bus, RADIO_NM_SERVICE, RADIO_PROPS_IFACE, "PropertiesChanged",
        RADIO_NM_PATH, RADIO_NM_IFACE, G_DBUS_SIGNAL_FLAGS_NONE,
        radio_props_changed_cb, (gpointer)(intptr_t)RADIO_WIFI, NULL);
    g_radio.bt_sig = g_dbus_connection_signal_subscribe(
        g_radio.bus, RADIO_BT_SERVICE, RADIO_PROPS_IFACE, "PropertiesChanged",
        NULL, RADIO_BT_IFACE, G_DBUS_SIGNAL_FLAGS_NONE,
        radio_props_changed_cb, (gpointer)(intptr_t)RADIO_BLUETOOTH, NULL);
    g_radio.bt_added_sig = g_dbus_connection_signal_subscribe(
        g_radio.bus, RADIO_BT_SERVICE, RADIO_OBJMAN_IFACE, "InterfacesAdded",
        RADIO_BT_ROOT, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        radio_bt_objects_cb, NULL, NULL);
    g_radio.bt_removed_sig = g_dbus_connection_signal_subscribe(
        g_radio.bus, RADIO_BT_SERVICE, RADIO_OBJMAN_IFACE, "InterfacesRemoved",
        RADIO_BT_ROOT, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        radio_bt_objects_cb, NULL, NULL);
}

/* Connect to the system bus (once) and follow both radios. Safe to call
 * repeatedly: later calls only re-read the state, so a bus that was down
 * at startup is picked up again when the panel next opens. */
static void
radio_ensure(void)
{
    glib_ctx_ensure();
    if (!g_radio.cancel)
        g_radio.cancel = g_cancellable_new();
    if (!g_radio.bus) {
        GError *err = NULL;
        g_radio.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
        if (!g_radio.bus) {
            g_clear_error(&err);
            return;
        }
        radio_subscribe_all();
    }
    radio_wifi_refresh();
    radio_airplane_refresh();
    radio_bt_refresh();
}

static void
radio_init(void)
{
    radio_ensure();
}

static void
radio_refresh_all(void)
{
    radio_ensure();
}

static void
radio_shutdown(void)
{
    if (g_radio.cancel)
        g_cancellable_cancel(g_radio.cancel);
    if (g_radio.bus) {
        if (g_radio.wifi_sig)
            g_dbus_connection_signal_unsubscribe(g_radio.bus, g_radio.wifi_sig);
        if (g_radio.bt_sig)
            g_dbus_connection_signal_unsubscribe(g_radio.bus, g_radio.bt_sig);
        if (g_radio.bt_added_sig)
            g_dbus_connection_signal_unsubscribe(g_radio.bus, g_radio.bt_added_sig);
        if (g_radio.bt_removed_sig)
            g_dbus_connection_signal_unsubscribe(g_radio.bus, g_radio.bt_removed_sig);
        g_radio.wifi_sig = g_radio.bt_sig = 0;
        g_radio.bt_added_sig = g_radio.bt_removed_sig = 0;
        g_clear_object(&g_radio.bus);
    }
    g_clear_object(&g_radio.cancel);
    g_radio.wifi_on = g_radio.wifi_known = 0;
    g_radio.bt_on = g_radio.bt_known = 0;
    g_radio.airplane_on = g_radio.airplane_known = 0;
    g_radio.wifi_pending = g_radio.bt_pending = 0;
    g_radio.airplane_pending = 0;
    g_radio.bt_refresh_inflight = g_radio.bt_refresh_again = 0;
    g_radio.bt_adapter_path[0] = 0;
}

static void
radio_wifi_toggle(void)
{
    radio_ensure();
    if (!g_radio.bus || !g_radio.wifi_known) {
        radio_wifi_refresh();
        return;
    }
    int on = !g_radio.wifi_on;
    g_radio.wifi_on = on;    /* optimistic; the Set reply reconciles */
    g_radio.wifi_pending++;
    g_dbus_connection_call(g_radio.bus, RADIO_NM_SERVICE, RADIO_NM_PATH,
        RADIO_PROPS_IFACE, "Set",
        g_variant_new("(ssv)", RADIO_NM_IFACE, "WirelessEnabled",
                      g_variant_new_boolean(on)),
        NULL, G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_set_cb, (gpointer)(intptr_t)RADIO_WIFI);
    render_request();
}

static void
radio_bt_toggle(void)
{
    radio_ensure();
    if (!g_radio.bus || !g_radio.bt_known || !g_radio.bt_adapter_path[0]) {
        radio_bt_refresh();
        return;
    }
    int on = !g_radio.bt_on;
    g_radio.bt_on = on;      /* optimistic, like jtnetworks */
    g_radio.bt_pending++;
    g_dbus_connection_call(g_radio.bus, RADIO_BT_SERVICE,
        g_radio.bt_adapter_path, RADIO_PROPS_IFACE, "Set",
        g_variant_new("(ssv)", RADIO_BT_IFACE, "Powered",
                      g_variant_new_boolean(on)),
        NULL, G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_set_cb, (gpointer)(intptr_t)RADIO_BLUETOOTH);
    render_request();
}

static void
radio_airplane_toggle(void)
{
    radio_ensure();
    if (!g_radio.bus || !g_radio.airplane_known) {
        radio_airplane_refresh();
        return;
    }
    int on = !g_radio.airplane_on;
    g_radio.airplane_on = on;    /* optimistic; the Set reply reconciles */
    g_radio.airplane_pending++;
    g_dbus_connection_call(g_radio.bus, RADIO_NM_SERVICE, RADIO_NM_PATH,
        RADIO_PROPS_IFACE, "Set",
        g_variant_new("(ssv)", RADIO_NM_IFACE, "AirplaneMode",
                      g_variant_new_boolean(on)),
        NULL, G_DBUS_CALL_FLAGS_NONE, RADIO_TIMEOUT_MS,
        g_radio.cancel, radio_set_cb, (gpointer)(intptr_t)RADIO_AIRPLANE);
    render_request();
}

/* ---------------------------------------------------------------------------
 * Night light (blue filter) helpers
 * ------------------------------------------------------------------------- */

/* Defined with the wlr-gamma-control subsystem below; applies a colour
 * temperature (0 = identity/off) to every output. */
static void gamma_apply_all(int temp);

static int
blue_cur_temp(void)
{
    int pct = g_nl.pct;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return BLUE_TEMP_OFF - (pct * (BLUE_TEMP_OFF - BLUE_TEMP_MIN)) / 100;
}

static char *
blue_state_path(void)
{
    static char path[512];
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(path, sizeof(path), "%s/.cache/jtlab/night-light.txt", home);
    return path;
}

static void
blue_apply(void)
{
    /* A temperature of 0 means "off": every output gets an identity ramp so
     * the screen is exactly unfiltered. */
    gamma_apply_all(g_nl.on ? blue_cur_temp() : 0);
}

static void
blue_save(void)
{
    const char *sp = blue_state_path();
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s.tmp", sp);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d\n%d\n", g_nl.on, g_nl.pct);
    if (fclose(f) != 0) {
        unlink(tmp);
        return;
    }
    rename(tmp, sp);
}

static void
blue_load(void)
{
    FILE *f = fopen(blue_state_path(), "r");
    if (!f) return;
    if (fscanf(f, "%d %d", &g_nl.on, &g_nl.pct) != 2) {
        g_nl.on = 0;
        g_nl.pct = 0;
    }
    fclose(f);
    if (g_nl.pct < 0) g_nl.pct = 0;
    if (g_nl.pct > 100) g_nl.pct = 100;
    if (g_nl.on)
        blue_apply();
}

static void
blue_toggle(void)
{
    g_nl.on = !g_nl.on;
    blue_apply();
    blue_save();
}

/* Slider drag: records the new value and applies it live. The native gamma
 * upload is cheap and flicker-free, so the filter tracks the slider instead of
 * waiting for the button release the way the old wlsunset respawn had to. */
static void
blue_set_from_x(double px)
{
    double range = g_nl.sxmax - g_nl.sx;
    if (range <= 0) return;
    double f = (px - g_nl.sx) / range;
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    int np = (int)lround(f * 100.0);
    if (np == g_nl.pct) return;
    g_nl.pct = np;
    if (g_nl.on)
        blue_apply();
    g_bar.fly_ps.needs_render = 1;
}

static void
blue_scroll(int d)
{
    int np = g_nl.pct + d;
    if (np < 0) np = 0;
    if (np > 100) np = 100;
    if (np == g_nl.pct) return;
    g_nl.pct = np;
    if (g_nl.on)
        blue_apply();
    blue_save();
    g_bar.fly_ps.needs_render = 1;
}

static int
blue_slider_hit_test(double px, double py)
{
    if (!g_nl.visible) return 0;
    if (px < g_nl.sx || px > g_nl.sxmax) return 0;
    double reach = BLUE_SLIDER_H / 2.0 + 8;
    return py >= g_nl.sy - reach && py <= g_nl.sy + reach;
}

/* ---------------------------------------------------------------------------
 * Native night light: wlr-gamma-control
 *
 * The blue-light filter used to be delegated to an external wlsunset daemon
 * that was killed and respawned on every change. Instead jtlab now holds a
 * gamma control for each output and uploads a per-channel ramp built from the
 * requested colour temperature. Uploading a ramp is immediate and flicker
 * free, and because the ramp belongs to the output it filters every client on
 * the screen, not just this bar.
 * ------------------------------------------------------------------------- */

#define MAX_OUTPUTS 16

struct output_entry {
    uint32_t global_name;
    struct wl_output *output;
    struct zwlr_gamma_control_v1 *gamma;
    uint32_t gamma_size;
    int w, h, scale;
    struct wl_surface *bg_surface;
    struct zwlr_layer_surface_v1 *bg_layer;
    struct shm_pool bg_pool;
    cairo_surface_t *bg_cairo;
    cairo_t *bg_cr;
    int bg_configured;
    int bg_width, bg_height, bg_scale;
    struct wl_callback *bg_frame_cb;
    int bg_frame_pending;
    int bg_dirty;                /* a repaint was deferred until frame done */
};

/* Outputs are heap-allocated and stored by pointer so that a Wayland listener
 * (which holds a pointer to its struct) stays valid when the array is
 * compacted in output_remove(). */
static struct output_entry *g_outputs[MAX_OUTPUTS];
static int g_n_outputs = 0;

/* We only need the wl_output object as a handle for the gamma control, but a
 * listener keeps libwayland from complaining about undelivered events. */
static void
output_handle_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                       int32_t pw, int32_t ph, int32_t subpixel,
                       const char *make, const char *model, int32_t transform)
{
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel;
    (void)make; (void)model; (void)transform;
}

static void
output_handle_mode(void *data, struct wl_output *o, uint32_t flags,
                   int32_t w, int32_t h, int32_t refresh)
{
    (void)data; (void)o; (void)refresh;
    struct output_entry *out = data;
    if (out && (flags & WL_OUTPUT_MODE_CURRENT)) {
        out->w = w;
        out->h = h;
    }
}

static void
output_handle_done(void *data, struct wl_output *o) { (void)data; (void)o; }

static void
output_handle_scale(void *data, struct wl_output *o, int32_t factor)
{
    (void)data; (void)o;
    struct output_entry *out = data;
    if (out)
        out->scale = factor;
}

static void
output_handle_name(void *data, struct wl_output *o, const char *name)
{
    (void)data; (void)o; (void)name;
}

static void
output_handle_description(void *data, struct wl_output *o, const char *desc)
{
    (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_handle_geometry,
    .mode = output_handle_mode,
    .done = output_handle_done,
    .scale = output_handle_scale,
    .name = output_handle_name,
    .description = output_handle_description,
};

/* Tanner Helland's blackbody approximation: map a Kelvin temperature to
 * linear per-channel gains in [0,1]. The red channel stays at full across our
 * whole range, which is the usual night-light behaviour. */
static void
gamma_whitepoint(int temp, double *r, double *g, double *b)
{
    double t = temp / 100.0;
    double rr, gg, bb;
    if (t <= 66.0)
        rr = 255.0;
    else
        rr = 329.698727446 * pow(t - 60.0, -0.1332047592);
    if (t <= 66.0)
        gg = 99.4708025861 * log(t) - 161.1195681661;
    else
        gg = 288.1221695283 * pow(t - 60.0, -0.0755148492);
    if (t >= 66.0)
        bb = 255.0;
    else if (t <= 19.0)
        bb = 0.0;
    else
        bb = 138.5177312231 * log(t - 10.0) - 305.0447927307;
    *r = clampd(rr, 0.0, 255.0) / 255.0;
    *g = clampd(gg, 0.0, 255.0) / 255.0;
    *b = clampd(bb, 0.0, 255.0) / 255.0;
}

/* Fill a 3 x size ramp (red, then green, then blue) as consecutive uint16
 * tables -- the layout the protocol expects. temp <= 0 yields the identity
 * ramp used when the filter is off. */
static void
gamma_fill_ramp(uint16_t *ramp, uint32_t size, int temp)
{
    double r = 1.0, g = 1.0, b = 1.0;
    if (temp > 0)
        gamma_whitepoint(temp, &r, &g, &b);

    for (uint32_t i = 0; i < size; i++) {
        double v = size > 1 ? (double)i / (double)(size - 1) : 0.0;
        ramp[i]            = (uint16_t)lround(clampd(v * r, 0.0, 1.0) * 65535.0);
        ramp[size + i]     = (uint16_t)lround(clampd(v * g, 0.0, 1.0) * 65535.0);
        ramp[2 * size + i] = (uint16_t)lround(clampd(v * b, 0.0, 1.0) * 65535.0);
    }
}

/* Build the ramp in an anonymous fd, which set_gamma consumes; the caller
 * closes its copy afterwards. */
static int
gamma_make_fd(uint32_t size, int temp)
{
    size_t len = (size_t)size * 3 * sizeof(uint16_t);
    uint16_t *ramp = malloc(len);
    if (!ramp) return -1;
    gamma_fill_ramp(ramp, size, temp);

    int fd = memfd_create("jtlab-gamma", MFD_CLOEXEC);
    if (fd < 0) { free(ramp); return -1; }

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, (const char *)ramp + off, len - off);
        if (w <= 0) { close(fd); free(ramp); return -1; }
        off += (size_t)w;
    }
    free(ramp);
    return fd;
}

static void
gamma_apply_output(struct output_entry *o, int temp)
{
    if (!o->gamma || o->gamma_size == 0) return;
    int fd = gamma_make_fd(o->gamma_size, temp);
    if (fd < 0) return;
    zwlr_gamma_control_v1_set_gamma(o->gamma, fd);
    close(fd);
}

static void
gamma_apply_all(int temp)
{
    for (int i = 0; i < g_n_outputs; i++)
        gamma_apply_output(g_outputs[i], temp);
}

static void
output_gamma_size(void *data, struct zwlr_gamma_control_v1 *gc, uint32_t size)
{
    (void)gc;
    struct output_entry *o = data;
    o->gamma_size = size;
    /* The event lands right after the control object is created; (re)apply the
     * current filter now that a ramp size is known. */
    if (g_nl.on)
        gamma_apply_output(o, blue_cur_temp());
}

static void
output_gamma_failed(void *data, struct zwlr_gamma_control_v1 *gc)
{
    struct output_entry *o = data;
    /* This object is no longer valid -- unsupported output, another client
     * took exclusive control, etc. Drop it; the compositor restores the
     * original gamma when it goes away. */
    zwlr_gamma_control_v1_destroy(gc);
    o->gamma = NULL;
    o->gamma_size = 0;
}

static const struct zwlr_gamma_control_v1_listener gamma_listener = {
    .gamma_size = output_gamma_size,
    .failed = output_gamma_failed,
};

static void
output_gamma_create(struct output_entry *o)
{
    if (!g_wl.gamma_mgr || o->gamma) return;
    o->gamma = zwlr_gamma_control_manager_v1_get_gamma_control(g_wl.gamma_mgr,
                                                              o->output);
    if (o->gamma)
        zwlr_gamma_control_v1_add_listener(o->gamma, &gamma_listener, o);
}

static void
output_gamma_create_all(void)
{
    for (int i = 0; i < g_n_outputs; i++)
        output_gamma_create(g_outputs[i]);
}

/* The wallpaper background layer surface lives with the wallpaper code (it
 * needs g_wlp), but outputs are bound and unbound here -- these are the
 * hand-off points. */
static void output_bg_surface_create(struct output_entry *o);
static void output_bg_surface_create_all(void);
static void output_bg_surface_destroy(struct output_entry *o);
static void shot_output_removed(struct output_entry *o);

static void
output_add(struct wl_registry *reg, uint32_t name, uint32_t version)
{
    if (g_n_outputs >= MAX_OUTPUTS) return;
    struct output_entry *o = calloc(1, sizeof(*o));
    if (!o) return;
    /* shm_pool_cleanup() treats fd >= 0 as a live descriptor, and 0 is a
     * perfectly good one -- seed the sentinel before anything can run. */
    o->bg_pool.fd = -1;
    o->global_name = name;
    uint32_t v = version < 4 ? version : 4;
    o->output = wl_registry_bind(reg, name, &wl_output_interface, v);
    if (!o->output) { free(o); return; }
    g_outputs[g_n_outputs++] = o;
    wl_output_add_listener(o->output, &output_listener, o);
    output_gamma_create(o);
    output_bg_surface_create(o);
}

static void
output_remove(uint32_t name)
{
    for (int i = 0; i < g_n_outputs; i++) {
        if (g_outputs[i]->global_name != name) continue;
        shot_output_removed(g_outputs[i]);
        output_bg_surface_destroy(g_outputs[i]);
        if (g_outputs[i]->gamma)
            zwlr_gamma_control_v1_destroy(g_outputs[i]->gamma);
        if (g_outputs[i]->output)
            wl_output_destroy(g_outputs[i]->output);
        free(g_outputs[i]);
        /* Move the pointers, not the structs: every live listener holds a
         * pointer to its entry, so the entries themselves must not move. */
        memmove(&g_outputs[i], &g_outputs[i + 1],
                (size_t)(g_n_outputs - i - 1) * sizeof(g_outputs[0]));
        g_n_outputs--;
        return;
    }
}

static void
gamma_cleanup(void)
{
    for (int i = 0; i < g_n_outputs; i++) {
        output_bg_surface_destroy(g_outputs[i]);
        if (g_outputs[i]->gamma)
            zwlr_gamma_control_v1_destroy(g_outputs[i]->gamma);
        if (g_outputs[i]->output)
            wl_output_destroy(g_outputs[i]->output);
        free(g_outputs[i]);
    }
    g_n_outputs = 0;
    if (g_wl.gamma_mgr) {
        zwlr_gamma_control_manager_v1_destroy(g_wl.gamma_mgr);
        g_wl.gamma_mgr = NULL;
    }
}

/* ---------------------------------------------------------------------------
 * Calendar popup
 * ------------------------------------------------------------------------- */

struct cal_popup {
    int open;
    double x, y;
    double w, h;
    int view_year;
    int view_mon;
    int hover_prev;
    int hover_next;
};

static struct cal_popup g_calpop = { 0 };

static PangoFontDescription *
cal_day_font(void)
{
    static PangoFontDescription *fd;
    static unsigned gen;
    return cached_font(&fd, &gen, SYS_FONT_SIZE);
}

static PangoFontDescription *
cal_small_font(void)
{
    static PangoFontDescription *fd;
    static unsigned gen;
    return cached_font(&fd, &gen, SYS_FONT_SMALL);
}

static int
cal_days_in_month(int year, int mon)
{
    struct tm tm = { .tm_year = year - 1900, .tm_mon = mon + 1, .tm_mday = 0 };
    mktime(&tm);
    return tm.tm_mday;
}

static int
cal_first_weekday(int year, int mon)
{
    struct tm tm = { .tm_year = year - 1900, .tm_mon = mon, .tm_mday = 1 };
    mktime(&tm);
    return tm.tm_wday;
}

static int
calpop_height(void)
{
    return MENU_PADDING * 2 +
           CAL_HEADER_H + CAL_DOW_H + 6 * CAL_CELL_H;
}

static void
calpop_open(void)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);

    g_calpop.open = 1;
    g_calpop.hover_prev = 0;
    g_calpop.hover_next = 0;
    g_calpop.view_year = tm.tm_year + 1900;
    g_calpop.view_mon = tm.tm_mon;

    double pw = popup_panel_width();
    double ph = calpop_height();
    double bell_left = show_desktop_x() - TRAY_GAP - NOTIF_ICON_SIZE;
    double clock_cx = bell_left - TRAY_GAP - time_text_width() / 2.0;
    g_calpop.x = popup_place_x(clock_cx, pw, 0);
    g_calpop.w = pw;
    g_calpop.h = ph;
    g_calpop.y = popup_bottom_y(g_calpop.h);
    popup_size_changed();
}

static void
calpop_close(void)
{
    if (!g_calpop.open) return;
    g_calpop.open = 0;
    g_calpop.hover_prev = 0;
    g_calpop.hover_next = 0;
    popup_size_changed();
}

static void
calpop_step(int dir)
{
    g_calpop.view_mon += dir;
    if (g_calpop.view_mon < 0) {
        g_calpop.view_mon = 11;
        g_calpop.view_year--;
    } else if (g_calpop.view_mon > 11) {
        g_calpop.view_mon = 0;
        g_calpop.view_year++;
    }
    render_request();
}

/* ---------------------------------------------------------------------------
 * On-screen keyboard
 *
 * The keyboard reuses the flyout strip but deliberately does not take an
 * xdg_popup grab. A grab would move keyboard focus to the popup, so the
 * virtual-keyboard events would be delivered back to JTLab instead of the
 * application being typed into. Without a grab the application keeps focus,
 * the keyboard stays open until the bar toggle (or another popup) closes it,
 * and clicks on the desktop go straight to whatever is underneath.
 * ------------------------------------------------------------------------- */
struct osk_state {
    int open;
    int suspended;      /* hidden for the wallpaper picker; reopen on close */
    int hover_key;
    int press_key;      /* key held down, -1 when idle */
    int repeat_key;     /* key auto-repeating while held, -1 when idle */
    uint32_t repeat_code;
    int rep_shift, rep_ctrl, rep_alt, rep_super;
    int64_t repeat_start_ms;
    GSource *repeat_src; /* repeat timer, owned by the GLib context */
    int shift;
    int bigtext;
    int ctrl;
    int alt;
    int super;
    double x, y;
    double x_target;    /* where the panel is sliding to, for the menu shift */
    double x_from;      /* panel position when the current slide began */
    gint64 x_start_us;  /* monotonic start of the current slide */
    AnimSrc *x_src;     /* menu-shift animation, frame-clocked */
    double w, h;
};

static struct osk_state g_osk = { .hover_key = -1, .press_key = -1,
                                  .repeat_key = -1 };

static void
popup_reposition_bottom_anchored(void)
{
    if (g_tm.open)
        g_tm.y = popup_bottom_y(g_tm.height);
    if (g_volpop.open)
        g_volpop.y = popup_bottom_y(g_volpop.h);
    if (g_cpop.open)
        g_cpop.y = popup_bottom_y(g_cpop.h);
    if (g_wspop.open)
        g_wspop.y = popup_bottom_y(wspop_height());
    if (g_calpop.open)
        g_calpop.y = popup_bottom_y(calpop_height());
    /* g_gpopup positions itself dynamically (uses bar_y_offset() at draw/hit
     * time) and g_wlp has its own wlp_reposition(). g_npop is intentionally
     * top-anchored (full-height panel). */
}

static int
cal_arrow_hit(double px, double py, int side)
{
    if (!g_calpop.open) return 0;
    double ax = side < 0
        ? g_calpop.x + MENU_PADDING
        : g_calpop.x + g_calpop.w - MENU_PADDING - CAL_ARROW_W;
    return in_rect(px, py, ax, g_calpop.y + MENU_PADDING,
                   CAL_ARROW_W, CAL_HEADER_H);
}

static int
calprev_hit_test(double px, double py)
{
    return cal_arrow_hit(px, py, -1);
}

static int
calnext_hit_test(double px, double py)
{
    return cal_arrow_hit(px, py, 1);
}

/* ---------------------------------------------------------------------------
 * Notifications
 * ------------------------------------------------------------------------- */

struct notif_entry {
    uint32_t id;
    int64_t ts_ms;
    char app_name[64];
    char app_id[128];
    /* Default action key from the sender's actions list ("" when none).
     * Delivered back as ActionInvoked when the row is clicked. */
    char action[64];
    char summary[256];
    char body[512];
    int unread;
    /* Shaped row text, built lazily on first draw and reused every frame
     * (scrolling repaints at show rate; re-shaping markup per row per frame
     * was a large slice of that cost). Rebuilt when the font generation or
     * the available text width changes; dropped on remove/replace/clear. */
    PangoLayout *title_layout;
    PangoLayout *body_layout;
    PangoLayout *time_layout;
    int title_h;            /* collapsed (one-line) title height */
    int title_h_full;       /* title height wrapped in full */
    int body_h;             /* collapsed body height */
    int body_h_full;        /* body height wrapped in full */
    int expanded;           /* this card is expanded to its full text */
    int expandable;         /* full text exceeds the collapsed form */
    int applied_expanded;   /* expanded form currently set on the layouts */
    int time_w, time_h;
    unsigned layout_gen;
    int layout_text_w;
};

static struct notif_entry g_notifs[NOTIF_MAX];
static int g_n_notifs;
static uint32_t g_next_notif_id;

struct notif_popup {
    int open;
    int closing;            /* sliding out; state is kept until the slide ends */
    double x, y;
    double w, h;
    double list_y, list_h;
    double rows_x, rows_w;
    double text_x, text_w;
    double time_right;
    double time_left;
    double trash_cx;
    double clear_x, clear_y, clear_w, clear_h;
    double max_scroll, scroll;
    double target_scroll;
    AnimSrc *anim_src;
    int hover_row;
    int hover_trash;
    int hover_expand;
    int hover_clear;
    int hover_ctrl;
    int hover_action;
    int hover_night;
    int hover_night_toggle;
    int hover_gaming;
    int hover_radio;            /* RADIO_* index, -1 = none */
};

static struct notif_popup g_npop = { 0 };
static PangoFontDescription *g_notif_fd;

/* Card heights. A card is sized to the text it shows: the title, plus the
 * body wrapped to the text column when there is one, with an arrow row
 * under the text when the full message does not fit the collapsed form.
 * Heights are measured when the layouts are built (notif_entry_layouts_ensure);
 * until then -- or if shaping is unavailable -- the fixed NOTIF_ROW_H pitch
 * is used, so scroll/hit-test math always has a height to work with. */

static int
notif_entry_ready(const struct notif_entry *e)
{
    return e->title_layout && e->layout_gen == g_font_gen &&
           e->layout_text_w == (int)g_npop.text_w;
}

static int
notif_entry_row_h(const struct notif_entry *e)
{
    if (!notif_entry_ready(e)) return NOTIF_ROW_H;
    int content_h = e->expanded ? e->title_h_full : e->title_h;
    if (e->body_layout)
        content_h += NOTIF_LINE_SPACING +
                     (e->expanded ? e->body_h_full : e->body_h);
    if (e->expandable)
        content_h += NOTIF_LINE_SPACING + NOTIF_EXPAND_H;
    return NOTIF_BOX_GAP + 2 * NOTIF_TEXT_PAD_Y + content_h;
}

/* Display rows run newest first: row 0 is the last entry stored. */
static int
notif_display_row_h(int row)
{
    return notif_entry_row_h(&g_notifs[g_n_notifs - 1 - row]);
}

static double
notif_row_offset(int row)
{
    double off = 0;
    for (int r = 0; r < row && r < g_n_notifs; r++)
        off += notif_display_row_h(r);
    return off;
}

static double
notif_list_total_h(void)
{
    return notif_row_offset(g_n_notifs);
}

/* The sheet stays `open` while it slides out so the draw path keeps painting
 * live content, but it must not take input during that travel. */

/* ---------------------------------------------------------------------------
 * Wallpaper browser popup
 * ------------------------------------------------------------------------- */

#define WLP_MAX 512

struct wall_entry {
    char path[512];
    char name[64];
    /* Source identity captured at scan time: a cached thumbnail is
     * only reused for a file whose mtime and size still match. */
    long long mtime_sec;
    long long mtime_nsec;
    long long size;
    cairo_surface_t *thumb;
    /* Shaped filename label, rebuilt only when the font generation
     * changes (the draw used to re-shape it every frame and every entry). */
    PangoLayout *name_layout;
    unsigned layout_gen;
};

struct wall_entry_staging {
    /* Written by the loader thread, consumed by the render thread. Atomic so
     * publication has a happens-before relationship with consumption. */
    _Atomic(GdkPixbuf *) pb;
};

struct wall_popup {
    int open;
    int closing;            /* fading out; still drawn until the transition ends */
    double x, y, w, h;
    double scroll;
    double max_scroll;
    double anim_px;
    double target_px;
    AnimSrc *anim_src;
    int hover_idx;
    int enabled;
    int hover_power;
    char cur_wallpaper[512];
    /* Transient decoded wallpaper, held only while deriving the accent after
     * painting. The per-output shm buffers keep the painted result; rare
     * reconfigures reload the image from disk. */
    cairo_surface_t *wall_image;
    char wall_image_path[512];
    long wall_image_mtime;
    struct wall_entry entries[WLP_MAX];
    struct wall_entry_staging staging[WLP_MAX];
    int n_entries;
    _Atomic int loaded_count;
    GThread *loader;
    _Atomic int loader_done;
};

static struct wall_popup g_wlp = { 0 };

static void rounded_rect(cairo_t *cr, double x, double y, double w,
                         double h, double r);
static void draw_hover_row(cairo_t *cr, double x, double y, double w, double h,
                           double r, double a);
static void draw_toggle(cairo_t *cr, double x, double y, double w, double h,
                        int on, unsigned on_hex, int hover);
static void draw_slider(cairo_t *cr, double x, double y, double w, double h,
                        double pct, unsigned accent, double fill_a);
static void draw_hover_circle(cairo_t *cr, double cx, double cy,
                              double icon_sz, double pad);
static PangoFontDescription *notif_font(void);
static void notif_entry_layouts_drop(struct notif_entry *e);
static void notif_entry_layouts_warm(struct notif_entry *e);
static void notif_layouts_drop_all(void);

static int
notif_height(void)
{
    return (int)g_npop.h;
}

static int
notif_unread_count(void)
{
    int n = 0;
    for (int i = 0; i < g_n_notifs; i++)
        if (g_notifs[i].unread) n++;
    return n;
}

static void
notif_store_save(void)
{
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(uxssssb)"));
    for (int i = 0; i < g_n_notifs; i++) {
        struct notif_entry *e = &g_notifs[i];
        g_variant_builder_add(&b, "(uxssssb)", e->id, e->ts_ms,
            e->app_name, e->app_id, e->summary, e->body, e->unread != 0);
    }
    GVariant *v = g_variant_builder_end(&b);
    char *text = g_variant_print(v, FALSE);
    char *path = g_build_filename(g_get_user_state_dir(),
                                  "jtlab-notifications.txt", NULL);
    GError *err = NULL;
    if (!g_file_set_contents(path, text, -1, &err))
        g_clear_error(&err);
    g_free(path);
    g_free(text);
    g_variant_unref(v);
}

static void
notif_store_load(void)
{
    char *path = g_build_filename(g_get_user_state_dir(),
                                  "jtlab-notifications.txt", NULL);
    char *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        GError *err = NULL;
        GVariant *v = g_variant_parse(G_VARIANT_TYPE("a(uxssssb)"), text,
                                      NULL, NULL, &err);
        if (v) {
            GVariantIter iter;
            g_variant_iter_init(&iter, v);
            uint32_t id;
            int64_t ts;
            const char *an, *ai, *sum, *bod;
            gboolean un;
            while (g_variant_iter_next(&iter, "(uxssssb)", &id, &ts,
                                       &an, &ai, &sum, &bod, &un) &&
                   g_n_notifs < NOTIF_MAX) {
                struct notif_entry *e = &g_notifs[g_n_notifs++];
                e->id = id;
                e->ts_ms = ts;
                g_strlcpy(e->app_name, an, sizeof(e->app_name));
                g_strlcpy(e->app_id, ai, sizeof(e->app_id));
                g_strlcpy(e->summary, sum, sizeof(e->summary));
                g_strlcpy(e->body, bod, sizeof(e->body));
                e->unread = un ? 1 : 0;
                if (id >= g_next_notif_id) g_next_notif_id = id + 1;
            }
            g_variant_unref(v);
        }
        g_clear_error(&err);
        g_free(text);
    }
    g_free(path);
}

static PangoFontDescription *
clock_font(void)
{
    static PangoFontDescription *fd;
    static unsigned gen;
    return cached_font(&fd, &gen, FONT_SIZE);
}

static double
notif_time_text_w(void)
{
    static struct text_width_cache cache;
    /* Fixed-format sample: the header time slot is sized for the widest
     * "00:00 AM" shape, independent of the current time. */
    return text_width_cached(&cache, "00:00 AM");
}

static double
notif_clear_text_w(void)
{
    static struct text_width_cache cache;
    return text_width_cached(&cache, "Clear all");
}

static double
notif_nowplay_card_h(void)
{
    /* Matches the content (thumb + controls) plus card padding. */
    return 8 + 56.0 + 4 + SYS_CTRL_BTN + 8;
}

#define NOTIF_ACTIONS_COUNT 3
#define NOTIF_ACTION_H 48.0
#define NOTIF_NL_GAP 8.0
#define NOTIF_RADIO_H 48.0
#define NOTIF_GAMING_H 56.0

static double
notif_actions_card_h(void)
{
    /* Night light, gaming mode, action buttons, radio row. */
    return NOTIF_BOX_PAD + BLUE_BOX_H + NOTIF_NL_GAP +
           NOTIF_GAMING_H + NOTIF_NL_GAP +
           NOTIF_ACTION_H + NOTIF_NL_GAP + NOTIF_RADIO_H + NOTIF_BOX_PAD;
}

/* Top of the quick-actions card, pinned below the Now Playing card. One
 * derivation for drawing and hit-testing so the two cannot drift. */
static double
notif_actions_card_y(void)
{
    return g_npop.y + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP +
           notif_nowplay_card_h() + NOTIF_BOX_GAP;
}

/* Top of the radio row at the bottom of the quick-actions card. */
static double
notif_radio_row_y(void)
{
    return notif_actions_card_y() + NOTIF_BOX_PAD + BLUE_BOX_H +
           NOTIF_NL_GAP + NOTIF_GAMING_H + NOTIF_NL_GAP +
           NOTIF_ACTION_H + NOTIF_NL_GAP;
}

/* Height of everything pinned below the notification list: the Now Playing
 * card and the quick-actions card, plus the gaps around them. */
static double
notif_bottom_cards_h(void)
{
    return NOTIF_BOX_GAP + notif_nowplay_card_h() + NOTIF_BOX_GAP +
           notif_actions_card_h();
}

/* Logical height of the output the bar sits on. The notification panel runs
 * from the bar all the way up to the top of this, so it needs the screen size
 * in the same surface-local units the flyout strip uses. */
static double
bar_screen_height(void)
{
    int best = -1;
    double best_d = 0;
    for (int i = 0; i < g_n_outputs; i++) {
        struct output_entry *o = g_outputs[i];
        if (!o || o->w <= 0 || o->h <= 0) continue;
        int sc = o->scale > 0 ? o->scale : 1;
        double logw = (double)o->w / (double)sc;
        double d = fabs(logw - (double)g_bar.width);
        if (best < 0 || d < best_d) {
            best = i;
            best_d = d;
        }
    }
    if (best >= 0) {
        struct output_entry *o = g_outputs[best];
        int sc = o->scale > 0 ? o->scale : 1;
        return (double)o->h / (double)sc;
    }
    /* No output information yet (or the compositor never sent a mode): fall
     * back to a common panel height so the panel stays usable. */
    return 1080.0;
}

static void
notifpop_recalc_layout(void)
{
    double pw = NOTIF_POPUP_WIDTH;
    double px = popup_place_x(bell_center_x(), pw, 0);
    g_npop.x = px;
    g_npop.y = 0;
    g_npop.w = pw;

    /* The notification list fills the middle. The Now Playing card and the
     * quick-actions card (Speedtest / Wallpaper / Screenshot) are pinned to the
     * bottom, in that order. */
    double bottom_h = notif_bottom_cards_h();

    g_npop.list_y = NOTIF_HEADER_H + 1 + 4;

    /* Stretch from the bar up to the top of the screen. */
    double full_h = bar_screen_height() - BAR_HEIGHT;
    double list_h = full_h - g_npop.list_y - bottom_h;
    if (list_h < NOTIF_ROW_H) list_h = NOTIF_ROW_H;
    g_npop.list_h = list_h;
    g_npop.h = g_npop.list_y + g_npop.list_h + bottom_h;

    /* Row geometry first: card heights key on text_w, so it must be set
     * before the scroll range is derived from the total list height. */
    g_npop.rows_x = px + MENU_PADDING;
    g_npop.rows_w = (px + pw - MENU_PADDING) - g_npop.rows_x;
    g_npop.text_x = g_npop.rows_x + NOTIF_BOX_PAD;
    g_npop.trash_cx = g_npop.rows_x + g_npop.rows_w - NOTIF_TRASH_ICON / 2.0 - 6;
    g_npop.time_right = g_npop.trash_cx - NOTIF_TRASH_ICON / 2.0 - 8;
    g_npop.time_left = g_npop.time_right - notif_time_text_w();
    g_npop.text_w = (g_npop.time_left - 8) - g_npop.text_x;

    g_npop.max_scroll = fmax(0.0, notif_list_total_h() - g_npop.list_h);
    if (g_npop.scroll > g_npop.max_scroll) g_npop.scroll = g_npop.max_scroll;
    if (g_npop.scroll < 0) g_npop.scroll = 0;
    if (g_npop.target_scroll > g_npop.max_scroll)
        g_npop.target_scroll = g_npop.max_scroll;
    if (g_npop.target_scroll < 0) g_npop.target_scroll = 0;

    g_npop.clear_w = notif_clear_text_w() + 2 * NOTIF_CLEAR_PAD_X;
    g_npop.clear_h = NOTIF_CLEAR_H;
    g_npop.clear_x = px + pw - MENU_PADDING - g_npop.clear_w;
    g_npop.clear_y = (NOTIF_HEADER_H - g_npop.clear_h) / 2.0;

    /* Night light control sits at the top of the quick-actions card, above the
     * Speedtest / Wallpaper / Screenshot buttons. The card is pinned below the
     * Now Playing card, so its top is derived from the list height. */
    double card_y = g_npop.y + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP +
                    notif_nowplay_card_h() + NOTIF_BOX_GAP;
    g_nl.box_x = g_npop.rows_x + NOTIF_BOX_PAD;
    g_nl.box_y = card_y + NOTIF_BOX_PAD;
    g_nl.box_w = g_npop.rows_w - 2 * NOTIF_BOX_PAD;
    g_nl.box_h = BLUE_BOX_H;

    double box_right = g_nl.box_x + g_nl.box_w;
    g_nl.toggle_x = box_right - BLUE_TOGGLE_RPAD - BLUE_TOGGLE_W;
    g_nl.toggle_y = g_nl.box_y + (BLUE_HEADER_H - BLUE_TOGGLE_H) / 2.0;
    g_nl.sy = g_nl.box_y + BLUE_HEADER_H + BLUE_SLIDER_TOP +
              BLUE_SLIDER_H / 2.0;
    g_nl.sx = g_nl.box_x + 8.0;
    g_nl.sxmax = box_right - 8.0 - 46.0;
    if (g_nl.sxmax < g_nl.sx) g_nl.sxmax = g_nl.sx;
    g_nl.visible = 1;

    g_gaming.box_x = g_npop.rows_x + NOTIF_BOX_PAD;
    g_gaming.box_y = g_nl.box_y + g_nl.box_h + NOTIF_NL_GAP;
    g_gaming.box_w = g_npop.rows_w - 2 * NOTIF_BOX_PAD;
    g_gaming.box_h = NOTIF_GAMING_H;
    double gbox_right = g_gaming.box_x + g_gaming.box_w;
    g_gaming.toggle_x = gbox_right - BLUE_TOGGLE_RPAD - BLUE_TOGGLE_W;
    g_gaming.toggle_y = g_gaming.box_y + (BLUE_HEADER_H - BLUE_TOGGLE_H) / 2.0;
    g_gaming.visible = 1;
}

static void mpris_refresh(void);
static void wlp_reposition(void);

/* The notification panel reads as a tall side sheet, so it slides in from the
 * right edge of the screen instead of using the shared vertical ease that the
 * short flyouts use. This transition owns only the panel's horizontal offset;
 * the strip itself is drawn at rest while the panel travels. */
static struct transition g_npop_trans;
static int g_npop_slide_pending;

/* Set while flyout_draw() paints a resting frame to be captured as an
 * open-ease snapshot: the sheet/picker slides then skip their own translate
 * (and the picker its group), so the capture shows the panel at rest. */
static int g_snap_capture;
static int g_fly_close_horizontal;
static int g_fly_skip_close;

/* The wallpaper picker can sit on top of the full-height notification sheet,
 * where the strip is already at its final size and would not animate. Give the
 * picker its own vertical ease so it still rises from behind the bar and fades
 * back out when dismissed. */
static struct transition g_wlp_trans;

/* Is any popup ease-out still running? (strip close snapshot, launcher
 * menu close, or the notification sheet / wallpaper picker slide-out.) */
static int
popup_ease_out_active(void)
{
    return g_fly_trans.closing || g_menu_trans.closing ||
           (g_npop_trans.active && g_npop_trans.closing) ||
           (g_wlp_trans.active && g_wlp_trans.closing);
}

/* Is a flyout panel (other than the sheet/picker pair, which may legitimately
 * coexist) open? Used to tell a queued incoming flyout from a staying panel. */
static int
popup_flyout_open(void)
{
    return g_gpopup.open || g_cpop.open || g_volpop.open || g_tm.open ||
           g_wspop.open || g_calpop.open;
}

/* Release the queued open, if any, once no ease-out is running. Called from
 * every close-done path; the queued surface's own update/configure then
 * starts its ease-in. */
static void
popup_release_queued(void)
{
    if (popup_ease_out_active())
        return;
    if (flyout_other_height() > 0) {
        /* flyout_update_size() consumes the queue (and supersedes a
         * queued menu open) on its release path. */
        flyout_update_size(&g_bar);
    } else if (g_popup_queued == POPUP_QUEUED_MENU) {
        g_popup_queued = POPUP_QUEUED_NONE;
        menu_open(&g_bar);
    } else {
        g_popup_queued = POPUP_QUEUED_NONE;
    }
}

static void
notif_slide_start(void)
{
    if (!g_npop.open) return;
    /* Start with the panel's left edge at the right edge of the output so the
     * whole sheet enters from off-screen rather than growing at its final
     * position. */
    double dist = g_bar.width - g_npop.x;
    if (dist < 1.0) dist = g_npop.w;
    /* The sheet owns its motion: make sure no leftover strip ease wraps the
     * draw in a group (that was the source of the stutter). */
    transition_cancel(&g_fly_trans);
    transition_begin_open(&g_npop_trans, dist, &g_bar.fly_ps.needs_render);
    g_npop_trans.horizontal = 1;
    g_bar.fly_ps.needs_render = 1;
}

static void
notif_slide_kick(void)
{
    if (!g_npop.open) return;
    /* If the strip is waiting for a configure (it had to resize or was just
     * created), the slide starts from that handler once the surface is ready.
     * Starting earlier would spend part of the ease before the first frame is
     * mapped, which can make the sheet appear already in place. */
    if (g_fly_trans.pending_open) return;
    /* A predecessor is easing out; leave the slide pending for the
     * configure/release path once it finishes. */
    if (popup_ease_out_active()) return;
    if (g_bar.fly_ps.popup && !g_bar.fly_ps.surf_configured) return;
    g_npop_slide_pending = 0;
    notif_slide_start();
}

static void
notifpop_open(void)
{
    transition_cancel(&g_npop_trans);
    g_npop.closing = 0;
    g_npop.open = 1;
    for (int i = 0; i < g_n_notifs; i++)
        g_notifs[i].unread = 0;
    notif_store_save();
    mpris_refresh();
    /* Re-read the radios so the toggle row reflects anything changed
     * while the panel was closed (signals normally keep it current). */
    radio_refresh_all();
    notifpop_recalc_layout();
    wlp_reposition();
    g_npop_slide_pending = 1;
    popup_size_changed();
    notif_slide_kick();
}

static struct scroll_anim notif_anim;

static void wlp_finish_close(void);

/* Every hover target of the notification sheet in one place: the three paths
 * that leave it (state clear, animated close, pointer leaving the surface)
 * reset exactly the same set. */
static void
npop_clear_hover(void)
{
    g_npop.hover_row = -1;
    g_npop.hover_trash = 0;
    g_npop.hover_expand = 0;
    g_npop.hover_clear = 0;
    g_npop.hover_ctrl = -1;
    g_npop.hover_action = -1;
    g_npop.hover_night = 0;
    g_npop.hover_night_toggle = 0;
    g_npop.hover_gaming = 0;
    g_npop.hover_radio = -1;
}

/* Shared teardown for the notification sheet: drop any running scroll/slide,
 * reset the hover targets and let the wallpaper picker re-anchor. */
static void
notifpop_clear_state(void)
{
    scroll_anim_cancel(&notif_anim);
    g_npop.scroll = g_npop.target_scroll;
    g_npop_slide_pending = 0;
    transition_cancel(&g_npop_trans);
    g_npop.open = 0;
    g_npop.closing = 0;
    g_nl.visible = 0;
    g_nl.dragging = 0;
    npop_clear_hover();
    wlp_reposition();
}

/* Close the sheet immediately, tearing down the popup surface with it. The
 * action buttons use this before handing control to another app so the popup
 * grab is gone by the time that app is activated; otherwise the compositor
 * restores focus to whatever was topmost when the grab finally ends. */
static void
notifpop_close_now(void)
{
    if (!g_npop.open) return;
    notifpop_clear_state();
    /* The picker may be up on top of the sheet; drop it along with the strip
     * so its state cannot outlive the surface we are about to destroy. */
    g_fly_skip_close = 1;
    if (g_wlp.open) {
        wlp_finish_close();
    } else {
        popup_size_changed();
    }
    g_fly_skip_close = 0;
}

static void
notifpop_close_done(void)
{
    if (!g_npop.open) return;
    notifpop_clear_state();
    if (g_bar.fly_ps.dismissed)
        return;
    /* The sheet already slid off-screen; drop the strip without a second
     * flyout fade/slide animation. */
    g_fly_skip_close = 1;
    popup_size_changed();
    g_fly_skip_close = 0;
    popup_release_queued();
}

static void
notifpop_close(void)
{
    if (!g_npop.open || g_npop.closing) return;
    /* The compositor already unmapped the strip, or there is no live surface
     * to animate; tear down immediately. */
    if (g_bar.fly_ps.dismissed || !g_bar.fly_ps.popup || !g_bar.fly_ps.surf_configured) {
        notifpop_clear_state();
        return;
    }

    scroll_anim_cancel(&notif_anim);
    g_npop.scroll = g_npop.target_scroll;
    g_npop_slide_pending = 0;
    g_nl.visible = 0;
    g_nl.dragging = 0;
    npop_clear_hover();
    wlp_reposition();

    double dist = g_bar.width - g_npop.x;
    if (dist < 1.0) dist = g_npop.w;

    /* Slide the sheet back out to the right using the same horizontal
     * transition as opening, without fading the content. */
    g_npop.closing = 1;
    transition_begin_hide(&g_npop_trans, dist, &g_bar.fly_ps.needs_render,
                          notifpop_close_done);
    g_npop_trans.horizontal = 1;
    g_bar.fly_ps.needs_render = 1;
}

static int
notifpop_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    return in_rect(px, py, g_npop.x, g_npop.y, g_npop.w, g_npop.h);
}

static int
notifpop_row_hit_test(double px, double py)
{
    if (!g_npop.open) return -1;
    if (px < g_npop.rows_x || px >= g_npop.rows_x + g_npop.rows_w) return -1;
    if (py < g_npop.list_y || py >= g_npop.list_y + g_npop.list_h) return -1;
    /* Rows have per-card heights; walk the offsets (list is capped at
     * NOTIF_MAX, so this stays cheap enough for pointer motion). */
    double y = py - g_npop.list_y + round(g_npop.scroll);
    if (y < 0) return -1;
    double acc = 0;
    for (int row = 0; row < g_n_notifs; row++) {
        acc += notif_display_row_h(row);
        if (y < acc) return row;
    }
    return -1;
}

/* Top-left of a card's expand-arrow hit box: under the text it expands,
 * at the text column's left edge. ry is the card row's top. */
static void
notif_expand_box(int row, double ry, double *x, double *y)
{
    struct notif_entry *e = &g_notifs[g_n_notifs - 1 - row];
    double by = ry + NOTIF_BOX_GAP / 2.0 + NOTIF_TEXT_PAD_Y +
                (double)(e->expanded ? e->title_h_full : e->title_h);
    if (e->body_layout)
        by += NOTIF_LINE_SPACING +
              (double)(e->expanded ? e->body_h_full : e->body_h);
    by += NOTIF_LINE_SPACING;
    *x = g_npop.text_x;
    *y = by;
}

static int
notifpop_trash_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    int row = notifpop_row_hit_test(px, py);
    if (row < 0) return 0;
    double tcy = g_npop.list_y + notif_row_offset(row) - round(g_npop.scroll) +
                 notif_display_row_h(row) / 2.0;
    return in_rect(px, py, g_npop.trash_cx - NOTIF_TRASH_ICON / 2.0 - 5,
                   tcy - NOTIF_TRASH_ICON / 2.0 - 5,
                   NOTIF_TRASH_ICON + 10, NOTIF_TRASH_ICON + 10);
}

static int
notifpop_expand_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    int row = notifpop_row_hit_test(px, py);
    if (row < 0) return 0;
    struct notif_entry *e = &g_notifs[g_n_notifs - 1 - row];
    if (!e->expandable) return 0;
    double ry = g_npop.list_y + notif_row_offset(row) - round(g_npop.scroll);
    double bx, by;
    notif_expand_box(row, ry, &bx, &by);
    return in_rect(px, py, bx, by, NOTIF_EXPAND_W, NOTIF_EXPAND_H);
}

static int
notifpop_clear_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    return in_rect(px, py, g_npop.clear_x, g_npop.clear_y,
                   g_npop.clear_w, g_npop.clear_h);
}

static void wlp_open(void);
static void wlp_close(void);
static void shot_begin(void);
static void osk_close(void);
static void osk_resume(void);
static int focus_app_window(const char *app_id);
static void launch_or_focus_app(const char *app_id, const char *cmd, int64_t *launched_at_ms);

static int
notifpop_night_toggle_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    return in_rect(px, py, g_nl.toggle_x, g_nl.toggle_y,
                   BLUE_TOGGLE_W, BLUE_TOGGLE_H);
}

static int
notifpop_night_area_hit_test(double px, double py)
{
    if (!g_npop.open) return 0;
    return in_rect(px, py, g_nl.box_x, g_nl.box_y, g_nl.box_w, g_nl.box_h);
}

static int
notifpop_gaming_hit_test(double px, double py)
{
    if (!g_npop.open || !g_gaming.visible) return 0;
    return in_rect(px, py, g_gaming.box_x, g_gaming.box_y,
                   g_gaming.box_w, g_gaming.box_h);
}

static int
notifpop_action_hit_test(double px, double py)
{
    if (!g_npop.open) return -1;
    double card_x = g_npop.rows_x;
    double card_y = g_npop.y + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP +
                    notif_nowplay_card_h() + NOTIF_BOX_GAP;
    double card_w = g_npop.rows_w;
    double gap = 8.0;
    double btn_w = (card_w - 2 * NOTIF_BOX_PAD - gap * 2) / 3.0;
    double y0 = card_y + NOTIF_BOX_PAD + BLUE_BOX_H + NOTIF_NL_GAP + NOTIF_GAMING_H + NOTIF_NL_GAP;
    for (int i = 0; i < NOTIF_ACTIONS_COUNT; i++) {
        double bx = card_x + NOTIF_BOX_PAD + i * (btn_w + gap);
        if (in_rect(px, py, bx, y0, btn_w, NOTIF_ACTION_H))
            return i;
    }
    return -1;
}

/* The Wi-Fi / Bluetooth / Airplane row at the bottom of the quick-actions
 * card. Same three-across split as the action buttons above it. */
static int
notifpop_radio_hit_test(double px, double py)
{
    if (!g_npop.open || g_npop.closing) return -1;
    double card_x = g_npop.rows_x;
    double card_w = g_npop.rows_w;
    double gap = 8.0;
    double btn_w = (card_w - 2 * NOTIF_BOX_PAD - gap * 2) / 3.0;
    double y0 = notif_radio_row_y();
    for (int i = 0; i < RADIO_COUNT; i++) {
        double bx = card_x + NOTIF_BOX_PAD + i * (btn_w + gap);
        if (in_rect(px, py, bx, y0, btn_w, NOTIF_RADIO_H))
            return i;
    }
    return -1;
}


/* Focus the first toplevel owned by app_id.  Returns 1 if one was found (and
 * activated), 0 if the app has no window yet. */
static int
focus_app_window(const char *app_id)
{
    for (int i = 0; i < g_n_toplevels; i++) {
        const char *id = g_toplevels[i].app_id;
        if (id && strcasecmp(id, app_id) == 0) {
            dismiss_for_app_focus();
            zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[i].handle,
                                                     g_wl.seat);
            return 1;
        }
    }
    return 0;
}

/* Focus an existing app window, otherwise launch it. Debounce launches. */
static void
launch_or_focus_app(const char *app_id, const char *cmd, int64_t *launched_at_ms)
{
    if (!focus_app_window(app_id) && now_ms() - *launched_at_ms > 1500) {
        theme_run_app_ex(cmd, rainbow_timer_id != 0);
        *launched_at_ms = now_ms();
    }
}

/* Open jtnetworks on a specific tab (the radio buttons' right-click).
 * A running window is focused and switched over its control socket; a
 * fresh launch carries the tab as an argument alongside the accent, so
 * it opens on that tab straight away. */
static void
launch_or_focus_jtnetworks_tab(int bluetooth)
{
    static int64_t launched_at_ms;
    if (focus_app_window("jtnetworks")) {
        theme_send_line("jtnetworks",
                        bluetooth ? "tab bluetooth\n" : "tab wifi\n");
        return;
    }
    if (now_ms() - launched_at_ms <= 1500)
        return;
    char cmd[768];
    int n = snprintf(cmd, sizeof(cmd), "%s '#%06X' %s", NETWORKS_CMD,
                     g_theme.accent & 0xFFFFFF,
                     bluetooth ? "bluetooth" : "wifi");
    if (n < 0 || (size_t)n >= sizeof(cmd))
        return;
    if (rainbow_timer_id != 0 && (size_t)n + sizeof(" rainbow") <= sizeof(cmd))
        memcpy(cmd + n, " rainbow", sizeof(" rainbow"));
    run_cmd(cmd, 0);
    launched_at_ms = now_ms();
}

static void
notifpop_action_activate(int idx)
{
    if (idx == 0) {
        static int64_t launched_at_ms;
        /* Drop the popup (and its grab) first, then activate the app, so the
         * compositor cannot restore focus to the old window behind it. */
        notifpop_close_now();
        launch_or_focus_app("jtspeedtest", SPEEDTEST_CMD, &launched_at_ms);
    } else if (idx == 1) {
        /* Toggle the picker while keeping the notification panel open. The
         * picker sits on top of the bar like every other flyout, and the strip
         * is sized to the taller panel, so neither pushes the other off-screen. */
        if (g_wlp.open && !g_wlp.closing) {
            wlp_close();
            osk_resume();
        } else {
            if (g_osk.open) {
                g_osk.suspended = 1;
                osk_close();
            }
            wlp_open();
        }
    } else if (idx == 2) {
        notifpop_close_now();
        shot_begin();
    }
}

static int
notifpop_nowplay_ctrl_hit_test(double px, double py)
{
    if (!g_npop.open) return -1;
    double card_x = g_npop.rows_x;
    double card_y = g_npop.y + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP;
    double card_w = g_npop.rows_w;
    double thumb = 56.0;
    double btn_w = SYS_CTRL_BTN;
    double gap = 8;
    double x0 = card_x + (card_w - 3 * btn_w - 2 * gap) / 2.0;
    double y0 = card_y + 8 + thumb + 4;
    for (int i = 0; i < 3; i++) {
        double bx = x0 + i * (btn_w + gap);
        if (in_rect(px, py, bx, y0, btn_w, btn_w))
            return i;
    }
    return -1;
}

static int
notif_anim_wants_render(void)
{
    return g_npop.open;
}

static struct scroll_anim notif_anim = {
    .current  = &g_npop.scroll,
    .target   = &g_npop.target_scroll,
    .src      = &g_npop.anim_src,
    .wants_render = notif_anim_wants_render,
    .needs_render = &g_bar.fly_ps.needs_render,
};

static void
notifpop_scroll(double delta)
{
    if (!smooth_scroll_by(&notif_anim, &g_npop.target_scroll, delta,
                          g_npop.max_scroll))
        return;
    /* Only the flyout surface moves; don't dirty the bar on every wheel
     * event. The scroll tick repaints each frame from here on. */
    g_bar.fly_ps.needs_render = 1;
}

static void
notif_remove_idx(int idx, uint32_t reason)
{
    if (idx < 0 || idx >= g_n_notifs) return;
    uint32_t id = g_notifs[idx].id;
    /* Entries shift by value below, so the removed entry's cached layouts
     * must be released first and the duplicated tail slot cleared after. */
    notif_entry_layouts_drop(&g_notifs[idx]);
    memmove(&g_notifs[idx], &g_notifs[idx + 1],
            (size_t)(g_n_notifs - idx - 1) * sizeof(struct notif_entry));
    g_n_notifs--;
    memset(&g_notifs[g_n_notifs], 0, sizeof(struct notif_entry));
    if (g_sni.dbus_conn) {
        g_dbus_connection_emit_signal(g_sni.dbus_conn, NULL,
            "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
            "NotificationClosed", g_variant_new("(uu)", id, reason), NULL);
        g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
    }
    notif_store_save();
    if (g_npop.open)
        notifpop_recalc_layout();
    render_request();
}

static void
notif_remove_by_id(uint32_t id, uint32_t reason)
{
    for (int i = 0; i < g_n_notifs; i++) {
        if (g_notifs[i].id == id) {
            notif_remove_idx(i, reason);
            return;
        }
    }
}

static void
notif_clear_all(void)
{
    if (g_n_notifs == 0) return;
    if (g_sni.dbus_conn) {
        for (int i = 0; i < g_n_notifs; i++) {
            g_dbus_connection_emit_signal(g_sni.dbus_conn, NULL,
                "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                "NotificationClosed", g_variant_new("(uu)", g_notifs[i].id, 2), NULL);
        }
        g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
    }
    notif_layouts_drop_all();
    g_n_notifs = 0;
    memset(g_notifs, 0, sizeof(g_notifs));
    notif_store_save();
    if (g_npop.open) {
        g_npop.scroll = 0;
        g_npop.target_scroll = 0;
        notifpop_recalc_layout();
    }
    render_request();
}

static uint32_t
notif_add(const char *app_name, const char *app_id, const char *summary,
          const char *body, uint32_t replaces_id)
{
    int idx = -1;
    for (int i = 0; i < g_n_notifs; i++) {
        if (g_notifs[i].id == replaces_id) { idx = i; break; }
    }

    struct notif_entry *e;
    if (idx >= 0) {
        e = &g_notifs[idx];
        /* Replaced in place: cached text belongs to the old contents. */
        notif_entry_layouts_drop(e);
    } else {
        if (g_n_notifs >= NOTIF_MAX)
            notif_remove_idx(0, 3);
        idx = g_n_notifs++;
        e = &g_notifs[idx];
        notif_entry_layouts_drop(e);
        do {
            g_next_notif_id = (g_next_notif_id % 0xFFFFFFFE) + 1;
        } while (g_next_notif_id == 0);
        e->id = g_next_notif_id;
    }
    e->ts_ms = (int64_t)time(NULL) * 1000;
    e->unread = g_npop.open ? 0 : 1;
    g_strlcpy(e->app_name, app_name ? app_name : "", sizeof(e->app_name));
    g_strlcpy(e->app_id, app_id ? app_id : "", sizeof(e->app_id));
    g_strlcpy(e->summary, summary ? summary : "", sizeof(e->summary));
    g_strlcpy(e->body, body ? body : "", sizeof(e->body));
    /* A new or replaced message starts collapsed. */
    e->expanded = 0;
    /* Shape the row text at arrival, not at next panel open. */
    notif_entry_layouts_warm(e);
    notif_store_save();
    if (g_npop.open)
        notifpop_recalc_layout();
    render_request();
    return e->id;
}

/* Record the sender's default action on an entry just added/replaced.
 * Always writes, so a replacement without actions clears the old key. */
static void
notif_set_default_action(uint32_t id, const char *action)
{
    for (int i = 0; i < g_n_notifs; i++) {
        if (g_notifs[i].id == id) {
            g_strlcpy(g_notifs[i].action, action ? action : "",
                      sizeof(g_notifs[i].action));
            return;
        }
    }
}

static int
notif_activate(int idx)
{
    struct notif_entry *e = &g_notifs[idx];
    int app_idx = -1;
    if (e->app_id[0]) {
        app_idx = app_index_by_app_id(e->app_id);
        if (app_idx < 0 && e->app_name[0]) {
            for (int i = 0; i < g_app.n_apps; i++) {
                if (g_strcmp0(g_app.apps[i].name, e->app_name) == 0) {
                    app_idx = i;
                    break;
                }
            }
        }
    }
    if (app_idx < 0) return 0;
    int wins[MAX_WINDOWS_PER_GROUP];
    int count = windows_of_app(&g_app.apps[app_idx], wins,
                               MAX_WINDOWS_PER_GROUP);
    if (count > 0) {
        if (g_bar.menu_open) menu_close(&g_bar);
        zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[wins[0]].handle,
                                                 g_wl.seat);
    } else {
        run_cmd(g_app.apps[app_idx].exec, g_app.apps[app_idx].terminal);
    }
    return 1;
}

/* Invoke the sender's default action for a notification row. Returns 1 when
 * an action was delivered (the entry is gone by then), 0 when the caller
 * should fall back to notif_activate(). */
static int
notif_invoke_default_action(int idx)
{
    if (idx < 0 || idx >= g_n_notifs) return 0;
    struct notif_entry *e = &g_notifs[idx];
    if (!e->action[0] || !g_sni.dbus_conn) return 0;
    g_dbus_connection_emit_signal(g_sni.dbus_conn, NULL,
        "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
        "ActionInvoked", g_variant_new("(us)", e->id, e->action), NULL);
    /* Closes the notification (emits NotificationClosed and flushes the
     * queued ActionInvoked signal) and repaints the list. */
    notif_remove_idx(idx, 2);
    return 1;
}

static int
notifpop_hover_refresh(int on_bar)
{
    int old_row = g_npop.hover_row;
    int old_trash = g_npop.hover_trash;
    int old_expand = g_npop.hover_expand;
    int old_clear = g_npop.hover_clear;
    int old_ctrl = g_npop.hover_ctrl;
    int old_action = g_npop.hover_action;
    int old_night = g_npop.hover_night;
    int old_night_toggle = g_npop.hover_night_toggle;
    int old_radio = g_npop.hover_radio;
    /* A sheet sliding closed takes no input: its drawn position is in
     * transit, so hit tests at rest coords would highlight the wrong rows
     * (and could overlap a popup that just took over underneath it). */
    if (g_npop.open && !g_npop.closing) {
        g_npop.hover_action = on_bar ? notifpop_action_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_npop.hover_ctrl = on_bar ? notifpop_nowplay_ctrl_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_npop.hover_row = on_bar
            ? notifpop_row_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_npop.hover_trash = on_bar && g_npop.hover_row >= 0
            ? notifpop_trash_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_npop.hover_expand = on_bar && g_npop.hover_row >= 0
            ? notifpop_expand_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_npop.hover_clear = on_bar
            ? notifpop_clear_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_npop.hover_night = on_bar
            ? notifpop_night_area_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_npop.hover_night_toggle = on_bar
            ? notifpop_night_toggle_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_npop.hover_radio = on_bar
            ? notifpop_radio_hit_test(g_pointer.x, g_pointer.y) : -1;
    } else {
        npop_clear_hover();
    }
    return old_row != g_npop.hover_row || old_trash != g_npop.hover_trash ||
           old_expand != g_npop.hover_expand ||
           old_clear != g_npop.hover_clear || old_ctrl != g_npop.hover_ctrl ||
           old_action != g_npop.hover_action ||
           old_night != g_npop.hover_night ||
           old_night_toggle != g_npop.hover_night_toggle ||
           old_radio != g_npop.hover_radio;
}

static PangoFontDescription *
notif_font(void)
{
    static unsigned gen;
    if (!g_notif_fd || gen != g_font_gen) {
        if (g_notif_fd)
            pango_font_description_free(g_notif_fd);
        g_notif_fd = pango_font_description_from_string(g_font_family);
        pango_font_description_set_size(g_notif_fd,
                                        (int)(NOTIF_FONT_SIZE * PANGO_SCALE));
        gen = g_font_gen;
    }
    return g_notif_fd;
}

/* Icons and wallpaper thumbnails are stored once at source resolution and
 * drawn at the same few target sizes on every frame, so cairo would run a
 * bilinear resample per draw, per image. Keep one pre-scaled copy per
 * (image, target size) hanging off the source surface through cairo user
 * data: the destroy callback frees the copies with the image, so there is
 * nothing to invalidate. The key separates independent users of the same
 * surface (icons fit a square, thumbnails cover a box). */
#define SCALED_CACHE_SLOTS 8
struct scaled_cache {
    int n;
    int w[SCALED_CACHE_SLOTS], h[SCALED_CACHE_SLOTS];
    cairo_surface_t *sf[SCALED_CACHE_SLOTS];
};

static void
scaled_cache_destroy(void *p)
{
    struct scaled_cache *set = p;
    for (int i = 0; i < set->n; i++)
        cairo_surface_destroy(set->sf[i]);
    g_free(set);
}

static cairo_surface_t *
surface_scaled_to(cairo_surface_t *sf, const cairo_user_data_key_t *key,
                  int nw, int nh)
{
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    int iw = cairo_image_surface_get_width(sf);
    int ih = cairo_image_surface_get_height(sf);
    if (iw <= 0 || ih <= 0) return sf;
    struct scaled_cache *set = cairo_surface_get_user_data(sf, key);
    if (!set) {
        set = g_malloc0(sizeof *set);
        if (cairo_surface_set_user_data(sf, key, set,
                                       scaled_cache_destroy) !=
            CAIRO_STATUS_SUCCESS) {
            g_free(set);
            return sf;
        }
    }
    for (int i = 0; i < set->n; i++)
        if (set->w[i] == nw && set->h[i] == nh) return set->sf[i];
    if (set->n >= SCALED_CACHE_SLOTS) return sf;
    cairo_surface_t *out =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(out);
        return sf;
    }
    cairo_t *cr = cairo_create(out);
    cairo_scale(cr, (double)nw / iw, (double)nh / ih);
    cairo_set_source_surface(cr, sf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    set->w[set->n] = nw;
    set->h[set->n] = nh;
    set->sf[set->n++] = out;
    return out;
}

static const cairo_user_data_key_t icon_scale_key;
static const cairo_user_data_key_t thumb_scale_key;
static const cairo_user_data_key_t art_scale_key;

/* Fit an image inside a square box, keeping its aspect ratio. */
static cairo_surface_t *
fit_scaled(cairo_surface_t *sf, const cairo_user_data_key_t *key, int box)
{
    if (box <= 0) return sf;
    int iw = cairo_image_surface_get_width(sf);
    int ih = cairo_image_surface_get_height(sf);
    int imax = iw > ih ? iw : ih;
    if (imax <= 0) return sf;
    int nw = (int)((double)iw * box / imax + 0.5);
    int nh = (int)((double)ih * box / imax + 0.5);
    return surface_scaled_to(sf, key, nw, nh);
}

static cairo_surface_t *
icon_scaled(cairo_surface_t *sf, int dev_size)
{
    return fit_scaled(sf, &icon_scale_key, dev_size);
}

/* Album art is decoded at full resolution and drawn into a small card on
 * every frame; keep the fitted copy like icons and wallpaper thumbnails. */
static cairo_surface_t *
art_scaled(cairo_surface_t *sf, int box)
{
    return fit_scaled(sf, &art_scale_key, box);
}

/* Cover-fit a wallpaper thumbnail into tw x th, the same fmax() scale the
 * draw used to apply per frame. */
static cairo_surface_t *
thumb_scaled(cairo_surface_t *sf, int tw, int th)
{
    int iw = cairo_image_surface_get_width(sf);
    int ih = cairo_image_surface_get_height(sf);
    if (iw <= 0 || ih <= 0) return sf;
    double sc = fmax((double)tw / iw, (double)th / ih);
    return surface_scaled_to(sf, &thumb_scale_key,
                             (int)((double)iw * sc + 0.5),
                             (int)((double)ih * sc + 0.5));
}

/* --- Wallpaper browser popup --------------------------------------------- */

/* Release one entry's thumbnail surface and any loader-staged pixbuf
 * still waiting to be converted. The entry slot itself is the
 * caller's problem. */
static void
wlp_free_entry(int i)
{
    if (g_wlp.entries[i].thumb) {
        cairo_surface_destroy(g_wlp.entries[i].thumb);
        g_wlp.entries[i].thumb = NULL;
    }
    g_clear_object(&g_wlp.entries[i].name_layout);
    g_wlp.entries[i].layout_gen = 0;
    GdkPixbuf *pb = atomic_exchange(&g_wlp.staging[i].pb, NULL);
    if (pb)
        g_object_unref(pb);
}

static void
wlp_free_thumbs(void)
{
    for (int i = 0; i < g_wlp.n_entries; i++)
        wlp_free_entry(i);
    g_wlp.n_entries = 0;
    atomic_store(&g_wlp.loaded_count, 0);
    /* Thumbnail staging pixbufs can be large while they are decoded; return
     * the pages they were decoded into. */
    heap_return_pages();
}

/* Move pixbufs the loader thread has staged into cairo thumbnail
 * surfaces. Main thread only (the draw loop and the startup-preload
 * conversion in sys_tick both call this). Returns the number
 * converted. Entries already thumbed and entries still loading are
 * skipped, so this is a cheap no-op once everything is resident. */
static int
wlp_consume_staging(void)
{
    int converted = 0;
    for (int i = 0; i < g_wlp.n_entries; i++) {
        if (g_wlp.entries[i].thumb) continue;
        GdkPixbuf *pb = atomic_exchange(&g_wlp.staging[i].pb, NULL);
        if (pb) {
            g_wlp.entries[i].thumb = surface_from_pixbuf(pb);
            g_object_unref(pb);
            converted++;
        }
    }
    return converted;
}

/* One directory row found by wlp_scan, with the source identity the
 * resident thumbnail cache is validated against. */
struct wall_scan_entry {
    char path[512];
    char name[64];
    long long mtime_sec;
    long long mtime_nsec;
    long long size;
};

/* Newest first; the path tie-break keeps the order stable between
 * scans (qsort is not stable, and identical-mtime entries would
 * otherwise shuffle slots between opens). */
static int
wlp_cmp_scan(const void *a, const void *b)
{
    const struct wall_scan_entry *ea = a, *eb = b;
    if (ea->mtime_sec != eb->mtime_sec)
        return ea->mtime_sec < eb->mtime_sec ? 1 : -1;
    if (ea->mtime_nsec != eb->mtime_nsec)
        return ea->mtime_nsec < eb->mtime_nsec ? 1 : -1;
    return strcmp(ea->path, eb->path);
}

/* Wallpapers live in <home>/Wallpapers. Build the path at runtime instead of
 * baking in one user's home directory, so the browser works on any PC. */
static const char *
wlp_wallpaper_dir(void)
{
    static char dir[512];
    if (dir[0]) return dir;

    const char *home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    snprintf(dir, sizeof(dir), "%s/Wallpapers/", home);
    return dir;
}

/* Rebuild the entry list from the wallpaper directory, newest first.
 * Runs on the main thread with no loader running (callers join it
 * first). A file that is still there with the same mtime and size as
 * when its thumbnail was loaded carries its thumbnail (surface or
 * staged pixbuf) over to its new slot -- that is what keeps the
 * browser's thumbnails resident across opens instead of re-decoding
 * them every time. New and changed files get no thumbnail (the
 * loader fills those); removed files have theirs freed. The
 * directory read itself is the only per-open cost left, and it is
 * just names plus one stat per file. */
static void
wlp_scan(void)
{
    struct wall_scan_entry *found = g_new0(struct wall_scan_entry, WLP_MAX);
    struct wall_entry *fresh = g_new0(struct wall_entry, WLP_MAX);
    GdkPixbuf **taken = g_new0(GdkPixbuf *, WLP_MAX);
    int *match = g_new(int, WLP_MAX);
    char *claimed = g_new0(char, WLP_MAX);
    int n_found = 0;

    const char *wdir = wlp_wallpaper_dir();
    DIR *dir = opendir(wdir);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && n_found < WLP_MAX) {
            if (entry->d_type != DT_REG) continue;
            const char *n = entry->d_name;
            int l = (int)strlen(n);
            if (l < 5) continue;
            const char *dot = strrchr(n, '.');
            if (!dot || (strcmp(dot, ".jpg") != 0 && strcmp(dot, ".png") != 0 &&
                strcmp(dot, ".jpeg") != 0 && strcmp(dot, ".webp") != 0))
                continue;

            struct wall_scan_entry *fe = &found[n_found];
            snprintf(fe->path, sizeof(fe->path), "%s%s", wdir, n);
            struct stat st;
            if (stat(fe->path, &st) != 0) continue;
            snprintf(fe->name, sizeof(fe->name), "%.*s",
                     (int)(l > 20 ? 17 : l), n);
            if (l > 20) strcat(fe->name, "...");
            fe->mtime_sec = (long long)st.st_mtim.tv_sec;
            fe->mtime_nsec = (long long)st.st_mtim.tv_nsec;
            fe->size = (long long)st.st_size;
            n_found++;
        }
        closedir(dir);
    }
    if (n_found > 1)
        qsort(found, (size_t)n_found, sizeof(found[0]), wlp_cmp_scan);

    int n_old = g_wlp.n_entries;
    for (int j = 0; j < n_found; j++) {
        match[j] = -1;
        for (int i = 0; i < n_old; i++) {
            struct wall_entry *oe = &g_wlp.entries[i];
            if (!claimed[i] && !strcmp(oe->path, found[j].path) &&
                oe->mtime_sec == found[j].mtime_sec &&
                oe->mtime_nsec == found[j].mtime_nsec &&
                oe->size == found[j].size) {
                match[j] = i;
                claimed[i] = 1;
                break;
            }
        }
    }

    /* Pull every carried pixbuf out of its old staging slot before
     * any slot is rewritten or freed, so a transfer cannot clobber a
     * pixbuf that has not moved yet. */
    for (int j = 0; j < n_found; j++) {
        if (match[j] >= 0)
            taken[j] = atomic_exchange(&g_wlp.staging[match[j]].pb, NULL);
    }

    int dropped = 0;
    for (int i = 0; i < n_old; i++) {
        if (!claimed[i]) {
            wlp_free_entry(i);
            dropped++;
        }
    }

    int ready = 0;
    for (int j = 0; j < n_found; j++) {
        struct wall_entry *fe = &fresh[j];
        if (match[j] >= 0) {
            *fe = g_wlp.entries[match[j]];
            atomic_store(&g_wlp.staging[j].pb, taken[j]);
        } else {
            snprintf(fe->path, sizeof(fe->path), "%s", found[j].path);
            snprintf(fe->name, sizeof(fe->name), "%s", found[j].name);
            fe->mtime_sec = found[j].mtime_sec;
            fe->mtime_nsec = found[j].mtime_nsec;
            fe->size = found[j].size;
            fe->thumb = NULL;
            /* staging atomics are already initialized (statically or by
             * a prior scan); atomic_init() on an initialized object is
             * undefined behavior. */
            atomic_store(&g_wlp.staging[j].pb, NULL);
        }
        if (fe->thumb || atomic_load(&g_wlp.staging[j].pb))
            ready++;
    }
    if (n_found > 0)
        memcpy(g_wlp.entries, fresh, (size_t)n_found * sizeof(fresh[0]));
    g_wlp.n_entries = n_found;
    atomic_store(&g_wlp.loaded_count, ready);

    g_free(found);
    g_free(fresh);
    g_free(taken);
    g_free(match);
    g_free(claimed);
    if (dropped)
        heap_return_pages();
}

/* Wallpaper caches live under ~/.cache/jt/JTLab/wallpapers. Rendered images
 * are keyed by source + output geometry, so adding a monitor creates a new
 * entry without evicting the one already cached for the old geometry. */
static void
wlp_cache_root(char *out, size_t sz)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = g_get_home_dir();
    snprintf(out, sz, "%s/.cache/jt/JTLab/wallpapers", home ? home : "/tmp");
    g_mkdir_with_parents(out, 0700);
}

/* FNV-1a, same as the album-art cache. The key bundles the source path with
 * its mtime and size so editing a wallpaper in place cannot reuse stale data. */
static uint64_t
wlp_cache_hash(const char *key)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void
wlp_source_key(const char *path, char *out, size_t sz)
{
    long long sec = 0, nsec = 0, size = 0;
    struct stat st;
    if (stat(path, &st) == 0) {
        sec = (long long)st.st_mtim.tv_sec;
        nsec = (long long)st.st_mtim.tv_nsec;
        size = (long long)st.st_size;
    }
    snprintf(out, sz, "%s|%lld.%09lld|%lld", path, sec, nsec, size);
}

static int
wlp_cache_fresh(const char *cache, const char *src)
{
    struct stat sc, ss;
    return stat(cache, &sc) == 0 && stat(src, &ss) == 0 &&
           sc.st_mtime >= ss.st_mtime;
}

/* Raw rendered-wallpaper format: a fixed header followed by the ARGB8888 rows
 * exactly as they sit in the shm buffer. A hit is then just a byte copy, with
 * no PNG decode and no full-resolution temporary allocation. */
#define BG_CACHE_MAGIC 0x4A575250u  /* "JWRP" */
struct bg_cache_header {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t scale;
    uint32_t reserved;
};

static void
wlp_rendered_cache_path(const char *src, int w, int h, int scale,
                        char *out, size_t sz)
{
    char root[512], dir[600], key[1024], full[1200];
    wlp_cache_root(root, sizeof(root));
    snprintf(dir, sizeof(dir), "%s/rendered", root);
    g_mkdir_with_parents(dir, 0700);
    wlp_source_key(src, key, sizeof(key));
    snprintf(full, sizeof(full), "%s|%dx%d@%d", key, w, h, scale);
    snprintf(out, sz, "%s/rendered-%016llx-%dx%d@%d.raw", dir,
             (unsigned long long)wlp_cache_hash(full), w, h, scale);
}

static void
wlp_thumbnail_cache_path(const char *src, char *out, size_t sz)
{
    char root[512], dir[600], key[1024], full[1200];
    wlp_cache_root(root, sizeof(root));
    snprintf(dir, sizeof(dir), "%s/thumbnails", root);
    g_mkdir_with_parents(dir, 0700);
    wlp_source_key(src, key, sizeof(key));
    snprintf(full, sizeof(full), "%s|%dx%d", key, WALL_THUMB_W, WALL_THUMB_H);
    snprintf(out, sz, "%s/thumb-%016llx.png", dir,
             (unsigned long long)wlp_cache_hash(full));
}

/* A tiny side cache for the accent colour lets startup reuse the result
 * without decoding the full-resolution image just to sample it. */
static void
wlp_accent_cache_path(const char *src, char *out, size_t sz)
{
    char root[512], key[1024];
    wlp_cache_root(root, sizeof(root));
    wlp_source_key(src, key, sizeof(key));
    snprintf(out, sz, "%s/accent-%016llx.txt", root,
             (unsigned long long)wlp_cache_hash(key));
}

static int
wlp_accent_cache_read(const char *path, unsigned *accent)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned v = 0;
    int ok = fscanf(f, "%x", &v) == 1;
    fclose(f);
    if (ok) *accent = v & 0xffffff;
    return ok;
}

static void
wlp_accent_cache_write(const char *path, unsigned accent)
{
    char tmp[768];
    FILE *f = write_atomic_begin(path, tmp, sizeof(tmp));
    if (!f) return;
    fprintf(f, "%08x\n", accent & 0xffffff);
    write_atomic_end(path, tmp, f);
}

/* The loader's work list: entry indices that had neither a resident
 * thumbnail nor a staged pixbuf when it was snapshotted on the main
 * thread. Indices stay valid until the loader is joined, and every
 * rebuild (wlp_scan) joins first, so the loader never chases a
 * moving list. It owns the job and frees it. */
struct wlp_load_job {
    int n;
    int indices[WLP_MAX];
};

static gpointer
wlp_loader_thread(gpointer data)
{
    struct wlp_load_job *job = data;
    for (int k = 0; k < job->n; k++) {
        int i = job->indices[k];
        struct wall_entry *we = &g_wlp.entries[i];
        char cpath[768];
        wlp_thumbnail_cache_path(we->path, cpath, sizeof(cpath));

        struct stat st_src;
        int src_ok = stat(we->path, &st_src) == 0;
        int cache_ok = src_ok && wlp_cache_fresh(cpath, we->path);

        GdkPixbuf *pb = NULL;
        if (cache_ok)
            pb = gdk_pixbuf_new_from_file(cpath, NULL);
        if (!pb)
            pb = gdk_pixbuf_new_from_file_at_size(we->path,
                     WALL_THUMB_W, WALL_THUMB_H, NULL);
        if (pb) {
            if (!cache_ok && src_ok)
                gdk_pixbuf_save(pb, cpath, "png", NULL, NULL);
            atomic_store(&g_wlp.staging[i].pb, pb);
        }
        atomic_fetch_add(&g_wlp.loaded_count, 1);
    }
    /* The loaders scale during decode, but the full-size source pixbufs they
     * release on the way are exactly the kind of pages worth returning now. */
    heap_return_pages();
    atomic_store(&g_wlp.loader_done, 1);
    g_free(job);
    return NULL;
}

/* Start the loader for exactly the entries that have no thumbnail
 * yet (new files, changed files, first run). Main thread only: it
 * snapshots the work list from thumb/staging state the loader thread
 * never reads, so there is no race on either side. No-op when a
 * loader is already running or nothing is missing. */
static void
wlp_start_loader(void)
{
    if (g_wlp.loader)
        return;
    struct wlp_load_job *job = g_new0(struct wlp_load_job, 1);
    for (int i = 0; i < g_wlp.n_entries; i++) {
        if (!g_wlp.entries[i].thumb &&
            !atomic_load(&g_wlp.staging[i].pb))
            job->indices[job->n++] = i;
    }
    if (job->n == 0) {
        g_free(job);
        return;
    }
    atomic_store(&g_wlp.loader_done, 0);
    g_wlp.loader = g_thread_new("wlp-load", wlp_loader_thread, job);
}

/* Load the wallpaper list and every thumbnail at startup, in the
 * background, and keep them resident for the session. The browser
 * then opens on already-decoded images and only pays for files that
 * appeared or changed since. Staged pixbufs are converted to cairo
 * surfaces on the main thread by wlp_consume_staging() (sys_tick
 * while closed, the draw loop while open). */
static void
wlp_preload(void)
{
    wlp_scan();
    wlp_start_loader();
}

static int
wlp_rows(void)
{
    if (g_wlp.n_entries == 0) return 0;
    return (g_wlp.n_entries + WALL_THUMB_COLS - 1) / WALL_THUMB_COLS;
}

static int
wlp_width(void)
{
    return 2 * MENU_PADDING +
           WALL_THUMB_COLS * WALL_THUMB_W +
           (WALL_THUMB_COLS - 1) * WALL_THUMB_GAP;
}

static int
wlp_visible_h(void)
{
    return WALL_HEADER_H + MENU_PADDING +
           WALL_VISIBLE_ROWS * (WALL_THUMB_H + WALL_LABEL_H + WALL_THUMB_GAP);
}

static int
wlp_height(void)
{
    int rows = wlp_rows();
    if (rows >= WALL_VISIBLE_ROWS)
        return POPUP_BODY_H;
    int content = WALL_HEADER_H + MENU_PADDING +
                  rows * (WALL_THUMB_H + WALL_LABEL_H + WALL_THUMB_GAP) +
                  MENU_PADDING;
    return content;
}

/* Position the picker at the bottom of the shared flyout strip, directly on
 * top of the bar. The notification panel now runs the full screen height, so
 * the strip is tall; anchoring to its bottom keeps the picker where it belongs
 * instead of floating up near the middle of the screen. */
static void
wlp_reposition(void)
{
    if (!g_wlp.open) return;
    double strip = bar_y_offset();
    double y = strip - g_wlp.h;
    g_wlp.y = y > 0 ? y : 0;
}

static void
wlp_open(void)
{
    if (g_wlp.open && !g_wlp.closing)
        return;
    if (g_wlp.closing) {
        /* The picker is still fading out; snap it back to rest instead of
         * rebuilding thumbnails for a second time. */
        transition_cancel(&g_wlp_trans);
        g_wlp.closing = 0;
        g_bar.fly_ps.needs_render = 1;
        return;
    }
    if (g_wlp.loader && atomic_load(&g_wlp.loader_done)) {
        g_thread_join(g_wlp.loader);
        g_wlp.loader = NULL;
    }
    g_wlp.open = 1;
    g_wlp.hover_idx = -1;
    g_wlp.hover_power = 0;
    g_wlp.scroll = 0;
    g_wlp.anim_px = 0;
    g_wlp.target_px = 0;
    /* A running thumbnail loader holds indices into the entry list, so the
     * list cannot be rescanned underneath it. Rather than block the UI until
     * it finishes (it decodes every new wallpaper), open with the current
     * list; the next open picks up directory changes. Loader progress still
     * reaches the panel via sys_tick's poll. */
    if (!g_wlp.loader)
        wlp_scan();

    double pw = wlp_width();
    double ph = wlp_height();
    g_wlp.x = popup_place_x(g_bar.width / 2.0, pw, 0);
    g_wlp.w = pw;
    g_wlp.h = ph;
    wlp_reposition();

    int rows = wlp_rows();
    int step = WALL_THUMB_H + WALL_LABEL_H + WALL_THUMB_GAP;
    int content = WALL_HEADER_H + MENU_PADDING + rows * step;
    int vis = wlp_visible_h();
    g_wlp.max_scroll = content > vis ? content - vis : 0;

    /* Open on the row holding the active wallpaper instead of always starting
     * at the top. Entries are sorted newest-first, so the current image can be
     * well down the list. Keep the row at the top of the viewport where
     * possible, clamping so the last rows remain reachable. */
    if (g_wlp.cur_wallpaper[0]) {
        for (int i = 0; i < g_wlp.n_entries; i++) {
            if (strcmp(g_wlp.entries[i].path, g_wlp.cur_wallpaper) != 0)
                continue;
            double target = (double)(i / WALL_THUMB_COLS) * step;
            if (target > g_wlp.max_scroll) target = g_wlp.max_scroll;
            g_wlp.scroll = g_wlp.anim_px = g_wlp.target_px = target;
            break;
        }
    }

    wlp_start_loader();

    popup_size_changed();

    /* When the strip is already up at its resting size (the full-height
     * notification sheet), the picker has to animate itself; otherwise the
     * strip's configure eases it in as usual. */
    if (g_bar.fly_ps.popup && g_bar.fly_ps.surf_configured &&
        !g_fly_trans.pending_open && !g_fly_trans.closing &&
        !g_fly_trans.active) {
        transition_begin_open(&g_wlp_trans, g_wlp.h,
                              &g_bar.fly_ps.needs_render);
        g_bar.fly_ps.needs_render = 1;
    }
}

static void
wlp_anim_on_frame(void)
{
    g_wlp.scroll = g_wlp.anim_px;
}

static struct scroll_anim wlp_anim = {
    .current  = &g_wlp.anim_px,
    .target   = &g_wlp.target_px,
    .src      = &g_wlp.anim_src,
    .on_frame = wlp_anim_on_frame,
    .needs_render = &g_bar.fly_ps.needs_render,
};

static void
wlp_scroll_anim_cancel(void)
{
    scroll_anim_cancel(&wlp_anim);
}

static void
wlp_scroll(double delta)
{
    smooth_scroll_by(&wlp_anim, &g_wlp.target_px, delta, g_wlp.max_scroll);
}

static void
wlp_finish_close(void)
{
    transition_cancel(&g_wlp_trans);
    if (!g_wlp.open) return;
    g_wlp.open = 0;
    g_wlp.closing = 0;
    g_wlp.hover_idx = -1;
    wlp_scroll_anim_cancel();
    /* Thumbnails and a still-running loader deliberately stay alive:
     * the cache is resident for the session (preloaded at startup),
     * so closing must not throw it away. The loader writes only
     * staging atomics, which sys_tick converts while closed; the
     * next open joins it before rebuilding the entry list, and
     * teardown joins it before freeing. */
    popup_size_changed();
    popup_release_queued();
}

static void
wlp_close_done(void)
{
    wlp_finish_close();
}

static void
wlp_close(void)
{
    if (!g_wlp.open || g_wlp.closing) return;
    g_wlp.hover_idx = -1;
    wlp_scroll_anim_cancel();

    /* Only the coexistence case gets a dismiss animation: with the
     * notification sheet still open the strip keeps its size, so the picker
     * can fade back down on its own. Any other close is coupled to the strip
     * itself easing out, and a second animation would fight it. */
    int strip_anim = g_fly_trans.active || g_fly_trans.pending_open ||
                     g_fly_trans.closing;
    if (!g_npop.open || strip_anim || g_bar.fly_ps.dismissed ||
        !g_bar.fly_ps.popup || !g_bar.fly_ps.surf_configured) {
        wlp_finish_close();
        return;
    }

    g_wlp.closing = 1;
    transition_begin_hide(&g_wlp_trans, g_wlp.h, &g_bar.fly_ps.needs_render,
                          wlp_close_done);
    g_bar.fly_ps.needs_render = 1;
}

static int
wlp_hit_test(double px, double py)
{
    if (!g_wlp.open || g_wlp.closing) return -1;
    double body_h = g_wlp.h;
    if (!in_rect(px, py, g_wlp.x, g_wlp.y, g_wlp.w, body_h)) return -1;

    double gy = g_wlp.y + WALL_HEADER_H + MENU_PADDING - g_wlp.scroll;
    double gx = g_wlp.x + MENU_PADDING;
    int step = WALL_THUMB_H + WALL_LABEL_H + WALL_THUMB_GAP;

    for (int i = 0; i < g_wlp.n_entries; i++) {
        int col = i % WALL_THUMB_COLS;
        int row = i / WALL_THUMB_COLS;
        double cx = gx + col * (WALL_THUMB_W + WALL_THUMB_GAP);
        double cy = gy + row * step;
        if (in_rect(px, py, cx, cy, WALL_THUMB_W, WALL_THUMB_H + WALL_LABEL_H))
            return i;
    }
    return -1;
}

/* ---------------------------------------------------------------------------
 * Wallpaper background
 *
 * One layer-shell surface per output, on the background layer, spanning the
 * whole output. It replaces the external wbg helper the bar used to shell out
 * to: the image is decoded once and painted (cover-fit) into an shm-backed
 * cairo surface per output.
 * ------------------------------------------------------------------------- */

static void bg_repaint_output(struct output_entry *o);

static void
bg_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    struct output_entry *o = data;
    (void)time;
    if (o->bg_frame_cb == cb)
        o->bg_frame_cb = NULL;
    wl_callback_destroy(cb);
    o->bg_frame_pending = 0;
    /* A repaint deferred while the frame was pending: the single shm
     * buffer must not be rewritten until the compositor is done with
     * the previous commit, which the frame callback bounds. */
    if (o->bg_dirty) {
        o->bg_dirty = 0;
        bg_repaint_output(o);
    }
}

static const struct wl_callback_listener bg_frame_listener = {
    .done = bg_frame_done,
};

/* Upload the painted buffer. The pool's buffer is created once per geometry
 * and reused; a new pool (and with it a new buffer) is only built when the
 * compositor reconfigures the surface. */
static void
bg_commit(struct output_entry *o)
{
    if (!o->bg_surface || !o->bg_configured || !o->bg_cairo) return;
    cairo_surface_flush(o->bg_cairo);
    struct surf_commit c = {
        .ready = 1,
        .surface = o->bg_surface,
        .pool = &o->bg_pool,
        .cairo = o->bg_cairo,
        .width = o->bg_width,
        .height = o->bg_height,
        .scale = o->bg_scale,
        .frame_cb = &o->bg_frame_cb,
        .frame_pending = &o->bg_frame_pending,
        .listener = &bg_frame_listener,
        .listener_data = o,
    };
    surf_commit(&c);
}

/* wall == NULL clears the surface (wallpaper switched off, or the file would
 * not load). Otherwise the image is cover-fit: scaled by the larger of the two
 * axis ratios and centred, which is what "wbg -s" used to do for us. */
static void
bg_paint_output(struct output_entry *o, cairo_surface_t *wall)
{
    if (!o->bg_cr || !o->bg_configured) return;
    if (o->bg_frame_pending) {
        o->bg_dirty = 1;
        return;
    }
    /* Actually painting now: any earlier deferral is satisfied, and the
     * caller may cache these pixels (see bg_cache_save). */
    o->bg_dirty = 0;
    cairo_t *cr = o->bg_cr;
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    int w = wall ? cairo_image_surface_get_width(wall) : 0;
    int h = wall ? cairo_image_surface_get_height(wall) : 0;
    if (w > 0 && h > 0) {
        double s = fmax((double)o->bg_width / w, (double)o->bg_height / h);
        double dw = w * s, dh = h * s;
        cairo_translate(cr, (o->bg_width - dw) / 2.0, (o->bg_height - dh) / 2.0);
        cairo_scale(cr, s, s);
        cairo_set_source_surface(cr, wall, 0, 0);
        cairo_paint(cr);
    }
    cairo_restore(cr);
    bg_commit(o);
}

static cairo_surface_t *bg_image_load(const char *path);
static int bg_paint_from_cache(struct output_entry *o, const char *src);
static void bg_cache_save(struct output_entry *o, const char *src);

/* Repaint one output from the cached wallpaper state. The first time a given
 * geometry is seen we decode and cover-fit the source, then store the raw
 * pixels; later runs (and other outputs with the same size) copy those bytes
 * straight into the shm buffer. */
static void
bg_repaint_output(struct output_entry *o)
{
    if (!o->bg_configured) return;
    if (g_wlp.enabled && g_wlp.cur_wallpaper[0]) {
        if (bg_paint_from_cache(o, g_wlp.cur_wallpaper))
            return;
        if (g_wlp.wall_image) {
            bg_paint_output(o, g_wlp.wall_image);
        } else {
            cairo_surface_t *img = bg_image_load(g_wlp.cur_wallpaper);
            bg_paint_output(o, img);
            if (img) {
                cairo_surface_destroy(img);
                heap_return_pages();
            }
        }
        bg_cache_save(o, g_wlp.cur_wallpaper);
    } else {
        bg_paint_output(o, NULL);
    }
}

static cairo_surface_t *
bg_image_load(const char *path)
{
    cairo_surface_t *sf = cairo_image_surface_create_from_png(path);
    if (cairo_surface_status(sf) == CAIRO_STATUS_SUCCESS)
        return sf;
    cairo_surface_destroy(sf);
    GdkPixbuf *pb = gdk_pixbuf_new_from_file(path, NULL);
    if (!pb) return NULL;
    sf = surface_from_pixbuf(pb);
    g_object_unref(pb);
    /* The decoded pixbuf was a full-resolution temporary; hand its pages back
     * now rather than leaving them in the allocator's free lists. */
    heap_return_pages();
    return sf;
}

static int
bg_paint_from_cache(struct output_entry *o, const char *src)
{
    if (!o->bg_configured || !o->bg_cairo || !src || !src[0]) return 0;
    if (o->bg_frame_pending) {
        o->bg_dirty = 1;
        return 0;
    }
    int scale = o->bg_scale > 0 ? o->bg_scale : 1;
    char cpath[768];
    wlp_rendered_cache_path(src, o->bg_width, o->bg_height, scale,
                            cpath, sizeof(cpath));
    if (!wlp_cache_fresh(cpath, src)) return 0;

    int fd = open(cpath, O_RDONLY);
    if (fd < 0) return 0;
    struct bg_cache_header hdr;
    ssize_t n = read(fd, &hdr, sizeof(hdr));
    int phys_w = o->bg_width * scale, phys_h = o->bg_height * scale;
    int stride = cairo_image_surface_get_stride(o->bg_cairo);
    if (n != (ssize_t)sizeof(hdr) || hdr.magic != BG_CACHE_MAGIC ||
        hdr.width != (uint32_t)phys_w || hdr.height != (uint32_t)phys_h ||
        hdr.stride != (uint32_t)stride) {
        close(fd);
        return 0;
    }

    size_t need = (size_t)stride * (size_t)phys_h;
    unsigned char *dst = cairo_image_surface_get_data(o->bg_cairo);
    size_t got = 0;
    while (dst && got < need) {
        ssize_t r = read(fd, dst + got, need - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!dst || got != need) return 0;

    /* An all-zero entry is a poisoned cache: a deferred paint once saved
     * the cleared buffer over a real wallpaper (see bg_cache_save), and
     * mtime freshness alone keeps trusting it. Drop it and let the caller
     * decode the source instead. */
    int all_zero = 1;
    for (size_t i = 0; i < need; i++) {
        if (dst[i]) { all_zero = 0; break; }
    }
    if (all_zero) {
        unlink(cpath);
        return 0;
    }

    o->bg_dirty = 0;
    cairo_surface_mark_dirty(o->bg_cairo);
    bg_commit(o);
    return 1;
}

/* Store the already-painted shm pixels verbatim. Cheaper than a PNG encode,
 * and it means a later hit never has to decode anything at all. */
static void
bg_cache_save(struct output_entry *o, const char *src)
{
    struct stat st;
    /* A deferred paint (bg_dirty) means the cairo buffer still holds the
     * previous image -- possibly the cleared buffer right after bg_alloc.
     * Saving it under the new source's key poisons that cache entry with
     * black/stale pixels, which mtime freshness then trusts forever. The
     * deferred repaint on frame-done saves again with correct pixels. */
    if (!o->bg_cairo || !o->bg_configured || !src || !src[0] || o->bg_dirty ||
        stat(src, &st) != 0)
        return;

    int scale = o->bg_scale > 0 ? o->bg_scale : 1;
    char path[768], tmp[800];
    wlp_rendered_cache_path(src, o->bg_width, o->bg_height, scale,
                            path, sizeof(path));

    cairo_surface_flush(o->bg_cairo);
    unsigned char *data = cairo_image_surface_get_data(o->bg_cairo);
    int stride = cairo_image_surface_get_stride(o->bg_cairo);
    int phys_w = o->bg_width * scale, phys_h = o->bg_height * scale;
    if (!data || stride <= 0 || phys_w <= 0 || phys_h <= 0) return;

    FILE *f = write_atomic_begin(path, tmp, sizeof(tmp));
    if (!f) return;
    struct bg_cache_header hdr = {
        .magic    = BG_CACHE_MAGIC,
        .width    = (uint32_t)phys_w,
        .height   = (uint32_t)phys_h,
        .stride   = (uint32_t)stride,
        .scale    = (uint32_t)scale,
        .reserved = 0,
    };
    size_t total = (size_t)stride * (size_t)phys_h;
    int ok = fwrite(&hdr, sizeof(hdr), 1, f) == 1 &&
             fwrite(data, 1, total, f) == total;
    if (!ok) {
        fclose(f);
        unlink(tmp);
        return;
    }
    if (write_atomic_end(path, tmp, f)) {
        /* Remove the PNG an older build left under the same key. */
        char png[800];
        snprintf(png, sizeof(png), "%.*s.png",
                 (int)(strlen(path) - strlen(".raw")), path);
        unlink(png);
    }
}

/* (Re)build the shm pool and cairo context for the geometry the compositor
 * just configured. The cairo objects go first: they point into the pool that
 * is about to be unmapped. */
static void
bg_alloc(struct output_entry *o, int width, int height, int scale)
{
    if (o->bg_cr) { cairo_destroy(o->bg_cr); o->bg_cr = NULL; }
    SURFACE_CLEAR(o->bg_cairo);
    o->bg_width = width;
    o->bg_height = height;
    o->bg_scale = scale;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width * scale);
    if (shm_pool_init(&o->bg_pool, (size_t)stride * (size_t)height * (size_t)scale) < 0)
        return;
    pool_cairo_init(&o->bg_pool, &o->bg_cairo, &o->bg_cr,
                    width * scale, height * scale, stride, scale);
}

static void
bg_layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                   uint32_t serial, uint32_t width, uint32_t height)
{
    struct output_entry *o = data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    if (!o->bg_surface || width == 0 || height == 0) return;

    int scale = o->scale > 0 ? o->scale : 1;
    int changed = !o->bg_cr || !o->bg_configured ||
        (int)width != o->bg_width || (int)height != o->bg_height ||
        scale != o->bg_scale;
    if (changed)
        bg_alloc(o, (int)width, (int)height, scale);
    if (!o->bg_cr) return;

    o->bg_configured = 1;
    /* Compositors re-send configure on every layer arrangement change (a popup
     * opening or closing, a hotplug, ...) with an unchanged size. Only do the
     * expensive paint when something actually changed; otherwise this would
     * re-decode the wallpaper and push a full-screen buffer on every popup. */
    if (!changed) return;
    /* Startup races with wlp_load_wallpaper(): whichever of the two runs
     * second paints. A hot-plugged output gets the current wallpaper too. */
    bg_repaint_output(o);
}

static void
bg_layer_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    (void)surface;
    /* The compositor dropped the output. output_remove() may follow with the
     * registry event, so the teardown has to be idempotent -- it is. */
    output_bg_surface_destroy(data);
}

static const struct zwlr_layer_surface_v1_listener bg_layer_listener = {
    .configure = bg_layer_configure,
    .closed = bg_layer_closed,
};

static void
output_bg_surface_create(struct output_entry *o)
{
    if (o->bg_surface || !o->output) return;
    if (!g_wl.compositor || !g_wl.layer_shell) return;

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) return;
    struct zwlr_layer_surface_v1 *ls =
        zwlr_layer_shell_v1_get_layer_surface(g_wl.layer_shell, surf, o->output,
            ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "jtlab-bg");
    if (!ls) { wl_surface_destroy(surf); return; }

    o->bg_surface = surf;
    o->bg_layer = ls;
    zwlr_layer_surface_v1_add_listener(ls, &bg_layer_listener, o);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    zwlr_layer_surface_v1_set_size(ls, 0, 0);
    /* -1: span the whole output, ignoring the bar's exclusive zone, so the
     * picture reaches underneath it. */
    zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    /* Empty input region: the wallpaper sits behind everything and must never
     * swallow pointer events meant for the desktop. */
    struct wl_region *region = wl_compositor_create_region(g_wl.compositor);
    if (region) {
        wl_surface_set_input_region(surf, region);
        wl_region_destroy(region);
    }
    wl_surface_commit(surf);
}

static void
output_bg_surface_create_all(void)
{
    for (int i = 0; i < g_n_outputs; i++)
        output_bg_surface_create(g_outputs[i]);
}

static void
output_bg_surface_destroy(struct output_entry *o)
{
    if (o->bg_frame_cb) { wl_callback_destroy(o->bg_frame_cb); o->bg_frame_cb = NULL; }
    o->bg_frame_pending = 0;
    if (o->bg_layer) { zwlr_layer_surface_v1_destroy(o->bg_layer); o->bg_layer = NULL; }
    if (o->bg_surface) { wl_surface_destroy(o->bg_surface); o->bg_surface = NULL; }
    if (o->bg_cr) { cairo_destroy(o->bg_cr); o->bg_cr = NULL; }
    SURFACE_CLEAR(o->bg_cairo);
    shm_pool_cleanup(&o->bg_pool);
    o->bg_configured = 0;
    o->bg_width = o->bg_height = o->bg_scale = 0;
}

static void
output_bg_surface_destroy_all(void)
{
    for (int i = 0; i < g_n_outputs; i++)
        output_bg_surface_destroy(g_outputs[i]);
}

/* ---------------------------------------------------------------------------
 * Built-in screenshot capture
 *
 * The Screenshot quick action used to shell out to slurp + grim.  This is the
 * native path: one overlay layer surface per output dims the desktop and lets
 * the pointer drag out a region, then wlr-screencopy grabs that output and the
 * selection is cropped and written as a PNG.  A click without a drag captures
 * the whole output; Escape or a non-left click cancels.
 *
 * The overlay must not appear in the captured frame.  Rather than racing the
 * compositor by unmapping it and hoping a fresh frame has been rendered, the
 * overlay is repainted fully transparent and the capture is started from its
 * frame callback: that callback means the transparent frame is on screen.
 * ------------------------------------------------------------------------- */

#define SHOT_DIM_ALPHA 0.45

struct shot_overlay {
    struct output_entry *out;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct shm_pool pool;
    cairo_surface_t *cairo;
    cairo_t *cr;
    int configured;
    int width, height, scale;
    struct wl_callback *frame_cb;
    int frame_pending;
    int dirty;
};

struct shot_capture {
    struct zwlr_screencopy_frame_v1 *frame;
    struct shm_pool pool;
    int width, height, stride;
    uint32_t format;
    int y_invert;
    int crop_x, crop_y, crop_w, crop_h;
    char *path;
};

static struct {
    int active;
    int dragging;
    int capturing;
    int capture_started;
    struct shot_capture *capture;  /* in-flight capture, if any */
    struct shot_overlay *overlays[MAX_OUTPUTS];
    int n_overlays;
    struct shot_overlay *sel;
    double x0, y0, x1, y1;
    int crop_x, crop_y, crop_w, crop_h;
} g_shot;

static void shot_overlay_render(struct shot_overlay *ov);
static void shot_capture_start(void);
static void shot_capture_free(struct shot_capture *cap);

static void
shot_overlay_destroy(struct shot_overlay *ov)
{
    for (int i = 0; i < g_shot.n_overlays; i++) {
        if (g_shot.overlays[i] != ov) continue;
        memmove(&g_shot.overlays[i], &g_shot.overlays[i + 1],
                (size_t)(g_shot.n_overlays - i - 1) * sizeof(g_shot.overlays[0]));
        g_shot.n_overlays--;
        break;
    }
    if (g_shot.sel == ov) g_shot.sel = NULL;
    if (ov->frame_cb) { wl_callback_destroy(ov->frame_cb); ov->frame_cb = NULL; }
    if (ov->layer) { zwlr_layer_surface_v1_destroy(ov->layer); ov->layer = NULL; }
    if (ov->surface) { wl_surface_destroy(ov->surface); ov->surface = NULL; }
    if (ov->cr) { cairo_destroy(ov->cr); ov->cr = NULL; }
    SURFACE_CLEAR(ov->cairo);
    shm_pool_cleanup(&ov->pool);
    free(ov);
}

static void
shot_end(void)
{
    /* Abort an in-flight capture first: it is only reachable through
     * its frame listener, so without this its completion handler would
     * run later and tear down whatever session replaced this one. */
    if (g_shot.capture) {
        struct shot_capture *cap = g_shot.capture;
        g_shot.capture = NULL;
        shot_capture_free(cap);
    }
    while (g_shot.n_overlays > 0)
        shot_overlay_destroy(g_shot.overlays[g_shot.n_overlays - 1]);
    memset(&g_shot, 0, sizeof(g_shot));
    render_request();
}

static void
shot_cancel(void)
{
    if (g_shot.active)
        shot_end();
}

static void
shot_output_removed(struct output_entry *o)
{
    for (int i = g_shot.n_overlays - 1; i >= 0; i--) {
        if (g_shot.overlays[i]->out == o)
            shot_overlay_destroy(g_shot.overlays[i]);
    }
    if (g_shot.active && g_shot.n_overlays == 0)
        shot_end();
}

static int
shot_capture_save(struct shot_capture *cap)
{
    int x = cap->crop_x;
    int y = cap->crop_y;
    int w = cap->crop_w;
    int h = cap->crop_h;

    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    /* Origin beyond the capture (output resized since selection): the
     * edge clamps below would leave w/h positive and copy from outside
     * the pool. */
    if (x >= cap->width || y >= cap->height) return 0;
    if (x < cap->width && x + w > cap->width) w = cap->width - x;
    if (y < cap->height && y + h > cap->height) h = cap->height - y;
    if (w <= 0 || h <= 0) return 0;

    cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    if (cairo_surface_status(dst) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(dst);
        return 0;
    }
    cairo_surface_flush(dst);

    uint8_t *dd = cairo_image_surface_get_data(dst);
    const uint8_t *sd = cap->pool.data;
    if (!dd || !sd) {
        cairo_surface_destroy(dst);
        return 0;
    }

    /* wlroots' GLES2 renderer prefers DRM_FORMAT_ABGR8888, whose bytes are
     * R,G,B,A in memory; the XRGB/ARGB formats are B,G,R,A.  Cairo's RGB24
     * image surface is native-endian 0xXXRRGGBB, i.e. B,G,R,X on little
     * endian, so the ABGR case has to swap red and blue while copying. */
    int bgr = cap->format == WL_SHM_FORMAT_XRGB8888 ||
              cap->format == WL_SHM_FORMAT_ARGB8888;
    int ds = cairo_image_surface_get_stride(dst);
    for (int row = 0; row < h; row++) {
        int sy = cap->y_invert ? (cap->height - 1 - (y + row)) : (y + row);
        if (sy < 0 || sy >= cap->height) continue;
        const uint8_t *src = sd + (size_t)sy * (size_t)cap->stride +
                             (size_t)x * 4u;
        uint8_t *drow = dd + (size_t)row * (size_t)ds;
        if (bgr) {
            memcpy(drow, src, (size_t)w * 4u);
        } else {
            for (int col = 0; col < w; col++) {
                drow[0] = src[2];
                drow[1] = src[1];
                drow[2] = src[0];
                drow[3] = 0xFF;
                drow += 4;
                src += 4;
            }
        }
    }
    cairo_surface_mark_dirty(dst);
    cairo_status_t st = cairo_surface_write_to_png(dst, cap->path);
    cairo_surface_destroy(dst);
    return st == CAIRO_STATUS_SUCCESS;
}

static void
shot_capture_free(struct shot_capture *cap)
{
    if (g_shot.capture == cap) g_shot.capture = NULL;
    if (cap->frame) {
        zwlr_screencopy_frame_v1_destroy(cap->frame);
        cap->frame = NULL;
    }
    shm_pool_cleanup(&cap->pool);
    g_free(cap->path);
    free(cap);
}

static void
shot_capture_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                    uint32_t format, uint32_t width, uint32_t height,
                    uint32_t stride)
{
    struct shot_capture *cap = data;
    cap->width = (int)width;
    cap->height = (int)height;
    cap->stride = (int)stride;
    cap->format = format;

    size_t size = (size_t)stride * (size_t)height;
    if (width == 0 || height == 0 || size == 0 ||
        shm_pool_init(&cap->pool, size) < 0) {
        shot_capture_free(cap);
        notif_add("Screenshot", "jtlab", "Screenshot failed",
                  "Could not allocate the capture buffer.", 0);
        shot_end();
        return;
    }

    cap->pool.buffer = shm_pool_create_buffer(&cap->pool, (int)width,
                                              (int)height, (int)stride,
                                              format);
    if (!cap->pool.buffer) {
        shot_capture_free(cap);
        notif_add("Screenshot", "jtlab", "Screenshot failed",
                  "Could not create the capture buffer.", 0);
        shot_end();
        return;
    }
    zwlr_screencopy_frame_v1_copy(frame, cap->pool.buffer);
}

static void
shot_capture_flags(void *data, struct zwlr_screencopy_frame_v1 *frame,
                   uint32_t flags)
{
    (void)frame;
    struct shot_capture *cap = data;
    if (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT)
        cap->y_invert = 1;
}

static void
shot_capture_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                   uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec)
{
    (void)frame; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    struct shot_capture *cap = data;

    int ok = shot_capture_save(cap);
    char *path = cap->path ? g_strdup(cap->path) : NULL;
    shot_capture_free(cap);

    if (ok && path)
        notif_add("Screenshot", "jtlab", "Screenshot", path, 0);
    else
        notif_add("Screenshot", "jtlab", "Screenshot failed",
                  "Could not save the capture.", 0);
    g_free(path);
    shot_end();
}

static void
shot_capture_failed(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    (void)frame;
    struct shot_capture *cap = data;
    shot_capture_free(cap);
    notif_add("Screenshot", "jtlab", "Screenshot failed",
              "The compositor could not copy the output.", 0);
    shot_end();
}

static const struct zwlr_screencopy_frame_v1_listener shot_capture_listener = {
    .buffer = shot_capture_buffer,
    .flags = shot_capture_flags,
    .ready = shot_capture_ready,
    .failed = shot_capture_failed,
};

static void
shot_capture_start(void)
{
    if (g_shot.capture_started) return;
    g_shot.capture_started = 1;

    struct shot_overlay *ov = g_shot.sel;
    if (!ov || !ov->out || !ov->out->output || !g_wl.screencopy_mgr) {
        shot_end();
        return;
    }

    struct shot_capture *cap = calloc(1, sizeof(*cap));
    if (!cap) {
        shot_end();
        return;
    }
    cap->pool.fd = -1;
    cap->crop_x = g_shot.crop_x;
    cap->crop_y = g_shot.crop_y;
    cap->crop_w = g_shot.crop_w;
    cap->crop_h = g_shot.crop_h;

    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    char *dir = g_strdup_printf("%s/Screenshots", home);
    if (dir) {
        mkdir(dir, 0755);
        cap->path = g_strdup_printf("%s/screenshot-%lld.png", dir,
                                    (long long)time(NULL));
        g_free(dir);
    }
    if (!cap->path) {
        free(cap);
        shot_end();
        return;
    }

    cap->frame = zwlr_screencopy_manager_v1_capture_output(
        g_wl.screencopy_mgr, 0, ov->out->output);
    if (!cap->frame) {
        shot_capture_free(cap);
        shot_end();
        return;
    }
    zwlr_screencopy_frame_v1_add_listener(cap->frame, &shot_capture_listener, cap);
    g_shot.capture = cap;
    wl_display_flush(g_wl.display);
}

static int
shot_overlay_alloc(struct shot_overlay *ov, int width, int height, int scale)
{
    if (ov->cr) { cairo_destroy(ov->cr); ov->cr = NULL; }
    SURFACE_CLEAR(ov->cairo);
    ov->width = width;
    ov->height = height;
    ov->scale = scale;

    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32,
                                               width * scale);
    size_t size = (size_t)stride * (size_t)height * (size_t)scale;
    if (shm_pool_init(&ov->pool, size) < 0) return 0;
    pool_cairo_init(&ov->pool, &ov->cairo, &ov->cr,
                    width * scale, height * scale, stride, scale);
    return ov->cr != NULL;
}

static void
shot_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    struct shot_overlay *ov = data;
    if (ov->frame_cb == cb) ov->frame_cb = NULL;
    wl_callback_destroy(cb);
    ov->frame_pending = 0;

    if (ov->dirty) {
        ov->dirty = 0;
        shot_overlay_render(ov);
    }
    if (g_shot.capturing && !g_shot.capture_started &&
        ov == g_shot.sel && !ov->frame_pending)
        shot_capture_start();
}

static const struct wl_callback_listener shot_frame_listener = {
    .done = shot_frame_done,
};

/* Round a logical coordinate to a whole pixel.  The intermediate variable
 * keeps -Wbad-function-cast happy about converting lround()'s long. */
static int
shot_px(double v)
{
    long n = lround(v);
    return (int)n;
}

static void
shot_overlay_render(struct shot_overlay *ov)
{
    if (!ov->surface || !ov->cr || !ov->configured) return;
    if (ov->frame_pending) {
        ov->dirty = 1;
        return;
    }

    cairo_t *cr = ov->cr;

    cairo_save(cr);
    if (g_shot.capturing) {
        /* Transparent frame: the compositor composites the overlay away
         * before the screencopy request lands. */
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_restore(cr);
    } else {
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, SHOT_DIM_ALPHA);
        cairo_paint(cr);

        double sx = fmin(g_shot.x0, g_shot.x1);
        double sy = fmin(g_shot.y0, g_shot.y1);
        double sw = fabs(g_shot.x1 - g_shot.x0);
        double sh = fabs(g_shot.y1 - g_shot.y0);
        if (g_shot.sel == ov && sw > 0.5 && sh > 0.5) {
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
            cairo_rectangle(cr, sx, sy, sw, sh);
            cairo_fill(cr);

            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
            cairo_set_source_rgba(cr, COLOR(ACCENT_HEX), 1.0);
            cairo_set_line_width(cr, 1.0);
            cairo_rectangle(cr, sx + 0.5, sy + 0.5, sw - 1.0, sh - 1.0);
            cairo_stroke(cr);

            char label[64];
            snprintf(label, sizeof(label), "%d x %d",
                     shot_px(sw), shot_px(sh));
            cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 12.0);
            cairo_text_extents_t ext;
            cairo_text_extents(cr, label, &ext);
            double bw = ext.width + 12.0;
            double bh = ext.height + 8.0;
            double bx = sx + 4.0;
            double by = sy + 4.0;
            if (by + bh > (double)ov->height - 4.0) by = sy - bh - 4.0;
            if (bx + bw > (double)ov->width - 4.0) bx = (double)ov->width - bw - 4.0;
            if (bx < 4.0) bx = 4.0;
            if (by < 4.0) by = 4.0;
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.7);
            cairo_rectangle(cr, bx, by, bw, bh);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, COLOR(ACCENT_HEX), 1.0);
            cairo_move_to(cr, bx + 6.0, by + 4.0 + ext.height);
            cairo_show_text(cr, label);
        }
        cairo_restore(cr);
    }

    cairo_surface_flush(ov->cairo);
    struct surf_commit c = {
        .ready = 1,
        .surface = ov->surface,
        .pool = &ov->pool,
        .cairo = ov->cairo,
        .width = ov->width,
        .height = ov->height,
        .scale = ov->scale,
        .frame_cb = &ov->frame_cb,
        .frame_pending = &ov->frame_pending,
        .listener = &shot_frame_listener,
        .listener_data = ov,
    };
    surf_commit(&c);
}

static void
shot_layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                     uint32_t serial, uint32_t width, uint32_t height)
{
    struct shot_overlay *ov = data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    if (!ov->surface || width == 0 || height == 0) return;

    int scale = ov->out && ov->out->scale > 0 ? ov->out->scale : 1;
    if (!ov->cr || (int)width != ov->width || (int)height != ov->height ||
        scale != ov->scale) {
        if (!shot_overlay_alloc(ov, (int)width, (int)height, scale)) return;
    }
    ov->configured = 1;
    shot_overlay_render(ov);
}

static void
shot_layer_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    (void)surface;
    shot_overlay_destroy(data);
    if (g_shot.active && g_shot.n_overlays == 0)
        shot_end();
}

static const struct zwlr_layer_surface_v1_listener shot_layer_listener = {
    .configure = shot_layer_configure,
    .closed = shot_layer_closed,
};

static void
shot_overlay_create(struct output_entry *o)
{
    if (!g_wl.compositor || !g_wl.layer_shell || !o->output) return;
    if (g_shot.n_overlays >= MAX_OUTPUTS) return;

    struct shot_overlay *ov = calloc(1, sizeof(*ov));
    if (!ov) return;
    ov->pool.fd = -1;
    ov->out = o;

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) { free(ov); return; }
    struct zwlr_layer_surface_v1 *ls =
        zwlr_layer_shell_v1_get_layer_surface(g_wl.layer_shell, surf, o->output,
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "jtlab-screenshot");
    if (!ls) { wl_surface_destroy(surf); free(ov); return; }

    ov->surface = surf;
    ov->layer = ls;
    g_shot.overlays[g_shot.n_overlays++] = ov;
    zwlr_layer_surface_v1_add_listener(ls, &shot_layer_listener, ov);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    zwlr_layer_surface_v1_set_size(ls, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    wl_surface_commit(surf);
}

static void
shot_begin(void)
{
    if (g_shot.active) return;
    if (!g_wl.screencopy_mgr) {
        notif_add("Screenshot", "jtlab", "Screenshot failed",
                  "The compositor does not support wlr-screencopy.", 0);
        return;
    }

    memset(&g_shot, 0, sizeof(g_shot));
    g_shot.active = 1;
    for (int i = 0; i < g_n_outputs; i++)
        shot_overlay_create(g_outputs[i]);

    if (g_shot.n_overlays == 0) {
        shot_end();
        notif_add("Screenshot", "jtlab", "Screenshot failed",
                  "No outputs available to capture.", 0);
    }
}

static struct shot_overlay *
shot_overlay_at(struct wl_surface *surface)
{
    if (!surface) return NULL;
    for (int i = 0; i < g_shot.n_overlays; i++) {
        if (g_shot.overlays[i]->surface == surface)
            return g_shot.overlays[i];
    }
    return NULL;
}

static void
shot_finish(void)
{
    struct shot_overlay *ov = g_shot.sel;
    if (!ov || !ov->configured || !ov->out || !ov->out->output) {
        shot_end();
        return;
    }

    double sx = fmin(g_shot.x0, g_shot.x1);
    double sy = fmin(g_shot.y0, g_shot.y1);
    double sw = fabs(g_shot.x1 - g_shot.x0);
    double sh = fabs(g_shot.y1 - g_shot.y0);
    if (sw < 2.0 || sh < 2.0) {
        sx = 0.0;
        sy = 0.0;
        sw = (double)ov->width;
        sh = (double)ov->height;
    }

    int scale = ov->scale > 0 ? ov->scale : 1;
    g_shot.crop_x = shot_px(sx * (double)scale);
    g_shot.crop_y = shot_px(sy * (double)scale);
    g_shot.crop_w = shot_px(sw * (double)scale);
    g_shot.crop_h = shot_px(sh * (double)scale);
    g_shot.capturing = 1;

    shot_overlay_render(ov);
    if (!ov->frame_pending)
        shot_capture_start();
}

static int
shot_handle_button(uint32_t button, uint32_t state)
{
    if (!g_shot.active) return 0;
    if (g_shot.capturing) return 1;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (button != BTN_LEFT) {
            shot_cancel();
            return 1;
        }
        struct shot_overlay *ov = shot_overlay_at(g_pointer.enter_surface);
        if (!ov) return 1;
        g_shot.sel = ov;
        g_shot.dragging = 1;
        g_shot.x0 = clampd(g_pointer.x, 0.0, (double)ov->width);
        g_shot.y0 = clampd(g_pointer.y, 0.0, (double)ov->height);
        g_shot.x1 = g_shot.x0;
        g_shot.y1 = g_shot.y0;
        shot_overlay_render(ov);
        return 1;
    }

    if (button != BTN_LEFT) return 1;
    if (!g_shot.dragging) return 1;
    g_shot.dragging = 0;
    shot_finish();
    return 1;
}

static int
shot_handle_motion(void)
{
    if (!g_shot.active || !g_shot.dragging || g_shot.capturing) return 0;

    struct shot_overlay *ov = g_shot.sel;
    if (!ov || g_pointer.enter_surface != ov->surface) return 1;
    g_shot.x1 = clampd(g_pointer.x, 0.0, (double)ov->width);
    g_shot.y1 = clampd(g_pointer.y, 0.0, (double)ov->height);
    shot_overlay_render(ov);
    return 1;
}

static char *
wlp_state_path(void)
{
    static char path[512];
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(path, sizeof(path), "%s/.cache/wallpaper-browser/current.txt", home);
    return path;
}

static void
wlp_save_wallpaper(const char *path)
{
    const char *sp = wlp_state_path();
    mkdir_p_parents(sp);
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s.tmp", sp);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d\n%s\n", g_wlp.enabled, path);
    if (fclose(f) != 0) {
        unlink(tmp);
        return;
    }
    rename(tmp, sp);
}

static void
wlp_set_wallpaper_bg(const char *path)
{
    if (!path || !path[0]) return;
    /* Drop the previous full-resolution decode before allocating a new one,
     * so two wallpapers are never resident at the same time. */
    if (g_wlp.wall_image) {
        cairo_surface_destroy(g_wlp.wall_image);
        g_wlp.wall_image = NULL;
        heap_return_pages();
    }
    g_wlp.wall_image_path[0] = '\0';
    g_wlp.wall_image_mtime = 0;

    /* Reuse each output's rendered cache where possible. A miss decodes the
     * source once for all misses in this call and immediately stores the
     * per-output result, so a later monitor with the same geometry can skip
     * the decode entirely. */
    cairo_surface_t *img = NULL;
    for (int i = 0; i < g_n_outputs; i++) {
        struct output_entry *o = g_outputs[i];
        if (!o->bg_configured) continue;
        if (bg_paint_from_cache(o, path))
            continue;
        if (!img)
            img = bg_image_load(path);
        bg_paint_output(o, img);
        bg_cache_save(o, path);
    }
    g_wlp.wall_image = img;
}

static void
wlp_set_wallpaper(const char *path)
{
    strncpy(g_wlp.cur_wallpaper, path, sizeof(g_wlp.cur_wallpaper) - 1);
    g_wlp.cur_wallpaper[sizeof(g_wlp.cur_wallpaper) - 1] = '\0';
    wlp_set_wallpaper_bg(path);
}

static double
theme_clamp_double(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static double
theme_rgb_hue(double r, double g, double b, double max, double min)
{
    double d = max - min;
    if (d <= 0.0)
        return 0.0;
    double h;
    if (max <= r)
        h = fmod((g - b) / d, 6.0);
    else if (max <= g)
        h = (b - r) / d + 2.0;
    else
        h = (r - g) / d + 4.0;
    h *= 60.0;
    if (h < 0.0)
        h += 360.0;
    return h;
}

static unsigned
theme_hsl_to_rgb(double h, double s, double l)
{
    double c = (1.0 - fabs(2.0 * l - 1.0)) * s;
    double hp = h / 60.0;
    double x = c * (1.0 - fabs(fmod(hp, 2.0) - 1.0));
    double r1 = 0.0, g1 = 0.0, b1 = 0.0;
    if (hp < 1.0)      { r1 = c; g1 = x; }
    else if (hp < 2.0) { r1 = x; g1 = c; }
    else if (hp < 3.0) { g1 = c; b1 = x; }
    else if (hp < 4.0) { g1 = x; b1 = c; }
    else if (hp < 5.0) { r1 = x; b1 = c; }
    else               { r1 = c; b1 = x; }
    double m = l - c / 2.0;
    int r = theme_clamp_channel((int)lround((r1 + m) * 255.0));
    int g = theme_clamp_channel((int)lround((g1 + m) * 255.0));
    int b = theme_clamp_channel((int)lround((b1 + m) * 255.0));
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* Pick a representative, UI-friendly accent from the wallpaper. A saturation-
 * weighted hue histogram finds the dominant colored region; the winning hue
 * is then rebuilt at a fixed lightness so the bar remains legible on its dark
 * background regardless of how dark or washed-out the image is. */
#define THEME_SAMPLE 64
#define THEME_HUE_BINS 36

struct theme_hsv {
    double h, s, v;
};

/* Decode one sample pixel into HSV, skipping transparent and washed-out tones
 * so both histogram passes agree on what counts. */
static int
theme_pixel_hsv(const unsigned char *p, struct theme_hsv *out)
{
    unsigned px;
    memcpy(&px, p, sizeof(px));
    if ((px >> 24) < 128)
        return 0;
    double r = ((px >> 16) & 0xFF) / 255.0;
    double g = ((px >> 8) & 0xFF) / 255.0;
    double b = (px & 0xFF) / 255.0;
    double max = fmax(r, fmax(g, b));
    double min = fmin(r, fmin(g, b));
    double v = max;
    double s = max > 0.0 ? (max - min) / max : 0.0;
    if (v < 0.08 || v > 0.96 || s < 0.08)
        return 0;
    out->h = theme_rgb_hue(r, g, b, max, min);
    out->s = s;
    out->v = v;
    return 1;
}

static int
theme_accent_from_surface(cairo_surface_t *wall, unsigned *out)
{
    if (!wall)
        return 0;
    int w = cairo_image_surface_get_width(wall);
    int h = cairo_image_surface_get_height(wall);
    if (w <= 0 || h <= 0)
        return 0;

    cairo_surface_t *sample =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                   THEME_SAMPLE, THEME_SAMPLE);
    if (cairo_surface_status(sample) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sample);
        return 0;
    }
    cairo_t *cr = cairo_create(sample);
    cairo_scale(cr, (double)THEME_SAMPLE / w, (double)THEME_SAMPLE / h);
    cairo_set_source_surface(cr, wall, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(sample);

    unsigned char *data = cairo_image_surface_get_data(sample);
    int stride = cairo_image_surface_get_stride(sample);
    double hist[THEME_HUE_BINS] = { 0 };
    double total = 0.0;

    for (int y = 0; y < THEME_SAMPLE; y++) {
        for (int x = 0; x < THEME_SAMPLE; x++) {
            struct theme_hsv c;
            if (!theme_pixel_hsv(data + y * stride + x * 4, &c))
                continue;
            double mid = 1.0 - fabs(c.v - 0.55) / 0.60;
            if (mid < 0.15)
                mid = 0.15;
            double weight = (c.s * c.s + 0.02) * mid;
            int bin = (int)(c.h / (360.0 / THEME_HUE_BINS));
            if (bin < 0)
                bin = 0;
            if (bin >= THEME_HUE_BINS)
                bin = THEME_HUE_BINS - 1;
            hist[bin] += weight;
            total += weight;
        }
    }

    if (total < 0.001) {
        cairo_surface_destroy(sample);
        return 0;
    }

    int best = 0;
    for (int i = 1; i < THEME_HUE_BINS; i++) {
        if (hist[i] > hist[best])
            best = i;
    }
    double center = (best + 0.5) * (360.0 / THEME_HUE_BINS);

    double sum_w = 0.0, sum_s = 0.0, sum_v = 0.0;
    double sum_sin = 0.0, sum_cos = 0.0;
    for (int y = 0; y < THEME_SAMPLE; y++) {
        for (int x = 0; x < THEME_SAMPLE; x++) {
            struct theme_hsv c;
            if (!theme_pixel_hsv(data + y * stride + x * 4, &c))
                continue;
            double diff = fabs(c.h - center);
            if (diff > 180.0)
                diff = 360.0 - diff;
            if (diff > 180.0 / THEME_HUE_BINS)
                continue;
            double mid = 1.0 - fabs(c.v - 0.55) / 0.60;
            if (mid < 0.15)
                mid = 0.15;
            double weight = (c.s * c.s + 0.02) * mid;
            double rad = c.h * (M_PI / 180.0);
            sum_w += weight;
            sum_s += c.s * weight;
            sum_v += c.v * weight;
            sum_sin += sin(rad) * weight;
            sum_cos += cos(rad) * weight;
        }
    }

    if (sum_w <= 0.0) {
        cairo_surface_destroy(sample);
        return 0;
    }

    double hue = atan2(sum_sin, sum_cos) * (180.0 / M_PI);
    if (hue < 0.0)
        hue += 360.0;
    double avg_s = sum_s / sum_w;
    double avg_v = sum_v / sum_w;
    double sat = theme_clamp_double(avg_s * 1.15 + 0.20, 0.52, 0.82);
    double light = theme_clamp_double(0.54 + avg_v * 0.06, 0.54, 0.62);
    *out = theme_hsl_to_rgb(hue, sat, light);
    cairo_surface_destroy(sample);
    return 1;
}

static unsigned
theme_pick_wallpaper_accent(void)
{
    unsigned accent = ACCENT_HEX;
    if (g_wlp.enabled && g_wlp.cur_wallpaper[0]) {
        char apath[768];
        wlp_accent_cache_path(g_wlp.cur_wallpaper, apath, sizeof(apath));
        if (!wlp_cache_fresh(apath, g_wlp.cur_wallpaper) ||
            !wlp_accent_cache_read(apath, &accent)) {
            accent = ACCENT_HEX;
            cairo_surface_t *img = g_wlp.wall_image;
            cairo_surface_t *tmp = NULL;
            if (!img) {
                tmp = bg_image_load(g_wlp.cur_wallpaper);
                img = tmp;
            }
            if (img && theme_accent_from_surface(img, &accent))
                wlp_accent_cache_write(apath, accent);
            else
                accent = ACCENT_HEX;
            if (tmp) {
                cairo_surface_destroy(tmp);
                heap_return_pages();
            }
        }
    }
    if (g_wlp.wall_image) {
        cairo_surface_destroy(g_wlp.wall_image);
        g_wlp.wall_image = NULL;
        heap_return_pages();
    }
    return accent;
}

static void
theme_update_from_wallpaper(void)
{
    unsigned accent = theme_pick_wallpaper_accent();

    /* Rainbow mode owns the accent; a wallpaper change must not replace its
     * colour or broadcast a new accent to the companion apps. */
    if (rainbow_timer_id) {
        render_request();
        return;
    }
    theme_set_accent(accent);
    theme_update_open_apps();
    render_request();
}

static void
wlp_set_wallpaper_user(const char *path)
{
    g_wlp.enabled = 1;
    wlp_set_wallpaper(path);
    wlp_save_wallpaper(path);
    theme_update_from_wallpaper();
}

static void
wlp_load_wallpaper(void)
{
    FILE *f = fopen(wlp_state_path(), "r");
    if (!f) return;
    char flag[16], path[512];
    if (fgets(flag, sizeof(flag), f) && fgets(path, sizeof(path), f)) {
        char *nl = strchr(flag, '\n');
        if (nl) *nl = '\0';
        nl = strchr(path, '\n');
        if (nl) *nl = '\0';
        g_wlp.enabled = (flag[0] == '1');
        if (g_wlp.enabled && path[0] && access(path, R_OK) == 0) {
            wlp_set_wallpaper(path);
            theme_update_from_wallpaper();
        } else if (path[0]) {
            strncpy(g_wlp.cur_wallpaper, path, sizeof(g_wlp.cur_wallpaper) - 1);
            g_wlp.cur_wallpaper[sizeof(g_wlp.cur_wallpaper) - 1] = '\0';
        }
    }
    fclose(f);
}

#define WLP_TOGGLE_W 34
#define WLP_TOGGLE_H 18

static void
wlp_toggle_rect(double *rx, double *ry)
{
    *rx = g_wlp.x + g_wlp.w - MENU_PADDING - WLP_TOGGLE_W;
    *ry = g_wlp.y + (WALL_HEADER_H - WLP_TOGGLE_H) / 2.0;
}

static int
wlp_toggle_hit_test(double px, double py)
{
    if (!g_wlp.open) return 0;
    double rx, ry;
    wlp_toggle_rect(&rx, &ry);
    return in_rect(px, py, rx, ry, WLP_TOGGLE_W, WLP_TOGGLE_H);
}

static void
wlp_toggle_power(void)
{
    g_wlp.enabled = !g_wlp.enabled;
    if (g_wlp.enabled) {
        if (g_wlp.cur_wallpaper[0])
            wlp_set_wallpaper(g_wlp.cur_wallpaper);
    } else {
        /* Not a destroy: the surface stays mapped, just emptied, so flipping
         * the switch back on only has to repaint. */
        for (int i = 0; i < g_n_outputs; i++)
            bg_paint_output(g_outputs[i], NULL);
    }
    theme_update_from_wallpaper();
    wlp_save_wallpaper(g_wlp.cur_wallpaper);
    render_request();
}

static void
wlp_draw_power_toggle(cairo_t *cr)
{
    double rx, ry;
    wlp_toggle_rect(&rx, &ry);

    int on = g_wlp.enabled;
    int hover = g_wlp.hover_power;

    draw_toggle(cr, rx, ry, WLP_TOGGLE_W, WLP_TOGGLE_H, on, g_theme.accent, hover);
}

/* One shaped filename label per entry, in the shared Pango context like the
 * menu row labels: rebuilt only when the font generation changes. The draw
 * loop used to set text, width and ellipsize on the scratch layout for every
 * visible thumbnail on every frame. */
static void
wlp_name_layout_ensure(struct wall_entry *e, cairo_t *cr)
{
    if (e->name_layout && e->layout_gen == g_font_gen) {
        pango_cairo_update_layout(cr, e->name_layout);
        return;
    }
    if (!pango_ctx_get(cr)) return;
    g_clear_object(&e->name_layout);
    e->name_layout = pango_layout_new(g_pango_ctx);
    if (!e->name_layout) return;
    pango_cairo_update_layout(cr, e->name_layout);
    layout_set_font_size(e->name_layout, 11.0);
    pango_layout_set_text(e->name_layout, e->name, -1);
    pango_layout_set_ellipsize(e->name_layout, PANGO_ELLIPSIZE_END);
    pango_layout_set_width(e->name_layout, WALL_THUMB_W * PANGO_SCALE);
    e->layout_gen = g_font_gen;
}

static void
wlp_draw(cairo_t *cr, PangoLayout *pl)
{
    if (!g_wlp.open) return;

    /* Convert any staged pixbufs and repaint once for them. New thumbnails
     * are picked up by sys_tick's poll (which converts and requests one
     * render per batch) instead of forcing a full-panel redraw every vsync
     * while the loader runs -- that spin was the picker's dominant cost. */
    if (wlp_consume_staging() > 0)
        g_bar.fly_ps.needs_render = 1;

    double px = g_wlp.x;
    double py = g_wlp.y;
    double pw = g_wlp.w;
    double body_h = g_wlp.h;
    double r = 0;

    panel_begin(cr, px, py, pw, body_h, r, 0, 0.0);

    /* Header */
    {
        layout_set_font_size(pl, FONT_SIZE);
        pango_layout_set_text(pl, "Wallpapers", -1);
        int tw, th;
        pango_layout_get_pixel_size(pl, &tw, &th);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 1.0);
        cairo_move_to(cr, px + MENU_PADDING,
                      py + (WALL_HEADER_H - th) / 2.0);
        pango_cairo_show_layout(cr, pl);

        wlp_draw_power_toggle(cr);
    }

    /* Clip to content area */
    cairo_save(cr);
    cairo_rectangle(cr, px, py + WALL_HEADER_H, pw,
                    body_h - WALL_HEADER_H - MENU_PADDING);
    cairo_clip(cr);

    int cols = WALL_THUMB_COLS;
    int step = WALL_THUMB_H + WALL_LABEL_H + WALL_THUMB_GAP;
    double gx = px + MENU_PADDING;
    double gy = py + WALL_HEADER_H + MENU_PADDING - g_wlp.scroll;

    for (int i = 0; i < g_wlp.n_entries; i++) {
        int col = i % cols;
        int row = i / cols;
        double cx = gx + col * (WALL_THUMB_W + WALL_THUMB_GAP);
        double cy = gy + row * step;

        /* Skip if off-screen */
        if (cy + step < py + WALL_HEADER_H || cy > py + body_h)
            continue;

        int hover = (g_wlp.hover_idx == i);

        /* Thumbnail background */
        if (hover) {
            draw_hover_row(cr, cx, cy, WALL_THUMB_W, WALL_THUMB_H,
                           4, MENU_HOVER_A);
        }

        /* Thumbnail image */
        if (g_wlp.entries[i].thumb) {
            cairo_surface_t *ts = thumb_scaled(g_wlp.entries[i].thumb,
                                              WALL_THUMB_W, WALL_THUMB_H);
            int tw = cairo_image_surface_get_width(ts);
            int th = cairo_image_surface_get_height(ts);
            double dx = cx + (WALL_THUMB_W - tw) / 2.0;
            double dy = cy + (WALL_THUMB_H - th) / 2.0;
            cairo_save(cr);
            cairo_new_path(cr);
            rounded_rect(cr, cx, cy, WALL_THUMB_W, WALL_THUMB_H, 4);
            cairo_clip(cr);
            cairo_set_source_surface(cr, ts, dx, dy);
            cairo_paint(cr);
            cairo_restore(cr);
        } else {
            /* Placeholder */
            cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.15);
            cairo_new_path(cr);
            rounded_rect(cr, cx + 2, cy + 2, WALL_THUMB_W - 4, WALL_THUMB_H - 4, 4);
            cairo_fill(cr);
        }

        /* Thumbnail border */
        int active = (strcmp(g_wlp.cur_wallpaper, g_wlp.entries[i].path) == 0);
        if (active) {
            cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.9);
            cairo_set_line_width(cr, 2);
        } else {
            cairo_set_source_rgba(cr, COLOR(FG_HEX), hover ? 0.6 : 0.2);
            cairo_set_line_width(cr, 1);
        }
        cairo_new_path(cr);
        rounded_rect(cr, cx, cy, WALL_THUMB_W, WALL_THUMB_H, 4);
        cairo_stroke(cr);

        /* Filename label */
        {
            wlp_name_layout_ensure(&g_wlp.entries[i], cr);
            if (g_wlp.entries[i].name_layout) {
                cairo_set_source_rgba(cr, COLOR(FG_HEX), hover ? 1.0 : 0.7);
                cairo_move_to(cr, cx, cy + WALL_THUMB_H + 2);
                pango_cairo_show_layout(cr, g_wlp.entries[i].name_layout);
            }
        }
    }

    cairo_restore(cr);
    cairo_restore(cr);
}

static void
xml_escape_append(GString *s, const char *in)
{
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        switch (*p) {
        case '&': g_string_append(s, "&amp;"); break;
        case '<': g_string_append(s, "&lt;"); break;
        case '>': g_string_append(s, "&gt;"); break;
        default: g_string_append_c(s, (gchar)*p); break;
        }
    }
}

static void
notif_entry_layouts_drop(struct notif_entry *e)
{
    g_clear_object(&e->title_layout);
    g_clear_object(&e->body_layout);
    g_clear_object(&e->time_layout);
    e->title_h = e->title_h_full = 0;
    e->body_h = e->body_h_full = 0;
    e->expandable = 0;
    e->applied_expanded = 0;
    /* e->expanded survives: dropping cached text (font/width change) must
     * not collapse a card the user expanded. New text resets it in
     * notif_add. */
    e->time_w = e->time_h = 0;
    e->layout_gen = 0;
    e->layout_text_w = 0;
}

static void
notif_layouts_drop_all(void)
{
    for (int i = 0; i < g_n_notifs; i++)
        notif_entry_layouts_drop(&g_notifs[i]);
}

/* Put the layouts in their collapsed or expanded form, matching the
 * heights measured in notif_entry_layouts_ensure. Collapsed: title
 * ellipsized to one line (the old behaviour), body ellipsized to
 * NOTIF_EXPAND_LINES lines via a negative (line-count) height. Expanded:
 * no ellipsizing, text wraps in full. Only called from the layout build
 * and when e->expanded has just been toggled, so the per-frame draw path
 * never re-shapes for it. */
static void
notif_entry_apply_expanded(struct notif_entry *e)
{
    if (e->title_layout) {
        pango_layout_set_wrap(e->title_layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_ellipsize(e->title_layout,
            e->expanded ? PANGO_ELLIPSIZE_NONE : PANGO_ELLIPSIZE_END);
        pango_layout_set_height(e->title_layout, -1);
    }
    if (e->body_layout) {
        pango_layout_set_wrap(e->body_layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_ellipsize(e->body_layout,
            e->expanded ? PANGO_ELLIPSIZE_NONE : PANGO_ELLIPSIZE_END);
        pango_layout_set_height(e->body_layout,
            e->expanded ? -1 : -NOTIF_EXPAND_LINES);
    }
    e->applied_expanded = e->expanded;
}

/* Build (or reuse) this entry's shaped row text. The layouts live in the
 * shared Pango context; update_layout rebinds them to the current cairo
 * context each draw (cheap -- no re-shaping). Title and body are at
 * clock_font() size, measured both collapsed (ellipsized) and in full
 * (wrapped) so the card can size itself and expand on demand; time at
 * clock_font(). */
static void
notif_entry_layouts_ensure(struct notif_entry *e, cairo_t *cr)
{
    int text_w = (int)g_npop.text_w;
    if (e->title_layout && e->layout_gen == g_font_gen &&
        e->layout_text_w == text_w) {
        pango_cairo_update_layout(cr, e->title_layout);
        if (e->body_layout)
            pango_cairo_update_layout(cr, e->body_layout);
        if (e->time_layout)
            pango_cairo_update_layout(cr, e->time_layout);
        /* The card was toggled since these were shaped: re-apply the
         * ellipsize form only, the cached heights already cover both. */
        if (e->applied_expanded != e->expanded)
            notif_entry_apply_expanded(e);
        return;
    }

    if (!pango_ctx_get(cr)) return;

    notif_entry_layouts_drop(e);
    e->title_layout = pango_layout_new(g_pango_ctx);
    e->body_layout = pango_layout_new(g_pango_ctx);
    e->time_layout = pango_layout_new(g_pango_ctx);
    if (!e->title_layout || !e->body_layout || !e->time_layout) {
        notif_entry_layouts_drop(e);
        return;
    }
    pango_cairo_update_layout(cr, e->title_layout);
    pango_cairo_update_layout(cr, e->body_layout);
    pango_cairo_update_layout(cr, e->time_layout);

    pango_layout_set_font_description(e->title_layout, clock_font());
    GString *t = g_string_new("<b>");
    xml_escape_append(t, e->summary[0] ? e->summary : e->app_name);
    g_string_append(t, "</b>");
    pango_layout_set_markup(e->title_layout, t->str, -1);
    g_string_free(t, TRUE);
    pango_layout_set_width(e->title_layout, text_w * PANGO_SCALE);
    /* Measure the title in full first (wrapped, no ellipsizing); the
     * collapsed measurement below restores the one-line ellipsized form.
     * Anything past one line makes the card expandable. */
    pango_layout_set_wrap(e->title_layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(e->title_layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_get_pixel_size(e->title_layout, NULL, &e->title_h_full);
    int title_lines = pango_layout_get_line_count(e->title_layout);

    int body_lines = 0;
    if (e->body[0]) {
        pango_layout_set_font_description(e->body_layout, clock_font());
        pango_layout_set_text(e->body_layout, e->body, -1);
        pango_layout_set_width(e->body_layout, text_w * PANGO_SCALE);
        /* WORD_CHAR so long words/URLs break at the column edge instead
         * of running over the time/trash end of the card. */
        pango_layout_set_wrap(e->body_layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_ellipsize(e->body_layout, PANGO_ELLIPSIZE_NONE);
        pango_layout_get_pixel_size(e->body_layout, NULL, &e->body_h_full);
        body_lines = pango_layout_get_line_count(e->body_layout);
    } else {
        g_clear_object(&e->body_layout);
    }
    e->expandable = (title_lines > 1 ||
                     body_lines > NOTIF_EXPAND_LINES);

    /* Collapsed heights: title ellipsized to one line, body to
     * NOTIF_EXPAND_LINES lines. notif_entry_apply_expanded below then
     * flips to the expanded form when the card is expanded. */
    pango_layout_set_ellipsize(e->title_layout, PANGO_ELLIPSIZE_END);
    pango_layout_get_pixel_size(e->title_layout, NULL, &e->title_h);
    if (e->body_layout) {
        pango_layout_set_ellipsize(e->body_layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_height(e->body_layout, -NOTIF_EXPAND_LINES);
        pango_layout_get_pixel_size(e->body_layout, NULL, &e->body_h);
    }

    char ts[16];
    struct tm tmv;
    time_t tt = (time_t)(e->ts_ms / 1000);
    localtime_r(&tt, &tmv);
    strftime(ts, sizeof(ts), "%I:%M %p", &tmv);
    pango_layout_set_font_description(e->time_layout, clock_font());
    pango_layout_set_text(e->time_layout, ts, -1);
    pango_layout_get_pixel_size(e->time_layout, &e->time_w, &e->time_h);

    notif_entry_apply_expanded(e);
    e->layout_gen = g_font_gen;
    e->layout_text_w = text_w;
}

/* Shape one entry's layouts now, off the panel-open path: at startup
 * for everything restored from the store, and in notif_add for each
 * arrival. The layouts then live in the entry exactly as if the
 * first draw had built them (same font/width keys), so opening the
 * panel only blits. Needs a current text_w, hence the recalc --
 * panel width is fixed, so this is the same value the draw path
 * will compute. Main thread only. */
static void
notif_entry_layouts_warm(struct notif_entry *e)
{
    if (!e) return;
    notifpop_recalc_layout();
    cairo_surface_t *surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surf);
    if (cr && cairo_status(cr) == CAIRO_STATUS_SUCCESS)
        notif_entry_layouts_ensure(e, cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

static void
notif_layouts_warm_all(void)
{
    for (int i = 0; i < g_n_notifs; i++)
        notif_entry_layouts_warm(&g_notifs[i]);
}

static void
notif_draw_row(cairo_t *cr, int row, double ry)
{
    struct notif_entry *e = &g_notifs[g_n_notifs - 1 - row];
    double row_w = g_npop.rows_w;
    double box_y = ry + NOTIF_BOX_GAP / 2.0;

    /* Title/body/time come from the entry's cached layouts -- shaped once,
     * then blitted (text-show only) on every following frame. Shape first,
     * so the card height below keys on the measured text. */
    notif_entry_layouts_ensure(e, cr);
    double row_h = notif_entry_row_h(e);
    double box_h = row_h - NOTIF_BOX_GAP;
    int title_h = e->expanded ? e->title_h_full : e->title_h;

    cairo_set_source_rgba(cr, COLOR(NOTIF_BOX_HEX), NOTIF_BOX_A);
    rounded_rect(cr, g_npop.rows_x, box_y, row_w, box_h, 6);
    cairo_fill(cr);

    if (g_npop.hover_row == row) {
        draw_hover_row(cr, g_npop.rows_x, box_y, row_w, box_h,
                       6, MENU_HOVER_A * 0.5);
    }

    if (e->title_layout) {
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.95);
        cairo_move_to(cr, g_npop.text_x, box_y + NOTIF_TEXT_PAD_Y);
        pango_cairo_show_layout(cr, e->title_layout);
    }
    if (e->body_layout) {
        cairo_move_to(cr, g_npop.text_x,
                      box_y + NOTIF_TEXT_PAD_Y + title_h +
                      NOTIF_LINE_SPACING);
        pango_cairo_show_layout(cr, e->body_layout);
    }
    if (e->time_layout) {
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.85);
        cairo_move_to(cr, g_npop.time_right - e->time_w,
                      ry + row_h / 2.0 - e->time_h / 2.0);
        pango_cairo_show_layout(cr, e->time_layout);
    }

    /* Expand/collapse arrow under the text (only when the full message
     * does not fit the collapsed form). Down = collapsed, up = expanded. */
    if (e->expandable) {
        double bx, by;
        notif_expand_box(row, ry, &bx, &by);
        double ecx = bx + NOTIF_EXPAND_W / 2.0;
        double ecy = by + NOTIF_EXPAND_H / 2.0;
        int eover = g_npop.hover_expand && g_npop.hover_row == row;
        if (eover)
            draw_hover_circle(cr, ecx, ecy, 10, 4);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), eover ? 1.0 : 0.6);
        cairo_set_line_width(cr, WS_ICON_LW);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_new_path(cr);
        if (e->expanded) {
            cairo_move_to(cr, ecx - 5, ecy + 3);
            cairo_line_to(cr, ecx, ecy - 3);
            cairo_line_to(cr, ecx + 5, ecy + 3);
        } else {
            cairo_move_to(cr, ecx - 5, ecy - 3);
            cairo_line_to(cr, ecx, ecy + 3);
            cairo_line_to(cr, ecx + 5, ecy - 3);
        }
        cairo_stroke(cr);
    }

    double tcx = g_npop.trash_cx;
    double tcy = ry + row_h / 2.0;
    int over = g_npop.hover_trash && g_npop.hover_row == row;
    if (over)
        draw_hover_circle(cr, tcx, tcy, NOTIF_TRASH_ICON, 4);
    cairo_set_source_rgba(cr, COLOR(FG_HEX), over ? 1.0 : 0.6);
    cairo_set_line_width(cr, WS_ICON_LW);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double s = NOTIF_TRASH_ICON;
    double cx = tcx;
    double cy = tcy;

    cairo_move_to(cr, cx - s * 0.13, cy - s * 0.30);
    cairo_line_to(cr, cx - s * 0.13, cy - s * 0.42);
    cairo_line_to(cr, cx + s * 0.13, cy - s * 0.42);
    cairo_line_to(cr, cx + s * 0.13, cy - s * 0.30);

    cairo_move_to(cr, cx - s * 0.50, cy - s * 0.30);
    cairo_line_to(cr, cx + s * 0.50, cy - s * 0.30);

    cairo_move_to(cr, cx - s * 0.46, cy - s * 0.22);
    cairo_line_to(cr, cx + s * 0.46, cy - s * 0.22);
    cairo_line_to(cr, cx + s * 0.32, cy + s * 0.46);
    cairo_line_to(cr, cx - s * 0.32, cy + s * 0.46);
    cairo_close_path(cr);

    cairo_move_to(cr, cx - s * 0.16, cy - s * 0.18);
    cairo_line_to(cr, cx - s * 0.16, cy + s * 0.40);
    cairo_move_to(cr, cx + s * 0.16, cy - s * 0.18);
    cairo_line_to(cr, cx + s * 0.16, cy + s * 0.40);
    cairo_stroke(cr);
}

static void
notif_method_call(GDBusConnection *connection, const char *sender,
                  const char *object_path, const char *interface_name,
                  const char *method_name, GVariant *parameters,
                  GDBusMethodInvocation *invocation, gpointer user_data)
{
    (void)connection; (void)sender; (void)object_path;
    (void)interface_name; (void)user_data;

    if (strcmp(method_name, "Notify") == 0) {
        const char *app_name = "", *app_icon = "", *summary = "", *body = "";
        const char **actions = NULL;
        uint32_t replaces_id = 0;
        GVariant *hints = NULL;
        int timeout = -1;
        if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(susssasa{sv}i)"))) {
            g_variant_get(parameters, "(&su&s&s&s^a&s@a{sv}i)",
                          &app_name, &replaces_id, &app_icon, &summary, &body,
                          &actions, &hints, &timeout);
        }

        char app_id[128] = "";
        if (hints) {
            GVariant *de = g_variant_lookup_value(hints, "desktop-entry",
                                                  G_VARIANT_TYPE_STRING);
            if (de) {
                const char *s = g_variant_get_string(de, NULL);
                if (s) g_strlcpy(app_id, s, sizeof(app_id));
                g_variant_unref(de);
            }
            g_variant_unref(hints);
        }
        char default_action[64] = "";
        if (actions) {
            /* actions is a NULL-terminated (key, label) pair array. Keep the
             * default key: clicking the row replays it via ActionInvoked. */
            for (int i = 0; actions[i] && actions[i + 1]; i += 2) {
                if (strcmp(actions[i], "default") == 0) {
                    g_strlcpy(default_action, actions[i],
                              sizeof(default_action));
                    break;
                }
            }
        }
        g_free(actions);
        if (!app_id[0] && app_name[0]) {
            for (int i = 0; i < g_app.n_apps; i++) {
                if (g_strcmp0(g_app.apps[i].name, app_name) == 0) {
                    g_strlcpy(app_id, g_app.apps[i].desktop_id
                                          ? g_app.apps[i].desktop_id : "",
                              sizeof(app_id));
                    break;
                }
            }
        }

        uint32_t id = notif_add(app_name, app_id, summary, body, replaces_id);
        notif_set_default_action(id, default_action);
        g_dbus_method_invocation_return_value(invocation,
                                              g_variant_new("(u)", id));
    } else if (strcmp(method_name, "CloseNotification") == 0) {
        uint32_t id = 0;
        g_variant_get(parameters, "(u)", &id);
        notif_remove_by_id(id, 3);
        g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (strcmp(method_name, "GetCapabilities") == 0) {
        GVariantBuilder rb;
        g_variant_builder_init(&rb, G_VARIANT_TYPE("(as)"));
        g_variant_builder_open(&rb, G_VARIANT_TYPE("as"));
        g_variant_builder_add(&rb, "s", "body");
        g_variant_builder_add(&rb, "s", "persistence");
        g_variant_builder_add(&rb, "s", "actions");
        g_variant_builder_close(&rb);
        g_dbus_method_invocation_return_value(invocation,
                                              g_variant_builder_end(&rb));
    } else if (strcmp(method_name, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(ssss)", "jtlab", "jtlab", "1.0", "1.2"));
    } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s", method_name);
    }
}

static const GDBusInterfaceVTable notif_vtable = {
    .method_call = notif_method_call,
};

static const char notif_xml[] =
    "<node>"
    "<interface name='org.freedesktop.Notifications'>"
    "<method name='GetCapabilities'>"
    "<arg type='as' name='capabilities' direction='out'/>"
    "</method>"
    "<method name='Notify'>"
    "<arg type='s' name='app_name' direction='in'/>"
    "<arg type='u' name='replaces_id' direction='in'/>"
    "<arg type='s' name='app_icon' direction='in'/>"
    "<arg type='s' name='summary' direction='in'/>"
    "<arg type='s' name='body' direction='in'/>"
    "<arg type='as' name='actions' direction='in'/>"
    "<arg type='a{sv}' name='hints' direction='in'/>"
    "<arg type='i' name='expire_timeout' direction='in'/>"
    "<arg type='u' name='id' direction='out'/>"
    "</method>"
    "<method name='CloseNotification'>"
    "<arg type='u' name='id' direction='in'/>"
    "</method>"
    "<method name='GetServerInformation'>"
    "<arg type='s' name='name' direction='out'/>"
    "<arg type='s' name='vendor' direction='out'/>"
    "<arg type='s' name='version' direction='out'/>"
    "<arg type='s' name='spec_version' direction='out'/>"
    "</method>"
    "<signal name='NotificationClosed'>"
    "<arg type='u' name='id'/>"
    "<arg type='u' name='reason'/>"
    "</signal>"
    "<signal name='ActionInvoked'>"
    "<arg type='u' name='id'/>"
    "<arg type='s' name='action_key'/>"
    "</signal>"
    "</interface>"
    "</node>";

static void
notif_dbus_init(void)
{
    if (g_sni.notif_owner || !g_sni.dbus_conn) return;
    notif_store_load();
    GError *err = NULL;
    g_sni.notif_node = g_dbus_node_info_new_for_xml(notif_xml, &err);
    if (!g_sni.notif_node) {
        g_clear_error(&err);
        return;
    }
    g_sni.notif_obj_reg = g_dbus_connection_register_object(g_sni.dbus_conn,
        "/org/freedesktop/Notifications",
        g_sni.notif_node->interfaces[0], &notif_vtable, NULL, NULL, &err);
    g_clear_error(&err);
    g_sni.notif_owner = g_bus_own_name_on_connection(g_sni.dbus_conn,
        "org.freedesktop.Notifications",
        G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT |
        G_BUS_NAME_OWNER_FLAGS_REPLACE,
        NULL, NULL, NULL, NULL);
}

static void
notif_shutdown(void)
{
    if (g_sni.notif_owner) {
        g_bus_unown_name(g_sni.notif_owner);
        g_sni.notif_owner = 0;
    }
    if (g_sni.dbus_conn && g_sni.notif_obj_reg) {
        g_dbus_connection_unregister_object(g_sni.dbus_conn,
                                            g_sni.notif_obj_reg);
        g_sni.notif_obj_reg = 0;
    }
    if (g_sni.notif_node) {
        g_dbus_node_info_unref(g_sni.notif_node);
        g_sni.notif_node = NULL;
    }
}

static void
rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_arc(cr, x + w - r, y + r, r, -M_PI_2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI_2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, -M_PI_2);
    cairo_close_path(cr);
}

/* An on/off pill: border, tinted fill, knob. Both toggles share the off tint;
 * the lit color is passed in per call site so both follow the wallpaper
 * accent. */
static void
draw_toggle(cairo_t *cr, double x, double y, double w, double h, int on,
            unsigned on_hex, int hover)
{
    cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA);
    cairo_set_line_width(cr, 1);
    cairo_new_path(cr);
    rounded_rect(cr, x, y, w, h, h / 2.0);
    cairo_stroke(cr);

    cairo_set_source_rgba(cr, COLOR(on ? on_hex : 0x1F3333), hover ? 1.0 : 0.9);
    cairo_new_path(cr);
    rounded_rect(cr, x + 1, y + 1, w - 2, h - 2, (h - 2) / 2.0);
    cairo_fill(cr);

    double kd = h - 6;
    double kx = on ? x + w - kd - 3 : x + 3;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hover ? 1.0 : 0.85);
    cairo_new_path(cr);
    cairo_arc(cr, kx + kd / 2.0, y + 3 + kd / 2.0, kd / 2.0, 0, 2 * M_PI);
    cairo_fill(cr);
}

/* Track and fill, shared by the volume and night-light sliders. x is the
 * left end of the track and y its centre line. pct is 0-100 and is clamped,
 * so callers can pass a raw value. The fill is the accent when accent is
 * non-zero and the neutral fill colour otherwise. */
static void
draw_slider(cairo_t *cr, double x, double y, double w, double h, double pct,
            unsigned accent, double fill_a)
{
    double r = h / 2.0;
    double fw = clampd(w * (pct > 100 ? 1.0 : pct / 100.0), 0, w);

    cairo_set_source_rgba(cr, COLOR(VOL_SLIDER_BG_HEX), VOL_SLIDER_BG_A);
    cairo_new_path(cr);
    rounded_rect(cr, x, y - r, w, h, r);
    cairo_fill(cr);

    if (accent)
        cairo_set_source_rgba(cr, COLOR(accent), fill_a);
    else
        cairo_set_source_rgba(cr, COLOR(VOL_SLIDER_FILL_HEX), VOL_SLIDER_FILL_A);
    cairo_new_path(cr);
    /* Below one track height the fill would poke out past the track's rounded
     * cap, so it is drawn square there instead. */
    if (fw >= r * 2)
        rounded_rect(cr, x, y - r, fw, h, r);
    else
        cairo_rectangle(cr, x, y - r, fw, h);
    cairo_fill(cr);
}

static void
draw_shadow(cairo_t *cr, double x, double y, double w, double h, double r, double sw, double sa)
{
    for (int i = (int)sw; i >= 1; i--) {
        double a = sa * (1.0 - (double)i / (sw + 1.0));
        cairo_set_source_rgba(cr, 0, 0, 0, a);
        cairo_new_path(cr);
        rounded_rect(cr, x - i, y - i, w + 2*i, h + 2*i, r + i);
        cairo_fill(cr);
    }
}

static void
panel_begin(cairo_t *cr, double x, double y, double w, double h, double r,
            double sh_w, double sh_a)
{
    draw_shadow(cr, x, y, w, h, r, sh_w, sh_a);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_source_rgba(cr, COLOR(BG_HEX), BG_A);
    cairo_new_path(cr);
    rounded_rect(cr, x, y, w, h, r);
    cairo_fill(cr);

    cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA);
    cairo_set_line_width(cr, 0);    /* hairline: crisper than a 1px stroke */
    cairo_new_path(cr);
    rounded_rect(cr, x, y, w, h, r);
    cairo_stroke(cr);

    cairo_save(cr);
    cairo_new_path(cr);
    rounded_rect(cr, x, y, w, h, r);
    cairo_clip(cr);
}

static double
draw_icon_fit(cairo_t *cr, cairo_surface_t *sf, double x, double y,
              double box_w, double box_h, double size, int center_h)
{
    if (sf && cairo_surface_status(sf) == CAIRO_STATUS_SUCCESS && size > 0) {
        /* The icon surface is in device pixels; ask for the size it will
         * actually occupy on screen so HiDPI outputs get a matching copy
         * instead of a blurry upscale of a small one. */
        cairo_matrix_t m;
        cairo_get_matrix(cr, &m);
        double dev = fabs(m.xx) > 1e-6 ? fabs(m.xx) : 1.0;
        cairo_surface_t *img = icon_scaled(sf, (int)(size * dev + 0.5));
        int iw = cairo_image_surface_get_width(img);
        int ih = cairo_image_surface_get_height(img);
        if (iw > 0 && ih > 0) {
            double dw = iw / dev;
            double dh = ih / dev;
            double ho = center_h ? (box_w - dw) / 2.0 : 0.0;
            cairo_save(cr);
            cairo_translate(cr, x + ho, y + (box_h - dh) / 2.0);
            cairo_scale(cr, 1.0 / dev, 1.0 / dev);
            cairo_set_source_surface(cr, img, 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);
        }
    }
    return size + 8;
}

static void
draw_active_indicator(cairo_t *cr, double px_x, double item_w, int focused)
{
    if (focused)
        cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
    else
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 1.0);
    cairo_new_path(cr);
    if (focused) {
        double lw = 18, lh = 2;
        cairo_rectangle(cr, px_x + (item_w - lw) / 2.0, BAR_HEIGHT - 4, lw, lh);
    } else {
        double dw = 4, dh = 2;
        cairo_rectangle(cr, px_x + (item_w - dw) / 2.0, BAR_HEIGHT - 4, dw, dh);
    }
    cairo_fill(cr);
}

static void sys_draw_text(cairo_t *cr, double x, double y, double w,
                          double h, const char *text, double size,
                          double r, double g, double b, double a,
                          PangoEllipsizeMode el, PangoAlignment align);

static void
draw_item_badge(cairo_t *cr, double px_x, double item_w, double bar_y,
                double bar_h, int icon_size, int count)
{
    char txt[8];
    double cx = px_x + item_w / 2.0 + icon_size / 2.0 - 3;
    double cy = bar_y + bar_h / 2.0 + icon_size / 2.0 - 5;
    double rad = count > 99 ? 9 : 7;

    snprintf(txt, sizeof(txt), count > 99 ? "99+" : "%d", count);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, rad, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, COLOR(BADGE_HEX), 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    sys_draw_text(cr, cx - rad, cy - rad - 1, rad * 2, rad * 2 + 2,
                  txt, 9.5, 0.08, 0.08, 0.08, 1.0,
                  PANGO_ELLIPSIZE_NONE, PANGO_ALIGN_CENTER);
}

static void
draw_launcher_item(cairo_t *cr, cairo_surface_t *icon, double px_x, double item_w,
                   double bar_y, double bar_h, int icon_size,
                   int hovered, int focused, int draw_active, int badge_count)
{
    double row_y = bar_y + (bar_h - icon_size) / 2.0;
    double hx = px_x + (item_w - icon_size) / 2.0 - 4;
    double hw = icon_size + 8, hh = bar_h - 4;

    /* Show the hover background for every item, including the focused one.
     * The accent bar under a focused app still marks focus, but hover is a
     * separate cue and should follow the pointer regardless. */
    if (hovered)
        draw_hover_row(cr, hx, bar_y + 2, hw, hh, hh / 2.0, MENU_HOVER_A);

    draw_icon_fit(cr, icon, px_x, row_y, item_w, icon_size, icon_size, 1);
    if (draw_active)
        draw_active_indicator(cr, px_x, item_w, focused);
    if (badge_count > 1)
        draw_item_badge(cr, px_x, item_w, bar_y, bar_h, icon_size,
                        badge_count);
}

static void
draw_speaker(cairo_t *cr, double cx, double cy, double a, double b,
             double c, double d, double w, double r1, double r2, double alpha)
{
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, 1.8);
    cairo_set_source_rgba(cr, COLOR(FG_HEX), alpha);

    cairo_move_to(cr, cx - a, cy - c);
    cairo_line_to(cr, cx - b, cy - c);
    cairo_line_to(cr, cx + 1, cy - d);
    cairo_line_to(cr, cx + 1, cy + d);
    cairo_line_to(cr, cx - b, cy + c);
    cairo_line_to(cr, cx - a, cy + c);
    cairo_close_path(cr);
    cairo_stroke(cr);

    cairo_arc(cr, cx + w, cy, r1, -50 * M_PI / 180.0, 50 * M_PI / 180.0);
    cairo_stroke(cr);
    cairo_arc(cr, cx + w, cy, r2, -45 * M_PI / 180.0, 45 * M_PI / 180.0);
    cairo_stroke(cr);
}

/* Weather glyphs, in the solid style the Windows tray uses: filled silhouettes
 * rather than hairline outlines, which is what keeps them readable in a 14px
 * box. Everything is drawn on the unit grid the other icons here use -- the box
 * is (x, y, sz) and the ink stays inside it.
 *
 * The cloud is a filled three-arc silhouette, small-big-small, with a flat
 * foot for the precipitation to hang off. Where a sun peeks out from behind the
 * cloud it is drawn first, so the cloud simply paints over it and the visible
 * part of it reads as an occluded disc. */

static void
wx_sun(cairo_t *cr, double cx, double cy, double sz,
       double r, double ray_in, double ray_out)
{
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    cairo_fill(cr);

    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, sz * WEATHER_STROKE_W);
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4.0;
        cairo_move_to(cr, cx + cos(a) * ray_in, cy + sin(a) * ray_in);
        cairo_line_to(cr, cx + cos(a) * ray_out, cy + sin(a) * ray_out);
    }
    cairo_stroke(cr);
}

/* Filled cloud, flat foot at y + sz*base_f. cx_f is the middle of the silhouette
 * and w_f its width, both as fractions of the box, so a cloud can be shifted
 * aside to leave room for a sun. */
static void
wx_cloud(cairo_t *cr, double x, double y, double sz,
         double cx_f, double w_f, double base_f)
{
    double cw = sz * w_f;
    double cl = x + sz * cx_f - cw / 2.0;
    double base = y + sz * base_f;
    double r2 = cw / 2.5;
    /* Derived so the three arcs always sum to exactly cw, which keeps the
     * silhouette inside the box whatever widths it is asked for. */
    double r1 = (cw - 2.0 * r2) / 4.0;
    double c1 = cl + r1;
    double c2 = c1 + r1 + r2;
    double c3 = c2 + r2 + r1;

    cairo_new_path(cr);
    cairo_move_to(cr, cl, base);
    cairo_arc(cr, c1, base, r1, M_PI, 2 * M_PI);
    cairo_arc(cr, c2, base, r2, M_PI, 2 * M_PI);
    cairo_arc(cr, c3, base, r1, M_PI, 2 * M_PI);
    cairo_close_path(cr);
    cairo_fill(cr);
}

/* Slanted rain streaks, n of them spread across the middle of the box. */
static void
wx_rain(cairo_t *cr, double x, double y, double sz,
        double top_f, double bot_f, int n)
{
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, sz * WEATHER_STROKE_W);
    for (int i = 0; i < n; i++) {
        double px = x + sz * (n == 1 ? 0.5 : 0.32 + i * (0.36 / (n - 1)));
        cairo_new_path(cr);
        cairo_move_to(cr, px, y + sz * top_f);
        cairo_line_to(cr, px - sz * 0.07, y + sz * bot_f);
        cairo_stroke(cr);
    }
}

static void
wx_snow(cairo_t *cr, double cx, double cy, double sz, double r)
{
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, sz * WEATHER_STROKE_W);
    for (int i = 0; i < 3; i++) {
        double a = i * M_PI / 3.0;
        cairo_move_to(cr, cx - cos(a) * r, cy - sin(a) * r);
        cairo_line_to(cr, cx + cos(a) * r, cy + sin(a) * r);
    }
    cairo_stroke(cr);
}

/* Filled lightning bolt. */
static void
wx_bolt(cairo_t *cr, double x, double y, double sz)
{
    double bw = sz * 0.30, bh = sz * 0.27;
    double bx = x + sz * 0.35, by = y + sz * 0.68;

    cairo_new_path(cr);
    cairo_move_to(cr, bx + bw * 0.60, by);
    cairo_line_to(cr, bx, by + bh * 0.52);
    cairo_line_to(cr, bx + bw * 0.32, by + bh * 0.52);
    cairo_line_to(cr, bx + bw * 0.20, by + bh);
    cairo_line_to(cr, bx + bw, by + bh * 0.40);
    cairo_line_to(cr, bx + bw * 0.64, by + bh * 0.40);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void
draw_wx_icon(cairo_t *cr, double x, double y, double sz, int cond)
{
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_source_rgba(cr, COLOR(FG_HEX), FG_A);

    switch (cond) {
    case WX_CLEAR:
        wx_sun(cr, x + sz * 0.50, y + sz * 0.50, sz, sz * 0.19,
               sz * 0.27, sz * 0.42);
        break;
    case WX_PARTLY:
        /* Sun up-left with short stubby rays, cloud shifted down and right so
         * the disc is only clipped at its lower right. */
        wx_sun(cr, x + sz * 0.28, y + sz * 0.27, sz, sz * 0.115,
               sz * 0.145, sz * 0.205);
        wx_cloud(cr, x, y, sz, 0.58, 0.78, 0.86);
        break;
    case WX_FOG:
        /* No cloud, as on the Windows icon: stacked bars standing in for haze. */
        for (int i = 0; i < 4; i++) {
            double fy = y + sz * (0.16 + i * 0.22);
            double inset = (i % 2) ? sz * 0.10 : 0;
            cairo_new_path(cr);
            rounded_rect(cr, x + sz * 0.05 + inset, fy,
                         sz * 0.90 - inset * 2, sz * 0.075, sz * 0.0375);
            cairo_fill(cr);
        }
        break;
    default: {
        /* A bare cloud sits centred; one that also has precipitation rides
         * higher to leave the bottom third of the box free for it. A shower
         * gets a sun tucked behind it, drawn first so the cloud paints over. */
        if (cond == WX_SHOWERS) {
            wx_sun(cr, x + sz * 0.27, y + sz * 0.27, sz, sz * 0.115,
                   sz * 0.145, sz * 0.19);
            wx_cloud(cr, x, y, sz, 0.55, 0.84, 0.60);
        } else if (cond == WX_CLOUDY || cond == WX_UNKNOWN) {
            wx_cloud(cr, x, y, sz, 0.50, 0.88, 0.68);
        } else {
            wx_cloud(cr, x, y, sz, 0.50, 0.88, 0.60);
        }

        switch (cond) {
        case WX_DRIZZLE:
            wx_rain(cr, x, y, sz, 0.70, 0.90, 2);
            break;
        case WX_RAIN:
        case WX_SHOWERS:
            wx_rain(cr, x, y, sz, 0.70, 0.92, 3);
            break;
        case WX_SNOW: {
            double cy = y + sz * 0.80, r = sz * 0.12;
            wx_snow(cr, x + sz * 0.34, cy, sz, r);
            wx_snow(cr, x + sz * 0.66, cy, sz, r);
            break;
        }
        case WX_STORM:
            wx_bolt(cr, x, y, sz);
            break;
        default:
            break;
        }
        break;
    }
    }
}

/* The hover highlight behind a list row, tab or bar item. A radius of 0 gives
 * a square row, anything else a rounded box. `a` is normally MENU_HOVER_A; the
 * notification rows sit on a box of their own and take half that. */
static void
draw_hover_row(cairo_t *cr, double x, double y, double w, double h,
               double r, double a)
{
    cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), a);
    cairo_new_path(cr);
    if (r > 0)
        rounded_rect(cr, x, y, w, h, r);
    else
        cairo_rectangle(cr, x, y, w, h);
    cairo_fill(cr);
}

static void
draw_hover_circle(cairo_t *cr, double cx, double cy, double icon_sz, double pad)
{
    cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, icon_sz / 2.0 + pad, 0, 2 * M_PI);
    cairo_fill(cr);
}

static int
draw_vcenter_text(cairo_t *cr, PangoLayout *pl, const char *text,
                  double x, double y, double box_h,
                  double r, double g, double b, double a,
                  double max_w, int ellipsize)
{
    cairo_set_source_rgba(cr, r, g, b, a);
    pango_layout_set_text(pl, text, -1);
    if (max_w > 0) {
        pango_layout_set_width(pl, (int)(max_w * PANGO_SCALE));
        pango_layout_set_ellipsize(pl, ellipsize ? PANGO_ELLIPSIZE_END
                                                  : PANGO_ELLIPSIZE_NONE);
    }
    int tw, th;
    pango_layout_get_pixel_size(pl, &tw, &th);
    /* Snap the origin to a whole pixel. On a fractional origin cairo re-hints
     * every glyph and the stems come out visibly uneven, which reads as broken
     * text; the half-pixel drift is invisible but the softness is not. */
    cairo_move_to(cr, x, snap_px(y + (box_h - th) / 2.0));
    pango_cairo_show_layout(cr, pl);
    if (max_w > 0) {
        pango_layout_set_width(pl, -1);
        pango_layout_set_ellipsize(pl, PANGO_ELLIPSIZE_NONE);
    }
    return tw;
}

static void
draw_power_icon(int action, cairo_t *cr, double cx, double cy)
{
    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    double r = 5.0;
    switch (action) {
    case 0: /* suspend */
        cairo_new_path(cr);
        cairo_arc(cr, cx, cy, r, 0.5 * M_PI, 1.5 * M_PI);
        cairo_arc_negative(cr, cx + r * 0.8, cy, r * 0.9, 1.5 * M_PI, 0.5 * M_PI);
        cairo_close_path(cr);
        cairo_fill(cr);
        break;
    case 1: /* log out */
        /* Nudged 2px right so the door and arrow sit centred in the box. */
        cairo_rectangle(cr, cx - r + 1, cy - r, r + 1.5, 2 * r);
        cairo_stroke(cr);
        cairo_move_to(cr, cx + 1, cy);
        cairo_line_to(cr, cx + r + 2, cy);
        cairo_move_to(cr, cx + r + 1, cy - 2.5);
        cairo_line_to(cr, cx + r + 2, cy);
        cairo_line_to(cr, cx + r + 1, cy + 2.5);
        cairo_stroke(cr);
        break;
    case 2: /* reboot */
        /* Wider gap at the top than the power icon so the arrowhead has room
         * to sit clear of the ring. */
        cairo_arc(cr, cx, cy, r, 7 * M_PI / 4, 5 * M_PI / 4);
        cairo_stroke(cr);
        /* Chevron in the gap, pointing right — clockwise at the top of the
         * ring. Keep the arms far enough apart that they read as two strokes
         * at menu-pixel scale, but inside the gap so they never touch the
         * ring. */
        cairo_new_path(cr);
        cairo_set_line_width(cr, 1.3);
        cairo_move_to(cr, cx - 1.2, cy - r - 3.5);
        cairo_line_to(cr, cx + 1.5, cy - r - 1.0);
        cairo_move_to(cr, cx - 1.2, cy - r + 1.5);
        cairo_line_to(cr, cx + 1.5, cy - r - 1.0);
        cairo_stroke(cr);
        break;
    case 3: /* power off */
        /* cairo_arc walks in increasing angles, so start on the upper-right
         * and end on the upper-left to leave the opening straight up. */
        cairo_arc(cr, cx, cy, r, 5 * M_PI / 3, 4 * M_PI / 3);
        cairo_stroke(cr);
        /* Stem crosses the opening and ends just inside the ring. */
        cairo_new_path(cr);
        cairo_move_to(cr, cx, cy - r - 2.2);
        cairo_line_to(cr, cx, cy - r + 1.5);
        cairo_stroke(cr);
        break;
    default:
        break;
    }
}

/* Settings gear: a ring with eight teeth and a hollow hub, drawn in the menu
 * foreground colour so it follows the bar's theme like the power icons. */
static void
draw_settings_icon(cairo_t *cr, double cx, double cy)
{
    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    double ring = 5.2;
    double outer = 7.4;

    /* eight teeth radiating from the ring */
    cairo_set_line_width(cr, 2.2);
    cairo_new_path(cr);
    for (int i = 0; i < 8; i++) {
        double a = (double)i * M_PI / 4.0;
        double c = cos(a);
        double s = sin(a);
        cairo_move_to(cr, cx + c * (ring - 0.8), cy + s * (ring - 0.8));
        cairo_line_to(cr, cx + c * outer, cy + s * outer);
    }
    cairo_stroke(cr);

    /* ring and hollow hub */
    cairo_set_line_width(cr, 1.5);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, ring, 0, 2 * M_PI);
    cairo_stroke(cr);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, 2.0, 0, 2 * M_PI);
    cairo_stroke(cr);
}

/* Lock icon: a simple padlock matching the power/settings icon style. */
static void
draw_lock_icon(cairo_t *cr, double cx, double cy)
{
    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    double bw = 9.0, bh = 7.0;
    double bx = cx - bw / 2.0;
    double by = cy - bh / 2.0 + 1.5;
    rounded_rect(cr, bx, by, bw, bh, 1.5);
    cairo_fill(cr);

    cairo_new_path(cr);
    cairo_arc(cr, cx, by, 3.2, M_PI, 2 * M_PI);
    cairo_stroke(cr);
}

/* Shopping bag icon for the jarch button, matching the power/settings icon
 * style: a stroked bag body with a handle arched over its top edge. */
static void
draw_bag_icon(cairo_t *cr, double cx, double cy)
{
    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    double bw = 11.0, bh = 9.0;
    double bx = cx - bw / 2.0;
    double by = cy - bh / 2.0 + 1.5;
    cairo_new_path(cr);
    rounded_rect(cr, bx, by, bw, bh, 1.5);
    cairo_stroke(cr);

    cairo_new_path(cr);
    cairo_arc(cr, cx, by, 3.0, M_PI, 2 * M_PI);
    cairo_stroke(cr);
}

/* Profile photo: a circle at the top of the power column, above the power
 * icons. The path and zoom come from ~/.config/jt/profile.config; falls back to
 * a drawn avatar when no photo is set or the file cannot be read, so the column
 * always has something to show. */
static cairo_surface_t *g_avatar;
static int g_avatar_tried;

static void
avatar_load(void)
{
    if (g_avatar_tried) return;
    g_avatar_tried = 1;
    if (!g_profile.photo[0]) return;

    /* The portal can hand us any format GdkPixbuf understands (PNG, JPEG,
     * WebP...). Load at a bounded size: the avatar is PROFILE_PHOTO_SIZE with
     * max zoom 4.0, so 512px is plenty and avoids holding a multi-megapixel
     * photo as a 40-60MB ARGB32 surface. */
    int max_dim = PROFILE_PHOTO_SIZE * 8;
    if (max_dim < 256) max_dim = 256;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(g_profile.photo,
                                                       max_dim, max_dim, TRUE, NULL);
    if (pb) {
        g_avatar = surface_from_pixbuf(pb);
        g_object_unref(pb);
        return;
    }
    g_avatar = png_load(g_profile.photo, PROFILE_PHOTO_SIZE);
}

static void
avatar_ring(cairo_t *cr, double cx, double cy, double r)
{
    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.16);
    cairo_set_line_width(cr, 1);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r - 0.5, 0, 2 * M_PI);
    cairo_stroke(cr);
}

static void
avatar_default_draw(cairo_t *cr, double cx, double cy, double r)
{
    cairo_save(cr);
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), 1.0);
    cairo_fill_preserve(cr);
    cairo_clip(cr);

    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.5);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy - r * 0.2, r * 0.3, 0, 2 * M_PI);
    cairo_fill(cr);
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy + r * 0.9, r * 0.6, M_PI, 2 * M_PI);
    cairo_fill(cr);
    cairo_restore(cr);
    avatar_ring(cr, cx, cy, r);
}

static void
avatar_draw(cairo_t *cr)
{
    double cx = POWER_COL_W / 2.0;
    double cy = menu_avatar_top() + PROFILE_PHOTO_SIZE / 2.0;
    double r = PROFILE_PHOTO_SIZE / 2.0;

    avatar_load();
    if (g_avatar) {
        int iw = cairo_image_surface_get_width(g_avatar);
        int ih = cairo_image_surface_get_height(g_avatar);
        if (iw > 0 && ih > 0) {
            /* Scale by the SHORTER side so the image covers the whole circle
             * and the overflow is cropped by the clip. The zoom chosen in
             * jtsettings after picking the file narrows the visible square
             * around the image centre (1.0 = plain centre crop). */
            double mn = iw < ih ? iw : ih;
            double zoom = g_profile.zoom;
            if (zoom < 1.0) zoom = 1.0;
            if (zoom > 4.0) zoom = 4.0;
            double centre = mn / (2.0 * zoom);
            cairo_save(cr);
            cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
            cairo_clip(cr);
            cairo_translate(cr, cx - r, cy - r);
            cairo_scale(cr, 2 * r * zoom / mn, 2 * r * zoom / mn);
            cairo_set_source_surface(cr, g_avatar,
                                     centre - iw / 2.0, centre - ih / 2.0);
            cairo_paint(cr);
            cairo_restore(cr);
            avatar_ring(cr, cx, cy, r);
            return;
        }
    }
    avatar_default_draw(cr, cx, cy, r);
}


static cairo_surface_t *
surface_from_pixbuf(GdkPixbuf *pb)
{
    if (!pb) return NULL;
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int has_a = gdk_pixbuf_get_has_alpha(pb);
    int nch = gdk_pixbuf_get_n_channels(pb);
    const guchar *src = gdk_pixbuf_get_pixels(pb);
    int rs = gdk_pixbuf_get_rowstride(pb);
    if (!src || w <= 0 || h <= 0 || nch < 1 || nch > 4) return NULL;

    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    unsigned char *dst = cairo_image_surface_get_data(sf);
    if (!dst) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    int drs = cairo_image_surface_get_stride(sf);
    /* The channel layout is fixed per pixbuf but was tested per pixel before:
     * splitting the common layouts into their own loops removes the
     * per-pixel channel math, and opaque pixels skip the premultiply
     * entirely (it is an identity for a == 255). This conversion is the
     * single hottest function in steady-state profiles -- every icon,
     * wallpaper and album-art frame goes through it. */
    for (int y = 0; y < h; y++) {
        const guchar *s = src + (gint64)y * rs;
        unsigned char *d = dst + (gint64)y * drs;
        if (nch == 3) {
            /* Opaque RGB: reorder to BGRA, nothing to premultiply. */
            for (int x = 0; x < w; x++, s += 3, d += 4) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = 255;
            }
        } else if (nch == 4 && has_a) {
            /* RGBA: premultiply, but the fully opaque interior that
             * dominates icons and photos is a plain reorder. */
            for (int x = 0; x < w; x++, s += 4, d += 4) {
                unsigned a = s[3];
                if (a == 255) {
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                    d[3] = 255;
                } else {
                    d[0] = (unsigned char)(((unsigned)s[2] * a + 127) / 255);
                    d[1] = (unsigned char)(((unsigned)s[1] * a + 127) / 255);
                    d[2] = (unsigned char)(((unsigned)s[0] * a + 127) / 255);
                    d[3] = (unsigned char)a;
                }
            }
        } else if (nch == 4) {
            /* RGBX: alpha is always 255, just reorder. */
            for (int x = 0; x < w; x++, s += 4, d += 4) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = 255;
            }
        } else {
            /* Grayscale (1-2 channels) and anything unusual keeps the
             * original generic path. */
            for (int x = 0; x < w; x++) {
                /* Grayscale pixbufs (1-2 channels) have no separate RGB. */
                guchar r = s[x*nch], g = s[x*nch], b = s[x*nch];
                if (nch >= 3) {
                    g = s[x*nch+1];
                    b = s[x*nch+2];
                }
                guchar a = has_a ? s[x*nch + (nch - 1)] : 255;
                d[x*4+0] = (unsigned char)(((unsigned)b * a + 127) / 255);
                d[x*4+1] = (unsigned char)(((unsigned)g * a + 127) / 255);
                d[x*4+2] = (unsigned char)(((unsigned)r * a + 127) / 255);
                d[x*4+3] = a;
            }
        }
    }
    cairo_surface_mark_dirty(sf);
    return sf;
}

static void
art_clear(void)
{
    if (g_sys.art) {
        cairo_surface_destroy(g_sys.art);
        g_sys.art = NULL;
        /* Album art arrives at full resolution and is scaled down for the
         * bar; return the pages the source image used as soon as it is gone. */
        heap_return_pages();
    }
}

static void
url_decode(char *out, size_t n, const char *in)
{
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < n; i++) {
        if (in[i] == '%' && in[i+1] && in[i+2]) {
            unsigned int v;
            if (sscanf(in + i + 1, "%2x", &v) == 1) {
                out[o++] = (char)v;
                i += 2;
                continue;
            }
        }
        if (in[i] == '+') { out[o++] = ' '; continue; }
        out[o++] = in[i];
    }
    out[o] = '\0';
}

static void
art_reload(void)
{
    art_clear();
    if (!g_sys.art_path[0]) return;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file(g_sys.art_path, NULL);
    if (!pb) return;
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    if (w <= 0 || h <= 0) {
        g_object_unref(pb);
        heap_return_pages();
        return;
    }
    double sc = (double)SYS_THUMB / (w > h ? w : h);
    int nw = (int)(w * sc + 0.5), nh = (int)(h * sc + 0.5);
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    GdkPixbuf *spb = gdk_pixbuf_scale_simple(pb, nw, nh, GDK_INTERP_BILINEAR);
    g_object_unref(pb);
    if (!spb) {
        heap_return_pages();
        return;
    }
    g_sys.art = surface_from_pixbuf(spb);
    g_object_unref(spb);
    /* The full-size source and the scaled pixbuf are both gone now; return
     * their heap pages immediately instead of waiting for reuse. */
    heap_return_pages();
}

static void
art_url_rewrite(const char *in, char *out, size_t n)
{
    snprintf(out, n, "%s", in);
    char *p = strstr(out, "/vi_webp/");
    if (!p) return;
    memmove(p + 4, p + 9, strlen(p + 9) + 1);
    p[3] = '/';
    char *q = strstr(p, ".webp");
    if (q) {
        q[1] = 'j'; q[2] = 'p'; q[3] = 'g';
        memmove(q + 4, q + 5, strlen(q + 5) + 1);
    }
}

static void
art_cache_path(const char *url, char *out, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    const char *cache = getenv("XDG_CACHE_HOME");
    char dir[480];
    if (cache && cache[0]) {
        snprintf(dir, sizeof(dir), "%s/jtlab", cache);
    } else {
        const char *home = getenv("HOME");
        snprintf(dir, sizeof(dir), "%s/.cache/jtlab", home ? home : "/tmp");
    }
    mkdir(dir, 0700);
    size_t max_dir = n > 32 ? n - 32 : 1;
    if (strlen(dir) >= max_dir) dir[max_dir - 1] = '\0';
    snprintf(out, n, "%s/art-%016llx.img", dir, (unsigned long long)h);
}

struct art_cache_entry {
    char name[64];
    time_t mtime;
};

static int
art_cache_entry_cmp(const void *a, const void *b)
{
    const struct art_cache_entry *ea = a, *eb = b;
    if (ea->mtime != eb->mtime)
        return ea->mtime < eb->mtime ? 1 : -1;  /* newest first */
    return strcmp(ea->name, eb->name);
}

/* Album art is cached per distinct URL and was never evicted: bound the
 * directory to the newest ART_CACHE_KEEP covers. */
#define ART_CACHE_KEEP 64

static void
art_cache_prune(const char *keep_path)
{
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", keep_path);
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    *slash = '\0';

    DIR *d = opendir(dir);
    if (!d) return;
    struct art_cache_entry *ents = NULL;
    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "art-", 4) != 0) continue;
        if (!strstr(de->d_name, ".img")) continue;
        char path[640];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            struct art_cache_entry *ne = realloc(ents, (size_t)nc * sizeof(*ne));
            if (!ne) break;
            ents = ne;
            cap = nc;
        }
        snprintf(ents[n].name, sizeof(ents[n].name), "%s", de->d_name);
        ents[n].mtime = st.st_mtime;
        n++;
    }
    closedir(d);
    if (n > ART_CACHE_KEEP) {
        /* The just-written cover must survive its own prune even if its
         * mtime ties with older entries at the cut. */
        const char *keep_name = strrchr(keep_path, '/');
        keep_name = keep_name ? keep_name + 1 : keep_path;
        qsort(ents, (size_t)n, sizeof(*ents), art_cache_entry_cmp);
        for (int i = ART_CACHE_KEEP; i < n; i++) {
            if (strcmp(ents[i].name, keep_name) == 0)
                continue;
            char path[640];
            snprintf(path, sizeof(path), "%s/%s", dir, ents[i].name);
            unlink(path);
        }
    }
    free(ents);
}

static void
art_download_finish(GObject *src, GAsyncResult *res, gpointer data)
{
    char *cache = data;
    GError *err = NULL;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(src), res, &err);
    if (!body) {
        if (err) g_error_free(err);
        g_free(cache);
        return;
    }
    gsize len;
    const void *p = g_bytes_get_data(body, &len);
    if (strcmp(cache, g_sys.art_path) == 0) {
        GFile *f = g_file_new_for_path(cache);
        g_file_replace_contents(f, p, len, NULL, FALSE,
                                G_FILE_CREATE_REPLACE_DESTINATION, NULL, NULL, &err);
        g_object_unref(f);
        if (!err) {
            art_reload();
            if (!g_sys.art) unlink(cache);
            else art_cache_prune(cache);
        }
    }
    g_bytes_unref(body);
    if (err) g_error_free(err);
    g_free(cache);
    if (g_bar.menu_open) render_request();
}

/* The one SoupSession shared by album-art and weather fetches. A
 * SoupSession binds to the thread-default context when created, and only
 * g_sni.glib_ctx is ever iterated by the main loop, so guarantee that
 * context here rather than depend on the caller's ordering. */
static SoupSession *
jtlab_soup_session(void)
{
    glib_ctx_ensure();
    if (!g_wx.session) {
        g_wx.session = soup_session_new_with_options("timeout", 15, NULL);
        if (g_wx.session)
            soup_session_set_user_agent(g_wx.session, WEATHER_UA);
    }
    return g_wx.session;
}

static void
art_download_start(const char *url, const char *cache)
{
    SoupSession *session = jtlab_soup_session();
    if (!session) return;
    SoupMessage *msg = soup_message_new("GET", url);
    if (!msg) return;
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
                                     NULL, art_download_finish, g_strdup(cache));
    g_object_unref(msg);
}

/* ---- weather fetching ----
 *
 * Open-Meteo needs no API key, so this is two plain GETs over the same
 * libsoup session the album art already uses. The geocoding reply is cached
 * under $XDG_CACHE_HOME/jtlab next to the art, keyed on the city name, so only
 * a change to WEATHER_CITY costs a second request. */

static const char *
json_key(const char *js, const char *key)
{
    size_t klen = strlen(key);
    for (const char *p = js; (p = strchr(p, '"')) != NULL; p++) {
        if (strncmp(p + 1, key, klen) != 0 || p[1 + klen] != '"') continue;
        const char *q = p + 2 + klen;
        while (*q == ' ' || *q == '\t' || *q == '\n') q++;
        if (*q == ':') return q + 1;
    }
    return NULL;
}

static int
json_num(const char *p, double *out)
{
    if (!p) return 0;
    char *end;
    double v = strtod(p, &end);
    if (end == p) return 0;
    *out = v;
    return 1;
}

static int
json_str(const char *p, char *out, size_t n)
{
    if (!p || *p != '"' || n == 0) return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        if (i + 1 < n) out[i++] = *p;
        p++;
    }
    if (*p != '"') return 0;
    out[i] = '\0';
    return 1;
}

/* Pointer to element i of the array whose '[' follows p, skipping over nested
 * containers and strings. The daily forecast arrives as several parallel
 * arrays, so this is how their entries are lined back up. */
static const char *
json_arr_at(const char *p, int i)
{
    if (!p) return NULL;
    while (*p && *p != '[') p++;
    if (*p != '[') return NULL;
    p++;
    while (i-- > 0) {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) p++;
                    p++;
                }
                if (!*p) return NULL;
            } else if (*p == '[' || *p == '{') {
                depth++;
            } else if (*p == ']' || *p == '}') {
                if (depth == 0) return NULL;
                depth--;
            } else if (*p == ',' && depth == 0) {
                break;
            }
            p++;
        }
        if (*p != ',') return NULL;
        p++;
    }
    return p;
}

static void
wx_url_encode(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (o + 4 >= n) break;
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~')
            out[o++] = (char)*p;
        else
            o += (size_t)snprintf(out + o, n - o, "%%%02X", *p);
    }
    out[o] = '\0';
}

static void
wx_cache_path(char *out, size_t n)
{
    const char *cache = getenv("XDG_CACHE_HOME");
    char dir[480];
    if (cache && cache[0]) {
        snprintf(dir, sizeof(dir), "%s/jtlab", cache);
    } else {
        const char *home = getenv("HOME");
        snprintf(dir, sizeof(dir), "%s/.cache/jtlab", home ? home : "/tmp");
    }
    mkdir(dir, 0700);
    snprintf(out, n, "%s/weather-loc", dir);
}

/* The cache records the city it was resolved for, so changing the location in
 * jtsettings invalidates it without anyone having to remember to delete a file.
 * A location with explicit coordinates does not need geocoding at all. */
static void
wx_loc_load(void)
{
    char path[512];
    wx_cache_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return;
    }
    fclose(f);

    /* A city name can contain spaces ("Cape Town"), so the two coordinates are
     * located from the end of the line and the city is whatever precedes
     * them, rather than scanning three fields positionally. */
    char *p = line + strlen(line);
    while (p > line && strchr(" \t\r\n", p[-1])) p--;

    while (p > line && !strchr(" \t", p[-1])) p--;
    char *p_lon = p;
    while (p > line && strchr(" \t", p[-1])) p--;
    while (p > line && !strchr(" \t", p[-1])) p--;
    char *p_lat = p;
    if (p_lat == line) return;

    char *stop;
    double la = strtod(p_lat, &stop);
    if (stop == p_lat) return;
    double lo = strtod(p_lon, &stop);
    if (stop == p_lon) return;

    char *cend = p_lat;
    while (cend > line && strchr(" \t", cend[-1])) cend--;
    *cend = '\0';
    char *city = line;
    while (*city == ' ' || *city == '\t') city++;

    if (strcmp(city, g_profile.city) == 0) {
        g_wx.lat = la;
        g_wx.lon = lo;
        g_wx.have_loc = 1;
    }
}

static void
wx_loc_save(void)
{
    char path[512];
    wx_cache_path(path, sizeof(path));
    char tmp[640];
    FILE *f = write_atomic_begin(path, tmp, sizeof(tmp));
    if (!f) return;
    fprintf(f, "%s %.6f %.6f\n", g_profile.city, g_wx.lat, g_wx.lon);
    write_atomic_end(path, tmp, f);
}

static int
wx_get(const char *url, GAsyncReadyCallback cb)
{
    if (!jtlab_soup_session()) return 0;
    SoupMessage *msg = soup_message_new("GET", url);
    if (!msg) return 0;
    /* Carry the generation so a reply from before a settings reload can be
     * ignored instead of overwriting the new location's data. */
    soup_session_send_and_read_async(g_wx.session, msg, G_PRIORITY_DEFAULT,
                                     NULL, cb, GUINT_TO_POINTER(g_wx.generation));
    g_object_unref(msg);
    return 1;
}

static void wx_fetch_forecast(void);

/* "2026-09-26" -> "Sat", taken from the date Open-Meteo sends rather than
 * recomputed, so the rows always line up with the numbers beside them. */
static void
wx_day_name(const char *iso, char *out, size_t n)
{
    static const char *abbr[] = { "Sun", "Mon", "Tue", "Wed",
                                   "Thu", "Fri", "Sat" };
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    char buf[16];
    snprintf(buf, sizeof(buf), "%s", iso);
    if (strptime(buf, "%Y-%m-%d", &tm) && tm.tm_wday >= 0 && tm.tm_wday < 7)
        snprintf(out, n, "%s", abbr[tm.tm_wday]);
    else
        snprintf(out, n, "--");
}

/* The hub renders the same forecast: publish it where jthub can read it on
 * startup. Weather remains JTLab's job; only the popup UI goes away. */
static void
wx_cache_save(void)
{
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char dir[480], path[512], tmp[544];

    if (cache && cache[0])
        snprintf(dir, sizeof(dir), "%s/jtlab", cache);
    else
        snprintf(dir, sizeof(dir), "%s/.cache/jtlab", home ? home : "/tmp");
    mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/weather.json", dir);

    FILE *f = write_atomic_begin(path, tmp, sizeof(tmp));
    if (!f) return;
    fprintf(f, "{\"place\":\"%s\",\"temp\":%.1f,\"cond\":\"%s\","
               "\"humidity\":%d,\"wind\":%d,\"fetched\":%ld,\"days\":[",
            g_wx.place, g_wx.temp, wx_cond_key(g_wx.cond),
            (int)(g_wx.hum + 0.5), (int)(g_wx.wind + 0.5), (long)g_wx.fetched);
    for (int i = 0; i < g_wx.n_days; i++) {
        const struct wx_day *d = &g_wx.day[i];
        fprintf(f, "%s{\"name\":\"%s\",\"cond\":\"%s\",\"tmax\":%.1f,"
                   "\"tmin\":%.1f,\"rain\":%d}",
                i ? "," : "", d->name, wx_cond_key(d->cond),
                d->tmax, d->tmin, d->rain);
    }
    fprintf(f, "]}\n");
    write_atomic_end(path, tmp, f);
}

static int
wx_parse_forecast(const char *js)
{
    const char *cur = json_key(js, "current");
    double temp = 0, code = 0;
    if (!cur) return 0;
    if (!json_num(json_key(cur, "temperature_2m"), &temp)) return 0;
    if (!json_num(json_key(cur, "weather_code"), &code)) return 0;

    g_wx.temp = temp;
    g_wx.cond = wx_code_to_cond((int)code);
    g_wx.have = 1;
    g_wx.fetched = time(NULL);
    g_wx.retry_at = 0;
    g_wx.hum = g_wx.wind = 0;
    json_num(json_key(cur, "relative_humidity_2m"), &g_wx.hum);
    json_num(json_key(cur, "wind_speed_10m"), &g_wx.wind);
    snprintf(g_wx.place, sizeof(g_wx.place), "%s", g_profile.city);

    g_wx.n_days = 0;
    const char *daily = json_key(js, "daily");
    if (daily) {
        const char *a_time = json_key(daily, "time");
        const char *a_code = json_key(daily, "weather_code");
        const char *a_max = json_key(daily, "temperature_2m_max");
        const char *a_min = json_key(daily, "temperature_2m_min");
        const char *a_rain = json_key(daily, "precipitation_probability_max");
        for (int i = 0; i < WX_MAX_DAYS && g_wx.n_days < WEATHER_DAYS; i++) {
            char iso[16];
            if (!json_str(json_arr_at(a_time, i), iso, sizeof(iso))) break;
            struct wx_day *d = &g_wx.day[g_wx.n_days];
            wx_day_name(iso, d->name, sizeof(d->name));
            double v;
            d->cond = WX_UNKNOWN;
            if (json_num(json_arr_at(a_code, i), &v))
                d->cond = wx_code_to_cond((int)v);
            d->tmax = json_num(json_arr_at(a_max, i), &v) ? v : 0;
            d->tmin = json_num(json_arr_at(a_min, i), &v) ? v : 0;
            d->rain = json_num(json_arr_at(a_rain, i), &v) ? (int)v : -1;
            g_wx.n_days++;
        }
    }
    wx_cache_save();
    return 1;
}

static void
wx_forecast_finish(GObject *src, GAsyncResult *res, gpointer data)
{
    /* Always finish first: returning on the generation check alone
     * leaked the GBytes/task of every superseded request. Only the
     * payload is discarded for a stale generation (pending belongs to
     * the superseding request by then, so it is not touched). */
    GError *err = NULL;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(src), res, &err);
    if (GPOINTER_TO_UINT(data) != g_wx.generation) {
        if (body) g_bytes_unref(body);
        if (err) g_error_free(err);
        return;
    }
    g_wx.pending = 0;
    if (body) {
        int ok = 0;
        gsize len = 0;
        const char *js = g_bytes_get_data(body, &len);
        if (js) {
            char *copy = g_strndup(js, len);
            ok = wx_parse_forecast(copy);
            g_free(copy);
        }
        g_bytes_unref(body);
        /* An HTTP-error or malformed body parses to nothing: back off
         * like the no-body path, or the 2 s tick refetches forever. */
        if (!ok)
            g_wx.retry_at = time(NULL) + WEATHER_RETRY_SEC;
    } else {
        /* Hold off before retrying so a missing network does not turn the
         * refresh timer into a request loop. */
        g_wx.retry_at = time(NULL) + WEATHER_RETRY_SEC;
    }
    if (err) g_error_free(err);
    render_request();
}

static void
wx_fetch_forecast(void)
{
    char url[768];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code,relative_humidity_2m,"
             "wind_speed_10m"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,"
             "precipitation_probability_max"
             "&timezone=auto&forecast_days=%d",
             g_wx.lat, g_wx.lon, WEATHER_DAYS);
    g_wx.pending = 1;
    if (!wx_get(url, wx_forecast_finish)) {
        g_wx.pending = 0;
        g_wx.retry_at = time(NULL) + WEATHER_RETRY_SEC;
    }
}

static void
wx_geocode_finish(GObject *src, GAsyncResult *res, gpointer data)
{
    /* Finish first, discard payload if stale: see wx_forecast_finish. */
    GError *err = NULL;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(src), res, &err);
    if (GPOINTER_TO_UINT(data) != g_wx.generation) {
        if (body) g_bytes_unref(body);
        if (err) g_error_free(err);
        return;
    }
    g_wx.pending = 0;

    int resolved = 0;
    if (body) {
        gsize len = 0;
        const char *js = g_bytes_get_data(body, &len);
        if (js) {
            char *copy = g_strndup(js, len);
            double lat, lon;
            /* results is an array of places; count=1 means at most one. */
            const char *hit = json_arr_at(json_key(copy, "results"), 0);
            if (hit && json_num(json_key(hit, "latitude"), &lat) &&
                json_num(json_key(hit, "longitude"), &lon)) {
                g_wx.lat = lat;
                g_wx.lon = lon;
                g_wx.have_loc = 1;
                resolved = 1;
            }
            g_free(copy);
        }
        g_bytes_unref(body);
    }
    if (err) g_error_free(err);

    if (resolved) {
        wx_loc_save();
        wx_fetch_forecast();
    } else {
        g_wx.retry_at = time(NULL) + WEATHER_RETRY_SEC;
    }
}

static void
wx_fetch_geocode(void)
{
    char enc[192];
    char url[512];
    wx_url_encode(g_profile.city, enc, sizeof(enc));
    snprintf(url, sizeof(url),
             "https://geocoding-api.open-meteo.com/v1/search?name=%s"
             "&count=1&language=en&format=json", enc);
    g_wx.pending = 1;
    if (!wx_get(url, wx_geocode_finish)) {
        g_wx.pending = 0;
        g_wx.retry_at = time(NULL) + WEATHER_RETRY_SEC;
    }
}

/* Called from the periodic tick. Resolves the city on the first run and after
 * any failure, and otherwise re-pulls the forecast once the interval is up. */
static void
wx_maybe_refresh(void)
{
    if (!WEATHER_ENABLED) return;
    if (g_wx.pending) return;

    time_t now = time(NULL);
    if (now < g_wx.retry_at) return;

    /* A location picked from search results carries exact coordinates, so it
     * skips the geocoding round-trip (and its on-disk cache) entirely. */
    if (g_profile.has_coords) {
        g_wx.lat = g_profile.lat;
        g_wx.lon = g_profile.lon;
        g_wx.have_loc = 1;
    }

    if (!g_wx.have_loc) {
        wx_loc_load();
        if (g_wx.have_loc) {
            if (!g_wx.have || now - g_wx.fetched >= WEATHER_REFRESH_MIN * 60)
                wx_fetch_forecast();
            return;
        }
        wx_fetch_geocode();
        return;
    }

    if (!g_wx.have || now - g_wx.fetched >= WEATHER_REFRESH_MIN * 60)
        wx_fetch_forecast();
}


static void mpris_props_cb(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *sig,
    GVariant *params, gpointer data);
static void mpris_clear_player(void);

static void
mpris_fetch_meta(GObject *src, GAsyncResult *res, gpointer data)
{
    uint32_t gen = GPOINTER_TO_UINT(data);
    /* Only the current fetch owns the pending flag: a stale reply (player
     * changed mid-flight, flag already cleared there) must not clear the
     * flag of a newer fetch. */
    if (gen == g_sys.mpris_gen)
        g_sys.mpris_fetch_pending = 0;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) {
        /* The picked player died between ListNames and now: drop it so
         * discovery can pick another instead of sticking to a dead name
         * forever (the NameOwnerChanged for it already passed). */
        if (gen == g_sys.mpris_gen &&
            (g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) ||
             g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN))) {
            g_sys.player_bus[0] = '\0';
            mpris_clear_player();
            if (g_sys.props_sig) {
                g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_sys.props_sig);
                g_sys.props_sig = 0;
            }
        }
        g_error_free(err);
        return;
    }

    /* A reply from a previous player must not overwrite the current one's
     * metadata or kick off an art download for the old track. */
    if (gen != g_sys.mpris_gen) {
        g_variant_unref(reply);
        return;
    }

    GVariant *props = g_variant_get_child_value(reply, 0);
#ifdef JTLAB_DEBUG
    {
        GVariant *dm = g_variant_lookup_value(props, "Metadata", G_VARIANT_TYPE("a{sv}"));
        if (dm) {
            GVariant *du = g_variant_lookup_value(dm, "mpris:artUrl", G_VARIANT_TYPE_STRING);
            fprintf(stderr, "[dbg] player=%s artUrl=%s\n", g_sys.player_bus,
                    du ? g_variant_get_string(du, NULL) : "(none)");
            if (du) g_variant_unref(du);
            g_variant_unref(dm);
        }
    }
#endif

    GVariant *v = g_variant_lookup_value(props, "PlaybackStatus",
                                         G_VARIANT_TYPE_STRING);
    if (v) {
        snprintf(g_sys.status, sizeof(g_sys.status), "%s",
                 g_variant_get_string(v, NULL));
        g_variant_unref(v);
    }

    GVariant *meta = g_variant_lookup_value(props, "Metadata",
                                            G_VARIANT_TYPE("a{sv}"));
    if (meta) {
        g_sys.track[0] = 0;
        g_sys.artist[0] = 0;
        g_sys.album[0] = 0;

        v = g_variant_lookup_value(meta, "xesam:title", G_VARIANT_TYPE_STRING);
        if (v) {
            snprintf(g_sys.track, sizeof(g_sys.track), "%s",
                     g_variant_get_string(v, NULL));
            g_variant_unref(v);
        }

        v = g_variant_lookup_value(meta, "xesam:album", G_VARIANT_TYPE_STRING);
        if (v) {
            snprintf(g_sys.album, sizeof(g_sys.album), "%s",
                     g_variant_get_string(v, NULL));
            g_variant_unref(v);
        }

        v = g_variant_lookup_value(meta, "xesam:artist", G_VARIANT_TYPE("as"));
        if (v) {
            char buf[160] = {0};
            gsize n = g_variant_n_children(v);
            for (gsize i = 0; i < n; i++) {
                GVariant *s = g_variant_get_child_value(v, i);
                const char *name = g_variant_get_string(s, NULL);
                size_t len = strlen(buf);
                if (i && len + 2 < sizeof(buf)) { strcat(buf, ", "); len += 2; }
                if (len + strlen(name) + 1 < sizeof(buf))
                    strcat(buf, name);
                g_variant_unref(s);
            }
            snprintf(g_sys.artist, sizeof(g_sys.artist), "%s", buf);
            g_variant_unref(v);
        }

        int new_track = 0;
        v = g_variant_lookup_value(meta, "mpris:trackid", G_VARIANT_TYPE_OBJECT_PATH);
        if (v) {
            const char *tid = g_variant_get_string(v, NULL);
            if (strcmp(tid, g_sys.track_id) != 0) {
                snprintf(g_sys.track_id, sizeof(g_sys.track_id), "%s", tid);
                new_track = 1;
            }
            g_variant_unref(v);
        }

        v = g_variant_lookup_value(meta, "mpris:artUrl", G_VARIANT_TYPE_STRING);
        if (v) {
            const char *url = g_variant_get_string(v, NULL);
            g_variant_unref(v);
            if (strcmp(url, g_app.art_url) != 0) {
                snprintf(g_app.art_url, sizeof(g_app.art_url), "%s", url);
                /* Clear previous album art from RAM immediately when a new one arrives */
                art_clear();
                if (strncmp(url, "http://", 7) == 0 ||
                    strncmp(url, "https://", 8) == 0) {
                    char good[512];
                    art_url_rewrite(url, good, sizeof(good));
                    char cache[512];
                    art_cache_path(good, cache, sizeof(cache));
                    snprintf(g_sys.art_path, sizeof(g_sys.art_path), "%s", cache);
                    if (access(cache, R_OK) == 0) {
                        art_reload();
                    } else {
                        art_download_start(good, cache);
                    }
                } else if (strncmp(url, "file://", 7) == 0) {
                    char newpath[512] = {0};
                    url_decode(newpath, sizeof(newpath), url + 7);
                    snprintf(g_sys.art_path, sizeof(g_sys.art_path), "%s", newpath);
                    art_reload();
                }
            }
        } else if (new_track && g_sys.art_path[0]) {
            g_sys.art_path[0] = 0;
            g_app.art_url[0] = 0;
            art_clear();
        }

        g_variant_unref(meta);
    }
    g_variant_unref(props);
    g_variant_unref(reply);
    if (g_bar.menu_open) render_request();
}

static void
mpris_fetch(void)
{
    if (!g_sni.dbus_conn || !g_sys.player_bus[0]) return;
    /* One in flight at a time, with a finite timeout: against a stalled
     * player the 4 s refresh would otherwise pile up calls forever. */
    if (g_sys.mpris_fetch_pending) return;
    g_sys.mpris_fetch_pending = 1;
    g_sys.mpris_gen++;
    g_dbus_connection_call(g_sni.dbus_conn, g_sys.player_bus,
        "/org/mpris/MediaPlayer2", "org.freedesktop.DBus.Properties",
        "GetAll", g_variant_new("(s)", "org.mpris.MediaPlayer2.Player"),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
        mpris_fetch_meta, GUINT_TO_POINTER(g_sys.mpris_gen));
}

static void
mpris_clear_player(void)
{
    /* Invalidate any in-flight metadata fetch so a late reply cannot repopulate
     * the fields we are about to clear. */
    g_sys.mpris_gen++;
    g_sys.mpris_fetch_pending = 0;
    g_sys.track[0] = g_sys.artist[0] = g_sys.album[0] = g_sys.status[0] = 0;
    g_sys.track_id[0] = 0;
    g_sys.art_path[0] = 0;
    g_app.art_url[0] = 0;
    art_clear();
}

static void
mpris_set_player(const char *bus)
{
    if (strcmp(bus, g_sys.player_bus) == 0) return;
    if (g_sys.props_sig) {
        g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_sys.props_sig);
        g_sys.props_sig = 0;
    }
    snprintf(g_sys.player_bus, sizeof(g_sys.player_bus), "%s", bus);
    mpris_clear_player();
    g_sys.props_sig = g_dbus_connection_signal_subscribe(g_sni.dbus_conn, bus,
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        "/org/mpris/MediaPlayer2", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        mpris_props_cb, NULL, NULL);
    mpris_fetch();
}

static void
mpris_list_names_cb(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    g_sys.mpris_discover_pending = 0;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (err) { g_error_free(err); return; }

    char pick[sizeof(g_sys.player_bus)];
    pick[0] = 0;
    GVariant *names = g_variant_get_child_value(reply, 0);
    gsize n = g_variant_n_children(names);
    for (gsize i = 0; i < n; i++) {
        GVariant *s = g_variant_get_child_value(names, i);
        const char *name = g_variant_get_string(s, NULL);
        if (strncmp(name, "org.mpris.MediaPlayer2.", 23) == 0) {
            if (strstr(name, ".mpd") || strstr(name, ".playerctld")) {
                snprintf(pick, sizeof(pick), "%s", name);
                g_variant_unref(s);
                /* unref remaining */
                for (gsize j = i + 1; j < n; j++) {
                    GVariant *sj = g_variant_get_child_value(names, j);
                    g_variant_unref(sj);
                }
                break;
            }
            if (!pick[0]) snprintf(pick, sizeof(pick), "%s", name);
        }
        g_variant_unref(s);
    }
    g_variant_unref(names);
    g_variant_unref(reply);
    if (pick[0]) mpris_set_player(pick);
}

static void
mpris_discover(void)
{
    if (!g_sni.dbus_conn) return;
    if (g_sys.mpris_discover_pending) return;
    g_sys.mpris_discover_pending = 1;
    g_dbus_connection_call(g_sni.dbus_conn, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames", NULL,
        G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL,
        mpris_list_names_cb, NULL);
}

static void
mpris_props_cb(GDBusConnection *conn, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *sig, GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)data;
    if (strcmp(sig, "PropertiesChanged") != 0) return;
    const gchar *changed_iface = NULL;
    GVariant *changed = NULL, *invalid = NULL;
    g_variant_get(params, "(&s@a{sv}@as)", &changed_iface, &changed, &invalid);
    if (changed) g_variant_unref(changed);
    if (invalid) g_variant_unref(invalid);
    if (changed_iface && strcmp(changed_iface, "org.mpris.MediaPlayer2.Player") == 0)
        mpris_fetch();
}

static void
mpris_owner_cb(GDBusConnection *conn, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *sig, GVariant *params, gpointer data)
{
    (void)conn; (void)sender; (void)path; (void)iface; (void)sig; (void)data;
    const gchar *name = NULL, *old_owner = NULL, *new_owner = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    (void)old_owner;
    if (name && g_sys.player_bus[0] && strcmp(name, g_sys.player_bus) == 0 &&
        (!new_owner || !new_owner[0])) {
        g_sys.player_bus[0] = 0;
        mpris_clear_player();
        if (g_sys.props_sig) {
            g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_sys.props_sig);
            g_sys.props_sig = 0;
        }
        if (g_bar.menu_open) render_request();
    }
}

static void
mpris_refresh(void)
{
    if (!g_sni.dbus_conn) return;
    if (!g_sys.player_bus[0])
        mpris_discover();
    else
        mpris_fetch();
}

static void
mpris_ctrl_finish(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    /* Actually finish the call: skipping g_dbus_connection_call_finish
     * leaked the reply variant and error on every transport click. */
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (reply) g_variant_unref(reply);
    if (err) g_error_free(err);
}

static void
mpris_control(const char *method)
{
    if (!g_sni.dbus_conn || !g_sys.player_bus[0]) return;
    g_dbus_connection_call(g_sni.dbus_conn, g_sys.player_bus,
        "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player",
        method, g_variant_new_tuple(NULL, 0), NULL,
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, mpris_ctrl_finish, NULL);
    g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
}

static void
sys_init(void)
{
    if (g_sni.dbus_conn) {
        g_sys.owner_sig = g_dbus_connection_signal_subscribe(g_sni.dbus_conn,
            "org.freedesktop.DBus", "org.freedesktop.DBus",
            "NameOwnerChanged", "/org/freedesktop/DBus", NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, mpris_owner_cb, NULL, NULL);
    }
}


static void
sys_draw_text(cairo_t *cr, double x, double y, double w, double h,
              const char *text, double size, double r, double g, double b,
              double a, PangoEllipsizeMode el, PangoAlignment align)
{
    PangoLayout *pl = pango_ctx_layout(cr);
    if (!pl) return;
    layout_set_font_size(pl, size);
    pango_layout_set_text(pl, text, -1);
    pango_layout_set_width(pl, (int)(w * PANGO_SCALE));
    pango_layout_set_alignment(pl, align);
    pango_layout_set_ellipsize(pl, el);
    int th;
    pango_layout_get_pixel_size(pl, NULL, &th);
    cairo_new_path(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, x, snap_px(y + (h - th) / 2.0));
    pango_cairo_show_layout(cr, pl);
    g_object_unref(pl);
}


static void
sys_draw_ctrl_glyph(cairo_t *cr, int idx, double cx, double cy)
{
    /* Stroked transport glyphs in the same round-cap design as the
     * bar and panel icons, instead of filled shapes. The caller sets
     * the source colour. Bars are thick round-capped lines (their
     * caps restore the old filled height at a shorter span);
     * triangles are outlines at the panel stroke weight. */
    double h = 10;
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (idx == 0 || idx == 2) {
        double bar_x = idx == 0 ? cx - 5 : cx + 5;
        double tip_x = idx == 0 ? cx - 2 : cx + 2;
        double base_x = idx == 0 ? cx + 5 : cx - 5;
        cairo_set_line_width(cr, 2.4);
        cairo_new_path(cr);
        cairo_move_to(cr, bar_x, cy - h / 2 + 1);
        cairo_line_to(cr, bar_x, cy + h / 2 - 1);
        cairo_stroke(cr);
        cairo_set_line_width(cr, WS_ICON_LW);
        cairo_new_path(cr);
        cairo_move_to(cr, tip_x, cy);
        cairo_line_to(cr, base_x, cy - h / 2);
        cairo_line_to(cr, base_x, cy + h / 2);
        cairo_close_path(cr);
        cairo_stroke(cr);
    } else if (strcmp(g_sys.status, "Playing") == 0) {
        cairo_set_line_width(cr, 2.4);
        cairo_new_path(cr);
        cairo_move_to(cr, cx - 3.5, cy - h / 2 + 1);
        cairo_line_to(cr, cx - 3.5, cy + h / 2 - 1);
        cairo_move_to(cr, cx + 3.5, cy - h / 2 + 1);
        cairo_line_to(cr, cx + 3.5, cy + h / 2 - 1);
        cairo_stroke(cr);
    } else {
        cairo_set_line_width(cr, WS_ICON_LW);
        cairo_new_path(cr);
        cairo_move_to(cr, cx - 4, cy - h / 2);
        cairo_line_to(cr, cx - 4, cy + h / 2);
        cairo_line_to(cr, cx + 5, cy);
        cairo_close_path(cr);
        cairo_stroke(cr);
    }
}



static void
sys_tick(void)
{
    pw_reconnect_check();
    /* Retry a failed inotify init (registering the new fd with the
     * epoll poll_init already created) and re-arm watches for data
     * dirs that appeared after startup: with no watch and no parent
     * watch, their creation generates no event to trigger a re-arm. */
    if (g_app.apps_fd < 0) {
        g_app.apps_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (g_app.apps_fd >= 0 && g_sni.main_epoll_fd >= 0) {
            struct epoll_event ev = { .events = EPOLLIN, .data.fd = g_app.apps_fd };
            epoll_ctl(g_sni.main_epoll_fd, EPOLL_CTL_ADD, g_app.apps_fd, &ev);
        }
    }
    if (g_app.apps_fd >= 0)
        apps_watch_arm();
    wx_maybe_refresh();
    /* Convert loader-staged wallpaper pixbufs to resident thumbnails
     * on the main thread even while the picker is closed (startup
     * preload, and any loader still finishing after a quick close).
     * A no-op once everything is converted. While the picker is open,
     * ask for one repaint per batch -- that poll replaces the old
     * per-vsync redraw spin the draw loop ran while loading. */
    if (wlp_consume_staging() > 0 && g_wlp.open)
        g_bar.fly_ps.needs_render = 1;
    if (!g_sni.dbus_conn) {
        tray_init();
        if (g_sni.dbus_conn)
            sys_init();
    }

    if (now_ms() - g_sys.last_refresh_ms > 4000) {
        g_sys.last_refresh_ms = now_ms();
        mpris_refresh();
    }

}

/* Build (or reuse) an app's shaped menu-row label. Labels used to be
 * shaped on the shared scratch layout every frame; now each app
 * keeps its own, shaped once (warmed at startup, rebuilt only when
 * the font generation, row text width or ellipsize mode changes --
 * the keys stored on the entry). Same font (FONT_SIZE via
 * layout_set_font_size) the draw path applies to the scratch layout,
 * so the shaped output is identical. Main thread only. */
static void
menu_app_name_layout_ensure(struct app_entry *a, cairo_t *cr,
                            int width_px, int ellipsize)
{
    if (a->name_layout && a->layout_gen == g_font_gen &&
        a->layout_width == width_px &&
        a->layout_ellipsize == ellipsize) {
        pango_cairo_update_layout(cr, a->name_layout);
        return;
    }
    if (!pango_ctx_get(cr)) return;

    g_clear_object(&a->name_layout);
    a->name_layout = pango_layout_new(g_pango_ctx);
    if (!a->name_layout) return;
    pango_cairo_update_layout(cr, a->name_layout);
    layout_set_font_size(a->name_layout, FONT_SIZE);
    pango_layout_set_text(a->name_layout, a->name ? a->name : "", -1);
    pango_layout_set_width(a->name_layout, width_px * PANGO_SCALE);
    pango_layout_set_ellipsize(a->name_layout,
                               ellipsize ? PANGO_ELLIPSIZE_END
                                         : PANGO_ELLIPSIZE_NONE);
    a->layout_gen = g_font_gen;
    a->layout_width = width_px;
    a->layout_ellipsize = ellipsize;
}

/* Shape every app's menu label at startup, with the same row text
 * geometry the draw loop computes (icon advance is a constant
 * MENU_ROW_ICON + 8 there). If the live menu later computes a
 * different ellipsize mode (filtering changes the scrollbar), the
 * per-entry key mismatch rebuilds once -- same as a font change. */
static void
menu_name_layouts_warm_all(void)
{
    if (g_app.n_apps == 0) return;
    menu_filter_update();
    int mh = calc_menu_height();
    int ellipsize = g_app.menu_n > menu_vis_rows(mh) ? 1 : 0;
    double text_x = POWER_COL_W + MENU_PADDING + 4 +
                    (MENU_ROW_ICON + 8);
    double text_max_x = POWER_COL_W + MENU_WIDTH -
                        MENU_PADDING - 4;
    int width_px = (int)(text_max_x - text_x);
    cairo_surface_t *surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surf);
    if (cr && cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
        for (int i = 0; i < g_app.n_apps; i++)
            menu_app_name_layout_ensure(&g_app.apps[i], cr, width_px,
                                        ellipsize);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

static void
menu_draw(cairo_t *cr, PangoLayout *pl, double mh)
{
    if (!g_bar.menu_open || mh <= 0) return;

    int mw = menu_surface_width();
    double r = 0;
    double mx = 0;
    double my = 0;
    double mh_body = mh;

        panel_begin(cr, mx, my, mw, mh_body, r, 0, 0.0);

    static const char *power_labels[POWER_ACTION_COUNT + 3] = {
        "Suspend", "Log out", "Reboot", "Power off", "Settings", "Packages",
        "Lock",
    };
    double apad = menu_vert_pad() * 2;
    double row_base = menu_power_row_base(mh_body);
    avatar_draw(cr);

    double settings_y = my + menu_settings_row_base();
    if (g_pmenu.hover == POWER_SETTINGS_IDX) {
        draw_hover_row(cr, mx, settings_y, POWER_COL_W, POWER_ROW_H,
                       0, MENU_HOVER_A);
    }
    draw_settings_icon(cr, mx + POWER_COL_W / 2.0,
                       settings_y + POWER_ROW_H / 2.0);

    double jarch_y = settings_y + POWER_ROW_H;
    if (g_pmenu.hover == POWER_JARCH_IDX) {
        draw_hover_row(cr, mx, jarch_y, POWER_COL_W, POWER_ROW_H,
                       0, MENU_HOVER_A);
    }
    draw_bag_icon(cr, mx + POWER_COL_W / 2.0,
                  jarch_y + POWER_ROW_H / 2.0);

    double lock_y = my + row_base;
    if (g_pmenu.hover == POWER_LOCK_IDX) {
        draw_hover_row(cr, mx, lock_y, POWER_COL_W, POWER_ROW_H,
                       0, MENU_HOVER_A);
    }
    draw_lock_icon(cr, mx + POWER_COL_W / 2.0,
                   lock_y + POWER_ROW_H / 2.0);

    for (int i = 0; i < POWER_ACTION_COUNT; i++) {
        double row_y = my + row_base + (i + 1) * POWER_ROW_H;

        if (g_pmenu.hover == i) {
            draw_hover_row(cr, mx, row_y, POWER_COL_W, POWER_ROW_H,
                           0, MENU_HOVER_A);
        }

        draw_power_icon(i, cr, mx + POWER_COL_W / 2.0, row_y + POWER_ROW_H / 2.0);
    }

    menu_clamp_scroll();
    int vis_rows = menu_vis_rows(mh_body);
    int has_sb = g_app.menu_n > vis_rows;
    double text_max_x = mx + POWER_COL_W + MENU_WIDTH - MENU_PADDING - 4;
    double sby = my + mh_body - apad - MENU_SEARCH_H;
    double list_bottom, list_top;
    menu_list_area(mh_body, &list_top, &list_bottom);
    double list_h = list_bottom - list_top;
    if (has_sb) {
        cairo_save(cr);
        cairo_rectangle(cr, mx + POWER_COL_W, list_top, MENU_WIDTH, list_h);
        cairo_clip(cr);
    }
    double sofs = round(g_bar.menu_anim_px);
    int first_pos = (int)(sofs / MENU_ROW_HEIGHT);
    for (int ri = 0; ri <= vis_rows; ri++) {
        int pos = first_pos + ri;
        if (pos >= g_app.menu_n) break;
        int i = g_app.menu_idx[pos];
        double row_y = list_top + pos * MENU_ROW_HEIGHT - sofs;
        if (row_y >= list_bottom) break;
        if (row_y + MENU_ROW_HEIGHT <= list_top) continue;

        if (pos == g_app.menu_sel && g_pointer.hover_menu_idx != i) {
            cairo_set_source_rgba(cr, COLOR(SEARCH_ACCENT_HEX), 0.28);
            cairo_rectangle(cr, mx + POWER_COL_W, row_y, MENU_WIDTH, MENU_ROW_HEIGHT);
            cairo_fill(cr);
        }

        if (g_pointer.hover_menu_idx == i) {
            draw_hover_row(cr, mx + POWER_COL_W, row_y, MENU_WIDTH,
                           MENU_ROW_HEIGHT, 0, MENU_HOVER_A);
        }

        double text_x = mx + POWER_COL_W + MENU_PADDING + 4;

        text_x += draw_icon_fit(cr, g_app.apps[i].icon, text_x, row_y,
                                0, MENU_ROW_HEIGHT, MENU_ROW_ICON, 0);

        {
            /* Cached per-app label (warmed at startup): identical
             * font/width/ellipsize to the scratch-layout draw this
             * replaces, including the snapped vertical origin. */
            int width_px = (int)(text_max_x - text_x);
            menu_app_name_layout_ensure(&g_app.apps[i], cr, width_px,
                                        has_sb);
            PangoLayout *nl = g_app.apps[i].name_layout;
            if (nl) {
                int th;
                pango_layout_get_pixel_size(nl, NULL, &th);
                cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
                cairo_move_to(cr, text_x,
                              snap_px(row_y + (MENU_ROW_HEIGHT - th) / 2.0));
                pango_cairo_show_layout(cr, nl);
            } else {
                draw_vcenter_text(cr, pl, g_app.apps[i].name, text_x,
                                  row_y, MENU_ROW_HEIGHT,
                                  COLOR(MENU_FG_HEX), 1.0,
                                  text_max_x - text_x, has_sb);
            }
        }
    }
    if (has_sb) cairo_restore(cr);

    double sbx = mx + POWER_COL_W + MENU_PADDING + 2;
    double sbw = MENU_WIDTH - 2 * (MENU_PADDING + 2);
    cairo_set_source_rgba(cr, COLOR(SEARCH_BG_HEX), SEARCH_BG_A);
    cairo_new_path(cr);
    rounded_rect(cr, sbx, sby, sbw, MENU_SEARCH_H, 4);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, COLOR(SEARCH_ACCENT_HEX), 0.6);
    cairo_set_line_width(cr, 1);
    rounded_rect(cr, sbx + 0.5, sby + 0.5, sbw - 1, MENU_SEARCH_H - 1, 4);
    cairo_stroke(cr);

    double stx = sbx + 8;
    if (g_app.search[0]) {
        stx += draw_vcenter_text(cr, pl, g_app.search, stx, sby, MENU_SEARCH_H,
                                 COLOR(SEARCH_FG_HEX), 1.0, 0, 0);
    } else {
        stx += draw_vcenter_text(cr, pl, "Search apps...", stx, sby, MENU_SEARCH_H,
                                 COLOR(SEARCH_HINT_HEX), 1.0, 0, 0);
    }
    cairo_set_source_rgba(cr, COLOR(SEARCH_FG_HEX), 0.9);
    cairo_rectangle(cr, stx + 2, sby + 6, 2, MENU_SEARCH_H - 12);
    cairo_fill(cr);

    cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * 0.7);
    cairo_set_line_width(cr, 1);
    /* single divider between app list area and blank middle column */
    cairo_move_to(cr, mx + POWER_COL_W + MENU_WIDTH, my + apad);
    cairo_line_to(cr, mx + POWER_COL_W + MENU_WIDTH, my + mh_body - MENU_PADDING);
    cairo_stroke(cr);

    /* draw mid-pinned apps in the blank middle column (grid of grey blocks) */
    {
        double mid_x = mx + POWER_COL_W + MENU_WIDTH;
        double pad, cell, gap;
        int cols;
        mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
        mid_pinned_clamp_scroll();
        double gx = mid_x + pad;
        /* Match top padding to the side padding for visual symmetry. */
        double top = my + pad;
        double bottom = my + mh_body - pad;
        double gy = top - round(g_bar.mid_anim_px);
        cairo_save(cr);
        cairo_rectangle(cr, mid_x, top, (double)(MENU_MID_GAP), bottom - top);
        cairo_clip(cr);
        for (int i = 0; i < g_app.n_mid_pinned; i++) {
            int app_idx = g_app.mid_pinned[i];
            if (app_idx < 0 || app_idx >= g_app.n_apps) continue;
            int col = i % cols;
            int row = i / cols;
            double cx = gx + col * (cell + gap);
            double cy = gy + row * (cell + gap);
            if (cy > bottom) break;
            if (cy + cell < top) continue;

            int hovered = (g_pointer.hover_mid_pinned_idx == i);

            cairo_new_path(cr);
            cairo_rectangle(cr, cx, cy, cell, cell);
            cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), hovered ? MENU_HOVER_A : 0.55);
            cairo_fill(cr);

            cairo_set_source_rgba(cr, COLOR(PBCOLOR), hovered ? 0.9 : 0.55);
            cairo_set_line_width(cr, 1);
            cairo_rectangle(cr, cx + 0.5, cy + 0.5, cell - 1, cell - 1);
            cairo_stroke(cr);

            /* icon inside (smaller than tile; keep cached icon source size unchanged) */
            draw_icon_fit(cr, g_app.apps[app_idx].icon, cx, cy, cell, cell, (cell - 18) / 2.0, 1);

            {
                int wins[MAX_WINDOWS_PER_GROUP];
                int nwin = windows_of_app(&g_app.apps[app_idx], wins, MAX_WINDOWS_PER_GROUP);
                if (nwin > 0) {
                    int focused = 0;
                    for (int wi = 0; wi < nwin; wi++) {
                        if (wins[wi] >= 0 && wins[wi] < g_n_toplevels &&
                            g_toplevels[wins[wi]].activated) {
                            focused = 1;
                            break;
                        }
                    }
                    double lw = focused ? 28 : 10;
                    double lh = 3;
                    cairo_set_source_rgba(cr, COLOR(focused ? g_theme.accent : FG_HEX),
                                          focused ? 1.0 : 0.9);
                    cairo_rectangle(cr, cx + (cell - lw) / 2.0, cy + cell - 8, lw, lh);
                    cairo_fill(cr);
                }
            }
        }
        cairo_restore(cr);
    }

    if (g_ctx.open) {
        double cr2_x = g_ctx.x;
        double cr2_y = g_ctx.y;
        double cw = CTX_WIDTH;
        double ch = g_ctx.n_items * CTX_ROW_HEIGHT;
        double crad = 0;

        panel_begin(cr, cr2_x, cr2_y, cw, ch, crad, CTX_SHADOW_W, CTX_SHADOW_A);

        const char *pin_label = pinned_is(g_ctx.target_app) ? "Unpin from bar" : "Pin to bar";
        const char *mid_label = mid_pinned_is(g_ctx.target_app) ? "Unpin from panel" : "Pin to panel";

        for (int i = 0; i < g_ctx.n_items; i++) {
            double row_y = cr2_y + i * CTX_ROW_HEIGHT;

            if (g_pointer.hover_ctx_idx == i) {
                draw_hover_row(cr, cr2_x, row_y, cw, CTX_ROW_HEIGHT,
                               0, MENU_HOVER_A);
            }
            const char *lbl = "Launch";
            if (i == 0) lbl = pin_label;
            else if (i == 1) lbl = mid_label;
            else if (i == 2) lbl = "Create desktop shortcut";
            draw_vcenter_text(cr, pl, lbl, cr2_x + 10,
                              row_y, CTX_ROW_HEIGHT,
                              COLOR(MENU_FG_HEX), 1.0, 0, 0);
        }

        cairo_restore(cr);
    }

    if (g_pmenu.hover >= 0 && g_pmenu.tip.shown &&
        g_pmenu.tip.target.kind == HOVER_POWER &&
        g_pmenu.tip.target.index == g_pmenu.hover) {
        const char *label = power_labels[g_pmenu.hover];
        pango_layout_set_text(pl, label, -1);
        int tw, th;
        pango_layout_get_pixel_size(pl, &tw, &th);
        double hover_y;
        if (g_pmenu.hover == POWER_SETTINGS_IDX)
            hover_y = my + menu_settings_row_base();
        else if (g_pmenu.hover == POWER_JARCH_IDX)
            hover_y = my + menu_settings_row_base() + POWER_ROW_H;
        else if (g_pmenu.hover == POWER_LOCK_IDX)
            hover_y = my + row_base;
        else
            hover_y = my + row_base + (g_pmenu.hover + 1) * POWER_ROW_H;
        double tx = mx + POWER_COL_W + 8;
        double ty = hover_y + (POWER_ROW_H - th) / 2.0 - 3;
        double tw_w = tw + 12;
        double tw_h = th + 8;
        if (tx + tw_w > mx + mw - 20) tx = mx + mw - 20 - tw_w;
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        cairo_set_source_rgba(cr, 0.13, 0.13, 0.13, 0.98);
        cairo_new_path(cr);
        rounded_rect(cr, tx, ty, tw_w, tw_h, 4);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA);
        cairo_set_line_width(cr, 1);
        cairo_new_path(cr);
        rounded_rect(cr, tx, ty, tw_w, tw_h, 4);
        cairo_stroke(cr);
        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
        cairo_move_to(cr, snap_px(tx + 6), snap_px(ty + 4));
        pango_cairo_show_layout(cr, pl);
    }

    cairo_restore(cr);
}

static void
mid_pinned_layout_metrics(double *pad, double *cell, double *gap, int *cols)
{
    double mid_w = (double)(MENU_MID_GAP);
    double p = 10;
    double c = 76.0;
    double g = 10.0;
    double ncols_d = floor((mid_w - 2 * p + g) / (c + g));
    int ncols = (int)ncols_d;
    if (ncols < 1) ncols = 1;
    /* Center the grid so left/right padding match. */
    double content_w = ncols * c + (ncols - 1) * g;
    double pad_x = (mid_w - content_w) / 2.0;
    if (pad_x < 0) pad_x = p;
    if (pad) *pad = pad_x;
    if (cell) *cell = c;
    if (gap) *gap = g;
    if (cols) *cols = ncols;
}

static int
midpinned_area_hit_test(double px, double py)
{
    if (!g_bar.menu_open) return 0;
    double mx = 0;
    double mh_body = g_bar.menu_height;
    if (mh_body <= 0) return 0;
    double mid_x = mx + POWER_COL_W + MENU_WIDTH;
    return in_rect(px, py, mid_x, 0, (double)(MENU_MID_GAP), mh_body);
}

static int
midpinned_hit_test(double px, double py)
{
    if (!g_bar.menu_open) return -1;
    double mx = 0;
    double mh_body = g_bar.menu_height;
    if (mh_body <= 0) return -1;
    double mid_x = mx + POWER_COL_W + MENU_WIDTH;
    double pad, cell, gap;
    int cols;
    mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
    mid_pinned_clamp_scroll();
    double gx = mid_x + pad;
    double top = pad; /* my == 0; top padding matches side padding */
    double gy = top - round(g_bar.mid_anim_px);
    for (int i = 0; i < g_app.n_mid_pinned; i++) {
        int col = i % cols;
        int rowi = i / cols;
        double cx = gx + col * (cell + gap);
        double cy = gy + rowi * (cell + gap);
        if (cy > mh_body - pad) break;
        if (cy + cell < top) continue;
        if (px >= cx && px < cx + cell && py >= cy && py < cy + cell)
            return i;
    }
    return -1;
}

static int
midpinned_drop_index(double px, double py)
{
    double mx = 0;
    double mh_body = g_bar.menu_height;
    if (mh_body <= 0) return -1;
    double mid_x = mx + POWER_COL_W + MENU_WIDTH;
    double pad, cell, gap;
    int cols;
    mid_pinned_layout_metrics(&pad, &cell, &gap, &cols);
    double gx = mid_x + pad;
    double top = pad;
    double gy = top - round(g_bar.mid_anim_px);
    double local_x = px - gx;
    double local_y = py - gy;
    double col_d = floor((local_x + gap / 2.0) / (cell + gap));
    double row_d = floor((local_y + gap / 2.0) / (cell + gap));
    int col = (int)col_d;
    int row = (int)row_d;
    if (col < 0) col = 0;
    if (col >= cols) col = cols - 1;
    if (row < 0) row = 0;
    int idx = row * cols + col;
    if (idx < 0) idx = 0;
    if (idx > g_app.n_mid_pinned - 1) idx = g_app.n_mid_pinned - 1;
    return idx;
}

static void
mid_pinned_move(int from, int to)
{
    if (from < 0 || from >= g_app.n_mid_pinned) return;
    if (to < 0) to = 0;
    if (to >= g_app.n_mid_pinned) to = g_app.n_mid_pinned - 1;
    if (from == to) return;
    int v = g_app.mid_pinned[from];
    if (to > from) {
        memmove(&g_app.mid_pinned[from], &g_app.mid_pinned[from + 1],
                (size_t)(to - from) * sizeof(int));
    } else {
        memmove(&g_app.mid_pinned[to + 1], &g_app.mid_pinned[to],
                (size_t)(from - to) * sizeof(int));
    }
    g_app.mid_pinned[to] = v;
    mid_pinned_save();
}

static void
mid_drag_reset(void)
{
    g_pointer.mid_drag_idx = -1;
    g_pointer.mid_drag_active = 0;
    g_pointer.mid_drag_moved = 0;
    g_pointer.mid_drag_start_x = 0;
    g_pointer.mid_drag_start_y = 0;
}

static void
pinned_move(int from, int to)
{
    if (from < 0 || from >= g_app.n_pinned) return;
    if (to < 0) to = 0;
    if (to >= g_app.n_pinned) to = g_app.n_pinned - 1;
    if (from == to) return;
    int v = g_app.pinned[from];
    if (to > from) {
        memmove(&g_app.pinned[from], &g_app.pinned[from + 1],
                (size_t)(to - from) * sizeof(int));
    } else {
        memmove(&g_app.pinned[to + 1], &g_app.pinned[to],
                (size_t)(from - to) * sizeof(int));
    }
    g_app.pinned[to] = v;
    pinned_save();
    pinned_recalc_layout();
    toplevel_recalc_layout();
}

static int
pinned_drop_index(double px)
{
    int n = g_box.n_pl;
    if (n <= 0) return -1;
    int best = 0;
    double best_d = 1e18;
    for (int i = 0; i < n; i++) {
        double mid = g_box.pl[i].x + g_box.pl[i].w / 2.0;
        double d = fabs(px - mid);
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

static void
bar_drag_reset(void)
{
    g_pointer.bar_drag_idx = -1;
    g_pointer.bar_drag_moved = 0;
    g_pointer.bar_drag_start_x = 0;
    g_pointer.bar_drag_start_y = 0;
}

static int
icon_content_box(cairo_surface_t *sf, int *x0, int *y0, int *x1, int *y1)
{
    *x0 = cairo_image_surface_get_width(sf);
    *y0 = cairo_image_surface_get_height(sf);
    *x1 = -1; *y1 = -1;
    int iw = *x0, ih = *y0;
    if (iw <= 0 || ih <= 0) return 0;
    int stride = cairo_image_surface_get_stride(sf);
    unsigned char *d = cairo_image_surface_get_data(sf);
    for (int y = 0; y < ih; y++) {
        const unsigned char *row = d + (size_t)y * (size_t)stride;
        for (int x = 0; x < iw; x++) {
            if (row[(size_t)x * 4 + 3] > 0x20) {
                if (x < *x0) *x0 = x;
                if (x > *x1) *x1 = x;
                if (y < *y0) *y0 = y;
                if (y > *y1) *y1 = y;
            }
        }
    }
    return *x1 >= *x0;
}

static void
ws_button_draw(cairo_t *cr, double bx, double by, const char *label,
               const double fill[4], const double stroke[4], const double text[4])
{
    if (fill) {
        cairo_set_source_rgba(cr, fill[0], fill[1], fill[2], fill[3]);
        cairo_new_path(cr);
        rounded_rect(cr, bx, by, WS_BTN_SIZE, WS_BTN_SIZE, WS_BTN_R);
        cairo_fill(cr);
    }
    if (stroke) {
        cairo_set_source_rgba(cr, stroke[0], stroke[1], stroke[2], stroke[3]);
        cairo_set_line_width(cr, 1.2);
        cairo_new_path(cr);
        rounded_rect(cr, bx, by, WS_BTN_SIZE, WS_BTN_SIZE, WS_BTN_R);
        cairo_stroke(cr);
    }
    sys_draw_text(cr, bx, by, WS_BTN_SIZE, WS_BTN_SIZE, label, FONT_SIZE,
                  text[0], text[1], text[2], text[3],
                  PANGO_ELLIPSIZE_NONE, PANGO_ALIGN_CENTER);
}

/* ---------------------------------------------------------------------------
 * On-screen keyboard layout, drawing and key injection
 * ------------------------------------------------------------------------- */

enum osk_action {
    OSK_ACT_KEY = 0,
    OSK_ACT_SHIFT,
    OSK_ACT_BIGTEXT,
    OSK_ACT_CTRL,
    OSK_ACT_ALT,
    OSK_ACT_SUPER,
};

struct osk_key {
    const char *label;
    const char *shift_label;
    uint32_t code;
    double units;
    enum osk_action action;
};

/* Hover/press indices encode the row and column as row * OSK_ROW_STRIDE + col.
 * 32 is comfortably above the widest row and keeps the arithmetic obvious. */
#define OSK_ROW_STRIDE 32

static const struct osk_key osk_row0[] = {
    { "`", "~", KEY_GRAVE, 1.0, OSK_ACT_KEY },
    { "1", "!", KEY_1, 1.0, OSK_ACT_KEY },
    { "2", "@", KEY_2, 1.0, OSK_ACT_KEY },
    { "3", "#", KEY_3, 1.0, OSK_ACT_KEY },
    { "4", "$", KEY_4, 1.0, OSK_ACT_KEY },
    { "5", "%", KEY_5, 1.0, OSK_ACT_KEY },
    { "6", "^", KEY_6, 1.0, OSK_ACT_KEY },
    { "7", "&", KEY_7, 1.0, OSK_ACT_KEY },
    { "8", "*", KEY_8, 1.0, OSK_ACT_KEY },
    { "9", "(", KEY_9, 1.0, OSK_ACT_KEY },
    { "0", ")", KEY_0, 1.0, OSK_ACT_KEY },
    { "-", "_", KEY_MINUS, 1.0, OSK_ACT_KEY },
    { "=", "+", KEY_EQUAL, 1.0, OSK_ACT_KEY },
    { "Backspace", NULL, KEY_BACKSPACE, 2.0, OSK_ACT_KEY },
};

static const struct osk_key osk_row1[] = {
    { "Tab", NULL, KEY_TAB, 1.5, OSK_ACT_KEY },
    { "q", "Q", KEY_Q, 1.0, OSK_ACT_KEY },
    { "w", "W", KEY_W, 1.0, OSK_ACT_KEY },
    { "e", "E", KEY_E, 1.0, OSK_ACT_KEY },
    { "r", "R", KEY_R, 1.0, OSK_ACT_KEY },
    { "t", "T", KEY_T, 1.0, OSK_ACT_KEY },
    { "y", "Y", KEY_Y, 1.0, OSK_ACT_KEY },
    { "u", "U", KEY_U, 1.0, OSK_ACT_KEY },
    { "i", "I", KEY_I, 1.0, OSK_ACT_KEY },
    { "o", "O", KEY_O, 1.0, OSK_ACT_KEY },
    { "p", "P", KEY_P, 1.0, OSK_ACT_KEY },
    { "[", "{", KEY_LEFTBRACE, 1.0, OSK_ACT_KEY },
    { "]", "}", KEY_RIGHTBRACE, 1.0, OSK_ACT_KEY },
    { "\\", "|", KEY_BACKSLASH, 1.5, OSK_ACT_KEY },
};

static const struct osk_key osk_row2[] = {
    { "Aa", NULL, 0, 1.75, OSK_ACT_BIGTEXT },
    { "a", "A", KEY_A, 1.0, OSK_ACT_KEY },
    { "s", "S", KEY_S, 1.0, OSK_ACT_KEY },
    { "d", "D", KEY_D, 1.0, OSK_ACT_KEY },
    { "f", "F", KEY_F, 1.0, OSK_ACT_KEY },
    { "g", "G", KEY_G, 1.0, OSK_ACT_KEY },
    { "h", "H", KEY_H, 1.0, OSK_ACT_KEY },
    { "j", "J", KEY_J, 1.0, OSK_ACT_KEY },
    { "k", "K", KEY_K, 1.0, OSK_ACT_KEY },
    { "l", "L", KEY_L, 1.0, OSK_ACT_KEY },
    { ";", ":", KEY_SEMICOLON, 1.0, OSK_ACT_KEY },
    { "'", "\"", KEY_APOSTROPHE, 1.0, OSK_ACT_KEY },
    { "Enter", NULL, KEY_ENTER, 2.25, OSK_ACT_KEY },
};

static const struct osk_key osk_row3[] = {
    { "Shift", NULL, KEY_LEFTSHIFT, 2.25, OSK_ACT_SHIFT },
    { "z", "Z", KEY_Z, 1.0, OSK_ACT_KEY },
    { "x", "X", KEY_X, 1.0, OSK_ACT_KEY },
    { "c", "C", KEY_C, 1.0, OSK_ACT_KEY },
    { "v", "V", KEY_V, 1.0, OSK_ACT_KEY },
    { "b", "B", KEY_B, 1.0, OSK_ACT_KEY },
    { "n", "N", KEY_N, 1.0, OSK_ACT_KEY },
    { "m", "M", KEY_M, 1.0, OSK_ACT_KEY },
    { ",", "<", KEY_COMMA, 1.0, OSK_ACT_KEY },
    { ".", ">", KEY_DOT, 1.0, OSK_ACT_KEY },
    { "/", "?", KEY_SLASH, 1.0, OSK_ACT_KEY },
    { "Shift", NULL, KEY_LEFTSHIFT, 2.25, OSK_ACT_SHIFT },
};

static const struct osk_key osk_row4[] = {
    { "Esc", NULL, KEY_ESC, 1.25, OSK_ACT_KEY },
    { "Ctrl", NULL, KEY_LEFTCTRL, 1.25, OSK_ACT_CTRL },
    { "Alt", NULL, KEY_LEFTALT, 1.25, OSK_ACT_ALT },
    { "Super", NULL, KEY_LEFTMETA, 1.25, OSK_ACT_SUPER },
    { "Space", NULL, KEY_SPACE, 5.0, OSK_ACT_KEY },
    { "←", NULL, KEY_LEFT, 1.0, OSK_ACT_KEY },
    { "↑", NULL, KEY_UP, 1.0, OSK_ACT_KEY },
    { "↓", NULL, KEY_DOWN, 1.0, OSK_ACT_KEY },
    { "→", NULL, KEY_RIGHT, 1.0, OSK_ACT_KEY },
};

static const struct osk_key *const osk_rows[OSK_ROWS] = {
    osk_row0, osk_row1, osk_row2, osk_row3, osk_row4,
};

static const size_t osk_row_counts[OSK_ROWS] = {
    sizeof(osk_row0) / sizeof(osk_row0[0]),
    sizeof(osk_row1) / sizeof(osk_row1[0]),
    sizeof(osk_row2) / sizeof(osk_row2[0]),
    sizeof(osk_row3) / sizeof(osk_row3[0]),
    sizeof(osk_row4) / sizeof(osk_row4[0]),
};


static const char *
bar_app_tip_label(double *cx)
{
    struct hover_target target = g_bar_app_tip.target;
    if (!g_bar_app_tip.shown || target.kind == HOVER_NONE) return NULL;
    if (target.kind == HOVER_PINNED) {
        int i = target.index;
        if (i >= 0 && i < g_box.n_pl && g_app.pinned[i] < g_app.n_apps) {
            if (cx) *cx = g_box.pl[i].x + g_box.pl[i].w / 2.0;
            return g_app.apps[g_app.pinned[i]].name;
        }
    } else if (target.kind == HOVER_GROUP) {
        int gi = target.index;
        if (gi >= 0 && gi < g_box.n_taskbar_groups) {
            struct taskbar_group *tg = &g_box.taskbar_groups[gi];
            if (cx) *cx = tg->x + tg->w / 2.0;
            if (tg->n_windows > 0) {
                const char *tip = g_toplevels[tg->windows[0]].title;
                if (tip && *tip) return tip;
                return g_toplevels[tg->windows[0]].app_id;
            }
        }
    }
    return NULL;
}

static int
bar_app_tip_popup_h(void)
{
    double cx = 0;
    return (bar_app_tip_label(&cx) && *bar_app_tip_label(&cx)) ?
           (int)(FONT_SIZE + 16) : 0;
}

/* Height the open flyouts on the shared strip need: the tallest open panel
 * (the tooltip counts only when nothing else is open). This sizes fresh
 * surfaces and decides whether an existing surface fits (see
 * flyout_update_size()); it no longer defines where panels anchor -- that
 * is the surface height (bar_y_offset()). The keyboard lives on its own
 * surface and deliberately does not contribute. */
/* True when the only thing on the flyout strip is the bar-app tooltip:
 * no panel is open, so the popup takes no grab and a compositor dismissal
 * just tears it down. */
static int dnd_in_progress(void);

static int
flyout_tip_only(void)
{
    return bar_app_tip_popup_h() > 0 &&
           !g_gpopup.open && !g_cpop.open && !g_volpop.open &&
           !g_tm.open && !g_wspop.open && !g_npop.open &&
           !g_calpop.open && !g_wlp.open;
}

/* Soft popups: the only thing on the strip is a hint that should not take an
 * xdg_popup grab -- the bar-app tooltip, or the group preview opened by
 * hovering an app icon (it must not steal keyboard focus from the app the
 * user is working in, and it dismisses itself when the pointer leaves). */
static int
flyout_soft_only(void)
{
    /* Never grab while a drag-and-drop is in progress. The seat keeps a
     * single pointer/keyboard grab, so an xdg_popup grab started mid-drag
     * replaces the drag's grabs and orphans the drag: the source never
     * receives drop/cancel and its icon sticks to the cursor. */
    if (dnd_in_progress())
        return 1;
    if (g_gpopup.open && g_gpopup.hover_opened) {
        return !g_cpop.open && !g_volpop.open && !g_tm.open &&
               !g_wspop.open && !g_npop.open && !g_calpop.open &&
               !g_wlp.open;
    }
    return flyout_tip_only();
}

static int
flyout_other_height(void)
{
    int ph = 0;
    if (g_gpopup.open) {
        if (g_gpopup.animating) {
            double mh = ceil(fmax(g_gpopup.anim_start_h, g_gpopup.anim_target_h));
            ph = (int)mh;
        } else
            ph = g_gpopup.h;
    }
    int cph = g_cpop.open ? (int)g_cpop.h : 0;
    int vh = g_volpop.open ? volpop_height() : 0;
    int th = g_tm.open ? g_tm.height : 0;
    int wh = g_wspop.open ? wspop_height() : 0;
    /* A notification sheet sliding closed counts at full height only while
     * it is the only thing up (so its surface stays up under the slide);
     * alongside a surviving popup it must not inflate the height that
     * popup needs -- that height drives fresh-surface sizing and the
     * close-ease travel capture. The surface itself is never shrunk under
     * either panel, so excluding it here is safe. */
    int nh = (g_npop.open && !g_npop.closing) ? notif_height() : 0;
    int ch = g_calpop.open ? calpop_height() : 0;
    int wlh = g_wlp.open ? wlp_height() : 0;
    /* Flyouts share one strip and are normally mutually exclusive, so the
     * tallest open panel sets the height. Taking the max (instead of the
     * sum) lets the wallpaper picker overlay the full-height notification
     * panel without pushing the strip off the top of the screen. */
    int base = 0;
    int hs[] = { ph, cph, vh, th, wh, nh, ch, wlh };
    for (size_t i = 0; i < sizeof(hs) / sizeof(hs[0]); i++)
        if (hs[i] > base) base = hs[i];
    if (base == 0 && g_npop.open && g_npop.closing)
        base = notif_height();
    if (base == 0) {
        int tip_h = bar_app_tip_popup_h();
        if (tip_h > 0) base = tip_h + 5; /* 5px gap above bar */
    }
    return base;
}

static double
osk_body_h(void)
{
    return 2.0 * OSK_PAD + OSK_ROWS * OSK_KEY_H +
           (OSK_ROWS - 1) * OSK_KEY_GAP;
}

static double
osk_row_y(int row)
{
    return g_osk.y + OSK_PAD + (double)row * (OSK_KEY_H + OSK_KEY_GAP);
}

static void
osk_recalc_geometry(void)
{
    g_osk.w = OSK_WIDTH;
    double max_w = g_bar.width;
    if (g_osk.w > max_w)
        g_osk.w = max_w;
    if (g_osk.w < 1.0)
        g_osk.w = 1.0;

    double x = (g_bar.width - g_osk.w) / 2.0;
    if (g_bar.menu_open) {
        /* The launcher panel occupies the left edge of the bar. Slide the
         * keyboard clear of it, leaving the same gap a panel keeps from the
         * bar. The launcher is power column + app list + mid-pinned column, so
         * the right edge has to include MENU_MID_GAP as well. If the output is
         * too narrow to fit both side by side, push the keyboard as far right
         * as it can go instead of leaving it centred behind the launcher. */
        double menu_right = POWER_COL_W + MENU_WIDTH +
                            MENU_MID_GAP;
        double max_x = g_bar.width - g_osk.w;
        if (max_x < 0) max_x = 0;
        double shifted = menu_right;
        if (shifted > max_x) shifted = max_x;
        x = shifted;
    }
    g_osk.x_target = x;
    g_osk.y = 0.0;
    g_osk.h = osk_body_h();
}

static void
osk_key_slot(int row, size_t col, double *x, double *w)
{
    double total = 0.0;
    size_t n = osk_row_counts[row];

    for (size_t i = 0; i < n; i++)
        total += osk_rows[row][i].units;

    double inner_x = g_osk.x + OSK_PAD;
    double inner_w = g_osk.w - 2.0 * OSK_PAD;
    double slot_x = inner_x;
    for (size_t i = 0; i < col; i++)
        slot_x += inner_w * osk_rows[row][i].units / total;

    double slot_w = inner_w * osk_rows[row][col].units / total;
    *x = slot_x + OSK_KEY_GAP / 2.0;
    *w = slot_w - OSK_KEY_GAP;
    if (*w < 1.0)
        *w = 1.0;
}

static int
osk_hit_test(double px, double py)
{
    if (!g_osk.open)
        return -1;

    for (int row = 0; row < OSK_ROWS; row++) {
        double y = osk_row_y(row);
        if (py < y || py > y + OSK_KEY_H)
            continue;

        size_t n = osk_row_counts[row];
        for (size_t col = 0; col < n; col++) {
            double x, w;
            osk_key_slot(row, col, &x, &w);
            if (px >= x && px <= x + w)
                return row * OSK_ROW_STRIDE + (int)col;
        }
    }
    return -1;
}

static int
osk_create_keyboard(void)
{
    if (g_wl.vk)
        return 1;
    if (!g_wl.vk_mgr || !g_wl.seat)
        return 0;

    if (!g_wl.xkb_ctx)
        g_wl.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!g_wl.xkb_ctx)
        return 0;

    /* Upload the compositor's own keymap when we have one (the physical
     * keyboard handler keeps it parsed), so the OSK types in the user's
     * layout instead of a hardcoded "us". Fall back to "us" only when no
     * compositor keymap has arrived yet. */
    struct xkb_keymap *km = g_wl.xkb_keymap
        ? xkb_keymap_ref(g_wl.xkb_keymap) : NULL;
    if (!km) {
        struct xkb_rule_names names = {
            .rules = NULL,
            .model = NULL,
            .layout = "us",
            .variant = NULL,
            .options = NULL,
        };
        km = xkb_keymap_new_from_names(g_wl.xkb_ctx, &names,
                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    if (!km)
        return 0;

    /* wlroots' virtual keyboard forwards key events with update_state off,
     * so modifier state has to be supplied through the protocol's explicit
     * modifiers request.  Resolve the masks from the same keymap we upload. */
    xkb_mod_index_t mi;
    mi = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_SHIFT);
    g_wl.vk_mod_shift = (mi == XKB_MOD_INVALID) ? 0 : 1u << mi;
    mi = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_CTRL);
    g_wl.vk_mod_ctrl = (mi == XKB_MOD_INVALID) ? 0 : 1u << mi;
    mi = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_ALT);
    g_wl.vk_mod_alt = (mi == XKB_MOD_INVALID) ? 0 : 1u << mi;
    mi = xkb_keymap_mod_get_index(km, XKB_MOD_NAME_LOGO);
    g_wl.vk_mod_super = (mi == XKB_MOD_INVALID) ? 0 : 1u << mi;

    char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(km);
    if (!str)
        return 0;

    size_t len = strlen(str) + 1;
    int fd = memfd_create("jtlab-osk-keymap", 0);
    if (fd < 0) {
        free(str);
        return 0;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    int ok = 1;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, str + off, len - off);
        if (n <= 0) {
            ok = 0;
            break;
        }
        off += (size_t)n;
    }
    free(str);
    if (!ok) {
        close(fd);
        return 0;
    }

    g_wl.vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
        g_wl.vk_mgr, g_wl.seat);
    if (!g_wl.vk) {
        close(fd);
        return 0;
    }
    zwp_virtual_keyboard_v1_keymap(g_wl.vk,
        WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)len);
    close(fd);
    wl_display_flush(g_wl.display);
    return 1;
}

static void
osk_send_key(uint32_t code, int shift, int ctrl, int alt, int super)
{
    if (!g_wl.vk)
        return;

    uint32_t mods = 0;
    if (shift) mods |= g_wl.vk_mod_shift;
    if (ctrl) mods |= g_wl.vk_mod_ctrl;
    if (alt) mods |= g_wl.vk_mod_alt;
    if (super) mods |= g_wl.vk_mod_super;

    uint32_t t = (uint32_t)now_ms();
    if (ctrl)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTCTRL,
            WL_KEYBOARD_KEY_STATE_PRESSED);
    if (alt)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTALT,
            WL_KEYBOARD_KEY_STATE_PRESSED);
    if (super)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTMETA,
            WL_KEYBOARD_KEY_STATE_PRESSED);
    if (shift)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTSHIFT,
            WL_KEYBOARD_KEY_STATE_PRESSED);

    /* The compositor does not derive modifier state from the virtual
     * keyboard's key events, so publish it explicitly for the chord. */
    if (mods)
        zwp_virtual_keyboard_v1_modifiers(g_wl.vk, mods, 0, 0, 0);

    zwp_virtual_keyboard_v1_key(g_wl.vk, t, code,
        WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(g_wl.vk, t, code,
        WL_KEYBOARD_KEY_STATE_RELEASED);

    if (mods)
        zwp_virtual_keyboard_v1_modifiers(g_wl.vk, 0, 0, 0, 0);

    if (shift)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTSHIFT,
            WL_KEYBOARD_KEY_STATE_RELEASED);
    if (super)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTMETA,
            WL_KEYBOARD_KEY_STATE_RELEASED);
    if (alt)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTALT,
            WL_KEYBOARD_KEY_STATE_RELEASED);
    if (ctrl)
        zwp_virtual_keyboard_v1_key(g_wl.vk, t, KEY_LEFTCTRL,
            WL_KEYBOARD_KEY_STATE_RELEASED);

    wl_display_flush(g_wl.display);
}

static void
osk_press_flash_stop(void)
{
    if (g_osk.press_key < 0)
        return;
    g_osk.press_key = -1;
    g_bar.osk_ps.needs_render = 1;
}

/* Light the key up while the pointer button is down; the release clears it.
 * Keeping it latched to the button (rather than a timer) means holding a key
 * leaves it visibly pressed for as long as the user holds it. */
static void
osk_press_flash(int idx)
{
    g_osk.press_key = idx;
    g_bar.osk_ps.needs_render = 1;
}

static void
osk_repeat_stop(void)
{
    if (g_osk.repeat_src) {
        g_source_destroy(g_osk.repeat_src);
        g_osk.repeat_src = NULL;
    }
    g_osk.repeat_key = -1;
}

static gboolean
osk_repeat_tick(gpointer data)
{
    (void)data;
    if (g_osk.repeat_key < 0) {
        g_osk.repeat_src = NULL;
        return G_SOURCE_REMOVE;
    }
    /* A single timer runs at the repeat rate; the first repeat is held off
     * until the initial delay has passed. */
    if (now_ms() - g_osk.repeat_start_ms < OSK_REPEAT_DELAY_MS)
        return G_SOURCE_CONTINUE;
    osk_send_key(g_osk.repeat_code, g_osk.rep_shift, g_osk.rep_ctrl,
                 g_osk.rep_alt, g_osk.rep_super);
    return G_SOURCE_CONTINUE;
}

/* Capture the one-shot modifier state now: osk_press() clears it after the
 * first key, but every repeat of a chord should keep the same modifiers. */
static void
osk_repeat_start(int idx, const struct osk_key *k)
{
    osk_repeat_stop();
    g_osk.repeat_key = idx;
    g_osk.repeat_code = k->code;
    g_osk.rep_shift = g_osk.shift;
    g_osk.rep_ctrl = g_osk.ctrl;
    g_osk.rep_alt = g_osk.alt;
    g_osk.rep_super = g_osk.super;
    g_osk.repeat_start_ms = now_ms();
    GSource *src = g_timeout_source_new(OSK_REPEAT_MS);
    g_source_set_callback(src, osk_repeat_tick, NULL, NULL);
    g_source_attach(src, g_sni.glib_ctx);
    g_osk.repeat_src = src;
    g_source_unref(src);
}

static void
osk_key_release(void)
{
    osk_press_flash_stop();
    osk_repeat_stop();
}

static void
osk_press(int idx)
{
    int row = idx / OSK_ROW_STRIDE;
    int col = idx % OSK_ROW_STRIDE;
    if (row < 0 || row >= OSK_ROWS || col < 0 ||
        (size_t)col >= osk_row_counts[row])
        return;

    const struct osk_key *k = &osk_rows[row][(size_t)col];
    osk_press_flash(idx);
    /* Modifier toggles latch instead of typing, so only real keys repeat. */
    if (k->action == OSK_ACT_KEY)
        osk_repeat_start(idx, k);
    switch (k->action) {
    case OSK_ACT_SHIFT:
        g_osk.shift = !g_osk.shift;
        break;
    case OSK_ACT_BIGTEXT:
        g_osk.bigtext = !g_osk.bigtext;
        break;
    case OSK_ACT_CTRL:
        g_osk.ctrl = !g_osk.ctrl;
        break;
    case OSK_ACT_ALT:
        g_osk.alt = !g_osk.alt;
        break;
    case OSK_ACT_SUPER:
        g_osk.super = !g_osk.super;
        break;
    case OSK_ACT_KEY:
        osk_send_key(k->code, g_osk.shift, g_osk.ctrl,
                     g_osk.alt, g_osk.super);
        /* Modifiers are one-shot: a chord is the modifier latch followed by
         * one key, then everything returns to the base layer. */
        g_osk.shift = 0;
        g_osk.ctrl = 0;
        g_osk.alt = 0;
        g_osk.super = 0;
        break;
    default:
        break;
    }
    render_request();
}

static PangoFontDescription *
osk_label_font(int big)
{
    static PangoFontDescription *normal, *large;
    static unsigned gen;
    PangoFontDescription **fd = big ? &large : &normal;
    if (gen != g_font_gen) {
        if (normal) {
            pango_font_description_free(normal);
            normal = NULL;
        }
        if (large) {
            pango_font_description_free(large);
            large = NULL;
        }
        gen = g_font_gen;
    }
    if (!*fd) {
        *fd = font_desc_new(big ? FONT_SIZE * 2.0 : FONT_SIZE);
    }
    return *fd;
}

static void
osk_draw_key(cairo_t *cr, PangoLayout *pl, const struct osk_key *k,
             double x, double y, double w, int active, int hover, int press)
{
    double h = OSK_KEY_H;

    /* A press flash outranks the latched-modifier accent so the click is
     * always visible, even on Shift/Ctrl/Aa. */
    if (press)
        cairo_set_source_rgba(cr, COLOR(OSK_PRESS_HEX), OSK_PRESS_A);
    else if (active)
        cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.95);
    else if (hover)
        cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
    else
        cairo_set_source_rgba(cr, COLOR(PBCOLOR), 0.30);
    cairo_new_path(cr);
    rounded_rect(cr, x, y, w, h, OSK_KEY_R);
    cairo_fill(cr);

    const char *label = (g_osk.shift && k->shift_label) ? k->shift_label
                                                        : k->label;
    /* The "Aa" toggle doubles the size of single-character keycaps.  Word
     * labels such as Backspace and Shift stay at the base size: at twice
     * the height they no longer fit inside their key. */
    int single = label[0] && !label[1];
    pango_layout_set_font_description(pl,
        osk_label_font(single && g_osk.bigtext));
    pango_layout_set_text(pl, label, -1);
    pango_layout_set_width(pl, -1);
    int tw, th;
    pango_layout_get_pixel_size(pl, &tw, &th);

    if (press)
        /* Light press fill, so keep the label dark for contrast. */
        cairo_set_source_rgba(cr, COLOR(BG_HEX), 1.0);
    else if (active)
        /* Latched modifiers sit on the accent fill; white reads best there. */
        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
    else if (k->code == KEY_ENTER)
        cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
    else
        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.95);
    cairo_move_to(cr, snap_px(x + (w - (double)tw) / 2.0),
                  snap_px(y + (h - (double)th) / 2.0));
    pango_cairo_show_layout(cr, pl);
}

static void
osk_draw(cairo_t *cr, PangoLayout *pl)
{
    double body_h = g_osk.h;
    panel_begin(cr, g_osk.x, g_osk.y, g_osk.w, body_h,
                0, 0, 0.0);

    for (int row = 0; row < OSK_ROWS; row++) {
        double y = osk_row_y(row);
        size_t n = osk_row_counts[row];
        for (size_t col = 0; col < n; col++) {
            double x, w;
            osk_key_slot(row, col, &x, &w);

            const struct osk_key *k = &osk_rows[row][col];
            int active = 0;
            switch (k->action) {
            case OSK_ACT_SHIFT: active = g_osk.shift; break;
            case OSK_ACT_BIGTEXT: active = g_osk.bigtext; break;
            case OSK_ACT_CTRL: active = g_osk.ctrl; break;
            case OSK_ACT_ALT: active = g_osk.alt; break;
            case OSK_ACT_SUPER: active = g_osk.super; break;
            case OSK_ACT_KEY:
            default:
                break;
            }

            int idx = row * OSK_ROW_STRIDE + (int)col;
            osk_draw_key(cr, pl, k, x, y, w, active,
                         g_osk.hover_key == idx, g_osk.press_key == idx);
        }
    }

    cairo_restore(cr);
}

static void
osk_open(void)
{
    if (g_osk.open)
        return;

    (void)osk_create_keyboard();

    /* A previous instance may still be easing out; reclaim the surface rather
     * than letting its teardown fire under the new keyboard. */
    if (g_osk_trans.closing) {
        transition_cancel(&g_osk_trans);
        osk_surface_destroy(&g_bar);
    }

    g_osk.open = 1;
    g_osk.hover_key = -1;
    osk_key_release();
    g_osk.shift = 0;
    g_osk.bigtext = 0;
    g_osk.ctrl = 0;
    g_osk.alt = 0;
    g_osk.super = 0;
    osk_recalc_geometry();
    osk_x_anim_stop();
    g_osk.x = g_osk.x_target;
    osk_surface_create(&g_bar);

    render_request();
}

static void
osk_close(void)
{
    if (!g_osk.open)
        return;

    g_osk.open = 0;
    g_osk.hover_key = -1;
    osk_key_release();
    g_osk.shift = 0;
    g_osk.bigtext = 0;
    g_osk.ctrl = 0;
    g_osk.alt = 0;
    g_osk.super = 0;
    osk_x_anim_stop();
    osk_surface_close(&g_bar);
    render_request();
}

static void
osk_resume(void)
{
    if (!g_osk.suspended)
        return;
    g_osk.suspended = 0;
    osk_open();
}

static void
osk_toggle(void)
{
    if (g_osk.open) {
        osk_close();
    } else {
        close_all_popups();
        osk_open();
    }
}

static void
draw_tiling_icon(cairo_t *cr, double x, double y, double sz, int active)
{
    double ix = x + 2.0;
    double iy = y + 2.5;
    double iw = sz - 4.0;
    double ih = sz - 5.0;

    cairo_set_line_width(cr, 1.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_source_rgba(cr, COLOR(active ? g_theme.accent : FG_HEX),
                          active ? 1.0 : 0.85);

    {
        double back = 2.0;
        cairo_new_path(cr);
        rounded_rect(cr, ix + back, iy, iw - back, ih - back, 1.5);
        cairo_stroke(cr);
        cairo_new_path(cr);
        rounded_rect(cr, ix, iy + back, iw - back, ih - back, 1.5);
        cairo_stroke(cr);
    }
}

static void
draw_osk_icon(cairo_t *cr, double x, double y, double sz, int active)
{
    double ix = x + 1.5;
    double iy = y + 3.5;
    double iw = sz - 3.0;
    double ih = sz - 7.0;

    cairo_set_line_width(cr, 1.3);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, COLOR(active ? g_theme.accent : FG_HEX),
                          active ? 1.0 : 0.85);
    cairo_new_path(cr);
    rounded_rect(cr, ix, iy, iw, ih, 2.0);
    cairo_stroke(cr);

    for (int i = 0; i < 3; i++) {
        double kx = ix + iw * (0.25 + 0.25 * (double)i);
        double ky = iy + ih * 0.42;
        cairo_new_path(cr);
        cairo_arc(cr, kx, ky, 0.8, 0, 2 * M_PI);
        cairo_fill(cr);
    }

    cairo_move_to(cr, ix + iw * 0.30, iy + ih * 0.72);
    cairo_line_to(cr, ix + iw * 0.70, iy + ih * 0.72);
    cairo_stroke(cr);
}

static void
gaming_mode_draw(cairo_t *cr)
{
    double box_x = g_gaming.box_x;
    double box_y = g_gaming.box_y;
    double box_w = g_gaming.box_w;
    double box_h = g_gaming.box_h;
    int on = g_gaming.on;

    cairo_new_path(cr);
    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.04);
    rounded_rect(cr, box_x, box_y, box_w, box_h, WS_WP_BTN_R);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.10);
    cairo_set_line_width(cr, 1.0);
    cairo_new_path(cr);
    rounded_rect(cr, box_x, box_y, box_w, box_h, WS_WP_BTN_R);
    cairo_stroke(cr);

    double label_x = box_x + 10;
    double label_w = g_gaming.toggle_x - 8 - label_x;
    sys_draw_text(cr, label_x, box_y + 6, label_w, 18,
                  "Gaming mode (low latency)", SYS_FONT_SMALL,
                  COLOR(FG_HEX), on ? 0.95 : 0.80,
                  PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
    sys_draw_text(cr, label_x, box_y + 26, label_w, 16,
                  "Off for normal PC use (smoother browsing)", SYS_FONT_SMALL,
                  0.95, 0.70, 0.40, 0.95,
                  PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);

    draw_toggle(cr, g_gaming.toggle_x, g_gaming.toggle_y,
                BLUE_TOGGLE_W, BLUE_TOGGLE_H, on,
                g_theme.accent, 0);
}

/* Night light control drawn at the top of the notification quick-actions card.
 * g_nl carries the layout so the same box geometry drives drawing and hit
 * testing; the hover flags live on the notification popup. */
static void
night_light_draw(cairo_t *cr)
{
    double box_x = g_nl.box_x;
    double box_y = g_nl.box_y;
    double box_w = g_nl.box_w;
    double box_h = g_nl.box_h;
    double hc = box_y + BLUE_HEADER_H / 2.0;
    int bl_hover = g_npop.hover_night;
    int ton = g_nl.on;

    if (bl_hover) {
        draw_hover_row(cr, box_x, box_y, box_w, box_h,
                       WS_WP_BTN_R, MENU_HOVER_A);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.20);
    } else {
        cairo_new_path(cr);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.04);
        rounded_rect(cr, box_x, box_y, box_w, box_h, WS_WP_BTN_R);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.10);
    }
    cairo_set_line_width(cr, 1.0);
    cairo_new_path(cr);
    rounded_rect(cr, box_x, box_y, box_w, box_h, WS_WP_BTN_R);
    cairo_stroke(cr);

    /* Moon icon (crescent): one closed path -- the major arc of the
     * moon disc back along the arc of the offset cut circle between
     * their two intersection points, the same two-arc trick the
     * suspend icon uses. This replaces painting a disc and then a
     * second disc in the panel background colour over it: that
     * assumed everything under the icon is exactly BG_HEX, which the
     * card fill (and its hover fill) are not, so the bite showed as a
     * black disc. A single filled path paints nothing behind the
     * crescent, on any background. */
    double mr = WS_WP_ICON / 2.0;
    double mx = box_x + 10 + mr;
    double kx = mx + mr * 0.45;             /* cut circle centre */
    double ky = hc - mr * 0.15;
    double kr = mr * 0.72;
    double dx = kx - mx, dy = ky - hc;
    double dist = sqrt(dx * dx + dy * dy);
    double along = (mr * mr - kr * kr + dist * dist) / (2 * dist);
    double hh = sqrt(fmax(mr * mr - along * along, 0.0));
    double ux = dx / dist, uy = dy / dist;
    double base_x = mx + along * ux, base_y = hc + along * uy;
    /* The two circle intersections; south is the further down-screen
     * (larger y), north the other. */
    double p1x = base_x + hh * (-uy), p1y = base_y + hh * ux;
    double p2x = base_x - hh * (-uy), p2y = base_y - hh * ux;
    double south_x = p1y > p2y ? p1x : p2x;
    double south_y = fmax(p1y, p2y);
    double north_x = p1y > p2y ? p2x : p1x;
    double north_y = fmin(p1y, p2y);
    double a_south = atan2(south_y - hc, south_x - mx);
    double a_north = atan2(north_y - hc, north_x - mx);
    if (a_south < 0) a_south += 2 * M_PI;
    if (a_north < 0) a_north += 2 * M_PI;
    cairo_set_source_rgba(cr, COLOR(FG_HEX), ton ? 0.95 : 0.6);
    cairo_new_path(cr);
    /* Outer boundary: the long way round the disc, through the west
     * point (a_south < PI < a_north for this offset). */
    cairo_arc(cr, mx, hc, mr, a_south, a_north);
    /* Inner boundary: back along the cut circle the short way through
     * its west point, which is the part inside the disc. */
    cairo_arc_negative(cr, kx, ky, kr,
                       atan2(north_y - ky, north_x - kx),
                       atan2(south_y - ky, south_x - kx));
    cairo_close_path(cr);
    cairo_fill(cr);

    /* Header label */
    double label_x = box_x + 10 + 2 * mr + 8;
    double label_w = g_nl.toggle_x - 8 - label_x;
    if (label_w < 0) label_w = 0;
    sys_draw_text(cr, label_x, box_y, label_w, BLUE_HEADER_H,
                  "Night light", FONT_SIZE,
                  COLOR(FG_HEX), ton ? 0.95 : 0.7,
                  PANGO_ELLIPSIZE_NONE, PANGO_ALIGN_LEFT);

    /* On/off toggle */
    draw_toggle(cr, g_nl.toggle_x, g_nl.toggle_y,
                BLUE_TOGGLE_W, BLUE_TOGGLE_H, ton,
                g_theme.accent, g_npop.hover_night_toggle);

    /* Temperature slider */
    draw_slider(cr, g_nl.sx, g_nl.sy,
                g_nl.sxmax - g_nl.sx, BLUE_SLIDER_H,
                g_nl.pct, g_theme.accent, ton ? 1.0 : 0.45);

    char tlab[16];
    snprintf(tlab, sizeof(tlab), "%dK", blue_cur_temp());
    sys_draw_text(cr, g_nl.sxmax, g_nl.sy - 10, 46, 20,
                  tlab, FONT_SIZE,
                  COLOR(FG_HEX), ton ? 0.95 : 0.55,
                  PANGO_ELLIPSIZE_NONE, PANGO_ALIGN_RIGHT);
}

/* Wi-Fi icon shared by the bar's network status glyph and the
 * notification panel's Wi-Fi toggle: a filled dot with three arcs
 * above it (205-335 degrees). Proportions are the bar icon's (drawn
 * in a 16px box) scaled to sz; the caller sets the source colour and
 * stroke width/caps, which differ between the bar (1.8px) and the
 * panel (WS_ICON_LW). cx,cy is the centre of the icon box. */
static void
draw_wifi_icon(cairo_t *cr, double cx, double cy, double sz)
{
    double dot_y = cy + sz * (3.5 / 16.0);
    cairo_new_path(cr);
    cairo_arc(cr, cx, dot_y, sz * (1.6 / 16.0), 0, 2 * M_PI);
    cairo_fill(cr);
    for (int k = 0; k < 3; k++) {
        cairo_new_path(cr);
        cairo_arc(cr, cx, dot_y, sz * ((3.2 + k * 2.7) / 16.0),
                  205 * M_PI / 180.0, 335 * M_PI / 180.0);
        cairo_stroke(cr);
    }
}

/* Radio glyphs for the bottom row of the quick-actions card, drawn in the
 * 14px icon box the action buttons use, in the same stroked round-cap
 * design as the bar icons. The caller sets the source colour, line
 * width and caps; these only lay down paths. */
static void
draw_radio_glyph(cairo_t *cr, int radio, double cx, double cy, double sz)
{
    if (radio == RADIO_WIFI) {
        draw_wifi_icon(cr, cx, cy, sz);
    } else if (radio == RADIO_BLUETOOTH) {
        double h = sz * 0.92;
        double hw = sz * 0.30;
        double top = cy - h / 2.0;
        double bot = cy + h / 2.0;
        cairo_new_path(cr);
        cairo_move_to(cr, cx, top);
        cairo_line_to(cr, cx, bot);
        cairo_move_to(cr, cx, top);
        cairo_line_to(cr, cx + hw, top + h * 0.25);
        cairo_line_to(cr, cx - hw, top + h * 0.50);
        cairo_line_to(cr, cx, bot);
        cairo_move_to(cr, cx, bot);
        cairo_line_to(cr, cx + hw, bot - h * 0.25);
        cairo_line_to(cr, cx - hw, top + h * 0.50);
        cairo_line_to(cr, cx, top);
        cairo_stroke(cr);
    } else {
        /* Airplane, top view, nose up. Stroked outline like the bar's
         * other network glyphs: fuselage, swept wings and tail fins
         * in one polygon. */
        static const double pts[][2] = {
            { 0.00, -0.50 }, { 0.10, -0.12 }, { 0.48, 0.18 },
            { 0.48, 0.32 }, { 0.11, 0.16 }, { 0.11, 0.38 },
            { 0.04, 0.50 }, { -0.04, 0.50 }, { -0.11, 0.38 },
            { -0.11, 0.16 }, { -0.48, 0.32 }, { -0.48, 0.18 },
            { -0.10, -0.12 },
        };
        cairo_new_path(cr);
        for (size_t i = 0; i < sizeof(pts) / sizeof(pts[0]); i++) {
            double x = cx + pts[i][0] * sz;
            double y = cy + pts[i][1] * sz;
            if (i == 0)
                cairo_move_to(cr, x, y);
            else
                cairo_line_to(cr, x, y);
        }
        cairo_close_path(cr);
        cairo_stroke(cr);
    }
}

/* Wi-Fi / Bluetooth / Airplane row at the bottom of the quick-actions
 * card. At rest a radio that is on fills the button with the wallpaper
 * accent (white icon and label on top); off rests like the action
 * buttons above. Hover turns every off button in the card (Speedtest /
 * Wallpaper / Screenshot included) to the MENU_HOVER_HEX fill with the
 * 0.20 border and full-alpha icon/label. A lit
 * radio keeps its accent under hover instead, lightened toward white
 * so the hover still reads: the accent must not go away. An unknown
 * radio (no NetworkManager / adapter seen yet) rests dimmed until its
 * first state read lands. */
static void
notif_radio_row_draw(cairo_t *cr)
{
    static const char *labels[RADIO_COUNT] = { "Wi-Fi", "Bluetooth", "Airplane" };
    double card_x = g_npop.rows_x;
    double card_w = g_npop.rows_w;
    double gap = 8.0;
    double btn_w = (card_w - 2 * NOTIF_BOX_PAD - gap * 2) / 3.0;
    double by = notif_radio_row_y();

    for (int i = 0; i < RADIO_COUNT; i++) {
        double bx = card_x + NOTIF_BOX_PAD + i * (btn_w + gap);
        int known = i == RADIO_WIFI ? g_radio.wifi_known :
                    i == RADIO_BLUETOOTH ? g_radio.bt_known :
                    g_radio.airplane_known;
        int on = known && (i == RADIO_WIFI ? g_radio.wifi_on :
                           i == RADIO_BLUETOOTH ? g_radio.bt_on :
                           g_radio.airplane_on);
        int hover = g_npop.hover_radio == i;

        cairo_new_path(cr);
        if (on && hover) {
            /* Keep the accent under hover, lightened toward white so
             * the hover still reads on a lit button. */
            double ar = HEX_R(g_theme.accent) + (1.0 - HEX_R(g_theme.accent)) * 0.18;
            double ag = HEX_G(g_theme.accent) + (1.0 - HEX_G(g_theme.accent)) * 0.18;
            double ab = HEX_B(g_theme.accent) + (1.0 - HEX_B(g_theme.accent)) * 0.18;
            cairo_set_source_rgba(cr, ar, ag, ab, 1.0);
        } else if (on) {
            cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.92);
        } else if (hover) {
            /* The shared card hover (see the action buttons above). */
            cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
        } else {
            cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.04);
        }
        rounded_rect(cr, bx, by, btn_w, NOTIF_RADIO_H, 6);
        cairo_fill(cr);
        cairo_new_path(cr);
        cairo_set_source_rgba(cr, COLOR(FG_HEX),
                              hover || on ? 0.20 : 0.10);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, bx, by, btn_w, NOTIF_RADIO_H, 6);
        cairo_stroke(cr);

        double ix = bx + 10;
        double ia = on || hover ? 1.0 : (known ? 0.75 : 0.35);
        double ta = on || hover ? 1.0 : (known ? 0.85 : 0.40);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), ia);
        cairo_set_line_width(cr, WS_ICON_LW);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        draw_radio_glyph(cr, i, ix + WS_WP_ICON / 2.0, by + NOTIF_RADIO_H / 2.0,
                         WS_WP_ICON);
        sys_draw_text(cr, ix + WS_WP_ICON + 7, by, btn_w - (WS_WP_ICON + 20),
                      NOTIF_RADIO_H, labels[i], SYS_FONT_SMALL,
                      COLOR(FG_HEX), ta, PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
    }
}

/* Close "x" affordance used by both the preview cards and the compact rows. */
static void
draw_close_button(cairo_t *cr, double xc, double yc, int hovered)
{
    if (hovered) {
        cairo_set_source_rgba(cr, 0.85, 0.2, 0.2, 0.9);
        cairo_new_path(cr);
        cairo_arc(cr, xc, yc, 8, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
    } else {
        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.55);
    }
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_width(cr, 1.5);
    cairo_move_to(cr, xc - 3, yc - 3);
    cairo_line_to(cr, xc + 3, yc + 3);
    cairo_stroke(cr);
    cairo_move_to(cr, xc + 3, yc - 3);
    cairo_line_to(cr, xc - 3, yc + 3);
    cairo_stroke(cr);
}

/* The flyouts that hang off the top of the bar. They live on their own layer
 * surface rather than being stacked into the bar's buffer, so opening one no
 * longer reallocates the bar or makes it repaint. They normally close their
 * siblings on open, but the wallpaper picker can deliberately overlay the
 * notification panel; either way they share the one surface, whose bottom
 * edge sits at the bar's top -- bar_y_offset() is that surface's height and
 * is what panels bottom-anchor against. */
static void
flyout_draw_group_popup(cairo_t *cr, PangoLayout *pl)
{
    if (g_gpopup.open && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        if (g_gpopup.animating) gpopup_anim_advance();
        double cur_h = g_gpopup.animating ? g_gpopup.anim_h : (double)g_gpopup.h;
        double pw = g_gpopup.animating ? g_gpopup.anim_w : (double)g_gpopup.w;
        double ph = cur_h;
        double px = g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x;
        double py = g_gpopup.y + bar_y_offset() - cur_h;
        double cur_scroll = g_gpopup.animating ? g_gpopup.anim_scroll : g_gpopup.scroll;
        double r = 0;

        panel_begin(cr, px, py, pw, ph, r, 0, 0.0);

        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            double view_x = px + MENU_PADDING;
            double view_w = pw - MENU_PADDING * 2;
            double card_h = GPOPUP_PREVIEW_CARD_H;
            double card_y = py + MENU_PADDING;
            cairo_save(cr);
            cairo_new_path(cr);
            cairo_rectangle(cr, view_x, card_y, view_w, card_h);
            cairo_clip(cr);
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                struct gpopup_preview *pv = g_gpopup.previews[i];
                double card_x = view_x + i * (GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP)
                                - cur_scroll + (pv ? pv->anim_dx : 0.0);
                if (card_x + GPOPUP_PREVIEW_CARD_W < view_x - 1) continue;
                if (card_x > view_x + view_w + 1) break;
                int tl_idx = g_gpopup.windows[i];
                const char *title = NULL;
                if (tl_idx >= 0 && tl_idx < g_n_toplevels) {
                    title = g_toplevels[tl_idx].title;
                } else {
                    int ei = pv ? pv->ext_idx : -1;
                    if (ei >= 0 && ei < g_n_ext_toplevels)
                        title = g_ext_toplevels[ei].title;
                }

                if (g_gpopup.hover_idx == i) {
                    draw_hover_row(cr, card_x, card_y, GPOPUP_PREVIEW_CARD_W, card_h, 0, MENU_HOVER_A);
                }

                /* Preview image or placeholder */
                double pv_x = card_x + 6;
                double pv_y = card_y + 6;
                double pv_w = GPOPUP_PREVIEW_CARD_W - 12;
                double pv_h = card_h - 36;
                /* Live capture if it has landed; otherwise the thumbnail
                 * preloaded in the background before the panel opened. */
                cairo_surface_t *pv_surf = NULL;
                if (pv && pv->surface &&
                    cairo_surface_status(pv->surface) == CAIRO_STATUS_SUCCESS)
                    pv_surf = pv->surface;
                else if (pv && pv->ext_handle)
                    pv_surf = gpopup_preview_cache_thumb(pv->ext_handle);
                if (pv_surf) {
                    int sw = cairo_image_surface_get_width(pv_surf);
                    int sh = cairo_image_surface_get_height(pv_surf);
                    if (sw > 0 && sh > 0) {
                        double scale = fmin(pv_w / sw, pv_h / sh);
                        double dw = sw * scale;
                        double dh = sh * scale;
                        double dx = pv_x + (pv_w - dw) / 2.0;
                        double dy = pv_y + (pv_h - dh) / 2.0;
                        cairo_save(cr);
                        cairo_rectangle(cr, pv_x, pv_y, pv_w, pv_h);
                        cairo_clip(cr);
                        cairo_translate(cr, dx, dy);
                        cairo_scale(cr, scale, scale);
                        cairo_set_source_surface(cr, pv_surf, 0, 0);
                        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
                        cairo_paint(cr);
                        cairo_restore(cr);
                    }
                } else {
                    /* No preview yet: keep area blank to avoid icon artifacts behind preview. */
                    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.06);
                    rounded_rect(cr, pv_x, pv_y, pv_w, pv_h, 6);
                    cairo_fill(cr);
                }

                /* Title */
                double text_y = card_y + card_h - 28;
                draw_vcenter_text(cr, pl, title && title[0] ? title : "(untitled)",
                                  card_x + 8, text_y, 20,
                                  COLOR(MENU_FG_HEX), 1.0,
                                  GPOPUP_PREVIEW_CARD_W - 16, 1);

                /* Close button */
                double xc = card_x + GPOPUP_PREVIEW_CARD_W - 14;
                double yc = card_y + 12;
                draw_close_button(cr, xc, yc, g_gpopup.hover_close == i);

                {
                    int is_active = (tl_idx >= 0 && tl_idx < g_n_toplevels &&
                                     g_toplevels[tl_idx].activated);
                    if (!is_active && pv && pv->ext_idx >= 0) {
                        int mi = find_wlr_toplevel_for_ext(pv->ext_idx, NULL);
                        is_active = (mi >= 0 && mi < g_n_toplevels &&
                                     g_toplevels[mi].activated);
                    }
                    if (is_active)
                        cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.95);
                    else
                        cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * 0.7);
                }
                cairo_set_line_width(cr, 1);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
                cairo_new_path(cr);
                rounded_rect(cr, card_x + 0.5, card_y + 0.5,
                             GPOPUP_PREVIEW_CARD_W - 1, card_h - 1, 0);
                cairo_stroke(cr);
            }
            cairo_restore(cr);

            /* Scrollbar */
            {
                double track_x = view_x;
                double track_y = py + ph - MENU_PADDING - 3;
                double track_w = view_w;
                double thumb_w = track_w;
                double thumb_x = track_x;
                if (g_gpopup.scroll_max > 0) {
                    thumb_w = track_w * (view_w / (view_w + g_gpopup.scroll_max));
                    if (thumb_w < 20) thumb_w = 20;
                    if (thumb_w > track_w) thumb_w = track_w;
                    thumb_x = track_x + (track_w - thumb_w) *
                              (cur_scroll / g_gpopup.scroll_max);
                }
                cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.20);
                rounded_rect(cr, track_x, track_y, track_w, 3, 1.5);
                cairo_fill(cr);
                cairo_set_source_rgba(cr, COLOR(g_theme.accent), 0.85);
                rounded_rect(cr, thumb_x, track_y, thumb_w, 3, 1.5);
                cairo_fill(cr);
            }
        } else {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                double row_y = py + MENU_PADDING + i * MENU_ROW_HEIGHT;
                if (g_gpopup.hover_idx == i) {
                    draw_hover_row(cr, px, row_y, pw, MENU_ROW_HEIGHT,
                                   0, MENU_HOVER_A);
                }
                int tl_idx = g_gpopup.windows[i];
                cairo_surface_t *icon = NULL;
                const char *title = NULL;
                if (tl_idx >= 0 && tl_idx < g_n_toplevels) {
                    icon = g_toplevels[tl_idx].icon;
                    title = g_toplevels[tl_idx].title;
                } else {
                    int ei = g_gpopup.previews[i] ? g_gpopup.previews[i]->ext_idx : -1;
                    if (ei >= 0 && ei < g_n_ext_toplevels)
                        title = g_ext_toplevels[ei].title;
                }
                double text_x = px + MENU_PADDING;
                text_x += draw_icon_fit(cr, icon, text_x, row_y,
                                        0, MENU_ROW_HEIGHT, MENU_ROW_ICON, 0);
                double xc = px + pw - MENU_PADDING - 8;
                double yc = row_y + MENU_ROW_HEIGHT / 2.0;
                double max_text_w = xc - text_x - 10;
                draw_vcenter_text(cr, pl, title && title[0] ? title : "(untitled)",
                                  text_x, row_y, MENU_ROW_HEIGHT,
                                  COLOR(MENU_FG_HEX), 1.0,
                                  max_text_w, 1);
                draw_close_button(cr, xc, yc, g_gpopup.hover_close == i);
            }
        }

        cairo_restore(cr);
    }
}

static void
flyout_draw_ctx_menu(cairo_t *cr, PangoLayout *pl)
{
    if (g_cpop.open && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        double px = g_cpop.x;
        double py = g_cpop.y;
        double pw = g_cpop.w;
        double ph = g_cpop.h;
        double r = 0;

        panel_begin(cr, px, py, pw, ph, r, 0, 0.0);

        for (int i = 0; i < g_cpop.n_items; i++) {
            double ry = py + MENU_PADDING + i * CTX_ROW_HEIGHT;

            if (g_cpop.hover == i) {
                draw_hover_row(cr, px + 1, ry, pw - 2, CTX_ROW_HEIGHT,
                               0, MENU_HOVER_A);
            }

            if (i > 0) {
                cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * 1.4);
                cairo_set_line_width(cr, 1);
                cairo_move_to(cr, px + MENU_PADDING + 4, ry);
                cairo_line_to(cr, px + pw - MENU_PADDING - 4, ry);
                cairo_stroke(cr);
            }

            draw_vcenter_text(cr, pl, cpop_label(i), px + MENU_PADDING + 2, ry,
                              CTX_ROW_HEIGHT,
                              COLOR(MENU_FG_HEX), 1.0, 0, 0);
        }

        cairo_restore(cr);
    }
}

static void
flyout_draw_tray_menu(cairo_t *cr, PangoLayout *pl)
{
    if (g_tm.open && g_tm.n_row > 0 && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        double px = g_tm.x;
        double py = g_tm.y;
        double pw = g_tm.w;
        double ph = g_tm.height;
        double r = 0;

        panel_begin(cr, px, py, pw, ph, r, 0, 0.0);

        for (int i = 0; i < g_tm.n_row; i++) {
            struct tray_menu_entry *e = &g_tm.e[g_tm.row[i].e_idx];
            /* Rows are stored panel-relative; py is the panel's y. */
            double row_y = py + g_tm.row[i].y0;
            double row_h = g_tm.row[i].y1 - g_tm.row[i].y0;

            if (e->is_separator) {
                double sy = row_y + row_h / 2.0;
                cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * 1.4);
                cairo_set_line_width(cr, 1);
                cairo_move_to(cr, px + MENU_PADDING + 4, sy);
                cairo_line_to(cr, px + pw - MENU_PADDING - 4, sy);
                cairo_stroke(cr);
                continue;
            }

            if (g_tm.hover_row == i && e->enabled) {
                draw_hover_row(cr, px + 1, row_y, pw - 2, row_h,
                               0, MENU_HOVER_A);
            }

            double text_x = px + MENU_PADDING;
            if (e->depth > 0)
                text_x += e->depth * 10;

            if (e->is_check || e->is_radio) {
                double cx = px + pw - MENU_PADDING - 8;
                double cy = row_y + row_h / 2.0;
                int state = (e->toggle_state == 1);
                if (e->is_radio) {
                    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), state ? 1.0 : 0.35);
                    cairo_set_line_width(cr, 1.5);
                    cairo_new_path(cr);
                    cairo_arc(cr, cx, cy, 5, 0, 2 * M_PI);
                    cairo_stroke(cr);
                    if (state) {
                        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
                        cairo_new_path(cr);
                        cairo_arc(cr, cx, cy, 2.6, 0, 2 * M_PI);
                        cairo_fill(cr);
                    }
                } else {
                    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), state ? 1.0 : 0.35);
                    cairo_set_line_width(cr, 2);
                    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                    cairo_move_to(cr, cx - 4.5, cy);
                    cairo_line_to(cr, cx - 1.5, cy + 3.5);
                    cairo_line_to(cr, cx + 4.5, cy - 4);
                    cairo_stroke(cr);
                }
            }

            const char *label = e->label;
            draw_vcenter_text(cr, pl, label && label[0] ? label : "", text_x,
                              row_y, row_h,
                              COLOR(MENU_FG_HEX),
                              e->enabled ? 1.0 : 0.4, 0, 0);
        }

        cairo_restore(cr);
    }
}

static void
flyout_draw_volume(cairo_t *cr, PangoLayout *pl)
{
    if (g_volpop.open && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        if (g_box.audio_present)
            audio_snapshot(&g_box.vol_snap);
        volpop_recalc_layout();

        double px = g_volpop.x;
        double py = g_volpop.y;
        double pw = g_volpop.w;
        double body_h = g_volpop.h;
        double r = 0;

        panel_begin(cr, px, py, pw, body_h, r, 0, 0.0);

        int cur_tab = g_volpop.tab;
        double tabw = (pw - 2 * MENU_PADDING - 4) / 2.0;
        for (int t = 0; t < 2; t++) {
            double tx = px + MENU_PADDING + t * (tabw + 4);
            double ty = g_volpop.tab_y;
            double tw = tabw;
            double th = VOL_TAB_H;
            if (t == cur_tab) {
                draw_hover_row(cr, tx, ty, tw, th, 4, MENU_HOVER_A);
            } else if (g_volpop.hover_tab == t) {
                cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), 0.6);
                cairo_new_path(cr);
                rounded_rect(cr, tx, ty, tw, th, 4);
                cairo_fill(cr);
            }
            const char *label = t == 0 ? "Output" : "Input";
            pango_layout_set_text(pl, label, -1);
            int ltw, lth;
            pango_layout_get_pixel_size(pl, &ltw, &lth);
            cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX),
                                  t == cur_tab ? 1.0 : 0.55);
            cairo_move_to(cr, snap_px(tx + (tw - ltw) / 2.0),
                          snap_px(ty + (th - lth) / 2.0));
            pango_cairo_show_layout(cr, pl);
        }

        {
            int want_sink = (cur_tab == 0);
            int n_rows = volpop_list_rows();
            int row = 0;
            for (int i = 0; i < PW_MAX_DEVICES; i++) {
                if (g_box.vol_snap.n_sinks + g_box.vol_snap.n_sources == 0) break;
                if (row >= n_rows) break;
                struct audio_snap_item *it = &g_box.vol_snap.items[i];
                if (it->is_sink != want_sink) continue;
                double ry = g_volpop.list_y + row * VOL_DEV_ROW_H;
                if (g_volpop.hover_dev == row) {
                    draw_hover_row(cr, px + 1, ry, pw - 2, VOL_DEV_ROW_H,
                                   0, MENU_HOVER_A);
                }
                double rcy = ry + VOL_DEV_ROW_H / 2.0;
                double dx = px + MENU_PADDING + 5;
                if (it->is_default) {
                    cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
                    cairo_arc(cr, dx, rcy, 4, 0, 2 * M_PI);
                    cairo_fill(cr);
                } else {
                    cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX),
                                          g_volpop.hover_dev == row ? 0.75 : 0.38);
                    cairo_arc(cr, dx, rcy, 3.2, 0, 2 * M_PI);
                    cairo_fill(cr);
                }
                const char *dtxt = it->desc[0] ? it->desc : "device";
                pango_layout_set_text(pl, dtxt, -1);
                int dtw, dth;
                pango_layout_get_pixel_size(pl, &dtw, &dth);
                double dlx = dx + 12;
                double max_w = px + pw - MENU_PADDING - dlx;
                if (dtw > max_w && max_w > 0) {
                    char tmp[160];
                    snprintf(tmp, sizeof(tmp), "%s", dtxt);
                    while (dtw > max_w && tmp[0]) {
                        char *u = g_utf8_prev_char(tmp + strlen(tmp));
                        *u = '\0';
                        pango_layout_set_text(pl, tmp, -1);
                        pango_layout_get_pixel_size(pl, &dtw, &dth);
                    }
                    pango_layout_set_text(pl, tmp, -1);
                }
                cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 0.92);
                cairo_move_to(cr, snap_px(dlx),
                              snap_px(ry + (VOL_DEV_ROW_H - dth) / 2.0));
                pango_cairo_show_layout(cr, pl);
                row++;
            }
        }

        double mcx = g_volpop.mute_x + g_volpop.mute_w / 2.0;
        double mcy = g_volpop.mute_y + g_volpop.mute_h / 2.0;

        if (g_volpop.hover_mute) draw_hover_circle(cr, mcx, mcy, g_volpop.mute_w, 5);

        double vol = cur_tab == 0 ? g_box.vol_snap.sink_volume : g_box.vol_snap.source_volume;
        int muted = cur_tab == 0 ? g_box.vol_snap.sink_muted : g_box.vol_snap.source_muted;
        draw_speaker(cr, mcx, mcy, 5.5, 3, 3, 6, 4, 2.2, 4.2,
                     muted ? 0.4 : 0.95);

        if (muted) {
            cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.95);
            cairo_move_to(cr, mcx + 2.5, mcy - 7);
            cairo_line_to(cr, mcx + 9.5, mcy + 7);
            cairo_move_to(cr, mcx + 9.5, mcy - 7);
            cairo_line_to(cr, mcx + 2.5, mcy + 7);
            cairo_stroke(cr);
        }

        double sx = g_volpop.slider_x_min;
        double sw = g_volpop.slider_x_max - g_volpop.slider_x_min;
        draw_slider(cr, sx, g_volpop.slider_y, sw, VOL_SLIDER_H,
                    g_box.vol_snap.has_value ? vol / VOLUME_MAX * 100.0 : 0.0,
                    g_theme.accent, VOL_SLIDER_FILL_A);

        char vlabel[8];
        snprintf(vlabel, sizeof(vlabel), "%d%%",
                 (int)lroundf(g_box.vol_snap.has_value ? (float)vol : 0.0f));
        pango_layout_set_text(pl, vlabel, -1);
        int vtw, vth;
        pango_layout_get_pixel_size(pl, &vtw, &vth);
        cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), 1.0);
        cairo_move_to(cr, px + pw - MENU_PADDING - vtw,
                      snap_px(g_volpop.slider_y - vth / 2.0));
        pango_cairo_show_layout(cr, pl);
        (void)vtw;

        cairo_restore(cr);
    }
}

static void
flyout_draw_workspaces(cairo_t *cr, PangoLayout *pl)
{
    if (g_wspop.open && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        double px = g_wspop.x;
        double py = g_wspop.y;
        double pw = g_wspop.w;
        double body_h = g_wspop.h;
        double r = 0;

        panel_begin(cr, px, py, pw, body_h, r, 0, 0.0);

        /* Workspace buttons (bottom row) */
        for (int i = 0; i < g_ws.ws_count; i++) {
            double step = WS_BTN_SIZE + WS_BTN_GAP;
            double bx = px + MENU_PADDING + i * step;
            double by = wspop_ws_y();
            int active = g_workspaces[i].active;
            int hover = (g_wspop.hover_row == i);
            const char *name = g_workspaces[i].name;

            if (hover && active) {
                ws_button_draw(cr, bx, by, name,
                               (double[4]){ COLOR(g_theme.accent), 1.0 },
                               (double[4]){ COLOR(FG_HEX), 0.8 },
                               (double[4]){ COLOR(FG_HEX), 1.0 });
            } else if (hover) {
                ws_button_draw(cr, bx, by, name,
                               (double[4]){ COLOR(MENU_HOVER_HEX), MENU_HOVER_A },
                               (double[4]){ COLOR(FG_HEX), 0.8 },
                               (double[4]){ COLOR(FG_HEX), 1.0 });
            } else if (active) {
                ws_button_draw(cr, bx, by, name,
                               (double[4]){ COLOR(g_theme.accent), 1.0 }, NULL,
                               (double[4]){ COLOR(FG_HEX), 1.0 });
            } else {
                ws_button_draw(cr, bx, by, name,
                               NULL, (double[4]){ COLOR(FG_HEX), 0.45 },
                               (double[4]){ COLOR(FG_HEX), 0.7 });
            }
        }
        cairo_restore(cr);
    }
}

static void
flyout_draw_calendar(cairo_t *cr, PangoLayout *pl)
{
    if (g_calpop.open && g_popup_queued != POPUP_QUEUED_FLYOUT) {
        static const char *mon_names[12] = {
            "January", "February", "March", "April", "May", "June",
            "July", "August", "September", "October", "November", "December",
        };
        static const char *dow_names[7] = {
            "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa",
        };

        double px = g_calpop.x;
        double py = g_calpop.y;
        double pw = g_calpop.w;
        double body_h = g_calpop.h;
        double r = 0;

        panel_begin(cr, px, py, pw, body_h, r, 0, 0.0);

        double inner_w = pw - MENU_PADDING * 2;
        double cell_w = inner_w / 7.0;
        double hdr_y = py + MENU_PADDING;
        double dow_y = hdr_y + CAL_HEADER_H;
        double grid_y = dow_y + CAL_DOW_H;

        char hdr[32];
        snprintf(hdr, sizeof(hdr), "%s %d",
                 mon_names[g_calpop.view_mon], g_calpop.view_year);
        pango_layout_set_font_description(pl, clock_font());
        int htw, hth;
        pango_layout_set_text(pl, hdr, -1);
        pango_layout_get_pixel_size(pl, &htw, &hth);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), FG_A);
        cairo_move_to(cr, snap_px(px + (pw - htw) / 2.0),
                      snap_px(hdr_y + (CAL_HEADER_H - hth) / 2.0));
        pango_cairo_show_layout(cr, pl);

        double alx = px + MENU_PADDING + CAL_ARROW_W / 2.0;
        double arx = px + pw - MENU_PADDING - CAL_ARROW_W / 2.0;
        double acy = hdr_y + CAL_HEADER_H / 2.0;

        if (g_calpop.hover_prev || g_calpop.hover_next) {
            double ax = g_calpop.hover_prev ? alx - CAL_ARROW_W / 2.0
                                            : arx - CAL_ARROW_W / 2.0;
            draw_hover_row(cr, ax, hdr_y, CAL_ARROW_W, CAL_HEADER_H,
                           0, MENU_HOVER_A);
        }

        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.95);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 1.8);

        cairo_move_to(cr, alx + 3, acy - 5);
        cairo_line_to(cr, alx - 3, acy);
        cairo_line_to(cr, alx + 3, acy + 5);
        cairo_stroke(cr);

        cairo_move_to(cr, arx - 3, acy - 5);
        cairo_line_to(cr, arx + 3, acy);
        cairo_line_to(cr, arx - 3, acy + 5);
        cairo_stroke(cr);

        pango_layout_set_font_description(pl, cal_small_font());
        for (int i = 0; i < 7; i++) {
            int dw, dh;
            pango_layout_set_text(pl, dow_names[i], -1);
            pango_layout_get_pixel_size(pl, &dw, &dh);
            cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.45);
            cairo_move_to(cr, snap_px(px + MENU_PADDING + i * cell_w +
                                       (cell_w - dw) / 2.0),
                          snap_px(dow_y + (CAL_DOW_H - dh) / 2.0));
            pango_cairo_show_layout(cr, pl);
        }

        time_t now_t = time(NULL);
        struct tm now_tm;
        localtime_r(&now_t, &now_tm);
        int today_y = now_tm.tm_year + 1900;
        int today_m = now_tm.tm_mon;
        int today_d = now_tm.tm_mday;

        int first = cal_first_weekday(g_calpop.view_year, g_calpop.view_mon);
        int ndays = cal_days_in_month(g_calpop.view_year, g_calpop.view_mon);

        pango_layout_set_font_description(pl, cal_day_font());
        for (int d = 1; d <= ndays; d++) {
            int slot = first + d - 1;
            int col = slot % 7;
            int row = slot / 7;
            double cx0 = px + MENU_PADDING + col * cell_w;
            double cy0 = grid_y + row * CAL_CELL_H;
            int is_today = (d == today_d && g_calpop.view_mon == today_m &&
                            g_calpop.view_year == today_y);

            char num[8];
            snprintf(num, sizeof(num), "%d", d);
            int dw, dh;
            pango_layout_set_text(pl, num, -1);
            pango_layout_get_pixel_size(pl, &dw, &dh);

            if (is_today) {
                double ir = dh / 2.0 + 6.0;
                cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
                cairo_new_path(cr);
                cairo_arc(cr, cx0 + cell_w / 2.0, cy0 + CAL_CELL_H / 2.0,
                          ir, 0, 2 * M_PI);
                cairo_fill(cr);
                cairo_set_source_rgba(cr, COLOR(FG_HEX), 1.0);
            } else {
                cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.85);
            }

            cairo_move_to(cr, snap_px(cx0 + (cell_w - dw) / 2.0),
                          snap_px(cy0 + (CAL_CELL_H - dh) / 2.0));
            pango_cairo_show_layout(cr, pl);
        }

        cairo_restore(cr);
    }
}

static void
flyout_draw_notifications(cairo_t *cr, PangoLayout *pl)
{
    if (g_npop.open) {
        /* The notification sheet owns a horizontal transition from the right
         * edge of the output, isolated from the strip's own vertical ease. */
        int npop_slide = g_npop_trans.active && !g_snap_capture;
        if (npop_slide) {
            transition_advance(&g_npop_trans);
            /* The sheet enters from fully off-screen, so there is nothing to
             * fade: translating alone avoids a full-surface cairo group (and
             * its per-frame allocation), which made the slide stutter. */
            cairo_save(cr);
            cairo_translate(cr, g_npop_trans.y, 0);
        }
        notifpop_recalc_layout();
        double px = g_npop.x;
        double py = g_npop.y;
        double pw = g_npop.w;
        double body_h = g_npop.h;
        double r = 0;

        panel_begin(cr, px, py, pw, body_h, r, 0, 0.0);

        pango_layout_set_font_description(pl, notif_font());

        char hdr[64];
        snprintf(hdr, sizeof(hdr), "Notifications  %d", g_n_notifs);
        pango_layout_set_text(pl, hdr, -1);
        int htw, hth;
        pango_layout_get_pixel_size(pl, &htw, &hth);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.55);
        cairo_move_to(cr, px + MENU_PADDING,
                      py + (NOTIF_HEADER_H - hth) / 2.0);
        pango_cairo_show_layout(cr, pl);

        pango_layout_set_font_description(pl, clock_font());

        cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * 1.4);
        cairo_rectangle(cr, px + MENU_PADDING, py + NOTIF_HEADER_H,
                        pw - 2 * MENU_PADDING, 1);
        cairo_fill(cr);

        /* Now Playing section as its own card (always shown). */
        {
            double card_x = g_npop.rows_x;
            double card_y = py + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP;
            double card_w = g_npop.rows_w;
            double card_h = notif_nowplay_card_h();

            cairo_new_path(cr);
            cairo_set_source_rgba(cr, COLOR(NOTIF_BOX_HEX), NOTIF_BOX_A);
            rounded_rect(cr, card_x, card_y, card_w, card_h, 6);
            cairo_fill(cr);

            double npx = card_x + NOTIF_BOX_PAD;
            double npy = card_y + 8;
            double npw = card_w - 2 * NOTIF_BOX_PAD;
            double thumb = 56.0;
            /* artwork */
            cairo_new_path(cr);
            rounded_rect(cr, npx, npy, thumb, thumb, 4);
            cairo_set_source_rgba(cr, 0.13, 0.13, 0.13, 1.0);
            cairo_fill(cr);
            if (g_sys.art) {
                cairo_matrix_t m;
                cairo_get_matrix(cr, &m);
                double dev = fabs(m.xx) > 1e-6 ? fabs(m.xx) : 1.0;
                cairo_surface_t *as =
                    art_scaled(g_sys.art, (int)(thumb * dev + 0.5));
                int aw = cairo_image_surface_get_width(as);
                int ah = cairo_image_surface_get_height(as);
                cairo_save(cr);
                cairo_new_path(cr);
                rounded_rect(cr, npx, npy, thumb, thumb, 4);
                cairo_clip(cr);
                cairo_translate(cr, npx + (thumb - aw / dev) / 2.0,
                                npy + (thumb - ah / dev) / 2.0);
                cairo_scale(cr, 1.0 / dev, 1.0 / dev);
                cairo_set_source_surface(cr, as, 0, 0);
                cairo_paint(cr);
                cairo_restore(cr);
            }
            double ntx = npx + thumb + 8;
            double ntw = npw - thumb - 8;
            const char *ntitle = g_sys.track[0] ? g_sys.track : "No music";
            sys_draw_text(cr, ntx, npy, ntw, 18, ntitle, SYS_FONT_SIZE,
                          COLOR(MENU_FG_HEX), 1.0, PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
            const char *nartist = g_sys.artist[0] ? g_sys.artist : g_sys.album;
            sys_draw_text(cr, ntx, npy + 17, ntw, 15, nartist ? nartist : "",
                          SYS_FONT_SMALL, 0.75, 0.75, 0.75, 1.0, PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
            const char *nalbum = (g_sys.artist[0] && g_sys.album[0]) ? g_sys.album : "";
            sys_draw_text(cr, ntx, npy + 31, ntw, 15, nalbum,
                          SYS_FONT_SMALL, 0.55, 0.55, 0.55, 1.0, PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
            /* controls */
            double cy = npy + thumb + 4;
            double btn_w = SYS_CTRL_BTN;
            double gapb = 8;
            double x0 = card_x + (card_w - 3 * btn_w - 2 * gapb) / 2.0;
            int has_player = g_sys.player_bus[0] != 0;
            for (int i = 0; i < 3; i++) {
                double bx = x0 + i * (btn_w + gapb);
                if (has_player && g_npop.hover_ctrl == i) {
                    cairo_new_path(cr);
                    cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
                    rounded_rect(cr, bx, cy, btn_w, btn_w, 4);
                    cairo_fill(cr);
                }
                cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), has_player ? 0.85 : 0.25);
                sys_draw_ctrl_glyph(cr, i, bx + btn_w / 2.0, cy + btn_w / 2.0);
            }
        }

        /* Quick actions card (Speedtest / Wallpaper / Screenshot) at bottom */
        {
            double card_x = g_npop.rows_x;
            double card_y = py + g_npop.list_y + g_npop.list_h + NOTIF_BOX_GAP +
                            notif_nowplay_card_h() + NOTIF_BOX_GAP;
            double card_w = g_npop.rows_w;
            double card_h = notif_actions_card_h();
            static const char *labels[NOTIF_ACTIONS_COUNT] = {
                "Speedtest", "Wallpaper", "Screenshot"
            };

            cairo_new_path(cr);
            cairo_set_source_rgba(cr, COLOR(NOTIF_BOX_HEX), NOTIF_BOX_A);
            rounded_rect(cr, card_x, card_y, card_w, card_h, 6);
            cairo_fill(cr);

            /* Night light control fills the top of the card. */
            night_light_draw(cr);
            gaming_mode_draw(cr);

            double gap = 8.0;
            double btn_w = (card_w - 2 * NOTIF_BOX_PAD - gap * 2) / 3.0;
            double by = card_y + NOTIF_BOX_PAD + BLUE_BOX_H + NOTIF_NL_GAP + NOTIF_GAMING_H + NOTIF_NL_GAP;
            for (int i = 0; i < NOTIF_ACTIONS_COUNT; i++) {
                double bx = card_x + NOTIF_BOX_PAD + i * (btn_w + gap);
                int hover = (g_npop.hover_action == i);
                cairo_new_path(cr);
                if (hover) {
                    cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
                    rounded_rect(cr, bx, by, btn_w, NOTIF_ACTION_H, 6);
                    cairo_fill(cr);
                    cairo_new_path(cr);
                    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.20);
                    cairo_set_line_width(cr, 1.0);
                    rounded_rect(cr, bx, by, btn_w, NOTIF_ACTION_H, 6);
                    cairo_stroke(cr);
                } else {
                    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.04);
                    rounded_rect(cr, bx, by, btn_w, NOTIF_ACTION_H, 6);
                    cairo_fill(cr);
                    cairo_new_path(cr);
                    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.10);
                    cairo_set_line_width(cr, 1.0);
                    rounded_rect(cr, bx, by, btn_w, NOTIF_ACTION_H, 6);
                    cairo_stroke(cr);
                }

                /* icon + label */
                double ix = bx + 10;
                double iy = by + (NOTIF_ACTION_H - WS_WP_ICON) / 2.0;
                double ia = hover ? 1.0 : 0.75;
                cairo_set_source_rgba(cr, COLOR(FG_HEX), ia);
                cairo_set_line_width(cr, WS_ICON_LW);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                if (i == 0) {
                    /* speedometer, oversized like the camera below */
                    double cxg = ix + WS_WP_ICON / 2.0;
                    double cyg = iy + WS_WP_ICON / 2.0 + 2;
                    double rr = WS_WP_ICON * NOTIF_ACTION_ICON_SCALE / 2.0 -
                                WS_ICON_INSET;
                    cairo_new_path(cr);
                    cairo_arc(cr, cxg, cyg, rr, M_PI, 2 * M_PI);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_move_to(cr, cxg - rr, cyg);
                    cairo_line_to(cr, cxg + rr, cyg);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_move_to(cr, cxg, cyg);
                    cairo_line_to(cr, cxg + 4 * NOTIF_ACTION_ICON_SCALE,
                                  cyg - 4 * NOTIF_ACTION_ICON_SCALE);
                    cairo_stroke(cr);
                } else if (i == 1) {
                    /* picture/frame */
                    cairo_new_path(cr);
                    rounded_rect(cr, ix + WS_ICON_INSET, iy + WS_ICON_INSET,
                                 WS_WP_ICON - WS_ICON_LW, WS_WP_ICON - WS_ICON_LW, 2);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_move_to(cr, ix + 2, iy + WS_WP_ICON - 3);
                    cairo_line_to(cr, ix + WS_WP_ICON / 2.0 - 1, iy + 4);
                    cairo_line_to(cr, ix + WS_WP_ICON - 2, iy + WS_WP_ICON - 3);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_arc(cr, ix + WS_WP_ICON - 4, iy + 4, 1.5, 0, 2 * M_PI);
                    cairo_fill(cr);
                } else {
                    /* camera: jthub's ICON_SCREENSHOT glyph, designed on a
                     * 24x24 grid and scaled into the icon box, oversized like
                     * the speedometer. The scale would shrink the stroke too,
                     * so compensate to keep the bar's line weight. */
                    double isz = WS_WP_ICON * NOTIF_ACTION_ICON_SCALE;
                    double sc = isz / 24.0;
                    cairo_save(cr);
                    cairo_translate(cr, ix + (WS_WP_ICON - isz) / 2.0,
                                    iy + (WS_WP_ICON - isz) / 2.0);
                    cairo_scale(cr, sc, sc);
                    cairo_set_line_width(cr, WS_ICON_LW / sc);
                    cairo_rectangle(cr, 3, 7, 18, 12);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_arc(cr, 12, 13, 3.4, 0, 2 * M_PI);
                    cairo_stroke(cr);
                    cairo_new_path(cr);
                    cairo_move_to(cr, 8.5, 7);
                    cairo_line_to(cr, 9.5, 4.5);
                    cairo_line_to(cr, 14.5, 4.5);
                    cairo_line_to(cr, 15.5, 7);
                    cairo_stroke(cr);
                    cairo_restore(cr);
                }

                sys_draw_text(cr, ix + WS_WP_ICON + 7, by, btn_w - (WS_WP_ICON + 20), NOTIF_ACTION_H,
                              labels[i], SYS_FONT_SMALL,
                              COLOR(FG_HEX), hover ? 1.0 : 0.85,
                              PANGO_ELLIPSIZE_END, PANGO_ALIGN_LEFT);
            }

            /* Wi-Fi / Bluetooth / Airplane row at the bottom of the card. */
            notif_radio_row_draw(cr);
        }

        int can_clear = g_n_notifs > 0;
        cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX),
                              g_npop.hover_clear
                                  ? MENU_HOVER_A : (can_clear ? 0.35 : 0.18));
        cairo_new_path(cr);
        rounded_rect(cr, g_npop.clear_x, g_npop.clear_y, g_npop.clear_w,
                     g_npop.clear_h, g_npop.clear_h / 2.0);
        cairo_fill(cr);
        pango_layout_set_text(pl, "Clear all", -1);
        int ctw, cth;
        pango_layout_get_pixel_size(pl, &ctw, &cth);
        cairo_set_source_rgba(cr, COLOR(FG_HEX), can_clear ? 0.95 : 0.4);
        cairo_move_to(cr, g_npop.clear_x + (g_npop.clear_w - ctw) / 2.0,
                      g_npop.clear_y + (g_npop.clear_h - cth) / 2.0);
        pango_cairo_show_layout(cr, pl);

        cairo_save(cr);
        cairo_new_path(cr);
        cairo_rectangle(cr, g_npop.rows_x, g_npop.list_y,
                        g_npop.rows_w, g_npop.list_h);
        cairo_clip(cr);
        double off = 0;
        for (int i = 0; i < g_n_notifs; i++) {
            /* Shape before measuring, so the pitch matches the card
             * about to be drawn even on a rebuild frame. */
            notif_entry_layouts_ensure(&g_notifs[g_n_notifs - 1 - i], cr);
            double rh = notif_display_row_h(i);
            double ry = g_npop.list_y + off - round(g_npop.scroll);
            off += rh;
            if (ry >= g_npop.list_y + g_npop.list_h) break;
            if (ry + rh <= g_npop.list_y) continue;
            notif_draw_row(cr, i, ry);
        }
        cairo_restore(cr);

        cairo_restore(cr);

        if (npop_slide)
            cairo_restore(cr);
    }
}

static void
flyout_draw_wallpaper(cairo_t *cr, PangoLayout *pl)
{
    if (g_wlp.open) {
        int wlp_animate = (g_wlp_trans.active || g_wlp.closing) &&
                          !g_snap_capture;
        if (wlp_animate) {
            transition_advance(&g_wlp_trans);
            /* Bound the animation group to the picker so a frame does not
             * allocate and composite a full-surface group. */
            cairo_save(cr);
            cairo_new_path(cr);
            cairo_rectangle(cr, g_wlp.x, g_wlp.y + g_wlp_trans.y,
                            g_wlp.w, g_wlp.h);
            cairo_clip(cr);
            cairo_push_group(cr);
            cairo_translate(cr, 0, g_wlp_trans.y);
        }
        wlp_draw(cr, pl);
        if (wlp_animate) {
            cairo_pop_group_to_source(cr);
            cairo_paint(cr);
            cairo_restore(cr);
        }
    }
}

static void
flyout_draw_app_tip(cairo_t *cr, PangoLayout *pl)
{
    {
        double cx = 0;
        const char *tip = bar_app_tip_label(&cx);
        int tip_h = bar_app_tip_popup_h();
        if (tip && *tip && tip_h > 0) {
            double anim_t = 1.0;
            if (g_bar_app_tip.show_us > 0) {
                anim_t = (double)(g_get_monotonic_time() - g_bar_app_tip.show_us) / 150000.0;
                if (anim_t < 0.0) anim_t = 0.0;
                if (anim_t > 1.0) anim_t = 1.0;
            }
            double ease = 1.0 - (1.0 - anim_t) * (1.0 - anim_t);
            pango_layout_set_width(pl, -1);
            pango_layout_set_alignment(pl, PANGO_ALIGN_LEFT);
            pango_layout_set_ellipsize(pl, PANGO_ELLIPSIZE_END);
            pango_layout_set_text(pl, tip, -1);
            int tw, th;
            pango_layout_get_pixel_size(pl, &tw, &th);
            double pad_x = MENU_PADDING;
            double pad_y = 4;
            double bw = tw + pad_x * 2;
            double bh = th + pad_y * 2;
            double bx = cx - bw / 2.0;
            int by_off = bar_y_offset();
            double by = by_off - 5.0 - bh + (1.0 - ease) * 4.0; /* 5px above bar */
            if (bx < 0) bx = 0;
            if (bx + bw > g_bar.width) bx = g_bar.width - bw;
            cairo_new_path(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
            rounded_rect(cr, bx, by, bw, bh, 4);
            cairo_set_source_rgba(cr, 0.13, 0.13, 0.13, 0.95 * ease);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, COLOR(PBCOLOR), PBALPHA * ease);
            cairo_set_line_width(cr, 0);
            cairo_stroke(cr);
            cairo_set_source_rgba(cr, COLOR(MENU_FG_HEX), ease);
            cairo_move_to(cr, bx + pad_x, by + pad_y);
            pango_cairo_show_layout(cr, pl);
        }
    }
}

static void
flyout_draw(cairo_t *cr, PangoLayout *pl)
{
    flyout_draw_group_popup(cr, pl);
    flyout_draw_ctx_menu(cr, pl);
    flyout_draw_tray_menu(cr, pl);
    flyout_draw_volume(cr, pl);
    flyout_draw_workspaces(cr, pl);
    flyout_draw_calendar(cr, pl);
    flyout_draw_notifications(cr, pl);
    flyout_draw_wallpaper(cr, pl);
    flyout_draw_app_tip(cr, pl);
}

static void
bar_draw(struct bar *b)
{
    if (!b->configured || !b->cr) return;

    if (cairo_status(b->cr) != CAIRO_STATUS_SUCCESS) {
        int s = b->scale ? b->scale : 1;
        int pw = b->width * s;
        int ph = b->height * s;
        int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, pw);
        pool_cairo_init(&b->pool, &b->cairo, &b->cr, pw, ph, stride, s);
    }

    int w = b->width;
    int bar_h = BAR_HEIGHT;
    /* The bar has its own surface now, so it fills it from the top; the flyout
     * strip above it is a separate surface. */
    double bar_y = 0;
    cairo_t *cr = b->cr;

    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_new_path(cr);

    PangoLayout *pl = pango_ctx_layout(cr);
    if (!pl) return;
    layout_set_font_size(pl, FONT_SIZE);

    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_source_rgba(cr, COLOR(BG_HEX), BG_A);
    cairo_rectangle(cr, 0, bar_y, w, bar_h);
    cairo_fill(cr);

    if (wx_visible()) {
        double wx = wx_x();
        double isz = WEATHER_ICON;
        double iy = bar_y + (bar_h - isz) / 2.0;

        draw_wx_icon(cr, wx + WEATHER_PAD_X, iy, isz, g_wx.cond);

        char wt[16];
        wx_bar_text(wt, sizeof(wt));
        double ttx = wx + WEATHER_PAD_X + isz + WEATHER_ICON_GAP;
        double tty = bar_y + (bar_h - FONT_SIZE) / 2.0 - 1;
        cairo_set_source_rgba(cr, COLOR(FG_HEX), FG_A);
        cairo_move_to(cr, ttx, tty);
        pango_layout_set_text(pl, wt, -1);
        pango_cairo_show_layout(cr, pl);

        /* The condition in words, dimmed so the reading stays the number. */
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.6);
        cairo_move_to(cr, ttx + wx_text_width() + WEATHER_ICON_GAP, tty);
        pango_layout_set_text(pl, wx_cond_label(g_wx.cond), -1);
        pango_cairo_show_layout(cr, pl);
    }

    double pill_w = MENU_PILL_W;
    double pill_h = MENU_PILL_H;
    double icon_x = 10;
    double icon_y = bar_y + (bar_h - pill_h) / 2.0;

    cairo_set_line_width(cr, 1.5);
    if (g_pointer.hover_pill) {
        /* Hover only lights the pill outline in the accent color -- no
         * background row behind it. */
        cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
        cairo_new_path(cr);
        rounded_rect(cr, icon_x, icon_y, pill_w, pill_h, pill_h / 2.0);
        cairo_stroke(cr);
    } else {
        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.3);
        cairo_new_path(cr);
        rounded_rect(cr, icon_x, icon_y, pill_w, pill_h, pill_h / 2.0);
        cairo_stroke(cr);
    }

    for (int i = 0; i < g_sni.n_tray; i++) {
        double tsz = TRAY_ICON_SIZE;
        double tx = tray_icon_x(i);
        double ty = bar_y + (bar_h - tsz) / 2.0;
        double tcx = tx + tsz / 2.0;
        double tcy = ty + tsz / 2.0;

        if (g_pointer.hover_tray == i) draw_hover_circle(cr, tcx, tcy, tsz, 6);

        if (g_tray[i].icon) {
            int iw = cairo_image_surface_get_width(g_tray[i].icon);
            int ih = cairo_image_surface_get_height(g_tray[i].icon);
            int ox = 0, oy = 0, bx = 0, by = 0;
            double sc, dw, dh;
            if (icon_content_box(g_tray[i].icon, &ox, &oy, &bx, &by) &&
                bx > ox && by > oy) {
                int cw = bx - ox + 1, ch = by - oy + 1;
                sc = fmin((double)TRAY_ICON_MAX / cw, (double)TRAY_ICON_MAX / ch);
                dw = cw * sc; dh = ch * sc;
            } else {
                if (iw <= 0 || ih <= 0) continue;
                sc = fmin((double)tsz / iw, (double)tsz / ih);
                dw = iw * sc; dh = ih * sc;
            }
            cairo_save(cr);
            cairo_translate(cr, tcx - dw / 2.0, tcy - dh / 2.0);
            cairo_scale(cr, sc, sc);
            cairo_set_source_surface(cr, g_tray[i].icon, -ox, -oy);
            cairo_paint(cr);
            cairo_restore(cr);
        }
    }

    {
        double tsz = WS_ICON_SIZE;
        double tx = workspace_icon_x();
        double ty = bar_y + (bar_h - tsz) / 2.0;
        double tcx = tx + tsz / 2.0;
        double tcy = ty + tsz / 2.0;

        if (g_pointer.hover_ws) draw_hover_circle(cr, tcx, tcy, tsz, 6);

        double csz = (tsz - 7) / 2.0;
        double gx = tx + 2, gy = ty + 2;
        cairo_set_line_width(cr, 1.2);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int r = 0; r < 2; r++) {
            for (int c = 0; c < 2; c++) {
                int idx = r * 2 + c;
                int active = (idx < g_ws.ws_count) && g_workspaces[idx].active;
                double cx = gx + c * (csz + 3);
                double cy = gy + r * (csz + 3);
                if (active) {
                    cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
                    cairo_new_path(cr);
                    rounded_rect(cr, cx, cy, csz, csz, 1.5);
                    cairo_fill(cr);
                } else {
                    cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.4);
                    cairo_new_path(cr);
                    rounded_rect(cr, cx, cy, csz, csz, 1.5);
                    cairo_stroke(cr);
                }
            }
        }
    }

    {
        double lsz = TILING_ICON_SIZE;
        double lx = tiling_icon_x();
        double ly = bar_y + (bar_h - lsz) / 2.0;
        double lcx = lx + lsz / 2.0;
        double lcy = ly + lsz / 2.0;
        int allwin_open = g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW &&
                          g_gpopup.focus_on_leave_idx >= 0;

        if (g_pointer.hover_tiling)
            draw_hover_circle(cr, lcx, lcy, lsz, 6);
        draw_tiling_icon(cr, lx, ly, lsz, allwin_open);
    }

    {
        double osz = OSK_ICON_SIZE;
        double ox = osk_icon_x();
        double oy = bar_y + (bar_h - osz) / 2.0;
        double ocx = ox + osz / 2.0;
        double ocy = oy + osz / 2.0;

        if (g_pointer.hover_osk)
            draw_hover_circle(cr, ocx, ocy, osz, 6);
        draw_osk_icon(cr, ox, oy, osz, g_osk.open);
    }

    {
        /* Show desktop: narrow button flush against the right screen edge. */
        double sx = show_desktop_x();
        if (g_pointer.hover_show_desktop) {
            cairo_set_source_rgba(cr, COLOR(MENU_HOVER_HEX), MENU_HOVER_A);
            cairo_rectangle(cr, sx, bar_y, SHOW_DESKTOP_W, bar_h);
            cairo_fill(cr);
        }
        cairo_set_source_rgba(cr, COLOR(FG_HEX), g_pointer.hover_show_desktop ? 0.55 : 0.25);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, sx + 0.5, bar_y + 4);
        cairo_line_to(cr, sx + 0.5, bar_y + bar_h - 4);
        cairo_stroke(cr);
    }

    {
        double nsz = NOTIF_ICON_SIZE;
        double nx = net_icon_x();
        double ny = bar_y + (bar_h - nsz) / 2.0;
        double ncx = nx + nsz / 2.0;
        double ncy = ny + nsz / 2.0;

        if (g_pointer.hover_net) draw_hover_circle(cr, ncx, ncy, nsz, 6);

        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.95);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 1.8);

        if (g_box.net_status == NET_WIFI) {
            draw_wifi_icon(cr, ncx, ncy, nsz);
        } else if (g_box.net_status == NET_ETHERNET) {
            double jw = 10, jh = 7;
            cairo_rectangle(cr, ncx - jw / 2.0, ncy - 4.5, jw, jh);
            cairo_stroke(cr);
            cairo_move_to(cr, ncx, ncy + 2.5);
            cairo_line_to(cr, ncx, ncy + 5);
            cairo_stroke(cr);
            cairo_move_to(cr, ncx - 3, ncy - 4.5);
            cairo_line_to(cr, ncx - 3, ncy - 2);
            cairo_move_to(cr, ncx + 3, ncy - 4.5);
            cairo_line_to(cr, ncx + 3, ncy - 2);
            cairo_stroke(cr);
        } else {
            /* No carrier on any interface: warning triangle with an
             * exclamation mark, so the network launcher stays visible. */
            cairo_move_to(cr, ncx, ncy - 6.0);
            cairo_line_to(cr, ncx + 6.0, ncy + 5.0);
            cairo_line_to(cr, ncx - 6.0, ncy + 5.0);
            cairo_close_path(cr);
            cairo_stroke(cr);
            cairo_move_to(cr, ncx, ncy - 2.0);
            cairo_line_to(cr, ncx, ncy + 1.5);
            cairo_stroke(cr);
            cairo_arc(cr, ncx, ncy + 3.4, 0.85, 0, 2 * M_PI);
            cairo_fill(cr);
        }
    }

    if (g_box.audio_present) {
        double asz = NOTIF_ICON_SIZE;
        double ax = audio_icon_x();
        double ay = bar_y + (bar_h - asz) / 2.0;
        double acx = ax + asz / 2.0;
        double acy = ay + asz / 2.0;

        if (g_pointer.hover_audio) draw_hover_circle(cr, acx, acy, asz, 6);

        draw_speaker(cr, acx, acy, 5.5, 3, 3, 6, 4, 2.2, 4.2, 0.95);
    }

    {
        for (int i = 0; i < g_box.n_pl; i++) {
            if (g_app.pinned[i] >= g_app.n_apps) continue;
            struct app_entry *a = &g_app.apps[g_app.pinned[i]];
            int running = pinned_running(i);
            int focused = 0;
            int bcount = 0;
            if (running) {
                int wins[MAX_WINDOWS_PER_GROUP];
                bcount = windows_of_app(a, wins, MAX_WINDOWS_PER_GROUP);
                for (int wi = 0; wi < g_n_toplevels; wi++) {
                    if (app_matches_id(a, g_toplevels[wi].app_id) &&
                        g_toplevels[wi].activated) {
                        focused = 1; break;
                    }
                }
            }
            draw_launcher_item(cr, a->icon, g_box.pl[i].x, g_box.pl[i].w, bar_y, bar_h,
                               PINNED_ICON, g_pointer.hover_pinned_idx == i,
                               focused, running, bcount);
        }
    }

    {
        for (int i = 0; i < g_box.n_taskbar_groups; i++) {
            struct taskbar_group *g = &g_box.taskbar_groups[i];
            int focused = 0;
            for (int wi = 0; wi < g->n_windows; wi++) {
                if (g_toplevels[g->windows[wi]].activated) { focused = 1; break; }
            }
            draw_launcher_item(cr, g_toplevels[g->windows[0]].icon,
                               g->x, g->w, bar_y, bar_h, TASKBAR_ICON,
                               g_pointer.hover_taskbar_idx == i, focused, 1,
                               g->n_windows);
        }
    }

    {
        double bell_sz = NOTIF_ICON_SIZE;
        double bell_x = show_desktop_x() - TRAY_GAP - bell_sz;
        double bell_y = bar_y + (bar_h - bell_sz) / 2.0;
        double cx = bell_x + bell_sz / 2.0;

        PangoLayout *clk = clock_layout(cr);
        if (clk) {
            int clk_tw, clk_th;
            pango_layout_get_pixel_size(clk, &clk_tw, &clk_th);
            double clk_x = bell_x - TRAY_GAP - clk_tw;

            if (g_pointer.hover_clock) {
                draw_hover_row(cr, clk_x - 7, bar_y + 4, clk_tw + 14,
                               BAR_HEIGHT - 8, 0, MENU_HOVER_A);
            }

            cairo_set_source_rgba(cr, COLOR(FG_HEX), FG_A);
            cairo_move_to(cr, clk_x, bar_y + (bar_h - clk_th) / 2.0);
            pango_cairo_show_layout(cr, clk);
        }

        if (g_pointer.hover_bell) draw_hover_circle(cr, cx, bell_y + bell_sz / 2.0, bell_sz, 6);

        cairo_set_source_rgba(cr, COLOR(FG_HEX), 0.95);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 1.8);

        double top_cy = bell_y + 2.0;
        double bell_r = bell_sz * 0.38;
        double bot_y = bell_y + bell_sz - 4.5;
        double bot_w = bell_sz * 0.5;

        cairo_move_to(cr, cx - bot_w / 2.0, bot_y);
        cairo_line_to(cr, cx - bell_r, top_cy + bell_r);
        cairo_arc(cr, cx, top_cy + bell_r, bell_r, M_PI, 0);
        cairo_line_to(cr, cx + bot_w / 2.0, bot_y);
        cairo_stroke(cr);

        cairo_move_to(cr, cx - bot_w / 2.0 - 2, bot_y);
        cairo_line_to(cr, cx + bot_w / 2.0 + 2, bot_y);
        cairo_stroke(cr);

        cairo_arc(cr, cx, bot_y + 2.0, 1.6, 0, 2 * M_PI);
        cairo_fill(cr);

        if (notif_unread_count() > 0) {
            cairo_set_source_rgba(cr, COLOR(g_theme.accent), 1.0);
            cairo_arc(cr, cx + bell_sz / 2.0 - 2, bell_y + 3, 3, 0, 2 * M_PI);
            cairo_fill(cr);
        }
    }

    g_object_unref(pl);

    cairo_surface_flush(b->cairo);
}

static void
surf_commit(struct surf_commit *c)
{
    if (!c->ready || !c->cairo) return;
    int scale = c->scale ? c->scale : 1;
    int phys_w = c->width * scale;
    int phys_h = c->height * scale;
    int stride = cairo_image_surface_get_stride(c->cairo);
    struct shm_pool *p = c->pool;
    int idx = p->half ? p->cur : 0;
    struct wl_buffer **slot = idx ? &p->buffer2 : &p->buffer;
    if (!*slot) {
        *slot = wl_shm_pool_create_buffer(p->wl_pool, idx ? (int)p->half : 0,
                                         phys_w, phys_h, stride,
                                         WL_SHM_FORMAT_ARGB8888);
        if (!*slot) return;
        wl_buffer_add_listener(*slot, &buffer_listener, &p->busy[idx]);
    }
    if (*c->frame_cb) { wl_callback_destroy(*c->frame_cb); *c->frame_cb = NULL; }
    *c->frame_cb = wl_surface_frame(c->surface);
    if (!*c->frame_cb) return;  /* surface is gone; don't attach or commit */
    wl_surface_set_buffer_scale(c->surface, scale);
    wl_surface_attach(c->surface, *slot, 0, 0);
    if (c->damage_valid) {
        wl_surface_damage_buffer(c->surface,
                                 c->damage_x * scale, c->damage_y * scale,
                                 c->damage_w * scale, c->damage_h * scale);
    } else {
        wl_surface_damage_buffer(c->surface, 0, 0, phys_w, phys_h);
    }

    wl_callback_add_listener(*c->frame_cb, c->listener, c->listener_data);
    *c->frame_pending = 1;
    p->busy[idx] = 1;

    wl_surface_commit(c->surface);
}

static void
bar_commit(struct bar *b)
{
    struct surf_commit c = {
        .ready = b->configured,
        .surface = b->surface,
        .pool = &b->pool,
        .cairo = b->cairo,
        .width = b->width,
        .height = b->height,
        .scale = b->scale,
        .frame_cb = &b->frame_cb,
        .frame_pending = &b->frame_pending,
        .listener = &frame_listener,
        .listener_data = b,
    };
    surf_commit(&c);
}

static void
bar_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    struct bar *b = data;
    (void)time;
    if (b->frame_cb == cb)
        b->frame_cb = NULL;
    wl_callback_destroy(cb);
    b->frame_pending = 0;
    b->frame_since_us = 0;
    b->resize_pending = 0;
    if (b->size_dirty) {
        b->size_dirty = 0;
        bar_update_size(b);
    }
    /* Advance every eased value on the compositor's presentation clock. */
    anim_tick_all();
}

static const struct wl_callback_listener frame_listener = {
    .done = bar_frame_done,
};

/* Fallback frame clock for animations: commit a one-pixel damage (no
 * repaint) so the compositor presents the otherwise-stationary bar and
 * fires a frame callback for anim_tick_all() to run from. Only used
 * when no flyout/menu/keyboard surface already has a frame callback
 * in flight -- those surfaces tick all animations from their own
 * callbacks, and duplicating that with a bar commit every vsync is
 * wasted work (see the gate in main_loop). */
static void
bar_anim_frame(struct bar *b)
{
    if (!b->configured || b->frame_pending ||
        (!b->pool.buffer && !b->pool.buffer2)) return;
    surf_frame_pulse(b->surface, &b->frame_cb, &b->frame_pending,
                     &b->frame_since_us, &frame_listener, b);
}

/* Popup surfaces (launcher menu, flyout strip) are paced by their own
 * wl_surface.frame callbacks exactly like the bar is during an animation.
 * The opening ease keeps those callbacks -- and with them the whole render
 * loop -- flowing, but once it finishes nothing commits again until the
 * next repaint is requested, and a callback left pending from the resting
 * frame may never be delivered for a surface the compositor no longer
 * repaints on its own. Any repaint requested after that (hover highlights,
 * live preview captures) then sits behind frame_pending forever.
 *
 * Two guards, mirroring bar_anim_frame() above:
 *
 *  - surf_frame_pulse() keeps a mapped popup's frame clock ticking with a
 *    one-pixel damage commit (no repaint, pixels unchanged) whenever its
 *    last callback has been delivered, so the loop keeps iterating at
 *    vsync and queued motion/capture events are dispatched promptly.
 *  - surf_frame_recover() drops a callback that has been pending far
 *    longer than one presentation (50ms > a 30 Hz frame) when a repaint
 *    is actually waiting on it, so a stalled callback can never wedge
 *    the surface. The next commit requests a fresh callback. */
static void
surf_frame_pulse(struct wl_surface *surface, struct wl_callback **frame_cb,
                 int *frame_pending, gint64 *since_us,
                 const struct wl_callback_listener *listener, void *data)
{
    if (!surface || *frame_pending) return;
    wl_surface_damage_buffer(surface, 0, 0, 1, 1);
    if (*frame_cb) wl_callback_destroy(*frame_cb);
    *frame_cb = wl_surface_frame(surface);
    if (!*frame_cb) return;
    wl_callback_add_listener(*frame_cb, listener, data);
    *frame_pending = 1;
    *since_us = g_get_monotonic_time();
    wl_surface_commit(surface);
}

static void
surf_frame_recover(struct wl_callback **frame_cb, int *frame_pending,
                   gint64 *since_us)
{
    if (!*frame_pending || !*since_us) return;
    if (g_get_monotonic_time() - *since_us < 50000) return;
    if (*frame_cb) { wl_callback_destroy(*frame_cb); *frame_cb = NULL; }
    *frame_pending = 0;
    *since_us = 0;
}


/* ---- shared popup-surface lifecycle ------------------------------------
 * One implementation for all three popup surfaces (flyout strip, launcher
 * menu, on-screen keyboard); the per-surface differences live in the
 * on_* hooks wired up in each *_surface_create() and in the commit/render
 * functions, which stay per-surface. */

static void
popup_frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    struct popup_surface *ps = data;
    (void)time;
    if (ps->frame_cb == cb)
        ps->frame_cb = NULL;
    wl_callback_destroy(cb);
    ps->frame_pending = 0;
    ps->frame_since_us = 0;
    /* Let this surface's own clock tick the animations instead of
     * depending on the bar's 1px-damage fallback commits. */
    anim_tick_all();
}

static const struct wl_callback_listener popup_frame_listener = {
    .done = popup_frame_done,
};

static void
popup_configure(void *data, struct xdg_popup *popup,
                int32_t x, int32_t y, int32_t width, int32_t height)
{
    struct popup_surface *ps = data;
    (void)popup; (void)x; (void)y;
    if (width <= 0 || height <= 0) return;
    ps->cfg_width = (int)width;
    ps->cfg_height = (int)height;
}

static void
popup_popup_done(void *data, struct xdg_popup *popup)
{
    struct popup_surface *ps = data;
    (void)popup;
    /* The compositor dismissed the grab: the surface is already unmapped,
     * so the hook skips any close animation and drops state at once. */
    ps->dismissed = 1;
    if (ps->on_popup_done)
        ps->on_popup_done(ps);
    ps->dismissed = 0;
}

static const struct xdg_popup_listener popup_popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_popup_done,
};

static void
popup_surface_size_alloc(struct popup_surface *ps, int width, int height)
{
    struct bar *b = &g_bar;
    int scale = b->scale ? b->scale : 1;
    int phys_w = width * scale;
    int phys_h = height * scale;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, phys_w);

    if (ps->cairo && width == ps->surf_width &&
        height == ps->surf_height)
        return;
    ps->surf_width = width;
    ps->surf_height = height;
    if (ps->full_damage)
        *ps->full_damage = 1;
    if (ps->cr) { cairo_destroy(ps->cr); ps->cr = NULL; }
    SURFACE_CLEAR(ps->cairo);
    size_t buf_size = (size_t)stride * (size_t)phys_h;
    /* Two halves: one presented while the other is drawn. */
    if (shm_pool_ensure(&ps->pool, buf_size * 2) < 0) {
        ps->surf_configured = 0;
        ps->needs_render = 0;
        return;
    }
    ps->pool.half = buf_size;
    pool_cairo_init(&ps->pool, &ps->cairo, &ps->cr,
                    phys_w, phys_h * 2, stride, scale);
}

static void
popup_surface_free(struct popup_surface *ps)
{
    if (ps->trans)
        transition_cancel(ps->trans);
    if (ps->on_free)
        ps->on_free(ps);
    if (ps->frame_cb) { wl_callback_destroy(ps->frame_cb); ps->frame_cb = NULL; }
    ps->frame_pending = 0;
    ps->frame_since_us = 0;
    SURFACE_CLEAR(ps->cairo);
    if (ps->cr) { cairo_destroy(ps->cr); ps->cr = NULL; }
    /* Keep the shm mapping resident for the next open (same-size reuse in
     * popup_surface_size_alloc); only the wl_buffer goes. */
    shm_pool_release_buffer(&ps->pool);
    ps->surf_configured = 0;
    ps->needs_render = 0;
    ps->surf_width = 0;
    ps->surf_height = 0;
}

static void
popup_xdg_configure(void *data, struct xdg_surface *xdg_surface,
                    uint32_t serial)
{
    struct popup_surface *ps = data;
    xdg_surface_ack_configure(xdg_surface, serial);
    if (!ps->popup) return;
    if (ps->cfg_width <= 0 || ps->cfg_height <= 0) return;
    popup_surface_size_alloc(ps, ps->cfg_width, ps->cfg_height);
    ps->surf_configured = 1;
    ps->needs_render = 1;
    if (ps->on_xdg_configure)
        ps->on_xdg_configure(ps);
}

static const struct xdg_surface_listener popup_xdg_surface_listener = {
    .configure = popup_xdg_configure,
};


static void
menu_commit(struct bar *b)
{
    struct surf_commit c = {
        .ready = b->menu_ps.surf_configured,
        .surface = b->menu_ps.surface,
        .pool = &b->menu_ps.pool,
        .cairo = b->menu_ps.cairo,
        .width = b->menu_ps.surf_width,
        .height = b->menu_ps.surf_height,
        .scale = b->scale,
        .frame_cb = &b->menu_ps.frame_cb,
        .frame_pending = &b->menu_ps.frame_pending,
        .listener = &popup_frame_listener,
        .listener_data = &b->menu_ps,
    };

    /* Everything the menu draws -- panel, context popup, power tooltip --
     * lives within the panel's x-range (0 .. +mw); the rest of
     * the full-width surface is transparent and redrawn identically.
     * Limiting damage to that range keeps the compositor from re-uploading
     * the whole output-width buffer every frame (e.g. throughout the
     * ease-in). Vertical travel during the transition spans the full
     * height, so y stays fully damaged. */
    if (!g_menu_full_damage && b->menu_ps.surf_width > 0 &&
        b->menu_ps.surf_height > 0) {
        int mw = menu_surface_width();
        int x0 = -2;        /* panel starts at the left edge, no shadow */
        int x1 = mw + 2;
        if (x0 < 0) x0 = 0;
        if (x1 > b->menu_ps.surf_width) x1 = b->menu_ps.surf_width;
        if (x1 > x0) {
            c.damage_valid = 1;
            c.damage_x = x0;
            c.damage_y = 0;
            c.damage_w = x1 - x0;
            c.damage_h = b->menu_ps.surf_height;
        }
    }
    if (!c.damage_valid)
        g_menu_full_damage = 0;

    surf_commit(&c);
    if (b->menu_ps.frame_pending)
        b->menu_ps.frame_since_us = g_get_monotonic_time();
}

/* Build a positioner that puts a bar popup directly above the bar, spanning its
 * full width. The bar layer surface is the popup's parent, so the anchor
 * rectangle is in bar-local coordinates: its top-left corner is the bar's
 * top-left, and top-left gravity grows the popup upwards from there. */
static struct xdg_positioner *
bar_popup_positioner(struct bar *b, int width, int height)
{
    struct xdg_positioner *pos =
        xdg_wm_base_create_positioner(g_wl.xdg_wm_base);
    if (!pos) return NULL;
    xdg_positioner_set_size(pos, width, height);
    xdg_positioner_set_anchor_rect(pos, 0, 0, b->width, b->height);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_TOP_LEFT);
    xdg_positioner_set_offset(pos, 0, 0);
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
    return pos;
}

static void menu_surface_destroy(struct bar *b);



static void
menu_on_popup_done(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    (void)ps;
    /* The compositor dismissed the grab: the surface is already unmapped, so
     * skip the close animation and drop the menu state at once. */
    if (b->menu_open)
        menu_close(b);
    else
        menu_surface_destroy(b);
}

static void
menu_on_xdg_configure(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    (void)ps;
    if (g_menu_trans.pending_open) {
        g_menu_trans.pending_open = 0;
        transition_begin_open(&g_menu_trans, (double)b->menu_ps.cfg_height,
                              &b->menu_ps.needs_render);
    }
}

static void hover_delay_clear(struct hover_delay *d);

static void
menu_hover_reset(void)
{
    g_pointer.hover_menu_idx = -1;
    g_pointer.hover_mid_pinned_idx = -1;
    g_pmenu.hover = -1;
    hover_delay_clear(&g_pmenu.tip);
}

static void
menu_surface_free(struct bar *b)
{
    popup_surface_free(&b->menu_ps);
}

static void
menu_surface_render(struct bar *b)
{
    if (!b->menu_ps.surf_configured || !b->menu_ps.cr) return;

    cairo_t *cr = b->menu_ps.cr;
    int scale = b->scale ? b->scale : 1;
    int wrapped = surf_half_begin(&b->menu_ps.pool, cr,
                                  b->menu_ps.surf_width,
                                  b->menu_ps.surf_height);
    transition_capture_pending(&g_menu_trans);

    transition_open_stale(&g_menu_trans);
    if (transition_draw_snapshot(cr, &g_menu_trans)) {
        cairo_surface_flush(b->menu_ps.cairo);
        menu_commit(b);
        goto out;
    }

    /* Live content from here on: start from a clean canvas. Snapshot
     * frames above don't need it -- their SOURCE blit covers the whole
     * clip and replaces the destination instead of blending over it. */
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    PangoLayout *pl = pango_ctx_layout(cr);
    if (!pl) {
        cairo_surface_flush(b->menu_ps.cairo);
        menu_commit(b);
        goto out;
    }
    layout_set_font_size(pl, FONT_SIZE);

    if (g_menu_trans.active && !g_menu_trans.closing &&
        !g_menu_trans.snap_blocked && !g_menu_trans.snapshot) {
        /* First frame of an open ease: draw the resting frame once and
         * capture it. The rest of the ease is a blit of that frame
         * (transition_draw_snapshot above), a fraction of a full redraw. */
        cairo_save(cr);
        menu_draw(cr, pl, g_bar.menu_height);
        cairo_restore(cr);
        transition_open_capture(&g_menu_trans, b->menu_ps.cairo, scale,
                                shm_pool_draw_y(&b->menu_ps.pool,
                                                b->menu_ps.surf_height) * scale,
                                b->menu_ps.surf_height * scale);
        if (transition_draw_snapshot(cr, &g_menu_trans)) {
            g_object_unref(pl);
            cairo_surface_flush(b->menu_ps.cairo);
            menu_commit(b);
            goto out;
        }
    }

    int translated = transition_begin_frame(cr, &g_menu_trans);
    menu_draw(cr, pl, g_bar.menu_height);
    transition_end_frame(cr, &g_menu_trans, translated);

    g_object_unref(pl);

    cairo_surface_flush(b->menu_ps.cairo);
    menu_commit(b);
out:
    surf_half_end(cr, wrapped);
}

/* The bar normally stays keyboard-inert (interactivity NONE), but its popups
 * need the keyboard: Escape and menu search must reach JTLab even when another
 * exclusive layer surface (jthub) is mapped.  The xdg_popup grab alone is not
 * enough -- it needs a recent input serial, which a bar covered by an overlay
 * may never see -- so ask for the layer keyboard while a popup is up and hand
 * it back when the last one goes away. */
static void
bar_update_keyboard_interactivity(void)
{
    if (!g_bar.layer_surface || !g_bar.surface) return;
    int want = (g_bar.fly_ps.popup && g_bar.fly_ps.grabbed)
        || g_bar.menu_ps.popup;
    zwlr_layer_surface_v1_set_keyboard_interactivity(g_bar.layer_surface,
        want ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
             : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(g_bar.surface);
}

static void
menu_surface_create(struct bar *b)
{
    b->menu_ps.trans = &g_menu_trans;
    b->menu_ps.full_damage = &g_menu_full_damage;
    b->menu_ps.on_xdg_configure = menu_on_xdg_configure;
    b->menu_ps.on_popup_done = menu_on_popup_done;
    if (b->menu_ps.popup) return;
    if (!g_wl.compositor || !g_wl.xdg_wm_base || !b->layer_surface) return;
    if (b->width <= 0 || b->menu_height <= 0) return;

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) return;
    b->menu_ps.surface = surf;

    b->menu_ps.xdg_surface =
        xdg_wm_base_get_xdg_surface(g_wl.xdg_wm_base, surf);
    if (!b->menu_ps.xdg_surface) { menu_surface_destroy(b); return; }
    xdg_surface_add_listener(b->menu_ps.xdg_surface,
                             &popup_xdg_surface_listener, &b->menu_ps);

    struct xdg_positioner *pos =
        bar_popup_positioner(b, menu_surface_width(), b->menu_height);
    if (!pos) { menu_surface_destroy(b); return; }
    b->menu_ps.popup = xdg_surface_get_popup(b->menu_ps.xdg_surface, NULL, pos);
    xdg_positioner_destroy(pos);
    if (!b->menu_ps.popup) { menu_surface_destroy(b); return; }
    xdg_popup_add_listener(b->menu_ps.popup, &popup_popup_listener, &b->menu_ps);

    /* The popup has to be adopted by the bar before its initial commit. The
     * grab gives the menu the same click-away dismissal as the flyouts; the
     * serial may be 0 when the menu is opened from the control socket. */
    zwlr_layer_surface_v1_get_popup(b->layer_surface, b->menu_ps.popup);
    /* A grab with serial 0 (menu opened from the control socket before any
     * pointer event) is rejected by compositors and dismisses the popup
     * instantly; the flyout path already guards this. Never grab during a
     * drag-and-drop either: the grab would replace the drag's. */
    if (g_wl.seat && g_pointer.last_serial && !dnd_in_progress())
        xdg_popup_grab(b->menu_ps.popup, g_wl.seat, g_pointer.last_serial);
    bar_update_keyboard_interactivity();

    /* Keep the transparent full-width remainder click-through so a press there
     * dismisses the grab instead of being swallowed by the popup. */
    struct wl_region *region = wl_compositor_create_region(g_wl.compositor);
    if (region) {
        wl_region_add(region, 0, 0,
                      menu_surface_width(),
                      b->menu_height);
        wl_surface_set_input_region(surf, region);
        wl_region_destroy(region);
    }

    b->menu_ps.req_width = menu_surface_width();
    b->menu_ps.req_height = b->menu_height;
    b->menu_ps.cfg_width = menu_surface_width();
    b->menu_ps.cfg_height = b->menu_height;
    b->menu_ps.surf_configured = 0;
    b->menu_ps.reposition_token = 0;
    wl_surface_commit(surf);
    /* The configure that follows is what kicks off the ease-in. */
    g_menu_trans.pending_open = 1;
}

static void
menu_surface_destroy(struct bar *b)
{
    if (!b->menu_ps.popup && !b->menu_ps.xdg_surface && !b->menu_ps.surface) return;
    transition_cancel(&g_menu_trans);
    if (b->menu_ps.popup) {
        xdg_popup_destroy(b->menu_ps.popup);
        b->menu_ps.popup = NULL;
    }
    if (b->menu_ps.xdg_surface) {
        xdg_surface_destroy(b->menu_ps.xdg_surface);
        b->menu_ps.xdg_surface = NULL;
    }
    if (b->menu_ps.surface) wl_surface_destroy(b->menu_ps.surface);
    b->menu_ps.surface = NULL;
    b->menu_ps.req_width = 0;
    b->menu_ps.req_height = 0;
    b->menu_ps.cfg_width = 0;
    b->menu_ps.cfg_height = 0;
    bar_update_keyboard_interactivity();
    menu_surface_free(b);
}

static void
menu_update_size(struct bar *b)
{
    if (!b->configured || !b->menu_ps.popup) return;
    int w = menu_surface_width();
    int h = b->menu_height;
    if (w <= 0 || h <= 0) return;

    if (b->menu_ps.req_width != w || b->menu_ps.req_height != h) {
        if (xdg_popup_get_version(b->menu_ps.popup) >=
            XDG_POPUP_REPOSITION_SINCE_VERSION) {
            struct xdg_positioner *pos = bar_popup_positioner(b, w, h);
            if (pos) {
                xdg_popup_reposition(b->menu_ps.popup, pos, ++b->menu_ps.reposition_token);
                xdg_positioner_destroy(pos);
                b->menu_ps.req_width = w;
                b->menu_ps.req_height = h;
            }
        }
    } else {
        b->menu_ps.needs_render = 1;
    }
}

static void
menu_close_done(void)
{
    /* Runs from the transition tick once the strip has eased fully out. */
    menu_surface_destroy(&g_bar);
    popup_release_queued();
}

/* ---------------------------------------------------------------------------
 * Flyout surface: the strip above the bar that hosts whichever of the nine
 * flyouts is open. Mirrors the menu surface's lifecycle.
 * ------------------------------------------------------------------------- */


/* Grow a damage union by one rect. */
static void
fly_damage_union(double *x0, double *y0, double *x1, double *y1,
                 double x, double y, double w, double h)
{
    if (w <= 0 || h <= 0) return;
    if (x < *x0) *x0 = x;
    if (y < *y0) *y0 = y;
    if (x + w > *x1) *x1 = x + w;
    if (y + h > *y1) *y1 = y + h;
}

static void
fly_commit(struct bar *b)
{
    struct surf_commit c = {
        .ready = b->fly_ps.surf_configured,
        .surface = b->fly_ps.surface,
        .pool = &b->fly_ps.pool,
        .cairo = b->fly_ps.cairo,
        .width = b->fly_ps.surf_width,
        .height = b->fly_ps.surf_height,
        .scale = b->scale,
        .frame_cb = &b->fly_ps.frame_cb,
        .frame_pending = &b->fly_ps.frame_pending,
        .listener = &popup_frame_listener,
        .listener_data = &b->fly_ps,
    };

    /* While a single panel slides within the strip, only that panel's travel
     * region changes. Limiting the commit to it keeps the compositor from
     * uploading the full full-screen buffer on every animated frame. */
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    int partial = 0;
    if (g_npop.open && g_npop_trans.active) {
        /* The sheet enters from the right edge, so everything from its resting
         * left edge to the surface edge is part of the travel region. */
        x0 = fmin(x0, g_npop.x);
        y0 = fmin(y0, g_npop.y);
        x1 = fmax(x1, b->fly_ps.surf_width);
        y1 = fmax(y1, g_npop.y + g_npop.h);
        partial = 1;
    }
    if (g_wlp.open && (g_wlp_trans.active || g_wlp.closing)) {
        x0 = fmin(x0, g_wlp.x);
        y0 = fmin(y0, g_wlp.y);
        x1 = fmax(x1, g_wlp.x + g_wlp.w);
        y1 = fmax(y1, b->fly_ps.surf_height);
        partial = 1;
    }
    /* Pure scrolling (no slide transition running) only moves pixels inside
     * the scrolling panel: the rest of the strip is redrawn identically
     * every frame, so limit the damage to the panel rect(s) instead of
     * making the compositor re-upload the whole full-width (and, with the
     * notification sheet open, full-height) buffer on every scroll frame.
     * The bar-app tooltip is drawn outside the panels, and the gpopup
     * preview animates its own geometry, so either one forces full damage. */
    if (!partial && !g_gpopup.animating && !g_bar_app_tip.shown) {
        if (g_npop.open && g_npop.anim_src) {
            x0 = fmin(x0, g_npop.x);
            y0 = fmin(y0, g_npop.y);
            x1 = fmax(x1, g_npop.x + g_npop.w);
            y1 = fmax(y1, g_npop.y + g_npop.h);
            partial = 1;
        }
        if (g_wlp.open && g_wlp.anim_src) {
            double body_h = g_wlp.h;
            x0 = fmin(x0, g_wlp.x);
            y0 = fmin(y0, g_wlp.y);
            x1 = fmax(x1, g_wlp.x + g_wlp.w);
            y1 = fmax(y1, g_wlp.y + body_h);
            partial = 1;
        }
    }
    /* Generic panel rects: any other open panel at rest -- and its
     * whole travel column while the strip itself eases (the panel
     * slides from the surface bottom to its resting rect) -- bounds
     * everything that changed, so a small panel on a surface kept
     * tall by a predecessor (or warm-sized, see g_fly_warm_h) does
     * not upload the full-height buffer every frame. The tooltip
     * draws outside panel rects and the group preview animates its
     * own geometry, so either still forces full damage above; a
     * closing snapshot likewise stays full-damage (a switch that
     * deferred its open during the ease has already set the incoming
     * panel's open flag, but the pixels moving are the outgoing
     * snapshot's, outside that rect). Heights use the full panel h
     * (a superset of the body actually drawn). */
    if (!partial && !popup_ease_out_active() && !g_gpopup.animating &&
        !g_bar_app_tip.shown) {
        double surf_b = (double)b->fly_ps.surf_height;
        double pb;
        if (g_gpopup.open) {
            /* g_gpopup.y is a 0 sentinel: the panel bottom-anchors at draw
             * time (py = y + bar_y_offset() - h), so at rest its rect starts
             * at surf_b - h, not at y. Using y here damaged the top of a
             * taller warm-sized surface and resting repaints (hover, live
             * preview recaptures) never uploaded -- only the full-damage
             * frames taken while an animation ran showed updates. */
            double gy = g_fly_trans.active ? g_gpopup.y
                                           : g_gpopup.y + surf_b - (double)g_gpopup.h;
            pb = g_fly_trans.active ? surf_b - g_gpopup.y : g_gpopup.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_gpopup.x, gy,
                             g_gpopup.w, pb);
        }
        if (g_cpop.open) {
            pb = g_fly_trans.active ? surf_b - g_cpop.y : g_cpop.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_cpop.x, g_cpop.y,
                             g_cpop.w, pb);
        }
        if (g_volpop.open) {
            pb = g_fly_trans.active ? surf_b - g_volpop.y : g_volpop.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_volpop.x, g_volpop.y,
                             g_volpop.w, pb);
        }
        if (g_tm.open) {
            pb = g_fly_trans.active ? surf_b - g_tm.y : (double)g_tm.height;
            fly_damage_union(&x0, &y0, &x1, &y1, g_tm.x, g_tm.y,
                             g_tm.w, pb);
        }
        if (g_wspop.open) {
            pb = g_fly_trans.active ? surf_b - g_wspop.y : g_wspop.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_wspop.x, g_wspop.y,
                             g_wspop.w, pb);
        }
        if (g_npop.open) {
            pb = g_fly_trans.active ? surf_b - g_npop.y : g_npop.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_npop.x, g_npop.y,
                             g_npop.w, pb);
        }
        if (g_calpop.open) {
            pb = g_fly_trans.active ? surf_b - g_calpop.y : g_calpop.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_calpop.x, g_calpop.y,
                             g_calpop.w, pb);
        }
        if (g_wlp.open) {
            pb = g_fly_trans.active ? surf_b - g_wlp.y : g_wlp.h;
            fly_damage_union(&x0, &y0, &x1, &y1, g_wlp.x, g_wlp.y,
                             g_wlp.w, pb);
        }
        if (x1 > x0 && y1 > y0)
            partial = 1;
    }
    if (partial) {
        x0 = fmax(0.0, floor(x0) - 2.0);
        y0 = fmax(0.0, floor(y0) - 2.0);
        x1 = fmin((double)b->fly_ps.surf_width, ceil(x1) + 2.0);
        y1 = fmin((double)b->fly_ps.surf_height, ceil(y1) + 2.0);
        if (!g_fly_full_damage && x1 > x0 && y1 > y0) {
            c.damage_valid = 1;
            c.damage_x = (int)x0;
            c.damage_y = (int)y0;
            c.damage_w = (int)(x1 - x0);
            c.damage_h = (int)(y1 - y0);
        }
    }
    if (!c.damage_valid)
        g_fly_full_damage = 0;

    surf_commit(&c);
    if (b->fly_ps.frame_pending)
        b->fly_ps.frame_since_us = g_get_monotonic_time();
}

static void
flyout_surface_free(struct bar *b)
{
    popup_surface_free(&b->fly_ps);
}

static void flyout_surface_destroy(struct bar *b);



static void
flyout_on_popup_done(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    /* A soft (no-grab) hint should never get a done event in normal flow,
     * but if the compositor dismisses it, just tear it down. */
    if (flyout_soft_only()) {
        if (g_gpopup.open && g_gpopup.hover_opened)
            gpopup_close();
        if (b->fly_ps.popup)
            flyout_surface_destroy(b);
        return;
    }
    /* The compositor dismissed the grab: the surface is already unmapped, so
     * skip the close animation and drop every flyout's state at once. */
    int resume_osk = g_osk.suspended;
    /* Dismissing a normal flyout must leave the keyboard alone; only the
     * wallpaper picker suspended it, and that one brings it back on close. */
    close_sibling_popups_keep_osk();
    if (b->fly_ps.popup)
        flyout_surface_destroy(b);
    if (resume_osk) {
        g_osk.suspended = 0;
        osk_open();
    }
}

static void
flyout_on_xdg_configure(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    (void)ps;
    /* Panels anchor against the surface height, which a recreate or a
     * width reposition may just have changed: recompute their y now so the
     * first frame at the new size is already bottom-anchored correctly. */
    popup_reposition_bottom_anchored();
    wlp_reposition();
    if (g_fly_trans.pending_open) {
        g_fly_trans.pending_open = 0;
        if (g_npop_slide_pending) {
            /* The notification panel eases in horizontally from the right, so
             * the strip itself appears at rest behind it. */
            g_npop_slide_pending = 0;
            transition_cancel(&g_fly_trans);
            notif_slide_start();
        } else {
            /* Ease over the panel's own height: it bottom-anchors at the
             * surface bottom, so travelling its height is exactly the rise
             * from behind the bar, however tall the surface is. */
            int pd = flyout_other_height();
            transition_begin_open(&g_fly_trans,
                                  pd > 0 ? (double)pd : (double)b->fly_ps.cfg_height,
                                  &b->fly_ps.needs_render);
        }
    } else if (g_npop_slide_pending) {
        /* Freshly created strip for the notification sheet: start the slide
         * now that the surface is mapped, so the full travel is visible. */
        g_npop_slide_pending = 0;
        notif_slide_start();
    }
}

/* Which transition's ease can be snapshot-blitted on the flyout surface right
 * now, if any. Only one moving thing at a time, and only while it is the sole
 * panel whose pixels shift: the blit moves the whole cached frame, so a
 * coexisting panel (the sheet and the picker may legitimately be open
 * together) would be dragged along with it. The group preview animates its
 * geometry and the bar-app tooltip fades in on its own clock, so either one
 * also rules a snapshot out. */
static struct transition *
flyout_snap_transition(void)
{
    if (g_gpopup.animating || g_bar_app_tip.shown) return NULL;
    int fly = g_fly_trans.active && !g_fly_trans.closing;
    int sheet = g_npop_trans.active;
    int picker = g_wlp_trans.active;
    if (fly + sheet + picker != 1) return NULL;
    if (fly) return &g_fly_trans;
    if (sheet)
        return (g_wlp.open || popup_flyout_open()) ? NULL : &g_npop_trans;
    return (g_npop.open || popup_flyout_open()) ? NULL : &g_wlp_trans;
}

static void
flyout_surface_render(struct bar *b)
{
    if (!b->fly_ps.surf_configured || !b->fly_ps.cr) return;

    cairo_t *cr = b->fly_ps.cr;
    int scale = b->scale ? b->scale : 1;
    int wrapped = surf_half_begin(&b->fly_ps.pool, cr,
                                  b->fly_ps.surf_width, b->fly_ps.surf_height);
    transition_capture_pending(&g_fly_trans);
    transition_open_stale(&g_fly_trans);
    struct transition *st = flyout_snap_transition();
    if (st && st != &g_fly_trans) transition_open_stale(st);
    if (transition_draw_snapshot(cr, &g_fly_trans)) {
        cairo_surface_flush(b->fly_ps.cairo);
        fly_commit(b);
        goto out;
    }
    if (st && st != &g_fly_trans && transition_draw_snapshot(cr, st)) {
        cairo_surface_flush(b->fly_ps.cairo);
        fly_commit(b);
        goto out;
    }

    /* Live content from here on: start from a clean canvas. Snapshot
     * frames above don't need it -- their SOURCE blit covers the whole
     * clip and replaces the destination instead of blending over it. */
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    PangoLayout *pl = pango_ctx_layout(cr);
    if (!pl) {
        cairo_surface_flush(b->fly_ps.cairo);
        fly_commit(b);
        goto out;
    }
    layout_set_font_size(pl, FONT_SIZE);

    if (st && !st->snap_blocked && !st->snapshot) {
        g_snap_capture = 1;
        cairo_save(cr);
        flyout_draw(cr, pl);
        cairo_restore(cr);
        g_snap_capture = 0;
        transition_open_capture(st, b->fly_ps.cairo, scale,
                                shm_pool_draw_y(&b->fly_ps.pool,
                                                b->fly_ps.surf_height) * scale,
                                b->fly_ps.surf_height * scale);
        if (transition_draw_snapshot(cr, st)) {
            g_object_unref(pl);
            cairo_surface_flush(b->fly_ps.cairo);
            fly_commit(b);
            goto out;
        }
    }

    int translated = transition_begin_frame(cr, &g_fly_trans);
    flyout_draw(cr, pl);
    transition_end_frame(cr, &g_fly_trans, translated);

    g_object_unref(pl);

    cairo_surface_flush(b->fly_ps.cairo);
    fly_commit(b);
out:
    surf_half_end(cr, wrapped);
}

static void
flyout_surface_create(struct bar *b, int width, int height)
{
    b->fly_ps.trans = &g_fly_trans;
    b->fly_ps.full_damage = &g_fly_full_damage;
    b->fly_ps.on_xdg_configure = flyout_on_xdg_configure;
    b->fly_ps.on_popup_done = flyout_on_popup_done;
    if (b->fly_ps.popup) return;
    if (!g_wl.compositor || !g_wl.xdg_wm_base || !b->layer_surface) return;
    if (width <= 0 || height <= 0) return;

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) return;
    b->fly_ps.surface = surf;

    b->fly_ps.xdg_surface =
        xdg_wm_base_get_xdg_surface(g_wl.xdg_wm_base, surf);
    if (!b->fly_ps.xdg_surface) { flyout_surface_destroy(b); return; }
    xdg_surface_add_listener(b->fly_ps.xdg_surface,
                             &popup_xdg_surface_listener, &b->fly_ps);

    /* Flyouts always hang directly off the bar, even while the keyboard is
     * open: the keyboard is its own popup, not part of the bar's height. */
    struct xdg_positioner *pos =
        bar_popup_positioner(b, width, height);
    if (!pos) { flyout_surface_destroy(b); return; }
    b->fly_ps.popup = xdg_surface_get_popup(b->fly_ps.xdg_surface, NULL, pos);
    xdg_positioner_destroy(pos);
    if (!b->fly_ps.popup) { flyout_surface_destroy(b); return; }
    xdg_popup_add_listener(b->fly_ps.popup, &popup_popup_listener, &b->fly_ps);

    /* The popup has to be adopted by the bar before its initial commit, and
     * the grab has to come after the parent is assigned: some compositors
     * reject a grab that arrives before get_popup(). */
    zwlr_layer_surface_v1_get_popup(b->layer_surface, b->fly_ps.popup);
    {
        int soft_only = flyout_soft_only();
        b->fly_ps.grabbed = !soft_only;
        if (!soft_only && g_wl.seat)
            xdg_popup_grab(b->fly_ps.popup, g_wl.seat, g_pointer.last_serial);
    }
    bar_update_keyboard_interactivity();

    b->fly_ps.req_width = width;
    b->fly_ps.req_height = height;
    b->fly_ps.cfg_width = width;
    b->fly_ps.cfg_height = height;
    b->fly_ps.surf_configured = 0;
    b->fly_ps.reposition_token = 0;
    wl_surface_commit(surf);
    /* The configure that follows is what kicks off the ease-in. */
    g_fly_trans.pending_open = 1;
}

static void
flyout_surface_destroy(struct bar *b)
{
    /* Nothing is warm once the strip is gone: keeping the session-max
     * height would make every later flyout ease capture and blit a buffer
     * sized by the tallest panel ever opened (the notification sheet is
     * full-height). A surface merely reused across a panel switch never
     * comes through here, so the warm-reuse path is unaffected. */
    g_fly_warm_h = 0;
    if (!b->fly_ps.popup && !b->fly_ps.xdg_surface && !b->fly_ps.surface) return;
    transition_cancel(&g_fly_trans);
    transition_cancel(&g_wlp_trans);
    if (g_wlp.closing) {
        /* The picker was mid-dismiss when the strip went away; drop it without
         * asking for another resize (we are already tearing the surface down). */
        g_wlp.closing = 0;
        g_wlp.open = 0;
        wlp_scroll_anim_cancel();
        if (g_wlp.loader) {
            g_thread_join(g_wlp.loader);
            g_wlp.loader = NULL;
        }
        /* Thumbnails stay resident (see wlp_finish_close). */
    }
    if (b->fly_ps.popup) {
        xdg_popup_destroy(b->fly_ps.popup);
        b->fly_ps.popup = NULL;
    }
    if (b->fly_ps.xdg_surface) {
        xdg_surface_destroy(b->fly_ps.xdg_surface);
        b->fly_ps.xdg_surface = NULL;
    }
    if (b->fly_ps.surface) wl_surface_destroy(b->fly_ps.surface);
    b->fly_ps.surface = NULL;
    b->fly_ps.req_width = 0;
    b->fly_ps.req_height = 0;
    b->fly_ps.cfg_width = 0;
    b->fly_ps.cfg_height = 0;
    b->fly_ps.grabbed = 0;
    bar_update_keyboard_interactivity();
    flyout_surface_free(b);
    /* Strip gone: if the bar was revealed over fullscreen for a flyout,
     * start hiding it again (the timer rechecks the other popups). */
    fs_hide_schedule();
}

static void
flyout_close_done(void)
{
    /* Runs from the transition tick once the strip has eased fully out. */
    flyout_surface_destroy(&g_bar);
    /* Release whatever open queued behind this close ease. */
    popup_release_queued();
}

/* ---------------------------------------------------------------------------
 * On-screen keyboard surface
 *
 * The keyboard is an xdg_popup of its own, like the launcher menu, so it can
 * stay open while other flyouts come and go. It deliberately does not request
 * an xdg_popup grab: a grab moves keyboard focus to the popup, which would
 * send the virtual-keyboard events back to JTLab instead of the application
 * being typed into. Without the grab the focused application keeps receiving
 * the keys, and the keyboard stays up until its bar toggle (or the wallpaper
 * picker) closes it.
 * ------------------------------------------------------------------------- */


static void
osk_commit(struct bar *b)
{
    struct surf_commit c = {
        .ready = b->osk_ps.surf_configured,
        .surface = b->osk_ps.surface,
        .pool = &b->osk_ps.pool,
        .cairo = b->osk_ps.cairo,
        .width = b->osk_ps.surf_width,
        .height = b->osk_ps.surf_height,
        .scale = b->scale,
        .frame_cb = &b->osk_ps.frame_cb,
        .frame_pending = &b->osk_ps.frame_pending,
        .listener = &popup_frame_listener,
        .listener_data = &b->osk_ps,
    };
    surf_commit(&c);
}

static void
osk_surface_free(struct bar *b)
{
    popup_surface_free(&b->osk_ps);
}



static void
osk_on_free(struct popup_surface *ps)
{
    (void)ps;
    osk_key_release();
}

static void
osk_on_popup_done(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    /* The compositor already unmapped the popup, so skip the close ease. */
    if (g_osk.open) {
        g_osk.open = 0;
        g_osk.hover_key = -1;
    }
    osk_surface_destroy(b);
}

static void
osk_on_xdg_configure(struct popup_surface *ps)
{
    struct bar *b = &g_bar;
    (void)ps;
    if (g_osk_trans.pending_open) {
        g_osk_trans.pending_open = 0;
        transition_begin_open(&g_osk_trans, (double)b->osk_ps.cfg_height,
                              &b->osk_ps.needs_render);
    }
}

static void
osk_surface_render(struct bar *b)
{
    if (!b->osk_ps.surf_configured || !b->osk_ps.cr) return;

    cairo_t *cr = b->osk_ps.cr;
    int scale = b->scale ? b->scale : 1;
    int wrapped = surf_half_begin(&b->osk_ps.pool, cr,
                                  b->osk_ps.surf_width, b->osk_ps.surf_height);
    transition_capture_pending(&g_osk_trans);

    transition_open_stale(&g_osk_trans);
    if (transition_draw_snapshot(cr, &g_osk_trans)) {
        cairo_surface_flush(b->osk_ps.cairo);
        osk_commit(b);
        goto out;
    }

    /* Live content from here on: start from a clean canvas. Snapshot
     * frames above don't need it -- their SOURCE blit covers the whole
     * clip and replaces the destination instead of blending over it. */
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    PangoLayout *pl = pango_ctx_layout(cr);
    if (!pl) {
        cairo_surface_flush(b->osk_ps.cairo);
        osk_commit(b);
        goto out;
    }
    layout_set_font_size(pl, FONT_SIZE);

    /* Snapshot the opening rise, but not while the keyboard also slides
     * sideways (osk_x_tick moves g_osk.x independently of the transition and
     * would freeze inside the cached frame; a later x start bumps the epoch
     * and drops the snapshot anyway). */
    if (g_osk_trans.active && !g_osk_trans.closing &&
        !g_osk_trans.snap_blocked && !g_osk_trans.snapshot && !g_osk.x_src) {
        cairo_save(cr);
        osk_draw(cr, pl);
        cairo_restore(cr);
        transition_open_capture(&g_osk_trans, b->osk_ps.cairo, scale,
                                shm_pool_draw_y(&b->osk_ps.pool,
                                                b->osk_ps.surf_height) * scale,
                                b->osk_ps.surf_height * scale);
        if (transition_draw_snapshot(cr, &g_osk_trans)) {
            g_object_unref(pl);
            cairo_surface_flush(b->osk_ps.cairo);
            osk_commit(b);
            goto out;
        }
    }

    int translated = transition_begin_frame(cr, &g_osk_trans);
    osk_draw(cr, pl);
    transition_end_frame(cr, &g_osk_trans, translated);

    g_object_unref(pl);

    cairo_surface_flush(b->osk_ps.cairo);
    osk_commit(b);
out:
    surf_half_end(cr, wrapped);
}

static void
osk_apply_input_region(struct bar *b)
{
    if (!b->osk_ps.surface) return;
    /* Only the keyboard panel takes input; the transparent margins around it
     * stay click-through so the desktop underneath is still reachable. */
    struct wl_region *region = wl_compositor_create_region(g_wl.compositor);
    if (!region) return;
    wl_region_add(region, (int32_t)g_osk.x, 0,
                  (int32_t)g_osk.w,
                  (int32_t)(g_osk.h));
    wl_surface_set_input_region(b->osk_ps.surface, region);
    wl_region_destroy(region);
}

/* The keyboard slides sideways when the launcher opens or closes. Ease the
 * panel toward its new slot at the same rate as the popup transitions, moving
 * the input region with it so clicks stay aligned while it travels. */
static gboolean
osk_x_tick(void *data)
{
    (void)data;
    double elapsed =
        (double)(g_get_monotonic_time() - g_osk.x_start_us) / 1000000.0;
    double p = 1.0 - exp(-TRANS_RATE * elapsed);
    g_osk.x = g_osk.x_from + (g_osk.x_target - g_osk.x_from) * p;

    if (fabs(g_osk.x_target - g_osk.x) < 0.5) {
        g_osk.x = g_osk.x_target;
        g_osk.x_src = NULL;
        osk_apply_input_region(&g_bar);
        g_bar.osk_ps.needs_render = 1;
        return G_SOURCE_REMOVE;
    }
    osk_apply_input_region(&g_bar);
    g_bar.osk_ps.needs_render = 1;
    return G_SOURCE_CONTINUE;
}

static void
osk_x_anim_stop(void)
{
    if (g_osk.x_src) {
        anim_src_destroy(g_osk.x_src);
        g_osk.x_src = NULL;
    }
}

static void
osk_x_anim_start(void)
{
    if (!g_bar.osk_ps.surface) return;
    if (fabs(g_osk.x_target - g_osk.x) < 0.5) {
        g_osk.x = g_osk.x_target;
        osk_x_anim_stop();
        osk_apply_input_region(&g_bar);
        g_bar.osk_ps.needs_render = 1;
        return;
    }
    /* Rebase from the current position so changing the destination mid-flight
     * (menu toggled again while the panel is still travelling) does not make
     * the panel jump. */
    g_osk.x_from = g_osk.x;
    g_osk.x_start_us = g_get_monotonic_time();
    if (g_osk.x_src) return;
    g_osk.x_src = anim_src_new(osk_x_tick, NULL);
}

static void
osk_surface_create(struct bar *b)
{
    b->osk_ps.trans = &g_osk_trans;
    b->osk_ps.on_xdg_configure = osk_on_xdg_configure;
    b->osk_ps.on_popup_done = osk_on_popup_done;
    b->osk_ps.on_free = osk_on_free;
    if (b->osk_ps.popup) return;
    if (!g_wl.compositor || !g_wl.xdg_wm_base || !b->layer_surface) return;

    osk_recalc_geometry();
    osk_x_anim_stop();
    g_osk.x = g_osk.x_target;
    int w = b->width;
    int h = (int)g_osk.h;
    if (w <= 0 || h <= 0) return;

    /* Keyboard spawned over a fullscreen window: reveal the bar with it,
     * like every other popup surface. */
    if (b->fs_any)
        fs_reveal_bar();

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) return;
    b->osk_ps.surface = surf;

    b->osk_ps.xdg_surface =
        xdg_wm_base_get_xdg_surface(g_wl.xdg_wm_base, surf);
    if (!b->osk_ps.xdg_surface) { osk_surface_destroy(b); return; }
    xdg_surface_add_listener(b->osk_ps.xdg_surface,
                             &popup_xdg_surface_listener, &b->osk_ps);

    struct xdg_positioner *pos = bar_popup_positioner(b, w, h);
    if (!pos) { osk_surface_destroy(b); return; }
    b->osk_ps.popup = xdg_surface_get_popup(b->osk_ps.xdg_surface, NULL, pos);
    xdg_positioner_destroy(pos);
    if (!b->osk_ps.popup) { osk_surface_destroy(b); return; }
    xdg_popup_add_listener(b->osk_ps.popup, &popup_popup_listener, &b->osk_ps);

    /* Adopt the popup without grabbing, so the focused application keeps
     * keyboard focus while the on-screen keys are typed. */
    zwlr_layer_surface_v1_get_popup(b->layer_surface, b->osk_ps.popup);

    osk_apply_input_region(b);

    b->osk_ps.req_width = w;
    b->osk_ps.req_height = h;
    b->osk_ps.cfg_width = w;
    b->osk_ps.cfg_height = h;
    b->osk_ps.surf_configured = 0;
    b->osk_ps.reposition_token = 0;
    wl_surface_commit(surf);
    /* The configure that follows is what kicks off the ease-in. */
    g_osk_trans.pending_open = 1;
}

static void
osk_surface_destroy(struct bar *b)
{
    if (!b->osk_ps.popup && !b->osk_ps.xdg_surface && !b->osk_ps.surface) return;
    osk_x_anim_stop();
    transition_cancel(&g_osk_trans);
    if (b->osk_ps.popup) {
        xdg_popup_destroy(b->osk_ps.popup);
        b->osk_ps.popup = NULL;
    }
    if (b->osk_ps.xdg_surface) {
        xdg_surface_destroy(b->osk_ps.xdg_surface);
        b->osk_ps.xdg_surface = NULL;
    }
    if (b->osk_ps.surface) wl_surface_destroy(b->osk_ps.surface);
    b->osk_ps.surface = NULL;
    b->osk_ps.req_width = 0;
    b->osk_ps.req_height = 0;
    b->osk_ps.cfg_width = 0;
    b->osk_ps.cfg_height = 0;
    osk_surface_free(b);
    /* Keyboard gone: hide a bar revealed over fullscreen for it. */
    fs_hide_schedule();
}

static void
osk_close_done(void)
{
    /* Runs from the transition tick once the keyboard has eased out. */
    osk_surface_destroy(&g_bar);
}

static void
osk_surface_close(struct bar *b)
{
    if (!b->osk_ps.popup && !b->osk_ps.xdg_surface && !b->osk_ps.surface) return;
    osk_x_anim_stop();
    if (b->osk_ps.dismissed) {
        osk_surface_destroy(b);
        return;
    }
    int animating = 0;
    if (b->osk_ps.popup && b->osk_ps.surf_configured && b->osk_ps.cairo) {
        int scale = b->scale ? b->scale : 1;
        animating = transition_begin_close(&g_osk_trans, b->osk_ps.cairo,
                                           b->osk_ps.surf_width * scale,
                                           b->osk_ps.surf_height * scale,
                                           shm_pool_draw_y(&b->osk_ps.pool,
                                               b->osk_ps.surf_height) * scale,
                                           scale, b->osk_ps.surf_height,
                                           &b->osk_ps.needs_render,
                                           osk_close_done);
    }
    if (!animating)
        osk_surface_destroy(b);
}

static void
osk_update_size(struct bar *b)
{
    if (!b->configured || !b->osk_ps.popup) return;
    osk_recalc_geometry();
    osk_x_anim_stop();
    g_osk.x = g_osk.x_target;
    int w = b->width;
    int h = (int)g_osk.h;
    if (w <= 0 || h <= 0) return;

    if (b->osk_ps.req_width != w || b->osk_ps.req_height != h) {
        if (xdg_popup_get_version(b->osk_ps.popup) >=
            XDG_POPUP_REPOSITION_SINCE_VERSION) {
            struct xdg_positioner *pos = bar_popup_positioner(b, w, h);
            if (pos) {
                xdg_popup_reposition(b->osk_ps.popup, pos, ++b->osk_ps.reposition_token);
                xdg_positioner_destroy(pos);
                b->osk_ps.req_width = w;
                b->osk_ps.req_height = h;
            }
        }
    } else {
        b->osk_ps.needs_render = 1;
    }
    /* The centred panel moved with the bar width; keep its input region in
     * step even when the popup size itself did not change. */
    osk_apply_input_region(b);
}

/* The keyboard shares the screen with the launcher, which occupies the left
 * edge. Re-lay it out when the launcher opens or closes so it clears the menu
 * and returns to the centre afterwards. */
static void
osk_menu_layout_changed(void)
{
    if (!g_bar.osk_ps.surface) return;
    osk_recalc_geometry();
    osk_x_anim_start();
    osk_apply_input_region(&g_bar);
    g_bar.osk_ps.needs_render = 1;
}

/* Does the incoming panel (needing h px) not fit the current flyout
 * surface? A surface still awaiting its first configure fits up to the
 * height it was requested at. If the compositor clamped that request
 * (configure came back smaller), recreating would just clamp again on
 * every call, so accept the smaller surface. */
static int
flyout_needs_recreate(struct bar *b, int h)
{
    if (!b->fly_ps.popup) return 0;
    int usable = b->fly_ps.surf_configured ? b->fly_ps.surf_height
                                        : b->fly_ps.req_height;
    if (h <= usable) return 0;
    if (b->fly_ps.surf_configured && b->fly_ps.cfg_height < b->fly_ps.req_height)
        return 0;
    return 1;
}

/* Bring the flyout surface up or down as flyouts open and close. The bar's
 * own surface is always BAR_HEIGHT and never changes; this surface is
 * created at the incoming panel's height and is never resized in place --
 * a taller panel recreates it (see below), a shorter one simply
 * bottom-anchors inside it. The reallocation happens in the configure
 * handler; all that happens here is create/drop/recreate as needed and let
 * the render flag follow. */
static void
flyout_update_size(struct bar *b)
{
    if (!b->configured) return;
    int h = flyout_other_height();
    /* A flyout opening supersedes a menu open queued behind a close ease.
     * A panel that is merely easing out still counts in h -- the wallpaper
     * picker keeps its open flag until its slide finishes -- so only drop
     * the queue when something is actually staying open. Otherwise closing
     * the sheet and the picker together (menu click) loses the queued menu
     * open after the first of the two closes completes. */
    if (h > 0 && !g_npop.closing && !g_wlp.closing &&
        g_popup_queued == POPUP_QUEUED_MENU)
        g_popup_queued = POPUP_QUEUED_NONE;
    if (h > 0)
        g_fly_panel_h = h;
    if (h > g_fly_warm_h)
        g_fly_warm_h = h;
    int create_h = g_fly_warm_h;
    {
        double full_h = bar_screen_height() - BAR_HEIGHT;
        if (create_h > full_h)
            create_h = (int)full_h;
        if (create_h < h)
            create_h = h;
    }

    if (b->fly_ps.surface)
        b->fly_ps.needs_render = 1;

    if (h <= 0) {
        /* Nothing is queued to open any more (e.g. the waiting panel was
         * toggled shut during its predecessor's ease-out). */
        if (g_popup_queued == POPUP_QUEUED_FLYOUT)
            g_popup_queued = POPUP_QUEUED_NONE;
        /* The compositor already dismissed the grab, so there is no mapped
         * surface left to animate; tear the popup down now. */
        if (b->fly_ps.dismissed || g_fly_skip_close) {
            transition_cancel(&g_fly_trans);
            if (b->fly_ps.popup) flyout_surface_destroy(b);
            return;
        }
        /* Nothing should be open. If the strip is still up, ease it out and
         * tear it down at the end; otherwise there is nothing to do. */
        if (g_fly_trans.closing)
            return;
        if (b->fly_ps.popup && b->fly_ps.surf_configured && b->fly_ps.cairo) {
            int scale = b->scale ? b->scale : 1;
            int horiz = g_fly_close_horizontal;
            /* Travel only the panel's own height, not the surface's: the
             * surface may be taller than the panel (kept from a taller
             * predecessor), and easing over its full height would flash
             * the panel out in a few frames and then sit empty. */
            double dist = horiz ? (g_bar.width - g_npop.x)
                                : (double)g_fly_panel_h;
            if (dist < 1.0) dist = b->fly_ps.surf_height;
            if (transition_begin_close(&g_fly_trans, b->fly_ps.cairo,
                                       b->fly_ps.surf_width * scale,
                                       b->fly_ps.surf_height * scale,
                                       shm_pool_draw_y(&b->fly_ps.pool,
                                           b->fly_ps.surf_height) * scale,
                                       scale, dist,
                                       &b->fly_ps.needs_render,
                                       flyout_close_done)) {
                g_fly_trans.horizontal = horiz;
                return;
            }
        }
        if (b->fly_ps.popup) flyout_surface_destroy(b);
        return;
    }

    /* Something is open on the strip (h > 0 above): a flyout, the group
     * popup, or the Super+J/K all-windows preview. Over a fullscreen
     * window, reveal the bar with it instead of leaving it hidden under
     * the app -- this is the one path every flyout spawn comes through. */
    if (b->fs_any)
        fs_reveal_bar();

    /* A new popup is taking over the strip -- either replacing one that was
     * still easing out, or a second switch landing before the previous
     * surface's configure arrived.
     *
     * If the outgoing panel is easing out, let it finish first: its open
     * flag is already 0 and the incoming panel's is already 1. For a strip
     * close, flyout_close_done() recreates the surface for the incoming
     * panel once the close completes; for a sheet/picker slide-out (which
     * keeps the surface), the wait releases here and the incoming panel
     * eases in on the existing surface. Cancelling the close here would
     * make the outgoing panel vanish at once.
     *
     * The incoming panel needs h px. If the current surface already fits
     * it, keep the surface: panels bottom-anchor against the surface
     * height, so a shorter panel taking over a taller surface still lands
     * flush above the bar and nothing needs to resize. Only when the panel
     * does not fit is the surface dropped and recreated at height h by the
     * create path below -- never resized in place, since a resize is
     * asynchronous (reposition + configure) and frames drawn meanwhile
     * would land on the outgoing surface's height. */
    /* Wait for any predecessor ease-out to finish before animating in.
     * Strip/menu closes always block; a sheet/picker slide-out blocks
     * only when another flyout is the incoming panel (the sheet/picker
     * pair legitimately coexists). */
    if (popup_ease_out_active() &&
        (g_fly_trans.closing || g_menu_trans.closing ||
         g_popup_queued == POPUP_QUEUED_FLYOUT || popup_flyout_open())) {
        g_popup_queued = POPUP_QUEUED_FLYOUT;
        return;
    }
    if (g_popup_queued == POPUP_QUEUED_FLYOUT) {
        g_popup_queued = POPUP_QUEUED_NONE;
        /* First frame after the wait: upload the whole surface so no
         * predecessor pixels survive outside the incoming rect, then
         * ease in on the kept surface. (A destroyed/recreated surface
         * needs neither: its allocation already forces full damage and
         * its configure starts the ease.) */
        g_fly_full_damage = 1;
        if (g_npop_slide_pending && b->fly_ps.popup && b->fly_ps.surf_configured)
            notif_slide_kick();
        else if (b->fly_ps.popup && b->fly_ps.surf_configured &&
                 !flyout_needs_recreate(b, h) && !g_npop_slide_pending)
            transition_begin_open(&g_fly_trans, (double)h,
                                  &b->fly_ps.needs_render);
    }
    if (g_fly_trans.pending_open) {
        transition_cancel(&g_fly_trans);
        if (flyout_needs_recreate(b, h)) {
            flyout_surface_destroy(b);
        } else if (b->fly_ps.popup && !b->fly_ps.surf_configured) {
            /* Fresh surface still awaiting its configure at a fitting
             * height: that configure starts the ease-in. (transition_cancel
             * above cleared pending_open; restore it for the configure.) */
            g_fly_trans.pending_open = 1;
            b->fly_ps.needs_render = 1;
        } else if (b->fly_ps.popup) {
            /* Fits on the existing surface: no configure is coming. The
             * notification panel starts its own horizontal slide instead of
             * the strip's vertical ease; notif_slide_kick() runs right
             * after this returns. */
            if (g_npop_slide_pending)
                b->fly_ps.needs_render = 1;
            else
                transition_begin_open(&g_fly_trans, (double)h,
                                      &b->fly_ps.needs_render);
        }
    }

    if (!b->fly_ps.popup) {
        flyout_surface_create(b, b->width, create_h);
        /* The pointer has not moved since the click that opened this popup, so
         * its coordinates are still the anchor icon's -- on the bar, not on
         * the strip. Mark it stale so popup_coords_safe() drops the first
         * click after opening instead of hitting a panel out of nowhere.
         * This used to fall out of bar_reinit_shm() running on every open. */
        g_box.resize_at_ms = now_ms();
        return;
    }

    {
        int soft_only = flyout_soft_only();
        int need_grab = !soft_only;
        if (need_grab != b->fly_ps.grabbed) {
            flyout_surface_destroy(b);
            flyout_surface_create(b, b->width, create_h);
            g_box.resize_at_ms = now_ms();
            return;
        }
    }

    /* The open panel itself grew past the surface (a device appearing in
     * the volume list, a taller group preview): recreate at the new height
     * rather than resizing in place, same reasoning as a switch. Shrinking
     * needs nothing -- the panel bottom-anchors inside the existing
     * surface. A width change (output reconfigured) repositions in place
     * at the surface's current height. */
    if (flyout_needs_recreate(b, h)) {
        flyout_surface_destroy(b);
        flyout_surface_create(b, b->width, create_h);
        g_box.resize_at_ms = now_ms();
        return;
    }
    if (b->fly_ps.req_width != b->width) {
        int usable_h = b->fly_ps.surf_configured ? b->fly_ps.surf_height
                                              : b->fly_ps.req_height;
        if (xdg_popup_get_version(b->fly_ps.popup) >=
            XDG_POPUP_REPOSITION_SINCE_VERSION) {
            struct xdg_positioner *pos =
                bar_popup_positioner(b, b->width, usable_h);
            if (pos) {
                xdg_popup_reposition(b->fly_ps.popup, pos, ++b->fly_ps.reposition_token);
                xdg_positioner_destroy(pos);
                b->fly_ps.req_width = b->width;
            }
        }
    } else {
        b->fly_ps.needs_render = 1;
    }
}

static void
bar_render(struct bar *b)
{
    int wrapped = (b->configured && b->cr)
        ? surf_half_begin(&b->pool, b->cr, b->width, b->height) : 0;
    bar_draw(b);
    surf_half_end(b->cr, wrapped);
#ifdef JTLAB_DEBUG
    const char *dump = getenv("JTLAB_DUMP");
    if (dump && !getenv("JTLAB_DUMPED") && b->configured) {
        setenv("JTLAB_DUMPED", "1", 1);
        if (!getenv("JTLAB_VOLDUMP")) {
            b->menu_open = 1;
            b->menu_height = calc_menu_height();
            menu_filter_update();
        }
        strcpy(g_sys.player_bus, "org.mpris.MediaPlayer2.mpd");
        strcpy(g_sys.track, "Debug Track Name");
        strcpy(g_sys.artist, "Debug Artist");
        strcpy(g_sys.album, "Debug Album");
        strcpy(g_sys.status, "Playing");
        strcpy(g_sys.art_path, "/tmp/opencode/fake_art.png");
        art_reload();
        {
            const char *art = getenv("JTLAB_ART_TEST");
            if (art) {
                char cache[512];
                art_cache_path(art, cache, sizeof(cache));
                snprintf(g_sys.art_path, sizeof(g_sys.art_path), "%s", cache);
                if (access(cache, R_OK) == 0)
                    art_reload();
                else
                    art_download_start(art, cache);
            }
        }
        {
            const char *s = getenv("JTLAB_SEARCH");
            if (s) {
                strncpy(g_app.search, s, sizeof(g_app.search) - 1);
                g_app.search[sizeof(g_app.search) - 1] = '\0';
                menu_filter_update();
            }
        }
        if (getenv("JTLAB_VOLDUMP")) {
            g_box.audio_present = 1;
            const char *vh = getenv("JTLAB_VOL_HOVER");
            if (vh && strncmp(vh, "tab", 3) == 0 && strlen(vh) == 4 &&
                (vh[3] == '0' || vh[3] == '1'))
                g_volpop.tab = vh[3] - '0';
            volpop_open();
            if (vh) {
                if (strcmp(vh, "tab0") == 0 || strcmp(vh, "tab1") == 0 ||
                    strcmp(vh, "tab") == 0)
                    g_volpop.hover_tab = g_volpop.tab;
                else if (strcmp(vh, "mute") == 0)
                    g_volpop.hover_mute = 1;
                else {
                    int r = atoi(vh);
                    if (r >= 0) g_volpop.hover_dev = r;
                }
            }
        } else {
            const char *whov = getenv("JTLAB_WS_HOVER");
            if (whov) {
                wspop_open();
                g_wspop.hover_row = atoi(whov);
            }
        }
        {
            const char *ctx = getenv("JTLAB_CTX");
            if (ctx && b->menu_open) {
                int app = 0;
                double cx = POWER_COL_W + 40;
                double cy = 60;
                if (sscanf(ctx, "%d,%lf,%lf", &app, &cx, &cy) >= 1)
                    ctx_open(app, cx, cy);
            }
        }
        bar_update_size(b);
        if (b->menu_open) {
            menu_surface_create(b);
            popup_surface_size_alloc(&b->menu_ps, menu_surface_width(), b->menu_height);
            b->menu_ps.surf_configured = 1;
            b->menu_ps.needs_render = 1;
            menu_surface_render(&g_bar);
        }
    }
    {
        const char *dl = getenv("JTLAB_DUMP_DELAY");
        if (dl) {
            double secs = atof(dl);
            struct timespec ts = { (time_t)secs,
                                  (long)((secs - (time_t)secs) * 1e9) };
            nanosleep(&ts, NULL);
        }
    }
    if (dump) {
        if (!getenv("JTLAB_DUMPED")) {
            bar_commit(b);
            return;
        }
        int scale = b->scale ? b->scale : 1;
        int pw = b->width * scale, ph = b->height * scale;
        int stride = cairo_image_surface_get_stride(b->cairo);
        FILE *f = fopen(dump, "wb");
        if (f) {
            fwrite(&pw, sizeof(int), 1, f);
            fwrite(&ph, sizeof(int), 1, f);
            fwrite(&stride, sizeof(int), 1, f);
            fwrite((char *)b->pool.data + (size_t)b->pool.cur * b->pool.half,
                   1, (size_t)stride * ph, f);
            fclose(f);
        }
        if (b->menu_open && b->menu_ps.cairo) {
            char menu_dump[1024];
            snprintf(menu_dump, sizeof(menu_dump), "%s.menu", dump);
            int mscale = b->scale ? b->scale : 1;
            int mpw = b->menu_ps.surf_width * mscale;
            int mph = b->menu_ps.surf_height * mscale;
            int mstride = cairo_image_surface_get_stride(b->menu_ps.cairo);
            FILE *mf = fopen(menu_dump, "wb");
            if (mf) {
                fwrite(&mpw, sizeof(int), 1, mf);
                fwrite(&mph, sizeof(int), 1, mf);
                fwrite(&mstride, sizeof(int), 1, mf);
                fwrite((char *)b->menu_ps.pool.data +
                       (size_t)b->menu_ps.pool.cur * b->menu_ps.pool.half,
                       1, (size_t)mstride * mph, mf);
                fclose(mf);
            }
        }
        exit(0);
    }
#endif
    bar_commit(b);
}

/* Re-allocate the bar's SHM pool + cairo surface for a new logical size.
 * Returns 0 on failure (fd<0), 1 on success. Marks the size as pending. */
static int
bar_reinit_shm(struct bar *b, int w, int h, int scale)
{
    int phys_w = w * scale;
    int phys_h = h * scale;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, phys_w);
    size_t buf_size = (size_t)stride * (size_t)phys_h;

    if (b->cr) { cairo_destroy(b->cr); b->cr = NULL; }
    SURFACE_CLEAR(b->cairo);
    /* Two halves: one presented while the other is drawn. */
    if (shm_pool_init(&b->pool, buf_size * 2) < 0) {
        b->needs_render = 0;
        return 0;
    }
    b->pool.half = buf_size;
    pool_cairo_init(&b->pool, &b->cairo, &b->cr, phys_w, phys_h * 2, stride, scale);
    b->resize_pending = 1;
    g_box.resize_at_ms = now_ms();
    return 1;
}

static void
bar_update_size(struct bar *b)
{
    if (!b->layer_surface || !b->configured) return;
    /* The bar is always exactly BAR_HEIGHT tall now. Flyouts live on their own
     * surface, so opening one no longer resizes or reallocates this buffer --
     * this only reallocates when the output width or scale changes. */
    int total = BAR_HEIGHT;
    int scale = b->scale ? b->scale : 1;
    int w = b->width;

    zwlr_layer_surface_v1_set_size(b->layer_surface, 0, (uint32_t)total);

    if (total != b->prev_height) {
        if (b->frame_pending) {
            b->size_dirty = 1;
            b->needs_render = 1;
            return;
        }
        if (!bar_reinit_shm(b, w, total, scale)) return;
        b->height = total;
        b->prev_height = total;
    }

    int wrapped = (b->configured && b->cr)
        ? surf_half_begin(&b->pool, b->cr, b->width, b->height) : 0;
    bar_draw(b);
    surf_half_end(b->cr, wrapped);
    bar_commit(b);
    b->needs_render = 0;
}

static void
menu_close(struct bar *b)
{
    if (!b->menu_open) return;
    b->menu_open = 0;
    b->menu_height = 0;
    osk_menu_layout_changed();
    menu_scroll_anim_cancel();
    mid_pinned_scroll_anim_cancel();
    mid_drag_reset();
    menu_hover_reset();
    ctx_close();
    menu_search_clear();
    g_app.menu_sel = 0;

    /* The compositor already dismissed the grab, so there is no mapped
     * surface left to animate; tear the popup down now. */
    if (b->menu_ps.dismissed) {
        menu_surface_destroy(b);
        bar_update_size(b);
        fs_hide_schedule();    /* bar revealed for the menu: hide it again */
        return;
    }

    int animating = 0;
    if (b->menu_ps.popup && b->menu_ps.surf_configured && b->menu_ps.cairo) {
        int scale = b->scale ? b->scale : 1;
        animating = transition_begin_close(&g_menu_trans, b->menu_ps.cairo,
                                           b->menu_ps.surf_width * scale,
                                           b->menu_ps.surf_height * scale,
                                           shm_pool_draw_y(&b->menu_ps.pool,
                                               b->menu_ps.surf_height) * scale,
                                           scale, b->menu_ps.surf_height,
                                           &b->menu_ps.needs_render,
                                           menu_close_done);
    }
    if (!animating)
        menu_surface_destroy(b);
    bar_update_size(b);
    /* If the bar was revealed over fullscreen just for this menu, the
     * timer drops it back once the pointer is off the bar too (it
     * rechecks popup/pointer state at fire time). */
    fs_hide_schedule();
}

static void
close_sibling_popups_keep_osk(void)
{
    gpopup_close();
    cpop_close();
    volpop_close();
    tray_menu_close();
    wspop_close();
    /* Let the sheet slide out alongside the popup taking over: the surface
     * stays at full height underneath both (panels bottom-anchor inside it
     * and it is never resized in place), so coexistence is harmless now.
     * Actions that hand focus to another app still use notifpop_close_now()
     * directly, since they must drop the grab first. */
    notifpop_close();
    calpop_close();
    wlp_close();
    ctx_close();
}

static void
close_sibling_popups(void)
{
    close_sibling_popups_keep_osk();
    osk_close();
    g_osk.suspended = 0;
}

/* Close the other flyouts without dismissing the keyboard. Opening any popup
 * (including the launcher menu) leaves the keyboard up and stacks above it;
 * only the wallpaper picker suspends it. If the keyboard was suspended by that
 * picker, closing the picker through this path brings it back. */
static void
close_siblings_for_popup(void)
{
    close_sibling_popups_keep_osk();
    osk_resume();
}

static void
close_all_popups(void)
{
    /* An explicit dismiss-all also drops any queued open. */
    g_popup_queued = POPUP_QUEUED_NONE;
    /* The launcher menu lives on its own surface and is not part of the
     * sibling set, so close both groups. The keyboard is deliberately kept:
     * it stays open until its own toggle (or the wallpaper picker) closes it,
     * and any other flyout is stacked above it. */
    if (g_bar.menu_open)
        menu_close(&g_bar);
    close_sibling_popups_keep_osk();
    osk_resume();
}

static void
close_all_popups_full(void)
{
    if (g_bar.menu_open)
        menu_close(&g_bar);
    close_sibling_popups();
}

static void
close_all_and_render(void)
{
    close_all_popups();
    render_request();
}

/* Handing focus to an app dismisses the bar's transient surfaces and the
 * jthub overview popup.  The on-screen keyboard keeps its own toggle. */
static void
dismiss_for_app_focus(void)
{
    close_all_popups();
    jthub_ctl("quit");
}

static void
menu_open(struct bar *b)
{
    if (b->menu_open) return;
    /* A previous instance may still be easing out; reclaim the surface rather
     * than letting its teardown fire under the new menu. */
    if (g_menu_trans.closing)
        transition_cancel(&g_menu_trans);
    close_siblings_for_popup();
    /* Let a predecessor flyout finish easing out first; the close-done
     * paths release this queue via popup_release_queued(). */
    g_popup_queued = POPUP_QUEUED_MENU;
    if (popup_ease_out_active())
        return;
    g_popup_queued = POPUP_QUEUED_NONE;
    menu_search_clear();
    b->menu_scroll = 0;
    b->menu_anim_px = 0;
    b->menu_scroll_target_px = 0;
    menu_scroll_anim_cancel();
    b->mid_scroll = 0;
    b->mid_anim_px = 0;
    b->mid_scroll_target_px = 0;
    mid_pinned_scroll_anim_cancel();
    g_app.menu_sel = 0;
    menu_filter_update();
    b->menu_height = calc_menu_height();
    b->menu_open = 1;
    menu_hover_reset();
    osk_menu_layout_changed();
    /* Launched over a fullscreen window (e.g. the keybind toggle, with no
     * bottom-edge hover first): bring the full bar up on OVERLAY with the
     * menu instead of leaving it hidden under the fullscreen app. */
    if (b->fs_any)
        fs_reveal_bar();
    menu_surface_create(b);
    /* If the popup survived the cancel, reposition it to the new height;
     * menu_surface_create() early-returns when it exists. */
    menu_update_size(b);
    b->menu_ps.needs_render = 1;
    bar_update_size(b);
}

static void
menu_search_launch(void)
{
    if (g_app.menu_n == 0) return;
    int idx = g_app.menu_idx[g_app.menu_sel];
    run_cmd(g_app.apps[idx].exec, g_app.apps[idx].terminal);
    menu_close(&g_bar);
}

static int
menu_power_hit_test(double px, double py)
{
    if (!g_bar.menu_open) return -1;
    double mx = 0;
    double my = 0;
    double mh_body = g_bar.menu_height;
    double settings_y = my + menu_settings_row_base();
    if (in_rect(px, py, mx, settings_y, POWER_COL_W, POWER_ROW_H))
        return POWER_SETTINGS_IDX;
    if (in_rect(px, py, mx, settings_y + POWER_ROW_H, POWER_COL_W, POWER_ROW_H))
        return POWER_JARCH_IDX;
    double row_base = menu_power_row_base(mh_body);
    if (!in_rect(px, py, mx, my + row_base,
                 POWER_COL_W, (POWER_ACTION_COUNT + 1) * POWER_ROW_H)) return -1;
    int row = (int)((py - my - row_base) / POWER_ROW_H);
    if (row == 0) return POWER_LOCK_IDX;
    if (row >= 1 && row <= POWER_ACTION_COUNT) return row - 1;
    return -1;
}

static int
app_match(const char *desktop_id, const char *app_id)
{
    if (!desktop_id || !app_id || !desktop_id[0] || !app_id[0])
        return 0;
    if (strcasecmp(desktop_id, app_id) == 0)
        return 1;
    size_t dl = strlen(desktop_id);
    size_t al = strlen(app_id);
    if (dl < al && strcasecmp(app_id + al - dl, desktop_id) == 0)
        return 1;
    if (al < dl && strcasecmp(desktop_id + dl - al, app_id) == 0)
        return 1;
    return 0;
}

static int
app_matches_id(const struct app_entry *a, const char *app_id)
{
    if (!a || !app_id) return 0;
    if (app_match(a->desktop_id, app_id)) return 1;
    if (a->wm_class && a->wm_class[0] &&
        strcasecmp(a->wm_class, app_id) == 0)
        return 1;
    return 0;
}

static int
windows_of_app(const struct app_entry *a, int *out, int max)
{
    int n = 0;
    for (int i = 0; i < g_n_toplevels && n < max; i++) {
        if (!app_matches_id(a, g_toplevels[i].app_id)) continue;
        if (out) out[n] = i;
        n++;
    }
    return n;
}

static int
app_index_by_app_id(const char *app_id)
{
    if (!app_id) return -1;
    for (int i = 0; i < g_app.n_apps; i++) {
        if (app_matches_id(&g_app.apps[i], app_id))
            return i;
    }
    return -1;
}

static int
pinned_running(int pinned_idx)
{
    const struct app_entry *a = &g_app.apps[g_app.pinned[pinned_idx]];
    return windows_of_app(a, NULL, 1) > 0;
}

static int
bar_y_offset(void)
{
    /* Bottom-anchor reference for panels: the height of the flyout surface
     * while one is mapped, otherwise the open panels' height (a surface is
     * about to be created at that height). Panels anchor to the surface
     * bottom -- which the positioner puts exactly at the bar's top edge --
     * so no popup's height ever moves the bar's top, and a panel taking
     * over a taller surface left by its predecessor still lands flush
     * above the bar instead of floating at the surface's top. A top inset
     * would go here too, once the bar can spawn at the top of the screen. */
    if (g_bar.fly_ps.surf_height > 0)
        return g_bar.fly_ps.surf_height;
    return flyout_other_height();
}

static int
pill_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, 10, MENU_PILL_W, MENU_PILL_H);
}

static int
bell_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, show_desktop_x() - TRAY_GAP - NOTIF_ICON_SIZE,
                             NOTIF_ICON_SIZE, NOTIF_ICON_SIZE);
}

static int
clock_hit_test(double px, double py)
{
    double bell_left = show_desktop_x() - TRAY_GAP - NOTIF_ICON_SIZE;
    double clock_x = bell_left - TRAY_GAP - time_text_width();
    return bar_icon_hit_test(px, py, clock_x, time_text_width(), NOTIF_ICON_SIZE);
}

static int
net_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, net_icon_x(), NOTIF_ICON_SIZE, NOTIF_ICON_SIZE);
}

static int
audio_hit_test(double px, double py)
{
    return bar_icon_hit_test(px, py, audio_icon_x(), NOTIF_ICON_SIZE, NOTIF_ICON_SIZE);
}

static int
bar_item_hit_test(double px, double py, const struct bar_item *items, int n, double icon)
{
    for (int i = 0; i < n; i++) {
        double hx = items[i].x + (items[i].w - icon) / 2.0 - 4;
        if (in_rect(px, py, hx, 0, icon + 8, BAR_HEIGHT))
            return i;
    }
    return -1;
}

static int
pinned_hit_test(double px, double py)
{
    return bar_item_hit_test(px, py, g_box.pl, g_box.n_pl, PINNED_ICON);
}

static int
menu_scroll_area_hit_test(double px, double py)
{
    if (!g_bar.menu_open) return 0;
    double mx = 0;
    double mh_body = g_bar.menu_height;
    if (!in_rect(px, py, mx + POWER_COL_W, 0, MENU_WIDTH, mh_body)) return 0;
    double list_top, list_bottom;
    menu_list_area(mh_body, &list_top, &list_bottom);
    return py >= list_top && py < list_bottom;
}

static int
menu_hit_test(double px, double py)
{
    if (!g_bar.menu_open) return -1;
    menu_clamp_scroll();
    double mx = 0;
    double my = 0;
    double mh_body = g_bar.menu_height;
    if (!in_rect(px, py, mx + POWER_COL_W, my, MENU_WIDTH, mh_body)) return -1;
    double ry = py - my;
    double list_top, list_bottom;
    menu_list_area(mh_body, &list_top, &list_bottom);
    if (ry < list_top || ry >= list_bottom) return -1;
    double sofs = round(g_bar.menu_anim_px);
    int pos = (int)((ry - list_top + sofs) / MENU_ROW_HEIGHT);
    if (pos >= 0 && pos < g_app.menu_n) return g_app.menu_idx[pos];
    return -1;
}

static int
toplevel_hit_test(double px, double py)
{
    for (int i = 0; i < g_box.n_taskbar_groups; i++) {
        const struct taskbar_group *g = &g_box.taskbar_groups[i];
        double hx = g->x + (g->w - TASKBAR_ICON) / 2.0 - 4;
        if (in_rect(px, py, hx, 0, TASKBAR_ICON + 8, BAR_HEIGHT))
            return i;
    }
    return -1;
}

static int
group_popup_hit_test(double px, double py)
{
    if (!g_gpopup.open) return -1;
    double cur_h = g_gpopup.animating ? g_gpopup.anim_h : (double)g_gpopup.h;
    double cw = g_gpopup.animating ? g_gpopup.anim_w : (double)g_gpopup.w;
    double ch = cur_h;
    double ox = g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x;
    double oy = g_gpopup.y + bar_y_offset() - cur_h;
    double cur_scroll = g_gpopup.animating ? g_gpopup.anim_scroll : g_gpopup.scroll;
    if (!in_rect(px, py, ox, oy, cw, ch)) return -1;
    if (g_gpopup.mode == GPOPUP_PREVIEW) {
        double view_x = ox + MENU_PADDING;
        double view_w = cw - MENU_PADDING * 2;
        double card_y = oy + MENU_PADDING;
        if (!in_rect(px, py, view_x, card_y, view_w, GPOPUP_PREVIEW_CARD_H))
            return -1;
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            double card_x = view_x + i * (GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP)
                            - cur_scroll + (pv ? pv->anim_dx : 0.0);
            if (in_rect(px, py, card_x, card_y, GPOPUP_PREVIEW_CARD_W, GPOPUP_PREVIEW_CARD_H))
                return i;
        }
        return -1;
    }
    int idx = (int)((py - oy - MENU_PADDING) / MENU_ROW_HEIGHT);
    if (idx >= 0 && idx < g_gpopup.n_windows) return idx;
    return -1;
}

static int
group_popup_inside(double px, double py)
{
    if (!g_gpopup.open) return 0;
    double cur_h = g_gpopup.animating ? g_gpopup.anim_h : (double)g_gpopup.h;
    double pw = g_gpopup.animating ? g_gpopup.anim_w : (double)g_gpopup.w;
    double ox = g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x;
    double oy = g_gpopup.y + bar_y_offset() - cur_h;
    return in_rect(px, py, ox, oy, pw, cur_h);
}

static int
gpopup_scrollbar_metrics(double *track_x, double *track_y, double *track_w,
                         double *thumb_w, double *thumb_x)
{
    if (!g_gpopup.open || g_gpopup.mode != GPOPUP_PREVIEW)
        return 0;
    double cur_h = g_gpopup.animating ? g_gpopup.anim_h : (double)g_gpopup.h;
    double pw = g_gpopup.animating ? g_gpopup.anim_w : (double)g_gpopup.w;
    double ox = g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x;
    double oy = g_gpopup.y + bar_y_offset() - cur_h;
    double ph = cur_h;
    double view_x = ox + MENU_PADDING;
    double view_w = pw - MENU_PADDING * 2;
    double cur_scroll = g_gpopup.animating ? g_gpopup.anim_scroll : g_gpopup.scroll;
    double tw = view_w;
    double tx = view_x;
    if (g_gpopup.scroll_max > 0) {
        tw = view_w * (view_w / (view_w + g_gpopup.scroll_max));
        if (tw < 20) tw = 20;
        if (tw > view_w) tw = view_w;
        tx = view_x + (view_w - tw) * (cur_scroll / g_gpopup.scroll_max);
    }
    if (track_x) *track_x = view_x;
    if (track_y) *track_y = oy + ph - MENU_PADDING - 3;
    if (track_w) *track_w = view_w;
    if (thumb_w) *thumb_w = tw;
    if (thumb_x) *thumb_x = tx;
    return 1;
}

static int
gpopup_scrollbar_hit_test(double px, double py)
{
    double track_x, track_y, track_w, thumb_w, thumb_x;
    if (!gpopup_scrollbar_metrics(&track_x, &track_y, &track_w, &thumb_w, &thumb_x))
        return 0;
    return in_rect(px, py, track_x, track_y - 5, track_w, 12);
}

static void
gpopup_scrollbar_set_from_x(double px, double grab_off)
{
    double track_x, track_y, track_w, thumb_w, thumb_x;
    (void)track_y; (void)thumb_x;
    if (!gpopup_scrollbar_metrics(&track_x, &track_y, &track_w, &thumb_w, &thumb_x))
        return;
    double travel = track_w - thumb_w;
    if (travel <= 0) return;
    double new_thumb_x = px - grab_off;
    double t = (new_thumb_x - track_x) / travel;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    g_gpopup.scroll = t * g_gpopup.scroll_max;
    g_gpopup.anim_scroll = g_gpopup.scroll;
    g_gpopup.anim_target_scroll = g_gpopup.scroll;
    g_bar.fly_ps.needs_render = 1;
}

static int
group_popup_close_hit_test(double px, double py)
{
    if (!g_gpopup.open) return -1;
    double cur_h = g_gpopup.animating ? g_gpopup.anim_h : (double)g_gpopup.h;
    double pw = g_gpopup.animating ? g_gpopup.anim_w : (double)g_gpopup.w;
    double ox = g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x;
    double oy = g_gpopup.y + bar_y_offset() - cur_h;
    double cur_scroll = g_gpopup.animating ? g_gpopup.anim_scroll : g_gpopup.scroll;
    double r = 9;
    for (int i = 0; i < g_gpopup.n_windows; i++) {
        double cx, cy;
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            double view_x = ox + MENU_PADDING;
            struct gpopup_preview *pv = g_gpopup.previews[i];
            double card_x = view_x + i * (GPOPUP_PREVIEW_CARD_W + GPOPUP_PREVIEW_GAP)
                            - cur_scroll + (pv ? pv->anim_dx : 0.0);
            cx = card_x + GPOPUP_PREVIEW_CARD_W - 14;
            cy = oy + MENU_PADDING + 12;
        } else {
            double row_y = oy + MENU_PADDING + i * MENU_ROW_HEIGHT;
            cx = ox + pw - MENU_PADDING - 8;
            cy = row_y + MENU_ROW_HEIGHT / 2.0;
        }
        if (in_rect(px, py, cx - r, cy - r, 2 * r, 2 * r))
            return i;
    }
    return -1;
}

static void
bar_layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                    uint32_t serial, uint32_t width, uint32_t height)
{
    (void)data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);

    struct bar *b = &g_bar;
    int scale = b->scale ? b->scale : 1;

    int w_changed = ((int)width != b->width);
    int h_changed = ((int)height != b->prev_height);
    if (w_changed || h_changed || !b->cairo) {
        b->width = (int)width;
        b->height = (int)height;
        b->scale = scale;
        if (!bar_reinit_shm(b, (int)width, (int)height, scale)) return;
        b->prev_height = (int)height;
    }
    b->configured = 1;
    pinned_recalc_layout();
    toplevel_recalc_layout();
    b->needs_render = 1;
    /* A toggle can race the initial layer configure; create the keyboard as
     * soon as the bar is ready. */
    if (g_osk.open && !b->osk_ps.popup)
        osk_surface_create(b);
    /* An output resize changes the bar width the popups span. Reposition them
     * against the new geometry; the heights are unchanged. */
    if (w_changed && b->fly_ps.popup)
        flyout_update_size(b);
    if (w_changed && b->menu_ps.popup)
        menu_update_size(b);
    if (w_changed && b->osk_ps.popup)
        osk_update_size(b);
}

static void
bar_layer_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    (void)data; (void)surface;
    g_app.running = 0;
}

static const struct zwlr_layer_surface_v1_listener bar_layer_listener = {
    .configure = bar_layer_configure,
    .closed = bar_layer_closed,
};


static int
on_bar_surface(void)
{
    return g_pointer.enter_surface == g_bar.surface;
}
/* The flyout strip is a separate surface from the bar, so pointer coordinates
 * are relative to the strip: the open flyout sits at y=0 and needs no offset
 * against the bar the way it did when they shared one buffer. */
static int
on_flyout_surface(void)
{
    /* fly_surface is NULL whenever no flyout is open, so without the NULL test
     * this would also be true for the pointer sitting over the desktop. */
    return g_bar.fly_ps.surface && g_pointer.enter_surface == g_bar.fly_ps.surface;
}

static int
on_menu_surface(void)
{
    /* menu_surface is NULL while the launcher is closed, and enter_surface is
     * NULL whenever the pointer is over no surface at all, so the NULL test is
     * what stops a plain desktop click from reading as a launcher click. */
    return g_bar.menu_ps.surface && g_pointer.enter_surface == g_bar.menu_ps.surface;
}

static int
on_osk_surface(void)
{
    /* The keyboard owns its own popup surface now, separate from the flyout
     * strip, so its pointer hits have to be routed by surface. */
    return g_bar.osk_ps.surface && g_pointer.enter_surface == g_bar.osk_ps.surface;
}

/* Fullscreen autohide (see struct bar). jtlabwc disables the TOP layer
 * under a fullscreen window, so the bar promotes itself to OVERLAY -- which
 * the compositor never hides -- while the pointer is at the bottom edge,
 * and drops back to TOP (invisible again) once the pointer leaves. The
 * 2px OVERLAY strip is what receives that first hover, since a hidden TOP
 * surface is neither rendered nor hit-testable. */
/* Popups above the bar, or a drag in progress on it: the revealed bar
 * must stay put until these clear. */
static int
fs_must_stay_visible(void)
{
    return g_bar.menu_open || g_menu_trans.closing || g_bar.fly_ps.popup ||
           g_bar.osk_ps.popup || g_ctx.open || g_pointer.bar_drag_idx >= 0 ||
           g_pointer.mid_drag_idx >= 0;
}

static int
fs_pointer_on_own_surfaces(void)
{
    if (on_bar_surface() || on_flyout_surface() || on_menu_surface() ||
        on_osk_surface())
        return 1;
    return g_bar.fs_strip_surface &&
           g_pointer.enter_surface == g_bar.fs_strip_surface;
}

static void
fs_hide_cancel(void)
{
    if (!g_bar.fs_hide_timer)
        return;
    GSource *s = g_sni.glib_ctx ?
        g_main_context_find_source_by_id(g_sni.glib_ctx, g_bar.fs_hide_timer) : NULL;
    if (s)
        g_source_destroy(s);
    g_bar.fs_hide_timer = 0;
}

/* set_layer needs layer-shell v2 (we bind at most v3, see the registry
 * handler); on a v1-only compositor there is no escape from TOP. */
static void
fs_set_bar_layer(int overlay)
{
    if (!g_bar.layer_surface || !g_bar.surface)
        return;
    if (g_wl.layer_shell_version < 2)
        return;
    /* The hub overlay always stays behind the bar. */
    if (hub_was_running)
        overlay = 1;
    zwlr_layer_surface_v1_set_layer(g_bar.layer_surface,
        overlay ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY
                : ZWLR_LAYER_SHELL_V1_LAYER_TOP);
    /* Deliberately do not touch the exclusive zone (BAR_HEIGHT, set once
     * in bar_init): the compositor reserves it on every layer, so the
     * usable area -- and with it maximized windows -- stays put across the
     * promotion. Zeroing it here made maximized windows grow to the bottom
     * edge while revealed, then shrink again on demote. Fullscreen windows
     * ignore the usable area anyway, so the revealed bar simply overlays
     * their bottom strip. */
    wl_surface_commit(g_bar.surface);
}

static void
fs_reveal_bar(void)
{
    fs_hide_cancel();
    if (g_bar.fs_revealed || !g_bar.layer_surface)
        return;
    if (g_wl.layer_shell_version < 2)
        return;
    g_bar.fs_revealed = 1;
    fs_set_bar_layer(1);
}

static void
fs_demote_bar(void)
{
    fs_hide_cancel();
    if (!g_bar.fs_revealed)
        return;
    g_bar.fs_revealed = 0;
    fs_set_bar_layer(0);
}

static gboolean fs_hide_fire(gpointer data);

static void
fs_arm_hide_timer(void)
{
    if (g_bar.fs_hide_timer || !g_sni.glib_ctx)
        return;
    GSource *src = g_timeout_source_new(FS_HIDE_DELAY_MS);
    g_source_set_callback(src, fs_hide_fire, NULL, NULL);
    g_bar.fs_hide_timer = g_source_attach(src, g_sni.glib_ctx);
    g_source_unref(src);
}

static gboolean
fs_hide_fire(gpointer data)
{
    (void)data;
    g_bar.fs_hide_timer = 0;
    if (!g_bar.fs_revealed)
        return G_SOURCE_REMOVE;
    if (fs_must_stay_visible()) {
        /* A popup above the bar (or a drag) is in use; poll again shortly.
         * When it closes, the leave it generates re-arms the normal path. */
        fs_arm_hide_timer();
        return G_SOURCE_REMOVE;
    }
    if (fs_pointer_on_own_surfaces())
        return G_SOURCE_REMOVE;    /* pointer leave re-arms on its way out */
    fs_demote_bar();
    return G_SOURCE_REMOVE;
}

static void
fs_hide_schedule(void)
{
    if (g_bar.fs_revealed)
        fs_arm_hide_timer();
}

static void
fs_strip_destroy(void)
{
    if (g_bar.fs_strip_layer) {
        zwlr_layer_surface_v1_destroy(g_bar.fs_strip_layer);
        g_bar.fs_strip_layer = NULL;
    }
    if (g_bar.fs_strip_surface) {
        wl_surface_destroy(g_bar.fs_strip_surface);
        g_bar.fs_strip_surface = NULL;
    }
    shm_pool_cleanup(&g_bar.fs_strip_pool);
    g_bar.fs_strip_configured = 0;
    g_bar.fs_strip_width = g_bar.fs_strip_height = g_bar.fs_strip_scale = 0;
}

static void
fs_strip_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                   uint32_t serial, uint32_t width, uint32_t height)
{
    (void)data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    if (!g_bar.fs_strip_surface || width == 0 || height == 0)
        return;

    int scale = g_bar.scale ? g_bar.scale : 1;
    if (g_bar.fs_strip_configured &&
        (int)width == g_bar.fs_strip_width &&
        (int)height == g_bar.fs_strip_height &&
        scale == g_bar.fs_strip_scale)
        return;

    int phys_w = (int)width * scale;
    int phys_h = (int)height * scale;
    int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, phys_w);
    if (shm_pool_init(&g_bar.fs_strip_pool,
                      (size_t)stride * (size_t)phys_h) < 0) {
        /* shm_pool_init already destroyed the previous buffer: forget
         * the old geometry so the next configure retries instead of
         * early-returning on dims that no longer have a buffer. */
        g_bar.fs_strip_configured = 0;
        g_bar.fs_strip_width = g_bar.fs_strip_height = g_bar.fs_strip_scale = 0;
        return;
    }
    memset(g_bar.fs_strip_pool.data, 0, (size_t)stride * (size_t)phys_h);
    /* Keep the buffer in the pool so shm_pool_cleanup() destroys it;
     * a local here leaked one wl_buffer per strip reconfigure. */
    g_bar.fs_strip_pool.buffer = shm_pool_create_buffer(&g_bar.fs_strip_pool,
        phys_w, phys_h, stride, WL_SHM_FORMAT_ARGB8888);
    struct wl_buffer *buffer = g_bar.fs_strip_pool.buffer;
    if (!buffer) {
        g_bar.fs_strip_configured = 0;
        g_bar.fs_strip_width = g_bar.fs_strip_height = g_bar.fs_strip_scale = 0;
        return;
    }

    g_bar.fs_strip_width = (int)width;
    g_bar.fs_strip_height = (int)height;
    g_bar.fs_strip_scale = scale;
    g_bar.fs_strip_configured = 1;

    wl_surface_set_buffer_scale(g_bar.fs_strip_surface, scale);
    /* Fully transparent, but keep the whole strip hit-testable: the input
     * region is what matters, not the pixels. */
    struct wl_region *region = wl_compositor_create_region(g_wl.compositor);
    if (region) {
        wl_region_add(region, 0, 0, (int32_t)width, (int32_t)height);
        wl_surface_set_input_region(g_bar.fs_strip_surface, region);
        wl_region_destroy(region);
    }
    wl_surface_attach(g_bar.fs_strip_surface, buffer, 0, 0);
    wl_surface_damage_buffer(g_bar.fs_strip_surface, 0, 0, phys_w, phys_h);
    wl_surface_commit(g_bar.fs_strip_surface);
}

static void
fs_strip_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    (void)data;
    (void)surface;
    fs_strip_destroy();
}

static const struct zwlr_layer_surface_v1_listener fs_strip_listener = {
    .configure = fs_strip_configure,
    .closed = fs_strip_closed,
};

static void
fs_strip_create(void)
{
    if (g_bar.fs_strip_surface || !g_wl.compositor || !g_wl.shm ||
        !g_wl.layer_shell)
        return;

    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf)
        return;
    /* Same NULL output as the bar itself, so the strip tracks it. */
    struct zwlr_layer_surface_v1 *ls =
        zwlr_layer_shell_v1_get_layer_surface(g_wl.layer_shell, surf, NULL,
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "jtlab-fs-strip");
    if (!ls) {
        wl_surface_destroy(surf);
        return;
    }

    g_bar.fs_strip_surface = surf;
    g_bar.fs_strip_layer = ls;
    zwlr_layer_surface_v1_add_listener(ls, &fs_strip_listener, NULL);
    zwlr_layer_surface_v1_set_anchor(ls,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    zwlr_layer_surface_v1_set_size(ls, 0, FS_STRIP_HEIGHT);
    /* -1: sit on the very edge, ignoring exclusive zones (the hidden
     * bar's included), without reserving any space itself. */
    zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(surf);
}

/* Recompute whether any toplevel is fullscreen and map/unmap the strip
 * to match. Called from the toplevel state/closed handlers. */
static void
fs_fullscreen_recompute(void)
{
    int any = 0;
    for (int i = 0; i < g_n_toplevels; i++) {
        if (g_toplevels[i].fullscreen) {
            any = 1;
            break;
        }
    }
    if (any == g_bar.fs_any)
        return;
    g_bar.fs_any = any;
    if (any) {
        fs_strip_create();
    } else {
        fs_strip_destroy();
        fs_demote_bar();
    }
}

static void
fs_teardown(void)
{
    fs_hide_cancel();
    fs_strip_destroy();
    g_bar.fs_any = 0;
    g_bar.fs_revealed = 0;
}

struct bar_hover_ent {
    int *field;
    int def;
    int (*hit)(double x, double y);
};

/* bar_hover_refresh() spans two surfaces; report which one changed so callers
 * can repaint only that surface instead of the whole bar + flyout. */
enum { HOVER_BAR = 1, HOVER_FLY = 2 };

static int
cpop_hover_refresh(int on_bar)
{
    int old = g_cpop.hover;
    if (g_cpop.open)
        g_cpop.hover = on_bar ? cpop_hit_test(g_pointer.x, g_pointer.y) : -1;
    else
        g_cpop.hover = 0;
    return old != g_cpop.hover;
}

static int
gpopup_hover_refresh(int on_bar)
{
    int old_idx = g_gpopup.hover_idx;
    int old_close = g_gpopup.hover_close;
    if (g_gpopup.open) {
        g_gpopup.hover_idx = on_bar ? group_popup_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_gpopup.hover_close = on_bar ? group_popup_close_hit_test(g_pointer.x, g_pointer.y) : -1;
        if (g_gpopup.focus_on_leave_idx >= 0 && old_idx >= 0 &&
            g_gpopup.hover_idx < 0 && g_gpopup.hover_close < 0) {
            /* All-windows preview: keep popup open on mouse leave;
             * activation happens via jtlabctl activate on key release. */
            g_gpopup.hover_idx = old_idx;
        }
    } else {
        gpopup_clear_hover();
    }
    return old_idx != g_gpopup.hover_idx || old_close != g_gpopup.hover_close;
}

/* A hover-opened group preview has no xdg_popup grab, so nothing dismisses it
 * for us: close it once the pointer has left both the bar and the strip. The
 * short grace period lets the pointer cross from the bar icon onto the popup
 * (leave arrives before enter) without tearing it down mid-way. */
static gboolean
gpopup_hover_close_fire(gpointer data)
{
    (void)data;
    g_gpopup.hover_close_timer = 0;
    if (!g_gpopup.open || !g_gpopup.hover_opened)
        return G_SOURCE_REMOVE;
    if (on_bar_surface() || on_flyout_surface())
        return G_SOURCE_REMOVE;
    gpopup_close();
    render_request();
    return G_SOURCE_REMOVE;
}

static void
gpopup_hover_close_schedule(void)
{
    if (!g_gpopup.open || !g_gpopup.hover_opened || g_gpopup.hover_close_timer)
        return;
    if (!g_sni.glib_ctx) return;
    GSource *src = g_timeout_source_new(120);
    g_source_set_callback(src, gpopup_hover_close_fire, NULL, NULL);
    g_gpopup.hover_close_timer = g_source_attach(src, g_sni.glib_ctx);
    g_source_unref(src);
}

static void
gpopup_hover_close_cancel(void)
{
    if (!g_gpopup.hover_close_timer) return;
    GSource *s = g_sni.glib_ctx ?
        g_main_context_find_source_by_id(g_sni.glib_ctx,
                                         g_gpopup.hover_close_timer) : NULL;
    if (s) g_source_destroy(s);
    g_gpopup.hover_close_timer = 0;
}

static int
volpop_hover_refresh(int on_bar)
{
    int old_mute = g_volpop.hover_mute;
    int old_tab = g_volpop.hover_tab;
    int old_dev = g_volpop.hover_dev;
    if (g_volpop.open) {
        g_volpop.hover_mute = on_bar ? volpop_mute_hit_test(g_pointer.x, g_pointer.y) : 0;
        g_volpop.hover_tab = on_bar ? volpop_tab_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_volpop.hover_dev = on_bar ? volpop_dev_hit_test(g_pointer.x, g_pointer.y) : -1;
        if (g_volpop.dragging)
            volpop_set_from_x(g_pointer.x);
    } else {
        volpop_clear_hover();
    }
    return old_mute != g_volpop.hover_mute || old_tab != g_volpop.hover_tab ||
           old_dev != g_volpop.hover_dev;
}

static int
tm_hover_refresh(int on_bar)
{
    int old = g_tm.hover_row;
    g_tm.hover_row = g_tm.open
        ? (on_bar ? tray_menu_hit_test(g_pointer.x, g_pointer.y) : -1)
        : -1;
    return old != g_tm.hover_row;
}

static int
osk_hover_refresh(int on_osk)
{
    int old = g_osk.hover_key;
    g_osk.hover_key = (g_osk.open && on_osk)
        ? osk_hit_test(g_pointer.x, g_pointer.y) : -1;
    return old != g_osk.hover_key;
}

static int
ctx_hover_refresh(int on_menu)
{
    int old = g_pointer.hover_ctx_idx;
    g_pointer.hover_ctx_idx = g_ctx.open
        ? (on_menu ? ctx_hit_test(g_pointer.x, g_pointer.y) : -1)
        : -1;
    return old != g_pointer.hover_ctx_idx;
}

static void
hover_delay_clear(struct hover_delay *d)
{
    if (d->timer) {
        GSource *s = g_sni.glib_ctx ?
            g_main_context_find_source_by_id(g_sni.glib_ctx, d->timer) : NULL;
        if (s) g_source_destroy(s);
        d->timer = 0;
    }
    if (d->anim_src) {
        anim_src_destroy(d->anim_src);
        d->anim_src = NULL;
    }
    d->target = hover_none;
    d->shown = 0;
    d->show_us = 0;
}

static void
hover_delay_render(struct hover_delay *d)
{
    if (d->needs_render)
        *d->needs_render = 1;
    else
        render_request();
}

static gboolean
hover_delay_anim_tick(void *data)
{
    struct hover_delay *d = data;
    if (!d->shown) { d->anim_src = NULL; return G_SOURCE_REMOVE; }
    double t = (double)(g_get_monotonic_time() - d->show_us) / 150000.0;
    if (t >= 1.0) { d->anim_src = NULL; hover_delay_render(d); return G_SOURCE_REMOVE; }
    hover_delay_render(d);
    return G_SOURCE_CONTINUE;
}

static gboolean
hover_delay_fire(void *data)
{
    struct hover_delay *d = data;
    d->timer = 0;
    if (d->fire && d->fire(d->target)) {
        /* The callback replaced the tooltip with a popup (or the popup was
         * already showing); nothing left to reveal. */
        d->target = hover_none;
        return G_SOURCE_REMOVE;
    }
    d->shown = 1;
    d->show_us = g_get_monotonic_time();
    if (d->anim_src) {
        anim_src_destroy(d->anim_src);
        d->anim_src = NULL;
    }
    d->anim_src = anim_src_new(hover_delay_anim_tick, d);
    popup_size_changed();
    hover_delay_render(d);
    return G_SOURCE_REMOVE;
}

static void
hover_delay_set(struct hover_delay *d, struct hover_target target, unsigned delay_ms)
{
    if (hover_target_eq(d->target, target))
        return;
    if (d->timer) {
        GSource *s = g_sni.glib_ctx ?
            g_main_context_find_source_by_id(g_sni.glib_ctx, d->timer) : NULL;
        if (s) g_source_destroy(s);
        d->timer = 0;
    }
    if (d->anim_src) {
        anim_src_destroy(d->anim_src);
        d->anim_src = NULL;
    }
    d->target = target;
    d->shown = 0;
    d->show_us = 0;
    popup_size_changed();
    /* Hide the previous tooltip immediately on any target change (including
     * moving to the next app), then schedule the new one if needed. */
    hover_delay_render(d);
    if (target.kind == HOVER_NONE)
        return;
    if (!g_sni.glib_ctx) return;
    GSource *src = g_timeout_source_new(delay_ms);
    g_source_set_callback(src, hover_delay_fire, d, NULL);
    d->timer = g_source_attach(src, g_sni.glib_ctx);
    g_source_unref(src);
}

static int
menu_hover_refresh(int on_menu)
{
    int old_idx = g_pointer.hover_menu_idx;
    int old_mid = g_pointer.hover_mid_pinned_idx;
    int old_phover = g_pmenu.hover;
    if (g_bar.menu_open && !g_ctx.open) {
        g_pointer.hover_menu_idx = on_menu ? menu_hit_test(g_pointer.x, g_pointer.y) : -1;
        if (g_pointer.mid_drag_idx >= 0)
            g_pointer.hover_mid_pinned_idx = g_pointer.mid_drag_idx;
        else
            g_pointer.hover_mid_pinned_idx = on_menu ? midpinned_hit_test(g_pointer.x, g_pointer.y) : -1;
        g_pmenu.hover = on_menu ? menu_power_hit_test(g_pointer.x, g_pointer.y) : -1;
        hover_delay_set(&g_pmenu.tip, hover_make(HOVER_POWER, g_pmenu.hover),
                        HOVER_TIP_DELAY_MS);
        int pos = menu_pos_of_app(g_pointer.hover_menu_idx);
        if (pos >= 0) g_app.menu_sel = pos;
    } else {
        menu_hover_reset();
    }
    return old_idx != g_pointer.hover_menu_idx ||
           old_mid != g_pointer.hover_mid_pinned_idx ||
           old_phover != g_pmenu.hover;
}

/* Hover state is split by surface: the bar's own items are only reachable while
 * the pointer is on the bar, and a flyout's only while it is on the strip. */
static int
bar_hover_refresh(int on_bar, int on_fly)
{
    static const struct bar_hover_ent bar_tbl[] = {
        { &g_pointer.hover_pinned_idx, -1, pinned_hit_test },
        { &g_pointer.hover_taskbar_idx, -1, toplevel_hit_test },
        { &g_pointer.hover_pill, 0, pill_hit_test },
        { &g_pointer.hover_bell, 0, bell_hit_test },
        { &g_pointer.hover_clock, 0, clock_hit_test },
        { &g_pointer.hover_net, 0, net_hit_test },
        { &g_pointer.hover_audio, 0, audio_hit_test },
        { &g_pointer.hover_tray, -1, tray_hit_test },
        { &g_pointer.hover_ws, 0, workspace_icon_hit_test },
        { &g_pointer.hover_tiling, 0, tiling_icon_hit_test },
        { &g_pointer.hover_osk, 0, osk_icon_hit_test },
        { &g_pointer.hover_show_desktop, 0, show_desktop_hit_test },
    };
    static const struct bar_hover_ent fly_tbl[] = {
        { &g_wspop.hover_row, -1, wspop_hit_test },
        { &g_calpop.hover_prev, 0, calprev_hit_test },
        { &g_calpop.hover_next, 0, calnext_hit_test },
    };
    int changed = 0;
    for (size_t i = 0; i < sizeof(fly_tbl) / sizeof(fly_tbl[0]); i++) {
        int v = on_fly ? fly_tbl[i].hit(g_pointer.x, g_pointer.y) : fly_tbl[i].def;
        if (*fly_tbl[i].field != v) {
            *fly_tbl[i].field = v;
            changed |= HOVER_FLY;
        }
    }
    for (size_t i = 0; i < sizeof(bar_tbl) / sizeof(bar_tbl[0]); i++) {
        int v = on_bar ? bar_tbl[i].hit(g_pointer.x, g_pointer.y) : bar_tbl[i].def;
        if (bar_tbl[i].field == &g_pointer.hover_pinned_idx && g_pointer.bar_drag_idx >= 0)
            v = g_pointer.bar_drag_idx;
        if (*bar_tbl[i].field != v) {
            *bar_tbl[i].field = v;
            changed |= HOVER_BAR;
        }
    }
    {
        /* Hover intent: warm the panels that are about to open, without
         * rendering them. The all-apps menu gets its icons/labels ready
         * on launcher hover; the all-windows preview gets every window
         * thumbnail captured on tiling-icon hover. */
        static int was_pill_hover, was_tiling_hover;
        if (g_pointer.hover_pill && !was_pill_hover && !g_bar.menu_open) {
            apps_load_icons();
            menu_name_layouts_warm_all();
        }
        if (g_pointer.hover_tiling && !was_tiling_hover)
            gpopup_preview_preload_all(1);
        was_pill_hover = g_pointer.hover_pill;
        was_tiling_hover = g_pointer.hover_tiling;
    }
    {
        struct hover_target hover_target = hover_none;
        if (g_pointer.hover_pinned_idx >= 0)
            hover_target = hover_make(HOVER_PINNED, g_pointer.hover_pinned_idx);
        else if (g_pointer.hover_taskbar_idx >= 0)
            hover_target = hover_make(HOVER_GROUP, g_pointer.hover_taskbar_idx);

        /* A hover-opened group preview follows the pointer: cancel its
         * pending dismissal while the pointer is on our surfaces, drop it as
         * soon as the hover moves to another item, and let it close once the
         * pointer is gone from both the bar and the popup. */
        if (g_gpopup.open && g_gpopup.hover_opened) {
            if (on_bar || on_fly) {
                gpopup_hover_close_cancel();
                if (on_bar && hover_target.kind != HOVER_NONE &&
                    !hover_target_eq(hover_target, g_gpopup.hover_src))
                    gpopup_close();
            } else {
                gpopup_hover_close_schedule();
            }
        }

        struct hover_target tip_target = hover_target;
        if (tip_target.kind != HOVER_NONE && g_gpopup.open &&
            g_gpopup.mode == GPOPUP_PREVIEW && g_gpopup.focus_on_leave_idx < 0) {
            int same = 0;
            if (g_gpopup.hover_opened &&
                hover_target_eq(g_gpopup.hover_src, tip_target)) {
                same = 1;
            } else if (tip_target.kind == HOVER_PINNED) {
                int pi = tip_target.index;
                if (pi < g_app.n_pinned && g_app.pinned[pi] < g_app.n_apps) {
                    int wins[MAX_WINDOWS_PER_GROUP];
                    int count = windows_of_app(&g_app.apps[g_app.pinned[pi]], wins,
                                               MAX_WINDOWS_PER_GROUP);
                    same = (count == g_gpopup.n_windows &&
                            memcmp(wins, g_gpopup.windows, (size_t)count * sizeof(int)) == 0);
                }
            } else if (tip_target.kind == HOVER_GROUP) {
                int gi = tip_target.index;
                if (gi >= 0 && gi < g_box.n_taskbar_groups) {
                    struct taskbar_group *g = &g_box.taskbar_groups[gi];
                    same = (g->n_windows == g_gpopup.n_windows &&
                            memcmp(g->windows, g_gpopup.windows,
                                   (size_t)g->n_windows * sizeof(int)) == 0);
                }
            }
            if (same) tip_target = hover_none;
        }
        /* Hovering a grouped/pinned app: capture its previews now, so the
         * hover-opened panel (or the click that opens it) draws thumbnails
         * on the first animated frame. */
        if (tip_target.kind != HOVER_NONE &&
            !hover_target_eq(tip_target, g_bar_app_tip.target)) {
            if (tip_target.kind == HOVER_PINNED) {
                int pi = tip_target.index;
                if (pi >= 0 && pi < g_app.n_pinned &&
                    g_app.pinned[pi] >= 0 && g_app.pinned[pi] < g_app.n_apps) {
                    int wins[MAX_WINDOWS_PER_GROUP];
                    int count = windows_of_app(&g_app.apps[g_app.pinned[pi]],
                                               wins, MAX_WINDOWS_PER_GROUP);
                    if (count > 0)
                        gpopup_preview_preload_wlr(wins, count, 1);
                }
            } else if (tip_target.kind == HOVER_GROUP) {
                int gi = tip_target.index;
                if (gi >= 0 && gi < g_box.n_taskbar_groups) {
                    struct taskbar_group *g = &g_box.taskbar_groups[gi];
                    if (g->n_windows > 0)
                        gpopup_preview_preload_wlr(g->windows, g->n_windows, 1);
                }
            }
        }
        hover_delay_set(&g_bar_app_tip, tip_target, HOVER_TIP_DELAY_MS);
    }
    return changed;
}

static void
pointer_refresh_hover(void)
{
    int on_bar = on_bar_surface();
    int on_fly = on_flyout_surface();
    int on_menu = on_menu_surface();
    int on_osk = on_osk_surface();
    int bar_changed = 0, fly_changed = 0, menu_changed = 0, osk_changed = 0;

    fly_changed |= cpop_hover_refresh(on_fly);
    fly_changed |= gpopup_hover_refresh(on_fly);
    fly_changed |= volpop_hover_refresh(on_fly);
    fly_changed |= tm_hover_refresh(on_fly);
    fly_changed |= notifpop_hover_refresh(on_fly);
    {
        int old = g_wlp.hover_idx;
        g_wlp.hover_idx = (g_wlp.open && !g_wlp.closing && on_fly)
            ? wlp_hit_test(g_pointer.x, g_pointer.y) : -1;
        if (old != g_wlp.hover_idx) fly_changed = 1;
        int oldp = g_wlp.hover_power;
        g_wlp.hover_power = (g_wlp.open && !g_wlp.closing && on_fly)
            ? wlp_toggle_hit_test(g_pointer.x, g_pointer.y) : 0;
        if (oldp != g_wlp.hover_power) fly_changed = 1;
    }
    menu_changed |= ctx_hover_refresh(on_menu);
    menu_changed |= menu_hover_refresh(on_menu);
    osk_changed |= osk_hover_refresh(on_osk);
    {
        int barfly = bar_hover_refresh(on_bar, on_fly);
        bar_changed |= (barfly & HOVER_BAR) != 0;
        fly_changed |= (barfly & HOVER_FLY) != 0;
    }
    if (g_nl.dragging)
        blue_set_from_x(g_pointer.x);
    if (g_gpopup.scroll_drag)
        gpopup_scrollbar_set_from_x(g_pointer.x, g_gpopup.scroll_drag_off);

#ifdef JTLAB_DEBUG
    if (trace_on()) {
        static unsigned long last_log;
        unsigned long t = (unsigned long)now_ms();
        int over = g_pointer.hover_pinned_idx >= 0 || g_pointer.hover_taskbar_idx >= 0;
        if (over || t - last_log > 500) {
            last_log = t;
            fprintf(stderr,
                    "[trace] ptr x=%.0f y=%.0f on_bar=%d on_fly=%d n_pl=%d "
                    "n_grp=%d hp=%d ht=%d | G0=%.0f G1=%.0f\n",
                    g_pointer.x, g_pointer.y, on_bar, on_fly,
                    g_box.n_pl, g_box.n_taskbar_groups,
                    g_pointer.hover_pinned_idx, g_pointer.hover_taskbar_idx,
                    g_box.n_taskbar_groups > 0 ? g_box.taskbar_groups[0].x : -1.0,
                    g_box.n_taskbar_groups > 1 ? g_box.taskbar_groups[1].x : -1.0);
        }
    }
#endif

    if (bar_changed)
        g_bar.needs_render = 1;
    if (fly_changed)
        g_bar.fly_ps.needs_render = 1;
    if (menu_changed && g_bar.menu_open)
        g_bar.menu_ps.needs_render = 1;
    if (osk_changed && g_bar.osk_ps.popup)
        g_bar.osk_ps.needs_render = 1;
    if (bar_changed || fly_changed || menu_changed || osk_changed)
        content_epoch_bump();
}

static void
pointer_handle_enter(void *data, struct wl_pointer *pointer,
                     uint32_t serial, struct wl_surface *surface,
                     wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data; (void)pointer;
    g_box.last_motion_at_ms = now_ms();
    g_pointer.x = wl_fixed_to_double(sx);
    g_pointer.y = wl_fixed_to_double(sy);
    g_pointer.enter_surface = surface;
    /* Bottom-edge strip hovered over fullscreen: show the bar above it.
     * Coming back onto the bar itself cancels a pending hide. */
    if (g_bar.fs_strip_surface && surface == g_bar.fs_strip_surface)
        fs_reveal_bar();
    else if (surface == g_bar.surface)
        fs_hide_cancel();
    pointer_refresh_hover();
}

/* Clear every hover state. Shared by the normal pointer leave path and by
 * drag-and-drop, which takes over pointer focus and therefore never receives
 * wl_pointer.leave for the bar surfaces. */
static void
hover_clear_all(void)
{
    cpop_clear_hover();
    gpopup_clear_hover();
    volpop_clear_hover();
    tm_hover_refresh(0);
    notifpop_hover_refresh(0);
    ctx_hover_refresh(0);
    menu_hover_refresh(0);
    osk_hover_refresh(0);
    bar_hover_refresh(0, 0);
}

static void
pointer_handle_leave(void *data, struct wl_pointer *pointer,
                     uint32_t serial, struct wl_surface *surface)
{
    (void)data; (void)pointer; (void)serial;
    if (surface != g_pointer.enter_surface) return;
    g_pointer.enter_surface = NULL;
    mid_drag_reset();
    bar_drag_reset();
    hover_clear_all();
    render_request();
    /* Off the bar (or strip/flyout) over fullscreen: start the hide grace
     * period. The timer rechecks popups/pointer at fire time, so entering
     * a flyout on the way out only delays it. */
    fs_hide_schedule();
}

static void
pointer_handle_motion(void *data, struct wl_pointer *pointer,
                      uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data; (void)pointer;
    g_box.last_motion_at_ms = time;
    g_pointer.x = wl_fixed_to_double(sx);
    g_pointer.y = wl_fixed_to_double(sy);
    if (shot_handle_motion()) return;

    /* Drag-reorder for menu pinned panel icons. */
    if (g_pointer.mid_drag_idx >= 0 && g_bar.menu_open && !g_ctx.open &&
        on_menu_surface()) {
        double dx = g_pointer.x - g_pointer.mid_drag_start_x;
        double dy = g_pointer.y - g_pointer.mid_drag_start_y;
        if (!g_pointer.mid_drag_moved && (fabs(dx) > 4.0 || fabs(dy) > 4.0))
            g_pointer.mid_drag_moved = 1;
        if (g_pointer.mid_drag_moved) {
            int to = midpinned_drop_index(g_pointer.x, g_pointer.y);
            if (to >= 0 && to != g_pointer.mid_drag_idx) {
                mid_pinned_move(g_pointer.mid_drag_idx, to);
                g_pointer.mid_drag_idx = to;
                g_pointer.hover_mid_pinned_idx = to;
                render_request();
            }
        }
    }

    /* Drag-reorder for bar pinned apps. */
    if (g_pointer.bar_drag_idx >= 0 && on_bar_surface()) {
        double dx = g_pointer.x - g_pointer.bar_drag_start_x;
        double dy = g_pointer.y - g_pointer.bar_drag_start_y;
        if (!g_pointer.bar_drag_moved && (fabs(dx) > 4.0 || fabs(dy) > 4.0))
            g_pointer.bar_drag_moved = 1;
        if (g_pointer.bar_drag_moved) {
            int to = pinned_drop_index(g_pointer.x);
            if (to >= 0 && to != g_pointer.bar_drag_idx && to < g_box.n_pl) {
                pinned_move(g_pointer.bar_drag_idx, to);
                g_pointer.bar_drag_idx = to;
                g_pointer.hover_pinned_idx = to;
                render_request();
            }
        }
    }

    pointer_refresh_hover();
}

static void
pointer_button_release(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT) {
        osk_key_release();
        g_volpop.dragging = 0;
        g_gpopup.scroll_drag = 0;
        if (g_nl.dragging) {
            /* The filter already tracked every motion event, so the
             * release only has to persist the final value. */
            g_nl.dragging = 0;
            blue_save();
            render_request();
        }
        if (g_pointer.mid_drag_idx >= 0) {
            int was_moved = g_pointer.mid_drag_moved;
            int idx = g_pointer.mid_drag_idx;
            mid_drag_reset();
            if (was_moved) {
                render_request();
            } else if (popup_coords_safe(time) && g_bar.menu_open && !g_ctx.open &&
                       on_menu_surface()) {
                int midi = midpinned_hit_test(g_pointer.x, g_pointer.y);
                if (midi == idx && midi >= 0 && midi < g_app.n_mid_pinned) {
                    int app_idx = g_app.mid_pinned[midi];
                    if (app_idx >= 0 && app_idx < g_app.n_apps) {
                        run_cmd(g_app.apps[app_idx].exec, g_app.apps[app_idx].terminal);
                        menu_close(&g_bar);
                    }
                } else {
                    render_request();
                }
            } else {
                render_request();
            }
            return;
        }
        if (g_pointer.bar_drag_idx >= 0) {
            int was_moved = g_pointer.bar_drag_moved;
            int idx = g_pointer.bar_drag_idx;
            bar_drag_reset();
            if (was_moved) {
                render_request();
                return;
            }
            if (on_bar_surface()) {
                int pidx = pinned_hit_test(g_pointer.x, g_pointer.y);
                if (pidx == idx && pidx >= 0 && pidx < g_app.n_pinned) {
                    int app_idx = g_app.pinned[pidx];
                    const struct app_entry *a = &g_app.apps[app_idx];
                    int wins[MAX_WINDOWS_PER_GROUP];
                    int count = windows_of_app(a, wins, MAX_WINDOWS_PER_GROUP);
                    int preview_was_open =
                        g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW;
                    dismiss_for_app_focus();
                    if (count > 1) {
                        if (!preview_was_open)
                            gpopup_open_pinned(pidx, g_box.pl[pidx].x, hover_none);
                    } else if (count == 1) {
                        zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[wins[0]].handle, g_wl.seat);
                    } else {
                        run_cmd(g_app.apps[app_idx].exec, g_app.apps[app_idx].terminal);
                    }
                    return;
                }
            }
            render_request();
            return;
        }
    }
}

static int
pointer_press_osk(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT && popup_coords_safe(time) && g_osk.open &&
        on_osk_surface()) {
        int key = osk_hit_test(g_pointer.x, g_pointer.y);
        if (key >= 0)
            osk_press(key);
        return 1;
    }
    return 0;
}

static int
pointer_press_volpop(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_volpop.open && on_flyout_surface()) {
        if (button == BTN_LEFT && volpop_hit_test(g_pointer.x, g_pointer.y)) {
            int tab = volpop_tab_hit_test(g_pointer.x, g_pointer.y);
            if (tab >= 0) {
                if (tab != g_volpop.tab) {
                    g_volpop.tab = tab;
                    g_volpop.dragging = 0;
                    if (g_box.audio_present)
                        audio_snapshot(&g_box.vol_snap);
                    volpop_recalc_layout();
                    flyout_update_size(&g_bar);
                }
                return 1;
            }
            int row = volpop_dev_hit_test(g_pointer.x, g_pointer.y);
            if (row >= 0) {
                int dev = volpop_row_to_dev(row);
                if (dev >= 0) {
                    pw_set_default(g_box.vol_snap.items[dev].id);
                    if (g_box.audio_present)
                        audio_snapshot(&g_box.vol_snap);
                }
                render_request();
                return 1;
            }
            if (volpop_mute_hit_test(g_pointer.x, g_pointer.y)) {
                struct audio_dev *d = NULL;
                int new_mute = 1;
                if (g_pw.thread_loop) {
                    pw_thread_loop_lock(g_pw.thread_loop);
                    d = volpop_active_dev();
                    new_mute = d ? !d->muted : 1;
                    pw_thread_loop_unlock(g_pw.thread_loop);
                }
                pw_set_mute(new_mute);
                if (g_box.audio_present)
                    audio_snapshot(&g_box.vol_snap);
                render_request();
                return 1;
            } else if (volpop_slider_hit_test(g_pointer.x, g_pointer.y)) {
                g_volpop.dragging = 1;
                volpop_set_from_x(g_pointer.x);
                return 1;
            }
            return 1;
        }
        /* Missed the panel: the strip is full width, so this is a click in the
         * empty space beside it. Dismiss. */
        volpop_close();
    }
    return 0;
}

static int
pointer_press_wspop(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_wspop.open && on_flyout_surface()) {
        int row = wspop_hit_test(g_pointer.x, g_pointer.y);
        if (row >= 0) {
            workspace_switch_to(row);
            render_request();
            return 1;
        }
        if (g_pointer.x >= g_wspop.x && g_pointer.x < g_wspop.x + g_wspop.w &&
            g_pointer.y >= g_wspop.y && g_pointer.y < g_wspop.y + g_wspop.h) {
            return 1;
        }
        wspop_close();
    }
    return 0;
}

static int
pointer_press_tray_menu(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_tm.open && on_flyout_surface()) {
        int row = tray_menu_hit_test(g_pointer.x, g_pointer.y);
        if (row >= 0) {
            struct tray_menu_entry *e = &g_tm.e[g_tm.row[row].e_idx];
            if (!e->is_separator) {
                tray_menu_click(row);
                tray_menu_close();
            }
            render_request();
            return 1;
        }
        tray_menu_close();
    }
    return 0;
}

static int
pointer_press_group_popup(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_gpopup.open && on_flyout_surface()) {
        int cidx = group_popup_close_hit_test(g_pointer.x, g_pointer.y);
        if (cidx >= 0) {
            gpopup_close_window(cidx);
            return 1;
        }
        if (gpopup_scrollbar_hit_test(g_pointer.x, g_pointer.y)) {
            double track_x, track_y, track_w, thumb_w, thumb_x;
            if (gpopup_scrollbar_metrics(&track_x, &track_y, &track_w, &thumb_w, &thumb_x)) {
                g_gpopup.scroll_drag = 1;
                if (g_pointer.x >= thumb_x && g_pointer.x <= thumb_x + thumb_w)
                    g_gpopup.scroll_drag_off = g_pointer.x - thumb_x;
                else {
                    g_gpopup.scroll_drag_off = thumb_w / 2.0;
                    gpopup_scrollbar_set_from_x(g_pointer.x, g_gpopup.scroll_drag_off);
                }
            }
            return 1;
        }
        int idx = group_popup_hit_test(g_pointer.x, g_pointer.y);
        if (idx >= 0) {
            int tl_idx = g_gpopup.windows[idx];
            if (tl_idx >= 0 && tl_idx < g_n_toplevels)
                zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[tl_idx].handle, g_wl.seat);
            gpopup_close();
            return 1;
        }
        if (group_popup_inside(g_pointer.x, g_pointer.y))
            return 1;
        gpopup_close();
    }
    return 0;
}

static int
pointer_press_ctx_window(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_cpop.open && on_flyout_surface()) {
        int row = cpop_hit_test(g_pointer.x, g_pointer.y);
        if (row >= 0) {
            int n_open = g_cpop.app_idx >= 0;
            int is_close = (g_cpop.window_idx >= 0) && (row == n_open);
            if (is_close) {
                int tl_idx = g_cpop.window_idx;
                if (tl_idx >= 0 && tl_idx < g_n_toplevels)
                    zwlr_foreign_toplevel_handle_v1_close(g_toplevels[tl_idx].handle);
            } else {
                run_cmd(g_app.apps[g_cpop.app_idx].exec, g_app.apps[g_cpop.app_idx].terminal);
            }
            cpop_close();
            return 1;
        }
        cpop_close();
    }
    return 0;
}

static int
pointer_press_wallpaper(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_wlp.open && !g_wlp.closing &&
        on_flyout_surface()) {
        if (button == BTN_LEFT && wlp_toggle_hit_test(g_pointer.x, g_pointer.y)) {
            wlp_toggle_power();
            return 1;
        }
        int idx = wlp_hit_test(g_pointer.x, g_pointer.y);
        if (idx >= 0 && button == BTN_LEFT) {
            wlp_set_wallpaper_user(g_wlp.entries[idx].path);
            render_request();
            return 1;
        }
        if (idx >= 0)
            return 1;
        double body_h = g_wlp.h;
        if (g_pointer.x >= g_wlp.x && g_pointer.x < g_wlp.x + g_wlp.w &&
            g_pointer.y >= g_wlp.y && g_pointer.y < g_wlp.y + body_h)
            return 1;
        /* Keep the picker up while the notification panel underneath handles
         * the click -- its Wallpaper action toggles the picker back off. Only
         * a click outside both panels dismisses it. */
        if (!(g_npop.open && notifpop_hit_test(g_pointer.x, g_pointer.y))) {
            wlp_close();
            osk_resume();
        }
    }
    return 0;
}

static int
pointer_press_notifications(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_npop.open && !g_npop.closing &&
        on_flyout_surface()) {
        if (button == BTN_LEFT) {
            if (notifpop_gaming_hit_test(g_pointer.x, g_pointer.y)) {
                g_gaming.on = !g_gaming.on;
                gaming_mode_apply();
                render_request();
                return 1;
            }
            if (notifpop_night_toggle_hit_test(g_pointer.x, g_pointer.y)) {
                blue_toggle();
                render_request();
                return 1;
            }
            if (blue_slider_hit_test(g_pointer.x, g_pointer.y)) {
                g_nl.dragging = 1;
                blue_set_from_x(g_pointer.x);
                return 1;
            }
            int radio = notifpop_radio_hit_test(g_pointer.x, g_pointer.y);
            if (radio >= 0) {
                if (radio == RADIO_WIFI)
                    radio_wifi_toggle();
                else if (radio == RADIO_BLUETOOTH)
                    radio_bt_toggle();
                else if (radio == RADIO_AIRPLANE)
                    radio_airplane_toggle();
                render_request();
                return 1;
            }
            int act = notifpop_action_hit_test(g_pointer.x, g_pointer.y);
            if (act >= 0) {
                notifpop_action_activate(act);
                return 1;
            }
            int ctrl = notifpop_nowplay_ctrl_hit_test(g_pointer.x, g_pointer.y);
            if (ctrl >= 0) {
                static const char *mpris_methods[3] = {
                    "Previous", "PlayPause", "Next",
                };
                mpris_control(mpris_methods[ctrl]);
                return 1;
            }
            if (notifpop_clear_hit_test(g_pointer.x, g_pointer.y)) {
                notif_clear_all();
                return 1;
            }
        }
        if (button == BTN_RIGHT) {
            /* Right-clicking a radio button goes straight to that radio's
             * tab in jtnetworks. The airplane button has no tab there,
             * so it has nowhere to go. Drop the panel (and its grab)
             * first, like the Speedtest action, so the compositor does
             * not hand focus back to the window behind the panel. */
            int radio = notifpop_radio_hit_test(g_pointer.x, g_pointer.y);
            if (radio == RADIO_WIFI || radio == RADIO_BLUETOOTH) {
                int bluetooth = radio == RADIO_BLUETOOTH;
                notifpop_close_now();
                launch_or_focus_jtnetworks_tab(bluetooth);
                return 1;
            }
        }
        int row = notifpop_row_hit_test(g_pointer.x, g_pointer.y);
        if (row >= 0) {
            if (button == BTN_LEFT &&
                notifpop_trash_hit_test(g_pointer.x, g_pointer.y)) {
                notif_remove_idx(g_n_notifs - 1 - row, 2);
                return 1;
            }
            if (button == BTN_LEFT &&
                notifpop_expand_hit_test(g_pointer.x, g_pointer.y)) {
                struct notif_entry *e = &g_notifs[g_n_notifs - 1 - row];
                e->expanded = !e->expanded;
                notifpop_recalc_layout();
                render_request();
                return 1;
            }
            if (button == BTN_LEFT) {
                int idx = g_n_notifs - 1 - row;
                if (notif_invoke_default_action(idx)) {
                    notifpop_close();
                } else if (notif_activate(idx)) {
                    notifpop_close();
                }
                return 1;
            }
            return 1;
        }
        if (notifpop_hit_test(g_pointer.x, g_pointer.y))
            return 1;
        notifpop_close();
    }
    return 0;
}

static int
pointer_press_menu_ctx(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_ctx.open && on_menu_surface()) {
        int idx = ctx_hit_test(g_pointer.x, g_pointer.y);
        if (idx >= 0) {
            if (idx == 0) {
                pinned_toggle(g_ctx.target_app);
                ctx_close();
            } else if (idx == 1) {
                mid_pinned_toggle(g_ctx.target_app);
                ctx_close();
            } else if (idx == 2) {
                create_desktop_shortcut(g_ctx.target_app);
                ctx_close();
            } else {
                dismiss_for_app_focus();
                run_cmd(g_app.apps[g_ctx.target_app].exec, g_app.apps[g_ctx.target_app].terminal);
            }
            return 1;
        }
        ctx_close();
        render_request();
    }
    return 0;
}

static int
pointer_press_menu(uint32_t button, uint32_t time)
{
    if (popup_coords_safe(time) && g_bar.menu_open && on_menu_surface()) {
        if (button == BTN_RIGHT) {
            int idx = menu_hit_test(g_pointer.x, g_pointer.y);
            if (idx >= 0 && idx < g_app.n_apps) {
                ctx_open(idx, g_pointer.x, g_pointer.y);
                g_pointer.hover_ctx_idx = -1;
                render_request();
            }
            /* Ignore right-clicks on blank/menu-panel areas (including pinned-panel tiles)
             * so the menu stays open. */
            return 1;
        } else if (button == BTN_LEFT) {
            int prow = menu_power_hit_test(g_pointer.x, g_pointer.y);
            if (prow == POWER_SETTINGS_IDX) {
                static int64_t launched_at_ms;
                launch_or_focus_app("jtsettings", SETTINGS_CMD, &launched_at_ms);
                menu_close(&g_bar);
                return 1;
            }
            if (prow == POWER_JARCH_IDX) {
                static int64_t launched_at_ms;
                launch_or_focus_app("jarch", JARCH_CMD, &launched_at_ms);
                menu_close(&g_bar);
                return 1;
            }
            if (prow == POWER_LOCK_IDX) {
                static int64_t lock_launched_at_ms;
                if (now_ms() - lock_launched_at_ms > 1500) {
                    close_all_popups_full();
                    if (g_menu_trans.closing)
                        transition_cancel(&g_menu_trans);
                    menu_surface_destroy(&g_bar);
                    render_request();
                    theme_run_app(LOCK_CMD);
                    lock_launched_at_ms = now_ms();
                }
                return 1;
            }
            if (prow >= 0 && prow < POWER_ACTION_COUNT) {
                static const char *power_cmds_systemd[POWER_ACTION_COUNT] = {
                    "systemctl suspend",
                    "loginctl terminate-user $USER",
                    "systemctl reboot",
                    "systemctl poweroff",
                };
                static const char *power_cmds_elogind[POWER_ACTION_COUNT] = {
                    "loginctl suspend",
                    "loginctl terminate-user $USER",
                    "loginctl reboot",
                    "loginctl poweroff",
                };
                const char *const *power_cmds = power_systemd_init()
                    ? power_cmds_systemd : power_cmds_elogind;
                run_cmd(power_cmds[prow], 0);
                menu_close(&g_bar);
                return 1;
            }
            int midi = midpinned_hit_test(g_pointer.x, g_pointer.y);
            if (midi >= 0 && midi < g_app.n_mid_pinned) {
                g_pointer.mid_drag_idx = midi;
                g_pointer.mid_drag_active = 1;
                g_pointer.mid_drag_moved = 0;
                g_pointer.mid_drag_start_x = g_pointer.x;
                g_pointer.mid_drag_start_y = g_pointer.y;
                g_pointer.hover_mid_pinned_idx = midi;
                render_request();
                return 1;
            }
            int idx = menu_hit_test(g_pointer.x, g_pointer.y);
            if (idx >= 0 && idx < g_app.n_apps) {
                dismiss_for_app_focus();
                run_cmd(g_app.apps[idx].exec, g_app.apps[idx].terminal);
                return 1;
            }
            /* Clicked blank/menu background (or non-interactive area): keep menu open. */
            return 1;
        }
    }
    return 0;
}

static int
pointer_press_bar_pill(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT && on_bar_surface() && pill_hit_test(g_pointer.x, g_pointer.y)) {
        menu_toggle_ctl();
        return 1;
    }
    return 0;
}

static int
pointer_press_bar_pinned(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT && on_bar_surface()) {
        int idx = pinned_hit_test(g_pointer.x, g_pointer.y);
        if (idx >= 0) {
            g_pointer.bar_drag_idx = idx;
            g_pointer.bar_drag_moved = 0;
            g_pointer.bar_drag_start_x = g_pointer.x;
            g_pointer.bar_drag_start_y = g_pointer.y;
            g_pointer.hover_pinned_idx = idx;
            render_request();
            return 1;
        }
    }

    if (button == BTN_RIGHT && on_bar_surface()) {
        int idx = pinned_hit_test(g_pointer.x, g_pointer.y);
        if (idx >= 0) {
            int app_idx = g_app.pinned[idx];
            const struct app_entry *a = &g_app.apps[app_idx];
            int wins[MAX_WINDOWS_PER_GROUP];
            int count = windows_of_app(a, wins, MAX_WINDOWS_PER_GROUP);
            if (count > 0) {
                close_all_popups();
                cpop_open(app_idx, count == 1 ? wins[0] : -1,
                          g_box.pl[idx].x + g_box.pl[idx].w / 2.0);
            }
            return 1;
        }
    }
    return 0;
}

static int
pointer_press_bar_toplevel(uint32_t button, uint32_t time)
{
    if (on_bar_surface()) {
        int gidx = toplevel_hit_test(g_pointer.x, g_pointer.y);
        if (gidx >= 0) {
            struct taskbar_group *g = &g_box.taskbar_groups[gidx];
            if (button == BTN_MIDDLE) {
                for (int i = 0; i < g->n_windows; i++)
                    zwlr_foreign_toplevel_handle_v1_close(g_toplevels[g->windows[i]].handle);
            } else if (button == BTN_RIGHT) {
                int app_idx = app_index_by_app_id(g_toplevels[g->windows[0]].app_id);
                int win = (g->n_windows == 1) ? g->windows[0] : -1;
                close_all_popups();
                cpop_open(app_idx, win, g->x + g->w / 2.0);
            } else if (button == BTN_LEFT) {
                int preview_was_open =
                    g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW;
                dismiss_for_app_focus();
                if (g->n_windows == 1) {
                    zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[g->windows[0]].handle, g_wl.seat);
                } else if (!preview_was_open) {
                    gpopup_open(gidx, g->x, hover_none);
                }
            }
            return 1;
        }
    }
    return 0;
}

static int
pointer_press_bar_icons(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT && on_bar_surface() &&
        workspace_icon_hit_test(g_pointer.x, g_pointer.y)) {
        if (g_wspop.open) {
            wspop_close();
        } else {
            close_all_popups();
            wspop_open();
        }
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        tiling_icon_hit_test(g_pointer.x, g_pointer.y)) {
        jthub_toggle();
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        osk_icon_hit_test(g_pointer.x, g_pointer.y)) {
        osk_toggle();
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        show_desktop_hit_test(g_pointer.x, g_pointer.y)) {
        theme_send_line("jtlabwc", "show-desktop\n");
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && g_box.audio_present && on_bar_surface() &&
        audio_hit_test(g_pointer.x, g_pointer.y)) {
        /* Toggles, like the workspace/clock/bell icons. The flyout block cannot
         * catch this click any more -- the icon is on the bar, the panel is on
         * the strip -- so closing has to be decided here. */
        if (g_volpop.open) {
            volpop_close();
        } else {
            close_all_popups();
            volpop_open();
        }
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        bell_hit_test(g_pointer.x, g_pointer.y)) {
        if (g_npop.open && !g_npop.closing) {
            notifpop_close();
        } else {
            close_all_popups();
            notifpop_open();
        }
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        clock_hit_test(g_pointer.x, g_pointer.y)) {
        if (g_calpop.open) {
            calpop_close();
        } else {
            close_all_popups();
            calpop_open();
        }
        render_request();
        return 1;
    }

    if (button == BTN_LEFT && on_bar_surface() &&
        net_hit_test(g_pointer.x, g_pointer.y)) {
        /* The network glyph doubles as a launcher.  If the app already owns a
         * toplevel, focus it; otherwise start it.  Ignore repeat clicks while
         * a fresh launch is still waiting for its first window. */
        static int64_t launched_at_ms;
        close_all_popups();
        launch_or_focus_app("jtnetworks", NETWORKS_CMD, &launched_at_ms);
        render_request();
        return 1;
    }
    return 0;
}

static int
pointer_press_bar_tray(uint32_t button, uint32_t time)
{
    if (on_bar_surface()) {
        int tidx = tray_hit_test(g_pointer.x, g_pointer.y);
        if (tidx >= 0) {
            struct tray_item *it = &g_tray[tidx];
            close_all_popups();
            if ((button == BTN_RIGHT) ||
                (button == BTN_LEFT && it->is_menu)) {
                if (it->menu_path)
                    tray_menu_open(it, tidx);
                else
                    tray_item_call(it, "ContextMenu",
                                   (int)g_pointer.x, (int)g_pointer.y);
            } else if (button == BTN_LEFT) {
                tray_item_call(it, "Activate",
                               (int)g_pointer.x, (int)g_pointer.y);
            } else if (button == BTN_MIDDLE) {
                tray_item_call(it, "SecondaryActivate",
                               (int)g_pointer.x, (int)g_pointer.y);
            }
            render_request();
            return 1;
        }
    }
    return 0;
}

static int
pointer_press_calendar(uint32_t button, uint32_t time)
{
    if (button == BTN_LEFT && popup_coords_safe(time) && g_calpop.open &&
        on_flyout_surface()) {
        if (calprev_hit_test(g_pointer.x, g_pointer.y)) {
            calpop_step(-1);
            return 1;
        }
        if (calnext_hit_test(g_pointer.x, g_pointer.y)) {
            calpop_step(1);
            return 1;
        }
        if (in_rect(g_pointer.x, g_pointer.y, g_calpop.x, g_calpop.y,
                    g_calpop.w, g_calpop.h))
            return 1;
    }
    return 0;
}

static void
pointer_handle_button(void *data, struct wl_pointer *pointer,
                      uint32_t serial, uint32_t time, uint32_t button,
                      uint32_t state)
{
    (void)data; (void)pointer; (void)time;
    g_pointer.last_serial = serial;
    content_epoch_bump();

    if (shot_handle_button(button, state)) return;

    if (state != WL_POINTER_BUTTON_STATE_PRESSED) {
        pointer_button_release(button, time);
        return;
    }

#ifdef JTLAB_DEBUG
    if (trace_on())
        fprintf(stderr,
                "[trace] click b=%u x=%.0f y=%.0f on_bar=%d on_fly=%d "
                "hp=%d ht=%d n_pl=%d n_grp=%d | G0=%.0f G1=%.0f\n",
                button, g_pointer.x, g_pointer.y, on_bar_surface(),
                on_flyout_surface(), g_pointer.hover_pinned_idx,
                g_pointer.hover_taskbar_idx, g_box.n_pl,
                g_box.n_taskbar_groups,
                g_box.n_taskbar_groups > 0 ? g_box.taskbar_groups[0].x : -1.0,
                g_box.n_taskbar_groups > 1 ? g_box.taskbar_groups[1].x : -1.0);
#endif

    if (pointer_press_osk(button, time)) return;

    if (pointer_press_volpop(button, time)) return;

    if (pointer_press_wspop(button, time)) return;

    if (pointer_press_tray_menu(button, time)) return;

    if (pointer_press_group_popup(button, time)) return;

    if (pointer_press_ctx_window(button, time)) return;

    /* The wallpaper picker is drawn on top of the notification panel, so it
     * gets first refusal on the click when both are open. A picker that is
     * already fading out no longer takes input. */
    if (pointer_press_wallpaper(button, time)) return;

    if (pointer_press_notifications(button, time)) return;

    if (pointer_press_menu_ctx(button, time)) return;

    if (pointer_press_menu(button, time)) return;

    if (pointer_press_bar_pill(button, time)) return;

    if (pointer_press_bar_pinned(button, time)) return;

    if (pointer_press_bar_toplevel(button, time)) return;

    if (pointer_press_bar_icons(button, time)) return;

    if (pointer_press_bar_tray(button, time)) return;

    if (pointer_press_calendar(button, time)) return;

    if (on_bar_surface() || on_flyout_surface()) {
        close_all_and_render();
    }
}

/* Scroll wheel over a grouped app: focus the next/previous window in the
 * group, wrapping around so the whole group is reachable without opening the
 * window list. The currently activated window is the starting point. */
static void
group_scroll_windows(const int *windows, int count, int dir)
{
    if (count < 2 || dir == 0) return;

    int cur = -1;
    for (int i = 0; i < count; i++) {
        int t = windows[i];
        if (t >= 0 && t < g_n_toplevels && g_toplevels[t].activated) {
            cur = i;
            break;
        }
    }

    int next;
    if (cur < 0)
        next = dir > 0 ? 0 : count - 1;
    else
        next = (cur + dir + count) % count;

    int tl = windows[next];
    if (tl >= 0 && tl < g_n_toplevels)
        zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[tl].handle,
                                                 g_wl.seat);
}

/* Drag-and-drop awareness: the bar never accepts the dropped data. It only
 * watches the drag pointer, and after the pointer rests on an app icon for
 * 500ms it focuses that app (or opens its grouped-window list). The user can
 * then move off the bar and drop into the now-focused window. */
enum dnd_target_kind {
    DND_TARGET_NONE = 0,
    DND_TARGET_PINNED,
    DND_TARGET_GROUP,
    DND_TARGET_GROUP_WINDOW,
};

struct dnd_state {
    struct wl_data_offer *offer;
    struct wl_data_offer *pending_offer;
    GSource *timer;
    struct wl_surface *surface;
    double x, y;
    int active;
    int target_kind;
    int target_idx;
    int target_done;
};

static struct dnd_state g_dnd = {
    .target_kind = DND_TARGET_NONE,
    .target_idx = -1,
};

/* Whether a drag-and-drop is currently in progress. Used by popup code that
 * must not start an xdg_popup grab mid-drag (see flyout_soft_only()). */
static int
dnd_in_progress(void)
{
    return g_dnd.active;
}

static void
dnd_timer_cancel(void)
{
    if (!g_dnd.timer) return;
    g_source_destroy(g_dnd.timer);
    g_source_unref(g_dnd.timer);
    g_dnd.timer = NULL;
}

static void
dnd_activate_target(void)
{
    if (g_dnd.target_kind == DND_TARGET_PINNED) {
        int p = g_dnd.target_idx;
        if (p < 0 || p >= g_box.n_pl || p >= g_app.n_pinned) return;
        int app_idx = g_app.pinned[p];
        if (app_idx < 0 || app_idx >= g_app.n_apps) return;

        int wins[MAX_WINDOWS_PER_GROUP];
        int count = windows_of_app(&g_app.apps[app_idx], wins,
                                   MAX_WINDOWS_PER_GROUP);
        if (count == 1) {
            if (g_bar.menu_open) menu_close(&g_bar);
            zwlr_foreign_toplevel_handle_v1_activate(
                g_toplevels[wins[0]].handle, g_wl.seat);
        } else if (count > 1) {
            if (g_bar.menu_open) menu_close(&g_bar);
            if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW) {
                /* Already previewing: keep it open, as for taskbar groups. */
            } else {
                /* Open with hover ownership: the popup stays soft during
                 * the drag and the hover-close path dismisses it
                 * afterwards. */
                gpopup_open_pinned(p, g_box.pl[p].x, hover_make(HOVER_PINNED, p));
            }
        }
        return;
    }

    if (g_dnd.target_kind == DND_TARGET_GROUP) {
        int gidx = g_dnd.target_idx;
        if (gidx < 0 || gidx >= g_box.n_taskbar_groups) return;
        struct taskbar_group *g = &g_box.taskbar_groups[gidx];
        if (g->n_windows == 1) {
            if (g_bar.menu_open) menu_close(&g_bar);
            zwlr_foreign_toplevel_handle_v1_activate(
                g_toplevels[g->windows[0]].handle, g_wl.seat);
        } else if (g->n_windows > 1) {
            if (g_bar.menu_open) menu_close(&g_bar);
            if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW) {
                /* Already previewing: keep it open. Toggling it closed
                 * here (the old behaviour) just made the hover path
                 * reopen it half a second later, flickering under the
                 * drag pointer. */
            } else {
                /* Hover ownership (see bar_app_tip_fire): soft popup during
                 * the drag, dismissed by the hover-close path once the
                 * pointer leaves. */
                gpopup_open(gidx, g->x, hover_make(HOVER_GROUP, gidx));
            }
        }
        return;
    }

    if (g_dnd.target_kind == DND_TARGET_GROUP_WINDOW) {
        int row = g_dnd.target_idx;
#ifdef JTLAB_DEBUG
        if (trace_on()) {
            fprintf(stderr, "[trace] dnd activate row=%d gpopup_open=%d nwin=%d\n",
                    row, g_gpopup.open, g_gpopup.n_windows);
        }
#endif
        if (!g_gpopup.open || row < 0 || row >= g_gpopup.n_windows) return;
        int tl = g_gpopup.windows[row];
        if (tl >= 0 && tl < g_n_toplevels)
            zwlr_foreign_toplevel_handle_v1_activate(g_toplevels[tl].handle,
                                                     g_wl.seat);
    }
}

/* Hover delay callback for the bar's app items: instead of the window-title
 * tooltip, show the grouped-window preview popup -- for a single window too.
 * Returns nonzero when it took over, leaving the tooltip hidden. */
static int
bar_app_tip_fire(struct hover_target target)
{
    if (target.kind == HOVER_NONE) return 0;
    /* Don't replace something the user has open, and don't fight a drag. */
    if (g_bar.menu_open || g_ctx.open || g_dnd.active ||
        g_pointer.bar_drag_idx >= 0 || g_pointer.mid_drag_idx >= 0)
        return 0;
    if (g_cpop.open || g_volpop.open || g_tm.open || g_wspop.open ||
        g_npop.open || g_calpop.open || g_wlp.open)
        return 0;
    if (g_gpopup.open) {
        /* Already previewing this target from hover: keep it, don't refill
         * (a refill would restart the card animation every delay period). */
        if (g_gpopup.hover_opened && hover_target_eq(g_gpopup.hover_src, target))
            return 1;
        /* A clicked-open popup, or the all-windows preview in its keyboard
         * selection mode, owns the strip. */
        if (!g_gpopup.hover_opened || g_gpopup.focus_on_leave_idx >= 0)
            return 0;
    }

    if (target.kind == HOVER_PINNED) {
        int p = target.index;
        if (p < 0 || p >= g_app.n_pinned || p >= g_box.n_pl) return 0;
        int app_idx = g_app.pinned[p];
        if (app_idx < 0 || app_idx >= g_app.n_apps) return 0;
        int wins[MAX_WINDOWS_PER_GROUP];
        int count = windows_of_app(&g_app.apps[app_idx], wins,
                                   MAX_WINDOWS_PER_GROUP);
        /* Not running: the app-name tooltip is still the useful hint. */
        if (count < 1) return 0;
        gpopup_open_pinned(p, g_box.pl[p].x, target);
    } else if (target.kind == HOVER_GROUP) {
        int gi = target.index;
        if (gi < 0 || gi >= g_box.n_taskbar_groups) return 0;
        struct taskbar_group *g = &g_box.taskbar_groups[gi];
        if (g->n_windows < 1) return 0;
        gpopup_open(gi, g->x, target);
    } else {
        return 0;
    }
    /* gpopup_open*() claimed hover ownership before creating the surface, so
     * the strip skipped the xdg_popup grab (keyboard stays with the app). */
    return g_gpopup.open ? 1 : 0;
}

static gboolean
dnd_timer_fired(gpointer data)
{
    (void)data;
    g_dnd.target_done = 1;
    dnd_activate_target();
    if (g_dnd.timer) {
        g_source_unref(g_dnd.timer);
        g_dnd.timer = NULL;
    }
    return G_SOURCE_REMOVE;
}

static void
dnd_timer_start(void)
{
    dnd_timer_cancel();
    if (!g_sni.glib_ctx) return;
    GSource *src = g_timeout_source_new(500);
    g_source_set_callback(src, dnd_timer_fired, NULL, NULL);
    g_source_attach(src, g_sni.glib_ctx);
    g_dnd.timer = src;
}

static void
dnd_update_target(struct wl_surface *surface, double x, double y)
{
    int kind = DND_TARGET_NONE;
    int idx = -1;

    if (surface == g_bar.surface) {
        int p = pinned_hit_test(x, y);
        if (p >= 0) {
            kind = DND_TARGET_PINNED;
            idx = p;
        } else {
            int gidx = toplevel_hit_test(x, y);
            if (gidx >= 0) {
                kind = DND_TARGET_GROUP;
                idx = gidx;
            }
        }
    } else if (g_bar.fly_ps.surface && surface == g_bar.fly_ps.surface &&
               g_gpopup.open) {
        int row = group_popup_hit_test(x, y);
        if (row >= 0) {
            kind = DND_TARGET_GROUP_WINDOW;
            idx = row;
        }
    }

#ifdef JTLAB_DEBUG
    if (trace_on()) {
        fprintf(stderr, "[trace] dnd surface=%s x=%.0f y=%.0f kind=%d idx=%d\n",
                surface == g_bar.surface ? "bar" :
                (g_bar.fly_ps.surface && surface == g_bar.fly_ps.surface)
                    ? "fly" : "other",
                x, y, kind, idx);
    }
#endif

    if (kind != g_dnd.target_kind || idx != g_dnd.target_idx) {
        g_dnd.target_kind = kind;
        g_dnd.target_idx = idx;
        g_dnd.target_done = 0;
        dnd_timer_cancel();
        if (kind == DND_TARGET_GROUP_WINDOW) {
            /* Focus follows the hovered preview card at once: the hold
             * delay exists for opening the group, not for picking a
             * window once its cards are on screen. */
            g_dnd.target_done = 1;
            dnd_activate_target();
        } else if (kind != DND_TARGET_NONE) {
            dnd_timer_start();
        }
    } else if (kind != DND_TARGET_NONE && !g_dnd.target_done &&
               !g_dnd.timer) {
        dnd_timer_start();
    }
}

static void
dnd_clear_offer(void)
{
    if (g_dnd.offer) {
        wl_data_offer_destroy(g_dnd.offer);
        g_dnd.offer = NULL;
    }
}

static void
dnd_reset(void)
{
    dnd_timer_cancel();
    g_dnd.active = 0;
    g_dnd.surface = NULL;
    g_dnd.target_kind = DND_TARGET_NONE;
    g_dnd.target_idx = -1;
    g_dnd.target_done = 0;
    dnd_clear_offer();
}

static void
dnd_handle_data_offer(void *data, struct wl_data_device *dev,
                      struct wl_data_offer *offer)
{
    (void)data; (void)dev;
    if (g_dnd.pending_offer && g_dnd.pending_offer != offer)
        wl_data_offer_destroy(g_dnd.pending_offer);
    g_dnd.pending_offer = offer;
}

/* Drag-and-drop owns pointer focus, so wl_pointer.motion never arrives while a
 * drag is active. Feed the drag coordinates into the normal hover machinery so
 * the item under the drag pointer highlights exactly as it does for a plain
 * pointer. */
static void
dnd_refresh_hover(struct wl_surface *surface, double x, double y)
{
    g_pointer.x = x;
    g_pointer.y = y;
    g_pointer.enter_surface = surface;
    pointer_refresh_hover();
}

static void
dnd_handle_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                 struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy,
                 struct wl_data_offer *offer)
{
    (void)data; (void)dev; (void)serial;
    if (g_dnd.pending_offer && g_dnd.pending_offer != offer) {
        wl_data_offer_destroy(g_dnd.pending_offer);
        g_dnd.pending_offer = NULL;
    }
    if (g_dnd.pending_offer == offer)
        g_dnd.pending_offer = NULL;
    if (g_dnd.offer && g_dnd.offer != offer)
        dnd_clear_offer();
    g_dnd.offer = offer;

    g_dnd.active = 1;
    g_dnd.surface = surface;
    g_dnd.x = wl_fixed_to_double(sx);
    g_dnd.y = wl_fixed_to_double(sy);
    g_dnd.target_kind = DND_TARGET_NONE;
    g_dnd.target_idx = -1;
    g_dnd.target_done = 0;
    dnd_refresh_hover(surface, g_dnd.x, g_dnd.y);
    dnd_update_target(surface, g_dnd.x, g_dnd.y);
}

static void
dnd_handle_leave(void *data, struct wl_data_device *dev)
{
    (void)data; (void)dev;
    dnd_reset();
    g_pointer.enter_surface = NULL;
    hover_clear_all();
    render_request();
}

static void
dnd_handle_motion(void *data, struct wl_data_device *dev, uint32_t time,
                  wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data; (void)dev; (void)time;
    if (!g_dnd.active) return;
    g_dnd.x = wl_fixed_to_double(sx);
    g_dnd.y = wl_fixed_to_double(sy);
    dnd_refresh_hover(g_dnd.surface, g_dnd.x, g_dnd.y);
    dnd_update_target(g_dnd.surface, g_dnd.x, g_dnd.y);
}

static void
dnd_handle_drop(void *data, struct wl_data_device *dev)
{
    (void)data; (void)dev;
    dnd_reset();
}

static void
dnd_handle_selection(void *data, struct wl_data_device *dev,
                     struct wl_data_offer *offer)
{
    (void)data; (void)dev;
    /* Clipboard selection is not used by the bar; drop the offer so it does
     * not linger. */
    if (g_dnd.pending_offer == offer)
        g_dnd.pending_offer = NULL;
    if (g_dnd.offer == offer)
        g_dnd.offer = NULL;
    if (offer)
        wl_data_offer_destroy(offer);
}

static const struct wl_data_device_listener dnd_device_listener = {
    .data_offer = dnd_handle_data_offer,
    .enter = dnd_handle_enter,
    .leave = dnd_handle_leave,
    .motion = dnd_handle_motion,
    .drop = dnd_handle_drop,
    .selection = dnd_handle_selection,
};

static void
dnd_init(void)
{
    if (!g_wl.data_device_mgr || !g_wl.seat || g_wl.data_device) return;
    g_wl.data_device =
        wl_data_device_manager_get_data_device(g_wl.data_device_mgr, g_wl.seat);
    if (g_wl.data_device)
        wl_data_device_add_listener(g_wl.data_device, &dnd_device_listener, NULL);
}

/* Per-seat DnD state. Called when the seat global disappears; the data-device
 * manager is a separate global and must survive so a replacement seat can get
 * its own wl_data_device. */
static void
dnd_cleanup_seat(void)
{
    dnd_reset();
    if (g_dnd.pending_offer) {
        wl_data_offer_destroy(g_dnd.pending_offer);
        g_dnd.pending_offer = NULL;
    }
    if (g_wl.data_device) {
        if (wl_data_device_get_version(g_wl.data_device) >=
            WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
            wl_data_device_release(g_wl.data_device);
        else
            wl_data_device_destroy(g_wl.data_device);
        g_wl.data_device = NULL;
    }
}

static void
dnd_cleanup_mgr(void)
{
    if (g_wl.data_device_mgr) {
        wl_data_device_manager_destroy(g_wl.data_device_mgr);
        g_wl.data_device_mgr = NULL;
        g_wl.data_device_mgr_name = 0;
    }
}

static void
dnd_cleanup(void)
{
    dnd_cleanup_seat();
    dnd_cleanup_mgr();
}

static void
pointer_handle_axis(void *d, struct wl_pointer *p, uint32_t t,
    uint32_t a, wl_fixed_t v)
{
    (void)d; (void)p; (void)t;
    if (a != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    content_epoch_bump();
    double delta = wl_fixed_to_double(v);

    int on_bar = on_bar_surface();
    int on_fly = on_flyout_surface();
    int over_tray = on_bar ? tray_hit_test(g_pointer.x, g_pointer.y) : -1;
    if (over_tray >= 0) {
        if (!g_tray[over_tray].proxy) return;
        g_dbus_proxy_call(g_tray[over_tray].proxy, "Scroll",
            g_variant_new("(is)", delta < 0 ? -1 : 1, "vertical"),
            G_DBUS_CALL_FLAGS_NONE, 5000, NULL, tray_call_finish, NULL);
        g_dbus_connection_flush_sync(g_sni.dbus_conn, NULL, NULL);
        return;
    }

    /* Scroll wheel over the workspace icon on the bar, or over the workspace
     * buttons at the bottom of the workspace popup, steps between workspaces. */
    int over_ws = on_bar && workspace_icon_hit_test(g_pointer.x, g_pointer.y);
    if (over_ws) {
        workspace_scroll_step(delta > 0 ? -1 : 1);
        return;
    }

    int over_ws_btns = on_fly && popup_coords_safe(t) && g_wspop.open &&
                       wspop_hit_test(g_pointer.x, g_pointer.y) >= 0;
    if (over_ws_btns) {
        workspace_scroll_step(delta > 0 ? -1 : 1);
        return;
    }

    /* Scrolling over a grouped app (taskbar or pinned) walks through its
     * windows, focusing one per step. Wheel down moves forward in the list. */
    int over_group = on_bar ? toplevel_hit_test(g_pointer.x, g_pointer.y) : -1;
    if (over_group >= 0) {
        struct taskbar_group *g = &g_box.taskbar_groups[over_group];
        if (g->n_windows > 1) {
            group_scroll_windows(g->windows, g->n_windows,
                                 delta > 0 ? 1 : -1);
            return;
        }
    }

    int over_pinned_group = on_bar ? pinned_hit_test(g_pointer.x, g_pointer.y) : -1;
    if (over_pinned_group >= 0) {
        int app_idx = g_app.pinned[over_pinned_group];
        int wins[MAX_WINDOWS_PER_GROUP];
        int count = windows_of_app(&g_app.apps[app_idx], wins,
                                   MAX_WINDOWS_PER_GROUP);
        if (count > 1) {
            group_scroll_windows(wins, count, delta > 0 ? 1 : -1);
            return;
        }
    }

    int over_audio = on_bar && g_box.audio_present && audio_hit_test(g_pointer.x, g_pointer.y);
    int over_slider = on_fly && popup_coords_safe(t) && g_volpop.open &&
                      volpop_slider_hit_test(g_pointer.x, g_pointer.y);
    if (over_audio || over_slider) {
        volpop_scroll(delta < 0 ? 5.0 : -5.0);
        return;
    }

    int over_wlp = on_fly && popup_coords_safe(t) && g_wlp.open &&
                   !g_wlp.closing &&
                   in_rect(g_pointer.x, g_pointer.y, g_wlp.x, g_wlp.y,
                           g_wlp.w, g_wlp.h);
    if (over_wlp) {
        wlp_scroll(delta < 0 ? -40.0 : 40.0);
        return;
    }

    /* Wheel over the night light slider adjusts it instead of scrolling the
     * notification list underneath. */
    int over_blue = on_fly && popup_coords_safe(t) && g_npop.open &&
                    !g_npop.closing &&
                    blue_slider_hit_test(g_pointer.x, g_pointer.y);
    if (over_blue) {
        blue_scroll(delta > 0 ? -5 : 5);
        return;
    }

    int over_notif = on_fly && popup_coords_safe(t) && g_npop.open &&
                     !g_npop.closing &&
                     notifpop_hit_test(g_pointer.x, g_pointer.y);
    if (over_notif) {
        notifpop_scroll(delta < 0 ? -30.0 : 30.0);
        return;
    }

    int over_gpopup = on_fly && popup_coords_safe(t) && g_gpopup.open &&
                      g_gpopup.mode == GPOPUP_PREVIEW &&
                      group_popup_inside(g_pointer.x, g_pointer.y);
    if (over_gpopup) {
        double target = g_gpopup.animating ? g_gpopup.anim_target_scroll : g_gpopup.scroll;
        target += delta;
        if (target < 0) target = 0;
        if (target > g_gpopup.scroll_max) target = g_gpopup.scroll_max;
        if (fabs(target - (g_gpopup.animating ? g_gpopup.anim_target_scroll : g_gpopup.scroll)) >= 0.5) {
            gpopup_anim_start(g_gpopup.animating ? g_gpopup.anim_target_x : g_gpopup.x,
                              g_gpopup.animating ? g_gpopup.anim_target_w : (double)g_gpopup.w,
                              g_gpopup.animating ? g_gpopup.anim_target_h : (double)g_gpopup.h,
                              target);
            render_request();
        }
        return;
    }

    int over_mid_pinned = on_menu_surface() && popup_coords_safe(t) &&
                           g_bar.menu_open && !g_ctx.open &&
                           midpinned_area_hit_test(g_pointer.x, g_pointer.y);
    if (over_mid_pinned) {
        int dir = delta < 0 ? -1 : 1;
        int old = g_bar.mid_scroll;
        mid_pinned_scroll_set_row(old + dir);
        if (g_bar.mid_scroll != old) {
            g_pointer.hover_mid_pinned_idx = midpinned_hit_test(g_pointer.x, g_pointer.y);
            render_request();
        }
        return;
    }

    int over_menu = on_menu_surface() && popup_coords_safe(t) &&
                    g_bar.menu_open && !g_ctx.open &&
                    menu_scroll_area_hit_test(g_pointer.x, g_pointer.y);
    if (over_menu) {
        int dir = delta < 0 ? -1 : 1;
        int old = g_bar.menu_scroll;
        menu_scroll_set_row(old + dir);
        if (g_bar.menu_scroll != old) {
            g_pointer.hover_menu_idx = menu_hit_test(g_pointer.x, g_pointer.y);
            render_request();
        }
        return;
    }
}
static void pointer_handle_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void pointer_handle_axis_source(void *d, struct wl_pointer *p, uint32_t s)
    { (void)d; (void)p; (void)s; }
static void pointer_handle_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a)
    { (void)d; (void)p; (void)t; (void)a; }
static void pointer_handle_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t dc)
    { (void)d; (void)p; (void)a; (void)dc; }

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_handle_enter,
    .leave = pointer_handle_leave,
    .motion = pointer_handle_motion,
    .button = pointer_handle_button,
    .frame = pointer_handle_frame,
    .axis_source = pointer_handle_axis_source,
    .axis_stop = pointer_handle_axis_stop,
    .axis_discrete = pointer_handle_axis_discrete,
    .axis = pointer_handle_axis,
};

static void
keyboard_handle_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                       int fd, uint32_t size)
{
    (void)data; (void)kb;
    if (!g_wl.xkb_ctx)
        g_wl.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!g_wl.xkb_ctx || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map != MAP_FAILED) {
        struct xkb_keymap *km =
            xkb_keymap_new_from_string(g_wl.xkb_ctx, map,
                XKB_KEYMAP_FORMAT_TEXT_V1, 0);
        munmap(map, size);
        if (km) {
            struct xkb_state *st = xkb_state_new(km);
            if (st) {
                if (g_wl.xkb_keymap) xkb_keymap_unref(g_wl.xkb_keymap);
                if (g_wl.xkb_state) xkb_state_unref(g_wl.xkb_state);
                g_wl.xkb_keymap = km;
                g_wl.xkb_state = st;
            } else {
                xkb_keymap_unref(km);
            }
        }
    }
    close(fd);
}

static void keyboard_handle_enter(void *data, struct wl_keyboard *kb,
    uint32_t serial, struct wl_surface *surface, struct wl_array *keys)
{
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void keyboard_handle_leave(void *data, struct wl_keyboard *kb,
    uint32_t serial, struct wl_surface *surface)
{
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void
keyboard_handle_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state)
{
    (void)data; (void)kb; (void)serial; (void)time;
    if (!g_wl.xkb_state) return;
    xkb_keycode_t code = key + 8;
    xkb_state_update_key(g_wl.xkb_state, code,
        state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    content_epoch_bump();

    xkb_keysym_t sym = xkb_state_key_get_one_sym(g_wl.xkb_state, code);
    if (g_shot.active) {
        if (sym == XKB_KEY_Escape)
            shot_cancel();
        return;
    }
    switch (sym) {
    case XKB_KEY_Escape:
        /* Dismiss the popup stack the way a click outside does. The OSK is
         * an input surface rather than a menu, so it is left up (this is
         * also what close_all_popups() does). */
        close_all_and_render();
        return;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (g_bar.menu_open) {
            menu_search_launch();
            render_request();
        }
        return;
    case XKB_KEY_BackSpace:
        if (g_bar.menu_open) menu_search_backspace();
        return;
    case XKB_KEY_Up:
        if (g_bar.menu_open) menu_sel_move(-1);
        return;
    case XKB_KEY_Down:
        if (g_bar.menu_open) menu_sel_move(1);
        return;
    default:
        break;
    }

    if (!g_bar.menu_open) return;

    char t[8];
    int n = xkb_state_key_get_utf8(g_wl.xkb_state, code, t, sizeof(t));
    if (n > 0 && (unsigned char)t[0] >= 0x20)
        menu_search_add(t, n);
}

static void keyboard_handle_modifiers(void *data, struct wl_keyboard *kb,
    uint32_t serial, uint32_t mods_depressed, uint32_t mods_latched,
    uint32_t mods_locked, uint32_t group)
{
    (void)data; (void)kb; (void)serial;
    if (!g_wl.xkb_state) return;
    xkb_state_update_mask(g_wl.xkb_state, mods_depressed, mods_latched,
        mods_locked, 0, 0, group);
}

static void keyboard_handle_repeat_info(void *data, struct wl_keyboard *kb,
    int32_t rate, int32_t delay)
{
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_handle_keymap,
    .enter = keyboard_handle_enter,
    .leave = keyboard_handle_leave,
    .key = keyboard_handle_key,
    .modifiers = keyboard_handle_modifiers,
    .repeat_info = keyboard_handle_repeat_info,
};

static void
seat_handle_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g_pointer.pointer) {
        g_pointer.pointer = wl_seat_get_pointer(seat);
        if (g_pointer.pointer)
            wl_pointer_add_listener(g_pointer.pointer, &pointer_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && g_pointer.pointer) {
        wl_pointer_destroy(g_pointer.pointer);
        g_pointer.pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g_wl.keyboard) {
        g_wl.keyboard = wl_seat_get_keyboard(seat);
        if (g_wl.keyboard)
            wl_keyboard_add_listener(g_wl.keyboard, &keyboard_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && g_wl.keyboard) {
        wl_keyboard_destroy(g_wl.keyboard);
        g_wl.keyboard = NULL;
    }
}

static void seat_handle_name(void *d, struct wl_seat *s, const char *n)
    { (void)d; (void)s; (void)n; }

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_handle_capabilities,
    .name = seat_handle_name,
};

static int
find_toplevel(struct zwlr_foreign_toplevel_handle_v1 *handle)
{
    for (int i = 0; i < g_n_toplevels; i++)
        if (g_toplevels[i].handle == handle) return i;
    return -1;
}

static int
find_ext_toplevel(struct ext_foreign_toplevel_handle_v1 *handle)
{
    for (int i = 0; i < g_n_ext_toplevels; i++)
        if (g_ext_toplevels[i].handle == handle) return i;
    return -1;
}

static int
find_ext_toplevel_for_wlr(int tl_idx, const char *used_ext)
{
    if (tl_idx < 0 || tl_idx >= g_n_toplevels) return -1;
    int pid = g_toplevels[tl_idx].pid;
    const char *app_id = g_toplevels[tl_idx].app_id;
    const char *title = g_toplevels[tl_idx].title;
    /* The pid is the reliable key: app_id can be empty, arrive late or be
     * shared by unrelated processes.  Pair within the process by title
     * first, then hand out the remaining handles in order. */
    if (pid > 0) {
        for (int i = 0; i < g_n_ext_toplevels; i++) {
            if (used_ext && used_ext[i]) continue;
            if (g_ext_toplevels[i].pid != pid) continue;
            const char *et = g_ext_toplevels[i].title;
            if (title && et && strcmp(title, et) == 0)
                return i;
        }
        for (int i = 0; i < g_n_ext_toplevels; i++) {
            if (used_ext && used_ext[i]) continue;
            if (g_ext_toplevels[i].pid == pid)
                return i;
        }
    }
    for (int i = 0; i < g_n_ext_toplevels; i++) {
        if (used_ext && used_ext[i]) continue;
        const char *ea = g_ext_toplevels[i].app_id;
        const char *et = g_ext_toplevels[i].title;
        if (app_id && ea && strcmp(app_id, ea) == 0 &&
            title && et && strcmp(title, et) == 0)
            return i;
    }
    /* Fallback: match by app_id only when no other preview already claimed it.
     * Avoid reusing the same ext handle so two windows don't show the same capture. */
    for (int i = 0; i < g_n_ext_toplevels; i++) {
        if (used_ext && used_ext[i]) continue;
        const char *ea = g_ext_toplevels[i].app_id;
        const char *et = g_ext_toplevels[i].title;
        if (app_id && ea && strcmp(app_id, ea) == 0 &&
            (!title || !et || strcmp(title, et) == 0))
            return i;
    }
    /* Last resort: unique app_id match, ignore title mismatch. */
    for (int i = 0; i < g_n_ext_toplevels; i++) {
        if (used_ext && used_ext[i]) continue;
        const char *ea = g_ext_toplevels[i].app_id;
        if (app_id && ea && strcmp(app_id, ea) == 0)
            return i;
    }
    return -1;
}

static int
find_wlr_toplevel_for_ext(int ext_idx, const char *used_wlr)
{
    if (ext_idx < 0 || ext_idx >= g_n_ext_toplevels) return -1;
    int pid = g_ext_toplevels[ext_idx].pid;
    const char *app_id = g_ext_toplevels[ext_idx].app_id;
    const char *title = g_ext_toplevels[ext_idx].title;
    if (pid > 0) {
        for (int i = 0; i < g_n_toplevels; i++) {
            if (used_wlr && used_wlr[i]) continue;
            if (g_toplevels[i].pid != pid) continue;
            const char *wt = g_toplevels[i].title;
            if (title && wt && strcmp(title, wt) == 0)
                return i;
        }
        for (int i = 0; i < g_n_toplevels; i++) {
            if (used_wlr && used_wlr[i]) continue;
            if (g_toplevels[i].pid == pid)
                return i;
        }
    }
    for (int i = 0; i < g_n_toplevels; i++) {
        if (used_wlr && used_wlr[i]) continue;
        const char *wa = g_toplevels[i].app_id;
        const char *wt = g_toplevels[i].title;
        if (app_id && wa && strcmp(app_id, wa) == 0 &&
            title && wt && strcmp(title, wt) == 0)
            return i;
    }
    for (int i = 0; i < g_n_toplevels; i++) {
        if (used_wlr && used_wlr[i]) continue;
        const char *wa = g_toplevels[i].app_id;
        const char *wt = g_toplevels[i].title;
        if (app_id && wa && strcmp(app_id, wa) == 0 &&
            (!title || !wt || strcmp(title, wt) == 0))
            return i;
    }
    for (int i = 0; i < g_n_toplevels; i++) {
        if (used_wlr && used_wlr[i]) continue;
        const char *wa = g_toplevels[i].app_id;
        if (app_id && wa && strcmp(app_id, wa) == 0)
            return i;
    }
    return -1;
}

static void ext_toplevel_handle_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h);
static void ext_toplevel_handle_done(void *data, struct ext_foreign_toplevel_handle_v1 *h);
static void ext_toplevel_handle_title(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *title);
static void ext_toplevel_handle_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *app_id);
static void ext_toplevel_handle_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *identifier);

static const struct ext_foreign_toplevel_handle_v1_listener ext_toplevel_handle_listener = {
    .closed = ext_toplevel_handle_closed,
    .done = ext_toplevel_handle_done,
    .title = ext_toplevel_handle_title,
    .app_id = ext_toplevel_handle_app_id,
    .identifier = ext_toplevel_handle_identifier,
};

static void
ext_toplevel_handle_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h)
{
    (void)data;
    int idx = find_ext_toplevel(h);
    if (idx < 0) return;
    int popup_affected = 0;
    if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW) {
        for (int i = 0; i < g_gpopup.n_windows; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (pv && pv->ext_idx == idx) { popup_affected = 1; break; }
        }
    }
    int surv_wlr[MAX_WINDOWS_PER_GROUP];
    int surv_ext[MAX_WINDOWS_PER_GROUP];
    int surv_count = 0;
    double surv_cx = (g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x) +
                     (g_gpopup.animating ? g_gpopup.anim_w : g_gpopup.w) / 2.0;
    int surv_focus = g_gpopup.focus_on_leave_idx >= 0 ? 1 : 0;
    if (popup_affected && g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW &&
        g_gpopup.focus_on_leave_idx < 0) {
        for (int i = 0; i < g_gpopup.n_windows && surv_count < MAX_WINDOWS_PER_GROUP; i++) {
            struct gpopup_preview *pv = g_gpopup.previews[i];
            if (pv && pv->ext_idx == idx) continue;
            surv_wlr[surv_count] = g_gpopup.windows[i];
            surv_ext[surv_count] = pv ? pv->ext_idx : -1;
            surv_count++;
        }
    }
    for (int i = 0; i < MAX_WINDOWS_PER_GROUP; i++) {
        struct gpopup_preview *p = g_gpopup.previews[i];
        if (!p) continue;
        if (p->ext_idx == idx) {
            if (p->frame) { ext_image_copy_capture_frame_v1_destroy(p->frame); p->frame = NULL; }
            if (p->session) { ext_image_copy_capture_session_v1_destroy(p->session); p->session = NULL; }
            p->pending = 0;
            p->failed = 1;
            p->ext_idx = -1;
            p->ext_handle = NULL;
        } else if (p->ext_idx > idx) {
            p->ext_idx--;
        }
    }
    for (int i = 0; i < MAX_TOPLEVELS; i++) {
        struct gpopup_preview *cp = g_preview_cache[i];
        if (!cp) continue;
        if (cp->ext_handle == h) {
            gpopup_preview_destroy(cp);
            g_preview_cache[i] = NULL;
        } else if (cp->ext_idx > idx) {
            cp->ext_idx--;
        }
    }
    ext_foreign_toplevel_handle_v1_destroy(h);
    free(g_ext_toplevels[idx].app_id);
    free(g_ext_toplevels[idx].title);
    for (int j = idx; j < g_n_ext_toplevels - 1; j++)
        g_ext_toplevels[j] = g_ext_toplevels[j + 1];
    g_n_ext_toplevels--;
    if (popup_affected && g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW) {
        if (g_gpopup.focus_on_leave_idx >= 0) {
            gpopup_open_jk_preview();
        } else {
            for (int i = 0; i < surv_count; i++) {
                if (surv_ext[i] > idx) surv_ext[i]--;
            }
            if (surv_count > 0)
                gpopup_fill_preview(surv_count, surv_wlr, surv_ext, surv_cx, surv_focus);
            else
                gpopup_close();
        }
    }
}

static void
ext_toplevel_handle_done(void *data, struct ext_foreign_toplevel_handle_v1 *h)
{
    (void)data;
    /* A new/updated toplevel's properties are complete: capture its
     * preview thumbnail in the background so it is ready before any
     * panel opens. No-op while a live slot capture covers it. */
    {
        int pidx = find_ext_toplevel(h);
        if (pidx >= 0) gpopup_preview_preload_ext(pidx, 0);
    }
    if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW &&
        g_gpopup.focus_on_leave_idx >= 0) {
        int idx = find_ext_toplevel(h);
        int found = 0;
        if (idx >= 0) {
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                if (g_gpopup.previews[i] && g_gpopup.previews[i]->ext_idx == idx) {
                    found = 1;
                    break;
                }
            }
        }
        if (idx >= 0 && !found)
            gpopup_open_jk_preview();
        else
            render_request();
    }
}

static void
ext_toplevel_handle_title(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *title)
{
    (void)data;
    int idx = find_ext_toplevel(h);
    if (idx < 0) return;
    free(g_ext_toplevels[idx].title);
    g_ext_toplevels[idx].title = strdup(title ? title : "");
}

static void
ext_toplevel_handle_app_id(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *app_id)
{
    (void)data;
    int idx = find_ext_toplevel(h);
    if (idx < 0) return;
    free(g_ext_toplevels[idx].app_id);
    g_ext_toplevels[idx].app_id = strdup(app_id ? app_id : "");
}

static void
ext_toplevel_handle_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *identifier)
{
    (void)data;
    int idx = find_ext_toplevel(h);
    if (idx < 0) return;
    g_ext_toplevels[idx].pid = 0;
    if (identifier && strncmp(identifier, "pid-", 4) == 0) {
        long pid = strtol(identifier + 4, NULL, 10);
        if (pid > 0 && pid <= INT_MAX)
            g_ext_toplevels[idx].pid = (int)pid;
    }
}

static void
ext_toplevel_list_handle_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *list,
                                  struct ext_foreign_toplevel_handle_v1 *handle)
{
    (void)data; (void)list;
    if (g_n_ext_toplevels >= MAX_TOPLEVELS) {
        ext_foreign_toplevel_handle_v1_destroy(handle);
        return;
    }
    struct ext_toplevel_entry *e = &g_ext_toplevels[g_n_ext_toplevels++];
    memset(e, 0, sizeof(*e));
    e->handle = handle;
    e->app_id = strdup("");
    e->title = strdup("");
    ext_foreign_toplevel_handle_v1_add_listener(handle, &ext_toplevel_handle_listener, NULL);
}

static void
ext_toplevels_clear(void)
{
    for (int i = 0; i < g_n_ext_toplevels; i++) {
        if (g_ext_toplevels[i].handle)
            ext_foreign_toplevel_handle_v1_destroy(g_ext_toplevels[i].handle);
        free(g_ext_toplevels[i].app_id);
        free(g_ext_toplevels[i].title);
    }
    g_n_ext_toplevels = 0;
}

static void
ext_toplevel_list_handle_finished(void *data, struct ext_foreign_toplevel_list_v1 *list)
{
    (void)data;
    gpopup_previews_clear();
    ext_toplevels_clear();
    ext_foreign_toplevel_list_v1_destroy(list);
    if (g_wl.ext_toplevel_list == list)
        g_wl.ext_toplevel_list = NULL;
}

static const struct ext_foreign_toplevel_list_v1_listener ext_toplevel_list_listener = {
    .toplevel = ext_toplevel_list_handle_toplevel,
    .finished = ext_toplevel_list_handle_finished,
};

static void toplevel_handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title);
static void toplevel_handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id);
static void toplevel_handle_pid(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, int32_t pid);
static void toplevel_handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h);
static void toplevel_handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h);
static void toplevel_handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *state);
static void toplevel_handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct zwlr_foreign_toplevel_handle_v1 *parent);
static void toplevel_handle_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *output);
static void toplevel_handle_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *output);

static const struct zwlr_foreign_toplevel_handle_v1_listener toplevel_handle_listener = {
    .title = toplevel_handle_title,
    .app_id = toplevel_handle_app_id,
    .output_enter = toplevel_handle_output_enter,
    .output_leave = toplevel_handle_output_leave,
    .state = toplevel_handle_state,
    .done = toplevel_handle_done,
    .closed = toplevel_handle_closed,
    .parent = toplevel_handle_parent,
    .pid = toplevel_handle_pid,
};

enum toplevel_string_field {
    TOPLEVEL_STRING_TITLE,
    TOPLEVEL_STRING_APP_ID,
};

static void
toplevel_set_string(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                    const char *str, enum toplevel_string_field field)
{
    (void)data;
    int idx = find_toplevel(h);
    if (idx < 0) return;
    char **dst = field == TOPLEVEL_STRING_TITLE
                     ? &g_toplevels[idx].title
                     : &g_toplevels[idx].app_id;
    free(*dst);
    *dst = strdup(str);
}

static void
toplevel_handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title)
{
    toplevel_set_string(data, h, title, TOPLEVEL_STRING_TITLE);
}

static void
toplevel_handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id)
{
    toplevel_set_string(data, h, app_id, TOPLEVEL_STRING_APP_ID);
}

static void
toplevel_handle_pid(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, int32_t pid)
{
    (void)data;
    int idx = find_toplevel(h);
    if (idx < 0) return;
    g_toplevels[idx].pid = (int)pid;
}

static void
toplevel_handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *state)
{
    (void)data;
    int idx = find_toplevel(h);
    if (idx < 0) return;
    int was = g_toplevels[idx].activated;
    int now = 0;
    int fs = 0;
    uint32_t *s;
    wl_array_for_each(s, state) {
        if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)
            now = 1;
        else if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN)
            fs = 1;
    }
    g_toplevels[idx].activated = now;
    g_toplevels[idx].fullscreen = fs;
    if (now && !was) {
        g_toplevels[idx].focus_seq = ++g_toplevel_focus_seq;
        /* The compositor normally deactivates the old handle too, but keep our
         * own view consistent in case state events arrive out of order. */
        for (int i = 0; i < g_n_toplevels; i++)
            if (i != idx) g_toplevels[i].activated = 0;
        /* Focusing a window dismisses every transient surface: the bar's
         * panels and the jthub overview popup.  The initial state burst
         * arrives before the bar is configured and must not tear down
         * anything. */
        if (g_bar.configured) {
            /* Keep the on-screen keyboard: it has its own toggle. */
            close_all_popups();
            jthub_ctl("quit");
            render_request();
        }
    }
    fs_fullscreen_recompute();
}

static void
toplevel_handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)data;
    int idx = find_toplevel(h);
    if (idx < 0) return;
    if (!g_toplevels[idx].icon && g_toplevels[idx].app_id) {
#ifdef JTLAB_DEBUG
        fprintf(stderr, "[dbg] toplevel app_id=%s title=%s\n",
                g_toplevels[idx].app_id, g_toplevels[idx].title);
#endif
        for (int i = 0; i < g_app.n_apps; i++) {
            if (g_app.apps[i].icon && app_matches_id(&g_app.apps[i],
                                                 g_toplevels[idx].app_id)) {
                g_toplevels[idx].icon = cairo_surface_reference(g_app.apps[i].icon);
                break;
            }
        }
        if (!g_toplevels[idx].icon)
            g_toplevels[idx].icon = icon_load(g_toplevels[idx].app_id);
    }
    toplevel_recalc_layout();
    if (g_gpopup.open && g_gpopup.mode == GPOPUP_PREVIEW) {
        if (g_gpopup.focus_on_leave_idx >= 0) {
            if (g_n_ext_toplevels == 0)
                gpopup_open_jk_preview();
            else
                render_request();
        } else if (g_gpopup.n_windows > 0) {
            int ref = g_gpopup.windows[0];
            const char *ref_app = (ref >= 0 && ref < g_n_toplevels) ? g_toplevels[ref].app_id : NULL;
            const char *new_app = g_toplevels[idx].app_id;
            if (ref_app && new_app && app_match(ref_app, new_app)) {
                int windows[MAX_WINDOWS_PER_GROUP];
                int n = 0;
                for (int i = 0; i < g_n_toplevels && n < MAX_WINDOWS_PER_GROUP; i++) {
                    if (g_toplevels[i].app_id && app_match(g_toplevels[i].app_id, ref_app))
                        windows[n++] = i;
                }
                if (n > 0) {
                    double cx = (g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x) +
                                (g_gpopup.animating ? g_gpopup.anim_w : g_gpopup.w) / 2.0;
                    gpopup_fill_preview(n, windows, NULL, cx, 0);
                }
            }
        }
    }
    render_request();
}

static void
toplevel_remap_popups(int closed_idx, int old_last)
{
    if (g_gpopup.open) {
        if (g_gpopup.mode == GPOPUP_PREVIEW) {
            int needs_rebuild = 0;
            int surv_wlr[MAX_WINDOWS_PER_GROUP];
            int surv_ext[MAX_WINDOWS_PER_GROUP];
            int surv_count = 0;
            double surv_cx = (g_gpopup.animating ? g_gpopup.anim_x : g_gpopup.x) +
                     (g_gpopup.animating ? g_gpopup.anim_w : g_gpopup.w) / 2.0;
            int surv_focus = g_gpopup.focus_on_leave_idx >= 0 ? 1 : 0;
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                int t = g_gpopup.windows[i];
                if (t == closed_idx) {
                    struct gpopup_preview *pv = g_gpopup.previews[i];
                    if (!pv || pv->ext_idx < 0) {
                        needs_rebuild = 1;
                        continue;
                    }
                    g_gpopup.windows[i] = -1;
                } else if (t == old_last) {
                    g_gpopup.windows[i] = closed_idx;
                }
                if (surv_count < MAX_WINDOWS_PER_GROUP) {
                    surv_wlr[surv_count] = g_gpopup.windows[i];
                    surv_ext[surv_count] = g_gpopup.previews[i] ? g_gpopup.previews[i]->ext_idx : -1;
                    surv_count++;
                }
            }
            if (g_gpopup.hover_idx >= g_gpopup.n_windows) g_gpopup.hover_idx = -1;
            if (needs_rebuild) {
                if (g_gpopup.focus_on_leave_idx >= 0) {
                    gpopup_open_jk_preview();
                } else if (surv_count > 0) {
                    gpopup_fill_preview(surv_count, surv_wlr, surv_ext, surv_cx, surv_focus);
                } else {
                    gpopup_close();
                }
                return;
            }
        } else {
            int w = 0;
            for (int i = 0; i < g_gpopup.n_windows; i++) {
                int t = g_gpopup.windows[i];
                if (t == closed_idx) continue;
                if (t == old_last) t = closed_idx;
                if (t >= 0 && t >= g_n_toplevels) { gpopup_close(); return; }
                g_gpopup.windows[w++] = t;
            }
            int old_h = g_gpopup.h;
            g_gpopup.n_windows = w;
            g_gpopup.h = MENU_PADDING * 2 +
                              g_gpopup.n_windows * MENU_ROW_HEIGHT;
            if (g_gpopup.hover_idx >= g_gpopup.n_windows) g_gpopup.hover_idx = -1;
            if (g_gpopup.n_windows == 0) {
                gpopup_close();
            } else if (g_gpopup.h != old_h && g_bar.configured) {
                flyout_update_size(&g_bar);
            }
        }
    }
    if (g_cpop.open) {
        int t = g_cpop.window_idx;
        if (t == closed_idx) {
            cpop_close();
        } else if (t == old_last) {
            g_cpop.window_idx = closed_idx;
        } else if (t >= g_n_toplevels) {
            cpop_close();
        }
    }
}

static void
toplevel_handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)data;
    int idx = find_toplevel(h);
    if (idx < 0) return;
    if (g_toplevels[idx].icon) cairo_surface_destroy(g_toplevels[idx].icon);
    free(g_toplevels[idx].app_id);
    free(g_toplevels[idx].title);
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    int old_last = g_n_toplevels - 1;
    g_toplevels[idx] = g_toplevels[--g_n_toplevels];
    g_pointer.hover_taskbar_idx = -1;  /* groups were rebuilt by the swap */
    toplevel_remap_popups(idx, old_last);
    toplevel_recalc_layout();
    fs_fullscreen_recompute();
    render_request();
}

static void
 toplevel_handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct zwlr_foreign_toplevel_handle_v1 *parent)
{
    (void)data; (void)h; (void)parent;
}

static void
toplevel_handle_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *output)
{
    (void)data; (void)h; (void)output;
}

static void
toplevel_handle_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *output)
{
    (void)data; (void)h; (void)output;
}

static void toplevel_manager_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *mgr, struct zwlr_foreign_toplevel_handle_v1 *h);
static void toplevel_manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *mgr);
static void toplevels_clear(void);

static const struct zwlr_foreign_toplevel_manager_v1_listener toplevel_manager_listener = {
    .toplevel = toplevel_manager_toplevel,
    .finished = toplevel_manager_finished,
};

static void
toplevel_manager_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *mgr, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)data; (void)mgr;
    if (g_n_toplevels >= MAX_TOPLEVELS) {
        /* The compositor handed us a new handle we cannot track — destroy it
         * rather than leaking both the client proxy and the server object. */
        if (h)
            zwlr_foreign_toplevel_handle_v1_destroy(h);
        return;
    }
    int idx = g_n_toplevels++;
    memset(&g_toplevels[idx], 0, sizeof(*g_toplevels));
    g_toplevels[idx].handle = h;
    zwlr_foreign_toplevel_handle_v1_add_listener(h, &toplevel_handle_listener, NULL);
}

static void
toplevel_manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *mgr)
{
    (void)data;
    if (g_wl.toplevel_mgr == mgr) g_wl.toplevel_mgr = NULL;
    zwlr_foreign_toplevel_manager_v1_destroy(mgr);
    toplevels_clear();
}

static void
cleanup(void)
{
    /* Block every size/close helper that checks `configured` or a
     * popup pointer: toplevels_clear() below closes popups, which must
     * not re-destroy the proxies destroyed here. Every destroy below
     * also NULLs its pointer for the same reason. */
    g_bar.configured = 0;
    fs_teardown();
    shot_end();
    wlp_close();
    /* Thumbnails are resident for the session now, so the loader may
     * still be running (or finished with staged pixbufs unconsumed):
     * join it, then release the cache for real at shutdown. */
    if (g_wlp.loader) {
        g_thread_join(g_wlp.loader);
        g_wlp.loader = NULL;
    }
    wlp_free_thumbs();
    transition_cancel(&g_fly_trans);
    transition_cancel(&g_menu_trans);
    transition_cancel(&g_osk_trans);
    osk_key_release();
    if (g_bar.frame_cb) { wl_callback_destroy(g_bar.frame_cb); g_bar.frame_cb = NULL; }
    SURFACE_CLEAR(g_bar.cairo);
    if (g_bar.cr) { cairo_destroy(g_bar.cr); g_bar.cr = NULL; }
    shm_pool_cleanup(&g_bar.pool);
    if (g_bar.fly_ps.frame_cb) { wl_callback_destroy(g_bar.fly_ps.frame_cb); g_bar.fly_ps.frame_cb = NULL; }
    SURFACE_CLEAR(g_bar.fly_ps.cairo);
    if (g_bar.fly_ps.cr) { cairo_destroy(g_bar.fly_ps.cr); g_bar.fly_ps.cr = NULL; }
    shm_pool_cleanup(&g_bar.fly_ps.pool);
    if (g_bar.fly_ps.popup) { xdg_popup_destroy(g_bar.fly_ps.popup); g_bar.fly_ps.popup = NULL; }
    if (g_bar.fly_ps.xdg_surface) { xdg_surface_destroy(g_bar.fly_ps.xdg_surface); g_bar.fly_ps.xdg_surface = NULL; }
    if (g_bar.fly_ps.surface) { wl_surface_destroy(g_bar.fly_ps.surface); g_bar.fly_ps.surface = NULL; }
    if (g_bar.menu_ps.frame_cb) { wl_callback_destroy(g_bar.menu_ps.frame_cb); g_bar.menu_ps.frame_cb = NULL; }
    SURFACE_CLEAR(g_bar.menu_ps.cairo);
    if (g_bar.menu_ps.cr) { cairo_destroy(g_bar.menu_ps.cr); g_bar.menu_ps.cr = NULL; }
    /* The cairo surfaces point into the pool's mmap — drop them first. */
    shm_pool_cleanup(&g_bar.menu_ps.pool);
    if (g_bar.menu_ps.popup) { xdg_popup_destroy(g_bar.menu_ps.popup); g_bar.menu_ps.popup = NULL; }
    if (g_bar.menu_ps.xdg_surface) { xdg_surface_destroy(g_bar.menu_ps.xdg_surface); g_bar.menu_ps.xdg_surface = NULL; }
    if (g_bar.menu_ps.surface) { wl_surface_destroy(g_bar.menu_ps.surface); g_bar.menu_ps.surface = NULL; }
    if (g_bar.osk_ps.frame_cb) { wl_callback_destroy(g_bar.osk_ps.frame_cb); g_bar.osk_ps.frame_cb = NULL; }
    SURFACE_CLEAR(g_bar.osk_ps.cairo);
    if (g_bar.osk_ps.cr) { cairo_destroy(g_bar.osk_ps.cr); g_bar.osk_ps.cr = NULL; }
    shm_pool_cleanup(&g_bar.osk_ps.pool);
    if (g_bar.osk_ps.popup) { xdg_popup_destroy(g_bar.osk_ps.popup); g_bar.osk_ps.popup = NULL; }
    if (g_bar.osk_ps.xdg_surface) { xdg_surface_destroy(g_bar.osk_ps.xdg_surface); g_bar.osk_ps.xdg_surface = NULL; }
    if (g_bar.osk_ps.surface) { wl_surface_destroy(g_bar.osk_ps.surface); g_bar.osk_ps.surface = NULL; }
    if (g_bar.layer_surface) { zwlr_layer_surface_v1_destroy(g_bar.layer_surface); g_bar.layer_surface = NULL; }
    if (g_bar.surface) { wl_surface_destroy(g_bar.surface); g_bar.surface = NULL; }
    output_bg_surface_destroy_all();
    SURFACE_CLEAR(g_wlp.wall_image);
    if (g_wl.xdg_wm_base) xdg_wm_base_destroy(g_wl.xdg_wm_base);
    if (g_wl.layer_shell) zwlr_layer_shell_v1_destroy(g_wl.layer_shell);
    if (g_wl.vk) zwp_virtual_keyboard_v1_destroy(g_wl.vk);
    if (g_wl.vk_mgr) zwp_virtual_keyboard_manager_v1_destroy(g_wl.vk_mgr);
    if (g_wl.screencopy_mgr) zwlr_screencopy_manager_v1_destroy(g_wl.screencopy_mgr);
    gpopup_previews_clear();
    ext_toplevels_clear();
    if (g_wl.ext_capture_mgr) ext_image_copy_capture_manager_v1_destroy(g_wl.ext_capture_mgr);
    if (g_wl.ext_toplevel_capture_mgr) ext_foreign_toplevel_image_capture_source_manager_v1_destroy(g_wl.ext_toplevel_capture_mgr);
    if (g_wl.ext_toplevel_list) ext_foreign_toplevel_list_v1_destroy(g_wl.ext_toplevel_list);
    toplevels_clear();
    if (g_wl.toplevel_mgr) zwlr_foreign_toplevel_manager_v1_destroy(g_wl.toplevel_mgr);
    if (g_pointer.pointer) wl_pointer_destroy(g_pointer.pointer);
    if (g_wl.keyboard) wl_keyboard_destroy(g_wl.keyboard);
    dnd_cleanup();
    if (g_wl.seat) wl_seat_destroy(g_wl.seat);
    if (g_wl.shm) wl_shm_destroy(g_wl.shm);
    if (g_wl.compositor) wl_compositor_destroy(g_wl.compositor);
    gamma_cleanup();
    if (g_wl.registry) wl_registry_destroy(g_wl.registry);
}

static void
toplevels_clear(void)
{
    for (int i = 0; i < g_n_toplevels; i++) {
        if (g_toplevels[i].handle)
            zwlr_foreign_toplevel_handle_v1_destroy(g_toplevels[i].handle);
        if (g_toplevels[i].icon) cairo_surface_destroy(g_toplevels[i].icon);
        free(g_toplevels[i].app_id);
        free(g_toplevels[i].title);
    }
    g_n_toplevels = 0;
    fs_fullscreen_recompute();
    gpopup_close();
    cpop_close();
    toplevel_recalc_layout();
}

static void
xdg_wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener = {
    .ping = xdg_wm_base_ping,
};

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
                const char *interface, uint32_t version)
{
    (void)data;
    /* Each singleton global is bound at most once. A compositor that (malformed
     * or otherwise) re-advertises an already-bound global must not cause us to
     * overwrite the proxy: that leaks the old one and, for listener-bearing
     * globals, leaves its listener firing into state we no longer associate
     * with it. global_remove() sets these fields to NULL before any re-advertisement. */
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        if (g_wl.compositor) return;
        uint32_t v = version < 4 ? version : 4;
        g_wl.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
        g_wl.compositor_name = name;
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        if (g_wl.shm) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.shm = wl_registry_bind(reg, name, &wl_shm_interface, v);
        g_wl.shm_name = name;
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        if (g_wl.seat) return;
        uint32_t v = version < 5 ? version : 5;
        g_wl.seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        g_wl.seat_name = name;
        /* The listener must be in place before the seat's capabilities event
         * is dispatched -- it is what creates the wl_pointer, and the event
         * can arrive as early as the roundtrip that flushes this bind. */
        if (g_wl.seat) {
            wl_seat_add_listener(g_wl.seat, &seat_listener, NULL);
            /* A replacement seat needs a fresh wl_data_device; the manager
             * global survives seat removal now (see dnd_cleanup_seat()). */
            dnd_init();
        }
    } else if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
        if (g_wl.data_device_mgr) return;
        uint32_t v = version < 3 ? version : 3;
        g_wl.data_device_mgr =
            wl_registry_bind(reg, name, &wl_data_device_manager_interface, v);
        g_wl.data_device_mgr_name = name;
        /* The seat may have been advertised first; complete DnD setup now. */
        dnd_init();
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        if (g_wl.layer_shell) return;
        uint32_t v = version < 3 ? version : 3;
        g_wl.layer_shell_version = v;
        g_wl.layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, v);
        g_wl.layer_shell_name = name;
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        if (g_wl.xdg_wm_base) return;
        uint32_t v = version < XDG_POPUP_REPOSITION_SINCE_VERSION
                         ? version : XDG_POPUP_REPOSITION_SINCE_VERSION;
        g_wl.xdg_wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
        g_wl.xdg_wm_base_name = name;
        if (g_wl.xdg_wm_base)
            xdg_wm_base_add_listener(g_wl.xdg_wm_base, &xdg_wm_base_listener, NULL);
    } else if (strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
        if (g_wl.toplevel_mgr) return;
        uint32_t v = version < 4 ? version : 4;
        g_wl.toplevel_mgr = wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface, v);
        g_wl.toplevel_mgr_name = name;
        if (g_wl.toplevel_mgr)
            zwlr_foreign_toplevel_manager_v1_add_listener(g_wl.toplevel_mgr, &toplevel_manager_listener, NULL);
    }
    else if (strcmp(interface, ext_workspace_manager_v1_interface.name) == 0) {
        if (g_wl.ext_ws_mgr) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.ext_ws_mgr = wl_registry_bind(reg, name, &ext_workspace_manager_v1_interface, v);
        g_wl.ext_ws_mgr_name = name;
        if (g_wl.ext_ws_mgr)
            ext_workspace_manager_v1_add_listener(g_wl.ext_ws_mgr, &ws_mgr_listener, NULL);
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        output_add(reg, name, version);
    } else if (strcmp(interface, zwlr_gamma_control_manager_v1_interface.name) == 0) {
        if (g_wl.gamma_mgr) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.gamma_mgr = wl_registry_bind(reg, name, &zwlr_gamma_control_manager_v1_interface, v);
        g_wl.gamma_mgr_name = name;
        output_gamma_create_all();
    } else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        if (g_wl.screencopy_mgr) return;
        /* Version 1 keeps the shm buffer event unconditional; newer versions
         * may advertise dmabuf formats first, which this client cannot use. */
        g_wl.screencopy_mgr = wl_registry_bind(reg, name,
            &zwlr_screencopy_manager_v1_interface, 1);
        g_wl.screencopy_mgr_name = name;
    } else if (strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
        if (g_wl.ext_capture_mgr) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.ext_capture_mgr = wl_registry_bind(reg, name,
            &ext_image_copy_capture_manager_v1_interface, v);
        g_wl.ext_capture_mgr_name = name;
    } else if (strcmp(interface, ext_foreign_toplevel_image_capture_source_manager_v1_interface.name) == 0) {
        if (g_wl.ext_toplevel_capture_mgr) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.ext_toplevel_capture_mgr = wl_registry_bind(reg, name,
            &ext_foreign_toplevel_image_capture_source_manager_v1_interface, v);
        g_wl.ext_toplevel_capture_mgr_name = name;
    } else if (strcmp(interface, ext_foreign_toplevel_list_v1_interface.name) == 0) {
        if (g_wl.ext_toplevel_list) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.ext_toplevel_list = wl_registry_bind(reg, name,
            &ext_foreign_toplevel_list_v1_interface, v);
        g_wl.ext_toplevel_list_name = name;
        ext_foreign_toplevel_list_v1_add_listener(g_wl.ext_toplevel_list,
            &ext_toplevel_list_listener, NULL);
    } else if (strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        if (g_wl.vk_mgr) return;
        uint32_t v = version < 1 ? version : 1;
        g_wl.vk_mgr = wl_registry_bind(reg, name,
            &zwp_virtual_keyboard_manager_v1_interface, v);
        g_wl.vk_mgr_name = name;
    }
}

static void
registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg;
    if (g_wl.compositor && g_wl.compositor_name == name) {
        wl_compositor_destroy(g_wl.compositor);
        g_wl.compositor = NULL;
    } else if (g_wl.shm && g_wl.shm_name == name) {
        wl_shm_destroy(g_wl.shm);
        g_wl.shm = NULL;
    } else if (g_wl.seat && g_wl.seat_name == name) {
        dnd_cleanup_seat();     /* keep the manager for a replacement seat */
        if (g_wl.vk) {
            zwp_virtual_keyboard_v1_destroy(g_wl.vk);
            g_wl.vk = NULL;
        }
        /* Children must go before their seat, and g_wl.keyboard must be NULL
         * or a replacement seat will never get a keyboard of its own. */
        if (g_pointer.pointer) {
            wl_pointer_destroy(g_pointer.pointer);
            g_pointer.pointer = NULL;
        }
        if (g_wl.keyboard) {
            wl_keyboard_destroy(g_wl.keyboard);
            g_wl.keyboard = NULL;
        }
        wl_seat_destroy(g_wl.seat);
        g_wl.seat = NULL;
    } else if (g_wl.data_device_mgr && g_wl.data_device_mgr_name == name) {
        dnd_cleanup_mgr();
    } else if (g_wl.layer_shell && g_wl.layer_shell_name == name) {
        zwlr_layer_shell_v1_destroy(g_wl.layer_shell);
        g_wl.layer_shell = NULL;
    } else if (g_wl.xdg_wm_base && g_wl.xdg_wm_base_name == name) {
        close_all_popups_full();
        /* The close helpers above may only start an ease-out transition; the
         * xdg_surfaces have to be gone before the factory that created them. */
        menu_surface_destroy(&g_bar);
        flyout_surface_destroy(&g_bar);
        osk_surface_destroy(&g_bar);
        xdg_wm_base_destroy(g_wl.xdg_wm_base);
        g_wl.xdg_wm_base = NULL;
    } else if (g_wl.toplevel_mgr && g_wl.toplevel_mgr_name == name) {
        zwlr_foreign_toplevel_manager_v1_destroy(g_wl.toplevel_mgr);
        g_wl.toplevel_mgr = NULL;
        toplevels_clear();
    } else if (g_wl.ext_ws_mgr && g_wl.ext_ws_mgr_name == name) {
        for (int i = 0; i < g_ws.ws_proxies_n; i++) {
            if (g_ws_proxies[i].handle) {
                workspaces_clear_cached_handle(g_ws_proxies[i].handle);
                ext_workspace_handle_v1_destroy(g_ws_proxies[i].handle);
                g_ws_proxies[i].handle = NULL;
            }
        }
        ext_workspace_manager_v1_destroy(g_wl.ext_ws_mgr);
        g_wl.ext_ws_mgr = NULL;
        g_ws.ws_proxies_n = 0;
        workspaces_placeholder_init();
    } else if (g_wl.gamma_mgr && g_wl.gamma_mgr_name == name) {
        /* Controls created by the manager stay valid; only the manager goes. */
        zwlr_gamma_control_manager_v1_destroy(g_wl.gamma_mgr);
        g_wl.gamma_mgr = NULL;
    } else if (g_wl.screencopy_mgr && g_wl.screencopy_mgr_name == name) {
        zwlr_screencopy_manager_v1_destroy(g_wl.screencopy_mgr);
        g_wl.screencopy_mgr = NULL;
    } else if (g_wl.ext_capture_mgr && g_wl.ext_capture_mgr_name == name) {
        gpopup_previews_clear();
        ext_image_copy_capture_manager_v1_destroy(g_wl.ext_capture_mgr);
        g_wl.ext_capture_mgr = NULL;
    } else if (g_wl.ext_toplevel_capture_mgr && g_wl.ext_toplevel_capture_mgr_name == name) {
        ext_foreign_toplevel_image_capture_source_manager_v1_destroy(g_wl.ext_toplevel_capture_mgr);
        g_wl.ext_toplevel_capture_mgr = NULL;
    } else if (g_wl.ext_toplevel_list && g_wl.ext_toplevel_list_name == name) {
        gpopup_previews_clear();
        ext_toplevels_clear();
        ext_foreign_toplevel_list_v1_destroy(g_wl.ext_toplevel_list);
        g_wl.ext_toplevel_list = NULL;
    } else if (g_wl.vk_mgr && g_wl.vk_mgr_name == name) {
        if (g_wl.vk) {
            zwp_virtual_keyboard_v1_destroy(g_wl.vk);
            g_wl.vk = NULL;
        }
        zwp_virtual_keyboard_manager_v1_destroy(g_wl.vk_mgr);
        g_wl.vk_mgr = NULL;
    }
    output_remove(name);
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void handle_signal(int sig) { (void)sig; g_app.running = 0; }

static void
handle_crash(int sig)
{
    /* Only async-signal-safe calls here: write(2), signal(), raise().
     * backtrace()/backtrace_symbols_fd() can allocate and take loader
     * locks, so on a fault taken under those locks they deadlock instead
     * of dying; a core dump plus gdb gives the same diagnostics safely. */
    static const char msg[] = "jtlab: fatal signal\n";
    if (write(2, msg, sizeof(msg) - 1) < 0) { /* ignore */ }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void
init_signals(void)
{
    signal(SIGCHLD, SIG_IGN);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGSEGV, handle_crash);
    signal(SIGBUS, handle_crash);
    signal(SIGABRT, handle_crash);
}

static void
state_init(void)
{
    memset(&g_bar, 0, sizeof(g_bar));
    g_bar.pool.fd = -1;
    g_bar.fly_ps.pool.fd = -1;
    g_bar.menu_ps.pool.fd = -1;
    g_bar.osk_ps.pool.fd = -1;
    g_bar.fs_strip_pool.fd = -1;
    g_bar.scale = 1;
    g_pw.retry_delay_ms = 250;
    g_pointer.hover_menu_idx = -1;
    g_pointer.hover_ctx_idx = -1;
    g_pointer.hover_pinned_idx = -1;
    g_pointer.hover_taskbar_idx = -1;
    g_npop.hover_radio = -1;
}

static void
services_init(void)
{
    apps_scan();
    apps_load_icons();
    apps_watch_init();
    pinned_load();
    mid_pinned_load();
    net_update();
    audio_update();
    pw_connect();
    tray_init();
    sys_init();
    /* After tray_init(), so the system-bus radio calls land on the main
     * context that the main loop actually iterates. */
    radio_init();
    /* Preload the wallpaper browser's list and thumbnails in the
     * background and keep them resident, so opening the picker never
     * has to scan or decode on the spot. */
    wlp_preload();
    /* Shape every restored notification's text now (tray_init loaded
     * the store), so the panel opens on already-shaped layouts. */
    notif_layouts_warm_all();
    /* Shape every app's menu-row label now (icons were already loaded
     * above), so the menu opens on already-shaped layouts too. */
    menu_name_layouts_warm_all();
    /* After tray_init(), so the SoupSession lands on the main context that the
     * main loop actually iterates. */
    wx_maybe_refresh();
}

static int
wayland_init(void)
{
    g_wl.display = wl_display_connect(NULL);
    if (!g_wl.display) {
#ifdef JTLAB_DEBUG
        fprintf(stderr, "jtlab: cannot connect to wayland display\n");
#endif
        return 0;
    }

    g_wl.registry = wl_display_get_registry(g_wl.display);
    wl_registry_add_listener(g_wl.registry, &registry_listener, NULL);
    wl_display_roundtrip(g_wl.display);

    /* Second roundtrip so the gamma_size events for the controls created above
     * have landed before blue_load() applies the saved filter state. */
    wl_display_roundtrip(g_wl.display);

    dnd_init();

    if (!g_wl.compositor || !g_wl.shm || !g_wl.layer_shell) {
#ifdef JTLAB_DEBUG
        fprintf(stderr, "jtlab: missing wayland globals\n");
#endif
        return 0;
    }

    /* Outputs may have been advertised before the layer shell was bound, so
     * the background surfaces could not be made in output_add(); do it now. */
    output_bg_surface_create_all();

    if (!g_wl.gamma_mgr) {
#ifdef JTLAB_DEBUG
        fprintf(stderr, "jtlab: compositor lacks wlr-gamma-control; night light disabled\n");
#endif
    }

    if (!g_wl.ext_ws_mgr)
        workspaces_placeholder_init();

    return 1;
}

static void
bar_init(void)
{
    struct wl_surface *surf = wl_compositor_create_surface(g_wl.compositor);
    if (!surf) return;
    g_bar.surface = surf;

    struct zwlr_layer_surface_v1 *ls =
        zwlr_layer_shell_v1_get_layer_surface(g_wl.layer_shell, surf, NULL,
            ZWLR_LAYER_SHELL_V1_LAYER_TOP, "jtlab");
    g_bar.layer_surface = ls;
    if (!ls) return;
    zwlr_layer_surface_v1_add_listener(ls, &bar_layer_listener, NULL);

    uint32_t anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                      ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                      ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;

    zwlr_layer_surface_v1_set_anchor(ls, anchor);
    zwlr_layer_surface_v1_set_size(ls, 0, BAR_HEIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, BAR_HEIGHT);
    zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(surf);
}

static void
poll_init(void)
{
    /* These fds are the bar's heartbeat: failing here silently (EMFILE
     * after services_init opened many fds) froze the loop with no trace.
     * The epoll instance is fatal; a missing timerfd only degrades the
     * clock/sys ticks, so those are logged and skipped instead. */
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        fprintf(stderr, "jtlab: epoll_create1: %s\n", strerror(errno));
        exit(1);
    }
    int wl_fd = wl_display_get_fd(g_wl.display);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = wl_fd };
    if (wl_fd >= 0 && epoll_ctl(epoll_fd, EPOLL_CTL_ADD, wl_fd, &ev) < 0)
        fprintf(stderr, "jtlab: epoll add wl_display: %s\n", strerror(errno));

    int clockfd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    if (clockfd < 0) {
        fprintf(stderr, "jtlab: timerfd_create(clock): %s\n", strerror(errno));
    } else {
        ev = (struct epoll_event){ .events = EPOLLIN, .data.fd = clockfd };
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, clockfd, &ev) < 0)
            fprintf(stderr, "jtlab: epoll add clock: %s\n", strerror(errno));
    }

    int sysfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (sysfd < 0) {
        fprintf(stderr, "jtlab: timerfd_create(sys): %s\n", strerror(errno));
    } else {
        struct itimerspec its = {
            .it_interval = { .tv_sec = 2 },
            .it_value    = { .tv_sec = 2 },
        };
        if (timerfd_settime(sysfd, 0, &its, NULL) < 0)
            fprintf(stderr, "jtlab: timerfd_settime(sys): %s\n", strerror(errno));
        ev = (struct epoll_event){ .events = EPOLLIN, .data.fd = sysfd };
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sysfd, &ev) < 0)
            fprintf(stderr, "jtlab: epoll add sys: %s\n", strerror(errno));
    }

    if (g_app.apps_fd >= 0) {
        ev = (struct epoll_event){ .events = EPOLLIN, .data.fd = g_app.apps_fd };
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, g_app.apps_fd, &ev) < 0)
            fprintf(stderr, "jtlab: epoll add apps: %s\n", strerror(errno));
    }

    g_sni.main_epoll_fd = epoll_fd;
    g_sni.wl_fd = wl_fd;
    g_sni.clock_fd = clockfd;
    g_box.sys_fd = sysfd;
    time_now(g_box.time_str, sizeof(g_box.time_str));
    clock_rearm();
    g_main_context_set_poll_func(g_sni.glib_ctx, glib_epoll_poll);
}

static void
main_loop(void)
{
    while (g_app.running) {
        /* Drain Wayland before deciding what to draw. On startup the layer
         * configure is already queued here, so dispatching it first commits
         * the first buffer in this pass instead of after a blocking poll
         * cycle. Events read by glib_epoll_poll() during the previous
         * iteration are handled here too. */
        wl_display_dispatch_pending(g_wl.display);
        if (!g_app.running)
            break;

        if (g_bar.needs_render && g_bar.configured && !g_bar.frame_pending) {
            bar_render(&g_bar);
            g_bar.needs_render = 0;
            g_bar.anim_clock = 0;
        }
        /* A frame callback still pending from the resting frame must not
         * gate repaints forever once the opening animation has finished. */
        if (g_bar.fly_ps.needs_render)
            surf_frame_recover(&g_bar.fly_ps.frame_cb, &g_bar.fly_ps.frame_pending,
                               &g_bar.fly_ps.frame_since_us);
        if (g_bar.fly_ps.needs_render && g_bar.fly_ps.surf_configured &&
            !g_bar.fly_ps.frame_pending) {
            /* Clear before rendering so a repaint requested *during* the
             * draw (e.g. wallpaper thumbnails still streaming in) survives
             * into the next iteration instead of being wiped here. */
            g_bar.fly_ps.needs_render = 0;
            flyout_surface_render(&g_bar);
        }
        if (g_bar.menu_ps.needs_render)
            surf_frame_recover(&g_bar.menu_ps.frame_cb, &g_bar.menu_ps.frame_pending,
                               &g_bar.menu_ps.frame_since_us);
        if (g_bar.menu_ps.needs_render && g_bar.menu_ps.surf_configured &&
            !g_bar.menu_ps.frame_pending) {
            menu_surface_render(&g_bar);
            g_bar.menu_ps.needs_render = 0;
        }
        if (g_bar.osk_ps.needs_render && g_bar.osk_ps.surf_configured &&
            !g_bar.osk_ps.frame_pending) {
            osk_surface_render(&g_bar);
            g_bar.osk_ps.needs_render = 0;
        }
        /* Keep a mapped popup's frame clock alive after its opening
         * animation ends, the same way bar_anim_frame() below does for
         * running animations: a one-pixel damage commit (no repaint)
         * whenever the last callback has been delivered. Without this
         * the loop parks with the surface's callback left pending and
         * hover/live-preview repaints never draw. */
        if (g_bar.fly_ps.popup && g_bar.fly_ps.surf_configured &&
            (g_bar.fly_ps.pool.buffer || g_bar.fly_ps.pool.buffer2) &&
            !g_bar.fly_ps.frame_pending)
            surf_frame_pulse(g_bar.fly_ps.surface, &g_bar.fly_ps.frame_cb,
                             &g_bar.fly_ps.frame_pending,
                             &g_bar.fly_ps.frame_since_us,
                             &popup_frame_listener, &g_bar.fly_ps);
        if (g_bar.menu_ps.popup && g_bar.menu_ps.surf_configured &&
            (g_bar.menu_ps.pool.buffer || g_bar.menu_ps.pool.buffer2) &&
            !g_bar.menu_ps.frame_pending)
            surf_frame_pulse(g_bar.menu_ps.surface, &g_bar.menu_ps.frame_cb,
                             &g_bar.menu_ps.frame_pending,
                             &g_bar.menu_ps.frame_since_us,
                             &popup_frame_listener, &g_bar.menu_ps);
        /* Fallback frame clock: animations are ticked by every surface's
         * own frame callback, so while a flyout/menu/keyboard surface has
         * a callback in flight it drives the clock itself and the bar
         * must not commit a second time per vsync just to duplicate it.
         * Only when no popup surface has a callback pending (suppressed
         * tail frames, lingering anims with no surface up) does the
         * stationary bar commit a one-pixel damage to keep callbacks
         * coming -- its pixels are unchanged and not repainted. */
        if (g_bar.anim_clock && g_bar.configured && !g_bar.frame_pending &&
            !g_bar.fly_ps.frame_pending && !g_bar.menu_ps.frame_pending &&
            !g_bar.osk_ps.frame_pending) {
            bar_anim_frame(&g_bar);
            g_bar.anim_clock = 0;
        }
        /* Normally glib_epoll_poll() flushes before it waits. Flush here as
         * well so a ready GLib source can't defer this commit by an iteration. */
        wl_display_flush(g_wl.display);

        g_main_context_iteration(g_sni.glib_ctx, TRUE);

        uint32_t perr_code = 0, perr_obj = 0;
        const struct wl_interface *perr_iface = NULL;
        perr_code = wl_display_get_protocol_error(g_wl.display, &perr_iface,
                                                  &perr_obj);
        int err = wl_display_get_error(g_wl.display);
        if (perr_code || err) {
            if (perr_code) {
#ifdef JTLAB_DEBUG
                fprintf(stderr,
                        "jtlab: fatal protocol error %u on %s (object %u)\n",
                        perr_code, perr_iface ? perr_iface->name : "unknown",
                        perr_obj);
#endif
            } else {
#ifdef JTLAB_DEBUG
                fprintf(stderr, "jtlab: wayland connection lost: %s\n",
                        strerror(err));
#endif
            }
            g_app.running = 0;
        }
    }
}

static void ctl_teardown(void);

static void
teardown(void)
{
    /* Cancel every GLib timeout source before ctl_teardown() drains the
     * context: a due source firing during that drain would act on state
     * that is about to be torn down (hover tips creating surfaces, OSK
     * repeat sending keys, DnD activating, fs-hide demoting). */
    rainbow_set(0);
    anim_watchdog_stop();
    /* Cancel the radio calls and drop their subscriptions before the
     * GLib context is drained below / popped by tray_shutdown(). */
    radio_shutdown();
    fs_hide_cancel();
    dnd_timer_cancel();
    osk_key_release();
    hover_delay_clear(&g_pmenu.tip);
    hover_delay_clear(&g_bar_app_tip);
    ctl_teardown();
    cleanup();
    close(g_sni.clock_fd);
    close(g_box.sys_fd);
    if (g_app.apps_fd >= 0) close(g_app.apps_fd);
    close(g_sni.main_epoll_fd);
    if (g_wl.display) {
        wl_display_disconnect(g_wl.display);
        g_wl.display = NULL;
    }

    apps_free();
    pinned_free();
    pw_shutdown();
    art_clear();
    if (g_avatar) {
        cairo_surface_destroy(g_avatar);
        g_avatar = NULL;
    }
    if (g_icon_fallback) {
        cairo_surface_destroy(g_icon_fallback);
        g_icon_fallback = NULL;
    }
    notif_layouts_drop_all();
    pango_cache_shutdown();
    g_clear_object(&g_wx.session);
    if (g_sys.props_sig)
        g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_sys.props_sig);
    if (g_sys.owner_sig)
        g_dbus_connection_signal_unsubscribe(g_sni.dbus_conn, g_sys.owner_sig);
    tray_shutdown();
}

static void
ctl_path(char *buf, size_t n)
{
    const char *rt = g_getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(buf, n, "%s/jtlab-ctl.sock", rt);
}

static void
menu_toggle_ctl(void)
{
    if (g_bar.menu_open)
        menu_close(&g_bar);
    else
        menu_open(&g_bar);
    render_request();
}

/* Re-read ~/.config/jt/profile.config after jtsettings writes it. Weather
 * data is dropped only when the location actually changed; a unit switch is
 * applied at draw time, and a new photo/zoom invalidates the cached avatar. */
static void
profile_config_reload(void)
{
    char old_city[sizeof(g_profile.city)];
    char old_photo[sizeof(g_profile.photo)];
    int old_coords = g_profile.has_coords;
    double old_lat = g_profile.lat, old_lon = g_profile.lon;
    double old_zoom = g_profile.zoom;
    int old_fahrenheit = g_profile.fahrenheit;
    snprintf(old_city, sizeof(old_city), "%s", g_profile.city);
    snprintf(old_photo, sizeof(old_photo), "%s", g_profile.photo);

    profile_config_load();

    int place_changed = strcmp(old_city, g_profile.city) != 0 ||
                        old_coords != g_profile.has_coords ||
                        (g_profile.has_coords &&
                         (fabs(old_lat - g_profile.lat) > 0.000001 ||
                          fabs(old_lon - g_profile.lon) > 0.000001));
    int photo_changed = strcmp(old_photo, g_profile.photo) != 0;
    int zoom_changed = fabs(old_zoom - g_profile.zoom) > 0.0001;

    if (place_changed) {
        /* In-flight replies carry the old generation and are ignored. */
        g_wx.generation++;
        g_wx.pending = 0;
        g_wx.have = 0;
        g_wx.n_days = 0;
        g_wx.fetched = 0;
        g_wx.retry_at = 0;
        g_wx.have_loc = g_profile.has_coords ? 1 : 0;
        g_wx.lat = g_profile.lat;
        g_wx.lon = g_profile.lon;
        snprintf(g_wx.place, sizeof(g_wx.place), "%s", g_profile.city);
    }
    if (photo_changed) {
        if (g_avatar)
            cairo_surface_destroy(g_avatar);
        g_avatar = NULL;
        g_avatar_tried = 0;
    }
    if (place_changed || photo_changed || zoom_changed ||
        old_fahrenheit != g_profile.fahrenheit)
        render_request();
}

/* Re-read the shared interface font after jtsettings writes it. Every Pango
 * description and measured width bakes in the family, so bump the cache
 * generation and drop the shared context/layout before repainting. */
static void
fonts_reload(void)
{
    char old[sizeof(g_font_family)];
    snprintf(old, sizeof(old), "%s", g_font_family);

    fonts_config_load();
    if (strcmp(old, g_font_family) == 0)
        return;

    g_font_gen++;
    /* Cached row layouts belong to the context being dropped; the bumped
     * generation would rebuild them lazily anyway, but free them now so
     * nothing outlives the context. */
    notif_layouts_drop_all();
    pango_cache_shutdown();
    render_request();
}

/* Each pending control-socket read owns its connection ref, buffer and a
 * cancellable in one heap context. Tracking them lets ctl_teardown() cancel
 * and drain outstanding reads instead of leaving GIO callbacks to fire after
 * the bar state has been torn down (or leaking the conn ref and buffer when
 * the process exits with a read still in flight). */
struct ctl_read_ctx {
    GSocketConnection *conn;
    char *buf;
    GCancellable *cancel;
};
static GList *g_ctl_pending;
static int g_ctl_stopping;

static void
ctl_read_ctx_free(struct ctl_read_ctx *ctx)
{
    g_ctl_pending = g_list_remove(g_ctl_pending, ctx);
    g_object_unref(ctx->conn);
    g_object_unref(ctx->cancel);
    g_free(ctx->buf);
    g_free(ctx);
}

static void
ctl_read_buf_done(GObject *src, GAsyncResult *res, gpointer data)
{
    struct ctl_read_ctx *ctx = data;
    GError *err = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, &err);
    if (n > 0 && !g_ctl_stopping) {
        ctx->buf[n] = '\0';
        /* ctl clients terminate commands with a newline. Strip it before
         * comparing whole arguments such as "rainbow on/off". */
        char *nl = strpbrk(ctx->buf, "\r\n");
        if (nl)
            *nl = '\0';
        if (g_str_has_prefix(ctx->buf, "menu"))
            menu_toggle_ctl();
        else if (g_str_has_prefix(ctx->buf, "screenshot"))
            shot_begin();
        else if (g_str_has_prefix(ctx->buf, "reload")) {
            profile_config_reload();
            icon_theme_reload();
        } else if (g_str_has_prefix(ctx->buf, "fonts"))
            fonts_reload();
        else if (g_str_has_prefix(ctx->buf, "next"))
            gpopup_select_next();
        else if (g_str_has_prefix(ctx->buf, "previous"))
            gpopup_select_prev();
        else if (g_str_has_prefix(ctx->buf, "focus"))
            gpopup_activate_selected();
        else if (g_str_has_prefix(ctx->buf, "layout")) {
            const char *arg = ctx->buf + 6;
            while (*arg == ' ' || *arg == '\t' || *arg == '\r' || *arg == '\n')
                arg++;
            if (!strcmp(arg, "tiling")) {
                if (!g_layout.tiling) {
                    g_layout.tiling = 1;
                    render_request();
                }
            } else if (!strcmp(arg, "floating")) {
                if (g_layout.tiling) {
                    g_layout.tiling = 0;
                    render_request();
                }
            } else if (!strcmp(arg, "toggle")) {
                g_layout.tiling = !g_layout.tiling;
                render_request();
            }
        }
        else if (g_str_has_prefix(ctx->buf, "rainbow")) {
            const char *arg = ctx->buf + 7;
            while (*arg == ' ' || *arg == '\t' || *arg == '\r' || *arg == '\n')
                arg++;
            int on = !rainbow_timer_id;
            if (*arg) {
                if (!strcmp(arg, "off"))
                    on = 0;
                else if (!strcmp(arg, "toggle"))
                    on = !rainbow_timer_id;
                else if (strcmp(arg, "on"))
                    on = -1;
            }
            if (on >= 0) {
                rainbow_set(on);
                theme_broadcast_rainbow(on);
                /* On off, rainbow_set() has re-picked the current wallpaper
                 * accent. Push that concrete colour out through the wallpaper
                 * client list (jtsettings excluded) so every client ends on
                 * the exact same accent instead of just stopping its cycle. */
                if (!on)
                    theme_send_wallpaper_accent(0);
            }
        }
        else if (!strncmp(ctx->buf, "wallpaper", 9) &&
                 (ctx->buf[9] == ' ' || ctx->buf[9] == '\0')) {
            const char *path = ctx->buf + 9;
            while (*path == ' ' || *path == '\t') path++;
            /* Ignore a missing/unreadable file instead of blanking the screen;
             * the same bounds as the wallpaper picker apply here. */
            if (*path && strlen(path) < sizeof(g_wlp.cur_wallpaper) &&
                access(path, R_OK) == 0)
                wlp_set_wallpaper_user(path);
        }
        else if (g_str_has_prefix(ctx->buf, "quit"))
            g_app.running = 0;
    }
    g_clear_error(&err);
    ctl_read_ctx_free(ctx);
}

static gboolean
ctl_incoming(GSocketService *service, GSocketConnection *conn,
             GObject *source_object, gpointer user_data)
{
    (void)service; (void)source_object; (void)user_data;
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
    struct ctl_read_ctx *ctx = g_new0(struct ctl_read_ctx, 1);
    ctx->conn = g_object_ref(conn);
    /* Room for a "wallpaper <path>" command; g_wlp.cur_wallpaper is 512. */
    ctx->buf = g_malloc(1024);
    ctx->cancel = g_cancellable_new();
    g_ctl_pending = g_list_prepend(g_ctl_pending, ctx);
    g_input_stream_read_async(in, ctx->buf, 1023, G_PRIORITY_DEFAULT,
                              ctx->cancel, ctl_read_buf_done, ctx);
    return TRUE;
}

static void
ctl_init(void)
{
    char path[256];
    ctl_path(path, sizeof(path));
    {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
            unlink(path);
    }

    GError *err = NULL;
    GSocketAddress *effective = NULL;
    g_sni.ctl_service = g_socket_service_new();
    GSocketAddress *addr = g_unix_socket_address_new(path);
    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(g_sni.ctl_service), addr,
                                       G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_DEFAULT,
                                       NULL, &effective, &err)) {
#ifdef JTLAB_DEBUG
        fprintf(stderr, "jtlab: control socket %s: %s\n", path,
                err ? err->message : "unknown error");
#endif
        g_clear_error(&err);
        g_object_unref(addr);
        g_object_unref(g_sni.ctl_service);
        g_sni.ctl_service = NULL;
        return;
    }
    if (effective)
        g_object_unref(effective);
    chmod(path, 0600);
    g_object_unref(addr);
    g_signal_connect(g_sni.ctl_service, "incoming",
                     G_CALLBACK(ctl_incoming), NULL);
}

static void
ctl_teardown(void)
{
    g_ctl_stopping = 1;
    /* Cancel every in-flight read. Each callback completes with
     * G_IO_ERROR_CANCELLED and frees its own context, so there is no double
     * free and no callback left to poke the bar after cleanup() has run. */
    for (GList *l = g_ctl_pending; l; l = l->next)
        g_cancellable_cancel(((struct ctl_read_ctx *)l->data)->cancel);

    if (g_sni.ctl_service) {
        g_socket_service_stop(g_sni.ctl_service);
        g_socket_listener_close(G_SOCKET_LISTENER(g_sni.ctl_service));
        g_object_unref(g_sni.ctl_service);
        g_sni.ctl_service = NULL;
    }
    char path[256];
    ctl_path(path, sizeof(path));
    {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
            unlink(path);
    }

    /* Drain the cancelled callbacks on the GLib context the socket service
     * uses, so their connections and buffers are actually released here.
     * g_main_context_pending() can momentarily report false before GLib has
     * queued the cancellation completions, so iterate unconditionally until
     * there is nothing left to dispatch (bounded in case a source misbehaves). */
    if (g_sni.glib_ctx) {
        for (int i = 0; i < 32 && g_ctl_pending; i++) {
            if (!g_main_context_iteration(g_sni.glib_ctx, FALSE))
                break;
        }
    }
}

int
main(int argc, char *argv[])
{
    (void)argc; (void)argv;

    init_signals();
    state_init();
    profile_config_load();
    fonts_config_load();
    avatar_load();
    services_init();

    if (!wayland_init()) {
        /* services_init() has already started PipeWire, D-Bus, the app watcher
         * and the Soup sessions — unwind them instead of leaking on this path. */
        teardown();
        return 1;
    }

    bar_init();
    wlp_load_wallpaper();
    rainbow_load_system();
    blue_load();
    gaming_mode_load();
    poll_init();
    ctl_init();
    {
        GSource *hub_src = g_timeout_source_new_seconds(1);
        g_source_set_callback(hub_src, hub_layer_tick, NULL, NULL);
        g_source_attach(hub_src, g_sni.glib_ctx ? g_sni.glib_ctx
                                               : g_main_context_default());
        g_source_unref(hub_src);
    }
    theme_send_line("jtlabwc", "tiling get\n");
    main_loop();
    teardown();
    return 0;
}

