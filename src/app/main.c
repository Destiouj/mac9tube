/* Mac9Tube: Standalone YouTube M4A & MP4 Streamer for PowerPC Mac OS 9.
 *
 * Uses Aura's native Open Transport + mbedTLS TLS 1.3 stack with embedded
 * Mozilla root certificates, YouTube Innertube Search/Player APIs, and
 * QuickTime 6 DASH-to-.mov playback (no external proxy or server needed). */
#include <Multiverse.h>

#include "core/core.h"
#include "media/vid_dec.h"
#include "net/net.h"
#include "net/roots.h"
#include "platform/macos9/appearance.h"
#include "platform/macos9/clock_mac.h"
#include "platform/macos9/entropy.h"
#include "platform/macos9/net_ot.h"

#include "debug_http.h"
#include "debug_log.h"
#include "local_proxy.h"
#include "prefs.h"
#include "qt_stream.h"
#include "rec_ipc.h"
#include "rec_player.h"
#include "thumb_cache.h"
#include "updater.h"
#include "version.h"
#include "yt_innertube.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char kEmbeddedRoots[] = {
#embed "../../assets/aura-roots.bin"
};

enum {
    kWinW = 640,
    kWinH = 540,
    kRowH = 20,
    kVisibleRows = 12,
    kGridCols = 3,
    kGridVisibleRows = 2,
    kGridPadX = 6,
    kGridPadY = 4,
    kGridGapX = 6,
    kGridGapY = 4,
    kGridCellW = 190,
    kGridCellH = 114,

    kMenuApple = 128,
    kMenuFile = 129,
    kMenuEdit = 130,
    kMenuOptions = 132,
    kMenuDebug = 133,

    kFileFocus = 1,
    kFileSave = 2,
    kFileStop = 4,
    kFilePrev = 5,
    kFileNext = 6,
    kFileFullscreen = 7,
    kFileInfo = 8,
    kFilePrefs = 10,
    kFileUpdate = 11,
    kFileInstallRec = 12,
    kFileQuit = 14,

    kEditCut = 1,
    kEditCopy = 2,
    kEditPaste = 3,
    kEditClear = 4,
    kEditSelectAll = 6,

    kOptAudio = 1,
    kOptVideo = 2,
    kOpt144 = 4,
    kOpt240 = 5,
    kOpt360 = 6,
    kOpt480 = 7,
    kOpt720 = 8,
    kOptFullscreen = 10,
    kOptAutoNext = 11,
    kOptRamFull = 12,
    kOptRecordilla = 13,
    kOptLowBwAudio = 14,
    kOptGridView = 16,
    kOptVSync = 17,

    kDbgShowLog = 1,
    kDbgVerbose = 2,
    kDbgHttpServer = 3,
    kDbgNetMem = 5,
    kDbgStreamState = 6,
    kDbgTraceHdrs = 7,
    kDbgNoAltiVec = 8,
    kDbgClientAuto = 10,
    kDbgClientProd = 11,
    kDbgClientIosOpus = 12,
    kDbgClientAndroid = 13,
    kDbgRetryProd = 15,
    kDbgCloseIdle = 16,
    kDbgClearDns = 17,
    kDbgClearThumbs = 18,
    kDbgCopyReport = 20,
    kDbgSaveLog = 21,
    kDbgClearLog = 22
};

typedef struct NowStreamMeta {
    bool valid;
    bool used_recordilla;
    bool want_video;
    bool is_muxed;
    bool is_opus;
    int vid_itag;
    int aud_itag;
    int vid_w;
    int vid_h;
    uint64_t vid_bytes;
    uint64_t aud_bytes;
    uint32_t length_sec;
    char vid_label[24];
    char aud_label[24];
    char client_used[24];
} NowStreamMeta;

typedef struct App {
    bool running;
    bool active;

    /* Network */
    AuMacEntropy *entropy;
    AuOtNet *ot;
    AuNet *net;
    AuRootStore *roots;
    LocalProxy *proxy;
    DebugHttp *dbg_http;
    YtClient *yt;
    ThumbCache *thumbs;

    /* Window & Controls */
    WindowPtr win;
    ControlHandle root_ctl;
    ControlHandle ctl_edit;
    ControlHandle ctl_go;
    ControlHandle ctl_scroll;

    /* Preferences */
    Mac9Prefs prefs;

    /* Layout rects (window-local) */
    Rect list_rect;
    Rect list_body_rect;
    Rect player_rect;

    /* Search & playback state */
    bool want_video;
    bool last_can_save;
    bool last_busy;
    bool menus_synced;
    YtSearchResult results;
    int selected_idx;
    int playing_idx;
    int scroll_top;
    unsigned long last_click_tick;
    int last_click_idx;
    char pending_play_vid[16];
    bool browse_playlist;

    char now_title[128];
    char now_author[64];
    char now_vid[16];
    bool now_403_fallback;
    uint32_t pending_seek_ms;
    char banner_msg[160];
    NowStreamMeta now_meta;

    WindowPtr info_win;
    ControlHandle info_root;
    ControlHandle info_ok;
    unsigned long last_info_tick;

    QtStream *qt;
    RecPlayer *rec;
} App;

static App g_app;

static void to_pstr(const char *s, Str255 out)
{
    if (!s) {
        out[0] = 0;
        return;
    }
    size_t n = strlen(s);
    if (n > 255)
        n = 255;
    out[0] = (unsigned char)n;
    if (n > 0)
        memcpy(out + 1, s, n);
}

static void on_oom(size_t bytes)
{
    char buf[32];
    Str255 p;
    snprintf(buf, sizeof buf, "%lu", (unsigned long)bytes);
    to_pstr(buf, p);
    ParamText(p, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(130, NULL);
    ExitToShell();
}

static void inval_window_rect(const Rect *r)
{
    if (!g_app.win || !r)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.win);
    InvalRect(r);
    SetPort(saved);
}

static void set_banner(const char *msg)
{
    snprintf(g_app.banner_msg, sizeof g_app.banner_msg, "%s", msg ? msg : "");
    Rect r = {290, 12, 310, kWinW - 12};
    inval_window_rect(&r);
}

static void sync_menus(void)
{
    if (!g_app.win)
        return;
    bool can_save = qt_stream_can_save(g_app.qt);
    bool busy = yt_client_busy(g_app.yt) || qt_stream_is_busy(g_app.qt) || rec_player_is_busy(g_app.rec);
    bool has_prev = (g_app.playing_idx > 0 && g_app.playing_idx < g_app.results.count);
    bool has_next = (g_app.playing_idx >= 0 && g_app.playing_idx + 1 < g_app.results.count);

    g_app.menus_synced = true;
    g_app.last_can_save = can_save;
    g_app.last_busy = busy;

    MenuHandle fm = GetMenuHandle(kMenuFile);
    if (fm) {
        if (can_save)
            EnableItem(fm, kFileSave);
        else
            DisableItem(fm, kFileSave);
        if (busy)
            EnableItem(fm, kFileStop);
        else
            DisableItem(fm, kFileStop);
        if (has_prev)
            EnableItem(fm, kFilePrev);
        else
            DisableItem(fm, kFilePrev);
        if (has_next)
            EnableItem(fm, kFileNext);
        else
            DisableItem(fm, kFileNext);
        if ((qt_stream_is_playing(g_app.qt) || rec_player_is_playing(g_app.rec)) && g_app.want_video)
            EnableItem(fm, kFileFullscreen);
        else
            DisableItem(fm, kFileFullscreen);
        if (rec_ipc_available())
            DisableItem(fm, kFileInstallRec);
        else
            EnableItem(fm, kFileInstallRec);
    }

    MenuHandle om = GetMenuHandle(kMenuOptions);
    if (om) {
        CheckItem(om, kOptAudio, !g_app.want_video);
        CheckItem(om, kOptVideo, g_app.want_video);
        CheckItem(om, kOpt144, g_app.prefs.video_res == 144);
        CheckItem(om, kOpt240, g_app.prefs.video_res == 240);
        CheckItem(om, kOpt360, g_app.prefs.video_res == 360);
        CheckItem(om, kOpt480, g_app.prefs.video_res == 480);
        CheckItem(om, kOpt720, g_app.prefs.video_res == 720);
        CheckItem(om, kOptFullscreen, g_app.prefs.play_fullscreen);
        CheckItem(om, kOptAutoNext, g_app.prefs.auto_next);
        CheckItem(om, kOptRamFull, g_app.prefs.buffer_full_ram);
        CheckItem(om, kOptRecordilla, g_app.prefs.use_recordilla);
        CheckItem(om, kOptLowBwAudio, g_app.prefs.low_bw_audio);
        CheckItem(om, kOptGridView, g_app.prefs.grid_view);
        CheckItem(om, kOptVSync, g_app.prefs.vsync);
    }

    MenuHandle dm = GetMenuHandle(kMenuDebug);
    if (dm) {
        CheckItem(dm, kDbgShowLog, dbg_win_is_open());
        CheckItem(dm, kDbgVerbose, dbg_verbose());
        CheckItem(dm, kDbgHttpServer, debug_http_is_running(g_app.dbg_http));
        CheckItem(dm, kDbgTraceHdrs, g_app.net && au_net_trace_headers(g_app.net));
        CheckItem(dm, kDbgNoAltiVec, vid_dec_get_force_scalar());
        YtForceClient fc = yt_client_get_force(g_app.yt);
        CheckItem(dm, kDbgClientAuto, fc == YT_CLIENT_AUTO);
        CheckItem(dm, kDbgClientProd, fc == YT_CLIENT_IOS_PRODUCER);
        CheckItem(dm, kDbgClientIosOpus, fc == YT_CLIENT_IOS_OPUS);
        CheckItem(dm, kDbgClientAndroid, fc == YT_CLIENT_ANDROID);
        if (g_app.now_vid[0] && g_app.yt)
            EnableItem(dm, kDbgRetryProd);
        else
            DisableItem(dm, kDbgRetryProd);
    }
}

static void on_thumb_ready(void)
{
    if (g_app.prefs.grid_view)
        inval_window_rect(&g_app.list_body_rect);
}

static void ensure_index_visible(int idx)
{
    if (idx < 0 || idx >= g_app.results.count)
        return;
    if (g_app.prefs.grid_view) {
        int r = idx / kGridCols;
        if (r < g_app.scroll_top)
            g_app.scroll_top = r;
        else if (r >= g_app.scroll_top + kGridVisibleRows)
            g_app.scroll_top = r - kGridVisibleRows + 1;
    } else {
        if (idx < g_app.scroll_top)
            g_app.scroll_top = idx;
        else if (idx >= g_app.scroll_top + kVisibleRows)
            g_app.scroll_top = idx - kVisibleRows + 1;
    }
}

static void update_scrollbar(void)
{
    if (!g_app.ctl_scroll)
        return;
    int max_top;
    if (g_app.prefs.grid_view) {
        int total_rows = (g_app.results.count + kGridCols - 1) / kGridCols;
        max_top = total_rows - kGridVisibleRows;
    } else {
        max_top = g_app.results.count - kVisibleRows;
    }
    if (max_top < 0)
        max_top = 0;
    if (g_app.scroll_top > max_top)
        g_app.scroll_top = max_top;
    if (g_app.scroll_top < 0)
        g_app.scroll_top = 0;
    SetControlMaximum(g_app.ctl_scroll, (short)max_top);
    SetControlValue(g_app.ctl_scroll, (short)g_app.scroll_top);
}

