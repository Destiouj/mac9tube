/* Native Mac OS 9 GitHub HTTPS Releases in-app updater for Mac9Tube. */
#include "updater.h"

#include "core/core.h"
#include "platform/macos9/appearance.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GH_API_LATEST_URL "https://api.github.com/repos/" MAC9TUBE_GITHUB_REPO "/releases/latest"
#define GH_API_LIST_URL "https://api.github.com/repos/" MAC9TUBE_GITHUB_REPO "/releases?per_page=20"
#define GH_WEB_LATEST_URL "https://github.com/" MAC9TUBE_GITHUB_REPO "/releases/latest"
#define REC_API_LATEST_URL "https://api.github.com/repos/" RECORDILLA_GITHUB_REPO "/releases/latest"
#define REC_WEB_LATEST_URL "https://github.com/" RECORDILLA_GITHUB_REPO "/releases/latest"
#define MAX_API_JSON (256u * 1024u)
#define MAX_VER_LIST 16

typedef enum { UP_IDLE = 0, UP_CHECK_API, UP_CHECK_WEB, UP_LIST_API, UP_DOWNLOADING } UpState;

static struct {
    AuNet *net;
    bool *running_flag;
    void (*status_cb)(const char *msg);

    UpState state;
    bool silent;
    bool install_rec; /* true = installing companion Recordilla ('RCDL') app */
    bool cleanup_old_pending;
    unsigned long cleanup_after_tick;

    AuHttpTransfer *xfer;
    AuBuf api_buf;
    char web_final_url[512];
    UpRelease latest;

    /* Streaming MacBinary II decoder */
    uint32_t dl_received;
    uint32_t dl_total;
    uint32_t dl_last_kb;
    int mb_phase; /* 0=hdr 1=data 2=dpad 3=rsrc 4=done */
    uint8_t mb_hdr[128];
    size_t mb_hdr_len;
    uint32_t mb_dlen, mb_dpad, mb_rlen, mb_pos;
    uint32_t mb_df_written, mb_rf_written;
    uint16_t mb_flags;
    FSSpec app_spec;
    FSSpec new_spec;
    short df_ref;
    short rf_ref;

    /* Deferred actions run safely in updater_idle() */
    bool pending_fallback_web;
    bool pending_prompt;
    bool pending_start_dl;
    bool pending_uptodate;
    bool pending_ver_list;
    bool pending_apply;
    bool pending_fail;
    char err_msg[160];
    char prog_text[128];
    unsigned long prog_gen;

    /* Version selector window */
    UpRelease ver_list[MAX_VER_LIST];
    int ver_count;
    int ver_sel;
    int ver_scroll;
    unsigned long ver_click_tick;
    int ver_click_idx;
    WindowPtr ver_win;
    ControlHandle ver_root;
    ControlHandle ver_install;
    ControlHandle ver_cancel;
    ControlHandle ver_sb;

    /* Relaunch target */
    bool relaunch_pending;
    FSSpec relaunch_spec;

    /* Native Mac OS 9 progress window */
    WindowPtr prog_win;
    ControlHandle prog_root;
    ControlHandle prog_lbl;
    ControlHandle prog_bar;
    ControlHandle prog_cancel;
    unsigned long prog_shown_gen;
    short prog_shown_val;
} U;

/* ---- Helpers ---- */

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

static uint16_t rd16_be(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

static uint32_t rd32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t crc16_xmodem(const uint8_t *data, size_t len)
{
    uint16_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000u)
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static bool is_https_url(const char *u) { return u && strlen(u) >= 8 && au_ieq(u, 8, "https://", 8); }

static bool get_running_app_spec(FSSpec *out)
{
    ProcessSerialNumber psn;
    if (GetCurrentProcess(&psn) != noErr)
        return false;
    ProcessInfoRec info;
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    info.processAppSpec = out;
    return GetProcessInformation(&psn, &info) == noErr;
}

static void notify_status(const char *msg)
{
    snprintf(U.prog_text, sizeof U.prog_text, "%s", msg ? msg : "");
    U.prog_gen++;
    if (U.status_cb)
        U.status_cb(U.prog_text);
}

static void show_err(const char *msg)
{
    Str255 p;
    to_pstr(msg ? msg : "Update failed.", p);
    ParamText(p, (ConstStringPtr) "\p", (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    StopAlert(132, NULL);
}

static void close_staging(bool delete_new)
{
    if (U.df_ref) {
        FSClose(U.df_ref);
        U.df_ref = 0;
    }
    if (U.rf_ref) {
        FSClose(U.rf_ref);
        U.rf_ref = 0;
    }
    if (delete_new && U.new_spec.name[0]) {
        FSpDelete(&U.new_spec);
        U.new_spec.name[0] = 0;
    }
}

static void close_prog_win(void)
{
    if (!U.prog_win)
        return;
    WindowPtr w = U.prog_win;
    U.prog_win = NULL;
    U.prog_root = NULL;
    U.prog_lbl = NULL;
    U.prog_bar = NULL;
    U.prog_cancel = NULL;
    DisposeWindow(w);
}

static void cancel_transfer(void)
{
    if (U.xfer) {
        au_http_cancel(U.xfer);
        U.xfer = NULL;
    }
    au_buf_free(&U.api_buf);
    au_buf_init(&U.api_buf);
    close_staging(true);
    U.state = UP_IDLE;
    U.install_rec = false;
    U.pending_fallback_web = false;
    U.pending_prompt = false;
    U.pending_start_dl = false;
    U.pending_uptodate = false;
    U.pending_apply = false;
    U.pending_fail = false;
}

/* ---- Native Mac OS 9 Progress Window ---- */

static void set_static_text(ControlHandle c, const char *s)
{
    if (!c)
        return;
    const char *t = s ? s : "";
    SetControlData(c, 0, kAuControlStaticTextTextTag, (Size)strlen(t), (Ptr)t);
}

static void open_prog_win(const char *ver)
{
    close_prog_win();
    Rect sr = qd.screenBits.bounds;
    short ww = 400, wh = 104;
    short left = (short)((sr.left + sr.right - ww) / 2);
    short top = (short)((sr.top + sr.bottom - wh) / 2);
    if (top < 44)
        top = 44;
    Rect wr = {top, left, (short)(top + wh), (short)(left + ww)};
    char title[64];
    snprintf(title, sizeof title, "%s %s", U.install_rec ? "Installing Recordilla" : "Updating Mac9Tube",
             ver ? ver : "");
    Str255 pt;
    to_pstr(title, pt);

    WindowPtr w = NewCWindow(NULL, &wr, pt, true, noGrowDocProc, (WindowPtr)-1, true, 0);
    if (!w)
        return;
    U.prog_win = w;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)w);
    SetThemeWindowBackground(w, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(w, &U.prog_root);

    Rect rl = {14, 16, 32, 384};
    U.prog_lbl = NewControl(w, &rl, (ConstStr255Param) "\p", true, 0, 0, 0, kAuControlStaticTextProc, 0);
    EmbedControl(U.prog_lbl, U.prog_root);
    set_static_text(U.prog_lbl, U.prog_text);

    Rect rb = {40, 16, 54, 384};
    U.prog_bar = NewControl(w, &rb, (ConstStr255Param) "\p", true, 0, 0, 1000, kAuControlProgressBarProc, 0);
    EmbedControl(U.prog_bar, U.prog_root);

    Rect rc = {68, 304, 88, 384};
    U.prog_cancel = NewControl(w, &rc, (ConstStr255Param) "\pCancel", true, 0, 0, 0, kAuControlPushButtonProc, 0);
    EmbedControl(U.prog_cancel, U.prog_root);

    U.prog_shown_gen = U.prog_gen;
    U.prog_shown_val = 0;
    DrawControls(w);
    SetPort(saved);
}

static void refresh_prog_win(void)
{
    if (!U.prog_win)
        return;
    short val = 0;
    if (U.dl_total > 0) {
        uint64_t v = ((uint64_t)U.dl_received * 1000ull) / U.dl_total;
        val = (short)(v > 1000ull ? 1000 : v);
    }
    if (U.prog_shown_gen == U.prog_gen && U.prog_shown_val == val)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)U.prog_win);
    if (U.prog_lbl && U.prog_shown_gen != U.prog_gen) {
        set_static_text(U.prog_lbl, U.prog_text);
        Draw1Control(U.prog_lbl);
        U.prog_shown_gen = U.prog_gen;
    }
    if (U.prog_bar && U.prog_shown_val != val) {
        SetControlValue(U.prog_bar, val);
        Draw1Control(U.prog_bar);
        U.prog_shown_val = val;
    }
    SetPort(saved);
}

