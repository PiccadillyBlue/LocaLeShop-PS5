/*
 * LocaLeShop-PS5 — Thread-Safe Catalog, Config, On-Disk Cache & Transfer Tracker.
 *
 * Manages:
 *   - Persistent config at <data_dir>/config.json (SMB shares, Local/USB dirs, Remote servers)
 *   - On-disk metadata + icon0.png cache at <data_dir>/cache/ for instant SMB reloads
 *   - Unified multi-source catalog (Local/USB + SMB2/3 + Optional LAN Servers)
 *   - Live HTTP/SMB transfer progress telemetry
 */

#include "appinst.h"
#include "catalog.h"
#include "discovery.h"
#include "smb_client.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_LOCAL_SCAN_DEPTH 5
#define CACHE_MAGIC          "LSC2"

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb, size_t initial_cap) {
    sb->cap = initial_cap ? initial_cap : 1024;
    sb->len = 0;
    sb->data = (char *)malloc(sb->cap);
    if (sb->data) sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (!sb->data) return;
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t new_cap = sb->cap * 2;
    while (new_cap < sb->len + extra + 1) new_cap *= 2;
    char *tmp = (char *)realloc(sb->data, new_cap);
    if (!tmp) return;
    sb->data = tmp;
    sb->cap = new_cap;
}

static void sb_append(StrBuf *sb, const char *s) {
    if (!sb->data || !s) return;
    size_t n = strlen(s);
    sb_reserve(sb, n);
    if (sb->len + n + 1 <= sb->cap) {
        memcpy(sb->data + sb->len, s, n);
        sb->len += n;
        sb->data[sb->len] = '\0';
    }
}

static void sb_appendf(StrBuf *sb, const char *fmt, ...) {
    if (!sb->data) return;
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n < sizeof(tmp)) {
        sb_append(sb, tmp);
        return;
    }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_append(sb, big);
    free(big);
}

static void sb_append_json_str(StrBuf *sb, const char *s) {
    sb_append(sb, "\"");
    if (s) {
        char esc[2048];
        ls_json_escape(s, esc, sizeof(esc));
        sb_append(sb, esc);
    }
    sb_append(sb, "\"");
}

void ls_json_escape(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c == '\n') {
            dst[j++] = '\\';
            dst[j++] = 'n';
        } else if (c == '\r') {
            dst[j++] = '\\';
            dst[j++] = 'r';
        } else if (c == '\t') {
            dst[j++] = '\\';
            dst[j++] = 't';
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

void ls_url_encode(const char *src, char *dst, size_t dst_sz) {
    static const char hex[] = "0123456789ABCDEF";
    if (!dst || dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 4 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0xF];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

int64_t ls_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000);
}

static void mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

/* ---- Shared State ---- */
static pthread_mutex_t g_cat_mtx = PTHREAD_MUTEX_INITIALIZER;
static DaemonConfig g_cfg;
static PkgMeta *g_items = NULL;
static int g_item_count = 0;
static int64_t g_last_scan_sec = 0;
static int g_rescanning = 0;
static CatalogInstalledCheckFn g_installed_check_fn = NULL;

void catalog_set_installed_checker(CatalogInstalledCheckFn fn) {
    pthread_mutex_lock(&g_cat_mtx);
    g_installed_check_fn = fn;
    pthread_mutex_unlock(&g_cat_mtx);
}

static pthread_mutex_t g_tx_mtx = PTHREAD_MUTEX_INITIALIZER;
static ActiveTransfer g_transfers[MAX_TRANSFERS];
static int g_tx_count = 0;
static uint64_t g_tx_seq = 0;

/* ---- JSON Mini-Parser Helpers (for config.json & POST /api/config) ---- */
static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *find_matching(const char *p, const char *end, char open_ch, char close_ch) {
    int depth = 0;
    int in_str = 0;
    for (; p < end; p++) {
        if (in_str) {
            if (*p == '\\' && p + 1 < end) p++;
            else if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '"') in_str = 1;
        else if (*p == open_ch) depth++;
        else if (*p == close_ch) {
            depth--;
            if (depth == 0) return p;
        }
    }
    return NULL;
}

static const char *json_find_key_val(const char *obj_start, const char *obj_end, const char *key) {
    char pat[96];
    int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0) return NULL;

    /* Scan only top-level keys of the current object */
    int depth = 0;
    int in_str = 0;
    for (const char *p = obj_start; p < obj_end; p++) {
        if (in_str) {
            if (*p == '\\' && p + 1 < obj_end) p++;
            else if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '{' || *p == '[') {
            depth++;
            continue;
        }
        if (*p == '}' || *p == ']') {
            depth--;
            continue;
        }
        if (*p == '"') {
            if (depth == 1 && p + plen <= obj_end && memcmp(p, pat, (size_t)plen) == 0) {
                const char *q = skip_ws(p + plen, obj_end);
                if (q < obj_end && *q == ':') {
                    return skip_ws(q + 1, obj_end);
                }
            }
            in_str = 1;
        }
    }
    return NULL;
}

static int json_parse_string_at(const char *p, const char *end, char *out, size_t out_sz, const char **next_out) {
    p = skip_ws(p, end);
    if (p >= end || *p != '"') return 0;
    p++;
    size_t j = 0;
    while (p < end && *p != '"') {
        char c = *p++;
        if (c == '\\' && p < end) {
            char esc = *p++;
            switch (esc) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                default:  c = esc;  break;
            }
        }
        if (j + 1 < out_sz) out[j++] = c;
    }
    out[j] = '\0';
    if (p < end && *p == '"') p++;
    if (next_out) *next_out = p;
    return 1;
}

static int json_obj_get_str(const char *s, const char *e, const char *key, char *out, size_t out_sz) {
    const char *v = json_find_key_val(s, e, key);
    if (!v) return 0;
    return json_parse_string_at(v, e, out, out_sz, NULL);
}

