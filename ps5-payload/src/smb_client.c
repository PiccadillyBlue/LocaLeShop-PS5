/*
 * LocaLeShop-PS5 — libsmb2 Client Wrapper for PS5 Standalone Mode.
 *
 * Handles:
 *   - SMB2 / SMB3 connections (anonymous, guest fallback, NTLMv2 user/pass/domain)
 *   - Recursive share scanning with metadata/icon cache short-circuiting
 *   - Direct positioned reads for PKG header parsing & artwork slices
 *   - High-throughput chunked SMB -> HTTP socket Range streaming (zero disk copy)
 */

#include "smb_client.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>

#define SMB_MAX_SCAN_DEPTH   6
#define SMB_STREAM_CHUNK_MAX (512 * 1024)
#define SMB_TIMEOUT_SECS     15

static pthread_mutex_t g_rng_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_rng_state = 0;

static int ps5_smb_random_provider(void *buf, size_t len) {
    uint8_t *out = (uint8_t *)buf;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t n = read(fd, out + got, len - got);
            if (n > 0) {
                got += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(fd);
        if (got == len) {
            return 0;
        }
    }

    /* Fallback xorshift64* seeded from monotonic clock + pid if /dev/urandom unavailable */
    pthread_mutex_lock(&g_rng_mtx);
    if (g_rng_state == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        g_rng_state = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^ ((uint64_t)getpid() * 0x9e3779b97f4a7c15ULL);
        if (g_rng_state == 0) g_rng_state = 0x2545f4914f6cdd1dULL;
    }
    for (size_t i = 0; i < len; i++) {
        uint64_t x = g_rng_state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        g_rng_state = x;
        out[i] = (uint8_t)((x * 0x2545F4914F6CDD1DULL) >> 56);
    }
    pthread_mutex_unlock(&g_rng_mtx);
    return 0;
}

void smb_client_init(void) {
    smb2_set_random_provider(ps5_smb_random_provider);
}

static void normalize_smb_path(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!in) return;
    while (*in == '/' || *in == '\\') in++;
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 1 < out_sz; i++) {
        char c = (in[i] == '\\') ? '/' : in[i];
        if (c == '/' && j > 0 && out[j - 1] == '/') continue;
        out[j++] = c;
    }
    while (j > 0 && out[j - 1] == '/') j--;
    out[j] = '\0';
}

void smb_normalize_share_and_path(
    const char *raw_share,
    const char *raw_path,
    char *out_share,
    size_t share_sz,
    char *out_path,
    size_t path_sz
) {
    char clean_share[512];
    char clean_path[512];
    normalize_smb_path(raw_share, clean_share, sizeof(clean_share));
    normalize_smb_path(raw_path, clean_path, sizeof(clean_path));

    char *slash = strchr(clean_share, '/');
    if (slash) {
        *slash = '\0';
        const char *extra = slash + 1;
        while (*extra == '/') extra++;
        if (extra[0] && clean_path[0]) {
            snprintf(out_path, path_sz, "%s/%s", extra, clean_path);
        } else if (extra[0]) {
            snprintf(out_path, path_sz, "%s", extra);
        } else {
            snprintf(out_path, path_sz, "%s", clean_path);
        }
    } else {
        snprintf(out_path, path_sz, "%s", clean_path);
    }
    snprintf(out_share, share_sz, "%s", clean_share);
}

static int ends_with_pkg(const char *name) {
    if (!name) return 0;
    size_t len = strlen(name);
    if (len < 4) return 0;
    return tolower((unsigned char)name[len - 4]) == '.' &&
           tolower((unsigned char)name[len - 3]) == 'p' &&
           tolower((unsigned char)name[len - 2]) == 'k' &&
           tolower((unsigned char)name[len - 1]) == 'g';
}

