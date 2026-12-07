/* QuickTime 6 continuous Reference Movie streamer + native 'hndl' RAM player.
 * Zero hard drive writes in both modes. */
#include "qt_stream.h"

#include "core/core.h"
#include "media/mp4ref.h"

#include <stdio.h>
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

    if (!QT.EnterMovies || !QT.ExitMovies || !QT.NewMovieFromHandle || !QT.NewMovieFromDataRef || !QT.DisposeMovie ||
        !QT.SetMovieGWorld || !QT.NewMovieController || !QT.DisposeMovieController || !QT.MCIsPlayerEvent ||
        !QT.MCIdle || !QT.MCDraw || !QT.MCSetControllerBoundsRect || !QT.MCSetVisible)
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

/* ---- Player state ---- */

#define QT_MOOV_INIT_BYTES (128u * 1024u)
#define QT_MOOV_JUMP_BYTES (16u * 1024u)
#define QT_RAM_CHUNK_BYTES (512u * 1024u)
#define QT_VID_PREBUF_BYTES (512u * 1024u)
#define QT_MAX_RAM_BYTES (48u * 1024u * 1024u)

typedef enum { ST_IDLE = 0, ST_FETCH_AUDIO, ST_FETCH_VIDEO, ST_PLAYING, ST_ERROR } StreamState;

struct QtStream {
    WindowPtr win;
    WindowPtr fs_win;
    AuNet *net;
    LocalProxy *proxy;
    StreamState state;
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

    /* Active HTTP transfer */
    AuHttpTransfer *xfer;
    bool expect_range;
    bool no_range;
    uint64_t track_written;
    uint64_t track_total;
    uint64_t chunk_start;
    uint64_t status_kb;
    int range_jumps;

    /* Pre-allocated RAM .mov handle (used ONLY when buffer_full_ram == true) */
    Handle ram_hdl;
    uint64_t ram_cap;
    uint64_t ram_mdat_written;
    uint64_t ram_audio_bytes;
    uint64_t ram_mov_len;
    Handle ram_dref_hdl;

    /* Track 1 (audio) saved moov when muxing 2-track video+audio */
    uint8_t *audio_saved_moov;
    size_t audio_saved_moov_len;

    /* MP4/DASH box scanner */
    AuMp4MoovScan scan;

    /* Deferred transitions fired from qt_stream_idle() */
    bool pending_range_jump;
    uint64_t pending_range_off;
    bool pending_next_chunk;
    bool pending_track_done;
    bool pending_fail;
    char err_msg[160];
    char status_msg[160];

    /* QuickTime objects */
    QtMovie movie;
    QtMC mc;
    bool mc_visible;
    bool auto_started;
    bool movie_finished;
    bool finished_reported;
    unsigned long play_open_tick;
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

static Handle alloc_ram_handle(size_t bytes)
{
    OSErr err = noErr;
    Handle h = TempNewHandle((Size)bytes, &err);
    if (h && err == noErr)
        return h;
    return NewHandle((Size)bytes);
}

static void free_ram_mov(QtStream *q)
{
    if (q->ram_dref_hdl) {
        DisposeHandle(q->ram_dref_hdl);
        q->ram_dref_hdl = NULL;
    }
    if (q->ram_hdl) {
        DisposeHandle(q->ram_hdl);
        q->ram_hdl = NULL;
    }
    q->ram_cap = 0;
    q->ram_mdat_written = 0;
    q->ram_audio_bytes = 0;
    q->ram_mov_len = 0;
}

static bool init_ram_mov(QtStream *q, uint64_t expected_bytes)
{
    free_ram_mov(q);
    uint64_t slack = 256u * 1024u;
    uint64_t cap = AU_MP4_SELF_MOV_HDR_LEN + expected_bytes + slack;
    if (expected_bytes == 0)
        cap = 4u * 1024u * 1024u;
    if (cap > QT_MAX_RAM_BYTES)
        cap = QT_MAX_RAM_BYTES;
    Handle h = alloc_ram_handle((size_t)cap);
    if (!h)
        return false;
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, 0);
    HLock(h);
    memcpy(*h, hdr, sizeof hdr);
    HUnlock(h);
    q->ram_hdl = h;
    q->ram_cap = cap;
    return true;
}

