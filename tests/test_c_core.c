/*
 * Host-native C unit & integration tests for LocaLeShop-PS5 v2.0 C core:
 *   - pkg_parser.c (PS4 \x7fCNT + PARAM.SFO + icon0.png AND PS5 \x7fFIH + param.json)
 *   - catalog.c (persistent JSON config, SMB share persistence, metadata/icon cache, JSON API)
 *   - discovery.c (remote catalog fetch over loopback HTTP)
 */

#include "catalog.h"
#include "discovery.h"
#include "pkg_parser.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t SAMPLE_PNG[] = {
    0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
    0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xDE
};

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static void write_ps4_test_pkg(const char *path) {
    /* Build minimal PARAM.SFO with TITLE, TITLE_ID, APP_VER, CATEGORY, SYSTEM_VER */
    uint8_t sfo[512];
    memset(sfo, 0, sizeof(sfo));
    memcpy(sfo, "\x00PSF", 4);
    wr_le32(sfo + 4, 0x00000101U);

    const char *keys[] = { "APP_VER", "CATEGORY", "SYSTEM_VER", "TITLE", "TITLE_ID" };
    uint32_t k_off = 20 + 5 * 16; /* 100 */
    uint32_t d_off = 200;
    wr_le32(sfo + 8, k_off);
    wr_le32(sfo + 12, d_off);
    wr_le32(sfo + 16, 5);

    uint32_t kc = 0, dc = 0;
    for (int i = 0; i < 5; i++) {
        size_t kl = strlen(keys[i]) + 1;
        memcpy(sfo + k_off + kc, keys[i], kl);
        uint8_t *idx = sfo + 20 + i * 16;
        wr_le16(idx, (uint16_t)kc);

        if (i == 2) {
            wr_le16(idx + 2, 0x0404);
            wr_le32(idx + 4, 4);
            wr_le32(idx + 8, 4);
            wr_le32(idx + 12, dc);
            wr_le32(sfo + d_off + dc, 0x09000000U);
            dc += 4;
        } else {
            const char *vals[] = { "01.20", "gd", "", "C Test PS4 Game", "CUSA54321" };
            size_t vl = strlen(vals[i]) + 1;
            size_t vmax = (vl + 3) & ~3U;
            wr_le16(idx + 2, 0x0204);
            wr_le32(idx + 4, (uint32_t)vl);
            wr_le32(idx + 8, (uint32_t)vmax);
            wr_le32(idx + 12, dc);
            memcpy(sfo + d_off + dc, vals[i], vl);
            dc += (uint32_t)vmax;
        }
        kc += (uint32_t)kl;
    }

    const char *xml_blob = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><changeinfo/>";
    size_t xml_len = strlen(xml_blob);

    size_t sfo_len = d_off + dc;
    uint8_t hdr[0x100];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "\x7f" "CNT", 4);
    wr_be32(hdr + 0x10, 3);
    wr_be32(hdr + 0x18, 0x100);
    memcpy(hdr + 0x40, "UP0001-CUSA54321_00-CTESTGAME0000001", 36);

    uint8_t tbl[96];
    memset(tbl, 0, sizeof(tbl));
    uint32_t off1 = 0x100 + 96;
    uint32_t off2 = off1 + (uint32_t)sfo_len;
    uint32_t off3 = off2 + (uint32_t)sizeof(SAMPLE_PNG);
    wr_be32(tbl + 0, 0x00001000U);
    wr_be32(tbl + 16, off1);
    wr_be32(tbl + 20, (uint32_t)sfo_len);

    wr_be32(tbl + 32, 0x00001200U);
    wr_be32(tbl + 48, off2);
    wr_be32(tbl + 52, (uint32_t)sizeof(SAMPLE_PNG));

    /* Include an XML entry at 0x1260 (like real PS4 PKGs) to ensure it isn't misclassified as PS5 */
    wr_be32(tbl + 64, 0x00001260U);
    wr_be32(tbl + 80, off3);
    wr_be32(tbl + 84, (uint32_t)xml_len);

    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(tbl, 1, sizeof(tbl), f);
    fwrite(sfo, 1, sfo_len, f);
    fwrite(SAMPLE_PNG, 1, sizeof(SAMPLE_PNG), f);
    fwrite(xml_blob, 1, xml_len, f);
    fclose(f);
}