/* ---- YouTube callbacks ---- */

static void start_resolve_video(const char *vid, const char *hint_title, int idx);
static void on_search_done(void *ctx, const YtSearchResult *res);

static void play_track_at(int idx)
{
    if (idx < 0 || idx >= g_app.results.count)
        return;
    g_app.selected_idx = idx;
    ensure_index_visible(idx);
    update_scrollbar();
    inval_window_rect(&g_app.list_body_rect);
    const YtSearchItem *it = &g_app.results.items[idx];
    if (it->is_playlist && it->playlist_id[0]) {
        if (!g_app.yt) {
            set_banner("Network unavailable.");
            return;
        }
        g_app.pending_play_vid[0] = 0;
        g_app.browse_playlist = true;
        char msg[160];
        snprintf(msg, sizeof msg, "Opening playlist \"%s\"...", it->title);
        set_banner(msg);
        if (!yt_client_playlist(g_app.yt, it->playlist_id, on_search_done, NULL)) {
            g_app.browse_playlist = false;
            set_banner("Could not open playlist.");
        }
        sync_menus();
        return;
    }
    start_resolve_video(it->video_id, it->title, idx);
}

static void on_player_resolved(void *ctx, YtMediaInfo *info)
{
    (void)ctx;
    if (!info->ok) {
        set_banner(info->error[0] ? info->error : "Could not load video.");
        yt_media_info_free(info);
        sync_menus();
        return;
    }

    snprintf(g_app.now_title, sizeof g_app.now_title, "%s", info->title);
    snprintf(g_app.now_author, sizeof g_app.now_author, "%s", info->author);

    const YtVideoFmt *vf = g_app.want_video ? yt_media_pick_video(info, g_app.prefs.video_res) : NULL;
    bool use_opus = g_app.prefs.low_bw_audio && g_app.prefs.use_recordilla && info->opus_url && info->opus_url[0];
    /* During video playback, avoid HE-AAC SBR (itag 139: 22-34% G3 CPU!) when falling back
     * from Opus to AAC; AAC-LC (itag 140) is ~3x lighter on G3 (~8% CPU) and keeps 24fps smooth. */
    bool use_low_aac = !use_opus && g_app.prefs.low_bw_audio && !g_app.want_video && info->low_audio_url &&
                       info->low_audio_url[0];
    const char *aud_url = use_opus ? info->opus_url : (use_low_aac ? info->low_audio_url : info->audio_url);
    uint64_t aud_len = use_opus ? info->opus_len : (use_low_aac ? info->low_audio_len : info->audio_len);
    int aud_itag = use_opus ? info->opus_itag : (use_low_aac ? info->low_audio_itag : info->audio_itag);

    memset(&g_app.now_meta, 0, sizeof g_app.now_meta);
    g_app.now_meta.valid = true;
    g_app.now_meta.used_recordilla = (g_app.prefs.use_recordilla && g_app.rec != NULL);
    g_app.now_meta.want_video = g_app.want_video && (vf || info->video_url);
    g_app.now_meta.is_muxed = g_app.now_meta.want_video ? (vf ? vf->is_muxed : info->video_is_muxed) : false;
    g_app.now_meta.is_opus = use_opus;
    g_app.now_meta.vid_itag = g_app.now_meta.want_video ? (vf ? vf->itag : info->video_itag) : 0;
    g_app.now_meta.aud_itag = g_app.now_meta.is_muxed ? g_app.now_meta.vid_itag : aud_itag;
    g_app.now_meta.vid_w = vf ? vf->width : 0;
    g_app.now_meta.vid_h = vf ? vf->height : 0;
    g_app.now_meta.vid_bytes = g_app.now_meta.want_video ? (vf ? vf->len : info->video_len) : 0;
    g_app.now_meta.aud_bytes = g_app.now_meta.is_muxed ? 0 : aud_len;
    g_app.now_meta.length_sec = info->length_sec;
    snprintf(g_app.now_meta.vid_label, sizeof g_app.now_meta.vid_label, "%s",
             (vf && vf->label[0]) ? vf->label : (info->video_label[0] ? info->video_label : "MP4"));
    snprintf(g_app.now_meta.aud_label, sizeof g_app.now_meta.aud_label, "%s",
             use_opus ? "Opus" : (use_low_aac ? "HE-AAC 48k" : "AAC-LC 128k"));
    snprintf(g_app.now_meta.client_used, sizeof g_app.now_meta.client_used, "%s",
             info->client_used[0] ? info->client_used : "Unknown");
    dbg_log("PLAY", "Resolved [%s] vid=%d (%dx%d) aud=%d (%s) mux=%d", g_app.now_meta.client_used,
            g_app.now_meta.vid_itag, g_app.now_meta.vid_w, g_app.now_meta.vid_h, g_app.now_meta.aud_itag,
            g_app.now_meta.aud_label, g_app.now_meta.is_muxed ? 1 : 0);
    char msg[160];
    if (g_app.prefs.use_recordilla && g_app.rec) {
        RecStreamSpec spec;
        memset(&spec, 0, sizeof spec);
        if (g_app.want_video && (vf || info->video_url)) {
            const char *lbl = (vf && vf->label[0]) ? vf->label : (info->video_label[0] ? info->video_label : "MP4");
            bool muxed = vf ? vf->is_muxed : info->video_is_muxed;
            spec.primary_url = vf ? vf->url : info->video_url;
            spec.primary_len = vf ? vf->len : info->video_len;
            spec.audio_url = (!muxed && aud_url) ? aud_url : NULL;
            spec.audio_len = spec.audio_url ? aud_len : 0;
            spec.want_video = true;
            snprintf(msg, sizeof msg, "Playing %s - %s", lbl, info->title);
        } else {
            spec.primary_url = aud_url;
            spec.primary_len = aud_len;
            spec.want_video = false;
            snprintf(msg, sizeof msg, "Playing %s - %s", use_opus ? "Opus" : (use_low_aac ? "48k M4A" : "M4A"),
                     info->title);
        }
        spec.user_agent = info->stream_ua;
        spec.title = info->title;
        spec.fullscreen = g_app.prefs.play_fullscreen;
        spec.initial_seek_ms = g_app.pending_seek_ms;
        g_app.pending_seek_ms = 0;
        set_banner(msg);
        rec_player_play_stream(g_app.rec, &spec, &g_app.player_rect);
        yt_media_info_free(info);
        sync_menus();
        return;
    }
    g_app.pending_seek_ms = 0;

    if (g_app.want_video && (vf || info->video_url)) {
        const char *lbl = (vf && vf->label[0]) ? vf->label : (info->video_label[0] ? info->video_label : "MP4");
        snprintf(msg, sizeof msg, "Playing %s - %s", lbl, info->title);
    } else {
        snprintf(msg, sizeof msg, "Playing M4A - %s", info->title);
    }
    set_banner(msg);

    qt_stream_play(g_app.qt, info, g_app.want_video, g_app.prefs.video_res, g_app.prefs.play_fullscreen,
                   g_app.prefs.buffer_full_ram, &g_app.player_rect);
    yt_media_info_free(info);
    sync_menus();
}

static void on_search_done(void *ctx, const YtSearchResult *res)
{
    (void)ctx;
    thumb_cache_cancel_pending(g_app.thumbs);
    if (!res->ok) {
        g_app.results.count = 0;
        g_app.selected_idx = -1;
        g_app.playing_idx = -1;
        g_app.scroll_top = 0;
        g_app.pending_play_vid[0] = 0;
        update_scrollbar();
        inval_window_rect(&g_app.list_rect);
        set_banner(res->error[0] ? res->error : "Search failed.");
        sync_menus();
        return;
    }

    g_app.results = *res;
    g_app.selected_idx = res->count > 0 ? 0 : -1;
    g_app.playing_idx = -1;
    g_app.scroll_top = 0;
    update_scrollbar();
    inval_window_rect(&g_app.list_rect);

    if (res->is_playlist && res->count > 0) {
        if (g_app.browse_playlist) {
            g_app.browse_playlist = false;
            g_app.pending_play_vid[0] = 0;
            char pmsg[128];
            snprintf(pmsg, sizeof pmsg, "Playlist: %d videos. Double-click a track to play.", res->count);
            set_banner(pmsg);
            sync_menus();
            return;
        }
        int start_idx = 0;
        if (g_app.pending_play_vid[0]) {
            for (int i = 0; i < res->count; i++) {
                if (strcmp(res->items[i].video_id, g_app.pending_play_vid) == 0) {
                    start_idx = i;
                    break;
                }
            }
        }
        g_app.pending_play_vid[0] = 0;
        play_track_at(start_idx);
        return;
    }
    g_app.browse_playlist = false;
    g_app.pending_play_vid[0] = 0;

    char msg[128];
    snprintf(msg, sizeof msg, "%d results.", res->count);
    set_banner(msg);
    sync_menus();
}

static void start_resolve_video(const char *vid, const char *hint_title, int idx)
{
    if (!g_app.yt) {
        set_banner("Network unavailable.");
        return;
    }
    qt_stream_stop(g_app.qt);
    rec_player_stop(g_app.rec);
    g_app.playing_idx = idx;
    snprintf(g_app.now_vid, sizeof g_app.now_vid, "%s", vid ? vid : "");
    g_app.now_403_fallback = false;
    g_app.pending_seek_ms = 0;
    inval_window_rect(&g_app.list_body_rect);
    if (hint_title && hint_title[0])
        snprintf(g_app.now_title, sizeof g_app.now_title, "%s", hint_title);
    else
        snprintf(g_app.now_title, sizeof g_app.now_title, "%s", vid);
    g_app.now_author[0] = 0;

    char msg[128];
    snprintf(msg, sizeof msg, "Loading %s...", g_app.now_title);
    set_banner(msg);

    bool prefer_opus = g_app.prefs.low_bw_audio && g_app.prefs.use_recordilla;
    bool prefer_muxed_360 = !prefer_opus && g_app.want_video && g_app.prefs.video_res == 360;
    if (!yt_client_resolve(g_app.yt, vid, prefer_muxed_360, prefer_opus, on_player_resolved, NULL))
        set_banner("Could not start request.");
    sync_menus();
}

static void get_edit_text(char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (!g_app.ctl_edit)
        return;
    Size actual = 0;
    if (GetControlData(g_app.ctl_edit, kAuControlEditTextPart, kAuControlEditTextTextTag, (Size)(cap - 1), out,
                       &actual) == noErr) {
        if (actual < 0)
            actual = 0;
        if ((size_t)actual >= cap)
            actual = (Size)(cap - 1);
        out[actual] = 0;
    }
}

