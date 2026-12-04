/**
 * @file pvrtc_check.c
 * @brief Stand-alone driver for the PVRTC decoder.
 *
 * Decodes a raw payload dumped by `ZI_DUMP_TEXRAW=<dir>` and writes RGBA8888,
 * for byte-exact comparison against a reference decoder:
 *
 *   pvrtc_check raw_7_8c03_1024x1024_262144.bin 1024 1024 1 1 out.rgba
 *
 * `texture2ddecoder`'s decode_pvrtc returns BGRA, so swap the R and B bytes
 * before comparing with this tool's output.
 */
#include "iosrt/pvrtc.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
  if (argc < 7) {
    fprintf(stderr, "usage: %s raw w h two_bpp has_alpha out\n", argv[0]);
    return 2;
  }
  const char *path = argv[1];
  int w = atoi(argv[2]);
  int h = atoi(argv[3]);
  bool two_bpp = atoi(argv[4]) != 0;
  bool has_alpha = atoi(argv[5]) != 0;

  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "cannot open %s\n", path);
    return 1;
  }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0) {
    fclose(f);
    fprintf(stderr, "empty %s\n", path);
    return 1;
  }
  uint8_t *data = (uint8_t *)malloc((size_t)size);
  if (!data || fread(data, 1, (size_t)size, f) != (size_t)size) {
    fclose(f);
    free(data);
    fprintf(stderr, "read failed\n");
    return 1;
  }
  fclose(f);

  uint32_t *out = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
  if (!out) {
    free(data);
    return 1;
  }
  if (!iosrt_pvrtc_decode(data, (size_t)size, w, h, two_bpp, has_alpha, out)) {
    fprintf(stderr, "decode failed\n");
    free(data);
    free(out);
    return 1;
  }

  FILE *o = fopen(argv[6], "wb");
  if (!o) {
    free(data);
    free(out);
    return 1;
  }
  fwrite(out, sizeof(uint32_t), (size_t)w * (size_t)h, o);
  fclose(o);
  free(data);
  free(out);
  return 0;
}