static bool append_ram_mov(QtStream *q, const void *data, size_t len)
{
    if (!q->ram_hdl || len == 0)
        return true;
    uint64_t need = AU_MP4_SELF_MOV_HDR_LEN + q->ram_mdat_written + (uint64_t)len;
    if (need > QT_MAX_RAM_BYTES)
        return false;
    if (need > q->ram_cap) {
        uint64_t step = 2u * 1024u * 1024u;
        uint64_t ncap = q->ram_cap + step;
        if (ncap < need)
            ncap = need + (256u * 1024u);
        if (ncap > QT_MAX_RAM_BYTES)
            ncap = QT_MAX_RAM_BYTES;
        SetHandleSize(q->ram_hdl, (Size)ncap);
        if (MemError() != noErr) {
            SetHandleSize(q->ram_hdl, (Size)need);
            if (MemError() != noErr)
                return false;
            ncap = need;
        }
        q->ram_cap = ncap;
    }
    HLock(q->ram_hdl);
    memcpy((uint8_t *)(*q->ram_hdl) + AU_MP4_SELF_MOV_HDR_LEN + q->ram_mdat_written, data, len);
    HUnlock(q->ram_hdl);
    q->ram_mdat_written += (uint64_t)len;
    return true;
}

static void close_fs_win(QtStream *q)
{
    if (!q || !q->fs_win)
        return;
    WindowPtr w = q->fs_win;
    q->fs_win = NULL;
    DisposeWindow(w);
    if (q->win) {
        SelectWindow(q->win);
        inval_rect(q);
    }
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
    au_free(q->audio_saved_moov);
    q->audio_saved_moov = NULL;
    q->audio_saved_moov_len = 0;

    WindowPtr aw = active_qt_win(q);
    if (q->mc || q->movie) {
        GrafPtr saved;
        GetPort(&saved);
        if (aw)
            SetPort((GrafPtr)aw);
        if (q->movie && QT.StopMovie)
            QT.StopMovie(q->movie);
        if (q->mc) {
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
        }
        if (q->movie) {
            QT.DisposeMovie(q->movie);
            q->movie = NULL;
        }
        SetPort(saved);
    }
    close_fs_win(q);
    free_ram_mov(q);
    q->pending_range_jump = false;
    q->pending_next_chunk = false;
    q->pending_track_done = false;
    q->pending_fail = false;
    q->state = ST_ERROR;
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "Playback error.");
    inval_rect(q);
}

static void start_track_request(QtStream *q, uint64_t offset, uint64_t max_bytes);