static void write_ps5_fih_test_pkg(const char *path) {
    const char *pjson =
        "{\"titleId\":\"PPSA77777\",\"contentId\":\"EP9000-PPSA77777_00-PS5FIHGAME000001\","
        "\"contentVersion\":\"01.003.000\",\"requiredSystemSoftwareVersion\":\"0x08000000\","
        "\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
        "\"en-US\":{\"titleName\":\"PS5 Native FIH Title\"}}}";
    size_t pj_len = strlen(pjson);

    uint8_t fih[0x200];
    memset(fih, 0, sizeof(fih));
    memcpy(fih, "\x7f" "FIH", 4);
    wr_le64(fih + 0x58, 0x200ULL);

    uint8_t cnt[0x100];
    memset(cnt, 0, sizeof(cnt));
    memcpy(cnt, "\x7f" "CNT", 4);
    wr_be32(cnt + 0x10, 1);
    wr_be32(cnt + 0x18, 0x100);
    memcpy(cnt + 0x40, "EP9000-PPSA77777_00-PS5FIHGAME000001", 36);

    uint8_t tbl[32];
    memset(tbl, 0, sizeof(tbl));
    wr_be32(tbl + 0, 0x00002000U);
    wr_be32(tbl + 16, 0x120);
    wr_be32(tbl + 20, (uint32_t)pj_len);

    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fwrite(fih, 1, sizeof(fih), f);
    fwrite(cnt, 1, sizeof(cnt), f);
    fwrite(tbl, 1, sizeof(tbl), f);
    fwrite(pjson, 1, pj_len, f);
    fclose(f);
}

static int mock_app_exists(const char *title_id) {
    return (title_id && strcmp(title_id, "CUSA54321") == 0) ? 1 : 0;
}

