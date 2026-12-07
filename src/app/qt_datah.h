/* In-process QuickTime 6 DataHandler ('dhlr'/'m9tb') for Mac9Tube (Mac OS 9).
 *
 * Exposes a single continuous virtual QuickTime 6 .mov directly to QuickTime
 * with ZERO 127.0.0.1 loopback proxy, ZERO external portal, and ZERO HDD
 * writes:
 *   [0 .. 28)                  ftyp('qt  ') + mdat header (in RAM)
 *   [28 .. 28+trk0)            Track 0 HTTPS media (2 MB sliding RAM cache)
 *   [28+trk0 .. 28+trk0+trk1)  Track 1 HTTPS media (when 2-track, 2 MB cache)
 *   [28+media .. EOF)          Rewritten QuickTime 'moov' + AVCReorder (in RAM)
 *
 * QuickTime gets the real full track duration right in its native scrub bar
 * and can seek to any timestamp with zero segment restarts or stutter. */
#ifndef MAC9TUBE_QT_DATAH_H
#define MAC9TUBE_QT_DATAH_H

#include "net/net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Portable virtual .mov region mapper (unit-tested on host). */
typedef struct M9VirtLayout {
    uint64_t track0_len;
    uint64_t track1_len;
    uint64_t moov_off;
    uint64_t moov_len;
    uint64_t total_size;
} M9VirtLayout;

typedef enum {
    M9_REG_HDR = 0,
    M9_REG_TRK0,
    M9_REG_TRK1,
    M9_REG_MOOV,
    M9_REG_EOF
} M9VirtRegion;

void m9_virt_layout_init(M9VirtLayout *l, uint64_t trk0_len, uint64_t trk1_len, uint64_t moov_len);
M9VirtRegion m9_virt_layout_locate(const M9VirtLayout *l, uint64_t off, uint64_t *rel_off, uint64_t *avail);

#ifdef MAC9TUBE_MACOS9
#include "platform/macos9/net_ot.h"
#include <Multiverse.h>

#define kM9DataHandlerSubType 0x6D397462UL /* 'm9tb' */

typedef struct M9DhSource M9DhSource;

/* Registers/unregisters the in-process 'dhlr'/'m9tb' component (local to app). */
bool m9dh_register(void);
void m9dh_unregister(void);

/* Creates a streaming DataHandler source for 1 or 2 remote HTTPS tracks.
 * Copies moov_buf (caller may free it after this call). */
M9DhSource *m9dh_source_new(AuNet *net, AuOtNet *ot, const uint8_t *moov_buf, size_t moov_len, const char *ua,
                            const char *trk0_url, uint64_t trk0_len, const char *trk1_url, uint64_t trk1_len);
void m9dh_source_free(M9DhSource *src);

/* Creates a 4-byte Handle dataRef wrapping src for NewMovieFromDataRef('m9tb'). */
Handle m9dh_make_dataref(M9DhSource *src);

/* Drives async pending QuickTime reads and background read-ahead refills. */
void m9dh_idle(M9DhSource *src);
bool m9dh_needs_net(const M9DhSource *src);
bool m9dh_has_active_xfer(const M9DhSource *src);
#endif

#endif