static void trigger_go(void)
{
    char input[512];
    get_edit_text(input, sizeof input);
    const char *p = input;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (!p[0]) {
        set_banner("Enter a search, video URL, or playlist URL.");
        return;
    }
    if (!g_app.yt) {
        set_banner("Network unavailable.");
        return;
    }

    g_app.browse_playlist = false;
    char list_id[64];
    if (yt_extract_playlist_id(p, list_id)) {
        g_app.pending_play_vid[0] = 0;
        yt_extract_video_id(p, g_app.pending_play_vid);
        set_banner("Loading playlist...");
        if (!yt_client_playlist(g_app.yt, list_id, on_search_done, NULL))
            set_banner("Could not load playlist.");
        sync_menus();
        return;
    }

    char vid[16];
    if (yt_extract_video_id(p, vid)) {
        start_resolve_video(vid, NULL, -1);
        return;
    }

    char msg[128];
    snprintf(msg, sizeof msg, "Searching \"%s\"...", p);
    set_banner(msg);
    if (!yt_client_search(g_app.yt, p, on_search_done, NULL))
        set_banner("Could not start search.");
    sync_menus();
}

static void info_win_invalidate(void)
{
    if (!g_app.info_win)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.info_win);
    Rect r;
    GetWindowPortBounds(g_app.info_win, &r);
    InvalRect(&r);
    SetPort(saved);
}

static void do_stop(void)
{
    yt_client_cancel(g_app.yt);
    qt_stream_stop(g_app.qt);
    rec_player_stop(g_app.rec);
    memset(&g_app.now_meta, 0, sizeof g_app.now_meta);
    g_app.playing_idx = -1;
    inval_window_rect(&g_app.list_body_rect);
    set_banner("Stopped.");
    rec_ipc_stop();
    info_win_invalidate();
    sync_menus();
}

/* ---- EditText Clipboard helpers ---- */

static TEHandle get_edit_te(void)
{
    TEHandle te = NULL;
    Size actual = 0;
    if (g_app.ctl_edit &&
        GetControlData(g_app.ctl_edit, kAuControlEditTextPart, kAuControlEditTextTEHandleTag, sizeof te, (Ptr)&te,
                       &actual) == noErr)
        return te;
    return NULL;
}

static void edit_cmd(short item)
{
    TEHandle te = get_edit_te();
    if (!te)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.win);
    switch (item) {
    case kEditCut:
        TECut(te);
        ZeroScrap();
        TEToScrap();
        break;
    case kEditCopy:
        TECopy(te);
        ZeroScrap();
        TEToScrap();
        break;
    case kEditPaste:
        TEFromScrap();
        TEPaste(te);
        break;
    case kEditClear:
        TEDelete(te);
        break;
    case kEditSelectAll:
        TESetSelect(0, 32767, te);
        break;
    default:
        break;
    }
    SetPort(saved);
}

/* ---- Drawing ---- */

static void draw_truncated(const char *s, short x, short y, short max_w)
{
    if (!s || !s[0] || max_w <= 8)
        return;
    char tmp[128];
    size_t n = strlen(s);
    if (n >= sizeof tmp)
        n = sizeof(tmp) - 1;
    memcpy(tmp, s, n);
    tmp[n] = 0;
    Str255 ps;
    to_pstr(tmp, ps);
    while (n > 1 && StringWidth(ps) > max_w) {
        n--;
        tmp[n] = 0;
        if (n >= 3) {
            tmp[n - 1] = '.';
            tmp[n - 2] = '.';
            tmp[n - 3] = '.';
        }
        to_pstr(tmp, ps);
    }
    MoveTo(x, y);
    DrawString(ps);
}

static void draw_results_grid(void)
{
    RGBColor page_bg = {0xF4F4, 0xF5F5, 0xF8F8};
    RGBColor card_bg = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor card_sel_bg = {0xE3E3, 0xEFEF, 0xFFFF};
    RGBColor card_border = {0xD2D2, 0xD6D6, 0xDEDE};
    RGBColor sel_border = {0x2828, 0x6464, 0xC8C8};
    RGBColor border = {0x8888, 0x8888, 0x8888};
    RGBColor thumb_ph = {0x2222, 0x2525, 0x2A2A};
    RGBColor thumb_frame = {0x4444, 0x4848, 0x5050};
    RGBColor badge_bg = {0x1414, 0x1414, 0x1414};
    RGBColor pl_bg = {0x1C1C, 0x3535, 0x6464};
    RGBColor play_bg = {0xCCCC, 0x1818, 0x1E1E};
    RGBColor gray = {0x5A5A, 0x5E5E, 0x6666};
    RGBColor dim_ph = {0x9999, 0xA0A0, 0xAAAA};
    RGBColor white = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor black = {0, 0, 0};

    RGBBackColor(&page_bg);
    EraseRect(&g_app.list_body_rect);

    if (g_app.results.count == 0) {
        TextFont(3);
        TextSize(10);
        TextFace(0);
        RGBForeColor(&gray);
        draw_truncated("Search, paste a video URL, or paste a playlist URL above.",
                       (short)(g_app.list_body_rect.left + 12), (short)(g_app.list_body_rect.top + 24),
                       (short)(g_app.list_body_rect.right - g_app.list_body_rect.left - 24));
    } else {
        short origin_x = (short)(g_app.list_body_rect.left + 1 + kGridPadX);
        short origin_y = (short)(g_app.list_body_rect.top + 1 + kGridPadY);

        for (int row = 0; row < kGridVisibleRows; row++) {
            for (int col = 0; col < kGridCols; col++) {
                int idx = (g_app.scroll_top + row) * kGridCols + col;
                if (idx >= g_app.results.count)
                    break;

                const YtSearchItem *it = &g_app.results.items[idx];
                bool sel = (idx == g_app.selected_idx);
                bool playing = (idx == g_app.playing_idx);

                Rect card;
                card.left = (short)(origin_x + col * (kGridCellW + kGridGapX));
                card.top = (short)(origin_y + row * (kGridCellH + kGridGapY));
                card.right = (short)(card.left + kGridCellW);
                card.bottom = (short)(card.top + kGridCellH);

                RGBBackColor(sel ? &card_sel_bg : &card_bg);
                EraseRect(&card);

                /* 16:9 thumbnail box (148 x 83) centered at top of card */
                Rect tr;
                tr.left = (short)(card.left + (kGridCellW - THUMB_W) / 2);
                tr.top = (short)(card.top + 3);
                tr.right = (short)(tr.left + THUMB_W);
                tr.bottom = (short)(tr.top + THUMB_H);

                bool drew_thumb = false;
                if (it->video_id[0]) {
                    drew_thumb = thumb_cache_draw(g_app.thumbs, it->video_id, &tr);
                    if (!drew_thumb)
                        thumb_cache_request(g_app.thumbs, it->video_id);
                }
                if (!drew_thumb) {
                    RGBBackColor(&thumb_ph);
                    EraseRect(&tr);
                    TextFont(3);
                    TextSize(9);
                    TextFace(0);
                    RGBForeColor(&dim_ph);
                    const char *ph_lbl = it->is_playlist ? "PLAYLIST" : "...";
                    Str255 pph;
                    to_pstr(ph_lbl, pph);
                    short pw = StringWidth(pph);
                    MoveTo((short)((tr.left + tr.right - pw) / 2), (short)((tr.top + tr.bottom) / 2 + 3));
                    DrawString(pph);
                }

                RGBForeColor(&thumb_frame);
                FrameRect(&tr);

                /* Bottom-right duration / playlist badge */
                char badge[24] = {0};
                if (it->is_playlist) {
                    if (it->duration[0] && strcmp(it->duration, "LIST") != 0)
                        snprintf(badge, sizeof badge, "PL %s", it->duration);
                    else
                        snprintf(badge, sizeof badge, "PLAYLIST");
                } else if (it->duration[0]) {
                    snprintf(badge, sizeof badge, "%s", it->duration);
                }
                if (badge[0]) {
                    TextFont(3);
                    TextSize(9);
                    TextFace(bold);
                    Str255 bp;
                    to_pstr(badge, bp);
                    short bw = StringWidth(bp);
                    Rect br;
                    br.right = (short)(tr.right - 3);
                    br.left = (short)(br.right - bw - 6);
                    br.bottom = (short)(tr.bottom - 3);
                    br.top = (short)(br.bottom - 12);
                    if (br.left < tr.left + 2)
                        br.left = (short)(tr.left + 2);
                    RGBBackColor(it->is_playlist ? &pl_bg : &badge_bg);
                    EraseRect(&br);
                    RGBForeColor(&white);
                    MoveTo((short)(br.left + 3), (short)(br.bottom - 2));
                    DrawString(bp);
                }

                /* Top-left PLAYING pill on active track */
                if (playing) {
                    TextFont(3);
                    TextSize(9);
                    TextFace(bold);
                    Str255 pp;
                    to_pstr("PLAYING", pp);
                    short pw = StringWidth(pp);
                    Rect pr;
                    pr.left = (short)(tr.left + 3);
                    pr.top = (short)(tr.top + 3);
                    pr.right = (short)(pr.left + pw + 6);
                    pr.bottom = (short)(pr.top + 12);
                    RGBBackColor(&play_bg);
                    EraseRect(&pr);
                    RGBForeColor(&white);
                    MoveTo((short)(pr.left + 3), (short)(pr.bottom - 2));
                    DrawString(pp);
                }

                /* Title + Channel below thumbnail */
                RGBBackColor(sel ? &card_sel_bg : &card_bg);
                TextFont(3);
                TextSize(9);
                TextFace(bold);
                RGBForeColor(&black);
                draw_truncated(it->title, (short)(card.left + 5), (short)(tr.bottom + 11), (short)(kGridCellW - 10));

                TextFace(0);
                RGBForeColor(&gray);
                draw_truncated(it->author, (short)(card.left + 5), (short)(tr.bottom + 22), (short)(kGridCellW - 10));

                /* Card border (2px blue highlight when selected) */
                if (sel) {
                    RGBForeColor(&sel_border);
                    FrameRect(&card);
                    InsetRect(&card, 1, 1);
                    FrameRect(&card);
                } else {
                    RGBForeColor(&card_border);
                    FrameRect(&card);
                }
            }
        }

        /* Pre-fetch the next row immediately below the visible viewport for snappy scrolling */
        int next_start = (g_app.scroll_top + kGridVisibleRows) * kGridCols;
        for (int i = next_start; i < next_start + kGridCols && i < g_app.results.count; i++) {
            if (g_app.results.items[i].video_id[0])
                thumb_cache_request(g_app.thumbs, g_app.results.items[i].video_id);
        }
    }

    RGBForeColor(&border);
    FrameRect(&g_app.list_rect);
    ForeColor(blackColor);
    BackColor(whiteColor);
}

