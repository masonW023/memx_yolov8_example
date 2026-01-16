#include "xxoo_rk_jpegdec.h"

#include "rockchip/rk_mpi.h"
#include "rockchip/mpp_buffer.h"
#include <rga/RgaApi.h>
#include <rga/im2d.h>

#include <mutex>

typedef struct
{
    MppFrame mppFrame_decOutput;
    MppBuffer mppBuf_decOutput;
    MppBuffer mppBuf_decInput;

    int decoded_width;
    int decoded_height;

    RgaSURF_FORMAT resize_1_rgb_format;
    int resize_1_rgb_width;
    int resize_1_rgb_height;

    RgaSURF_FORMAT resize_2_rgb_format;
    int resize_2_rgb_width;
    int resize_2_rgb_height;

    int convertWay; // 0 : YUV to RGB1 and RGB2, 1: YUV to RGB1, RGB1 to RGB2

} _ooxx_rk_jpegdec_ctx_t;

static MppCtx mppCtx = NULL;
static MppApi *mpi = NULL;

static std::mutex g_mutex_mpp;
static std::mutex g_mutex_rga;

int xxoo_rk_jpeg_init()
{
    mpp_create(&mppCtx, &mpi);
    mpp_init(mppCtx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG);
    return 0;
}

int xxoo_rk_jpeg_deinit()
{
    mpi->reset(mppCtx);
    mpp_destroy(mppCtx);
    return 0;
}

ooxx_rk_jpegdec_ctx_t xxoo_rk_jpeg_create_context(int img_width, int img_height,
                                                     xxoo_color_fmt_e rgb1_fmt, int rgb1_width, int rgb1_height,
                                                     xxoo_color_fmt_e rgb2_fmt, int rgb2_width, int rgb2_height)
{
    _ooxx_rk_jpegdec_ctx_t *_dec_ctx =
        (_ooxx_rk_jpegdec_ctx_t *)malloc(sizeof(_ooxx_rk_jpegdec_ctx_t));
    if (!_dec_ctx)
    {
        printf("xxoo_rk_jpeg_create_context malloc failed\n");
        return NULL;
    }

    mpp_frame_init(&_dec_ctx->mppFrame_decOutput);

    mpp_buffer_get(NULL, &_dec_ctx->mppBuf_decOutput, img_width * img_height * 4); // for YUV buffer
    mpp_buffer_get(NULL, &_dec_ctx->mppBuf_decInput, img_width * img_height / 2);  // for jpeg buffer

    mpp_frame_set_buffer(_dec_ctx->mppFrame_decOutput, _dec_ctx->mppBuf_decOutput);

    _dec_ctx->decoded_width = img_width;
    _dec_ctx->decoded_height = img_height;

    _dec_ctx->resize_1_rgb_format = (rgb1_fmt == XXOO_COLOR_FMT_RGB888) ? RK_FORMAT_RGB_888 : RK_FORMAT_BGR_888;
    _dec_ctx->resize_1_rgb_width = rgb1_width;
    _dec_ctx->resize_1_rgb_height = rgb1_height;

    _dec_ctx->resize_2_rgb_format = (rgb2_fmt == XXOO_COLOR_FMT_RGB888) ? RK_FORMAT_RGB_888 : RK_FORMAT_BGR_888;
    _dec_ctx->resize_2_rgb_width = rgb2_width;
    _dec_ctx->resize_2_rgb_height = rgb2_height;

    _dec_ctx->convertWay = ((rgb1_width >= rgb2_width) && (rgb1_height >= rgb2_height)) ? 1 : 0;

    return (ooxx_rk_jpegdec_ctx_t)_dec_ctx;
}

int xxoo_rk_jpeg_deinit_context(ooxx_rk_jpegdec_ctx_t dec_ctx)
{
    _ooxx_rk_jpegdec_ctx_t *_dec_ctx = (_ooxx_rk_jpegdec_ctx_t *)dec_ctx;

    mpp_frame_deinit(&_dec_ctx->mppFrame_decOutput);
    mpp_buffer_put(_dec_ctx->mppBuf_decOutput);
    mpp_buffer_put(_dec_ctx->mppBuf_decInput);

    free(_dec_ctx);

    return 0;
}

void xxoo_rk_jpeg_set_output_buf1_context(ooxx_rk_jpegdec_ctx_t dec_ctx, xxoo_color_fmt_e rgb_fmt, int rgb_width, int rgb_height)
{
    _ooxx_rk_jpegdec_ctx_t *_dec_ctx = (_ooxx_rk_jpegdec_ctx_t *)dec_ctx;

    _dec_ctx->resize_1_rgb_format = (rgb_fmt == XXOO_COLOR_FMT_RGB888) ? RK_FORMAT_RGB_888 : RK_FORMAT_BGR_888;
    _dec_ctx->resize_1_rgb_width = rgb_width;
    _dec_ctx->resize_1_rgb_height = rgb_height;
}

void xxoo_rk_jpeg_set_output_buf2_context(ooxx_rk_jpegdec_ctx_t dec_ctx, xxoo_color_fmt_e rgb_fmt, int rgb_width, int rgb_height)
{
    _ooxx_rk_jpegdec_ctx_t *_dec_ctx = (_ooxx_rk_jpegdec_ctx_t *)dec_ctx;

    _dec_ctx->resize_2_rgb_format = (rgb_fmt == XXOO_COLOR_FMT_RGB888) ? RK_FORMAT_RGB_888 : RK_FORMAT_BGR_888;
    _dec_ctx->resize_2_rgb_width = rgb_width;
    _dec_ctx->resize_2_rgb_height = rgb_height;
}

