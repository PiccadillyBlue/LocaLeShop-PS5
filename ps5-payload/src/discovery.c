/*
 * LocaLeShop-PS5 — Optional LAN Server Discovery & Remote Catalog Aggregator.
 *
 * Allows the standalone PS5 payload to discover any running LocaLeShop-PS5
 * PC/NAS Python servers on the LAN via UDP broadcast (port 12811) and merge
 * their catalogs directly into the PS5 UI (streaming directly from the remote
 * server HTTP URL for full Rest-Mode download persistence).
 */

#include "discovery.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

void discovery_detect_local_ip(char *out_ip, size_t out_sz) {
    if (!out_ip || out_sz == 0) return;
    snprintf(out_ip, out_sz, "127.0.0.1");

    /* Pure BSD socket UDP route probe (safe on PS5 kernel without getifaddrs/sysctl) */
    static const char *probes[] = { "8.8.8.8", "10.0.0.1", "192.168.1.1" };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) continue;

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(80);
        inet_pton(AF_INET, probes[i], &dst.sin_addr);

        if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
            struct sockaddr_in local;
            socklen_t llen = sizeof(local);
            if (getsockname(fd, (struct sockaddr *)&local, &llen) == 0) {
                char tmp[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, &local.sin_addr, tmp, sizeof(tmp)) &&
                    strncmp(tmp, "127.", 4) != 0 &&
                    strncmp(tmp, "0.", 2) != 0) {
                    snprintf(out_ip, out_sz, "%s", tmp);
                    close(fd);
                    return;
                }
            }
        }
        close(fd);
    }
}

/* Minimal bounded JSON string/int extractors for discovery & remote catalog responses */
static int j_get_str(const char *start, const char *end, const char *key, char *out, size_t out_sz) {
    char pat[96];
    int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pat)) return 0;

    const char *p = start;
    while (p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return 0;
        const char *q = hit + plen;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q < end && *q == ':') {
            q++;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            if (q < end && *q == '"') {
                q++;
                size_t j = 0;
                while (q < end && *q != '"' && j + 1 < out_sz) {
                    if (*q == '\\' && q + 1 < end) {
                        q++;
                        switch (*q) {
                            case 'n': out[j++] = '\n'; break;
                            case 'r': out[j++] = '\r'; break;
                            case 't': out[j++] = '\t'; break;
                            default:  out[j++] = *q;   break;
                        }
                    } else {
                        out[j++] = *q;
                    }
                    q++;
                }
                out[j] = '\0';
                return 1;
            }
            return 0;
        }
        p = hit + 1;
    }
    return 0;
}

static int j_get_i64(const char *start, const char *end, const char *key, int64_t *out_val) {
    char pat[96];
    int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pat)) return 0;

    const char *p = start;
    while (p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return 0;
        const char *q = hit + plen;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q < end && *q == ':') {
            q++;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            if (q < end && (*q == '-' || isdigit((unsigned char)*q))) {
                *out_val = strtoll(q, NULL, 10);
                return 1;
            }
            return 0;
        }
        p = hit + 1;
    }
    return 0;
}

static int j_get_bool(const char *start, const char *end, const char *key, int *out_val) {
    char pat[96];
    int plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pat)) return 0;

    const char *p = start;
    while (p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return 0;
        const char *q = hit + plen;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q < end && *q == ':') {
            q++;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            if (q + 4 <= end && strncmp(q, "true", 4) == 0) {
                *out_val = 1;
                return 1;
            }
            if (q + 5 <= end && strncmp(q, "false", 5) == 0) {
                *out_val = 0;
                return 1;
            }
            return 0;
        }
        p = hit + 1;
    }
    return 0;
}

