#define _GNU_SOURCE
#include "dbus.h"
#include "icon.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * Minimal zero-dependency D-Bus wire protocol (version 1) over AF_UNIX.
 * Supports:
 *   - SASL EXTERNAL authentication + NEGOTIATE_UNIX_FD (SCM_RIGHTS)
 *   - Method calls with synchronous reply matching (bounded timeout)
 *   - Signal emission & incoming method dispatch for StatusNotifierItem (SNI)
 */

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define DBUS_NATIVE_ENDIAN 'B'
#else
#define DBUS_NATIVE_ENDIAN 'l'
#endif

#define DBUS_MSG_METHOD_CALL   1u
#define DBUS_MSG_METHOD_RETURN 2u
#define DBUS_MSG_ERROR         3u
#define DBUS_MSG_SIGNAL        4u

#define DBUS_HDR_PATH          1u
#define DBUS_HDR_INTERFACE     2u
#define DBUS_HDR_MEMBER        3u
#define DBUS_HDR_ERROR_NAME    4u
#define DBUS_HDR_REPLY_SERIAL  5u
#define DBUS_HDR_DESTINATION   6u
#define DBUS_HDR_SENDER        7u
#define DBUS_HDR_SIGNATURE     8u
#define DBUS_HDR_UNIX_FDS      9u

#define DBUS_IO_BUF_CAP        16384u
#define DBUS_MAX_FDS           16
#define DBUS_CALL_TIMEOUT_MS   1500

struct dbus_conn {
    int      fd;
    uint32_t next_serial;
    bool     unix_fd_ok;
    /* Receive buffer */
    uint8_t  rx[DBUS_IO_BUF_CAP];
    size_t   rx_len;
    int      rx_fds[DBUS_MAX_FDS];
    int      rx_nfds;
};

/* ---------------- Dynamic/fixed write buffer ---------------- */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    bool     oom;
} wbuf_t;

static void wbuf_init(wbuf_t *b, uint8_t *buf, size_t cap) {
    b->data = buf;
    b->len  = 0;
    b->cap  = cap;
    b->oom  = false;
}

static void wbuf_align(wbuf_t *b, size_t align) {
    size_t rem = b->len & (align - 1u);
    if (rem == 0) return;
    size_t pad = align - rem;
    if (b->len + pad > b->cap) {
        b->oom = true;
        return;
    }
    memset(b->data + b->len, 0, pad);
    b->len += pad;
}

