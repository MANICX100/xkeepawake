#define _GNU_SOURCE
#include "x11.h"
#include "icon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>

/*
 * Pure single-dependency (libxcb only!) X11 backend:
 *   - DPMS & MIT-SCREEN-SAVER extensions via xcb_send_request (no libxcb-dpms
 *     or libxcb-screensaver link dependency!)
 *   - Core X11 ScreenSaver save/disable/restore + ForceScreenSaver(Reset)
 *   - xscreensaver _SCREENSAVER DEACTIVATE ping
 *   - freedesktop.org XEmbed System Tray (_NET_SYSTEM_TRAY_S<screen>) with
 *     32-bit ARGB transparency (IceWM native) AND 24-bit ParentRelative +
 *     1-bit clip-mask fallback for non-composited trays
 *   - Server-side cached icon pixmap (zero CPU & zero allocs on Expose)
 *   - Automatic re-docking on WM/panel restart (MANAGER ClientMessage)
 *   - Crisp native XCB right-click popup menu (zero GTK/Fontconfig/FreeType)
 */

/* ---------------- Raw DPMS & MIT-SCREEN-SAVER wire structs ---------------- */

static xcb_extension_t ext_dpms = { "DPMS", 0 };
static xcb_extension_t ext_mit_ss = { "MIT-SCREEN-SAVER", 0 };

#define DPMS_OP_ENABLE      4
#define DPMS_OP_DISABLE     5
#define DPMS_OP_FORCE_LEVEL 6
#define DPMS_OP_INFO        7
#define DPMS_MODE_ON        0

typedef struct {
    uint8_t  major_opcode;
    uint8_t  minor_opcode;
    uint16_t length;
} dpms_simple_req_t;

typedef struct {
    uint8_t  major_opcode;
    uint8_t  minor_opcode;
    uint16_t length;
    uint16_t power_level;
    uint16_t pad0;
} dpms_force_level_req_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  pad0;
    uint16_t sequence;
    uint32_t length;
    uint16_t power_level;
    uint8_t  state;
    uint8_t  pad1[21];
} dpms_info_reply_t;

#define MIT_SS_OP_QUERY_VERSION 0
#define MIT_SS_OP_SUSPEND       5

typedef struct {
    uint8_t  major_opcode;
    uint8_t  minor_opcode;
    uint16_t length;
    uint8_t  client_major;
    uint8_t  client_minor;
    uint8_t  pad0[2];
} mit_ss_query_ver_req_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  pad0;
    uint16_t sequence;
    uint32_t length;
    uint16_t server_major;
    uint16_t server_minor;
    uint8_t  pad1[20];
} mit_ss_query_ver_reply_t;

typedef struct {
    uint8_t  major_opcode;
    uint8_t  minor_opcode;
    uint16_t length;
    uint32_t suspend;
} mit_ss_suspend_req_t;

/* ---------------- XEmbed & Menu constants ---------------- */

#define SYSTEM_TRAY_REQUEST_DOCK 0u
#define XEMBED_VERSION           0u
#define XEMBED_MAPPED            (1u << 0)

#define MENU_W       154
#define MENU_ROW_H   26
#define MENU_PAD_Y   4
#define MENU_ROWS    2
#define MENU_H       (MENU_ROWS * MENU_ROW_H + MENU_PAD_Y * 2)

struct x11_ctx {
    xcb_connection_t *conn;
    xcb_screen_t     *screen;
    int               screen_num;
    bool              verbose;

    /* Extension capabilities */
    bool has_dpms;
    bool has_mit_ss;

    /* Saved X11 state for clean restoration */
    bool     inhibit_active;
    bool     saved_dpms_valid;
    bool     saved_dpms_enabled;
    bool     saved_ss_valid;
    int16_t  saved_ss_timeout;
    int16_t  saved_ss_interval;
    uint8_t  saved_ss_blanking;
    uint8_t  saved_ss_exposures;

    /* Atoms */
    xcb_atom_t atom_tray_sel;
    xcb_atom_t atom_tray_opcode;
    xcb_atom_t atom_tray_visual;
    xcb_atom_t atom_manager;
    xcb_atom_t atom_xembed_info;
    xcb_atom_t atom_utf8_string;
    xcb_atom_t atom_net_wm_name;
    xcb_atom_t atom_net_wm_pid;
    xcb_atom_t atom_screensaver;
    xcb_atom_t atom_screensaver_ver;
    xcb_atom_t atom_deactivate;

    /* Tray state */
    bool            tray_enabled;
    bool            tray_docked;
    bool            active;
    xcb_window_t    tray_owner;
    xcb_window_t    tray_win;
    xcb_colormap_t  tray_cmap;
    xcb_gcontext_t  tray_gc;
    uint8_t         tray_depth;
    xcb_visualid_t  tray_visual;
    bool            tray_is_argb32;
    uint16_t        tray_w;
    uint16_t        tray_h;

    /* Cached server-side icon pixmap (zero CPU & zero allocs on Expose) */
    xcb_pixmap_t    icon_pixmap;
    xcb_pixmap_t    icon_mask;
    uint16_t        icon_w;
    uint16_t        icon_h;
    bool            icon_active;

    /* Popup menu state */
    bool            menu_open;
    int             menu_hover; /* -1 none, 0 toggle, 1 quit */
    xcb_window_t    menu_win;
    xcb_gcontext_t  menu_gc;
    xcb_font_t      menu_font;
    bool            menu_has_font;
};

/* ---------------- Helpers ---------------- */

static xcb_atom_t intern_atom(xcb_connection_t *c, const char *name, bool only_if_exists) {
    xcb_intern_atom_cookie_t ck = xcb_intern_atom(c, only_if_exists ? 1 : 0,
                                                  (uint16_t)strlen(name), name);
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, ck, NULL);
    if (!r) return XCB_ATOM_NONE;
    xcb_atom_t a = r->atom;
    free(r);
    return a;
}

