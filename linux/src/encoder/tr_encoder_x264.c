#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Software H.264 fallback via libx264, loaded with dlopen at runtime.
 *
 * Used only when neither NVENC nor VA-API can create an encoder, e.g. on
 * Apple Silicon (Asahi) and other aarch64 boards whose GPU drivers expose
 * no encode entrypoints. libx264 stays an optional dependency: if it is not
 * installed, tr_x264_create() returns NULL and behaviour is unchanged.
 * Accepts SHM XRGB/ARGB/XBGR/ABGR frames; DMA-BUF frames return -1 so the
 * host switches capture to SHM (existing tr_capture_disable_dmabuf path). */

#include "tr_encoder.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <x264.h>

#define TR_X264_STR2(x) #x
#define TR_X264_STR(x)  TR_X264_STR2(x)

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

typedef int (*pfn_param_default_preset)(x264_param_t *, const char *, const char *);
typedef int (*pfn_param_apply_profile)(x264_param_t *, const char *);
typedef x264_t *(*pfn_encoder_open)(x264_param_t *);
typedef int (*pfn_encoder_encode)(x264_t *, x264_nal_t **, int *, x264_picture_t *, x264_picture_t *);
typedef int (*pfn_encoder_reconfig)(x264_t *, x264_param_t *);
typedef void (*pfn_encoder_parameters)(x264_t *, x264_param_t *);
typedef void (*pfn_encoder_close)(x264_t *);

typedef struct {
    void *so;
    pfn_param_default_preset param_default_preset;
    pfn_param_apply_profile  param_apply_profile;
    pfn_encoder_open         encoder_open;
    pfn_encoder_encode       encoder_encode;
    pfn_encoder_reconfig     encoder_reconfig;
    pfn_encoder_parameters   encoder_parameters;
    pfn_encoder_close        encoder_close;
} x264_libs_t;

typedef struct {
    x264_libs_t   libs;
    x264_t       *h;
    tr_packet_cb  on_pkt;
    void         *userdata;
    uint32_t      w;
    uint32_t      h_px;
    uint32_t      fps;
    uint8_t      *i420;     /* Y, U, V planes, tightly packed */
    int64_t       frame_idx;
} tr_x264_ctx_t;

static void x264_unload(x264_libs_t *l) {
    if (l->so) {
        dlclose(l->so);
    }
    memset(l, 0, sizeof(*l));
}

