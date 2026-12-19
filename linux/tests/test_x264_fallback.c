/* Software H.264 fallback (libx264 via dlopen): creates an encoder, encodes
 * synthetic SHM frames, and checks the Annex-B output (SPS/PPS/IDR on the
 * first and forced-IDR frames, P-slices otherwise, DMA-BUF rejected).
 * Skips (exit 77) when libx264 is not installed at runtime. */
#include "tr_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata);
extern int tr_x264_encode(void *ctx, const tr_frame_t *frame, bool force_idr);
extern int tr_x264_set_bitrate(void *ctx, uint32_t bitrate_bps);
extern const char *tr_x264_backend_name(const void *ctx);
extern void tr_x264_destroy(void *ctx);
extern bool tr_x264_probe(bool *has_h264, bool *has_hevc);

static int g_checks = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        ++g_checks;                                                         \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

typedef struct {
    int pkts;
    int keyframes;
    unsigned nal_mask; /* bit per nal_unit_type seen in the last packet */
    size_t bytes;
} sink_t;

static void on_pkt(const tr_encoded_pkt_t *pkt, void *ud) {
    sink_t *s = (sink_t *)ud;
    s->pkts++;
    s->bytes += pkt->size;
    if (pkt->is_keyframe) s->keyframes++;
    s->nal_mask = 0;
    for (size_t i = 0; i + 3 < pkt->size; i++) {
        if (pkt->data[i] == 0 && pkt->data[i + 1] == 0 && pkt->data[i + 2] == 1) {
            s->nal_mask |= 1u << (pkt->data[i + 3] & 0x1f);
        }
    }
}

int main(void) {
    bool h264 = false, hevc = true;
    if (!tr_x264_probe(&h264, &hevc)) {
        printf("SKIP: libx264 not available\n");
        return 77;
    }
    CHECK(h264 && !hevc);

    tr_encoder_cfg_t hevc_cfg = { .codec = TR_CODEC_HEVC, .width = 64, .height = 64, .fps = 30 };
    sink_t sink;
    memset(&sink, 0, sizeof(sink));
    CHECK(tr_x264_create(&hevc_cfg, on_pkt, &sink) == NULL);

    /* Odd capture size + downscale to the encode size exercises the scaler. */
    const uint32_t sw = 333, sh = 201;
    tr_encoder_cfg_t cfg = { .codec = TR_CODEC_H264, .width = 160, .height = 91,
                             .fps = 30, .bitrate_bps = 1000000 };
    void *enc = tr_x264_create(&cfg, on_pkt, &sink);
    CHECK(enc != NULL);
    CHECK(strcmp(tr_x264_backend_name(enc), "x264_h264") == 0);

    uint8_t *px = (uint8_t *)malloc((size_t)sw * sh * 4u);
    CHECK(px != NULL);
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = sw;
    f.height = sh;
    f.stride = sw * 4u;
    f.drm_format = ('X') | ('R' << 8) | ('2' << 16) | ((uint32_t)'4' << 24);
    f.dmabuf_fd = -1;
    f.shm_data = px;
    f.shm_size = (size_t)sw * sh * 4u;

    for (int n = 0; n < 6; n++) {
        for (uint32_t i = 0; i < sw * sh; i++) {
            px[i * 4u + 0] = (uint8_t)(i + n * 7);
            px[i * 4u + 1] = (uint8_t)(i >> 3);
            px[i * 4u + 2] = (uint8_t)(n * 40);
            px[i * 4u + 3] = 0xff;
        }
        f.pts_us = n * 33333;
        int before = sink.pkts;
        CHECK(tr_x264_encode(enc, &f, n == 4) == 0);
        CHECK(sink.pkts == before + 1);
        if (n == 0 || n == 4) {
            /* SPS(7) + PPS(8) + IDR slice(5) */
            CHECK((sink.nal_mask & ((1u << 7) | (1u << 8) | (1u << 5))) ==
                  ((1u << 7) | (1u << 8) | (1u << 5)));
        } else {
            CHECK(sink.nal_mask & (1u << 1)); /* non-IDR slice */
        }
    }
    CHECK(sink.keyframes == 2);

    CHECK(tr_x264_set_bitrate(enc, 500000) == 0);
    CHECK(tr_x264_encode(enc, &f, false) == 0);

    /* DMA-BUF frames are rejected so the host falls back to SHM capture. */
    tr_frame_t d = f;
    d.is_dmabuf = true;
    d.shm_data = NULL;
    d.dmabuf_fd = 3;
    CHECK(tr_x264_encode(enc, &d, false) == -1);

    tr_x264_destroy(enc);
    free(px);
    printf("test_x264_fallback: %d checks passed (%zu bytes)\n", g_checks, sink.bytes);
    return 0;
}
