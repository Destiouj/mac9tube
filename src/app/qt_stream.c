/* QuickTime 6 native RAM ('hndl') segmented streamer & full-RAM player.
 * Zero hard drive writes, zero 127.0.0.1 loopback, 100% local on Mac OS 9. */
#include "qt_stream.h"

#include "core/core.h"
#include "media/mp4ref.h"
#include "media/mp4slice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- QuickTimeLib dynamic bindings (PowerPC CFM) ---- */

typedef void *QtMovie;
typedef void *QtMC;
typedef SInt32 QtCompResult;

enum {
    kPlainDBoxProc = 2,
    kQtNewMovieActive = 1 << 0,
    kQtNewMovieAsyncOK = 1 << 8,
    kQtMovieInDataForkResID = -1,
    kQtLoadStatePlayable = 10000L,
    kQtHandleDataHandlerSubType = 0x686E646CUL, /* 'hndl' */
    kQtMcTopLeftMovie = 1 << 0,
    kQtMcScaleMovieToFit = 1 << 1,
    kQtMcActionPlay = 8
};

typedef pascal OSErr (*QtEnterMoviesProc)(void);
typedef pascal void (*QtExitMoviesProc)(void);
typedef pascal OSErr (*QtNewMovieFromHandleProc)(QtMovie *theMovie, Handle h, short newMovieFlags,
                                                 Boolean *dataRefWasChanged);
typedef pascal OSErr (*QtNewMovieFromDataRefProc)(QtMovie *theMovie, short flags, short *id, Handle dataRef,
                                                  OSType dataRefType);
typedef pascal long (*QtGetMovieLoadStateProc)(QtMovie theMovie);
typedef pascal void (*QtDisposeMovieProc)(QtMovie theMovie);
typedef pascal void (*QtSetMovieGWorldProc)(QtMovie theMovie, CGrafPtr port, GDHandle gdh);
typedef pascal void (*QtStopMovieProc)(QtMovie theMovie);
typedef pascal Boolean (*QtIsMovieDoneProc)(QtMovie theMovie);
typedef pascal void (*QtMoviesTaskProc)(QtMovie theMovie, long maxMilliSecsToUse);
typedef pascal QtMC (*QtNewMovieControllerProc)(QtMovie theMovie, const Rect *movieRect, long someFlags);
typedef pascal void (*QtDisposeMovieControllerProc)(QtMC mc);
typedef pascal QtCompResult (*QtMCIsPlayerEventProc)(QtMC mc, const EventRecord *e);
typedef pascal QtCompResult (*QtMCIdleProc)(QtMC mc);
typedef pascal QtCompResult (*QtMCDrawProc)(QtMC mc, WindowPtr w);
typedef pascal QtCompResult (*QtMCActivateProc)(QtMC mc, WindowPtr w, Boolean activate);
typedef pascal QtCompResult (*QtMCSetControllerBoundsRectProc)(QtMC mc, const Rect *bounds);
typedef pascal QtCompResult (*QtMCSetVisibleProc)(QtMC mc, Boolean visible);
typedef pascal QtCompResult (*QtMCDoActionProc)(QtMC mc, short action, void *params);

static struct {
    bool tried;
    bool ok;
    long version;
    QtEnterMoviesProc EnterMovies;
    QtExitMoviesProc ExitMovies;
    QtNewMovieFromHandleProc NewMovieFromHandle;
    QtNewMovieFromDataRefProc NewMovieFromDataRef;
    QtGetMovieLoadStateProc GetMovieLoadState;
    QtDisposeMovieProc DisposeMovie;
    QtSetMovieGWorldProc SetMovieGWorld;
    QtStopMovieProc StopMovie;
    QtIsMovieDoneProc IsMovieDone;
    QtMoviesTaskProc MoviesTask;
    QtNewMovieControllerProc NewMovieController;
    QtDisposeMovieControllerProc DisposeMovieController;
    QtMCIsPlayerEventProc MCIsPlayerEvent;
    QtMCIdleProc MCIdle;
    QtMCDrawProc MCDraw;
    QtMCActivateProc MCActivate;
    QtMCSetControllerBoundsRectProc MCSetControllerBoundsRect;
    QtMCSetVisibleProc MCSetVisible;
    QtMCDoActionProc MCDoAction;
} QT;

static Ptr find_sym(ConnectionID conn, const unsigned char *name)
{
    Ptr sym = NULL;
    SymClass cls;
    if (FindSymbol(conn, (ConstStr255Param)name, &sym, &cls) != noErr)
        return NULL;
    return sym;
}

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

void qt_stream_init(void)
{
    if (QT.tried)
        return;
    QT.tried = true;

    long ver = 0;
    if (Gestalt('qtim', &ver) != noErr || ver == 0)
        return;
    QT.version = ver;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pQuickTimeLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return;

    QT.EnterMovies = (QtEnterMoviesProc)find_sym(conn, (const unsigned char *)"\pEnterMovies");
    QT.ExitMovies = (QtExitMoviesProc)find_sym(conn, (const unsigned char *)"\pExitMovies");
    QT.NewMovieFromHandle = (QtNewMovieFromHandleProc)find_sym(conn, (const unsigned char *)"\pNewMovieFromHandle");
    QT.NewMovieFromDataRef = (QtNewMovieFromDataRefProc)find_sym(conn, (const unsigned char *)"\pNewMovieFromDataRef");
    QT.GetMovieLoadState = (QtGetMovieLoadStateProc)find_sym(conn, (const unsigned char *)"\pGetMovieLoadState");
    QT.DisposeMovie = (QtDisposeMovieProc)find_sym(conn, (const unsigned char *)"\pDisposeMovie");
    QT.SetMovieGWorld = (QtSetMovieGWorldProc)find_sym(conn, (const unsigned char *)"\pSetMovieGWorld");
    QT.StopMovie = (QtStopMovieProc)find_sym(conn, (const unsigned char *)"\pStopMovie");
    QT.IsMovieDone = (QtIsMovieDoneProc)find_sym(conn, (const unsigned char *)"\pIsMovieDone");
    QT.MoviesTask = (QtMoviesTaskProc)find_sym(conn, (const unsigned char *)"\pMoviesTask");
    QT.NewMovieController = (QtNewMovieControllerProc)find_sym(conn, (const unsigned char *)"\pNewMovieController");
    QT.DisposeMovieController =
        (QtDisposeMovieControllerProc)find_sym(conn, (const unsigned char *)"\pDisposeMovieController");
    QT.MCIsPlayerEvent = (QtMCIsPlayerEventProc)find_sym(conn, (const unsigned char *)"\pMCIsPlayerEvent");
    QT.MCIdle = (QtMCIdleProc)find_sym(conn, (const unsigned char *)"\pMCIdle");
    QT.MCDraw = (QtMCDrawProc)find_sym(conn, (const unsigned char *)"\pMCDraw");
    QT.MCActivate = (QtMCActivateProc)find_sym(conn, (const unsigned char *)"\pMCActivate");
    QT.MCSetControllerBoundsRect =
        (QtMCSetControllerBoundsRectProc)find_sym(conn, (const unsigned char *)"\pMCSetControllerBoundsRect");
    QT.MCSetVisible = (QtMCSetVisibleProc)find_sym(conn, (const unsigned char *)"\pMCSetVisible");
    QT.MCDoAction = (QtMCDoActionProc)find_sym(conn, (const unsigned char *)"\pMCDoAction");

    if (!QT.EnterMovies || !QT.ExitMovies || !QT.NewMovieFromDataRef || !QT.DisposeMovie || !QT.SetMovieGWorld ||
        !QT.NewMovieController || !QT.DisposeMovieController || !QT.MCIsPlayerEvent || !QT.MCIdle || !QT.MCDraw ||
        !QT.MCSetControllerBoundsRect || !QT.MCSetVisible)
        return;

    if (QT.EnterMovies() != noErr)
        return;

    QT.ok = true;
}

void qt_stream_quit(void)
{
    if (QT.ok && QT.ExitMovies) {
        QT.ExitMovies();
        QT.ok = false;
    }
}

bool qt_stream_available(void) { return QT.ok; }

/* ---- RAM Movie Handle wrapper ---- */

typedef struct QtRamMovie {
    QtMovie movie;
    Handle mov_hdl;  /* complete self-contained .mov in TempNewHandle */
    Handle dref_hdl; /* 4-byte HandleDataHandler dataRef -> mov_hdl */
    uint64_t mov_len;
} QtRamMovie;

static Handle alloc_ram_handle(size_t bytes)
{
    OSErr err = noErr;
    Handle h = TempNewHandle((Size)bytes, &err);
    if (h && err == noErr)
        return h;
    return NewHandle((Size)bytes);
}

static bool open_ram_movie(Handle mov_hdl, uint64_t mov_len, QtRamMovie *out, OSErr *out_err)
{
    memset(out, 0, sizeof *out);
    if (!mov_hdl || mov_len < 64) {
        if (out_err)
            *out_err = paramErr;
        return false;
    }

    SetHandleSize(mov_hdl, (Size)mov_len);

    Handle dref = NewHandle((Size)sizeof(Handle));
    if (!dref) {
        if (out_err)
            *out_err = memFullErr;
        return false;
    }
    HLock(dref);
    *(Handle *)(*dref) = mov_hdl;
    HUnlock(dref);

    QtMovie movie = NULL;
    short res_id = kQtMovieInDataForkResID;
    OSErr err = QT.NewMovieFromDataRef(&movie, (short)kQtNewMovieActive, &res_id, dref, kQtHandleDataHandlerSubType);
    if (err != noErr || !movie) {
        movie = NULL;
        res_id = 0;
        err = QT.NewMovieFromDataRef(&movie, (short)kQtNewMovieActive, &res_id, dref, kQtHandleDataHandlerSubType);
        if (err != noErr)
            movie = NULL;
    }
    if (!movie) {
        DisposeHandle(dref);
        if (out_err)
            *out_err = err;
        return false;
    }

    out->movie = movie;
    out->mov_hdl = mov_hdl;
    out->dref_hdl = dref;
    out->mov_len = mov_len;
    if (out_err)
        *out_err = noErr;
    return true;
}

