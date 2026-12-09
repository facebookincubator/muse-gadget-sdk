/* Verbatim from LVGL 9.6.0 src/draw/sw/lv_draw_sw_transform.c: the row walks
 * cmake/lvgl_transform_fix.cmake rewrites, for tests/test_lvgl_transform_fix.py.
 *
 * MIT License
 *
 * Copyright (c) 2025 LVGL Kft
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

static void rgb565a8_row_fast(const uint8_t * src, int32_t src_stride,
                              const lv_opa_t * src_alpha, int32_t alpha_stride,
                              int32_t xs_base, int32_t ys_base, int32_t xs_step, int32_t ys_step,
                              int32_t x_from, int32_t x_to, int32_t x_offs,
                              uint16_t * cbuf, uint8_t * abuf, bool src_has_a8)
{
    int32_t x;
    for(x = x_from; x < x_to; x++) {
        int32_t x_abs = x + x_offs;
        int32_t xs_ups = xs_base + ((xs_step * x_abs) >> 8);
        int32_t ys_ups = ys_base + ((ys_step * x_abs) >> 8);
        int32_t xs_ups_ofs = xs_ups - 0x80;
        int32_t ys_ups_ofs = ys_ups - 0x80;
        int32_t xs_int = xs_ups_ofs >> 8;
        int32_t ys_int = ys_ups_ofs >> 8;
        uint32_t fx = xs_ups_ofs & 0xFF;
        uint32_t fy = ys_ups_ofs & 0xFF;

        uint32_t alpha_out = 0xFF;
        if(src_has_a8) {
            const lv_opa_t * pa = src_alpha + ys_int * alpha_stride + xs_int;
            uint32_t a00 = pa[0];
            uint32_t a01 = pa[1];
            uint32_t a10 = pa[alpha_stride];
            uint32_t a11 = pa[alpha_stride + 1];
            if(a00 == a01 && a00 == a10 && a00 == a11) {
                /*Uniform alpha: the weighting cancels out, so the plain interpolation below is
                 *already exact. Covers opaque interiors and fully transparent areas alike.*/
                alpha_out = a00;
                if(a00 == 0) {
                    abuf[x] = 0;
                    cbuf[x] = 0;
                    continue;
                }
            }
            else {
                /*Mixed alpha: weight the colors with their alpha so a transparent neighbor
                 *cannot bleed its color in, then normalize back to a straight color*/
                uint32_t t[4];
                uint32_t a = transform_alpha_weights(a00, a01, a10, a11, fx, fy, t);
                abuf[x] = (uint8_t)a;
                if(a == 0) {
                    cbuf[x] = 0;
                    continue;
                }
                const uint8_t * pcb = src + ys_int * src_stride + xs_int * 2;
                const lv_draw_sw_halfword_t * pc = (const lv_draw_sw_halfword_t *)pcb;
                const lv_draw_sw_halfword_t * pc2 = (const lv_draw_sw_halfword_t *)(pcb + src_stride);
                uint16_t s00 = pc[0].u16;
                uint16_t s01 = pc[1].u16;
                uint16_t s10 = pc2[0].u16;
                uint16_t s11 = pc2[1].u16;
                uint32_t w00 = (s00 | ((uint32_t)s00 << 16)) & 0x7E0F81F;
                uint32_t w01 = (s01 | ((uint32_t)s01 << 16)) & 0x7E0F81F;
                uint32_t w10 = (s10 | ((uint32_t)s10 << 16)) & 0x7E0F81F;
                uint32_t w11 = (s11 | ((uint32_t)s11 << 16)) & 0x7E0F81F;
                uint32_t acc = ((w00 * t[0] + w01 * t[1] + w10 * t[2] + w11 * t[3]) >> 5) & 0x7E0F81F;
                cbuf[x] = (uint16_t)(acc | (acc >> 16));
                continue;
            }
        }
        abuf[x] = (uint8_t)alpha_out;

        /*All the 4 neighbors are opaque: use true bilinear interpolation.
         *The RGB565 colors are expanded to 32 bits (0x07E0F81F mask) so all channels
         *can be interpolated with a single multiplication. 5 bit weights are used
         *so the 11 bit lanes can't overflow (63 * 32 < 2048).*/
        const uint8_t * pb = src + ys_int * src_stride + xs_int * 2;
        const lv_draw_sw_halfword_t * p = (const lv_draw_sw_halfword_t *)pb;
        const lv_draw_sw_halfword_t * p2 = (const lv_draw_sw_halfword_t *)(pb + src_stride);
        uint16_t q00 = p[0].u16;
        uint16_t q01 = p[1].u16;
        uint16_t q10 = p2[0].u16;
        uint16_t q11 = p2[1].u16;
        uint32_t e00 = (q00 | ((uint32_t)q00 << 16)) & 0x7E0F81F;
        uint32_t e01 = (q01 | ((uint32_t)q01 << 16)) & 0x7E0F81F;
        uint32_t e10 = (q10 | ((uint32_t)q10 << 16)) & 0x7E0F81F;
        uint32_t e11 = (q11 | ((uint32_t)q11 << 16)) & 0x7E0F81F;
        uint32_t fx5 = (fx + 4) >> 3;
        uint32_t fy5 = (fy + 4) >> 3;
        uint32_t top = ((e00 * (32 - fx5) + e01 * fx5) >> 5) & 0x7E0F81F;
        uint32_t bot = ((e10 * (32 - fx5) + e11 * fx5) >> 5) & 0x7E0F81F;
        uint32_t res = ((top * (32 - fy5) + bot * fy5) >> 5) & 0x7E0F81F;
        cbuf[x] = (uint16_t)(res | (res >> 16));
    }
}

