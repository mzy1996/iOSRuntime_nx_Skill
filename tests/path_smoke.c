/**
 * @file path_smoke.c
 * @brief Host test for plat_path()'s guest-path translation rules.
 *
 * Verifies the mappings the HLE layer depends on:
 *   - Documents/ (relative or absolute)          -> <data>/Documents/
 *   - <anything>.app/...                         -> <app>/...
 *   - "file://" / "file://localhost/" prefixes    -> stripped first
 *   - plain relative paths                       -> <app>/x if it exists,
 *                                                   otherwise <data>/x
 *   - ".." components can never escape the roots
 *
 * Run from build_host/:  .\path_smoke.exe
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#define TEST_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define TEST_MKDIR(p) mkdir((p), 0777)
#endif

#include "iosrt/platform.h"

static int g_failures;

static void expect(const char *guest, const char *suffix) {
  char out[1024];
  const char *res = plat_path(guest, out, sizeof out);
  size_t n = strlen(res);
  size_t s = strlen(suffix);
  int ok = (n >= s) && (strcmp(res + n - s, suffix) == 0);
  printf("%-62s -> %s%s\n", guest, res, ok ? "" : "   <<< MISMATCH");
  if (!ok) {
    printf("    expected suffix: %s\n", suffix);
    ++g_failures;
  }
}

int main(void) {
  IosrtConfig cfg;
  char probe[1024];
  FILE *f;

  memset(&cfg, 0, sizeof cfg);
  cfg.app_dir = "test_app";
  cfg.data_dir = "test_data";

  TEST_MKDIR("test_app"); /* the bundle directory itself is not created by plat_init */

  if (!plat_init(&cfg)) {
    fprintf(stderr, "path_smoke: plat_init failed\n");
    return 1;
  }

  /* The bundle-first rule only applies when the file exists in the bundle. */
  snprintf(probe, sizeof probe, "%sdata.pack", plat_app_root());
  f = fopen(probe, "wb");
  if (!f) fprintf(stderr, "path_smoke: cannot create %s\n", probe);
  else {
    fputs("probe", f);
    fclose(f);
  }
  (void)probe;

  expect("Documents/save.dat", "/test_data/Documents/save.dat");
  expect("/Documents/save.dat", "/test_data/Documents/save.dat");
  expect("/var/mobile/Applications/UUID/Documents/save.dat",
         "/test_data/Documents/save.dat");
  expect("/var/mobile/Applications/UUID/ZombieInfectioniPadUS.app/Info.plist",
         "/test_app/Info.plist");
  expect("/var/mobile/Applications/UUID/ZombieInfectioniPadUS.app/Documents/highscore.dat",
         "/test_data/Documents/highscore.dat");
  expect("ZombieInfectioniPadUS.app/inner/asset.bin", "/test_app/inner/asset.bin");
  expect("file:///var/mobile/Applications/UUID/ZombieInfectioniPadUS.app/data.pack",
         "/test_app/data.pack");
  expect("file://localhost/Documents/remote.txt", "/test_data/Documents/remote.txt");
  expect("data.pack", "/test_app/data.pack");
  expect("missing.bin", "/test_data/missing.bin");
  expect("../../etc/passwd", "/test_data/etc/passwd");
  expect("ZombieInfectioniPadUS.app", "/test_app/");

  if (g_failures) {
    printf("path_smoke: %d FAILURE(S)\n", g_failures);
    plat_shutdown();
    return 1;
  }
  printf("path_smoke: all path mappings ok\n");
  plat_shutdown();
  return 0;
}