static int json_obj_get_bool(const char *s, const char *e, const char *key, int *out_val) {
    const char *v = json_find_key_val(s, e, key);
    if (!v) return 0;
    if (v + 4 <= e && strncmp(v, "true", 4) == 0) { *out_val = 1; return 1; }
    if (v + 5 <= e && strncmp(v, "false", 5) == 0) { *out_val = 0; return 1; }
    if (isdigit((unsigned char)*v)) { *out_val = atoi(v) != 0; return 1; }
    return 0;
}

/* ---- Cache Helpers ---- */
static void get_cache_dir(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s/cache", g_cfg.data_dir);
}

int catalog_cache_lookup(const char *pkg_id, uint64_t size_bytes, int64_t mtime, PkgMeta *out) {
    if (!pkg_id || !pkg_id[0] || !out) return -1;
    char path[640];
    snprintf(path, sizeof(path), "%s/cache/%s.meta", g_cfg.data_dir, pkg_id);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    char magic[4];
    PkgMeta cached;
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, CACHE_MAGIC, 4) != 0 ||
        fread(&cached, 1, sizeof(cached), f) != sizeof(cached)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    if (cached.size_bytes != size_bytes || cached.mtime != mtime) {
        return -1;
    }
    *out = cached;
    return 0;
}

void catalog_cache_store(const PkgMeta *meta) {
    if (!meta || !meta->id[0]) return;
    char dir[600];
    get_cache_dir(dir, sizeof(dir));
    mkdir_p(dir);

    char path[640];
    snprintf(path, sizeof(path), "%s/%s.meta", dir, meta->id);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(CACHE_MAGIC, 1, 4, f);
    fwrite(meta, 1, sizeof(*meta), f);
    fclose(f);
}

void catalog_cache_save_icon(const char *pkg_id, const uint8_t *data, size_t len) {
    if (!pkg_id || !pkg_id[0] || !data || len == 0) return;
    char dir[600];
    get_cache_dir(dir, sizeof(dir));
    mkdir_p(dir);

    char path[640];
    snprintf(path, sizeof(path), "%s/%s.icon", dir, pkg_id);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(data, 1, len, f);
    fclose(f);
}

int catalog_cache_read_icon(const char *pkg_id, uint8_t **out_data, size_t *out_len) {
    if (!pkg_id || !pkg_id[0] || !out_data || !out_len) return -1;
    *out_data = NULL;
    *out_len = 0;

    char path[640];
    snprintf(path, sizeof(path), "%s/cache/%s.icon", g_cfg.data_dir, pkg_id);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 8 * 1024 * 1024) {
        fclose(f);
        return -1;
    }
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out_data = buf;
    *out_len = (size_t)sz;
    return 0;
}

/* ---- Default Config & Persistence ---- */
static void set_default_config(const char *data_dir, int listen_port) {
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.data_dir, sizeof(g_cfg.data_dir), "%s",
             (data_dir && data_dir[0]) ? data_dir : "/data/localeshop");
    g_cfg.listen_port = listen_port > 0 ? listen_port : 12810;
    g_cfg.auto_discover_servers = 1;

    /* Default local/USB scan paths on PS5 */
    const char *def_dirs[] = {
        "/mnt/usb0",
        "/mnt/usb1",
        "/data/pkg"
    };
    g_cfg.local_dir_count = 3;
    for (int i = 0; i < 3; i++) {
        snprintf(g_cfg.local_dirs[i], sizeof(g_cfg.local_dirs[i]), "%s", def_dirs[i]);
    }
}

static void make_share_id(const SmbShareConfig *sh, char out[64]) {
    char key[900];
    snprintf(key, sizeof(key), "%s|%s|%s", sh->host, sh->share, sh->path);
    char hex[24];
    pkg_make_id(key, hex);
    snprintf(out, 64, "smb-%s", hex);
}