static void wbuf_bytes(wbuf_t *b, const void *src, size_t n) {
    if (b->oom || b->len + n > b->cap) {
        b->oom = true;
        return;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void wbuf_u8(wbuf_t *b, uint8_t v) {
    wbuf_bytes(b, &v, 1);
}

static void wbuf_u32(wbuf_t *b, uint32_t v) {
    wbuf_align(b, 4);
    wbuf_bytes(b, &v, 4);
}

static void wbuf_i32(wbuf_t *b, int32_t v) {
    wbuf_u32(b, (uint32_t)v);
}

static void wbuf_bool(wbuf_t *b, bool v) {
    wbuf_u32(b, v ? 1u : 0u);
}

static void wbuf_str(wbuf_t *b, const char *s) {
    uint32_t n = (uint32_t)strlen(s);
    wbuf_u32(b, n);
    wbuf_bytes(b, s, n + 1u);
}

static void wbuf_sig(wbuf_t *b, const char *sig) {
    uint8_t n = (uint8_t)strlen(sig);
    wbuf_u8(b, n);
    wbuf_bytes(b, sig, (size_t)n + 1u);
}

static void wbuf_hdr_str(wbuf_t *b, uint8_t code, char type_char, const char *val) {
    if (!val) return;
    wbuf_align(b, 8);
    wbuf_u8(b, code);
    char sig[2] = { type_char, '\0' };
    wbuf_sig(b, sig);
    if (type_char == 'g') {
        wbuf_sig(b, val);
    } else {
        wbuf_str(b, val);
    }
}

static void wbuf_hdr_u32(wbuf_t *b, uint8_t code, uint32_t val) {
    wbuf_align(b, 8);
    wbuf_u8(b, code);
    wbuf_sig(b, "u");
    wbuf_u32(b, val);
}

typedef struct {
    size_t len_pos;
    size_t data_start;
} wbuf_array_t;

static wbuf_array_t wbuf_array_begin(wbuf_t *b, size_t elem_align) {
    wbuf_array_t a;
    wbuf_align(b, 4);
    a.len_pos = b->len;
    wbuf_u32(b, 0);
    wbuf_align(b, elem_align);
    a.data_start = b->len;
    return a;
}

static void wbuf_array_end(wbuf_t *b, wbuf_array_t a) {
    if (b->oom) return;
    uint32_t byte_len = (uint32_t)(b->len - a.data_start);
    memcpy(b->data + a.len_pos, &byte_len, 4);
}

/* Begin a D-Bus message header; returns offset of fields_len (12) */
static uint32_t wbuf_msg_begin(wbuf_t *b, dbus_conn_t *c, uint8_t type,
                               const char *dest, const char *path,
                               const char *iface, const char *member,
                               const char *err_name, uint32_t reply_serial,
                               const char *sig, size_t *out_body_start) {
    uint32_t serial = c->next_serial++;
    if (serial == 0) serial = c->next_serial++;

    wbuf_u8(b, DBUS_NATIVE_ENDIAN);
    wbuf_u8(b, type);
    wbuf_u8(b, 0); /* flags */
    wbuf_u8(b, 1); /* protocol version */
    wbuf_u32(b, 0); /* body length placeholder at offset 4 */
    wbuf_u32(b, serial);

    wbuf_array_t fields = wbuf_array_begin(b, 8);
    if (path)     wbuf_hdr_str(b, DBUS_HDR_PATH, 'o', path);
    if (iface)    wbuf_hdr_str(b, DBUS_HDR_INTERFACE, 's', iface);
    if (member)   wbuf_hdr_str(b, DBUS_HDR_MEMBER, 's', member);
    if (err_name) wbuf_hdr_str(b, DBUS_HDR_ERROR_NAME, 's', err_name);
    if (reply_serial) wbuf_hdr_u32(b, DBUS_HDR_REPLY_SERIAL, reply_serial);
    if (dest)     wbuf_hdr_str(b, DBUS_HDR_DESTINATION, 's', dest);
    if (sig && sig[0] != '\0') wbuf_hdr_str(b, DBUS_HDR_SIGNATURE, 'g', sig);
    wbuf_array_end(b, fields);

    wbuf_align(b, 8);
    *out_body_start = b->len;
    return serial;
}

static void wbuf_msg_finish(wbuf_t *b, size_t body_start) {
    if (b->oom) return;
    uint32_t body_len = (uint32_t)(b->len - body_start);
    memcpy(b->data + 4, &body_len, 4);
}

/* ---------------- Read cursor ---------------- */

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
    bool           swap;
    bool           err;
} rbuf_t;

static void rbuf_init(rbuf_t *r, const uint8_t *data, size_t len, uint8_t endian) {
    r->data = data;
    r->len  = len;
    r->pos  = 0;
    r->swap = (endian != DBUS_NATIVE_ENDIAN);
    r->err  = false;
}

static void rbuf_align(rbuf_t *r, size_t align) {
    size_t rem = r->pos & (align - 1u);
    if (rem == 0) return;
    size_t pad = align - rem;
    if (r->pos + pad > r->len) {
        r->err = true;
        return;
    }
    r->pos += pad;
}

static uint8_t rbuf_u8(rbuf_t *r) {
    if (r->err || r->pos + 1 > r->len) {
        r->err = true;
        return 0;
    }
    return r->data[r->pos++];
}

static uint32_t rbuf_u32(rbuf_t *r) {
    rbuf_align(r, 4);
    if (r->err || r->pos + 4 > r->len) {
        r->err = true;
        return 0;
    }
    uint32_t v;
    memcpy(&v, r->data + r->pos, 4);
    r->pos += 4;
    if (r->swap) v = __builtin_bswap32(v);
    return v;
}

static const char *rbuf_str(rbuf_t *r, uint32_t *out_len) {
    uint32_t n = rbuf_u32(r);
    if (r->err || r->pos + (size_t)n + 1u > r->len) {
        r->err = true;
        return NULL;
    }
    const char *s = (const char *)(r->data + r->pos);
    if (s[n] != '\0') {
        r->err = true;
        return NULL;
    }
    r->pos += (size_t)n + 1u;
    if (out_len) *out_len = n;
    return s;
}

static const char *rbuf_sig(rbuf_t *r) {
    uint8_t n = rbuf_u8(r);
    if (r->err || r->pos + (size_t)n + 1u > r->len) {
        r->err = true;
        return NULL;
    }
    const char *s = (const char *)(r->data + r->pos);
    if (s[n] != '\0') {
        r->err = true;
        return NULL;
    }
    r->pos += (size_t)n + 1u;
    return s;
}

/* ---------------- Address parsing & socket connect ---------------- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool dbus_parse_unix_address(const char *addr, char *out_path, size_t out_cap,
                             bool *is_abstract) {
    if (!addr || !out_path || out_cap < 2 || !is_abstract) return false;

    const char *p = addr;
    while (*p) {
        /* Find end of this address entry (';' separated) */
        const char *entry_end = strchr(p, ';');
        size_t entry_len = entry_end ? (size_t)(entry_end - p) : strlen(p);

        if (entry_len > 5 && strncmp(p, "unix:", 5) == 0) {
            const char *kv = p + 5;
            const char *end = p + entry_len;
            while (kv < end) {
                const char *comma = memchr(kv, ',', (size_t)(end - kv));
                const char *kv_end = comma ? comma : end;
                bool abs_flag = false;
                const char *val = NULL;

                if ((size_t)(kv_end - kv) > 5 && strncmp(kv, "path=", 5) == 0) {
                    val = kv + 5;
                    abs_flag = false;
                } else if ((size_t)(kv_end - kv) > 9 && strncmp(kv, "abstract=", 9) == 0) {
                    val = kv + 9;
                    abs_flag = true;
                }

                if (val) {
                    size_t out_i = 0;
                    for (const char *q = val; q < kv_end; q++) {
                        if (out_i + 1 >= out_cap) return false;
                        if (*q == '%' && q + 2 < kv_end) {
                            int hi = hex_val(q[1]);
                            int lo = hex_val(q[2]);
                            if (hi >= 0 && lo >= 0) {
                                out_path[out_i++] = (char)((hi << 4) | lo);
                                q += 2;
                                continue;
                            }
                        }
                        out_path[out_i++] = *q;
                    }
                    out_path[out_i] = '\0';
                    *is_abstract = abs_flag;
                    return out_i > 0;
                }
                kv = comma ? comma + 1 : end;
            }
        }
        if (!entry_end) break;
        p = entry_end + 1;
    }
    return false;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, p + done, len - done, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT };
                if (poll(&pfd, 1, DBUS_CALL_TIMEOUT_MS) <= 0) return false;
                continue;
            }
            return false;
        }
        done += (size_t)n;
    }
    return true;
}

