/**
 * @file hle.c
 * @brief Import registry, thunks, function hooks and native dispatch.
 *
 * Every symbol the guest imports is resolved to one of:
 *   - a native handler (registered with hle_register), reached through a
 *     4-byte "thunk" slot in the GUEST_THUNK_BASE region. When the interpreter
 *     sees its PC inside that region it runs the handler and returns to LR;
 *   - a native data object (hle_register_data), e.g. constants or vtables,
 *     whose guest address is stored directly in the bind slot;
 *   - an Objective-C class reference (handled by objc.c);
 *   - an "unimplemented" thunk that logs its first call and returns 0.
 *
 * The same mechanism supports *hooks*: replacing a function that is defined
 * inside the guest image (this game's ARMv7-Thumb platform/online layer) with a
 * native implementation selected by symbol name.
 */
#include "iosrt/hle.h"
#include "iosrt/log.h"
#include "iosrt/mem.h"
#include "iosrt/objc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "hle"
#define MAX_IMPORTS 4096
#define MAX_THUNKS 8192
#define MAX_HOOKS 4096
#define NAME_TABLE_SIZE 8192

typedef enum ImportKind {
  IMPORT_UNSET = 0,
  IMPORT_CODE,
  IMPORT_DATA,
} ImportKind;

typedef struct Import {
  char *name;
  HleFn fn;
  gaddr thunk;
  gaddr data;
  ImportKind kind;
  bool stub;
  uint64_t calls;
  bool warned;
} Import;

typedef struct Hook {
  gaddr target;
  HleFn fn;
  const char *name;
  uint64_t calls;
} Hook;

static Import g_imports[MAX_IMPORTS];
static int g_nimports;
static int g_name_table[NAME_TABLE_SIZE]; /* import index + 1, 0 = empty */
static Import *g_thunks[MAX_THUNKS];
static int g_nthunks;
static Hook g_hooks[MAX_HOOKS];
static int g_nhooks;
static uint64_t g_stub_calls;

/* Ring buffer with the most recent import calls (post-mortem diagnostics). */
#define HLE_HISTORY 48
typedef struct HleHistEntry {
  gaddr thunk;
  const char *name;
  uint32_t a0, a1, a2, a3;
  uint32_t lr;
} HleHistEntry;
static HleHistEntry g_hist[HLE_HISTORY];
static int g_hist_pos, g_hist_count;

void hle_dump_history(void) {
  LOGW(TAG, "last %d import calls:", g_hist_count < HLE_HISTORY ? g_hist_count : HLE_HISTORY);
  int n = g_hist_count < HLE_HISTORY ? g_hist_count : HLE_HISTORY;
  for (int i = 0; i < n; i++) {
    int idx = (g_hist_pos - n + i + HLE_HISTORY * 2) % HLE_HISTORY;
    HleHistEntry *e = &g_hist[idx];
    LOGW(TAG, "  %-42s lr=%08x a0=%08x a1=%08x a2=%08x a3=%08x", e->name ? e->name : "?",
         e->lr, e->a0, e->a1, e->a2, e->a3);
  }
}

extern GuestMem *g_guest_mem;

static unsigned name_hash(const char *s) {
  unsigned h = 2166136261u;
  while (*s) {
    h ^= (unsigned char)*s++;
    h *= 16777619u;
  }
  return h;
}

static Import *find_import(const char *name) {
  unsigned slot = name_hash(name) & (NAME_TABLE_SIZE - 1);
  for (;;) {
    int entry = g_name_table[slot];
    if (!entry) return NULL;
    if (strcmp(g_imports[entry - 1].name, name) == 0) return &g_imports[entry - 1];
    slot = (slot + 1) & (NAME_TABLE_SIZE - 1);
  }
}