static void dispose_ram_movie(QtRamMovie *rm)
{
    if (!rm)
        return;
    if (rm->movie) {
        if (QT.StopMovie)
            QT.StopMovie(rm->movie);
        QT.DisposeMovie(rm->movie);
        rm->movie = NULL;
    }
    if (rm->dref_hdl) {
        DisposeHandle(rm->dref_hdl);
        rm->dref_hdl = NULL;
    }
    if (rm->mov_hdl) {
        DisposeHandle(rm->mov_hdl);
        rm->mov_hdl = NULL;
    }
    rm->mov_len = 0;
}

/* ---- Player state machine ---- */

#define QT_CHUNK_BYTES (512u * 1024u)
#define QT_PROG_PROBE_BYTES (128u * 1024u)
#define QT_DASH_PROBE_BYTES (16u * 1024u)
#define QT_SEG_TARGET_SEC 15u
#define QT_MAX_FULL_RAM (48u * 1024u * 1024u)
#define QT_MAX_SEG_RAM (12u * 1024u * 1024u)

typedef enum {
    PM_FULL_RAM = 0, /* Download full video/audio to one pre-allocated RAM handle */
    PM_SLICE_PROG,   /* Progressive MP4 (itag 18) keyframe-sliced RAM streaming */
    PM_SLICE_DASH,   /* DASH (itag 140 / 2-track) sidx-sliced RAM streaming */
    PM_PROXY_AUDIO   /* Audio-only continuous 127.0.0.1 Reference Movie streaming */
} PlayMode;

typedef enum {
    ST_IDLE = 0,
    ST_INIT_PROBE,    /* Fetching moov (prog) or sidx (DASH) */
    ST_FETCH_FULL,    /* Full RAM download (audio then video if 2-track) */
    ST_FETCH_SEG0,    /* Downloading Segment 0 before playback starts */
    ST_PLAYING,       /* Playing cur_rm (and optionally prefetching next_rm) */
    ST_WAIT_NEXT_SEG, /* Current segment ended, waiting for next segment prefetch */
    ST_ERROR
} StreamState;

typedef struct DashSegGroup {
    int v_s0, v_s1;       /* video sidx range [v_s0, v_s1) */
    int a_s0, a_s1;       /* audio sidx range [a_s0, a_s1) */
    uint64_t a_trim_ms;   /* ms to trim from start of a_s0 to align with v_s0 */
    uint64_t a_dur_ms;    /* target audio duration in ms (0 = untrimmed) */
} DashSegGroup;

struct QtStream {
    WindowPtr win;
    WindowPtr fs_win;
    bool fs_mbar_hidden;
    bool fs_cursor_hidden;
    AuNet *net;
    LocalProxy *proxy;
    StreamState state;
    PlayMode mode;
    Rect rect;
    Rect mc_rect;

    bool want_video;
    bool want_fullscreen;
    bool buffer_full_ram;
    bool two_track;
    int vid_width;
    int vid_height;
    char *audio_url;
    uint64_t audio_expected;
    char *video_url;
    uint64_t video_expected;
    char video_label[24];
    char stream_ua[128];

    /* Progressive slice plan (PM_SLICE_PROG) */
    AuMp4SlicePlan slice_plan;

    /* DASH sidx plans + tiny init headers (PM_SLICE_DASH) */
    AuDashSidx a_sidx;
    AuBuf a_init;
    AuDashSidx v_sidx;
    AuBuf v_init;
    DashSegGroup *dash_groups;
    int dash_group_count;

    /* Segment counters */
    int total_segs;
    int cur_seg_idx;
    int fetch_seg_idx; /* segment currently being downloaded into dl_hdl (-1 if idle) */
    bool fetch_second_phase; /* true = fetching video part of a 2-track segment/full */
    bool probe_video_phase;  /* true = probing video sidx after audio sidx */

    /* Active HTTP transfer */
    AuHttpTransfer *xfer;
    bool expect_range;
    bool no_range;
    uint64_t req_base;      /* remote start offset of active range */
    uint64_t req_end;       /* remote exclusive end offset (0 if open) */
    uint64_t track_written; /* bytes received in current phase */
    uint64_t track_total;   /* total bytes expected in current phase */
    uint64_t chunk_start;
    uint64_t status_kb;
    int range_jumps;
    int net_retries;

    /* Staging RAM handle for active download (always pre-allocated to exact/slack size) */
    Handle dl_hdl;
    uint64_t dl_cap;
    uint64_t dl_mdat_written; /* payload bytes after 28B header */
    uint64_t dl_audio_bytes;  /* audio payload bytes (when 2-track) */
    uint8_t *audio_self_moov;
    size_t audio_self_moov_len;

    /* Probe buffer (for tiny 16 KB DASH sidx probe) & MP4 box scanner */
    AuBuf probe_buf;
    AuMp4MoovScan scan;

    /* Deferred transitions fired from qt_stream_idle() */
    bool pending_range_jump;
    uint64_t pending_range_off;
    bool pending_next_chunk;
    bool pending_phase_done;
    bool pending_fail;
    char err_msg[160];
    char status_msg[160];

    /* QuickTime objects (current + 2 preloaded segments ahead = ~30s buffer) */
    QtRamMovie cur_rm;
    QtRamMovie next_rm;
    QtRamMovie next2_rm;
    QtMC mc;
    bool mc_visible;
    bool movie_finished;
    bool finished_reported;
    unsigned long last_done_tick;
};

static WindowPtr active_qt_win(const QtStream *q) { return q->fs_win ? q->fs_win : q->win; }

static void inval_rect(QtStream *q)
{
    if (!q || !q->win)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);
    InvalRect(&q->rect);
    SetPort(saved);
}

static void set_status(QtStream *q, const char *msg)
{
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "");
    inval_rect(q);
}

static uint64_t parse_content_range_total(const char *cr)
{
    if (!cr)
        return 0;
    const char *sl = strchr(cr, '/');
    if (!sl || sl[1] < '0' || sl[1] > '9')
        return 0;
    return (uint64_t)strtoull(sl + 1, NULL, 10);
}

static void free_dl_handle(QtStream *q)
{
    if (q->dl_hdl) {
        DisposeHandle(q->dl_hdl);
        q->dl_hdl = NULL;
    }
    q->dl_cap = 0;
    q->dl_mdat_written = 0;
    q->dl_audio_bytes = 0;
}

static bool init_dl_handle(QtStream *q, uint64_t expected_mdat_bytes, uint64_t max_cap)
{
    free_dl_handle(q);
    uint64_t slack = 192u * 1024u; /* room for header + rewritten moov */
    uint64_t cap = AU_MP4_SELF_MOV_HDR_LEN + expected_mdat_bytes + slack;
    if (expected_mdat_bytes == 0)
        cap = 2u * 1024u * 1024u;
    if (cap > max_cap)
        cap = max_cap;
    Handle h = alloc_ram_handle((size_t)cap);
    if (!h)
        return false;
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, 0);
    HLock(h);
    memcpy(*h, hdr, sizeof hdr);
    HUnlock(h);
    q->dl_hdl = h;
    q->dl_cap = cap;
    q->dl_mdat_written = 0;
    q->dl_audio_bytes = 0;
    return true;
}

static bool append_dl_bytes(QtStream *q, const void *data, size_t len, uint64_t max_cap)
{
    if (!q->dl_hdl || len == 0)
        return true;
    uint64_t need = AU_MP4_SELF_MOV_HDR_LEN + q->dl_mdat_written + (uint64_t)len;
    if (need > max_cap)
        return false;
    if (need > q->dl_cap) {
        /* Grow in large 2 MB steps to avoid Mac OS 9 Memory Manager thrashing */
        uint64_t step = 2u * 1024u * 1024u;
        uint64_t ncap = q->dl_cap + step;
        if (ncap < need)
            ncap = need + (256u * 1024u);
        if (ncap > max_cap)
            ncap = max_cap;
        SetHandleSize(q->dl_hdl, (Size)ncap);
        if (MemError() != noErr) {
            SetHandleSize(q->dl_hdl, (Size)need);
            if (MemError() != noErr)
                return false;
            ncap = need;
        }
        q->dl_cap = ncap;
    }
    HLock(q->dl_hdl);
    memcpy((uint8_t *)(*q->dl_hdl) + AU_MP4_SELF_MOV_HDR_LEN + q->dl_mdat_written, data, len);
    HUnlock(q->dl_hdl);
    q->dl_mdat_written += (uint64_t)len;
    return true;
}

static bool finalize_dl_handle_with_moov(QtStream *q, const uint8_t *moov, size_t moov_len, uint64_t *out_total_len)
{
    if (!q->dl_hdl || !moov || moov_len < 16)
        return false;
    uint64_t total = AU_MP4_SELF_MOV_HDR_LEN + q->dl_mdat_written + (uint64_t)moov_len;
    if (total > q->dl_cap) {
        SetHandleSize(q->dl_hdl, (Size)total);
        if (MemError() != noErr)
            return false;
        q->dl_cap = total;
    }
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, (uint32_t)q->dl_mdat_written);
    HLock(q->dl_hdl);
    memcpy(*q->dl_hdl, hdr, sizeof hdr);
    memcpy((uint8_t *)(*q->dl_hdl) + AU_MP4_SELF_MOV_HDR_LEN + q->dl_mdat_written, moov, moov_len);
    HUnlock(q->dl_hdl);
    *out_total_len = total;
    return true;
}

typedef pascal void (*QtMacVoidProc)(void);

static struct {
    bool tried;
    QtMacVoidProc HideMenuBar;
    QtMacVoidProc ShowMenuBar;
} g_qt_mbar;

