/* Persistent preferences and native Mac OS 9 Appearance Preferences window. */
#include "prefs.h"
#include "prefs_extra.h"
#include "updater.h"

#include "platform/macos9/appearance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    kResMenuID = 131,
    kPrefsW = 440,
    kPrefsH = 330,
    kExtRowH = 18,
    kExtVisibleRows = 10
};

static const int kResTable[5] = {144, 240, 360, 480, 720};

static int res_to_menu_item(int res)
{
    for (int i = 0; i < 5; i++) {
        if (kResTable[i] == res)
            return i + 1;
    }
    return 2; /* 240p default */
}

static int menu_item_to_res(int item)
{
    if (item >= 1 && item <= 5)
        return kResTable[item - 1];
    return 240;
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

void prefs_defaults(Mac9Prefs *p)
{
    if (!p)
        return;
    p->default_video = false;
    p->video_res = 360; /* 360p muxed (with audio) by default for stability */
    p->play_fullscreen = false;
    p->auto_next = true;
    p->buffer_full_ram = false; /* quiet live stream by default (no HDD, no full download) */
    p->use_recordilla = true;   /* use embedded Recordilla player engine */
    p->low_bw_audio = false;    /* 128k AAC-LC (itag 140) by default; true = 48k HE-AAC (itag 139) */
    p->check_updates = true;
    p->ext_tab = false;
}

static bool get_prefs_spec(FSSpec *out)
{
    short vref = 0;
    long dir = 0;
    if (FindFolder(-32768, 'pref', true, &vref, &dir) != noErr)
        return false;
    OSErr err = FSMakeFSSpec(vref, dir, (ConstStr255Param) "\pMac9Tube Prefs", out);
    return err == noErr || err == fnfErr;
}

void prefs_load(Mac9Prefs *p)
{
    prefs_defaults(p);
    FSSpec spec;
    if (!get_prefs_spec(&spec))
        return;
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdPerm, &ref) != noErr)
        return;
    char buf[512];
    long cnt = (long)(sizeof(buf) - 1);
    (void)FSRead(ref, &cnt, buf);
    FSClose(ref);
    if (cnt <= 0)
        return;
    buf[cnt] = 0;

    char *line = buf;
    while (line && *line) {
        char *nl = strpbrk(line, "\r\n");
        if (nl)
            *nl = 0;
        if (strncmp(line, "default_video=", 14) == 0) {
            p->default_video = atoi(line + 14) != 0;
        } else if (strncmp(line, "video_res=", 10) == 0) {
            int r = atoi(line + 10);
            if (r == 144 || r == 240 || r == 360 || r == 480 || r == 720)
                p->video_res = r;
        } else if (strncmp(line, "play_fullscreen=", 16) == 0) {
            p->play_fullscreen = atoi(line + 16) != 0;
        } else if (strncmp(line, "auto_next=", 10) == 0) {
            p->auto_next = atoi(line + 10) != 0;
        } else if (strncmp(line, "buffer_full_ram=", 16) == 0) {
            p->buffer_full_ram = atoi(line + 16) != 0;
        } else if (strncmp(line, "use_recordilla=", 15) == 0) {
            p->use_recordilla = atoi(line + 15) != 0;
        } else if (strncmp(line, "low_bw_audio=", 13) == 0) {
            p->low_bw_audio = atoi(line + 13) != 0;
        } else if (strncmp(line, "check_updates=", 14) == 0) {
            p->check_updates = atoi(line + 14) != 0;
        } else if (strncmp(line, "ext_tab=", 8) == 0) {
            p->ext_tab = atoi(line + 8) != 0;
        }
        if (!nl)
            break;
        line = nl + 1;
        while (*line == '\r' || *line == '\n')
            line++;
    }
}

