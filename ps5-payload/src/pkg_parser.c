/*
 * LocaLeShop-PS5 — Native C PS4/PS5 PKG Header & Metadata Parser.
 *
 * Parity port of server/pkg_parser.py using an abstract positioned-read callback
 * so the exact same parser inspects both local/USB files (pread) and remote
 * SMB2/SMB3 shares (smb2_pread) without downloading multi-GB packages.
 */

#include "pkg_parser.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRY_ID_PARAM_SFO      0x00001000U
#define ENTRY_ID_ICON0_PNG      0x00001200U
#define ENTRY_ID_PIC1_PNG       0x00001202U
#define ENTRY_ID_PS5_PIC0_PNG   0x00001220U
#define ENTRY_ID_PARAM_JSON_ALT 0x00001260U
#define ENTRY_ID_PARAM_JSON     0x00002000U

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static void str_trim_copy(char *dst, size_t dst_sz, const char *src, size_t src_len) {
    if (!dst || dst_sz == 0) return;
    while (src_len > 0 && (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n' || *src == '\0')) {
        src++;
        src_len--;
    }
    while (src_len > 0 && (src[src_len - 1] == ' ' || src[src_len - 1] == '\t' ||
                           src[src_len - 1] == '\r' || src[src_len - 1] == '\n' ||
                           src[src_len - 1] == '\0')) {
        src_len--;
    }
    if (src_len >= dst_sz) {
        src_len = dst_sz - 1;
    }
    memcpy(dst, src, src_len);
    dst[src_len] = '\0';
}

void pkg_make_id(const char *unique_key, char out_id[24]) {
    /* 64-bit FNV-1a hash -> 16 lowercase hex chars (stable across runs) */
    uint64_t h = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)(unique_key ? unique_key : "");
    while (*p) {
        h ^= (uint64_t)(*p++);
        h *= 1099511628211ULL;
    }
    snprintf(out_id, 24, "%016llx", (unsigned long long)h);
}

void pkg_format_bytes(uint64_t num, char *out, size_t out_sz) {
    static const char *units[] = { "B", "KB", "MB", "GB", "TB" };
    double val = (double)num;
    int u = 0;
    while (val >= 1024.0 && u < 4) {
        val /= 1024.0;
        u++;
    }
    if (u == 0) {
        snprintf(out, out_sz, "%llu B", (unsigned long long)num);
    } else {
        snprintf(out, out_sz, "%.2f %s", val, units[u]);
    }
}

static const char *map_region(const char *content_id) {
    if (!content_id || strlen(content_id) < 2) return "";
    char a = (char)toupper((unsigned char)content_id[0]);
    char b = (char)toupper((unsigned char)content_id[1]);
    if (a == 'U' && b == 'P') return "USA";
    if (a == 'E' && b == 'P') return "EUR";
    if (a == 'J' && b == 'P') return "JPN";
    if (a == 'H' && b == 'P') return "ASIA";
    if (a == 'K' && b == 'P') return "KOR";
    if (a == 'I' && b == 'P') return "INTL";
    if (a == 'I' && b == 'V') return "HB";
    return "";
}

static const char *map_category(const char *cat_code) {
    if (!cat_code || !cat_code[0]) return "Game";
    if (strcmp(cat_code, "gd") == 0 || strcmp(cat_code, "gde") == 0 || strcmp(cat_code, "gdc") == 0) return "Game";
    if (strcmp(cat_code, "gp") == 0) return "Update";
    if (strcmp(cat_code, "ac") == 0) return "DLC";
    if (strcmp(cat_code, "gda") == 0 || strcmp(cat_code, "gdb") == 0) return "Homebrew";
    if (strcmp(cat_code, "gdd") == 0) return "Demo";
    if (strcmp(cat_code, "gdo") == 0 || strcmp(cat_code, "app") == 0) return "App";
    return "Game";
}

static void format_sys_ver_u32(uint32_t raw, char *out, size_t out_sz) {
    if (raw == 0) {
        out[0] = '\0';
        return;
    }
    unsigned int major = (raw >> 24) & 0xFFU;
    unsigned int minor = (raw >> 16) & 0xFFU;
    snprintf(out, out_sz, "%x.%02x", major, minor);
}

