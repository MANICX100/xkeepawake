#include "inhibit.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define APP_NAME   "xkeepawake"
#define APP_REASON "User requested system stay awake"

void inhibit_init(inhibit_ctx_t *ctx, x11_ctx_t *x11, bool verbose) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->logind_fd = -1;
    ctx->x11       = x11;
    ctx->verbose   = verbose;
}

void inhibit_set(inhibit_ctx_t *ctx, bool active) {
    if (!ctx || ctx->active == active) return;

    if (active) {
        /* 1. System-level sleep/idle/lid/key block via systemd-logind / elogind */
        ctx->logind_what = NULL;
        ctx->logind_fd = dbus_logind_inhibit(APP_NAME, APP_REASON, &ctx->logind_what);
        if (ctx->verbose) {
            if (ctx->logind_fd >= 0) {
                fprintf(stderr, "xkeepawake: logind block lock acquired (%s)\n",
                        ctx->logind_what ? ctx->logind_what : "sleep:idle");
            } else {
                fprintf(stderr, "xkeepawake: logind/elogind unavailable (continuing)\n");
            }
        }

        /* 2. Session-bus DE inhibitors (ScreenSaver, PowerManagement, GNOME, MATE) */
        ctx->session_count = dbus_session_inhibit_acquire(&ctx->session_dbus,
                                                          APP_NAME, APP_REASON);
        if (ctx->verbose && ctx->session_count > 0) {
            fprintf(stderr, "xkeepawake: acquired %d session D-Bus inhibitor(s)\n",
                    ctx->session_count);
        }

        /* 3. X11 DPMS + MIT-SCREEN-SAVER + core ScreenSaver */
        if (ctx->x11) {
            x11_set_inhibit(ctx->x11, true);
            if (ctx->verbose) {
                fprintf(stderr, "xkeepawake: X11 DPMS & ScreenSaver inhibited\n");
            }
        }

        ctx->active = true;
    } else {
        /* Release in reverse order */
        if (ctx->x11) {
            x11_set_inhibit(ctx->x11, false);
        }

        dbus_session_inhibit_release(&ctx->session_dbus);
        ctx->session_count = 0;

        if (ctx->logind_fd >= 0) {
            close(ctx->logind_fd);
            ctx->logind_fd   = -1;
            ctx->logind_what = NULL;
        }

        if (ctx->verbose) {
            fprintf(stderr, "xkeepawake: all sleep inhibitors released\n");
        }
        ctx->active = false;
    }
}

void inhibit_ping(inhibit_ctx_t *ctx) {
    if (!ctx || !ctx->active) return;
    if (ctx->x11) {
        x11_ping_activity(ctx->x11);
    }
}

void inhibit_cleanup(inhibit_ctx_t *ctx) {
    if (!ctx) return;
    inhibit_set(ctx, false);
}
