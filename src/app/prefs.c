/* Persistent preferences and native Mac OS 9 Appearance Preferences window. */
#include "prefs.h"
#include "updater.h"

#include "platform/macos9/appearance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    kResMenuID = 131,
    kPrefsW = 340,
    kPrefsH = 276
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
    char buf[256];
    int n = snprintf(buf, sizeof buf,
                     "default_video=%d\rvideo_res=%d\rplay_fullscreen=%d\rauto_next=%d\rbuffer_full_ram=%d\r"
                     "use_recordilla=%d\rlow_bw_audio=%d\rcheck_updates=%d\r",
                     p->default_video ? 1 : 0, p->video_res, p->play_fullscreen ? 1 : 0, p->auto_next ? 1 : 0,
                     p->buffer_full_ram ? 1 : 0, p->use_recordilla ? 1 : 0, p->low_bw_audio ? 1 : 0,
                     p->check_updates ? 1 : 0);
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
    ControlHandle chk_vid;
    ControlHandle pop_res;
    ControlHandle chk_fs;
    ControlHandle chk_next;
    ControlHandle chk_ram;
    ControlHandle chk_rec;
    ControlHandle chk_upd;
    ControlHandle btn_versions;
    ControlHandle btn_ok;
    ControlHandle btn_cancel;
    Mac9Prefs *prefs;
    void (*on_changed)(void);
} PW;

bool prefs_win_is_open(void) { return PW.win != NULL; }

void prefs_win_close(void)
{
    if (!PW.win)
        return;
    WindowPtr w = PW.win;
    memset(&PW, 0, sizeof PW);
    DisposeWindow(w);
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
        prefs_save(PW.prefs);
    }
    void (*cb)(void) = PW.on_changed;
    prefs_win_close();
    if (cb)
        cb();
}

void prefs_win_open(Mac9Prefs *prefs, void (*on_changed)(void))
{
    if (PW.win) {
        SelectWindow(PW.win);
        return;
    }
    PW.prefs = prefs;
    PW.on_changed = on_changed;

    Rect sr = qd.screenBits.bounds;
    short left = (short)((sr.left + sr.right - kPrefsW) / 2);
    short top = (short)((sr.top + sr.bottom - kPrefsH) / 2);
    if (top < 44)
        top = 44;
    Rect wr = {top, left, (short)(top + kPrefsH), (short)(left + kPrefsW)};

    PW.win = NewCWindow(NULL, &wr, (ConstStr255Param) "\pPreferences", true, noGrowDocProc, (WindowPtr)-1,
                        true, 0);
    if (!PW.win)
        return;

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)PW.win);
    SetThemeWindowBackground(PW.win, kAuThemeBrushDialogBackgroundActive, true);
    CreateRootControl(PW.win, &PW.root);

    Rect r_vid = {16, 18, 36, kPrefsW - 18};
    PW.chk_vid = NewControl(PW.win, &r_vid, (ConstStr255Param) "\pPlay video (MP4)", true,
                            (prefs && prefs->default_video) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_vid, PW.root);

    /* Popup button: initial value=0 (title style), min=menu ID (131), max=title width (92 px). */
    Rect r_res = {44, 18, 66, kPrefsW - 18};
    PW.pop_res = NewControl(PW.win, &r_res, (ConstStr255Param) "\pResolution:", true, 0, kResMenuID, 92,
                            kAuControlPopupButtonProc, 0);
    EmbedControl(PW.pop_res, PW.root);
    SetControlMaximum(PW.pop_res, 5);
    SetControlValue(PW.pop_res, (short)res_to_menu_item(prefs ? prefs->video_res : 240));

    Rect r_fs = {78, 18, 98, kPrefsW - 18};
    PW.chk_fs = NewControl(PW.win, &r_fs, (ConstStr255Param) "\pFullscreen video", true,
                           (prefs && prefs->play_fullscreen) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_fs, PW.root);

    Rect r_next = {104, 18, 124, kPrefsW - 18};
    PW.chk_next = NewControl(PW.win, &r_next, (ConstStr255Param) "\pAuto-play next in playlist", true,
                             (!prefs || prefs->auto_next) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_next, PW.root);

    Rect r_ram = {130, 18, 150, kPrefsW - 18};
    PW.chk_ram = NewControl(PW.win, &r_ram, (ConstStr255Param) "\pDownload full video to RAM", true,
                            (prefs && prefs->buffer_full_ram) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_ram, PW.root);

    Rect r_rec = {156, 18, 176, kPrefsW - 18};
    PW.chk_rec = NewControl(PW.win, &r_rec, (ConstStr255Param) "\pPlay with Recordilla system player", true,
                            (!prefs || prefs->use_recordilla) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_rec, PW.root);

    Rect r_upd = {182, 18, 202, kPrefsW - 18};
    PW.chk_upd = NewControl(PW.win, &r_upd, (ConstStr255Param) "\pCheck for updates on launch", true,
                            (!prefs || prefs->check_updates) ? 1 : 0, 0, 1, kAuControlCheckBoxAutoToggleProc, 0);
    EmbedControl(PW.chk_upd, PW.root);

    Rect r_ver = {kPrefsH - 36, 16, kPrefsH - 16, 108};
    PW.btn_versions = NewControl(PW.win, &r_ver, (ConstStr255Param) "\pVersions...", true, 0, 0, 0,
                                 kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_versions, PW.root);

    Rect r_cancel = {kPrefsH - 36, kPrefsW - 186, kPrefsH - 16, kPrefsW - 106};
    PW.btn_cancel = NewControl(PW.win, &r_cancel, (ConstStr255Param) "\pCancel", true, 0, 0, 0,
                               kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_cancel, PW.root);

    Rect r_ok = {kPrefsH - 36, kPrefsW - 96, kPrefsH - 16, kPrefsW - 16};
    PW.btn_ok = NewControl(PW.win, &r_ok, (ConstStr255Param) "\pOK", true, 0, 0, 0, kAuControlPushButtonProc, 0);
    EmbedControl(PW.btn_ok, PW.root);
    Boolean yes = true;
    SetControlData(PW.btn_ok, 0, kAuControlPushButtonDefaultTag, sizeof yes, (Ptr)&yes);

    DrawControls(PW.win);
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
        Rect r;
        GetWindowPortBounds(PW.win, &r);
        EraseRect(&r);
        DrawControls(PW.win);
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
            SInt16 cp = 0;
            ControlHandle c = FindControlUnderMouse(pt, PW.win, &cp);
            if (c && c != PW.root && cp) {
                if (HandleControlClick(c, pt, ev->modifiers, (ControlActionUPP)-1)) {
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
            }
            SetPort(saved);
            return true;
        }
    }
    return false;
}