static void dpms_send_simple(xcb_connection_t *c, uint8_t minor_op) {
    static const xcb_protocol_request_t base = {
        .count  = 1,
        .ext    = &ext_dpms,
        .opcode = 0,
        .isvoid = 1,
    };
    xcb_protocol_request_t req_meta = base;
    req_meta.opcode = minor_op;

    dpms_simple_req_t req = { 0, 0, 0 };
    struct iovec iov[3];
    iov[2].iov_base = &req;
    iov[2].iov_len  = sizeof(req);
    (void)xcb_send_request(c, 0, &iov[2], &req_meta);
}

static void dpms_force_on(xcb_connection_t *c) {
    static const xcb_protocol_request_t req_meta = {
        .count  = 1,
        .ext    = &ext_dpms,
        .opcode = DPMS_OP_FORCE_LEVEL,
        .isvoid = 1,
    };
    dpms_force_level_req_t req = { 0, 0, 0, DPMS_MODE_ON, 0 };
    struct iovec iov[3];
    iov[2].iov_base = &req;
    iov[2].iov_len  = sizeof(req);
    (void)xcb_send_request(c, 0, &iov[2], &req_meta);
}

static bool dpms_query_enabled(xcb_connection_t *c, bool *out_enabled) {
    static const xcb_protocol_request_t req_meta = {
        .count  = 1,
        .ext    = &ext_dpms,
        .opcode = DPMS_OP_INFO,
        .isvoid = 0,
    };
    dpms_simple_req_t req = { 0, 0, 0 };
    struct iovec iov[3];
    iov[2].iov_base = &req;
    iov[2].iov_len  = sizeof(req);
    unsigned int seq = xcb_send_request(c, XCB_REQUEST_CHECKED, &iov[2], &req_meta);
    xcb_generic_error_t *err = NULL;
    dpms_info_reply_t *rep = (dpms_info_reply_t *)xcb_wait_for_reply(c, seq, &err);
    if (err) free(err);
    if (!rep) return false;
    *out_enabled = (rep->state != 0);
    free(rep);
    return true;
}

static bool mit_ss_check_v11(xcb_connection_t *c) {
    static const xcb_protocol_request_t req_meta = {
        .count  = 1,
        .ext    = &ext_mit_ss,
        .opcode = MIT_SS_OP_QUERY_VERSION,
        .isvoid = 0,
    };
    mit_ss_query_ver_req_t req = { 0, 0, 0, 1, 1, { 0, 0 } };
    struct iovec iov[3];
    iov[2].iov_base = &req;
    iov[2].iov_len  = sizeof(req);
    unsigned int seq = xcb_send_request(c, XCB_REQUEST_CHECKED, &iov[2], &req_meta);
    xcb_generic_error_t *err = NULL;
    mit_ss_query_ver_reply_t *rep =
        (mit_ss_query_ver_reply_t *)xcb_wait_for_reply(c, seq, &err);
    if (err) free(err);
    if (!rep) return false;
    bool ok = (rep->server_major > 1) ||
              (rep->server_major == 1 && rep->server_minor >= 1);
    free(rep);
    return ok;
}

static void mit_ss_suspend(xcb_connection_t *c, bool suspend) {
    static const xcb_protocol_request_t req_meta = {
        .count  = 1,
        .ext    = &ext_mit_ss,
        .opcode = MIT_SS_OP_SUSPEND,
        .isvoid = 1,
    };
    mit_ss_suspend_req_t req = { 0, 0, 0, suspend ? 1u : 0u };
    struct iovec iov[3];
    iov[2].iov_base = &req;
    iov[2].iov_len  = sizeof(req);
    (void)xcb_send_request(c, 0, &iov[2], &req_meta);
}

/* ---------------- Visual lookup ---------------- */

static uint8_t find_visual_depth(const xcb_screen_t *screen, xcb_visualid_t vid) {
    xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(screen);
    for (; di.rem; xcb_depth_next(&di)) {
        xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data);
        for (; vi.rem; xcb_visualtype_next(&vi)) {
            if (vi.data->visual_id == vid) {
                return di.data->depth;
            }
        }
    }
    return 0;
}

static xcb_visualid_t query_tray_visual(x11_ctx_t *ctx, xcb_window_t owner) {
    if (owner == XCB_WINDOW_NONE || ctx->atom_tray_visual == XCB_ATOM_NONE) {
        return XCB_NONE;
    }
    xcb_get_property_cookie_t ck = xcb_get_property(
        ctx->conn, 0, owner, ctx->atom_tray_visual, XCB_ATOM_VISUALID, 0, 1);
    xcb_get_property_reply_t *r = xcb_get_property_reply(ctx->conn, ck, NULL);
    if (!r) return XCB_NONE;
    xcb_visualid_t vid = XCB_NONE;
    if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        memcpy(&vid, xcb_get_property_value(r), 4);
    }
    free(r);
    return vid;
}

/* ---------------- Tray icon rendering & caching ---------------- */

static void tray_update_title(x11_ctx_t *ctx) {
    if (!ctx || ctx->tray_win == XCB_WINDOW_NONE) return;
    const char *title = ctx->active
        ? "xkeepawake: Active (Sleep Blocked)"
        : "xkeepawake: Paused (Sleep Allowed)";
    uint32_t len = (uint32_t)strlen(title);

    xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                        XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, len, title);
    if (ctx->atom_net_wm_name != XCB_ATOM_NONE &&
        ctx->atom_utf8_string != XCB_ATOM_NONE) {
        xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                            ctx->atom_net_wm_name, ctx->atom_utf8_string,
                            8, len, title);
    }
}