static bool read_auth_line(int fd, char *line, size_t cap) {
    size_t len = 0;
    while (len + 1 < cap) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, DBUS_CALL_TIMEOUT_MS);
        if (pr <= 0) return false;
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        line[len++] = c;
        if (len >= 2 && line[len - 2] == '\r' && line[len - 1] == '\n') {
            line[len - 2] = '\0';
            return true;
        }
    }
    return false;
}

static void dbus_close(dbus_conn_t *c) {
    if (!c) return;
    for (int i = 0; i < c->rx_nfds; i++) {
        if (c->rx_fds[i] >= 0) close(c->rx_fds[i]);
    }
    if (c->fd >= 0) close(c->fd);
    free(c);
}

/* Parsed incoming D-Bus message header + body view */
typedef struct {
    uint8_t        endian;
    uint8_t        type;
    uint32_t       serial;
    uint32_t       reply_serial;
    uint32_t       unix_fds;
    const char    *path;
    const char    *iface;
    const char    *member;
    const char    *sender;
    const char    *err_name;
    const char    *sig;
    const uint8_t *body;
    size_t         body_len;
    size_t         total_len;
    int            fd; /* extracted UNIX_FD if unix_fds > 0, else -1 */
} dbus_msg_t;

static bool dbus_recv_more(dbus_conn_t *c, int timeout_ms) {
    if (c->rx_len >= sizeof(c->rx)) return false;

    if (timeout_ms >= 0) {
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return false;
    }

    struct iovec iov = {
        .iov_base = c->rx + c->rx_len,
        .iov_len  = sizeof(c->rx) - c->rx_len,
    };
    union {
        struct cmsghdr align;
        uint8_t buf[CMSG_SPACE(sizeof(int) * DBUS_MAX_FDS)];
    } cmsg_buf;

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    ssize_t n;
    do {
        n = recvmsg(c->fd, &msg, MSG_CMSG_CLOEXEC | (timeout_ms == 0 ? MSG_DONTWAIT : 0));
    } while (n < 0 && errno == EINTR);

    if (n <= 0) return false;
    c->rx_len += (size_t)n;

    for (struct cmsghdr *ch = CMSG_FIRSTHDR(&msg); ch; ch = CMSG_NXTHDR(&msg, ch)) {
        if (ch->cmsg_level == SOL_SOCKET && ch->cmsg_type == SCM_RIGHTS) {
            size_t count = (ch->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *fds = (const int *)CMSG_DATA(ch);
            for (size_t i = 0; i < count; i++) {
                if (c->rx_nfds < DBUS_MAX_FDS) {
                    c->rx_fds[c->rx_nfds++] = fds[i];
                } else {
                    close(fds[i]);
                }
            }
        }
    }
    return true;
}

static bool dbus_parse_buffered(dbus_conn_t *c, dbus_msg_t *m) {
    if (c->rx_len < 16) return false;

    uint8_t endian = c->rx[0];
    if (endian != 'l' && endian != 'B') return false;

    rbuf_t r;
    rbuf_init(&r, c->rx, c->rx_len, endian);
    r.pos = 1;
    uint8_t type = rbuf_u8(&r);
    (void)rbuf_u8(&r); /* flags */
    (void)rbuf_u8(&r); /* version */
    uint32_t body_len = rbuf_u32(&r);
    uint32_t serial   = rbuf_u32(&r);
    uint32_t flen     = rbuf_u32(&r);

    size_t hdr_end = 16u + (size_t)flen;
    size_t body_off = (hdr_end + 7u) & ~7u;
    size_t total = body_off + (size_t)body_len;
    if (total > sizeof(c->rx)) return false;
    if (c->rx_len < total) return false;

    memset(m, 0, sizeof(*m));
    m->endian    = endian;
    m->type      = type;
    m->serial    = serial;
    m->body      = c->rx + body_off;
    m->body_len  = body_len;
    m->total_len = total;
    m->fd        = -1;

    /* Parse header fields a(yv) */
    rbuf_t hf;
    rbuf_init(&hf, c->rx, hdr_end, endian);
    hf.pos = 16;
    while (hf.pos < hdr_end && !hf.err) {
        rbuf_align(&hf, 8);
        if (hf.pos >= hdr_end) break;
        uint8_t code = rbuf_u8(&hf);
        const char *vsig = rbuf_sig(&hf);
        if (!vsig || hf.err) break;

        if (vsig[0] == 'o' || vsig[0] == 's') {
            const char *s = rbuf_str(&hf, NULL);
            if (code == DBUS_HDR_PATH)            m->path = s;
            else if (code == DBUS_HDR_INTERFACE)  m->iface = s;
            else if (code == DBUS_HDR_MEMBER)     m->member = s;
            else if (code == DBUS_HDR_ERROR_NAME) m->err_name = s;
            else if (code == DBUS_HDR_SENDER)     m->sender = s;
        } else if (vsig[0] == 'g') {
            const char *s = rbuf_sig(&hf);
            if (code == DBUS_HDR_SIGNATURE) m->sig = s;
        } else if (vsig[0] == 'u') {
            uint32_t u = rbuf_u32(&hf);
            if (code == DBUS_HDR_REPLY_SERIAL)  m->reply_serial = u;
            else if (code == DBUS_HDR_UNIX_FDS) m->unix_fds = u;
        } else {
            break;
        }
    }

    if (m->unix_fds > 0 && c->rx_nfds > 0) {
        m->fd = c->rx_fds[0];
        memmove(&c->rx_fds[0], &c->rx_fds[1],
                (size_t)(c->rx_nfds - 1) * sizeof(int));
        c->rx_nfds--;
    }

    return true;
}

static void dbus_consume_msg(dbus_conn_t *c, const dbus_msg_t *m) {
    if (m->total_len < c->rx_len) {
        memmove(c->rx, c->rx + m->total_len, c->rx_len - m->total_len);
        c->rx_len -= m->total_len;
    } else {
        c->rx_len = 0;
    }
}

static bool dbus_wait_reply(dbus_conn_t *c, uint32_t serial, dbus_msg_t *out,
                            uint8_t *copy_buf, size_t copy_cap) {
    for (int tries = 0; tries < 32; tries++) {
        dbus_msg_t m;
        while (dbus_parse_buffered(c, &m)) {
            if ((m.type == DBUS_MSG_METHOD_RETURN || m.type == DBUS_MSG_ERROR) &&
                m.reply_serial == serial) {
                /* Copy body out before consuming rx buffer */
                if (copy_buf && m.body_len <= copy_cap) {
                    memcpy(copy_buf, m.body, m.body_len);
                    m.body = copy_buf;
                } else if (m.body_len > 0) {
                    m.body = NULL;
                }
                *out = m;
                dbus_consume_msg(c, &m);
                return m.type == DBUS_MSG_METHOD_RETURN;
            }
            /* Unrelated signal/message: drop fd if any and keep reading */
            if (m.fd >= 0) close(m.fd);
            dbus_consume_msg(c, &m);
        }
        if (!dbus_recv_more(c, DBUS_CALL_TIMEOUT_MS)) return false;
    }
    return false;
}

static dbus_conn_t *dbus_connect_addr(const char *addr) {
    char path[108];
    bool is_abstract = false;
    if (!dbus_parse_unix_address(addr, path, sizeof(path), &is_abstract)) {
        return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    socklen_t salen;
    size_t plen = strlen(path);
    if (is_abstract) {
        if (plen + 1 >= sizeof(sa.sun_path)) {
            close(fd);
            return NULL;
        }
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path, plen);
        salen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + plen);
    } else {
        if (plen >= sizeof(sa.sun_path)) {
            close(fd);
            return NULL;
        }
        memcpy(sa.sun_path, path, plen + 1);
        salen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + plen + 1);
    }

    if (connect(fd, (struct sockaddr *)&sa, salen) < 0) {
        close(fd);
        return NULL;
    }

    /* SASL EXTERNAL handshake */
    char uid_dec[32];
    snprintf(uid_dec, sizeof(uid_dec), "%u", (unsigned)getuid());
    char auth_cmd[128];
    size_t pos = 0;
    auth_cmd[pos++] = '\0';
    pos += (size_t)snprintf(auth_cmd + pos, sizeof(auth_cmd) - pos, "AUTH EXTERNAL ");
    for (size_t i = 0; uid_dec[i] && pos + 4 < sizeof(auth_cmd); i++) {
        pos += (size_t)snprintf(auth_cmd + pos, sizeof(auth_cmd) - pos,
                                "%02x", (unsigned char)uid_dec[i]);
    }
    auth_cmd[pos++] = '\r';
    auth_cmd[pos++] = '\n';

    char line[256];
    if (!write_all(fd, auth_cmd, pos) ||
        !read_auth_line(fd, line, sizeof(line)) ||
        strncmp(line, "OK ", 3) != 0) {
        close(fd);
        return NULL;
    }

    bool unix_fd_ok = false;
    if (write_all(fd, "NEGOTIATE_UNIX_FD\r\n", 19) &&
        read_auth_line(fd, line, sizeof(line)) &&
        strncmp(line, "AGREE_UNIX_FD", 13) == 0) {
        unix_fd_ok = true;
    }

    if (!write_all(fd, "BEGIN\r\n", 7)) {
        close(fd);
        return NULL;
    }

    dbus_conn_t *c = calloc(1, sizeof(*c));
    if (!c) {
        close(fd);
        return NULL;
    }
    c->fd          = fd;
    c->next_serial = 1;
    c->unix_fd_ok  = unix_fd_ok;

    /* Mandatory org.freedesktop.DBus.Hello call */
    uint8_t tx[256];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     "org.freedesktop.DBus",
                                     "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus",
                                     "Hello", NULL, 0, NULL, &body_start);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[256];
    dbus_msg_t reply;
    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        dbus_close(c);
        return NULL;
    }
    if (reply.fd >= 0) close(reply.fd);
    return c;
}