void prefs_save(const Mac9Prefs *p)
{
    if (!p)
        return;
    FSSpec spec;
    if (!get_prefs_spec(&spec))
        return;
    (void)FSpCreate(&spec, 'M9TB', 'TEXT', smSystemScript);
    short ref = 0;
    if (FSpOpenDF(&spec, fsRdWrPerm, &ref) != noErr)
        return;
    char buf[320];
    int n = snprintf(buf, sizeof buf,
                     "default_video=%d\rvideo_res=%d\rplay_fullscreen=%d\rauto_next=%d\rbuffer_full_ram=%d\r"
                     "use_recordilla=%d\rlow_bw_audio=%d\rcheck_updates=%d\rext_tab=%d\r",
                     p->default_video ? 1 : 0, p->video_res, p->play_fullscreen ? 1 : 0, p->auto_next ? 1 : 0,
                     p->buffer_full_ram ? 1 : 0, p->use_recordilla ? 1 : 0, p->low_bw_audio ? 1 : 0,
                     p->check_updates ? 1 : 0, p->ext_tab ? 1 : 0);
    if (n > 0) {
        long cnt = (long)n;
        SetFPos(ref, fsFromStart, 0);
        FSWrite(ref, &cnt, buf);
        SetEOF(ref, cnt);
    }
    FSClose(ref);
    FlushVol(NULL, spec.vRefNum);
}

/* ---- Native Mac OS 9 Preferences Window ---- */

static struct {
    WindowPtr win;
    ControlHandle root;

    /* General tab controls */
    ControlHandle chk_vid;
    ControlHandle pop_res;
    ControlHandle chk_fs;
    ControlHandle chk_next;
    ControlHandle chk_ram;
    ControlHandle chk_rec;
    ControlHandle chk_upd;
    ControlHandle btn_ext_trig;

    /* Extra tab controls */
    ControlHandle ctl_ext_scroll;
    ControlHandle btn_ext_play;
    ControlHandle btn_ext_rand;
    ControlHandle btn_ext_all;

    /* Shared bottom buttons */
    ControlHandle btn_versions;
    ControlHandle btn_ok;
    ControlHandle btn_cancel;

    /* Tab & list state */
    int active_tab;
    bool ext_unlocked;
    Rect tab_gen_rect;
    Rect tab_ext_rect;
    Rect panel_rect;
    Rect ext_list_rect;
    Rect ext_body_rect;
    int ext_sel;
    int ext_scroll;
    int ext_last_click_idx;
    unsigned long ext_last_click_tick;

    Mac9Prefs *prefs;
    void (*on_changed)(void);
    PrefsExtPlayFn on_ext_play;
} PW;

bool prefs_win_is_open(void) { return PW.win != NULL; }

int prefs_ext_count(void) { return PREFS_EXT_COUNT; }

void prefs_ext_get(int idx, char *ep, size_t ep_cap, char *title, size_t title_cap, char *artist, size_t artist_cap,
                   char *vid, size_t vid_cap)
{
    prefs_ext_item(idx, ep, ep_cap, title, title_cap, artist, artist_cap, vid, vid_cap);
}

void prefs_win_close(void)
{
    if (!PW.win)
        return;
    WindowPtr w = PW.win;
    memset(&PW, 0, sizeof PW);
    DisposeWindow(w);
}

static void inval_prefs_rect(const Rect *r)
{
    if (!PW.win || !r)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)PW.win);
    InvalRect(r);
    SetPort(saved);
}

static void update_ext_scrollbar(void)
{
    if (!PW.ctl_ext_scroll)
        return;
    int max_top = PREFS_EXT_COUNT - kExtVisibleRows;
    if (max_top < 0)
        max_top = 0;
    if (PW.ext_scroll > max_top)
        PW.ext_scroll = max_top;
    if (PW.ext_scroll < 0)
        PW.ext_scroll = 0;
    SetControlMaximum(PW.ctl_ext_scroll, (short)max_top);
    SetControlValue(PW.ctl_ext_scroll, (short)PW.ext_scroll);
}

