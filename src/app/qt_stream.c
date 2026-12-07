/* QuickTime 6 HTTPS DASH M4A / H.264+AAC self-contained .mov player for Mac9Tube.
 * Includes H.264 Classic B-frame reordering (AVCReorder), aspect-ratio-preserving
 * display geometry, and optional fullscreen playback window. */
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
    kQtMovieInDataForkResID = -1,
    kQtMcTopLeftMovie = 1 << 0,
    kQtMcScaleMovieToFit = 1 << 1,
    kQtMcActionPlay = 8
};

typedef pascal OSErr (*QtEnterMoviesProc)(void);
typedef pascal void (*QtExitMoviesProc)(void);
typedef pascal OSErr (*QtOpenMovieFileProc)(const FSSpec *fileSpec, short *resRefNum, SInt8 permission);
typedef pascal OSErr (*QtCloseMovieFileProc)(short resRefNum);
typedef pascal OSErr (*QtNewMovieFromFileProc)(QtMovie *theMovie, short resRefNum, short *resId, StringPtr resName,
                                               short newMovieFlags, Boolean *dataRefWasChanged);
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
    uint32_t seq;
    QtEnterMoviesProc EnterMovies;
    QtExitMoviesProc ExitMovies;
    QtOpenMovieFileProc OpenMovieFile;
    QtCloseMovieFileProc CloseMovieFile;
    QtNewMovieFromFileProc NewMovieFromFile;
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
    QT.OpenMovieFile = (QtOpenMovieFileProc)find_sym(conn, (const unsigned char *)"\pOpenMovieFile");
    QT.CloseMovieFile = (QtCloseMovieFileProc)find_sym(conn, (const unsigned char *)"\pCloseMovieFile");
    QT.NewMovieFromFile = (QtNewMovieFromFileProc)find_sym(conn, (const unsigned char *)"\pNewMovieFromFile");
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

    if (!QT.EnterMovies || !QT.ExitMovies || !QT.OpenMovieFile || !QT.CloseMovieFile || !QT.NewMovieFromFile ||
        !QT.DisposeMovie || !QT.SetMovieGWorld || !QT.NewMovieController || !QT.DisposeMovieController ||
        !QT.MCIsPlayerEvent || !QT.MCIdle || !QT.MCDraw || !QT.MCSetControllerBoundsRect || !QT.MCSetVisible)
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

#define QT_CHUNK_BYTES (512u * 1024u)
#define QT_MAX_AUDIO_BYTES (24u * 1024u * 1024u)
#define QT_MAX_VIDEO_BYTES (64u * 1024u * 1024u)

typedef enum { ST_IDLE = 0, ST_FETCH_AUDIO, ST_FETCH_VIDEO, ST_PLAYING, ST_ERROR } StreamState;

struct QtStream {
    WindowPtr win;
    WindowPtr fs_win; /* non-NULL while in fullscreen video window */
    AuNet *net;
    StreamState state;
    Rect rect;
    Rect mc_rect;

    bool want_video;
    bool want_fullscreen;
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

    /* Temp self-contained .mov file */
    FSSpec tmp_spec;
    bool has_tmp_file;
    short tmp_fref;
    uint64_t total_mdat_written;

    /* Track 1 (audio) saved rewritten moov when muxing 2-track video+audio */
    uint8_t *audio_self_moov;
    size_t audio_self_moov_len;
    uint64_t audio_written_bytes;

    /* MP4/DASH box scanner for the current track */
    AuMp4MoovScan scan;

    /* Deferred transitions fired from qt_stream_idle() */
    bool pending_next_chunk;
    bool pending_track_done;
    bool pending_fail;
    char err_msg[160];
    char status_msg[160];