static void format_sys_ver_str(const char *raw, char *out, size_t out_sz) {
    if (!raw || !raw[0]) return;
    if ((raw[0] == '0') && (raw[1] == 'x' || raw[1] == 'X')) {
        unsigned long v = strtoul(raw, NULL, 16);
        if (v > 0) {
            format_sys_ver_u32((uint32_t)v, out, out_sz);
            return;
        }
    }
    str_trim_copy(out, out_sz, raw, strlen(raw));
}

static int is_image_magic(const uint8_t *sig, size_t n) {
    if (n >= 8 && memcmp(sig, "\x89PNG\r\n\x1a\n", 8) == 0) return 1;
    if (n >= 3 && sig[0] == 0xFF && sig[1] == 0xD8 && sig[2] == 0xFF) return 1;
    return 0;
}

static void fallback_title_from_filename(const char *filename, char *out, size_t out_sz) {
    if (!filename || !filename[0]) {
        snprintf(out, out_sz, "Unknown Package");
        return;
    }
    const char *dot = strrchr(filename, '.');
    size_t len = dot && dot > filename ? (size_t)(dot - filename) : strlen(filename);
    if (len >= out_sz) len = out_sz - 1;
    for (size_t i = 0; i < len; i++) {
        out[i] = (filename[i] == '_') ? ' ' : filename[i];
    }
    out[len] = '\0';
}

static void parse_param_sfo_blob(const uint8_t *data, size_t len, PkgMeta *meta) {
    if (len < 20 || memcmp(data, "\x00PSF", 4) != 0) {
        return;
    }
    uint32_t key_table_off = rd_le32(data + 8);
    uint32_t data_table_off = rd_le32(data + 12);
    uint32_t entry_count = rd_le32(data + 16);
    if (entry_count > 1024) entry_count = 1024;

    for (uint32_t i = 0; i < entry_count; i++) {
        size_t base = 20 + (size_t)i * 16;
        if (base + 16 > len) break;

        uint16_t key_off = rd_le16(data + base);
        uint16_t data_fmt = rd_le16(data + base + 2);
        uint32_t data_len = rd_le32(data + base + 4);
        uint32_t data_off = rd_le32(data + base + 12);

        size_t kstart = (size_t)key_table_off + key_off;
        if (kstart >= len) continue;
        size_t kend = kstart;
        while (kend < len && data[kend] != '\0') kend++;
        if (kend >= len) continue;

        const char *key = (const char *)(data + kstart);
        size_t vstart = (size_t)data_table_off + data_off;
        if (vstart > len || data_len > len - vstart) continue;

        if (data_fmt == 0x0004 || data_fmt == 0x0204) {
            const char *val = (const char *)(data + vstart);
            if (strcmp(key, "TITLE") == 0) {
                str_trim_copy(meta->title, sizeof(meta->title), val, data_len);
            } else if (strcmp(key, "TITLE_ID") == 0) {
                str_trim_copy(meta->title_id, sizeof(meta->title_id), val, data_len);
            } else if (strcmp(key, "CONTENT_ID") == 0) {
                str_trim_copy(meta->content_id, sizeof(meta->content_id), val, data_len);
            } else if (strcmp(key, "VERSION") == 0) {
                str_trim_copy(meta->version, sizeof(meta->version), val, data_len);
            } else if (strcmp(key, "APP_VER") == 0) {
                str_trim_copy(meta->app_version, sizeof(meta->app_version), val, data_len);
            } else if (strcmp(key, "CATEGORY") == 0) {
                char code[16];
                str_trim_copy(code, sizeof(code), val, data_len);
                for (size_t c = 0; code[c]; c++) code[c] = (char)tolower((unsigned char)code[c]);
                snprintf(meta->category_code, sizeof(meta->category_code), "%s", code);
                snprintf(meta->category, sizeof(meta->category), "%s", map_category(code));
            }
        } else if (data_fmt == 0x0404 && data_len >= 4) {
            if (strcmp(key, "SYSTEM_VER") == 0) {
                uint32_t sv = rd_le32(data + vstart);
                format_sys_ver_u32(sv, meta->system_version, sizeof(meta->system_version));
            }
        }
    }

    if (strncasecmp(meta->title_id, "PPSA", 4) == 0) {
        snprintf(meta->platform, sizeof(meta->platform), "PS5");
    } else {
        snprintf(meta->platform, sizeof(meta->platform), "PS4");
    }

    if (meta->title_id[0] &&
        strncasecmp(meta->title_id, "CUSA", 4) != 0 &&
        strncasecmp(meta->title_id, "PPSA", 4) != 0) {
        if (strcmp(meta->category, "Game") == 0) {
            snprintf(meta->category, sizeof(meta->category), "Homebrew");
        }
    }
}

