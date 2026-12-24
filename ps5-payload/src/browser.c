/*
 * LocaLeShop-PS5 — All-in-One Console Web UI Launcher (`localeshop-browser.elf`).
 *
 * Launchable directly on the PS5 (via elfldr, websrv, or payload menu):
 *   1. Reads your LocaLeShop server URL from `/data/localeshop.cfg`
 *      (auto-saved by `localeshop-daemon.elf`, falling back to LOCALESHOP_URL).
 *   2. Launches the native PS5 Web Browser to `<server-url>?tv=1`.
 *   3. If the LocaLeShop daemon isn't already running on port 12810, starts it
 *      automatically in the background so you can queue installs immediately
 *      with a single payload launch.
 *
 * Because `libSceAppInstUtil` queues downloads into the PS5's native
 * Downloads/Uploads service, you can close the browser right after queueing
 * titles and do anything else in the background while packages install.
 */

#include "appinst.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LOCALESHOP_URL
#define LOCALESHOP_URL ""
#endif

int main(void) {
    char base_url[512];
    char launch_url[600];

    localeshop_load_server_url(base_url, sizeof(base_url), LOCALESHOP_URL);
    if (!base_url[0]) {
        ps5_notify("LocaLeShop: No server URL configured");
        return EXIT_FAILURE;
    }

    if (strchr(base_url, '?')) {
        snprintf(launch_url, sizeof(launch_url), "%s&tv=1", base_url);
    } else {
        snprintf(launch_url, sizeof(launch_url), "%s?tv=1", base_url);
    }

    int already_running = localeshop_daemon_is_running();

    /* Ensure the LocaLeShop Media-tab icon is installed */
    ps5_install_media_tile(LOCALESHOP_URL, 0);

    if (ps5_launch_browser(launch_url) != 0) {
        return EXIT_FAILURE;
    }

    if (!already_running) {
        /* Keep running as the background installer daemon on port 12810 */
        return localeshop_daemon_run();
    }

    return EXIT_SUCCESS;
}
