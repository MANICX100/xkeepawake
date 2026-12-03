#define _GNU_SOURCE
#include "dbus.h"
#include "inhibit.h"
#include "x11.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define XKEEPAWAKE_VERSION     "1.0.0"
#define X11_PING_INTERVAL_MS   50000LL

/*
 * Parse human-friendly duration string into seconds.
 * Examples: "300", "45s", "30m", "2h", "1h30m", "2h15m10s".
 * Returns -1 on invalid input.
 */
int64_t parse_duration_seconds(const char *s) {
    if (!s || !s[0]) return -1;
    int64_t total = 0;
    const char *p = s;

    while (*p) {
        if (*p < '0' || *p > '9') return -1;
        int64_t val = 0;
        while (*p >= '0' && *p <= '9') {
            int digit = *p - '0';
            if (val > (INT64_MAX - digit) / 10) return -1;
            val = val * 10 + digit;
            p++;
        }
        int64_t mult = 1;
        if (*p == 's' || *p == 'S') {
            mult = 1;
            p++;
        } else if (*p == 'm' || *p == 'M') {
            mult = 60;
            p++;
        } else if (*p == 'h' || *p == 'H') {
            mult = 3600;
            p++;
        } else if (*p == 'd' || *p == 'D') {
            mult = 86400;
            p++;
        } else if (*p != '\0') {
            return -1;
        }
        if (val > INT64_MAX / mult || total > INT64_MAX - val * mult) {
            return -1;
        }
        total += val * mult;
    }
    return total > 0 ? total : -1;
}

#ifndef XKEEPAWAKE_UNIT_TEST

/* Async-signal-safe self-pipe for SIGINT, SIGTERM, SIGHUP, SIGUSR1 */
static int g_sig_pipe[2] = { -1, -1 };

