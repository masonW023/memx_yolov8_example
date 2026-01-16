#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void *ooxx_rk_jpegdec_ctx_t;

typedef enum
{
    XXOO_COLOR_FMT_RGB888 = 0,
    XXOO_COLOR_FMT_BGR888 = 1,
} xxoo_color_fmt_e;

// below call once
int xxoo_rk_jpeg_init();
int xxoo_rk_jpeg_deinit();

// below call per camera/thread
ooxx_rk_jpegdec_ctx_t xxoo_rk_jpeg_create_context(int img_width, int img_height,
                                                     xxoo_color_fmt_e rgb1_fmt, int rgb1_width, int rgb1_height,
                                                     xxoo_color_fmt_e rgb2_fmt, int rgb2_width, int rgb2_height);
int xxoo_rk_jpeg_deinit_context(ooxx_rk_jpegdec_ctx_t dec_ctx);
void xxoo_rk_jpeg_set_output_buf1_context(ooxx_rk_jpegdec_ctx_t dec_ctx, xxoo_color_fmt_e rgb1_fmt, int rgb1_width, int rgb1_height);
void xxoo_rk_jpeg_set_output_buf2_context(ooxx_rk_jpegdec_ctx_t dec_ctx, xxoo_color_fmt_e rgb1_fmt, int rgb1_width, int rgb1_height);
int xxoo_rk_jpeg_decode_convert_resize(ooxx_rk_jpegdec_ctx_t dec_ctx, uint8_t *jpg_buf, size_t jpg_buf_size, uint8_t *rgb1_buf, uint8_t *rgb2_buf);