/* ---- GitHub Release check (API + web redirect fallback) ---- */

static void start_web_check(void);

static void api_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    if (r->status == 403) {
        /* Unauthenticated GitHub API rate limit: fall back to /releases/latest redirect. */
        U.pending_fallback_web = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (r->status == 404) {
        snprintf(U.err_msg, sizeof U.err_msg, "No public GitHub release found (HTTP 404).");
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(U.err_msg, sizeof U.err_msg, "GitHub API error (HTTP %d).", r->status);
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
    }
}

static void api_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != U.xfer || U.pending_fail || U.pending_fallback_web || len == 0)
        return;
    if (U.api_buf.len + len > (size_t)MAX_API_JSON) {
        snprintf(U.err_msg, sizeof U.err_msg, "GitHub API response too large.");
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    au_buf_append(&U.api_buf, data, len);
}

static void api_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    U.xfer = NULL;
    if (U.pending_fail || U.pending_fallback_web)
        return;
    if (err != AU_NET_OK) {
        snprintf(U.err_msg, sizeof U.err_msg, "Update check failed: %s", au_net_error_name(err));
        U.pending_fail = true;
        return;
    }
    UpRelease rel;
    if (!updater_parse_github_release(U.api_buf.data, U.api_buf.len, &rel)) {
        snprintf(U.err_msg, sizeof U.err_msg, "No %s .app.bin found in latest GitHub release.",
                 U.install_rec ? "Recordilla" : "Mac9Tube");
        U.pending_fail = true;
        return;
    }
    U.latest = rel;
    U.state = UP_IDLE;
    if (U.install_rec)
        U.pending_start_dl = true;
    else if (updater_compare_ver(rel.version, MAC9TUBE_VERSION) > 0)
        U.pending_prompt = true;
    else
        U.pending_uptodate = true;
}

static void web_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    if (r->url && r->url[0])
        snprintf(U.web_final_url, sizeof U.web_final_url, "%s", r->url);
    /* We only need the redirected /releases/tag/vX.Y.Z URL; stop before downloading HTML. */
    U.xfer = NULL;
    au_http_cancel(t);
    UpRelease rel;
    bool parsed = U.install_rec
                      ? updater_parse_redirect_tag_for(U.web_final_url, RECORDILLA_GITHUB_REPO, "Recordilla", &rel)
                      : updater_parse_redirect_tag(U.web_final_url, &rel);
    if (!parsed) {
        snprintf(U.err_msg, sizeof U.err_msg, "Could not resolve latest GitHub release (HTTP %d).", r->status);
        U.pending_fail = true;
        return;
    }
    U.latest = rel;
    U.state = UP_IDLE;
    if (U.install_rec)
        U.pending_start_dl = true;
    else if (updater_compare_ver(rel.version, MAC9TUBE_VERSION) > 0)
        U.pending_prompt = true;
    else
        U.pending_uptodate = true;
}

static void web_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    U.xfer = NULL;
    if (U.pending_fail || U.pending_prompt || U.pending_start_dl || U.pending_uptodate)
        return;
    snprintf(U.err_msg, sizeof U.err_msg, "Update check failed: %s", au_net_error_name(err));
    U.pending_fail = true;
}

