/* Recordilla native Mac OS 9 A/V player engine (Zero QuickTime 6, Zero Loopback). */
#include "rec_player.h"
#include "debug_log.h"

#include "core/core.h"
#include "media/aud_dec.h"
#include "media/aud_mac.h"
#include "media/mp4_demux.h"
#include "media/stream_buf.h"
#include "media/vid_blit.h"
#include "media/vid_dec.h"
#include "media/webm_demux.h"
#include "platform/macos9/clock_mac.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

extern pascal OSErr HoldMemory(void *address, unsigned long count);
extern pascal OSErr UnholdMemory(void *address, unsigned long count);

typedef struct __attribute__((packed)) RecVBLTask {
    void *qLink;
    int16_t qType;
    void *vblAddr;
    int16_t vblCount;
    int16_t vblPhase;
} RecVBLTask;

typedef struct __attribute__((packed)) RecAuxDCE {
    Ptr dCtlDriver;
    int16_t dCtlFlags;
    uint8_t dCtlQHdr[10];
    int32_t dCtlPosition;
    Handle dCtlStorage;
    int16_t dCtlRefNum;
    int32_t dCtlCurTicks;
    WindowPtr dCtlWindow;
    int16_t dCtlDelay;
    int16_t dCtlEMask;
    int16_t dCtlMenu;
    int8_t dCtlSlot;
    int8_t dCtlSlotId;
    int32_t dCtlDevBase;
} RecAuxDCE;

_Static_assert(sizeof(RecVBLTask) == 14, "RecVBLTask must be 14 bytes");
_Static_assert(offsetof(RecVBLTask, vblAddr) == 6, "RecVBLTask.vblAddr must be at offset 6");
_Static_assert(offsetof(RecVBLTask, vblCount) == 10, "RecVBLTask.vblCount must be at offset 10");
_Static_assert(offsetof(RecAuxDCE, dCtlSlot) == 40, "RecAuxDCE.dCtlSlot must be at offset 40");

typedef struct RecVblState {
    RecVBLTask task;
    uint16_t pad;
    volatile uint32_t vbl_ticks;
    void *vbl_upp;
    int slot;
    uint32_t start_ms;
    int consecutive_timeouts;
    bool installed_slot;
    bool installed_sys;
    bool st_held;
    bool glob_held;
    bool code_held;
    bool upp_held;
} RecVblState;

static RecVblState *volatile g_vbl_state = NULL;

