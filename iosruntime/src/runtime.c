/**
 * @file runtime.c
 * @brief Runtime bootstrap: memory, loader, HLE registration and guest entry.
 */
#include "iosrt/runtime.h"
#include "iosrt/cpu.h"
#include "iosrt/gles.h"
#include "iosrt/hle.h"
#include "iosrt/log.h"
#include "iosrt/macho.h"
#include "iosrt/mem.h"
#include "iosrt/objc.h"
#include "iosrt/platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Iosrt g_iosrt;

/* Index of the constructor currently running (diagnostics only). */
int g_ctor_index = -1;

/* Optional modules: weak fallbacks keep the runtime linkable while a module is
 * disabled or not yet built for a given platform. */
__attribute__((weak)) void iosrt_register_libc(void) {}
__attribute__((weak)) void iosrt_register_cxx(void) {}
__attribute__((weak)) void iosrt_libc_atexit(void) {}
__attribute__((weak)) void iosrt_register_game_hooks(MachoImage *image) { (void)image; }
__attribute__((weak)) void iosrt_register_openal(void) {}

void iosrt_config_defaults(IosrtConfig *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  cfg->arena_size = GUEST_ARENA_DEFAULT;
  cfg->width = 0;
  cfg->height = 0;
  cfg->trace_boot = true;
}

static const MachoSection *find_section(const MachoImage *img, const char *name) {
  for (int i = 0; i < img->nsects; i++)
    if (strcmp(img->sects[i].name, name) == 0) return &img->sects[i];
  return NULL;
}

/* Push argc/argv onto the guest stack the way crt1 expects them. */
static gaddr build_argv(GuestMem *mem, gaddr sp, int argc, char **argv) {
  gaddr ptrs[16];
  if (argc > 16) argc = 16;
  for (int i = argc - 1; i >= 0; i--) {
    size_t len = strlen(argv[i]) + 1;
    sp -= (gaddr)((len + 7) & ~7u);
    memcpy(g2h(mem, sp), argv[i], len);
    ptrs[i] = sp;
  }
  sp &= ~7u;
  sp -= 4; /* NULL terminator */
  memset(g2h(mem, sp), 0, 4);
  for (int i = argc - 1; i >= 0; i--) {
    sp -= 4;
    memcpy(g2h(mem, sp), &ptrs[i], 4);
  }
  sp -= 4;
  memcpy(g2h(mem, sp), &argc, 4);
  return sp;
}

