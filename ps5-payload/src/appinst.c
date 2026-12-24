/*
 * LocaLeShop-PS5 — Native PS5 libSceAppInstUtil Wrapper & Toast Notifications.
 *
 * Uses dynamic module loading (sceKernelLoadStartModule + sceKernelDlsym) so the
 * payload works across PS5 firmware versions with ps5-payload-dev/sdk.
 */

#include "appinst.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <ps5/kernel.h>

/* PS5 Kernel / Libkernel declarations */
extern int sceKernelLoadStartModule(
    const char *moduleFileName,
    size_t args,
    const void *argp,
    uint32_t flags,
    const void *opt,
    int *pRes
);
extern int sceKernelDlsym(int handle, const char *symbol, void **addrp);

typedef struct {
    int32_t type;
    int32_t req_id;
    int32_t priority;
    int32_t msg_id;
    int32_t target_id;
    int32_t user_id;
    int32_t unk1;
    int32_t unk2;
    int32_t app_id;
    int32_t error_num;
    int32_t unk3;
    uint8_t use_icon_image_uri;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} SceNotificationRequest;

extern int sceKernelSendNotificationRequest(
    int32_t device,
    SceNotificationRequest *req,
    size_t size,
    int32_t blocking
);

/* Linked directly via ps5-payload-dev/sdk stub libraries */
extern int sceAppInstUtilInitialize(void);
extern int sceAppInstUtilAppExists(const char *titleId, int *exists);
extern int sceAppInstUtilAppUnInstall(const char *titleId);
extern int sceAppInstUtilAppInstallAll(void *opt);
extern int sceAppInstUtilInstallByPackage(
    const MetaInfo *meta,
    SceAppInstallPkgInfo *info,
    PlayGoInfo *playgo
);
extern int sceUserServiceInitialize(void *initParam);
extern int sceUserServiceTerminate(void);
extern int sceSystemServiceLaunchWebBrowser(const char *uri, void *param);

/* Embedded 512x512 LocaLeShop icon0.png from icon_embed.S */
extern const unsigned char localeshop_icon_data[];
extern const unsigned char localeshop_icon_end[];

#define LOCALESHOP_CFG_PATH      "/data/localeshop.cfg"
#define LOCALESHOP_TILE_ID       "LCLS00001"
#define LOCALESHOP_TILE_APP_DIR  "/user/app/" LOCALESHOP_TILE_ID
#define LOCALESHOP_TILE_META_DIR "/user/appmeta/" LOCALESHOP_TILE_ID
#define LOCALESHOP_TILE_SYSEX_DIR "/system_ex/app/" LOCALESHOP_TILE_ID

#define IOVEC_ENTRY(x) { (void *)(x), (x) ? strlen(x) + 1 : 0 }

static int g_appinst_ready = 0;
static int g_user_service_ready = 0;
static pthread_mutex_t g_appinst_mtx = PTHREAD_MUTEX_INITIALIZER;

void ps5_notify(const char *fmt, ...) {
    SceNotificationRequest req;
    memset(&req, 0, sizeof(req));
    req.type = 0;
    req.target_id = -1;
    req.use_icon_image_uri = 0;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message) - 1, fmt, ap);
    va_end(ap);

    printf("[PS5 Notify] %s\n", req.message);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

int appinst_init(void) {
    if (g_appinst_ready) {
        return 0;
    }

    /* Escalate ucred authid before initializing libSceAppInstUtil (matches websrv) */
    kernel_set_ucred_authid(-1, 0x4801000000000013ULL);

    int rc = sceAppInstUtilInitialize();
    if (rc < 0) {
        printf("[appinst] sceAppInstUtilInitialize returned 0x%08x\n", (unsigned int)rc);
        return rc;
    }

    g_appinst_ready = 1;
    printf("[appinst] libSceAppInstUtil initialized\n");
    return 0;
}