static void tray_free_icon_cache(x11_ctx_t *ctx) {
    if (ctx->icon_pixmap != XCB_NONE) {
        xcb_free_pixmap(ctx->conn, ctx->icon_pixmap);
        ctx->icon_pixmap = XCB_NONE;
    }
    if (ctx->icon_mask != XCB_NONE) {
        xcb_free_pixmap(ctx->conn, ctx->icon_mask);
        ctx->icon_mask = XCB_NONE;
    }
    ctx->icon_w = 0;
    ctx->icon_h = 0;
}

static bool tray_ensure_icon_cache(x11_ctx_t *ctx, int w, int h) {
    if (ctx->icon_pixmap != XCB_NONE &&
        ctx->icon_w == (uint16_t)w &&
        ctx->icon_h == (uint16_t)h &&
        ctx->icon_active == ctx->active) {
        return true;
    }

    tray_free_icon_cache(ctx);

    int sz = w < h ? w : h;
    int ox = (w - sz) / 2;
    int oy = (h - sz) / 2;

    if (ctx->tray_is_argb32) {
        uint32_t *buf = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
        uint32_t *sq  = malloc((size_t)sz * (size_t)sz * sizeof(uint32_t));
        if (!buf || !sq) {
            free(buf);
            free(sq);
            return false;
        }
        icon_render_x11_argb32(sq, sz, sz, ctx->active);
        for (int y = 0; y < sz; y++) {
            memcpy(&buf[(oy + y) * w + ox], &sq[y * sz], (size_t)sz * sizeof(uint32_t));
        }

        ctx->icon_pixmap = xcb_generate_id(ctx->conn);
        xcb_create_pixmap(ctx->conn, 32, ctx->icon_pixmap, ctx->tray_win,
                          (uint16_t)w, (uint16_t)h);
        xcb_put_image(ctx->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, ctx->icon_pixmap,
                      ctx->tray_gc, (uint16_t)w, (uint16_t)h, 0, 0, 0, 32,
                      (uint32_t)((size_t)w * (size_t)h * 4u), (const uint8_t *)buf);
        free(sq);
        free(buf);
    } else {
        /* XYBitmap pads each row to the server's scanline boundary. A
         * 24-pixel IceWM icon needs four bytes per row on a 32-bit pad. */
        const xcb_setup_t *setup = xcb_get_setup(ctx->conn);
        int pad = setup->bitmap_format_scanline_pad;
        int mask_stride = ((sz + pad - 1) & -pad) / 8;
        int bit_flip = setup->bitmap_format_bit_order == XCB_IMAGE_ORDER_MSB_FIRST ? 7 : 0;
        uint8_t *rgba = malloc((size_t)sz * (size_t)sz * 4u);
        uint8_t *mask_bits = calloc((size_t)mask_stride * (size_t)sz, 1);
        if (!rgba || !mask_bits) {
            free(rgba); free(mask_bits);
            return false;
        }

        icon_render_rgba(rgba, sz, sz, ctx->active);
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                size_t i = (size_t)(y * sz + x) * 4u;
                uint8_t r = rgba[i + 0], g = rgba[i + 1], b = rgba[i + 2], a = rgba[i + 3];
                uint32_t pixel = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                memcpy(rgba + i, &pixel, sizeof(pixel));
                if (a >= 110) {
                    mask_bits[y * mask_stride + (x >> 3)] |= (uint8_t)(1u << ((x & 7) ^ bit_flip));
                }
            }
        }

        ctx->icon_pixmap = xcb_generate_id(ctx->conn);
        xcb_create_pixmap(ctx->conn, ctx->tray_depth, ctx->icon_pixmap,
                          ctx->tray_win, (uint16_t)sz, (uint16_t)sz);
        xcb_put_image(ctx->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, ctx->icon_pixmap,
                      ctx->tray_gc, (uint16_t)sz, (uint16_t)sz, 0, 0, 0,
                      ctx->tray_depth, (uint32_t)((size_t)sz * (size_t)sz * 4u),
                      rgba);

        ctx->icon_mask = xcb_generate_id(ctx->conn);
        xcb_create_pixmap(ctx->conn, 1, ctx->icon_mask, ctx->tray_win,
                          (uint16_t)sz, (uint16_t)sz);
        xcb_gcontext_t mgc = xcb_generate_id(ctx->conn);
        uint32_t mgc_vals[2] = { 1, 0 };
        xcb_create_gc(ctx->conn, mgc, ctx->icon_mask,
                      XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, mgc_vals);
        xcb_put_image(ctx->conn, XCB_IMAGE_FORMAT_XY_BITMAP, ctx->icon_mask, mgc,
                      (uint16_t)sz, (uint16_t)sz, 0, 0, 0, 1,
                      (uint32_t)(mask_stride * sz), mask_bits);
        xcb_free_gc(ctx->conn, mgc);

        free(rgba);
        free(mask_bits);
    }

    ctx->icon_w      = (uint16_t)w;
    ctx->icon_h      = (uint16_t)h;
    ctx->icon_active = ctx->active;
    return true;
}