static struct smb2_context *smb_connect_one(
    const SmbShareConfig *cfg,
    int guest_fallback,
    char *err_buf,
    size_t err_sz
) {
    if (!cfg || !cfg->host[0] || !cfg->share[0]) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Missing SMB host or share name");
        return NULL;
    }

    struct smb2_context *smb2 = smb2_init_context();
    if (!smb2) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "smb2_init_context failed (errno=%d)", errno);
        return NULL;
    }

    smb2_set_timeout(smb2, SMB_TIMEOUT_SECS);
    smb2_set_security_mode(smb2, SMB2_NEGOTIATE_SIGNING_ENABLED);

    const char *user_arg = NULL;
    if (cfg->user[0]) {
        smb2_set_authentication(smb2, SMB2_SEC_NTLMSSP);
        smb2_set_user(smb2, cfg->user);
        smb2_set_password(smb2, cfg->password);
        if (cfg->domain[0]) {
            smb2_set_domain(smb2, cfg->domain);
        }
        user_arg = cfg->user;
    } else if (guest_fallback) {
        smb2_set_authentication(smb2, SMB2_SEC_NTLMSSP);
        smb2_set_user(smb2, "guest");
        smb2_set_password(smb2, "");
        user_arg = "guest";
    } else {
        smb2_set_authentication(smb2, SMB2_SEC_NONE);
        user_arg = "";
    }

    char share_only[128];
    char ignored_path[512];
    smb_normalize_share_and_path(cfg->share, cfg->path, share_only, sizeof(share_only), ignored_path, sizeof(ignored_path));
    if (!share_only[0]) {
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "Missing SMB share name");
        smb2_destroy_context(smb2);
        return NULL;
    }

    int rc = smb2_connect_share(smb2, cfg->host, share_only, user_arg);
    if (rc < 0) {
        if (err_buf && err_sz) {
            const char *e = smb2_get_error(smb2);
            snprintf(err_buf, err_sz, "%s", (e && e[0]) ? e : "SMB connect failed");
        }
        smb2_destroy_context(smb2);
        return NULL;
    }

    return smb2;
}

static struct smb2_context *smb_connect(const SmbShareConfig *cfg, char *err_buf, size_t err_sz) {
    struct smb2_context *smb2 = smb_connect_one(cfg, 0, err_buf, err_sz);
    if (!smb2 && !cfg->user[0]) {
        /* Many Windows/Samba guest shares expect NTLMSSP user="guest" rather than NULL session */
        smb2 = smb_connect_one(cfg, 1, err_buf, err_sz);
    }
    return smb2;
}

typedef struct {
    struct smb2_context *smb2;
    struct smb2fh *fh;
    uint32_t max_read;
} SmbReadCtx;

static ssize_t smb_pkg_pread_cb(void *vctx, uint64_t offset, void *buf, size_t len) {
    SmbReadCtx *ctx = (SmbReadCtx *)vctx;
    uint8_t *out = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        uint32_t chunk = (uint32_t)((len - done > ctx->max_read) ? ctx->max_read : (len - done));
        int n = smb2_pread(ctx->smb2, ctx->fh, out + done, chunk, offset + done);
        if (n <= 0) {
            return done > 0 ? (ssize_t)done : -1;
        }
        done += (size_t)n;
    }
    return (ssize_t)done;
}

int smb_test_share(const SmbShareConfig *cfg, char *err_buf, size_t err_sz, int *out_entries) {
    if (out_entries) *out_entries = 0;
    if (err_buf && err_sz) err_buf[0] = '\0';

    struct smb2_context *smb2 = smb_connect(cfg, err_buf, err_sz);
    if (!smb2) return -1;

    char share_only[128];
    char root_path[512];
    smb_normalize_share_and_path(cfg->share, cfg->path, share_only, sizeof(share_only), root_path, sizeof(root_path));

    struct smb2dir *dir = smb2_opendir(smb2, root_path);
    if (!dir) {
        if (err_buf && err_sz) {
            const char *e = smb2_get_error(smb2);
            snprintf(err_buf, err_sz, "Opened share, but folder '%s' failed: %s",
                     root_path, (e && e[0]) ? e : "opendir failed");
        }
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
        return -1;
    }

    int count = 0;
    struct smb2dirent *ent;
    while ((ent = smb2_readdir(smb2, dir)) != NULL) {
        if (strcmp(ent->name, ".") == 0 || strcmp(ent->name, "..") == 0) continue;
        count++;
    }

    smb2_closedir(smb2, dir);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);

    if (out_entries) *out_entries = count;
    return 0;
}

