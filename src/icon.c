#include "icon.h"

/*
 * Zero-dependency supersampled SDF coffee-cup icon renderer.
 * Avoids libm completely using a tiny exact Newton-Raphson sqrtf helper.
 */

static inline float my_fabsf(float x) {
    return x < 0.0f ? -x : x;
}

static inline float my_minf(float a, float b) {
    return a < b ? a : b;
}

static inline float my_maxf(float a, float b) {
    return a > b ? a : b;
}

static inline float my_clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float my_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    /* Fast IEEE-754 initial guess + 3 Newton-Raphson iterations -> full fp32 accuracy */
    union { float f; uint32_t i; } u = { x };
    u.i = 0x1fbd1df5u + (u.i >> 1);
    float y = u.f;
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}

/* Signed distance to an axis-aligned rounded box centered at (cx, cy) */
static inline float sd_round_box(float px, float py, float cx, float cy,
                                 float hx, float hy, float r) {
    float dx = my_fabsf(px - cx) - (hx - r);
    float dy = my_fabsf(py - cy) - (hy - r);
    float ox = my_maxf(dx, 0.0f);
    float oy = my_maxf(dy, 0.0f);
    return my_sqrtf(ox * ox + oy * oy) + my_minf(my_maxf(dx, dy), 0.0f) - r;
}

/* Distance to a line segment AB */
static inline float sd_segment(float px, float py,
                               float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-8f ? my_clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return my_sqrtf(dx * dx + dy * dy);
}

/* Distance to a gentle S-shaped vertical steam wisp centered at x0, y in [y0, y1] */
static inline float sd_steam_wisp(float px, float py, float x0, float y0, float y1) {
    /* Approximate wave with 3 connected segments for crisp rendering & zero trig */
    float ym1 = y0 + (y1 - y0) * 0.33f;
    float ym2 = y0 + (y1 - y0) * 0.67f;
    float amp = 0.032f;
    float d1 = sd_segment(px, py, x0 + amp * 0.4f, y0, x0 - amp, ym1);
    float d2 = sd_segment(px, py, x0 - amp, ym1, x0 + amp, ym2);
    float d3 = sd_segment(px, py, x0 + amp, ym2, x0 - amp * 0.4f, y1);
    return my_minf(d1, my_minf(d2, d3));
}

/* Evaluate one subpixel sample at normalized coordinates (u, v) in [0, 1]^2 */
static void sample_icon(float u, float v, bool active,
                        float *out_r, float *out_g, float *out_b, float *out_a) {
    /* Cup body: flat top at v=0.39, gently rounded bottom at v=0.80 */
    float cup_box = sd_round_box(u, v, 0.43f, 0.595f, 0.27f, 0.205f, 0.095f);
    /* Square off the upper corners of the mug while keeping bottom rounded */
    float cup_top = sd_round_box(u, v, 0.43f, 0.47f, 0.27f, 0.08f, 0.025f);
    float d_cup = my_minf(cup_box, cup_top);

    /* Handle on the right: ring around (0.71, 0.58) */
    float handle_outer = sd_round_box(u, v, 0.72f, 0.575f, 0.145f, 0.115f, 0.085f);
    float handle_inner = sd_round_box(u, v, 0.72f, 0.575f, 0.082f, 0.055f, 0.040f);
    float d_handle = my_maxf(handle_outer, -handle_inner);
    /* Clip left side of handle where it merges into cup body */
    d_handle = my_maxf(d_handle, 0.65f - u);

    /* Saucer under cup */
    float d_saucer = sd_round_box(u, v, 0.45f, 0.875f, 0.34f, 0.042f, 0.038f);

    float d_mug = my_minf(my_minf(d_cup, d_handle), d_saucer);

    /* Steam wisps (active only) */
    float d_steam = 1.0f;
    if (active) {
        float w1 = sd_steam_wisp(u, v, 0.29f, 0.13f, 0.31f) - 0.030f;
        float w2 = sd_steam_wisp(u, v, 0.43f, 0.08f, 0.31f) - 0.032f;
        float w3 = sd_steam_wisp(u, v, 0.57f, 0.13f, 0.31f) - 0.030f;
        d_steam = my_minf(w1, my_minf(w2, w3));
    }

    /* Diagonal pause slash (inactive only) */
    float d_slash = 1.0f;
    if (!active) {
        d_slash = sd_segment(u, v, 0.15f, 0.15f, 0.85f, 0.85f) - 0.042f;
    }

    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
    const float outline = 0.038f;

    if (active) {
        /* 1. Dark outline halo around mug & steam for high contrast on dark AND light trays */
        if (d_mug < outline || d_steam < outline * 0.85f) {
            r = 0.12f; g = 0.07f; b = 0.03f; a = 1.0f;
        }
        /* 2. Warm amber/gold mug fill with subtle top-left highlight */
        if (d_mug < 0.0f) {
            float shade = my_clampf(1.0f - (v - 0.39f) * 0.65f - (u - 0.25f) * 0.25f, 0.55f, 1.15f);
            r = my_minf(1.0f, 0.96f * shade);
            g = my_minf(1.0f, 0.65f * shade);
            b = my_minf(1.0f, 0.08f * shade);
            a = 1.0f;
            /* Bright rim highlight at top of cup */
            if (d_cup < 0.0f && v < 0.445f && u > 0.18f && u < 0.68f) {
                r = 1.0f; g = 0.92f; b = 0.58f;
            }
            /* Saucer slightly deeper copper */
            if (d_saucer < 0.0f && d_cup > 0.0f) {
                r = 0.86f; g = 0.52f; b = 0.08f;
            }
        }
        /* 3. Bright cream-gold steam wisps */
        if (d_steam < 0.0f) {
            r = 1.0f; g = 0.96f; b = 0.78f; a = 1.0f;
        }
    } else {
        /* Inactive: cool muted slate mug + crisp diagonal slash */
        if (d_mug < outline) {
            r = 0.14f; g = 0.16f; b = 0.20f; a = 0.95f;
        }
        if (d_mug < 0.0f) {
            float shade = my_clampf(1.0f - (v - 0.39f) * 0.45f, 0.72f, 1.05f);
            r = 0.52f * shade;
            g = 0.56f * shade;
            b = 0.62f * shade;
            a = 0.95f;
        }
        /* Diagonal slash with dark outline */
        if (d_slash < outline * 0.85f) {
            r = 0.12f; g = 0.14f; b = 0.18f; a = 1.0f;
        }
        if (d_slash < 0.0f) {
            r = 0.85f; g = 0.34f; b = 0.34f; a = 1.0f;
        }
    }

    *out_r = r;
    *out_g = g;
    *out_b = b;
    *out_a = a;
}