static void tray_draw_icon(x11_ctx_t *ctx) {
    if (!ctx || ctx->tray_win == XCB_WINDOW_NONE || ctx->tray_gc == XCB_NONE) return;
    int w = ctx->tray_w > 0 ? ctx->tray_w : 22;
    int h = ctx->tray_h > 0 ? ctx->tray_h : 22;
    if (w > 128) w = 128;
    if (h > 128) h = 128;

    if (!tray_ensure_icon_cache(ctx, w, h)) return;

    if (ctx->tray_is_argb32) {
        /* Single 28-byte CopyArea from cached 32-bit ARGB pixmap */
        xcb_copy_area(ctx->conn, ctx->icon_pixmap, ctx->tray_win, ctx->tray_gc,
                      0, 0, 0, 0, (uint16_t)w, (uint16_t)h);
    } else {
        /* 24-bit ParentRelative background + 1-bit clip mask */
        int sz = w < h ? w : h;
        int ox = (w - sz) / 2;
        int oy = (h - sz) / 2;
        xcb_clear_area(ctx->conn, 0, ctx->tray_win, 0, 0, (uint16_t)w, (uint16_t)h);

        uint32_t clip_vals[3] = { (uint32_t)ox, (uint32_t)oy, ctx->icon_mask };
        xcb_change_gc(ctx->conn, ctx->tray_gc,
                      XCB_GC_CLIP_ORIGIN_X | XCB_GC_CLIP_ORIGIN_Y | XCB_GC_CLIP_MASK,
                      clip_vals);
        xcb_copy_area(ctx->conn, ctx->icon_pixmap, ctx->tray_win, ctx->tray_gc,
                      0, 0, (int16_t)ox, (int16_t)oy, (uint16_t)sz, (uint16_t)sz);

        uint32_t none_val = XCB_NONE;
        xcb_change_gc(ctx->conn, ctx->tray_gc, XCB_GC_CLIP_MASK, &none_val);
    }

    xcb_flush(ctx->conn);
}

/* ---------------- Tray docking / re-docking ---------------- */

static void tray_destroy_window(x11_ctx_t *ctx) {
    tray_free_icon_cache(ctx);
    if (ctx->tray_gc != XCB_NONE) {
        xcb_free_gc(ctx->conn, ctx->tray_gc);
        ctx->tray_gc = XCB_NONE;
    }
    if (ctx->tray_win != XCB_WINDOW_NONE) {
        xcb_destroy_window(ctx->conn, ctx->tray_win);
        ctx->tray_win = XCB_WINDOW_NONE;
    }
    if (ctx->tray_cmap != XCB_NONE) {
        xcb_free_colormap(ctx->conn, ctx->tray_cmap);
        ctx->tray_cmap = XCB_NONE;
    }
    ctx->tray_docked = false;
}

static bool tray_try_dock(x11_ctx_t *ctx) {
    if (!ctx || !ctx->tray_enabled || ctx->atom_tray_sel == XCB_ATOM_NONE) {
        return false;
    }

    xcb_get_selection_owner_cookie_t ck =
        xcb_get_selection_owner(ctx->conn, ctx->atom_tray_sel);
    xcb_get_selection_owner_reply_t *rep =
        xcb_get_selection_owner_reply(ctx->conn, ck, NULL);
    if (!rep) return false;
    xcb_window_t owner = rep->owner;
    free(rep);

    if (owner == XCB_WINDOW_NONE) {
        ctx->tray_owner = XCB_WINDOW_NONE;
        return false;
    }

    tray_destroy_window(ctx);
    ctx->tray_owner = owner;

    /* Pick visual: honor _NET_SYSTEM_TRAY_VISUAL if 32-bit, else root visual */
    xcb_visualid_t vis = query_tray_visual(ctx, owner);
    uint8_t depth = vis != XCB_NONE ? find_visual_depth(ctx->screen, vis) : 0;
    if (depth == 32) {
        ctx->tray_visual    = vis;
        ctx->tray_depth     = 32;
        ctx->tray_is_argb32 = true;
    } else {
        ctx->tray_visual    = ctx->screen->root_visual;
        ctx->tray_depth     = ctx->screen->root_depth;
        ctx->tray_is_argb32 = false;
    }

    ctx->tray_w = 22;
    ctx->tray_h = 22;
    ctx->tray_win = xcb_generate_id(ctx->conn);

    uint32_t event_mask = XCB_EVENT_MASK_EXPOSURE |
                          XCB_EVENT_MASK_BUTTON_PRESS |
                          XCB_EVENT_MASK_STRUCTURE_NOTIFY;

    if (ctx->tray_is_argb32) {
        ctx->tray_cmap = xcb_generate_id(ctx->conn);
        xcb_create_colormap(ctx->conn, XCB_COLORMAP_ALLOC_NONE, ctx->tray_cmap,
                            ctx->screen->root, ctx->tray_visual);
        uint32_t cw_mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
                           XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
        uint32_t cw_vals[4] = { 0, 0, event_mask, ctx->tray_cmap };
        xcb_create_window(ctx->conn, 32, ctx->tray_win, ctx->screen->root,
                          0, 0, ctx->tray_w, ctx->tray_h, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, ctx->tray_visual,
                          cw_mask, cw_vals);
    } else {
        uint32_t cw_mask = XCB_CW_BACK_PIXMAP | XCB_CW_EVENT_MASK;
        uint32_t cw_vals[2] = { XCB_BACK_PIXMAP_PARENT_RELATIVE, event_mask };
        xcb_create_window(ctx->conn, ctx->tray_depth, ctx->tray_win,
                          ctx->screen->root, 0, 0, ctx->tray_w, ctx->tray_h, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, ctx->tray_visual,
                          cw_mask, cw_vals);
    }

    ctx->tray_gc = xcb_generate_id(ctx->conn);
    uint32_t gc_vals[1] = { 0 };
    xcb_create_gc(ctx->conn, ctx->tray_gc, ctx->tray_win,
                  XCB_GC_GRAPHICS_EXPOSURES, gc_vals);

    /* WM_CLASS */
    static const char wm_class[] = "xkeepawake\0XKeepAwake";
    xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                        XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof(wm_class), wm_class);

    /* _NET_WM_PID */
    if (ctx->atom_net_wm_pid != XCB_ATOM_NONE) {
        uint32_t pid = (uint32_t)getpid();
        xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                            ctx->atom_net_wm_pid, XCB_ATOM_CARDINAL, 32, 1, &pid);
    }

    /* WM_NORMAL_HINTS (18 x uint32 ICCCM XSizeHints): PMinSize | PBaseSize */
    uint32_t hints[18];
    memset(hints, 0, sizeof(hints));
    hints[0]  = (1u << 4) | (1u << 8); /* PMinSize | PBaseSize */
    hints[5]  = 16; /* min_width */
    hints[6]  = 16; /* min_height */
    hints[15] = 22; /* base_width */
    hints[16] = 22; /* base_height */
    xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                        XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS,
                        32, 18, hints);

    /* _XEMBED_INFO: version=0, flags=XEMBED_MAPPED */
    uint32_t xembed_info[2] = { XEMBED_VERSION, XEMBED_MAPPED };
    xcb_change_property(ctx->conn, XCB_PROP_MODE_REPLACE, ctx->tray_win,
                        ctx->atom_xembed_info, ctx->atom_xembed_info,
                        32, 2, xembed_info);

    tray_update_title(ctx);

    /* Send SYSTEM_TRAY_REQUEST_DOCK to tray manager */
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type  = XCB_CLIENT_MESSAGE;
    ev.format         = 32;
    ev.window         = owner;
    ev.type           = ctx->atom_tray_opcode;
    ev.data.data32[0] = XCB_CURRENT_TIME;
    ev.data.data32[1] = SYSTEM_TRAY_REQUEST_DOCK;
    ev.data.data32[2] = ctx->tray_win;
    xcb_send_event(ctx->conn, 0, owner, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);

    xcb_flush(ctx->conn);
    ctx->tray_docked = true;
    if (ctx->verbose) {
        fprintf(stderr, "xkeepawake: docked into X11 system tray (owner=0x%x, depth=%u)\n",
                owner, ctx->tray_depth);
    }
    return true;
}

