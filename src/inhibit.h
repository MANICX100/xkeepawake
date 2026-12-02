#ifndef XKEEPAWAKE_INHIBIT_H
#define XKEEPAWAKE_INHIBIT_H

#include "dbus.h"
#include "x11.h"

#include <stdbool.h>

typedef struct {
    bool                   active;
    bool                   verbose;
    int                    logind_fd;
    const char            *logind_what;
    dbus_session_inhibit_t session_dbus;
    int                    session_count;
    x11_ctx_t             *x11;
} inhibit_ctx_t;

/* Initialize controller (does not activate locks yet). */
void inhibit_init(inhibit_ctx_t *ctx, x11_ctx_t *x11, bool verbose);

/* Engage or release all sleep/blanking blockers cleanly. */
void inhibit_set(inhibit_ctx_t *ctx, bool active);

/* Periodic keepalive while active (X11 screensaver reset / xscreensaver ping). */
void inhibit_ping(inhibit_ctx_t *ctx);

/* Release everything on shutdown. */
void inhibit_cleanup(inhibit_ctx_t *ctx);

#endif /* XKEEPAWAKE_INHIBIT_H */
