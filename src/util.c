/* PC SaveSync - narzędzia: tekst, pliki, log, JSON */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <wctype.h>
#include <initguid.h>      /* definicje FOLDERID_* w tym pliku */
#include <knownfolders.h>
#include <shlobj.h>
#include <shlwapi.h>

wchar_t g_dir_roaming[PATHLEN];
wchar_t g_dir_local[PATHLEN];

/* ---------------- string builder (UTF-8) ---------------- */
void sb_init(sb_t *s) { s->buf = NULL; s->len = s->cap = 0; }
void sb_free(sb_t *s) { free(s->buf); sb_init(s); }

static void sb_reserve(sb_t *s, size_t extra) {
    if (s->len + extra + 1 <= s->cap) return;
    size_t nc = s->cap ? s->cap : 256;
    while (nc < s->len + extra + 1) nc *= 2;
    char *nb = (char *)realloc(s->buf, nc);
    if (!nb) abort();
    s->buf = nb;
    s->cap = nc;
}

void sb_addn(sb_t *s, const char *p, size_t n) {
    sb_reserve(s, n);
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = 0;
}

void sb_add(sb_t *s, const char *p) { sb_addn(s, p, strlen(p)); }

void sb_printf(sb_t *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vscprintf(fmt, ap);
    va_end(ap);
    if (n < 0) return;
    sb_reserve(s, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(s->buf + s->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    s->len += (size_t)n;
}

void sb_json_str(sb_t *s, const char *str) {
    sb_add(s, "\"");
    for (const unsigned char *p = (const unsigned char *)str; p && *p; p++) {
        switch (*p) {
        case '"':  sb_add(s, "\\\""); break;
        case '\\': sb_add(s, "\\\\"); break;
        case '\n': sb_add(s, "\\n"); break;
        case '\r': sb_add(s, "\\r"); break;
        case '\t': sb_add(s, "\\t"); break;
        default:
            if (*p < 0x20) sb_printf(s, "\\u%04x", *p);
            else sb_addn(s, (const char *)p, 1);
        }
    }
    sb_add(s, "\"");
}

/* ---------------- konwersje ---------------- */
void w2u(const wchar_t *w, char *out, int outsz) {
    if (!outsz) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, w ? w : L"", -1, out, outsz, NULL, NULL);
    if (n <= 0) out[0] = 0;
    out[outsz - 1] = 0;
}

void u2w(const char *u, wchar_t *out, int outch) {
    if (!outch) return;
    int n = MultiByteToWideChar(CP_UTF8, 0, u ? u : "", -1, out, outch);
    if (n <= 0) out[0] = 0;
    out[outch - 1] = 0;
}

/* ---------------- katalogi aplikacji ---------------- */
void app_dirs_init(void) {
    PWSTR p = NULL;
    if (SHGetKnownFolderPath(&FOLDERID_RoamingAppData, 0, NULL, &p) == S_OK) {
        swprintf(g_dir_roaming, PATHLEN, L"%s\\PcSaveSync", p);
        CoTaskMemFree(p);
    }
    p = NULL;
    if (SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &p) == S_OK) {
        swprintf(g_dir_local, PATHLEN, L"%s\\PcSaveSync", p);
        CoTaskMemFree(p);
    }
    mkdirs_w(g_dir_roaming);
    mkdirs_w(g_dir_local);
}

/* ---------------- log ---------------- */
static CRITICAL_SECTION log_lock;
static LONG log_inited;

void log_path(wchar_t *out, int n) { swprintf(out, n, L"%s\\log.txt", g_dir_local); }

void log_w(const wchar_t *fmt, ...) {
    if (InterlockedCompareExchange(&log_inited, 1, 0) == 0) InitializeCriticalSection(&log_lock);
    wchar_t msg[600];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(msg, 599, fmt, ap);
    va_end(ap);
    msg[599] = 0;

    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t line[700];
    swprintf(line, 700, L"%04d-%02d-%02d %02d:%02d:%02d  %s\r\n",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, msg);
    char u[2100];
    w2u(line, u, sizeof u);

    EnterCriticalSection(&log_lock);
    wchar_t path[PATHLEN];
    log_path(path, PATHLEN);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 1024 * 1024) {
        wchar_t old[PATHLEN];
        swprintf(old, PATHLEN, L"%s.1", path);
        MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr;
        WriteFile(h, u, (DWORD)strlen(u), &wr, NULL);
        CloseHandle(h);
    }
    LeaveCriticalSection(&log_lock);
}

/* ---------------- pliki ---------------- */
bool dir_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool file_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

int mkdirs_w(const wchar_t *p) {
    int r = SHCreateDirectoryExW(NULL, p, NULL);
    return (r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS) ? 0 : -1;
}