/* ---------------- Minimal Native XCB Right-Click Popup Menu ---------------- */

static void menu_close(x11_ctx_t *ctx) {
    if (!ctx || !ctx->menu_open) return;
    xcb_ungrab_pointer(ctx->conn, XCB_CURRENT_TIME);
    xcb_unmap_window(ctx->conn, ctx->menu_win);
    xcb_flush(ctx->conn);
    ctx->menu_open  = false;
    ctx->menu_hover = -1;
}

static void menu_draw(x11_ctx_t *ctx) {
    if (!ctx || !ctx->menu_open || ctx->menu_win == XCB_WINDOW_NONE) return;

    const uint32_t col_bg     = 0x22262Eu;
    const uint32_t col_border = 0x4C566Au;
    const uint32_t col_hover  = 0x3B4252u;
    const uint32_t col_text   = 0xECEFF4u;
    const uint32_t col_active = 0xFBBF24u;
    const uint32_t col_paused = 0x94A3B8u;

    /* Fill background */
    xcb_rectangle_t bg = { 0, 0, MENU_W, MENU_H };
    xcb_change_gc(ctx->conn, ctx->menu_gc, XCB_GC_FOREGROUND, &col_bg);
    xcb_poly_fill_rectangle(ctx->conn, ctx->menu_win, ctx->menu_gc, 1, &bg);

    /* Outer border */
    xcb_rectangle_t border = { 0, 0, MENU_W - 1, MENU_H - 1 };
    xcb_change_gc(ctx->conn, ctx->menu_gc, XCB_GC_FOREGROUND, &col_border);
    xcb_poly_rectangle(ctx->conn, ctx->menu_win, ctx->menu_gc, 1, &border);

    /* Row highlight */
    if (ctx->menu_hover >= 0 && ctx->menu_hover < MENU_ROWS) {
        xcb_rectangle_t hl = {
            2, (int16_t)(MENU_PAD_Y + ctx->menu_hover * MENU_ROW_H),
            MENU_W - 4, MENU_ROW_H
        };
        xcb_change_gc(ctx->conn, ctx->menu_gc, XCB_GC_FOREGROUND, &col_hover);
        xcb_poly_fill_rectangle(ctx->conn, ctx->menu_win, ctx->menu_gc, 1, &hl);
    }

    /* Status indicator dot on row 0 */
    uint32_t dot_col = ctx->active ? col_active : col_paused;
    xcb_rectangle_t dot = { 10, (int16_t)(MENU_PAD_Y + 9), 8, 8 };
    xcb_change_gc(ctx->conn, ctx->menu_gc, XCB_GC_FOREGROUND, &dot_col);
    xcb_poly_fill_rectangle(ctx->conn, ctx->menu_win, ctx->menu_gc, 1, &dot);

    /* Text labels (uses built-in core X11 font) */
    const char *row0 = ctx->active ? "Keep Awake: ON" : "Keep Awake: OFF";
    const char *row1 = "Quit";
    uint32_t fg_bg[2] = { col_text,
        (ctx->menu_hover == 0) ? col_hover : col_bg };
    xcb_change_gc(ctx->conn, ctx->menu_gc,
                  XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, fg_bg);
    xcb_image_text_8(ctx->conn, (uint8_t)strlen(row0), ctx->menu_win,
                     ctx->menu_gc, 26, (int16_t)(MENU_PAD_Y + 17), row0);

    fg_bg[1] = (ctx->menu_hover == 1) ? col_hover : col_bg;
    xcb_change_gc(ctx->conn, ctx->menu_gc,
                  XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, fg_bg);
    xcb_image_text_8(ctx->conn, (uint8_t)strlen(row1), ctx->menu_win,
                     ctx->menu_gc, 26, (int16_t)(MENU_PAD_Y + MENU_ROW_H + 17), row1);

    xcb_flush(ctx->conn);
}