static bool x264_load(x264_libs_t *l) {
    memset(l, 0, sizeof(*l));
    /* The exported encoder_open symbol carries X264_BUILD, so only the
     * library matching our header ABI can satisfy it. */
    l->so = dlopen("libx264.so." TR_X264_STR(X264_BUILD), RTLD_LAZY | RTLD_LOCAL);
    if (!l->so) {
        l->so = dlopen("libx264.so", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!l->so) {
        return false;
    }
    l->param_default_preset = (pfn_param_default_preset)dlsym(l->so, "x264_param_default_preset");
    l->param_apply_profile  = (pfn_param_apply_profile)dlsym(l->so, "x264_param_apply_profile");
    l->encoder_open         = (pfn_encoder_open)dlsym(l->so, TR_X264_STR(x264_encoder_open));
    l->encoder_encode       = (pfn_encoder_encode)dlsym(l->so, "x264_encoder_encode");
    l->encoder_reconfig     = (pfn_encoder_reconfig)dlsym(l->so, "x264_encoder_reconfig");
    l->encoder_parameters   = (pfn_encoder_parameters)dlsym(l->so, "x264_encoder_parameters");
    l->encoder_close        = (pfn_encoder_close)dlsym(l->so, "x264_encoder_close");
    if (!l->param_default_preset || !l->param_apply_profile || !l->encoder_open ||
        !l->encoder_encode || !l->encoder_reconfig || !l->encoder_parameters ||
        !l->encoder_close) {
        x264_unload(l);
        return false;
    }
    return true;
}

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static inline uint8_t clamp_u8(int v, int lo, int hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

/* BT.709 limited-range RGB32 -> I420 with nearest-neighbour scaling
 * (matches the VA-API SHM upload path's colour coefficients). */
static void rgb32_to_i420_bt709(const tr_frame_t *f, uint32_t dst_w, uint32_t dst_h,
                                uint8_t *dst_y, uint8_t *dst_u, uint8_t *dst_v) {
    const uint32_t stride = f->stride ? f->stride : f->width * 4U;
    const bool is_rgbx = (f->drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          f->drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;
    const uint32_t cw = (dst_w + 1U) / 2U;

    for (uint32_t y = 0; y < dst_h; y += 2U) {
        uint32_t y1 = (y + 1U < dst_h) ? y + 1U : y;
        uint32_t sy0 = (uint32_t)(((uint64_t)y * f->height) / dst_h);
        uint32_t sy1 = (uint32_t)(((uint64_t)y1 * f->height) / dst_h);
        if (f->y_invert) {
            sy0 = f->height - 1U - sy0;
            sy1 = f->height - 1U - sy1;
        }
        const uint8_t *row0 = f->shm_data + (size_t)sy0 * stride;
        const uint8_t *row1 = f->shm_data + (size_t)sy1 * stride;
        uint8_t *yo0 = dst_y + (size_t)y * dst_w;
        uint8_t *yo1 = dst_y + (size_t)y1 * dst_w;
        uint8_t *uo = dst_u + (size_t)(y / 2U) * cw;
        uint8_t *vo = dst_v + (size_t)(y / 2U) * cw;

        for (uint32_t x = 0; x < dst_w; x += 2U) {
            uint32_t x1 = (x + 1U < dst_w) ? x + 1U : x;
            uint32_t sx0 = (uint32_t)(((uint64_t)x * f->width) / dst_w);
            uint32_t sx1 = (uint32_t)(((uint64_t)x1 * f->width) / dst_w);
            const uint8_t *p00 = row0 + (size_t)sx0 * 4U;
            const uint8_t *p01 = row0 + (size_t)sx1 * 4U;
            const uint8_t *p10 = row1 + (size_t)sx0 * 4U;
            const uint8_t *p11 = row1 + (size_t)sx1 * 4U;

            int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            yo0[x] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            yo0[x1] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            yo1[x] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
            yo1[x1] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);

            int r = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b = (b00 + b01 + b10 + b11 + 2) >> 2;
            uo[x / 2U] = clamp_u8(((-26 * r - 86 * g + 112 * b + 128) >> 8) + 128, 16, 240);
            vo[x / 2U] = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128, 16, 240);
        }
    }
}

static void apply_rate(x264_param_t *p, uint32_t bitrate_bps, uint32_t fps) {
    int kbps = (int)(bitrate_bps / 1000U);
    if (kbps < 300) kbps = 300;
    p->rc.i_rc_method       = X264_RC_ABR;
    p->rc.i_bitrate         = kbps;
    p->rc.i_vbv_max_bitrate = kbps;
    /* ~2 frames of VBV keeps per-frame size bursts small for low latency. */
    int buf = (int)((2 * kbps) / (int)(fps ? fps : 60));
    p->rc.i_vbv_buffer_size = buf < 50 ? 50 : buf;
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->width == 0 || cfg->height == 0) {
        return NULL;
    }
    if (cfg->codec != TR_CODEC_H264) {
        return NULL; /* software HEVC is too slow for interactive use */
    }

    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        return NULL;
    }
    if (!x264_load(&enc->libs)) {
        free(enc);
        return NULL;
    }

    /* x264 I420 needs even dimensions. */
    enc->w    = cfg->width & ~1U;
    enc->h_px = cfg->height & ~1U;
    enc->fps  = cfg->fps ? cfg->fps : 60U;
    if (enc->w == 0 || enc->h_px == 0) {
        x264_unload(&enc->libs);
        free(enc);
        return NULL;
    }

    x264_param_t p;
    if (enc->libs.param_default_preset(&p, "ultrafast", "zerolatency") < 0) {
        x264_unload(&enc->libs);
        free(enc);
        return NULL;
    }
    p.i_log_level      = X264_LOG_ERROR;
    p.i_width          = (int)enc->w;
    p.i_height         = (int)enc->h_px;
    p.i_csp            = X264_CSP_I420;
    p.i_fps_num        = enc->fps;
    p.i_fps_den        = 1;
    p.b_vfr_input      = 0;
    p.i_keyint_max     = (int)enc->fps * 10;
    p.b_repeat_headers = 1;
    p.b_annexb         = 1;
    p.vui.i_colorprim  = 1; /* BT.709 */
    p.vui.i_transfer   = 1;
    p.vui.i_colmatrix  = 1;
    apply_rate(&p, cfg->bitrate_bps ? cfg->bitrate_bps : 8000000U, enc->fps);
    /* ultrafast already yields a Constrained-Baseline-compatible stream; keep
     * it that way so any negotiated profile-level-id can decode it. */
    if (enc->libs.param_apply_profile(&p, "baseline") < 0) {
        x264_unload(&enc->libs);
        free(enc);
        return NULL;
    }

    enc->h = enc->libs.encoder_open(&p);
    if (!enc->h) {
        x264_unload(&enc->libs);
        free(enc);
        return NULL;
    }

    size_t ysz = (size_t)enc->w * enc->h_px;
    size_t csz = (size_t)((enc->w + 1U) / 2U) * ((enc->h_px + 1U) / 2U);
    enc->i420 = (uint8_t *)malloc(ysz + 2U * csz);
    if (!enc->i420) {
        enc->libs.encoder_close(enc->h);
        x264_unload(&enc->libs);
        free(enc);
        return NULL;
    }
    enc->on_pkt   = on_pkt;
    enc->userdata = userdata;
    return enc;
}

