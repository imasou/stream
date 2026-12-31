// stream — XRender backend.
//
// Everything stays server-side: window pixmaps are composited into a
// back buffer clipped to the damaged region, then the damaged region is
// copied to the overlay. No GPU readback, no client-side pixels, and only
// damaged pixels are touched — the cheapest correct compositor on X11.
//
// With vsync the damaged part of the back buffer is handed to the Present
// extension, which copies it at the next vblank. One frame is in flight at
// a time; damage arriving meanwhile is merged into the next.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compositor.h"
#include "log.h"

#include <xcb/present.h>
#include <xcb/render.h>
#include <xcb/xcb_renderutil.h>

#include <stdlib.h>

struct xrender {
    struct backend base;                // first: the core casts between them
    struct compositor *comp;
    xcb_connection_t *c;
    const xcb_render_query_pict_formats_reply_t *formats;
    xcb_render_pictformat_t root_format;
    xcb_render_color_t bg_color;

    xcb_render_picture_t overlay_pict;
    xcb_render_picture_t back_pict;
    xcb_render_picture_t wallpaper_pict;
    xcb_pixmap_t back_pixmap;
    xcb_xfixes_region_t clip;           // damage inside one window's shape

    uint8_t  present_opcode;            // 0: vsync off or unavailable
    uint32_t present_eid;
    uint32_t serial;
    bool     in_flight;
    int64_t  sent;
};

static xcb_render_picture_t picture(const struct window *w)
{
    return (xcb_render_picture_t)(uintptr_t)w->backend_data;
}

static xcb_render_pictformat_t format_for(struct xrender *x, xcb_visualid_t visual, uint8_t depth)
{
    xcb_render_pictvisual_t *pv = xcb_render_util_find_visual_format(x->formats, visual);
    if (pv)
        return pv->format;
    xcb_pict_standard_t std_fmt = depth == 32 ? XCB_PICT_STANDARD_ARGB_32 : XCB_PICT_STANDARD_RGB_24;
    xcb_render_pictforminfo_t *fi = xcb_render_util_find_standard_format(x->formats, std_fmt);
    return fi ? fi->id : XCB_NONE;
}

static void init_present(struct xrender *x)
{
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x->c, &xcb_present_id);
    xcb_present_query_version_reply_t *v =
        ext && ext->present ? xcb_present_query_version_reply(x->c, xcb_present_query_version(x->c, 1, 0), NULL)
                            : NULL;
    if (!v) {
        log_warn("no Present extension: vsync disabled");
        return;
    }
    free(v);
    x->present_opcode = ext->major_opcode;
    log_info("xrender: vsync via Present");
}

static void create_wallpaper(struct xrender *x);