static void ensure_ext_sel_visible(void)
{
    if (PW.ext_sel < 0)
        PW.ext_sel = 0;
    if (PW.ext_sel >= PREFS_EXT_COUNT)
        PW.ext_sel = PREFS_EXT_COUNT - 1;
    if (PW.ext_sel < PW.ext_scroll)
        PW.ext_scroll = PW.ext_sel;
    else if (PW.ext_sel >= PW.ext_scroll + kExtVisibleRows)
        PW.ext_scroll = PW.ext_sel - kExtVisibleRows + 1;
    update_ext_scrollbar();
}

static void apply_tab_visibility(void)
{
    if (!PW.win)
        return;
    Boolean gen = (PW.active_tab == 0) ? true : false;
    Boolean ext = (PW.active_tab == 1) ? true : false;

    SetControlVisibility(PW.chk_vid, gen, false);
    SetControlVisibility(PW.pop_res, gen, false);
    SetControlVisibility(PW.chk_fs, gen, false);
    SetControlVisibility(PW.chk_next, gen, false);
    SetControlVisibility(PW.chk_ram, gen, false);
    SetControlVisibility(PW.chk_rec, gen, false);
    SetControlVisibility(PW.chk_upd, gen, false);
    SetControlVisibility(PW.btn_ext_trig, gen, false);

    SetControlVisibility(PW.ctl_ext_scroll, ext, false);
    SetControlVisibility(PW.btn_ext_play, ext, false);
    SetControlVisibility(PW.btn_ext_rand, ext, false);
    SetControlVisibility(PW.btn_ext_all, ext, false);

    Rect r;
    GetWindowPortBounds(PW.win, &r);
    inval_prefs_rect(&r);
}

static void draw_tab_button(const Rect *r, const char *label, bool active, bool accent)
{
    RGBColor fill_act = {0xEEEE, 0xEEEE, 0xEEEE};
    RGBColor fill_inact = {0xD4D4, 0xD4D4, 0xD4D4};
    RGBColor border = {0x5555, 0x5555, 0x5555};
    RGBColor hi = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor acc = {0xC800, 0x1800, 0x7000};
    RGBColor black = {0x0000, 0x0000, 0x0000};

    Rect box = *r;
    if (!active)
        box.top += 2;

    RGBForeColor(active ? &fill_act : &fill_inact);
    PaintRect(&box);

    RGBForeColor(&border);
    MoveTo(box.left, box.bottom);
    LineTo(box.left, (short)(box.top + 2));
    LineTo((short)(box.left + 2), box.top);
    LineTo((short)(box.right - 2), box.top);
    LineTo(box.right, (short)(box.top + 2));
    LineTo(box.right, box.bottom);

    RGBForeColor(&hi);
    MoveTo((short)(box.left + 1), (short)(box.bottom - 1));
    LineTo((short)(box.left + 1), (short)(box.top + 2));
    LineTo((short)(box.left + 2), (short)(box.top + 1));
    LineTo((short)(box.right - 2), (short)(box.top + 1));

    TextFont(0);
    TextSize(12);
    TextFace(active ? bold : 0);
    RGBForeColor((accent && active) ? &acc : &black);
    Str255 ps;
    to_pstr(label, ps);
    short tw = StringWidth(ps);
    short tx = (short)((box.left + box.right - tw) / 2);
    short ty = (short)(box.bottom - 6);
    MoveTo(tx, ty);
    DrawString(ps);
}