static int apply_config_json_locked(const char *json, size_t len, int *out_rescan) {
    const char *end = json + len;
    const char *obj = skip_ws(json, end);
    if (obj >= end || *obj != '{') return -1;
    const char *obj_end = find_matching(obj, end, '{', '}');
    if (!obj_end) return -1;

    int changed = 0;

    int bval = 0;
    if (json_obj_get_bool(obj, obj_end + 1, "auto_discover_servers", &bval)) {
        if (g_cfg.auto_discover_servers != bval) {
            g_cfg.auto_discover_servers = bval;
            changed = 1;
        }
    }

    char sbuf[512];
    if (json_obj_get_str(obj, obj_end + 1, "stream_host_override", sbuf, sizeof(sbuf))) {
        snprintf(g_cfg.stream_host_override, sizeof(g_cfg.stream_host_override), "%s", sbuf);
    }

    /* Parse local_dirs (or legacy "directories") array */
    const char *dirs_val = json_find_key_val(obj, obj_end + 1, "local_dirs");
    if (!dirs_val) dirs_val = json_find_key_val(obj, obj_end + 1, "directories");
    if (dirs_val && *dirs_val == '[') {
        const char *arr_end = find_matching(dirs_val, obj_end + 1, '[', ']');
        if (arr_end) {
            int new_cnt = 0;
            const char *p = dirs_val + 1;
            while (p < arr_end && new_cnt < MAX_LOCAL_DIRS) {
                p = skip_ws(p, arr_end);
                if (p >= arr_end) break;
                if (*p == '"') {
                    char dir_s[512];
                    if (json_parse_string_at(p, arr_end, dir_s, sizeof(dir_s), &p) && dir_s[0]) {
                        snprintf(g_cfg.local_dirs[new_cnt++], sizeof(g_cfg.local_dirs[0]), "%s", dir_s);
                    }
                } else {
                    p++;
                }
            }
            g_cfg.local_dir_count = new_cnt;
            changed = 1;
        }
    }

    /* Parse smb_shares array */
    const char *smb_val = json_find_key_val(obj, obj_end + 1, "smb_shares");
    if (smb_val && *smb_val == '[') {
        const char *arr_end = find_matching(smb_val, obj_end + 1, '[', ']');
        if (arr_end) {
            int new_cnt = 0;
            const char *p = smb_val + 1;
            while (p < arr_end && new_cnt < MAX_SMB_SHARES) {
                while (p < arr_end && *p != '{') p++;
                if (p >= arr_end) break;
                const char *item_end = find_matching(p, arr_end, '{', '}');
                if (!item_end) break;

                SmbShareConfig sh;
                memset(&sh, 0, sizeof(sh));
                sh.enabled = 1;
                json_obj_get_str(p, item_end + 1, "id", sh.id, sizeof(sh.id));
                json_obj_get_str(p, item_end + 1, "name", sh.name, sizeof(sh.name));
                json_obj_get_str(p, item_end + 1, "host", sh.host, sizeof(sh.host));
                json_obj_get_str(p, item_end + 1, "share", sh.share, sizeof(sh.share));
                json_obj_get_str(p, item_end + 1, "path", sh.path, sizeof(sh.path));
                json_obj_get_str(p, item_end + 1, "user", sh.user, sizeof(sh.user));
                json_obj_get_str(p, item_end + 1, "password", sh.password, sizeof(sh.password));
                json_obj_get_str(p, item_end + 1, "domain", sh.domain, sizeof(sh.domain));
                json_obj_get_bool(p, item_end + 1, "enabled", &sh.enabled);

                if (sh.host[0] && sh.share[0]) {
                    char norm_share[128], norm_path[512];
                    smb_normalize_share_and_path(sh.share, sh.path, norm_share, sizeof(norm_share), norm_path, sizeof(norm_path));
                    snprintf(sh.share, sizeof(sh.share), "%s", norm_share);
                    snprintf(sh.path, sizeof(sh.path), "%s", norm_path);
                    if (!sh.id[0]) make_share_id(&sh, sh.id);
                    if (!sh.name[0]) {
                        if (sh.path[0]) snprintf(sh.name, sizeof(sh.name), "%s/%s/%s", sh.host, sh.share, sh.path);
                        else snprintf(sh.name, sizeof(sh.name), "%s/%s", sh.host, sh.share);
                    }
                    g_cfg.smb_shares[new_cnt++] = sh;
                }
                p = item_end + 1;
            }
            g_cfg.smb_share_count = new_cnt;
            changed = 1;
        }
    }

    /* Parse remote_servers array */
    const char *rem_val = json_find_key_val(obj, obj_end + 1, "remote_servers");
    if (rem_val && *rem_val == '[') {
        const char *arr_end = find_matching(rem_val, obj_end + 1, '[', ']');
        if (arr_end) {
            int new_cnt = 0;
            const char *p = rem_val + 1;
            while (p < arr_end && new_cnt < MAX_REMOTE_SERVERS) {
                while (p < arr_end && *p != '{') p++;
                if (p >= arr_end) break;
                const char *item_end = find_matching(p, arr_end, '{', '}');
                if (!item_end) break;

                RemoteServerConfig rs;
                memset(&rs, 0, sizeof(rs));
                rs.enabled = 1;
                json_obj_get_str(p, item_end + 1, "url", rs.url, sizeof(rs.url));
                json_obj_get_str(p, item_end + 1, "name", rs.name, sizeof(rs.name));
                json_obj_get_bool(p, item_end + 1, "enabled", &rs.enabled);
                json_obj_get_bool(p, item_end + 1, "auto_discovered", &rs.auto_discovered);

                /* Strip trailing slash from URL */
                size_t ulen = strlen(rs.url);
                while (ulen > 0 && rs.url[ulen - 1] == '/') rs.url[--ulen] = '\0';

                if (rs.url[0]) {
                    if (!rs.name[0]) snprintf(rs.name, sizeof(rs.name), "%s", rs.url);
                    g_cfg.remote_servers[new_cnt++] = rs;
                }
                p = item_end + 1;
            }
            g_cfg.remote_server_count = new_cnt;
            changed = 1;
        }
    }

    if (out_rescan) *out_rescan = changed;
    return 0;
}

