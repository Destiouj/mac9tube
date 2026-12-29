/* Native Mac OS 9 Sound Manager 4-buffer PCM audio driver & master A/V clock. */
#include "aud_mac.h"

#include "core/core.h"

#include <stddef.h>
#include <string.h>

_Static_assert(sizeof(RecSndCommand) == 8, "RecSndCommand must be 8 bytes");
_Static_assert(sizeof(RecExtSoundHeader) == 64, "RecExtSoundHeader must be 64 bytes");
_Static_assert(offsetof(RecExtSoundHeader, numFrames) == 22, "RecExtSoundHeader.numFrames must be at offset 22");
_Static_assert(offsetof(RecExtSoundHeader, sampleSize) == 48, "RecExtSoundHeader.sampleSize must be at offset 48");

enum {
    kAudHwBufs = 4,
    kAudHwFrames = 4096,  /* ~93 ms per buffer at 44.1 kHz; 4 buffers = ~371 ms queue */
    kAudRingFrames = 16384 /* software staging ring (~371 ms) */
};

#ifdef RECORDILLA_MACOS9
#include <Multiverse.h>

extern pascal OSErr HoldMemory(void *address, unsigned long count);
extern pascal OSErr UnholdMemory(void *address, unsigned long count);

enum {
    kRecSampledSynth = 5,
    kRecInitStereo = 0x00C0L,
    kRecQuietCmd = 3,
    kRecFlushCmd = 4,
    kRecPauseCmd = 10,
    kRecResumeCmd = 11,
    kRecCallBackCmd = 13,
    kRecVolumeCmd = 46,
    kRecBufferCmd = 81,
    kRecExtSH = 0xFF,
    kRecMiddleC = 60,
    /* pascal void cb(SndChannelPtr chan, SndCommand *cmd) -> 0x000003C0 */
    kRecSndCbProcInfo = 0x000003C0UL,
    kRecPowerPCISA = 1
};

typedef void *RecSndChanPtr;
typedef void *RecUPP;

typedef pascal OSErr (*SndNewChannelFn)(RecSndChanPtr *chan, short synth, long init, RecUPP userRoutine);
typedef pascal OSErr (*SndDisposeChannelFn)(RecSndChanPtr chan, Boolean quietNow);
typedef pascal OSErr (*SndDoCommandFn)(RecSndChanPtr chan, const RecSndCommand *cmd, Boolean noWait);
typedef pascal OSErr (*SndDoImmediateFn)(RecSndChanPtr chan, const RecSndCommand *cmd);
typedef pascal RecUPP (*NewRoutineDescFn)(void *theProc, uint32_t theProcInfo, int8_t theISA);
typedef pascal void (*DisposeRoutineDescFn)(RecUPP theProcPtr);

static struct {
    bool tried;
    bool ok;
    SndNewChannelFn SndNewChannel;
    SndDisposeChannelFn SndDisposeChannel;
    SndDoCommandFn SndDoCommand;
    SndDoImmediateFn SndDoImmediate;
    NewRoutineDescFn NewRoutineDescriptor;
    DisposeRoutineDescFn DisposeRoutineDescriptor;
} SND;