static void draw_ext_list(void)
{
    RGBColor white = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor alt = {0xFBF0, 0xF2F0, 0xF7F0};
    RGBColor sel_bg = {0xC800, 0x1800, 0x7000};
    RGBColor border = {0x6666, 0x6666, 0x6666};
    RGBColor black = {0x0000, 0x0000, 0x0000};
    RGBColor dim = {0x6060, 0x6060, 0x6060};

    RGBForeColor(&white);
    PaintRect(&PW.ext_body_rect);
    RGBForeColor(&border);
    FrameRect(&PW.ext_list_rect);

    TextFont(3);
    TextSize(9);

    for (int row = 0; row < kExtVisibleRows; row++) {
        int idx = PW.ext_scroll + row;
        if (idx >= PREFS_EXT_COUNT)
            break;

        char ep[12], title[80], artist[64], vid[16];
        prefs_ext_item(idx, ep, sizeof ep, title, sizeof title, artist, sizeof artist, vid, sizeof vid);

        Rect rr;
        rr.left = (short)(PW.ext_body_rect.left + 1);
        rr.right = (short)(PW.ext_body_rect.right - 1);
        rr.top = (short)(PW.ext_body_rect.top + 1 + row * kExtRowH);
        rr.bottom = (short)(rr.top + kExtRowH);

        bool sel = (idx == PW.ext_sel);
        if (sel) {
            RGBForeColor(&sel_bg);
            PaintRect(&rr);
        } else if ((idx & 1) != 0) {
            RGBForeColor(&alt);
            PaintRect(&rr);
        }

        short baseline = (short)(rr.top + 13);

        char art_short[26];
        snprintf(art_short, sizeof art_short, "%s", artist);
        Str255 pa;
        to_pstr(art_short, pa);
        short aw = StringWidth(pa);
        short ax = (short)(rr.right - aw - 6);
        if (ax < rr.left + 160)
            ax = (short)(rr.left + 160);

        char left_txt[96];
        snprintf(left_txt, sizeof left_txt, "%s  %s", ep, title);
        Str255 pt;
        to_pstr(left_txt, pt);
        short max_lw = (short)(ax - rr.left - 10);
        while (pt[0] > 3 && StringWidth(pt) > max_lw) {
            pt[0]--;
            pt[pt[0]] = '.';
        }

        TextFace(sel ? bold : 0);
        RGBForeColor(sel ? &white : &black);
        MoveTo((short)(rr.left + 6), baseline);
        DrawString(pt);

        TextFace(0);
        RGBForeColor(sel ? &white : &dim);
        MoveTo(ax, baseline);
        DrawString(pa);
    }

    ForeColor(blackColor);
    BackColor(whiteColor);
}

static void draw_prefs_window(void)
{
    Rect bounds;
    GetWindowPortBounds(PW.win, &bounds);
    EraseRect(&bounds);

    RGBColor panel_bg = {0xEEEE, 0xEEEE, 0xEEEE};
    RGBColor border = {0x5555, 0x5555, 0x5555};
    RGBColor hi = {0xFFFF, 0xFFFF, 0xFFFF};
    RGBColor acc = {0xC800, 0x1800, 0x7000};

    RGBForeColor(&panel_bg);
    PaintRect(&PW.panel_rect);
    RGBForeColor(&border);
    FrameRect(&PW.panel_rect);
    RGBForeColor(&hi);
    MoveTo((short)(PW.panel_rect.left + 1), (short)(PW.panel_rect.bottom - 2));
    LineTo((short)(PW.panel_rect.left + 1), (short)(PW.panel_rect.top + 1));
    LineTo((short)(PW.panel_rect.right - 2), (short)(PW.panel_rect.top + 1));

    draw_tab_button(&PW.tab_gen_rect, "General", PW.active_tab == 0, false);
    if (PW.ext_unlocked) {
        char tab_lbl[32];
        prefs_ext_str(kExtTab, sizeof kExtTab, 0x33u, tab_lbl, sizeof tab_lbl);
        draw_tab_button(&PW.tab_ext_rect, tab_lbl, PW.active_tab == 1, true);
    }

    const Rect *act = (PW.active_tab == 1 && PW.ext_unlocked) ? &PW.tab_ext_rect : &PW.tab_gen_rect;
    RGBForeColor(&panel_bg);
    MoveTo((short)(act->left + 1), PW.panel_rect.top);
    LineTo((short)(act->right - 1), PW.panel_rect.top);
    MoveTo((short)(act->left + 1), (short)(PW.panel_rect.top + 1));
    LineTo((short)(act->right - 1), (short)(PW.panel_rect.top + 1));

    if (PW.active_tab == 1 && PW.ext_unlocked) {
        char hdr[96];
        Str255 ph;
        prefs_ext_str(kExtHdr, sizeof kExtHdr, 0x47u, hdr, sizeof hdr);
        to_pstr(hdr, ph);
        TextFont(3);
        TextSize(10);
        TextFace(bold);
        RGBForeColor(&acc);
        MoveTo((short)(PW.ext_list_rect.left + 2), 48);
        DrawString(ph);
        TextFace(0);
        ForeColor(blackColor);
        draw_ext_list();
    }

    ForeColor(blackColor);
    BackColor(whiteColor);
    DrawControls(PW.win);
}

