/**
 * @file host.h
 * @brief Guest-side layouts of the objects created by the native frameworks.
 *
 * Every native object starts with the standard Objective-C isa word so guest
 * code can send it messages, followed by a reference count and type-specific
 * fields. Native method handlers receive the *guest address* of the object and
 * cast `g2h(mem, self)` to the matching struct. All pointers stored inside are
 * guest addresses (`gaddr`).
 */
#ifndef IOSRT_HOST_H
#define IOSRT_HOST_H

#include <stdint.h>
#include <stdbool.h>
#include "iosrt/iosrt.h"
#include "iosrt/mem.h"
#include "iosrt/objc.h"

/** Common header of every native object. */
typedef struct HostObj {
  gaddr isa;
  uint32_t refcount;
  uint32_t flags;
} HostObj;

/** NSString: immutable UTF-8 string stored in guest memory. */
typedef struct HostString {
  HostObj h;
  gaddr utf8;      /**< NUL-terminated UTF-8 bytes. */
  uint32_t length; /**< Number of UTF-16 code units (what -length returns). */
} HostString;

/** NSData / NSMutableData. */
typedef struct HostData {
  HostObj h;
  gaddr bytes;
  uint32_t length;
  uint32_t capacity;
} HostData;

/** NSArray / NSMutableArray. */
typedef struct HostArray {
  HostObj h;
  gaddr items; /**< gaddr[count] */
  uint32_t count;
  uint32_t capacity;
  bool mutable_;
} HostArray;

/** NSDictionary / NSMutableDictionary (linear key/value arrays). */
typedef struct HostDict {
  HostObj h;
  gaddr keys;
  gaddr values;
  uint32_t count;
  uint32_t capacity;
} HostDict;

/** NSNumber (stores both representations for exact round-trips). */
typedef struct HostNumber {
  HostObj h;
  double d;
  int64_t i;
  uint8_t kind; /* 0 int, 1 double, 2 bool */
} HostNumber;

/** NSDate. */
typedef struct HostDate {
  HostObj h;
  double seconds; /* since 1970 */
} HostDate;

/** NSTimer. */
typedef struct HostTimer {
  HostObj h;
  gaddr target;
  gaddr selector;
  gaddr user_info;
  double interval;
  double fire_time; /* seconds, monotonic */
  bool repeats;
  bool valid;
} HostTimer;

/** CGFloat helpers. */
typedef struct HostPoint { float x, y; } HostPoint;
typedef struct HostSize { float w, h; } HostSize;
typedef struct HostRect { float x, y, w, h; } HostRect;

/**
 * UIView. IMPORTANT: the application subclasses UIView (EAGLView, substView)
 * with an instanceStart of 0x24, so the native UIView payload must never
 * exceed that. Extra per-view state lives in a side table in uikit.c.
 */
typedef struct HostView {
  HostObj h;      /* 12 bytes */
  HostRect frame; /* 16 bytes */
  uint32_t flags;
} HostView; /* 32 bytes <= 0x24 */

/** UIWindow is a view (not subclassed by the application). */
typedef struct HostWindow {
  HostView view;
  bool key;
  bool visible;
} HostWindow;

/** UIColor. */
typedef struct HostColor {
  HostObj h;
  float r, g, b, a;
} HostColor;

/** UIFont. */
typedef struct HostFont {
  HostObj h;
  float size;
  bool bold;
  gaddr name;
} HostFont;

/** UIImage. */
typedef struct HostImage {
  HostObj h;
  int width, height;
  gaddr pixels; /* RGBA8888 */
  gaddr name;
} HostImage;

/** EAGLContext. */
typedef struct HostEaglContext {
  HostObj h;
  int api;
  bool current;
} HostEaglContext;

/** CAEAGLLayer. */
typedef struct HostEaglLayer {
  HostObj h;
  bool opaque;
  uint32_t format;
  bool retained_backing;
} HostEaglLayer;

/** UIApplication. */
typedef struct HostApplication {
  HostObj h;
  gaddr delegate;
  gaddr window;
  bool status_bar_hidden;
} HostApplication;

/** NSTimer + run loop bookkeeping lives in uikit.c. */
double host_now_seconds(void);

/* Helpers shared by the native framework implementations. */
HostString *host_string_new(gaddr cls, const char *utf8);
HostString *host_string_new_len(gaddr cls, const char *utf8, uint32_t byte_len);
HostString *host_string_from_guest(gaddr cls, gaddr guest_utf8);
const char *host_string_utf8(gaddr obj);
HostString *host_string_format(gaddr cls, const char *fmt, ...);
HostArray *host_array_new(gaddr cls, uint32_t capacity, bool mutable_);
void host_array_add(gaddr array, gaddr item);
HostDict *host_dict_new(gaddr cls, uint32_t capacity);
void host_dict_set(gaddr dict, gaddr key, gaddr value);
gaddr host_dict_get(gaddr dict, gaddr key);
HostNumber *host_number_new(gaddr cls, double d, int64_t i, uint8_t kind);
gaddr host_string_value(gaddr obj); /* [obj description] as an NSString */

/** Create an NSString from a host C string / format. */
gaddr host_nsstring(const char *utf8);
gaddr host_nsstring_fmt(const char *fmt, ...);
/** Copy the UTF-8 contents of any string object into `buf`. */
char *host_cstr(gaddr obj, char *buf, size_t n);
/** Numeric value of an NSNumber or numeric NSString. */
double host_number_value(gaddr obj);
/** Timers (NSTimer is implemented in fnd.c, fired by the run loop). */
gaddr host_timer_new(gaddr target, gaddr selector, gaddr user_info, double interval, bool repeats);
int host_timers_fire(void);
/** Send a message by selector name (used by internal callbacks). */
uint32_t host_send(gaddr recv, const char *sel, int nargs, ...);

#endif /* IOSRT_HOST_H */