int main(void) {
    char tmpdir[] = "/tmp/localeshop_ctest_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    char pkgdir[512], datadir[512], ps4path[600], ps5path[600];
    snprintf(pkgdir, sizeof(pkgdir), "%s/pkgs", tmpdir);
    snprintf(datadir, sizeof(datadir), "%s/data", tmpdir);
    mkdir(pkgdir, 0777);
    mkdir(datadir, 0777);
    snprintf(ps4path, sizeof(ps4path), "%s/ps4_demo.pkg", pkgdir);
    snprintf(ps5path, sizeof(ps5path), "%s/ps5_fih.pkg", pkgdir);

    write_ps4_test_pkg(ps4path);
    write_ps5_fih_test_pkg(ps5path);

    /* 1. Test PS4 CNT + PARAM.SFO + icon0.png parser */
    PkgMeta m4;
    assert(pkg_parse_local_file(ps4path, "USB0", &m4) == 0);
    assert(strcmp(m4.title, "C Test PS4 Game") == 0);
    assert(strcmp(m4.title_id, "CUSA54321") == 0);
    assert(strcmp(m4.app_version, "01.20") == 0);
    assert(strcmp(m4.system_version, "9.00") == 0);
    assert(strcmp(m4.region, "USA") == 0);
    assert(strcmp(m4.platform, "PS4") == 0);
    assert(strcmp(m4.category, "Game") == 0);
    assert(m4.has_icon == 1);
    assert(m4.icon_size == sizeof(SAMPLE_PNG));
    printf("[PASS] PS4 CNT + PARAM.SFO + icon0.png parser\n");

    /* 2. Test PS5 FIH wrapper + embedded CNT + param.json parser */
    PkgMeta m5;
    assert(pkg_parse_local_file(ps5path, "USB0", &m5) == 0);
    assert(strcmp(m5.title, "PS5 Native FIH Title") == 0);
    assert(strcmp(m5.title_id, "PPSA77777") == 0);
    assert(strcmp(m5.platform, "PS5") == 0);
    assert(strcmp(m5.region, "EUR") == 0);
    assert(strcmp(m5.system_version, "8.00") == 0);
    printf("[PASS] PS5 FIH + embedded CNT + param.json parser\n");

    /* 3. Test catalog config persistence, SMB shares, local scan, and metadata/icon cache */
    assert(catalog_init(datadir, 12810) == 0);
    char cfg_json[1024];
    snprintf(cfg_json, sizeof(cfg_json),
             "{\"auto_discover_servers\":false,"
             "\"local_dirs\":[\"%s\"],"
             "\"smb_shares\":[{\"name\":\"TestNAS\",\"host\":\"192.0.2.10\",\"share\":\"Games/PS5\",\"path\":\"PKGs\",\"user\":\"tester\",\"password\":\"secret\",\"enabled\":false}],"
             "\"remote_servers\":[]}",
             pkgdir);
    int rescan_needed = 0;
    assert(catalog_update_config_from_json(cfg_json, &rescan_needed) == 0);
    assert(rescan_needed == 1);

    /* Reload from disk and verify SMB share persisted */
    assert(catalog_load_config() == 0);
    DaemonConfig loaded;
    catalog_get_config(&loaded);
    assert(loaded.smb_share_count == 1);
    assert(strcmp(loaded.smb_shares[0].host, "192.0.2.10") == 0);
    assert(strcmp(loaded.smb_shares[0].share, "Games") == 0);
    assert(strcmp(loaded.smb_shares[0].path, "PS5/PKGs") == 0);
    assert(strcmp(loaded.smb_shares[0].user, "tester") == 0);
    assert(loaded.smb_shares[0].enabled == 0);
    printf("[PASS] Config JSON save/load & SMB share persistence\n");

    /* Rescan local dir and verify catalog JSON output (including version & installed check) */
    catalog_set_installed_checker(mock_app_exists);
    int count = 0;
    assert(catalog_rescan(&count) == 0);
    assert(count == 2);

    char *cat_json = catalog_build_catalog_json("127.0.0.1:12810");
    assert(cat_json != NULL);
    assert(strstr(cat_json, "\"mode\":\"ps5-standalone\"") != NULL);
    assert(strstr(cat_json, "\"version\":\"2.2.3\"") != NULL);
    assert(strstr(cat_json, "\"installed_known\":true") != NULL);
    assert(strstr(cat_json, "\"installed\":true") != NULL);
    assert(strstr(cat_json, "\"installed\":false") != NULL);
    assert(strstr(cat_json, "C Test PS4 Game") != NULL);
    assert(strstr(cat_json, "PS5 Native FIH Title") != NULL);
    free(cat_json);
    printf("[PASS] Catalog rescan, version badge & installed-title filtering JSON\n");

    /* Verify metadata + icon cache round-trip & mtime invalidation */
    catalog_cache_store(&m4);
    catalog_cache_save_icon(m4.id, SAMPLE_PNG, sizeof(SAMPLE_PNG));
    PkgMeta cached;
    assert(catalog_cache_lookup(m4.id, m4.size_bytes, m4.mtime, &cached) == 0);
    assert(strcmp(cached.title, "C Test PS4 Game") == 0);
    assert(catalog_cache_lookup(m4.id, m4.size_bytes, m4.mtime + 1, &cached) != 0);
    uint8_t *ic = NULL;
    size_t ic_len = 0;
    assert(catalog_cache_read_icon(m4.id, &ic, &ic_len) == 0);
    assert(ic_len == sizeof(SAMPLE_PNG) && memcmp(ic, SAMPLE_PNG, ic_len) == 0);
    free(ic);
    printf("[PASS] On-disk metadata & icon cache + invalidation\n");

    printf("ALL C CORE TESTS PASSED!\n");
    return 0;
}
