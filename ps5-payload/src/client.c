/*
 * LocaLeShop-PS5 — Native PS5 Console Client (`localeshop-client.elf`).
 *
 * Connects to your PC/NAS LocaLeShop server (configured via `/data/localeshop.cfg`
 * or `LOCALESHOP_SERVER` env var), fetches `/api/catalog`, and lets you browse
 * and stream-install `.pkg` files directly on the TV using `libSceAppInstUtil`.
 *
 * Build modes:
 *   - Default: Headless / stdout catalog sync & auto-install helper (zero extra libs)
 *   - `make ENABLE_SDL2=1`: Full 1080p DualSense controller TV eShop UI via SDL2!
 */

#include "appinst.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef ENABLE_SDL2
#include <SDL2/SDL.h>
#endif

#define MAX_ITEMS 256
#define HTTP_BUF_SIZE (512 * 1024)

typedef struct {
    char id[32];
    char title[128];
    char title_id[32];
    char content_id[CONTENTID_SIZE];
    char size_human[32];
    char category[32];
    char stream_url[512];
    char icon_url[512];
} CatalogItem;

static CatalogItem g_items[MAX_ITEMS];
static int g_item_count = 0;

static void load_server_config(char *host, size_t host_sz, int *port) {
    strncpy(host, "192.168.1.100", host_sz - 1);
    *port = 8095;

    const char *env_srv = getenv("LOCALESHOP_SERVER");
    if (env_srv && env_srv[0]) {
        const char *colon = strchr(env_srv, ':');
        if (colon) {
            size_t len = (size_t)(colon - env_srv);
            if (len >= host_sz) len = host_sz - 1;
            memcpy(host, env_srv, len);
            host[len] = '\0';
            *port = atoi(colon + 1);
        } else {
            strncpy(host, env_srv, host_sz - 1);
        }
        return;
    }

    FILE *f = fopen("/data/localeshop.cfg", "r");
    if (!f) return;
    char line[256];
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            strncpy(host, line, host_sz - 1);
            *port = atoi(colon + 1);
        } else if (line[0]) {
            strncpy(host, line, host_sz - 1);
        }
    }
    fclose(f);
}

