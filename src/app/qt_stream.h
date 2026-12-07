/* Embedded & Fullscreen QuickTime 6 HTTPS DASH/MP4 streamer for Mac9Tube (Mac OS 9).
 * Streams YouTube M4A audio (itag 140/139) or synchronized H.264 video + M4A
 * audio into a B-frame-reordered self-contained QuickTime 6 .mov. */
#ifndef MAC9TUBE_QT_STREAM_H
#define MAC9TUBE_QT_STREAM_H

#include <Multiverse.h>

#include "net/net.h"
#include "yt_innertube.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct QtStream QtStream;

void qt_stream_init(void);
void qt_stream_quit(void);
bool qt_stream_available(void);

QtStream *qt_stream_new(WindowPtr win, AuNet *net);
void qt_stream_free(QtStream *q);

/* Starts streaming the resolved YtMediaInfo into player_rect (window-local).
 * want_video=false streams M4A audio only; want_video=true picks the H.264
 * resolution closest to target_res (144/240/360/480/720) and muxes with M4A.
 * When fullscreen=true and want_video=true, opens a borderless fullscreen
 * QuickTime window as soon as buffering finishes. */
bool qt_stream_play(QtStream *q, const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen,
                    const Rect *player_rect);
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