static void create_output(struct xrender *x)
{
    struct compositor *comp = x->comp;
    const uint16_t sw = (uint16_t)comp->width, sh = (uint16_t)comp->height;

    x->in_flight = false;
    if (x->present_opcode) {
        x->present_eid = xcb_generate_id(x->c);
        xcb_present_select_input(x->c, x->present_eid, comp->overlay, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
    }

    x->overlay_pict = xcb_generate_id(x->c);
    xcb_render_create_picture(x->c, x->overlay_pict, comp->overlay, x->root_format, 0, NULL);

    x->back_pixmap = xcb_generate_id(x->c);
    xcb_create_pixmap(x->c, comp->screen->root_depth, x->back_pixmap, compositor_root(comp), sw, sh);
    x->back_pict = xcb_generate_id(x->c);
    xcb_render_create_picture(x->c, x->back_pict, x->back_pixmap, x->root_format, 0, NULL);

    create_wallpaper(x);
}

static void create_wallpaper(struct xrender *x)
{
    struct compositor *comp = x->comp;
    if (comp->wallpaper) {
        uint32_t repeat = XCB_RENDER_REPEAT_NORMAL;
        x->wallpaper_pict = xcb_generate_id(x->c);
        xcb_render_create_picture(x->c, x->wallpaper_pict, comp->wallpaper, x->root_format, XCB_RENDER_CP_REPEAT,
                                  &repeat);
    }
}

static void free_picture(struct xrender *x, xcb_render_picture_t *p)
{
    if (*p) {
        xcb_render_free_picture(x->c, *p);
        *p = XCB_NONE;
    }
}

static void destroy_output(struct xrender *x)
{
    if (!x->c)
        return;
    if (x->present_eid) {                   // mask 0 frees the selection
        xcb_present_select_input(x->c, x->present_eid, x->comp->overlay, 0);
        x->present_eid = XCB_NONE;
    }
    x->in_flight = false;
    free_picture(x, &x->overlay_pict);
    free_picture(x, &x->back_pict);
    free_picture(x, &x->wallpaper_pict);
    if (x->back_pixmap) {
        xcb_free_pixmap(x->c, x->back_pixmap);
        x->back_pixmap = XCB_NONE;
    }
}

static bool xr_init(struct backend *b, struct compositor *comp)
{
    struct xrender *x = (struct xrender *)b;
    x->comp = comp;
    x->c = comp->conn;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x->c, &xcb_render_id);
    if (!ext || !ext->present) {
        log_error("X server lacks the RENDER extension");
        return false;
    }
    x->formats = xcb_render_util_query_formats(x->c);  // cached by renderutil; not freed
    if (!x->formats)
        return false;
    x->root_format = format_for(x, comp->screen->root_visual, comp->screen->root_depth);
    if (!x->root_format)
        return false;

    uint32_t bg = comp->opts.background;
    x->bg_color = (xcb_render_color_t){(uint16_t)(((bg >> 16) & 0xff) * 0x101),
                                       (uint16_t)(((bg >> 8) & 0xff) * 0x101), (uint16_t)((bg & 0xff) * 0x101),
                                       0xffff};
    if (comp->opts.vsync)
        init_present(x);
    x->clip = xcb_generate_id(x->c);
    xcb_xfixes_create_region(x->c, x->clip, 0, NULL);
    create_output(x);
    return true;
}

static void xr_destroy(struct backend *b)
{
    struct xrender *x = (struct xrender *)b;
    destroy_output(x);
    if (x->clip)
        xcb_xfixes_destroy_region(x->c, x->clip);
    free(b);
}

static bool xr_busy(struct backend *b)
{
    struct xrender *x = (struct xrender *)b;
    // Never stall on a lost completion (e.g. output turned off).
    if (x->in_flight && now_ms() - x->sent > 100)
        x->in_flight = false;
    return x->in_flight;
}

static void xr_handle_generic(struct backend *b, xcb_ge_generic_event_t *ev)
{
    struct xrender *x = (struct xrender *)b;
    if (!x->present_opcode || ev->extension != x->present_opcode ||
        ev->event_type != XCB_PRESENT_EVENT_COMPLETE_NOTIFY)
        return;
    xcb_present_complete_notify_event_t *e = (xcb_present_complete_notify_event_t *)ev;
    if (e->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP && e->serial == x->serial)
        x->in_flight = false;
}

static void xr_bind(struct backend *b, struct window *w)
{
    struct xrender *x = (struct xrender *)b;
    xcb_render_pictformat_t fmt = format_for(x, w->visual, w->depth);
    if (!fmt)
        return;
    xcb_render_picture_t pict = xcb_generate_id(x->c);
    xcb_render_create_picture(x->c, pict, w->pixmap, fmt, 0, NULL);
    w->backend_data = (void *)(uintptr_t)pict;
}

static void xr_release(struct backend *b, struct window *w)
{
    struct xrender *x = (struct xrender *)b;
    xcb_render_picture_t pict = picture(w);
    if (pict)
        xcb_render_free_picture(x->c, pict);
    w->backend_data = NULL;
}