int discovery_scan_lan(RemoteServerConfig *out_servers, int max_servers, int timeout_ms) {
    if (!out_servers || max_servers <= 0) return 0;
    if (timeout_ms <= 0) timeout_ms = 1200;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;

    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(0);
    bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr));

    /* Send probe to global broadcast 255.255.255.255 */
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(LOCALESHOP_DISCOVERY_PORT);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(fd, LOCALESHOP_DISCOVERY_MAGIC, strlen(LOCALESHOP_DISCOVERY_MAGIC), 0,
           (struct sockaddr *)&dst, sizeof(dst));

    /* Also send to our local /24 directed broadcast address (e.g. 10.0.0.255) */
    char local_ip[64];
    discovery_detect_local_ip(local_ip, sizeof(local_ip));
    struct in_addr lip;
    if (strncmp(local_ip, "127.", 4) != 0 && inet_pton(AF_INET, local_ip, &lip) == 1) {
        uint32_t host_order = ntohl(lip.s_addr);
        uint32_t bcast_order = (host_order & 0xFFFFFF00U) | 0x000000FFU;
        struct sockaddr_in bdst;
        memset(&bdst, 0, sizeof(bdst));
        bdst.sin_family = AF_INET;
        bdst.sin_port = htons(LOCALESHOP_DISCOVERY_PORT);
        bdst.sin_addr.s_addr = htonl(bcast_order);
        sendto(fd, LOCALESHOP_DISCOVERY_MAGIC, strlen(LOCALESHOP_DISCOVERY_MAGIC), 0,
               (struct sockaddr *)&bdst, sizeof(bdst));
    }

    /* Also probe localhost (handy for automated tests & co-located setups) */
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(fd, LOCALESHOP_DISCOVERY_MAGIC, strlen(LOCALESHOP_DISCOVERY_MAGIC), 0,
           (struct sockaddr *)&dst, sizeof(dst));

    int found = 0;
    int64_t deadline = ls_now_ms() + timeout_ms;

    while (found < max_servers) {
        int64_t rem = deadline - ls_now_ms();
        if (rem <= 0) break;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, (int)rem);
        if (prc <= 0) break;

        char buf[2048];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) continue;
        buf[n] = '\0';

        char svc[64] = {0};
        if (!j_get_str(buf, buf + n, "service", svc, sizeof(svc)) ||
            strcmp(svc, "localeshop-server") != 0) {
            continue;
        }

        char sender_ip[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &from.sin_addr, sender_ip, sizeof(sender_ip));

        char host_field[128] = {0};
        char name_field[128] = {0};
        int64_t port_val = 8095;
        int64_t count_val = 0;

        j_get_str(buf, buf + n, "host", host_field, sizeof(host_field));
        j_get_str(buf, buf + n, "name", name_field, sizeof(name_field));
        j_get_i64(buf, buf + n, "port", &port_val);
        j_get_i64(buf, buf + n, "pkg_count", &count_val);

        const char *use_host = (host_field[0] && strcmp(host_field, "0.0.0.0") != 0)
            ? host_field : sender_ip;
        char url[512];
        snprintf(url, sizeof(url), "http://%s:%lld", use_host, (long long)port_val);

        /* Deduplicate by URL */
        int dup = 0;
        for (int i = 0; i < found; i++) {
            if (strcmp(out_servers[i].url, url) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;

        RemoteServerConfig *srv = &out_servers[found++];
        memset(srv, 0, sizeof(*srv));
        snprintf(srv->url, sizeof(srv->url), "%s", url);
        snprintf(srv->name, sizeof(srv->name), "%s", name_field[0] ? name_field : use_host);
        srv->enabled = 1;
        srv->auto_discovered = 1;
        srv->pkg_count = (int)count_val;
        srv->online = 1;
    }

    close(fd);
    return found;
}