static char *serialize_config_locked(int include_passwords) {
    char lan_ip[64];
    discovery_detect_local_ip(lan_ip, sizeof(lan_ip));

    StrBuf sb;
    sb_init(&sb, 2048);
    sb_append(&sb, "{");
    sb_append(&sb, "\"mode\":\"ps5-standalone\",\"version\":\"" LOCALESHOP_VERSION "\",");
    sb_appendf(&sb, "\"listen_port\":%d,", g_cfg.listen_port);
    sb_append(&sb, "\"detected_lan_ip\":");
    sb_append_json_str(&sb, lan_ip);
    sb_appendf(&sb, ",\"auto_discover_servers\":%s,", g_cfg.auto_discover_servers ? "true" : "false");
    sb_append(&sb, "\"stream_host_override\":");
    sb_append_json_str(&sb, g_cfg.stream_host_override);

    sb_append(&sb, ",\"local_dirs\":[");
    for (int i = 0; i < g_cfg.local_dir_count; i++) {
        if (i > 0) sb_append(&sb, ",");
        sb_append_json_str(&sb, g_cfg.local_dirs[i]);
    }
    sb_append(&sb, "],\"smb_shares\":[");
    for (int i = 0; i < g_cfg.smb_share_count; i++) {
        const SmbShareConfig *sh = &g_cfg.smb_shares[i];
        if (i > 0) sb_append(&sb, ",");
        sb_append(&sb, "{\"id\":"); sb_append_json_str(&sb, sh->id);
        sb_append(&sb, ",\"name\":"); sb_append_json_str(&sb, sh->name);
        sb_append(&sb, ",\"host\":"); sb_append_json_str(&sb, sh->host);
        sb_append(&sb, ",\"share\":"); sb_append_json_str(&sb, sh->share);
        sb_append(&sb, ",\"path\":"); sb_append_json_str(&sb, sh->path);
        sb_append(&sb, ",\"user\":"); sb_append_json_str(&sb, sh->user);
        sb_append(&sb, ",\"password\":"); sb_append_json_str(&sb, include_passwords ? sh->password : sh->password);
        sb_append(&sb, ",\"domain\":"); sb_append_json_str(&sb, sh->domain);
        sb_appendf(&sb, ",\"enabled\":%s,\"last_pkg_count\":%d,\"last_error\":",
                   sh->enabled ? "true" : "false", sh->last_pkg_count);
        sb_append_json_str(&sb, sh->last_error);
        sb_append(&sb, "}");
    }
    sb_append(&sb, "],\"remote_servers\":[");
    for (int i = 0; i < g_cfg.remote_server_count; i++) {
        const RemoteServerConfig *rs = &g_cfg.remote_servers[i];
        if (i > 0) sb_append(&sb, ",");
        sb_append(&sb, "{\"url\":"); sb_append_json_str(&sb, rs->url);
        sb_append(&sb, ",\"name\":"); sb_append_json_str(&sb, rs->name);
        sb_appendf(&sb, ",\"enabled\":%s,\"auto_discovered\":%s,\"pkg_count\":%d,\"online\":%s}",
                   rs->enabled ? "true" : "false",
                   rs->auto_discovered ? "true" : "false",
                   rs->pkg_count,
                   rs->online ? "true" : "false");
    }
    sb_append(&sb, "]}");
    return sb.data;
}

int catalog_save_config(void) {
    pthread_mutex_lock(&g_cat_mtx);
    mkdir_p(g_cfg.data_dir);
    char *json = serialize_config_locked(1);
    char path[600];
    snprintf(path, sizeof(path), "%s/config.json", g_cfg.data_dir);
    pthread_mutex_unlock(&g_cat_mtx);

    if (!json) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) {
        free(json);
        return -1;
    }
    fwrite(json, 1, strlen(json), f);
    fclose(f);
    free(json);
    return 0;
}

int catalog_load_config(void) {
    char path[600];
    pthread_mutex_lock(&g_cat_mtx);
    snprintf(path, sizeof(path), "%s/config.json", g_cfg.data_dir);
    pthread_mutex_unlock(&g_cat_mtx);

    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        return -1;
    }
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return -1;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);

    pthread_mutex_lock(&g_cat_mtx);
    int rc = apply_config_json_locked(buf, n, NULL);
    pthread_mutex_unlock(&g_cat_mtx);

    free(buf);
    return rc;
}

int catalog_init(const char *data_dir, int listen_port) {
    pthread_mutex_lock(&g_cat_mtx);
    set_default_config(data_dir, listen_port);
    mkdir_p(g_cfg.data_dir);
    char cdir[600];
    get_cache_dir(cdir, sizeof(cdir));
    mkdir_p(cdir);
    pthread_mutex_unlock(&g_cat_mtx);

    smb_client_init();
    catalog_load_config();
    return 0;
}

void catalog_get_config(DaemonConfig *out) {
    if (!out) return;
    pthread_mutex_lock(&g_cat_mtx);
    *out = g_cfg;
    pthread_mutex_unlock(&g_cat_mtx);
}

int catalog_update_config_from_json(const char *json_body, int *out_rescan_needed) {
    if (!json_body) return -1;
    pthread_mutex_lock(&g_cat_mtx);
    int rc = apply_config_json_locked(json_body, strlen(json_body), out_rescan_needed);
    pthread_mutex_unlock(&g_cat_mtx);
    if (rc == 0) {
        catalog_save_config();
    }
    return rc;
}

/* ---- Local / USB Recursive Directory Scanner ---- */
typedef struct {
    PkgMeta *items;
    int count;
    int cap;
} ScanCollector;

static void collector_add(ScanCollector *col, const PkgMeta *m) {
    if (!col || !m) return;
    /* Deduplicate by pkg_id */
    for (int i = 0; i < col->count; i++) {
        if (strcmp(col->items[i].id, m->id) == 0) return;
    }
    if (col->count >= col->cap) {
        int new_cap = col->cap ? col->cap * 2 : 64;
        PkgMeta *tmp = (PkgMeta *)realloc(col->items, (size_t)new_cap * sizeof(PkgMeta));
        if (!tmp) return;
        col->items = tmp;
        col->cap = new_cap;
    }
    col->items[col->count++] = *m;
}

static int has_pkg_ext(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return 0;
    return tolower((unsigned char)name[len - 4]) == '.' &&
           tolower((unsigned char)name[len - 3]) == 'p' &&
           tolower((unsigned char)name[len - 2]) == 'k' &&
           tolower((unsigned char)name[len - 1]) == 'g';
}

static void scan_local_dir_recursive(ScanCollector *col, const char *dir_path, const char *label, int depth) {
    if (depth > MAX_LOCAL_SCAN_DEPTH) return;
    DIR *d = opendir(dir_path);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

        char full[1024];
        size_t dlen = strlen(dir_path);
        if (dlen > 0 && dir_path[dlen - 1] == '/') {
            snprintf(full, sizeof(full), "%s%s", dir_path, ent->d_name);
        } else {
            snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        }

        struct stat st;
        if (stat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            scan_local_dir_recursive(col, full, label, depth + 1);
        } else if (S_ISREG(st.st_mode) && has_pkg_ext(ent->d_name)) {
            PkgMeta meta;
            if (pkg_parse_local_file(full, label, &meta) == 0) {
                collector_add(col, &meta);
            }
        }
    }
    closedir(d);
}

