#ifndef HMBTN_SCALER_H
#define HMBTN_SCALER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HMBTN_FILTER_XBRZ3X = 0,
    HMBTN_FILTER_BILINEAR_3D = 1,
    HMBTN_FILTER_BILINEAR = 2,
    HMBTN_FILTER_NEAREST = 3,
    HMBTN_FILTER_COUNT = 4,
} HmbtnFilterMode;

typedef struct HmbtnScaler HmbtnScaler;

/* Create a reusable multithreaded scaler context (4 workers on PS4, single/threaded on host).
   r_shift/g_shift/b_shift specify the 32-bit pixel format (e.g. 0,8,16 for PS4 ABGR8888). */
HmbtnScaler *hmbtn_scaler_create(int max_src_w, int max_src_h,
                                 uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                                 uint32_t a_mask, int thread_count);

void hmbtn_scaler_set_format(HmbtnScaler *scaler,
                             uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                             uint32_t a_mask);

void hmbtn_scaler_destroy(HmbtnScaler *scaler);

/* Pure single-slice xBRZ 3x core (writes dst of size (src_w*3) x (src_h*3), stride in pixels).
   Processes source rows [y_begin, y_end) using precomputed blend_info buffer of size src_w * src_h. */
void hmbtn_xbrz3x_preprocess_slice(const uint32_t *src, int src_w, int src_h,
                                   uint8_t *blend_info, int y_begin, int y_end,
                                   uint8_t r_shift, uint8_t g_shift, uint8_t b_shift);

void hmbtn_xbrz3x_scale_slice(const uint32_t *src, int src_w, int src_h,
                              const uint8_t *blend_info,
                              uint32_t *dst, int dst_stride,
                              int y_begin, int y_end,
                              uint8_t r_shift, uint8_t g_shift, uint8_t b_shift,
                              uint32_t a_mask);

/* Run full xBRZ 3x (multithreaded if thread_count > 1) from src (src_w x src_h)
   into dst ((src_w*3) x (src_h*3), dst_stride pixels per row). */
bool hmbtn_scaler_xbrz3x(HmbtnScaler *scaler,
                         const uint32_t *src, int src_w, int src_h,
                         uint32_t *dst, int dst_stride);

/* Run multithreaded bilinear scale from src (src_w x src_h) to dst (dst_w x dst_h, dst_stride px). */
bool hmbtn_scaler_bilinear(HmbtnScaler *scaler,
                           const uint32_t *src, int src_w, int src_h,
                           uint32_t *dst, int dst_w, int dst_h, int dst_stride);

#ifdef __cplusplus
}
#endif

#endif