int iosrt_run(const IosrtConfig *cfg) {
  if (getenv("ZI_FUZZ_IN") && getenv("ZI_FUZZ_OUT")) {
    extern void cpu_fuzz_run(const char *in_path, const char *out_path);
    cpu_fuzz_run(getenv("ZI_FUZZ_IN"), getenv("ZI_FUZZ_OUT"));
    return 0;
  }
  if (getenv("ZI_SELFTEST")) {
    extern void cpu_selftest(void);
    cpu_selftest();
    return 0;
  }
  memset(&g_iosrt, 0, sizeof(g_iosrt));
  g_iosrt.cfg = *cfg;
  {
    extern uint64_t g_global_insn_limit;
    g_global_insn_limit = g_iosrt.cfg.max_instructions;
  }
  if (!g_iosrt.cfg.arena_size) g_iosrt.cfg.arena_size = GUEST_ARENA_DEFAULT;

  if (!plat_init(&g_iosrt.cfg)) {
    LOGE("runtime", "platform initialisation failed");
    return -1;
  }
  if (g_iosrt.cfg.trace_boot) log_set_level(LOG_DEBUG);

  if (!gmem_init(&g_iosrt.mem, g_iosrt.cfg.arena_size)) {
    LOGE("runtime", "cannot reserve the %u MiB guest arena", g_iosrt.cfg.arena_size >> 20);

  plat_shutdown();
    return -2;
  }
  extern GuestMem *g_guest_mem;
  extern Cpu *g_cpu;
  g_guest_mem = &g_iosrt.mem;
  g_iosrt.cpu = cpu_create();
  g_cpu = g_iosrt.cpu;
  if (!g_iosrt.cpu) {
    plat_shutdown();
    return -3;
  }

  int w = g_iosrt.cfg.width ? g_iosrt.cfg.width : 768;
  int h = g_iosrt.cfg.height ? g_iosrt.cfg.height : 1024;
  if (!swgl_init(w, h)) LOGW("runtime", "software GL initialisation failed");
  /* Wire the software GL entry points into the import registry: the guest's
   * OpenGLES imports are dispatched through the same HLE thunks as everything
   * else. */
  {
    const GlImport *gl = swgl_imports();
    int n = swgl_import_count();
    for (int i = 0; i < n; i++) hle_register(gl[i].name, gl[i].fn);
    LOGI("runtime", "%d OpenGL ES entry points registered", n);
  }

  objc_init(g_iosrt.cpu);
  iosrt_register_libc();
  iosrt_register_cxx();
  iosrt_register_openal();

  if (!macho_load(&g_iosrt.image, g_iosrt.cfg.executable, &g_iosrt.mem)) {
    LOGE("runtime", "failed to load %s", g_iosrt.cfg.executable);
    LOGE("runtime", "check that the extracted .app is at %s", g_iosrt.cfg.app_dir);
    plat_shutdown();
    return -4;
  }
  macho_print(&g_iosrt.image);
  if (getenv("ZI_VALIDATE")) {
    extern void cpu_validate_code(const uint8_t *code, size_t len, gaddr base);
    const MachoSection *t = find_section(&g_iosrt.image, "__text");
    if (t) cpu_validate_code(g_iosrt.mem.arena + t->addr, t->size, t->addr);
    plat_shutdown();
    return 0;
  }
  if (getenv("ZI_DUMP_SLOTS")) {
    uint32_t v1 = 0, v2 = 0, v3 = 0;
    gmem_read(&g_iosrt.mem, 0x5931bcu, &v1, 4);
    gmem_read(&g_iosrt.mem, 0x593e44u, &v2, 4);
    gmem_read(&g_iosrt.mem, 0x593000u, &v3, 4);
    LOGI("runtime", "slots: cxa_atexit=%08x nl15=%08x lazy0=%08x", v1, v2, v3);
    uint32_t t1 = 0, t2 = 0, t3 = 0;
    gmem_read(&g_iosrt.mem, 0x3750u, &t1, 4);
    gmem_read(&g_iosrt.mem, 0x3a54u, &t2, 4);
    gmem_read(&g_iosrt.mem, 0x3714u, &t3, 4);
    LOGI("runtime", "text check: 3750=%08x 3a54=%08x 3714=%08x", t1, t2, t3);
  }

  /* Objective-C class metadata from the image. */
  const MachoSection *classes = find_section(&g_iosrt.image, "__objc_classlist");
  if (classes) {
    int n = (int)(classes->size / 4);
    gaddr list[64];
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) {
      uint32_t v = 0;
      gmem_read(&g_iosrt.mem, classes->addr + (gaddr)i * 4, &v, 4);
      list[i] = v;
    }
    objc_set_class_list(list, n);
  }

  iosrt_register_game_hooks(&g_iosrt.image);

  /* Guest stack for constructors and main. */
  gaddr sp = g_iosrt.mem.stack_top & ~7u;
  cpu_reset(g_iosrt.cpu, g_iosrt.image.entry, sp);
  LOGI("runtime", "running %d static constructors", g_iosrt.image.ninits);
  /* Corruption detector: keep a pristine copy of __TEXT and report the first
   * difference after every constructor (ZI_TEXT_GUARD). */
  uint8_t *text_snapshot = NULL;
  const uint32_t text_start = 0x1000, text_end = 0x593000;
  if (getenv("ZI_TEXT_GUARD")) {
    text_snapshot = (uint8_t *)malloc(text_end - text_start);
    if (text_snapshot) memcpy(text_snapshot, g_iosrt.mem.arena + text_start, text_end - text_start);
  }
  int failed_inits = 0;
  int ctor_limit = g_iosrt.image.ninits;
  if (getenv("ZI_CTOR_MAX")) ctor_limit = atoi(getenv("ZI_CTOR_MAX"));
  extern uint64_t g_global_insn_count;
  extern uint64_t g_global_insn_limit;
  g_global_insn_limit = 0; /* unlimited for the constructors as a whole */
  int stalled = 0;
  for (int i = 0; i < ctor_limit; i++) {
    g_ctor_index = i;
    if (g_iosrt.cpu->halted) break;
    /* Watchdog: a single constructor must not spin forever. */
    uint64_t start_insns = g_global_insn_count;
    g_global_insn_limit = start_insns + 40000000ull;
    uint32_t r = cpu_call(g_iosrt.cpu, g_iosrt.image.inits[i], 0, NULL);
    (void)r;
    bool hit = g_global_insn_count >= g_global_insn_limit;
    g_global_insn_limit = 0;
    if (hit) {
      stalled++;
      LOGW("runtime", "constructor #%d at %08x did not finish (40M instruction watchdog)", i,
           g_iosrt.image.inits[i]);
      extern void pc_history_dump(void);
      pc_history_dump();
    }
    if (g_iosrt.cpu->fault[0]) {
      LOGE("runtime", "constructor #%d at %08x faulted", i, g_iosrt.image.inits[i]);
    }
    if ((i + 1) % 100 == 0) LOGI("runtime", "  %d/%d constructors", i + 1, ctor_limit);
  }
  LOGI("runtime", "constructors done (%d failed)", failed_inits);

  /* Entry point (crt1's start): argc at [sp], argv at [sp+4]. */
  char exe_path[512];
  snprintf(exe_path, sizeof(exe_path), "%s", g_iosrt.cfg.executable);
  char *argv[2] = {exe_path, NULL};
  gaddr stack = build_argv(&g_iosrt.mem, g_iosrt.mem.stack_top & ~7u, 1, argv);
  cpu_reset(g_iosrt.cpu, g_iosrt.image.entry, stack);
  LOGI("runtime", "entering guest entry point %08x (sp %08x)", g_iosrt.image.entry, stack);

  uint64_t budget = 0;
  extern uint64_t g_global_insn_limit;
  g_global_insn_limit = g_iosrt.cfg.max_instructions;
  CpuStop stop = cpu_run(g_iosrt.cpu, 0, budget);
  LOGI("runtime", "guest stopped: reason=%d pc=%08x insns=%llu", (int)stop, g_iosrt.cpu->r[15],
       (unsigned long long)g_iosrt.cpu->insns);

  hle_print_stats();
  if (getenv("ZI_DUMP_MEM") && g_iosrt.mem.arena) {
    /* Heap dump for offline inspection of runtime-built structures. */
    FILE *f = fopen(getenv("ZI_DUMP_MEM"), "wb");
    if (f) {
      gaddr base = 0x01000000u, len = 0x00200000u;
      if (base + len <= g_iosrt.mem.size) fwrite(g_iosrt.mem.arena + base, 1, len, f);
      fclose(f);
    }
  }
  if (getenv("ZI_PC_SAMPLE")) {
    extern void pc_sample_dump(const char *path);
    pc_sample_dump(getenv("ZI_PC_SAMPLE"));
  }
  objc_print_stats();
  iosrt_libc_atexit();
  plat_shutdown();
  return g_iosrt.cpu->exit_code;
}