    /* QuickTime objects */
    QtMovie movie;
    QtMC mc;
    bool mc_visible;
    bool movie_finished;
    bool finished_reported;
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

static void close_tmp(QtStream *q, bool delete_file)
{
    if (q->tmp_fref) {
        FSClose(q->tmp_fref);
        q->tmp_fref = 0;
    }
    if (delete_file && q->has_tmp_file) {
        FSpDelete(&q->tmp_spec);
        q->has_tmp_file = false;
    }
    q->total_mdat_written = 0;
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
    au_mp4_scan_free(&q->scan);
    au_free(q->audio_self_moov);
    q->audio_self_moov = NULL;
    q->audio_self_moov_len = 0;
    close_fs_win(q);
    close_tmp(q, true);
    q->pending_next_chunk = false;
    q->pending_track_done = false;
    q->pending_fail = false;
    q->state = ST_ERROR;
    snprintf(q->status_msg, sizeof q->status_msg, "%s", msg ? msg : "Playback error");
    inval_rect(q);
}

static bool open_tmp_mov(QtStream *q)
{
    short vref = 0;
    long dir = 0;
    OSErr err = FindFolder(-32768, 'temp', true, &vref, &dir);
    if (err != noErr)
        err = FindFolder(-32768, kDesktopFolderType, true, &vref, &dir);
    if (err != noErr)
        return false;

    char cname[32];
    QT.seq++;
    snprintf(cname, sizeof cname, "Mac9Tube%lu.mov", (unsigned long)QT.seq);
    Str255 pname;
    to_pstr(cname, pname);

    FSSpec spec;
    err = FSMakeFSSpec(vref, dir, pname, &spec);
    if (err == noErr)
        FSpDelete(&spec);
    else if (err != fnfErr)
        return false;

    if (FSpCreate(&spec, 'TVOD', 'MooV', smSystemScript) != noErr)
        return false;
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdWrPerm, &ref) != noErr) {
        FSpDelete(&spec);
        return false;
    }
    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, 0);
    long cnt = (long)sizeof hdr;
    if (FSWrite(ref, &cnt, hdr) != noErr || cnt != (long)sizeof hdr) {
        FSClose(ref);
        FSpDelete(&spec);
        return false;
    }
    q->tmp_spec = spec;
    q->has_tmp_file = true;
    q->tmp_fref = ref;
    q->total_mdat_written = 0;
    return true;
}

static void start_track_chunk(QtStream *q);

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
    if (q->expect_range && r->status == 200) {
        q->no_range = true;
        q->expect_range = false;
        if (r->content_length > 0)
            q->track_total = (uint64_t)r->content_length;
        uint64_t base_off = (q->state == ST_FETCH_VIDEO && q->two_track) ? q->audio_written_bytes : 0;
        SetFPos(q->tmp_fref, fsFromStart, (long)(AU_MP4_SELF_MOV_HDR_LEN + base_off));
        SetEOF(q->tmp_fref, (long)(AU_MP4_SELF_MOV_HDR_LEN + base_off));
        q->total_mdat_written = base_off;
        q->track_written = 0;
        au_mp4_scan_free(&q->scan);
        au_mp4_scan_init(&q->scan, 0);
        q->scan.sequential_mode = true;
        q->scan.total_size = q->track_total;
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(q->err_msg, sizeof q->err_msg, "Stream HTTP error %d", r->status);
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (!q->expect_range && r->content_length > 0 && q->track_total == 0)
        q->track_total = (uint64_t)r->content_length;
}