static void smb_on_pkg_cb(const PkgMeta *meta, void *user_ctx) {
    ScanCollector *col = (ScanCollector *)user_ctx;
    catalog_cache_store(meta);
    collector_add(col, meta);
}

static int smb_cache_lookup_cb(const char *pkg_id, uint64_t size_bytes, int64_t mtime, PkgMeta *out, void *user_ctx) {
    (void)user_ctx;
    return catalog_cache_lookup(pkg_id, size_bytes, mtime, out);
}

static void smb_on_icon_cb(const char *pkg_id, const uint8_t *data, size_t len, void *user_ctx) {
    (void)user_ctx;
    catalog_cache_save_icon(pkg_id, data, len);
}

static int cmp_pkg_title(const void *a, const void *b) {
    const PkgMeta *pa = (const PkgMeta *)a;
    const PkgMeta *pb = (const PkgMeta *)b;
    return strcasecmp(pa->title, pb->title);
}

static const char *derive_local_label(const char *dir) {
    if (strncmp(dir, "/mnt/usb0", 9) == 0) return "USB0";
    if (strncmp(dir, "/mnt/usb1", 9) == 0) return "USB1";
    if (strncmp(dir, "/mnt/usb", 8) == 0) return "USB";
    return "Local";
}

int catalog_rescan(int *out_count) {
    DaemonConfig *snap = (DaemonConfig *)calloc(1, sizeof(DaemonConfig));
    if (!snap) return -1;

    pthread_mutex_lock(&g_cat_mtx);
    if (g_rescanning) {
        int cur = g_item_count;
        pthread_mutex_unlock(&g_cat_mtx);
        free(snap);
        if (out_count) *out_count = cur;
        return 0;
    }
    g_rescanning = 1;
    *snap = g_cfg;
    pthread_mutex_unlock(&g_cat_mtx);

    ScanCollector col;
    memset(&col, 0, sizeof(col));

    /* 1. Scan Local / USB directories */
    for (int i = 0; i < snap->local_dir_count; i++) {
        if (!snap->local_dirs[i][0]) continue;
        scan_local_dir_recursive(&col, snap->local_dirs[i], derive_local_label(snap->local_dirs[i]), 0);
    }

    /* 2. Scan enabled SMB2/SMB3 shares */
    for (int i = 0; i < snap->smb_share_count; i++) {
        snap->smb_shares[i].last_pkg_count = 0;
        snap->smb_shares[i].last_error[0] = '\0';
        if (!snap->smb_shares[i].enabled) continue;
        smb_scan_share(
            &snap->smb_shares[i],
            smb_on_pkg_cb,
            smb_cache_lookup_cb,
            smb_on_icon_cb,
            &col,
            &snap->smb_shares[i].last_pkg_count,
            snap->smb_shares[i].last_error,
            sizeof(snap->smb_shares[i].last_error)
        );
    }

    /* 3. Optional LAN Server Auto-Discovery (merge newly discovered servers if enabled) */
    if (snap->auto_discover_servers) {
        RemoteServerConfig *found = (RemoteServerConfig *)calloc(MAX_REMOTE_SERVERS, sizeof(RemoteServerConfig));
        int nfound = found ? discovery_scan_lan(found, MAX_REMOTE_SERVERS, 900) : 0;
        for (int i = 0; i < nfound; i++) {
            int exists = 0;
            for (int j = 0; j < snap->remote_server_count; j++) {
                if (strcmp(snap->remote_servers[j].url, found[i].url) == 0) {
                    snap->remote_servers[j].online = 1;
                    snap->remote_servers[j].pkg_count = found[i].pkg_count;
                    exists = 1;
                    break;
                }
            }
            if (!exists && snap->remote_server_count < MAX_REMOTE_SERVERS) {
                snap->remote_servers[snap->remote_server_count++] = found[i];
            }
        }
        free(found);
    }

    /* 4. Aggregate enabled remote LocaLeShop servers */
    for (int i = 0; i < snap->remote_server_count; i++) {
        if (!snap->remote_servers[i].enabled) continue;
        PkgMeta *ritems = NULL;
        int rcount = 0;
        if (discovery_fetch_remote_catalog(
                snap->remote_servers[i].url,
                snap->remote_servers[i].name,
                &ritems,
                &rcount) == 0) {
            snap->remote_servers[i].online = 1;
            snap->remote_servers[i].pkg_count = rcount;
            for (int k = 0; k < rcount; k++) {
                collector_add(&col, &ritems[k]);
            }
            free(ritems);
        } else {
            snap->remote_servers[i].online = 0;
        }
    }

    if (col.count > 1) {
        qsort(col.items, (size_t)col.count, sizeof(PkgMeta), cmp_pkg_title);
    }

    pthread_mutex_lock(&g_cat_mtx);
    free(g_items);
    g_items = col.items;
    g_item_count = col.count;
    g_last_scan_sec = (int64_t)time(NULL);
    /* Update discovered/online server statuses & SMB scan diagnostics back into live config */
    for (int i = 0; i < g_cfg.smb_share_count && i < snap->smb_share_count; i++) {
        if (strcmp(g_cfg.smb_shares[i].id, snap->smb_shares[i].id) == 0) {
            g_cfg.smb_shares[i].last_pkg_count = snap->smb_shares[i].last_pkg_count;
            snprintf(g_cfg.smb_shares[i].last_error, sizeof(g_cfg.smb_shares[i].last_error),
                     "%s", snap->smb_shares[i].last_error);
        }
    }
    g_cfg.remote_server_count = snap->remote_server_count;
    for (int i = 0; i < snap->remote_server_count; i++) {
        g_cfg.remote_servers[i] = snap->remote_servers[i];
    }
    g_rescanning = 0;
    pthread_mutex_unlock(&g_cat_mtx);

    free(snap);
    if (out_count) *out_count = col.count;
    printf("[catalog] Scan complete: %d packages indexed\n", col.count);
    return 0;
}