int appinst_install_url(
    const char *pkg_url,
    const char *title,
    const char *content_id,
    const char *icon_url,
    AppInstResult *out_res
) {
    if (!pkg_url || !pkg_url[0]) {
        return -1;
    }
    if (!g_appinst_ready) {
        int init_rc = appinst_init();
        if (init_rc < 0) {
            return init_rc;
        }
    }

    MetaInfo meta;
    memset(&meta, 0, sizeof(meta));
    meta.uri = pkg_url;
    meta.ex_uri = "";
    meta.playgo_scenario_id = "";
    meta.content_id = (content_id && content_id[0]) ? content_id : "";
    meta.content_name = (title && title[0]) ? title : "LocaLeShop Package";
    meta.icon_url = (icon_url && icon_url[0]) ? icon_url : "";

    SceAppInstallPkgInfo pkg_info;
    memset(&pkg_info, 0, sizeof(pkg_info));

    /* PlayGoInfo is ~10 KB; allocate on heap to keep payload stack light */
    PlayGoInfo *playgo = (PlayGoInfo *)calloc(1, sizeof(PlayGoInfo));
    if (!playgo) {
        return -12; /* ENOMEM */
    }

    printf("[appinst] Streaming PKG: %s (title=%s)\n", pkg_url, meta.content_name);
    int rc = sceAppInstUtilInstallByPackage(&meta, &pkg_info, playgo);
    free(playgo);

    if (out_res) {
        memset(out_res, 0, sizeof(*out_res));
        out_res->rc = rc;
        memcpy(out_res->content_id, pkg_info.content_id, CONTENTID_SIZE - 1);
        out_res->content_type = pkg_info.content_type;
        out_res->content_platform = pkg_info.content_platform;
    }

    if (rc == 0) {
        ps5_notify("LocaLeShop: Streaming %s", meta.content_name);
    } else {
        ps5_notify("LocaLeShop: Install failed (0x%08X)", (unsigned int)rc);
    }

    return rc;
}

int appinst_app_exists(const char *title_id) {
    if (!title_id || !title_id[0]) {
        return 0;
    }

    pthread_mutex_lock(&g_appinst_mtx);
    if (!g_appinst_ready) {
        appinst_init();
    }
    int exists = 0;
    int rc = -1;
    if (g_appinst_ready) {
        rc = sceAppInstUtilAppExists(title_id, &exists);
    }
    pthread_mutex_unlock(&g_appinst_mtx);

    if (rc == 0) {
        return exists ? 1 : 0;
    }

    /* Filesystem fallback if IPC call fails */
    char path[256];
    struct stat st;
    snprintf(path, sizeof(path), "/user/app/%s", title_id);
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    snprintf(path, sizeof(path), "/user/appmeta/%s", title_id);
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    return 0;
}

int ps5_launch_browser(const char *url) {
    if (!url || !url[0]) {
        return -1;
    }
    if (!g_user_service_ready) {
        int urc = sceUserServiceInitialize(NULL);
        /* 0x80960003 = SCE_USER_SERVICE_ERROR_ALREADY_INITIALIZED */
        if (urc == 0 || (unsigned int)urc == 0x80960003U) {
            g_user_service_ready = 1;
        } else {
            printf("[browser] sceUserServiceInitialize returned 0x%08X\n", (unsigned int)urc);
        }
    }

    printf("[browser] Launching PS5 Web Browser -> %s\n", url);
    int rc = sceSystemServiceLaunchWebBrowser(url, NULL);
    if (rc != 0) {
        printf("[browser] sceSystemServiceLaunchWebBrowser failed: 0x%08X\n", (unsigned int)rc);
        ps5_notify("LocaLeShop: Browser launch failed (0x%08X)", (unsigned int)rc);
    }
    return rc;
}

int localeshop_load_server_url(char *out_url, size_t out_sz, const char *fallback_url) {
    if (!out_url || out_sz == 0) return -1;
    out_url[0] = '\0';

    FILE *f = fopen(LOCALESHOP_CFG_PATH, "r");
    if (f) {
        char line[512];
        if (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (line[0]) {
                if (strncmp(line, "http://", 7) == 0 || strncmp(line, "https://", 8) == 0) {
                    snprintf(out_url, out_sz, "%s", line);
                } else {
                    snprintf(out_url, out_sz, "http://%s/", line);
                }
            }
        }
        fclose(f);
    }

    if (!out_url[0] && fallback_url && fallback_url[0]) {
        snprintf(out_url, out_sz, "%s", fallback_url);
    }
    return out_url[0] ? 0 : -1;
}