static char *http_get(const char *host, int port, const char *path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        close(fd);
        return NULL;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return NULL;
    }

    char req[512];
    snprintf(
        req,
        sizeof(req),
        "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
        path,
        host,
        port
    );
    send(fd, req, strlen(req), 0);

    char *buf = (char *)malloc(HTTP_BUF_SIZE);
    if (!buf) {
        close(fd);
        return NULL;
    }

    size_t total = 0;
    while (total + 1 < HTTP_BUF_SIZE) {
        ssize_t n = recv(fd, buf + total, HTTP_BUF_SIZE - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    close(fd);
    return buf;
}

static void extract_field(const char *obj, const char *end, const char *key, char *out, size_t sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= end) {
        out[0] = '\0';
        return;
    }
    p += strlen(pat);
    while (p < end && (*p == ' ' || *p == ':')) p++;
    if (p >= end || *p != '"') {
        out[0] = '\0';
        return;
    }
    p++;
    size_t i = 0;
    while (p < end && *p != '"' && i + 1 < sz) {
        if (*p == '\\' && p + 1 < end) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static int fetch_catalog(const char *host, int port) {
    char *raw = http_get(host, port, "/api/catalog");
    if (!raw) return -1;

    const char *body = strstr(raw, "\r\n\r\n");
    if (!body) {
        free(raw);
        return -1;
    }
    body += 4;

    const char *items_arr = strstr(body, "\"items\"");
    if (!items_arr) {
        free(raw);
        return 0;
    }

    g_item_count = 0;
    const char *p = strchr(items_arr, '[');
    while (p && g_item_count < MAX_ITEMS) {
        const char *obj_start = strchr(p, '{');
        if (!obj_start) break;
        const char *obj_end = strchr(obj_start, '}');
        if (!obj_end) break;

        CatalogItem *it = &g_items[g_item_count];
        memset(it, 0, sizeof(*it));
        extract_field(obj_start, obj_end, "id", it->id, sizeof(it->id));
        extract_field(obj_start, obj_end, "title", it->title, sizeof(it->title));
        extract_field(obj_start, obj_end, "title_id", it->title_id, sizeof(it->title_id));
        extract_field(obj_start, obj_end, "content_id", it->content_id, sizeof(it->content_id));
        extract_field(obj_start, obj_end, "size_human", it->size_human, sizeof(it->size_human));
        extract_field(obj_start, obj_end, "category", it->category, sizeof(it->category));
        extract_field(obj_start, obj_end, "stream_url", it->stream_url, sizeof(it->stream_url));
        extract_field(obj_start, obj_end, "icon_url", it->icon_url, sizeof(it->icon_url));

        if (it->stream_url[0]) {
            g_item_count++;
        }
        p = obj_end + 1;
    }

    free(raw);
    return g_item_count;
}

#ifdef ENABLE_SDL2
static void run_sdl_ui(const char *host, int port) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) {
        ps5_notify("LocaLeShop: SDL_Init failed");
        return;
    }

    SDL_Window *win = SDL_CreateWindow(
        "LocaLeShop-PS5",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        1920,
        1080,
        SDL_WINDOW_FULLSCREEN
    );
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

    SDL_GameController *pad = NULL;
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) {
            pad = SDL_GameControllerOpen(i);
            break;
        }
    }

    int selected = 0;
    int running = 1;
    SDL_Event ev;

    while (running) {
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
            if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        if (selected > 0) selected--;
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        if (selected + 1 < g_item_count) selected++;
                        break;
                    case SDL_CONTROLLER_BUTTON_A: /* Cross */
                        if (selected >= 0 && selected < g_item_count) {
                            CatalogItem *it = &g_items[selected];
                            AppInstResult res;
                            appinst_install_url(it->stream_url, it->title, it->content_id, "", &res);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_Y: /* Triangle = Refresh */
                        fetch_catalog(host, port);
                        if (selected >= g_item_count) selected = g_item_count > 0 ? g_item_count - 1 : 0;
                        ps5_notify("LocaLeShop: Refreshed (%d packages)", g_item_count);
                        break;
                    case SDL_CONTROLLER_BUTTON_B: /* Circle = Exit */
                        running = 0;
                        break;
                }
            }
        }

        /* PS5 dark-blue eShop backdrop */
        SDL_SetRenderDrawColor(ren, 7, 11, 20, 255);
        SDL_RenderClear(ren);

        /* Top bar */
        SDL_Rect topbar = {0, 0, 1920, 110};
        SDL_SetRenderDrawColor(ren, 12, 22, 42, 255);
        SDL_RenderFillRect(ren, &topbar);

        /* Render package rows (grid tiles) */
        int visible = 10;
        int start = selected >= visible ? selected - visible + 1 : 0;
        for (int i = start; i < g_item_count && i < start + visible; ++i) {
            int row = i - start;
            SDL_Rect card = {120, 145 + row * 86, 1680, 74};
            if (i == selected) {
                SDL_SetRenderDrawColor(ren, 0, 112, 209, 255);
            } else {
                SDL_SetRenderDrawColor(ren, 18, 28, 50, 255);
            }
            SDL_RenderFillRect(ren, &card);

            /* Accent bar on selected tile */
            if (i == selected) {
                SDL_Rect accent = {120, 145 + row * 86, 10, 74};
                SDL_SetRenderDrawColor(ren, 0, 198, 255, 255);
                SDL_RenderFillRect(ren, &accent);
            }
        }

        SDL_RenderPresent(ren);
    }

    if (pad) SDL_GameControllerClose(pad);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
}
#endif

int main(void) {
    char host[128];
    int port = 8095;
    load_server_config(host, sizeof(host), &port);

    if (appinst_init() < 0) {
        ps5_notify("LocaLeShop: Failed to initialize libSceAppInstUtil");
        return 1;
    }

    int count = fetch_catalog(host, port);
    if (count < 0) {
        ps5_notify("LocaLeShop: Cannot reach %s:%d", host, port);
        return 1;
    }

    ps5_notify("LocaLeShop: Connected to %s:%d (%d PKGs)", host, port, count);
    printf("[client] Found %d packages on %s:%d\n", count, host, port);
    for (int i = 0; i < count; ++i) {
        printf("  [%02d] %s (%s) — %s\n", i + 1, g_items[i].title, g_items[i].title_id, g_items[i].size_human);
    }

#ifdef ENABLE_SDL2
    run_sdl_ui(host, port);
#else
    printf("[client] Built without ENABLE_SDL2=1. Use localeshop-daemon.elf + Web UI or rebuild with ENABLE_SDL2=1.\n");
#endif

    return 0;
}
