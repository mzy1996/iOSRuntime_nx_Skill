/**
 * @file log.c
 * @brief Logging: level filter, optional file sink, console forwarding.
 *
 * A line looks like:
 *
 *      [    1234 ms] I [mem] arena reserved: 512 MB
 *
 * The timestamp is milliseconds since log_init() (which the platform layer
 * calls early in plat_init()), the letter is the level (T/D/I/W/E) and the
 * bracketed field is the tag.  Every line is handed to plat_write_console(),
 * which decides where it becomes visible: stdout + data_dir/log.txt on the
 * host, the libnx text console + a memory buffer flushed at shutdown on the
 * Switch.
 *
 * Threading: the guest is single-threaded, but the audio thread logs the odd
 * message (buffer underruns).  Rather than linking a full mutex (or pulling
 * lock support into the audio path) we use a single atomic flag as a spin
 * lock; the critical section is one vsnprintf + one write, so a waiter spins
 * for microseconds at most.
 *
 * The file sink is deliberately optional and independent from the console
 * path: platform_host.c only opens it when the caller asked for boot tracing
 * (cfg->trace_boot), because in the normal case the host backend already
 * routes plat_write_console() into data_dir/log.txt and two writers would
 * duplicate every line.  iosrt_log_has_sink() lets the backend detect that
 * case without a change to log.h.
 */
#include "iosrt/log.h"
#include "iosrt/platform.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define LOG_MSG_MAX 1024
#define LOG_LINE_MAX (LOG_MSG_MAX + 128)

static IosrtLogLevel g_level = LOG_INFO;
static FILE *g_sink = NULL;
static uint64_t g_start_us = 0;
static bool g_start_seen = false;

static atomic_flag g_lock = ATOMIC_FLAG_INIT;

static void log_lock(void) {
  while (atomic_flag_test_and_set_explicit(&g_lock, memory_order_acquire)) {
    /* spin: the critical section is a formatting pass and one write */
  }
}

static void log_unlock(void) {
  atomic_flag_clear_explicit(&g_lock, memory_order_release);
}

static const char kLevelLetter[] = {'T', 'D', 'I', 'W', 'E', 'N'};

static uint64_t log_now_ms(void) {
  uint64_t now = plat_time_us();
  if (!g_start_seen) {
    /* log_init() has not run (very early call): make the timestamp relative to
     * the first message instead of to the platform epoch. */
    g_start_us = now;
    g_start_seen = true;
  }
  if (now < g_start_us) return 0;
  return (now - g_start_us) / 1000u;
}

void log_init(IosrtLogLevel level, const char *file_path) {
  log_lock();
  g_level = (level >= LOG_NONE) ? LOG_NONE : level;
  if (g_sink) {
    fflush(g_sink);
    fclose(g_sink);
    g_sink = NULL;
  }
  if (file_path && file_path[0]) {
    g_sink = fopen(file_path, "ab");
    /* A failed sink is not fatal: console logging keeps working. */
  }
  g_start_us = plat_time_us();
  g_start_seen = true;
  log_unlock();
}

void log_shutdown(void) {
  log_lock();
  if (g_sink) {
    fflush(g_sink);
    fclose(g_sink);
    g_sink = NULL;
  }
  log_unlock();
}

void log_set_level(IosrtLogLevel level) {
  log_lock();
  g_level = (level >= LOG_NONE) ? LOG_NONE : level;
  log_unlock();
}

bool log_enabled(IosrtLogLevel level) {
  IosrtLogLevel cur;
  log_lock();
  cur = g_level;
  log_unlock();
  return level >= cur && level < LOG_NONE;
}

bool iosrt_log_has_sink(void) {
  bool has;
  log_lock();
  has = g_sink != NULL;
  log_unlock();
  return has;
}

void log_printf(IosrtLogLevel level, const char *tag, const char *fmt, ...) {
  char msg[LOG_MSG_MAX];
  char line[LOG_LINE_MAX];
  va_list ap;
  size_t len;
  int n;
  uint64_t ms;

  if (level < LOG_TRACE) level = LOG_TRACE;
  if (level >= LOG_NONE) return;

  log_lock();
  if (level < g_level) {
    log_unlock();
    return;
  }
  log_unlock();

  if (!fmt) fmt = "";

  va_start(ap, fmt);
  n = vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  if (n < 0) msg[0] = '\0';

  ms = log_now_ms();

  n = snprintf(line, sizeof line, "[%8llu ms] %c [%s] %s\n",
               (unsigned long long)ms, kLevelLetter[level],
               (tag && tag[0]) ? tag : "-", msg);
  if (n < 0) return;
  len = ((size_t)n < sizeof line) ? (size_t)n : sizeof line - 1;

  log_lock();
  /* Console/run-log first: it is the primary sink on both platforms. */
  plat_write_console(line, len);
  if (g_sink) {
    fwrite(line, 1, len, g_sink);
    fflush(g_sink);
  }
  log_unlock();
}