static dbus_conn_t *dbus_connect_system(void) {
    const char *env = getenv("DBUS_SYSTEM_BUS_ADDRESS");
    if (env && env[0]) return dbus_connect_addr(env);
    dbus_conn_t *c = dbus_connect_addr("unix:path=/run/dbus/system_bus_socket");
    if (!c) c = dbus_connect_addr("unix:path=/var/run/dbus/system_bus_socket");
    return c;
}

static dbus_conn_t *dbus_connect_session(void) {
    const char *env = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (env && env[0]) return dbus_connect_addr(env);
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0]) {
        char buf[256];
        snprintf(buf, sizeof(buf), "unix:path=%s/bus", xdg);
        return dbus_connect_addr(buf);
    }
    return NULL;
}

/* ---------------- System bus: systemd-logind / elogind ---------------- */

int dbus_logind_inhibit(const char *who, const char *why,
                        const char **acquired_what) {
    dbus_conn_t *c = dbus_connect_system();
    if (!c) return -1;
    if (!c->unix_fd_ok) {
        dbus_close(c);
        return -1;
    }

    static const char *const what_candidates[] = {
        "idle:sleep:handle-lid-switch:handle-suspend-key:handle-hibernate-key",
        "idle:sleep:handle-lid-switch",
        "idle:sleep",
    };

    int result_fd = -1;
    for (size_t i = 0; i < sizeof(what_candidates) / sizeof(what_candidates[0]); i++) {
        uint8_t tx[512];
        wbuf_t wb;
        wbuf_init(&wb, tx, sizeof(tx));
        size_t body_start = 0;
        uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                         "org.freedesktop.login1",
                                         "/org/freedesktop/login1",
                                         "org.freedesktop.login1.Manager",
                                         "Inhibit", NULL, 0, "ssss",
                                         &body_start);
        wbuf_str(&wb, what_candidates[i]);
        wbuf_str(&wb, who);
        wbuf_str(&wb, why);
        wbuf_str(&wb, "block");
        wbuf_msg_finish(&wb, body_start);

        uint8_t reply_body[64];
        dbus_msg_t reply;
        if (!wb.oom && write_all(c->fd, wb.data, wb.len) &&
            dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
            if (reply.fd >= 0) {
                result_fd = reply.fd;
                if (acquired_what) *acquired_what = what_candidates[i];
                break;
            }
        }
    }

    /* logind lock is held by the returned pipe fd; system bus socket can close */
    dbus_close(c);
    return result_fd;
}