int rm_rf_w(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
        if (a & FILE_ATTRIBUTE_DIRECTORY) return RemoveDirectoryW(p) ? 0 : -1;
        return DeleteFileW(p) ? 0 : -1;
    }
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", p);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    int rc = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wchar_t sub[PATHLEN];
            path_join(sub, p, fd.cFileName);
            if (rm_rf_w(sub)) rc = -1;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!RemoveDirectoryW(p)) rc = -1;
    return rc;
}

char *read_file_w(const wchar_t *p, size_t *len) {
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > 64 * 1024 * 1024) { CloseHandle(h); return NULL; }
    char *buf = (char *)malloc((size_t)sz.QuadPart + 1);
    DWORD rd = 0;
    if (!buf || !ReadFile(h, buf, (DWORD)sz.QuadPart, &rd, NULL)) { free(buf); CloseHandle(h); return NULL; }
    CloseHandle(h);
    buf[rd] = 0;
    if (len) *len = rd;
    return buf;
}

int write_file_atomic_w(const wchar_t *p, const void *data, size_t len) {
    wchar_t tmp[PATHLEN];
    swprintf(tmp, PATHLEN, L"%s.tmp", p);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD wr;
    BOOL ok = WriteFile(h, data, (DWORD)len, &wr, NULL) && wr == len;
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) { DeleteFileW(tmp); return -1; }
    return MoveFileExW(tmp, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

static size_t path_len_trim(const wchar_t *p) {
    size_t l = wcslen(p);
    while (l > 3 && (p[l - 1] == L'\\' || p[l - 1] == L'/')) l--;
    return l;
}

static bool sep(wchar_t c) { return c == L'\\' || c == L'/'; }

static bool path_prefix_eq(const wchar_t *a, const wchar_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        wchar_t x = a[i], y = b[i];
        if (sep(x) && sep(y)) continue;
        if (towlower(x) != towlower(y)) return false;
    }
    return true;
}

bool path_inside(const wchar_t *child, const wchar_t *parent) {
    size_t pl = path_len_trim(parent), cl = path_len_trim(child);
    if (!pl || cl <= pl || !path_prefix_eq(child, parent, pl)) return false;
    return sep(child[pl]) || sep(parent[pl - 1]);
}

bool path_related(const wchar_t *a, const wchar_t *b) {
    size_t al = path_len_trim(a), bl = path_len_trim(b);
    if (al && al == bl && path_prefix_eq(a, b, al)) return true;
    return path_inside(a, b) || path_inside(b, a);
}

bool path_excluded(const wchar_t *excl, const wchar_t *name, bool dir) {
    if (!excl) return false;
    const wchar_t *p = excl;
    while (*p) {
        while (*p == L';' || *p == L' ') p++;
        const wchar_t *e = p;
        while (*e && *e != L';') e++;
        size_t l = (size_t)(e - p);
        while (l && p[l - 1] == L' ') l--;
        if (l && l < 128) {
            wchar_t pat[128];
            wmemcpy(pat, p, l);
            pat[l] = 0;
            bool dpat = pat[l - 1] == L'\\' || pat[l - 1] == L'/';
            if (dpat) pat[--l] = 0;
            if (l && dpat == dir && PathMatchSpecW(name, pat)) return true;   /* bez rozróżniania wielkości liter */
        }
        p = e;
    }
    return false;
}

void path_join(wchar_t *out, const wchar_t *a, const wchar_t *b) {
    size_t al = wcslen(a);
    if (al && (a[al - 1] == L'\\' || a[al - 1] == L'/'))
        swprintf(out, PATHLEN, L"%s%s", a, b);
    else
        swprintf(out, PATHLEN, L"%s\\%s", a, b);
}

const wchar_t *path_name(const wchar_t *p) {
    const wchar_t *s = wcsrchr(p, L'\\');
    const wchar_t *s2 = wcsrchr(p, L'/');
    if (s2 > s) s = s2;
    return s ? s + 1 : p;
}