static void draw_results_list(void)
{
    if (g_app.prefs.grid_view) {
        draw_results_grid();
        return;
    }
    RGBColor white = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor alt = {0xF3F3, 0xF5F5, 0xFAFA};
    RGBColor border = {0x8888, 0x8888, 0x8888};
    RGBColor sel_bg = {0x3333, 0x6666, 0xBBBB};
    RGBColor gray = {0x6060, 0x6060, 0x6060};
    RGBColor black = {0, 0, 0};

    RGBBackColor(&white);
    EraseRect(&g_app.list_body_rect);

    TextFont(3); /* Geneva */
    TextSize(10);
    TextFace(0);

    if (g_app.results.count == 0) {
        RGBForeColor(&gray);
        draw_truncated("Search, paste a video URL, or paste a playlist URL above.",
                       (short)(g_app.list_body_rect.left + 12), (short)(g_app.list_body_rect.top + 24),
                       (short)(g_app.list_body_rect.right - g_app.list_body_rect.left - 24));
    } else {
        for (int row = 0; row < kVisibleRows; row++) {
            int idx = g_app.scroll_top + row;
            if (idx >= g_app.results.count)
                break;
            Rect rr;
            rr.left = (short)(g_app.list_body_rect.left + 1);
            rr.right = (short)(g_app.list_body_rect.right - 1);
            rr.top = (short)(g_app.list_body_rect.top + 1 + row * kRowH);
            rr.bottom = (short)(rr.top + kRowH);

            bool sel = (idx == g_app.selected_idx);
            if (sel)
                RGBBackColor(&sel_bg);
            else if (row & 1)
                RGBBackColor(&alt);
            else
                RGBBackColor(&white);
            EraseRect(&rr);

            const YtSearchItem *it = &g_app.results.items[idx];
            short base_y = (short)(rr.top + 14);
            short dur_w = 46;
            short auth_w = 135;
            short title_w = (short)((rr.right - rr.left) - dur_w - auth_w - 22);

            RGBForeColor(sel ? &white : &black);
            TextFace(sel ? bold : 0);
            if (it->is_playlist) {
                char pl_title[144];
                snprintf(pl_title, sizeof pl_title, "[PL] %s", it->title);
                draw_truncated(pl_title, (short)(rr.left + 6), base_y, title_w);
            } else {
                draw_truncated(it->title, (short)(rr.left + 6), base_y, title_w);
            }

            TextFace(0);
            RGBForeColor(sel ? &white : &gray);
            draw_truncated(it->author, (short)(rr.left + 12 + title_w), base_y, auth_w);

            Str255 dp;
            to_pstr(it->duration, dp);
            short dw = StringWidth(dp);
            MoveTo((short)(rr.right - dw - 6), base_y);
            DrawString(dp);
        }
    }

    RGBForeColor(&border);
    FrameRect(&g_app.list_rect);
    ForeColor(blackColor);
    BackColor(whiteColor);
}

static void draw_window(void)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.win);

    Rect all;
    GetWindowPortBounds(g_app.win, &all);
    EraseRect(&all);

    /* Status / Now Playing line */
    TextFont(3);
    TextSize(10);
    TextFace(0);
    ForeColor(blackColor);
    draw_truncated(g_app.banner_msg[0] ? g_app.banner_msg : "Ready.", 14, 304, kWinW - 28);

    UpdateControls(g_app.win, g_app.win->visRgn);
    draw_results_list();
    if (qt_stream_is_busy(g_app.qt))
        qt_stream_draw(g_app.qt);
    else if (g_app.rec && (rec_player_is_busy(g_app.rec) || g_app.prefs.use_recordilla))
        rec_player_draw(g_app.rec);
    else
        qt_stream_draw(g_app.qt);

    SetPort(saved);
}

/* ---- Events ---- */

static void on_prefs_changed(void)
{
    g_app.want_video = g_app.prefs.default_video;
    sync_menus();

    char msg[96];
    snprintf(msg, sizeof msg, "%s %dp%s", g_app.want_video ? "Video" : "Audio", g_app.prefs.video_res,
             g_app.prefs.play_fullscreen ? " (Fullscreen)" : "");
    set_banner(msg);
    if (rec_player_is_playing(g_app.rec) && g_app.want_video)
        rec_player_set_fullscreen(g_app.rec, g_app.prefs.play_fullscreen);
    else if (qt_stream_is_playing(g_app.qt) && g_app.want_video)
        qt_stream_set_fullscreen(g_app.qt, g_app.prefs.play_fullscreen);
}

static void on_ext_play(int item_idx, bool load_all)
{
    int total = prefs_ext_count();
    if (item_idx < 0 || item_idx >= total)
        return;
    if (load_all) {
        memset(&g_app.results, 0, sizeof g_app.results);
        g_app.results.ok = true;
        g_app.results.is_playlist = true;
        int n = total > YT_MAX_RESULTS ? YT_MAX_RESULTS : total;
        for (int i = 0; i < n; i++) {
            char ep[12], title[80], artist[64], vid[16];
            prefs_ext_get(i, ep, sizeof ep, title, sizeof title, artist, sizeof artist, vid, sizeof vid);
            YtSearchItem *it = &g_app.results.items[i];
            snprintf(it->video_id, sizeof it->video_id, "%s", vid);
            snprintf(it->title, sizeof it->title, "%s - %s", ep, title);
            snprintf(it->author, sizeof it->author, "%s", artist);
            snprintf(it->duration, sizeof it->duration, "%s", ep);
        }
        g_app.results.count = n;
        g_app.selected_idx = item_idx;
        g_app.playing_idx = -1;
        g_app.scroll_top = 0;
        thumb_cache_cancel_pending(g_app.thumbs);
        ensure_index_visible(item_idx);
        update_scrollbar();
        inval_window_rect(&g_app.list_rect);
        prefs_win_close();
        if (g_app.win)
            SelectWindow(g_app.win);
        play_track_at(item_idx);
        return;
    }

    char ep[12], title[80], artist[64], vid[16];
    prefs_ext_get(item_idx, ep, sizeof ep, title, sizeof title, artist, sizeof artist, vid, sizeof vid);
    if (!vid[0])
        return;
    char hint[128];
    snprintf(hint, sizeof hint, "%s - %s", ep, title);
    start_resolve_video(vid, hint, -1);
}

/* ---- Stream / Codec Info Window (Cmd+I) ---- */

static void info_win_close(void)
{
    if (!g_app.info_win)
        return;
    WindowPtr w = g_app.info_win;
    g_app.info_win = NULL;
    g_app.info_root = NULL;
    g_app.info_ok = NULL;
    DisposeWindow(w);
}

static void fmt_bytes_short(uint64_t bytes, char *out, size_t cap)
{
    if (bytes >= 1024u * 1024u) {
        unsigned long mb10 = (unsigned long)((bytes * 10u) / (1024u * 1024u));
        snprintf(out, cap, "%lu.%lu MB", mb10 / 10u, mb10 % 10u);
    } else if (bytes > 0) {
        snprintf(out, cap, "%lu KB", (unsigned long)((bytes + 512u) / 1024u));
    } else {
        snprintf(out, cap, "?");
    }
}

static void fmt_mmss(uint32_t sec, char *out, size_t cap)
{
    unsigned long h = (unsigned long)(sec / 3600u);
    unsigned long m = (unsigned long)((sec % 3600u) / 60u);
    unsigned long s = (unsigned long)(sec % 60u);
    if (h > 0)
        snprintf(out, cap, "%lu:%02lu:%02lu", h, m, s);
    else
        snprintf(out, cap, "%02lu:%02lu", m, s);
}

static void draw_info_row(short y, const char *label, const char *val, short max_r)
{
    Str255 pl, pv;
    to_pstr(label, pl);
    to_pstr(val, pv);
    TextFont(3);
    TextSize(10);
    TextFace(bold);
    MoveTo(14, y);
    DrawString(pl);

    TextFace(0);
    short max_w = (short)(max_r - 96);
    while (pv[0] > 3 && StringWidth(pv) > max_w) {
        pv[0]--;
        pv[pv[0]] = '.';
    }
    MoveTo(92, y);
    DrawString(pv);
}

static void draw_info_win(void)
{
    if (!g_app.info_win)
        return;
    Rect bounds;
    GetWindowPortBounds(g_app.info_win, &bounds);
    EraseRect(&bounds);
    ForeColor(blackColor);

    RecCodecInfo rc;
    rec_player_get_codec_info(g_app.rec, &rc);
    const NowStreamMeta *m = &g_app.now_meta;
    bool active = m->valid || rc.active;

    if (!active) {
        TextFont(3);
        TextSize(10);
        TextFace(0);
        MoveTo(18, 56);
        DrawString((ConstStr255Param) "\pNo active stream.");
        MoveTo(18, 76);
        DrawString((ConstStr255Param) "\pStart a track, then press Cmd+I for codec and bitrate info.");
        DrawControls(g_app.info_win);
        return;
    }

    uint32_t dur_sec = (rc.duration_ms >= 1000u) ? (rc.duration_ms / 1000u) : m->length_sec;
    uint32_t pos_sec = rc.position_ms / 1000u;

    bool has_vid = m->want_video || rc.has_video;
    bool muxed = m->is_muxed || (has_vid && !rc.two_track && rc.has_audio && rc.audio_bytes == 0 && m->aud_bytes == 0);
    bool is_opus = rc.active ? rc.is_opus : m->is_opus;

    uint64_t v_bytes = 0, a_bytes = 0;
    if (has_vid) {
        v_bytes = rc.primary_bytes > 0 ? rc.primary_bytes : m->vid_bytes;
        if (!muxed)
            a_bytes = rc.audio_bytes > 0 ? rc.audio_bytes : m->aud_bytes;
    } else {
        a_bytes = rc.primary_bytes > 0 ? rc.primary_bytes : m->aud_bytes;
    }
    uint64_t tot_bytes = v_bytes + a_bytes;

    unsigned long v_kbps = (dur_sec > 0 && v_bytes > 0) ? (unsigned long)((v_bytes * 8ULL) / ((uint64_t)dur_sec * 1000ULL)) : 0;
    unsigned long a_kbps = (dur_sec > 0 && a_bytes > 0) ? (unsigned long)((a_bytes * 8ULL) / ((uint64_t)dur_sec * 1000ULL)) : 0;
    unsigned long tot_kbps = (dur_sec > 0 && tot_bytes > 0) ? (unsigned long)((tot_bytes * 8ULL) / ((uint64_t)dur_sec * 1000ULL)) : 0;

    char line[160], sz1[32], sz2[32], t1[16], t2[16];
    short y = 24;
    short mr = (short)(bounds.right - 14);

    draw_info_row(y, "Title:", g_app.now_title[0] ? g_app.now_title : "-", mr);
    y += 18;
    draw_info_row(y, "Channel:", g_app.now_author[0] ? g_app.now_author : "-", mr);
    y += 18;

    snprintf(line, sizeof line, "%s (%s)%s%s%s",
             m->used_recordilla ? "Recordilla" : "QuickTime 6",
             !has_vid ? "Audio" : (muxed ? "Muxed MP4" : "2-Track DASH"),
             m->client_used[0] ? " [" : "", m->client_used, m->client_used[0] ? "]" : "");
    draw_info_row(y, "Engine:", line, mr);
    y += 22;

    if (has_vid) {
        int vw = rc.width > 0 ? rc.width : m->vid_w;
        int vh = rc.height > 0 ? rc.height : m->vid_h;
        const char *vdec = rc.video_decoder[0] ? rc.video_decoder : "H.264";
        if (m->vid_itag > 0 && vw > 0 && vh > 0)
            snprintf(line, sizeof line, "itag %d - %dx%d %s", m->vid_itag, vw, vh, vdec);
        else if (vw > 0 && vh > 0)
            snprintf(line, sizeof line, "%dx%d %s", vw, vh, vdec);
        else
            snprintf(line, sizeof line, "%s %s", m->vid_label, vdec);
        draw_info_row(y, "Video:", line, mr);
        y += 16;

        fmt_bytes_short(v_bytes, sz1, sizeof sz1);
        if (v_kbps > 0)
            snprintf(line, sizeof line, "~%lu kbps  (%s)%s", v_kbps, sz1, muxed ? " [muxed A+V]" : "");
        else
            snprintf(line, sizeof line, "%s%s", sz1, muxed ? " [muxed A+V]" : "");
        draw_info_row(y, "V. Rate:", line, mr);
        y += 20;
    } else {
        draw_info_row(y, "Video:", "None (Audio Only)", mr);
        y += 20;
    }

    const char *adec = rc.audio_decoder[0] ? rc.audio_decoder : (is_opus ? "Opus (libopus)" : "AAC");
    if (rc.audio_rate > 0 && rc.audio_channels > 0) {
        if (m->aud_itag > 0)
            snprintf(line, sizeof line, "itag %d - %s %lu Hz %uch", m->aud_itag, adec,
                     (unsigned long)rc.audio_rate, (unsigned)rc.audio_channels);
        else
            snprintf(line, sizeof line, "%s %lu Hz %uch", adec,
                     (unsigned long)rc.audio_rate, (unsigned)rc.audio_channels);
    } else if (m->aud_itag > 0) {
        snprintf(line, sizeof line, "itag %d - %s (%s)", m->aud_itag, adec, m->aud_label);
    } else {
        snprintf(line, sizeof line, "%s", adec);
    }
    draw_info_row(y, "Audio:", line, mr);
    y += 16;

    if (!muxed) {
        fmt_bytes_short(a_bytes, sz2, sizeof sz2);
        if (a_kbps > 0)
            snprintf(line, sizeof line, "~%lu kbps  (%s)", a_kbps, sz2);
        else
            snprintf(line, sizeof line, "%s", sz2);
        draw_info_row(y, "A. Rate:", line, mr);
        y += 20;
    } else {
        draw_info_row(y, "A. Rate:", "Included in muxed stream", mr);
        y += 20;
    }

    fmt_bytes_short(tot_bytes, sz1, sizeof sz1);
    if (tot_kbps > 0)
        snprintf(line, sizeof line, "~%lu kbps  (%s total)", tot_kbps, sz1);
    else
        snprintf(line, sizeof line, "%s total", sz1);
    draw_info_row(y, "Total:", line, mr);
    y += 18;

    fmt_mmss(pos_sec, t1, sizeof t1);
    fmt_mmss(dur_sec, t2, sizeof t2);
    if (dur_sec > 0)
        snprintf(line, sizeof line, "%s / %s", t1, t2);
    else
        snprintf(line, sizeof line, "%s", t1);
    draw_info_row(y, "Time:", line, mr);

    DrawControls(g_app.info_win);
}

