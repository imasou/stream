// stream — compositor core: window tracking, damage, scheduling.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.h"
#include "log.h"

#include <xcb/composite.h>
#include <xcb/randr.h>
#include <xcb/shape.h>

#include <errno.h>
#include <linux/close_range.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static xcb_atom_t intern(xcb_connection_t *c, const char *name)
{
    xcb_intern_atom_reply_t *r =
        xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t atom = r ? r->atom : XCB_NONE;
    free(r);
    return atom;
}

static bool extension_present(xcb_connection_t *c, xcb_extension_t *ext, const char *name)
{
    const xcb_query_extension_reply_t *r = xcb_get_extension_data(c, ext);
    if (!r || !r->present) {
        log_error("X server lacks the %s extension", name);
        return false;
    }
    return true;
}

static void release_pixmap(struct compositor *c, struct window *w);
static void read_monitors(struct compositor *c);
static void read_wallpaper(struct compositor *c);
static void read_bypass(struct compositor *c, struct window *w);
static void prepare_overlay(struct compositor *c);
static void add_window(struct compositor *c, xcb_window_t id);
static void damage_all(struct compositor *c);

static void destroy_backend(struct compositor *c)
{
    if (c->backend) {
        c->backend->destroy(c->backend);
        c->backend = NULL;
    }
}