static Import *add_import(const char *name) {
  if (g_nimports >= MAX_IMPORTS) {
    LOGE(TAG, "import table full");
    return NULL;
  }
  Import *imp = &g_imports[g_nimports];
  memset(imp, 0, sizeof(*imp));
  imp->name = strdup(name);
  imp->kind = IMPORT_UNSET;
  unsigned slot = name_hash(name) & (NAME_TABLE_SIZE - 1);
  while (g_name_table[slot]) slot = (slot + 1) & (NAME_TABLE_SIZE - 1);
  g_name_table[slot] = g_nimports + 1;
  g_nimports++;
  return imp;
}

static Import *get_or_add(const char *name) {
  Import *imp = find_import(name);
  return imp ? imp : add_import(name);
}

/* Registration accepts names with or without the Mach-O leading underscore. */
static const char *canon(const char *symbol, char *buf, size_t n) {
  if (symbol[0] == '_') snprintf(buf, n, "%s", symbol);
  else snprintf(buf, n, "_%s", symbol);
  return buf;
}

bool hle_register(const char *symbol, HleFn fn) {
  char buf[256];
  Import *imp = get_or_add(canon(symbol, buf, sizeof(buf)));
  if (!imp) return false;
  imp->fn = fn;
  imp->kind = IMPORT_CODE;
  imp->stub = false;
  return true;
}

bool hle_register_data(const char *symbol, gaddr value) {
  char buf[256];
  Import *imp = get_or_add(canon(symbol, buf, sizeof(buf)));
  if (!imp) return false;
  imp->data = value;
  imp->kind = IMPORT_DATA;
  return true;
}

bool hle_register_alias(const char *symbol, const char *canonical) {
  char buf[256], buf2[256];
  const char *name = canon(symbol, buf, sizeof(buf));
  const char *target = canon(canonical, buf2, sizeof(buf2));
  Import *src = find_import(target);
  if (!src) return false;
  if (src->kind == IMPORT_DATA) return hle_register_data(name, src->data);
  if (src->kind == IMPORT_CODE) return hle_register(name, src->fn);
  return false;
}

bool hle_register_stub(const char *symbol) {
  char buf[256];
  Import *imp = get_or_add(canon(symbol, buf, sizeof(buf)));
  if (!imp) return false;
  imp->kind = IMPORT_UNSET;
  imp->stub = true;
  imp->fn = NULL;
  return true;
}

gaddr hle_thunk_for_symbol(const char *symbol) {
  char buf[256];
  Import *imp = find_import(canon(symbol, buf, sizeof(buf)));
  if (!imp) return 0;
  return imp->thunk;
}

/* ------------------------------------------------------------------------- */
/* Hooks                                                                      */
/* ------------------------------------------------------------------------- */

void hle_hook(gaddr target, HleFn fn, const char *name) {
  if (!target || g_nhooks >= MAX_HOOKS) {
    LOGW(TAG, "cannot hook %s at %08x", name, target);
    return;
  }
  int i = g_nhooks - 1;
  while (i >= 0 && g_hooks[i].target > target) {
    g_hooks[i + 1] = g_hooks[i];
    i--;
  }
  if (i >= 0 && g_hooks[i].target == target) {
    g_hooks[i].fn = fn;
    return;
  }
  g_hooks[i + 1].target = target;
  g_hooks[i + 1].fn = fn;
  g_hooks[i + 1].name = name;
  g_hooks[i + 1].calls = 0;
  g_nhooks++;
}

bool hle_hook_lookup_named(gaddr pc, HleFn *out, const char **name) {
  int lo = 0, hi = g_nhooks - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    gaddr t = g_hooks[mid].target;
    if (t == pc) {
      *out = g_hooks[mid].fn;
      if (name) *name = g_hooks[mid].name;
      return true;
    }
    if (t < pc) lo = mid + 1;
    else hi = mid - 1;
  }
  return false;
}