static void handle_signal(int sig) {
    uint8_t b = (uint8_t)sig;
    if (g_sig_pipe[1] >= 0) {
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}

static bool setup_signals(void) {
    if (pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0) return false;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP,  &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    return true;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void print_usage(FILE *out) {
    fprintf(out,
        "xkeepawake %s — Ultra-lightweight Linux sleep & blanking preventer\n\n"
        "Usage: xkeepawake [OPTIONS]\n\n"
        "Options:\n"
        "  -p, --paused          Start paused (toggle active from tray or SIGUSR1)\n"
        "  -n, --no-tray         Run headless without a system tray icon\n"
        "  -t, --timeout <DUR>   Automatically exit after duration (e.g. 30m, 2h, 1h30m, 600)\n"
        "  -v, --verbose         Log inhibitor & tray events to stderr\n"
        "  -q, --quiet           Suppress informational output\n"
        "  -V, --version         Print version and exit\n"
        "  -h, --help            Show this help message and exit\n\n"
        "Tray controls:\n"
        "  Left-click            Toggle Keep Awake ON / OFF\n"
        "  Right-click           Open menu (Toggle / Quit)\n"
        "  Middle-click          Quit cleanly and restore power settings\n\n"
        "Signals:\n"
        "  SIGUSR1               Toggle Keep Awake ON / OFF\n"
        "  SIGINT/SIGTERM/SIGHUP Release all locks, restore DPMS/screensaver, exit\n",
        XKEEPAWAKE_VERSION);
}

static void apply_toggle(inhibit_ctx_t *inh, x11_ctx_t *x11, dbus_sni_t *sni,
                         int64_t *next_ping, bool verbose) {
    bool next_state = !inh->active;
    inhibit_set(inh, next_state);
    x11_tray_set_active(x11, next_state);
    dbus_sni_set_active(sni, next_state);
    if (next_state) {
        *next_ping = monotonic_ms() + X11_PING_INTERVAL_MS;
    }
    if (verbose) {
        fprintf(stderr, "xkeepawake: toggled -> %s\n",
                next_state ? "ACTIVE" : "PAUSED");
    }
}

int main(int argc, char **argv) {
    bool start_paused = false;
    bool enable_tray  = true;
    bool verbose      = false;
    bool quiet        = false;
    int64_t timeout_s = 0;

    static const struct option long_opts[] = {
        { "paused",  no_argument,       NULL, 'p' },
        { "no-tray", no_argument,       NULL, 'n' },
        { "timeout", required_argument, NULL, 't' },
        { "verbose", no_argument,       NULL, 'v' },
        { "quiet",   no_argument,       NULL, 'q' },
        { "version", no_argument,       NULL, 'V' },
        { "help",    no_argument,       NULL, 'h' },
        { NULL,      0,                 NULL,  0  },
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "pnt:vqVh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'p': start_paused = true; break;
        case 'n': enable_tray  = false; break;
        case 'v': verbose      = true; break;
        case 'q': quiet        = true; break;
        case 'V':
            printf("xkeepawake %s\n", XKEEPAWAKE_VERSION);
            return 0;
        case 'h':
            print_usage(stdout);
            return 0;
        case 't':
            timeout_s = parse_duration_seconds(optarg);
            if (timeout_s <= 0) {
                fprintf(stderr, "xkeepawake: invalid timeout '%s' (expected e.g. 30m, 2h, 600)\n",
                        optarg);
                return 2;
            }
            break;
        default:
            print_usage(stderr);
            return 2;
        }
    }

    if (quiet) verbose = false;

    if (!setup_signals()) {
        perror("xkeepawake: pipe2");
        return 1;
    }

    bool initial_active = !start_paused;

    /* Connect X11 if DISPLAY is available (works gracefully without X11 too) */
    x11_ctx_t *x11 = x11_init(enable_tray, initial_active, verbose);

    /*
     * DE-agnostic tray selection:
     *   1. XEmbed (_NET_SYSTEM_TRAY_S<screen>) — IceWM, XFCE, MATE, LXDE,
     *      LXQt, Openbox/tint2, Fluxbox, i3bar, Polybar, Awesome, dwm, KDE X11.
     *   2. StatusNotifierItem (SNI) fallback — Wayland (Sway/Waybar, Hyprland,
     *      KDE Wayland) or GNOME AppIndicator when XEmbed tray is absent.
     */
    dbus_sni_t sni;
    memset(&sni, 0, sizeof(sni));
    if (enable_tray && !x11_tray_is_docked(x11)) {
        if (dbus_sni_init(&sni, initial_active) && verbose) {
            fprintf(stderr, "xkeepawake: registered StatusNotifierItem (SNI) tray icon\n");
        }
    }

    inhibit_ctx_t inh;
    inhibit_init(&inh, x11, verbose);
    inhibit_set(&inh, initial_active);

    if (verbose) {
        fprintf(stderr, "xkeepawake %s started (%s)\n",
                XKEEPAWAKE_VERSION, initial_active ? "ACTIVE" : "PAUSED");
    }

    int64_t now_ms      = monotonic_ms();
    int64_t deadline_ms = timeout_s > 0 ? (now_ms + timeout_s * 1000LL) : 0;
    int64_t next_ping   = now_ms + X11_PING_INTERVAL_MS;

    bool running = true;
    while (running) {
        /*
         * Drain any events already buffered in userspace before poll():
         * xcb_wait_for_reply() (e.g. during x11_set_inhibit/ping) reads events
         * off the socket into XCB's internal queue, leaving the fd empty.
         * Zero syscalls when nothing is queued.
         */
        if (x11 != NULL) {
            x11_event_t qev = x11_dispatch_queued(x11);
            if (qev == X11_EVENT_TOGGLE) {
                apply_toggle(&inh, x11, &sni, &next_ping, verbose);
                continue;
            } else if (qev == X11_EVENT_QUIT) {
                running = false;
                break;
            } else if (qev == X11_EVENT_DISCONNECTED) {
                if (verbose) {
                    fprintf(stderr, "xkeepawake: X11 display closed, exiting\n");
                }
                running = false;
                break;
            }
        }

        if (dbus_sni_has_pending(&sni)) {
            dbus_sni_event_t sev = dbus_sni_dispatch(&sni);
            if (sev == DBUS_SNI_EVENT_TOGGLE) {
                apply_toggle(&inh, x11, &sni, &next_ping, verbose);
                continue;
            } else if (sev == DBUS_SNI_EVENT_QUIT) {
                running = false;
                break;
            }
        }

        struct pollfd pfds[3];
        int nfds = 0;

        int idx_sig = nfds++;
        pfds[idx_sig].fd     = g_sig_pipe[0];
        pfds[idx_sig].events = POLLIN;

        int idx_x11 = -1;
        int xfd = x11_fd(x11);
        if (xfd >= 0) {
            idx_x11 = nfds++;
            pfds[idx_x11].fd     = xfd;
            pfds[idx_x11].events = POLLIN;
        }

        int idx_sni = -1;
        int sfd = dbus_sni_fd(&sni);
        if (sfd >= 0) {
            idx_sni = nfds++;
            pfds[idx_sni].fd     = sfd;
            pfds[idx_sni].events = POLLIN;
        }

        /* Compute exact sleep timeout: -1 (infinite, 0 wakeups!) when paused & no deadline */
        int poll_ms = -1;
        now_ms = monotonic_ms();

        if (deadline_ms > 0) {
            int64_t rem = deadline_ms - now_ms;
            if (rem <= 0) {
                running = false;
                break;
            }
            poll_ms = rem > INT_MAX ? INT_MAX : (int)rem;
        }

        if (inh.active && x11 != NULL) {
            int64_t rem_ping = next_ping - now_ms;
            if (rem_ping <= 0) {
                inhibit_ping(&inh);
                next_ping = now_ms + X11_PING_INTERVAL_MS;
                /* Loop back to drain any XCB events queued during ping_xscreensaver */
                continue;
            }
            if (poll_ms < 0 || rem_ping < poll_ms) {
                poll_ms = (int)rem_ping;
            }
        }

        int pr = poll(pfds, (nfds_t)nfds, poll_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        bool toggle_requested = false;

        /* 1. Handle signals */
        if (pfds[idx_sig].revents & POLLIN) {
            uint8_t sig_buf[16];
            ssize_t n = read(g_sig_pipe[0], sig_buf, sizeof(sig_buf));
            for (ssize_t i = 0; i < n; i++) {
                if (sig_buf[i] == (uint8_t)SIGUSR1) {
                    toggle_requested = true;
                } else {
                    running = false;
                }
            }
        }

        /* 2. Handle X11 / XEmbed tray events */
        if (idx_x11 >= 0 && (pfds[idx_x11].revents & (POLLIN | POLLHUP | POLLERR))) {
            x11_event_t xev = x11_dispatch(x11);
            if (xev == X11_EVENT_TOGGLE) {
                toggle_requested = true;
            } else if (xev == X11_EVENT_QUIT) {
                running = false;
            } else if (xev == X11_EVENT_DISCONNECTED) {
                if (verbose) {
                    fprintf(stderr, "xkeepawake: X11 display closed, exiting\n");
                }
                running = false;
            }
        }

        /* 3. Handle SNI D-Bus tray events */
        if (idx_sni >= 0 && (pfds[idx_sni].revents & (POLLIN | POLLHUP | POLLERR))) {
            dbus_sni_event_t sev = dbus_sni_dispatch(&sni);
            if (sev == DBUS_SNI_EVENT_TOGGLE) {
                toggle_requested = true;
            } else if (sev == DBUS_SNI_EVENT_QUIT) {
                running = false;
            }
            if (pfds[idx_sni].revents & (POLLHUP | POLLERR)) {
                dbus_sni_cleanup(&sni);
            }
        }

        if (!running) break;

        /* Apply toggle if requested */
        if (toggle_requested) {
            apply_toggle(&inh, x11, &sni, &next_ping, verbose);
        }

        /* Periodic X11 screensaver reset while active */
        now_ms = monotonic_ms();
        if (inh.active && x11 != NULL && now_ms >= next_ping) {
            inhibit_ping(&inh);
            next_ping = now_ms + X11_PING_INTERVAL_MS;
        }

        if (deadline_ms > 0 && now_ms >= deadline_ms) {
            if (verbose) {
                fprintf(stderr, "xkeepawake: timeout reached, exiting\n");
            }
            running = false;
        }
    }

    /* Clean shutdown: restore DPMS, screensaver, release all D-Bus locks */
    inhibit_cleanup(&inh);
    dbus_sni_cleanup(&sni);
    x11_cleanup(x11);
    if (g_sig_pipe[0] >= 0) close(g_sig_pipe[0]);
    if (g_sig_pipe[1] >= 0) close(g_sig_pipe[1]);
    return 0;
}
#endif /* XKEEPAWAKE_UNIT_TEST */