static void start_web_check(void)
{
    if (!U.net)
        return;
    U.state = UP_CHECK_WEB;
    U.web_final_url[0] = 0;

    AuHttpRequest rq;
    au_http_request_init(&rq, U.install_rec ? REC_WEB_LATEST_URL : GH_WEB_LATEST_URL);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.total_timeout_ms = 20000;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = web_cb_response;
    cb.done = web_cb_done;

    U.xfer = au_http_start(U.net, &rq, &cb);
    au_http_request_free(&rq);
    if (!U.xfer) {
        U.state = UP_IDLE;
        if (!U.silent)
            show_err("Could not contact GitHub Releases.");
    }
}

static void start_api_check_mode(bool silent, bool install_rec)
{
    if (!U.net)
        return;
    if (U.state != UP_IDLE) {
        if (install_rec && U.silent)
            cancel_transfer();
        else
            return;
    }
    cancel_transfer();
    U.install_rec = install_rec;
    U.state = UP_CHECK_API;
    U.silent = silent;
    if (!silent)
        notify_status(install_rec ? "Checking GitHub Releases for Recordilla..." : "Checking GitHub Releases for updates...");

    AuHttpRequest rq;
    au_http_request_init(&rq, install_rec ? REC_API_LATEST_URL : GH_API_LATEST_URL);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.total_timeout_ms = 20000;
    au_headers_set(&rq.headers, "Accept", "application/vnd.github+json");
    au_headers_set(&rq.headers, "User-Agent", "Mac9Tube/" MAC9TUBE_VERSION);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = api_cb_response;
    cb.data = api_cb_data;
    cb.done = api_cb_done;

    U.xfer = au_http_start(U.net, &rq, &cb);
    au_http_request_free(&rq);
    if (!U.xfer) {
        U.state = UP_IDLE;
        U.install_rec = false;
        if (!silent)
            show_err(install_rec ? "Could not start Recordilla check." : "Could not start update check.");
    }
}

static void start_api_check(bool silent) { start_api_check_mode(silent, false); }

/* ---- Streaming MacBinary II HTTPS download & atomic self-replace ---- */

static bool begin_staging(void)
{
    if (!get_running_app_spec(&U.app_spec)) {
        snprintf(U.err_msg, sizeof U.err_msg, "Could not locate running Mac9Tube application.");
        return false;
    }
    const unsigned char *stage_name = U.install_rec ? (const unsigned char *)"\pRecordilla.new"
                                                    : (const unsigned char *)"\pMac9Tube.new";
    OSType creator = U.install_rec ? 'RCDL' : 'M9TB';
    OSErr err = FSMakeFSSpec(U.app_spec.vRefNum, U.app_spec.parID, stage_name, &U.new_spec);
    if (err == noErr)
        FSpDelete(&U.new_spec);
    else if (err != fnfErr) {
        snprintf(U.err_msg, sizeof U.err_msg, "Could not prepare staging file (err %d).", (int)err);
        return false;
    }
    err = FSpCreate(&U.new_spec, creator, 'APPL', smSystemScript);
    if (err != noErr) {
        snprintf(U.err_msg, sizeof U.err_msg, "Could not create staging file (err %d).", (int)err);
        U.new_spec.name[0] = 0;
        return false;
    }
    err = FSpOpenDF(&U.new_spec, fsRdWrPerm, &U.df_ref);
    if (err != noErr) {
        close_staging(true);
        snprintf(U.err_msg, sizeof U.err_msg, "Could not open Mac9Tube.new data fork (err %d).", (int)err);
        return false;
    }
    err = FSpOpenRF(&U.new_spec, fsRdWrPerm, &U.rf_ref);
    if (err != noErr) {
        close_staging(true);
        snprintf(U.err_msg, sizeof U.err_msg, "Could not open Mac9Tube.new resource fork (err %d).", (int)err);
        return false;
    }
    return true;
}

static bool feed_macbinary(const uint8_t *data, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (U.mb_phase == 0) {
            size_t need = 128u - U.mb_hdr_len;
            size_t take = (len - i) < need ? (len - i) : need;
            memcpy(U.mb_hdr + U.mb_hdr_len, data + i, take);
            U.mb_hdr_len += take;
            i += take;
            if (U.mb_hdr_len < 128u)
                continue;
            const uint8_t *h = U.mb_hdr;
            if (h[0] != 0 || h[74] != 0 || h[1] < 1 || h[1] > 63 || rd16_be(h + 124) != crc16_xmodem(h, 124)) {
                snprintf(U.err_msg, sizeof U.err_msg, "Downloaded file failed MacBinary II CRC check.");
                return false;
            }
            const char *want_cr = U.install_rec ? "RCDL" : "M9TB";
            if (memcmp(h + 65, "APPL", 4) != 0 || memcmp(h + 69, want_cr, 4) != 0) {
                snprintf(U.err_msg, sizeof U.err_msg, "Downloaded file is not a %s application.",
                         U.install_rec ? "Recordilla" : "Mac9Tube");
                return false;
            }
            U.mb_dlen = rd32_be(h + 83);
            U.mb_rlen = rd32_be(h + 87);
            U.mb_dpad = ((U.mb_dlen + 127u) / 128u) * 128u;
            U.mb_flags = (uint16_t)(((uint16_t)h[73] << 8) | h[101]);
            if (U.mb_dlen < 32768u || U.mb_rlen < 128u) {
                snprintf(U.err_msg, sizeof U.err_msg, "Invalid Mac9Tube binary fork lengths.");
                return false;
            }
            if (!begin_staging())
                return false;
            U.mb_pos = 0;
            U.mb_df_written = 0;
            U.mb_rf_written = 0;
            U.mb_phase = 1;
        } else if (U.mb_phase == 1) {
            uint32_t rem = U.mb_dlen - U.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            long cnt = (long)take;
            OSErr err = FSWrite(U.df_ref, &cnt, data + i);
            if (err != noErr || cnt != (long)take) {
                snprintf(U.err_msg, sizeof U.err_msg, "Disk write error (%d) writing update.", (int)err);
                return false;
            }
            U.mb_pos += (uint32_t)take;
            U.mb_df_written += (uint32_t)take;
            i += take;
            if (U.mb_pos >= U.mb_dlen)
                U.mb_phase = (U.mb_dpad > U.mb_dlen) ? 2 : 3;
        } else if (U.mb_phase == 2) {
            uint32_t rem = U.mb_dpad - U.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            U.mb_pos += (uint32_t)take;
            i += take;
            if (U.mb_pos >= U.mb_dpad) {
                U.mb_pos = 0;
                U.mb_phase = 3;
            }
        } else if (U.mb_phase == 3) {
            uint32_t rem = U.mb_rlen - U.mb_pos;
            size_t take = (len - i) < (size_t)rem ? (len - i) : (size_t)rem;
            long cnt = (long)take;
            OSErr err = FSWrite(U.rf_ref, &cnt, data + i);
            if (err != noErr || cnt != (long)take) {
                snprintf(U.err_msg, sizeof U.err_msg, "Disk write error (%d) writing resources.", (int)err);
                return false;
            }
            U.mb_pos += (uint32_t)take;
            U.mb_rf_written += (uint32_t)take;
            i += take;
            if (U.mb_pos >= U.mb_rlen)
                U.mb_phase = 4;
        } else {
            i = len;
        }
    }
    return true;
}