static void menu_open_at(x11_ctx_t *ctx, int16_t root_x, int16_t root_y) {
    if (!ctx) return;
    if (ctx->menu_win == XCB_WINDOW_NONE) {
        ctx->menu_win = xcb_generate_id(ctx->conn);
        uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
        uint32_t vals[3] = {
            0x22262Eu, 1u,
            XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS |
            XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_LEAVE_WINDOW
        };
        xcb_create_window(ctx->conn, XCB_COPY_FROM_PARENT, ctx->menu_win,
                          ctx->screen->root, 0, 0, MENU_W, MENU_H, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
                          mask, vals);

        ctx->menu_gc = xcb_generate_id(ctx->conn);
        ctx->menu_font = xcb_generate_id(ctx->conn);
        static const char *const fonts[] = { "7x13", "6x13", "fixed" };
        ctx->menu_has_font = false;
        for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
            xcb_void_cookie_t fck = xcb_open_font_checked(
                ctx->conn, ctx->menu_font, (uint16_t)strlen(fonts[i]), fonts[i]);
            xcb_generic_error_t *err = xcb_request_check(ctx->conn, fck);
            if (!err) {
                ctx->menu_has_font = true;
                break;
            }
            free(err);
        }
        if (ctx->menu_has_font) {
            uint32_t gc_vals[2] = { 0xECEFF4u, ctx->menu_font };
            xcb_create_gc(ctx->conn, ctx->menu_gc, ctx->menu_win,
                          XCB_GC_FOREGROUND | XCB_GC_FONT, gc_vals);
        } else {
            uint32_t gc_vals[1] = { 0xECEFF4u };
            xcb_create_gc(ctx->conn, ctx->menu_gc, ctx->menu_win,
                          XCB_GC_FOREGROUND, gc_vals);
        }
    }

    int x = root_x;
    int y = root_y - MENU_H - 4;
    if (y < 4) y = root_y + 4;
    if (x + MENU_W > ctx->screen->width_in_pixels - 4) {
        x = ctx->screen->width_in_pixels - MENU_W - 4;
    }
    if (x < 4) x = 4;

    uint32_t cfg[3] = { (uint32_t)x, (uint32_t)y, XCB_STACK_MODE_ABOVE };
    xcb_configure_window(ctx->conn, ctx->menu_win,
                         XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                         XCB_CONFIG_WINDOW_STACK_MODE, cfg);
    xcb_map_window(ctx->conn, ctx->menu_win);

    /* Grab pointer so clicking anywhere outside closes the popup cleanly */
    xcb_grab_pointer_cookie_t gck = xcb_grab_pointer(
        ctx->conn, 0, ctx->menu_win,
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_POINTER_MOTION |
        XCB_EVENT_MASK_LEAVE_WINDOW,
        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
        XCB_NONE, XCB_NONE, XCB_CURRENT_TIME);
    xcb_grab_pointer_reply_t *grep = xcb_grab_pointer_reply(ctx->conn, gck, NULL);
    free(grep);

    ctx->menu_open  = true;
    ctx->menu_hover = -1;
    menu_draw(ctx);
}

/* ---------------- xscreensaver DEACTIVATE ping ---------------- */

static void ping_xscreensaver(x11_ctx_t *ctx) {
    if (ctx->atom_screensaver_ver == XCB_ATOM_NONE ||
        ctx->atom_screensaver == XCB_ATOM_NONE ||
        ctx->atom_deactivate == XCB_ATOM_NONE) {
        return;
    }

    xcb_query_tree_cookie_t tck = xcb_query_tree(ctx->conn, ctx->screen->root);
    xcb_query_tree_reply_t *tr = xcb_query_tree_reply(ctx->conn, tck, NULL);
    if (!tr) return;

    xcb_window_t *kids = xcb_query_tree_children(tr);
    int nkids = xcb_query_tree_children_length(tr);

    for (int i = 0; i < nkids; i++) {
        xcb_get_property_cookie_t pck = xcb_get_property(
            ctx->conn, 0, kids[i], ctx->atom_screensaver_ver,
            XCB_ATOM_ANY, 0, 1);
        xcb_get_property_reply_t *pr = xcb_get_property_reply(ctx->conn, pck, NULL);
        if (pr) {
            bool found = (pr->type != XCB_ATOM_NONE);
            free(pr);
            if (found) {
                xcb_client_message_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.response_type  = XCB_CLIENT_MESSAGE;
                ev.format         = 32;
                ev.window         = kids[i];
                ev.type           = ctx->atom_screensaver;
                ev.data.data32[0] = ctx->atom_deactivate;
                xcb_send_event(ctx->conn, 0, kids[i],
                               XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
                break;
            }
        }
    }
    free(tr);
}

/* ---------------- Public API ---------------- */

x11_ctx_t *x11_init(bool enable_tray, bool initial_active, bool verbose) {
    int screen_num = 0;
    xcb_connection_t *conn = xcb_connect(NULL, &screen_num);
    if (!conn || xcb_connection_has_error(conn)) {
        if (conn) xcb_disconnect(conn);
        return NULL;
    }

    const xcb_setup_t *setup = xcb_get_setup(conn);
    xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < screen_num && iter.rem; i++) {
        xcb_screen_next(&iter);
    }
    if (!iter.rem) {
        xcb_disconnect(conn);
        return NULL;
    }

    x11_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        xcb_disconnect(conn);
        return NULL;
    }

    ctx->conn         = conn;
    ctx->screen       = iter.data;
    ctx->screen_num   = screen_num;
    ctx->verbose      = verbose;
    ctx->tray_enabled = enable_tray;
    ctx->active       = initial_active;
    ctx->menu_hover   = -1;

    /* Probe DPMS & MIT-SCREEN-SAVER extensions */
    const xcb_query_extension_reply_t *dpms_ext = xcb_get_extension_data(conn, &ext_dpms);
    ctx->has_dpms = (dpms_ext && dpms_ext->present);

    const xcb_query_extension_reply_t *ss_ext = xcb_get_extension_data(conn, &ext_mit_ss);
    ctx->has_mit_ss = (ss_ext && ss_ext->present) && mit_ss_check_v11(conn);

    /* Intern atoms */
    char sel_name[48];
    snprintf(sel_name, sizeof(sel_name), "_NET_SYSTEM_TRAY_S%d", screen_num);
    ctx->atom_tray_sel        = intern_atom(conn, sel_name, false);
    ctx->atom_tray_opcode     = intern_atom(conn, "_NET_SYSTEM_TRAY_OPCODE", false);
    ctx->atom_tray_visual     = intern_atom(conn, "_NET_SYSTEM_TRAY_VISUAL", false);
    ctx->atom_manager         = intern_atom(conn, "MANAGER", false);
    ctx->atom_xembed_info     = intern_atom(conn, "_XEMBED_INFO", false);
    ctx->atom_utf8_string     = intern_atom(conn, "UTF8_STRING", false);
    ctx->atom_net_wm_name     = intern_atom(conn, "_NET_WM_NAME", false);
    ctx->atom_net_wm_pid      = intern_atom(conn, "_NET_WM_PID", false);
    ctx->atom_screensaver     = intern_atom(conn, "_SCREENSAVER", true);
    ctx->atom_screensaver_ver = intern_atom(conn, "_SCREENSAVER_VERSION", true);
    ctx->atom_deactivate      = intern_atom(conn, "DEACTIVATE", true);

    if (enable_tray) {
        /* Subscribe to root StructureNotify so we hear MANAGER when tray starts/restarts */
        uint32_t root_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(conn, ctx->screen->root,
                                     XCB_CW_EVENT_MASK, &root_mask);
        tray_try_dock(ctx);
    }

    xcb_flush(conn);
    return ctx;
}