static void qt_mbar_bind(void)
{
    if (g_qt_mbar.tried)
        return;
    g_qt_mbar.tried = true;
    static const unsigned char *const kLibs[3] = {
        (const unsigned char *)"\pMenusLib",
        (const unsigned char *)"\pInterfaceLib",
        (const unsigned char *)"\pAppearanceLib"
    };
    for (int i = 0; i < 3; i++) {
        ConnectionID conn;
        Ptr main_addr = NULL;
        Str255 err;
        if (GetSharedLibrary((ConstStr63Param)kLibs[i], kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) != noErr)
            continue;
        SymClass cls;
        Ptr p_hide = NULL, p_show = NULL;
        if (FindSymbol(conn, (ConstStr255Param) "\pHideMenuBar", &p_hide, &cls) == noErr &&
            FindSymbol(conn, (ConstStr255Param) "\pShowMenuBar", &p_show, &cls) == noErr && p_hide && p_show) {
            g_qt_mbar.HideMenuBar = (QtMacVoidProc)p_hide;
            g_qt_mbar.ShowMenuBar = (QtMacVoidProc)p_show;
            return;
        }
    }
}

static void qt_fs_hide_chrome(QtStream *q)
{
    qt_mbar_bind();
    if (!q->fs_mbar_hidden && g_qt_mbar.HideMenuBar) {
        g_qt_mbar.HideMenuBar();
        q->fs_mbar_hidden = true;
    }
    if (!q->fs_cursor_hidden) {
        HideCursor();
        q->fs_cursor_hidden = true;
    }
}

static void qt_fs_restore_chrome(QtStream *q)
{
    if (q->fs_cursor_hidden) {
        ShowCursor();
        InitCursor();
        q->fs_cursor_hidden = false;
    }
    if (q->fs_mbar_hidden) {
        if (g_qt_mbar.ShowMenuBar)
            g_qt_mbar.ShowMenuBar();
        DrawMenuBar();
        q->fs_mbar_hidden = false;
    }
}

static void close_fs_win(QtStream *q)
{
    if (!q)
        return;
    if (q->fs_win) {
        WindowPtr w = q->fs_win;
        q->fs_win = NULL;
        DisposeWindow(w);
    }
    qt_fs_restore_chrome(q);
    if (q->win) {
        SelectWindow(q->win);
        inval_rect(q);
    }
}

static void clear_stream_plans(QtStream *q)
{
    au_mp4_slice_plan_free(&q->slice_plan);
    au_mp4_sidx_free(&q->a_sidx);
    au_mp4_sidx_free(&q->v_sidx);
    au_buf_free(&q->a_init);
    au_buf_init(&q->a_init);
    au_buf_free(&q->v_init);
    au_buf_init(&q->v_init);
    au_free(q->dash_groups);
    q->dash_groups = NULL;
    q->dash_group_count = 0;
    au_buf_free(&q->probe_buf);
    au_buf_init(&q->probe_buf);
}

static void set_error(QtStream *q, const char *msg)
{
    if (q->xfer) {
        au_http_cancel(q->xfer);
        q->xfer = NULL;
    }
    if (q->proxy)
        local_proxy_clear(q->proxy);
    au_mp4_scan_free(&q->scan);
    au_free(q->audio_self_moov);
    q->audio_self_moov = NULL;
    q->audio_self_moov_len = 0;
    clear_stream_plans(q);
    free_dl_handle(q);

    WindowPtr aw = active_qt_win(q);
    if (q->mc || q->cur_rm.movie || q->next_rm.movie) {
        GrafPtr saved;
        GetPort(&saved);
        if (aw)
            SetPort((GrafPtr)aw);
        if (q->mc) {
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
        }
        dispose_ram_movie(&q->cur_rm);
        dispose_ram_movie(&q->next_rm);
        dispose_ram_movie(&q->next2_rm);
        SetPort(saved);
    }
    close_fs_win(q);
    q->pending_range_jump = false;
    q->pending_next_chunk = false;
    q->pending_phase_done = false;
    q->pending_fail = false;
    q->state = ST_ERROR;
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "Playback error.");
    inval_rect(q);
}

/* ---- HTTP range fetcher ---- */

static void start_http_range(QtStream *q, const char *url, uint64_t offset, uint64_t max_bytes);

static void cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer)
        return;

    if (q->expect_range && r->status == 416 && q->track_written > 0) {
        q->xfer = NULL;
        au_http_cancel(t);
        q->pending_phase_done = true;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(q->err_msg, sizeof q->err_msg, "HTTP error %d", r->status);
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    const char *cr = r->headers ? au_headers_get(r->headers, "content-range") : NULL;
    uint64_t tot = parse_content_range_total(cr);
    if (q->state == ST_INIT_PROBE) {
        if (tot > 0)
            q->scan.total_size = tot;
        else if (r->status == 200 && r->content_length > 0)
            q->scan.total_size = (uint64_t)r->content_length;
        if (q->scan.total_size > 0) {
            if (q->probe_video_phase || (q->want_video && !q->two_track))
                q->video_expected = q->scan.total_size;
            else
                q->audio_expected = q->scan.total_size;
        }
    } else if (q->state == ST_FETCH_FULL) {
        if (tot > 0) {
            q->track_total = tot;
            q->scan.total_size = tot;
        } else if (r->status == 200 && r->content_length > 0) {
            q->track_total = (uint64_t)r->content_length;
            q->scan.total_size = q->track_total;
        }
        if (q->expect_range && r->status == 200) {
            q->no_range = true;
            q->expect_range = false;
            uint64_t keep = q->fetch_second_phase ? q->dl_audio_bytes : 0;
            q->dl_mdat_written = keep;
            q->track_written = 0;
            au_mp4_scan_free(&q->scan);
            au_mp4_scan_init(&q->scan, 0);
            q->scan.sequential_mode = true;
            q->scan.total_size = q->track_total;
        }
    }
}