static void dl_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    if (r->url && !is_https_url(r->url)) {
        snprintf(U.err_msg, sizeof U.err_msg, "Refused non-HTTPS redirect for update download.");
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (r->status < 200 || r->status >= 300) {
        snprintf(U.err_msg, sizeof U.err_msg, "Update download failed (HTTP %d).", r->status);
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    if (r->content_length > 0)
        U.dl_total = (uint32_t)r->content_length;
}

static void dl_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != U.xfer || U.pending_fail || U.pending_apply)
        return;
    if (!feed_macbinary((const uint8_t *)data, len)) {
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
        return;
    }
    U.dl_received += (uint32_t)len;
    uint32_t kb = U.dl_received / 1024u;
    if (kb >= U.dl_last_kb + 32u || U.dl_last_kb == 0) {
        U.dl_last_kb = kb;
        char msg[128];
        if (U.dl_total > 0) {
            unsigned long pct = (unsigned long)(((uint64_t)U.dl_received * 100ull) / U.dl_total);
            if (pct > 100ul)
                pct = 100ul;
            snprintf(msg, sizeof msg, "Downloading %s %s: %lu / %lu KB (%lu%%)",
                     U.install_rec ? "Recordilla" : "Mac9Tube", U.latest.version,
                     (unsigned long)kb, (unsigned long)(U.dl_total / 1024u), pct);
        } else {
            snprintf(msg, sizeof msg, "Downloading %s %s: %lu KB...",
                     U.install_rec ? "Recordilla" : "Mac9Tube", U.latest.version, (unsigned long)kb);
        }
        notify_status(msg);
    }
}

static void dl_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    U.xfer = NULL;
    if (U.pending_fail)
        return;
    if (err != AU_NET_OK) {
        snprintf(U.err_msg, sizeof U.err_msg, "Update download interrupted: %s", au_net_error_name(err));
        U.pending_fail = true;
        return;
    }
    if (U.mb_phase < 4 || U.mb_df_written != U.mb_dlen || U.mb_rf_written != U.mb_rlen) {
        snprintf(U.err_msg, sizeof U.err_msg, "Downloaded Mac9Tube binary was truncated.");
        U.pending_fail = true;
        return;
    }
    U.pending_apply = true;
}

static void start_download(void)
{
    if (!U.net || !U.latest.ok || !is_https_url(U.latest.url)) {
        show_err("Invalid HTTPS update URL.");
        return;
    }
    U.state = UP_DOWNLOADING;
    U.dl_received = 0;
    U.dl_total = U.latest.size;
    U.dl_last_kb = 0;
    U.mb_phase = 0;
    U.mb_hdr_len = 0;
    U.mb_dlen = U.mb_dpad = U.mb_rlen = U.mb_pos = 0;
    U.mb_df_written = U.mb_rf_written = 0;
    U.pending_apply = false;
    U.pending_fail = false;
    U.err_msg[0] = 0;
    U.new_spec.name[0] = 0;

    char msg[128];
    snprintf(msg, sizeof msg, "Downloading %s %s (HTTPS)...", U.install_rec ? "Recordilla" : "Mac9Tube",
             U.latest.version);
    notify_status(msg);
    open_prog_win(U.latest.version);

    AuHttpRequest rq;
    au_http_request_init(&rq, U.latest.url);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.total_timeout_ms = 5u * 60u * 1000u;

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = dl_cb_response;
    cb.data = dl_cb_data;
    cb.done = dl_cb_done;

    U.xfer = au_http_start(U.net, &rq, &cb);
    au_http_request_free(&rq);
    if (!U.xfer) {
        U.state = UP_IDLE;
        close_prog_win();
        show_err("Could not start HTTPS update download.");
    }
}

static void preserve_size_resource(FSSpec *new_spec)
{
    uint32_t cur_pref = 0, cur_min = 0;
    short saved = CurResFile();
    Handle ch = Get1Resource('SIZE', -1);
    if (ch && GetHandleSize(ch) >= 10) {
        const uint8_t *p = (const uint8_t *)*ch;
        cur_pref = rd32_be(p + 2);
        cur_min = rd32_be(p + 6);
    }
    if (!cur_pref && !cur_min)
        return;
    short rref = FSpOpenResFile(new_spec, fsRdWrPerm);
    if (rref != -1) {
        UseResFile(rref);
        Handle nh = Get1Resource('SIZE', -1);
        if (nh && GetHandleSize(nh) >= 10) {
            uint8_t *np = (uint8_t *)*nh;
            bool dirty = false;
            if (cur_pref > rd32_be(np + 2)) {
                np[2] = (uint8_t)(cur_pref >> 24);
                np[3] = (uint8_t)(cur_pref >> 16);
                np[4] = (uint8_t)(cur_pref >> 8);
                np[5] = (uint8_t)cur_pref;
                dirty = true;
            }
            if (cur_min > rd32_be(np + 6)) {
                np[6] = (uint8_t)(cur_min >> 24);
                np[7] = (uint8_t)(cur_min >> 16);
                np[8] = (uint8_t)(cur_min >> 8);
                np[9] = (uint8_t)cur_min;
                dirty = true;
            }
            if (dirty) {
                ChangedResource(nh);
                WriteResource(nh);
                UpdateResFile(rref);
            }
        }
        CloseResFile(rref);
        UseResFile(saved);
    }
}