static void argb8888_row_fast(const uint8_t * src, int32_t src_stride,
                              int32_t xs_base, int32_t ys_base, int32_t xs_step, int32_t ys_step,
                              int32_t x_from, int32_t x_to, int32_t x_offs, lv_color32_t * dest_c32)
{
    lv_draw_sw_word_t * dest_w = (lv_draw_sw_word_t *)dest_c32;
    int32_t x;
    for(x = x_from; x < x_to; x++) {
        int32_t x_abs = x + x_offs;
        int32_t xs_ups = xs_base + ((xs_step * x_abs) >> 8);
        int32_t ys_ups = ys_base + ((ys_step * x_abs) >> 8);
        int32_t xs_ups_ofs = xs_ups - 0x80;
        int32_t ys_ups_ofs = ys_ups - 0x80;
        int32_t xs_int = xs_ups_ofs >> 8;
        int32_t ys_int = ys_ups_ofs >> 8;

        const uint8_t * pb = src + ys_int * src_stride + xs_int * 4;
        const lv_draw_sw_word_t * p = (const lv_draw_sw_word_t *)pb;
        const lv_draw_sw_word_t * p2 = (const lv_draw_sw_word_t *)(pb + src_stride);
        uint32_t p00 = p[0].u32;
        uint32_t p01 = p[1].u32;
        uint32_t p10 = p2[0].u32;
        uint32_t p11 = p2[1].u32;

        if(p00 == p01 && p00 == p10 && p00 == p11) {
            /*Flat neighborhood: the filter is the identity. Real UI images are mostly flat,
             *so this fires often and predicts well.*/
            dest_w[x].u32 = argb8888_premul(p00);
        }
        else if(((p00 & p01 & p10 & p11) >> 24) == 0xFF) {
            /*All the 4 neighbors are opaque: use true bilinear interpolation.
             *The red and blue channels are interpolated together in one 32 bit value
             *with a single multiplication each. The 16 bit lanes can't overflow
             *as their max value is 255 * 256 < 65536*/
            uint32_t fx = xs_ups_ofs & 0xFF;
            uint32_t fx_inv = 256 - fx;
            uint32_t t_rb = (((p00 & 0xFF00FF) * fx_inv + (p01 & 0xFF00FF) * fx) >> 8) & 0xFF00FF;
            uint32_t t_g = (((p00 & 0xFF00) * fx_inv + (p01 & 0xFF00) * fx) >> 8) & 0xFF00;
            uint32_t b_rb = (((p10 & 0xFF00FF) * fx_inv + (p11 & 0xFF00FF) * fx) >> 8) & 0xFF00FF;
            uint32_t b_g = (((p10 & 0xFF00) * fx_inv + (p11 & 0xFF00) * fx) >> 8) & 0xFF00;
            uint32_t fy = ys_ups_ofs & 0xFF;
            uint32_t fy_inv = 256 - fy;
            uint32_t rb = ((t_rb * fy_inv + b_rb * fy) >> 8) & 0xFF00FF;
            uint32_t g = ((t_g * fy_inv + b_g * fy) >> 8) & 0xFF00;
            dest_w[x].u32 = rb | g | 0xFF000000;
        }
        else {
            /*Non opaque pixels are involved: filter in premultiplied space, where a
             *transparent neighbor simply carries no weight*/
            dest_w[x].u32 = argb8888_bilinear_premul(p00, p01, p10, p11,
                                                     xs_ups_ofs & 0xFF, ys_ups_ofs & 0xFF);
        }
    }
}