static void cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer || q->pending_fail || q->pending_track_done || len == 0)
        return;

    uint64_t cap = q->want_video ? (uint64_t)QT_MAX_VIDEO_BYTES : (uint64_t)QT_MAX_AUDIO_BYTES;
    if (q->total_mdat_written + (uint64_t)len > cap) {
        snprintf(q->err_msg, sizeof q->err_msg, "Track exceeds %lu MB local buffer limit",
                 (unsigned long)(cap / (1024u * 1024u)));
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    long cnt = (long)len;
    OSErr err = FSWrite(q->tmp_fref, &cnt, data);
    if (err != noErr || cnt != (long)len) {
        snprintf(q->err_msg, sizeof q->err_msg, "Disk write error (%d) buffering media", (int)err);
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    AuMp4ScanStatus st = au_mp4_scan_feed(&q->scan, (const uint8_t *)data, len);
    if (st == AU_MP4_ERROR) {
        snprintf(q->err_msg, sizeof q->err_msg, "%s",
                 q->scan.error[0] ? q->scan.error : "Malformed MP4/M4A stream");
        q->pending_fail = true;
        q->xfer = NULL;
        au_http_cancel(t);
        return;
    }

    q->track_written += (uint64_t)len;
    q->total_mdat_written += (uint64_t)len;

    uint64_t kb = q->track_written / 1024u;
    if (kb >= q->status_kb + 64u) {
        q->status_kb = kb;
        char msg[128];
        const char *what = (q->state == ST_FETCH_VIDEO) ? (q->video_label[0] ? q->video_label : "Video") : "M4A Audio";
        if (q->track_total > 0)
            snprintf(msg, sizeof msg, "Buffering %s (%lu / %lu KB)...", what, (unsigned long)kb,
                     (unsigned long)(q->track_total / 1024u));
        else
            snprintf(msg, sizeof msg, "Buffering %s (%lu KB)...", what, (unsigned long)kb);
        set_status(q, msg);
    }
}

static void cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    QtStream *q = ctx;
    if (!q || t != q->xfer)
        return;
    q->xfer = NULL;
    if (q->pending_fail || q->pending_track_done)
        return;
    if (err != AU_NET_OK) {
        snprintf(q->err_msg, sizeof q->err_msg, "Network error: %s", au_net_error_name(err));
        q->pending_fail = true;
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
    q->pending_track_done = true;
}

static void start_track_chunk(QtStream *q)
{
    const char *url = (q->state == ST_FETCH_VIDEO) ? q->video_url : q->audio_url;
    if (!q->net || !url || !url[0]) {
        set_error(q, "Missing media stream URL");
        return;
    }

    AuHttpRequest rq;
    au_http_request_init(&rq, url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    au_headers_set(&rq.headers, "User-Agent", q->stream_ua[0] ? q->stream_ua : YT_IOS_UA);

    if (!q->no_range) {
        uint64_t off = q->track_written;
        uint64_t end = off + (uint64_t)QT_CHUNK_BYTES - 1u;
        if (q->track_total > 0 && end >= q->track_total)
            end = q->track_total - 1u;
        rq.range_start = (int64_t)off;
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
        set_error(q, "Could not start HTTPS media download");
}

/* Computes exact aspect-ratio-preserving MovieController rect inside container. */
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
    short ctrl_h = 16; /* QuickTime 6 MovieController bar height */
    short pad = q->fs_win ? 8 : 2;
    short avail_w = (short)((container->right - container->left) - pad * 2);
    short avail_h = (short)((container->bottom - container->top) - pad * 2 - ctrl_h);
    if (avail_w < 64)
        avail_w = 64;
    if (avail_h < 48)
        avail_h = 48;

    /* Preserve exact DAR: fit (vw, vh) inside (avail_w, avail_h) without distortion. */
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
    RGBColor hint = {0x7070, 0x7070, 0x7070};
    RGBBackColor(&black);
    EraseRect(&bounds);
    if (q->mc_rect.top > bounds.top + 18) {
        RGBForeColor(&hint);
        TextFont(3);
        TextSize(9);
        TextFace(0);
        MoveTo((short)(bounds.left + 10), (short)(bounds.top + 14));
        DrawString((ConstStr255Param) "\pPress Esc or Cmd+F to exit fullscreen");
    }
    if (q->state == ST_PLAYING && q->mc && q->mc_visible)
        QT.MCDraw(q->mc, q->fs_win);
    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

static bool attach_controller_to_window(QtStream *q, WindowPtr target, bool auto_play)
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

static bool finalize_and_open(QtStream *q, const uint8_t *final_moov, size_t final_moov_len)
{
    if (!q->tmp_fref || !final_moov || final_moov_len < 16)
        return false;

    uint8_t hdr[AU_MP4_SELF_MOV_HDR_LEN];
    au_mp4_write_self_mov_hdr(hdr, (uint32_t)q->total_mdat_written);

    OSErr err = SetFPos(q->tmp_fref, fsFromStart, 0);
    if (err == noErr) {
        long hcnt = (long)sizeof hdr;
        err = FSWrite(q->tmp_fref, &hcnt, hdr);
        if (err == noErr && hcnt != (long)sizeof hdr)
            err = ioErr;
    }
    if (err == noErr)
        err = SetFPos(q->tmp_fref, fsFromStart, (long)(AU_MP4_SELF_MOV_HDR_LEN + q->total_mdat_written));
    if (err == noErr) {
        long mcnt = (long)final_moov_len;
        err = FSWrite(q->tmp_fref, &mcnt, final_moov);
        if (err == noErr && mcnt != (long)final_moov_len)
            err = ioErr;
    }
    if (err == noErr)
        err = SetEOF(q->tmp_fref, (long)(AU_MP4_SELF_MOV_HDR_LEN + q->total_mdat_written + final_moov_len));

    FSClose(q->tmp_fref);
    q->tmp_fref = 0;
    FlushVol(NULL, q->tmp_spec.vRefNum);
    if (err != noErr) {
        char msg[96];
        snprintf(msg, sizeof msg, "Could not finalize QuickTime .mov (err %d)", (int)err);
        set_error(q, msg);
        return false;
    }

    QtMovie movie = NULL;
    short mref = 0;
    err = QT.OpenMovieFile(&q->tmp_spec, &mref, fsRdPerm);
    if (err == noErr) {
        short res_id = kQtMovieInDataForkResID;
        Boolean changed = false;
        err = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kQtNewMovieActive, &changed);
        if (err != noErr || !movie) {
            movie = NULL;
            res_id = 0;
            changed = false;
            err = QT.NewMovieFromFile(&movie, mref, &res_id, NULL, (short)kQtNewMovieActive, &changed);
            if (err != noErr)
                movie = NULL;
        }
        QT.CloseMovieFile(mref);
    }
    if (!movie) {
        char msg[128];
        snprintf(msg, sizeof msg, "QuickTime 6 could not open .mov (err %d)", (int)err);
        set_error(q, msg);
        return false;
    }

    q->movie = movie;
    q->state = ST_PLAYING;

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
        set_error(q, "QuickTime could not create MovieController");
        return false;
    }

    char msg[128];
    if (q->want_video)
        snprintf(msg, sizeof msg, "Playing %s (%lu KB)", q->video_label[0] ? q->video_label : "MP4",
                 (unsigned long)(q->total_mdat_written / 1024u));
    else
        snprintf(msg, sizeof msg, "Playing M4A (%lu KB)", (unsigned long)(q->total_mdat_written / 1024u));
    set_status(q, msg);
    return true;
}

static void finish_current_track(QtStream *q)
{
    AuMp4ScanStatus st = au_mp4_scan_eof(&q->scan);
    if (st != AU_MP4_HAVE_MOOV) {
        set_error(q, q->scan.error[0] ? q->scan.error : "Could not index MP4/M4A movie box");
        return;
    }

    if (q->state == ST_FETCH_AUDIO && q->two_track) {
        size_t a_len = 0;
        uint8_t *a_moov = au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len,
                                                AU_MP4_SELF_MOV_HDR_LEN, &a_len, NULL);
        au_mp4_scan_free(&q->scan);
        if (!a_moov || a_len < 16) {
            au_free(a_moov);
            set_error(q, "Could not build QuickTime audio index");
            return;
        }
        q->audio_self_moov = a_moov;
        q->audio_self_moov_len = a_len;
        q->audio_written_bytes = q->track_written;

        q->state = ST_FETCH_VIDEO;
        q->track_written = 0;
        q->track_total = q->video_expected;
        q->chunk_start = 0;
        q->status_kb = 0;
        q->no_range = false;
        au_mp4_scan_init(&q->scan, 0);
        q->scan.sequential_mode = true;
        q->scan.total_size = q->track_total;
        char msg[96];
        snprintf(msg, sizeof msg, "Buffering %s H.264 video...", q->video_label[0] ? q->video_label : "MP4");
        set_status(q, msg);
        start_track_chunk(q);
        return;
    }

    uint64_t base_off = AU_MP4_SELF_MOV_HDR_LEN;
    if (q->state == ST_FETCH_VIDEO && q->two_track)
        base_off += q->audio_written_bytes;

    AuMp4RefInfo rinfo;
    memset(&rinfo, 0, sizeof rinfo);
    size_t self_len = 0;
    uint8_t *self_moov = au_mp4_build_self_mov((const uint8_t *)q->scan.moov.data, q->scan.moov.len, base_off,
                                               &self_len, &rinfo);
    au_mp4_scan_free(&q->scan);
    if (!self_moov || self_len < 16) {
        au_free(self_moov);
        set_error(q, "Could not build QuickTime 6 movie index");
        return;
    }
    if (rinfo.width > 0 && rinfo.height > 0) {
        q->vid_width = rinfo.width;
        q->vid_height = rinfo.height;
    }

    uint8_t *final_moov = self_moov;
    size_t final_len = self_len;

    if (q->state == ST_FETCH_VIDEO && q->two_track && q->audio_self_moov) {
        size_t merged_len = 0;
        uint8_t *merged = au_mp4_merge_two_moovs(self_moov, self_len, q->audio_self_moov, q->audio_self_moov_len,
                                                 &merged_len);
        au_free(self_moov);
        au_free(q->audio_self_moov);
        q->audio_self_moov = NULL;
        q->audio_self_moov_len = 0;
        if (!merged || merged_len < 16) {
            au_free(merged);
            set_error(q, "Could not mux H.264 video and AAC audio tracks");
            return;
        }
        final_moov = merged;
        final_len = merged_len;
    }

    /* Apply H.264 Classic B-frame reorder transform ('rdly' + display-ordered stts)
     * so QuickTime 6 plays H.264 Main/High profile smoothly both live and saved. */
    if (q->want_video) {
        size_t reord_len = 0;
        uint8_t *reord = au_mp4_apply_avc_reorder(final_moov, final_len, &reord_len);
        if (reord && reord_len >= 16) {
            au_free(final_moov);
            final_moov = reord;
            final_len = reord_len;
        }
    }

    finalize_and_open(q, final_moov, final_len);
    au_free(final_moov);
}