static void apply_recordilla_install(void)
{
    notify_status("Installing Recordilla...");
    close_staging(false);

    FInfo fi;
    if (FSpGetFInfo(&U.new_spec, &fi) == noErr) {
        fi.fdType = 'APPL';
        fi.fdCreator = 'RCDL';
        fi.fdFlags = (SInt16)(U.mb_flags & ~0x0100u);
        FSpSetFInfo(&U.new_spec, &fi);
    }

    FSSpec dst_spec;
    if (FSMakeFSSpec(U.app_spec.vRefNum, U.app_spec.parID, (ConstStr255Param) "\pRecordilla", &dst_spec) == noErr)
        FSpDelete(&dst_spec);

    OSErr err = FSpRename(&U.new_spec, (ConstStr255Param) "\pRecordilla");
    if (err != noErr) {
        FSpDelete(&U.new_spec);
        U.new_spec.name[0] = 0;
        U.state = UP_IDLE;
        U.install_rec = false;
        char msg[128];
        snprintf(msg, sizeof msg, "Could not install Recordilla (err %d).", (int)err);
        notify_status(msg);
        show_err(msg);
        return;
    }

    FlushVol(NULL, U.app_spec.vRefNum);
    U.new_spec.name[0] = 0;
    U.state = UP_IDLE;
    U.install_rec = false;

    char body[160];
    snprintf(body, sizeof body, "Recordilla %s was installed beside Mac9Tube.", U.latest.version);
    notify_status(body);
    Str255 p1, p2;
    to_pstr("Recordilla Installed", p1);
    to_pstr(body, p2);
    ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    NoteAlert(137, NULL);
}

static void apply_and_relaunch(void)
{
    notify_status("Installing new Mac9Tube binary...");
    close_staging(false);

    FInfo fi;
    if (FSpGetFInfo(&U.new_spec, &fi) == noErr) {
        fi.fdType = 'APPL';
        fi.fdCreator = 'M9TB';
        fi.fdFlags = (SInt16)(U.mb_flags & ~0x0100u);
        FSpSetFInfo(&U.new_spec, &fi);
    }
    preserve_size_resource(&U.new_spec);
    FlushVol(NULL, U.new_spec.vRefNum);

    FSSpec old_spec;
    if (FSMakeFSSpec(U.app_spec.vRefNum, U.app_spec.parID, (ConstStr255Param) "\pMac9Tube.old", &old_spec) == noErr)
        FSpDelete(&old_spec);

    OSErr err = FSpRename(&U.app_spec, (ConstStr255Param) "\pMac9Tube.old");
    if (err != noErr) {
        FSpDelete(&U.new_spec);
        U.new_spec.name[0] = 0;
        U.state = UP_IDLE;
        char msg[128];
        snprintf(msg, sizeof msg, "Could not replace running Mac9Tube (err %d).", (int)err);
        notify_status(msg);
        show_err(msg);
        return;
    }
    err = FSpRename(&U.new_spec, U.app_spec.name);
    if (err != noErr) {
        FSSpec ro;
        if (FSMakeFSSpec(U.app_spec.vRefNum, U.app_spec.parID, (ConstStr255Param) "\pMac9Tube.old", &ro) == noErr)
            FSpRename(&ro, U.app_spec.name);
        FSpDelete(&U.new_spec);
        U.new_spec.name[0] = 0;
        U.state = UP_IDLE;
        char msg[128];
        snprintf(msg, sizeof msg, "Could not move new Mac9Tube into place (err %d).", (int)err);
        notify_status(msg);
        show_err(msg);
        return;
    }

    FlushVol(NULL, U.app_spec.vRefNum);
    U.new_spec.name[0] = 0;
    U.state = UP_IDLE;
    U.relaunch_spec = U.app_spec;
    U.relaunch_pending = true;
    if (U.running_flag)
        *U.running_flag = false;
}

/* ---- Public API ---- */

void updater_init(AuNet *net, bool *running_flag, bool auto_check, void (*status_cb)(const char *msg))
{
    memset(&U, 0, sizeof U);
    U.net = net;
    U.running_flag = running_flag;
    U.status_cb = status_cb;
    au_buf_init(&U.api_buf);

    FSSpec app, old_spec;
    if (get_running_app_spec(&app) &&
        FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMac9Tube.old", &old_spec) == noErr) {
        if (FSpDelete(&old_spec) != noErr) {
            U.cleanup_old_pending = true;
            U.cleanup_after_tick = TickCount() + 120u;
        }
    }

    /* Quiet startup check against GitHub HTTPS Releases when enabled in Preferences. */
    if (U.net && auto_check)
        start_api_check(true);
}

static void close_ver_win(void)
{
    if (!U.ver_win)
        return;
    WindowPtr w = U.ver_win;
    U.ver_win = NULL;
    U.ver_root = NULL;
    U.ver_install = NULL;
    U.ver_cancel = NULL;
    U.ver_sb = NULL;
    DisposeWindow(w);
}

static void start_download(void);

static void list_cb_response(void *ctx, AuHttpTransfer *t, const AuHttpResponse *r)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    if (r->status < 200 || r->status >= 300) {
        snprintf(U.err_msg, sizeof U.err_msg, "Could not load versions (HTTP %d).", r->status);
        U.pending_fail = true;
        U.xfer = NULL;
        au_http_cancel(t);
    }
}