static void vbl_barrier(void)
{
#if defined(__powerpc__) || defined(__ppc__)
    __asm__ __volatile__("sync" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

static pascal void vbl_callback_proc(void)
{
    RecVblState *st = g_vbl_state;
    if (!st)
        return;
    st->vbl_ticks++;
    st->task.vblCount = 1;
    vbl_barrier();
}

typedef pascal OSErr (*VblSlotFn)(void *vblTaskPtr, short theSlot);
typedef pascal OSErr (*VblSysFn)(void *vblTaskPtr);
typedef pascal Handle (*GetDCtlEntryFn)(short refNum);
typedef pascal void *(*VblNewRDFn)(void *theProc, uint32_t theProcInfo, int8_t theISA);
typedef pascal void (*VblDispRDFn)(void *theProcPtr);

static struct {
    bool tried;
    bool ok;
    VblSlotFn SlotVInstall;
    VblSlotFn SlotVRemove;
    VblSysFn VInstall;
    VblSysFn VRemove;
    GetDCtlEntryFn GetDCtlEntry;
    VblNewRDFn NewRoutineDescriptor;
    VblDispRDFn DisposeRoutineDescriptor;
} g_vbl_api;

static bool vbl_bind(void)
{
    if (g_vbl_api.tried)
        return g_vbl_api.ok;
    g_vbl_api.tried = true;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pInterfaceLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return false;

    SymClass cls;
    Ptr sym = NULL;
    if (FindSymbol(conn, (ConstStr255Param) "\pSlotVInstall", &sym, &cls) == noErr)
        g_vbl_api.SlotVInstall = (VblSlotFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pSlotVRemove", &sym, &cls) == noErr)
        g_vbl_api.SlotVRemove = (VblSlotFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pVInstall", &sym, &cls) == noErr)
        g_vbl_api.VInstall = (VblSysFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pVRemove", &sym, &cls) == noErr)
        g_vbl_api.VRemove = (VblSysFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pGetDCtlEntry", &sym, &cls) == noErr)
        g_vbl_api.GetDCtlEntry = (GetDCtlEntryFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pNewRoutineDescriptor", &sym, &cls) == noErr)
        g_vbl_api.NewRoutineDescriptor = (VblNewRDFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pDisposeRoutineDescriptor", &sym, &cls) == noErr)
        g_vbl_api.DisposeRoutineDescriptor = (VblDispRDFn)sym;

    g_vbl_api.ok = g_vbl_api.NewRoutineDescriptor && g_vbl_api.DisposeRoutineDescriptor &&
                   ((g_vbl_api.SlotVInstall && g_vbl_api.SlotVRemove) || (g_vbl_api.VInstall && g_vbl_api.VRemove));
    if (!g_vbl_api.ok) {
        dbg_log("VBL", "Bind failed (rd=%d/%d slot=%d/%d sys=%d/%d)", g_vbl_api.NewRoutineDescriptor ? 1 : 0,
                g_vbl_api.DisposeRoutineDescriptor ? 1 : 0, g_vbl_api.SlotVInstall ? 1 : 0,
                g_vbl_api.SlotVRemove ? 1 : 0, g_vbl_api.VInstall ? 1 : 0, g_vbl_api.VRemove ? 1 : 0);
    }
    return g_vbl_api.ok;
}

static RecVblState *vbl_start(void)
{
    if (!vbl_bind())
        return NULL;

    RecVblState *st = au_calloc(sizeof *st);
    if (HoldMemory(st, sizeof *st) == noErr)
        st->st_held = true;
    if (HoldMemory((void *)&g_vbl_state, sizeof g_vbl_state) == noErr)
        st->glob_held = true;
    void *tvect = (void *)vbl_callback_proc;
    void *code_ptr = *(void *const *)tvect;
    if (HoldMemory(tvect, 16u) == noErr && code_ptr && HoldMemory(code_ptr, 1024u) == noErr)
        st->code_held = true;

    /* kRegisterBased (0x02), 0 params, void return, kPowerPCISA (1) */
    st->vbl_upp = g_vbl_api.NewRoutineDescriptor((void *)vbl_callback_proc, 0x00000002UL, 1);
    if (!st->vbl_upp) {
        dbg_log("VBL", "NewRoutineDescriptor failed");
        if (st->code_held) {
            if (code_ptr)
                UnholdMemory(code_ptr, 1024u);
            UnholdMemory(tvect, 16u);
        }
        if (st->glob_held)
            UnholdMemory((void *)&g_vbl_state, sizeof g_vbl_state);
        if (st->st_held)
            UnholdMemory(st, sizeof *st);
        au_free(st);
        return NULL;
    }
    if (HoldMemory(st->vbl_upp, 32u) == noErr)
        st->upp_held = true;

    st->task.qLink = NULL;
    st->task.qType = 1; /* vType */
    st->task.vblAddr = st->vbl_upp;
    st->task.vblCount = 1;
    st->task.vblPhase = 0;

    g_vbl_state = st;
    st->start_ms = au_mac_clock_ms();
    vbl_barrier();

    int slot = 0;
    OSErr slot_err = noErr;
    if (g_vbl_api.SlotVInstall && g_vbl_api.SlotVRemove && g_vbl_api.GetDCtlEntry) {
        GDHandle gd = GetMainDevice();
        if (gd && *gd && (**gd).gdRefNum != 0) {
            Handle dce_h = g_vbl_api.GetDCtlEntry((**gd).gdRefNum);
            if (dce_h && *dce_h) {
                RecAuxDCE *dce = (RecAuxDCE *)(*dce_h);
                slot = (int)(uint8_t)dce->dCtlSlot;
            }
        }
        if (slot > 0) {
            slot_err = g_vbl_api.SlotVInstall(&st->task, (short)slot);
            if (slot_err == noErr) {
                st->slot = slot;
                st->installed_slot = true;
                dbg_log("VBL", "Installed display VSync on slot %d", slot);
                return st;
            }
        }
    }

    OSErr sys_err = -1;
    if (g_vbl_api.VInstall && g_vbl_api.VRemove) {
        sys_err = g_vbl_api.VInstall(&st->task);
        if (sys_err == noErr) {
            st->installed_sys = true;
            dbg_log("VBL", "Installed system VBL VSync (fallback; slot=%d err=%d)", slot, (int)slot_err);
            return st;
        }
    }
    dbg_log("VBL", "Install failed (slot=%d err=%d, sys_err=%d)", slot, (int)slot_err, (int)sys_err);

    g_vbl_state = NULL;
    vbl_barrier();
    if (st->upp_held)
        UnholdMemory(st->vbl_upp, 32u);
    g_vbl_api.DisposeRoutineDescriptor(st->vbl_upp);
    if (st->code_held) {
        if (code_ptr)
            UnholdMemory(code_ptr, 1024u);
        UnholdMemory(tvect, 16u);
    }
    if (st->glob_held)
        UnholdMemory((void *)&g_vbl_state, sizeof g_vbl_state);
    if (st->st_held)
        UnholdMemory(st, sizeof *st);
    au_free(st);
    return NULL;
}

static void vbl_stop(RecVblState *st)
{
    if (!st)
        return;
    if (st->installed_slot && g_vbl_api.SlotVRemove)
        g_vbl_api.SlotVRemove(&st->task, (short)st->slot);
    if (st->installed_sys && g_vbl_api.VRemove)
        g_vbl_api.VRemove(&st->task);
    g_vbl_state = NULL;
    vbl_barrier();
    if (st->vbl_upp) {
        if (st->upp_held)
            UnholdMemory(st->vbl_upp, 32u);
        if (g_vbl_api.DisposeRoutineDescriptor)
            g_vbl_api.DisposeRoutineDescriptor(st->vbl_upp);
    }
    if (st->code_held) {
        void *tvect = (void *)vbl_callback_proc;
        void *code_ptr = *(void *const *)tvect;
        if (code_ptr)
            UnholdMemory(code_ptr, 1024u);
        UnholdMemory(tvect, 16u);
    }
    if (st->glob_held)
        UnholdMemory((void *)&g_vbl_state, sizeof g_vbl_state);
    if (st->st_held)
        UnholdMemory(st, sizeof *st);
    au_free(st);
}

static void vbl_check_fallback(RecVblState *st)
{
    if (!st || !st->installed_slot || st->installed_sys || st->vbl_ticks > 0)
        return;
    if ((au_mac_clock_ms() - st->start_ms) < 250u)
        return;
    /* SlotVInstall on this PCI slot never fired: switch to system VInstall */
    if (g_vbl_api.SlotVRemove)
        g_vbl_api.SlotVRemove(&st->task, (short)st->slot);
    st->installed_slot = false;
    st->task.qLink = NULL;
    st->task.qType = 1;
    st->task.vblCount = 1;
    st->task.vblPhase = 0;
    if (g_vbl_api.VInstall && g_vbl_api.VRemove && g_vbl_api.VInstall(&st->task) == noErr) {
        st->installed_sys = true;
        st->start_ms = au_mac_clock_ms();
        dbg_log("VBL", "Slot %d silent (0 ticks) -> switched to system VInstall", st->slot);
    } else {
        dbg_log("VBL", "Slot %d silent (0 ticks) and VInstall unavailable", st->slot);
    }
}

/* ---- QuickTime ICM Hardware YUV Scaler ('2vuy' / 'yuv2' -> ATI Rage 2D/YUV accelerator) ----
 * Used only when upscaling (fullscreen) so real iMac G3 / ATI Rage hardware handles YUV->RGB
 * conversion and fullscreen scaling in ~2-5 ms instead of QuickDraw software CopyBits (~53 ms). */

typedef struct __attribute__((packed)) RecImageDesc {
    int32_t idSize;
    uint32_t cType;
    int32_t resvd1;
    int16_t resvd2;
    int16_t dataRefIndex;
    int16_t version;
    int16_t revisionLevel;
    uint32_t vendor;
    uint32_t temporalQuality;
    uint32_t spatialQuality;
    int16_t width;
    int16_t height;
    int32_t hRes;
    int32_t vRes;
    int32_t dataSize;
    int16_t frameCount;
    uint8_t name[32];
    int16_t depth;
    int16_t clutID;
} RecImageDesc;

_Static_assert(sizeof(RecImageDesc) == 86, "RecImageDesc must be 86 bytes");

typedef struct RecMatrixRecord {
    int32_t matrix[3][3];
} RecMatrixRecord;

typedef pascal OSErr (*IcmEnterMoviesFn)(void);
typedef pascal OSErr (*IcmDecompBeginSFn)(long *seqID, Handle desc, Ptr data, long dataSize, CGrafPtr port,
                                          GDHandle gdh, const Rect *srcRect, RecMatrixRecord *matrix, short mode,
                                          RgnHandle mask, uint16_t flags, uint32_t accuracy, void *codec);
typedef pascal OSErr (*IcmDecompFrameSFn)(long seqID, Ptr data, long dataSize, uint16_t inFlags, uint16_t *outFlags,
                                          void *asyncCompletionProc);
typedef pascal OSErr (*IcmSeqEndFn)(long seqID);
typedef pascal void (*IcmRectMatrixFn)(RecMatrixRecord *matrix, const Rect *srcRect, const Rect *dstRect);

static struct {
    bool tried;
    bool ok;
    bool entered;
    IcmEnterMoviesFn EnterMovies;
    IcmDecompBeginSFn DecompressSequenceBeginS;
    IcmDecompFrameSFn DecompressSequenceFrameS;
    IcmSeqEndFn CDSequenceEnd;
    IcmRectMatrixFn RectMatrix;
} g_icm_api;

static bool icm_bind(void)
{
    if (g_icm_api.tried)
        return g_icm_api.ok;
    g_icm_api.tried = true;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pQuickTimeLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr) {
        dbg_log("ICM", "QuickTimeLib not found -> using QuickDraw CopyBits");
        return false;
    }

    SymClass cls;
    Ptr sym = NULL;
    if (FindSymbol(conn, (ConstStr255Param) "\pEnterMovies", &sym, &cls) == noErr)
        g_icm_api.EnterMovies = (IcmEnterMoviesFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pDecompressSequenceBeginS", &sym, &cls) == noErr)
        g_icm_api.DecompressSequenceBeginS = (IcmDecompBeginSFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pDecompressSequenceFrameS", &sym, &cls) == noErr)
        g_icm_api.DecompressSequenceFrameS = (IcmDecompFrameSFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pCDSequenceEnd", &sym, &cls) == noErr)
        g_icm_api.CDSequenceEnd = (IcmSeqEndFn)sym;
    if (FindSymbol(conn, (ConstStr255Param) "\pRectMatrix", &sym, &cls) == noErr)
        g_icm_api.RectMatrix = (IcmRectMatrixFn)sym;

    g_icm_api.ok = g_icm_api.DecompressSequenceBeginS && g_icm_api.DecompressSequenceFrameS &&
                   g_icm_api.CDSequenceEnd && g_icm_api.RectMatrix;
    if (g_icm_api.ok && g_icm_api.EnterMovies && !g_icm_api.entered) {
        if (g_icm_api.EnterMovies() == noErr)
            g_icm_api.entered = true;
    }
    return g_icm_api.ok;
}

enum {
    kPlainDBoxProc = 2,
    kCtrlBarH = 28,
    kVidWinCap = 3072u * 1024u, /* 3 MB TempMem window for video / muxed */
    kAudWinCap = 1536u * 1024u, /* 1.5 MB TempMem window for audio (fits full short/med Opus tracks) */
    kDashProbeBytes = 32u * 1024u,
    kProgProbeBytes = 128u * 1024u,
    kMaxMoovBytes = 6u * 1024u * 1024u
};

typedef enum {
    PS_IDLE = 0,
    PS_PROBE_MOOV,    /* Progressive MP4/M4A: locating & parsing moov */
    PS_PROBE_DASH,    /* DASH 1-track or 2-track: parsing init moov + sidx */
    PS_PLAYING,       /* Active A/V streaming & playback */
    PS_ERROR
} PlayerState;

struct RecPlayer {
    WindowPtr win;
    WindowPtr fs_win;
    AuNet *net;
    Rect rect;
    PlayerState state;

    bool want_video;
    bool want_fullscreen;
    bool two_track;
    bool aud_is_webm;
    bool paused;
    bool finished;
    bool finished_reported;
    bool fs_mbar_hidden;
    bool fs_cursor_hidden;
    bool g3_skip_b;
    bool vsync_enabled;
    bool vbl_stalled;
    RecVblState *vbl;
    int32_t seek_aud_target_ms;
    bool seek_wait_video;
    unsigned long seek_wait_tick;
    uint32_t initial_seek_ms;
    uint32_t last_seek_target_ms;
    bool err_403_pending;
    uint32_t err_403_resume_ms;
    bool refresh_in_flight;
    int refresh_attempts;
    uint16_t volume;

    /* Streams & demuxers */
    StreamBuf *v_sb; /* video or muxed stream */
    StreamBuf *a_sb; /* separate audio stream when two_track (or audio-only) */
    Mp4Demux v_demux;
    Mp4Demux a_demux;
    WebmDemux w_demux;

    /* Probe state for progressive MP4 */
    uint64_t probe_off;
    uint64_t moov_off;
    uint64_t moov_size;
    uint8_t *moov_buf;
    size_t moov_got;
    int probe_hops;

    /* Playback cursors */
    uint32_t v_idx;
    uint32_t a_idx;
    int v_seg; /* DASH sidx index */
    int a_seg;
    bool v_moof_ready;
    bool a_moof_ready;
    bool v_eof;
    bool a_eof;

    /* Decoders & Mac OS 9 Sound Manager output */
    VidDec *vdec;
    AudDec *adec;
    AudMac *amac;
    int16_t pcm_tmp[4096 * 2];

    /* Video-only fallback clock (when no audio track is present) */
    uint32_t vclock_base_ms;
    unsigned long vclock_start_tick;
    unsigned long last_paint_tick;
    unsigned long last_bar_tick;

    /* Per-stage microsecond profiler (2-second rolling window -> Debug Log) */
    uint32_t perf_win_start_ms;
    uint32_t perf_dec_us;
    uint32_t perf_yuv_us;
    uint32_t perf_vsync_us;
    uint32_t perf_copy_us;
    uint32_t perf_aud_us;
    uint32_t perf_net_us;
    uint32_t perf_dec_calls;
    uint32_t perf_frames_painted;
    uint32_t perf_vbl_start;
    int32_t perf_max_late_ms;
    char last_perf_line[160];

    /* Offscreen GWorld matching screen bit depth (16-bit or 32-bit) */
    GWorldPtr gw;
    int gw_w;
    int gw_h;
    int gw_depth;
    Rect vid_dst_rect;
    bool have_frame;

    /* QuickTime ICM hardware YUV scaler state (fullscreen upscaling on ATI Rage / Mac OS 9) */
    long icm_seq;
    Handle icm_desc_h;
    Handle icm_buf_h;
    uint8_t *icm_buf;
    size_t icm_buf_size;
    WindowPtr icm_win;
    Rect icm_dst_rect;
    int icm_w;
    int icm_h;
    bool icm_is_yuv2;
    bool icm_have_frame;
    bool icm_failed;
    int no_out_frames;
    int last_v_retry_log;
    int last_a_retry_log;

    /* Transport bar hit rects (window-local to active window) */
    Rect r_bar;
    Rect r_btn_play;
    Rect r_scrub;
    Rect r_btn_fs;
    Rect r_btn_vol_dn;
    Rect r_btn_vol_up;

    char label[48];
    char status_msg[160];
};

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

typedef pascal void (*RecMacVoidProc)(void);

static struct {
    bool tried;
    RecMacVoidProc HideMenuBar;
    RecMacVoidProc ShowMenuBar;
} g_mbar;

static void mbar_bind(void)
{
    if (g_mbar.tried)
        return;
    g_mbar.tried = true;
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
            g_mbar.HideMenuBar = (RecMacVoidProc)p_hide;
            g_mbar.ShowMenuBar = (RecMacVoidProc)p_show;
            return;
        }
    }
}

static void fs_hide_chrome(RecPlayer *p)
{
    mbar_bind();
    if (!p->fs_mbar_hidden && g_mbar.HideMenuBar) {
        g_mbar.HideMenuBar();
        p->fs_mbar_hidden = true;
    }
    if (!p->fs_cursor_hidden) {
        HideCursor();
        p->fs_cursor_hidden = true;
    }
}

static void fs_restore_chrome(RecPlayer *p)
{
    if (p->fs_cursor_hidden) {
        ShowCursor();
        InitCursor();
        p->fs_cursor_hidden = false;
    }
    if (p->fs_mbar_hidden) {
        if (g_mbar.ShowMenuBar)
            g_mbar.ShowMenuBar();
        DrawMenuBar();
        p->fs_mbar_hidden = false;
    }
}

static WindowPtr active_win(const RecPlayer *p) { return p->fs_win ? p->fs_win : p->win; }

static void inval_active(RecPlayer *p, const Rect *r)
{
    WindowPtr w = active_win(p);
    if (!w || !r)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)w);
    InvalRect(r);
    SetPort(saved);
}

static void set_status(RecPlayer *p, const char *msg)
{
    snprintf(p->status_msg, sizeof p->status_msg, "%s", msg ? msg : "");
    inval_active(p, p->fs_win ? &p->r_bar : &p->rect);
}

static void set_error(RecPlayer *p, const char *msg)
{
    p->state = PS_ERROR;
    set_status(p, msg ? msg : "Playback error.");
}

static void free_icm(RecPlayer *p)
{
    if (!p)
        return;
    if (p->icm_seq && g_icm_api.CDSequenceEnd) {
        g_icm_api.CDSequenceEnd(p->icm_seq);
        p->icm_seq = 0;
    }
    if (p->icm_desc_h) {
        DisposeHandle(p->icm_desc_h);
        p->icm_desc_h = NULL;
    }
    if (p->icm_buf_h) {
        HUnlock(p->icm_buf_h);
        DisposeHandle(p->icm_buf_h);
        p->icm_buf_h = NULL;
        p->icm_buf = NULL;
    } else if (p->icm_buf) {
        au_free(p->icm_buf);
        p->icm_buf = NULL;
    }
    p->icm_buf_size = 0;
    p->icm_win = NULL;
    p->icm_w = 0;
    p->icm_h = 0;
    p->icm_have_frame = false;
}

static bool ensure_icm(RecPlayer *p, WindowPtr aw, int w, int h, const Rect *dst)
{
    if (!p || !aw || !dst || w <= 0 || h <= 0 || p->icm_failed)
        return false;
    w &= ~1;
    h &= ~1;
    if (w < 16 || h < 16)
        return false;

    if (p->icm_seq && p->icm_win == aw && p->icm_w == w && p->icm_h == h &&
        p->icm_dst_rect.left == dst->left && p->icm_dst_rect.top == dst->top &&
        p->icm_dst_rect.right == dst->right && p->icm_dst_rect.bottom == dst->bottom) {
        return true;
    }

    free_icm(p);
    if (!icm_bind()) {
        p->icm_failed = true;
        return false;
    }

    size_t bsz = (size_t)w * (size_t)h * 2u;
    OSErr mem_err = noErr;
    /* Allocate +32 bytes so icm_buf is 32-byte cache-line aligned for PPC G3 dcbz! */
    Handle bh = TempNewHandle((Size)(bsz + 32u), &mem_err);
    if (bh && mem_err == noErr) {
        HLock(bh);
        p->icm_buf_h = bh;
        p->icm_buf = (uint8_t *)(((uintptr_t)(*bh) + 31u) & ~(uintptr_t)31u);
    } else {
        p->icm_buf = au_alloc(bsz);
    }
    if (!p->icm_buf) {
        p->icm_failed = true;
        return false;
    }
    p->icm_buf_size = bsz;
    memset(p->icm_buf, 0x80, bsz);

    Handle dh = NewHandle(sizeof(RecImageDesc));
    if (!dh) {
        free_icm(p);
        p->icm_failed = true;
        return false;
    }
    memset(*dh, 0, sizeof(RecImageDesc));
    p->icm_desc_h = dh;

    Rect src;
    SetRect(&src, 0, 0, (short)w, (short)h);
    RecMatrixRecord mat;
    memset(&mat, 0, sizeof mat);
    g_icm_api.RectMatrix(&mat, &src, dst);

    /* Try '2vuy' (QT4+ ATI Rage 128/Pro hardware YUV422) first, then 'yuv2' (QT2.5+ universal). */
    static const uint32_t kTypes[2] = {0x32767579UL, 0x79757632UL};
    static const uint16_t kFlags[2] = {0x0002u, 0x0000u}; /* codecFlagUseScreenBuffer, then default */

    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    ForeColor(blackColor);
    BackColor(whiteColor);

    OSErr last_err = -1;
    for (int ti = 0; ti < 2; ti++) {
        RecImageDesc *id = (RecImageDesc *)(*dh);
        memset(id, 0, sizeof *id);
        id->idSize = (int32_t)sizeof(RecImageDesc);
        id->cType = kTypes[ti];
        id->vendor = 0x6170706CUL; /* 'appl' */
        id->temporalQuality = 0x00000200UL;
        id->spatialQuality = 0x00000200UL;
        id->width = (int16_t)w;
        id->height = (int16_t)h;
        id->hRes = 72L << 16;
        id->vRes = 72L << 16;
        id->dataSize = (int32_t)bsz;
        id->frameCount = 1;
        id->depth = 24;
        id->clutID = -1;

        for (int fi = 0; fi < 2; fi++) {
            long seq = 0;
            last_err = g_icm_api.DecompressSequenceBeginS(&seq, dh, (Ptr)p->icm_buf, (long)bsz, (CGrafPtr)aw, NULL,
                                                          &src, &mat, srcCopy, NULL, kFlags[fi], 0x00000200UL,
                                                          (void *)(intptr_t)(-1));
            if (last_err != noErr || seq == 0) {
                last_err = g_icm_api.DecompressSequenceBeginS(&seq, dh, (Ptr)p->icm_buf, (long)bsz, (CGrafPtr)aw,
                                                              NULL, &src, &mat, srcCopy, NULL, kFlags[fi],
                                                              0x00000200UL, NULL);
            }
            if (last_err == noErr && seq != 0) {
                SetPort(saved);
                p->icm_seq = seq;
                p->icm_win = aw;
                p->icm_dst_rect = *dst;
                p->icm_w = w;
                p->icm_h = h;
                p->icm_is_yuv2 = (ti == 1);
                dbg_log("ICM", "Hardware YUV scaler active: '%s' %dx%d -> %dx%d (flags=0x%X)",
                        ti == 0 ? "2vuy" : "yuv2", w, h, (int)(dst->right - dst->left), (int)(dst->bottom - dst->top),
                        (unsigned)kFlags[fi]);
                return true;
            }
        }
    }
    SetPort(saved);
    dbg_log("ICM", "DecompressSequenceBeginS failed (err=%d) -> using QuickDraw CopyBits", (int)last_err);
    free_icm(p);
    p->icm_failed = true;
    return false;
}

static bool blit_icm_frame(RecPlayer *p)
{
    WindowPtr aw = active_win(p);
    if (!p || !aw || !p->icm_seq || !p->icm_buf || p->icm_win != aw)
        return false;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    ForeColor(blackColor);
    BackColor(whiteColor);
    uint16_t out_flags = 0;
    OSErr err = g_icm_api.DecompressSequenceFrameS(p->icm_seq, (Ptr)p->icm_buf, (long)p->icm_buf_size, 0, &out_flags,
                                                   NULL);
    SetPort(saved);
    if (err == -8976) {
        /* codecNothingToBlitErr: benign non-fatal status (e.g. empty updateEvt visRgn). */
        return true;
    }
    if (err != noErr) {
        dbg_log("ICM", "Frame blit failed (err=%d) -> fallback to CopyBits", (int)err);
        free_icm(p);
        p->icm_failed = true;
        return false;
    }
    return true;
}

static void free_gworld(RecPlayer *p)
{
    free_icm(p);
    if (p->gw) {
        DisposeGWorld(p->gw);
        p->gw = NULL;
    }
    p->gw_w = 0;
    p->gw_h = 0;
    p->gw_depth = 0;
    p->have_frame = false;
}

static void compute_layout(RecPlayer *p)
{
    WindowPtr aw = active_win(p);
    if (!aw)
        return;
    Rect box;
    if (p->fs_win)
        GetWindowPortBounds(p->fs_win, &box);
    else
        box = p->rect;

    short vid_bottom = box.bottom;
    if (p->fs_win) {
        /* Fullscreen: hide all UI chrome for pure video & maximum PPC performance */
        SetRect(&p->r_bar, 0, 0, 0, 0);
        SetRect(&p->r_btn_play, 0, 0, 0, 0);
        SetRect(&p->r_btn_fs, 0, 0, 0, 0);
        SetRect(&p->r_btn_vol_up, 0, 0, 0, 0);
        SetRect(&p->r_btn_vol_dn, 0, 0, 0, 0);
        SetRect(&p->r_scrub, 0, 0, 0, 0);
    } else {
        /* Transport bar along bottom */
        p->r_bar.left = (short)(box.left + 1);
        p->r_bar.right = (short)(box.right - 1);
        p->r_bar.bottom = (short)(box.bottom - 1);
        p->r_bar.top = (short)(p->r_bar.bottom - kCtrlBarH);
        vid_bottom = p->r_bar.top;

        short by0 = (short)(p->r_bar.top + 4);
        short by1 = (short)(p->r_bar.bottom - 4);

        p->r_btn_play.left = (short)(p->r_bar.left + 6);
        p->r_btn_play.right = (short)(p->r_btn_play.left + 44);
        p->r_btn_play.top = by0;
        p->r_btn_play.bottom = by1;

        p->r_btn_fs.right = (short)(p->r_bar.right - 6);
        p->r_btn_fs.left = (short)(p->r_btn_fs.right - 28);
        p->r_btn_fs.top = by0;
        p->r_btn_fs.bottom = by1;

        p->r_btn_vol_up.right = (short)(p->r_btn_fs.left - 4);
        p->r_btn_vol_up.left = (short)(p->r_btn_vol_up.right - 20);
        p->r_btn_vol_up.top = by0;
        p->r_btn_vol_up.bottom = by1;

        p->r_btn_vol_dn.right = (short)(p->r_btn_vol_up.left - 2);
        p->r_btn_vol_dn.left = (short)(p->r_btn_vol_dn.right - 20);
        p->r_btn_vol_dn.top = by0;
        p->r_btn_vol_dn.bottom = by1;

        /* Leave 42px on left for MM:SS and 44px on right for MM:SS */
        p->r_scrub.left = (short)(p->r_btn_play.right + 46);
        p->r_scrub.right = (short)(p->r_btn_vol_dn.left - 48);
        p->r_scrub.top = (short)(p->r_bar.top + 8);
        p->r_scrub.bottom = (short)(p->r_bar.bottom - 8);
        if (p->r_scrub.right < p->r_scrub.left + 20)
            p->r_scrub.right = (short)(p->r_scrub.left + 20);
    }

    /* Video destination rect inside [box.top .. vid_bottom] */
    long vw = (p->v_demux.video.present && p->v_demux.video.width > 0) ? p->v_demux.video.width : 16;
    long vh = (p->v_demux.video.present && p->v_demux.video.height > 0) ? p->v_demux.video.height : 9;
    short pad = p->fs_win ? 0 : 4;
    short avail_w = (short)((box.right - box.left) - pad);
    short avail_h = (short)((vid_bottom - box.top) - pad);
    if (avail_w < 32)
        avail_w = 32;
    if (avail_h < 24)
        avail_h = 24;

    long fw, fh;
    /* In fullscreen, fill the entire screen (aspect-ratio preserved) while keeping the
     * offscreen GWorld at native video resolution so QuickDraw / ATI hardware scales it.
     * In windowed mode, prefer 1:1 native when it fits. */
    if (!p->fs_win && vw <= avail_w && vh <= avail_h) {
        fw = vw;
        fh = vh;
    } else {
        fw = avail_w;
        fh = (fw * vh) / vw;
        if (fh > avail_h) {
            fh = avail_h;
            fw = (fh * vw) / vh;
        }
    }
    fw &= ~1L;
    fh &= ~1L;
    if (fw < 32)
        fw = 32;
    if (fh < 24)
        fh = 24;

    short cx = (short)((box.left + box.right - fw) / 2);
    short cy = (short)((box.top + vid_bottom - fh) / 2);
    p->vid_dst_rect.left = cx;
    p->vid_dst_rect.top = cy;
    p->vid_dst_rect.right = (short)(cx + fw);
    p->vid_dst_rect.bottom = (short)(cy + fh);
}

static bool ensure_gworld(RecPlayer *p, int w, int h)
{
    WindowPtr aw = active_win(p);
    if (!aw || w <= 0 || h <= 0)
        return false;

    /* Match the screen's pixel depth (16-bit RGB555 or 32-bit xRGB8888) for zero-conversion CopyBits! */
    CGrafPtr cport = (CGrafPtr)aw;
    int depth = 32;
    if ((cport->portVersion & 0xC000) == 0xC000 && cport->portPixMap) {
        short ps = (**cport->portPixMap).pixelSize;
        if (ps <= 16)
            depth = 16;
    }

    if (p->gw && p->gw_w == w && p->gw_h == h && p->gw_depth == depth)
        return true;

    free_gworld(p);
    Rect r;
    SetRect(&r, 0, 0, (short)w, (short)h);
    QDErr err = NewGWorld(&p->gw, (short)depth, &r, NULL, NULL, useTempMem);
    if (err != noErr || !p->gw)
        err = NewGWorld(&p->gw, (short)depth, &r, NULL, NULL, 0);
    if (err != noErr || !p->gw) {
        p->gw = NULL;
        return false;
    }
    PixMapHandle pm = GetGWorldPixMap(p->gw);
    if (!pm || !LockPixels(pm)) {
        free_gworld(p);
        return false;
    }
    short actual_depth = (**pm).pixelSize;
    if (actual_depth != 16 && actual_depth != 32) {
        free_gworld(p);
        return false;
    }
    p->gw_w = w;
    p->gw_h = h;
    p->gw_depth = (int)actual_depth;
    return true;
}

static void blit_gworld_to_window(RecPlayer *p)
{
    WindowPtr aw = active_win(p);
    if (!aw || !p->have_frame)
        return;
    if (p->icm_seq && p->icm_have_frame && p->icm_win == aw) {
        blit_icm_frame(p);
        return;
    }
    if (!p->gw)
        return;
    PixMapHandle pm = GetGWorldPixMap(p->gw);
    if (!pm || !GetPixBaseAddr(pm))
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);
    ForeColor(blackColor);
    BackColor(whiteColor);
    Rect src;
    SetRect(&src, 0, 0, (short)p->gw_w, (short)p->gw_h);
    CopyBits((BitMap *)*pm, &((GrafPtr)aw)->portBits, &src, &p->vid_dst_rect, srcCopy, NULL);
    SetPort(saved);
}

static void fmt_mmss(uint32_t ms, char out[16])
{
    unsigned long sec = (unsigned long)(ms / 1000u);
    unsigned long m = sec / 60u;
    unsigned long s = sec % 60u;
    if (m >= 60u) {
        unsigned long h = m / 60u;
        m %= 60u;
        snprintf(out, 16, "%lu:%02lu:%02lu", h, m, s);
    } else {
        snprintf(out, 16, "%lu:%02lu", m, s);
    }
}

static void draw_ctrl_bar(RecPlayer *p)
{
    if (!p || p->fs_win)
        return;
    WindowPtr aw = active_win(p);
    if (!aw)
        return;
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)aw);

    RGBColor bar_bg = {0xD8D8, 0xD8D8, 0xD8D8};
    RGBColor bar_hi = {0xF4F4, 0xF4F4, 0xF4F4};
    RGBColor bar_ln = {0x6666, 0x6666, 0x6666};
    RGBColor btn_bg = {0xEEEE, 0xEEEE, 0xEEEE};
    RGBColor txt_c = {0x1111, 0x1111, 0x1111};
    RGBColor trk_bg = {0x3030, 0x3434, 0x3A3A};
    RGBColor buf_c = {0x6060, 0x8080, 0xA8A8};
    RGBColor fill_c = {0x2B2B, 0x7373, 0xD4D4};
    RGBColor thumb_c = {0xF8F8, 0xF8F8, 0xF8F8};

    RGBBackColor(&bar_bg);
    EraseRect(&p->r_bar);
    RGBForeColor(&bar_hi);
    MoveTo(p->r_bar.left, p->r_bar.top);
    LineTo(p->r_bar.right, p->r_bar.top);
    RGBForeColor(&bar_ln);
    MoveTo(p->r_bar.left, (short)(p->r_bar.top + 1));
    LineTo(p->r_bar.right, (short)(p->r_bar.top + 1));

    TextFont(3);
    TextSize(9);
    TextFace(0);

    /* Helper macro-like inline button draws */
    Rect btns[4] = {p->r_btn_play, p->r_btn_vol_dn, p->r_btn_vol_up, p->r_btn_fs};
    const char *lbls[4] = {(p->state == PS_PLAYING && !p->paused) ? "Pause" : "Play", "-", "+",
                           p->fs_win ? "Win" : "FS"};
    for (int i = 0; i < 4; i++) {
        RGBForeColor(&btn_bg);
        PaintRect(&btns[i]);
        RGBForeColor(&bar_ln);
        FrameRect(&btns[i]);
        RGBForeColor(&txt_c);
        Str255 ps;
        to_pstr(lbls[i], ps);
        short tw = StringWidth(ps);
        short cx = (short)((btns[i].left + btns[i].right - tw) / 2);
        short cy = (short)(btns[i].bottom - 6);
        MoveTo(cx, cy);
        DrawString(ps);
    }

    /* Position & duration labels */
    uint32_t pos_ms = rec_player_position_ms(p);
    uint32_t dur_ms = rec_player_duration_ms(p);
    if (dur_ms > 0 && pos_ms > dur_ms)
        pos_ms = dur_ms;

    char t_pos[16], t_dur[16];
    fmt_mmss(pos_ms, t_pos);
    fmt_mmss(dur_ms, t_dur);
    Str255 ppos, pdur;
    to_pstr(t_pos, ppos);
    to_pstr(t_dur, pdur);

    RGBForeColor(&txt_c);
    MoveTo((short)(p->r_btn_play.right + 6), (short)(p->r_bar.bottom - 10));
    DrawString(ppos);
    MoveTo((short)(p->r_scrub.right + 6), (short)(p->r_bar.bottom - 10));
    DrawString(pdur);

    /* Scrub bar background */
    RGBForeColor(&trk_bg);
    PaintRect(&p->r_scrub);
    RGBForeColor(&bar_ln);
    FrameRect(&p->r_scrub);

    short inner_w = (short)(p->r_scrub.right - p->r_scrub.left - 2);
    if (inner_w > 4 && dur_ms > 0) {
        /* Buffered ahead indicator */
        StreamBuf *ref_sb = p->v_sb ? p->v_sb : p->a_sb;
        if (ref_sb && stream_buf_total_len(ref_sb) > 0) {
            uint64_t tot = stream_buf_total_len(ref_sb);
            uint64_t cur_byte = 0;
            if (p->v_demux.video.present && p->v_idx < p->v_demux.video.sample_count)
                cur_byte = p->v_demux.video.samples[p->v_idx].offset;
            else if (p->aud_is_webm && p->w_demux.ok)
                cur_byte = p->w_demux.cur_off;
            else if (p->a_demux.audio.present && p->a_idx < p->a_demux.audio.sample_count)
                cur_byte = p->a_demux.audio.samples[p->a_idx].offset;
            size_t ahead = stream_buf_buffered_ahead(ref_sb, cur_byte);
            uint64_t buf_end = cur_byte + ahead;
            if (buf_end > tot)
                buf_end = tot;
            short bx = (short)((buf_end * (uint64_t)inner_w) / tot);
            if (bx > 0) {
                Rect br = {(short)(p->r_scrub.top + 1), (short)(p->r_scrub.left + 1), (short)(p->r_scrub.bottom - 1),
                           (short)(p->r_scrub.left + 1 + bx)};
                RGBForeColor(&buf_c);
                PaintRect(&br);
            }
        }

        /* Played progress fill + thumb */
        short px = (short)(((uint64_t)pos_ms * (uint64_t)inner_w) / (uint64_t)dur_ms);
        if (px > inner_w)
            px = inner_w;
        if (px > 0) {
            Rect fr = {(short)(p->r_scrub.top + 1), (short)(p->r_scrub.left + 1), (short)(p->r_scrub.bottom - 1),
                       (short)(p->r_scrub.left + 1 + px)};
            RGBForeColor(&fill_c);
            PaintRect(&fr);
        }
        Rect th = {(short)(p->r_scrub.top - 1), (short)(p->r_scrub.left + px - 2), (short)(p->r_scrub.bottom + 1),
                   (short)(p->r_scrub.left + px + 4)};
        if (th.left < p->r_scrub.left)
            th.left = p->r_scrub.left;
        if (th.right > p->r_scrub.right)
            th.right = p->r_scrub.right;
        RGBForeColor(&thumb_c);
        PaintRect(&th);
        RGBForeColor(&bar_ln);
        FrameRect(&th);
    }

    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

static void draw_canvas(RecPlayer *p, WindowPtr target, const Rect *box)
{
    GrafPtr saved;
    GetPort(&saved);
    SetPort((GrafPtr)target);

    RGBColor bg = (target == p->fs_win) ? (RGBColor){0, 0, 0} : (RGBColor){0x1010, 0x1010, 0x1414};
    RGBColor br = {0x5555, 0x5555, 0x5A5A};
    RGBColor fg = {0xF0F0, 0xF0F0, 0xF0F0};

    Rect vid_area = *box;
    if (!p->fs_win)
        vid_area.bottom = p->r_bar.top;
    RGBBackColor(&bg);
    EraseRect(&vid_area);
    if (!p->fs_win) {
        RGBForeColor(&br);
        FrameRect(box);
    }

    if (p->fs_win && target == p->win) {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        Str255 ps;
        to_pstr("Fullscreen active - Esc or Cmd+F to return.", ps);
        short tw = StringWidth(ps);
        MoveTo((short)((box->left + box->right - tw) / 2), (short)((box->top + box->bottom) / 2));
        DrawString(ps);
    } else if (p->state == PS_PLAYING && p->vdec && p->have_frame) {
        blit_gworld_to_window(p);
    } else if (p->state == PS_ERROR && p->status_msg[0]) {
        RGBForeColor(&fg);
        TextFont(3);
        TextSize(10);
        TextFace(0);
        Str255 ps;
        to_pstr(p->status_msg, ps);
        short tw = StringWidth(ps);
        short cx = (short)((vid_area.left + vid_area.right - tw) / 2);
        short cy = (short)((vid_area.top + vid_area.bottom) / 2);
        if (cx < vid_area.left + 10)
            cx = (short)(vid_area.left + 10);
        MoveTo(cx, cy);
        DrawString(ps);
    }

    if (target == active_win(p) && !p->fs_win)
        draw_ctrl_bar(p);

    ForeColor(blackColor);
    BackColor(whiteColor);
    SetPort(saved);
}

/* ---- Decoder setup after demux succeeds ---- */

static bool start_decoders(RecPlayer *p)
{
    Mp4Track *vt = (p->want_video && p->v_demux.video.present) ? &p->v_demux.video : NULL;
    Mp4Track *at = p->a_demux.audio.present ? &p->a_demux.audio : (p->v_demux.audio.present ? &p->v_demux.audio : NULL);
    bool have_aud = p->aud_is_webm ? p->w_demux.ok : (at != NULL);

    if (!vt && !have_aud) {
        set_error(p, "No playable H.264, AAC, or Opus tracks.");
        return false;
    }

    if (p->aud_is_webm && p->w_demux.ok) {
        p->adec = aud_dec_open_opus(p->w_demux.channels, p->w_demux.sample_rate);
        if (!p->adec) {
            set_error(p, "Could not initialize Opus audio decoder.");
            return false;
        }
        uint32_t rate = aud_dec_sample_rate(p->adec);
        p->amac = aud_mac_open(rate ? rate : 48000u);
        if (!p->amac) {
            set_error(p, "Could not open Mac OS 9 Sound Manager channel.");
            return false;
        }
        aud_mac_set_volume(p->amac, p->volume);
    } else if (at) {
        p->adec = aud_dec_open(at->asc, at->asc_len);
        if (!p->adec) {
            set_error(p, "Could not initialize AAC audio decoder.");
            return false;
        }
        uint32_t rate = aud_dec_sample_rate(p->adec);
        if (rate == 0)
            rate = at->sample_rate ? at->sample_rate : 44100u;
        p->amac = aud_mac_open(rate);
        if (!p->amac) {
            set_error(p, "Could not open Mac OS 9 Sound Manager channel.");
            return false;
        }
        aud_mac_set_volume(p->amac, p->volume);
    }

    if (vt) {
        p->vdec = vid_dec_open(vt->avcC, vt->avcC_len);
        if (!p->vdec) {
            if (!have_aud) {
                set_error(p, "Could not initialize H.264 decoder.");
                return false;
            }
            /* If H.264 fails (e.g. Main/High without AVCDecLib), keep playing audio cleanly */
            snprintf(p->status_msg, sizeof p->status_msg, "Install AVCDecLib for High/Main H.264 (playing audio)");
        } else if (!vid_dec_has_altivec()) {
            /* G3 optimization: skip H.264 in-loop deblocking from frame 0 (~35-40% less decode CPU!) */
            vid_dec_set_skip(p->vdec, 2, 0);
        }
        if (p->vdec && p->vsync_enabled && !p->vbl) {
            p->vbl = vbl_start();
            p->vbl_stalled = false;
        } else if (p->vdec && !p->vsync_enabled) {
            dbg_log("VBL", "VSync disabled in Options");
        }
    }
    p->g3_skip_b = false;

    p->state = PS_PLAYING;
    p->paused = false;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;
    p->v_idx = 0;
    p->a_idx = 0;
    p->v_seg = 0;
    p->a_seg = 0;
    p->v_moof_ready = false;
    p->a_moof_ready = false;
    p->v_eof = (p->vdec == NULL);
    p->a_eof = (p->adec == NULL);
    p->vclock_base_ms = 0;
    p->vclock_start_tick = TickCount();
    p->last_paint_tick = p->vclock_start_tick;
    p->last_bar_tick = p->vclock_start_tick;
    p->perf_win_start_ms = au_mac_clock_ms();
    p->perf_dec_us = p->perf_yuv_us = p->perf_vsync_us = p->perf_copy_us = 0;
    p->perf_aud_us = p->perf_net_us = 0;
    p->perf_dec_calls = p->perf_frames_painted = 0;
    p->perf_vbl_start = p->vbl ? p->vbl->vbl_ticks : 0;
    p->perf_max_late_ms = 0;
    p->last_perf_line[0] = 0;

    /* Seek streams to initial_seek_ms (if recovering from 403) or first media byte offset */
    if (p->initial_seek_ms > 0) {
        uint32_t target = p->initial_seek_ms;
        p->initial_seek_ms = 0;
        rec_player_seek_ms(p, target);
    } else {
        if (p->aud_is_webm) {
            StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
            if (asb && p->w_demux.first_cluster_off > 0)
                stream_buf_seek(asb, p->w_demux.first_cluster_off);
        }
        if (p->v_demux.ok && !p->v_demux.fragmented && p->v_sb) {
            uint64_t off = UINT64_MAX;
            if (p->vdec && vt && vt->sample_count > 0 && vt->samples[0].offset < off)
                off = vt->samples[0].offset;
            if (p->adec && !p->aud_is_webm && p->v_demux.audio.present && p->v_demux.audio.sample_count > 0 &&
                p->v_demux.audio.samples[0].offset < off)
                off = p->v_demux.audio.samples[0].offset;
            if (off != UINT64_MAX)
                stream_buf_seek(p->v_sb, off);
        } else if (p->v_demux.ok || p->a_demux.ok) {
            if (p->v_sb && p->v_demux.sidx_count > 0)
                stream_buf_seek(p->v_sb, p->v_demux.sidx_segs[0].offset);
            if (p->a_sb && !p->aud_is_webm && p->a_demux.sidx_count > 0)
                stream_buf_seek(p->a_sb, p->a_demux.sidx_segs[0].offset);
        }
    }

    if (p->vdec && p->want_fullscreen)
        rec_player_set_fullscreen(p, true);
    compute_layout(p);

    char msg[128];
    if (p->vdec)
        snprintf(msg, sizeof msg, "Playing %s [%s]", p->label[0] ? p->label : "MP4", vid_dec_backend_name(p->vdec));
    else
        snprintf(msg, sizeof msg, "Playing %s", p->label[0] ? p->label : "AAC Audio");
    set_status(p, msg);
    return true;
}

/* ---- Probing ---- */

static bool request_url_refresh(RecPlayer *p, const char *which, StreamBuf *sb, const char *reason)
{
    if (!p || !sb || p->refresh_in_flight || p->refresh_attempts >= 8)
        return false;
    uint32_t resume = p->initial_seek_ms;
    if (p->state == PS_PLAYING)
        resume = (p->seek_wait_video || p->seek_aud_target_ms >= 0) ? p->last_seek_target_ms
                                                                    : rec_player_position_ms(p);
    p->refresh_in_flight = true;
    p->refresh_attempts++;
    p->err_403_pending = true;
    p->err_403_resume_ms = resume;
    dbg_log("403", "%s %s (HTTP %d, range %lu-%lu / %lu) -> seamless VISIONOS refresh #%d", which,
            reason ? reason : "refresh", stream_buf_http_status(sb), (unsigned long)stream_buf_fetch_start(sb),
            (unsigned long)stream_buf_fetch_end(sb), (unsigned long)stream_buf_total_len(sb), p->refresh_attempts);
    return true;
}

static void handle_sb_error(RecPlayer *p, const char *which, StreamBuf *sb)
{
    if (p->refresh_in_flight)
        return;
    int st = stream_buf_http_status(sb);
    dbg_log("NET", "%s stream error: %s (HTTP %d, range %lu-%lu / %lu)", which, stream_buf_error(sb), st,
            (unsigned long)stream_buf_fetch_start(sb), (unsigned long)stream_buf_fetch_end(sb),
            (unsigned long)stream_buf_total_len(sb));
    if (request_url_refresh(p, which, sb, stream_buf_error(sb)))
        return;
    set_error(p, stream_buf_error(sb));
}

static void step_probe_moov(RecPlayer *p)
{
    if (!p->v_sb)
        return;
    if (stream_buf_needs_refresh(p->v_sb)) {
        if (!p->refresh_in_flight && !request_url_refresh(p, "primary", p->v_sb, "HTTP 403"))
            handle_sb_error(p, "primary", p->v_sb);
        return;
    }
    if (stream_buf_has_error(p->v_sb)) {
        handle_sb_error(p, "primary", p->v_sb);
        return;
    }

    /* Phase B: downloading the moov box itself once located */
    if (p->moov_size > 0) {
        if (p->moov_size > kMaxMoovBytes) {
            set_error(p, "MP4 index too large for RAM.");
            return;
        }
        if (!p->moov_buf) {
            p->moov_buf = au_alloc((size_t)p->moov_size);
            p->moov_got = 0;
        }
        while (p->moov_got < (size_t)p->moov_size) {
            size_t rem = (size_t)p->moov_size - p->moov_got;
            size_t ask = rem > 65536u ? 65536u : rem;
            const uint8_t *ptr = NULL;
            if (!stream_buf_peek(p->v_sb, p->moov_off + p->moov_got, ask, &ptr)) {
                if (stream_buf_eof(p->v_sb, p->moov_off + p->moov_got)) {
                    set_error(p, "Truncated MP4 index.");
                }
                return;
            }
            memcpy(p->moov_buf + p->moov_got, ptr, ask);
            p->moov_got += ask;
            stream_buf_consume_to(p->v_sb, p->moov_off + p->moov_got);
        }
        bool ok = mp4_demux_parse_moov(&p->v_demux, p->moov_buf, (size_t)p->moov_size);
        au_free(p->moov_buf);
        p->moov_buf = NULL;
        p->moov_size = 0;
        if (!ok) {
            set_error(p, p->v_demux.error[0] ? p->v_demux.error : "Could not parse MP4 moov.");
            return;
        }
        if (p->v_demux.fragmented) {
            /* Single-file fragmented MP4 (e.g. direct DASH URL): switch to DASH init probe */
            p->a_sb = p->v_sb;
            p->v_sb = NULL;
            mp4_demux_free(&p->v_demux);
            mp4_demux_init(&p->v_demux);
            p->state = PS_PROBE_DASH;
            stream_buf_seek(p->a_sb, 0);
            return;
        }
        start_decoders(p);
        return;
    }

    /* Phase A: walk top-level boxes to locate moov */
    size_t avail = stream_buf_buffered_ahead(p->v_sb, p->probe_off);
    if (avail < 16) {
        const uint8_t *ptr = NULL;
        (void)stream_buf_peek(p->v_sb, p->probe_off, 16, &ptr);
        if (stream_buf_eof(p->v_sb, p->probe_off))
            set_error(p, "MP4 moov box not found.");
        return;
    }
    size_t inspect = avail > kProgProbeBytes ? kProgProbeBytes : avail;
    const uint8_t *ptr = NULL;
    if (!stream_buf_peek(p->v_sb, p->probe_off, inspect, &ptr))
        return;

    if (p->probe_off == 0 && webm_is_ebml(ptr, inspect)) {
        if (inspect < kDashProbeBytes && !stream_buf_eof(p->v_sb, inspect)) {
            const uint8_t *wptr = NULL;
            if (!stream_buf_peek(p->v_sb, 0, kDashProbeBytes, &wptr))
                return;
            ptr = wptr;
            inspect = kDashProbeBytes;
        }
        if (!webm_demux_parse_header(&p->w_demux, ptr, inspect)) {
            set_error(p, "Could not parse WebM Opus header.");
            return;
        }
        p->aud_is_webm = true;
        start_decoders(p);
        return;
    }

    uint64_t moff = 0, msz = 0, next = 0;
    int rc = mp4_probe_find_moov(ptr, inspect, p->probe_off, &moff, &msz, &next);
    if (rc == 1) {
        if (msz == 0 && stream_buf_total_len(p->v_sb) > moff)
            msz = stream_buf_total_len(p->v_sb) - moff;
        if (msz < 16) {
            set_error(p, "Invalid MP4 moov size.");
            return;
        }
        p->moov_off = moff;
        p->moov_size = msz;
        p->moov_got = 0;
        stream_buf_seek(p->v_sb, moff);
    } else if (rc == 2) {
        p->probe_hops++;
        if (p->probe_hops > 64) {
            set_error(p, "Too many MP4 boxes before moov.");
            return;
        }
        p->probe_off = next;
        stream_buf_seek(p->v_sb, next);
    } else if (rc < 0) {
        set_error(p, "Not a valid MP4/M4A file.");
    }
}

static void step_probe_dash(RecPlayer *p)
{
    if (p->a_sb && stream_buf_needs_refresh(p->a_sb)) {
        if (!p->refresh_in_flight && !request_url_refresh(p, "audio", p->a_sb, "HTTP 403"))
            handle_sb_error(p, "audio", p->a_sb);
        return;
    }
    if (p->v_sb && stream_buf_needs_refresh(p->v_sb)) {
        if (!p->refresh_in_flight && !request_url_refresh(p, "video", p->v_sb, "HTTP 403"))
            handle_sb_error(p, "video", p->v_sb);
        return;
    }
    if (p->a_sb && stream_buf_has_error(p->a_sb)) {
        handle_sb_error(p, "audio", p->a_sb);
        return;
    }
    if (p->v_sb) {
        int vr = stream_buf_retry_count(p->v_sb);
        if (vr != p->last_v_retry_log) {
            p->last_v_retry_log = vr;
            if (vr > 0)
                dbg_log("NET", "video retry #%d (http=%d range=%lu-%lu)", vr, stream_buf_http_status(p->v_sb),
                        (unsigned long)stream_buf_fetch_start(p->v_sb), (unsigned long)stream_buf_fetch_end(p->v_sb));
        }
    }
    if (p->a_sb) {
        int ar = stream_buf_retry_count(p->a_sb);
        if (ar != p->last_a_retry_log) {
            p->last_a_retry_log = ar;
            if (ar > 0)
                dbg_log("NET", "audio retry #%d (http=%d range=%lu-%lu)", ar, stream_buf_http_status(p->a_sb),
                        (unsigned long)stream_buf_fetch_start(p->a_sb), (unsigned long)stream_buf_fetch_end(p->a_sb));
        }
    }
    if (p->v_sb && stream_buf_has_error(p->v_sb)) {
        handle_sb_error(p, "video", p->v_sb);
        return;
    }

    if (p->a_sb && !p->a_demux.ok && !p->w_demux.ok) {
        size_t need = kDashProbeBytes;
        uint64_t tot = stream_buf_total_len(p->a_sb);
        if (tot > 0 && tot < need)
            need = (size_t)tot;
        const uint8_t *ptr = NULL;
        if (!stream_buf_peek(p->a_sb, 0, need, &ptr))
            return;
        if (webm_is_ebml(ptr, need)) {
            if (!webm_demux_parse_header(&p->w_demux, ptr, need)) {
                set_error(p, "Could not parse WebM Opus header.");
                return;
            }
            p->aud_is_webm = true;
        } else if (!mp4_demux_parse_dash_init(&p->a_demux, ptr, need)) {
            set_error(p, "Could not parse DASH audio index.");
            return;
        }
    }

    if (p->v_sb && !p->v_demux.ok) {
        size_t need = kDashProbeBytes;
        uint64_t tot = stream_buf_total_len(p->v_sb);
        if (tot > 0 && tot < need)
            need = (size_t)tot;
        const uint8_t *ptr = NULL;
        if (!stream_buf_peek(p->v_sb, 0, need, &ptr))
            return;
        if (!mp4_demux_parse_dash_init(&p->v_demux, ptr, need)) {
            set_error(p, "Could not parse DASH video index.");
            return;
        }
    }

    if ((!p->a_sb || p->a_demux.ok || p->w_demux.ok) && (!p->v_sb || p->v_demux.ok))
        start_decoders(p);
}

/* ---- DASH fragment helper ---- */

static bool ensure_dash_moof(StreamBuf *sb, Mp4Demux *d, bool for_video, int *seg_idx, uint32_t *sample_idx,
                             bool *moof_ready, bool *track_eof)
{
    if (!d->fragmented)
        return true;
    if (*moof_ready) {
        Mp4Track *tr = for_video ? &d->video : &d->audio;
        if (*sample_idx < tr->sample_count)
            return true;
        /* Advance to next sidx segment */
        (*seg_idx)++;
        *sample_idx = 0;
        *moof_ready = false;
    }
    if (*seg_idx < 0 || (uint32_t)*seg_idx >= d->sidx_count) {
        *track_eof = true;
        return false;
    }
    const DashSegEntry *sg = &d->sidx_segs[*seg_idx];
    /* Peek the moof header (first 8 bytes tell us exact moof length) */
    const uint8_t *hdr = NULL;
    if (!stream_buf_peek(sb, sg->offset, 8, &hdr))
        return false;
    uint32_t moof_sz =
        ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) | ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    if (moof_sz < 16 || moof_sz > 256u * 1024u) {
        *track_eof = true;
        return false;
    }
    const uint8_t *moof = NULL;
    if (!stream_buf_peek(sb, sg->offset, moof_sz, &moof))
        return false;
    if (!mp4_demux_parse_moof(d, for_video, moof, moof_sz, sg->offset, sg->start_ms)) {
        *track_eof = true;
        return false;
    }
    *sample_idx = 0;
    *moof_ready = true;
    return true;
}

/* ---- Active Playback Pump ---- */

static void step_playing(RecPlayer *p)
{
    if (p->v_sb && stream_buf_needs_refresh(p->v_sb) && !p->refresh_in_flight) {
        if (!request_url_refresh(p, "video/primary", p->v_sb, "HTTP 403")) {
            handle_sb_error(p, "video/primary", p->v_sb);
            return;
        }
    }
    if (p->a_sb && stream_buf_needs_refresh(p->a_sb) && !p->refresh_in_flight) {
        if (!request_url_refresh(p, "audio", p->a_sb, "HTTP 403")) {
            handle_sb_error(p, "audio", p->a_sb);
            return;
        }
    }
    if (p->v_sb && stream_buf_has_error(p->v_sb)) {
        handle_sb_error(p, "video/primary", p->v_sb);
        if (p->state == PS_ERROR)
            return;
    }
    if (p->a_sb && stream_buf_has_error(p->a_sb)) {
        handle_sb_error(p, "audio", p->a_sb);
        if (p->state == PS_ERROR)
            return;
    }
    if (p->v_sb) {
        int vr = stream_buf_retry_count(p->v_sb);
        if (vr != p->last_v_retry_log) {
            p->last_v_retry_log = vr;
            if (vr > 0)
                dbg_log("NET", "video retry #%d (http=%d range=%lu-%lu)", vr, stream_buf_http_status(p->v_sb),
                        (unsigned long)stream_buf_fetch_start(p->v_sb), (unsigned long)stream_buf_fetch_end(p->v_sb));
        }
    }
    if (p->a_sb) {
        int ar = stream_buf_retry_count(p->a_sb);
        if (ar != p->last_a_retry_log) {
            p->last_a_retry_log = ar;
            if (ar > 0)
                dbg_log("NET", "audio retry #%d (http=%d range=%lu-%lu)", ar, stream_buf_http_status(p->a_sb),
                        (unsigned long)stream_buf_fetch_start(p->a_sb), (unsigned long)stream_buf_fetch_end(p->a_sb));
        }
    }

    if (p->amac)
        aud_mac_idle(p->amac);

    if (p->paused)
        return;

    /* 1. Feed Audio (priority #1 so sound NEVER clicks or starves!) */
    if (p->seek_wait_video && (TickCount() - p->seek_wait_tick) >= 90UL)
        p->seek_wait_video = false;
    if (p->adec && p->amac && !p->a_eof && !p->seek_wait_video) {
        uint32_t aud_t0 = au_mac_clock_us();
        StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
        if (p->aud_is_webm) {
            if (p->seek_aud_target_ms >= 0) {
                uint32_t goal = (uint32_t)p->seek_aud_target_ms;
                for (int skip = 0; skip < 600; skip++) {
                    const uint8_t *pkt = NULL;
                    size_t psz = 0;
                    uint32_t pts = 0;
                    int wr = webm_demux_next_packet(&p->w_demux, asb, &pkt, &psz, &pts);
                    if (wr < 0) {
                        p->a_eof = true;
                        p->seek_aud_target_ms = -1;
                        break;
                    }
                    if (wr == 0)
                        break;
                    if (pts + 20u >= goal) {
                        p->seek_aud_target_ms = -1;
                        aud_mac_flush(p->amac, pts);
                        dbg_log("PLAY", "Opus seek synced: goal=%lu ms -> pkt=%lu ms", (unsigned long)goal,
                                (unsigned long)pts);
                        int frames = aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                        if (frames > 0)
                            aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                        break;
                    }
                    /* Decode 2 preroll frames (40 ms) right before target so Opus MDCT resumes click-free */
                    if (pts + 60u >= goal)
                        (void)aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                }
            }
            if (p->seek_aud_target_ms < 0 && !p->a_eof) {
                for (int burst = 0; burst < 6 && aud_mac_free_frames(p->amac) >= 1024; burst++) {
                    const uint8_t *pkt = NULL;
                    size_t psz = 0;
                    uint32_t pts = 0;
                    int wr = webm_demux_next_packet(&p->w_demux, asb, &pkt, &psz, &pts);
                    if (wr < 0) {
                        p->a_eof = true;
                        break;
                    }
                    if (wr == 0)
                        break;
                    int frames = aud_dec_decode(p->adec, pkt, psz, p->pcm_tmp, 4096);
                    if (frames > 0)
                        aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                }
            }
            aud_mac_idle(p->amac);
        } else {
            Mp4Demux *adm = p->a_sb ? &p->a_demux : &p->v_demux;

            for (int burst = 0; burst < 4 && aud_mac_free_frames(p->amac) >= 2048; burst++) {
                if (!ensure_dash_moof(asb, adm, false, &p->a_seg, &p->a_idx, &p->a_moof_ready, &p->a_eof))
                    break;
                if (p->seek_aud_target_ms >= 0 && adm->audio.sample_count > 0) {
                    uint32_t goal = (uint32_t)p->seek_aud_target_ms;
                    p->seek_aud_target_ms = -1;
                    p->a_idx = mp4_track_find_sample_at_ms(&adm->audio, goal);
                    if (p->a_idx < adm->audio.sample_count)
                        aud_mac_flush(p->amac, adm->audio.samples[p->a_idx].pts_ms);
                }
                if (p->a_idx >= adm->audio.sample_count) {
                    if (!adm->fragmented)
                        p->a_eof = true;
                    break;
                }
                const Mp4Sample *s = &adm->audio.samples[p->a_idx];
                const uint8_t *ptr = NULL;
                if (!stream_buf_peek(asb, s->offset, s->size, &ptr)) {
                    if (stream_buf_eof(asb, s->offset))
                        p->a_eof = true;
                    break;
                }
                int frames = aud_dec_decode(p->adec, ptr, s->size, p->pcm_tmp, 4096);
                if (frames > 0)
                    aud_mac_push_pcm(p->amac, p->pcm_tmp, frames);
                p->a_idx++;
            }
            aud_mac_idle(p->amac);
        }
        p->perf_aud_us += (uint32_t)(au_mac_clock_us() - aud_t0);
    }

    /* 2. Feed Video synced to master audio clock */
    uint32_t now_ms = rec_player_position_ms(p);
    if (p->vdec && p->v_sb && !p->v_eof) {
        bool is_g3 = !vid_dec_has_altivec();
        unsigned long vid_start_tick = TickCount();
        for (int vstep = 0; vstep < 3; vstep++) {
            if (!ensure_dash_moof(p->v_sb, &p->v_demux, true, &p->v_seg, &p->v_idx, &p->v_moof_ready, &p->v_eof))
                break;
            if (p->v_idx >= p->v_demux.video.sample_count) {
                if (!p->v_demux.fragmented)
                    p->v_eof = true;
                break;
            }
            const Mp4Sample *s = &p->v_demux.video.samples[p->v_idx];
            /* Pace H.264 decoder INPUT by monotonic dts_ms (NOT pts_ms!), because P-frames
             * have pts = dts + 125..250 ms for B-frame reordering; gating on pts_ms stalls
             * every mini-GOP for 250 ms and triggers false late-frame resets! */
            uint32_t feed_ms = s->dts_ms;
            if (!p->seek_wait_video && feed_ms > now_ms + 16u)
                break;

            /* Adaptive G3/slow-CPU frame-sync rescue */
            int32_t late = (int32_t)now_ms - (int32_t)feed_ms;
            if (is_g3) {
                /* G3: keep deblocking off (skip_loop=2); generous hysteresis so 360p30 holds
                 * smooth 30 fps without premature B-frame drops on brief motion spikes. */
                if (late > 240)
                    p->g3_skip_b = true;
                else if (late < 100)
                    p->g3_skip_b = false;
                vid_dec_set_skip(p->vdec, 2, p->g3_skip_b ? 1 : 0);
            } else {
                if (late > 180)
                    vid_dec_set_skip(p->vdec, 2, 1);
                else if (late > 100)
                    vid_dec_set_skip(p->vdec, 2, 0);
                else if (late < 40)
                    vid_dec_set_skip(p->vdec, 0, 0);
            }

            if (late > 600) {
                /* On fragmented DASH, jump straight to a newer sidx segment if one already started */
                if (p->v_demux.fragmented && p->v_demux.sidx_count > 1) {
                    int target_seg = mp4_demux_find_sidx_at_ms(&p->v_demux, now_ms);
                    if (target_seg > p->v_seg) {
                        p->v_seg = target_seg;
                        p->v_idx = 0;
                        p->v_moof_ready = false;
                        p->g3_skip_b = false;
                        vid_dec_reset(p->vdec);
                        vid_dec_set_skip(p->vdec, is_g3 ? 2 : 0, 0);
                        stream_buf_seek(p->v_sb, p->v_demux.sidx_segs[target_seg].offset);
                        break;
                    }
                }
                /* Fast-forward to a newer keyframe inside current moof/moov if one already passed */
                uint32_t best_kf = p->v_idx;
                for (uint32_t k = p->v_idx + 1; k < p->v_demux.video.sample_count; k++) {
                    if (p->v_demux.video.samples[k].dts_ms > now_ms)
                        break;
                    if (p->v_demux.video.samples[k].is_key)
                        best_kf = k;
                }
                if (best_kf > p->v_idx) {
                    p->v_idx = best_kf;
                    s = &p->v_demux.video.samples[p->v_idx];
                    p->g3_skip_b = false;
                    vid_dec_reset(p->vdec);
                    vid_dec_set_skip(p->vdec, is_g3 ? 2 : 0, 0);
                }
            }

            const uint8_t *ptr = NULL;
            if (!stream_buf_peek(p->v_sb, s->offset, s->size, &ptr)) {
                if (stream_buf_eof(p->v_sb, s->offset))
                    p->v_eof = true;
                break;
            }
            VidFrame frame;
            uint32_t dt0 = au_mac_clock_us();
            int rc = vid_dec_decode(p->vdec, ptr, s->size, &frame);
            p->perf_dec_us += (uint32_t)(au_mac_clock_us() - dt0);
            p->perf_dec_calls++;
            if (rc == 1) {
                p->no_out_frames = 0;
            } else if (++p->no_out_frames == 30) {
                dbg_log("VID", "No output for 30 frames (rc=%d skip_b=%d idx=%lu/%lu)", rc, p->g3_skip_b ? 1 : 0,
                        (unsigned long)p->v_idx, (unsigned long)p->v_demux.video.sample_count);
                p->g3_skip_b = false;
                vid_dec_set_skip(p->vdec, is_g3 ? 2 : 0, 0);
                p->no_out_frames = 0;
            }
            if (late > p->perf_max_late_ms)
                p->perf_max_late_ms = late;
            p->v_idx++;
            unsigned long now_tick = TickCount();
            bool force_paint = (now_tick - p->last_paint_tick) >= 15UL;
            if (rc == 1 && (late < 300 || force_paint || !p->have_frame)) {
                WindowPtr aw = active_win(p);
                int dst_w = p->vid_dst_rect.right - p->vid_dst_rect.left;
                int dst_h = p->vid_dst_rect.bottom - p->vid_dst_rect.top;
                bool want_icm = (p->fs_win != NULL && aw == p->fs_win && !p->icm_failed &&
                                 (dst_w > frame.width || dst_h > frame.height));
                bool used_icm = false;
                if (want_icm && ensure_icm(p, aw, frame.width, frame.height, &p->vid_dst_rect)) {
                    uint32_t yt0 = au_mac_clock_us();
                    vid_blit_uyvy(&frame, p->icm_buf, p->icm_w * 2, p->icm_is_yuv2);
                    p->perf_yuv_us += (uint32_t)(au_mac_clock_us() - yt0);
                    p->icm_have_frame = true;
                    p->have_frame = true;
                    p->last_paint_tick = now_tick;
                    if (p->seek_wait_video) {
                        p->seek_wait_video = false;
                        p->vclock_start_tick = now_tick;
                        if (p->seek_aud_target_ms >= 0)
                            p->seek_aud_target_ms = (int32_t)s->pts_ms;
                    }
                    if (p->vsync_enabled && p->vbl && !p->vbl_stalled) {
                        vbl_check_fallback(p->vbl);
                        if (late < 120) {
                            uint32_t cur_vbl = p->vbl->vbl_ticks;
                            if (cur_vbl > 0) {
                                uint32_t vt0 = au_mac_clock_us();
                                while (p->vbl->vbl_ticks == cur_vbl && (uint32_t)(au_mac_clock_us() - vt0) < 22000u) {
                                    /* Wait for CRT beam retrace */
                                }
                                p->perf_vsync_us += (uint32_t)(au_mac_clock_us() - vt0);
                                if (p->vbl->vbl_ticks == cur_vbl) {
                                    if (++p->vbl->consecutive_timeouts >= 5)
                                        p->vbl_stalled = true;
                                } else {
                                    p->vbl->consecutive_timeouts = 0;
                                }
                            }
                        }
                    }
                    uint32_t ct0 = au_mac_clock_us();
                    if (blit_icm_frame(p)) {
                        p->perf_copy_us += (uint32_t)(au_mac_clock_us() - ct0);
                        p->perf_frames_painted++;
                        used_icm = true;
                    }
                } else if (!want_icm && p->icm_seq) {
                    free_icm(p);
                }

                if (!used_icm) {
                    /* Never CPU-upscale: keep GWorld <= native decoded frame size so 1:1 2x2 word-packed
                     * blitter runs at full speed and QuickDraw/ATI hardware CopyBits scales to fullscreen! */
                    int gw_w = (frame.width < dst_w) ? frame.width : dst_w;
                    int gw_h = (frame.height < dst_h) ? frame.height : dst_h;
                    gw_w &= ~1;
                    gw_h &= ~1;
                    if (gw_w < 16)
                        gw_w = frame.width;
                    if (gw_h < 16)
                        gw_h = frame.height;
                    if (ensure_gworld(p, gw_w, gw_h)) {
                        PixMapHandle pm = GetGWorldPixMap(p->gw);
                        Ptr base = pm ? GetPixBaseAddr(pm) : NULL;
                        int stride = pm ? ((**pm).rowBytes & 0x3FFF) : 0;
                        if (base && stride > 0) {
                            uint32_t yt0 = au_mac_clock_us();
                            if (p->gw_depth == 16)
                                vid_blit_rgb16(&frame, (uint16_t *)base, stride, gw_w, gw_h);
                            else
                                vid_blit_rgb32(&frame, (uint32_t *)base, stride, gw_w, gw_h);
                            p->perf_yuv_us += (uint32_t)(au_mac_clock_us() - yt0);
                            p->have_frame = true;
                            p->last_paint_tick = now_tick;
                            if (p->seek_wait_video) {
                                p->seek_wait_video = false;
                                p->vclock_start_tick = now_tick;
                                if (p->seek_aud_target_ms >= 0)
                                    p->seek_aud_target_ms = (int32_t)s->pts_ms;
                            }
                            /* VSync: wait for the exact CRT vertical blanking edge when on time
                             * so CopyBits races ahead of scanline 0 with zero tearing. Uses a
                             * 22 ms microsecond timeout (never TickCount<2!) and auto-falls back
                             * to VInstall if SlotVInstall never ticks on this PCI display slot. */
                            if (p->vsync_enabled && p->vbl && !p->vbl_stalled) {
                                vbl_check_fallback(p->vbl);
                                if (late < 120) {
                                    uint32_t cur_vbl = p->vbl->vbl_ticks;
                                    if (cur_vbl > 0) {
                                        uint32_t vt0 = au_mac_clock_us();
                                        while (p->vbl->vbl_ticks == cur_vbl &&
                                               (uint32_t)(au_mac_clock_us() - vt0) < 22000u) {
                                            /* Wait for CRT beam retrace */
                                        }
                                        p->perf_vsync_us += (uint32_t)(au_mac_clock_us() - vt0);
                                        if (p->vbl->vbl_ticks == cur_vbl) {
                                            if (++p->vbl->consecutive_timeouts >= 5)
                                                p->vbl_stalled = true;
                                        } else {
                                            p->vbl->consecutive_timeouts = 0;
                                        }
                                    }
                                }
                            }
                            uint32_t ct0 = au_mac_clock_us();
                            blit_gworld_to_window(p);
                            p->perf_copy_us += (uint32_t)(au_mac_clock_us() - ct0);
                            p->perf_frames_painted++;
                        }
                    }
                }
                break; /* Painted a frame; yield back to audio & event loop */
            }
            if (rc == 1 || now_tick != vid_start_tick)
                break;
        }
    }

    /* 2b. Emit 2-second rolling performance breakdown into Debug Log */
    if (p->vdec) {
        uint32_t now_clock_ms = au_mac_clock_ms();
        uint32_t dt_ms = now_clock_ms - p->perf_win_start_ms;
        if (dt_ms >= 2000u) {
            uint32_t pf = p->perf_frames_painted;
            uint32_t dc = p->perf_dec_calls;
            unsigned long fps10 = (unsigned long)(((uint64_t)pf * 10000ULL) / (uint64_t)dt_ms);
            unsigned long dec10 = dc > 0 ? (unsigned long)((uint64_t)p->perf_dec_us / ((uint64_t)dc * 100ULL)) : 0;
            unsigned long yuv10 = pf > 0 ? (unsigned long)((uint64_t)p->perf_yuv_us / ((uint64_t)pf * 100ULL)) : 0;
            unsigned long vs10 = pf > 0 ? (unsigned long)((uint64_t)p->perf_vsync_us / ((uint64_t)pf * 100ULL)) : 0;
            unsigned long cb10 = pf > 0 ? (unsigned long)((uint64_t)p->perf_copy_us / ((uint64_t)pf * 100ULL)) : 0;
            unsigned long aud_pct = (unsigned long)(((uint64_t)p->perf_aud_us / 10ULL) / (uint64_t)dt_ms);
            unsigned long net_pct = (unsigned long)(((uint64_t)p->perf_net_us / 10ULL) / (uint64_t)dt_ms);
            uint32_t cur_vbl_t = p->vbl ? p->vbl->vbl_ticks : 0;
            unsigned long vbl_hz = (unsigned long)(((uint64_t)(cur_vbl_t - p->perf_vbl_start) * 1000ULL) / (uint64_t)dt_ms);
            p->perf_vbl_start = cur_vbl_t;
            char mode_tag[16];
            int pw = p->gw_w, ph = p->gw_h;
            if (p->icm_seq) {
                snprintf(mode_tag, sizeof mode_tag, "%s", p->icm_is_yuv2 ? "yuv2" : "2vuy");
                pw = p->icm_w;
                ph = p->icm_h;
            } else {
                snprintf(mode_tag, sizeof mode_tag, "%db", p->gw_depth);
            }
            snprintf(p->last_perf_line, sizeof p->last_perf_line,
                     "%lu.%lufps %s %dx%d d:%lu.%lu y:%lu.%lu v:%lu.%lu(%luHz) c:%lu.%lu a:%lu%% n:%lu%% L:%ld",
                     fps10 / 10UL, fps10 % 10UL, mode_tag, pw, ph, dec10 / 10UL, dec10 % 10UL, yuv10 / 10UL,
                     yuv10 % 10UL, vs10 / 10UL, vs10 % 10UL, vbl_hz, cb10 / 10UL, cb10 % 10UL, aud_pct, net_pct,
                     (long)p->perf_max_late_ms);
            dbg_log("PERF", "%s", p->last_perf_line);

            p->perf_win_start_ms = now_clock_ms;
            p->perf_dec_us = p->perf_yuv_us = p->perf_vsync_us = p->perf_copy_us = 0;
            p->perf_aud_us = p->perf_net_us = 0;
            p->perf_dec_calls = p->perf_frames_painted = 0;
            p->perf_max_late_ms = 0;
        }
    }

    /* 3. Advance StreamBuf sliding windows safely (anchor to lowest active track offset!) */
    if (p->v_sb) {
        if (!p->vdec && p->aud_is_webm && p->w_demux.ok) {
            stream_buf_consume_to(p->v_sb, p->w_demux.cur_off);
        } else {
            uint64_t min_off = UINT64_MAX;
            if (p->vdec && !p->v_eof && p->v_idx < p->v_demux.video.sample_count)
                min_off = p->v_demux.video.samples[p->v_idx].offset;
            if (!p->a_sb && p->adec && !p->a_eof && p->a_idx < p->v_demux.audio.sample_count) {
                uint64_t ao = p->v_demux.audio.samples[p->a_idx].offset;
                if (ao < min_off)
                    min_off = ao;
            }
            if (min_off != UINT64_MAX)
                stream_buf_consume_to(p->v_sb, min_off);
        }
    }
    if (p->a_sb && p->adec && !p->a_eof) {
        if (p->aud_is_webm && p->w_demux.ok)
            stream_buf_consume_to(p->a_sb, p->w_demux.cur_off);
        else if (p->a_idx < p->a_demux.audio.sample_count)
            stream_buf_consume_to(p->a_sb, p->a_demux.audio.samples[p->a_idx].offset);
    }

    /* 4. Update scrub bar every 30 ticks on G3 / 15 ticks on G4 (skipped in fullscreen!) */
    if (!p->fs_win) {
        unsigned long nt = TickCount();
        unsigned long bar_interval = vid_dec_has_altivec() ? 15UL : 30UL;
        if ((nt - p->last_bar_tick) >= bar_interval) {
            p->last_bar_tick = nt;
            draw_ctrl_bar(p);
        }
    }

    /* 5. Check end-of-track */
    bool aud_done = !p->amac || (p->a_eof && aud_mac_is_drained(p->amac));
    bool vid_done = !p->vdec || p->v_eof;
    if (aud_done && vid_done && !p->finished_reported) {
        p->finished = true;
    }
}

/* ---- Public API ---- */

void rec_player_global_init(void)
{
    vid_blit_init();
    vid_dec_global_init();
}

RecPlayer *rec_player_new(WindowPtr win, AuNet *net)
{
    RecPlayer *p = au_calloc(sizeof *p);
    p->win = win;
    p->net = net;
    p->seek_aud_target_ms = -1;
    p->volume = 256;
    p->vsync_enabled = true;
    return p;
}

static void close_fs_win(RecPlayer *p)
{
    free_icm(p);
    if (p->fs_win) {
        DisposeWindow(p->fs_win);
        p->fs_win = NULL;
    }
    fs_restore_chrome(p);
}

void rec_player_stop(RecPlayer *p)
{
    if (!p)
        return;
    stream_buf_close(p->v_sb);
    p->v_sb = NULL;
    stream_buf_close(p->a_sb);
    p->a_sb = NULL;
    mp4_demux_free(&p->v_demux);
    mp4_demux_free(&p->a_demux);
    webm_demux_free(&p->w_demux);
    p->aud_is_webm = false;
    au_free(p->moov_buf);
    p->moov_buf = NULL;
    vid_dec_close(p->vdec);
    p->vdec = NULL;
    aud_dec_close(p->adec);
    p->adec = NULL;
    aud_mac_close(p->amac);
    p->amac = NULL;
    vbl_stop(p->vbl);
    p->vbl = NULL;
    p->vbl_stalled = false;
    p->icm_failed = false;
    free_gworld(p);
    close_fs_win(p);

    p->state = PS_IDLE;
    p->want_video = false;
    p->want_fullscreen = false;
    p->two_track = false;
    p->paused = false;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;
    p->initial_seek_ms = 0;
    p->last_seek_target_ms = 0;
    p->err_403_pending = false;
    p->err_403_resume_ms = 0;
    p->refresh_in_flight = false;
    p->refresh_attempts = 0;
    p->last_v_retry_log = 0;
    p->last_a_retry_log = 0;
    p->probe_off = 0;
    p->moov_off = 0;
    p->moov_size = 0;
    p->moov_got = 0;
    p->probe_hops = 0;
    p->label[0] = 0;
    p->status_msg[0] = 0;
    compute_layout(p);
    inval_active(p, &p->rect);
}

void rec_player_free(RecPlayer *p)
{
    if (!p)
        return;
    rec_player_stop(p);
    au_free(p);
}

bool rec_player_play_stream(RecPlayer *p, const RecStreamSpec *spec, const Rect *player_rect)
{
    if (!p || !spec || !spec->primary_url || !spec->primary_url[0] || !player_rect)
        return false;
    rec_player_stop(p);
    p->rect = *player_rect;
    compute_layout(p);

    const char *ua = (spec->user_agent && spec->user_agent[0]) ? spec->user_agent : "Recordilla/0.1 (Mac OS 9)";
    bool has_aud = (spec->audio_url && spec->audio_url[0]);

    p->want_video = spec->want_video;
    p->want_fullscreen = spec->want_video && spec->fullscreen;
    p->two_track = spec->want_video && has_aud;
    p->initial_seek_ms = spec->initial_seek_ms;
    p->last_seek_target_ms = spec->initial_seek_ms;
    p->err_403_pending = false;
    snprintf(p->label, sizeof p->label, "%s",
             (spec->title && spec->title[0]) ? spec->title : (spec->want_video ? "Stream" : "AAC Audio"));
    dbg_log("PLAY", "Start stream: vid=%d two_track=%d init_seek=%lu ms len=%lu/%lu", p->want_video ? 1 : 0,
            p->two_track ? 1 : 0, (unsigned long)p->initial_seek_ms, (unsigned long)spec->primary_len,
            (unsigned long)spec->audio_len);

    if (p->two_track) {
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kVidWinCap);
        p->a_sb = stream_buf_open_url(p->net, spec->audio_url, ua, spec->audio_len, kAudWinCap);
        if (!p->v_sb || !p->a_sb) {
            rec_player_stop(p);
            set_error(p, "Could not open 2-track DASH stream.");
            return false;
        }
        p->state = PS_PROBE_DASH;
        set_status(p, "Connecting to DASH stream...");
    } else if (!spec->want_video) {
        /* Audio-only stream: probe moov first; auto-switches to DASH sidx if fragmented! */
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kAudWinCap);
        if (!p->v_sb) {
            set_error(p, "Could not open audio stream.");
            return false;
        }
        p->state = PS_PROBE_MOOV;
        set_status(p, "Connecting to audio stream...");
    } else {
        p->v_sb = stream_buf_open_url(p->net, spec->primary_url, ua, spec->primary_len, kVidWinCap);
        if (!p->v_sb) {
            set_error(p, "Could not open media stream.");
            return false;
        }
        p->state = PS_PROBE_MOOV;
        set_status(p, "Connecting to media stream...");
    }
    return true;
}

bool rec_player_play_file(RecPlayer *p, const FSSpec *spec, bool fullscreen, const Rect *player_rect)
{
    if (!p || !spec || !player_rect)
        return false;
    rec_player_stop(p);
    p->rect = *player_rect;
    compute_layout(p);

    p->want_video = true;
    p->want_fullscreen = fullscreen;
    snprintf(p->label, sizeof p->label, "Local File");
    p->v_sb = stream_buf_open_mac_file(spec, kVidWinCap);
    if (!p->v_sb) {
        set_error(p, "Could not open local file.");
        return false;
    }
    p->state = PS_PROBE_MOOV;
    set_status(p, "Opening file...");
    return true;
}

void rec_player_toggle_pause(RecPlayer *p)
{
    if (!p || p->state != PS_PLAYING)
        return;
    p->paused = !p->paused;
    if (p->amac)
        aud_mac_set_paused(p->amac, p->paused);
    else if (p->paused)
        p->vclock_base_ms = rec_player_position_ms(p);
    else
        p->vclock_start_tick = TickCount();
    if (!p->paused) {
        /* Reset rolling perf window on resume so pause duration doesn't skew FPS/net stats */
        p->perf_win_start_ms = au_mac_clock_ms();
        p->perf_dec_us = p->perf_yuv_us = p->perf_vsync_us = p->perf_copy_us = 0;
        p->perf_aud_us = p->perf_net_us = 0;
        p->perf_dec_calls = p->perf_frames_painted = 0;
        p->perf_max_late_ms = 0;
        p->last_paint_tick = TickCount();
    }
    dbg_log("PLAY", "%s at %lu ms", p->paused ? "Paused" : "Resumed", (unsigned long)rec_player_position_ms(p));
    draw_ctrl_bar(p);
}

void rec_player_seek_ms(RecPlayer *p, uint32_t target_ms)
{
    if (!p || p->state != PS_PLAYING)
        return;
    uint32_t dur = rec_player_duration_ms(p);
    if (dur > 0 && target_ms > dur)
        target_ms = dur;

    uint32_t actual_ms = target_ms;
    p->last_seek_target_ms = target_ms;
    p->finished = false;
    p->finished_reported = false;
    p->seek_aud_target_ms = -1;
    p->seek_wait_video = false;

    if (p->aud_is_webm && !p->vdec) {
        StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
        uint32_t a_act = target_ms;
        uint64_t off = webm_demux_seek_ms(&p->w_demux, asb, target_ms, &a_act);
        p->a_eof = false;
        p->seek_aud_target_ms = (int32_t)target_ms;
        actual_ms = target_ms;
        if (asb)
            stream_buf_seek(asb, off);
    } else if (!p->v_demux.fragmented && p->v_sb) {
        uint64_t seek_off = UINT64_MAX;
        if (p->vdec && p->v_demux.video.present) {
            p->v_idx = mp4_track_find_nearest_keyframe(&p->v_demux.video, target_ms);
            actual_ms = p->v_demux.video.samples[p->v_idx].pts_ms;
            p->v_eof = false;
            seek_off = p->v_demux.video.samples[p->v_idx].offset;
            p->seek_wait_video = true;
            p->seek_wait_tick = TickCount();
        }
        if (p->adec && p->v_demux.audio.present) {
            p->a_idx = mp4_track_find_sample_at_ms(&p->v_demux.audio, actual_ms);
            p->a_eof = false;
            actual_ms = p->v_demux.audio.samples[p->a_idx].pts_ms;
            uint64_t ao = p->v_demux.audio.samples[p->a_idx].offset;
            if (ao < seek_off)
                seek_off = ao;
        }
        if (seek_off != UINT64_MAX)
            stream_buf_seek(p->v_sb, seek_off);
    } else {
        if (p->vdec && p->v_sb && p->v_demux.fragmented && p->v_demux.sidx_count > 0) {
            int seg = mp4_demux_find_nearest_sidx(&p->v_demux, target_ms);
            if (seg < 0)
                seg = 0;
            p->v_seg = seg;
            p->v_idx = 0;
            p->v_moof_ready = false;
            p->v_eof = false;
            actual_ms = p->v_demux.sidx_segs[seg].start_ms;
            stream_buf_seek(p->v_sb, p->v_demux.sidx_segs[seg].offset);
            p->seek_wait_video = true;
            p->seek_wait_tick = TickCount();
        }
        if (p->adec) {
            StreamBuf *asb = p->a_sb ? p->a_sb : p->v_sb;
            if (p->aud_is_webm && asb) {
                uint32_t aud_goal = p->vdec ? actual_ms : target_ms;
                uint32_t a_act = aud_goal;
                uint64_t off = webm_demux_seek_ms(&p->w_demux, asb, aud_goal, &a_act);
                p->a_eof = false;
                p->seek_aud_target_ms = (int32_t)aud_goal;
                actual_ms = aud_goal;
                stream_buf_seek(asb, off);
            } else {
                Mp4Demux *adm = p->a_sb ? &p->a_demux : &p->v_demux;
                if (asb && adm->fragmented && adm->sidx_count > 0) {
                    uint32_t aud_goal = p->vdec ? actual_ms : target_ms;
                    int seg = mp4_demux_find_sidx_at_ms(adm, aud_goal);
                    if (seg < 0)
                        seg = 0;
                    p->a_seg = seg;
                    p->a_idx = 0;
                    p->a_moof_ready = false;
                    p->a_eof = false;
                    p->seek_aud_target_ms = (int32_t)aud_goal;
                    actual_ms = aud_goal;
                    stream_buf_seek(asb, adm->sidx_segs[seg].offset);
                }
            }
        }
    }

    if (p->vdec) {
        vid_dec_reset(p->vdec);
        p->g3_skip_b = false;
        vid_dec_set_skip(p->vdec, vid_dec_has_altivec() ? 0 : 2, 0);
    }
    if (p->adec)
        aud_dec_reset(p->adec);
    if (p->amac)
        aud_mac_flush(p->amac, actual_ms);
    p->vclock_base_ms = actual_ms;
    p->vclock_start_tick = TickCount();
    dbg_log("PLAY", "Seek target=%lu ms -> actual=%lu ms (frag=%d webm=%d vseg=%d aseg=%d)",
            (unsigned long)target_ms, (unsigned long)actual_ms, p->v_demux.fragmented ? 1 : 0,
            p->aud_is_webm ? 1 : 0, p->v_seg, p->a_seg);
    draw_ctrl_bar(p);
}

void rec_player_set_volume(RecPlayer *p, uint16_t vol_0_256)
{
    if (!p)
        return;
    if (vol_0_256 > 256)
        vol_0_256 = 256;
    p->volume = vol_0_256;
    if (p->amac)
        aud_mac_set_volume(p->amac, vol_0_256);
}

uint16_t rec_player_volume(const RecPlayer *p) { return p ? p->volume : 256; }

void rec_player_set_fullscreen(RecPlayer *p, bool on)
{
    if (!p || !p->vdec || p->state != PS_PLAYING)
        return;
    bool cur = (p->fs_win != NULL);
    if (on == cur)
        return;

    if (on) {
        free_icm(p);
        p->icm_failed = false;
        fs_hide_chrome(p);
        Rect fr = qd.screenBits.bounds;
        WindowPtr fw = NewCWindow(NULL, &fr, (ConstStr255Param) "\p", true, kPlainDBoxProc,
                                  (WindowPtr)-1, false, 0);
        if (!fw) {
            fs_restore_chrome(p);
            return;
        }
        p->fs_win = fw;
        SelectWindow(fw);
        compute_layout(p);
        Rect fb;
        GetWindowPortBounds(fw, &fb);
        draw_canvas(p, fw, &fb);
    } else {
        close_fs_win(p);
        compute_layout(p);
        if (p->win)
            SelectWindow(p->win);
        draw_canvas(p, p->win, &p->rect);
    }
}

bool rec_player_is_fullscreen(const RecPlayer *p) { return p && p->fs_win != NULL; }

void rec_player_set_vsync(RecPlayer *p, bool on)
{
    if (!p)
        return;
    p->vsync_enabled = on;
    p->vbl_stalled = false;
    if (on && p->vdec && p->state == PS_PLAYING && !p->vbl)
        p->vbl = vbl_start();
    else if (!on && p->vbl) {
        vbl_stop(p->vbl);
        p->vbl = NULL;
    }
}

bool rec_player_get_vsync(const RecPlayer *p) { return p && p->vsync_enabled; }

void rec_player_set_rect(RecPlayer *p, const Rect *player_rect)
{
    if (!p || !player_rect)
        return;
    p->rect = *player_rect;
    compute_layout(p);
}

void rec_player_idle(RecPlayer *p)
{
    if (!p || p->state == PS_IDLE || p->state == PS_ERROR)
        return;

    if (p->v_sb)
        stream_buf_idle(p->v_sb);
    if (p->a_sb)
        stream_buf_idle(p->a_sb);

    if (p->state == PS_PROBE_MOOV)
        step_probe_moov(p);
    else if (p->state == PS_PROBE_DASH)
        step_probe_dash(p);
    else if (p->state == PS_PLAYING)
        step_playing(p);
}

void rec_player_draw(RecPlayer *p)
{
    if (!p || !p->win)
        return;
    compute_layout(p);
    draw_canvas(p, p->win, &p->rect);
}

bool rec_player_event(RecPlayer *p, const EventRecord *ev)
{
    if (!p || !ev)
        return false;

    if (p->fs_win) {
        if (ev->what == updateEvt && (WindowPtr)ev->message == p->fs_win) {
            BeginUpdate(p->fs_win);
            Rect fb;
            GetWindowPortBounds(p->fs_win, &fb);
            compute_layout(p);
            draw_canvas(p, p->fs_win, &fb);
            EndUpdate(p->fs_win);
            return true;
        }
        if (ev->what == keyDown || ev->what == autoKey) {
            unsigned char ch = (unsigned char)(ev->message & charCodeMask);
            if (ch == 0x1B || ((ev->modifiers & cmdKey) && (ch == 'f' || ch == 'F'))) {
                rec_player_set_fullscreen(p, false);
                return true;
            }
            if ((ev->modifiers & cmdKey) == 0) {
                if (ch == ' ') {
                    if (ev->what == keyDown)
                        rec_player_toggle_pause(p);
                    return true;
                }
                if (ch == 0x1C) { /* Left arrow: -10s */
                    uint32_t cur = rec_player_position_ms(p);
                    rec_player_seek_ms(p, cur > 10000u ? cur - 10000u : 0);
                    return true;
                }
                if (ch == 0x1D) { /* Right arrow: +10s */
                    rec_player_seek_ms(p, rec_player_position_ms(p) + 10000u);
                    return true;
                }
                if (ch == 0x1E || ch == '+' || ch == '=') { /* Up / +: volume up */
                    rec_player_set_volume(p, (uint16_t)(p->volume + 32 > 256 ? 256 : p->volume + 32));
                    return true;
                }
                if (ch == 0x1F || ch == '-') { /* Down / -: volume down */
                    rec_player_set_volume(p, p->volume > 32 ? (uint16_t)(p->volume - 32) : 0);
                    return true;
                }
            }
        }
        if (ev->what == mouseDown)
            return true; /* Keyboard-only in fullscreen; no UI bar */
    }

    if (ev->what == mouseDown) {
        WindowPtr aw = active_win(p);
        WindowPtr hw = NULL;
        short part = FindWindow(ev->where, &hw);
        if (hw != aw || part != inContent)
            return false;

        GrafPtr saved;
        GetPort(&saved);
        SetPort((GrafPtr)aw);
        Point pt = ev->where;
        GlobalToLocal(&pt);
        SetPort(saved);

        if (!PtInRect(pt, &p->r_bar))
            return p->fs_win != NULL;

        if (PtInRect(pt, &p->r_btn_play)) {
            rec_player_toggle_pause(p);
            return true;
        }
        if (PtInRect(pt, &p->r_btn_fs)) {
            rec_player_set_fullscreen(p, !p->fs_win);
            return true;
        }
        if (PtInRect(pt, &p->r_btn_vol_dn)) {
            rec_player_set_volume(p, p->volume > 32 ? (uint16_t)(p->volume - 32) : 0);
            return true;
        }
        if (PtInRect(pt, &p->r_btn_vol_up)) {
            rec_player_set_volume(p, (uint16_t)(p->volume + 32 > 256 ? 256 : p->volume + 32));
            return true;
        }
        Rect scrub_hit = {(short)(p->r_bar.top + 2), (short)(p->r_scrub.left - 2), (short)(p->r_bar.bottom - 2),
                          (short)(p->r_scrub.right + 2)};
        if (PtInRect(pt, &scrub_hit) && p->state == PS_PLAYING) {
            uint32_t dur = rec_player_duration_ms(p);
            short track_left = (short)(p->r_scrub.left + 1);
            short w = (short)(p->r_scrub.right - p->r_scrub.left - 2);
            if (dur > 0 && w > 0) {
                /* Live scrub while mouse held */
                GrafPtr sv2;
                GetPort(&sv2);
                SetPort((GrafPtr)aw);
                long rel = pt.h - track_left;
                if (rel < 0)
                    rel = 0;
                if (rel > w)
                    rel = w;
                uint32_t target = (uint32_t)(((uint64_t)rel * (uint64_t)dur) / (uint64_t)w);
                while (StillDown()) {
                    Point mp;
                    GetMouse(&mp);
                    rel = mp.h - track_left;
                    if (rel < 0)
                        rel = 0;
                    if (rel > w)
                        rel = w;
                    target = (uint32_t)(((uint64_t)rel * (uint64_t)dur) / (uint64_t)w);
                }
                SetPort(sv2);
                rec_player_seek_ms(p, target);
            }
            return true;
        }
        return true;
    }

    return false;
}

bool rec_player_is_busy(const RecPlayer *p) { return p && (p->state != PS_IDLE && p->state != PS_ERROR); }
bool rec_player_is_playing(const RecPlayer *p) { return p && p->state == PS_PLAYING; }
bool rec_player_is_video_active(const RecPlayer *p) { return p && p->state == PS_PLAYING && p->vdec != NULL && !p->paused; }

bool rec_player_needs_net(const RecPlayer *p)
{
    if (!p)
        return false;
    if (p->state == PS_PROBE_MOOV || p->state == PS_PROBE_DASH)
        return true;
    if (p->state == PS_PLAYING) {
        if (p->v_sb && stream_buf_is_fetching(p->v_sb) && p->v_idx < p->v_demux.video.sample_count) {
            if (stream_buf_buffered_ahead(p->v_sb, p->v_demux.video.samples[p->v_idx].offset) < 131072u)
                return true;
        }
        if (p->a_sb && stream_buf_is_fetching(p->a_sb)) {
            if (p->aud_is_webm) {
                if (stream_buf_buffered_ahead(p->a_sb, p->w_demux.cur_off) < 32768u)
                    return true;
            } else if (p->a_idx < p->a_demux.audio.sample_count &&
                       stream_buf_buffered_ahead(p->a_sb, p->a_demux.audio.samples[p->a_idx].offset) < 65536u) {
                return true;
            }
        }
        if (p->aud_is_webm && !p->a_sb && p->v_sb && stream_buf_is_fetching(p->v_sb) &&
            stream_buf_buffered_ahead(p->v_sb, p->w_demux.cur_off) < 32768u) {
            return true;
        }
    }
    return false;
}

bool rec_player_consume_finished(RecPlayer *p)
{
    if (!p || !p->finished || p->finished_reported)
        return false;
    p->finished = false;
    p->finished_reported = true;
    return true;
}

const char *rec_player_status(const RecPlayer *p) { return p ? p->status_msg : ""; }

uint32_t rec_player_position_ms(RecPlayer *p)
{
    if (!p || p->state != PS_PLAYING)
        return 0;
    if (p->amac)
        return aud_mac_clock_ms(p->amac);
    if (p->paused)
        return p->vclock_base_ms;
    unsigned long dt = TickCount() - p->vclock_start_tick;
    return p->vclock_base_ms + (uint32_t)(((uint64_t)dt * 1000ULL) / 60ULL);
}

uint32_t rec_player_duration_ms(const RecPlayer *p)
{
    if (!p)
        return 0;
    uint32_t dv = p->v_demux.duration_ms;
    uint32_t da = p->a_demux.duration_ms;
    uint32_t dw = p->aud_is_webm ? p->w_demux.duration_ms : 0;
    uint32_t m = dv >= da ? dv : da;
    return m >= dw ? m : dw;
}

void rec_player_get_codec_info(RecPlayer *p, RecCodecInfo *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    if (!p || p->state == PS_IDLE || p->state == PS_ERROR)
        return;

    out->active = true;
    out->has_video = (p->vdec != NULL) || (p->want_video && p->v_demux.video.present);
    out->has_audio = (p->adec != NULL) || p->aud_is_webm || p->v_demux.audio.present || p->a_demux.audio.present;
    out->two_track = p->two_track;
    out->is_opus = p->aud_is_webm;

    if (p->v_demux.video.present) {
        out->width = p->v_demux.video.width;
        out->height = p->v_demux.video.height;
    }
    if (p->vdec) {
        snprintf(out->video_decoder, sizeof out->video_decoder, "H.264 (%s)", vid_dec_backend_name(p->vdec));
    } else if (out->has_video) {
        snprintf(out->video_decoder, sizeof out->video_decoder, "H.264");
    }

    if (p->adec) {
        out->audio_rate = aud_dec_sample_rate(p->adec);
        out->audio_channels = (uint16_t)aud_dec_channels(p->adec);
    } else if (p->aud_is_webm) {
        out->audio_rate = p->w_demux.sample_rate;
        out->audio_channels = (uint16_t)p->w_demux.channels;
    }
    if (out->has_audio) {
        snprintf(out->audio_decoder, sizeof out->audio_decoder, "%s",
                 p->aud_is_webm ? "Opus (libopus)" : "AAC (FAAD2)");
    }

    if (p->v_sb)
        out->primary_bytes = stream_buf_total_len(p->v_sb);
    if (p->a_sb)
        out->audio_bytes = stream_buf_total_len(p->a_sb);
    out->duration_ms = rec_player_duration_ms(p);
    out->position_ms = rec_player_position_ms(p);
}

bool rec_player_consume_403(RecPlayer *p, uint32_t *out_resume_ms)
{
    if (!p || !p->err_403_pending)
        return false;
    p->err_403_pending = false;
    if (out_resume_ms)
        *out_resume_ms = p->err_403_resume_ms;
    return true;
}

void rec_player_apply_refresh(RecPlayer *p, const char *primary_url, const char *audio_url, const char *user_agent)
{
    if (!p)
        return;
    p->refresh_in_flight = false;
    p->last_v_retry_log = 0;
    p->last_a_retry_log = 0;
    if (p->v_sb && primary_url && primary_url[0])
        stream_buf_set_url(p->v_sb, primary_url, user_agent);
    if (p->a_sb && audio_url && audio_url[0])
        stream_buf_set_url(p->a_sb, audio_url, user_agent);
    dbg_log("403", "Hot-swapped fresh VISIONOS 1.00 URLs seamlessly (pos=%lu ms)",
            (unsigned long)rec_player_position_ms(p));
}

void rec_player_fail_refresh(RecPlayer *p, const char *msg)
{
    if (!p)
        return;
    p->refresh_in_flight = false;
    if (p->v_sb && stream_buf_needs_refresh(p->v_sb))
        stream_buf_fail(p->v_sb, msg);
    if (p->a_sb && stream_buf_needs_refresh(p->a_sb))
        stream_buf_fail(p->a_sb, msg);
    set_error(p, (msg && msg[0]) ? msg : "Stream refresh failed.");
}

void rec_player_note_net_us(RecPlayer *p, uint32_t us)
{
    if (p && p->state == PS_PLAYING && p->vdec && !p->paused)
        p->perf_net_us += us;
}

void rec_player_dump_debug(RecPlayer *p)
{
    static const char *const kStNames[5] = {"IDLE", "PROBE_MOOV", "PROBE_DASH", "PLAYING", "ERROR"};
    if (!p) {
        dbg_log("PLAY", "RecPlayer: NULL");
        return;
    }
    const char *sn = ((unsigned)p->state < 5u) ? kStNames[p->state] : "?";
    dbg_log("PLAY", "State=%s paused=%d 2trk=%d webm=%d pos=%lu/%lu ms vsync=%d(slot=%d ticks=%lu)", sn,
            p->paused ? 1 : 0, p->two_track ? 1 : 0, p->aud_is_webm ? 1 : 0, (unsigned long)rec_player_position_ms(p),
            (unsigned long)rec_player_duration_ms(p), p->vsync_enabled ? 1 : 0, p->vbl ? p->vbl->slot : -1,
            p->vbl ? (unsigned long)p->vbl->vbl_ticks : 0UL);
    if (p->last_perf_line[0])
        dbg_log("PERF", "Last: %s", p->last_perf_line);
    if (p->v_sb) {
        dbg_log("PLAY", "v_sb: http=%d fetch=%d win=%lu+%lu/%lu tot=%lu err=%s", stream_buf_http_status(p->v_sb),
                stream_buf_is_fetching(p->v_sb) ? 1 : 0, (unsigned long)stream_buf_win_start(p->v_sb),
                (unsigned long)stream_buf_win_len(p->v_sb), (unsigned long)stream_buf_win_cap(p->v_sb),
                (unsigned long)stream_buf_total_len(p->v_sb),
                stream_buf_has_error(p->v_sb) ? stream_buf_error(p->v_sb) : "none");
    }
    if (p->a_sb) {
        dbg_log("PLAY", "a_sb: http=%d fetch=%d win=%lu+%lu/%lu tot=%lu err=%s", stream_buf_http_status(p->a_sb),
                stream_buf_is_fetching(p->a_sb) ? 1 : 0, (unsigned long)stream_buf_win_start(p->a_sb),
                (unsigned long)stream_buf_win_len(p->a_sb), (unsigned long)stream_buf_win_cap(p->a_sb),
                (unsigned long)stream_buf_total_len(p->a_sb),
                stream_buf_has_error(p->a_sb) ? stream_buf_error(p->a_sb) : "none");
    }
}