static inline uint8_t f_to_u8(float x) {
    if (x <= 0.0f) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(x * 255.0f + 0.5f);
}

void icon_render_rgba(uint8_t *rgba_out, int width, int height, bool active) {
    if (!rgba_out || width <= 0 || height <= 0) return;

    /* 4x4 supersampling -> 16 samples per pixel for crisp edges at 16px-32px */
    const int ss = 4;
    const float inv_ss = 1.0f / (float)ss;
    const float inv_n = 1.0f / (float)(ss * ss);
    const float inv_w = 1.0f / (float)width;
    const float inv_h = 1.0f / (float)height;

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            for (int sy = 0; sy < ss; sy++) {
                float v = ((float)y + ((float)sy + 0.5f) * inv_ss) * inv_h;
                for (int sx = 0; sx < ss; sx++) {
                    float u = ((float)x + ((float)sx + 0.5f) * inv_ss) * inv_w;
                    float sr, sg, sb, sa;
                    sample_icon(u, v, active, &sr, &sg, &sb, &sa);
                    /* Premultiply during accumulation for correct alpha blending */
                    acc_r += sr * sa;
                    acc_g += sg * sa;
                    acc_b += sb * sa;
                    acc_a += sa;
                }
            }
            float a = acc_a * inv_n;
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (a > 1e-4f) {
                float inv_a = 1.0f / acc_a;
                r = acc_r * inv_a;
                g = acc_g * inv_a;
                b = acc_b * inv_a;
            }
            size_t idx = (size_t)(y * width + x) * 4u;
            rgba_out[idx + 0] = f_to_u8(r);
            rgba_out[idx + 1] = f_to_u8(g);
            rgba_out[idx + 2] = f_to_u8(b);
            rgba_out[idx + 3] = f_to_u8(a);
        }
    }
}

void icon_render_x11_argb32(uint32_t *argb_out, int width, int height,
                            bool active) {
    if (!argb_out || width <= 0 || height <= 0) return;

    const int ss = 4;
    const float inv_ss = 1.0f / (float)ss;
    const float inv_n = 1.0f / (float)(ss * ss);
    const float inv_w = 1.0f / (float)width;
    const float inv_h = 1.0f / (float)height;

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            for (int sy = 0; sy < ss; sy++) {
                float v = ((float)y + ((float)sy + 0.5f) * inv_ss) * inv_h;
                for (int sx = 0; sx < ss; sx++) {
                    float u = ((float)x + ((float)sx + 0.5f) * inv_ss) * inv_w;
                    float sr, sg, sb, sa;
                    sample_icon(u, v, active, &sr, &sg, &sb, &sa);
                    acc_r += sr * sa;
                    acc_g += sg * sa;
                    acc_b += sb * sa;
                    acc_a += sa;
                }
            }
            /* Premultiplied ARGB32 */
            uint32_t a = f_to_u8(acc_a * inv_n);
            uint32_t r = f_to_u8(acc_r * inv_n);
            uint32_t g = f_to_u8(acc_g * inv_n);
            uint32_t b = f_to_u8(acc_b * inv_n);
            argb_out[y * width + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

void icon_render_sni_argb32(uint8_t *argb_be_out, int width, int height,
                            bool active) {
    if (!argb_be_out || width <= 0 || height <= 0) return;

    /* SNI IconPixmap uses straight-alpha big-endian ARGB32: [A, R, G, B] */
    icon_render_rgba(argb_be_out, width, height, active);
    size_t count = (size_t)width * (size_t)height;
    for (size_t i = 0; i < count; i++) {
        uint8_t r = argb_be_out[i * 4 + 0];
        uint8_t g = argb_be_out[i * 4 + 1];
        uint8_t b = argb_be_out[i * 4 + 2];
        uint8_t a = argb_be_out[i * 4 + 3];
        argb_be_out[i * 4 + 0] = a;
        argb_be_out[i * 4 + 1] = r;
        argb_be_out[i * 4 + 2] = g;
        argb_be_out[i * 4 + 3] = b;
    }
}