static void al88_row_fast(const uint8_t * src, int32_t src_stride,
                          int32_t xs_base, int32_t ys_base, int32_t xs_step, int32_t ys_step,
                          int32_t x_from, int32_t x_to, int32_t x_offs,
                          uint8_t * cbuf, uint8_t * abuf, bool src_has_a8)
{
    int32_t px_size = src_has_a8 ? 2 : 1;
    int32_t x;
    for(x = x_from; x < x_to; x++) {
        int32_t x_abs = x + x_offs;
        int32_t xs_ups_ofs = xs_base + ((xs_step * x_abs) >> 8) - 0x80;
        int32_t ys_ups_ofs = ys_base + ((ys_step * x_abs) >> 8) - 0x80;
        int32_t xs_int = xs_ups_ofs >> 8;
        int32_t ys_int = ys_ups_ofs >> 8;
        uint32_t fx = xs_ups_ofs & 0xFF;
        uint32_t fy = ys_ups_ofs & 0xFF;

        const uint8_t * p = src + ys_int * src_stride + xs_int * px_size;
        const uint8_t * p2 = p + src_stride;
        uint32_t l00 = p[0];
        uint32_t l01 = p[px_size];
        uint32_t l10 = p2[0];
        uint32_t l11 = p2[px_size];
        uint32_t a00, a01, a10, a11;
        if(src_has_a8) {
            a00 = p[1];
            a01 = p[px_size + 1];
            a10 = p2[1];
            a11 = p2[px_size + 1];
        }
        else {
            a00 = a01 = a10 = a11 = 0xFF;
        }

        if(a00 == a01 && a00 == a10 && a00 == a11) {
            /*Uniform alpha: the weighting cancels, plain bilinear on the luminance is exact*/
            abuf[x] = (uint8_t)a00;
            if(a00 == 0) {
                cbuf[x] = 0;
                continue;
            }
            uint32_t top = l00 * (256 - fx) + l01 * fx;
            uint32_t bot = l10 * (256 - fx) + l11 * fx;
            cbuf[x] = (uint8_t)((top * (256 - fy) + bot * fy) >> 16);
        }
        else {
            /*Mixed alpha: weight the luminance with alpha so a transparent neighbor cannot
             *bleed in, then normalize back*/
            uint32_t t[4];
            uint32_t av = transform_alpha_weights(a00, a01, a10, a11, fx, fy, t);
            abuf[x] = (uint8_t)av;
            if(av == 0) {
                cbuf[x] = 0;
                continue;
            }
            cbuf[x] = (uint8_t)((l00 * t[0] + l01 * t[1] + l10 * t[2] + l11 * t[3]) >> 5);
        }
    }
}