void localeshop_save_server_url_from_uri(const char *uri) {
    if (!uri || !uri[0]) return;
    const char *scheme_end = strstr(uri, "://");
    if (!scheme_end) return;
    const char *host_start = scheme_end + 3;
    const char *path_start = strchr(host_start, '/');

    char base_url[512];
    if (path_start) {
        size_t len = (size_t)(path_start - uri);
        if (len >= sizeof(base_url) - 2) len = sizeof(base_url) - 2;
        memcpy(base_url, uri, len);
        base_url[len] = '/';
        base_url[len + 1] = '\0';
    } else {
        snprintf(base_url, sizeof(base_url), "%s/", uri);
    }

    FILE *f = fopen(LOCALESHOP_CFG_PATH, "w");
    if (f) {
        fprintf(f, "%s\n", base_url);
        fclose(f);
    }
}

static int write_all_file(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

static int remount_system_ex_rw(void) {
    struct iovec iov[] = {
        IOVEC_ENTRY("from"),      IOVEC_ENTRY("/dev/ssd0.system_ex"),
        IOVEC_ENTRY("fspath"),    IOVEC_ENTRY("/system_ex"),
        IOVEC_ENTRY("fstype"),    IOVEC_ENTRY("exfatfs"),
        IOVEC_ENTRY("large"),     IOVEC_ENTRY("yes"),
        IOVEC_ENTRY("timezone"),  IOVEC_ENTRY("static"),
        IOVEC_ENTRY("async"),     IOVEC_ENTRY(NULL),
        IOVEC_ENTRY("ignoreacl"), IOVEC_ENTRY(NULL),
    };
    return nmount(iov, (unsigned int)(sizeof(iov) / sizeof(iov[0])), MNT_UPDATE);
}

static int ensure_dir(const char *path) {
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        return 0;
    }
    return -1;
}

static int install_title_dir(const char *title_id, const char *dir) {
    /* Resolve sceAppInstUtilAppInstallTitleDir dynamically (newer firmwares removed it). */
    int (*fn_install_title_dir)(const char *, const char *, void *) = NULL;
    const char *nid = "Wudg3Xe3heE";
    uint32_t handle = 0;

    if (!kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle)) {
        fn_install_title_dir = (int (*)(const char *, const char *, void *))
            kernel_dynlib_resolve(-1, handle, nid);
    }

    if (fn_install_title_dir) {
        int rc = fn_install_title_dir(title_id, dir, NULL);
        if (rc == 0) {
            return 0;
        }
        printf("[media-tile] sceAppInstUtilAppInstallTitleDir returned 0x%08X, falling back to AppInstallAll\n", (unsigned int)rc);
    }

    return sceAppInstUtilAppInstallAll(NULL);
}

void ps5_get_media_tile_url(char *out_url, size_t out_sz) {
    if (!out_url || out_sz == 0) return;
    out_url[0] = '\0';
    FILE *f = fopen(LOCALESHOP_TILE_META_DIR "/param.json", "rb");
    if (!f) return;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);

    const char *p = strstr(buf, "\"deeplinkUri\"");
    if (!p) return;
    p = strchr(p + 13, '"');
    if (!p) return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        out_url[i++] = *p++;
    }
    out_url[i] = '\0';
}

