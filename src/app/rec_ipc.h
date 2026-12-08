/* Recordilla ('RCDL') Apple Event IPC client for Mac9Tube (Mac OS 9).
 *
 * Automatically finds/launches Recordilla and sends 'RCDL'/'PLAY' or 'RCDL'/'STOP'
 * Apple Events so Mac9Tube streams YouTube video & audio natively through
 * Recordilla with zero QuickTime 6 and zero 127.0.0.1 loopback proxy. */
#ifndef MAC9TUBE_REC_IPC_H
#define MAC9TUBE_REC_IPC_H

#include "yt_innertube.h"

#include <stdbool.h>
#include <stddef.h>

/* Returns true if Recordilla is running or found on disk. */
bool rec_ipc_available(void);

/* Hands off resolved YouTube stream(s) to Recordilla via Apple Events.
 * Auto-launches Recordilla if installed and not yet running.
 * Returns false if Recordilla cannot be found/launched (caller may fall back). */
bool rec_ipc_play(const YtMediaInfo *info, bool want_video, int target_res, bool fullscreen);

/* Sends 'RCDL'/'STOP' to Recordilla if it is currently running. */
void rec_ipc_stop(void);

#endif