static pascal void ext_scroll_action(ControlHandle ctl, SInt16 part)
{
    int delta = 0;
    if (part == inUpButton)
        delta = -1;
    else if (part == inDownButton)
        delta = 1;
    else if (part == inPageUp)
        delta = -(kExtVisibleRows - 1);
    else if (part == inPageDown)
        delta = kExtVisibleRows - 1;
    if (delta == 0)
        return;
    PW.ext_scroll += delta;
    update_ext_scrollbar();
    (void)ctl;
    draw_ext_list();
}

static void trigger_ext_play(int idx, bool load_all)
{
    if (idx < 0 || idx >= PREFS_EXT_COUNT)
        return;
    PrefsExtPlayFn cb = PW.on_ext_play;
    if (cb)
        cb(idx, load_all);
}

static void save_and_close(void)
{
    if (PW.prefs) {
        PW.prefs->default_video = GetControlValue(PW.chk_vid) != 0;
        PW.prefs->video_res = menu_item_to_res(GetControlValue(PW.pop_res));
        PW.prefs->play_fullscreen = GetControlValue(PW.chk_fs) != 0;
        PW.prefs->auto_next = GetControlValue(PW.chk_next) != 0;
        PW.prefs->buffer_full_ram = GetControlValue(PW.chk_ram) != 0;
        PW.prefs->use_recordilla = GetControlValue(PW.chk_rec) != 0;
        PW.prefs->check_updates = GetControlValue(PW.chk_upd) != 0;
        PW.prefs->ext_tab = PW.ext_unlocked;
        prefs_save(PW.prefs);
    }
    void (*cb)(void) = PW.on_changed;
    prefs_win_close();
    if (cb)
        cb();
}