/* ---------------- Session bus inhibitors ---------------- */

static bool dbus_call_ss_inhibit(dbus_conn_t *c, const char *dest,
                                 const char *path, const char *iface,
                                 const char *app, const char *reason,
                                 uint32_t *out_cookie) {
    uint8_t tx[512];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     dest, path, iface, "Inhibit",
                                     NULL, 0, "ss", &body_start);
    wbuf_str(&wb, app);
    wbuf_str(&wb, reason);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[64];
    dbus_msg_t reply;
    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        return false;
    }
    if (reply.fd >= 0) close(reply.fd);
    if (!reply.body || reply.body_len < 4) return false;

    rbuf_t rb;
    rbuf_init(&rb, reply.body, reply.body_len, reply.endian);
    *out_cookie = rbuf_u32(&rb);
    return !rb.err;
}

static bool dbus_call_sm_inhibit(dbus_conn_t *c, const char *dest,
                                 const char *path, const char *iface,
                                 const char *app, const char *reason,
                                 uint32_t flags, uint32_t *out_cookie) {
    uint8_t tx[512];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     dest, path, iface, "Inhibit",
                                     NULL, 0, "susu", &body_start);
    wbuf_str(&wb, app);
    wbuf_u32(&wb, 0); /* toplevel_xid */
    wbuf_str(&wb, reason);
    wbuf_u32(&wb, flags);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[64];
    dbus_msg_t reply;
    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        return false;
    }
    if (reply.fd >= 0) close(reply.fd);
    if (!reply.body || reply.body_len < 4) return false;

    rbuf_t rb;
    rbuf_init(&rb, reply.body, reply.body_len, reply.endian);
    *out_cookie = rbuf_u32(&rb);
    return !rb.err;
}

static void dbus_call_uninhibit(dbus_conn_t *c, const char *dest,
                                const char *path, const char *iface,
                                const char *member, uint32_t cookie) {
    uint8_t tx[384];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     dest, path, iface, member,
                                     NULL, 0, "u", &body_start);
    wbuf_u32(&wb, cookie);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[32];
    dbus_msg_t reply;
    if (!wb.oom && write_all(c->fd, wb.data, wb.len) &&
        dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        if (reply.fd >= 0) close(reply.fd);
    }
}

static bool dbus_name_has_owner(dbus_conn_t *c, const char *name) {
    uint8_t tx[256];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     "org.freedesktop.DBus",
                                     "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus",
                                     "NameHasOwner", NULL, 0, "s",
                                     &body_start);
    wbuf_str(&wb, name);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[32];
    dbus_msg_t reply;
    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        return false;
    }
    if (reply.fd >= 0) close(reply.fd);
    if (!reply.body || reply.body_len < 4) return false;
    rbuf_t rb;
    rbuf_init(&rb, reply.body, reply.body_len, reply.endian);
    return rbuf_u32(&rb) != 0;
}