static int parse_http_url(const char *url, char *host, size_t host_sz, int *out_port, char *base_path, size_t path_sz) {
    if (!url || strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = NULL;
    for (const char *c = p; c < host_end; c++) {
        if (*c == ':') colon = c;
    }

    if (colon) {
        size_t hlen = (size_t)(colon - p);
        if (hlen == 0 || hlen >= host_sz) return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        *out_port = atoi(colon + 1);
    } else {
        size_t hlen = (size_t)(host_end - p);
        if (hlen == 0 || hlen >= host_sz) return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        *out_port = 80;
    }

    if (*out_port <= 0 || *out_port > 65535) return -1;
    if (slash) {
        snprintf(base_path, path_sz, "%s", slash);
        size_t plen = strlen(base_path);
        while (plen > 0 && base_path[plen - 1] == '/') base_path[--plen] = '\0';
    } else {
        base_path[0] = '\0';
    }
    return 0;
}

static char *http_get_body(const char *host, int port, const char *path, size_t *out_len) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) {
        return NULL;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return NULL;
    }

    struct timeval tv;
    tv.tv_sec = 4;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        return NULL;
    }
    freeaddrinfo(res);

    char req[1024];
    int rlen = snprintf(
        req,
        sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Accept: application/json\r\n"
        "Connection: close\r\n\r\n",
        path, host, port
    );
    if (send(fd, req, (size_t)rlen, 0) != rlen) {
        close(fd);
        return NULL;
    }

    size_t cap = 16384;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }

    for (;;) {
        if (len + 4096 >= cap) {
            if (cap >= 4 * 1024 * 1024) break; /* 4 MB safety cap */
            cap *= 2;
            char *tmp = (char *)realloc(buf, cap);
            if (!tmp) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = tmp;
        }
        ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';

    char *hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) {
        free(buf);
        return NULL;
    }

    /* Check 2xx status */
    if (strncmp(buf, "HTTP/1.", 7) != 0) {
        free(buf);
        return NULL;
    }
    const char *sp = strchr(buf, ' ');
    if (!sp || atoi(sp + 1) < 200 || atoi(sp + 1) >= 300) {
        free(buf);
        return NULL;
    }

    char *body_start = hdr_end + 4;
    size_t body_len = len - (size_t)(body_start - buf);
    char *body = (char *)malloc(body_len + 1);
    if (!body) {
        free(buf);
        return NULL;
    }
    memcpy(body, body_start, body_len);
    body[body_len] = '\0';
    free(buf);

    if (out_len) *out_len = body_len;
    return body;
}

/* Find matching closing brace for a JSON object starting at open_brace. */
static const char *find_matching_brace(const char *open_brace, const char *end) {
    int depth = 0;
    int in_str = 0;
    for (const char *p = open_brace; p < end; p++) {
        if (in_str) {
            if (*p == '\\' && p + 1 < end) {
                p++;
            } else if (*p == '"') {
                in_str = 0;
            }
            continue;
        }
        if (*p == '"') {
            in_str = 1;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            depth--;
            if (depth == 0) return p;
        }
    }
    return NULL;
}

