#ifndef SMARTDITHER_C_API_H
#define SMARTDITHER_C_API_H

#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32)
  #if defined(SMARTDITHER_BUILD_DLL)
    #define SD_API __declspec(dllexport)
  #elif defined(SMARTDITHER_USE_DLL)
    #define SD_API __declspec(dllimport)
  #else
    #define SD_API
  #endif
#else
  #if defined(SMARTDITHER_BUILD_DLL)
    #define SD_API __attribute__((visibility("default")))
  #else
    #define SD_API
  #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Dither method IDs (identical to smart_dither.py) */
#define SD_METHOD_FS              0
#define SD_METHOD_BURKES          1
#define SD_METHOD_OSTROMOUKHOV    2
#define SD_METHOD_ZHOU_FANG       3
#define SD_METHOD_STRUCTURE_AWARE 4
#define SD_METHOD_BAYER4          5

/* Fast 256-bin histogram percentiles on 1/16 subsampled 8-bit grayscale */
SD_API void sd_fast_percentiles_u8(
    const uint8_t* img_u8,
    int width,
    int height,
    float p1, float p2, float p3,
    float* out_v1, float* out_v2, float* out_v3
);

/* Returns 1 if image is strictly binary (0/255) and packs MSB-first 1-bit into out_packed; else 0 */
SD_API int sd_pack_1bit_if_binary(
    const uint8_t* img_u8,
    uint8_t* out_packed,
    int width,
    int height
);

/* Half-resolution RLSA rendering mask (tm_w = (w+1)/2, tm_h = (h+1)/2).
 * A value of 1 selects hard text binarization; 0 selects dithering, including for gray text.
 */
SD_API int sd_build_rlsa_mask(
    const uint8_t* img_u8,
    uint8_t* tm_half_out,
    int width,
    int height,
    float p_white_inv,
    int scale_factor,
    int max_threads
);

/* Dither + Layer-B Text + Optional DBS (--hq) -> 1-bit MSB-first.
 * max_bands caps worker threads. It does not change the rendering layout.
 * clean_edges is reserved for ABI compatibility.
 */
SD_API int sd_process_pipeline(
    const uint8_t* img_u8,
    const uint8_t* tm_half,
    uint8_t* out_packed,
    int width,
    int height,
    int tm_w,
    int tm_h,
    int mode,
    float p_white_inv,
    float p_low_text,
    float inv_span_text,
    float gamma_val,
    float sharpen_val,
    int clean_edges,
    int hq_dbs,
    int max_bands
);

#ifdef __cplusplus
}
#endif

#endif /* SMARTDITHER_C_API_H */