static void transform_safe_interval(int32_t base, int32_t step, int32_t lo, int32_t hi,
                                    int32_t x_from, int32_t x_to, int32_t * res_from, int32_t * res_to)
{
    int32_t xa = x_from;
    int32_t xb = x_to;

    /* Solve lo <= base + ((step * x) >> 8) <= hi.
     * As `>> 8` is a floor operation:
     *    floor(t / 256) >= k  <=>  t >= 256 * k
     *    floor(t / 256) <= k  <=>  t <= 256 * k + 255  */
    /*Multiply instead of shifting: the difference can be negative and
     *left shifting a negative value is undefined behavior*/
    int64_t lo_n = (int64_t)(lo - base) * 256;
    int64_t hi_n = (int64_t)(hi - base) * 256 + 255;

    if(step == 0) {
        if(lo_n > 0 || hi_n < 0) xb = xa;
    }
    else if(step > 0) {
        int64_t from = lo_n > 0 ? (lo_n + step - 1) / step : -((-lo_n) / step);     /* ceil(lo_n / step) */
        int64_t to = hi_n >= 0 ? hi_n / step : -((-hi_n + step - 1) / step);        /* floor(hi_n / step) */
        if(from > x_to) from = x_to;
        if(to < x_from - 1) to = x_from - 1;
        if((int32_t)from > xa) xa = (int32_t)from;
        if((int32_t)(to + 1) < xb) xb = (int32_t)(to + 1);
    }
    else {
        int64_t step_p = -(int64_t)step;
        int64_t to = lo_n <= 0 ? (-lo_n) / step_p : -((lo_n + step_p - 1) / step_p);     /* floor(lo_n / step) */
        int64_t from = hi_n <= 0 ? ((-hi_n) + step_p - 1) / step_p : -(hi_n / step_p);   /* ceil(hi_n / step) */
        if(from > x_to) from = x_to;
        if(to < x_from - 1) to = x_from - 1;
        if((int32_t)from > xa) xa = (int32_t)from;
        if((int32_t)(to + 1) < xb) xb = (int32_t)(to + 1);
    }

    if(xb < xa) xb = xa;
    *res_from = xa;
    *res_to = xb;
}

static void rgb565a8_row_checked(const uint8_t * src, int32_t src_w, int32_t src_h, int32_t src_stride,
                                 const lv_opa_t * src_alpha, int32_t alpha_stride,
                                 int32_t xs_base, int32_t ys_base, int32_t xs_step, int32_t ys_step,
                                 int32_t x_from, int32_t x_to, int32_t x_offs, int32_t xs_clamp_ups,
                                 uint16_t * cbuf, uint8_t * abuf, bool src_has_a8, bool aa)
{
    int32_t x;
    for(x = x_from; x < x_to; x++) {
        int32_t x_abs = x + x_offs;
        int32_t xs_ups = xs_base + ((xs_step * x_abs) >> 8);
        int32_t ys_ups = ys_base + ((ys_step * x_abs) >> 8);
        if(xs_ups > xs_clamp_ups) xs_ups = xs_clamp_ups;

        int32_t xs_int = xs_ups >> 8;
        int32_t ys_int = ys_ups >> 8;

        /*Fully out of the image*/
        if(xs_int < 0 || xs_int >= src_w || ys_int < 0 || ys_int >= src_h) {
            cbuf[x] = 0;
            abuf[x] = 0x00;
            continue;
        }

        if(!aa) {
            uint16_t c = ((const lv_draw_sw_halfword_t *)(src + ys_int * src_stride + xs_int * 2))->u16;
            cbuf[x] = c;
            abuf[x] = src_has_a8 ? src_alpha[ys_int * alpha_stride + xs_int] : 0xFF;
            continue;
        }

        /*Sample the 2x2 neighborhood. Taps outside the image count as fully transparent,
         *so the edge fades out on its own and needs no dedicated handling.*/
        int32_t xs_ofs = xs_ups - 0x80;
        int32_t ys_ofs = ys_ups - 0x80;
        int32_t x0 = xs_ofs >> 8;
        int32_t y0 = ys_ofs >> 8;

        uint32_t e[4] = {0, 0, 0, 0};
        uint32_t a[4] = {0, 0, 0, 0};
        int32_t i;
        for(i = 0; i < 4; i++) {
            int32_t sx = x0 + (i & 1);
            int32_t sy = y0 + (i >> 1);
            if(sx >= 0 && sx < src_w && sy >= 0 && sy < src_h) {
                uint16_t c = ((const lv_draw_sw_halfword_t *)(src + sy * src_stride + sx * 2))->u16;
                uint16_t cc = c;
                e[i] = (cc | ((uint32_t)cc << 16)) & 0x7E0F81F;
                a[i] = src_has_a8 ? src_alpha[sy * alpha_stride + sx] : 0xFF;
            }
        }

        uint32_t t[4];
        uint32_t av = transform_alpha_weights(a[0], a[1], a[2], a[3], xs_ofs & 0xFF, ys_ofs & 0xFF, t);
        abuf[x] = (uint8_t)av;
        if(av == 0) {
            cbuf[x] = 0;
            continue;
        }

        uint32_t acc = ((e[0] * t[0] + e[1] * t[1] + e[2] * t[2] + e[3] * t[3]) >> 5) & 0x7E0F81F;
        cbuf[x] = (uint16_t)(acc | (acc >> 16));
    }
}

