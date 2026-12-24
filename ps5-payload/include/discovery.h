#ifndef LOCALESHOP_DISCOVERY_H
#define LOCALESHOP_DISCOVERY_H

#include "catalog.h"
#include "pkg_parser.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOCALESHOP_DISCOVERY_PORT 12811
#define LOCALESHOP_DISCOVERY_MAGIC "LOCALESHOP_DISCOVER_V1"

/* Detect this device's primary non-loopback LAN IPv4 address (fallback "127.0.0.1"). */
void discovery_detect_local_ip(char *out_ip, size_t out_sz);

/* Broadcast UDP discovery on LAN to find optional LocaLeShop-PS5 Python servers. */
int discovery_scan_lan(RemoteServerConfig *out_servers, int max_servers, int timeout_ms);

/* Fetch catalog items from a remote LocaLeShop-PS5 HTTP server (`GET /api/catalog`). */
int discovery_fetch_remote_catalog(
    const char *server_url,
    const char *server_name,
    PkgMeta **out_items,
    int *out_count
);

#ifdef __cplusplus
}
#endif

#endif /* LOCALESHOP_DISCOVERY_H */
