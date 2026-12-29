/* Recordilla native Mac OS 9 A/V player engine (Zero QuickTime 6, Zero Loopback).
 *
 * Drives StreamBuf -> Mp4Demux -> AudDec/AudMac (master clock) + VidDec/VidBlit
 * directly to a native QuickDraw GWorld with full-length instant seeking and
 * interactive Platinum transport/scrub controls. */
#ifndef RECORDILLA_PLAYER_H
#define RECORDILLA_PLAYER_H

#include <Multiverse.h>

#include "net/net.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct RecPlayer RecPlayer;

typedef struct RecStreamSpec {
    const char *primary_url; /* Muxed MP4, video stream, or audio stream */
    const char *audio_url;   /* Optional secondary audio URL (for 2-track DASH) */
    const char *user_agent;  /* Optional HTTP User-Agent */
    const char *title;       /* Optional display title */
    uint64_t primary_len;    /* Optional expected byte length (0 if unknown) */
    uint64_t audio_len;      /* Optional expected audio byte length */
    bool want_video;         /* true = video+audio, false = audio-only */
    bool fullscreen;         /* true = open directly in fullscreen */
    uint32_t initial_seek_ms;/* optional initial seek timestamp (for seamless 403 recovery) */
} RecStreamSpec;

void rec_player_global_init(void);
RecPlayer *rec_player_new(WindowPtr win, AuNet *net);
void rec_player_free(RecPlayer *p);

/* Starts playback of any HTTP/HTTPS stream (progressive MP4, DASH 1- or 2-track, M4A). */
bool rec_player_play_stream(RecPlayer *p, const RecStreamSpec *spec, const Rect *player_rect);

/* Starts playback of a local Mac OS 9 .mp4/.m4a/.mov file. */
bool rec_player_play_file(RecPlayer *p, const FSSpec *spec, bool fullscreen, const Rect *player_rect);

void rec_player_stop(RecPlayer *p);
void rec_player_toggle_pause(RecPlayer *p);
void rec_player_seek_ms(RecPlayer *p, uint32_t target_ms);
void rec_player_set_volume(RecPlayer *p, uint16_t vol_0_256);
uint16_t rec_player_volume(const RecPlayer *p);

void rec_player_set_fullscreen(RecPlayer *p, bool on);
bool rec_player_is_fullscreen(const RecPlayer *p);
void rec_player_set_vsync(RecPlayer *p, bool on);
bool rec_player_get_vsync(const RecPlayer *p);
void rec_player_set_rect(RecPlayer *p, const Rect *player_rect);

void rec_player_idle(RecPlayer *p);
void rec_player_draw(RecPlayer *p);
bool rec_player_event(RecPlayer *p, const EventRecord *ev);

bool rec_player_is_busy(const RecPlayer *p);
bool rec_player_is_playing(const RecPlayer *p);
bool rec_player_is_video_active(const RecPlayer *p);
bool rec_player_needs_net(const RecPlayer *p);
bool rec_player_consume_finished(RecPlayer *p);
bool rec_player_consume_403(RecPlayer *p, uint32_t *out_resume_ms);
void rec_player_apply_refresh(RecPlayer *p, const char *primary_url, const char *audio_url, const char *user_agent);
void rec_player_fail_refresh(RecPlayer *p, const char *msg);
void rec_player_note_net_us(RecPlayer *p, uint32_t us);
void rec_player_dump_debug(RecPlayer *p);
typedef struct RecCodecInfo {
    bool active;
    bool has_video;
    bool has_audio;
    bool two_track;
    bool is_opus;
    int width;
    int height;
    uint32_t audio_rate;
    uint16_t audio_channels;
    uint64_t primary_bytes;
    uint64_t audio_bytes;
    uint32_t duration_ms;
    uint32_t position_ms;
    char video_decoder[32];
    char audio_decoder[32];
} RecCodecInfo;

const char *rec_player_status(const RecPlayer *p);
uint32_t rec_player_position_ms(RecPlayer *p);
uint32_t rec_player_duration_ms(const RecPlayer *p);
void rec_player_get_codec_info(RecPlayer *p, RecCodecInfo *out);

#endif