static void cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer || q->pending_fail || q->pending_phase_done || q->pending_range_jump || len == 0)
        return;
    q->net_retries = 0;

    /* 1. Probing moov / sidx */
    if (q->state == ST_INIT_PROBE) {
        if (q->mode == PM_SLICE_DASH) {
            if (q->probe_buf.len + len <= 32768u)
                au_buf_append(&q->probe_buf, data, len);
            q->track_written += (uint64_t)len;
            return;
        }
        /* PM_SLICE_PROG: scan for non-fragmented moov */
        AuMp4ScanStatus st = au_mp4_scan_feed(&q->scan, (const uint8_t *)data, len);
        q->track_written += (uint64_t)len;
        if (st == AU_MP4_ERROR) {
            snprintf(q->err_msg, sizeof q->err_msg, "%s", q->scan.error[0] ? q->scan.error : "Invalid MP4 stream.");
            q->pending_fail = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
        if (st == AU_MP4_HAVE_MOOV) {
            q->pending_phase_done = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
        if (st == AU_MP4_NEED_RANGE) {
            q->pending_range_jump = true;
            q->pending_range_off = q->scan.next_offset;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
        return;
    }

    /* 2. Downloading segment or full track into pre-allocated RAM handle */
    size_t use = len;
    if (q->req_end > 0) {
        uint64_t cur_pos = q->req_base + q->track_written;
        if (cur_pos >= q->req_end)
            use = 0;
        else if (cur_pos + (uint64_t)use > q->req_end)
            use = (size_t)(q->req_end - cur_pos);
    }

    if (use > 0) {
        uint64_t cap = (q->state == ST_FETCH_FULL) ? (uint64_t)QT_MAX_FULL_RAM : (uint64_t)QT_MAX_SEG_RAM;
        if (!append_dl_bytes(q, data, use, cap)) {
            snprintf(q->err_msg, sizeof q->err_msg, "Not enough RAM.");
            q->pending_fail = true;
            q->xfer = NULL;
            au_http_cancel(t);
            return;
        }
        if (q->state == ST_FETCH_FULL || q->mode == PM_SLICE_DASH) {
            AuMp4ScanStatus st = au_mp4_scan_feed(&q->scan, (const uint8_t *)data, use);
            if (st == AU_MP4_ERROR) {
                snprintf(q->err_msg, sizeof q->err_msg, "%s",
                         q->scan.error[0] ? q->scan.error : "Invalid MP4 stream.");
                q->pending_fail = true;
                q->xfer = NULL;
                au_http_cancel(t);
                return;
            }
        }
        q->track_written += (uint64_t)use;
    }

    /* Update progress bar ONLY when not already playing video */
    if (q->state == ST_FETCH_FULL || q->state == ST_FETCH_SEG0 || q->state == ST_WAIT_NEXT_SEG) {
        uint64_t kb = q->track_written / 1024u;
        if (kb >= q->status_kb + 48u) {
            q->status_kb = kb;
            char msg[128];
            if (q->state == ST_FETCH_FULL) {
                const char *what =
                    q->fetch_second_phase ? (q->video_label[0] ? q->video_label : "Video") : (q->want_video && !q->two_track ? (q->video_label[0] ? q->video_label : "Video") : "Audio");
                if (q->track_total > 0)
                    snprintf(msg, sizeof msg, "Loading %s (%lu / %lu KB)...", what, (unsigned long)kb,
                             (unsigned long)(q->track_total / 1024u));
                else
                    snprintf(msg, sizeof msg, "Loading %s (%lu KB)...", what, (unsigned long)kb);
            } else {
                if (q->track_total > 0)
                    snprintf(msg, sizeof msg, "Buffering (%lu / %lu KB)...", (unsigned long)kb,
                             (unsigned long)(q->track_total / 1024u));
                else
                    snprintf(msg, sizeof msg, "Buffering (%lu KB)...", (unsigned long)kb);
            }
            set_status(q, msg);
        }
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer)
        return;
    q->xfer = NULL;
    if (q->pending_fail || q->pending_phase_done || q->pending_range_jump)
        return;
    if (err != AU_NET_OK) {
        if ((err == AU_NET_ERR_RESET || err == AU_NET_ERR_TIMEOUT) && !q->no_range && q->net_retries < 3) {
            q->net_retries++;
            q->pending_next_chunk = true;
            return;
        }
        snprintf(q->err_msg, sizeof q->err_msg, "Network error: %s", au_net_error_name(err));
        q->pending_fail = true;
        return;
    }

    if (q->state == ST_INIT_PROBE) {
        if (q->mode == PM_SLICE_DASH) {
            q->pending_phase_done = true;
            return;
        }
        if (q->track_written > q->chunk_start &&
            (q->scan.total_size == 0 || q->scan.pos < q->scan.total_size)) {
            q->pending_next_chunk = true;
            return;
        }
        q->pending_phase_done = true;
        return;
    }

    if (q->req_end > 0) {
        if (q->req_base + q->track_written < q->req_end && q->track_written > q->chunk_start) {
            q->pending_next_chunk = true;
            return;
        }
        q->pending_phase_done = true;
        return;
    }

    if (!q->no_range && q->track_written > q->chunk_start &&
        (q->track_total == 0 || q->track_written < q->track_total)) {
        uint64_t got = q->track_written - q->chunk_start;
        if (q->track_total > 0 || got >= (uint64_t)QT_CHUNK_BYTES) {
            q->pending_next_chunk = true;
            return;
        }
    }
    q->pending_phase_done = true;
}

static void start_http_range(QtStream *q, const char *url, uint64_t offset, uint64_t max_bytes)
{
    if (!q->net || !url || !url[0]) {
        set_error(q, "Missing media URL.");
        return;
    }

    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    au_headers_set(&rq.headers, "User-Agent", q->stream_ua[0] ? q->stream_ua : YT_IOS_UA);

    if (!q->no_range) {
        uint64_t end = offset + max_bytes - 1u;
        if (q->req_end > 0 && end >= q->req_end)
            end = q->req_end - 1u;
        if (q->state == ST_FETCH_FULL && q->track_total > 0 && end >= q->track_total)
            end = q->track_total - 1u;
        rq.range_start = (int64_t)offset;
        rq.range_end = (int64_t)end;
        q->expect_range = true;
    } else {
        rq.range_start = -1;
        rq.range_end = -1;
        q->expect_range = false;
    }
    q->chunk_start = q->track_written;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.ctx = q;
    cb.response = cb_response;
    cb.data = cb_data;
    cb.done = cb_done;

    q->xfer = au_http_start(q->net, &rq, &cb);
    au_http_request_free(&rq);
    if (!q->xfer)
        set_error(q, "Could not start stream request.");
}

/* ---- Geometry & MovieController ---- */

static Rect compute_fitted_mc_rect(const QtStream *q, const Rect *container)
{
    Rect out = *container;
    if (!q->want_video) {
        short h = (short)(container->bottom - container->top);
        short bar_h = 24;
        if (h > bar_h + 4) {
            short top = (short)(container->bottom - bar_h - 6);
            out.left = (short)(container->left + 8);
            out.right = (short)(container->right - 8);
            out.top = top;
            out.bottom = (short)(top + bar_h);
        }
        return out;
    }

    long vw = q->vid_width > 0 ? q->vid_width : 16;
    long vh = q->vid_height > 0 ? q->vid_height : 9;
    short ctrl_h = q->fs_win ? 0 : 16;
    short pad = q->fs_win ? 0 : 2;
    short avail_w = (short)((container->right - container->left) - pad * 2);
    short avail_h = (short)((container->bottom - container->top) - pad * 2 - ctrl_h);
    if (avail_w < 64)
        avail_w = 64;
    if (avail_h < 48)
        avail_h = 48;

    long fit_w = avail_w;
    long fit_h = (fit_w * vh) / vw;
    if (fit_h > avail_h) {
        fit_h = avail_h;
        fit_w = (fit_h * vw) / vh;
    }
    if (fit_w < 64)
        fit_w = 64;
    if (fit_h < 36)
        fit_h = 36;

    short total_h = (short)(fit_h + ctrl_h);
    short cx = (short)((container->left + container->right - fit_w) / 2);
    short cy = (short)((container->top + container->bottom - total_h) / 2);
    out.left = cx;
    out.top = cy;
    out.right = (short)(cx + fit_w);
    out.bottom = (short)(cy + total_h);
    return out;
}

static void draw_fs_win(QtStream *q)
{
    if (!q || !q->fs_win)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->fs_win);
    Rect bounds;
    GetWindowPortBounds(q->fs_win, &bounds);
    RGBColor black = {0, 0, 0};
    RGBBackColor(&black);
    EraseRect(&bounds);
    if (q->state == ST_PLAYING && q->mc)
        QT.MCDraw(q->mc, q->fs_win);
    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

static bool attach_controller_to_window(QtStream *q, WindowPtr target, bool auto_play)
{
    if (!q || !q->cur_rm.movie || !target)
        return false;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)target);

    if (q->mc) {
        QT.DisposeMovieController(q->mc);
        q->mc = NULL;
    }

    Rect container;
    if (target == q->fs_win)
        GetWindowPortBounds(q->fs_win, &container);
    else
        container = q->rect;

    q->mc_rect = compute_fitted_mc_rect(q, &container);
    QT.SetMovieGWorld(q->cur_rm.movie, (CGrafPtr)target, NULL);
    QtMC mc = QT.NewMovieController(q->cur_rm.movie, &q->mc_rect, kQtMcTopLeftMovie | kQtMcScaleMovieToFit);
    if (!mc) {
        SetPort(saved);
        return false;
    }

    q->mc = mc;
    bool show_bar = (target != q->fs_win);
    q->mc_visible = show_bar;
    QT.MCSetControllerBoundsRect(q->mc, &q->mc_rect);
    QT.MCSetVisible(q->mc, show_bar ? true : false);
    if (auto_play && QT.MCDoAction)
        QT.MCDoAction(q->mc, kQtMcActionPlay, (void *)0x00010000L);
    if (target == q->fs_win)
        draw_fs_win(q);
    else
        QT.MCDraw(q->mc, target);
    SetPort(saved);
    return true;
}

void qt_stream_set_fullscreen(QtStream *q, bool on)
{
    if (!q || !q->want_video || q->state != ST_PLAYING || !q->cur_rm.movie)
        return;
    bool cur = (q->fs_win != NULL);
    if (on == cur)
        return;

    if (on) {
        qt_fs_hide_chrome(q);
        Rect fr = qd.screenBits.bounds;
        WindowPtr fw = NewCWindow(NULL, &fr, (ConstStr255Param) "\p", true, kPlainDBoxProc,
                                  (WindowPtr)-1, false, 0);
        if (!fw) {
            qt_fs_restore_chrome(q);
            return;
        }
        q->fs_win = fw;
        SelectWindow(fw);
        if (!attach_controller_to_window(q, fw, false)) {
            close_fs_win(q);
            attach_controller_to_window(q, q->win, false);
        }
    } else {
        if (q->mc) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)q->fs_win);
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
            SetPort(saved);
        }
        close_fs_win(q);
        attach_controller_to_window(q, q->win, false);
        inval_rect(q);
    }
}

bool qt_stream_is_fullscreen(const QtStream *q) { return q && q->fs_win != NULL; }

/* ---- Segment & Full-RAM pipeline helpers ---- */

static void update_playing_status(QtStream *q)
{
    char msg[128];
    if (q->mode == PM_FULL_RAM) {
        unsigned long kb = (unsigned long)(q->cur_rm.mov_len / 1024u);
        if (q->want_video)
            snprintf(msg, sizeof msg, "Playing %s (%lu KB RAM)", q->video_label[0] ? q->video_label : "MP4", kb);
        else
            snprintf(msg, sizeof msg, "Playing M4A (%lu KB RAM)", kb);
    } else {
        if (q->want_video)
            snprintf(msg, sizeof msg, "Streaming %s (%d/%d)", q->video_label[0] ? q->video_label : "MP4",
                     q->cur_seg_idx + 1, q->total_segs);
        else
            snprintf(msg, sizeof msg, "Streaming M4A (%d/%d)", q->cur_seg_idx + 1, q->total_segs);
    }
    set_status(q, msg);
}

static void start_segment_fetch(QtStream *q, int seg_idx);

static bool activate_ram_movie(QtStream *q, QtRamMovie *rm, int seg_idx)
{
    WindowPtr target = q->fs_win ? q->fs_win : q->win;
    if (!q->fs_win && q->want_video && q->want_fullscreen) {
        Rect sr = qd.screenBits.bounds;
        Rect fr = {(short)(sr.top + 20), sr.left, sr.bottom, sr.right};
        WindowPtr fw = NewCWindow(NULL, &fr, (ConstStr255Param) "\pMac9Tube Fullscreen", true, kPlainDBoxProc,
                                  (WindowPtr)-1, false, 0);
        if (fw) {
            q->fs_win = fw;
            SelectWindow(fw);
            target = fw;
        }
    }

    if (q->mc) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)target);
        QT.DisposeMovieController(q->mc);
        q->mc = NULL;
        SetPort(saved);
    }
    dispose_ram_movie(&q->cur_rm);
    q->cur_rm = *rm;
    memset(rm, 0, sizeof *rm);
    q->cur_seg_idx = seg_idx;
    q->state = ST_PLAYING;

    if (!attach_controller_to_window(q, target, true)) {
        set_error(q, "Could not create QuickTime player.");
        return false;
    }

    update_playing_status(q);

    /* Immediately start background prefetching up to 2 segments (~30s) ahead */
    if (q->mode != PM_FULL_RAM && !q->xfer) {
        if (!q->next_rm.movie && q->cur_seg_idx + 1 < q->total_segs)
            start_segment_fetch(q, q->cur_seg_idx + 1);
        else if (!q->next2_rm.movie && q->cur_seg_idx + 2 < q->total_segs)
            start_segment_fetch(q, q->cur_seg_idx + 2);
    }
    return true;
}

static void start_full_ram_download(QtStream *q)
{
    q->mode = PM_FULL_RAM;
    q->state = ST_FETCH_FULL;
    q->fetch_second_phase = false;
    q->no_range = false;
    q->req_base = 0;
    q->req_end = 0;
    q->track_written = 0;
    q->chunk_start = 0;
    q->status_kb = 0;

    uint64_t expected_all = (q->want_video && !q->two_track) ? q->video_expected
                                                             : (q->audio_expected + (q->two_track ? q->video_expected : 0));
    if (!init_dl_handle(q, expected_all, QT_MAX_FULL_RAM)) {
        set_error(q, "Not enough RAM.");
        return;
    }

    const char *url = (q->want_video && !q->two_track) ? q->video_url : q->audio_url;
    q->track_total = (q->want_video && !q->two_track) ? q->video_expected : q->audio_expected;
    au_mp4_scan_free(&q->scan);
    au_mp4_scan_init(&q->scan, 0);
    q->scan.sequential_mode = true;
    q->scan.total_size = q->track_total;
    set_status(q, "Loading to RAM...");
    start_http_range(q, url, 0, QT_CHUNK_BYTES);
}