void compositor_finish(struct compositor *c)
{
    if (!c->conn)
        return;
    for (size_t i = 0; i < c->n_stack; ++i)
        release_pixmap(c, c->stack[i]);
    destroy_backend(c);
    if (c->redirected) {
        xcb_composite_unredirect_subwindows(c->conn, compositor_root(c), XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_composite_release_overlay_window(c->conn, compositor_root(c));
    }
    xcb_disconnect(c->conn);
    c->conn = NULL;
    for (size_t i = 0; i < c->n_stack; ++i)
        free(c->stack[i]);
    free(c->stack);
    free(c->monitors);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

static bool acquire_cm_selection(struct compositor *c)
{
    char name[32];
    snprintf(name, sizeof name, "_NET_WM_CM_S%d", c->screen_num);
    xcb_atom_t sel = intern(c->conn, name);

    xcb_get_selection_owner_reply_t *owner =
        xcb_get_selection_owner_reply(c->conn, xcb_get_selection_owner(c->conn, sel), NULL);
    bool taken = owner && owner->owner != XCB_NONE;
    free(owner);
    if (taken) {
        log_error("another compositor is already running (%s is owned)", name);
        return false;
    }

    c->cm_owner = xcb_generate_id(c->conn);
    xcb_create_window(c->conn, XCB_COPY_FROM_PARENT, c->cm_owner, compositor_root(c), -1, -1, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_atom_t net_wm_name = intern(c->conn, "_NET_WM_NAME");
    xcb_atom_t utf8 = intern(c->conn, "UTF8_STRING");
    // Name the selection owner so tools can tell which compositor runs.
    xcb_change_property(c->conn, XCB_PROP_MODE_REPLACE, c->cm_owner, net_wm_name, utf8, 8, 6, "stream");
    xcb_change_property(c->conn, XCB_PROP_MODE_REPLACE, c->cm_owner, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 6,
                        "stream");
    xcb_change_property(c->conn, XCB_PROP_MODE_REPLACE, c->cm_owner, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, 14,
                        "stream\0Stream");
    xcb_set_selection_owner(c->conn, c->cm_owner, sel, XCB_CURRENT_TIME);
    return true;
}

bool compositor_init(struct compositor *c)
{
    c->running = true;
    c->conn = xcb_connect(NULL, &c->screen_num);
    if (xcb_connection_has_error(c->conn)) {
        log_error("cannot open X display");
        xcb_disconnect(c->conn);
        c->conn = NULL;
        return false;
    }

    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c->conn));
    for (int i = 0; i < c->screen_num; ++i)
        xcb_screen_next(&it);
    c->screen = it.data;
    c->width = c->screen->width_in_pixels;
    c->height = c->screen->height_in_pixels;

    if (!extension_present(c->conn, &xcb_composite_id, "Composite") ||
        !extension_present(c->conn, &xcb_damage_id, "DAMAGE") ||
        !extension_present(c->conn, &xcb_xfixes_id, "XFIXES"))
        return false;

    // Versions must be negotiated before use.
    free(xcb_composite_query_version_reply(c->conn, xcb_composite_query_version(c->conn, 0, 4), NULL));
    free(xcb_damage_query_version_reply(c->conn, xcb_damage_query_version(c->conn, 1, 1), NULL));
    free(xcb_xfixes_query_version_reply(c->conn, xcb_xfixes_query_version(c->conn, 5, 0), NULL));
    c->damage_event = xcb_get_extension_data(c->conn, &xcb_damage_id)->first_event;

    // RandR 1.5 monitors: lets a game go direct on one monitor of several.
    const xcb_query_extension_reply_t *rr = xcb_get_extension_data(c->conn, &xcb_randr_id);
    if (rr && rr->present) {
        xcb_randr_query_version_reply_t *v =
            xcb_randr_query_version_reply(c->conn, xcb_randr_query_version(c->conn, 1, 5), NULL);
        if (v && (v->major_version > 1 || v->minor_version >= 5)) {
            c->randr_event = rr->first_event;
            xcb_randr_select_input(c->conn, compositor_root(c),
                                   XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
                                       XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
        }
        free(v);
    }
    read_monitors(c);

    // SHAPE: draw only inside the outline of non-rectangular windows.
    const xcb_query_extension_reply_t *sh = xcb_get_extension_data(c->conn, &xcb_shape_id);
    if (sh && sh->present) {
        free(xcb_shape_query_version_reply(c->conn, xcb_shape_query_version(c->conn), NULL));
        c->shape_event = sh->first_event;
    }

    if (!acquire_cm_selection(c))
        return false;

    c->atom_transaction = intern(c->conn, "_STREAM_WM_TRANSACTION");
    c->atom_rootpmap = intern(c->conn, "_XROOTPMAP_ID");
    c->atom_esetroot = intern(c->conn, "ESETROOT_PMAP_ID");
    c->atom_bypass = intern(c->conn, "_NET_WM_BYPASS_COMPOSITOR");

    // Selecting SubstructureNotify does not conflict with the WM's
    // SubstructureRedirect: event masks are per client.
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                    XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(c->conn, compositor_root(c), XCB_CW_EVENT_MASK, &mask);

    c->damage = xcb_generate_id(c->conn);
    xcb_xfixes_create_region(c->conn, c->damage, 0, NULL);
    c->scratch = xcb_generate_id(c->conn);
    xcb_xfixes_create_region(c->conn, c->scratch, 0, NULL);

    read_wallpaper(c);

    xcb_composite_get_overlay_window_reply_t *ov = xcb_composite_get_overlay_window_reply(
        c->conn, xcb_composite_get_overlay_window(c->conn, compositor_root(c)), NULL);
    c->overlay = ov ? ov->overlay_win : XCB_NONE;
    free(ov);
    if (!c->overlay) {
        log_error("cannot get the composite overlay window");
        return false;
    }
    prepare_overlay(c);

    // The backend must be ready before any window is bound. Never hold a
    // server grab here: GPU drivers open their own X connection and would
    // deadlock waiting for it.
    if (c->opts.backend == BACKEND_VULKAN) {
        c->backend = vulkan_backend_create();
        if (!c->backend->init(c->backend, c)) {
            log_warn("Vulkan backend unavailable, falling back to XRender");
            destroy_backend(c);
        }
    }
    if (!c->backend) {
        c->backend = xrender_backend_create();
        if (!c->backend->init(c->backend, c)) {
            log_error("XRender backend failed to initialise");
            return false;
        }
    }

    // Redirect and snapshot the tree atomically so no window slips through.
    // Windows created afterwards arrive as CreateNotify; add_window()
    // ignores duplicates and windows that are already gone.
    xcb_grab_server(c->conn);
    xcb_generic_error_t *err = xcb_request_check(
        c->conn,
        xcb_composite_redirect_subwindows_checked(c->conn, compositor_root(c), XCB_COMPOSITE_REDIRECT_MANUAL));
    xcb_query_tree_reply_t *tree =
        err ? NULL : xcb_query_tree_reply(c->conn, xcb_query_tree(c->conn, compositor_root(c)), NULL);
    xcb_ungrab_server(c->conn);
    if (err) {
        free(err);
        log_error("cannot redirect windows (another compositor is running?)");
        return false;
    }
    c->redirected = true;

    if (tree) {
        xcb_window_t *children = xcb_query_tree_children(tree);
        int n = xcb_query_tree_children_length(tree);
        for (int i = 0; i < n; ++i)         // QueryTree is bottom → top
            add_window(c, children[i]);
        free(tree);
    }

    damage_all(c);
    xcb_flush(c->conn);
    log_info("running: %dx%d, backend %s", c->width, c->height, c->backend->name);
    return true;
}

// The overlay must never take input; it only shows pixels.
static void prepare_overlay(struct compositor *c)
{
    xcb_xfixes_region_t empty = xcb_generate_id(c->conn);
    xcb_xfixes_create_region(c->conn, empty, 0, NULL);
    xcb_xfixes_set_window_shape_region(c->conn, c->overlay, XCB_SHAPE_SK_INPUT, 0, 0, empty);
    xcb_xfixes_destroy_region(c->conn, empty);
    uint32_t mask = XCB_EVENT_MASK_EXPOSURE;
    xcb_change_window_attributes(c->conn, c->overlay, XCB_CW_EVENT_MASK, &mask);
}

// First 32-bit value of a property, if it has one.
static bool get_card32(struct compositor *c, xcb_window_t win, xcb_atom_t atom, xcb_atom_t type, uint32_t *out)
{
    xcb_get_property_reply_t *r =
        xcb_get_property_reply(c->conn, xcb_get_property(c->conn, 0, win, atom, type, 0, 1), NULL);
    bool ok = r && r->type == type && xcb_get_property_value_length(r) >= 4;
    if (ok)
        *out = *(uint32_t *)xcb_get_property_value(r);
    free(r);
    return ok;
}

static void read_wallpaper(struct compositor *c)
{
    c->wallpaper = XCB_NONE;
    xcb_atom_t atoms[2] = {c->atom_rootpmap, c->atom_esetroot};
    for (int i = 0; i < 2; ++i)
        if (get_card32(c, compositor_root(c), atoms[i], XCB_ATOM_PIXMAP, &c->wallpaper))
            return;
}

// ---------------------------------------------------------------------------
// Window tracking
// ---------------------------------------------------------------------------

static ptrdiff_t index_of(struct compositor *c, xcb_window_t id)
{
    for (size_t i = 0; i < c->n_stack; ++i)
        if (c->stack[i]->id == id)
            return (ptrdiff_t)i;
    return -1;
}

static struct window *find(struct compositor *c, xcb_window_t id)
{
    ptrdiff_t i = index_of(c, id);
    return i < 0 ? NULL : c->stack[i];
}

static void stack_insert(struct compositor *c, size_t pos, struct window *w)
{
    if (c->n_stack == c->cap_stack) {
        c->cap_stack = c->cap_stack ? 2 * c->cap_stack : 64;
        c->stack = realloc(c->stack, c->cap_stack * sizeof *c->stack);
        if (!c->stack) {
            log_error("out of memory");
            abort();
        }
    }
    memmove(c->stack + pos + 1, c->stack + pos, (c->n_stack - pos) * sizeof *c->stack);
    c->stack[pos] = w;
    c->n_stack++;
}

static struct window *stack_remove(struct compositor *c, size_t pos)
{
    struct window *w = c->stack[pos];
    memmove(c->stack + pos, c->stack + pos + 1, (c->n_stack - pos - 1) * sizeof *c->stack);
    c->n_stack--;
    return w;
}

static bool on_screen(const struct window *w, int sw, int sh)
{
    return w->x < sw && w->y < sh && w->x + window_outer_width(w) > 0 && w->y + window_outer_height(w) > 0;
}

static void damage_window_extents(struct compositor *c, const struct window *w)
{
    if (!w->mapped || w->input_only || !on_screen(w, c->width, c->height))
        return;
    xcb_rectangle_t r = {w->x, w->y, (uint16_t)window_outer_width(w), (uint16_t)window_outer_height(w)};
    xcb_xfixes_set_region(c->conn, c->scratch, 1, &r);
    xcb_xfixes_union_region(c->conn, c->damage, c->scratch, c->damage);
    c->has_damage = true;
}

static void damage_all(struct compositor *c)
{
    xcb_rectangle_t r = {0, 0, (uint16_t)c->width, (uint16_t)c->height};
    xcb_xfixes_set_region(c->conn, c->damage, 1, &r);
    c->has_damage = true;
}

static void bind_pixmap(struct compositor *c, struct window *w)
{
    if (!c->redirected || !w->mapped || w->input_only || w->pixmap)
        return;
    w->pixmap = xcb_generate_id(c->conn);
    xcb_composite_name_window_pixmap(c->conn, w->id, w->pixmap);
    c->backend->bind(c->backend, w);
}

static void release_pixmap(struct compositor *c, struct window *w)
{
    if (!w->pixmap)
        return;
    if (c->backend)
        c->backend->release(c->backend, w);
    xcb_free_pixmap(c->conn, w->pixmap);
    w->pixmap = XCB_NONE;
}

static void map_window(struct compositor *c, struct window *w)
{
    w->mapped = true;
    if (w->input_only)
        return;
    bind_pixmap(c, w);
    damage_window_extents(c, w);
}

static void unmap_window(struct compositor *c, struct window *w)
{
    damage_window_extents(c, w);
    w->mapped = false;
    w->pending_resize = false;
    release_pixmap(c, w);                   // named pixmaps outlive their window
}

// Keep a copy of a shaped window's outline, or none for a plain rectangle.
static void set_shape(struct compositor *c, struct window *w, bool shaped)
{
    if (w->shape) {
        xcb_xfixes_destroy_region(c->conn, w->shape);
        w->shape = XCB_NONE;
    }
    if (shaped) {
        w->shape = xcb_generate_id(c->conn);
        xcb_xfixes_create_region_from_window(c->conn, w->shape, w->id, XCB_SHAPE_SK_BOUNDING);
    }
}

static void watch_shape(struct compositor *c, struct window *w)
{
    if (!c->shape_event || w->input_only)
        return;
    xcb_shape_select_input(c->conn, w->id, 1);
    xcb_shape_query_extents_reply_t *r =
        xcb_shape_query_extents_reply(c->conn, xcb_shape_query_extents(c->conn, w->id), NULL);
    set_shape(c, w, r && r->bounding_shaped);
    free(r);
}

static void add_window(struct compositor *c, xcb_window_t id)
{
    if (id == c->overlay || id == c->cm_owner || find(c, id))
        return;

    xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(c->conn, id);
    xcb_get_geometry_cookie_t gc = xcb_get_geometry(c->conn, id);
    xcb_get_window_attributes_reply_t *attr = xcb_get_window_attributes_reply(c->conn, ac, NULL);
    xcb_get_geometry_reply_t *geom = xcb_get_geometry_reply(c->conn, gc, NULL);
    if (!attr || !geom) {                   // already destroyed
        free(attr);
        free(geom);
        return;
    }

    struct window *w = calloc(1, sizeof *w);
    if (!w) {
        log_error("out of memory");
        abort();
    }
    w->id = id;
    w->x = geom->x;
    w->y = geom->y;
    w->width = geom->width;
    w->height = geom->height;
    w->border = geom->border_width;
    w->depth = geom->depth;
    w->visual = attr->visual;
    w->override_redirect = attr->override_redirect;
    w->input_only = attr->_class == XCB_WINDOW_CLASS_INPUT_ONLY;
    bool viewable = attr->map_state == XCB_MAP_STATE_VIEWABLE;
    free(attr);
    free(geom);

    // Games set _NET_WM_BYPASS_COMPOSITOR, sometimes after mapping.
    uint32_t pmask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(c->conn, id, XCB_CW_EVENT_MASK, &pmask);
    read_bypass(c, w);
    watch_shape(c, w);

    // Damage lives as long as the window (not its mapping): unmapped windows
    // report nothing, and the server frees it on destroy — no races.
    if (!w->input_only) {
        w->damage = xcb_generate_id(c->conn);
        xcb_damage_create(c->conn, w->damage, id, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    }

    stack_insert(c, c->n_stack, w);         // new windows start on top
    if (viewable)
        map_window(c, w);
}

static void remove_window(struct compositor *c, xcb_window_t id, bool destroyed)
{
    ptrdiff_t i = index_of(c, id);
    if (i < 0)
        return;
    struct window *w = c->stack[i];
    if (w->mapped)
        unmap_window(c, w);
    if (w->damage && !destroyed)            // reparented away: still exists
        xcb_damage_destroy(c->conn, w->damage);
    set_shape(c, w, false);
    free(stack_remove(c, (size_t)i));
}

// Place `id` directly above sibling `above` (XCB_NONE = bottom).
static void restack(struct compositor *c, xcb_window_t id, xcb_window_t above)
{
    ptrdiff_t i = index_of(c, id);
    if (i < 0)
        return;
    struct window *w = stack_remove(c, (size_t)i);
    size_t pos = 0;
    if (above != XCB_NONE) {
        ptrdiff_t s = index_of(c, above);
        pos = s < 0 ? c->n_stack : (size_t)s + 1;
    }
    stack_insert(c, pos, w);
}

// River-style frame perfection: while the WM has a layout transaction open,
// or a resized window has not yet drawn at its new size, keep showing the
// previous frame — bounded by hold_ms so a slow client can't freeze output.
static bool hold_active(struct compositor *c, int64_t now)
{
    bool want = c->transaction_open;
    for (size_t i = 0; i < c->n_stack && !want; ++i) {
        const struct window *w = c->stack[i];
        want = w->pending_resize && w->mapped && on_screen(w, c->width, c->height);
    }

    if (!want) {
        c->holding = false;
        return false;
    }
    if (!c->holding) {
        c->holding = true;
        c->hold_start = now;
    }
    if (now - c->hold_start >= c->opts.hold_ms) {
        for (size_t i = 0; i < c->n_stack; ++i)
            c->stack[i]->pending_resize = false;
        c->transaction_open = false;
        c->holding = false;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Fullscreen unredirect: a single opaque window covering the screen is
// scanned out directly by the X server — zero compositing cost or latency.
// ---------------------------------------------------------------------------

static bool covers(const struct window *w, int x, int y, int width, int height)
{
    return w->x <= x && w->y <= y && w->x + window_outer_width(w) >= x + width &&
           w->y + window_outer_height(w) >= y + height;
}

static const struct window *topmost_over(struct compositor *c, const xcb_rectangle_t *m)
{
    for (size_t i = c->n_stack; i-- > 0;) {
        const struct window *w = c->stack[i];
        if (w->mapped && !w->input_only && w->x < m->x + m->width && w->y < m->y + m->height &&
            w->x + window_outer_width(w) > m->x && w->y + window_outer_height(w) > m->y)
            return w;
    }
    return NULL;
}

static void set_redirected(struct compositor *c, bool on);

static void update_unredirect(struct compositor *c)
{
    if (!c->opts.unredirect_fullscreen)
        return;

    // Unredirection is all-or-nothing on X. Allowed when, on some monitor,
    // the topmost window there covers it and either asks for it (games set
    // _NET_WM_BYPASS_COMPOSITOR; their 32-bit visuals are opaque in
    // practice) or is opaque and covers the whole screen. Other monitors are
    // then drawn by X directly, which looks the same without translucency.
    const struct window *chosen = NULL, *blocked = NULL;
    for (size_t i = 0; i < c->n_monitors; ++i) {
        const xcb_rectangle_t *m = &c->monitors[i];
        const struct window *top = topmost_over(c, m);
        if (!top || top->bypass == 2 || !covers(top, m->x, m->y, m->width, m->height))
            continue;
        if (top->bypass == 1 || (!window_has_alpha(top) && covers(top, 0, 0, c->width, c->height)))
            chosen = top;
        else
            blocked = top;
    }

    bool fullscreen = chosen != NULL;
    if (fullscreen == c->redirected) {
        if (fullscreen)
            log_debug("unredirecting for 0x%x (%s)", chosen->id, chosen->bypass == 1 ? "bypass hint" : "opaque");
        set_redirected(c, !fullscreen);
    }
    if (!chosen && blocked && blocked->id != c->last_covering)
        log_debug("0x%x covers a monitor but stays composited (depth %u, bypass %u)", blocked->id,
                  blocked->depth, blocked->bypass);
    c->last_covering = blocked ? blocked->id : XCB_NONE;
}

static void read_monitors(struct compositor *c)
{
    c->n_monitors = 0;
    xcb_randr_get_monitors_reply_t *r = NULL;
    if (c->randr_event)
        r = xcb_randr_get_monitors_reply(c->conn, xcb_randr_get_monitors(c->conn, compositor_root(c), 1), NULL);
    size_t n = r ? (size_t)xcb_randr_get_monitors_monitors_length(r) : 0;
    free(c->monitors);
    c->monitors = calloc(n ? n : 1, sizeof *c->monitors);
    if (!c->monitors) {
        log_error("out of memory");
        abort();
    }
    if (r) {
        for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r); it.rem;
             xcb_randr_monitor_info_next(&it))
            c->monitors[c->n_monitors++] =
                (xcb_rectangle_t){it.data->x, it.data->y, it.data->width, it.data->height};
        free(r);
    }
    if (c->n_monitors == 0)
        c->monitors[c->n_monitors++] = (xcb_rectangle_t){0, 0, (uint16_t)c->width, (uint16_t)c->height};
    log_debug("%zu monitor(s)", c->n_monitors);
}

static void read_bypass(struct compositor *c, struct window *w)
{
    w->bypass = 0;
    get_card32(c, w->id, c->atom_bypass, XCB_ATOM_CARDINAL, &w->bypass);
}

static void set_redirected(struct compositor *c, bool on)
{
    if (on == c->redirected)
        return;
    if (on) {
        xcb_composite_redirect_subwindows(c->conn, compositor_root(c), XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_composite_get_overlay_window_reply_t *ov = xcb_composite_get_overlay_window_reply(
            c->conn, xcb_composite_get_overlay_window(c->conn, compositor_root(c)), NULL);
        if (ov)
            c->overlay = ov->overlay_win;
        free(ov);
        prepare_overlay(c);
        c->redirected = true;
        if (c->backend->output_changed)
            c->backend->output_changed(c->backend);
        for (size_t i = 0; i < c->n_stack; ++i)
            bind_pixmap(c, c->stack[i]);
        damage_all(c);
        log_debug("redirected (compositing)");
    } else {
        for (size_t i = 0; i < c->n_stack; ++i)
            release_pixmap(c, c->stack[i]);
        if (c->backend->output_released)
            c->backend->output_released(c->backend);
        xcb_composite_unredirect_subwindows(c->conn, compositor_root(c), XCB_COMPOSITE_REDIRECT_MANUAL);
        xcb_composite_release_overlay_window(c->conn, compositor_root(c));
        c->redirected = false;
        log_debug("unredirected (fullscreen window scans out directly)");
    }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

static void handle(struct compositor *c, xcb_generic_event_t *ev)
{
    const bool synthetic = ev->response_type & 0x80;
    const uint8_t type = ev->response_type & 0x7f;

    if (c->randr_event &&
        (type == c->randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY || type == c->randr_event + XCB_RANDR_NOTIFY)) {
        read_monitors(c);
        return;
    }
    if (type == c->damage_event + XCB_DAMAGE_NOTIFY) {
        xcb_damage_notify_event_t *e = (xcb_damage_notify_event_t *)ev;
        struct window *w = find(c, e->drawable);
        if (!w || !w->damage) {
            xcb_damage_subtract(c->conn, e->damage, XCB_NONE, XCB_NONE);
            return;
        }
        // Damage is relative to the window's inner origin.
        xcb_damage_subtract(c->conn, w->damage, XCB_NONE, c->scratch);
        xcb_xfixes_translate_region(c->conn, c->scratch, (int16_t)(w->x + w->border), (int16_t)(w->y + w->border));
        xcb_xfixes_union_region(c->conn, c->damage, c->scratch, c->damage);
        c->has_damage = true;
        w->pending_resize = false;
        w->content_changed = true;
        return;
    }

    if (c->shape_event && type == c->shape_event + XCB_SHAPE_NOTIFY) {
        xcb_shape_notify_event_t *e = (xcb_shape_notify_event_t *)ev;
        struct window *w = find(c, e->affected_window);
        if (w && e->shape_kind == XCB_SHAPE_SK_BOUNDING) {
            set_shape(c, w, e->shaped);
            damage_window_extents(c, w);
        }
        return;
    }

    switch (type) {
    case 0: {
        xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
        // Races with destroyed windows are normal for a compositor.
        log_debug("X error %d (request %d.%d, resource 0x%x)", e->error_code, e->major_code, e->minor_code,
                  e->resource_id);
        break;
    }
    case XCB_CREATE_NOTIFY: {
        xcb_create_notify_event_t *e = (xcb_create_notify_event_t *)ev;
        if (e->parent == compositor_root(c))
            add_window(c, e->window);
        break;
    }
    case XCB_DESTROY_NOTIFY:
        remove_window(c, ((xcb_destroy_notify_event_t *)ev)->window, true);
        break;
    case XCB_MAP_NOTIFY: {
        if (synthetic)
            break;
        xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)ev;
        struct window *w = find(c, e->window);
        if (w && !w->mapped) {
            w->override_redirect = e->override_redirect;
            map_window(c, w);
        }
        break;
    }
    case XCB_UNMAP_NOTIFY: {
        if (synthetic)                      // ICCCM withdraw requests, not real unmaps
            break;
        struct window *w = find(c, ((xcb_unmap_notify_event_t *)ev)->window);
        if (w && w->mapped)
            unmap_window(c, w);
        break;
    }
    case XCB_REPARENT_NOTIFY: {
        xcb_reparent_notify_event_t *e = (xcb_reparent_notify_event_t *)ev;
        if (e->parent == compositor_root(c))
            add_window(c, e->window);
        else
            remove_window(c, e->window, false);
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        if (synthetic)
            break;
        xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
        if (e->window == compositor_root(c)) {
            c->width = e->width;
            c->height = e->height;
            read_monitors(c);
            if (c->redirected && c->backend->output_changed)    // else rebuilt on re-redirect
                c->backend->output_changed(c->backend);
            damage_all(c);
            break;
        }
        struct window *w = find(c, e->window);
        if (!w)
            break;
        damage_window_extents(c, w);        // where it was
        bool resized = w->width != e->width || w->height != e->height || w->border != e->border_width;
        w->x = e->x;
        w->y = e->y;
        w->width = e->width;
        w->height = e->height;
        w->border = e->border_width;
        w->override_redirect = e->override_redirect;
        restack(c, w->id, e->above_sibling);
        if (w->mapped && resized && w->pixmap) {
            release_pixmap(c, w);           // old pixmap has the old size
            bind_pixmap(c, w);
            w->pending_resize = true;
        }
        damage_window_extents(c, w);        // where it is now
        break;
    }
    case XCB_CIRCULATE_NOTIFY: {
        xcb_circulate_notify_event_t *e = (xcb_circulate_notify_event_t *)ev;
        xcb_window_t above = XCB_NONE;
        if (e->place == XCB_PLACE_ON_TOP && c->n_stack)
            above = c->stack[c->n_stack - 1]->id;
        if (above != e->window)
            restack(c, e->window, above);
        struct window *w = find(c, e->window);
        if (w)
            damage_window_extents(c, w);
        break;
    }
    case XCB_PROPERTY_NOTIFY: {
        xcb_property_notify_event_t *e = (xcb_property_notify_event_t *)ev;
        if (e->window != compositor_root(c)) {
            struct window *w = e->atom == c->atom_bypass ? find(c, e->window) : NULL;
            if (w)
                read_bypass(c, w);
            break;
        }
        if (e->atom == c->atom_transaction) {
            uint32_t v = 0;
            c->transaction_open =
                get_card32(c, compositor_root(c), c->atom_transaction, XCB_ATOM_CARDINAL, &v) && v != 0;
        } else if (e->atom == c->atom_rootpmap || e->atom == c->atom_esetroot) {
            // Tools often set both properties to the same pixmap.
            const xcb_pixmap_t old = c->wallpaper;
            read_wallpaper(c);
            if (c->wallpaper == old)
                break;
            if (c->redirected && c->backend->wallpaper_changed)   // else read on re-redirect
                c->backend->wallpaper_changed(c->backend);
            damage_all(c);
        }
        break;
    }
    case XCB_GE_GENERIC:
        if (c->backend->handle_generic)
            c->backend->handle_generic(c->backend, (xcb_ge_generic_event_t *)ev);
        break;
    case XCB_EXPOSE:
        if (((xcb_expose_event_t *)ev)->window == c->overlay)
            damage_all(c);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Painting & main loop
// ---------------------------------------------------------------------------

// Restart in place with XRender. Tearing down a faulted GPU device can block
// forever, so exec instead: the kernel drops the old GPU state with it.
static void fall_back_to_xrender(struct compositor *c)
{
    log_error("%s backend failed; restarting with XRender", c->backend->name);
    // Hand back what the new instance must claim, and wait until X has done it.
    xcb_destroy_window(c->conn, c->cm_owner);
    xcb_composite_unredirect_subwindows(c->conn, compositor_root(c), XCB_COMPOSITE_REDIRECT_MANUAL);
    xcb_composite_release_overlay_window(c->conn, compositor_root(c));
    free(xcb_get_input_focus_reply(c->conn, xcb_get_input_focus(c->conn), NULL));

    close_range(3, ~0U, CLOSE_RANGE_CLOEXEC);
    c->argv[c->argc] = "--backend=xrender";     // last option wins
    execv("/proc/self/exe", c->argv);
    log_error("cannot restart: %s", strerror(errno));
    _exit(1);                                   // windows stay visible, uncomposited
}

static void paint(struct compositor *c)
{
    const int64_t start = now_ms();
    if (c->redirected) {
        struct window **visible = malloc((c->n_stack ? c->n_stack : 1) * sizeof *visible);
        if (!visible) {
            log_error("out of memory");
            abort();
        }
        size_t n = 0;
        for (size_t i = 0; i < c->n_stack; ++i) {
            struct window *w = c->stack[i];
            if (w->mapped && w->pixmap && on_screen(w, c->width, c->height))
                visible[n++] = w;
        }
        c->backend->paint(c->backend, visible, n, c->damage);
        for (size_t i = 0; i < n; ++i)
            visible[i]->content_changed = false;
        free(visible);
        if (c->backend->failed && c->backend->failed(c->backend))
            fall_back_to_xrender(c);
    }
    xcb_xfixes_set_region(c->conn, c->damage, 0, NULL);
    c->has_damage = false;
    xcb_flush(c->conn);

    // Diagnostics: a frame that blocks this long stalls every window update.
    int64_t ms = now_ms() - start;
    if (ms >= 20)
        log_debug("slow frame: %lld ms in %s paint", (long long)ms, c->backend->name);
}

void compositor_run(struct compositor *c)
{
    struct pollfd pfd = {xcb_get_file_descriptor(c->conn), POLLIN, 0};

    while (c->running) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c->conn))) {
            handle(c, ev);
            free(ev);
        }
        if (xcb_connection_has_error(c->conn)) {
            log_error("lost connection to the X server");
            c->lost = true;
            break;
        }

        update_unredirect(c);
        // A backend can also fail outside paint(), while rebuilding output.
        if (c->backend->failed && c->backend->failed(c->backend))
            fall_back_to_xrender(c);

        int64_t now = now_ms();
        bool hold = hold_active(c, now);
        bool busy = c->has_damage && c->backend->busy && c->backend->busy(c->backend);
        if (c->has_damage && !hold && !busy) {
            paint(c);
            continue;                       // drain anything queued while painting
        }

        xcb_flush(c->conn);
        int timeout = -1;
        if (hold) {
            int64_t left = c->opts.hold_ms - (now - c->hold_start);
            timeout = left > 1 ? (int)left : 1;
        } else if (busy) {
            timeout = 50;                   // completion normally wakes us first
        }
        if (poll(&pfd, 1, timeout) < 0 && errno != EINTR) {
            log_error("poll: %s", strerror(errno));
            break;
        }
    }
}
