/* In-memory debug ring-buffer logger and native Mac OS 9 Debug Log window. */
#include "debug_log.h"

#include "core/core.h"
#include "platform/macos9/appearance.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    kDbgMaxLines = 180,
    kDbgLineCap = 160,
    kDbgW = 560,
    kDbgH = 324,
    kDbgRowH = 13,
    kDbgVisibleRows = 19
};

static struct {
    bool inited;
    bool verbose;
    unsigned long start_tick;

    char lines[kDbgMaxLines][kDbgLineCap];
    int head;
    int count;

    WindowPtr win;
    ControlHandle root;
    ControlHandle ctl_scroll;
    ControlHandle btn_clear;
    ControlHandle btn_copy;
    ControlHandle btn_save;
    ControlHandle btn_close;
    Rect log_rect;
    Rect log_body_rect;
    int scroll_top;
    unsigned long last_stats_tick;
    char stats_line[160];

    DbgStatsFn stats_fn;
    DbgActionFn copy_report_fn;
    DbgActionFn save_report_fn;
} g_dbg;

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

static void dbg_inval_rect(const Rect *r)
{
    if (!g_dbg.win || !r)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_dbg.win);
    InvalRect(r);
    SetPort(saved);
}

static void dbg_update_scrollbar(void)
{
    if (!g_dbg.ctl_scroll)
        return;
    int max_top = g_dbg.count - kDbgVisibleRows;
    if (max_top < 0)
        max_top = 0;
    if (g_dbg.scroll_top > max_top)
        g_dbg.scroll_top = max_top;
    if (g_dbg.scroll_top < 0)
        g_dbg.scroll_top = 0;
    SetControlMaximum(g_dbg.ctl_scroll, (short)max_top);
    SetControlValue(g_dbg.ctl_scroll, (short)g_dbg.scroll_top);
}

void dbg_init(void)
{
    if (g_dbg.inited)
        return;
    g_dbg.inited = true;
    g_dbg.start_tick = TickCount();
}

bool dbg_verbose(void) { return g_dbg.verbose; }
void dbg_set_verbose(bool on) { g_dbg.verbose = on; }
int dbg_line_count(void) { return g_dbg.count; }

void dbg_log(const char *cat, const char *fmt, ...)
{
    if (!g_dbg.inited)
        dbg_init();
    if (!fmt)
        return;

    int prev_max = g_dbg.count - kDbgVisibleRows;
    if (prev_max < 0)
        prev_max = 0;
    bool at_bottom = (g_dbg.scroll_top >= prev_max);

    unsigned long dt = TickCount() - g_dbg.start_tick;
    unsigned long tenths = (dt * 10UL) / 60UL;
    unsigned long sec = tenths / 10UL;
    unsigned long mm = sec / 60UL;
    unsigned long ss = sec % 60UL;
    unsigned long tt = tenths % 10UL;

    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    int slot;
    if (g_dbg.count < kDbgMaxLines) {
        slot = (g_dbg.head + g_dbg.count) % kDbgMaxLines;
        g_dbg.count++;
    } else {
        slot = g_dbg.head;
        g_dbg.head = (g_dbg.head + 1) % kDbgMaxLines;
    }
    snprintf(g_dbg.lines[slot], kDbgLineCap, "[%02lu:%02lu.%lu] [%s] %s", mm, ss, tt, cat ? cat : "LOG", msg);

    if (g_dbg.win) {
        if (at_bottom) {
            int new_max = g_dbg.count - kDbgVisibleRows;
            g_dbg.scroll_top = new_max > 0 ? new_max : 0;
        }
        dbg_update_scrollbar();
        dbg_inval_rect(&g_dbg.log_body_rect);
    }
}

void dbg_clear(void)
{
    g_dbg.head = 0;
    g_dbg.count = 0;
    g_dbg.scroll_top = 0;
    if (g_dbg.win) {
        dbg_update_scrollbar();
        dbg_inval_rect(&g_dbg.log_body_rect);
    }
}

static void build_report_buf(AuBuf *out, const char *extra_header)
{
    au_buf_init(out);
    if (extra_header && extra_header[0]) {
        au_buf_puts(out, extra_header);
        if (out->len > 0 && out->data[out->len - 1] != '\r')
            au_buf_putc(out, '\r');
        au_buf_puts(out, "--- Debug Log ---\r");
    }
    for (int i = 0; i < g_dbg.count; i++) {
        int slot = (g_dbg.head + i) % kDbgMaxLines;
        au_buf_puts(out, g_dbg.lines[slot]);
        au_buf_putc(out, '\r');
    }
}