static void info_win_open(void)
{
    if (g_app.info_win) {
        SelectWindow(g_app.info_win);
        info_win_invalidate();
        return;
    }
    if (rec_player_is_fullscreen(g_app.rec))
        rec_player_set_fullscreen(g_app.rec, false);
    if (qt_stream_is_fullscreen(g_app.qt))
        qt_stream_set_fullscreen(g_app.qt, false);

    enum { kInfoW = 430, kInfoH = 236 };
    Rect sr = qd.screenBits.bounds;
    short left = (short)((sr.left + sr.right - kInfoW) / 2);
    short top = (short)((sr.top + sr.bottom - kInfoH) / 2);
    if (top < 44)
        top = 44;
    Rect wr = {top, left, (short)(top + kInfoH), (short)(left + kInfoW)};

    g_app.info_win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pStream Info", true, noGrowDocProc, (WindowPtr)-1,
                                true, 0);
    if (!g_app.info_win)
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.info_win);
    SetThemeWindowBackground(g_app.info_win, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(g_app.info_win, &g_app.info_root);

    Rect r_ok = {kInfoH - 34, kInfoW - 92, kInfoH - 14, kInfoW - 14};
    g_app.info_ok = NewControl(g_app.info_win, &r_ok, (ConstStr255Param) "\pOK", true, 0, 0, 0,
                               kAuControlPushButtonProc, 0);
    EmbedControl(g_app.info_ok, g_app.info_root);
    Boolean yes = true;
    SetControlData(g_app.info_ok, 0, kAuControlPushButtonDefaultTag, sizeof yes, (Ptr)&yes);

    g_app.last_info_tick = TickCount();
    draw_info_win();
    SetPort(saved);
}

static bool info_win_handle_event(const EventRecord *ev)
{
    if (!g_app.info_win || !ev)
        return false;
    if (ev->what == updateEvt && (WindowPtr)ev->message == g_app.info_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)g_app.info_win);
        BeginUpdate(g_app.info_win);
        draw_info_win();
        EndUpdate(g_app.info_win);
        SetPort(saved);
        return true;
    }
    if (ev->what == activateEvt && (WindowPtr)ev->message == g_app.info_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)g_app.info_win);
        if (g_app.info_root) {
            if (ev->modifiers & activeFlag)
                ActivateControl(g_app.info_root);
            else
                DeactivateControl(g_app.info_root);
        }
        SetPort(saved);
        return true;
    }
    if ((ev->what == keyDown || ev->what == autoKey) && FrontWindow() == g_app.info_win) {
        unsigned char ch = (unsigned char)(ev->message & charCodeMask);
        if (ch == '\r' || ch == 0x03 || ch == 0x1B ||
            ((ev->modifiers & cmdKey) && (ch == '.' || ch == 'w' || ch == 'W' || ch == 'i' || ch == 'I'))) {
            info_win_close();
            return true;
        }
        return true;
    }
    if (ev->what == mouseDown) {
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != g_app.info_win)
            return false;
        if (FrontWindow() != g_app.info_win) {
            SelectWindow(g_app.info_win);
            return true;
        }
        if (part == inDrag) {
            Rect lim = qd.screenBits.bounds;
            InsetRect(&lim, 4, 4);
            DragWindow(g_app.info_win, ev->where, &lim);
            return true;
        }
        if (part == inGoAway) {
            if (TrackGoAway(g_app.info_win, ev->where))
                info_win_close();
            return true;
        }
        if (part == inContent) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)g_app.info_win);
            Point pt = ev->where;
            GlobalToLocal(&pt);
            SInt16 cp = 0;
            ControlHandle c = FindControlUnderMouse(pt, g_app.info_win, &cp);
            if (c == g_app.info_ok && cp && HandleControlClick(c, pt, ev->modifiers, (ControlActionUPP)-1)) {
                SetPort(saved);
                info_win_close();
                return true;
            }
            SetPort(saved);
            return true;
        }
    }
    return false;
}

/* ---- Debug Menu & 403 Seek Recovery Helpers ---- */

static void on_visionos_refresh_done(void *ctx, YtMediaInfo *info)
{
    (void)ctx;
    if (!info->ok) {
        dbg_log("403", "VISIONOS 1.00 refresh failed: %s", info->error[0] ? info->error : "unknown");
        rec_player_fail_refresh(g_app.rec, info->error[0] ? info->error : "Could not refresh VISIONOS stream.");
        yt_media_info_free(info);
        return;
    }

    const YtVideoFmt *vf = g_app.now_meta.want_video ? yt_media_pick_video(info, g_app.prefs.video_res) : NULL;
    const char *vid_url = vf ? vf->url : info->video_url;
    const char *aud_url = (g_app.now_meta.is_opus && info->opus_url && info->opus_url[0]) ? info->opus_url
                                                                                          : info->audio_url;
    if (g_app.now_meta.want_video && vid_url && vid_url[0])
        rec_player_apply_refresh(g_app.rec, vid_url, aud_url, info->stream_ua);
    else if (!g_app.now_meta.want_video && aud_url && aud_url[0])
        rec_player_apply_refresh(g_app.rec, aud_url, NULL, info->stream_ua);
    else
        rec_player_fail_refresh(g_app.rec, "Refreshed VISIONOS response missing matching stream.");

    yt_media_info_free(info);
}

static void retry_stream_via_producer(uint32_t resume_ms, const char *reason)
{
    if (!g_app.yt || !g_app.now_vid[0])
        return;
    qt_stream_stop(g_app.qt);
    rec_player_stop(g_app.rec);
    g_app.pending_seek_ms = resume_ms;
    dbg_log("403", "%s -> IOS_PRODUCER (%s @ %lu ms)", reason ? reason : "Retry", g_app.now_vid,
            (unsigned long)resume_ms);
    set_banner("HTTP 403 on seek — switching to seek-safe stream...");
    if (!yt_client_resolve_producer(g_app.yt, g_app.now_vid, on_player_resolved, NULL)) {
        g_app.pending_seek_ms = 0;
        set_banner("Could not re-resolve seek-safe stream.");
    }
    sync_menus();
}

static void dbg_format_stats_bar(char *out, size_t cap)
{
    unsigned long fmem_kb = (unsigned long)(FreeMem() / 1024L);
    unsigned long tmem_kb = (unsigned long)(TempFreeMem() / 1024L);
    int net_act = g_app.net ? au_net_active(g_app.net) : 0;
    AuNetConnInfo conns[16];
    int nconns = g_app.net ? au_net_connections(g_app.net, conns, 16) : 0;
    int tc_cached = 0, tc_cap = 0, tc_q = 0, tc_act = 0;
    thumb_cache_stats(g_app.thumbs, &tc_cached, &tc_cap, &tc_q, &tc_act);
    snprintf(out, cap, "AppFree:%luK  Temp:%luK  Net:%d act/%d conn  Thumbs:%d/%d  Client:%s", fmem_kb, tmem_kb,
             net_act, nconns, tc_cached, tc_cap, yt_force_client_name(yt_client_get_force(g_app.yt)));
}

static void dbg_build_summary_header(char *out, size_t cap)
{
    unsigned long fmem_kb = (unsigned long)(FreeMem() / 1024L);
    unsigned long tmem_kb = (unsigned long)(TempFreeMem() / 1024L);
    AuDnsStats ds;
    memset(&ds, 0, sizeof ds);
    if (g_app.net)
        au_net_dns_stats(g_app.net, &ds);
    int tc_cached = 0, tc_cap = 0, tc_q = 0, tc_act = 0;
    thumb_cache_stats(g_app.thumbs, &tc_cached, &tc_cap, &tc_q, &tc_act);
    snprintf(out, cap,
             "Mac9Tube %s Debug Report\r"
             "Mem: AppFree=%lu KB, TempFree=%lu KB\r"
             "Prefs: vid=%d res=%dp opus=%d rec=%d grid=%d vsync=%d force=%s\r"
             "DNS: entries=%u lookups=%lu hits=%lu\r"
             "Thumbs: cached=%d/%d queued=%d active=%d\r"
             "Now: vid=%s client=%s 403_fb=%d pos=%lu/%lu ms\r",
             MAC9TUBE_VERSION, fmem_kb, tmem_kb, g_app.want_video ? 1 : 0, g_app.prefs.video_res,
             g_app.prefs.low_bw_audio ? 1 : 0, g_app.prefs.use_recordilla ? 1 : 0, g_app.prefs.grid_view ? 1 : 0,
             g_app.prefs.vsync ? 1 : 0, yt_force_client_name(yt_client_get_force(g_app.yt)), ds.entries, ds.lookups,
             ds.hits, tc_cached, tc_cap,
             tc_q, tc_act, g_app.now_vid[0] ? g_app.now_vid : "-",
             g_app.now_meta.client_used[0] ? g_app.now_meta.client_used : "-", g_app.now_403_fallback ? 1 : 0,
             (unsigned long)rec_player_position_ms(g_app.rec), (unsigned long)rec_player_duration_ms(g_app.rec));
}