typedef struct {
    const SmbShareConfig *cfg;
    struct smb2_context *smb2;
    uint32_t max_read;
    char share_only[128];
    char label[128];
    int pkg_found;
    int open_failures;
    char last_err[256];
    SmbPkgFoundCb on_pkg;
    SmbCacheLookupCb cache_lookup;
    SmbIconSaveCb on_icon;
    void *user_ctx;
} SmbScanState;

static void scan_dir_recursive(SmbScanState *st, const char *rel_dir, int depth) {
    if (depth > SMB_MAX_SCAN_DEPTH) return;

    struct smb2dir *dir = smb2_opendir(st->smb2, rel_dir);
    if (!dir) {
        if (!st->last_err[0]) {
            const char *e = smb2_get_error(st->smb2);
            snprintf(st->last_err, sizeof(st->last_err), "opendir '%s': %s",
                     rel_dir, (e && e[0]) ? e : "failed");
        }
        return;
    }

    /* Collect subdirs first so we can close this smb2dir before recursing (low server handle usage) */
    char **subdirs = NULL;
    size_t subdir_count = 0;
    size_t subdir_cap = 0;

    struct smb2dirent *ent;
    while ((ent = smb2_readdir(st->smb2, dir)) != NULL) {
        if (!ent->name || strcmp(ent->name, ".") == 0 || strcmp(ent->name, "..") == 0) {
            continue;
        }

        char child_path[1024];
        if (rel_dir[0]) {
            snprintf(child_path, sizeof(child_path), "%s/%s", rel_dir, ent->name);
        } else {
            snprintf(child_path, sizeof(child_path), "%s", ent->name);
        }

        if (ent->st.smb2_type == SMB2_TYPE_DIRECTORY) {
            if (depth < SMB_MAX_SCAN_DEPTH) {
                if (subdir_count >= subdir_cap) {
                    size_t new_cap = subdir_cap ? subdir_cap * 2 : 16;
                    char **tmp = (char **)realloc(subdirs, new_cap * sizeof(char *));
                    if (tmp) {
                        subdirs = tmp;
                        subdir_cap = new_cap;
                    }
                }
                if (subdir_count < subdir_cap) {
                    subdirs[subdir_count++] = strdup(child_path);
                }
            }
            continue;
        }

        if (ent->st.smb2_type != SMB2_TYPE_FILE || !ends_with_pkg(ent->name)) {
            continue;
        }

        char unique_key[1400];
        snprintf(unique_key, sizeof(unique_key), "smb://%s/%s/%s", st->cfg->host, st->share_only, child_path);

        char pkg_id[24];
        pkg_make_id(unique_key, pkg_id);

        PkgMeta meta;
        memset(&meta, 0, sizeof(meta));

        int cache_hit = 0;
        if (st->cache_lookup &&
            st->cache_lookup(pkg_id, ent->st.smb2_size, (int64_t)ent->st.smb2_mtime, &meta, st->user_ctx) == 0) {
            cache_hit = 1;
        }

        if (!cache_hit) {
            struct smb2fh *fh = smb2_open(st->smb2, child_path, O_RDONLY);
            if (!fh) {
                st->open_failures++;
                if (!st->last_err[0]) {
                    const char *e = smb2_get_error(st->smb2);
                    snprintf(st->last_err, sizeof(st->last_err), "open '%s': %s",
                             ent->name, (e && e[0]) ? e : "failed");
                }
                continue;
            }
            SmbReadCtx rctx;
            rctx.smb2 = st->smb2;
            rctx.fh = fh;
            rctx.max_read = st->max_read;

            int prc = pkg_parse_from_reader(
                smb_pkg_pread_cb,
                &rctx,
                ent->st.smb2_size,
                (int64_t)ent->st.smb2_mtime,
                ent->name,
                unique_key,
                &meta
            );

            /* While handle is open, cache icon0.png right away so UI loads instantly! */
            if (prc == 0 && meta.has_icon && meta.icon_size > 0 && meta.icon_size <= 2 * 1024 * 1024 && st->on_icon) {
                uint8_t *icon_buf = (uint8_t *)malloc(meta.icon_size);
                if (icon_buf) {
                    if (smb_pkg_pread_cb(&rctx, meta.icon_offset, icon_buf, meta.icon_size) == (ssize_t)meta.icon_size) {
                        st->on_icon(meta.id, icon_buf, meta.icon_size, st->user_ctx);
                    }
                    free(icon_buf);
                }
            }

            smb2_close(st->smb2, fh);
            if (prc != 0) {
                continue;
            }
        }

        meta.source_type = PKG_SRC_SMB;
        snprintf(meta.share_id, sizeof(meta.share_id), "%s", st->cfg->id);
        snprintf(meta.smb_rel_path, sizeof(meta.smb_rel_path), "%s", child_path);
        snprintf(meta.source_label, sizeof(meta.source_label), "%s", st->label);

        st->pkg_found++;
        if (st->on_pkg) {
            st->on_pkg(&meta, st->user_ctx);
        }
    }

    smb2_closedir(st->smb2, dir);

    for (size_t i = 0; i < subdir_count; i++) {
        if (subdirs[i]) {
            scan_dir_recursive(st, subdirs[i], depth + 1);
            free(subdirs[i]);
        }
    }
    free(subdirs);
}

