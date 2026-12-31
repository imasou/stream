// stream — a lightweight X11/Xlibre compositor.
//
// The core tracks the real X window tree (map state, geometry, stacking,
// damage) and decides *when* to paint. A backend decides *how* to paint.
// Window management policy is never done here; any WM can run alongside.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb/damage.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

enum backend_kind { BACKEND_XRENDER, BACKEND_VULKAN };

struct options {
    enum backend_kind backend;          // Vulkan falls back to XRender
    bool     unredirect_fullscreen;     // direct scanout for fullscreen
    bool     vsync;                     // present at vblank
    int      hold_ms;                   // max frame hold for transactions
    uint32_t background;                // used when no wallpaper is set
};

// One top-level window (child of root).
struct window {
    xcb_window_t   id;
    int16_t        x, y;                // outer (border) origin
    uint16_t       width, height;       // inner size
    uint16_t       border;
    bool           mapped;
    bool           override_redirect;
    bool           input_only;
    uint8_t        depth;
    xcb_visualid_t visual;

    xcb_damage_damage_t damage;
    xcb_pixmap_t        pixmap;         // NameWindowPixmap result
    bool                pending_resize; // waiting for content after resize
    bool                content_changed;// drawn into since the last frame
    uint32_t            bypass;         // _NET_WM_BYPASS_COMPOSITOR: 1 = please unredirect, 2 = never
    xcb_xfixes_region_t shape;          // bounding shape, window coords; XCB_NONE: a rectangle

    void *backend_data;                 // owned by the backend
};

static inline int window_outer_width(const struct window *w) { return w->width + 2 * w->border; }
static inline int window_outer_height(const struct window *w) { return w->height + 2 * w->border; }
static inline bool window_has_alpha(const struct window *w) { return w->depth == 32; }

static inline int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct compositor;

// Rendering strategy. The core guarantees: bind() is called with a valid
// w->pixmap after map/resize; release() before that pixmap is freed.
// Optional hooks may be NULL.
struct backend {
    const char *name;
    bool (*init)(struct backend *b, struct compositor *comp);
    void (*destroy)(struct backend *b);
    void (*bind)(struct backend *b, struct window *w);
    void (*release)(struct backend *b, struct window *w);
    // Paint `stack` (bottom→top, mapped & on-screen only). `damage` is a
    // server-side region in screen coordinates; backends may repaint more.
    void (*paint)(struct backend *b, struct window **stack, size_t n, xcb_xfixes_region_t damage);
    // Root size or overlay window changed: (re)create output.
    void (*output_changed)(struct backend *b);
    // The overlay is about to be destroyed (fullscreen unredirect): drop
    // everything that targets it. output_changed() follows on re-redirect.
    void (*output_released)(struct backend *b);
    // A frame is still being presented: the core waits (and accumulates
    // damage) instead of painting.
    bool (*busy)(struct backend *b);
    // Extension (XGE) events, e.g. Present completion.
    void (*handle_generic)(struct backend *b, xcb_ge_generic_event_t *ev);
    // The backend can no longer render (e.g. GPU device lost): the core
    // restarts with XRender.
    bool (*failed)(struct backend *b);
    // The root background pixmap changed (only called while redirected).
    void (*wallpaper_changed)(struct backend *b);
};

struct backend *xrender_backend_create(void);
struct backend *vulkan_backend_create(void);

struct compositor {
    struct options opts;
    int argc;
    char **argv;                        // has room for one more option (see fall_back_to_xrender)
    struct backend *backend;

    xcb_connection_t *conn;
    xcb_screen_t     *screen;
    int               screen_num;
    int               width, height;
    xcb_window_t      overlay;
    xcb_window_t      cm_owner;
    xcb_pixmap_t      wallpaper;
    uint8_t           damage_event;

    xcb_atom_t atom_transaction;
    xcb_atom_t atom_rootpmap;
    xcb_atom_t atom_esetroot;
    xcb_atom_t atom_bypass;
    xcb_window_t last_covering;         // for logging only
    xcb_rectangle_t *monitors;          // RandR monitors (root rect if none)
    size_t n_monitors;
    uint8_t randr_event;                // 0: no RandR
    uint8_t shape_event;                // 0: no SHAPE

    struct window **stack;              // bottom → top
    size_t n_stack, cap_stack;
    xcb_xfixes_region_t damage;         // accumulated, screen coords
    xcb_xfixes_region_t scratch;
    bool has_damage;

    bool redirected;
    bool transaction_open;
    int64_t hold_start;
    bool holding;

    volatile bool running;
    bool lost;                          // the X connection broke: exit with an error
};

bool compositor_init(struct compositor *c);
void compositor_run(struct compositor *c);
void compositor_finish(struct compositor *c);

static inline xcb_window_t compositor_root(const struct compositor *c) { return c->screen->root; }