bool dir_has_files(const wchar_t *p, bool recursive) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", p);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (recursive && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                wchar_t sub[PATHLEN];
                path_join(sub, p, fd.cFileName);
                if (dir_has_files(sub, true)) { found = true; break; }
            }
        } else { found = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

uint64_t fnv1a(uint64_t h, const void *data, size_t n) {
    if (!h) h = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

int64_t ft_to_unix(FILETIME ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

FILETIME unix_to_ft(int64_t t) {
    ULARGE_INTEGER u;
    u.QuadPart = (uint64_t)(t + 11644473600LL) * 10000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    return ft;
}

int64_t unix_now(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ft_to_unix(ft);
}

bool reg_str(HKEY root, const wchar_t *key, const wchar_t *val, wchar_t *out, DWORD cch) {
    DWORD bytes = cch * sizeof(wchar_t);
    out[0] = 0;
    LSTATUS r = RegGetValueW(root, key, val, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, NULL, out, &bytes);
    return r == ERROR_SUCCESS && out[0];
}

void url_encode(const char *in, char *out, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < n; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[o++] = (char)*p;
        else { out[o++] = '%'; out[o++] = hex[*p >> 4]; out[o++] = hex[*p & 15]; }
    }
    out[o] = 0;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---------------- JSON (odczyt) ---------------- */
const char *json_ws(const char *p) {
    while (p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *json_skip_str(const char *p) {
    if (*p != '"') return NULL;
    for (p++; *p; p++) {
        if (*p == '\\') { if (!*++p) return NULL; }
        else if (*p == '"') return p + 1;
    }
    return NULL;
}

const char *json_skip(const char *p) {
    p = json_ws(p);
    if (!p || !*p) return NULL;
    if (*p == '"') return json_skip_str(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        p = json_ws(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (open == '{') {
                p = json_skip_str(json_ws(p));
                if (!p) return NULL;
                p = json_ws(p);
                if (*p != ':') return NULL;
                p++;
            }
            p = json_skip(p);
            if (!p) return NULL;
            p = json_ws(p);
            if (*p == ',') { p++; continue; }
            if (*p == close) return p + 1;
            return NULL;
        }
    }
    /* liczba / true / false / null */
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
    return p;
}

const char *json_get(const char *obj, const char *key) {
    const char *p = json_ws(obj);
    if (!p || *p != '{') return NULL;
    p = json_ws(p + 1);
    size_t kl = strlen(key);
    while (*p == '"') {
        const char *ks = p + 1;
        const char *ke = json_skip_str(p);
        if (!ke) return NULL;
        p = json_ws(ke);
        if (*p != ':') return NULL;
        p = json_ws(p + 1);
        if ((size_t)(ke - 1 - ks) == kl && !strncmp(ks, key, kl)) return p;
        p = json_skip(p);
        if (!p) return NULL;
        p = json_ws(p);
        if (*p == ',') p = json_ws(p + 1);
        else break;
    }
    return NULL;
}

static void put_utf8(char *out, size_t *o, size_t n, unsigned cp) {
    if (cp < 0x80) { if (*o + 1 < n) out[(*o)++] = (char)cp; }
    else if (cp < 0x800) {
        if (*o + 2 < n) { out[(*o)++] = (char)(0xC0 | (cp >> 6)); out[(*o)++] = (char)(0x80 | (cp & 63)); }
    } else {
        if (*o + 3 < n) {
            out[(*o)++] = (char)(0xE0 | (cp >> 12));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 63));
            out[(*o)++] = (char)(0x80 | (cp & 63));
        }
    }
}

int json_str(const char *val, char *out, size_t n) {
    if (!val || *val != '"' || !n) { if (n) out[0] = 0; return -1; }
    size_t o = 0;
    for (const char *p = val + 1; *p && *p != '"'; p++) {
        if (*p == '\\') {
            p++;
            switch (*p) {
            case 'n': put_utf8(out, &o, n, '\n'); break;
            case 't': put_utf8(out, &o, n, '\t'); break;
            case 'r': put_utf8(out, &o, n, '\r'); break;
            case 'b': case 'f': break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 1; i <= 4; i++) {
                    int h = hexval(p[i]);
                    if (h < 0) { cp = '?'; break; }
                    cp = cp * 16 + (unsigned)h;
                }
                p += 4;
                put_utf8(out, &o, n, cp);
                break;
            }
            case 0: out[o] = 0; return 0;
            default: put_utf8(out, &o, n, (unsigned char)*p);
            }
        } else if (o + 1 < n) {
            out[o++] = *p;
        }
    }
    out[o] = 0;
    return 0;
}

long long json_int(const char *val, long long def) {
    if (!val) return def;
    if (*val == '"') val++;   /* Drive zwraca np. "size":"12345" */
    if (!isdigit((unsigned char)*val) && *val != '-') return def;
    return strtoll(val, NULL, 10);
}

const char *json_arr_first(const char *arr) {
    const char *p = json_ws(arr);
    if (!p || *p != '[') return NULL;
    p = json_ws(p + 1);
    return *p == ']' ? NULL : p;
}

const char *json_arr_next(const char *elem) {
    const char *p = json_skip(elem);
    if (!p) return NULL;
    p = json_ws(p);
    if (*p != ',') return NULL;
    return json_ws(p + 1);
}