/* ---- Public API ---- */

QtStream *qt_stream_new(WindowPtr win, AuNet *net)
{
    QtStream *q = au_calloc(sizeof *q);
    q->win = win;
    q->net = net;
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
    au_mp4_scan_free(&q->scan);
    au_free(q->audio_url);
    q->audio_url = NULL;
    au_free(q->video_url);
    q->video_url = NULL;
    au_free(q->audio_self_moov);
    q->audio_self_moov = NULL;
    q->audio_self_moov_len = 0;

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
    close_tmp(q, true);

    q->state = ST_IDLE;
    q->want_video = false;
    q->want_fullscreen = false;
    q->two_track = false;
    q->vid_width = 0;
    q->vid_height = 0;
    q->audio_expected = 0;
    q->video_expected = 0;
    q->audio_written_bytes = 0;
    q->track_written = 0;
    q->track_total = 0;
    q->chunk_start = 0;
    q->status_kb = 0;
    q->pending_next_chunk = false;
    q->pending_track_done = false;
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
                    const Rect *player_rect)
{
    if (!q || !info || !player_rect)
        return false;
    qt_stream_stop(q);
    q->rect = *player_rect;

    if (!QT.ok) {
        set_error(q, "QuickTime 6 is not installed on this Mac");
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
        set_error(q, "No playable M4A audio stream found for this video");
        return false;
    }

    if (!open_tmp_mov(q)) {
        set_error(q, "Could not create temp .mov in Temporary Items");
        return false;
    }

    q->want_video = use_video;
    q->want_fullscreen = use_video && fullscreen;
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

    if (use_video && !q->two_track) {
        q->state = ST_FETCH_VIDEO;
        q->track_total = q->video_expected;
        set_status(q, "Connecting to YouTube MP4 video...");
    } else {
        q->state = ST_FETCH_AUDIO;
        q->track_total = q->audio_expected;
        set_status(q, "Connecting to YouTube M4A audio...");
    }

    au_mp4_scan_init(&q->scan, 0);
    q->scan.sequential_mode = true;
    q->scan.total_size = q->track_total;
    start_track_chunk(q);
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

    if (q->pending_fail) {
        char msg[160];
        q->pending_fail = false;
        snprintf(msg, sizeof msg, "%s", q->err_msg[0] ? q->err_msg : "Stream error");
        set_error(q, msg);
        return;
    }
    if (q->pending_next_chunk) {
        q->pending_next_chunk = false;
        start_track_chunk(q);
        return;
    }
    if (q->pending_track_done) {
        q->pending_track_done = false;
        set_status(q, "Indexing QuickTime 6 movie...");
        finish_current_track(q);
        return;
    }

    if (q->state == ST_PLAYING && q->mc) {
        WindowPtr aw = active_qt_win(q);
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)aw);
        QT.MCIdle(q->mc);
        if (q->movie && QT.MoviesTask)
            QT.MoviesTask(q->movie, 0);
        if (q->movie && QT.IsMovieDone && !q->finished_reported && QT.IsMovieDone(q->movie))
            q->movie_finished = true;
        SetPort(saved);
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
        to_pstr("Playing in Fullscreen — press Esc or Cmd+F to return.", ps);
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
            to_pstr(q->status_msg[0] ? q->status_msg : "Playing M4A Audio", ps);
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

        if ((q->state == ST_FETCH_AUDIO || q->state == ST_FETCH_VIDEO) && q->track_total > 0) {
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

    /* Handle fullscreen window events first. */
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
            if (ch == 0x1B) { /* Esc exits fullscreen */
                qt_stream_set_fullscreen(q, false);
                return true;
            }
            if ((ev->modifiers & cmdKey) && (ch == 'f' || ch == 'F')) {
                qt_stream_set_fullscreen(q, false);
                return true;
            }
            if ((ev->modifiers & cmdKey) == 0 && (ch == ' ' || ch == 0x1C || ch == 0x1D || ch == 0x1E || ch == 0x1F)) {
                GrafPtr saved;
                GetPort(&saved);
                SetPort((GrafPtr)q->fs_win);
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

bool qt_stream_is_playing(const QtStream *q) { return q && q->state == ST_PLAYING; }

bool qt_stream_consume_finished(QtStream *q)
{
    if (!q || !q->movie_finished || q->finished_reported)
        return false;
    q->movie_finished = false;
    q->finished_reported = true;
    return true;
}

bool qt_stream_can_save(const QtStream *q) { return q && q->state == ST_PLAYING && q->has_tmp_file; }

const char *qt_stream_status(const QtStream *q) { return q ? q->status_msg : ""; }

void qt_stream_progress(const QtStream *q, uint32_t *done_kb, uint32_t *total_kb)
{
    if (done_kb)
        *done_kb = q ? (uint32_t)(q->track_written / 1024u) : 0;
    if (total_kb)
        *total_kb = q ? (uint32_t)(q->track_total / 1024u) : 0;
}

static OSErr copy_fsspec(FSSpec *src, FSSpec *dst, uint64_t *out_bytes)
{
    short sref = 0, dref = 0;
    OSErr err = FSpOpenDF(src, fsRdPerm, &sref);
    if (err != noErr)
        return err;
    err = FSpDelete(dst);
    if (err != noErr && err != fnfErr) {
        FSClose(sref);
        return err;
    }
    err = FSpCreate(dst, 'TVOD', 'MooV', smSystemScript);
    if (err != noErr) {
        FSClose(sref);
        return err;
    }
    err = FSpOpenDF(dst, fsRdWrPerm, &dref);
    if (err != noErr) {
        FSpDelete(dst);
        FSClose(sref);
        return err;
    }

    uint8_t buf[16384];
    uint64_t total = 0;
    for (;;) {
        long cnt = (long)sizeof buf;
        OSErr rerr = FSRead(sref, &cnt, buf);
        if (cnt > 0) {
            long wcnt = cnt;
            OSErr werr = FSWrite(dref, &wcnt, buf);
            if (werr != noErr || wcnt != cnt) {
                err = werr != noErr ? werr : ioErr;
                break;
            }
            total += (uint64_t)wcnt;
        }
        if (rerr == eofErr) {
            err = noErr;
            break;
        }
        if (rerr != noErr) {
            err = rerr;
            break;
        }
    }
    FSClose(sref);
    FSClose(dref);
    if (err != noErr)
        FSpDelete(dst);
    else {
        FlushVol(NULL, dst->vRefNum);
        if (out_bytes)
            *out_bytes = total;
    }
    return err;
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
    StandardPutFile((ConstStringPtr) "\pSave QuickTime Movie as:", pname, &reply);
    if (!reply.sfGood)
        return;

    uint64_t bytes = 0;
    OSErr err = copy_fsspec(&q->tmp_spec, &reply.sfFile, &bytes);
    Str255 p1, p2;
    if (err != noErr) {
        char msg[96];
        snprintf(msg, sizeof msg, "Could not save QuickTime movie (error %d).", (int)err);
        to_pstr(msg, p1);
        ParamText(p1, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        StopAlert(132, NULL);
    } else {
        char body[160];
        snprintf(body, sizeof body, "Saved offline QuickTime 6 movie (%lu KB).", (unsigned long)(bytes / 1024u));
        to_pstr("QuickTime Movie Saved", p1);
        to_pstr(body, p2);
        ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        NoteAlert(137, NULL);
    }
}