void dbg_format_report_lf(AuBuf *out, const char *extra_header)
{
    au_buf_init(out);
    if (extra_header && extra_header[0]) {
        for (const char *p = extra_header; *p; p++)
            au_buf_putc(out, (*p == '\r') ? '\n' : *p);
        if (out->len > 0 && out->data[out->len - 1] != '\n')
            au_buf_putc(out, '\n');
        au_buf_puts(out, "--- Debug Log ---\n");
    }
    for (int i = 0; i < g_dbg.count; i++) {
        int slot = (g_dbg.head + i) % kDbgMaxLines;
        au_buf_puts(out, g_dbg.lines[slot]);
        au_buf_putc(out, '\n');
    }
}

bool dbg_copy_to_clipboard(const char *extra_header)
{
    AuBuf b;
    build_report_buf(&b, extra_header);
    bool ok = false;
    if (b.data && b.len > 0) {
        ZeroScrap();
        ok = (PutScrap((long)b.len, 'TEXT', b.data) == noErr);
    }
    au_buf_free(&b);
    return ok;
}

bool dbg_save_to_file(const char *extra_header)
{
    FSSpec spec;
    OSErr err = FSMakeFSSpec(0, 0, (ConstStr255Param) "\pMac9Tube Debug Log.txt", &spec);
    if (err != noErr && err != fnfErr)
        return false;
    (void)FSpCreate(&spec, 'ttxt', 'TEXT', smSystemScript);
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdWrPerm, &ref) != noErr)
        return false;

    AuBuf b;
    build_report_buf(&b, extra_header);
    bool ok = false;
    if (b.data && b.len > 0) {
        long cnt = (long)b.len;
        SetFPos(ref, fsFromStart, 0);
        ok = (FSWrite(ref, &cnt, b.data) == noErr);
        SetEOF(ref, cnt);
    }
    FSClose(ref);
    FlushVol(NULL, spec.vRefNum);
    au_buf_free(&b);
    return ok;
}

/* ---- Native Mac OS 9 Debug Log Window ---- */

static void draw_dbg_truncated(const char *s, short x, short y, short max_w)
{
    if (!s || !s[0] || max_w <= 8)
        return;
    char tmp[160];
    size_t n = strlen(s);
    if (n >= sizeof tmp)
        n = sizeof(tmp) - 1;
    memcpy(tmp, s, n);
    tmp[n] = 0;
    Str255 ps;
    to_pstr(tmp, ps);
    while (n > 3 && StringWidth(ps) > max_w) {
        n--;
        tmp[n] = 0;
        tmp[n - 1] = '.';
        tmp[n - 2] = '.';
        to_pstr(tmp, ps);
    }
    MoveTo(x, y);
    DrawString(ps);
}

static void draw_dbg_win(void)
{
    if (!g_dbg.win)
        return;
    Rect bounds;
    GetWindowPortBounds(g_dbg.win, &bounds);
    EraseRect(&bounds);

    RGBColor white = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor alt = {0xF5F5, 0xF7F7, 0xFAFA};
    RGBColor border = {0x8080, 0x8080, 0x8080};
    RGBColor red = {0xB0B0, 0x1818, 0x1818};
    RGBColor blue = {0x1A1A, 0x4E4E, 0x9A9A};
    RGBColor black = {0, 0, 0};

    /* Top live telemetry bar */
    TextFont(3);
    TextSize(9);
    TextFace(bold);
    RGBForeColor(&black);
    draw_dbg_truncated(g_dbg.stats_line[0] ? g_dbg.stats_line : "Mac9Tube Debug Console", 10, 18, (short)(kDbgW - 20));

    /* Log viewport */
    RGBBackColor(&white);
    EraseRect(&g_dbg.log_body_rect);

    TextFont(4); /* Monaco monospace */
    TextSize(9);
    TextFace(0);

    short max_w = (short)(g_dbg.log_body_rect.right - g_dbg.log_body_rect.left - 8);
    for (int row = 0; row < kDbgVisibleRows; row++) {
        int idx = g_dbg.scroll_top + row;
        if (idx >= g_dbg.count)
            break;
        int slot = (g_dbg.head + idx) % kDbgMaxLines;
        const char *line = g_dbg.lines[slot];

        Rect rr;
        rr.left = (short)(g_dbg.log_body_rect.left + 1);
        rr.right = (short)(g_dbg.log_body_rect.right - 1);
        rr.top = (short)(g_dbg.log_body_rect.top + 2 + row * kDbgRowH);
        rr.bottom = (short)(rr.top + kDbgRowH);

        RGBBackColor((row & 1) ? &alt : &white);
        EraseRect(&rr);

        if (strstr(line, "403") || strstr(line, "error") || strstr(line, "ERR") || strstr(line, "fail"))
            RGBForeColor(&red);
        else if (strstr(line, "[PLAY]") || strstr(line, "[YT]"))
            RGBForeColor(&blue);
        else
            RGBForeColor(&black);

        draw_dbg_truncated(line, (short)(rr.left + 4), (short)(rr.top + 10), max_w);
    }

    RGBForeColor(&border);
    FrameRect(&g_dbg.log_rect);
    ForeColor(blackColor);
    BackColor(whiteColor);

    DrawControls(g_dbg.win);
}

