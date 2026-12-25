// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "log.h"

#define CONFIG_MAX_BYTES (64u * 1024u)

static const char DEFAULT_CONFIG_TEXT[] =
    "[guard]\r\n"
    "start_mode=2\r\n"
    "gfx_min_mhz=auto\r\n"
    "\r\n"
    "[mode1]\r\n"
    "name=QUIET\r\n"
    "gfx_max_mhz=1720\r\n"
    "ppt_limit_mw=70000\r\n"
    "\r\n"
    "[mode2]\r\n"
    "name=BALANCED\r\n"
    "gfx_max_mhz=1940\r\n"
    "ppt_limit_mw=80000\r\n"
    "\r\n"
    "[mode3]\r\n"
    "name=PERFORMANCE\r\n"
    "gfx_max_mhz=2200\r\n"
    "ppt_limit_mw=100000\r\n"
    "\r\n"
    "[log]\r\n"
    "enabled=0\r\n"
    "\r\n"
    "[ui]\r\n"
    "language=auto\r\n"
    "name=amd\r\n"
    "hotkey=Alt+Shift+Q\r\n";

static int ParseUint(const char *s, size_t n, uint32_t *out)
{
    unsigned long v = 0;
    size_t i;

    if (n == 0)
        return 0;
    for (i = 0; i < n; i++) {
        unsigned int d;

        if (s[i] < '0' || s[i] > '9')
            return 0;
        d = (unsigned int)(s[i] - '0');
        if (v > (ULONG_MAX - d) / 10)
            return 0;
        v = v * 10 + d;
    }
    if (v > UINT32_MAX)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static void Trim(const char **start, const char **end)
{
    while (*start < *end && (**start == ' ' || **start == '\t' || **start == '\r'))
        (*start)++;
    while (*end > *start && ((*end)[-1] == ' ' || (*end)[-1] == '\t' || (*end)[-1] == '\r'))
        (*end)--;
}

static int KeyIs(const char *s, size_t n, const char *key)
{
    return strlen(key) == n && memcmp(s, key, n) == 0;
}

static int ConfigFail(char *text, char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(err, errsz, fmt, ap);
    va_end(ap);
    free(text);
    return 0;
}

static char *DecodeUtf16(const char *raw, size_t raw_len, char *err, size_t errsz)
{
    size_t units, i;
    wchar_t *wide;
    char *text;
    int bytes;

    if ((raw_len - 2) % 2 != 0) {
        snprintf(err, errsz, "malformed UTF-16 config");
        return NULL;
    }
    units = (raw_len - 2) / 2;
    wide = malloc((units + 1) * sizeof(wchar_t));
    if (!wide) {
        snprintf(err, errsz, "out of memory decoding config");
        return NULL;
    }
    for (i = 0; i < units; i++) {
        unsigned int lo = (unsigned char)raw[2 + i * 2];
        unsigned int hi = (unsigned char)raw[3 + i * 2];

        wide[i] = (wchar_t)(lo | (hi << 8));
        if (wide[i] == 0) {
            snprintf(err, errsz, "config contains NUL bytes");
            free(wide);
            return NULL;
        }
    }
    wide[units] = L'\0';
    bytes = WideCharToMultiByte(CP_UTF8, 0, wide, (int)units, NULL, 0, NULL, NULL);
    if (bytes <= 0) {
        snprintf(err, errsz, "cannot decode UTF-16 config");
        free(wide);
        return NULL;
    }
    text = malloc((size_t)bytes + 1);
    if (!text) {
        snprintf(err, errsz, "out of memory decoding config");
        free(wide);
        return NULL;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, wide, (int)units, text, bytes, NULL, NULL) != bytes) {
        snprintf(err, errsz, "cannot decode UTF-16 config");
        free(wide);
        free(text);
        return NULL;
    }
    free(wide);
    text[bytes] = '\0';
    return text;
}