void prefs_win_open(Mac9Prefs *prefs, void (*on_changed)(void), PrefsExtPlayFn on_ext_play)
{
    if (PW.win) {
        SelectWindow(PW.win);
        return;
    }
    memset(&PW, 0, sizeof PW);
    PW.prefs = prefs;
    PW.on_changed = on_changed;
    PW.on_ext_play = on_ext_play;
    PW.ext_unlocked = prefs ? prefs->ext_tab : false;
    PW.active_tab = 0;
    PW.ext_sel = 0;
    PW.ext_scroll = 0;
    PW.ext_last_click_idx = -1;

    Rect sr = qd.screenBits.bounds;
    short left = (short)((sr.left + sr.right - kPrefsW) / 2);
    short top = (short)((sr.top + sr.bottom - kPrefsH) / 2);
    if (top < 44)
        top = 44;
    Rect wr = {top, left, (short)(top + kPrefsH), (short)(left + kPrefsW)};

    PW.win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pPreferences", true, noGrowDocProc, (WindowPtr)-1, true, 0);
    if (!PW.win)
        return;

    SetRect(&PW.tab_gen_rect, 16, 8, 102, 30);
    SetRect(&PW.tab_ext_rect, 106, 8, 214, 30);
    SetRect(&PW.panel_rect, 12, 30, kPrefsW - 12, kPrefsH - 46);
    SetRect(&PW.ext_list_rect, 22, 56, kPrefsW - 22, 56 + kExtVisibleRows * kExtRowH + 2);
    SetRect(&PW.ext_body_rect, PW.ext_list_rect.left, PW.ext_list_rect.top, (short)(PW.ext_list_rect.right - 16),
            PW.ext_list_rect.bottom);

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)PW.win);
    SetThemeWindowBackground(PW.win, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(PW.win, &PW.root);

    Rect r_vid = {44, 24, 64, kPrefsW - 24};
    PW.chk_vid = NewControl(PW.win, &r_vid, (ConstStr255Param) "\pPlay video (MP4)", true,
                            (prefs && prefs->default_video) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_vid, PW.root);

    Rect r_res = {72, 24, 94, kPrefsW - 24};
    PW.pop_res = NewControl(PW.win, &r_res, (ConstStr255Param) "\pResolution:", true, 0, kResMenuID, 92,
                            kAuControlPopupButtonProc, 0);
    EmbedControl(PW.pop_res, PW.root);
    SetControlMaximum(PW.pop_res, 5);
    SetControlValue(PW.pop_res, (short)res_to_menu_item(prefs ? prefs->video_res : 240));

    Rect r_fs = {104, 24, 124, kPrefsW - 24};
    PW.chk_fs = NewControl(PW.win, &r_fs, (ConstStr255Param) "\pFullscreen video", true,
                           (prefs && prefs->play_fullscreen) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_fs, PW.root);

    Rect r_next = {130, 24, 150, kPrefsW - 24};
    PW.chk_next = NewControl(PW.win, &r_next, (ConstStr255Param) "\pAuto-play next in playlist", true,
                             (!prefs || prefs->auto_next) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_next, PW.root);

    Rect r_ram = {156, 24, 176, kPrefsW - 24};
    PW.chk_ram = NewControl(PW.win, &r_ram, (ConstStr255Param) "\pDownload full video to RAM", true,
                            (prefs && prefs->buffer_full_ram) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_ram, PW.root);

    Rect r_rec = {182, 24, 202, kPrefsW - 24};
    PW.chk_rec = NewControl(PW.win, &r_rec, (ConstStr255Param) "\pPlay with Recordilla system player", true,
                            (!prefs || prefs->use_recordilla) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_rec, PW.root);

    Rect r_upd = {208, 24, 228, kPrefsW - 24};
    PW.chk_upd = NewControl(PW.win, &r_upd, (ConstStr255Param) "\pCheck for updates on launch", true,
                            (!prefs || prefs->check_updates) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_upd, PW.root);

    char btn_lbl[24];
    Str255 pbtn;
    prefs_ext_str(kExtBtn, sizeof kExtBtn, 0x21u, btn_lbl, sizeof btn_lbl);
    to_pstr(btn_lbl, pbtn);
    Rect r_trig = {244, 24, 264, 108};
    PW.btn_ext_trig = NewControl(PW.win, &r_trig, pbtn, true, 0, 0, 0, kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ext_trig, PW.root);

    Rect r_sb = {PW.ext_list_rect.top, (short)(PW.ext_list_rect.right - 16), PW.ext_list_rect.bottom,
                 PW.ext_list_rect.right};
    PW.ctl_ext_scroll = NewControl(PW.win, &r_sb, (ConstStr255Param) "\p", false, 0, 0, 0, scrollBarProc, 0);
    EmbedControl(PW.ctl_ext_scroll, PW.root);
    update_ext_scrollbar();

    Rect r_ep = {248, 22, 268, 92};
    PW.btn_ext_play = NewControl(PW.win, &r_ep, (ConstStr255Param) "\pPlay", false, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ext_play, PW.root);

    Rect r_er = {248, 100, 268, 180};
    PW.btn_ext_rand = NewControl(PW.win, &r_er, (ConstStr255Param) "\pRandom", false, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ext_rand, PW.root);

    Rect r_ea = {248, 188, 268, 272};
    PW.btn_ext_all = NewControl(PW.win, &r_ea, (ConstStr255Param) "\pPlay All", false, 0, 0, 0,
                                kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ext_all, PW.root);

    Rect r_ver = {kPrefsH - 36, 14, kPrefsH - 16, 106};
    PW.btn_versions = NewControl(PW.win, &r_ver, (ConstStr255Param) "\pVersions...", true, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_versions, PW.root);

    Rect r_cancel = {kPrefsH - 36, kPrefsW - 184, kPrefsH - 16, kPrefsW - 104};
    PW.btn_cancel = NewControl(PW.win, &r_cancel, (ConstStr255Param) "\pCancel", true, 0, 0, 0,
                               kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_cancel, PW.root);

    Rect r_ok = {kPrefsH - 36, kPrefsW - 94, kPrefsH - 16, kPrefsW - 14};
    PW.btn_ok = NewControl(PW.win, &r_ok, (ConstStr255Param) "\pOK", true, 0, 0, 0, kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ok, PW.root);
    Boolean yes = true;
    SetControlData(PW.btn_ok, 0, kAuControlPushButtonDefaultTag, sizeof yes, (Ptr)&yes);

    apply_tab_visibility();
    draw_prefs_window();
    SetPort(saved);
}