static bool plan_dash_groups(QtStream *q)
{
    au_free(q->dash_groups);
    q->dash_groups = NULL;
    q->dash_group_count = 0;

    if (!q->two_track) {
        /* Audio-only: 1 sidx entry (~10s, ~160 KB) per segment */
        if (!q->a_sidx.ok || q->a_sidx.seg_count <= 0)
            return false;
        q->dash_groups = au_calloc((size_t)q->a_sidx.seg_count * sizeof(DashSegGroup));
        q->dash_group_count = q->a_sidx.seg_count;
        for (int i = 0; i < q->a_sidx.seg_count; i++) {
            q->dash_groups[i].a_s0 = i;
            q->dash_groups[i].a_s1 = i + 1;
        }
        return true;
    }

    if (!q->v_sidx.ok || q->v_sidx.seg_count <= 0 || !q->a_sidx.ok || q->a_sidx.seg_count <= 0)
        return false;

    int cap = q->v_sidx.seg_count;
    q->dash_groups = au_calloc((size_t)cap * sizeof(DashSegGroup));
    int vi = 0;
    uint64_t step_v = (uint64_t)10u * (uint64_t)q->v_sidx.timescale; /* ~10-12s per DASH video segment */
    while (vi < q->v_sidx.seg_count) {
        int v0 = vi;
        uint64_t t0_v = q->v_sidx.segs[v0].pts;
        uint64_t t1_v = t0_v;
        while (vi < q->v_sidx.seg_count && (vi == v0 || (t1_v - t0_v) < step_v)) {
            t1_v += q->v_sidx.segs[vi].duration;
            vi++;
        }
        /* Merge tiny 1-fragment tail */
        if (vi + 1 == q->v_sidx.seg_count) {
            t1_v += q->v_sidx.segs[vi].duration;
            vi++;
        }

        uint64_t v_start_ms = (t0_v * 1000u) / q->v_sidx.timescale;
        uint64_t v_end_ms = (t1_v * 1000u) / q->v_sidx.timescale;

        /* Find audio sidx range covering [v_start_ms, v_end_ms) */
        int a0 = 0;
        while (a0 + 1 < q->a_sidx.seg_count) {
            uint64_t a_end = ((q->a_sidx.segs[a0].pts + q->a_sidx.segs[a0].duration) * 1000u) / q->a_sidx.timescale;
            if (a_end > v_start_ms)
                break;
            a0++;
        }
        int a1 = a0 + 1;
        while (a1 < q->a_sidx.seg_count) {
            uint64_t a_start = (q->a_sidx.segs[a1].pts * 1000u) / q->a_sidx.timescale;
            if (a_start >= v_end_ms)
                break;
            a1++;
        }

        uint64_t a0_ms = (q->a_sidx.segs[a0].pts * 1000u) / q->a_sidx.timescale;
        DashSegGroup *g = &q->dash_groups[q->dash_group_count++];
        g->v_s0 = v0;
        g->v_s1 = vi;
        g->a_s0 = a0;
        g->a_s1 = a1;
        g->a_trim_ms = (v_start_ms > a0_ms) ? (v_start_ms - a0_ms) : 0;
        g->a_dur_ms = (v_end_ms > v_start_ms) ? (v_end_ms - v_start_ms) : 0;
    }
    return q->dash_group_count > 0;
}

static void start_segment_fetch(QtStream *q, int seg_idx)
{
    if (seg_idx < 0 || seg_idx >= q->total_segs)
        return;

    q->fetch_seg_idx = seg_idx;
    q->fetch_second_phase = false;
    q->no_range = false;
    q->track_written = 0;
    q->chunk_start = 0;
    q->status_kb = 0;

    if (q->mode == PM_PROXY_AUDIO) {
        AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
        if (st != AU_MP4_HAVE_MOOV) {
            au_mp4_scan_free(&q->scan);
            set_error(q, q->scan.error[0] ? q->scan.error : "Could not index audio stream.");
            return;
        }
        char route_url[96] = {0};
        if (!local_proxy_route_url(q->proxy, 1, route_url, sizeof route_url)) {
            au_mp4_scan_free(&q->scan);
            set_error(q, "Local stream proxy unavailable.");
            return;
        }
        local_proxy_set_stream(q->proxy, 1, q->audio_url, q->stream_ua, "audio/mp4", q->track_total);
        size_t mlen = 0;
        uint8_t *moov = au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, route_url,
                                             &mlen, NULL);
        au_mp4_scan_free(&q->scan);
        if (!moov || mlen < 16) {
            au_free(moov);
            set_error(q, "Could not build QuickTime index.");
            return;
        }
        Handle h = NewHandle((Size)mlen);
        if (!h) {
            au_free(moov);
            set_error(q, "Out of memory.");
            return;
        }
        HLock(h);
        memcpy(*h, moov, mlen);
        HUnlock(h);
        au_free(moov);

        QtMovie movie = NULL;
        Boolean changed = false;
        OSErr err = noErr;
        if (QT.NewMovieFromHandle)
            err = QT.NewMovieFromHandle(&movie, h, (short)(kQtNewMovieActive | kQtNewMovieAsyncOK), &changed);
        else
            err = paramErr;
        DisposeHandle(h);
        if (err != noErr || !movie) {
            char msg[96];
            snprintf(msg, sizeof msg, "QuickTime error %d", (int)err);
            set_error(q, msg);
            return;
        }
        q->cur_rm.movie = movie;
        q->state = ST_PLAYING;
        if (!attach_controller_to_window(q, q->win, true)) {
            QT.DisposeMovie(movie);
            q->cur_rm.movie = NULL;
            set_error(q, "Could not create QuickTime player.");
            return;
        }
        set_status(q, "Streaming M4A");
        return;
    }

    if (q->mode == PM_SLICE_PROG) {
        const AuMp4Seg *sg = &q->slice_plan.segs[seg_idx];
        uint64_t bytes = sg->byte_end - sg->byte_start;
        if (!init_dl_handle(q, bytes, QT_MAX_SEG_RAM)) {
            set_error(q, "Not enough RAM for segment.");
            return;
        }
        q->req_base = sg->byte_start;
        q->req_end = sg->byte_end;
        q->track_total = bytes;
        const char *url = q->want_video ? q->video_url : q->audio_url;
        start_http_range(q, url, sg->byte_start, QT_CHUNK_BYTES);
        return;
    }

    /* PM_SLICE_DASH */
    const DashSegGroup *g = &q->dash_groups[seg_idx];
    uint64_t a_off = q->a_sidx.segs[g->a_s0].offset;
    uint64_t a_end = q->a_sidx.segs[g->a_s1 - 1].offset + q->a_sidx.segs[g->a_s1 - 1].size;
    uint64_t a_bytes = a_end - a_off;
    uint64_t v_bytes = 0;
    if (q->two_track) {
        uint64_t v_off = q->v_sidx.segs[g->v_s0].offset;
        uint64_t v_end = q->v_sidx.segs[g->v_s1 - 1].offset + q->v_sidx.segs[g->v_s1 - 1].size;
        v_bytes = v_end - v_off;
    }

    uint64_t need = (uint64_t)q->a_init.len + a_bytes + (q->two_track ? ((uint64_t)q->v_init.len + v_bytes) : 0);
    if (!init_dl_handle(q, need, QT_MAX_SEG_RAM)) {
        set_error(q, "Not enough RAM for segment.");
        return;
    }

    /* Prepend tiny ~723B audio init header into dl_hdl and scanner */
    au_mp4_scan_free(&q->scan);
    au_mp4_scan_init(&q->scan, 0);
    q->scan.sequential_mode = true;
    q->scan.total_size = (uint64_t)q->a_init.len + a_bytes;
    append_dl_bytes(q, q->a_init.data, q->a_init.len, QT_MAX_SEG_RAM);
    au_mp4_scan_feed(&q->scan, (const uint8_t *)q->a_init.data, q->a_init.len);

    q->req_base = a_off;
    q->req_end = a_end;
    q->track_total = a_bytes;
    start_http_range(q, q->audio_url, a_off, QT_CHUNK_BYTES);
}