void hle_invoke_hook(Cpu *cpu, HleFn fn, const char *name) {
  gaddr lr = cpu->r[14];
  extern void step_trace_hle_begin(void), step_trace_hle_end(void);
  step_trace_hle_begin();
  uint32_t result = fn(cpu, cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3]);
  step_trace_hle_end();
  {
    extern void step_trace_hle(const char *name, uint32_t ret, uint32_t lr, uint32_t a0,
                               uint32_t a1, uint32_t a2, uint32_t a3);
    step_trace_hle(name, result, lr, cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3]);
  }
  if (cpu->tail_call) {
    cpu->tail_call = false;
    return;
  }
  cpu->r[0] = result;
  /* Returning is an interworking branch: the mode follows bit 0 of the return
   * address. Without this an ARM caller that reached a Thumb function keeps
   * CPSR.T set and executes its own code as Thumb. */
  if (lr & 1) cpu->cpsr |= 0x20u; else cpu->cpsr &= ~0x20u;
  cpu->r[15] = lr & ~1u;
}

/* ------------------------------------------------------------------------- */
/* Resolution                                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t stub_handler(Cpu *cpu, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)cpu;
  (void)a0;
  (void)a1;
  (void)a2;
  (void)a3;
  return 0;
}

static gaddr make_thunk(Import *imp) {
  if (imp->thunk) return imp->thunk;
  if (g_nthunks >= MAX_THUNKS) {
    LOGE(TAG, "out of thunk space");
    return 0;
  }
  imp->thunk = GUEST_THUNK_BASE + (gaddr)g_nthunks * 4;
  g_thunks[g_nthunks++] = imp;
  return imp->thunk;
}

gaddr hle_resolve(const char *symbol) {
  char buf[256];
  const char *name = canon(symbol, buf, sizeof(buf));

  if (strncmp(name, "_OBJC_CLASS_$_", 14) == 0) {
    gaddr cls = objc_class_named(name + 14);
    if (cls) return cls;
    LOGW(TAG, "unknown Objective-C class '%s'", name + 14);
    return 0;
  }
  if (strncmp(name, "_OBJC_METACLASS_$_", 18) == 0) {
    gaddr cls = objc_class_named(name + 18);
    return cls ? objc_metaclass(cls) : 0;
  }
  if (strcmp(name, "_OBJC_EHTYPE_id") == 0) return objc_class_named("NSObject");
  if (strncmp(name, "_OBJC_EHTYPE_$_", 15) == 0) return objc_class_named(name + 15);

  Import *imp = get_or_add(name);
  if (!imp) return 0;
  if (imp->kind == IMPORT_DATA) return imp->data;
  if (!imp->fn) {
    if (!imp->stub) {
      imp->stub = true;
    }
    imp->fn = stub_handler;
  }
  return make_thunk(imp);
}

void hle_invoke(Cpu *cpu, gaddr thunk) {
  gaddr idx = (thunk - GUEST_THUNK_BASE) >> 2;
  if (idx < 0 || idx >= (gaddr)g_nthunks) {
    snprintf(cpu->fault, sizeof(cpu->fault), "call to unknown thunk %08x", thunk);
    return;
  }
  Import *imp = g_thunks[idx];
  gaddr lr = cpu->r[14];
  imp->calls++;
  {
    static int trace_mode = -1;
    if (trace_mode < 0) trace_mode = getenv("ZI_TRACE_HLE") ? 1 : 0;
    if (trace_mode && imp->calls <= 4) {
      LOGD(TAG, "call %-44s a0=%08x a1=%08x a2=%08x a3=%08x lr=%08x", imp->name, cpu->r[0],
           cpu->r[1], cpu->r[2], cpu->r[3], lr);
    }
  }
  {
    HleHistEntry *e = &g_hist[g_hist_pos];
    e->thunk = thunk;
    e->name = imp->name;
    e->a0 = cpu->r[0];
    e->a1 = cpu->r[1];
    e->a2 = cpu->r[2];
    e->a3 = cpu->r[3];
    e->lr = lr;
    g_hist_pos = (g_hist_pos + 1) % HLE_HISTORY;
    g_hist_count++;
  }
  uint32_t result;
  if (imp->stub || !imp->fn) {
    g_stub_calls++;
    if (!imp->warned) {
      imp->warned = true;
      LOGW(TAG, "unimplemented import %s (a0=%08x a1=%08x a2=%08x a3=%08x)", imp->name, cpu->r[0],
           cpu->r[1], cpu->r[2], cpu->r[3]);
    }
    result = 0;
  } else {
    {
      extern void step_trace_hle_begin(void), step_trace_hle_end(void);
      step_trace_hle_begin();
      result = imp->fn(cpu, cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3]);
      step_trace_hle_end();
    }
  }
  {
    extern void step_trace_hle(const char *name, uint32_t ret, uint32_t lr, uint32_t a0,
                               uint32_t a1, uint32_t a2, uint32_t a3);
    step_trace_hle(imp->name, result, lr, cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3]);
  }
  /* ZI_TRACE_IMPORTS=<max>: log every HLE import call with its arguments and the
   * value it returned, in order.  Used to find the call that hands the game a
   * null object during start-up. */
  {
    static int limit = -2;
    static int shown;
    if (limit == -2) {
      const char *e = getenv("ZI_TRACE_IMPORTS");
      limit = e ? atoi(e) : -1;
      /* `ZI_TRACE_IMPORTS=1` enables the trace with a sensible default cap;
       * larger values select the cap directly. */
      if (e && limit <= 1) limit = 400;
    }
    if (limit > 0 && shown < limit) {
      shown++;
      LOGI(TAG, "IMPCALL #%d %s(a0=%08x a1=%08x a2=%08x a3=%08x) = %08x lr=%08x", shown, imp->name,
           cpu->r[0], cpu->r[1], cpu->r[2], cpu->r[3], result, lr);
    }
  }
  if (cpu->tail_call) {
    /* The handler redirected execution into guest code (objc_msgSend). The
     * registers are the method's arguments: in particular r0 is `self` and
     * must NOT be overwritten with the handler's return value. */
    cpu->tail_call = false;
    return;
  }
  cpu->r[0] = result;
  /* Interworking return: the mode follows bit 0 of the return address. */
  if (lr & 1) cpu->cpsr |= 0x20u; else cpu->cpsr &= ~0x20u;
  cpu->r[15] = lr & ~1u;
}