static void transform_rgb565a8(const uint8_t * src, int32_t src_w, int32_t src_h, int32_t src_stride,
                               int32_t xs_ups, int32_t ys_ups, int32_t xs_step, int32_t ys_step,
                               int32_t x_start, int32_t x_end, int32_t xs_clamp_ups,
                               uint16_t * cbuf, uint8_t * abuf, bool src_has_a8, bool aa)
{
    const lv_opa_t * src_alpha = src + src_stride * src_h;

    /*Must be signed type, because we would use negative array index calculated from stride*/
    int32_t alpha_stride = src_stride / 2; /*alpha map stride is always half of RGB map stride*/

    /*The destination is indexed from zero while the source coordinates are calculated from the
     *absolute (image local) x coordinate to keep the partial rendering deterministic*/
    int32_t w = x_end - x_start;

    /*In the middle of the row the pixel and all its neighbors are inside the source image,
     *so neither bounds checking nor edge handling is needed there*/
    int32_t fast_from, fast_to;
    transform_safe_range(xs_ups, ys_ups, xs_step, ys_step, src_w, src_h, x_start, x_end, aa, &fast_from, &fast_to);
    fast_from -= x_start;
    fast_to -= x_start;

    rgb565a8_row_checked(src, src_w, src_h, src_stride, src_alpha, alpha_stride, xs_ups, ys_ups, xs_step, ys_step,
                         0, fast_from, x_start, xs_clamp_ups, cbuf, abuf, src_has_a8, aa);

    if(aa) {
        rgb565a8_row_fast(src, src_stride, src_alpha, alpha_stride, xs_ups, ys_ups, xs_step, ys_step,
                          fast_from, fast_to, x_start, cbuf, abuf, src_has_a8);
    }
    else {
        int32_t x;
        for(x = fast_from; x < fast_to; x++) {
            int32_t x_abs = x + x_start;
            int32_t xs_int = (xs_ups + ((xs_step * x_abs) >> 8)) >> 8;
            int32_t ys_int = (ys_ups + ((ys_step * x_abs) >> 8)) >> 8;
            cbuf[x] = ((const lv_draw_sw_halfword_t *)(src + ys_int * src_stride + xs_int * 2))->u16;
            abuf[x] = src_has_a8 ? src_alpha[ys_int * alpha_stride + xs_int] : 0xFF;
        }
    }

    rgb565a8_row_checked(src, src_w, src_h, src_stride, src_alpha, alpha_stride, xs_ups, ys_ups, xs_step, ys_step,
                         fast_to, w, x_start, xs_clamp_ups, cbuf, abuf, src_has_a8, aa);
}