int dbus_session_inhibit_acquire(dbus_session_inhibit_t *ctx,
                                 const char *app_name, const char *reason) {
    memset(ctx, 0, sizeof(*ctx));
    dbus_conn_t *c = dbus_connect_session();
    if (!c) return 0;

    int count = 0;

    /* 1. org.freedesktop.ScreenSaver (KDE, XFCE, LXQt, Cinnamon, MATE) */
    if (dbus_name_has_owner(c, "org.freedesktop.ScreenSaver")) {
        if (dbus_call_ss_inhibit(c, "org.freedesktop.ScreenSaver",
                                 "/org/freedesktop/ScreenSaver",
                                 "org.freedesktop.ScreenSaver",
                                 app_name, reason, &ctx->fdo_screensaver_cookie)) {
            ctx->has_fdo_ss = true;
            snprintf(ctx->fdo_screensaver_path, sizeof(ctx->fdo_screensaver_path),
                     "/org/freedesktop/ScreenSaver");
            count++;
        } else if (dbus_call_ss_inhibit(c, "org.freedesktop.ScreenSaver",
                                        "/ScreenSaver",
                                        "org.freedesktop.ScreenSaver",
                                        app_name, reason,
                                        &ctx->fdo_screensaver_cookie)) {
            ctx->has_fdo_ss = true;
            snprintf(ctx->fdo_screensaver_path, sizeof(ctx->fdo_screensaver_path),
                     "/ScreenSaver");
            count++;
        }
    }

    /* 2. org.freedesktop.PowerManagement.Inhibit (XFCE PM, KDE PowerDevil) */
    if (dbus_name_has_owner(c, "org.freedesktop.PowerManagement.Inhibit")) {
        if (dbus_call_ss_inhibit(c, "org.freedesktop.PowerManagement.Inhibit",
                                 "/org/freedesktop/PowerManagement/Inhibit",
                                 "org.freedesktop.PowerManagement.Inhibit",
                                 app_name, reason, &ctx->fdo_pm_cookie)) {
            ctx->has_fdo_pm = true;
            count++;
        }
    }

    /* 3. org.gnome.SessionManager (GNOME, Budgie, Pantheon; flags 4=suspend | 8=idle) */
    if (dbus_name_has_owner(c, "org.gnome.SessionManager")) {
        if (dbus_call_sm_inhibit(c, "org.gnome.SessionManager",
                                 "/org/gnome/SessionManager",
                                 "org.gnome.SessionManager",
                                 app_name, reason, 4u | 8u, &ctx->gnome_sm_cookie)) {
            ctx->has_gnome_sm = true;
            count++;
        }
    }

    /* 4. org.mate.SessionManager (MATE; flags 4=suspend | 8=idle) */
    if (dbus_name_has_owner(c, "org.mate.SessionManager")) {
        if (dbus_call_sm_inhibit(c, "org.mate.SessionManager",
                                 "/org/mate/SessionManager",
                                 "org.mate.SessionManager",
                                 app_name, reason, 4u | 8u, &ctx->mate_sm_cookie)) {
            ctx->has_mate_sm = true;
            count++;
        }
    }

    if (count > 0) {
        ctx->session = c;
    } else {
        /* No session inhibitors running (e.g. pure IceWM): close socket to save RAM */
        dbus_close(c);
    }
    return count;
}

void dbus_session_inhibit_release(dbus_session_inhibit_t *ctx) {
    if (!ctx || !ctx->session) return;
    dbus_conn_t *c = ctx->session;

    if (ctx->has_fdo_ss) {
        dbus_call_uninhibit(c, "org.freedesktop.ScreenSaver",
                            ctx->fdo_screensaver_path,
                            "org.freedesktop.ScreenSaver",
                            "UnInhibit", ctx->fdo_screensaver_cookie);
    }
    if (ctx->has_fdo_pm) {
        dbus_call_uninhibit(c, "org.freedesktop.PowerManagement.Inhibit",
                            "/org/freedesktop/PowerManagement/Inhibit",
                            "org.freedesktop.PowerManagement.Inhibit",
                            "UnInhibit", ctx->fdo_pm_cookie);
    }
    if (ctx->has_gnome_sm) {
        dbus_call_uninhibit(c, "org.gnome.SessionManager",
                            "/org/gnome/SessionManager",
                            "org.gnome.SessionManager",
                            "Uninhibit", ctx->gnome_sm_cookie);
    }
    if (ctx->has_mate_sm) {
        dbus_call_uninhibit(c, "org.mate.SessionManager",
                            "/org/mate/SessionManager",
                            "org.mate.SessionManager",
                            "Uninhibit", ctx->mate_sm_cookie);
    }

    dbus_close(c);
    memset(ctx, 0, sizeof(*ctx));
}

/* ---------------- StatusNotifierItem (SNI) Fallback Tray ---------------- */