bool prefs_win_handle_event(EventRecord *ev)
{
    if (!PW.win || !ev)
        return false;

    if (ev->what == updateEvt && (WindowPtr)ev->message == PW.win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)PW.win);
        BeginUpdate(PW.win);
        draw_prefs_window();
        EndUpdate(PW.win);
        SetPort(saved);
        return true;
    }
    if (ev->what == activateEvt && (WindowPtr)ev->message == PW.win) {
        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)PW.win);
        if (PW.root) {
            if (ev->modifiers & activeFlag)
                ActivateControl(PW.root);
            else
                DeactivateControl(PW.root);
        }
        SetPort(saved);
        return true;
    }
    if ((ev->what == keyDown || ev->what == autoKey) && FrontWindow() == PW.win) {
        unsigned char ch = (unsigned char)(ev->message & charCodeMask);
        if (PW.active_tab == 1 && PW.ext_unlocked) {
            if (ch == 0x1E) {
                if (PW.ext_sel > 0) {
                    PW.ext_sel--;
                    ensure_ext_sel_visible();
                    inval_prefs_rect(&PW.ext_body_rect);
                }
                return true;
            }
            if (ch == 0x1F) {
                if (PW.ext_sel + 1 < PREFS_EXT_COUNT) {
                    PW.ext_sel++;
                    ensure_ext_sel_visible();
                    inval_prefs_rect(&PW.ext_body_rect);
                }
                return true;
            }
            if (ch == '\r' || ch == 0x03) {
                trigger_ext_play(PW.ext_sel, false);
                return true;
            }
        }
        if (ch == '\r' || ch == 0x03) {
            save_and_close();
            return true;
        }
        if (ch == 0x1B || ((ev->modifiers & cmdKey) && ch == '.')) {
            prefs_win_close();
            return true;
        }
        return true;
    }
    if (ev->what == mouseDown) {
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != PW.win)
            return false;
        if (FrontWindow() != PW.win) {
            SelectWindow(PW.win);
            return true;
        }
        if (part == inDrag) {
            Rect lim = qd.screenBits.bounds;
            InsetRect(&lim, 4, 4);
            DragWindow(PW.win, ev->where, &lim);
            return true;
        }
        if (part == inGoAway) {
            if (TrackGoAway(PW.win, ev->where))
                prefs_win_close();
            return true;
        }
        if (part == inContent) {
            GrafPtr saved;
            GetPort(&saved);
            SetPort((GrafPtr)PW.win);
            Point pt = ev->where;
            GlobalToLocal(&pt);

            if (PtInRect(pt, &PW.tab_gen_rect)) {
                if (PW.active_tab != 0) {
                    PW.active_tab = 0;
                    apply_tab_visibility();
                }
                SetPort(saved);
                return true;
            }
            if (PW.ext_unlocked && PtInRect(pt, &PW.tab_ext_rect)) {
                if (PW.active_tab != 1) {
                    PW.active_tab = 1;
                    apply_tab_visibility();
                }
                SetPort(saved);
                return true;
            }

            SInt16 cp = 0;
            ControlHandle c = FindControlUnderMouse(pt, PW.win, &cp);
            if (c && c != PW.root && cp) {
                if (c == PW.ctl_ext_scroll) {
                    ControlActionUPP upp = NewControlActionUPP(ext_scroll_action);
                    if (cp == inThumb) {
                        HandleControlClick(c, pt, ev->modifiers, NULL);
                        PW.ext_scroll = GetControlValue(c);
                        inval_prefs_rect(&PW.ext_body_rect);
                    } else {
                        TrackControl(c, pt, upp);
                    }
                    DisposeControlActionUPP(upp);
                    SetPort(saved);
                    return true;
                }
                if (HandleControlClick(c, pt, ev->modifiers, (ControlActionUPP)-1)) {
                    if (c == PW.btn_ext_trig) {
                        SysBeep(1);
                        PW.ext_unlocked = true;
                        if (PW.prefs) {
                            PW.prefs->ext_tab = true;
                            prefs_save(PW.prefs);
                        }
                        PW.active_tab = 1;
                        apply_tab_visibility();
                        SetPort(saved);
                        return true;
                    }
                    if (c == PW.btn_ext_play) {
                        SetPort(saved);
                        trigger_ext_play(PW.ext_sel, false);
                        return true;
                    }
                    if (c == PW.btn_ext_rand) {
                        int pick = (int)((TickCount() * 1103515245UL + 12345UL) % (unsigned long)PREFS_EXT_COUNT);
                        if (pick < 0)
                            pick = -pick;
                        PW.ext_sel = pick;
                        ensure_ext_sel_visible();
                        inval_prefs_rect(&PW.ext_body_rect);
                        SetPort(saved);
                        trigger_ext_play(pick, false);
                        return true;
                    }
                    if (c == PW.btn_ext_all) {
                        int start = PW.ext_sel;
                        SetPort(saved);
                        trigger_ext_play(start, true);
                        return true;
                    }
                    if (c == PW.btn_versions) {
                        SetPort(saved);
                        prefs_win_close();
                        updater_open_versions();
                        return true;
                    }
                    if (c == PW.btn_ok) {
                        SetPort(saved);
                        save_and_close();
                        return true;
                    }
                    if (c == PW.btn_cancel) {
                        SetPort(saved);
                        prefs_win_close();
                        return true;
                    }
                }
                SetPort(saved);
                return true;
            }

            if (PW.active_tab == 1 && PW.ext_unlocked && PtInRect(pt, &PW.ext_body_rect)) {
                int row = (pt.v - (PW.ext_body_rect.top + 1)) / kExtRowH;
                int idx = PW.ext_scroll + row;
                if (row >= 0 && row < kExtVisibleRows && idx >= 0 && idx < PREFS_EXT_COUNT) {
                    unsigned long now = TickCount();
                    bool dbl = (idx == PW.ext_last_click_idx &&
                                (now - PW.ext_last_click_tick) <= (unsigned long)GetDblTime());
                    PW.ext_sel = idx;
                    PW.ext_last_click_idx = idx;
                    PW.ext_last_click_tick = now;
                    inval_prefs_rect(&PW.ext_body_rect);
                    SetPort(saved);
                    if (dbl)
                        trigger_ext_play(idx, false);
                    return true;
                }
            }
            SetPort(saved);
            return true;
        }
    }
    return false;
}