static void dbg_do_copy_report(void)
{
    char hdr[512];
    dbg_build_summary_header(hdr, sizeof hdr);
    if (dbg_copy_to_clipboard(hdr))
        set_banner("Debug report copied to Clipboard.");
    else
        set_banner("Failed to copy debug report.");
}

static void dbg_do_save_report(void)
{
    char hdr[512];
    dbg_build_summary_header(hdr, sizeof hdr);
    if (dbg_save_to_file(hdr)) {
        dbg_log("APP", "Saved Mac9Tube Debug Log.txt");
        set_banner("Saved Mac9Tube Debug Log.txt");
    } else {
        set_banner("Could not save Mac9Tube Debug Log.txt");
    }
}

static void dbg_dump_net_mem(void)
{
    unsigned long fmem_kb = (unsigned long)(FreeMem() / 1024L);
    unsigned long tmem_kb = (unsigned long)(TempFreeMem() / 1024L);
    dbg_log("MEM", "AppFree=%lu KB, TempFree=%lu KB | ppcf=0x%lX AVCDec=%d(0x%lX) AltiVec=%d sp%%16=%lu", fmem_kb,
            tmem_kb, vid_dec_ppcf_flags(), vid_dec_has_avcdeclib() ? 1 : 0, vid_dec_avc_version(),
            vid_dec_has_altivec() ? 1 : 0, vid_dec_sp_mod16());
    if (g_app.net) {
        AuDnsStats ds;
        au_net_dns_stats(g_app.net, &ds);
        dbg_log("NET", "Active xfers=%d | DNS entries=%u lookups=%lu hits=%lu reqs=%lu", au_net_active(g_app.net),
                ds.entries, ds.lookups, ds.hits, ds.requests);
        AuNetConnInfo conns[16];
        int n = au_net_connections(g_app.net, conns, 16);
        dbg_log("NET", "Open connections: %d", n);
        for (int i = 0; i < n; i++) {
            dbg_log("NET", "  #%lu %s:%u %s %s served=%d", (unsigned long)conns[i].id, conns[i].host,
                    (unsigned)conns[i].port, conns[i].tls ? "TLS" : "TCP", conns[i].busy ? "BUSY" : "IDLE",
                    conns[i].served);
        }
    }
    int tc_cached = 0, tc_cap = 0, tc_q = 0, tc_act = 0;
    thumb_cache_stats(g_app.thumbs, &tc_cached, &tc_cap, &tc_q, &tc_act);
    dbg_log("THUMB", "Cache=%d/%d queued=%d active=%d", tc_cached, tc_cap, tc_q, tc_act);
}

static void dbg_dump_stream_state(void)
{
    dbg_log("PLAY", "vid=%s client=%s force=%s 403_fb=%d want_vid=%d res=%dp opus=%d",
            g_app.now_vid[0] ? g_app.now_vid : "-",
            g_app.now_meta.client_used[0] ? g_app.now_meta.client_used : "-",
            yt_force_client_name(yt_client_get_force(g_app.yt)), g_app.now_403_fallback ? 1 : 0,
            g_app.want_video ? 1 : 0, g_app.prefs.video_res, g_app.prefs.low_bw_audio ? 1 : 0);
    rec_player_dump_debug(g_app.rec);
}

static void handle_menu(long choice)
{
    short menu = (short)((choice >> 16) & 0xFFFF);
    short item = (short)(choice & 0xFFFF);
    if (menu == 0)
        return;

    if (menu == kMenuApple) {
        if (item == 1) {
            Str255 pv;
            to_pstr(MAC9TUBE_VERSION, pv);
            ParamText(pv, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
            InitCursor();
            Alert(138, NULL);
        } else {
            Str255 da;
            GetMenuItemText(GetMenuHandle(kMenuApple), item, da);
            OpenDeskAcc(da);
        }
    } else if (menu == kMenuFile) {
        switch (item) {
        case kFileFocus:
            SetKeyboardFocus(g_app.win, g_app.ctl_edit, kAuControlEditTextPart);
            edit_cmd(kEditSelectAll);
            break;
        case kFileSave:
            qt_stream_save_mov(g_app.qt, g_app.now_title);
            break;
        case kFileStop:
            do_stop();
            break;
        case kFilePrev:
            if (g_app.playing_idx > 0)
                play_track_at(g_app.playing_idx - 1);
            break;
        case kFileNext:
            if (g_app.playing_idx >= 0 && g_app.playing_idx + 1 < g_app.results.count)
                play_track_at(g_app.playing_idx + 1);
            break;
        case kFileFullscreen:
            if (rec_player_is_busy(g_app.rec))
                rec_player_set_fullscreen(g_app.rec, !rec_player_is_fullscreen(g_app.rec));
            else
                qt_stream_set_fullscreen(g_app.qt, !qt_stream_is_fullscreen(g_app.qt));
            break;
        case kFileInfo:
            if (g_app.info_win && FrontWindow() == g_app.info_win)
                info_win_close();
            else
                info_win_open();
            break;
        case kFilePrefs:
            prefs_win_open(&g_app.prefs, on_prefs_changed, on_ext_play);
            break;
        case kFileUpdate:
            updater_check_now();
            break;
        case kFileInstallRec:
            if (!rec_ipc_available())
                updater_prompt_install_recordilla();
            sync_menus();
            break;
        case kFileQuit:
            g_app.running = false;
            break;
        default:
            break;
        }
    } else if (menu == kMenuEdit) {
        edit_cmd(item);
    } else if (menu == kMenuOptions) {
        bool changed = true;
        switch (item) {
        case kOptAudio:
            g_app.prefs.default_video = false;
            break;
        case kOptVideo:
            g_app.prefs.default_video = true;
            break;
        case kOpt144:
            g_app.prefs.video_res = 144;
            break;
        case kOpt240:
            g_app.prefs.video_res = 240;
            break;
        case kOpt360:
            g_app.prefs.video_res = 360;
            break;
        case kOpt480:
            g_app.prefs.video_res = 480;
            break;
        case kOpt720:
            g_app.prefs.video_res = 720;
            break;
        case kOptFullscreen:
            g_app.prefs.play_fullscreen = !g_app.prefs.play_fullscreen;
            break;
        case kOptAutoNext:
            g_app.prefs.auto_next = !g_app.prefs.auto_next;
            break;
        case kOptRamFull:
            g_app.prefs.buffer_full_ram = !g_app.prefs.buffer_full_ram;
            break;
        case kOptRecordilla:
            g_app.prefs.use_recordilla = !g_app.prefs.use_recordilla;
            if (g_app.prefs.use_recordilla && !rec_ipc_available())
                updater_prompt_install_recordilla();
            break;
        case kOptLowBwAudio:
            g_app.prefs.low_bw_audio = !g_app.prefs.low_bw_audio;
            break;
        case kOptGridView: {
            bool was_grid = g_app.prefs.grid_view;
            g_app.prefs.grid_view = !was_grid;
            int anchor = g_app.selected_idx >= 0 ? g_app.selected_idx : (was_grid ? g_app.scroll_top * kGridCols : g_app.scroll_top);
            g_app.scroll_top = g_app.prefs.grid_view ? (anchor / kGridCols) : anchor;
            update_scrollbar();
            inval_window_rect(&g_app.list_rect);
            break;
        }
        case kOptVSync:
            g_app.prefs.vsync = !g_app.prefs.vsync;
            rec_player_set_vsync(g_app.rec, g_app.prefs.vsync);
            break;
        default:
            changed = false;
            break;
        }
        if (changed) {
            prefs_save(&g_app.prefs);
            on_prefs_changed();
            if (item == kOptGridView)
                set_banner(g_app.prefs.grid_view ? "Grid View (Previews)." : "List View.");
            else if (item == kOptVSync)
                set_banner(g_app.prefs.vsync ? "VSync enabled (tear-free)." : "VSync disabled.");
        }
    } else if (menu == kMenuDebug) {
        switch (item) {
        case kDbgShowLog:
            if (dbg_win_is_open() && FrontWindow() != g_app.win)
                dbg_win_close();
            else
                dbg_win_open(dbg_format_stats_bar, dbg_do_copy_report, dbg_do_save_report);
            break;
        case kDbgVerbose:
            dbg_set_verbose(!dbg_verbose());
            dbg_log("APP", "Verbose logging: %s", dbg_verbose() ? "ON" : "OFF");
            break;
        case kDbgHttpServer:
            if (g_app.dbg_http) {
                if (debug_http_is_running(g_app.dbg_http)) {
                    debug_http_stop(g_app.dbg_http);
                    dbg_log("HTTP", "Live log server stopped");
                    set_banner("Live HTTP log server stopped.");
                } else if (debug_http_start(g_app.dbg_http, 8099)) {
                    char url[96];
                    debug_http_url(g_app.dbg_http, url, sizeof url);
                    char bmsg[140];
                    snprintf(bmsg, sizeof bmsg, "Live HTTP logs: %s (and /live)", url);
                    set_banner(bmsg);
                } else {
                    set_banner("Could not start live HTTP log server.");
                }
            }
            break;
        case kDbgNetMem:
            dbg_dump_net_mem();
            dbg_win_open(dbg_format_stats_bar, dbg_do_copy_report, dbg_do_save_report);
            break;
        case kDbgStreamState:
            dbg_dump_stream_state();
            dbg_win_open(dbg_format_stats_bar, dbg_do_copy_report, dbg_do_save_report);
            break;
        case kDbgTraceHdrs:
            if (g_app.net) {
                bool on = !au_net_trace_headers(g_app.net);
                au_net_set_trace_headers(g_app.net, on);
                dbg_log("NET", "HTTP header tracing: %s", on ? "ON" : "OFF");
            }
            break;
        case kDbgNoAltiVec:
            vid_dec_set_force_scalar(!vid_dec_get_force_scalar());
            dbg_log("CPU", "AVCDecLib AltiVec: %s (force_scalar=%d)", vid_dec_has_altivec() ? "ON" : "OFF",
                    vid_dec_get_force_scalar() ? 1 : 0);
            set_banner(vid_dec_get_force_scalar() ? "Debug: H.264 AltiVec disabled (scalar)."
                                                  : "Debug: H.264 AltiVec auto.");
            break;
        case kDbgClientAuto:
            yt_client_set_force(g_app.yt, YT_CLIENT_AUTO);
            dbg_log("YT", "Forced client: Auto");
            set_banner("Debug: Client set to Auto.");
            break;
        case kDbgClientProd:
            yt_client_set_force(g_app.yt, YT_CLIENT_IOS_PRODUCER);
            dbg_log("YT", "Forced client: IOS_PRODUCER (Seek-Safe)");
            set_banner("Debug: Client forced to IOS_PRODUCER.");
            break;
        case kDbgClientIosOpus:
            yt_client_set_force(g_app.yt, YT_CLIENT_IOS_OPUS);
            dbg_log("YT", "Forced client: VISIONOS 1.00 (Opus)");
            set_banner("Debug: Client forced to VISIONOS 1.00 (Opus).");
            break;
        case kDbgClientAndroid:
            yt_client_set_force(g_app.yt, YT_CLIENT_ANDROID);
            dbg_log("YT", "Forced client: ANDROID (360p Muxed)");
            set_banner("Debug: Client forced to ANDROID.");
            break;
        case kDbgRetryProd:
            if (g_app.now_vid[0]) {
                uint32_t cur_ms = rec_player_position_ms(g_app.rec);
                g_app.now_403_fallback = true;
                retry_stream_via_producer(cur_ms, "Manual Debug retry");
            }
            break;
        case kDbgCloseIdle:
            if (g_app.net) {
                au_net_close_idle(g_app.net);
                dbg_log("NET", "Closed idle pooled connections");
                set_banner("Closed idle connections.");
            }
            break;
        case kDbgClearDns:
            if (g_app.net) {
                au_net_clear_dns(g_app.net);
                dbg_log("NET", "Cleared DNS cache");
                set_banner("Cleared DNS cache.");
            }
            break;
        case kDbgClearThumbs:
            if (g_app.thumbs) {
                thumb_cache_purge_all(g_app.thumbs);
                dbg_log("THUMB", "Purged all cached thumbnails");
                inval_window_rect(&g_app.list_body_rect);
                set_banner("Cleared thumbnail cache.");
            }
            break;
        case kDbgCopyReport:
            dbg_do_copy_report();
            break;
        case kDbgSaveLog:
            dbg_do_save_report();
            break;
        case kDbgClearLog:
            dbg_clear();
            set_banner("Cleared debug log.");
            break;
        default:
            break;
        }
        sync_menus();
    }
    HiliteMenu(0);
}

static pascal void scroll_action(ControlHandle ctl, SInt16 part)
{
    short v = GetControlValue(ctl);
    short mx = GetControlMaximum(ctl);
    short page = g_app.prefs.grid_view ? kGridVisibleRows : kVisibleRows;
    if (part == inUpButton)
        v--;
    else if (part == inDownButton)
        v++;
    else if (part == inPageUp)
        v -= page;
    else if (part == inPageDown)
        v += page;
    if (v < 0)
        v = 0;
    if (v > mx)
        v = mx;
    if (v != GetControlValue(ctl)) {
        SetControlValue(ctl, v);
        g_app.scroll_top = v;
        inval_window_rect(&g_app.list_body_rect);
    }
}

static void handle_mouse_down(EventRecord *ev)
{
    WindowPtr hit_win = NULL;
    short part = FindWindow(ev->where, &hit_win);
    if (part == inMenuBar) {
        sync_menus();
        handle_menu(MenuSelect(ev->where));
        return;
    }
    if (part == inSysWindow) {
        SystemClick(ev, hit_win);
        return;
    }
    if (hit_win != g_app.win)
        return;
    if (FrontWindow() != g_app.win) {
        SelectWindow(g_app.win);
        return;
    }
    if (part == inDrag) {
        Rect lim = qd.screenBits.bounds;
        InsetRect(&lim, 4, 4);
        DragWindow(g_app.win, ev->where, &lim);
        return;
    }
    if (part == inGoAway) {
        if (TrackGoAway(g_app.win, ev->where))
            g_app.running = false;
        return;
    }
    if (part != inContent)
        return;

    if (rec_player_event(g_app.rec, ev))
        return;
    if (qt_stream_event(g_app.qt, ev))
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_app.win);
    Point pt = ev->where;
    GlobalToLocal(&pt);

    SInt16 cpart = 0;
    ControlHandle ctl = FindControlUnderMouse(pt, g_app.win, &cpart);
    if (ctl && ctl != g_app.root_ctl) {
        if (ctl == g_app.ctl_edit) {
            SetKeyboardFocus(g_app.win, g_app.ctl_edit, kAuControlEditTextPart);
            HandleControlClick(ctl, pt, ev->modifiers, NULL);
        } else if (ctl == g_app.ctl_scroll) {
            ControlActionUPP upp = NewControlActionUPP(scroll_action);
            if (cpart == inThumb) {
                HandleControlClick(ctl, pt, ev->modifiers, NULL);
                g_app.scroll_top = GetControlValue(ctl);
                inval_window_rect(&g_app.list_body_rect);
            } else {
                TrackControl(ctl, pt, upp);
            }
            DisposeControlActionUPP(upp);
        } else {
            if (HandleControlClick(ctl, pt, ev->modifiers, (ControlActionUPP)-1)) {
                if (ctl == g_app.ctl_go)
                    trigger_go();
            }
        }
        SetPort(saved);
        return;
    }

    if (PtInRect(pt, &g_app.list_body_rect) && g_app.results.count > 0) {
        int idx = -1;
        if (g_app.prefs.grid_view) {
            int rx = pt.h - (g_app.list_body_rect.left + 1 + kGridPadX);
            int ry = pt.v - (g_app.list_body_rect.top + 1 + kGridPadY);
            int step_x = kGridCellW + kGridGapX;
            int step_y = kGridCellH + kGridGapY;
            if (rx >= 0 && ry >= 0) {
                int col = rx / step_x;
                int row = ry / step_y;
                if (col >= 0 && col < kGridCols && row >= 0 && row < kGridVisibleRows && (rx % step_x) < kGridCellW &&
                    (ry % step_y) < kGridCellH) {
                    int cand = (g_app.scroll_top + row) * kGridCols + col;
                    if (cand >= 0 && cand < g_app.results.count)
                        idx = cand;
                }
            }
        } else {
            int row = (pt.v - (g_app.list_body_rect.top + 1)) / kRowH;
            int cand = g_app.scroll_top + row;
            if (row >= 0 && row < kVisibleRows && cand >= 0 && cand < g_app.results.count)
                idx = cand;
        }
        if (idx >= 0 && idx < g_app.results.count) {
            unsigned long now = TickCount();
            bool dbl = (idx == g_app.last_click_idx && (now - g_app.last_click_tick) <= (unsigned long)GetDblTime());
            g_app.selected_idx = idx;
            g_app.last_click_idx = idx;
            g_app.last_click_tick = now;
            inval_window_rect(&g_app.list_body_rect);
            if (dbl)
                play_track_at(idx);
        }
    }
    SetPort(saved);
}

