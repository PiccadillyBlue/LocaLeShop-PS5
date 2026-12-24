/*
 * LocaLeShop-PS5 — Standalone PS5 HTTP Stream-Install Daemon (`localeshop-daemon.elf`).
 *
 * Listens on TCP 0.0.0.0:12810 and exposes:
 *   GET  /health   -> Daemon health & API info
 *   GET  /status   -> Current / last install task state & return code
 *   POST /install  -> JSON {"url":"http://...", "title":"...", "content_id":"...", "icon_url":"..."}
 *                     Runs `sceAppInstUtilInstallByPackage` on a background thread so
 *                     the HTTP API never blocks or times out.
 *   POST /shutdown -> Cleanly exits the daemon so a newer build can be pushed.
 */

#include "appinst.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define DAEMON_PORT 12810
#define REQ_BUF_SIZE 16384

#ifndef LOCALESHOP_URL
#define LOCALESHOP_URL ""
#endif

static volatile int g_running = 1;
static int g_listen_fd = -1;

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

/* Case-insensitive substring search for HTTP headers. */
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

/* Read full HTTP request (headers + Content-Length body) across split TCP packets. */
static ssize_t recv_full_http_request(int cfd, char *buf, size_t buf_sz) {
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    size_t total = 0;
    size_t expected_total = 0;
    int headers_done = 0;

    while (total + 1 < buf_sz) {
        ssize_t n = recv(cfd, buf + total, buf_sz - 1 - total, 0);
        if (n <= 0) {
            break;
        }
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
                    if (parsed > 0) {
                        content_len = (size_t)parsed;
                    }
                }
                expected_total = hdr_len + content_len;
                if (expected_total >= buf_sz) {
                    expected_total = buf_sz - 1;
                }
            }
        }

        if (headers_done && total >= expected_total) {
            break;
        }
    }

    return (ssize_t)total;
}

/* Minimal JSON string field extractor (avoids external C JSON dependencies). */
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

static void json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static void send_http_json(int fd, int status_code, const char *status_text, const char *body) {
    char header[512];
    size_t body_len = strlen(body);
    int hlen = snprintf(
        header,
        sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "\r\n",
        status_code,
        status_text,
        body_len
    );
    if (hlen > 0) {
        send(fd, header, (size_t)hlen, 0);
    }
    if (body_len > 0) {
        send(fd, body, body_len, 0);
    }
}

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