static void xr_paint(struct backend *b, struct window **stack, size_t n, xcb_xfixes_region_t damage)
{
    struct xrender *x = (struct xrender *)b;
    const uint16_t sw = (uint16_t)x->comp->width, sh = (uint16_t)x->comp->height;
    xcb_xfixes_set_picture_clip_region(x->c, x->back_pict, damage, 0, 0);

    if (x->wallpaper_pict) {
        xcb_render_composite(x->c, XCB_RENDER_PICT_OP_SRC, x->wallpaper_pict, XCB_NONE, x->back_pict, 0, 0, 0, 0, 0,
                             0, sw, sh);
    } else {
        xcb_rectangle_t all = {0, 0, sw, sh};
        xcb_render_fill_rectangles(x->c, XCB_RENDER_PICT_OP_SRC, x->back_pict, x->bg_color, 1, &all);
    }

    for (size_t i = 0; i < n; ++i) {
        const struct window *w = stack[i];
        xcb_render_picture_t pict = picture(w);
        if (!pict)
            continue;
        uint8_t op = window_has_alpha(w) ? XCB_RENDER_PICT_OP_OVER : XCB_RENDER_PICT_OP_SRC;
        if (w->shape) {
            xcb_xfixes_copy_region(x->c, w->shape, x->clip);
            xcb_xfixes_translate_region(x->c, x->clip, (int16_t)(w->x + w->border), (int16_t)(w->y + w->border));
            xcb_xfixes_intersect_region(x->c, damage, x->clip, x->clip);
            xcb_xfixes_set_picture_clip_region(x->c, x->back_pict, x->clip, 0, 0);
        }
        xcb_render_composite(x->c, op, pict, XCB_NONE, x->back_pict, 0, 0, 0, 0, w->x, w->y,
                             (uint16_t)window_outer_width(w), (uint16_t)window_outer_height(w));
        if (w->shape)
            xcb_xfixes_set_picture_clip_region(x->c, x->back_pict, damage, 0, 0);
    }

    if (x->present_opcode) {
        // Copy only the damaged region at the next vblank (divisor 1 =
        // "next MSC"); the back buffer is ours again on completion.
        xcb_present_pixmap(x->c, x->comp->overlay, x->back_pixmap, ++x->serial, XCB_NONE, damage, 0, 0, XCB_NONE,
                           XCB_NONE, XCB_NONE, XCB_PRESENT_OPTION_COPY, 0, 1, 0, 0, NULL);
        x->in_flight = true;
        x->sent = now_ms();
        return;
    }

    // Double buffering: only the finished frame reaches the screen.
    xcb_xfixes_set_picture_clip_region(x->c, x->overlay_pict, damage, 0, 0);
    xcb_render_composite(x->c, XCB_RENDER_PICT_OP_SRC, x->back_pict, XCB_NONE, x->overlay_pict, 0, 0, 0, 0, 0, 0,
                         sw, sh);
}

static void xr_output_changed(struct backend *b)
{
    struct xrender *x = (struct xrender *)b;
    destroy_output(x);
    create_output(x);
}

static void xr_wallpaper_changed(struct backend *b)
{
    struct xrender *x = (struct xrender *)b;
    free_picture(x, &x->wallpaper_pict);
    create_wallpaper(x);
}

static void xr_output_released(struct backend *b) { destroy_output((struct xrender *)b); }

struct backend *xrender_backend_create(void)
{
    struct xrender *x = calloc(1, sizeof *x);
    if (!x) {
        log_error("out of memory");
        abort();
    }
    x->base = (struct backend){
        .name = "xrender",
        .init = xr_init,
        .destroy = xr_destroy,
        .bind = xr_bind,
        .release = xr_release,
        .paint = xr_paint,
        .output_changed = xr_output_changed,
        .wallpaper_changed = xr_wallpaper_changed,
        .output_released = xr_output_released,
        .busy = xr_busy,
        .handle_generic = xr_handle_generic,
    };
    return &x->base;
}