int xxoo_rk_jpeg_decode_convert_resize(ooxx_rk_jpegdec_ctx_t dec_ctx, uint8_t *jpg_buf, size_t jpg_buf_size, uint8_t *rgb1_buf, uint8_t *rgb2_buf)
{
    _ooxx_rk_jpegdec_ctx_t *_dec_ctx = (_ooxx_rk_jpegdec_ctx_t *)dec_ctx;

    // jpeg mem copy .. FIXME
    char *dec_packet_buf_addr = (char *)mpp_buffer_get_ptr(_dec_ctx->mppBuf_decInput);
    memcpy(dec_packet_buf_addr, jpg_buf, jpg_buf_size);

    g_mutex_mpp.lock();
    {
        MppTask mppTask_dec = NULL;
        MppPacket mppPcket_dec = NULL;

        mpp_packet_init_with_buffer(&mppPcket_dec, _dec_ctx->mppBuf_decInput);
        mpp_packet_set_eos(mppPcket_dec);

        mpi->poll(mppCtx, MPP_PORT_INPUT, MPP_POLL_BLOCK);
        mpi->dequeue(mppCtx, MPP_PORT_INPUT, &mppTask_dec);

        mpp_task_meta_set_packet(mppTask_dec, KEY_INPUT_PACKET, mppPcket_dec);
        mpp_task_meta_set_frame(mppTask_dec, KEY_OUTPUT_FRAME, _dec_ctx->mppFrame_decOutput);

        mpi->enqueue(mppCtx, MPP_PORT_INPUT, mppTask_dec);

        mpi->poll(mppCtx, MPP_PORT_OUTPUT, MPP_POLL_BLOCK);
        mpi->dequeue(mppCtx, MPP_PORT_OUTPUT, &mppTask_dec);

        mpi->enqueue(mppCtx, MPP_PORT_OUTPUT, mppTask_dec);

        mpp_packet_deinit(&mppPcket_dec);
    }
    g_mutex_mpp.unlock();

    uint8_t *out_yuv_buf = (uint8_t *)mpp_buffer_get_ptr(_dec_ctx->mppBuf_decOutput);
    size_t out_yuv_buf_size = mpp_frame_get_buf_size(_dec_ctx->mppFrame_decOutput);

    MppFrameFormat frame_format = mpp_frame_get_fmt(_dec_ctx->mppFrame_decOutput);

    RgaSURF_FORMAT rga_src_format = RK_FORMAT_YCbCr_420_SP; // default
    switch (frame_format)
    {
    case MPP_FMT_YUV420SP:
        rga_src_format = RK_FORMAT_YCbCr_420_SP;
        break;
    case MPP_FMT_YUV422SP:
        rga_src_format = RK_FORMAT_YCbCr_422_SP;
        break;
    case MPP_FMT_YUV420P:
        rga_src_format = RK_FORMAT_YCbCr_420_P;
        break;
    case MPP_FMT_YUV422P:
        rga_src_format = RK_FORMAT_YCbCr_422_P;
        break;
    default:
        printf("error !! unknown RGA input format\n");
        return -1;
        break;
    }

    rga_buffer_t rga_src = wrapbuffer_virtualaddr(out_yuv_buf, _dec_ctx->decoded_width, _dec_ctx->decoded_height, rga_src_format);
    rga_buffer_t rga1_dst = wrapbuffer_virtualaddr(rgb1_buf, _dec_ctx->resize_1_rgb_width, _dec_ctx->resize_1_rgb_height, _dec_ctx->resize_1_rgb_format);

    rga_buffer_t rga2_dst;
    if (rgb2_buf)
        rga2_dst = wrapbuffer_virtualaddr(rgb2_buf, _dec_ctx->resize_2_rgb_width, _dec_ctx->resize_2_rgb_height, _dec_ctx->resize_2_rgb_format);

    g_mutex_rga.lock();

    IM_STATUS status = imcvtcolor(rga_src, rga1_dst, rga_src_format, _dec_ctx->resize_1_rgb_format);
    if (status != IM_STATUS_SUCCESS)
    {
        printf("imcvtcolor error !! error = %d\n", status);
        g_mutex_rga.unlock();
        return -1;
    }

    if (rgb2_buf)
    {
        if (_dec_ctx->convertWay == 1)
        {
            IM_STATUS status = imcvtcolor(rga1_dst, rga2_dst, _dec_ctx->resize_1_rgb_format, _dec_ctx->resize_2_rgb_format);
            if (status != IM_STATUS_SUCCESS)
            {
                printf("imcvtcolor error !! error = %d\n", status);
                g_mutex_rga.unlock();
                return -1;
            }
        }
        else
        {
            IM_STATUS status = imcvtcolor(rga_src, rga2_dst, rga_src_format, _dec_ctx->resize_2_rgb_format);
            if (status != IM_STATUS_SUCCESS)
            {
                printf("imcvtcolor error !! error = %d\n", status);
                g_mutex_rga.unlock();
                return -1;
            }
        }
    }

    g_mutex_rga.unlock();

    return 0;
}