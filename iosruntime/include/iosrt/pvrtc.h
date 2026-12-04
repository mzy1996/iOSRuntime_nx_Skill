/**
 * @file pvrtc.h
 * @brief PVRTC 1.0 (2bpp / 4bpp) texture decompression.
 *
 * The decoder is a port of Imagination's reference PVRTDecompress, which is
 * what the PowerVR hardware implements.  It handles the Morton-ordered word
 * grid, the bilinear block-colour interpolation, the per-word modulation mode
 * (including 4bpp punch-through alpha) and the 2bpp modulation interpolation.
 *
 * Output is RGBA8888 with R in the low byte (the layout swgl stores every mip
 * level in), so a decoder bug shows up directly in the sampled texture.
 */
#ifndef IOSRT_PVRTC_H
#define IOSRT_PVRTC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Decode one PVRTC image into `out` (width * height RGBA8888 texels).
 *
 * @param data      compressed payload, `block_count * 8` bytes
 * @param size      bytes available at `data`
 * @param width     image width in pixels (power-of-two block count)
 * @param height    image height in pixels
 * @param two_bpp   true for the 2bpp formats, false for 4bpp
 * @param has_alpha false for the RGB formats, which are forced opaque
 * @param out       destination, at least width * height uint32_t
 * @return false when the payload is truncated or the dimensions are not a
 *         valid PVRTC size; `out` is left untouched in that case.
 */
bool iosrt_pvrtc_decode(const uint8_t *data, size_t size, int width, int height,
                        bool two_bpp, bool has_alpha, uint32_t *out);

#endif /* IOSRT_PVRTC_H */