int smb_scan_share(
    const SmbShareConfig *cfg,
    SmbPkgFoundCb on_pkg,
    SmbCacheLookupCb cache_lookup,
    SmbIconSaveCb on_icon,
    void *user_ctx,
    int *out_pkg_count,
    char *err_buf,
    size_t err_sz
) {
    if (out_pkg_count) *out_pkg_count = 0;
    if (err_buf && err_sz) err_buf[0] = '\0';

    if (!cfg || !cfg->enabled || !cfg->host[0] || !cfg->share[0]) {
        return -1;
    }

    char err[256] = {0};
    struct smb2_context *smb2 = smb_connect(cfg, err, sizeof(err));
    if (!smb2) {
        printf("[smb] Failed connecting to //%s/%s: %s\n", cfg->host, cfg->share, err);
        if (err_buf && err_sz) snprintf(err_buf, err_sz, "%s", err[0] ? err : "SMB connect failed");
        return -1;
    }

    uint32_t max_r = smb2_get_max_read_size(smb2);
    if (max_r == 0 || max_r > SMB_STREAM_CHUNK_MAX) max_r = SMB_STREAM_CHUNK_MAX;
    if (max_r < 65536) max_r = 65536;

    SmbScanState st;
    memset(&st, 0, sizeof(st));
    st.cfg = cfg;
    st.smb2 = smb2;
    st.max_read = max_r;

    char root_path[512];
    smb_normalize_share_and_path(cfg->share, cfg->path, st.share_only, sizeof(st.share_only), root_path, sizeof(root_path));

    if (cfg->name[0]) {
        snprintf(st.label, sizeof(st.label), "SMB: %s", cfg->name);
    } else if (root_path[0]) {
        snprintf(st.label, sizeof(st.label), "SMB: %s/%s/%s", cfg->host, st.share_only, root_path);
    } else {
        snprintf(st.label, sizeof(st.label), "SMB: %s/%s", cfg->host, st.share_only);
    }
    st.on_pkg = on_pkg;
    st.cache_lookup = cache_lookup;
    st.on_icon = on_icon;
    st.user_ctx = user_ctx;

    scan_dir_recursive(&st, root_path, 0);

    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);

    if (out_pkg_count) *out_pkg_count = st.pkg_found;
    if (err_buf && err_sz && st.last_err[0]) {
        snprintf(err_buf, err_sz, "%s", st.last_err);
    }
    return 0;
}

