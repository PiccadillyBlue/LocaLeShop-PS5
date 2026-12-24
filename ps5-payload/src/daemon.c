/*
 * LocaLeShop-PS5 v2.0 — All-in-One Standalone PS5 eShop, SMB->HTTP Range Bridge & Installer Daemon.
 *
 * Listens on TCP 0.0.0.0:12810 (multi-threaded) and provides:
 *
 *   Standalone eShop UI & Streaming Bridge:
 *     GET  /                    -> Embedded WebKit eShop UI (PC, phone, & PS5 TV mode)
 *     GET  /styles.css, /app.js -> Embedded UI assets
 *     GET  /api/catalog         -> Unified catalog (Local/USB + SMB2/3 + Optional LAN Servers)
 *     GET  /api/config          -> Current standalone config (SMB shares, local dirs, remote servers)
 *     POST /api/config          -> Save config to /data/localeshop/config.json & rescan
 *     POST /api/rescan          -> Rescan Local/USB, SMB shares, and remote LAN servers
 *     POST /api/smb/test        -> Test SMB2/3 share connectivity & credentials
 *     POST /api/servers/discover-> Broadcast UDP LAN discovery for optional LocaLeShop servers
 *     GET  /api/transfers       -> Live streaming speed & progress telemetry
 *     GET  /api/ps5/status      -> Local installer status (for unified Web UI)
 *     POST /api/ps5/install     -> Queue package by pkg_id directly via libSceAppInstUtil
 *     GET  /api/icon/<id>       -> Cached/extracted icon0.png artwork
 *     GET  /api/banner/<id>     -> On-demand pic1.png / PS5 pic0.png artwork
 *     HEAD/GET /pkg/<id>/<name> -> Full HTTP/1.1 206 Partial Content Range streaming (Local & SMB)
 *
 *   Backwards-Compatible v1.x Daemon Control API (for optional PC/NAS server.py):
 *     GET  /health              -> Daemon health & capabilities
 *     GET  /status              -> Current / last install task state & return code
 *     POST /install             -> Direct URL install via sceAppInstUtilInstallByPackage
 *     POST /install-tile        -> Install/update PS5 Media-tab deeplink tile (LCLS00001)
 *     POST /open-ui             -> Launch PS5 Web Browser to URL
 *     POST /shutdown            -> Cleanly exit daemon so a newer ELF can be pushed
 */

#include "appinst.h"
#include "catalog.h"
#include "discovery.h"
#include "pkg_parser.h"
#include "smb_client.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define DAEMON_PORT         12810
#define REQ_BUF_SIZE        65536
#define LOCAL_STREAM_CHUNK  (512 * 1024)
#define MAX_ACTIVE_CONNS    24
#define WORKER_STACK_SIZE   (512 * 1024)

#ifndef LOCALESHOP_URL
#define LOCALESHOP_URL ""
#endif

/* Embedded Web UI assets from icon_embed.S */
extern const unsigned char localeshop_web_index_data[];
extern const unsigned char localeshop_web_index_end[];
extern const unsigned char localeshop_web_app_data[];
extern const unsigned char localeshop_web_app_end[];
extern const unsigned char localeshop_web_styles_data[];
extern const unsigned char localeshop_web_styles_end[];

static volatile int g_running = 1;
static int g_listen_fd = -1;

static pthread_mutex_t g_conn_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_active_conns = 0;

static pthread_mutex_t g_state_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_busy = 0;
static char g_state_str[32] = "idle";
static char g_last_url[1024] = "";
static char g_last_title[256] = "";
static char g_last_content_id[CONTENTID_SIZE] = "";
static int g_last_rc = 0;

typedef struct {
    char url[1024];
    char title[256];
    char content_id[CONTENTID_SIZE];
    char icon_url[1024];
} InstallJob;

typedef struct {
    int cfd;
    char client_ip[64];
} ClientConn;

