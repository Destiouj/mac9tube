/* Recordilla ('RCDL') Apple Event IPC client for Mac9Tube (Mac OS 9). */
#include "rec_ipc.h"

#include <Multiverse.h>
#include <stdio.h>
#include <string.h>

enum {
    kRecCreator = 'RCDL',
    kRecAEClass = 'RCDL',
    kRecAEPlay = 'PLAY',
    kRecAEStop = 'STOP',
    kRecKeyAudioURL = 'AURL',
    kRecKeyUserAgent = 'USAG',
    kRecKeyTitle = 'TITL',
    kRecKeyVideoLen = 'VLEN',
    kRecKeyAudioLen = 'ALEN',
    kRecKeyFlags = 'FLAG'
};

static bool g_have_cached_spec = false;
static FSSpec g_cached_spec;

static bool find_running_recordilla(ProcessSerialNumber *out)
{
    ProcessSerialNumber psn = {0, 0};
    ProcessInfoRec info;
    while (GetNextProcess(&psn) == noErr) {
        memset(&info, 0, sizeof info);
        info.processInfoLength = sizeof info;
        if (GetProcessInformation(&psn, &info) == noErr && info.processSignature == kRecCreator) {
            if (out)
                *out = psn;
            return true;
        }
    }
    return false;
}

static bool scan_dir_for_recordilla(short vref, long dir_id, FSSpec *out)
{
    for (short idx = 1; idx <= 256; idx++) {
        CInfoPBRec pb;
        Str255 name;
        memset(&pb, 0, sizeof pb);
        pb.hFileInfo.ioNamePtr = name;
        pb.hFileInfo.ioVRefNum = vref;
        pb.hFileInfo.ioDirID = dir_id;
        pb.hFileInfo.ioFDirIndex = idx;
        if (PBGetCatInfoSync(&pb) != noErr)
            break;
        if ((pb.hFileInfo.ioFlAttrib & 0x10) != 0)
            continue; /* directory */
        if (pb.hFileInfo.ioFlFndrInfo.fdType == 'APPL' && pb.hFileInfo.ioFlFndrInfo.fdCreator == kRecCreator) {
            if (FSMakeFSSpec(vref, dir_id, name, out) == noErr)
                return true;
        }
    }
    return false;
}

static bool find_subdir_id(short vref, long parent_id, const unsigned char *pname, long *out_id)
{
    CInfoPBRec pb;
    Str255 name;
    memcpy(name, pname, (size_t)pname[0] + 1u);
    memset(&pb, 0, sizeof pb);
    pb.dirInfo.ioNamePtr = name;
    pb.dirInfo.ioVRefNum = vref;
    pb.dirInfo.ioDrDirID = parent_id;
    pb.dirInfo.ioFDirIndex = 0;
    if (PBGetCatInfoSync(&pb) == noErr && (pb.dirInfo.ioFlAttrib & 0x10) != 0) {
        *out_id = pb.dirInfo.ioDrDirID;
        return true;
    }
    return false;
}

static bool find_recordilla_on_disk(FSSpec *out)
{
    if (g_have_cached_spec) {
        FInfo fi;
        if (FSpGetFInfo(&g_cached_spec, &fi) == noErr && fi.fdCreator == kRecCreator) {
            *out = g_cached_spec;
            return true;
        }
        g_have_cached_spec = false;
    }

    /* 1. Same folder as Mac9Tube (and its parent folder) */
    ProcessSerialNumber cur;
    if (GetCurrentProcess(&cur) == noErr) {
        FSSpec self_spec;
        ProcessInfoRec info;
        memset(&info, 0, sizeof info);
        info.processInfoLength = sizeof info;
        info.processAppSpec = &self_spec;
        if (GetProcessInformation(&cur, &info) == noErr) {
            if (scan_dir_for_recordilla(self_spec.vRefNum, self_spec.parID, out)) {
                g_cached_spec = *out;
                g_have_cached_spec = true;
                return true;
            }
            CInfoPBRec pb;
            memset(&pb, 0, sizeof pb);
            pb.dirInfo.ioVRefNum = self_spec.vRefNum;
            pb.dirInfo.ioDrDirID = self_spec.parID;
            pb.dirInfo.ioFDirIndex = -1;
            if (PBGetCatInfoSync(&pb) == noErr && pb.dirInfo.ioDrParID != self_spec.parID) {
                if (scan_dir_for_recordilla(self_spec.vRefNum, pb.dirInfo.ioDrParID, out)) {
                    g_cached_spec = *out;
                    g_have_cached_spec = true;
                    return true;
                }
            }
        }
    }

    /* 2. Desktop & Applications folders & boot volume root */
    short vref = 0;
    long dir = 0;
    if (FindFolder(-32768, 'desk', false, &vref, &dir) == noErr) {
        if (scan_dir_for_recordilla(vref, dir, out)) {
            g_cached_spec = *out;
            g_have_cached_spec = true;
            return true;
        }
        /* Boot volume root & common Applications folders */
        if (scan_dir_for_recordilla(vref, 2, out)) {
            g_cached_spec = *out;
            g_have_cached_spec = true;
            return true;
        }
        long app_dir = 0;
        if (find_subdir_id(vref, 2, (const unsigned char *)"\pApplications (Mac OS 9)", &app_dir) &&
            scan_dir_for_recordilla(vref, app_dir, out)) {
            g_cached_spec = *out;
            g_have_cached_spec = true;
            return true;
        }
        if (find_subdir_id(vref, 2, (const unsigned char *)"\pApplications", &app_dir) &&
            scan_dir_for_recordilla(vref, app_dir, out)) {
            g_cached_spec = *out;
            g_have_cached_spec = true;
            return true;
        }
    }
    return false;
}

