#ifndef LOCALESHOP_SMB_CLIENT_H
#define LOCALESHOP_SMB_CLIENT_H

#include "catalog.h"
#include "pkg_parser.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SmbPkgFoundCb)(const PkgMeta *meta, void *user_ctx);
typedef int (*SmbCacheLookupCb)(const char *pkg_id, uint64_t size_bytes, int64_t mtime, PkgMeta *out, void *user_ctx);
typedef void (*SmbIconSaveCb)(const char *pkg_id, const uint8_t *data, size_t len, void *user_ctx);
typedef void (*SmbProgressCb)(uint64_t bytes_delta, void *user_ctx);

/* Register CSPRNG provider for libsmb2 (call once at daemon startup). */
void smb_client_init(void);

/* Test SMB share connectivity and count top-level entries. Returns 0 on success. */
int smb_test_share(const SmbShareConfig *cfg, char *err_buf, size_t err_sz, int *out_entries);

/* Normalize a share config so "Drive_W/ps5/PKGs" splits cleanly into share="Drive_W", path="ps5/PKGs". */
void smb_normalize_share_and_path(
    const char *raw_share,
    const char *raw_path,
    char *out_share,
    size_t share_sz,
    char *out_path,
    size_t path_sz
);

/* Recursively scan an SMB share for `.pkg` files, using metadata/icon cache when possible. */
int smb_scan_share(
    const SmbShareConfig *cfg,
    SmbPkgFoundCb on_pkg,
    SmbCacheLookupCb cache_lookup,
    SmbIconSaveCb on_icon,
    void *user_ctx,
    int *out_pkg_count,
    char *err_buf,
    size_t err_sz
);

/* Read a byte slice from a remote SMB file (used for on-demand banners/icons). Caller frees *out_buf. */
int smb_read_slice(
    const SmbShareConfig *cfg,
    const char *rel_path,
    uint64_t offset,
    uint32_t size,
    uint8_t **out_buf,
    size_t *out_len
);

/* Stream [start, start + length) directly from SMB into an HTTP client socket fd. */
int smb_stream_range_to_fd(
    const SmbShareConfig *cfg,
    const char *rel_path,
    uint64_t start,
    uint64_t length,
    int client_fd,
    SmbProgressCb on_progress,
    void *progress_ctx
);

#ifdef __cplusplus
}
#endif

#endif /* LOCALESHOP_SMB_CLIENT_H */
