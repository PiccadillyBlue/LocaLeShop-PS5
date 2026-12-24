#ifndef LOCALESHOP_CATALOG_H
#define LOCALESHOP_CATALOG_H

#include "pkg_parser.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_SMB_SHARES      16
#define MAX_LOCAL_DIRS      16
#define MAX_REMOTE_SERVERS  8
#define MAX_TRANSFERS       32

typedef struct {
    char id[64];
    char name[128];
    char host[256];
    char share[128];
    char path[512];
    char user[128];
    char password[128];
    char domain[128];
    int enabled;
    int last_pkg_count;
    char last_error[256];
} SmbShareConfig;

typedef struct {
    char url[512];
    char name[128];
    int enabled;
    int auto_discovered;
    int pkg_count;
    int online;
} RemoteServerConfig;

typedef struct {
    SmbShareConfig smb_shares[MAX_SMB_SHARES];
    int smb_share_count;

    char local_dirs[MAX_LOCAL_DIRS][512];
    int local_dir_count;

    RemoteServerConfig remote_servers[MAX_REMOTE_SERVERS];
    int remote_server_count;

    int auto_discover_servers;
    char stream_host_override[128];
    char data_dir[512];
    int listen_port;
} DaemonConfig;

typedef struct {
    char transfer_id[32];
    char pkg_id[24];
    char title[256];
    char filename[256];
    char client_ip[64];
    char source_label[128];
    uint64_t total_bytes;
    uint64_t range_start;
    uint64_t range_end;
    uint64_t bytes_sent;
    int64_t started_ms;
    int64_t updated_ms;
    int done;
} ActiveTransfer;

/* Optional callback to check if a Title ID is currently installed on PS5 (returns 1/0). */
typedef int (*CatalogInstalledCheckFn)(const char *title_id);
void catalog_set_installed_checker(CatalogInstalledCheckFn fn);

/* Initialize catalog subsystem, config, and on-disk metadata/icon cache. */
int catalog_init(const char *data_dir, int listen_port);

/* Load / save persistent JSON config in <data_dir>/config.json. */
int catalog_load_config(void);
int catalog_save_config(void);

/* Get a snapshot of current config (thread-safe). */
void catalog_get_config(DaemonConfig *out);

/* Update config from JSON body (POST /api/config). Triggers rescan if sources changed. */
int catalog_update_config_from_json(const char *json_body, int *out_rescan_needed);

/* Rescan all enabled Local/USB dirs, SMB shares, and remote LocaLeShop servers. */
int catalog_rescan(int *out_count);

/* Trigger UDP LAN server discovery and merge/report found LocaLeShop servers. */
int catalog_discover_servers(int timeout_ms, char **out_json);

/* Lookup package by ID (returns 0 and copies into *out on success, -1 if not found). */
int catalog_find_pkg(const char *pkg_id, PkgMeta *out);

/* Lookup SMB share config by share_id (returns 0 on success, -1 if not found). */
int catalog_find_share(const char *share_id, SmbShareConfig *out);

/* Cache helpers for SMB metadata + icon blobs under <data_dir>/cache/. */
int catalog_cache_lookup(const char *pkg_id, uint64_t size_bytes, int64_t mtime, PkgMeta *out);
void catalog_cache_store(const PkgMeta *meta);
void catalog_cache_save_icon(const char *pkg_id, const uint8_t *data, size_t len);
int catalog_cache_read_icon(const char *pkg_id, uint8_t **out_data, size_t *out_len);

/* Serialize catalog, config, or active transfers as heap-allocated JSON strings (caller frees). */
char *catalog_build_catalog_json(const char *request_host);
char *catalog_build_config_json(void);
char *catalog_build_transfers_json(void);

/* Active transfer telemetry helpers (thread-safe). */
void catalog_start_transfer(
    const PkgMeta *pkg,
    const char *client_ip,
    uint64_t range_start,
    uint64_t range_end,
    char out_tid[32]
);
void catalog_update_transfer(const char *tid, uint64_t sent_delta);
void catalog_finish_transfer(const char *tid);

/* Return the base URL ("http://<host>:<port>") used when queueing loopback/LAN installs. */
void catalog_get_stream_base_url(char *out, size_t out_sz);

/* Utility: JSON string escaping & URL encoding (used across modules). */
void ls_json_escape(const char *src, char *dst, size_t dst_sz);
void ls_url_encode(const char *src, char *dst, size_t dst_sz);
int64_t ls_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* LOCALESHOP_CATALOG_H */