static const char SNI_INTROSPECT_XML[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    "  <interface name=\"org.kde.StatusNotifierItem\">\n"
    "    <property name=\"Category\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"Id\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"Title\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"Status\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"WindowId\" type=\"i\" access=\"read\"/>\n"
    "    <property name=\"IconName\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"IconPixmap\" type=\"a(iiay)\" access=\"read\"/>\n"
    "    <property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>\n"
    "    <property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/>\n"
    "    <method name=\"Activate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "    <method name=\"SecondaryActivate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "    <method name=\"ContextMenu\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>\n"
    "    <signal name=\"NewIcon\"/>\n"
    "    <signal name=\"NewToolTip\"/>\n"
    "    <signal name=\"NewStatus\"><arg name=\"status\" type=\"s\"/></signal>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.DBus.Properties\">\n"
    "    <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"v\" direction=\"out\"/></method>\n"
    "    <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/>"
    "<arg type=\"a{sv}\" direction=\"out\"/></method>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
    "    <method name=\"Introspect\"><arg type=\"s\" direction=\"out\"/></method>\n"
    "  </interface>\n"
    "</node>\n";

#define SNI_ICON_SIZE 22

static void wbuf_sni_icon_pixmap_val(wbuf_t *wb, bool active) {
    uint8_t pix[SNI_ICON_SIZE * SNI_ICON_SIZE * 4];
    icon_render_sni_argb32(pix, SNI_ICON_SIZE, SNI_ICON_SIZE, active);

    wbuf_array_t outer = wbuf_array_begin(wb, 8);
    wbuf_align(wb, 8);
    wbuf_i32(wb, SNI_ICON_SIZE);
    wbuf_i32(wb, SNI_ICON_SIZE);
    wbuf_u32(wb, (uint32_t)sizeof(pix));
    wbuf_bytes(wb, pix, sizeof(pix));
    wbuf_array_end(wb, outer);
}

static void wbuf_sni_tooltip_val(wbuf_t *wb, bool active) {
    wbuf_align(wb, 8);
    wbuf_str(wb, ""); /* icon name */
    wbuf_array_t empty_pix = wbuf_array_begin(wb, 8);
    wbuf_array_end(wb, empty_pix);
    wbuf_str(wb, active ? "xkeepawake — Active" : "xkeepawake — Paused");
    wbuf_str(wb, active
        ? "All sleep & screen blanking blocked (click to pause, middle-click to quit)"
        : "Sleep allowed (click to keep awake, middle-click to quit)");
}

static bool wbuf_sni_prop_variant(wbuf_t *wb, const char *prop, bool active) {
    if (strcmp(prop, "Category") == 0) {
        wbuf_sig(wb, "s"); wbuf_str(wb, "ApplicationStatus");
    } else if (strcmp(prop, "Id") == 0) {
        wbuf_sig(wb, "s"); wbuf_str(wb, "xkeepawake");
    } else if (strcmp(prop, "Title") == 0) {
        wbuf_sig(wb, "s"); wbuf_str(wb, "xkeepawake");
    } else if (strcmp(prop, "Status") == 0) {
        wbuf_sig(wb, "s"); wbuf_str(wb, "Active");
    } else if (strcmp(prop, "IconName") == 0) {
        wbuf_sig(wb, "s"); wbuf_str(wb, "");
    } else if (strcmp(prop, "WindowId") == 0) {
        wbuf_sig(wb, "i"); wbuf_i32(wb, 0);
    } else if (strcmp(prop, "ItemIsMenu") == 0) {
        wbuf_sig(wb, "b"); wbuf_bool(wb, false);
    } else if (strcmp(prop, "IconPixmap") == 0) {
        wbuf_sig(wb, "a(iiay)");
        wbuf_sni_icon_pixmap_val(wb, active);
    } else if (strcmp(prop, "ToolTip") == 0) {
        wbuf_sig(wb, "(sa(iiay)ss)");
        wbuf_sni_tooltip_val(wb, active);
    } else {
        return false;
    }
    return true;
}

static void sni_emit_signal(dbus_sni_t *sni, const char *member) {
    if (!sni || !sni->conn || !sni->registered) return;
    uint8_t tx[256];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    (void)wbuf_msg_begin(&wb, sni->conn, DBUS_MSG_SIGNAL,
                         NULL, "/StatusNotifierItem",
                         "org.kde.StatusNotifierItem", member,
                         NULL, 0, NULL, &body_start);
    wbuf_msg_finish(&wb, body_start);
    if (!wb.oom) (void)write_all(sni->conn->fd, wb.data, wb.len);
}

bool dbus_sni_init(dbus_sni_t *sni, bool initial_active) {
    memset(sni, 0, sizeof(*sni));
    sni->active = initial_active;

    dbus_conn_t *c = dbus_connect_session();
    if (!c) return false;

    if (!dbus_name_has_owner(c, "org.kde.StatusNotifierWatcher")) {
        dbus_close(c);
        return false;
    }

    snprintf(sni->service_name, sizeof(sni->service_name),
             "org.kde.StatusNotifierItem-%u-1", (unsigned)getpid());

    /* RequestName */
    uint8_t tx[512];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    uint32_t serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                                     "org.freedesktop.DBus",
                                     "/org/freedesktop/DBus",
                                     "org.freedesktop.DBus",
                                     "RequestName", NULL, 0, "su",
                                     &body_start);
    wbuf_str(&wb, sni->service_name);
    wbuf_u32(&wb, 0);
    wbuf_msg_finish(&wb, body_start);

    uint8_t reply_body[64];
    dbus_msg_t reply;
    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        dbus_close(c);
        return false;
    }
    if (reply.fd >= 0) close(reply.fd);

    /* RegisterStatusNotifierItem */
    wbuf_init(&wb, tx, sizeof(tx));
    serial = wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_CALL,
                            "org.kde.StatusNotifierWatcher",
                            "/StatusNotifierWatcher",
                            "org.kde.StatusNotifierWatcher",
                            "RegisterStatusNotifierItem",
                            NULL, 0, "s", &body_start);
    wbuf_str(&wb, "/StatusNotifierItem");
    wbuf_msg_finish(&wb, body_start);

    if (wb.oom || !write_all(c->fd, wb.data, wb.len) ||
        !dbus_wait_reply(c, serial, &reply, reply_body, sizeof(reply_body))) {
        dbus_close(c);
        return false;
    }
    if (reply.fd >= 0) close(reply.fd);

    sni->conn = c;
    sni->registered = true;
    return true;
}

int dbus_sni_fd(const dbus_sni_t *sni) {
    if (!sni || !sni->conn || !sni->registered) return -1;
    return sni->conn->fd;
}

bool dbus_sni_has_pending(const dbus_sni_t *sni) {
    if (!sni || !sni->conn || !sni->registered) return false;
    return sni->conn->rx_len > 0;
}

void dbus_sni_set_active(dbus_sni_t *sni, bool active) {
    if (!sni || !sni->registered) return;
    if (sni->active == active) return;
    sni->active = active;
    sni_emit_signal(sni, "NewIcon");
    sni_emit_signal(sni, "NewToolTip");
}