int smb_read_slice(
    const SmbShareConfig *cfg,
    const char *rel_path,
    uint64_t offset,
    uint32_t size,
    uint8_t **out_buf,
    size_t *out_len
) {
    if (!cfg || !rel_path || !out_buf || !out_len || size == 0) return -1;
    *out_buf = NULL;
    *out_len = 0;

    char err[256];
    struct smb2_context *smb2 = smb_connect(cfg, err, sizeof(err));
    if (!smb2) return -1;

    struct smb2fh *fh = smb2_open(smb2, rel_path, O_RDONLY);
    if (!fh) {
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
        return -1;
    }

    uint32_t max_r = smb2_get_max_read_size(smb2);
    if (max_r == 0 || max_r > SMB_STREAM_CHUNK_MAX) max_r = SMB_STREAM_CHUNK_MAX;

    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) {
        smb2_close(smb2, fh);
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
        return -1;
    }

    SmbReadCtx rctx = { smb2, fh, max_r };
    ssize_t got = smb_pkg_pread_cb(&rctx, offset, buf, size);

    smb2_close(smb2, fh);
    smb2_disconnect_share(smb2);
    smb2_destroy_context(smb2);

    if (got <= 0) {
        free(buf);
        return -1;
    }

    *out_buf = buf;
    *out_len = (size_t)got;
    return 0;
}

static int send_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

/* ---- Persistent SMB2 Handle Pool (eliminates per-Range-request reconnect overhead) ---- */
#define SMB_POOL_SLOTS       4
#define SMB_POOL_IDLE_MS     15000LL

typedef struct {
    int valid;
    int in_use;
    char share_id[64];
    char rel_path[1024];
    struct smb2_context *smb2;
    struct smb2fh *fh;
    uint32_t max_read;
    int64_t last_used_ms;
} SmbPoolEntry;

static pthread_mutex_t g_pool_mtx = PTHREAD_MUTEX_INITIALIZER;
static SmbPoolEntry g_pool[SMB_POOL_SLOTS];

static void pool_close_entry(SmbPoolEntry *e) {
    if (!e || !e->valid) return;
    if (e->smb2) {
        if (e->fh) smb2_close(e->smb2, e->fh);
        smb2_disconnect_share(e->smb2);
        smb2_destroy_context(e->smb2);
    }
    memset(e, 0, sizeof(*e));
}

static int pool_acquire(
    const SmbShareConfig *cfg,
    const char *rel_path,
    struct smb2_context **out_smb2,
    struct smb2fh **out_fh,
    uint32_t *out_max_read
) {
    int64_t now = ls_now_ms();
    pthread_mutex_lock(&g_pool_mtx);
    for (int i = 0; i < SMB_POOL_SLOTS; i++) {
        SmbPoolEntry *e = &g_pool[i];
        if (!e->valid || e->in_use) continue;
        if ((now - e->last_used_ms) > SMB_POOL_IDLE_MS) {
            pool_close_entry(e);
            continue;
        }
        if (strcmp(e->share_id, cfg->id) == 0 && strcmp(e->rel_path, rel_path) == 0) {
            e->in_use = 1;
            e->last_used_ms = now;
            *out_smb2 = e->smb2;
            *out_fh = e->fh;
            *out_max_read = e->max_read;
            pthread_mutex_unlock(&g_pool_mtx);
            return i;
        }
    }
    pthread_mutex_unlock(&g_pool_mtx);

    /* Cache miss — open a fresh SMB2 session + file handle */
    char err[256];
    struct smb2_context *smb2 = smb_connect(cfg, err, sizeof(err));
    if (!smb2) {
        printf("[smb-stream] Connect failed //%s/%s: %s\n", cfg->host, cfg->share, err);
        return -1;
    }

    struct smb2fh *fh = smb2_open(smb2, rel_path, O_RDONLY);
    if (!fh) {
        printf("[smb-stream] Open failed '%s': %s\n", rel_path, smb2_get_error(smb2));
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
        return -1;
    }

    uint32_t chunk_sz = smb2_get_max_read_size(smb2);
    if (chunk_sz == 0 || chunk_sz > SMB_STREAM_CHUNK_MAX) chunk_sz = SMB_STREAM_CHUNK_MAX;
    if (chunk_sz < 65536) chunk_sz = 65536;

    /* Store into a free or oldest idle slot */
    pthread_mutex_lock(&g_pool_mtx);
    int slot = -1;
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < SMB_POOL_SLOTS; i++) {
        if (!g_pool[i].valid) {
            slot = i;
            break;
        }
        if (!g_pool[i].in_use && g_pool[i].last_used_ms < oldest) {
            oldest = g_pool[i].last_used_ms;
            slot = i;
        }
    }
    if (slot >= 0) {
        if (g_pool[slot].valid) pool_close_entry(&g_pool[slot]);
        SmbPoolEntry *e = &g_pool[slot];
        e->valid = 1;
        e->in_use = 1;
        snprintf(e->share_id, sizeof(e->share_id), "%s", cfg->id);
        snprintf(e->rel_path, sizeof(e->rel_path), "%s", rel_path);
        e->smb2 = smb2;
        e->fh = fh;
        e->max_read = chunk_sz;
        e->last_used_ms = ls_now_ms();
    }
    pthread_mutex_unlock(&g_pool_mtx);

    *out_smb2 = smb2;
    *out_fh = fh;
    *out_max_read = chunk_sz;
    return slot; /* -1 means unpooled (caller closes on release) */
}

