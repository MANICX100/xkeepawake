#ifndef XKEEPAWAKE_X11_H
#define XKEEPAWAKE_X11_H

#include <stdbool.h>

typedef enum {
    X11_EVENT_NONE = 0,
    X11_EVENT_TOGGLE,
    X11_EVENT_QUIT,
    X11_EVENT_DISCONNECTED,
} x11_event_t;

typedef struct x11_ctx x11_ctx_t;

/*
 * Connect to X11 display (DISPLAY env var).
 * If enable_tray is true, attempts to dock into _NET_SYSTEM_TRAY_S<screen>
 * (and listens for MANAGER messages to auto-dock / re-dock on WM restart).
 * Returns NULL if X11 is unavailable (e.g., Wayland-only or headless TTY).
 */
x11_ctx_t *x11_init(bool enable_tray, bool initial_active, bool verbose);

/* Returns true if an XEmbed system tray owner was found and docked. */
bool x11_tray_is_docked(const x11_ctx_t *ctx);

/* File descriptor for poll(), or -1 if ctx is NULL. */
int x11_fd(const x11_ctx_t *ctx);

/*
 * Enable or disable X11-level sleep/blanking blockers:
 *   - DPMS (Disable + ForceLevel On; restores original state on disable)
 *   - MIT-SCREEN-SAVER (Suspend(1) / Suspend(0))
 *   - Core X11 ScreenSaver (timeout=0; restores original timeout on disable)
 */
void x11_set_inhibit(x11_ctx_t *ctx, bool active);

/* Periodic keepalive while active: ForceScreenSaver(Reset) + xscreensaver ping */
void x11_ping_activity(x11_ctx_t *ctx);

/* Update tray icon graphic and tooltip/title for current active state. */
void x11_tray_set_active(x11_ctx_t *ctx, bool active);

/* Process pending XCB events non-blocking (reads from X11 socket). */
x11_event_t x11_dispatch(x11_ctx_t *ctx);

/*
 * Drain events already buffered in XCB's userspace queue (zero syscalls).
 * Must be called before poll() so events read during xcb_wait_for_reply()
 * (e.g., initial MapNotify/Expose after docking) are never stranded.
 */
x11_event_t x11_dispatch_queued(x11_ctx_t *ctx);

/* Restore X11 DPMS & ScreenSaver settings and disconnect cleanly. */
void x11_cleanup(x11_ctx_t *ctx);

#endif /* XKEEPAWAKE_X11_H */
