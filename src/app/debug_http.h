/* Lightweight non-blocking Open Transport HTTP server for live Mac9Tube debug logs.
 * Disabled by default; toggled via Debug > Live HTTP Logs (Port 8099).
 * Endpoints:
 *   GET / or /log  -> full live debug report (text/plain, LF line endings)
 *   GET /live      -> auto-refreshing (2s) HTML live log viewer
 *   GET /clear     -> clears the in-memory log ring buffer */
#ifndef MAC9TUBE_DEBUG_HTTP_H
#define MAC9TUBE_DEBUG_HTTP_H

#include "platform/macos9/net_ot.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct DebugHttp DebugHttp;
typedef void (*DbgHttpHeaderFn)(char *out, size_t cap);

DebugHttp *debug_http_new(AuOtNet *ot, DbgHttpHeaderFn header_fn);
void debug_http_free(DebugHttp *s);

/* Starts listening on 0.0.0.0:port (default 8099, auto-fallback up to +10 if busy). */
bool debug_http_start(DebugHttp *s, uint16_t port);
void debug_http_stop(DebugHttp *s);

bool debug_http_is_running(const DebugHttp *s);
bool debug_http_busy(const DebugHttp *s);
uint16_t debug_http_port(const DebugHttp *s);
void debug_http_url(const DebugHttp *s, char *out, size_t cap);

/* Pumps listener and active HTTP clients (call once per event-loop turn). */
void debug_http_idle(DebugHttp *s);

#endif