const char *hle_symbol_name(gaddr thunk) {
  gaddr idx = (thunk - GUEST_THUNK_BASE) >> 2;
  if (idx >= (gaddr)g_nthunks) return "?";
  return g_thunks[idx]->name;
}

int hle_count(void) { return g_nimports; }

void hle_print_stats(void) {
  int used = 0, stubs = 0;
  uint64_t calls = 0;
  for (int i = 0; i < g_nimports; i++) {
    if (g_imports[i].calls) used++;
    if (g_imports[i].stub) stubs++;
    calls += g_imports[i].calls;
  }
  LOGI(TAG, "imports: %d registered (%d unimplemented), %d called, %llu calls", g_nimports, stubs,
       used, (unsigned long long)calls);
  LOGI(TAG, "hooks: %d installed, %llu unimplemented calls", g_nhooks,
       (unsigned long long)g_stub_calls);
  if (stubs) {
    int shown = 0;
    for (int i = 0; i < g_nimports && shown < 24; i++) {
      if (g_imports[i].stub && g_imports[i].calls) {
        LOGW(TAG, "  missing: %-40s %llu calls", g_imports[i].name,
             (unsigned long long)g_imports[i].calls);
        shown++;
      }
    }
  }
}

void hle_exit(Cpu *cpu, int code) {
  cpu->halted = true;
  cpu->exit_code = code;
}

void hle_thread_yield(Cpu *cpu) { (void)cpu; }