static pascal void dbg_scroll_action(ControlHandle ctl, SInt16 part)
{
    short v = GetControlValue(ctl);
    short mx = GetControlMaximum(ctl);
    if (part == inUpButton)
        v--;
    else if (part == inDownButton)
        v++;
    else if (part == inPageUp)
        v -= kDbgVisibleRows;
    else if (part == inPageDown)
        v += kDbgVisibleRows;
    if (v < 0)
        v = 0;
    if (v > mx)
        v = mx;
    if (v != GetControlValue(ctl)) {
        SetControlValue(ctl, v);
        g_dbg.scroll_top = v;
        dbg_inval_rect(&g_dbg.log_body_rect);
    }
}

void dbg_win_open(DbgStatsFn stats_fn, DbgActionFn copy_report_fn, DbgActionFn save_report_fn)
{
    g_dbg.stats_fn = stats_fn;
    g_dbg.copy_report_fn = copy_report_fn;
    g_dbg.save_report_fn = save_report_fn;

    if (g_dbg.win) {
        SelectWindow(g_dbg.win);
        if (g_dbg.stats_fn)
            g_dbg.stats_fn(g_dbg.stats_line, sizeof g_dbg.stats_line);
        dbg_update_scrollbar();
        Rect r;
        GetWindowPortBounds(g_dbg.win, &r);
        dbg_inval_rect(&r);
        return;
    }

    Rect sr = qd.screenBits.bounds;
    short left = (short)((sr.left + sr.right - kDbgW) / 2);
    short top = (short)((sr.top + sr.bottom - kDbgH) / 2);
    if (top < 44)
        top = 44;
    if (left < 8)
        left = 8;
    Rect wr = {top, left, (short)(top + kDbgH), (short)(left + kDbgW)};

    g_dbg.win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pMac9Tube Debug Log", true, noGrowDocProc, (WindowPtr)-1,
                           true, 0);
    if (!g_dbg.win)
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)g_dbg.win);
    SetThemeWindowBackground(g_dbg.win, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(g_dbg.win, &g_dbg.root);

    SetRect(&g_dbg.log_rect, 10, 26, kDbgW - 10, 26 + kDbgVisibleRows * kDbgRowH + 5);
    SetRect(&g_dbg.log_body_rect, g_dbg.log_rect.left, g_dbg.log_rect.top, (short)(g_dbg.log_rect.right - 16),
            g_dbg.log_rect.bottom);
    Rect r_sb = {g_dbg.log_rect.top, (short)(g_dbg.log_rect.right - 16), g_dbg.log_rect.bottom, g_dbg.log_rect.right};
    g_dbg.ctl_scroll = NewControl(g_dbg.win, &r_sb, (ConstStr255Param) "\p", true, 0, 0, 0, scrollBarProc, 0);
    EmbedControl(g_dbg.ctl_scroll, g_dbg.root);

    short by0 = kDbgH - 30;
    short by1 = kDbgH - 10;
    Rect r_clr = {by0, 10, by1, 76};
    Rect r_cpy = {by0, 84, by1, 184};
    Rect r_sav = {by0, 192, by1, 276};
    Rect r_cls = {by0, kDbgW - 84, by1, kDbgW - 10};

    g_dbg.btn_clear = NewControl(g_dbg.win, &r_clr, (ConstStr255Param) "\pClear", true, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    g_dbg.btn_copy = NewControl(g_dbg.win, &r_cpy, (ConstStr255Param) "\pCopy Report", true, 0, 0, 0,
                                kAuControlPushButtonProc, 0);
    g_dbg.btn_save = NewControl(g_dbg.win, &r_sav, (ConstStr255Param) "\pSave Log", true, 0, 0, 0,
                                kAuControlPushButtonProc, 0);
    g_dbg.btn_close = NewControl(g_dbg.win, &r_cls, (ConstStr255Param) "\pClose", true, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    EmbedControl(g_dbg.btn_clear, g_dbg.root);
    EmbedControl(g_dbg.btn_copy, g_dbg.root);
    EmbedControl(g_dbg.btn_save, g_dbg.root);
    EmbedControl(g_dbg.btn_close, g_dbg.root);
    Boolean yes = true;
    SetControlData(g_dbg.btn_close, 0, kAuControlPushButtonDefaultTag, sizeof yes, (Ptr)&yes);

    int max_top = g_dbg.count - kDbgVisibleRows;
    g_dbg.scroll_top = max_top > 0 ? max_top : 0;
    dbg_update_scrollbar();

    g_dbg.last_stats_tick = TickCount();
    if (g_dbg.stats_fn)
        g_dbg.stats_fn(g_dbg.stats_line, sizeof g_dbg.stats_line);
    draw_dbg_win();
    SetPort(saved);
}

void dbg_win_close(void)
{
    if (!g_dbg.win)
        return;
    WindowPtr w = g_dbg.win;
    g_dbg.win = NULL;
    g_dbg.root = NULL;
    g_dbg.ctl_scroll = NULL;
    g_dbg.btn_clear = NULL;
    g_dbg.btn_copy = NULL;
    g_dbg.btn_save = NULL;
    g_dbg.btn_close = NULL;
    DisposeWindow(w);
}

bool dbg_win_is_open(void) { return g_dbg.win != NULL; }

void dbg_win_idle(void)
{
    if (!g_dbg.win || !g_dbg.stats_fn)
        return;
    unsigned long now = TickCount();
    if ((now - g_dbg.last_stats_tick) < 60UL)
        return;
    g_dbg.last_stats_tick = now;
    g_dbg.stats_fn(g_dbg.stats_line, sizeof g_dbg.stats_line);
    Rect r = {0, 0, 24, kDbgW};
    dbg_inval_rect(&r);
}

bool dbg_win_handle_event(const EventRecord *ev)
{
    if (!g_dbg.win || !ev)
        return false;
    if (ev->what == updateEvt && (WindowPtr)ev->message == g_dbg.win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)g_dbg.win);
        BeginUpdate(g_dbg.win);
        draw_dbg_win();
        EndUpdate(g_dbg.win);
        SetPort(saved);
        return true;
    }
    if (ev->what == activateEvt && (WindowPtr)ev->message == g_dbg.win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)g_dbg.win);
        if (g_dbg.root) {
            if (ev->modifiers & activeFlag)
                ActivateControl(g_dbg.root);
            else
                DeactivateControl(g_dbg.root);
        }
        SetPort(saved);
        return true;
    }
    if ((ev->what == keyDown || ev->what == autoKey) && FrontWindow() == g_dbg.win) {
        unsigned char ch = (unsigned char)(ev->message & charCodeMask);
        if (ch == '\r' || ch == 0x03 || ch == 0x1B ||
            ((ev->modifiers & cmdKey) && (ch == '.' || ch == 'w' || ch == 'W' || ch == 'd' || ch == 'D'))) {
            dbg_win_close();
            return true;
        }
        if ((ev->modifiers & cmdKey) && (ch == 'c' || ch == 'C')) {
            if (g_dbg.copy_report_fn)
                g_dbg.copy_report_fn();
            return true;
        }
        return true;
    }
    if (ev->what == mouseDown) {
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != g_dbg.win)
            return false;
        if (FrontWindow() != g_dbg.win) {
            SelectWindow(g_dbg.win);
            return true;
        }
        if (part == inDrag) {
            Rect lim = qd.screenBits.bounds;
            InsetRect(&lim, 4, 4);
            DragWindow(g_dbg.win, ev->where, &lim);
            return true;
        }
        if (part == inGoAway) {
            if (TrackGoAway(g_dbg.win, ev->where))
                dbg_win_close();
            return true;
        }
        if (part == inContent) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)g_dbg.win);
            Point pt = ev->where;
            GlobalToLocal(&pt);
            SInt16 cp = 0;
            ControlHandle c = FindControlUnderMouse(pt, g_dbg.win, &cp);
            if (c == g_dbg.ctl_scroll) {
                ControlActionUPP upp = NewControlActionUPP(dbg_scroll_action);
                if (cp == inThumb) {
                    HandleControlClick(c, pt, ev->modifiers, NULL);
                    g_dbg.scroll_top = GetControlValue(c);
                    dbg_inval_rect(&g_dbg.log_body_rect);
                } else {
                    TrackControl(c, pt, upp);
                }
                DisposeControlActionUPP(upp);
            } else if (c && cp && HandleControlClick(c, pt, ev->modifiers, (ControlActionUPP)-1)) {
                SetPort(saved);
                if (c == g_dbg.btn_close)
                    dbg_win_close();
                else if (c == g_dbg.btn_clear)
                    dbg_clear();
                else if (c == g_dbg.btn_copy && g_dbg.copy_report_fn)
                    g_dbg.copy_report_fn();
                else if (c == g_dbg.btn_save && g_dbg.save_report_fn)
                    g_dbg.save_report_fn();
                return true;
            }
            SetPort(saved);
            return true;
        }
    }
    return false;
}