bool x11_tray_is_docked(const x11_ctx_t *ctx) {
    return ctx && ctx->tray_docked;
}

int x11_fd(const x11_ctx_t *ctx) {
    if (!ctx || !ctx->conn) return -1;
    return xcb_get_file_descriptor(ctx->conn);
}

void x11_set_inhibit(x11_ctx_t *ctx, bool active) {
    if (!ctx || !ctx->conn) return;
    if (ctx->inhibit_active == active) return;

    if (active) {
        /* 1. Save & disable DPMS */
        if (ctx->has_dpms) {
            bool was_enabled = false;
            if (dpms_query_enabled(ctx->conn, &was_enabled)) {
                ctx->saved_dpms_valid   = true;
                ctx->saved_dpms_enabled = was_enabled;
            }
            dpms_force_on(ctx->conn);
            dpms_send_simple(ctx->conn, DPMS_OP_DISABLE);
        }

        /* 2. Save & disable core X11 screensaver */
        xcb_get_screen_saver_cookie_t sck = xcb_get_screen_saver(ctx->conn);
        xcb_get_screen_saver_reply_t *sr = xcb_get_screen_saver_reply(ctx->conn, sck, NULL);
        if (sr) {
            ctx->saved_ss_valid     = true;
            ctx->saved_ss_timeout   = (int16_t)sr->timeout;
            ctx->saved_ss_interval  = (int16_t)sr->interval;
            ctx->saved_ss_blanking  = sr->prefer_blanking;
            ctx->saved_ss_exposures = sr->allow_exposures;
            free(sr);
            xcb_set_screen_saver(ctx->conn, 0, ctx->saved_ss_interval,
                                 ctx->saved_ss_blanking, ctx->saved_ss_exposures);
        } else {
            xcb_set_screen_saver(ctx->conn, 0, 0,
                                 XCB_BLANKING_DEFAULT, XCB_EXPOSURES_DEFAULT);
        }

        /* 3. Suspend MIT-SCREEN-SAVER (auto-released by X server if killed) */
        if (ctx->has_mit_ss) {
            mit_ss_suspend(ctx->conn, true);
        }

        /* 4. Immediate activity reset */
        xcb_force_screen_saver(ctx->conn, XCB_SCREEN_SAVER_RESET);
        ping_xscreensaver(ctx);
        ctx->inhibit_active = true;
    } else {
        /* Restore MIT-SCREEN-SAVER */
        if (ctx->has_mit_ss) {
            mit_ss_suspend(ctx->conn, false);
        }

        /* Restore core X11 screensaver */
        if (ctx->saved_ss_valid) {
            xcb_set_screen_saver(ctx->conn, ctx->saved_ss_timeout,
                                 ctx->saved_ss_interval,
                                 ctx->saved_ss_blanking,
                                 ctx->saved_ss_exposures);
            ctx->saved_ss_valid = false;
        }

        /* Restore DPMS */
        if (ctx->has_dpms && ctx->saved_dpms_valid) {
            if (ctx->saved_dpms_enabled) {
                dpms_send_simple(ctx->conn, DPMS_OP_ENABLE);
            }
            ctx->saved_dpms_valid = false;
        }
        ctx->inhibit_active = false;
    }

    xcb_flush(ctx->conn);
}

void x11_ping_activity(x11_ctx_t *ctx) {
    if (!ctx || !ctx->conn || !ctx->inhibit_active) return;
    xcb_force_screen_saver(ctx->conn, XCB_SCREEN_SAVER_RESET);
    ping_xscreensaver(ctx);
    xcb_flush(ctx->conn);
}

void x11_tray_set_active(x11_ctx_t *ctx, bool active) {
    if (!ctx) return;
    ctx->active = active;
    if (ctx->tray_docked) {
        tray_update_title(ctx);
        tray_draw_icon(ctx);
    }
    if (ctx->menu_open) {
        menu_draw(ctx);
    }
}