static void finish_probe(QtStream *q)
{
    if (q->mode == PM_PROXY_AUDIO) {
        AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
        if (st != AU_MP4_HAVE_MOOV) {
            au_mp4_scan_free(&q->scan);
            set_error(q, q->scan.error[0] ? q->scan.error : "Could not index audio stream.");
            return;
        }
        char route_url[96] = {0};
        if (!local_proxy_route_url(q->proxy, 1, route_url, sizeof route_url)) {
            au_mp4_scan_free(&q->scan);
            set_error(q, "Local stream proxy unavailable.");
            return;
        }
        local_proxy_set_stream(q->proxy, 1, q->audio_url, q->stream_ua, "audio/mp4", q->track_total);
        size_t mlen = 0;
        uint8_t *moov = au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, route_url,
                                             &mlen, NULL);
        au_mp4_scan_free(&q->scan);
        if (!moov || mlen < 16) {
            au_free(moov);
            set_error(q, "Could not build QuickTime index.");
            return;
        }
        Handle h = NewHandle((Size)mlen);
        if (!h) {
            au_free(moov);
            set_error(q, "Out of memory.");
            return;
        }
        HLock(h);
        memcpy(*h, moov, mlen);
        HUnlock(h);
        au_free(moov);

        QtMovie movie = NULL;
        Boolean changed = false;
        OSErr err = noErr;
        if (QT.NewMovieFromHandle)
            err = QT.NewMovieFromHandle(&movie, h, (short)(kQtNewMovieActive | kQtNewMovieAsyncOK), &changed);
        else
            err = paramErr;
        DisposeHandle(h);
        if (err != noErr || !movie) {
            char msg[96];
            snprintf(msg, sizeof msg, "QuickTime error %d", (int)err);
            set_error(q, msg);
            return;
        }
        q->cur_rm.movie = movie;
        q->state = ST_PLAYING;
        if (!attach_controller_to_window(q, q->win, true)) {
            QT.DisposeMovie(movie);
            q->cur_rm.movie = NULL;
            set_error(q, "Could not create QuickTime player.");
            return;
        }
        set_status(q, "Streaming M4A");
        return;
    }

    if (q->mode == PM_SLICE_PROG) {
        AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
        if (st != AU_MP4_HAVE_MOOV ||
            !au_mp4_slice_plan_init(&q->slice_plan, (const uint8_t *)q->scan.moov.data, q->scan.moov.len,
                                    QT_SEG_TARGET_SEC)) {
            au_mp4_scan_free(&q->scan);
            start_full_ram_download(q);
            return;
        }
        au_mp4_scan_free(&q->scan);
        if (q->slice_plan.width > 0 && q->slice_plan.height > 0) {
            q->vid_width = q->slice_plan.width;
            q->vid_height = q->slice_plan.height;
        }
        q->total_segs = q->slice_plan.seg_count;
        q->state = ST_FETCH_SEG0;
        set_status(q, "Buffering...");
        start_segment_fetch(q, 0);
        return;
    }

    /* PM_SLICE_DASH probe */
    if (!q->probe_video_phase) {
        if (!au_mp4_parse_sidx((const uint8_t *)q->probe_buf.data, q->probe_buf.len, &q->a_sidx) ||
            q->a_sidx.init_end == 0 || q->a_sidx.init_end > q->probe_buf.len) {
            start_full_ram_download(q);
            return;
        }
        au_buf_clear(&q->a_init);
        au_buf_append(&q->a_init, q->probe_buf.data, (size_t)q->a_sidx.init_end);

        if (q->two_track) {
            q->probe_video_phase = true;
            au_buf_clear(&q->probe_buf);
            q->track_written = 0;
            q->chunk_start = 0;
            q->req_base = 0;
            q->req_end = QT_DASH_PROBE_BYTES;
            start_http_range(q, q->video_url, 0, QT_DASH_PROBE_BYTES);
            return;
        }
    } else {
        if (!au_mp4_parse_sidx((const uint8_t *)q->probe_buf.data, q->probe_buf.len, &q->v_sidx) ||
            q->v_sidx.init_end == 0 || q->v_sidx.init_end > q->probe_buf.len) {
            start_full_ram_download(q);
            return;
        }
        au_buf_clear(&q->v_init);
        au_buf_append(&q->v_init, q->probe_buf.data, (size_t)q->v_sidx.init_end);
    }

    if (!plan_dash_groups(q)) {
        start_full_ram_download(q);
        return;
    }
    q->total_segs = q->dash_group_count;
    q->state = ST_FETCH_SEG0;
    set_status(q, "Buffering...");
    start_segment_fetch(q, 0);
}

static void commit_built_segment(QtStream *q, const uint8_t *moov, size_t moov_len)
{
    uint64_t total_len = 0;
    if (!finalize_dl_handle_with_moov(q, moov, moov_len, &total_len)) {
        set_error(q, "Not enough RAM to finalize movie.");
        return;
    }
    Handle h = q->dl_hdl;
    q->dl_hdl = NULL;
    q->dl_cap = 0;
    q->dl_mdat_written = 0;

    QtRamMovie rm;
    OSErr err = noErr;
    if (!open_ram_movie(h, total_len, &rm, &err)) {
        DisposeHandle(h);
        char msg[96];
        snprintf(msg, sizeof msg, "QuickTime error %d", (int)err);
        set_error(q, msg);
        return;
    }

    int seg_idx = (q->mode == PM_FULL_RAM) ? 0 : q->fetch_seg_idx;
    q->fetch_seg_idx = -1;

    if (q->state == ST_FETCH_FULL || q->state == ST_FETCH_SEG0 || q->state == ST_WAIT_NEXT_SEG) {
        activate_ram_movie(q, &rm, seg_idx);
    } else {
        /* Background prefetch completed while cur_rm is still playing! */
        if (!q->next_rm.movie && seg_idx == q->cur_seg_idx + 1) {
            q->next_rm = rm;
            if (q->cur_seg_idx + 2 < q->total_segs && !q->next2_rm.movie && !q->xfer)
                start_segment_fetch(q, q->cur_seg_idx + 2);
        } else {
            dispose_ram_movie(&q->next2_rm);
            q->next2_rm = rm;
        }
    }
}

static void finish_phase(QtStream *q)
{
    if (q->state == ST_INIT_PROBE) {
        finish_probe(q);
        return;
    }

    /* 1. Progressive MP4 segment ready */
    if (q->mode == PM_PROXY_AUDIO) {
        AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
        if (st != AU_MP4_HAVE_MOOV) {
            au_mp4_scan_free(&q->scan);
            set_error(q, q->scan.error[0] ? q->scan.error : "Could not index audio stream.");
            return;
        }
        char route_url[96] = {0};
        if (!local_proxy_route_url(q->proxy, 1, route_url, sizeof route_url)) {
            au_mp4_scan_free(&q->scan);
            set_error(q, "Local stream proxy unavailable.");
            return;
        }
        local_proxy_set_stream(q->proxy, 1, q->audio_url, q->stream_ua, "audio/mp4", q->track_total);
        size_t mlen = 0;
        uint8_t *moov = au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, route_url,
                                             &mlen, NULL);
        au_mp4_scan_free(&q->scan);
        if (!moov || mlen < 16) {
            au_free(moov);
            set_error(q, "Could not build QuickTime index.");
            return;
        }
        Handle h = NewHandle((Size)mlen);
        if (!h) {
            au_free(moov);
            set_error(q, "Out of memory.");
            return;
        }
        HLock(h);
        memcpy(*h, moov, mlen);
        HUnlock(h);
        au_free(moov);

        QtMovie movie = NULL;
        Boolean changed = false;
        OSErr err = noErr;
        if (QT.NewMovieFromHandle)
            err = QT.NewMovieFromHandle(&movie, h, (short)(kQtNewMovieActive | kQtNewMovieAsyncOK), &changed);
        else
            err = paramErr;
        DisposeHandle(h);
        if (err != noErr || !movie) {
            char msg[96];
            snprintf(msg, sizeof msg, "QuickTime error %d", (int)err);
            set_error(q, msg);
            return;
        }
        q->cur_rm.movie = movie;
        q->state = ST_PLAYING;
        if (!attach_controller_to_window(q, q->win, true)) {
            QT.DisposeMovie(movie);
            q->cur_rm.movie = NULL;
            set_error(q, "Could not create QuickTime player.");
            return;
        }
        set_status(q, "Streaming M4A");
        return;
    }

    if (q->mode == PM_SLICE_PROG) {
        size_t mlen = 0;
        uint8_t *moov = au_mp4_slice_build_moov(&q->slice_plan, q->fetch_seg_idx, &mlen);
        if (!moov || mlen < 16) {
            au_free(moov);
            set_error(q, "Could not build segment index.");
            return;
        }
        commit_built_segment(q, moov, mlen);
        au_free(moov);
        return;
    }

    /* 2. Full RAM or DASH segment (uses au_mp4_scan_eof) */
    AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
    if (st != AU_MP4_HAVE_MOOV) {
        set_error(q, q->scan.error[0] ? q->scan.error : "Could not index stream.");
        return;
    }

    if (q->two_track && !q->fetch_second_phase) {
        size_t a_len = 0;
        uint8_t *a_moov = au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len,
                                                AU_MP4_SELF_MOV_HDR_LEN, &a_len, NULL);
        au_mp4_scan_free(&q->scan);
        if (!a_moov || a_len < 16) {
            au_free(a_moov);
            set_error(q, "Could not build audio index.");
            return;
        }

        /* Trim audio window in 2-track DASH segment mode for exact A/V sync */
        if (q->mode == PM_SLICE_DASH && q->fetch_seg_idx >= 0 && q->fetch_seg_idx < q->dash_group_count) {
            const DashSegGroup *g = &q->dash_groups[q->fetch_seg_idx];
            if (g->a_trim_ms > 0 || g->a_dur_ms > 0) {
                size_t tl = 0;
                uint8_t *trimmed = au_mp4_trim_audio_moov(a_moov, a_len, g->a_trim_ms, g->a_dur_ms, &tl);
                if (trimmed && tl >= 16) {
                    au_free(a_moov);
                    a_moov = trimmed;
                    a_len = tl;
                }
            }
        }

        q->audio_self_moov = a_moov;
        q->audio_self_moov_len = a_len;
        q->dl_audio_bytes = q->dl_mdat_written;
        q->fetch_second_phase = true;
        q->track_written = 0;
        q->chunk_start = 0;
        q->status_kb = 0;
        q->no_range = false;

        if (q->mode == PM_SLICE_DASH) {
            const DashSegGroup *g = &q->dash_groups[q->fetch_seg_idx];
            uint64_t v_off = q->v_sidx.segs[g->v_s0].offset;
            uint64_t v_end = q->v_sidx.segs[g->v_s1 - 1].offset + q->v_sidx.segs[g->v_s1 - 1].size;
            uint64_t v_bytes = v_end - v_off;
            au_mp4_scan_init(&q->scan, 0);
            q->scan.sequential_mode = true;
            q->scan.total_size = (uint64_t)q->v_init.len + v_bytes;
            append_dl_bytes(q, q->v_init.data, q->v_init.len, QT_MAX_SEG_RAM);
            au_mp4_scan_feed(&q->scan, (const uint8_t *)q->v_init.data, q->v_init.len);
            q->req_base = v_off;
            q->req_end = v_end;
            q->track_total = v_bytes;
            start_http_range(q, q->video_url, v_off, QT_CHUNK_BYTES);
        } else {
            q->req_base = 0;
            q->req_end = 0;
            q->track_total = q->video_expected;
            au_mp4_scan_init(&q->scan, 0);
            q->scan.sequential_mode = true;
            q->scan.total_size = q->track_total;
            set_status(q, "Loading video to RAM...");
            start_http_range(q, q->video_url, 0, QT_CHUNK_BYTES);
        }
        return;
    }

    uint64_t base_off = AU_MP4_SELF_MOV_HDR_LEN + (q->two_track ? q->dl_audio_bytes : 0);
    AuMp4RefInfo rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    size_t self_len = 0;
    uint8_t *self_moov =
        au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, base_off, &self_len, &rinfo);
    au_mp4_scan_free(&q->scan);
    if (!self_moov || self_len < 16) {
        au_free(self_moov);
        set_error(q, "Could not build QuickTime index.");
        return;
    }
    if (rinfo.width > 0 && rinfo.height > 0) {
        q->vid_width = rinfo.width;
        q->vid_height = rinfo.height;
    }

    uint8_t *final_moov = self_moov;
    size_t final_len = self_len;
    if (q->two_track && q->audio_self_moov) {
        size_t ml = 0;
        uint8_t *merged = au_mp4_merge_two_moovs(self_moov, self_len, q->audio_self_moov, q->audio_self_moov_len, &ml);
        au_free(self_moov);
        au_free(q->audio_self_moov);
        q->audio_self_moov = NULL;
        q->audio_self_moov_len = 0;
        if (!merged || ml < 16) {
            au_free(merged);
            set_error(q, "Could not combine video and audio.");
            return;
        }
        final_moov = merged;
        final_len = ml;
    }

    if (q->want_video) {
        size_t rl = 0;
        uint8_t *reord = au_mp4_apply_avc_reorder(final_moov, final_len, &rl);
        if (reord && rl >= 16) {
            au_free(final_moov);
            final_moov = reord;
            final_len = rl;
        }
    }

    commit_built_segment(q, final_moov, final_len);
    au_free(final_moov);
}