/* ---- HTTP Utilities ---- */
static const char *strcasestr_local(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return haystack;
    for (; *haystack; haystack++) {
        size_t i = 0;
        while (i < nlen && tolower((unsigned char)haystack[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return haystack;
    }
    return NULL;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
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

static ssize_t recv_full_http_request(int cfd, char *buf, size_t buf_sz) {
    struct timeval tv;
    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    size_t total = 0;
    size_t expected_total = 0;
    int headers_done = 0;

    while (total + 1 < buf_sz) {
        ssize_t n = recv(cfd, buf + total, buf_sz - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';

        if (!headers_done) {
            const char *hdr_end = strstr(buf, "\r\n\r\n");
            if (hdr_end) {
                headers_done = 1;
                size_t hdr_len = (size_t)(hdr_end - buf) + 4;
                size_t content_len = 0;
                const char *cl = strcasestr_local(buf, "\r\nContent-Length:");
                if (cl && cl < hdr_end) {
                    cl += strlen("\r\nContent-Length:");
                    while (*cl == ' ' || *cl == '\t') cl++;
                    long parsed = strtol(cl, NULL, 10);
                    if (parsed > 0) content_len = (size_t)parsed;
                }
                expected_total = hdr_len + content_len;
                if (expected_total >= buf_sz) expected_total = buf_sz - 1;
            }
        }
        if (headers_done && total >= expected_total) break;
    }
    return (ssize_t)total;
}

static int get_http_header(const char *req, const char *hdr_end, const char *name, char *out, size_t out_sz) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\r\n%s:", name);
    const char *p = strcasestr_local(req, pat);
    if (!p || p >= hdr_end) {
        out[0] = '\0';
        return 0;
    }
    p += strlen(pat);
    while (p < hdr_end && (*p == ' ' || *p == '\t')) p++;
    const char *eol = strstr(p, "\r\n");
    if (!eol || eol > hdr_end) eol = hdr_end;
    size_t len = (size_t)(eol - p);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 1;
}

static int json_get_string(const char *json, const char *key, char *out, size_t out_sz) {
    char pattern[128];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (!p) {
        out[0] = '\0';
        return 0;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') {
        out[0] = '\0';
        return 0;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') {
        out[0] = '\0';
        return 0;
    }
    p++;

    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': out[i++] = '\n'; break;
                case 'r': out[i++] = '\r'; break;
                case 't': out[i++] = '\t'; break;
                default:  out[i++] = *p;   break;
            }
        } else {
            out[i++] = *p;
        }
        p++;
    }
    out[i] = '\0';
    return 1;
}

static void send_http_bytes(
    int fd,
    int status_code,
    const char *status_text,
    const char *content_type,
    const char *cache_control,
    const void *body,
    size_t body_len,
    int head_only
) {
    char header[768];
    const char *cc = cache_control ? cache_control : "no-store, no-cache, must-revalidate, max-age=0";
    int hlen = snprintf(
        header,
        sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: %s\r\n"
        "Pragma: no-cache\r\n"
        "Expires: 0\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "\r\n",
        status_code,
        status_text,
        content_type,
        body_len,
        cc
    );
    if (hlen > 0) send_all(fd, header, (size_t)hlen);
    if (!head_only && body && body_len > 0) {
        send_all(fd, body, body_len);
    }
}

static void send_http_json(int fd, int status_code, const char *status_text, const char *body, int head_only) {
    send_http_bytes(fd, status_code, status_text, "application/json; charset=utf-8",
                    "no-store", body, strlen(body), head_only);
}

/* Parse HTTP `Range: bytes=start-end` header. Returns 0 on valid range, -1 on invalid. */
static int parse_range_header(const char *hdr, uint64_t file_size, uint64_t *out_start, uint64_t *out_end) {
    if (!hdr || strncmp(hdr, "bytes=", 6) != 0 || file_size == 0) return -1;
    const char *p = hdr + 6;
    const char *dash = strchr(p, '-');
    if (!dash) return -1;

    if (dash == p) {
        /* Suffix range: bytes=-N */
        if (!isdigit((unsigned char)dash[1])) return -1;
        unsigned long long suffix = strtoull(dash + 1, NULL, 10);
        if (suffix == 0) return -1;
        *out_start = (suffix >= file_size) ? 0 : (file_size - suffix);
        *out_end = file_size - 1;
        return 0;
    }

    if (!isdigit((unsigned char)*p)) return -1;
    uint64_t start = (uint64_t)strtoull(p, NULL, 10);
    uint64_t end = file_size - 1;
    if (dash[1] != '\0') {
        if (!isdigit((unsigned char)dash[1])) return -1;
        end = (uint64_t)strtoull(dash + 1, NULL, 10);
    }
    if (start >= file_size || end < start) return -1;
    if (end >= file_size) end = file_size - 1;
    *out_start = start;
    *out_end = end;
    return 0;
}

/* ---- Install Worker ---- */
static void *install_worker(void *arg) {
    InstallJob *job = (InstallJob *)arg;
    AppInstResult res;
    memset(&res, 0, sizeof(res));

    int rc = appinst_install_url(
        job->url,
        job->title,
        job->content_id,
        job->icon_url,
        &res
    );

    pthread_mutex_lock(&g_state_mtx);
    g_last_rc = rc;
    if (res.content_id[0]) {
        strncpy(g_last_content_id, res.content_id, sizeof(g_last_content_id) - 1);
    }
    snprintf(g_state_str, sizeof(g_state_str), "%s", rc == 0 ? "ok" : "error");
    g_busy = 0;
    pthread_mutex_unlock(&g_state_mtx);

    free(job);
    return NULL;
}

static int spawn_detached_worker(void *(*fn)(void *), void *arg);

static int dispatch_install_job(
    const char *url,
    const char *title,
    const char *content_id,
    const char *icon_url,
    int remember_url,
    char *err_out,
    size_t err_sz
) {
    InstallJob *job = (InstallJob *)calloc(1, sizeof(InstallJob));
    if (!job) {
        snprintf(err_out, err_sz, "Out of memory");
        return 500;
    }
    snprintf(job->url, sizeof(job->url), "%s", url);
    snprintf(job->title, sizeof(job->title), "%s", title ? title : "");
    snprintf(job->content_id, sizeof(job->content_id), "%s", content_id ? content_id : "");
    snprintf(job->icon_url, sizeof(job->icon_url), "%s", icon_url ? icon_url : "");

    if (remember_url) {
        localeshop_save_server_url_from_uri(job->url);
    }

    pthread_mutex_lock(&g_state_mtx);
    if (g_busy) {
        pthread_mutex_unlock(&g_state_mtx);
        free(job);
        snprintf(err_out, err_sz, "Another install request is still initializing");
        return 409;
    }
    g_busy = 1;
    snprintf(g_state_str, sizeof(g_state_str), "installing");
    g_last_rc = 0;
    snprintf(g_last_url, sizeof(g_last_url), "%s", job->url);
    snprintf(g_last_title, sizeof(g_last_title), "%s", job->title);
    snprintf(g_last_content_id, sizeof(g_last_content_id), "%s", job->content_id);
    pthread_mutex_unlock(&g_state_mtx);

    if (spawn_detached_worker(install_worker, job) != 0) {
        pthread_mutex_lock(&g_state_mtx);
        g_busy = 0;
        snprintf(g_state_str, sizeof(g_state_str), "error");
        pthread_mutex_unlock(&g_state_mtx);
        free(job);
        snprintf(err_out, err_sz, "Failed to start install worker thread");
        return 500;
    }
    return 200;
}

/* ---- Local & SMB PKG Range Streaming ---- */
static void smb_progress_cb(uint64_t bytes_delta, void *ctx) {
    const char *tid = (const char *)ctx;
    catalog_update_transfer(tid, bytes_delta);
}

/* Returns 1 if connection can stay open for HTTP/1.1 keep-alive, 0 if caller should close. */
static int handle_pkg_stream(int cfd, const char *client_ip, const char *pkg_id, const char *range_hdr, int head_only, int keep_alive) {
    PkgMeta pkg;
    if (catalog_find_pkg(pkg_id, &pkg) != 0 || pkg.source_type == PKG_SRC_REMOTE_SERVER) {
        send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"PKG not found\"}", head_only);
        return 0;
    }

    uint64_t file_size = pkg.size_bytes;
    if (pkg.source_type == PKG_SRC_LOCAL) {
        struct stat st;
        if (stat(pkg.local_path, &st) != 0 || !S_ISREG(st.st_mode)) {
            send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Local PKG file missing\"}", head_only);
            return 0;
        }
        file_size = (uint64_t)st.st_size;
    }

    uint64_t start = 0;
    uint64_t end = file_size > 0 ? file_size - 1 : 0;
    int status_code = 200;

    if (range_hdr && range_hdr[0]) {
        if (parse_range_header(range_hdr, file_size, &start, &end) != 0) {
            char hdr[256];
            int hlen = snprintf(
                hdr,
                sizeof(hdr),
                "HTTP/1.1 416 Range Not Satisfiable\r\n"
                "Content-Range: bytes */%llu\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n",
                (unsigned long long)file_size
            );
            send_all(cfd, hdr, (size_t)hlen);
            return 0;
        }
        status_code = 206;
    }

    uint64_t content_length = (file_size > 0) ? (end - start + 1) : 0;
    const char *conn_hdr = keep_alive
        ? "Connection: keep-alive\r\nKeep-Alive: timeout=10, max=200\r\n"
        : "Connection: close\r\n";

    char hdr[1024];
    int hlen;
    if (status_code == 206) {
        hlen = snprintf(
            hdr,
            sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "ETag: \"%s-%llu\"\r\n"
            "Content-Length: %llu\r\n"
            "Content-Range: bytes %llu-%llu/%llu\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "%s\r\n",
            pkg.id,
            (unsigned long long)file_size,
            (unsigned long long)content_length,
            (unsigned long long)start,
            (unsigned long long)end,
            (unsigned long long)file_size,
            pkg.filename,
            conn_hdr
        );
    } else {
        hlen = snprintf(
            hdr,
            sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/octet-stream\r\n"
            "Accept-Ranges: bytes\r\n"
            "ETag: \"%s-%llu\"\r\n"
            "Content-Length: %llu\r\n"
            "Content-Disposition: attachment; filename=\"%s\"\r\n"
            "%s\r\n",
            pkg.id,
            (unsigned long long)file_size,
            (unsigned long long)content_length,
            pkg.filename,
            conn_hdr
        );
    }
    if (send_all(cfd, hdr, (size_t)hlen) != 0) {
        return 0;
    }

    if (head_only || content_length == 0) {
        return keep_alive;
    }

    /* Generous send timeout for large multi-GB streams */
    struct timeval stv;
    stv.tv_sec = 60;
    stv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    char tid[32];
    catalog_start_transfer(&pkg, client_ip, start, end, tid);

    int stream_ok = 0;
    if (pkg.source_type == PKG_SRC_SMB) {
        SmbShareConfig sh;
        if (catalog_find_share(pkg.share_id, &sh) == 0) {
            if (smb_stream_range_to_fd(
                    &sh,
                    pkg.smb_rel_path,
                    start,
                    content_length,
                    cfd,
                    smb_progress_cb,
                    tid) == 0) {
                stream_ok = 1;
            }
        }
    } else if (pkg.source_type == PKG_SRC_LOCAL) {
        int fd = open(pkg.local_path, O_RDONLY);
        if (fd >= 0) {
            uint8_t *buf = (uint8_t *)malloc(LOCAL_STREAM_CHUNK);
            if (buf) {
                uint64_t off = start;
                uint64_t rem = content_length;
                while (rem > 0) {
                    size_t want = rem < LOCAL_STREAM_CHUNK ? (size_t)rem : LOCAL_STREAM_CHUNK;
                    ssize_t n = pread(fd, buf, want, (off_t)off);
                    if (n <= 0) break;
                    if (send_all(cfd, buf, (size_t)n) != 0) break;
                    off += (uint64_t)n;
                    rem -= (uint64_t)n;
                    catalog_update_transfer(tid, (uint64_t)n);
                }
                if (rem == 0) stream_ok = 1;
                free(buf);
            }
            close(fd);
        }
    }

    catalog_finish_transfer(tid);
    return (keep_alive && stream_ok) ? 1 : 0;
}

