/*
 * LocaLeShop-PS5 — All-in-One Console Web UI Launcher (`localeshop-browser.elf`).
 *
 * Launchable directly on the PS5 (via elfldr, websrv, or payload menu):
 *   1. Starts the all-in-one LocaLeShop daemon on 127.0.0.1:12810 if not running.
 *   2. Uses `/data/localeshop.cfg` if set, otherwise defaults to standalone
 *      `http://127.0.0.1:12810/?tv=1` (SMB + Local/USB + LAN Server Discovery).
 *   3. Ensures the LocaLeShop Media-tab icon (`LCLS00001`) is installed.
 *   4. Launches the native PS5 Web Browser straight into the 10-foot eShop UI.
 */

#include "appinst.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef LOCALESHOP_URL
#define LOCALESHOP_URL ""
#endif

static void *daemon_bg_thread(void *arg) {
    (void)arg;
    localeshop_daemon_run();
    return NULL;
}

int main(void) {
    char base_url[512];
    char launch_url[600];

    if (localeshop_load_server_url(base_url, sizeof(base_url), LOCALESHOP_URL) != 0) {
        snprintf(base_url, sizeof(base_url), "http://127.0.0.1:12810/");
    }

    if (strchr(base_url, '?')) {
        snprintf(launch_url, sizeof(launch_url), "%s&tv=1", base_url);
    } else {
        snprintf(launch_url, sizeof(launch_url), "%s?tv=1", base_url);
    }

    int already_running = localeshop_daemon_is_running();
    pthread_t daemon_tid;
    int started_here = 0;

    if (!already_running) {
        if (pthread_create(&daemon_tid, NULL, daemon_bg_thread, NULL) == 0) {
            started_here = 1;
            /* Give the embedded HTTP server a moment to bind :12810 before opening browser */
            for (int i = 0; i < 30; i++) {
                if (localeshop_daemon_is_running()) break;
                usleep(100000);
            }
        }
    } else {
        ps5_install_media_tile(base_url, 0);
    }

    if (ps5_launch_browser(launch_url) != 0) {
        if (!started_here) {
            return EXIT_FAILURE;
        }
    }

    if (started_here) {
        pthread_join(daemon_tid, NULL);
    }

    return EXIT_SUCCESS;
}