/* Minimal JSON string extractor inside a bounded buffer (for PS5 param.json). */
static int json_find_str_in(const char *start, const char *end, const char *key, char *out, size_t out_sz) {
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
                            case 'n': out[j++] = ' '; break;
                            case 'r': break;
                            case 't': out[j++] = ' '; break;
                            default:  out[j++] = *q;  break;
                        }
                    } else {
                        out[j++] = *q;
                    }
                    q++;
                }
                out[j] = '\0';
                return 1;
            }
            /* Also allow numeric/bare tokens for fields like applicationCategoryType */
            if (q < end && *q != '{' && *q != '[') {
                size_t j = 0;
                while (q < end && *q != ',' && *q != '}' && *q != ']' &&
                       *q != ' ' && *q != '\r' && *q != '\n' && j + 1 < out_sz) {
                    out[j++] = *q++;
                }
                out[j] = '\0';
                return j > 0;
            }
        }
        p = hit + 1;
    }
    return 0;
}

static void parse_param_json_blob(const uint8_t *data, size_t len, PkgMeta *meta) {
    /* Entry 0x1260 can be XML (e.g. changeinfo.xml / pronunciation.xml) in PS4 PKGs!
     * Only parse if the blob is actually a JSON object containing PS5 param.json keys. */
    size_t off = 0;
    while (off < len && (data[off] == ' ' || data[off] == '\t' || data[off] == '\r' || data[off] == '\n')) {
        off++;
    }
    if (off >= len || data[off] != '{') {
        return;
    }

    char *txt = (char *)malloc(len + 1);
    if (!txt) return;
    memcpy(txt, data, len);
    txt[len] = '\0';
    const char *end = txt + len;

    if (!strstr(txt, "\"titleId\"") && !strstr(txt, "\"localizedParameters\"") &&
        !strstr(txt, "\"contentId\"") && !strstr(txt, "\"applicationCategoryType\"")) {
        free(txt);
        return;
    }

    snprintf(meta->platform, sizeof(meta->platform), "PS5");

    char buf[256];
    if (json_find_str_in(txt, end, "titleId", buf, sizeof(buf)) && buf[0]) {
        str_trim_copy(meta->title_id, sizeof(meta->title_id), buf, strlen(buf));
    }
    if (json_find_str_in(txt, end, "contentId", buf, sizeof(buf)) && buf[0]) {
        str_trim_copy(meta->content_id, sizeof(meta->content_id), buf, strlen(buf));
    }
    if (json_find_str_in(txt, end, "contentVersion", buf, sizeof(buf)) && buf[0]) {
        str_trim_copy(meta->app_version, sizeof(meta->app_version), buf, strlen(buf));
    }
    if (json_find_str_in(txt, end, "masterVersion", buf, sizeof(buf)) && buf[0]) {
        str_trim_copy(meta->version, sizeof(meta->version), buf, strlen(buf));
    }
    if (json_find_str_in(txt, end, "requiredSystemSoftwareVersion", buf, sizeof(buf)) && buf[0]) {
        format_sys_ver_str(buf, meta->system_version, sizeof(meta->system_version));
    } else if (json_find_str_in(txt, end, "sdkVersion", buf, sizeof(buf)) && buf[0]) {
        format_sys_ver_str(buf, meta->system_version, sizeof(meta->system_version));
    }

    /* Extract localized titleName (prefer defaultLanguage -> en-US -> any titleName) */
    char def_lang[32] = "en-US";
    json_find_str_in(txt, end, "defaultLanguage", def_lang, sizeof(def_lang));

    int found_title = 0;
    const char *loc = strstr(txt, "\"localizedParameters\"");
    if (loc) {
        char lang_key[48];
        snprintf(lang_key, sizeof(lang_key), "\"%s\"", def_lang);
        const char *lang_pos = strstr(loc, lang_key);
        if (!lang_pos) lang_pos = strstr(loc, "\"en-US\"");
        if (lang_pos) {
            const char *blk_end = strchr(lang_pos, '}');
            if (blk_end && json_find_str_in(lang_pos, blk_end, "titleName", buf, sizeof(buf)) && buf[0]) {
                str_trim_copy(meta->title, sizeof(meta->title), buf, strlen(buf));
                found_title = 1;
            }
        }
        if (!found_title && json_find_str_in(loc, end, "titleName", buf, sizeof(buf)) && buf[0]) {
            str_trim_copy(meta->title, sizeof(meta->title), buf, strlen(buf));
            found_title = 1;
        }
    }
    if (!found_title && json_find_str_in(txt, end, "titleName", buf, sizeof(buf)) && buf[0]) {
        str_trim_copy(meta->title, sizeof(meta->title), buf, strlen(buf));
    }

    if (json_find_str_in(txt, end, "applicationCategoryType", buf, sizeof(buf))) {
        char low[64];
        size_t n = strlen(buf);
        if (n >= sizeof(low)) n = sizeof(low) - 1;
        for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)buf[i]);
        low[n] = '\0';
        if (strstr(low, "homebrew")) {
            snprintf(meta->category, sizeof(meta->category), "Homebrew");
        } else {
            snprintf(meta->category, sizeof(meta->category), "PS5 Game");
        }
    } else {
        snprintf(meta->category, sizeof(meta->category), "PS5 Game");
    }

    free(txt);
}

