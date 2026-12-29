/* In-memory debug ring-buffer logger and native Mac OS 9 Debug Log window. */
#ifndef MAC9TUBE_DEBUG_LOG_H
#define MAC9TUBE_DEBUG_LOG_H

#include <stdbool.h>
#include <stddef.h>

#ifdef MAC9TUBE_MACOS9
#include <Multiverse.h>
#include "core/core.h"

void dbg_init(void);
void dbg_log(const char *cat, const char *fmt, ...);
void dbg_clear(void);
bool dbg_verbose(void);
void dbg_set_verbose(bool on);
int dbg_line_count(void);

/* Formats optional header + full log ring buffer with LF (\n) line endings for HTTP serving. */
void dbg_format_report_lf(AuBuf *out, const char *extra_header);

/* Copies optional header + full log ring buffer to the Mac OS 9 Clipboard ('TEXT'). */
bool dbg_copy_to_clipboard(const char *extra_header);
/* Saves optional header + full log ring buffer to "Mac9Tube Debug Log.txt" beside the app. */
bool dbg_save_to_file(const char *extra_header);

typedef void (*DbgStatsFn)(char *out, size_t cap);
typedef void (*DbgActionFn)(void);

void dbg_win_open(DbgStatsFn stats_fn, DbgActionFn copy_report_fn, DbgActionFn save_report_fn);
void dbg_win_close(void);
bool dbg_win_is_open(void);
bool dbg_win_handle_event(const EventRecord *ev);
void dbg_win_idle(void);

#else
/* Host unit-test no-op stubs */
static inline void dbg_init(void) {}
static inline void dbg_log(const char *cat, const char *fmt, ...)
{
    (void)cat;
    (void)fmt;
}
static inline void dbg_clear(void) {}
static inline bool dbg_verbose(void) { return false; }
static inline void dbg_set_verbose(bool on) { (void)on; }
static inline int dbg_line_count(void) { return 0; }
#endif

#endif