static void handle_key_down(const EventRecord *ev)
{
    unsigned char ch = (unsigned char)(ev->message & charCodeMask);
    SInt16 keycode = (SInt16)((ev->message >> 8) & 0xFF);
    if (ev->modifiers & cmdKey) {
        sync_menus();
        handle_menu(MenuKey((short)ch));
        return;
    }
    if (rec_player_is_busy(g_app.rec)) {
        ControlHandle foc = NULL;
        GetKeyboardFocus(g_app.win, &foc);
        if (foc != g_app.ctl_edit) {
            if (ch == ' ') {
                rec_player_toggle_pause(g_app.rec);
                return;
            }
            if (ch == 0x1C) {
                uint32_t cur = rec_player_position_ms(g_app.rec);
                rec_player_seek_ms(g_app.rec, cur > 10000u ? cur - 10000u : 0);
                return;
            }
            if (ch == 0x1D) {
                rec_player_seek_ms(g_app.rec, rec_player_position_ms(g_app.rec) + 10000u);
                return;
            }
        }
    }
    if (ch == '\r' || ch == 0x03) {
        trigger_go();
        return;
    }
    if (g_app.ctl_edit) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)g_app.win);
        HandleControlKey(g_app.ctl_edit, keycode, (SInt16)ch, ev->modifiers);
        SetPort(saved);
    }
}

/* ---- Startup & Shutdown ---- */

static bool init_window(void)
{
    Rect screen = qd.screenBits.bounds;
    short left = (short)((screen.left + screen.right - kWinW) / 2);
    short top = (short)((screen.top + screen.bottom - kWinH) / 2);
    if (top < 44)
        top = 44;
    if (left < 8)
        left = 8;
    Rect wr = {top, left, (short)(top + kWinH), (short)(left + kWinW)};

    g_app.win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pMac9Tube", true, documentProc, (WindowPtr)-1, true, 0);
    if (!g_app.win)
        return false;

    SetPort((GrafPtr)g_app.win);
    SetThemeWindowBackground(g_app.win, kAuThemeBrushDialogBackgroundActive, false);
    CreateRootControl(g_app.win, &g_app.root_ctl);

    Rect r_edit = {14, 14, 34, 552};
    g_app.ctl_edit = NewControl(g_app.win, &r_edit, (ConstStr255Param) "\p", true, 0, 0, 0, kAuControlEditTextProc, 0);

    Rect r_go = {13, 560, 35, kWinW - 14};
    g_app.ctl_go = NewControl(g_app.win, &r_go, (ConstStr255Param) "\pGo", true, 0, 0, 0, kAuControlPushButtonProc, 0);
    Boolean is_def = true;
    SetControlData(g_app.ctl_go, 0, kAuControlPushButtonDefaultTag, sizeof is_def, (Ptr)&is_def);

    SetRect(&g_app.list_rect, 14, 44, kWinW - 14, 44 + kVisibleRows * kRowH + 2);
    SetRect(&g_app.list_body_rect, g_app.list_rect.left, g_app.list_rect.top, (short)(g_app.list_rect.right - 16),
            g_app.list_rect.bottom);
    Rect r_sb = {g_app.list_rect.top, (short)(g_app.list_rect.right - 16), g_app.list_rect.bottom,
                 g_app.list_rect.right};
    g_app.ctl_scroll = NewControl(g_app.win, &r_sb, (ConstStr255Param) "\p", true, 0, 0, 0, scrollBarProc, 0);

    SetRect(&g_app.player_rect, 14, 312, kWinW - 14, kWinH - 14);

    g_app.selected_idx = -1;
    g_app.playing_idx = -1;
    g_app.last_click_idx = -1;
    SetKeyboardFocus(g_app.win, g_app.ctl_edit, kAuControlEditTextPart);
    return true;
}

static void init_network(void)
{
    g_app.entropy = au_mac_entropy_new();
    long err = 0;
    g_app.ot = au_ot_net_new(g_app.entropy, &err);
    if (!g_app.ot) {
        snprintf(g_app.banner_msg, sizeof g_app.banner_msg,
                 "Open Transport unavailable (err %ld) — check TCP/IP control panel.", err);
        return;
    }
    g_app.net = au_net_new(au_ot_net_ops(g_app.ot));
    char rerr[128] = {0};
    g_app.roots = au_roots_load(kEmbeddedRoots, sizeof kEmbeddedRoots, rerr, sizeof rerr);
    if (g_app.roots)
        au_net_set_roots(g_app.net, g_app.roots);
    else
        snprintf(g_app.banner_msg, sizeof g_app.banner_msg, "Root store warning: %s", rerr);

    g_app.proxy = local_proxy_new(g_app.ot, g_app.net);
    g_app.dbg_http = debug_http_new(g_app.ot, dbg_build_summary_header);
#ifdef MAC9TUBE_DEBUG
    if (g_app.dbg_http)
        debug_http_start(g_app.dbg_http, 8099);
#endif
    g_app.yt = yt_client_new(g_app.net);
    g_app.thumbs = thumb_cache_new(g_app.net, on_thumb_ready);
}

