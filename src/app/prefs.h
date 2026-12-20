/* Preferences storage and native Mac OS 9 Preferences window for Mac9Tube. */
#ifndef MAC9TUBE_PREFS_H
#define MAC9TUBE_PREFS_H

#include <Multiverse.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct Mac9Prefs {
    bool default_video;   /* false = Audio (M4A), true = Video (MP4) */
    int video_res;        /* 144, 240, 360 (muxed default), 480, or 720 */
    bool play_fullscreen; /* open video in fullscreen window */
    bool auto_next;       /* auto-play next track in playlist */
    bool buffer_full_ram; /* false = quiet stream (no HDD), true = download full video to RAM */
    bool use_recordilla;  /* use embedded Recordilla player engine */
    bool low_bw_audio;    /* prefer 48k HE-AAC (itag 139) over 128k AAC (itag 140) */
    bool grid_view;       /* true = YouTube-style thumbnail preview grid, false = classic list */
    bool vsync;           /* sync video CopyBits to CRT/display VBL to eliminate tearing */
    bool check_updates;   /* check GitHub Releases on launch */
    bool ext_tab;         /* show extra preferences tab */
} Mac9Prefs;

typedef void (*PrefsExtPlayFn)(int item_idx, bool load_all);

void prefs_defaults(Mac9Prefs *p);
void prefs_load(Mac9Prefs *p);
void prefs_save(const Mac9Prefs *p);

void prefs_win_open(Mac9Prefs *prefs, void (*on_changed)(void), PrefsExtPlayFn on_ext_play);
void prefs_win_close(void);
bool prefs_win_is_open(void);
bool prefs_win_handle_event(EventRecord *ev);

int prefs_ext_count(void);
void prefs_ext_get(int idx, char *ep, size_t ep_cap, char *title, size_t title_cap, char *artist, size_t artist_cap,
                   char *vid, size_t vid_cap);

#endif
