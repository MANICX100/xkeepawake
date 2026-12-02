#define _GNU_SOURCE
#include "../src/dbus.h"
#include "../src/icon.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Exposed from src/main.c under XKEEPAWAKE_UNIT_TEST */
int64_t parse_duration_seconds(const char *s);

static void test_duration_parser(void) {
    assert(parse_duration_seconds("1") == 1);
    assert(parse_duration_seconds("600") == 600);
    assert(parse_duration_seconds("45s") == 45);
    assert(parse_duration_seconds("30m") == 1800);
    assert(parse_duration_seconds("2h") == 7200);
    assert(parse_duration_seconds("1d") == 86400);
    assert(parse_duration_seconds("1h30m") == 5400);
    assert(parse_duration_seconds("2h15m10s") == 8110);
    assert(parse_duration_seconds("1H2M3S") == 3723);

    /* Invalid inputs */
    assert(parse_duration_seconds("") == -1);
    assert(parse_duration_seconds("0") == -1);
    assert(parse_duration_seconds("0m") == -1);
    assert(parse_duration_seconds("-5") == -1);
    assert(parse_duration_seconds("abc") == -1);
    assert(parse_duration_seconds("10x") == -1);
    assert(parse_duration_seconds("99999999999999999999999") == -1);
    printf("[PASS] test_duration_parser\n");
}

static void test_dbus_address_parser(void) {
    char path[128];
    bool abs_flag = false;

    assert(dbus_parse_unix_address("unix:path=/run/dbus/system_bus_socket",
                                   path, sizeof(path), &abs_flag));
    assert(!abs_flag);
    assert(strcmp(path, "/run/dbus/system_bus_socket") == 0);

    assert(dbus_parse_unix_address("unix:path=/run/user/1000/bus,guid=deadbeef",
                                   path, sizeof(path), &abs_flag));
    assert(!abs_flag);
    assert(strcmp(path, "/run/user/1000/bus") == 0);

    assert(dbus_parse_unix_address("unix:abstract=/tmp/dbus-abc%20123",
                                   path, sizeof(path), &abs_flag));
    assert(abs_flag);
    assert(strcmp(path, "/tmp/dbus-abc 123") == 0);

    assert(dbus_parse_unix_address("tcp:host=127.0.0.1;unix:path=/tmp/mybus",
                                   path, sizeof(path), &abs_flag));
    assert(!abs_flag);
    assert(strcmp(path, "/tmp/mybus") == 0);

    assert(!dbus_parse_unix_address("tcp:host=127.0.0.1", path, sizeof(path), &abs_flag));
    assert(!dbus_parse_unix_address("", path, sizeof(path), &abs_flag));
    printf("[PASS] test_dbus_address_parser\n");
}

static void test_icon_renderer(void) {
    const int sizes[] = { 16, 22, 24, 32 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int sz = sizes[i];
        size_t n = (size_t)sz * (size_t)sz;
        uint8_t  *rgba_on  = calloc(n * 4, 1);
        uint8_t  *rgba_off = calloc(n * 4, 1);
        uint32_t *argb_on  = calloc(n, sizeof(uint32_t));
        uint8_t  *sni_on   = calloc(n * 4, 1);
        assert(rgba_on && rgba_off && argb_on && sni_on);

        icon_render_rgba(rgba_on, sz, sz, true);
        icon_render_rgba(rgba_off, sz, sz, false);
        icon_render_x11_argb32(argb_on, sz, sz, true);
        icon_render_sni_argb32(sni_on, sz, sz, true);

        /* Corners should be fully transparent */
        assert(rgba_on[3] == 0);
        assert(argb_on[0] == 0);
        assert(sni_on[0] == 0);

        /* Active and inactive icons must differ visibly */
        assert(memcmp(rgba_on, rgba_off, n * 4) != 0);

        /* Center of cup must be opaque */
        size_t center = (size_t)((sz * 6 / 10) * sz + (sz * 4 / 10));
        assert(rgba_on[center * 4 + 3] > 200);
        assert((argb_on[center] >> 24) > 200);
        assert(sni_on[center * 4 + 0] > 200); /* big-endian A first */

        free(rgba_on);
        free(rgba_off);
        free(argb_on);
        free(sni_on);
    }
    printf("[PASS] test_icon_renderer\n");
}

int main(void) {
    test_duration_parser();
    test_dbus_address_parser();
    test_icon_renderer();
    printf("All unit tests passed!\n");
    return 0;
}