/* ---- Public API ---- */

QtStream *qt_stream_new(WindowPtr win, AuNet *net, LocalProxy *proxy)
{
    QtStream *q = au_calloc(sizeof *q);
    q->win = win;
    q->net = net;
    q->proxy = proxy;
    q->fetch_seg_idx = -1;
    return q;
}

void qt_stream_stop(QtStream *q)
{
    if (!q)
        return;
    if (q->xfer) {
        au_http_cancel(q->xfer);
        q->xfer = NULL;
    }
    if (q->proxy)
        local_proxy_clear(q->proxy);
    au_mp4_scan_free(&q->scan);
    au_free(q->audio_url);
    q->audio_url = NULL;
    au_free(q->video_url);
    q->video_url = NULL;
    au_free(q->audio_self_moov);
    q->audio_self_moov = NULL;
    q->audio_self_moov_len = 0;
    clear_stream_plans(q);
    free_dl_handle(q);

    WindowPtr aw = active_qt_win(q);
    if (q->mc || q->cur_rm.movie || q->next_rm.movie) {
        GrafPtr saved;
        GetPort(&saved);
        if (aw)
            SetPort((GrafPtr)aw);
        if (q->mc) {
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
        }
        dispose_ram_movie(&q->cur_rm);
        dispose_ram_movie(&q->next_rm);
        dispose_ram_movie(&q->next2_rm);
        SetPort(saved);
    }
    close_fs_win(q);

    q->state = ST_IDLE;
    q->want_video = false;
    q->want_fullscreen = false;
    q->buffer_full_ram = false;
    q->two_track = false;
    q->vid_width = 0;
    q->vid_height = 0;
    q->audio_expected = 0;
    q->video_expected = 0;
    q->total_segs = 0;
    q->cur_seg_idx = 0;
    q->fetch_seg_idx = -1;
    q->fetch_second_phase = false;
    q->probe_video_phase = false;
    q->track_written = 0;
    q->track_total = 0;
    q->chunk_start = 0;
    q->status_kb = 0;
    q->range_jumps = 0;
    q->pending_range_jump = false;
    q->pending_next_chunk = false;
    q->pending_phase_done = false;
    q->pending_fail = false;
    q->mc_visible = false;
    q->movie_finished = false;
    q->finished_reported = false;
    q->stream_ua[0] = 0;
    q->status_msg[0] = 0;
    q->err_msg[0] = 0;
    inval_rect(q);
}

void qt_stream_free(QtStream *q)
{
    if (!q)
        return;
    qt_stream_stop(q);
    au_free(q);
}

bool qt_stream_play(QtStream *q, const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen,
                    bool buffer_full_ram, const Rect *player_rect)
{
    if (!q || !info || !player_rect)
        return false;
    qt_stream_stop(q);
    q->rect = *player_rect;

    if (!QT.ok) {
        set_error(q, "QuickTime 6 not found.");
        return false;
    }

    const YtVideoFmt *vf = want_video ? yt_media_pick_video(info, target_res) : NULL;
    const char *vurl = vf ? vf->url : (want_video ? info->video_url : NULL);
    uint64_t vlen = vf ? vf->len : info->video_len;
    bool vmuxed = vf ? vf->is_muxed : info->video_is_muxed;
    const char *vlabel = vf ? vf->label : info->video_label;
    int vw = vf ? vf->width : 0;
    int vh = vf ? vf->height : 0;

    bool use_video = want_video && vurl && vurl[0];
    if (!use_video && (!info->audio_url || !info->audio_url[0])) {
        set_error(q, "No playable stream found.");
        return false;
    }

    q->want_video = use_video;
    q->want_fullscreen = use_video && fullscreen;
    q->buffer_full_ram = buffer_full_ram;
    q->two_track = use_video && !vmuxed && info->audio_url && info->audio_url[0];
    q->vid_width = vw;
    q->vid_height = vh;
    if (info->audio_url)
        q->audio_url = au_strndup(info->audio_url, strlen(info->audio_url));
    q->audio_expected = info->audio_len;
    if (vurl)
        q->video_url = au_strndup(vurl, strlen(vurl));
    q->video_expected = vlen;
    snprintf(q->video_label, sizeof q->video_label, "%s", vlabel ? vlabel : "");
    snprintf(q->stream_ua, sizeof q->stream_ua, "%s", info->stream_ua[0] ? info->stream_ua : YT_IOS_UA);

    if (buffer_full_ram) {
        start_full_ram_download(q);
        return true;
    }

    /* Default Quiet Stream: probe tiny moov (itag 18) or tiny 16 KB sidx (DASH) */
    q->state = ST_INIT_PROBE;
    q->no_range = false;
    q->track_written = 0;
    q->chunk_start = 0;
    q->range_jumps = 0;
    q->net_retries = 0;
    q->probe_video_phase = false;
    set_status(q, "Connecting...");

    if (use_video && vmuxed) {
        q->mode = PM_SLICE_PROG;
        q->req_base = 0;
        q->req_end = 0;
        au_mp4_scan_init(&q->scan, 0);
        q->scan.sequential_mode = false;
        q->scan.total_size = q->video_expected;
        start_http_range(q, q->video_url, 0, QT_PROG_PROBE_BYTES);
    } else if (!use_video) {
        if (!local_proxy_ready(q->proxy)) {
            set_error(q, "Local stream proxy not ready.");
            return false;
        }
        local_proxy_begin_session(q->proxy);
        q->mode = PM_PROXY_AUDIO;
        q->req_base = 0;
        q->req_end = 0;
        au_mp4_scan_init(&q->scan, 0);
        q->scan.sequential_mode = false;
        q->scan.total_size = q->audio_expected;
        set_status(q, "Starting audio stream...");
        start_http_range(q, q->audio_url, 0, QT_PROG_PROBE_BYTES);
    } else {
        q->mode = PM_SLICE_DASH;
        au_buf_clear(&q->probe_buf);
        q->req_base = 0;
        q->req_end = QT_DASH_PROBE_BYTES;
        start_http_range(q, q->audio_url, 0, QT_DASH_PROBE_BYTES);
    }
    return true;
}

void qt_stream_set_rect(QtStream *q, const Rect *player_rect)
{
    if (!q || !player_rect)
        return;
    q->rect = *player_rect;
    if (q->state == ST_PLAYING && q->mc && !q->fs_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        q->mc_rect = compute_fitted_mc_rect(q, &q->rect);
        QT.MCSetControllerBoundsRect(q->mc, &q->mc_rect);
        SetPort(saved);
    }
}

void qt_stream_idle(QtStream *q)
{
    if (!q || q->state == ST_IDLE)
        return;

    /* Always service QuickTime FIRST so video/audio playback never drops frames */
    if (q->state == ST_PLAYING && q->mc) {
        WindowPtr aw = active_qt_win(q);
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)aw);
        /* MCIdle already tasks the movie — do not also call MoviesTask(movie, 0). */
        QT.MCIdle(q->mc);
        bool done = false;
        unsigned long now = TickCount();
        if (q->cur_rm.movie && QT.IsMovieDone && (now - q->last_done_tick) >= 15UL) {
            q->last_done_tick = now;
            done = QT.IsMovieDone(q->cur_rm.movie);
        }
        SetPort(saved);

        if (done) {
            if (q->mode != PM_FULL_RAM && q->cur_seg_idx + 1 < q->total_segs) {
                if (q->next_rm.movie) {
                    QtRamMovie ready = q->next_rm;
                    q->next_rm = q->next2_rm;
                    memset(&q->next2_rm, 0, sizeof q->next2_rm);
                    activate_ram_movie(q, &ready, q->cur_seg_idx + 1);
                } else {
                    q->state = ST_WAIT_NEXT_SEG;
                    set_status(q, "Buffering next segment...");
                    if (!q->xfer)
                        start_segment_fetch(q, q->cur_seg_idx + 1);
                }
                return;
            }
            if (!q->finished_reported)
                q->movie_finished = true;
        }
    }

    if (q->pending_fail) {
        char msg[160];
        q->pending_fail = false;
        snprintf(msg, sizeof msg, "%s", q->err_msg[0] ? q->err_msg : "Stream error.");
        set_error(q, msg);
        return;
    }
    if (q->pending_range_jump) {
        uint64_t off = q->pending_range_off;
        q->pending_range_jump = false;
        q->range_jumps++;
        if (q->range_jumps > 24) {
            start_full_ram_download(q);
            return;
        }
        au_mp4_scan_seek(&q->scan, off);
        start_http_range(q, (q->mode == PM_PROXY_AUDIO) ? q->audio_url : q->video_url, off, QT_PROG_PROBE_BYTES);
        return;
    }
    if (q->pending_next_chunk) {
        q->pending_next_chunk = false;
        if (q->state == ST_INIT_PROBE) {
            start_http_range(q, (q->mode == PM_PROXY_AUDIO) ? q->audio_url : q->video_url, q->scan.pos,
                             QT_PROG_PROBE_BYTES);
        } else {
            const char *url = (q->fetch_second_phase || (q->want_video && !q->two_track)) ? q->video_url : q->audio_url;
            start_http_range(q, url, q->req_base + q->track_written, QT_CHUNK_BYTES);
        }
        return;
    }
    if (q->pending_phase_done) {
        q->pending_phase_done = false;
        finish_phase(q);
        return;
    }
}

