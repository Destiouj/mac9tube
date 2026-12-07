#ifndef AURA_PLATFORM_H
#define AURA_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct AuNetAddr {
    uint8_t family;   /* 4 or 6 */
    uint8_t addr[16]; /* network byte order; IPv4 in the first 4 bytes */
} AuNetAddr;

enum {
    AU_NETIO_WOULD_BLOCK = 0,
    AU_NETIO_CLOSED = -1,
    AU_NETIO_ERROR = -2
};

typedef struct AuNetOps {
    void *ctx;
    uint32_t (*resolve_start)(void *ctx, const char *host);
    int (*resolve_poll)(void *ctx, uint32_t req, AuNetAddr *addr);
    void (*resolve_cancel)(void *ctx, uint32_t req);
    uint32_t (*connect)(void *ctx, const AuNetAddr *addr, uint16_t port);
    int (*connect_poll)(void *ctx, uint32_t sock);
    long (*send)(void *ctx, uint32_t sock, const void *data, size_t len);
    long (*recv)(void *ctx, uint32_t sock, void *buf, size_t cap);
    void (*close)(void *ctx, uint32_t sock);
    uint32_t (*now_ms)(void *ctx);
    int64_t (*wall_time)(void *ctx);
    bool (*entropy)(void *ctx, void *buf, size_t len);
} AuNetOps;

#endif