static bool ensure_recordilla_running(ProcessSerialNumber *out_psn)
{
    if (find_running_recordilla(out_psn))
        return true;

    FSSpec spec;
    if (!find_recordilla_on_disk(&spec))
        return false;

    LaunchParamBlockRec lp;
    memset(&lp, 0, sizeof lp);
    lp.launchBlockID = extendedBlock;
    lp.launchEPBLength = extendedBlockLen;
    /* launchContinue | launchNoFileFlags (0x0800) | launchDontSwitch (0x0200) */
    lp.launchControlFlags = (LaunchFlags)(launchContinue | 0x0800 | 0x0200);
    lp.launchAppSpec = &spec;
    if (LaunchApplication(&lp) != noErr)
        return false;

    /* Give Recordilla a moment to initialize and install its Apple Event handlers */
    unsigned long start = TickCount();
    while ((TickCount() - start) < 45UL) {
        EventRecord dummy;
        (void)EventAvail(0, &dummy);
    }
    if (find_running_recordilla(out_psn))
        return true;
    *out_psn = lp.launchProcessSN;
    return true;
}

static void put_ae_str(AppleEvent *ev, AEKeyword kw, const char *s)
{
    if (!s || !s[0])
        return;
    (void)AEPutParamPtr(ev, kw, typeChar, s, (Size)strlen(s));
}

bool rec_ipc_available(void)
{
    ProcessSerialNumber psn;
    if (find_running_recordilla(&psn))
        return true;
    FSSpec spec;
    return find_recordilla_on_disk(&spec);
}

bool rec_ipc_play(const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen)
{
    if (!info)
        return false;

    const YtVideoFmt *vf = want_video ? yt_media_pick_video(info, target_res) : NULL;
    const char *vurl = vf ? vf->url : (want_video ? info->video_url : NULL);
    uint64_t vlen = vf ? vf->len : info->video_len;
    bool vmuxed = vf ? vf->is_muxed : info->video_is_muxed;
    bool use_video = want_video && vurl && vurl[0];

    const char *primary_url = use_video ? vurl : info->audio_url;
    const char *audio_url = (use_video && !vmuxed && info->audio_url && info->audio_url[0]) ? info->audio_url : NULL;
    if (!primary_url || !primary_url[0])
        return false;

    ProcessSerialNumber psn;
    if (!ensure_recordilla_running(&psn))
        return false;

    AEAddressDesc target;
    if (AECreateDesc(typeProcessSerialNumber, &psn, sizeof psn, &target) != noErr)
        return false;

    AppleEvent ev, reply;
    OSErr err = AECreateAppleEvent(kRecAEClass, kRecAEPlay, &target, kAutoGenerateReturnID, kAnyTransactionID, &ev);
    AEDisposeDesc(&target);
    if (err != noErr)
        return false;

    put_ae_str(&ev, keyDirectObject, primary_url);
    if (audio_url)
        put_ae_str(&ev, kRecKeyAudioURL, audio_url);
    put_ae_str(&ev, kRecKeyUserAgent, info->stream_ua[0] ? info->stream_ua : YT_IOS_UA);
    put_ae_str(&ev, kRecKeyTitle, info->title);

    char num[32];
    uint64_t plen = use_video ? vlen : info->audio_len;
    if (plen > 0) {
        snprintf(num, sizeof num, "%lu", (unsigned long)plen);
        put_ae_str(&ev, kRecKeyVideoLen, num);
    }
    if (audio_url && info->audio_len > 0) {
        snprintf(num, sizeof num, "%lu", (unsigned long)info->audio_len);
        put_ae_str(&ev, kRecKeyAudioLen, num);
    }

    char flags[8] = {0};
    size_t fl = 0;
    if (!use_video)
        flags[fl++] = 'a';
    if (use_video && fullscreen)
        flags[fl++] = 'f';
    if (fl > 0)
        put_ae_str(&ev, kRecKeyFlags, flags);

    err = AESend(&ev, &reply, kAENoReply, kAENormalPriority, kAEDefaultTimeout, NULL, NULL);
    AEDisposeDesc(&ev);
    if (err != noErr)
        return false;

    if (use_video)
        (void)SetFrontProcess(&psn);
    return true;
}

void rec_ipc_stop(void)
{
    ProcessSerialNumber psn;
    if (!find_running_recordilla(&psn))
        return;
    AEAddressDesc target;
    if (AECreateDesc(typeProcessSerialNumber, &psn, sizeof psn, &target) != noErr)
        return;
    AppleEvent ev, reply;
    if (AECreateAppleEvent(kRecAEClass, kRecAEStop, &target, kAutoGenerateReturnID, kAnyTransactionID, &ev) == noErr) {
        (void)AESend(&ev, &reply, kAENoReply, kAENormalPriority, kAEDefaultTimeout, NULL, NULL);
        AEDisposeDesc(&ev);
    }
    AEDisposeDesc(&target);
}
