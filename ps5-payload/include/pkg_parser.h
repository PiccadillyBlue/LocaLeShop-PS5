#ifndef LOCALESHOP_PKG_PARSER_H
#define LOCALESHOP_PKG_PARSER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PKG_SRC_LOCAL = 0,
    PKG_SRC_SMB = 1,
    PKG_SRC_REMOTE_SERVER = 2
} PkgSourceType;

typedef struct {
    char id[24];
    int source_type;
    char source_label[128];

    /* Local/USB path (when source_type == PKG_SRC_LOCAL) */
    char local_path[1024];

    /* SMB location (when source_type == PKG_SRC_SMB) */
    char share_id[64];
    char smb_rel_path[1024];

    /* Remote LocaLeShop server URLs (when source_type == PKG_SRC_REMOTE_SERVER) */
    char remote_stream_url[1024];
    char remote_icon_url[1024];
    char remote_banner_url[1024];

    char filename[256];
    uint64_t size_bytes;
    int64_t mtime;

    char title[256];
    char title_id[32];
    char content_id[64];
    char version[32];
    char app_version[32];
    char system_version[32];
    char category[32];
    char category_code[16];
    char platform[16];
    char region[16];

    int has_icon;
    int has_banner;
    uint64_t icon_offset;
    uint32_t icon_size;
    uint64_t banner_offset;
    uint32_t banner_size;
} PkgMeta;

/* Abstract positioned-read callback (works for POSIX pread() and libsmb2 smb2_pread()). */
typedef ssize_t (*PkgReadFn)(void *ctx, uint64_t offset, void *buf, size_t len);

/* Deterministic 16-hex-char ID derived from unique source key. */
void pkg_make_id(const char *unique_key, char out_id[24]);

/* Format byte size into human-readable string ("4.25 GB"). */
void pkg_format_bytes(uint64_t num, char *out, size_t out_sz);

/* Parse a PS4 (\x7fCNT) or PS5 (\x7fFIH / \x7fLIH) PKG via positioned read callback. */
int pkg_parse_from_reader(
    PkgReadFn read_fn,
    void *ctx,
    uint64_t file_size,
    int64_t mtime,
    const char *filename,
    const char *unique_key,
    PkgMeta *out
);

/* Convenience helper for local/USB `.pkg` files. */
int pkg_parse_local_file(
    const char *filepath,
    const char *source_label,
    PkgMeta *out
);

#ifdef __cplusplus
}
#endif

#endif /* LOCALESHOP_PKG_PARSER_H */