static int ReadConfigText(char **text_out, char *err, size_t errsz)
{
    HANDLE h;
    LARGE_INTEGER size;
    char *raw;
    char *text;
    DWORD total = 0;
    size_t raw_len, i, out_len = 0;

    h = CreateFileA(NQGUARD_CONFIG_PATH, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        snprintf(err, errsz, "cannot open config (error %lu)", GetLastError());
        return 0;
    }
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > CONFIG_MAX_BYTES) {
        snprintf(err, errsz, "config file is empty or larger than %u bytes", CONFIG_MAX_BYTES);
        CloseHandle(h);
        return 0;
    }
    raw_len = (size_t)size.QuadPart;
    raw = malloc(raw_len + 1);
    text = malloc(raw_len + 1);
    if (!raw || !text) {
        snprintf(err, errsz, "out of memory reading config");
        free(raw);
        free(text);
        CloseHandle(h);
        return 0;
    }
    while (total < raw_len) {
        DWORD got = 0;

        if (!ReadFile(h, raw + total, (DWORD)(raw_len - total), &got, NULL) || got == 0)
            break;
        total += got;
    }
    CloseHandle(h);
    if (total != raw_len) {
        snprintf(err, errsz, "short read from config");
        free(raw);
        free(text);
        return 0;
    }
    raw[raw_len] = '\0';

    if (raw_len >= 2 && (unsigned char)raw[0] == 0xff && (unsigned char)raw[1] == 0xfe) {
        char *decoded = DecodeUtf16(raw, raw_len, err, errsz);

        if (!decoded) {
            free(raw);
            free(text);
            return 0;
        }
        free(raw);
        free(text);
        *text_out = decoded;
        return 1;
    } else {
        i = (raw_len >= 3 && (unsigned char)raw[0] == 0xef &&
             (unsigned char)raw[1] == 0xbb && (unsigned char)raw[2] == 0xbf) ? 3 : 0;
        for (; i < raw_len; i++) {
            unsigned char c = (unsigned char)raw[i];

            if (c == 0) {
                snprintf(err, errsz, "config contains NUL bytes");
                free(raw);
                free(text);
                return 0;
            }
            text[out_len++] = (char)c;
        }
    }
    text[out_len] = '\0';
    free(raw);
    *text_out = text;
    return 1;
}

void ConfigDefaults(struct nqguard_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->gfx_min_mhz = NQGUARD_GFX_AUTO;
    cfg->start_mode = 2;
    cfg->log_enabled = 0;
    strcpy(cfg->modes[0].name, "QUIET");
    cfg->modes[0].gfx_max_mhz = 1720;
    cfg->modes[0].ppt_limit_mw = 70000;
    strcpy(cfg->modes[1].name, "BALANCED");
    cfg->modes[1].gfx_max_mhz = 1940;
    cfg->modes[1].ppt_limit_mw = 80000;
    strcpy(cfg->modes[2].name, "PERFORMANCE");
    cfg->modes[2].gfx_max_mhz = 2200;
    cfg->modes[2].ppt_limit_mw = 100000;
}

void ConfigEnsureFile(void)
{
    HANDLE h;
    DWORD written = 0;
    DWORD len = (DWORD)strlen(DEFAULT_CONFIG_TEXT);

    CreateDirectoryA(NQGUARD_DATA_DIR, NULL);
    h = CreateFileA(NQGUARD_CONFIG_PATH, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_EXISTS)
            Logf("config: FAILED create %s (error %lu)", NQGUARD_CONFIG_PATH, GetLastError());
        return;
    }
    if (!WriteFile(h, DEFAULT_CONFIG_TEXT, len, &written, NULL) || written != len) {
        Logf("config: FAILED write default %s (error %lu)", NQGUARD_CONFIG_PATH, GetLastError());
        CloseHandle(h);
        DeleteFileA(NQGUARD_CONFIG_PATH);
        return;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    Logf("config: created default %s", NQGUARD_CONFIG_PATH);
}