int catalog_discover_servers(int timeout_ms, char **out_json) {
    RemoteServerConfig found[MAX_REMOTE_SERVERS];
    int nfound = discovery_scan_lan(found, MAX_REMOTE_SERVERS, timeout_ms > 0 ? timeout_ms : 1500);

    /* Merge discovered servers into config (preserving disabled state if already known) */
    pthread_mutex_lock(&g_cat_mtx);
    for (int i = 0; i < nfound; i++) {
        int matched = 0;
        for (int j = 0; j < g_cfg.remote_server_count; j++) {
            if (strcmp(g_cfg.remote_servers[j].url, found[i].url) == 0) {
                g_cfg.remote_servers[j].online = 1;
                g_cfg.remote_servers[j].pkg_count = found[i].pkg_count;
                if (found[i].name[0]) {
                    snprintf(g_cfg.remote_servers[j].name, sizeof(g_cfg.remote_servers[j].name), "%s", found[i].name);
                }
                matched = 1;
                break;
            }
        }
        if (!matched && g_cfg.remote_server_count < MAX_REMOTE_SERVERS) {
            g_cfg.remote_servers[g_cfg.remote_server_count++] = found[i];
        }
    }
    pthread_mutex_unlock(&g_cat_mtx);
    if (nfound > 0) {
        catalog_save_config();
    }

    if (out_json) {
        StrBuf sb;
        sb_init(&sb, 1024);
        sb_appendf(&sb, "{\"ok\":true,\"count\":%d,\"servers\":[", nfound);
        for (int i = 0; i < nfound; i++) {
            if (i > 0) sb_append(&sb, ",");
            sb_append(&sb, "{\"url\":"); sb_append_json_str(&sb, found[i].url);
            sb_append(&sb, ",\"name\":"); sb_append_json_str(&sb, found[i].name);
            sb_appendf(&sb, ",\"pkg_count\":%d,\"online\":true,\"auto_discovered\":true}", found[i].pkg_count);
        }
        sb_append(&sb, "]}");
        *out_json = sb.data;
    }
    return nfound;
}

