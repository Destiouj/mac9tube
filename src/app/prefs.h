/* Preferences storage and native Mac OS 9 Preferences window for Mac9Tube. */
#ifndef MAC9TUBE_PREFS_H
#define MAC9TUBE_PREFS_H

#include <Multiverse.h>
#include <stdbool.h>

typedef struct Mac9Prefs {
    bool default_video;   /* false = Audio (M4A), true = Video (MP4) */
    int video_res;        /* 144, 240, 360 (muxed default), 480, or 720 */
    bool play_fullscreen; /* open video in fullscreen window */
    bool auto_next;       /* auto-play next track in playlist */
    bool buffer_full_ram; /* false = quiet stream (no HDD), true = download full video to RAM */
    bool use_recordilla;  /* use embedded Recordilla player engine */
    bool low_bw_audio;    /* prefer 48k HE-AAC (itag 139) over 128k AAC (itag 140) */
    bool check_updates;   /* check GitHub Releases on launch */
} Mac9Prefs;

void prefs_defaults(Mac9Prefs *p);
void prefs_load(Mac9Prefs *p);
void prefs_save(const Mac9Prefs *p);

void prefs_win_open(Mac9Prefs *prefs, void (*on_changed)(void));
void prefs_win_close(void);
bool prefs_win_is_open(void);
bool prefs_win_handle_event(EventRecord *ev);

#endif