int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc || !frame) {
        return -1;
    }
    if (frame->is_dmabuf || !frame->shm_data || frame->width == 0 || frame->height == 0) {
        return -1; /* host falls back to SHM capture */
    }
    const uint32_t stride = frame->stride ? frame->stride : frame->width * 4U;
    if (frame->shm_size && (size_t)stride * frame->height > frame->shm_size) {
        return -1;
    }

    double t0 = mono_ms();
    size_t ysz = (size_t)enc->w * enc->h_px;
    uint32_t cw = (enc->w + 1U) / 2U;
    size_t csz = (size_t)cw * ((enc->h_px + 1U) / 2U);
    uint8_t *py = enc->i420;
    uint8_t *pu = py + ysz;
    uint8_t *pv = pu + csz;
    rgb32_to_i420_bt709(frame, enc->w, enc->h_px, py, pu, pv);

    x264_picture_t in, out;
    memset(&in, 0, sizeof(in));
    in.img.i_csp       = X264_CSP_I420;
    in.img.i_plane     = 3;
    in.img.plane[0]    = py;
    in.img.plane[1]    = pu;
    in.img.plane[2]    = pv;
    in.img.i_stride[0] = (int)enc->w;
    in.img.i_stride[1] = (int)cw;
    in.img.i_stride[2] = (int)cw;
    in.i_type          = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    in.i_pts           = enc->frame_idx++;

    x264_nal_t *nals = NULL;
    int nnal = 0;
    int size = enc->libs.encoder_encode(enc->h, &nals, &nnal, &in, &out);
    if (size < 0) {
        return -1;
    }
    if (size == 0 || nnal <= 0 || !nals) {
        return 0; /* zerolatency has no lookahead, but tolerate a delayed frame */
    }

    /* x264 guarantees all NAL payloads of one frame are contiguous. */
    tr_encoded_pkt_t pkt;
    pkt.data        = nals[0].p_payload;
    pkt.size        = (size_t)size;
    pkt.pts_us      = frame->pts_us;
    pkt.is_keyframe = out.b_keyframe ? true : false;
    pkt.encode_ms   = mono_ms() - t0;
    enc->on_pkt(&pkt, enc->userdata);
    return 0;
}

int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc || !enc->h || bitrate_bps == 0) {
        return -1;
    }
    x264_param_t p;
    enc->libs.encoder_parameters(enc->h, &p);
    apply_rate(&p, bitrate_bps, enc->fps);
    return enc->libs.encoder_reconfig(enc->h, &p) < 0 ? -1 : 0;
}

const char *tr_x264_backend_name(const void *ctx) {
    (void)ctx;
    return "x264_h264";
}

bool tr_x264_supports_hevc(void) {
    return false;
}

bool tr_x264_probe(bool *has_h264, bool *has_hevc) {
    x264_libs_t l;
    if (!x264_load(&l)) {
        return false;
    }
    x264_unload(&l);
    if (has_h264) *has_h264 = true;
    if (has_hevc) *has_hevc = false;
    return true;
}

void tr_x264_destroy(void *ctx) {
    tr_x264_ctx_t *enc = (tr_x264_ctx_t *)ctx;
    if (!enc) {
        return;
    }
    if (enc->h) {
        enc->libs.encoder_close(enc->h);
    }
    free(enc->i420);
    x264_unload(&enc->libs);
    free(enc);
}
