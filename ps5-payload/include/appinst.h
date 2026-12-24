#ifndef LOCALESHOP_APPINST_H
#define LOCALESHOP_APPINST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOCALESHOP_VERSION    "2.2.3"

#define CONTENTID_SIZE        0x30
#define PLAYGOSCENARIOID_SIZE 3
#define LANGUAGE_SIZE         8
#define NUM_LANGUAGES         30
#define NUM_IDS               64

typedef char content_id_t[CONTENTID_SIZE];
typedef char playgo_scenario_id_t[PLAYGOSCENARIOID_SIZE];
typedef char language_t[LANGUAGE_SIZE];

/* PS5 libSceAppInstUtil.sprx MetaInfo parameter struct.
 * NOTE: On modern PS5 firmwares (incl. 10.x+), MetaInfo is >= 0x70 bytes; passing only
 * the first 6 pointers (0x30 bytes) lets libSceAppInstUtil read trailing stack garbage
 * (e.g. patch/slot flags) and reject installs with 0x80B2116F! Always zero-pad past 0x70. */
typedef struct {
    const char *uri;                 /* Must be <= 127 bytes (e.g. "http://127.0.0.1:12810/pkg/<id>/pkg.pkg") */
    const char *ex_uri;              /* Extended URI (usually "") */
    const char *playgo_scenario_id;  /* PlayGo scenario ID (usually "") */
    const char *content_id;          /* Optional content ID ("" lets PS5 parse from PKG) */
    const char *content_name;        /* Display title shown in PS5 Downloads/Notifications */
    const char *icon_url;            /* Optional HTTP PNG icon URL */
    unsigned char reserved[0x90];    /* Zero-initialized trailing fields (covers >= 0x70 byte MetaInfo) */
} MetaInfo;

/* PS5 libSceAppInstUtil.sprx output struct */
typedef struct {
    content_id_t content_id;
    int32_t content_type;
    int32_t content_platform;
    unsigned char reserved[64];
} SceAppInstallPkgInfo;

/* PS5 libSceAppInstUtil.sprx PlayGo configuration struct */
typedef struct {
    language_t languages[NUM_LANGUAGES];
    playgo_scenario_id_t playgo_scenario_ids[NUM_IDS];
    content_id_t content_ids[NUM_IDS];
    unsigned char reserved[6480];
} PlayGoInfo;

typedef struct {
    int32_t rc;
    char content_id[CONTENTID_SIZE];
    int32_t content_type;
    int32_t content_platform;
} AppInstResult;

/* Initialize libSceAppInstUtil.sprx and resolve native symbols. */
int appinst_init(void);

/* Trigger an HTTP stream-install on PS5 via sceAppInstUtilInstallByPackage. */
int appinst_install_url(
    const char *pkg_url,
    const char *title,
    const char *content_id,
    const char *icon_url,
    AppInstResult *out_res
);

/* Check whether a Title ID (e.g. CUSA12345, PPSA01234) is currently installed on PS5. Returns 1 if installed, 0 if not. */
int appinst_app_exists(const char *title_id);

/* Display a native PS5 system toast notification. */
void ps5_notify(const char *fmt, ...);

/* Launch the native PS5 Web Browser to the given HTTP URL. */
int ps5_launch_browser(const char *url);

/* Install/update the LocaLeShop deeplink icon in the PS5 Media tab (Title ID LCLS00001). */
int ps5_install_media_tile(const char *target_url, int force_reinstall);

/* Read currently registered deeplinkUri from /user/appmeta/LCLS00001/param.json. */
void ps5_get_media_tile_url(char *out_url, size_t out_sz);

/* Load/save the LocaLeShop server base URL in /data/localeshop.cfg. */
int localeshop_load_server_url(char *out_url, size_t out_sz, const char *fallback_url);
void localeshop_save_server_url_from_uri(const char *uri);

/* Check if the local LocaLeShop daemon is already listening on 127.0.0.1:12810. */
int localeshop_daemon_is_running(void);

/* Run the LocaLeShop HTTP daemon loop (blocking). */
int localeshop_daemon_run(void);

#ifdef __cplusplus
}
#endif

#endif /* LOCALESHOP_APPINST_H */