static void list_cb_data(void *ctx, AuHttpTransfer *t, const void *data, size_t len)
{
    (void)ctx;
    if (t != U.xfer || U.pending_fail)
        return;
    if (U.api_buf.len + len > MAX_API_JSON)
        return;
    au_buf_append(&U.api_buf, data, len);
}

static void list_cb_done(void *ctx, AuHttpTransfer *t, AuNetError err)
{
    (void)ctx;
    if (t != U.xfer)
        return;
    U.xfer = NULL;
    if (U.pending_fail)
        return;
    if (err != AU_NET_OK) {
        snprintf(U.err_msg, sizeof U.err_msg, "Network error: %s", au_net_error_name(err));
        U.pending_fail = true;
        return;
    }
    U.ver_count = updater_parse_github_releases((const char *)U.api_buf.data, U.api_buf.len, U.ver_list, MAX_VER_LIST);
    U.ver_sel = U.ver_count > 0 ? 0 : -1;
    U.ver_scroll = 0;
    U.state = UP_IDLE;
    if (U.ver_count == 0) {
        snprintf(U.err_msg, sizeof U.err_msg, "No releases found.");
        U.pending_fail = true;
        return;
    }
    U.pending_ver_list = true;
}

static void draw_ver_win(void)
{
    if (!U.ver_win)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)U.ver_win);

    Rect r;
    GetWindowPortBounds(U.ver_win, &r);
    EraseRect(&r);

    TextFont(3);
    TextSize(10);
    TextFace(bold);
    ForeColor(blackColor);
    char hdr[64];
    snprintf(hdr, sizeof hdr, "Current: v%s", MAC9TUBE_VERSION);
    Str255 ps;
    to_pstr(hdr, ps);
    MoveTo(16, 22);
    DrawString(ps);

    Rect lr = {32, 16, 212, 320 - 16};
    Rect lbody = {lr.top, lr.left, lr.bottom, (short)(lr.right - 16)};
    RGBColor white = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor sel_bg = {0x3333, 0x6666, 0xBBBB};
    RGBColor border = {0x8888, 0x8888, 0x8888};
    RGBColor black = {0, 0, 0};
    RGBColor gray = {0x6060, 0x6060, 0x6060};

    RGBBackColor(&white);
    EraseRect(&lbody);
    TextFace(0);

    if (U.state == UP_LIST_API) {
        RGBForeColor(&gray);
        to_pstr("Loading versions...", ps);
        MoveTo((short)(lbody.left + 10), (short)(lbody.top + 22));
        DrawString(ps);
    } else {
        for (int row = 0; row < 9; row++) {
            int idx = U.ver_scroll + row;
            if (idx >= U.ver_count)
                break;
            Rect rr = {(short)(lbody.top + 1 + row * 20), (short)(lbody.left + 1),
                       (short)(lbody.top + 1 + (row + 1) * 20), (short)(lbody.right - 1)};
            bool sel = (idx == U.ver_sel);
            RGBBackColor(sel ? &sel_bg : &white);
            EraseRect(&rr);
            RGBForeColor(sel ? &white : &black);
            TextFace(sel ? bold : 0);
            char line[64];
            unsigned long kb = U.ver_list[idx].size ? (unsigned long)(U.ver_list[idx].size / 1024u) : 0;
            if (kb > 0)
                snprintf(line, sizeof line, "v%s (%lu KB)", U.ver_list[idx].version, kb);
            else
                snprintf(line, sizeof line, "v%s", U.ver_list[idx].version);
            to_pstr(line, ps);
            MoveTo((short)(rr.left + 8), (short)(rr.top + 14));
            DrawString(ps);
        }
    }

    RGBForeColor(&border);
    FrameRect(&lr);
    ForeColor(blackColor);
    BackColor(whiteColor);

    DrawControls(U.ver_win);
    SetPort(saved);
}

void updater_open_versions(void)
{
    if (!U.net) {
        show_err("Network unavailable.");
        return;
    }
    if (U.ver_win) {
        SelectWindow(U.ver_win);
        return;
    }
    if (U.state != UP_IDLE)
        return;

    Rect sr = qd.screenBits.bounds;
    short w = 320, h = 256;
    short left = (short)((sr.left + sr.right - w) / 2);
    short top = (short)((sr.top + sr.bottom - h) / 2);
    if (top < 44)
        top = 44;
    Rect wr = {top, left, (short)(top + h), (short)(left + w)};

    U.ver_win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pSelect Version", true, noGrowDocProc, (WindowPtr)-1,
                           true, 0);
    if (!U.ver_win)
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)U.ver_win);
    SetThemeWindowBackground(U.ver_win, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(U.ver_win, &U.ver_root);

    Rect r_sb = {32, (short)(w - 32), 212, (short)(w - 16)};
    U.ver_sb = NewControl(U.ver_win, &r_sb, (ConstStr255Param) "\p", true, 0, 0, 0, scrollBarProc, 0);
    EmbedControl(U.ver_sb, U.ver_root);

    Rect r_cancel = {h - 34, w - 186, h - 14, w - 106};
    U.ver_cancel = NewControl(U.ver_win, &r_cancel, (ConstStr255Param) "\pCancel", true, 0, 0, 0,
                              kAuControlPushButtonProc, 0);
    EmbedControl(U.ver_cancel, U.ver_root);

    Rect r_inst = {h - 34, w - 96, h - 14, w - 16};
    U.ver_install = NewControl(U.ver_win, &r_inst, (ConstStr255Param) "\pInstall", true, 0, 0, 0,
                               kAuControlPushButtonProc, 0);
    EmbedControl(U.ver_install, U.ver_root);
    DeactivateControl(U.ver_install);

    SetPort(saved);

    cancel_transfer();
    U.ver_count = 0;
    U.ver_sel = -1;
    U.ver_scroll = 0;
    U.state = UP_LIST_API;
    U.silent = false;

    AuHttpRequest rq;
    au_http_request_init(&rq, GH_API_LIST_URL);
    rq.dest = AU_DEST_EMPTY;
    rq.mode = AU_MODE_NO_CORS;
    rq.no_cache = true;
    rq.total_timeout_ms = 20000;
    au_headers_set(&rq.headers, "Accept", "application/vnd.github+json");
    au_headers_set(&rq.headers, "User-Agent", "Mac9Tube/" MAC9TUBE_VERSION);

    AuHttpCallbacks cb;
    memset(&cb, 0, sizeof cb);
    cb.response = list_cb_response;
    cb.data = list_cb_data;
    cb.done = list_cb_done;

    U.xfer = au_http_start(U.net, &rq, &cb);
    au_http_request_free(&rq);
    if (!U.xfer) {
        U.state = UP_IDLE;
        close_ver_win();
        show_err("Could not load versions.");
    }
}