/* ---- Artwork Serving (Icon & Banner) ---- */
static void handle_artwork(int cfd, const char *pkg_id, int is_banner, int head_only) {
    PkgMeta pkg;
    if (catalog_find_pkg(pkg_id, &pkg) != 0) {
        send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Package not found\"}", head_only);
        return;
    }

    int has = is_banner ? pkg.has_banner : pkg.has_icon;
    uint64_t offset = is_banner ? pkg.banner_offset : pkg.icon_offset;
    uint32_t size = is_banner ? pkg.banner_size : pkg.icon_size;
    if (!has || size == 0) {
        send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Artwork not available\"}", head_only);
        return;
    }

    uint8_t *blob = NULL;
    size_t blob_len = 0;

    /* Fast path: check on-disk icon cache first */
    if (!is_banner && catalog_cache_read_icon(pkg.id, &blob, &blob_len) == 0) {
        const char *ctype = (blob_len >= 3 && blob[0] == 0xFF && blob[1] == 0xD8 && blob[2] == 0xFF)
            ? "image/jpeg" : "image/png";
        send_http_bytes(cfd, 200, "OK", ctype, "public, max-age=3600", blob, blob_len, head_only);
        free(blob);
        return;
    }

    if (pkg.source_type == PKG_SRC_LOCAL) {
        int fd = open(pkg.local_path, O_RDONLY);
        if (fd >= 0) {
            blob = (uint8_t *)malloc(size);
            if (blob) {
                ssize_t n = pread(fd, blob, size, (off_t)offset);
                if (n > 0) blob_len = (size_t)n;
                else { free(blob); blob = NULL; }
            }
            close(fd);
        }
    } else if (pkg.source_type == PKG_SRC_SMB) {
        SmbShareConfig sh;
        if (catalog_find_share(pkg.share_id, &sh) == 0) {
            smb_read_slice(&sh, pkg.smb_rel_path, offset, size, &blob, &blob_len);
            if (blob && blob_len > 0 && !is_banner) {
                catalog_cache_save_icon(pkg.id, blob, blob_len);
            }
        }
    }

    if (!blob || blob_len == 0) {
        free(blob);
        send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Failed reading artwork\"}", head_only);
        return;
    }

    const char *ctype = (blob_len >= 3 && blob[0] == 0xFF && blob[1] == 0xD8 && blob[2] == 0xFF)
        ? "image/jpeg" : "image/png";
    send_http_bytes(cfd, 200, "OK", ctype, "public, max-age=3600", blob, blob_len, head_only);
    free(blob);
}