static int read_exact(PkgReadFn read_fn, void *ctx, uint64_t offset, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read_fn(ctx, offset + done, p + done, len - done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int pkg_parse_from_reader(
    PkgReadFn read_fn,
    void *ctx,
    uint64_t file_size,
    int64_t mtime,
    const char *filename,
    const char *unique_key,
    PkgMeta *out
) {
    if (!read_fn || !out) return -1;
    memset(out, 0, sizeof(*out));

    pkg_make_id(unique_key ? unique_key : filename, out->id);
    snprintf(out->filename, sizeof(out->filename), "%s", filename ? filename : "package.pkg");
    out->size_bytes = file_size;
    out->mtime = mtime;
    fallback_title_from_filename(out->filename, out->title, sizeof(out->title));
    snprintf(out->category, sizeof(out->category), "Game");
    snprintf(out->platform, sizeof(out->platform), "PS4/PS5");

    if (file_size < 0x100) {
        return 0; /* Keep visible with fallback metadata */
    }

    uint8_t lead[0x100];
    if (read_exact(read_fn, ctx, 0, lead, sizeof(lead)) != 0) {
        return -1;
    }

    uint8_t hdr[0x100];
    uint64_t cnt_base = 0;
    int is_ps5 = 0;

    if (memcmp(lead, "\x7f" "CNT", 4) == 0) {
        memcpy(hdr, lead, sizeof(hdr));
    } else if (memcmp(lead, "\x7f" "FIH", 4) == 0 || memcmp(lead, "\x7f" "LIH", 4) == 0) {
        is_ps5 = 1;
        cnt_base = rd_le64(lead + 0x58);
        if (cnt_base == 0 || cnt_base + 0x100 > file_size) {
            return 0;
        }
        if (read_exact(read_fn, ctx, cnt_base, hdr, sizeof(hdr)) != 0) {
            return 0;
        }
        if (memcmp(hdr, "\x7f" "CNT", 4) != 0) {
            return 0;
        }
    } else {
        return 0;
    }

    if (is_ps5) {
        snprintf(out->platform, sizeof(out->platform), "PS5");
        snprintf(out->category, sizeof(out->category), "PS5 Game");
    }

    uint32_t entry_count = rd_be32(hdr + 0x10);
    uint32_t table_offset = rd_be32(hdr + 0x18);

    char cid[40];
    memset(cid, 0, sizeof(cid));
    memcpy(cid, hdr + 0x40, 36);
    str_trim_copy(out->content_id, sizeof(out->content_id), cid, strlen(cid));

    if (out->content_id[0]) {
        snprintf(out->region, sizeof(out->region), "%s", map_region(out->content_id));
        const char *dash = strchr(out->content_id, '-');
        if (dash) {
            dash++;
            const char *under = strchr(dash, '_');
            size_t tlen = under ? (size_t)(under - dash) : strlen(dash);
            str_trim_copy(out->title_id, sizeof(out->title_id), dash, tlen);
        }
    }

    uint64_t abs_table = cnt_base + (uint64_t)table_offset;
    if (entry_count == 0 || entry_count > 4096 || abs_table + (uint64_t)entry_count * 32ULL > file_size) {
        return 0;
    }

    size_t tbl_bytes_len = (size_t)entry_count * 32U;
    uint8_t *tbl = (uint8_t *)malloc(tbl_bytes_len);
    if (!tbl) return 0;

    if (read_exact(read_fn, ctx, abs_table, tbl, tbl_bytes_len) != 0) {
        free(tbl);
        return 0;
    }

    for (uint32_t i = 0; i < entry_count; i++) {
        const uint8_t *e = tbl + (size_t)i * 32U;
        uint32_t eid = rd_be32(e);
        uint32_t data_off = rd_be32(e + 16);
        uint32_t data_sz = rd_be32(e + 20);
        uint64_t abs_off = cnt_base + (uint64_t)data_off;

        if (data_sz == 0 || abs_off + data_sz > file_size) continue;

        if (eid == ENTRY_ID_PARAM_SFO && data_sz <= 1024 * 1024) {
            uint8_t *blob = (uint8_t *)malloc(data_sz);
            if (blob) {
                if (read_exact(read_fn, ctx, abs_off, blob, data_sz) == 0) {
                    parse_param_sfo_blob(blob, data_sz, out);
                }
                free(blob);
            }
        } else if ((eid == ENTRY_ID_PARAM_JSON || eid == ENTRY_ID_PARAM_JSON_ALT) && data_sz <= 2 * 1024 * 1024) {
            uint8_t *blob = (uint8_t *)malloc(data_sz);
            if (blob) {
                if (read_exact(read_fn, ctx, abs_off, blob, data_sz) == 0) {
                    parse_param_json_blob(blob, data_sz, out);
                }
                free(blob);
            }
        } else if (eid == ENTRY_ID_ICON0_PNG && data_sz <= 8 * 1024 * 1024 && !out->has_icon) {
            uint8_t sig[8];
            if (read_exact(read_fn, ctx, abs_off, sig, sizeof(sig)) == 0 && is_image_magic(sig, sizeof(sig))) {
                out->has_icon = 1;
                out->icon_offset = abs_off;
                out->icon_size = data_sz;
            }
        } else if ((eid == ENTRY_ID_PIC1_PNG || eid == ENTRY_ID_PS5_PIC0_PNG) && data_sz <= 24 * 1024 * 1024 && !out->has_banner) {
            uint8_t sig[8];
            if (read_exact(read_fn, ctx, abs_off, sig, sizeof(sig)) == 0 && is_image_magic(sig, sizeof(sig))) {
                out->has_banner = 1;
                out->banner_offset = abs_off;
                out->banner_size = data_sz;
            }
        }
    }

    free(tbl);

    /* Safety guard: CUSA titles in non-FIH containers are always PS4, never PS5 */
    if (!is_ps5 && strncasecmp(out->title_id, "CUSA", 4) == 0) {
        snprintf(out->platform, sizeof(out->platform), "PS4");
        if (strcmp(out->category, "PS5 Game") == 0) {
            snprintf(out->category, sizeof(out->category), "Game");
        }
    }
    return 0;
}

static ssize_t posix_pread_cb(void *ctx, uint64_t offset, void *buf, size_t len) {
    int fd = *(int *)ctx;
    return pread(fd, buf, len, (off_t)offset);
}

int pkg_parse_local_file(const char *filepath, const char *source_label, PkgMeta *out) {
    if (!filepath || !out) return -1;

    struct stat st;
    if (stat(filepath, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }

    int fd = open(filepath, O_RDONLY);
    if (fd < 0) return -1;

    const char *slash = strrchr(filepath, '/');
    const char *fname = slash ? slash + 1 : filepath;

    char key[1200];
    snprintf(key, sizeof(key), "local:%s", filepath);

    int rc = pkg_parse_from_reader(
        posix_pread_cb,
        &fd,
        (uint64_t)st.st_size,
        (int64_t)st.st_mtime,
        fname,
        key,
        out
    );
    close(fd);

    if (rc == 0) {
        out->source_type = PKG_SRC_LOCAL;
        snprintf(out->local_path, sizeof(out->local_path), "%s", filepath);
        snprintf(out->source_label, sizeof(out->source_label), "%s",
                 (source_label && source_label[0]) ? source_label : "Local");
    }
    return rc;
}