void updater_shutdown(void)
{
    cancel_transfer();
    close_ver_win();
    close_prog_win();
    au_buf_free(&U.api_buf);
}

void updater_check_now(void)
{
    if (!U.net) {
        show_err("Open Transport networking is unavailable.");
        return;
    }
    if (U.state != UP_IDLE)
        return;
    start_api_check(false);
}

void updater_install_recordilla(void)
{
    if (!U.net) {
        show_err("Open Transport networking is unavailable.");
        return;
    }
    start_api_check_mode(false, true);
}

void updater_prompt_install_recordilla(void)
{
    if (!U.net)
        return;
    Str255 p1, p2;
    to_pstr("Recordilla Player Not Found", p1);
    to_pstr("Recordilla was not detected on this Mac. Download and install the latest Recordilla player beside Mac9Tube?",
            p2);
    ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
    InitCursor();
    if (CautionAlert(140, NULL) == 1)
        updater_install_recordilla();
}

bool updater_busy(void) { return U.state != UP_IDLE; }

void updater_idle(void)
{
    if (U.cleanup_old_pending && TickCount() >= U.cleanup_after_tick) {
        U.cleanup_old_pending = false;
        FSSpec app, old_spec;
        if (get_running_app_spec(&app) &&
            FSMakeFSSpec(app.vRefNum, app.parID, (ConstStr255Param) "\pMac9Tube.old", &old_spec) == noErr)
            FSpDelete(&old_spec);
    }

    if (U.state == UP_DOWNLOADING)
        refresh_prog_win();

    if (U.pending_fallback_web) {
        U.pending_fallback_web = false;
        start_web_check();
        return;
    }

    if (U.pending_fail) {
        char msg[160];
        snprintf(msg, sizeof msg, "%s", U.err_msg[0] ? U.err_msg : "Update failed.");
        bool was_dl = (U.state == UP_DOWNLOADING);
        bool silent = U.silent;
        cancel_transfer();
        close_prog_win();
        if (was_dl || !silent) {
            notify_status(msg);
            show_err(msg);
        }
        return;
    }

    if (U.pending_uptodate) {
        U.pending_uptodate = false;
        if (!U.silent) {
            char body[128];
            snprintf(body, sizeof body, "You are running the latest Mac9Tube (%s).", MAC9TUBE_VERSION);
            notify_status(body);
            Str255 p1, p2;
            to_pstr("Mac9Tube is Up to Date", p1);
            to_pstr(body, p2);
            ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
            InitCursor();
            NoteAlert(137, NULL);
        }
        return;
    }

    if (U.pending_prompt) {
        U.pending_prompt = false;
        char line[220];
        unsigned long kb = U.latest.size ? (unsigned long)(U.latest.size / 1024u) : 1100ul;
        snprintf(line, sizeof line,
                 "Mac9Tube %s is available on GitHub (you have %s). Download (%lu KB over HTTPS) and restart?",
                 U.latest.version, MAC9TUBE_VERSION, kb);
        Str255 p1, p2;
        to_pstr(line, p1);
        to_pstr(U.latest.notes[0] ? U.latest.notes : "New release from GitHub Releases.", p2);
        ParamText(p1, p2, (ConstStringPtr) "\p", (ConstStringPtr) "\p");
        InitCursor();
        if (CautionAlert(139, NULL) == 1)
            start_download();
        return;
    }

    if (U.pending_ver_list) {
        U.pending_ver_list = false;
        if (U.ver_win) {
            int max_top = U.ver_count - 9;
            if (max_top < 0)
                max_top = 0;
            if (U.ver_sb) {
                SetControlMaximum(U.ver_sb, (short)max_top);
                SetControlValue(U.ver_sb, 0);
            }
            if (U.ver_install && U.ver_count > 0)
                ActivateControl(U.ver_install);
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)U.ver_win);
            Rect r;
            GetWindowPortBounds(U.ver_win, &r);
            InvalRect(&r);
            SetPort(saved);
        }
        return;
    }

    if (U.pending_start_dl) {
        U.pending_start_dl = false;
        start_download();
        return;
    }

    if (U.pending_apply) {
        U.pending_apply = false;
        close_prog_win();
        if (U.install_rec)
            apply_recordilla_install();
        else
            apply_and_relaunch();
        return;
    }
}