/* ---- Main Request Dispatcher (supports HTTP/1.1 Keep-Alive on /pkg/ streams) ---- */
static void handle_client(int cfd, const char *client_ip) {
    char *buf = (char *)malloc(REQ_BUF_SIZE);
    if (!buf) return;

    for (int req_num = 0; req_num < 200; req_num++) {
        ssize_t n = recv_full_http_request(cfd, buf, REQ_BUF_SIZE);
        if (n <= 0) {
            free(buf);
            return;
        }

        char method[16] = {0};
        char raw_target[512] = {0};
        char http_ver[16] = {0};
        if (sscanf(buf, "%15s %511s %15s", method, raw_target, http_ver) < 2) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Malformed HTTP request\"}", 0);
            free(buf);
            return;
        }

        /* Strip query string from path */
        char path[512];
        snprintf(path, sizeof(path), "%s", raw_target);
        char *qmark = strchr(path, '?');
        if (qmark) *qmark = '\0';

        int is_head = (strcmp(method, "HEAD") == 0);
        int is_get_or_head = (strcmp(method, "GET") == 0 || is_head);
        int is_post = (strcmp(method, "POST") == 0);

        const char *hdr_end = strstr(buf, "\r\n\r\n");
        const char *body = hdr_end ? hdr_end + 4 : "";

        char host_hdr[256] = {0};
        char range_hdr[256] = {0};
        char conn_hdr[64] = {0};
        if (hdr_end) {
            get_http_header(buf, hdr_end, "Host", host_hdr, sizeof(host_hdr));
            get_http_header(buf, hdr_end, "Range", range_hdr, sizeof(range_hdr));
            get_http_header(buf, hdr_end, "Connection", conn_hdr, sizeof(conn_hdr));
        }

        int wants_keepalive = (strncmp(http_ver, "HTTP/1.1", 8) == 0);
        if (conn_hdr[0]) {
            if (strcasestr_local(conn_hdr, "close")) wants_keepalive = 0;
            else if (strcasestr_local(conn_hdr, "keep-alive")) wants_keepalive = 1;
        }

        /* Fast-path: Raw PKG Streaming (Local/USB + SMB2/3 HTTP 206 Range Bridge) */
        if (is_get_or_head && strncmp(path, "/pkg/", 5) == 0) {
            char pkg_id[64] = {0};
            const char *p = path + 5;
            const char *sl = strchr(p, '/');
            size_t idlen = sl ? (size_t)(sl - p) : strlen(p);
            if (idlen >= sizeof(pkg_id)) idlen = sizeof(pkg_id) - 1;
            memcpy(pkg_id, p, idlen);
            pkg_id[idlen] = '\0';
            if (handle_pkg_stream(cfd, client_ip, pkg_id, range_hdr, is_head, wants_keepalive)) {
                continue; /* Reuse TCP socket for next PS5 SceAppInstUtil Range probe */
            }
            free(buf);
            return;
        }

        if (strcmp(method, "OPTIONS") == 0) {
            const char *opt =
                "HTTP/1.1 204 No Content\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, HEAD, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type, Range\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            send_all(cfd, opt, strlen(opt));
            free(buf);
            return;
        }

        /* ---- Embedded Web UI Static Routes ---- */
        if (is_get_or_head && (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)) {
            size_t sz = (size_t)(localeshop_web_index_end - localeshop_web_index_data);
            send_http_bytes(cfd, 200, "OK", "text/html; charset=utf-8",
                            "no-store, no-cache, must-revalidate, max-age=0",
                            localeshop_web_index_data, sz, is_head);
            free(buf);
            return;
        }
        if (is_get_or_head && strcmp(path, "/app.js") == 0) {
            size_t sz = (size_t)(localeshop_web_app_end - localeshop_web_app_data);
            send_http_bytes(cfd, 200, "OK", "application/javascript; charset=utf-8",
                            "no-store, no-cache, must-revalidate, max-age=0",
                            localeshop_web_app_data, sz, is_head);
            free(buf);
            return;
        }
        if (is_get_or_head && strcmp(path, "/styles.css") == 0) {
            size_t sz = (size_t)(localeshop_web_styles_end - localeshop_web_styles_data);
            send_http_bytes(cfd, 200, "OK", "text/css; charset=utf-8",
                            "no-store, no-cache, must-revalidate, max-age=0",
                            localeshop_web_styles_data, sz, is_head);
            free(buf);
            return;
        }

        /* ---- Artwork Routes ---- */
        if (is_get_or_head && strncmp(path, "/api/icon/", 10) == 0) {
            handle_artwork(cfd, path + 10, 0, is_head);
            free(buf);
            return;
        }
        if (is_get_or_head && strncmp(path, "/api/banner/", 12) == 0) {
            handle_artwork(cfd, path + 12, 1, is_head);
            free(buf);
            return;
        }

    /* ---- Standalone eShop API Routes ---- */
    if (is_get_or_head && strcmp(path, "/api/catalog") == 0) {
        char *json = catalog_build_catalog_json(host_hdr);
        if (json) {
            send_http_json(cfd, 200, "OK", json, is_head);
            free(json);
        } else {
            send_http_json(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}", is_head);
        }
        free(buf);
        return;
    }

    if (is_get_or_head && strcmp(path, "/api/config") == 0) {
        char *json = catalog_build_config_json();
        if (json) {
            send_http_json(cfd, 200, "OK", json, is_head);
            free(json);
        } else {
            send_http_json(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}", is_head);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/api/config") == 0) {
        int rescan_needed = 0;
        if (catalog_update_config_from_json(body, &rescan_needed) != 0) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Invalid config JSON\"}", 0);
            free(buf);
            return;
        }
        if (rescan_needed) {
            catalog_rescan(NULL);
        }
        char *json = catalog_build_config_json();
        if (json) {
            send_http_json(cfd, 200, "OK", json, 0);
            free(json);
        } else {
            send_http_json(cfd, 200, "OK", "{\"ok\":true}", 0);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/api/rescan") == 0) {
        int count = 0;
        catalog_rescan(&count);
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"count\":%d}", count);
        send_http_json(cfd, 200, "OK", resp, 0);
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/api/servers/discover") == 0) {
        char *json = NULL;
        catalog_discover_servers(1500, &json);
        if (json) {
            send_http_json(cfd, 200, "OK", json, 0);
            free(json);
        } else {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"count\":0,\"servers\":[]}", 0);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/api/smb/test") == 0) {
        SmbShareConfig sh;
        memset(&sh, 0, sizeof(sh));
        sh.enabled = 1;
        json_get_string(body, "host", sh.host, sizeof(sh.host));
        json_get_string(body, "share", sh.share, sizeof(sh.share));
        json_get_string(body, "path", sh.path, sizeof(sh.path));
        json_get_string(body, "user", sh.user, sizeof(sh.user));
        json_get_string(body, "password", sh.password, sizeof(sh.password));
        json_get_string(body, "domain", sh.domain, sizeof(sh.domain));

        char err[256] = {0};
        int entries = 0;
        if (smb_test_share(&sh, err, sizeof(err), &entries) == 0) {
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "{\"ok\":true,\"entries\":%d,\"message\":\"Connected! Found %d items in folder.\"}",
                     entries, entries);
            send_http_json(cfd, 200, "OK", resp, 0);
        } else {
            char e_esc[512], resp[640];
            ls_json_escape(err[0] ? err : "SMB connection failed", e_esc, sizeof(e_esc));
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", e_esc);
            send_http_json(cfd, 502, "Bad Gateway", resp, 0);
        }
        free(buf);
        return;
    }

    if (is_get_or_head && strcmp(path, "/api/transfers") == 0) {
        char *json = catalog_build_transfers_json();
        if (json) {
            send_http_json(cfd, 200, "OK", json, is_head);
            free(json);
        } else {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"transfers\":[]}", is_head);
        }
        free(buf);
        return;
    }

    if (is_get_or_head && strcmp(path, "/api/ps5/status") == 0) {
        char e_title[512], state_copy[32];
        int rc_copy, busy_copy;
        pthread_mutex_lock(&g_state_mtx);
        ls_json_escape(g_last_title, e_title, sizeof(e_title));
        snprintf(state_copy, sizeof(state_copy), "%s", g_state_str);
        rc_copy = g_last_rc;
        busy_copy = g_busy;
        pthread_mutex_unlock(&g_state_mtx);

        char lan_ip[64];
        discovery_detect_local_ip(lan_ip, sizeof(lan_ip));

        char resp[1280];
        snprintf(
            resp,
            sizeof(resp),
            "{\"ok\":true,\"online\":true,\"configured\":true,"
            "\"mode\":\"ps5-standalone\",\"version\":\"" LOCALESHOP_VERSION "\","
            "\"backend\":\"standalone-smb\","
            "\"lan_ip\":\"%s\",\"task_status\":{\"busy\":%s,\"state\":\"%s\","
            "\"last_rc\":%d,\"last_rc_hex\":\"0x%08X\",\"last_title\":\"%s\"}}",
            lan_ip,
            busy_copy ? "true" : "false",
            state_copy,
            rc_copy,
            (unsigned int)rc_copy,
            e_title
        );
        send_http_json(cfd, 200, "OK", resp, is_head);
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/api/ps5/install") == 0) {
        char pkg_id[64] = {0};
        json_get_string(body, "pkg_id", pkg_id, sizeof(pkg_id));

        PkgMeta pkg;
        if (!pkg_id[0] || catalog_find_pkg(pkg_id, &pkg) != 0) {
            send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Package not found\"}", 0);
            free(buf);
            return;
        }

        char pkg_url[1200];
        char icon_url[1200] = {0};

        if (pkg.source_type == PKG_SRC_REMOTE_SERVER) {
            /* Stream directly from the remote LocaLeShop server (supports Rest Mode!) */
            snprintf(pkg_url, sizeof(pkg_url), "%s", pkg.remote_stream_url);
            if (pkg.has_icon && pkg.remote_icon_url[0]) {
                snprintf(icon_url, sizeof(icon_url), "%s", pkg.remote_icon_url);
            }
        } else {
            /* Stream via this PS5 daemon's built-in HTTP/1.1 Range <-> SMB/Local bridge.
             * Keep URI short (< 127 bytes, a PS5 MetaInfo.uri limit) using /pkg/<id>/pkg.pkg! */
            char base[256];
            catalog_get_stream_base_url(base, sizeof(base));
            snprintf(pkg_url, sizeof(pkg_url), "%s/pkg/%s/pkg.pkg", base, pkg.id);
            if (pkg.has_icon) {
                snprintf(icon_url, sizeof(icon_url), "%s/api/icon/%s", base, pkg.id);
            }
        }

        char err[256] = {0};
        int code = dispatch_install_job(pkg_url, pkg.title, pkg.content_id, icon_url, 0, err, sizeof(err));
        if (code == 200) {
            char url_esc[1536], resp[1792];
            ls_json_escape(pkg_url, url_esc, sizeof(url_esc));
            snprintf(resp, sizeof(resp),
                     "{\"ok\":true,\"pkg_url\":\"%s\",\"message\":\"Queued in PS5 Downloads/Uploads\"}",
                     url_esc);
            send_http_json(cfd, 200, "OK", resp, 0);
        } else {
            char resp[384];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", err);
            send_http_json(cfd, code, code == 409 ? "Conflict" : "Internal Server Error", resp, 0);
        }
        free(buf);
        return;
    }

    /* ---- v1.x Backwards-Compatible Daemon Control Endpoints ---- */
    if (is_get_or_head && strcmp(path, "/health") == 0) {
        char tile_url[600], tile_esc[768], resp[1280];
        ps5_get_media_tile_url(tile_url, sizeof(tile_url));
        ls_json_escape(tile_url, tile_esc, sizeof(tile_esc));
        snprintf(
            resp,
            sizeof(resp),
            "{\"ok\":true,\"service\":\"localeshop-ps5-daemon\","
            "\"api\":\"libSceAppInstUtil\",\"version\":\"" LOCALESHOP_VERSION "\","
            "\"mode\":\"all-in-one\",\"smb\":true,\"discovery\":true,"
            "\"installed_check\":true,\"browser\":true,\"media_tile\":true,"
            "\"webui\":true,\"tile_url\":\"%s\"}",
            tile_esc
        );
        send_http_json(cfd, 200, "OK", resp, is_head);
        free(buf);
        return;
    }

    /* Check which Title IDs from JSON {"title_ids":["CUSA12345",...]} are installed on PS5 */
    if (is_post && strcmp(path, "/installed") == 0) {
        const char *arr = strstr(body, "\"title_ids\"");
        if (arr) arr = strchr(arr, '[');
        size_t cap = 4096;
        char *out = (char *)malloc(cap);
        if (!out) {
            send_http_json(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}", 0);
            free(buf);
            return;
        }
        size_t olen = (size_t)snprintf(out, cap, "{\"ok\":true,\"installed\":[");
        int first = 1;
        if (arr) {
            const char *p = arr + 1;
            while (*p && *p != ']') {
                while (*p && *p != '"' && *p != ']') p++;
                if (*p != '"') break;
                p++;
                char tid[64];
                size_t j = 0;
                while (*p && *p != '"' && j + 1 < sizeof(tid)) {
                    tid[j++] = *p++;
                }
                tid[j] = '\0';
                if (*p == '"') p++;
                if (tid[0] && appinst_app_exists(tid)) {
                    if (olen + 128 >= cap) {
                        cap *= 2;
                        char *tmp = (char *)realloc(out, cap);
                        if (!tmp) break;
                        out = tmp;
                    }
                    char esc[96];
                    ls_json_escape(tid, esc, sizeof(esc));
                    olen += (size_t)snprintf(out + olen, cap - olen, "%s\"%s\"", first ? "" : ",", esc);
                    first = 0;
                }
            }
        }
        snprintf(out + olen, cap - olen, "]}");
        send_http_json(cfd, 200, "OK", out, 0);
        free(out);
        free(buf);
        return;
    }

    if (is_get_or_head && strcmp(path, "/status") == 0) {
        char e_title[512], e_cid[128], e_url[1536], state_copy[32];
        int rc_copy, busy_copy;

        pthread_mutex_lock(&g_state_mtx);
        ls_json_escape(g_last_title, e_title, sizeof(e_title));
        ls_json_escape(g_last_content_id, e_cid, sizeof(e_cid));
        ls_json_escape(g_last_url, e_url, sizeof(e_url));
        snprintf(state_copy, sizeof(state_copy), "%s", g_state_str);
        rc_copy = g_last_rc;
        busy_copy = g_busy;
        pthread_mutex_unlock(&g_state_mtx);

        char resp[2560];
        snprintf(
            resp,
            sizeof(resp),
            "{\"ok\":true,\"busy\":%s,\"state\":\"%s\",\"last_rc\":%d,"
            "\"last_rc_hex\":\"0x%08X\",\"last_title\":\"%s\","
            "\"last_content_id\":\"%s\",\"last_url\":\"%s\"}",
            busy_copy ? "true" : "false",
            state_copy,
            rc_copy,
            (unsigned int)rc_copy,
            e_title,
            e_cid,
            e_url
        );
        send_http_json(cfd, 200, "OK", resp, is_head);
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/install-tile") == 0) {
        char url[512] = {0};
        json_get_string(body, "url", url, sizeof(url));
        if (url[0]) {
            localeshop_save_server_url_from_uri(url);
        }
        int rc = ps5_install_media_tile(url[0] ? url : "http://127.0.0.1:12810/", 1);
        if (rc == 0) {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"title_id\":\"LCLS00001\",\"message\":\"LocaLeShop Media tab icon installed\"}", 0);
        } else {
            char resp[256];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"rc\":%d,\"error\":\"Media tile install failed (0x%08X)\"}", rc, (unsigned int)rc);
            send_http_json(cfd, 500, "Internal Server Error", resp, 0);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/open-ui") == 0) {
        char url[1024] = {0};
        json_get_string(body, "url", url, sizeof(url));
        if (!url[0]) {
            if (localeshop_load_server_url(url, sizeof(url), "") != 0) {
                snprintf(url, sizeof(url), "http://127.0.0.1:%d/?tv=1", DAEMON_PORT);
            }
        }
        localeshop_save_server_url_from_uri(url);
        int rc = ps5_launch_browser(url);
        if (rc == 0) {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"message\":\"Launched LocaLeShop in PS5 Web Browser\"}", 0);
        } else {
            char resp[256];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"rc\":%d,\"error\":\"Browser launch failed (0x%08X)\"}", rc, (unsigned int)rc);
            send_http_json(cfd, 500, "Internal Server Error", resp, 0);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/shutdown") == 0) {
        send_http_json(cfd, 200, "OK", "{\"ok\":true,\"message\":\"Daemon shutting down\"}", 0);
        ps5_notify("LocaLeShop-PS5 Daemon shutting down");
        g_running = 0;
        if (g_listen_fd >= 0) {
            shutdown(g_listen_fd, SHUT_RDWR);
        }
        free(buf);
        return;
    }

    if (is_post && strcmp(path, "/install") == 0) {
        char url[1024] = {0}, title[256] = {0}, cid[CONTENTID_SIZE] = {0}, icon[1024] = {0};
        json_get_string(body, "url", url, sizeof(url));
        json_get_string(body, "title", title, sizeof(title));
        json_get_string(body, "content_id", cid, sizeof(cid));
        json_get_string(body, "icon_url", icon, sizeof(icon));

        if (!url[0]) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Field 'url' is required\"}", 0);
            free(buf);
            return;
        }

        char err[256] = {0};
        int code = dispatch_install_job(url, title, cid, icon, 1, err, sizeof(err));
        if (code == 200) {
            send_http_json(cfd, 200, "OK",
                           "{\"ok\":true,\"status\":\"starting\",\"message\":\"Install task dispatched to libSceAppInstUtil\"}", 0);
        } else {
            char resp[384];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"error\":\"%s\"}", err);
            send_http_json(cfd, code, code == 409 ? "Conflict" : "Internal Server Error", resp, 0);
        }
        free(buf);
        return;
    }

    send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Unknown route\"}", is_head);
    free(buf);
    return;
    }
    free(buf);
}

