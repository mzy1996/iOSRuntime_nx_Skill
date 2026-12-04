/**
 * @file platform_hooks.c
 * @brief Zombie Infection: native replacement of the game's ARMv7-Thumb layer.
 *
 * About 180 functions in the executable are Thumb code: the Gameloft online /
 * social SDK (GLXPlayer*), its socket layer (CIPhoneSocket), the platform
 * helpers (XP_API_*), the C++ standard-library instantiations used by the
 * server configuration class, and the C++ static initialiser wrapper. None of
 * that is needed by an offline port, and the interpreter's Thumb coverage is
 * intentionally minimal, so **every** Thumb function is replaced by a native
 * stub selected by symbol name. This is also what disables the online features
 * of the game by design.
 *
 * ARM functions (the game itself, Irrlicht, the ObjC runtime glue) always run
 * in the interpreter.
 */
#include "iosrt/hle.h"
#include "iosrt/mem.h"
#include "iosrt/log.h"
#include "iosrt/macho.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "game"

extern GuestMem *g_guest_mem;

static uint32_t hook_ret0(Cpu *c, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
  static int trace = -1, count;
  if (trace < 0) trace = getenv("ZI_TRACE_STUBS") ? 1 : 0;
  if (trace && count++ < 60) {
    gaddr pc = c->r[15];
    LOGW(TAG, "stub called: pc=%08x lr=%08x a0=%08x a1=%08x a2=%08x a3=%08x", pc, c->r[14], a0, a1,
         a2, a3);
  }
  (void)c; (void)a0; (void)a1; (void)a2; (void)a3;
  return 0;
}

/* Platform helpers that should keep working offline: they are thin wrappers
 * around libc and are reimplemented natively so the engine's file/save code
 * behaves exactly as on iOS. */
static uint32_t hook_memcpy(Cpu *c, uint32_t dst, uint32_t src, uint32_t n, uint32_t a3) {
  (void)c; (void)a3;
  if (dst && src && n && gmem_valid((GuestMem *)g_guest_mem, dst, n) &&
      gmem_valid((GuestMem *)g_guest_mem, src, n))
    memmove(g2h((GuestMem *)g_guest_mem, dst), g2h((GuestMem *)g_guest_mem, src), n);
  return dst;
}
static uint32_t hook_memset(Cpu *c, uint32_t dst, uint32_t value, uint32_t n, uint32_t a3) {
  (void)c; (void)a3;
  if (dst && n && gmem_valid((GuestMem *)g_guest_mem, dst, n))
    memset(g2h((GuestMem *)g_guest_mem, dst), (int)(value & 0xFF), n);
  return dst;
}
static uint32_t hook_strlen(Cpu *c, uint32_t s, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  if (!s) return 0;
  return (uint32_t)strlen((const char *)g2h((GuestMem *)g_guest_mem, s));
}
static uint32_t hook_strcpy(Cpu *c, uint32_t dst, uint32_t src, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (dst && src) {
    const char *s = (const char *)g2h((GuestMem *)g_guest_mem, src);
    strcpy((char *)g2h((GuestMem *)g_guest_mem, dst), s);
  }
  return dst;
}
static uint32_t hook_strncpy(Cpu *c, uint32_t dst, uint32_t src, uint32_t n, uint32_t a3) {
  (void)c; (void)a3;
  if (dst && src) {
    const char *s = (const char *)g2h((GuestMem *)g_guest_mem, src);
    strncpy((char *)g2h((GuestMem *)g_guest_mem, dst), s, n);
  }
  return dst;
}
static uint32_t hook_strcat(Cpu *c, uint32_t dst, uint32_t src, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (dst && src) {
    const char *s = (const char *)g2h((GuestMem *)g_guest_mem, src);
    strcat((char *)g2h((GuestMem *)g_guest_mem, dst), s);
  }
  return dst;
}
static uint32_t hook_strcmp(Cpu *c, uint32_t a, uint32_t b, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (!a || !b) return a ? 1 : (b ? -1 : 0);
  return (uint32_t)strcmp((const char *)g2h((GuestMem *)g_guest_mem, a),
                          (const char *)g2h((GuestMem *)g_guest_mem, b));
}
static uint32_t hook_strchr(Cpu *c, uint32_t s, uint32_t ch, uint32_t a2, uint32_t a3) {
  (void)c; (void)a2; (void)a3;
  if (!s) return 0;
  const char *p = (const char *)g2h((GuestMem *)g_guest_mem, s);
  const char *hit = strchr(p, (int)(ch & 0xFF));
  return hit ? (uint32_t)((uintptr_t)hit - (uintptr_t)g_guest_mem->arena) : 0;
}
static uint32_t hook_atoi(Cpu *c, uint32_t s, uint32_t a1, uint32_t a2, uint32_t a3) {
  (void)c; (void)a1; (void)a2; (void)a3;
  if (!s) return 0;
  return (uint32_t)atoi((const char *)g2h((GuestMem *)g_guest_mem, s));
}

void iosrt_register_game_hooks(MachoImage *image) {
  static const struct {
    const char *name;
    HleFn fn;
  } specials[] = {
      {"_XP_API_MEMCPY", hook_memcpy},
      {"_XP_API_MEMSET", hook_memset},
      {"_XP_API_STRLEN", hook_strlen},
      {"_XP_API_STRCPY", hook_strcpy},
      {"_XP_API_STRNCPY", hook_strncpy},
      {"_XP_API_STRCAT", hook_strcat},
      {"_XP_API_STRCMP", hook_strcmp},
      {"_XP_API_STRCHR", hook_strchr},
      {"_XP_API_ATOI", hook_atoi},
  };

  int nsyms = macho_symbol_count(image);
  int thumb_hooks = 0;
  for (int i = 0; i < nsyms; i++) {
    const char *name = NULL;
    gaddr value = 0;
    bool thumb = false;
    if (!macho_symbol_at(image, i, &name, &value, &thumb)) continue;
    if (!thumb || !value) continue;
    HleFn fn = hook_ret0;
    for (size_t s = 0; s < sizeof(specials) / sizeof(specials[0]); s++)
      if (strcmp(name, specials[s].name) == 0) fn = specials[s].fn;
    /* Only the online/network layer is stubbed: everything else (XP_API file
     * helpers, SSEncDec, config paths, ...) is real game logic that the Thumb
     * interpreter executes, exactly like the Vita port runs it natively. */
    if (fn == hook_ret0) {
      static const char *const online[] = {"CIPhoneSocket", "threadGetHostByName", "GLXPlayer",
                                           "gllive",       "Socket",             "Online",
                                           "GLLive",       "Http",               "Chat"};
      bool is_online = false;
      for (size_t k = 0; k < sizeof(online) / sizeof(online[0]); k++)
        if (strstr(name, online[k])) { is_online = true; break; }
      if (!is_online) continue; /* leave the original Thumb code in place */
    }
    if (fn == hook_ret0 && thumb_hooks < 40) LOGI(TAG, "stub %08x %s", value & ~1u, name);
    hle_hook(value & ~1u, fn, name);
    thumb_hooks++;
  }
  LOGI(TAG, "%d Thumb functions replaced by native implementations", thumb_hooks);
}
