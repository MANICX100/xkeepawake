#ifndef XKEEPAWAKE_ICON_H
#define XKEEPAWAKE_ICON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Render the procedural coffee-cup tray icon into a caller-provided RGBA8888
 * buffer (4 bytes per pixel: [R, G, B, A], straight alpha).
 *
 * active == true  -> warm amber/gold cup with rising steam wisps
 * active == false -> muted slate-grey cup with diagonal slash, no steam
 */
void icon_render_rgba(uint8_t *rgba_out, int width, int height, bool active);

/*
 * Render directly into host-endian premultiplied ARGB32 pixels suitable for
 * X11 32-bit TrueColor visuals (R=0xff0000, G=0x00ff00, B=0x0000ff).
 */
void icon_render_x11_argb32(uint32_t *argb_out, int width, int height,
                            bool active);

/*
 * Render directly into big-endian (network byte order) straight-alpha ARGB32
 * bytes [A, R, G, B] as required by freedesktop StatusNotifierItem IconPixmap.
 */
void icon_render_sni_argb32(uint8_t *argb_be_out, int width, int height,
                            bool active);

#endif /* XKEEPAWAKE_ICON_H */
