/**
 * @file main_nx.c
 * @brief Nintendo Switch entry point for the Zombie Infection port.
 *
 * Layout on the SD card (configurable through the two constants below):
 *
 *   sdmc:/switch/zombieinfection_nx/zombieinfection.nro
 *   sdmc:/switch/zombieinfection_nx/app/ZombieInfectioniPadUS.app/...
 *   sdmc:/switch/zombieinfection_nx/saves/
 *   sdmc:/switch/zombieinfection_nx/logs/log.txt
 *
 * The launcher probes a few common bundle layouts, sizes the guest arena to
 * what the homebrew heap can actually provide (hbmenu applet mode is much
 * tighter than title-takeover), and runs the runtime.
 */
#include <switch.h>

#include "iosrt/platform.h"
#include "iosrt/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NX_ROOT "sdmc:/switch/zombieinfection_nx"
#define NX_APP NX_ROOT "/app"

/* Candidate executable paths, most specific first. */
static const char *const kExecutables[] = {
    NX_APP "/ZombieInfectioniPadUS.app/ZombieInfectioniPadUS",
    NX_APP "/ZombieInfectioniPadUS",
    NX_ROOT "/ZombieInfectioniPadUS.app/ZombieInfectioniPadUS",
    NX_ROOT "/app/Payload/ZombieInfectioniPadUS.app/ZombieInfectioniPadUS",
};

/* Arena sizes to try, largest first (MB). */
static const unsigned kArenaMB[] = {448, 384, 320, 256, 192, 128};

static const char *probe_executable(void) {
  for (size_t i = 0; i < sizeof(kExecutables) / sizeof(kExecutables[0]); i++) {
    FILE *f = fopen(kExecutables[i], "rb");
    if (f) {
      fclose(f);
      return kExecutables[i];
    }
  }
  return NULL;
}

/* Return the host directory that contains the executable (the .app folder). */
static void app_dir_of(const char *exe, char *out, size_t n) {
  snprintf(out, n, "%s", exe);
  char *slash = strrchr(out, '/');
  if (slash) *slash = '\0';
}

static uint32_t choose_arena(void) {
  for (size_t i = 0; i < sizeof(kArenaMB) / sizeof(kArenaMB[0]); i++) {
    size_t bytes = (size_t)kArenaMB[i] * 1024u * 1024u;
    void *p = malloc(bytes);
    if (p) {
      free(p);
      printf("[nx] guest arena: %u MB\n", kArenaMB[i]);
      return (uint32_t)bytes;
    }
    printf("[nx] guest arena: %u MB not available\n", kArenaMB[i]);
  }
  printf("[nx] no arena size could be allocated\n");
  return 0;
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;

  printf("[nx] iOSRuntime_nx starting\n");
  const char *exe = probe_executable();
  if (!exe) {
    printf("[nx] game executable not found. Expected:\n");
    for (size_t i = 0; i < sizeof(kExecutables) / sizeof(kExecutables[0]); i++)
      printf("[nx]   %s\n", kExecutables[i]);
    /* Give the user a moment to read the console before returning to hbmenu. */
    consoleInit(NULL);
    printf("\nGame files missing.\nPlace the extracted app at:\n  %s/ZombieInfectioniPadUS.app/\n",
           NX_APP);
    printf("Press + to exit.\n");
    consoleUpdate(NULL);
    PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
      padUpdate(&pad);
      if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
      svcSleepThread(16 * 1000 * 1000);
    }
    consoleExit(NULL);
    return 1;
  }

  static char app_dir[512];
  app_dir_of(exe, app_dir, sizeof(app_dir));
  printf("[nx] executable: %s\n", exe);

  IosrtConfig cfg;
  iosrt_config_defaults(&cfg);
  cfg.app_dir = app_dir;
  cfg.data_dir = NX_ROOT;
  cfg.executable = exe;
  cfg.arena_size = choose_arena();
  cfg.width = 320;
  cfg.height = 480;
  cfg.trace_boot = true;
  if (!cfg.arena_size) {
    printf("[nx] out of memory before the guest could start\n");
    return 2;
  }

  int rc = iosrt_run(&cfg);
  printf("[nx] runtime exited with %d\n", rc);
  return rc;
}