static void handle_client(int cfd) {
    char buf[REQ_BUF_SIZE];
    ssize_t n = recv_full_http_request(cfd, buf, sizeof(buf));
    if (n <= 0) {
        return;
    }

    char method[16] = {0};
    char path[256] = {0};
    if (sscanf(buf, "%15s %255s", method, path) != 2) {
        send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Malformed HTTP request\"}");
        return;
    }

    if (strcmp(method, "OPTIONS") == 0) {
        const char *opt =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        send(cfd, opt, strlen(opt), 0);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/health") == 0) {
        send_http_json(
            cfd,
            200,
            "OK",
            "{\"ok\":true,\"service\":\"localeshop-ps5-daemon\","
            "\"api\":\"libSceAppInstUtil\",\"version\":\"1.3.0\","
            "\"browser\":true,\"media_tile\":true}"
        );
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/status") == 0) {
        char e_title[512], e_cid[128], e_url[1536], state_copy[32];
        int rc_copy, busy_copy;

        pthread_mutex_lock(&g_state_mtx);
        json_escape(g_last_title, e_title, sizeof(e_title));
        json_escape(g_last_content_id, e_cid, sizeof(e_cid));
        json_escape(g_last_url, e_url, sizeof(e_url));
        strncpy(state_copy, g_state_str, sizeof(state_copy) - 1);
        state_copy[sizeof(state_copy) - 1] = '\0';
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
        send_http_json(cfd, 200, "OK", resp);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/install-tile") == 0) {
        const char *body = strstr(buf, "\r\n\r\n");
        char url[512] = {0};
        if (body) {
            body += 4;
            json_get_string(body, "url", url, sizeof(url));
        }
        if (url[0]) {
            localeshop_save_server_url_from_uri(url);
        }
        int rc = ps5_install_media_tile(url[0] ? url : LOCALESHOP_URL, 1);
        if (rc == 0) {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"title_id\":\"LCLS00001\",\"message\":\"LocaLeShop Media tab icon installed\"}");
        } else {
            char resp[256];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"rc\":%d,\"error\":\"Media tile install failed (0x%08X)\"}", rc, (unsigned int)rc);
            send_http_json(cfd, 500, "Internal Server Error", resp);
        }
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/open-ui") == 0) {
        const char *body = strstr(buf, "\r\n\r\n");
        char url[1024] = {0};
        if (body) {
            body += 4;
            json_get_string(body, "url", url, sizeof(url));
        }
        if (!url[0]) {
            localeshop_load_server_url(url, sizeof(url), "");
        }
        if (!url[0]) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Field 'url' is required\"}");
            return;
        }

        localeshop_save_server_url_from_uri(url);
        int rc = ps5_launch_browser(url);
        if (rc == 0) {
            send_http_json(cfd, 200, "OK", "{\"ok\":true,\"message\":\"Launched LocaLeShop in PS5 Web Browser\"}");
        } else {
            char resp[256];
            snprintf(resp, sizeof(resp), "{\"ok\":false,\"rc\":%d,\"error\":\"Browser launch failed (0x%08X)\"}", rc, (unsigned int)rc);
            send_http_json(cfd, 500, "Internal Server Error", resp);
        }
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/shutdown") == 0) {
        send_http_json(cfd, 200, "OK", "{\"ok\":true,\"message\":\"Daemon shutting down\"}");
        ps5_notify("LocaLeShop-PS5 Daemon shutting down");
        g_running = 0;
        if (g_listen_fd >= 0) {
            shutdown(g_listen_fd, SHUT_RDWR);
        }
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/install") == 0) {
        const char *body = strstr(buf, "\r\n\r\n");
        if (!body) {
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Missing JSON body\"}");
            return;
        }
        body += 4;

        InstallJob *job = (InstallJob *)calloc(1, sizeof(InstallJob));
        if (!job) {
            send_http_json(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Out of memory\"}");
            return;
        }

        json_get_string(body, "url", job->url, sizeof(job->url));
        json_get_string(body, "title", job->title, sizeof(job->title));
        json_get_string(body, "content_id", job->content_id, sizeof(job->content_id));
        json_get_string(body, "icon_url", job->icon_url, sizeof(job->icon_url));

        if (!job->url[0]) {
            free(job);
            send_http_json(cfd, 400, "Bad Request", "{\"ok\":false,\"error\":\"Field 'url' is required\"}");
            return;
        }

        /* Remember server base URL in /data/localeshop.cfg for localeshop-browser.elf */
        localeshop_save_server_url_from_uri(job->url);

        pthread_mutex_lock(&g_state_mtx);
        if (g_busy) {
            pthread_mutex_unlock(&g_state_mtx);
            free(job);
            send_http_json(cfd, 409, "Conflict", "{\"ok\":false,\"error\":\"Another install request is still initializing\"}");
            return;
        }
        g_busy = 1;
        snprintf(g_state_str, sizeof(g_state_str), "installing");
        g_last_rc = 0;
        strncpy(g_last_url, job->url, sizeof(g_last_url) - 1);
        strncpy(g_last_title, job->title, sizeof(g_last_title) - 1);
        strncpy(g_last_content_id, job->content_id, sizeof(g_last_content_id) - 1);
        pthread_mutex_unlock(&g_state_mtx);

        pthread_t tid;
        if (pthread_create(&tid, NULL, install_worker, job) != 0) {
            pthread_mutex_lock(&g_state_mtx);
            g_busy = 0;
            snprintf(g_state_str, sizeof(g_state_str), "error");
            pthread_mutex_unlock(&g_state_mtx);
            free(job);
            send_http_json(cfd, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to start install worker thread\"}");
            return;
        }
        pthread_detach(tid);

        send_http_json(
            cfd,
            200,
            "OK",
            "{\"ok\":true,\"status\":\"starting\",\"message\":\"Install task dispatched to libSceAppInstUtil\"}"
        );
        return;
    }

    send_http_json(cfd, 404, "Not Found", "{\"ok\":false,\"error\":\"Unknown route\"}");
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
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    if (appinst_init() < 0) {
        ps5_notify("LocaLeShop: Failed to init libSceAppInstUtil");
        return 1;
    }

    /* Ensure the LocaLeShop Media-tab deeplink icon (LCLS00001) is installed */
    ps5_install_media_tile(LOCALESHOP_URL, 0);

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

    if (listen(sfd, 16) < 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    ps5_notify("LocaLeShop-PS5 Daemon v1.3 ready on port %d", DAEMON_PORT);
    printf("[daemon] Listening on 0.0.0.0:%d\n", DAEMON_PORT);

    while (g_running) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int cfd = accept(sfd, (struct sockaddr *)&caddr, &clen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_client(cfd);
        close(cfd);
    }

    close(sfd);
    return 0;
}

#ifndef DAEMON_NO_MAIN
int main(void) {
    return localeshop_daemon_run();
}
#endif