int ps5_install_media_tile(const char *target_url, int force_reinstall) {
    static const char k_placeholder_eboot[] =
        "LocaLeShop-PS5 Media tab tile: opens the console browser via deeplinkUri\n";
    char base_url[512];
    char launch_url[600];

    if (target_url && target_url[0]) {
        snprintf(base_url, sizeof(base_url), "%s", target_url);
    } else if (localeshop_load_server_url(base_url, sizeof(base_url), "") != 0) {
        snprintf(base_url, sizeof(base_url), "http://127.0.0.1:12810/");
    }

    if (strchr(base_url, '?')) {
        snprintf(launch_url, sizeof(launch_url), "%s&tv=1", base_url);
    } else {
        snprintf(launch_url, sizeof(launch_url), "%s?tv=1", base_url);
    }

    /* Check if tile is already staged in both /system_ex/app and /user/appmeta with exact same URL */
    char current_url[600];
    ps5_get_media_tile_url(current_url, sizeof(current_url));
    if (!force_reinstall && current_url[0] && strcmp(current_url, launch_url) == 0) {
        struct stat sysex_st;
        if (stat(LOCALESHOP_TILE_SYSEX_DIR "/eboot.bin", &sysex_st) == 0) {
            printf("[media-tile] %s already installed for %s\n", LOCALESHOP_TILE_ID, launch_url);
            return 0;
        }
    }

    /* Escalate ucred authid for sceAppInstUtil title directory registration */
    kernel_set_ucred_authid(-1, 0x4801000000000013ULL);

    if (!g_appinst_ready) {
        int init_rc = appinst_init();
        if (init_rc < 0) {
            return init_rc;
        }
    }

    /* If LCLS00001 is already registered in app.db with a different URL (e.g. old v1.x server),
     * uninstall it first so PS5 app.db cleanly refreshes deeplinkUri! */
    if (appinst_app_exists(LOCALESHOP_TILE_ID)) {
        printf("[media-tile] Refreshing existing %s (was: '%s' -> now: '%s')\n",
               LOCALESHOP_TILE_ID, current_url, launch_url);
        sceAppInstUtilAppUnInstall(LOCALESHOP_TILE_ID);
    }

    /* applicationCategoryType 66048 (0x10200) registers a Media-tab deeplink Web App tile */
    char param_json[1024];
    int plen = snprintf(
        param_json,
        sizeof(param_json),
        "{\"applicationCategoryType\":66048,\"titleId\":\"%s\","
        "\"deeplinkUri\":\"%s\","
        "\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
        "\"en-US\":{\"titleName\":\"LocaLeShop\"}}}",
        LOCALESHOP_TILE_ID,
        launch_url
    );
    if (plen <= 0 || (size_t)plen >= sizeof(param_json)) {
        return -1;
    }

    size_t icon_size = (size_t)(localeshop_icon_end - localeshop_icon_data);
    size_t eboot_size = sizeof(k_placeholder_eboot) - 1;

    /* 1. Stage /system_ex/app/LCLS00001 (remounting /system_ex RW if needed) */
    if (mkdir(LOCALESHOP_TILE_SYSEX_DIR, 0755) != 0 && errno == EROFS) {
        remount_system_ex_rw();
        mkdir(LOCALESHOP_TILE_SYSEX_DIR, 0755);
    }
    ensure_dir(LOCALESHOP_TILE_SYSEX_DIR "/sce_sys");
    write_all_file(LOCALESHOP_TILE_SYSEX_DIR "/sce_sys/param.json", param_json, (size_t)plen);
    write_all_file(LOCALESHOP_TILE_SYSEX_DIR "/sce_sys/icon0.png", localeshop_icon_data, icon_size);
    write_all_file(LOCALESHOP_TILE_SYSEX_DIR "/eboot.bin", k_placeholder_eboot, eboot_size);

    /* 2. Stage /user/app/LCLS00001 */
    if (ensure_dir(LOCALESHOP_TILE_APP_DIR) != 0 ||
        ensure_dir(LOCALESHOP_TILE_APP_DIR "/sce_sys") != 0) {
        printf("[media-tile] mkdir %s failed: %d\n", LOCALESHOP_TILE_APP_DIR, errno);
        return -1;
    }
    if (write_all_file(LOCALESHOP_TILE_APP_DIR "/sce_sys/param.json", param_json, (size_t)plen) != 0 ||
        write_all_file(LOCALESHOP_TILE_APP_DIR "/sce_sys/icon0.png", localeshop_icon_data, icon_size) != 0) {
        printf("[media-tile] Failed writing /user/app files\n");
        return -1;
    }
    write_all_file(LOCALESHOP_TILE_APP_DIR "/icon0.png", localeshop_icon_data, icon_size);
    write_all_file(LOCALESHOP_TILE_APP_DIR "/eboot.bin", k_placeholder_eboot, eboot_size);

    /* 3. Stage /user/appmeta/LCLS00001 */
    if (ensure_dir(LOCALESHOP_TILE_META_DIR) == 0) {
        write_all_file(LOCALESHOP_TILE_META_DIR "/param.json", param_json, (size_t)plen);
        write_all_file(LOCALESHOP_TILE_META_DIR "/icon0.png", localeshop_icon_data, icon_size);
    }

    /* 4. Register in PS5 app.db via libSceAppInstUtil */
    int rc = install_title_dir(LOCALESHOP_TILE_ID, "/user/app/");
    if (rc == 0) {
        printf("[media-tile] Installed Media tab tile %s -> %s\n", LOCALESHOP_TILE_ID, launch_url);
        ps5_notify("LocaLeShop: Icon added to Media tab");
    } else {
        printf("[media-tile] Failed installing tile %s: 0x%08X\n", LOCALESHOP_TILE_ID, (unsigned int)rc);
        ps5_notify("LocaLeShop: Media icon install failed (0x%08X)", (unsigned int)rc);
    }
    return rc;
}