static void sni_send_empty_reply(dbus_conn_t *c, const dbus_msg_t *req) {
    uint8_t tx[256];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    (void)wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_RETURN,
                         req->sender, NULL, NULL, NULL,
                         NULL, req->serial, NULL, &body_start);
    wbuf_msg_finish(&wb, body_start);
    if (!wb.oom) (void)write_all(c->fd, wb.data, wb.len);
}

static void sni_send_error(dbus_conn_t *c, const dbus_msg_t *req,
                           const char *err_name, const char *err_msg) {
    uint8_t tx[384];
    wbuf_t wb;
    wbuf_init(&wb, tx, sizeof(tx));
    size_t body_start = 0;
    (void)wbuf_msg_begin(&wb, c, DBUS_MSG_ERROR,
                         req->sender, NULL, NULL, NULL,
                         err_name, req->serial, "s", &body_start);
    wbuf_str(&wb, err_msg);
    wbuf_msg_finish(&wb, body_start);
    if (!wb.oom) (void)write_all(c->fd, wb.data, wb.len);
}

dbus_sni_event_t dbus_sni_dispatch(dbus_sni_t *sni) {
    if (!sni || !sni->conn || !sni->registered) return DBUS_SNI_EVENT_NONE;
    dbus_conn_t *c = sni->conn;

    /* Drain available bytes non-blocking */
    (void)dbus_recv_more(c, 0);

    dbus_sni_event_t ev = DBUS_SNI_EVENT_NONE;
    dbus_msg_t m;
    while (dbus_parse_buffered(c, &m)) {
        if (m.fd >= 0) close(m.fd);

        if (m.type == DBUS_MSG_METHOD_CALL && m.member) {
            uint8_t tx[4096];
            wbuf_t wb;
            wbuf_init(&wb, tx, sizeof(tx));
            size_t body_start = 0;

            if (m.iface && strcmp(m.iface, "org.freedesktop.DBus.Properties") == 0) {
                rbuf_t rb;
                rbuf_init(&rb, m.body, m.body_len, m.endian);
                if (strcmp(m.member, "Get") == 0) {
                    (void)rbuf_str(&rb, NULL); /* interface */
                    const char *prop = rbuf_str(&rb, NULL);
                    if (prop && !rb.err) {
                        (void)wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_RETURN,
                                             m.sender, NULL, NULL, NULL,
                                             NULL, m.serial, "v", &body_start);
                        if (wbuf_sni_prop_variant(&wb, prop, sni->active) && !wb.oom) {
                            wbuf_msg_finish(&wb, body_start);
                            (void)write_all(c->fd, wb.data, wb.len);
                        } else {
                            sni_send_error(c, &m,
                                           "org.freedesktop.DBus.Error.UnknownProperty",
                                           "Unknown property");
                        }
                    } else {
                        sni_send_error(c, &m, "org.freedesktop.DBus.Error.InvalidArgs",
                                       "Invalid args");
                    }
                } else if (strcmp(m.member, "GetAll") == 0) {
                    static const char *const props[] = {
                        "Category", "Id", "Title", "Status", "IconName",
                        "WindowId", "ItemIsMenu", "IconPixmap", "ToolTip"
                    };
                    (void)wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_RETURN,
                                         m.sender, NULL, NULL, NULL,
                                         NULL, m.serial, "a{sv}", &body_start);
                    wbuf_array_t dict = wbuf_array_begin(&wb, 8);
                    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
                        wbuf_align(&wb, 8);
                        wbuf_str(&wb, props[i]);
                        wbuf_sni_prop_variant(&wb, props[i], sni->active);
                    }
                    wbuf_array_end(&wb, dict);
                    wbuf_msg_finish(&wb, body_start);
                    if (!wb.oom) (void)write_all(c->fd, wb.data, wb.len);
                } else {
                    sni_send_error(c, &m, "org.freedesktop.DBus.Error.UnknownMethod",
                                   "Unknown method");
                }
            } else if (m.iface &&
                       strcmp(m.iface, "org.freedesktop.DBus.Introspectable") == 0 &&
                       strcmp(m.member, "Introspect") == 0) {
                (void)wbuf_msg_begin(&wb, c, DBUS_MSG_METHOD_RETURN,
                                     m.sender, NULL, NULL, NULL,
                                     NULL, m.serial, "s", &body_start);
                wbuf_str(&wb, SNI_INTROSPECT_XML);
                wbuf_msg_finish(&wb, body_start);
                if (!wb.oom) (void)write_all(c->fd, wb.data, wb.len);
            } else if (strcmp(m.member, "Activate") == 0) {
                sni_send_empty_reply(c, &m);
                ev = DBUS_SNI_EVENT_TOGGLE;
            } else if (strcmp(m.member, "SecondaryActivate") == 0) {
                sni_send_empty_reply(c, &m);
                ev = DBUS_SNI_EVENT_QUIT;
            } else if (strcmp(m.member, "ContextMenu") == 0 ||
                       strcmp(m.member, "Scroll") == 0) {
                sni_send_empty_reply(c, &m);
            } else {
                sni_send_error(c, &m, "org.freedesktop.DBus.Error.UnknownMethod",
                               "Unknown method");
            }
        }
        dbus_consume_msg(c, &m);
    }

    return ev;
}

void dbus_sni_cleanup(dbus_sni_t *sni) {
    if (!sni) return;
    dbus_close(sni->conn);
    memset(sni, 0, sizeof(*sni));
}
