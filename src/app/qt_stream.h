/* Embedded & Fullscreen QuickTime 6 HTTPS streamer for Mac9Tube (Mac OS 9).
 *
 * Default mode (Quiet Stream, no HDD): fetches only the MP4 'moov' box (or
 * DASH 'moof' headers), opens a QuickTime 6 Reference Movie in RAM via
 * NewMovieFromHandle, and streams media on demand through the in-process
 * 127.0.0.1 Open Transport loopback proxy. Zero disk writes.
 *
 * Optional RAM mode (buffer_full_ram=true): downloads the full track(s) into
 * Mac OS 9 Temporary Memory (TempNewHandle) — still zero disk writes during
 * playback — and enables File > Save Movie... directly from RAM. */
#ifndef MAC9TUBE_QT_STREAM_H
#define MAC9TUBE_QT_STREAM_H

#include <Multiverse.h>

#include "local_proxy.h"
#include "net/net.h"
#include "yt_innertube.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct QtStream QtStream;

void qt_stream_init(void);
void qt_stream_quit(void);
bool qt_stream_available(void);

QtStream *qt_stream_new(WindowPtr win, AuNet *net, LocalProxy *proxy);
void qt_stream_free(QtStream *q);

/* Starts streaming the resolved YtMediaInfo into player_rect (window-local).
 * buffer_full_ram=false streams live without downloading the whole video or
 * writing to disk; buffer_full_ram=true downloads the full track into RAM. */
bool qt_stream_play(QtStream *q, const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen,
                    bool buffer_full_ram, const Rect *player_rect);
void qt_stream_stop(QtStream *q);
void qt_stream_set_rect(QtStream *q, const Rect *player_rect);

/* Enter or exit fullscreen playback for the currently playing video without
 * re-downloading. */
void qt_stream_set_fullscreen(QtStream *q, bool on);
bool qt_stream_is_fullscreen(const QtStream *q);

void qt_stream_idle(QtStream *q);
void qt_stream_draw(QtStream *q);
void qt_stream_activate(QtStream *q, bool active);
bool qt_stream_event(QtStream *q, const EventRecord *ev);

bool qt_stream_is_busy(const QtStream *q);
bool qt_stream_is_playing(const QtStream *q);
bool qt_stream_consume_finished(QtStream *q);
bool qt_stream_can_save(const QtStream *q);
void qt_stream_save_mov(QtStream *q, const char *suggested_title);

const char *qt_stream_status(const QtStream *q);
void qt_stream_progress(const QtStream *q, uint32_t *done_kb, uint32_t *total_kb);

#endif
