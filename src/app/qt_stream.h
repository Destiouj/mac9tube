/* Embedded & Fullscreen QuickTime 6 HTTPS streamer for Mac9Tube (Mac OS 9).
 *
 *   - Default Quiet Stream (buffer_full_ram=false): registers an in-process
 *     QuickTime 6 DataHandler ('dhlr'/'m9tb'), fetches only the MP4 'moov' /
 *     DASH 'moof' headers, and opens ONE continuous movie with the full
 *     duration right in QuickTime's scrub bar. Streams on demand from a 2 MB
 *     RAM cache with full seeking, zero segment stutter, zero 127.0.0.1
 *     loopback proxy, zero portal, and zero HDD writes.
 *   - Optional Full RAM mode (buffer_full_ram=true): pre-allocates one
 *     TempNewHandle, downloads the full track into RAM, opens via 'hndl',
 *     and enables File > Save Movie... directly from RAM. */
#ifndef MAC9TUBE_QT_STREAM_H
#define MAC9TUBE_QT_STREAM_H

#include <Multiverse.h>

#include "net/net.h"
#include "platform/macos9/net_ot.h"
#include "yt_innertube.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct QtStream QtStream;

void qt_stream_init(void);
void qt_stream_quit(void);
bool qt_stream_available(void);

QtStream *qt_stream_new(WindowPtr win, AuNet *net, AuOtNet *ot);
void qt_stream_free(QtStream *q);

bool qt_stream_play(QtStream *q, const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen,
                    bool buffer_full_ram, const Rect *player_rect);
void qt_stream_stop(QtStream *q);
void qt_stream_set_rect(QtStream *q, const Rect *player_rect);

void qt_stream_set_fullscreen(QtStream *q, bool on);
bool qt_stream_is_fullscreen(const QtStream *q);

void qt_stream_idle(QtStream *q);
void qt_stream_draw(QtStream *q);
void qt_stream_activate(QtStream *q, bool active);
bool qt_stream_event(QtStream *q, const EventRecord *ev);

bool qt_stream_is_busy(const QtStream *q);
bool qt_stream_is_downloading(const QtStream *q);
bool qt_stream_needs_net(const QtStream *q);
bool qt_stream_is_playing(const QtStream *q);
bool qt_stream_consume_finished(QtStream *q);
bool qt_stream_can_save(const QtStream *q);
void qt_stream_save_mov(QtStream *q, const char *suggested_title);

const char *qt_stream_status(const QtStream *q);
void qt_stream_progress(const QtStream *q, uint32_t *done_kb, uint32_t *total_kb);

#endif