static void snd_barrier(void)
{
#if defined(__powerpc__) || defined(__ppc__)
    __asm__ __volatile__("sync" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

static Ptr snd_sym(ConnectionID conn, const unsigned char *name)
{
    Ptr sym = NULL;
    SymClass cls;
    if (FindSymbol(conn, (ConstStr255Param)name, &sym, &cls) != noErr)
        return NULL;
    return sym;
}

static bool snd_bind(void)
{
    if (SND.tried)
        return SND.ok;
    SND.tried = true;

    ConnectionID conn;
    Ptr main_addr = NULL;
    Str255 err;
    if (GetSharedLibrary((ConstStr63Param) "\pInterfaceLib", kPowerPCArch, kReferenceCFrag, &conn, &main_addr, err) !=
        noErr)
        return false;

    SND.SndNewChannel = (SndNewChannelFn)snd_sym(conn, (const unsigned char *)"\pSndNewChannel");
    SND.SndDisposeChannel = (SndDisposeChannelFn)snd_sym(conn, (const unsigned char *)"\pSndDisposeChannel");
    SND.SndDoCommand = (SndDoCommandFn)snd_sym(conn, (const unsigned char *)"\pSndDoCommand");
    SND.SndDoImmediate = (SndDoImmediateFn)snd_sym(conn, (const unsigned char *)"\pSndDoImmediate");
    SND.NewRoutineDescriptor = (NewRoutineDescFn)snd_sym(conn, (const unsigned char *)"\pNewRoutineDescriptor");
    SND.DisposeRoutineDescriptor =
        (DisposeRoutineDescFn)snd_sym(conn, (const unsigned char *)"\pDisposeRoutineDescriptor");

    SND.ok = SND.SndNewChannel && SND.SndDisposeChannel && SND.SndDoCommand && SND.SndDoImmediate &&
             SND.NewRoutineDescriptor && SND.DisposeRoutineDescriptor;
    return SND.ok;
}

/* Interrupt-safe state block (locked via HoldMemory so VM never faults it). */
typedef struct AudCbState {
    volatile uint8_t slot_done[kAudHwBufs];
    volatile uint32_t played_frames;
    volatile uint32_t generation;
    uint32_t reserved;
} AudCbState;

/* Pointer to active AudCbState held in physical RAM via HoldMemory. */
static AudCbState *volatile g_active_cb = NULL;

static pascal void snd_callback_proc(RecSndChanPtr chan, RecSndCommand *cmd)
{
    (void)chan;
    AudCbState *st = g_active_cb;
    if (!st || !cmd)
        return;
    uint32_t gen = (uint32_t)((uint16_t)cmd->param1 >> 4);
    uint32_t slot = (uint32_t)((uint16_t)cmd->param1 & 0x0Fu);
    if (gen != st->generation || slot >= kAudHwBufs)
        return;
    st->played_frames += (uint32_t)cmd->param2;
    st->slot_done[slot] = 1;
    snd_barrier();
}
#endif

struct AudMac {
    uint32_t sample_rate;
    uint32_t base_ms;
    bool paused;
    uint16_t volume;

    /* Software stereo PCM ring buffer */
    int16_t *ring;
    int ring_r;
    int ring_w;
    int ring_count;

    uint64_t total_queued_frames;
    uint64_t total_played_frames;
    unsigned long last_tick_sync;
    uint32_t last_seen_played;

#ifdef RECORDILLA_MACOS9
    RecSndChanPtr chan;
    RecUPP cb_upp;
    AudCbState *cb_state;
    bool cb_held;
    bool glob_held;
    bool upp_held;
    bool code_held;
    bool hdrs_held;
    bool buf_held[kAudHwBufs];
    bool slot_busy[kAudHwBufs];
    uint32_t slot_frames[kAudHwBufs];
    int busy_order[kAudHwBufs];
    int busy_count;
    int saved_slots[kAudHwBufs];
    uint32_t saved_frames[kAudHwBufs];
    int saved_count;
    uint32_t saved_skip_frames;
    RecExtSoundHeader hdrs[kAudHwBufs];
    int16_t *hw_bufs[kAudHwBufs];
#endif
};

AudMac *aud_mac_open(uint32_t sample_rate)
{
    if (sample_rate < 8000 || sample_rate > 96000)
        sample_rate = 44100;

    AudMac *am = au_calloc(sizeof *am);
    am->sample_rate = sample_rate;
    am->volume = 256;
    am->ring = au_calloc((size_t)kAudRingFrames * 2u * sizeof(int16_t));

#ifdef RECORDILLA_MACOS9
    if (!snd_bind()) {
        au_free(am->ring);
        au_free(am);
        return NULL;
    }

    am->cb_state = au_calloc(sizeof *am->cb_state);
    am->cb_state->generation = 1;
    if (HoldMemory(am->cb_state, sizeof *am->cb_state) == noErr)
        am->cb_held = true;
    if (HoldMemory((void *)&g_active_cb, sizeof g_active_cb) == noErr)
        am->glob_held = true;
    /* Hold both the PPC CFM transition vector and the callback's machine code so
     * hardware Sound Manager interrupts never page-fault when Virtual Memory is ON. */
    void *tvect = (void *)snd_callback_proc;
    void *code_ptr = *(void *const *)tvect;
    if (HoldMemory(tvect, 16u) == noErr && code_ptr && HoldMemory(code_ptr, 1024u) == noErr)
        am->code_held = true;
    if (HoldMemory(am->hdrs, sizeof am->hdrs) == noErr)
        am->hdrs_held = true;
    g_active_cb = am->cb_state;
    snd_barrier();

    am->cb_upp = SND.NewRoutineDescriptor((void *)snd_callback_proc, kRecSndCbProcInfo, kRecPowerPCISA);
    if (!am->cb_upp) {
        aud_mac_close(am);
        return NULL;
    }
    if (HoldMemory(am->cb_upp, 32u) == noErr)
        am->upp_held = true;

    OSErr err = SND.SndNewChannel(&am->chan, kRecSampledSynth, kRecInitStereo, am->cb_upp);
    if (err != noErr || !am->chan) {
        aud_mac_close(am);
        return NULL;
    }

    size_t hw_bytes = (size_t)kAudHwFrames * 2u * sizeof(int16_t);
    for (int i = 0; i < kAudHwBufs; i++) {
        am->hw_bufs[i] = au_calloc(hw_bytes);
        if (HoldMemory(am->hw_bufs[i], (unsigned long)hw_bytes) == noErr)
            am->buf_held[i] = true;
        memset(&am->hdrs[i], 0, sizeof am->hdrs[i]);
        am->hdrs[i].samplePtr = (uint32_t)(uintptr_t)am->hw_bufs[i];
        am->hdrs[i].numChannels = 2;
        am->hdrs[i].sampleRate = sample_rate << 16;
        am->hdrs[i].encode = kRecExtSH;
        am->hdrs[i].baseFrequency = kRecMiddleC;
        am->hdrs[i].sampleSize = 16;
    }
    am->last_tick_sync = TickCount();
#endif
    return am;
}

void aud_mac_close(AudMac *am)
{
    if (!am)
        return;
#ifdef RECORDILLA_MACOS9
    g_active_cb = NULL;
    snd_barrier();
    if (am->chan && SND.SndDisposeChannel) {
        SND.SndDisposeChannel(am->chan, true);
        am->chan = NULL;
    }
    if (am->cb_upp) {
        if (am->upp_held)
            UnholdMemory(am->cb_upp, 32u);
        if (SND.DisposeRoutineDescriptor)
            SND.DisposeRoutineDescriptor(am->cb_upp);
        am->cb_upp = NULL;
    }
    if (am->code_held) {
        void *tvect = (void *)snd_callback_proc;
        void *code_ptr = *(void *const *)tvect;
        if (code_ptr)
            UnholdMemory(code_ptr, 1024u);
        UnholdMemory(tvect, 16u);
    }
    if (am->glob_held)
        UnholdMemory((void *)&g_active_cb, sizeof g_active_cb);
    if (am->hdrs_held)
        UnholdMemory(am->hdrs, sizeof am->hdrs);
    if (am->cb_state) {
        if (am->cb_held)
            UnholdMemory(am->cb_state, sizeof *am->cb_state);
        au_free(am->cb_state);
    }
    size_t hw_bytes = (size_t)kAudHwFrames * 2u * sizeof(int16_t);
    for (int i = 0; i < kAudHwBufs; i++) {
        if (am->hw_bufs[i]) {
            if (am->buf_held[i])
                UnholdMemory(am->hw_bufs[i], (unsigned long)hw_bytes);
            au_free(am->hw_bufs[i]);
        }
    }
#endif
    au_free(am->ring);
    au_free(am);
}

int aud_mac_free_frames(const AudMac *am) { return am ? (kAudRingFrames - am->ring_count) : 0; }

int aud_mac_push_pcm(AudMac *am, const int16_t *stereo_pcm, int frames)
{
    if (!am || !stereo_pcm || frames <= 0)
        return 0;
    int avail = kAudRingFrames - am->ring_count;
    if (frames > avail)
        frames = avail;
    int first = kAudRingFrames - am->ring_w;
    if (first > frames)
        first = frames;
    memcpy(am->ring + am->ring_w * 2, stereo_pcm, (size_t)first * 2u * sizeof(int16_t));
    int rem = frames - first;
    if (rem > 0)
        memcpy(am->ring, stereo_pcm + first * 2, (size_t)rem * 2u * sizeof(int16_t));
    am->ring_w = (am->ring_w + frames) % kAudRingFrames;
    am->ring_count += frames;
    return frames;
}

void aud_mac_idle(AudMac *am)
{
    if (!am)
        return;
#ifdef RECORDILLA_MACOS9
    if (!am->chan || !am->cb_state)
        return;

    /* Harvest completed hardware buffers from interrupt state (lock-free per-slot byte) */
    for (int i = 0; i < kAudHwBufs; i++) {
        if (am->cb_state->slot_done[i]) {
            am->cb_state->slot_done[i] = 0;
            am->slot_busy[i] = false;
            am->slot_frames[i] = 0;
            for (int k = 0; k < am->busy_count; k++) {
                if (am->busy_order[k] == i) {
                    for (int m = k; m + 1 < am->busy_count; m++)
                        am->busy_order[m] = am->busy_order[m + 1];
                    am->busy_count--;
                    break;
                }
            }
        }
    }
    uint32_t played = am->cb_state->played_frames;
    if (played != am->last_seen_played) {
        am->total_played_frames += (uint32_t)(played - am->last_seen_played);
        am->last_seen_played = played;
        am->last_tick_sync = TickCount();
    }

    if (am->paused)
        return;

    /* Submit ready chunks to free hardware slots */
    for (int i = 0; i < kAudHwBufs; i++) {
        if (am->slot_busy[i])
            continue;
        /* Wait for a full 4096-frame block unless we have at least 1024 frames and nothing else busy */
        int busy_cnt = am->busy_count;
        int min_chunk = (busy_cnt == 0) ? 1024 : kAudHwFrames;
        if (am->ring_count < min_chunk)
            break;

        int take = am->ring_count > kAudHwFrames ? kAudHwFrames : am->ring_count;
        int first = kAudRingFrames - am->ring_r;
        if (first > take)
            first = take;
        memcpy(am->hw_bufs[i], am->ring + am->ring_r * 2, (size_t)first * 2u * sizeof(int16_t));
        int rem = take - first;
        if (rem > 0)
            memcpy(am->hw_bufs[i] + first * 2, am->ring, (size_t)rem * 2u * sizeof(int16_t));
        am->ring_r = (am->ring_r + take) % kAudRingFrames;
        am->ring_count -= take;

        am->hdrs[i].samplePtr = (uint32_t)(uintptr_t)am->hw_bufs[i];
        am->hdrs[i].numFrames = (uint32_t)take;
        RecSndCommand bcmd;
        bcmd.cmd = kRecBufferCmd;
        bcmd.param1 = 0;
        bcmd.param2 = (int32_t)(uintptr_t)&am->hdrs[i];

        RecSndCommand ccmd;
        ccmd.cmd = kRecCallBackCmd;
        ccmd.param1 = (int16_t)(((am->cb_state->generation & 0x0FFFu) << 4) | (uint32_t)i);
        ccmd.param2 = (int32_t)take;

        am->cb_state->slot_done[i] = 0;
        snd_barrier();
        if (SND.SndDoCommand(am->chan, &bcmd, true) == noErr && SND.SndDoCommand(am->chan, &ccmd, true) == noErr) {
            am->slot_busy[i] = true;
            am->slot_frames[i] = (uint32_t)take;
            if (am->busy_count < kAudHwBufs)
                am->busy_order[am->busy_count++] = i;
            am->total_queued_frames += (uint64_t)take;
            if (busy_cnt == 0)
                am->last_tick_sync = TickCount();
        }
    }
#else
    /* Host stub: drain software ring so unit tests can inspect frame counts */
    if (!am->paused && am->ring_count > 0) {
        am->total_queued_frames += (uint64_t)am->ring_count;
        am->total_played_frames += (uint64_t)am->ring_count;
        am->ring_r = am->ring_w = am->ring_count = 0;
    }
#endif
}

bool aud_mac_is_drained(const AudMac *am)
{
    if (!am)
        return true;
    if (am->ring_count > 0)
        return false;
#ifdef RECORDILLA_MACOS9
    if (am->saved_count > 0)
        return false;
    for (int i = 0; i < kAudHwBufs; i++) {
        if (am->slot_busy[i])
            return false;
    }
#endif
    return true;
}

void aud_mac_flush(AudMac *am, uint32_t new_base_ms)
{
    if (!am)
        return;
    am->ring_r = 0;
    am->ring_w = 0;
    am->ring_count = 0;
    am->base_ms = new_base_ms;
    am->total_queued_frames = 0;
    am->total_played_frames = 0;

#ifdef RECORDILLA_MACOS9
    if (am->cb_state) {
        am->cb_state->generation = (am->cb_state->generation + 1u) & 0x0FFFu;
        if (am->cb_state->generation == 0)
            am->cb_state->generation = 1;
        for (int i = 0; i < kAudHwBufs; i++)
            am->cb_state->slot_done[i] = 0;
        am->cb_state->played_frames = 0;
        snd_barrier();
    }
    am->last_seen_played = 0;
    am->last_tick_sync = TickCount();
    am->busy_count = 0;
    am->saved_count = 0;
    am->saved_skip_frames = 0;
    for (int i = 0; i < kAudHwBufs; i++) {
        am->slot_busy[i] = false;
        am->slot_frames[i] = 0;
    }
    if (am->chan) {
        RecSndCommand fcmd = {kRecFlushCmd, 0, 0};
        RecSndCommand qcmd = {kRecQuietCmd, 0, 0};
        SND.SndDoImmediate(am->chan, &fcmd);
        SND.SndDoImmediate(am->chan, &qcmd);
    }
#endif
}

void aud_mac_set_paused(AudMac *am, bool paused)
{
    if (!am || am->paused == paused)
        return;
    if (paused) {
#ifdef RECORDILLA_MACOS9
        /* Silence hardware & freeze generation FIRST so no callback can race our harvest,
         * then save remaining unplayed hw_bufs (and keep am->ring) so resume is sample-exact! */
        if (am->cb_state) {
            am->cb_state->generation = (am->cb_state->generation + 1u) & 0x0FFFu;
            if (am->cb_state->generation == 0)
                am->cb_state->generation = 1;
            snd_barrier();
        }
        if (am->chan) {
            RecSndCommand fcmd = {kRecFlushCmd, 0, 0};
            RecSndCommand qcmd = {kRecQuietCmd, 0, 0};
            SND.SndDoImmediate(am->chan, &fcmd);
            SND.SndDoImmediate(am->chan, &qcmd);
        }
        if (am->cb_state) {
            for (int i = 0; i < kAudHwBufs; i++) {
                if (am->cb_state->slot_done[i]) {
                    am->cb_state->slot_done[i] = 0;
                    am->slot_busy[i] = false;
                    am->slot_frames[i] = 0;
                    for (int k = 0; k < am->busy_count; k++) {
                        if (am->busy_order[k] == i) {
                            for (int m = k; m + 1 < am->busy_count; m++)
                                am->busy_order[m] = am->busy_order[m + 1];
                            am->busy_count--;
                            break;
                        }
                    }
                }
            }
            uint32_t played = am->cb_state->played_frames;
            if (played != am->last_seen_played) {
                am->total_played_frames += (uint32_t)(played - am->last_seen_played);
                am->last_tick_sync = TickCount();
            }
            am->cb_state->played_frames = 0;
            snd_barrier();
        }
        am->last_seen_played = 0;
        am->saved_count = 0;
        am->saved_skip_frames = 0;
        if (am->busy_count > 0) {
            unsigned long dt = TickCount() - am->last_tick_sync;
            uint32_t est = (uint32_t)(((uint64_t)dt * (uint64_t)am->sample_rate) / 60ULL);
            int s0 = am->busy_order[0];
            if (est > am->slot_frames[s0])
                est = am->slot_frames[s0];
            am->total_played_frames += (uint64_t)est;
            am->saved_skip_frames = est;
            for (int k = 0; k < am->busy_count; k++) {
                int s = am->busy_order[k];
                am->saved_slots[k] = s;
                am->saved_frames[k] = am->slot_frames[s];
            }
            am->saved_count = am->busy_count;
        }
        am->busy_count = 0;
        for (int i = 0; i < kAudHwBufs; i++) {
            am->slot_busy[i] = false;
            am->slot_frames[i] = 0;
        }
#endif
        am->paused = true;
    } else {
        am->paused = false;
#ifdef RECORDILLA_MACOS9
        /* Re-queue unplayed hardware buffers in exact FIFO order (trimming played prefix). */
        if (am->chan && am->cb_state) {
            for (int k = 0; k < am->saved_count; k++) {
                int s = am->saved_slots[k];
                uint32_t skip = (k == 0) ? am->saved_skip_frames : 0u;
                if (skip >= am->saved_frames[k])
                    continue;
                uint32_t rem = am->saved_frames[k] - skip;
                am->hdrs[s].samplePtr = (uint32_t)(uintptr_t)(am->hw_bufs[s] + skip * 2u);
                am->hdrs[s].numFrames = rem;
                RecSndCommand bcmd = {kRecBufferCmd, 0, (int32_t)(uintptr_t)&am->hdrs[s]};
                RecSndCommand ccmd = {
                    kRecCallBackCmd,
                    (int16_t)(((am->cb_state->generation & 0x0FFFu) << 4) | (uint32_t)s),
                    (int32_t)rem};
                am->cb_state->slot_done[s] = 0;
                snd_barrier();
                if (SND.SndDoCommand(am->chan, &bcmd, true) == noErr &&
                    SND.SndDoCommand(am->chan, &ccmd, true) == noErr) {
                    am->slot_busy[s] = true;
                    am->slot_frames[s] = rem;
                    if (am->busy_count < kAudHwBufs)
                        am->busy_order[am->busy_count++] = s;
                }
            }
        }
        am->saved_count = 0;
        am->saved_skip_frames = 0;
        am->last_tick_sync = TickCount();
#endif
        aud_mac_idle(am);
    }
}

bool aud_mac_is_paused(const AudMac *am) { return am && am->paused; }

void aud_mac_set_volume(AudMac *am, uint16_t vol)
{
    if (!am)
        return;
    if (vol > 256)
        vol = 256;
    am->volume = vol;
#ifdef RECORDILLA_MACOS9
    if (am->chan) {
        RecSndCommand cmd;
        cmd.cmd = kRecVolumeCmd;
        cmd.param1 = 0;
        cmd.param2 = (int32_t)(((uint32_t)vol << 16) | (uint32_t)vol);
        SND.SndDoImmediate(am->chan, &cmd);
    }
#endif
}

uint32_t aud_mac_clock_ms(AudMac *am)
{
    if (!am || am->sample_rate == 0)
        return 0;
    uint64_t played_ms = (am->total_played_frames * 1000ULL) / (uint64_t)am->sample_rate;

#ifdef RECORDILLA_MACOS9
    uint64_t queued_ms = (am->total_queued_frames * 1000ULL) / (uint64_t)am->sample_rate;
    if (!am->paused && am->total_queued_frames > am->total_played_frames) {
        unsigned long dt = TickCount() - am->last_tick_sync;
        uint64_t interp_ms = ((uint64_t)dt * 1000ULL) / 60ULL;
        if (played_ms + interp_ms > queued_ms)
            played_ms = queued_ms;
        else
            played_ms += interp_ms;
    }
#endif
    return am->base_ms + (uint32_t)played_ms;
}