static void cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer)
        return;

    if (q->expect_range && r->status == 416 && q->track_written > 0) {
        q->xfer = NULL;
        au_http_cancel(t);
        q->pending_track_done = true;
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
    uint64_t tot = local_proxy_parse_content_range(cr);
    if (tot > 0) {
        q->track_total = tot;
        q->scan.total_size = tot;
    } else if (r->status == 200 && r->content_length > 0) {
        q->track_total = (uint64_t)r->content_length;
        q->scan.total_size = q->track_total;
    }

    if (q->state == ST_FETCH_VIDEO && q->track_total > 0)
        q->video_expected = q->track_total;
    else if (q->state == ST_FETCH_AUDIO && q->track_total > 0)
        q->audio_expected = q->track_total;

    if (q->expect_range && r->status == 200) {
        q->no_range = true;
        q->expect_range = false;
        if (q->buffer_full_ram) {
            q->ram_mdat_written = (q->state == ST_FETCH_VIDEO && q->two_track) ? q->ram_audio_bytes : 0;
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
    if (!q || t != q->xfer || q->pending_fail || q->pending_track_done || q->pending_range_jump || len == 0)
        return;

    if (q->buffer_full_ram && !append_ram_mov(q, data, len)) {
        snprintf(q->err_msg, sizeof q->err_msg, "Not enough RAM - disable Download Full Video");
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    AuMp4ScanStatus st = au_mp4_scan_feed(&q->scan, (const uint8_t *)data, len);
    q->track_written += (uint64_t)len;

    if (st == AU_MP4_ERROR) {
        snprintf(q->err_msg, sizeof q->err_msg, "%s", q->scan.error[0] ? q->scan.error : "Invalid MP4 stream.");
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    if (!q->buffer_full_ram) {
        if (st == AU_MP4_HAVE_MOOV) {
            q->pending_track_done = true;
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
        if (q->range_jumps > 0 && (q->range_jumps % 4) == 0) {
            char msg[96];
            snprintf(msg, sizeof msg, "Indexing stream (%d)...", q->range_jumps);
            set_status(q, msg);
        }
        return;
    }

    uint64_t kb = q->track_written / 1024u;
    if (kb >= q->status_kb + 64u) {
        q->status_kb = kb;
        char msg[128];
        const char *what = (q->state == ST_FETCH_VIDEO) ? (q->video_label[0] ? q->video_label : "Video") : "Audio";
        if (q->track_total > 0)
            snprintf(msg, sizeof msg, "Loading %s to RAM (%lu / %lu KB)...", what, (unsigned long)kb,
                     (unsigned long)(q->track_total / 1024u));
        else
            snprintf(msg, sizeof msg, "Loading %s to RAM (%lu KB)...", what, (unsigned long)kb);
        set_status(q, msg);
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer)
        return;
    q->xfer = NULL;
    if (q->pending_fail || q->pending_track_done || q->pending_range_jump)
        return;
    if (err != AU_NET_OK) {
        snprintf(q->err_msg, sizeof q->err_msg, "Network error: %s", au_net_error_name(err));
        q->pending_fail = true;
        return;
    }

    if (!q->buffer_full_ram) {
        if (q->track_total == 0 || q->scan.pos < q->track_total) {
            if (q->track_written > q->chunk_start) {
                q->pending_next_chunk = true;
                return;
            }
        }
        q->pending_track_done = true;
        return;
    }

    if (!q->no_range && q->track_written > q->chunk_start &&
        (q->track_total == 0 || q->track_written < q->track_total)) {
        uint64_t got = q->track_written - q->chunk_start;
        if (q->track_total > 0 || got >= (uint64_t)QT_RAM_CHUNK_BYTES) {
            q->pending_next_chunk = true;
            return;
        }
    }
    q->pending_track_done = true;
}

static void start_track_request(QtStream *q, uint64_t offset, uint64_t max_bytes)
{
    const char *url = (q->state == ST_FETCH_VIDEO) ? q->video_url : q->audio_url;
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
        if (q->track_total > 0 && end >= q->track_total)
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
    short ctrl_h = 16;
    short pad = q->fs_win ? 8 : 2;
    short avail_w = (short)((container->right - container->left) - pad * 2);
    short avail_h = (short)((container->bottom - container->top) - pad * 2 - ctrl_h);
    if (avail_w < 64)
        avail_w = 64;
    if (avail_h < 48)
        avail_h = 48;

    /* Use 1:1 native pixel size whenever the video fits inside the view
     * (both windowed and fullscreen) so QuickTime blits directly without
     * expensive CPU CopyBits scaling. */
    long fit_w, fit_h;
    if (vw <= avail_w && vh <= avail_h) {
        fit_w = vw;
        fit_h = vh;
    } else {
        fit_w = avail_w;
        fit_h = (fit_w * vh) / vw;
        if (fit_h > avail_h) {
            fit_h = avail_h;
            fit_w = (fit_h * vw) / vh;
        }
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
    RGBColor hint = {0x7070, 0x7070, 0x7070};
    RGBBackColor(&black);
    EraseRect(&bounds);
    if (q->mc_rect.top > bounds.top + 18) {
        RGBForeColor(&hint);
        TextFont(3);
        TextSize(9);
        TextFace(0);
        MoveTo((short)(bounds.left + 10), (short)(bounds.top + 14));
        DrawString((ConstStr255Param) "\pEsc or Cmd+F to exit fullscreen");
    }
    if (q->state == ST_PLAYING && q->mc && q->mc_visible)
        QT.MCDraw(q->mc, q->fs_win);
    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

static bool video_prebuf_ready(const QtStream *q)
{
    if (!q || q->buffer_full_ram || !q->want_video || !q->proxy)
        return true;
    size_t have = local_proxy_cached_bytes(q->proxy, 0);
    if (have >= QT_VID_PREBUF_BYTES)
        return true;
    if (q->video_expected > 0 && (uint64_t)have >= q->video_expected)
        return true;
    if ((TickCount() - q->play_open_tick) >= 360UL)
        return true;
    return false;
}

static bool attach_controller_to_window(QtStream *q, WindowPtr target, bool try_play)
{
    if (!q || !q->movie || !target)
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
    QT.SetMovieGWorld(q->movie, (CGrafPtr)target, NULL);
    QtMC mc = QT.NewMovieController(q->movie, &q->mc_rect, kQtMcTopLeftMovie | kQtMcScaleMovieToFit);
    if (!mc) {
        SetPort(saved);
        return false;
    }

    q->mc = mc;
    q->mc_visible = true;
    QT.MCSetControllerBoundsRect(q->mc, &q->mc_rect);
    QT.MCSetVisible(q->mc, true);
    if (try_play && QT.MCDoAction && video_prebuf_ready(q)) {
        long ls = QT.GetMovieLoadState ? QT.GetMovieLoadState(q->movie) : kQtLoadStatePlayable;
        if (ls >= kQtLoadStatePlayable) {
            QT.MCDoAction(q->mc, kQtMcActionPlay, (void *)0x00010000L);
            q->auto_started = true;
        }
    }
    if (target == q->fs_win)
        draw_fs_win(q);
    else
        QT.MCDraw(q->mc, target);
    SetPort(saved);
    return true;
}

void qt_stream_set_fullscreen(QtStream *q, bool on)
{
    if (!q || !q->want_video || q->state != ST_PLAYING || !q->movie)
        return;
    bool cur = (q->fs_win != NULL);
    if (on == cur)
        return;

    if (on) {
        Rect sr = qd.screenBits.bounds;
        Rect fr = {(short)(sr.top + 20), sr.left, sr.bottom, sr.right};
        WindowPtr fw = NewCWindow(NULL, &fr, (ConstStr255Param) "\pMac9Tube Fullscreen", true, kPlainDBoxProc,
                                  (WindowPtr)-1, false, 0);
        if (!fw)
            return;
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

/* ---- Movie open (RAM 'hndl' OR Async Reference Movie over 127.0.0.1) ---- */

static bool open_final_movie(QtStream *q, const uint8_t *moov, size_t moov_len)
{
    if (!moov || moov_len < 16)
        return false;

    QtMovie movie = NULL;
    OSErr err = noErr;

    if (q->buffer_full_ram) {
        uint64_t total = AU_MP4_SELF_MOV_HDR_LEN + q->ram_mdat_written + (uint64_t)moov_len;
        if (total > q->ram_cap) {
            SetHandleSize(q->ram_hdl, (Size)total);
            if (MemError() != noErr) {
                set_error(q, "Out of RAM.");
                return false;
            }
            q->ram_cap = total;
        }
        uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
        au_mp4_write_self_mov_hdr(hdr, (uint32_t)q->ram_mdat_written);
        HLock(q->ram_hdl);
        memcpy(*q->ram_hdl, hdr, sizeof hdr);
        memcpy((uint8_t *)(*q->ram_hdl) + AU_MP4_SELF_MOV_HDR_LEN + q->ram_mdat_written, moov, moov_len);
        HUnlock(q->ram_hdl);
        SetHandleSize(q->ram_hdl, (Size)total);
        q->ram_mov_len = total;

        Handle dref = NewHandle((Size)sizeof(Handle));
        if (!dref) {
            set_error(q, "Out of memory.");
            return false;
        }
        HLock(dref);
        *(Handle *)(*dref) = q->ram_hdl;
        HUnlock(dref);
        q->ram_dref_hdl = dref;

        short res_id = kQtMovieInDataForkResID;
        err = QT.NewMovieFromDataRef(&movie, (short)kQtNewMovieActive, &res_id, dref, kQtHandleDataHandlerSubType);
        if (err != noErr || !movie) {
            movie = NULL;
            res_id = 0;
            err = QT.NewMovieFromDataRef(&movie, (short)kQtNewMovieActive, &res_id, dref, kQtHandleDataHandlerSubType);
            if (err != noErr)
                movie = NULL;
        }
    } else {
        Handle h = alloc_ram_handle(moov_len);
        if (!h) {
            set_error(q, "Out of memory.");
            return false;
        }
        HLock(h);
        memcpy(*h, moov, moov_len);
        HUnlock(h);
        Boolean changed = false;
        short flags = (short)(kQtNewMovieActive | kQtNewMovieAsyncOK);
        err = QT.NewMovieFromHandle(&movie, h, flags, &changed);
        DisposeHandle(h);
        if (err != noErr)
            movie = NULL;
    }

    if (!movie) {
        char msg[96];
        snprintf(msg, sizeof msg, "QuickTime error %d", (int)err);
        set_error(q, msg);
        return false;
    }

    q->movie = movie;
    q->state = ST_PLAYING;
    q->auto_started = false;
    q->play_open_tick = TickCount();

    WindowPtr target = q->win;
    if (q->want_video && q->want_fullscreen) {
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

    if (!attach_controller_to_window(q, target, true)) {
        close_fs_win(q);
        QT.DisposeMovie(movie);
        q->movie = NULL;
        set_error(q, "Could not create QuickTime player.");
        return false;
    }

    char msg[128];
    if (q->buffer_full_ram) {
        unsigned long kb = (unsigned long)(q->ram_mov_len / 1024u);
        if (q->want_video)
            snprintf(msg, sizeof msg, "Playing %s (%lu KB RAM)", q->video_label[0] ? q->video_label : "MP4", kb);
        else
            snprintf(msg, sizeof msg, "Playing M4A (%lu KB RAM)", kb);
    } else {
        if (q->want_video)
            snprintf(msg, sizeof msg, "Streaming %s", q->video_label[0] ? q->video_label : "MP4");
        else
            snprintf(msg, sizeof msg, "Streaming M4A");
    }
    set_status(q, msg);
    return true;
}

static void finish_current_track(QtStream *q)
{
    AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
    if (st != AU_MP4_HAVE_MOOV) {
        set_error(q, q->scan.error[0] ? q->scan.error : "Could not index stream.");
        return;
    }

    char route_url[96] = {0};
    int route_idx = (q->state == ST_FETCH_VIDEO) ? 0 : 1;
    if (!q->buffer_full_ram) {
        if (!local_proxy_route_url(q->proxy, route_idx, route_url, sizeof route_url)) {
            set_error(q, "Local stream proxy unavailable.");
            return;
        }
        const char *url = (route_idx == 0) ? q->video_url : q->audio_url;
        local_proxy_set_stream(q->proxy, route_idx, url, q->stream_ua, route_idx == 0 ? "video/mp4" : "audio/mp4",
                               q->track_total);
    }

    if (q->state == ST_FETCH_AUDIO && q->two_track) {
        size_t a_len = 0;
        uint8_t *a_moov = q->buffer_full_ram
                              ? au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len,
                                                      AU_MP4_SELF_MOV_HDR_LEN, &a_len, NULL)
                              : au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, route_url,
                                                     &a_len, NULL);
        au_mp4_scan_free(&q->scan);
        if (!a_moov || a_len < 16) {
            au_free(a_moov);
            set_error(q, "Could not build audio index.");
            return;
        }
        q->audio_saved_moov = a_moov;
        q->audio_saved_moov_len = a_len;
        if (q->buffer_full_ram)
            q->ram_audio_bytes = q->ram_mdat_written;

        q->state = ST_FETCH_VIDEO;
        q->track_written = 0;
        q->track_total = q->video_expected;
        q->chunk_start = 0;
        q->status_kb = 0;
        q->range_jumps = 0;
        q->no_range = false;
        au_mp4_scan_init(&q->scan, 0);
        q->scan.sequential_mode = q->buffer_full_ram;
        q->scan.total_size = q->track_total;
        set_status(q, q->buffer_full_ram ? "Loading video to RAM..." : "Indexing video stream...");
        start_track_request(q, 0, q->buffer_full_ram ? QT_RAM_CHUNK_BYTES : QT_MOOV_INIT_BYTES);
        return;
    }

    AuMp4RefInfo rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    size_t m_len = 0;
    uint8_t *moov = NULL;
    if (q->buffer_full_ram) {
        uint64_t base_off = AU_MP4_SELF_MOV_HDR_LEN + (q->two_track ? q->ram_audio_bytes : 0);
        moov = au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, base_off, &m_len, &rinfo);
    } else {
        moov = au_mp4_build_ref_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, route_url, &m_len, &rinfo);
    }
    au_mp4_scan_free(&q->scan);
    if (!moov || m_len < 16) {
        au_free(moov);
        set_error(q, "Could not build QuickTime index.");
        return;
    }
    if (rinfo.width > 0 && rinfo.height > 0) {
        q->vid_width = rinfo.width;
        q->vid_height = rinfo.height;
    }

    uint8_t *final_moov = moov;
    size_t final_len = m_len;
    if (q->state == ST_FETCH_VIDEO && q->two_track && q->audio_saved_moov) {
        size_t merged_len = 0;
        uint8_t *merged =
            au_mp4_merge_two_moovs(moov, m_len, q->audio_saved_moov, q->audio_saved_moov_len, &merged_len);
        au_free(moov);
        au_free(q->audio_saved_moov);
        q->audio_saved_moov = NULL;
        q->audio_saved_moov_len = 0;
        if (!merged || merged_len < 16) {
            au_free(merged);
            set_error(q, "Could not combine video and audio.");
            return;
        }
        final_moov = merged;
        final_len = merged_len;
    }

    if (q->want_video) {
        size_t reord_len = 0;
        uint8_t *reord = au_mp4_apply_avc_reorder(final_moov, final_len, &reord_len);
        if (reord && reord_len >= 16) {
            au_free(final_moov);
            final_moov = reord;
            final_len = reord_len;
        }
    }

    open_final_movie(q, final_moov, final_len);
    au_free(final_moov);
}

/* ---- Public API ---- */

QtStream *qt_stream_new(WindowPtr win, AuNet *net, LocalProxy *proxy)
{
    QtStream *q = au_calloc(sizeof *q);
    q->win = win;
    q->net = net;
    q->proxy = proxy;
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
    au_free(q->audio_saved_moov);
    q->audio_saved_moov = NULL;
    q->audio_saved_moov_len = 0;

    WindowPtr aw = active_qt_win(q);
    if (q->mc || q->movie) {
        GrafPtr saved;
        GetPort(&saved);
        if (aw)
            SetPort((GrafPtr)aw);
        if (q->movie && QT.StopMovie)
            QT.StopMovie(q->movie);
        if (q->mc) {
            QT.DisposeMovieController(q->mc);
            q->mc = NULL;
        }
        if (q->movie) {
            QT.DisposeMovie(q->movie);
            q->movie = NULL;
        }
        SetPort(saved);
    }
    close_fs_win(q);
    free_ram_mov(q);

    q->state = ST_IDLE;
    q->want_video = false;
    q->want_fullscreen = false;
    q->buffer_full_ram = false;
    q->two_track = false;
    q->vid_width = 0;
    q->vid_height = 0;
    q->audio_expected = 0;
    q->video_expected = 0;
    q->track_written = 0;
    q->track_total = 0;
    q->chunk_start = 0;
    q->status_kb = 0;
    q->range_jumps = 0;
    q->pending_range_jump = false;
    q->pending_next_chunk = false;
    q->pending_track_done = false;
    q->pending_fail = false;
    q->mc_visible = false;
    q->auto_started = false;
    q->movie_finished = false;
    q->finished_reported = false;
    q->play_open_tick = 0;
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
    if (!buffer_full_ram && !local_proxy_ready(q->proxy)) {
        set_error(q, "Local stream proxy not ready.");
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

    if (buffer_full_ram) {
        uint64_t exp = (use_video && !vmuxed) ? (info->audio_len + vlen) : (use_video ? vlen : info->audio_len);
        if (!init_ram_mov(q, exp)) {
            set_error(q, "Not enough RAM.");
            return false;
        }
    } else {
        local_proxy_begin_session(q->proxy);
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

    q->no_range = false;
    q->track_written = 0;
    q->chunk_start = 0;
    q->status_kb = 0;
    q->range_jumps = 0;

    if (use_video && !q->two_track) {
        q->state = ST_FETCH_VIDEO;
        q->track_total = q->video_expected;
        set_status(q, buffer_full_ram ? "Loading video to RAM..." : "Starting video stream...");
    } else {
        q->state = ST_FETCH_AUDIO;
        q->track_total = q->audio_expected;
        set_status(q, buffer_full_ram ? "Loading audio to RAM..." : "Starting audio stream...");
    }

    au_mp4_scan_init(&q->scan, 0);
    q->scan.sequential_mode = buffer_full_ram;
    q->scan.total_size = q->track_total;
    start_track_request(q, 0, buffer_full_ram ? QT_RAM_CHUNK_BYTES : QT_MOOV_INIT_BYTES);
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

    if (q->state == ST_PLAYING && q->mc) {
        WindowPtr aw = active_qt_win(q);
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)aw);
        /* MCIdle already tasks the movie — do not also call MoviesTask(movie, 0). */
        QT.MCIdle(q->mc);
        if (q->movie && !q->auto_started && QT.MCDoAction && video_prebuf_ready(q)) {
            long ls = QT.GetMovieLoadState ? QT.GetMovieLoadState(q->movie) : kQtLoadStatePlayable;
            if (ls >= kQtLoadStatePlayable) {
                QT.MCDoAction(q->mc, kQtMcActionPlay, (void *)0x00010000L);
                q->auto_started = true;
            }
        }
        unsigned long now = TickCount();
        if (q->movie && q->auto_started && QT.IsMovieDone && !q->finished_reported &&
            (now - q->last_done_tick) >= 15UL) {
            q->last_done_tick = now;
            if (QT.IsMovieDone(q->movie))
                q->movie_finished = true;
        }
        SetPort(saved);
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
        if (q->range_jumps > 400) {
            set_error(q, "Too many stream index jumps.");
            return;
        }
        au_mp4_scan_seek(&q->scan, off);
        start_track_request(q, off, QT_MOOV_JUMP_BYTES);
        return;
    }
    if (q->pending_next_chunk) {
        q->pending_next_chunk = false;
        if (q->buffer_full_ram)
            start_track_request(q, q->track_written, QT_RAM_CHUNK_BYTES);
        else
            start_track_request(q, q->scan.pos, QT_MOOV_INIT_BYTES);
        return;
    }
    if (q->pending_track_done) {
        q->pending_track_done = false;
        finish_current_track(q);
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

        if (q->buffer_full_ram && (q->state == ST_FETCH_AUDIO || q->state == ST_FETCH_VIDEO) && q->track_total > 0) {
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
    return q && (q->state == ST_FETCH_AUDIO || q->state == ST_FETCH_VIDEO || q->state == ST_PLAYING);
}

bool qt_stream_is_downloading(const QtStream *q)
{
    return q && (q->state == ST_FETCH_AUDIO || q->state == ST_FETCH_VIDEO);
}

bool qt_stream_is_prebuffering(const QtStream *q)
{
    return q && q->state == ST_PLAYING && !q->auto_started && !q->buffer_full_ram && q->want_video;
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
    return q && q->state == ST_PLAYING && q->buffer_full_ram && q->ram_hdl != NULL && q->ram_mov_len > 0;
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
        HLock(q->ram_hdl);
        const uint8_t *p = (const uint8_t *)(*q->ram_hdl);
        uint64_t off = 0;
        while (off < q->ram_mov_len) {
            uint64_t chunk = q->ram_mov_len - off;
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
        HUnlock(q->ram_hdl);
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
        snprintf(body, sizeof body, "Saved (%lu KB).", (unsigned long)(q->ram_mov_len / 1024u));
        to_pstr("Movie Saved", p1);
        to_pstr(body, p2);
        ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        NoteAlert(137, NULL);
    }
}
