#ifndef XKEEPAWAKE_DBUS_H
#define XKEEPAWAKE_DBUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Opaque minimal D-Bus connection over AF_UNIX */
typedef struct dbus_conn dbus_conn_t;

/* Session-bus desktop power/screensaver inhibitor cookies */
typedef struct {
    dbus_conn_t *session;
    uint32_t fdo_screensaver_cookie;
    char     fdo_screensaver_path[32];
    uint32_t fdo_pm_cookie;
    uint32_t gnome_sm_cookie;
    uint32_t mate_sm_cookie;
    bool     has_fdo_ss;
    bool     has_fdo_pm;
    bool     has_gnome_sm;
    bool     has_mate_sm;
} dbus_session_inhibit_t;

/* StatusNotifierItem (SNI) tray state over session bus */
typedef enum {
    DBUS_SNI_EVENT_NONE = 0,
    DBUS_SNI_EVENT_TOGGLE,
    DBUS_SNI_EVENT_QUIT,
} dbus_sni_event_t;

typedef struct {
    dbus_conn_t *conn;
    bool         registered;
    bool         active;
    char         service_name[64];
} dbus_sni_t;

/*
 * Acquire a systemd-logind / elogind block inhibitor lock via the system bus.
 * Returns a valid file descriptor (>= 0) on success; close(fd) releases lock.
 * Returns -1 if system bus or logind/elogind is unavailable.
 */
int dbus_logind_inhibit(const char *who, const char *why,
                        const char **acquired_what);

/*
 * Acquire all available session-bus inhibitors (freedesktop ScreenSaver,
 * freedesktop PowerManagement, GNOME SessionManager, MATE SessionManager).
 * Returns the number of session inhibitors acquired (0 if none running).
 */
int dbus_session_inhibit_acquire(dbus_session_inhibit_t *ctx,
                                 const char *app_name, const char *reason);

/* Release all acquired session-bus inhibitors and close the connection. */
void dbus_session_inhibit_release(dbus_session_inhibit_t *ctx);

/*
 * Try to register a freedesktop/KDE StatusNotifierItem (SNI) tray icon.
 * Succeeds only if org.kde.StatusNotifierWatcher is running on the session bus.
 */
bool dbus_sni_init(dbus_sni_t *sni, bool initial_active);

/* Return the session bus socket fd for poll(), or -1 if SNI not active. */
int dbus_sni_fd(const dbus_sni_t *sni);

/* Returns true if SNI already has unread messages buffered in memory. */
bool dbus_sni_has_pending(const dbus_sni_t *sni);

/* Update icon/tooltip state and emit NewIcon + NewToolTip signals. */
void dbus_sni_set_active(dbus_sni_t *sni, bool active);

/* Process incoming D-Bus messages on the SNI socket (non-blocking). */
dbus_sni_event_t dbus_sni_dispatch(dbus_sni_t *sni);

/* Tear down SNI connection. */
void dbus_sni_cleanup(dbus_sni_t *sni);

/* Utility exposed for unit testing: parse a unix: D-Bus address into sun_path */
bool dbus_parse_unix_address(const char *addr, char *out_path, size_t out_cap,
                             bool *is_abstract);

#endif /* XKEEPAWAKE_DBUS_H */