static void pool_release(int slot, struct smb2_context *smb2, struct smb2fh *fh, int healthy) {
    if (slot >= 0 && slot < SMB_POOL_SLOTS) {
        pthread_mutex_lock(&g_pool_mtx);
        if (healthy && g_pool[slot].valid && g_pool[slot].smb2 == smb2) {
            g_pool[slot].in_use = 0;
            g_pool[slot].last_used_ms = ls_now_ms();
        } else if (g_pool[slot].valid && g_pool[slot].smb2 == smb2) {
            pool_close_entry(&g_pool[slot]);
        }
        pthread_mutex_unlock(&g_pool_mtx);
        return;
    }
    /* Unpooled fallback */
    if (smb2) {
        if (fh) smb2_close(smb2, fh);
        smb2_disconnect_share(smb2);
        smb2_destroy_context(smb2);
    }
}

int smb_stream_range_to_fd(
    const SmbShareConfig *cfg,
    const char *rel_path,
    uint64_t start,
    uint64_t length,
    int client_fd,
    SmbProgressCb on_progress,
    void *progress_ctx
) {
    if (!cfg || !rel_path || client_fd < 0) return -1;
    if (length == 0) return 0;

    struct smb2_context *smb2 = NULL;
    struct smb2fh *fh = NULL;
    uint32_t chunk_sz = SMB_STREAM_CHUNK_MAX;
    int slot = pool_acquire(cfg, rel_path, &smb2, &fh, &chunk_sz);
    if (!smb2 || !fh) {
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc(chunk_sz);
    if (!buf) {
        pool_release(slot, smb2, fh, 1);
        return -1;
    }

    uint64_t offset = start;
    uint64_t remaining = length;
    int status = 0;
    int smb_healthy = 1;
    int retried = 0;

    while (remaining > 0) {
        uint32_t want = (uint32_t)(remaining < (uint64_t)chunk_sz ? remaining : (uint64_t)chunk_sz);
        int n = smb2_pread(smb2, fh, buf, want, offset);
        if (n <= 0) {
            /* If a cached handle went stale before we sent anything, transparently reconnect once */
            if (!retried && offset == start && slot >= 0) {
                retried = 1;
                pool_release(slot, smb2, fh, 0);
                smb2 = NULL;
                fh = NULL;
                slot = pool_acquire(cfg, rel_path, &smb2, &fh, &chunk_sz);
                if (smb2 && fh) {
                    continue;
                }
            }
            smb_healthy = 0;
            status = -1;
            break;
        }
        if (send_all_fd(client_fd, buf, (size_t)n) != 0) {
            /* PS5 SceBgft frequently closes probe connections early — SMB handle is still healthy */
            status = -2;
            break;
        }
        offset += (uint64_t)n;
        remaining -= (uint64_t)n;
        if (on_progress) {
            on_progress((uint64_t)n, progress_ctx);
        }
    }

    free(buf);
    pool_release(slot, smb2, fh, smb_healthy);
    return status;
}