void qt_stream_draw(QtStream *q)
{
    if (!q || !q->win)
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)q->win);

    RGBColor bg = {0x1414, 0x1414, 0x1818};
    RGBColor br = {0x5555, 0x5555, 0x5A5A};
    RGBColor fg = {0xF0F0, 0xF0F0, 0xF0F0};
    RGBColor acc = {0x3333, 0x7777, 0xCCCC};

    RGBBackColor(&bg);
    EraseRect(&q->rect);
    RGBForeColor(&br);
    FrameRect(&q->rect);

    if (q->state == ST_PLAYING && q->fs_win) {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        Str255 ps;
        to_pstr("Fullscreen - Esc or Cmd+F to return.", ps);
        short tw = StringWidth(ps);
        short cx = (short)((q->rect.left + q->rect.right - tw) / 2);
        MoveTo(cx < q->rect.left + 10 ? (short)(q->rect.left + 10) : cx,
               (short)((q->rect.top + q->rect.bottom) / 2));
        DrawString(ps);
    } else if (q->state == ST_PLAYING && q->mc && q->mc_visible) {
        if (!q->want_video) {
            RGBForeColor(&fg);
            TextFont(3);
            TextSize(10);
            TextFace(0);
            Str255 ps;
            to_pstr(q->status_msg[0] ? q->status_msg : "Streaming M4A", ps);
            MoveTo((short)(q->rect.left + 12), (short)(q->rect.top + 22));
            DrawString(ps);
        }
        QT.MCDraw(q->mc, q->win);
    } else {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        const char *msg = q->status_msg[0] ? q->status_msg : "Ready.";
        Str255 ps;
        to_pstr(msg, ps);
        short tw = StringWidth(ps);
        short cx = (short)((q->rect.left + q->rect.right - tw) / 2);
        short cy = (short)((q->rect.top + q->rect.bottom) / 2);
        if (cx < q->rect.left + 10)
            cx = (short)(q->rect.left + 10);
        MoveTo(cx, cy);
        DrawString(ps);

        if ((q->state == ST_FETCH_FULL || q->state == ST_FETCH_SEG0 || q->state == ST_WAIT_NEXT_SEG) &&
            q->track_total > 0) {
            Rect bar;
            bar.left = (short)(q->rect.left + 32);
            bar.right = (short)(q->rect.right - 32);
            bar.top = (short)(cy + 12);
            bar.bottom = (short)(cy + 24);
            RGBForeColor(&br);
            FrameRect(&bar);
            short bw = (short)(bar.right - bar.left - 2);
            uint64_t fill = (q->track_written * (uint64_t)bw) / q->track_total;
            if (fill > (uint64_t)bw)
                fill = (uint64_t)bw;
            if (fill > 0) {
                Rect inner = {bar.top + 1, bar.left + 1, bar.bottom - 1, (short)(bar.left + 1 + fill)};
                RGBForeColor(&acc);
                PaintRect(&inner);
            }
        }
    }

    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

void qt_stream_activate(QtStream *q, bool active)
{
    if (!q || q->state != ST_PLAYING || !q->mc || !QT.MCActivate)
        return;
    WindowPtr aw = active_qt_win(q);
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    QT.MCActivate(q->mc, aw, active ? true : false);
    SetPort(saved);
}

bool qt_stream_event(QtStream *q, const EventRecord *ev)
{
    if (!q || !ev)
        return false;

    if (q->fs_win) {
        if (ev->what == updateEvt && (WindowPtr)ev->message == q->fs_win) {
            BeginUpdate(q->fs_win);
            draw_fs_win(q);
            EndUpdate(q->fs_win);
            return true;
        }
        if (ev->what == activateEvt && (WindowPtr)ev->message == q->fs_win) {
            qt_stream_activate(q, (ev->modifiers & activeFlag) != 0);
            return true;
        }
        if (ev->what == keyDown || ev->what == autoKey) {
            unsigned char ch = (unsigned char)(ev->message & charCodeMask);
            if (ch == 0x1B || ((ev->modifiers & cmdKey) && (ch == 'f' || ch == 'F'))) {
                qt_stream_set_fullscreen(q, false);
                return true;
            }
            if ((ev->modifiers & cmdKey) == 0 && (ch == ' ' || ch == 0x1C || ch == 0x1D || ch == 0x1E || ch == 0x1F)) {
                GrafPtr saved;
                GetPort(&saved);
                SetPort((GrafPtr)q->fs_win);
                if (q->mc)
                    (void)QT.MCIsPlayerEvent(q->mc, ev);
                SetPort(saved);
                return true;
            }
        }
        if (ev->what == mouseDown) {
            WindowPtr hw = NULL;
            short part = FindWindow(ev->where, &hw);
            if (hw == q->fs_win && part == inContent) {
                GrafPtr saved;
                GetPort(&saved);
                SetPort((GrafPtr)q->fs_win);
                if (q->mc)
                    (void)QT.MCIsPlayerEvent(q->mc, ev);
                SetPort(saved);
                return true;
            }
        }
    }

    if (q->state != ST_PLAYING || !q->mc || !q->mc_visible)
        return false;

    if (ev->what == mouseDown && !q->fs_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)q->win);
        Point pt = ev->where;
        GlobalToLocal(&pt);
        if (!PtInRect(pt, &q->mc_rect)) {
            SetPort(saved);
            return false;
        }
        (void)QT.MCIsPlayerEvent(q->mc, ev);
        SetPort(saved);
        return true;
    }

    return false;
}

bool qt_stream_is_busy(const QtStream *q)
{
    return q && (q->state != ST_IDLE && q->state != ST_ERROR);
}

bool qt_stream_is_downloading(const QtStream *q)
{
    return q && (q->state == ST_INIT_PROBE || q->state == ST_FETCH_FULL || q->state == ST_FETCH_SEG0 ||
                 q->state == ST_WAIT_NEXT_SEG);
}

bool qt_stream_is_prebuffering(const QtStream *q)
{
    (void)q;
    return false;
}

bool qt_stream_is_playing(const QtStream *q) { return q && q->state == ST_PLAYING; }

bool qt_stream_consume_finished(QtStream *q)
{
    if (!q || !q->movie_finished || q->finished_reported)
        return false;
    q->movie_finished = false;
    q->finished_reported = true;
    return true;
}

bool qt_stream_can_save(const QtStream *q)
{
    return q && q->state == ST_PLAYING && q->mode == PM_FULL_RAM && q->cur_rm.mov_hdl != NULL;
}

const char *qt_stream_status(const QtStream *q) { return q ? q->status_msg : ""; }

void qt_stream_progress(const QtStream *q, uint32_t *done_kb, uint32_t *total_kb)
{
    if (done_kb)
        *done_kb = q ? (uint32_t)(q->track_written / 1024u) : 0;
    if (total_kb)
        *total_kb = q ? (uint32_t)(q->track_total / 1024u) : 0;
}

void qt_stream_save_mov(QtStream *q, const char *suggested_title)
{
    if (!qt_stream_can_save(q))
        return;

    char cname[32];
    size_t slen = 0;
    if (suggested_title && suggested_title[0]) {
        const char *p = suggested_title;
        while (*p && slen < 27) {
            unsigned char c = (unsigned char)*p++;
            if (c == ':' || c == '/' || c == '\\' || c < 32 || c > 126)
                c = '_';
            cname[slen++] = (char)c;
        }
    }
    if (slen == 0) {
        memcpy(cname, "Mac9Tube", 8);
        slen = 8;
    }
    memcpy(cname + slen, ".mov", 5);

    Str255 pname;
    to_pstr(cname, pname);
    StandardFileReply reply;
    memset(&reply, 0, sizeof reply);
    StandardPutFile((ConstStringPtr) "\pSave Movie As:", pname, &reply);
    if (!reply.sfGood)
        return;

    (void)FSpDelete(&reply.sfFile);
    OSErr err = FSpCreate(&reply.sfFile, 'TVOD', 'MooV', smSystemScript);
    short dref = 0;
    if (err == noErr)
        err = FSpOpenDF(&reply.sfFile, fsRdWrPerm, &dref);
    if (err == noErr) {
        HLock(q->cur_rm.mov_hdl);
        const uint8_t *p = (const uint8_t *)(*q->cur_rm.mov_hdl);
        uint64_t off = 0;
        while (off < q->cur_rm.mov_len) {
            uint64_t chunk = q->cur_rm.mov_len - off;
            if (chunk > 65536u)
                chunk = 65536u;
            long cnt = (long)chunk;
            err = FSWrite(dref, &cnt, p + off);
            if (err != noErr || cnt != (long)chunk) {
                if (err == noErr)
                    err = ioErr;
                break;
            }
            off += chunk;
        }
        HUnlock(q->cur_rm.mov_hdl);
    }
    if (dref)
        FSClose(dref);
    if (err != noErr) {
        FSpDelete(&reply.sfFile);
    } else {
        FlushVol(NULL, reply.sfFile.vRefNum);
    }

    Str255 p1, p2;
    if (err != noErr) {
        char msg[96];
        snprintf(msg, sizeof msg, "Could not save movie (error %d).", (int)err);
        to_pstr(msg, p1);
        ParamText(p1, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        StopAlert(132, NULL);
    } else {
        char body[128];
        snprintf(body, sizeof body, "Saved (%lu KB).", (unsigned long)(q->cur_rm.mov_len / 1024u));
        to_pstr("Movie Saved", p1);
        to_pstr(body, p2);
        ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        NoteAlert(137, NULL);
    }
}