bool updater_handle_event(EventRecord *ev)
{
    if (!ev)
        return false;

    if (U.ver_win) {
        if (ev->what == updateEvt && (WindowPtr)ev->message == U.ver_win) {
            BeginUpdate(U.ver_win);
            draw_ver_win();
            EndUpdate(U.ver_win);
            return true;
        }
        if (ev->what == activateEvt && (WindowPtr)ev->message == U.ver_win) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)U.ver_win);
            if (U.ver_root) {
                if (ev->modifiers & activeFlag)
                    ActivateControl(U.ver_root);
                else
                    DeactivateControl(U.ver_root);
            }
            SetPort(saved);
            return true;
        }
        if ((ev->what == keyDown || ev->what == autoKey) && FrontWindow() == U.ver_win) {
            unsigned char ch = (unsigned char)(ev->message & charCodeMask);
            if (ch == 0x1B || ((ev->modifiers & cmdKey) && ch == '.')) {
                if (U.state == UP_LIST_API)
                    cancel_transfer();
                close_ver_win();
                return true;
            }
            if ((ch == '\r' || ch == 0x03) && U.ver_sel >= 0 && U.ver_sel < U.ver_count) {
                U.latest = U.ver_list[U.ver_sel];
                close_ver_win();
                start_download();
                return true;
            }
            return true;
        }
        if (ev->what == mouseDown) {
            WindowPtr hw = NULL;
            short part = FindWindow(ev->where, &hw);
            if (hw == U.ver_win) {
                if (FrontWindow() != U.ver_win) {
                    SelectWindow(U.ver_win);
                    return true;
                }
                if (part == inDrag) {
                    Rect lim = qd.screenBits.bounds;
                    InsetRect(&lim, 4, 4);
                    DragWindow(U.ver_win, ev->where, &lim);
                    return true;
                }
                if (part == inGoAway) {
                    if (TrackGoAway(U.ver_win, ev->where)) {
                        if (U.state == UP_LIST_API)
                            cancel_transfer();
                        close_ver_win();
                    }
                    return true;
                }
                if (part == inContent) {
                    GrafPtr saved;
                    GetPort(&saved);
                    SetPort((GrafPtr)U.ver_win);
                    Point pt = ev->where;
                    GlobalToLocal(&pt);
                    SInt16 cp = 0;
                    ControlHandle c = FindControlUnderMouse(pt, U.ver_win, &cp);
                    if (c && c != U.ver_root) {
                        if (c == U.ver_sb) {
                            if (cp == inThumb) {
                                HandleControlClick(c, pt, ev->modifiers, NULL);
                                U.ver_scroll = GetControlValue(c);
                            } else {
                                short v = GetControlValue(c);
                                short mx = GetControlMaximum(c);
                                if (cp == inUpButton)
                                    v--;
                                else if (cp == inDownButton)
                                    v++;
                                else if (cp == inPageUp)
                                    v -= 9;
                                else if (cp == inPageDown)
                                    v += 9;
                                if (v < 0)
                                    v = 0;
                                if (v > mx)
                                    v = mx;
                                SetControlValue(c, v);
                                U.ver_scroll = v;
                            }
                            Rect lr = {32, 16, 212, 320 - 32};
                            InvalRect(&lr);
                        } else if (cp && HandleControlClick(c, pt, ev->modifiers, NULL)) {
                            if (c == U.ver_cancel) {
                                if (U.state == UP_LIST_API)
                                    cancel_transfer();
                                SetPort(saved);
                                close_ver_win();
                                return true;
                            }
                            if (c == U.ver_install && U.ver_sel >= 0 && U.ver_sel < U.ver_count) {
                                U.latest = U.ver_list[U.ver_sel];
                                SetPort(saved);
                                close_ver_win();
                                start_download();
                                return true;
                            }
                        }
                    } else {
                        Rect lbody = {32, 16, 212, 320 - 32};
                        if (PtInRect(pt, &lbody) && U.ver_count > 0) {
                            int row = (pt.v - (lbody.top + 1)) / 20;
                            int idx = U.ver_scroll + row;
                            if (row >= 0 && row < 9 && idx >= 0 && idx < U.ver_count) {
                                unsigned long now = TickCount();
                                bool dbl = (idx == U.ver_click_idx &&
                                            (now - U.ver_click_tick) <= (unsigned long)GetDblTime());
                                U.ver_sel = idx;
                                U.ver_click_idx = idx;
                                U.ver_click_tick = now;
                                InvalRect(&lbody);
                                if (dbl) {
                                    U.latest = U.ver_list[idx];
                                    SetPort(saved);
                                    close_ver_win();
                                    start_download();
                                    return true;
                                }
                            }
                        }
                    }
                    SetPort(saved);
                    return true;
                }
            }
        }
    }

    if (!U.prog_win || !ev)
        return false;

    if (ev->what == updateEvt && (WindowPtr)ev->message == U.prog_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)U.prog_win);
        BeginUpdate(U.prog_win);
        Rect r;
        GetWindowPortBounds(U.prog_win, &r);
        EraseRect(&r);
        DrawControls(U.prog_win);
        EndUpdate(U.prog_win);
        SetPort(saved);
        return true;
    }
    if (ev->what == activateEvt && (WindowPtr)ev->message == U.prog_win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)U.prog_win);
        if (U.prog_root) {
            if (ev->modifiers & activeFlag)
                ActivateControl(U.prog_root);
            else
                DeactivateControl(U.prog_root);
        }
        SetPort(saved);
        return true;
    }
    if (ev->what == mouseDown) {
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != U.prog_win)
            return false;
        if (FrontWindow() != U.prog_win) {
            SelectWindow(U.prog_win);
            return true;
        }
        if (part == inDrag) {
            Rect lim = qd.screenBits.bounds;
            InsetRect(&lim, 4, 4);
            DragWindow(U.prog_win, ev->where, &lim);
            return true;
        }
        if (part == inGoAway) {
            if (TrackGoAway(U.prog_win, ev->where)) {
                cancel_transfer();
                close_prog_win();
                notify_status("Update download cancelled.");
            }
            return true;
        }
        if (part == inContent) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)U.prog_win);
            Point pt = ev->where;
            GlobalToLocal(&pt);
            SInt16 cp = 0;
            ControlHandle c = FindControlUnderMouse(pt, U.prog_win, &cp);
            if (c == U.prog_cancel && cp && HandleControlClick(c, pt, ev->modifiers, NULL)) {
                cancel_transfer();
                close_prog_win();
                notify_status("Update download cancelled.");
            }
            SetPort(saved);
            return true;
        }
    }
    return false;
}

void updater_finish_relaunch(void)
{
    if (!U.relaunch_pending)
        return;
    U.relaunch_pending = false;
    LaunchParamBlockRec lp;
    memset(&lp, 0, sizeof lp);
    lp.launchBlockID = extendedBlock;
    lp.launchEPBLength = extendedBlockLen;
    lp.launchControlFlags = (LaunchFlags)(launchContinue | 0x0800);
    lp.launchAppSpec = &U.relaunch_spec;
    (void)LaunchApplication(&lp);
}