int main(void)
{
    InitGraf(&qd.thePort);
    InitFonts();
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
    InitCursor();
    RegisterAppearanceClient();

    au_set_oom_handler(on_oom);
    dbg_init();
#ifdef MAC9TUBE_DEBUG
    dbg_set_verbose(true);
    dbg_log("APP", "Mac9Tube %s started (DEBUG build: verbose + HTTP logs :8099)", MAC9TUBE_VERSION);
#else
    dbg_log("APP", "Mac9Tube %s started", MAC9TUBE_VERSION);
#endif

    Handle mbar = GetNewMBar(128);
    if (mbar) {
        SetMenuBar(mbar);
        AppendResMenu(GetMenuHandle(kMenuApple), 'DRVR');
        DrawMenuBar();
    }

    prefs_load(&g_app.prefs);
    qt_stream_init();
    rec_player_global_init();
    dbg_log("CPU", "ppcf=0x%lX AVCDecLib=%d (v0x%lX) AltiVec=%d sp%%16=%lu", vid_dec_ppcf_flags(),
            vid_dec_has_avcdeclib() ? 1 : 0, vid_dec_avc_version(), vid_dec_has_altivec() ? 1 : 0, vid_dec_sp_mod16());
    init_network();
    if (!init_window())
        return 1;

    g_app.qt = qt_stream_new(g_app.win, g_app.net, g_app.proxy);
    g_app.rec = rec_player_new(g_app.win, g_app.net);
    rec_player_set_rect(g_app.rec, &g_app.player_rect);
    rec_player_set_vsync(g_app.rec, g_app.prefs.vsync);
    g_app.want_video = g_app.prefs.default_video;
    updater_init(g_app.net, &g_app.running, g_app.prefs.check_updates, set_banner);
    if (g_app.yt)
        yt_client_prefetch_visitor(g_app.yt);
    if (!g_app.prefs.use_recordilla && !qt_stream_available()) {
        set_banner("QuickTime 6 not found.");
    } else if (!g_app.banner_msg[0]) {
#ifdef MAC9TUBE_DEBUG
        if (g_app.dbg_http && debug_http_is_running(g_app.dbg_http)) {
            char url[96];
            debug_http_url(g_app.dbg_http, url, sizeof url);
            char bmsg[140];
            snprintf(bmsg, sizeof bmsg, "DEBUG — Live logs: %s (and /live)", url);
            set_banner(bmsg);
        } else {
            set_banner("Ready (DEBUG).");
        }
#else
        set_banner("Ready.");
#endif
    }
    sync_menus();

    g_app.running = true;
    g_app.active = true;
    unsigned long last_ctrl_tick = 0;
    unsigned long last_ent_tick = 0;
    unsigned long last_bg_net_tick = 0;
    unsigned long last_wne_tick = 0;
    unsigned long last_http_dbg_tick = 0;

    while (g_app.running) {
        bool rec_playing = rec_player_is_playing(g_app.rec);
        bool rec_busy = rec_player_is_busy(g_app.rec);
        bool rec_vid = rec_player_is_video_active(g_app.rec);
        bool rec_need_net = rec_player_needs_net(g_app.rec);
        bool playing = qt_stream_is_playing(g_app.qt) || rec_playing;
        bool prebuf = qt_stream_is_prebuffering(g_app.qt);
        bool dl = qt_stream_is_downloading(g_app.qt);
        bool proxy_miss = local_proxy_needs_net(g_app.proxy);
        bool vid_active = rec_vid || (qt_stream_is_playing(g_app.qt) && g_app.want_video);
        bool thumbs_busy = g_app.prefs.grid_view && thumb_cache_busy(g_app.thumbs);
        bool urgent_net = dl || prebuf || yt_client_busy(g_app.yt) || updater_busy() || proxy_miss || rec_need_net;
        bool hot = urgent_net || playing || rec_busy || local_proxy_busy(g_app.proxy) ||
                   debug_http_busy(g_app.dbg_http) || (thumbs_busy && !vid_active) ||
                   (g_app.net && au_net_active(g_app.net) > 0);
        EventRecord ev;
        unsigned long loop_tick = TickCount();
        bool rec_fs = rec_vid && rec_player_is_fullscreen(g_app.rec);
        bool do_wne = !rec_fs || (loop_tick - last_wne_tick) >= 3UL;
        if (do_wne)
            last_wne_tick = loop_tick;
        if (do_wne && WaitNextEvent(everyEvent, &ev, (urgent_net || playing) ? 0L : (hot ? 1L : 8L), NULL)) {
            if (g_app.entropy)
                au_mac_entropy_event(g_app.entropy, &ev);
            if (!updater_handle_event(&ev) && !prefs_win_handle_event(&ev) && !info_win_handle_event(&ev) &&
                !dbg_win_handle_event(&ev) &&
                !(rec_player_is_fullscreen(g_app.rec) && rec_player_event(g_app.rec, &ev)) &&
                !(qt_stream_is_fullscreen(g_app.qt) && qt_stream_event(g_app.qt, &ev))) {
                switch (ev.what) {
                case mouseDown:
                    handle_mouse_down(&ev);
                    break;
                case keyDown:
                case autoKey:
                    handle_key_down(&ev);
                    break;
                case updateEvt:
                    if ((WindowPtr)ev.message == g_app.win) {
                        BeginUpdate(g_app.win);
                        draw_window();
                        EndUpdate(g_app.win);
                    }
                    break;
                case activateEvt:
                    if ((WindowPtr)ev.message == g_app.win) {
                        g_app.active = (ev.modifiers & activeFlag) != 0;
                        qt_stream_activate(g_app.qt, g_app.active);
                    }
                    break;
                case osEvt:
                    if (((ev.message >> 24) & 0xFF) == 0x01) {
                        g_app.active = (ev.message & 1) != 0;
                        qt_stream_activate(g_app.qt, g_app.active);
                    }
                    break;
                default:
                    break;
                }
            }
        }

        if (g_app.rec) {
            rec_player_idle(g_app.rec);
            uint32_t resume_ms = 0;
            if (rec_player_consume_403(g_app.rec, &resume_ms)) {
                if (g_app.now_vid[0] && g_app.prefs.use_recordilla && g_app.prefs.low_bw_audio) {
                    /* Stay on VISIONOS 1.00 + Opus: refresh CDN URLs in-place without dropping fullscreen! */
                    if (!yt_client_resolve_visionos(g_app.yt, g_app.now_vid, on_visionos_refresh_done, NULL))
                        rec_player_fail_refresh(g_app.rec, "Could not start VISIONOS URL refresh.");
                } else if (g_app.now_vid[0] && !g_app.now_403_fallback) {
                    g_app.now_403_fallback = true;
                    retry_stream_via_producer(resume_ms, "HTTP 403 on stream/seek");
                } else {
                    rec_player_fail_refresh(g_app.rec, "HTTP 403 on stream.");
                }
            } else if (rec_player_consume_finished(g_app.rec) && g_app.prefs.auto_next && g_app.playing_idx >= 0 &&
                       g_app.playing_idx + 1 < g_app.results.count) {
                play_track_at(g_app.playing_idx + 1);
            }
        }
        if (g_app.qt && qt_stream_is_busy(g_app.qt)) {
            qt_stream_idle(g_app.qt);
            if (qt_stream_consume_finished(g_app.qt) && g_app.prefs.auto_next && g_app.playing_idx >= 0 &&
                g_app.playing_idx + 1 < g_app.results.count) {
                play_track_at(g_app.playing_idx + 1);
            }
        }

        /* Always drive local 127.0.0.1 loopback only when QT proxy is active.
         * During active video playback on G3/G4, time-slice TLS 1.3 decryption and
         * defer non-urgent background work so H.264 + audio get maximum CPU. */
        if (g_app.proxy && local_proxy_busy(g_app.proxy))
            local_proxy_idle(g_app.proxy);
        if (g_app.dbg_http && debug_http_is_running(g_app.dbg_http)) {
            if (!rec_vid || debug_http_busy(g_app.dbg_http) || (loop_tick - last_http_dbg_tick) >= 6UL) {
                last_http_dbg_tick = loop_tick;
                debug_http_idle(g_app.dbg_http);
            }
        }

        unsigned long now = TickCount();
        if (g_app.entropy && (!vid_active || (now - last_ent_tick) >= 60UL)) {
            last_ent_tick = now;
            au_mac_entropy_idle(g_app.entropy);
        }
        uint32_t net_t0 = rec_vid ? au_mac_clock_us() : 0;
        if (g_app.net) {
            if ((playing && g_app.want_video && !prebuf && !dl && !yt_client_busy(g_app.yt) && !updater_busy()) ||
                (rec_vid && !yt_client_busy(g_app.yt) && !updater_busy())) {
                if (proxy_miss || rec_need_net) {
                    int b = vid_dec_has_altivec() ? 4 : 2;
                    au_net_pump_budget(g_app.net, b, b);
                } else if (au_net_active(g_app.net) > 0 &&
                           (vid_dec_has_altivec() || (now - last_bg_net_tick) >= 3UL)) {
                    last_bg_net_tick = now;
                    au_net_pump_budget(g_app.net, 1, 1);
                }
            } else {
                au_net_pump(g_app.net);
            }
        }
        if (g_app.ot)
            au_ot_net_idle(g_app.ot);
        if (rec_vid && g_app.rec)
            rec_player_note_net_us(g_app.rec, (uint32_t)(au_mac_clock_us() - net_t0));

        if (g_app.yt)
            yt_client_idle(g_app.yt);
        if (g_app.thumbs && !vid_active)
            thumb_cache_idle(g_app.thumbs,
                             g_app.prefs.grid_view && !yt_client_busy(g_app.yt) && !updater_busy());
        if (!vid_active || updater_busy())
            updater_idle();
        if (!rec_player_is_fullscreen(g_app.rec) && !qt_stream_is_fullscreen(g_app.qt))
            dbg_win_idle();
        if (g_app.info_win && !rec_player_is_fullscreen(g_app.rec) && !qt_stream_is_fullscreen(g_app.qt) &&
            (now - g_app.last_info_tick) >= 60UL) {
            g_app.last_info_tick = now;
            info_win_invalidate();
        }
        if (g_app.win && g_app.active && !playing && !prefs_win_is_open() && !g_app.info_win && !dbg_win_is_open() &&
            !qt_stream_is_fullscreen(g_app.qt) && !rec_player_is_fullscreen(g_app.rec) &&
            (now - last_ctrl_tick) >= 15UL) {
            last_ctrl_tick = now;
            IdleControls(g_app.win);
        }
    }

    dbg_win_close();
    info_win_close();
    prefs_win_close();
    updater_shutdown();
    rec_player_free(g_app.rec);
    qt_stream_free(g_app.qt);
    thumb_cache_free(g_app.thumbs);
    yt_client_free(g_app.yt);
    debug_http_free(g_app.dbg_http);
    local_proxy_free(g_app.proxy);
    if (g_app.net)
        au_net_free(g_app.net);
    if (g_app.roots)
        au_roots_free(g_app.roots);
    if (g_app.ot)
        au_ot_net_free(g_app.ot);
    if (g_app.entropy)
        au_mac_entropy_free(g_app.entropy);
    if (g_app.win)
        DisposeWindow(g_app.win);
    qt_stream_quit();
    UnregisterAppearanceClient();
    updater_finish_relaunch();
    return 0;
}