static void *client_thread(void *arg) {
    ClientConn *cc = (ClientConn *)arg;
    handle_client(cc->cfd, cc->client_ip);
    close(cc->cfd);
    free(cc);

    pthread_mutex_lock(&g_conn_mtx);
    if (g_active_conns > 0) g_active_conns--;
    pthread_mutex_unlock(&g_conn_mtx);
    return NULL;
}

static int spawn_detached_worker(void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, WORKER_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    int rc = pthread_create(&tid, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

static void *initial_scan_thread(void *arg) {
    (void)arg;
    catalog_rescan(NULL);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

int localeshop_daemon_is_running(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;

    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DAEMON_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    close(fd);
    return ok;
}

int localeshop_daemon_run(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    if (appinst_init() < 0) {
        ps5_notify("LocaLeShop: Failed to init libSceAppInstUtil");
        return 1;
    }

    /* Initialize standalone catalog, SMB client, installed-title checker, and on-disk cache */
    catalog_init("/data/localeshop", DAEMON_PORT);
    catalog_set_installed_checker(appinst_app_exists);

    /* Ensure Media-tab tile (LCLS00001) points to standalone http://127.0.0.1:12810/?tv=1
     * (automatically migrating stale v1.x external server URLs). */
    const char *tile_target = (LOCALESHOP_URL[0] != '\0') ? LOCALESHOP_URL : "http://127.0.0.1:12810/";
    ps5_install_media_tile(tile_target, 0);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    g_listen_fd = sfd;

    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(DAEMON_PORT);

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        ps5_notify("LocaLeShop: Port %d already in use", DAEMON_PORT);
        close(sfd);
        return 1;
    }

    if (listen(sfd, 32) < 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    /* Kick off initial background scan (Local/USB + SMB + optional LAN server discovery) */
    spawn_detached_worker(initial_scan_thread, NULL);

    char lan_ip[64];
    discovery_detect_local_ip(lan_ip, sizeof(lan_ip));
    ps5_notify("LocaLeShop v" LOCALESHOP_VERSION " ready: http://%s:%d/", lan_ip, DAEMON_PORT);
    printf("[daemon] All-in-One LocaLeShop v" LOCALESHOP_VERSION " listening on http://%s:%d/\n", lan_ip, DAEMON_PORT);

    while (g_running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(sfd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        pthread_mutex_lock(&g_conn_mtx);
        if (g_active_conns >= MAX_ACTIVE_CONNS) {
            pthread_mutex_unlock(&g_conn_mtx);
            send_http_json(cfd, 503, "Service Unavailable", "{\"ok\":false,\"error\":\"Too many active connections\"}", 0);
            close(cfd);
            continue;
        }
        g_active_conns++;
        pthread_mutex_unlock(&g_conn_mtx);

        ClientConn *cc = (ClientConn *)calloc(1, sizeof(ClientConn));
        if (!cc) {
            pthread_mutex_lock(&g_conn_mtx);
            g_active_conns--;
            pthread_mutex_unlock(&g_conn_mtx);
            close(cfd);
            continue;
        }
        cc->cfd = cfd;
        inet_ntop(AF_INET, &caddr.sin_addr, cc->client_ip, sizeof(cc->client_ip));

        if (spawn_detached_worker(client_thread, cc) != 0) {
            pthread_mutex_lock(&g_conn_mtx);
            g_active_conns--;
            pthread_mutex_unlock(&g_conn_mtx);
            close(cfd);
            free(cc);
            continue;
        }
    }

    close(sfd);
    return 0;
}

#ifndef DAEMON_NO_MAIN
int main(void) {
    return localeshop_daemon_run();
}
#endif