static x11_event_t x11_dispatch_events(x11_ctx_t *ctx, bool queued_only) {
    if (!ctx || !ctx->conn) return X11_EVENT_NONE;
    if (xcb_connection_has_error(ctx->conn)) return X11_EVENT_DISCONNECTED;

    x11_event_t result = X11_EVENT_NONE;
    bool need_tray_redraw = false;
    bool need_menu_redraw = false;
    xcb_generic_event_t *ev;

    while ((ev = queued_only ? xcb_poll_for_queued_event(ctx->conn)
                             : xcb_poll_for_event(ctx->conn)) != NULL) {
        uint8_t type = (uint8_t)(ev->response_type & 0x7fu);

        switch (type) {
        case XCB_EXPOSE: {
            xcb_expose_event_t *e = (xcb_expose_event_t *)ev;
            if (e->window == ctx->tray_win) {
                need_tray_redraw = true;
            } else if (e->window == ctx->menu_win && ctx->menu_open) {
                need_menu_redraw = true;
            }
            break;
        }

        case XCB_MAP_NOTIFY: {
            xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)ev;
            if (e->window == ctx->tray_win) {
                need_tray_redraw = true;
            }
            break;
        }

        case XCB_REPARENT_NOTIFY: {
            xcb_reparent_notify_event_t *e = (xcb_reparent_notify_event_t *)ev;
            if (e->window == ctx->tray_win) {
                need_tray_redraw = true;
            }
            break;
        }

        case XCB_CONFIGURE_NOTIFY: {
            xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
            if (e->window == ctx->tray_win && e->width > 0 && e->height > 0) {
                if (e->width != ctx->tray_w || e->height != ctx->tray_h) {
                    ctx->tray_w = e->width;
                    ctx->tray_h = e->height;
                    need_tray_redraw = true;
                }
            }
            break;
        }

        case XCB_DESTROY_NOTIFY: {
            xcb_destroy_notify_event_t *e = (xcb_destroy_notify_event_t *)ev;
            if (e->window == ctx->tray_win) {
                tray_free_icon_cache(ctx);
                ctx->tray_win    = XCB_WINDOW_NONE;
                ctx->tray_docked = false;
                need_tray_redraw = false;
            }
            break;
        }

        case XCB_CLIENT_MESSAGE: {
            xcb_client_message_event_t *cm = (xcb_client_message_event_t *)ev;
            /* Tray manager appeared or restarted (e.g., icewm --restart) */
            if (ctx->tray_enabled &&
                cm->type == ctx->atom_manager &&
                cm->data.data32[1] == ctx->atom_tray_sel) {
                tray_try_dock(ctx);
            }
            break;
        }

        case XCB_MOTION_NOTIFY: {
            xcb_motion_notify_event_t *m = (xcb_motion_notify_event_t *)ev;
            if (ctx->menu_open && m->event == ctx->menu_win) {
                int hover = -1;
                if (m->event_x >= 0 && m->event_x < MENU_W &&
                    m->event_y >= MENU_PAD_Y &&
                    m->event_y < MENU_PAD_Y + MENU_ROWS * MENU_ROW_H) {
                    hover = (m->event_y - MENU_PAD_Y) / MENU_ROW_H;
                }
                if (hover != ctx->menu_hover) {
                    ctx->menu_hover = hover;
                    need_menu_redraw = true;
                }
            }
            break;
        }

        case XCB_LEAVE_NOTIFY: {
            xcb_leave_notify_event_t *l = (xcb_leave_notify_event_t *)ev;
            if (ctx->menu_open && l->event == ctx->menu_win && ctx->menu_hover != -1) {
                ctx->menu_hover = -1;
                need_menu_redraw = true;
            }
            break;
        }

        case XCB_BUTTON_PRESS: {
            xcb_button_press_event_t *bp = (xcb_button_press_event_t *)ev;
            if (ctx->menu_open) {
                bool inside = (bp->event == ctx->menu_win) &&
                              (bp->event_x >= 0 && bp->event_x < MENU_W) &&
                              (bp->event_y >= MENU_PAD_Y &&
                               bp->event_y < MENU_PAD_Y + MENU_ROWS * MENU_ROW_H);
                int row = inside ? ((bp->event_y - MENU_PAD_Y) / MENU_ROW_H) : -1;
                menu_close(ctx);
                need_menu_redraw = false;
                if (row == 0) result = X11_EVENT_TOGGLE;
                else if (row == 1) result = X11_EVENT_QUIT;
            } else if (bp->event == ctx->tray_win) {
                if (bp->detail == 1) {
                    /* Left click: toggle keep-awake */
                    result = X11_EVENT_TOGGLE;
                } else if (bp->detail == 2) {
                    /* Middle click: quit */
                    result = X11_EVENT_QUIT;
                } else if (bp->detail == 3) {
                    /* Right click: popup menu */
                    menu_open_at(ctx, bp->root_x, bp->root_y);
                    need_menu_redraw = false;
                }
            }
            break;
        }

        default:
            break;
        }

        free(ev);
    }

    if (need_tray_redraw && ctx->tray_docked) {
        tray_draw_icon(ctx);
    }
    if (need_menu_redraw && ctx->menu_open) {
        menu_draw(ctx);
    }

    if (xcb_connection_has_error(ctx->conn)) return X11_EVENT_DISCONNECTED;
    return result;
}

x11_event_t x11_dispatch(x11_ctx_t *ctx) {
    return x11_dispatch_events(ctx, false);
}

x11_event_t x11_dispatch_queued(x11_ctx_t *ctx) {
    return x11_dispatch_events(ctx, true);
}

void x11_cleanup(x11_ctx_t *ctx) {
    if (!ctx) return;

    /* Always restore DPMS & ScreenSaver before disconnecting */
    if (ctx->inhibit_active) {
        x11_set_inhibit(ctx, false);
    }

    menu_close(ctx);
    if (ctx->menu_has_font) xcb_close_font(ctx->conn, ctx->menu_font);
    if (ctx->menu_gc != XCB_NONE) xcb_free_gc(ctx->conn, ctx->menu_gc);
    if (ctx->menu_win != XCB_WINDOW_NONE) xcb_destroy_window(ctx->conn, ctx->menu_win);

    tray_destroy_window(ctx);
    xcb_flush(ctx->conn);
    xcb_disconnect(ctx->conn);
    free(ctx);
}