static int ValidName(const char *s, size_t n)
{
    size_t i;

    if (n == 0 || n > 12)
        return 0;
    for (i = 0; i < n; i++) {
        char c = s[i];

        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

int ConfigLoad(struct nqguard_config *out, uint32_t hw_min_mhz, uint32_t hw_max_mhz,
               char *err, size_t errsz)
{
    struct nqguard_config nc;
    char *text = NULL;
    char *p;
    int section = 0;
    unsigned int seen_guard = 0;
    unsigned int seen_mode[NQGUARD_MODE_COUNT] = {0, 0, 0};
    int seen_log = 0;
    int i;

    if (!ReadConfigText(&text, err, errsz))
        return 0;
    ConfigDefaults(&nc);

    p = text;
    while (*p) {
        char *line = p;
        char *line_end;
        const char *s, *e, *ks, *ke, *vs, *ve;
        char *eq;

        while (*p && *p != '\n')
            p++;
        line_end = p;
        if (*p == '\n') {
            *p = '\0';
            p++;
        }
        s = line;
        e = line_end;
        Trim(&s, &e);
        if (s == e || *s == ';' || *s == '#')
            continue;
        if (*s == '[') {
            if (e[-1] != ']')
                return ConfigFail(text, err, errsz, "malformed section header");
            if (e - s == 7 && memcmp(s, "[guard]", 7) == 0)
                section = 1;
            else if (e - s == 5 && memcmp(s, "[log]", 5) == 0)
                section = 2;
            else if (e - s == 7 && memcmp(s, "[mode1]", 7) == 0)
                section = 3;
            else if (e - s == 7 && memcmp(s, "[mode2]", 7) == 0)
                section = 4;
            else if (e - s == 7 && memcmp(s, "[mode3]", 7) == 0)
                section = 5;
            else
                section = 0;
            continue;
        }
        eq = memchr(s, '=', (size_t)(e - s));
        if (!eq)
            return ConfigFail(text, err, errsz, "malformed config line");
        ks = s;
        ke = eq;
        vs = eq + 1;
        ve = e;
        Trim(&ks, &ke);
        Trim(&vs, &ve);
        if (ks == ke || vs == ve)
            return ConfigFail(text, err, errsz, "empty key or value");

        if (section == 1 && KeyIs(ks, (size_t)(ke - ks), "start_mode")) {
            uint32_t v;
            if (seen_guard & 1u)
                return ConfigFail(text, err, errsz, "duplicate key start_mode");
            if (!ParseUint(vs, (size_t)(ve - vs), &v) || v < 1 || v > NQGUARD_MODE_COUNT)
                return ConfigFail(text, err, errsz, "start_mode must be 1..%u", NQGUARD_MODE_COUNT);
            nc.start_mode = (int)v;
            seen_guard |= 1u;
        } else if (section == 1 && KeyIs(ks, (size_t)(ke - ks), "gfx_min_mhz")) {
            size_t n = (size_t)(ve - vs);
            if (seen_guard & 2u)
                return ConfigFail(text, err, errsz, "duplicate key gfx_min_mhz");
            if (n == 4 && memcmp(vs, "auto", 4) == 0) {
                nc.gfx_min_mhz = NQGUARD_GFX_AUTO;
            } else {
                uint32_t v;
                if (!ParseUint(vs, n, &v) || v == 0)
                    return ConfigFail(text, err, errsz,
                                      "gfx_min_mhz must be auto or a positive integer");
                nc.gfx_min_mhz = v;
            }
            seen_guard |= 2u;
        } else if (section == 2 && KeyIs(ks, (size_t)(ke - ks), "enabled")) {
            uint32_t v;
            if (seen_log)
                return ConfigFail(text, err, errsz, "duplicate key enabled");
            if (!ParseUint(vs, (size_t)(ve - vs), &v) || v > 1)
                return ConfigFail(text, err, errsz, "log enabled must be 0 or 1");
            nc.log_enabled = (int)v;
            seen_log = 1;
        } else if (section >= 3 && section <= 5) {
            int m = section - 3;
            size_t n = (size_t)(ve - vs);

            if (KeyIs(ks, (size_t)(ke - ks), "name")) {
                if (seen_mode[m] & 1u)
                    return ConfigFail(text, err, errsz,
                                      "duplicate key name in mode%u", (unsigned)(m + 1));
                if (!ValidName(vs, n))
                    return ConfigFail(text, err, errsz,
                                      "mode%u name must be 1..12 characters [A-Za-z0-9_-]",
                                      (unsigned)(m + 1));
                memcpy(nc.modes[m].name, vs, n);
                nc.modes[m].name[n] = '\0';
                seen_mode[m] |= 1u;
            } else if (KeyIs(ks, (size_t)(ke - ks), "gfx_max_mhz")) {
                uint32_t v;
                if (seen_mode[m] & 2u)
                    return ConfigFail(text, err, errsz,
                                      "duplicate key gfx_max_mhz in mode%u", (unsigned)(m + 1));
                if (!ParseUint(vs, n, &v))
                    return ConfigFail(text, err, errsz,
                                      "mode%u gfx_max_mhz is not an unsigned integer",
                                      (unsigned)(m + 1));
                nc.modes[m].gfx_max_mhz = v;
                seen_mode[m] |= 2u;
            } else if (KeyIs(ks, (size_t)(ke - ks), "ppt_limit_mw")) {
                uint32_t v;
                if (seen_mode[m] & 4u)
                    return ConfigFail(text, err, errsz,
                                      "duplicate key ppt_limit_mw in mode%u", (unsigned)(m + 1));
                if (!ParseUint(vs, n, &v))
                    return ConfigFail(text, err, errsz,
                                      "mode%u ppt_limit_mw is not an unsigned integer",
                                      (unsigned)(m + 1));
                nc.modes[m].ppt_limit_mw = v;
                seen_mode[m] |= 4u;
            }
        }
    }
    free(text);

    if ((seen_guard & 3u) != 3u) {
        snprintf(err, errsz, "missing key in [guard]");
        return 0;
    }
    if (!seen_log) {
        snprintf(err, errsz, "missing key enabled in [log]");
        return 0;
    }
    for (i = 0; i < NQGUARD_MODE_COUNT; i++) {
        if (seen_mode[i] != 7u) {
            snprintf(err, errsz, "missing key in [mode%u]", (unsigned)(i + 1));
            return 0;
        }
    }
    if (nc.gfx_min_mhz != NQGUARD_GFX_AUTO &&
        (nc.gfx_min_mhz < hw_min_mhz || nc.gfx_min_mhz > hw_max_mhz)) {
        snprintf(err, errsz, "gfx_min_mhz %u outside hardware range %u..%u",
                 nc.gfx_min_mhz, hw_min_mhz, hw_max_mhz);
        return 0;
    }
    for (i = 0; i < NQGUARD_MODE_COUNT; i++) {
        if (nc.modes[i].gfx_max_mhz < hw_min_mhz || nc.modes[i].gfx_max_mhz > hw_max_mhz) {
            snprintf(err, errsz, "mode%u gfx_max_mhz %u outside hardware range %u..%u",
                     (unsigned)(i + 1), nc.modes[i].gfx_max_mhz, hw_min_mhz, hw_max_mhz);
            return 0;
        }
        if (nc.gfx_min_mhz != NQGUARD_GFX_AUTO && nc.gfx_min_mhz > nc.modes[i].gfx_max_mhz) {
            snprintf(err, errsz, "gfx_min_mhz exceeds mode%u gfx_max_mhz", (unsigned)(i + 1));
            return 0;
        }
        if (nc.modes[i].ppt_limit_mw < NQGUARD_PPT_MIN_MW ||
            nc.modes[i].ppt_limit_mw > NQGUARD_PPT_MAX_MW ||
            nc.modes[i].ppt_limit_mw % 1000u != 0) {
            snprintf(err, errsz, "mode%u ppt_limit_mw %u outside %u..%u or not a multiple of 1000",
                     (unsigned)(i + 1), nc.modes[i].ppt_limit_mw,
                     NQGUARD_PPT_MIN_MW, NQGUARD_PPT_MAX_MW);
            return 0;
        }
        for (int j = 0; j < i; j++) {
            if (!strcmp(nc.modes[i].name, nc.modes[j].name)) {
                snprintf(err, errsz, "duplicate mode name %s", nc.modes[i].name);
                return 0;
            }
        }
    }
    *out = nc;
    return 1;
}