int discovery_fetch_remote_catalog(
    const char *server_url,
    const char *server_name,
    PkgMeta **out_items,
    int *out_count
) {
    if (!server_url || !out_items || !out_count) return -1;
    *out_items = NULL;
    *out_count = 0;

    char host[256], base_path[256];
    int port = 8095;
    if (parse_http_url(server_url, host, sizeof(host), &port, base_path, sizeof(base_path)) != 0) {
        return -1;
    }

    char req_path[512];
    snprintf(req_path, sizeof(req_path), "%s/api/catalog", base_path);

    size_t body_len = 0;
    char *body = http_get_body(host, port, req_path, &body_len);
    if (!body) return -1;

    char clean_base[512];
    snprintf(clean_base, sizeof(clean_base), "http://%s:%d%s", host, port, base_path);

    const char *end = body + body_len;
    const char *items_key = strstr(body, "\"items\"");
    if (!items_key) {
        free(body);
        return 0;
    }
    const char *arr = strchr(items_key, '[');
    if (!arr) {
        free(body);
        return 0;
    }

    PkgMeta *list = NULL;
    int count = 0;
    int cap = 0;

    const char *p = arr + 1;
    while (p < end) {
        while (p < end && *p != '{' && *p != ']') p++;
        if (p >= end || *p == ']') break;

        const char *obj_end = find_matching_brace(p, end);
        if (!obj_end) break;

        if (count >= cap) {
            int new_cap = cap ? cap * 2 : 32;
            PkgMeta *tmp = (PkgMeta *)realloc(list, (size_t)new_cap * sizeof(PkgMeta));
            if (!tmp) break;
            list = tmp;
            cap = new_cap;
        }

        PkgMeta *m = &list[count];
        memset(m, 0, sizeof(*m));
        m->source_type = PKG_SRC_REMOTE_SERVER;
        snprintf(m->source_label, sizeof(m->source_label), "Server: %s",
                 (server_name && server_name[0]) ? server_name : host);

        char remote_id[64] = {0};
        char dl_path[512] = {0};
        char icon_path[512] = {0};
        char banner_path[512] = {0};
        int64_t sz = 0, mt = 0;
        int has_ic = 0, has_bn = 0;

        j_get_str(p, obj_end, "id", remote_id, sizeof(remote_id));
        j_get_str(p, obj_end, "filename", m->filename, sizeof(m->filename));
        j_get_str(p, obj_end, "title", m->title, sizeof(m->title));
        j_get_str(p, obj_end, "title_id", m->title_id, sizeof(m->title_id));
        j_get_str(p, obj_end, "content_id", m->content_id, sizeof(m->content_id));
        j_get_str(p, obj_end, "version", m->version, sizeof(m->version));
        j_get_str(p, obj_end, "app_version", m->app_version, sizeof(m->app_version));
        j_get_str(p, obj_end, "system_version", m->system_version, sizeof(m->system_version));
        j_get_str(p, obj_end, "category", m->category, sizeof(m->category));
        j_get_str(p, obj_end, "category_code", m->category_code, sizeof(m->category_code));
        j_get_str(p, obj_end, "platform", m->platform, sizeof(m->platform));
        j_get_str(p, obj_end, "region", m->region, sizeof(m->region));
        j_get_str(p, obj_end, "stream_url", m->remote_stream_url, sizeof(m->remote_stream_url));
        j_get_str(p, obj_end, "download_path", dl_path, sizeof(dl_path));
        j_get_str(p, obj_end, "icon_url", icon_path, sizeof(icon_path));
        j_get_str(p, obj_end, "banner_url", banner_path, sizeof(banner_path));
        j_get_i64(p, obj_end, "size_bytes", &sz);
        j_get_i64(p, obj_end, "mtime", &mt);
        j_get_bool(p, obj_end, "has_icon", &has_ic);
        j_get_bool(p, obj_end, "has_banner", &has_bn);

        m->size_bytes = sz > 0 ? (uint64_t)sz : 0;
        m->mtime = mt;
        m->has_icon = has_ic;
        m->has_banner = has_bn;

        if (!m->remote_stream_url[0] && dl_path[0]) {
            snprintf(m->remote_stream_url, sizeof(m->remote_stream_url), "%s%s", clean_base, dl_path);
        }
        if (has_ic && icon_path[0]) {
            if (strncmp(icon_path, "http://", 7) == 0 || strncmp(icon_path, "https://", 8) == 0) {
                snprintf(m->remote_icon_url, sizeof(m->remote_icon_url), "%s", icon_path);
            } else {
                snprintf(m->remote_icon_url, sizeof(m->remote_icon_url), "%s%s", clean_base, icon_path);
            }
        }
        if (has_bn && banner_path[0]) {
            if (strncmp(banner_path, "http://", 7) == 0 || strncmp(banner_path, "https://", 8) == 0) {
                snprintf(m->remote_banner_url, sizeof(m->remote_banner_url), "%s", banner_path);
            } else {
                snprintf(m->remote_banner_url, sizeof(m->remote_banner_url), "%s%s", clean_base, banner_path);
            }
        }

        /* Prefix unique ID so remote packages never collide with local/SMB packages */
        char unique_key[1200];
        snprintf(unique_key, sizeof(unique_key), "remote:%s:%s", clean_base, remote_id[0] ? remote_id : m->filename);
        pkg_make_id(unique_key, m->id);

        if (m->title[0] && m->remote_stream_url[0]) {
            count++;
        }
        p = obj_end + 1;
    }

    free(body);
    *out_items = list;
    *out_count = count;
    return 0;
}