int catalog_find_pkg(const char *pkg_id, PkgMeta *out) {
    if (!pkg_id || !out) return -1;
    pthread_mutex_lock(&g_cat_mtx);
    for (int i = 0; i < g_item_count; i++) {
        if (strcmp(g_items[i].id, pkg_id) == 0) {
            *out = g_items[i];
            pthread_mutex_unlock(&g_cat_mtx);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_cat_mtx);
    return -1;
}

int catalog_find_share(const char *share_id, SmbShareConfig *out) {
    if (!share_id || !out) return -1;
    pthread_mutex_lock(&g_cat_mtx);
    for (int i = 0; i < g_cfg.smb_share_count; i++) {
        if (strcmp(g_cfg.smb_shares[i].id, share_id) == 0) {
            *out = g_cfg.smb_shares[i];
            pthread_mutex_unlock(&g_cat_mtx);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_cat_mtx);
    return -1;
}

void catalog_get_stream_base_url(char *out, size_t out_sz) {
    pthread_mutex_lock(&g_cat_mtx);
    int port = g_cfg.listen_port;
    char override_host[128];
    snprintf(override_host, sizeof(override_host), "%s", g_cfg.stream_host_override);
    pthread_mutex_unlock(&g_cat_mtx);

    if (override_host[0]) {
        snprintf(out, out_sz, "http://%s:%d", override_host, port);
    } else {
        snprintf(out, out_sz, "http://127.0.0.1:%d", port);
    }
}

char *catalog_build_catalog_json(const char *request_host) {
    char lan_ip[64];
    discovery_detect_local_ip(lan_ip, sizeof(lan_ip));

    char stream_base[256];
    catalog_get_stream_base_url(stream_base, sizeof(stream_base));

    /* Snapshot items + config under lock so IPC installed checks don't hold g_cat_mtx */
    pthread_mutex_lock(&g_cat_mtx);
    int port = g_cfg.listen_port;
    int64_t last_scan = g_last_scan_sec;
    int count = g_item_count;
    CatalogInstalledCheckFn check_fn = g_installed_check_fn;
    PkgMeta *snap = NULL;
    if (count > 0 && g_items) {
        snap = (PkgMeta *)malloc((size_t)count * sizeof(PkgMeta));
        if (snap) {
            memcpy(snap, g_items, (size_t)count * sizeof(PkgMeta));
        } else {
            count = 0;
        }
    }
    pthread_mutex_unlock(&g_cat_mtx);

    /* Query installed state per unique Title ID (fast deduplicated lookup) */
    int *installed_flags = NULL;
    if (check_fn && count > 0) {
        installed_flags = (int *)calloc((size_t)count, sizeof(int));
        if (installed_flags) {
            for (int i = 0; i < count; i++) {
                const char *tid = snap[i].title_id;
                if (!tid[0]) {
                    installed_flags[i] = -1;
                    continue;
                }
                int found_prev = -1;
                for (int j = 0; j < i; j++) {
                    if (snap[j].title_id[0] && strcasecmp(snap[j].title_id, tid) == 0) {
                        found_prev = j;
                        break;
                    }
                }
                if (found_prev >= 0) {
                    installed_flags[i] = installed_flags[found_prev];
                } else {
                    installed_flags[i] = check_fn(tid) ? 1 : 0;
                }
            }
        }
    }

    char server_label[256];
    if (request_host && request_host[0]) {
        snprintf(server_label, sizeof(server_label), "http://%s", request_host);
    } else {
        snprintf(server_label, sizeof(server_label), "http://%s:%d", lan_ip, port);
    }

    StrBuf sb;
    sb_init(&sb, (size_t)count * 540 + 1024);
    sb_append(&sb, "{\"ok\":true,\"mode\":\"ps5-standalone\",\"version\":\"" LOCALESHOP_VERSION "\",");
    sb_appendf(&sb, "\"installed_known\":%s,\"count\":%d,\"last_scan\":%lld,\"server_url\":",
               installed_flags ? "true" : "false", count, (long long)last_scan);
    sb_append_json_str(&sb, server_label);
    sb_append(&sb, ",\"items\":[");

    for (int i = 0; i < count; i++) {
        const PkgMeta *m = &snap[i];
        char size_human[64];
        pkg_format_bytes(m->size_bytes, size_human, sizeof(size_human));

        char enc_name[768];
        ls_url_encode(m->filename, enc_name, sizeof(enc_name));

        char dl_path[1024];
        char stream_url[1200];
        char icon_url[1024];
        char banner_url[1024];

        if (m->source_type == PKG_SRC_REMOTE_SERVER) {
            snprintf(dl_path, sizeof(dl_path), "%s", m->remote_stream_url);
            snprintf(stream_url, sizeof(stream_url), "%s", m->remote_stream_url);
            snprintf(icon_url, sizeof(icon_url), "%s", m->has_icon ? m->remote_icon_url : "");
            snprintf(banner_url, sizeof(banner_url), "%s", m->has_banner ? m->remote_banner_url : "");
        } else {
            snprintf(dl_path, sizeof(dl_path), "/pkg/%s/%s", m->id, enc_name);
            snprintf(stream_url, sizeof(stream_url), "%s/pkg/%s/%s", stream_base, m->id, enc_name);
            if (m->has_icon) snprintf(icon_url, sizeof(icon_url), "/api/icon/%s", m->id);
            else icon_url[0] = '\0';
            if (m->has_banner) snprintf(banner_url, sizeof(banner_url), "/api/banner/%s", m->id);
            else banner_url[0] = '\0';
        }

        const char *ver = m->app_version[0] ? m->app_version : m->version;
        const char *src_kind = (m->source_type == PKG_SRC_SMB) ? "smb"
                             : (m->source_type == PKG_SRC_REMOTE_SERVER) ? "server" : "local";

        const char *inst_json = "null";
        if (installed_flags) {
            if (installed_flags[i] == 1) inst_json = "true";
            else if (installed_flags[i] == 0) inst_json = "false";
        }

        if (i > 0) sb_append(&sb, ",");
        sb_append(&sb, "{\"id\":"); sb_append_json_str(&sb, m->id);
        sb_append(&sb, ",\"filename\":"); sb_append_json_str(&sb, m->filename);
        sb_appendf(&sb, ",\"size_bytes\":%llu", (unsigned long long)m->size_bytes);
        sb_append(&sb, ",\"size_human\":"); sb_append_json_str(&sb, size_human);
        sb_appendf(&sb, ",\"mtime\":%lld", (long long)m->mtime);
        sb_append(&sb, ",\"title\":"); sb_append_json_str(&sb, m->title);
        sb_append(&sb, ",\"title_id\":"); sb_append_json_str(&sb, m->title_id);
        sb_append(&sb, ",\"content_id\":"); sb_append_json_str(&sb, m->content_id);
        sb_append(&sb, ",\"version\":"); sb_append_json_str(&sb, ver);
        sb_append(&sb, ",\"app_version\":"); sb_append_json_str(&sb, m->app_version);
        sb_append(&sb, ",\"system_version\":"); sb_append_json_str(&sb, m->system_version);
        sb_append(&sb, ",\"category\":"); sb_append_json_str(&sb, m->category);
        sb_append(&sb, ",\"category_code\":"); sb_append_json_str(&sb, m->category_code);
        sb_append(&sb, ",\"platform\":"); sb_append_json_str(&sb, m->platform);
        sb_append(&sb, ",\"region\":"); sb_append_json_str(&sb, m->region);
        sb_append(&sb, ",\"source_kind\":"); sb_append_json_str(&sb, src_kind);
        sb_append(&sb, ",\"source_label\":"); sb_append_json_str(&sb, m->source_label);
        sb_appendf(&sb, ",\"installed\":%s", inst_json);
        sb_appendf(&sb, ",\"has_icon\":%s,\"has_banner\":%s",
                   m->has_icon ? "true" : "false",
                   m->has_banner ? "true" : "false");
        sb_append(&sb, ",\"icon_url\":"); sb_append_json_str(&sb, icon_url);
        sb_append(&sb, ",\"banner_url\":"); sb_append_json_str(&sb, banner_url);
        sb_append(&sb, ",\"download_path\":"); sb_append_json_str(&sb, dl_path);
        sb_append(&sb, ",\"stream_url\":"); sb_append_json_str(&sb, stream_url);
        sb_append(&sb, "}");
    }

    sb_append(&sb, "]}");
    free(installed_flags);
    free(snap);
    return sb.data;
}

char *catalog_build_config_json(void) {
    pthread_mutex_lock(&g_cat_mtx);
    char *cfg_json = serialize_config_locked(1);
    pthread_mutex_unlock(&g_cat_mtx);
    if (!cfg_json) return NULL;

    StrBuf sb;
    sb_init(&sb, strlen(cfg_json) + 64);
    sb_append(&sb, "{\"ok\":true,\"config\":");
    sb_append(&sb, cfg_json);
    sb_append(&sb, "}");
    free(cfg_json);
    return sb.data;
}

/* ---- Active Transfer Telemetry ---- */
static void prune_transfers_locked(int64_t now_ms) {
    int out = 0;
    for (int i = 0; i < g_tx_count; i++) {
        if (g_transfers[i].done && (now_ms - g_transfers[i].updated_ms) > 30000LL) {
            continue;
        }
        if (out != i) g_transfers[out] = g_transfers[i];
        out++;
    }
    g_tx_count = out;
}

void catalog_start_transfer(
    const PkgMeta *pkg,
    const char *client_ip,
    uint64_t range_start,
    uint64_t range_end,
    char out_tid[32]
) {
    int64_t now = ls_now_ms();
    pthread_mutex_lock(&g_tx_mtx);
    prune_transfers_locked(now);
    g_tx_seq++;
    snprintf(out_tid, 32, "tx-%llu", (unsigned long long)g_tx_seq);

    int slot = g_tx_count;
    if (slot >= MAX_TRANSFERS) {
        /* Overwrite oldest completed slot or slot 0 */
        slot = 0;
        for (int i = 0; i < MAX_TRANSFERS; i++) {
            if (g_transfers[i].done) { slot = i; break; }
        }
    } else {
        g_tx_count++;
    }

    ActiveTransfer *tx = &g_transfers[slot];
    memset(tx, 0, sizeof(*tx));
    snprintf(tx->transfer_id, sizeof(tx->transfer_id), "%s", out_tid);
    snprintf(tx->pkg_id, sizeof(tx->pkg_id), "%s", pkg->id);
    snprintf(tx->title, sizeof(tx->title), "%s", pkg->title);
    snprintf(tx->filename, sizeof(tx->filename), "%s", pkg->filename);
    snprintf(tx->client_ip, sizeof(tx->client_ip), "%s", client_ip ? client_ip : "127.0.0.1");
    snprintf(tx->source_label, sizeof(tx->source_label), "%s", pkg->source_label);
    tx->total_bytes = pkg->size_bytes;
    tx->range_start = range_start;
    tx->range_end = range_end;
    tx->started_ms = now;
    tx->updated_ms = now;
    tx->done = 0;
    pthread_mutex_unlock(&g_tx_mtx);
}

void catalog_update_transfer(const char *tid, uint64_t sent_delta) {
    if (!tid || !tid[0]) return;
    int64_t now = ls_now_ms();
    pthread_mutex_lock(&g_tx_mtx);
    for (int i = 0; i < g_tx_count; i++) {
        if (strcmp(g_transfers[i].transfer_id, tid) == 0) {
            g_transfers[i].bytes_sent += sent_delta;
            g_transfers[i].updated_ms = now;
            break;
        }
    }
    pthread_mutex_unlock(&g_tx_mtx);
}

void catalog_finish_transfer(const char *tid) {
    if (!tid || !tid[0]) return;
    int64_t now = ls_now_ms();
    pthread_mutex_lock(&g_tx_mtx);
    for (int i = 0; i < g_tx_count; i++) {
        if (strcmp(g_transfers[i].transfer_id, tid) == 0) {
            g_transfers[i].done = 1;
            g_transfers[i].updated_ms = now;
            break;
        }
    }
    pthread_mutex_unlock(&g_tx_mtx);
}

char *catalog_build_transfers_json(void) {
    int64_t now = ls_now_ms();
    pthread_mutex_lock(&g_tx_mtx);
    prune_transfers_locked(now);

    StrBuf sb;
    sb_init(&sb, 1024);
    sb_append(&sb, "{\"ok\":true,\"transfers\":[");
    for (int i = 0; i < g_tx_count; i++) {
        const ActiveTransfer *t = &g_transfers[i];
        double elapsed = (double)(t->updated_ms - t->started_ms) / 1000.0;
        if (elapsed < 0.001) elapsed = 0.001;
        double speed_mbps = ((double)t->bytes_sent / elapsed) / (1024.0 * 1024.0);
        uint64_t expected = (t->range_end >= t->range_start) ? (t->range_end - t->range_start + 1) : 1;
        double pct = ((double)t->bytes_sent / (double)expected) * 100.0;
        if (pct > 100.0) pct = 100.0;

        char sent_human[64];
        pkg_format_bytes(t->bytes_sent, sent_human, sizeof(sent_human));

        if (i > 0) sb_append(&sb, ",");
        sb_append(&sb, "{\"transfer_id\":"); sb_append_json_str(&sb, t->transfer_id);
        sb_append(&sb, ",\"pkg_id\":"); sb_append_json_str(&sb, t->pkg_id);
        sb_append(&sb, ",\"title\":"); sb_append_json_str(&sb, t->title);
        sb_append(&sb, ",\"filename\":"); sb_append_json_str(&sb, t->filename);
        sb_append(&sb, ",\"client_ip\":"); sb_append_json_str(&sb, t->source_label[0] ? t->source_label : t->client_ip);
        sb_appendf(&sb, ",\"total_bytes\":%llu,\"range_start\":%llu,\"range_end\":%llu,\"bytes_sent\":%llu",
                   (unsigned long long)t->total_bytes,
                   (unsigned long long)t->range_start,
                   (unsigned long long)t->range_end,
                   (unsigned long long)t->bytes_sent);
        sb_append(&sb, ",\"bytes_sent_human\":"); sb_append_json_str(&sb, sent_human);
        sb_appendf(&sb, ",\"expected_bytes\":%llu,\"speed_mbps\":%.2f,\"progress_pct\":%.1f,\"done\":%s,\"updated_at\":%.3f}",
                   (unsigned long long)expected, speed_mbps, pct,
                   t->done ? "true" : "false", (double)t->updated_ms / 1000.0);
    }
    sb_append(&sb, "]}");
    pthread_mutex_unlock(&g_tx_mtx);
    return sb.data;
}
