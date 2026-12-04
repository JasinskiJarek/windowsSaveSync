/* PC SaveSync - pakowanie folderu do .tar (UTF-8, długie nazwy GNU) i bezpieczne przywracanie
 * .tar otworzysz w Windows 11 (Eksplorator), 7-Zip albo WinRAR.
 */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUFSZ (1024 * 1024)            /* duże bloki = mniej wywołań systemu */

typedef struct {
    char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], chksum[8];
    char type, linkname[100], magic[6], version[2], uname[32], gname[32];
    char devmajor[8], devminor[8], prefix[155], pad[12];
} tar_hdr_t;

typedef struct {
    HANDLE   h;
    char    *buf;
    uint64_t done, total, shown;
    const wchar_t *excl;                 /* pomijane pliki */
    char    *obuf;                       /* bufor zapisu - tysiące małych plików = mniej wywołań systemu */
    DWORD    olen;
    progress_fn prog;
    int      err;
} tw_t;

static void oct(char *dst, size_t n, uint64_t v) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%0*llo", (int)n - 1, (unsigned long long)v);
    memcpy(dst, tmp, n - 1);
    dst[n - 1] = 0;
}

#define OBUFSZ (1024 * 1024)

static void tw_flush(tw_t *w) {
    DWORD wr;
    if (!w->err && w->olen && (!WriteFile(w->h, w->obuf, w->olen, &wr, NULL) || wr != w->olen)) w->err = 1;
    w->olen = 0;
}

static void tw_write(tw_t *w, const void *p, DWORD n) {
    if (w->err) return;
    if (w->olen + n > OBUFSZ) tw_flush(w);
    if (n >= OBUFSZ) {                                   /* duży blok - bez kopiowania */
        DWORD wr;
        if (!WriteFile(w->h, p, n, &wr, NULL) || wr != n) w->err = 1;
        return;
    }
    memcpy(w->obuf + w->olen, p, n);
    w->olen += n;
}

static void tw_pad(tw_t *w, uint64_t size) {
    static const char zero[512];
    DWORD pad = (DWORD)((512 - (size % 512)) % 512);
    if (pad) tw_write(w, zero, pad);
}

static void tw_header_raw(tw_t *w, const char *name, char type, uint64_t size, int64_t mtime, unsigned mode) {
    tar_hdr_t h;
    memset(&h, 0, sizeof h);
    strncpy(h.name, name, 99);
    oct(h.mode, sizeof h.mode, mode);
    oct(h.uid, sizeof h.uid, 0);
    oct(h.gid, sizeof h.gid, 0);
    oct(h.size, sizeof h.size, size);
    oct(h.mtime, sizeof h.mtime, (uint64_t)(mtime > 0 ? mtime : 0));
    h.type = type;
    memcpy(h.magic, "ustar ", 6);     /* format GNU (obsługuje długie nazwy) */
    memcpy(h.version, " ", 2);
    memset(h.chksum, ' ', sizeof h.chksum);
    unsigned sum = 0;
    for (size_t i = 0; i < sizeof h; i++) sum += ((unsigned char *)&h)[i];
    snprintf(h.chksum, sizeof h.chksum, "%06o", sum);
    h.chksum[7] = ' ';
    tw_write(w, &h, sizeof h);
}

static void tw_header(tw_t *w, const char *name, char type, uint64_t size, int64_t mtime) {
    size_t nl = strlen(name);
    if (nl >= 100) {   /* GNU LongLink */
        tw_header_raw(w, "././@LongLink", 'L', nl + 1, 0, 0644);
        tw_write(w, name, (DWORD)nl + 1);
        tw_pad(w, nl + 1);
    }
    tw_header_raw(w, name, type, size, mtime, type == '5' ? 0755 : 0644);
}

static void tw_tree(tw_t *w, const wchar_t *dir, const char *rel) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (w->err) break;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (path_excluded(w->excl, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)) continue;
        wchar_t sub[PATHLEN];
        path_join(sub, dir, fd.cFileName);
        char un[PATHLEN * 3], r2[PATHLEN * 3];
        w2u(fd.cFileName, un, sizeof un);
        snprintf(r2, sizeof r2, "%s/%s", rel, un);
        int64_t mt = ft_to_unix(fd.ftLastWriteTime);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            char dn[PATHLEN * 3 + 2];
            snprintf(dn, sizeof dn, "%s/", r2);
            tw_header(w, dn, '5', 0, mt);
            tw_tree(w, sub, r2);
            continue;
        }
        HANDLE in = CreateFileW(sub, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (in == INVALID_HANDLE_VALUE) {
            log_w(TRW(L"Cannot open %s (error %lu)", L"Nie mogę otworzyć %s (błąd %lu)"), sub, GetLastError());
            w->err = 1;
            break;
        }
        LARGE_INTEGER sz;
        GetFileSizeEx(in, &sz);
        tw_header(w, r2, '0', (uint64_t)sz.QuadPart, mt);
        uint64_t left = (uint64_t)sz.QuadPart;
        while (left && !w->err) {
            DWORD want = left < BUFSZ ? (DWORD)left : BUFSZ, rd = 0;
            if (!ReadFile(in, w->buf, want, &rd, NULL) || rd == 0) { w->err = 1; break; }
            tw_write(w, w->buf, rd);
            left -= rd;
            w->done += rd;
            /* postęp co 8 MB - nie zasypuj okna komunikatami */
            if (w->prog && (w->done - w->shown >= 8u * 1024 * 1024 || !left)) { w->shown = w->done; w->prog(w->done, w->total); }
        }
        CloseHandle(in);
        tw_pad(w, (uint64_t)sz.QuadPart);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000
#endif
#define CLOUD_ATTRS (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_OFFLINE)

uint64_t cloud_only_bytes(const wchar_t *dir, const wchar_t *excl, int *files) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return 0;
    uint64_t b = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (path_excluded(excl, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            wchar_t sub[PATHLEN];
            path_join(sub, dir, fd.cFileName);
            b += cloud_only_bytes(sub, excl, files);
        } else if (fd.dwFileAttributes & CLOUD_ATTRS) {
            b += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            (*files)++;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return b;
}

int tar_pack(const entry_t *e, const wchar_t *tar_path, progress_fn prog) {
    entry_t tmp = *e;
    entry_fingerprint(&tmp);

    tw_t w;
    memset(&w, 0, sizeof w);
    w.buf = (char *)malloc(BUFSZ);
    w.obuf = (char *)malloc(OBUFSZ);
    wchar_t *excl = (wchar_t *)malloc(sizeof(wchar_t) * EXCL_LEN);
    if (!w.buf || !w.obuf || !excl) { free(w.buf); free(w.obuf); free(excl); return -1; }
    EnterCriticalSection(&g_cfg_lock);
    wcscpy(excl, g_cfg.exclude);
    LeaveCriticalSection(&g_cfg_lock);
    w.excl = excl;
    /* TEMPORARY: Windows trzyma plik w pamięci podręcznej (zaraz jest czytany do wysłania i kasowany) */
    w.h = CreateFileW(tar_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (w.h == INVALID_HANDLE_VALUE) { free(w.buf); free(w.obuf); free(excl); return -1; }
    w.total = tmp.size;
    w.prog = prog;

    /* manifest */
    char id[IDLEN * 3], name[512], path[PATHLEN * 3];
    wchar_t pcw[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD pcn = MAX_COMPUTERNAME_LENGTH + 1;
    char pc[64] = "";
    if (GetComputerNameW(pcw, &pcn)) w2u(pcw, pc, sizeof pc);
    w2u(e->id, id, sizeof id);
    w2u(e->name, name, sizeof name);
    w2u(e->path, path, sizeof path);
    sb_t m;
    sb_init(&m);
    sb_printf(&m, "{\"app\":\"pc-savesync\",\"version\":\"%s\",\"id\":\"%s\",\"time\":%lld,\"name\":",
              APP_VERSION, id, (long long)unix_now());
    sb_json_str(&m, name);
    sb_add(&m, ",\"path\":");
    sb_json_str(&m, path);
    sb_add(&m, ",\"pc\":");
    sb_json_str(&m, pc);
    sb_add(&m, "}\n");
    tw_header(&w, "savesync.json", '0', m.len, unix_now());
    tw_write(&w, m.buf, (DWORD)m.len);
    tw_pad(&w, m.len);
    sb_free(&m);

    tw_header(&w, "data/", '5', 0, unix_now());
    tw_tree(&w, e->path, "data");

    static const char zero[1024];
    tw_write(&w, zero, sizeof zero);
    tw_flush(&w);
    CloseHandle(w.h);                 /* bez FlushFileBuffers - plik tymczasowy */
    free(w.buf);
    free(w.obuf);
    free(excl);
    if (w.err) { DeleteFileW(tar_path); return -1; }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Przywracanie                                                        */
/* ------------------------------------------------------------------ */
static uint64_t oct_parse(const char *s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] == ' ') continue;
        if (s[i] < '0' || s[i] > '7') break;
        v = v * 8 + (uint64_t)(s[i] - '0');
    }
    return v;
}

static bool read_full(HANDLE h, void *p, DWORD n) {
    DWORD got = 0;
    while (got < n) {
        DWORD rd = 0;
        if (!ReadFile(h, (char *)p + got, n - got, &rd, NULL) || rd == 0) return false;
        got += rd;
    }
    return true;
}

static bool skip_bytes(HANDLE h, uint64_t n) {
    LARGE_INTEGER d;
    d.QuadPart = (LONGLONG)n;
    return SetFilePointerEx(h, d, NULL, FILE_CURRENT) != 0;
}

/* ścieżka względna z archiwum -> bezpieczna ścieżka Windows */
static bool safe_rel(const char *rel, wchar_t *out, int n) {
    if (!*rel || rel[0] == '/' || strchr(rel, ':') || strchr(rel, '\\')) return false;
    const char *p = rel;
    while (*p) {                   /* odrzuć komponenty ".." */
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == 2 && p[0] == '.' && p[1] == '.') return false;
        if (!e) break;
        p = e + 1;
    }
    u2w(rel, out, n);
    for (wchar_t *c = out; *c; c++) if (*c == L'/') *c = L'\\';
    size_t l = wcslen(out);
    while (l && out[l - 1] == L'\\') out[--l] = 0;
    return true;
}

static int extract(const entry_t *e, const wchar_t *tar_path, const wchar_t *dst,
                   progress_fn prog, wchar_t *err, int errn) {
    HANDLE h = CreateFileW(tar_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) { swprintf(err, errn, TRW(L"Cannot open the downloaded backup", L"Nie mogę otworzyć pobranej kopii")); return -1; }
    LARGE_INTEGER total;
    GetFileSizeEx(h, &total);
    char *buf = (char *)malloc(BUFSZ);
    char *longname = NULL;
    int rc = 0;
    bool manifest_ok = false;
    uint64_t done = 0;

    for (;;) {
        tar_hdr_t hd;
        if (!read_full(h, &hd, sizeof hd)) { rc = -1; break; }
        bool zero = true;
        for (size_t i = 0; i < sizeof hd; i++) if (((char *)&hd)[i]) { zero = false; break; }
        if (zero) break;

        uint64_t size = oct_parse(hd.size, sizeof hd.size);
        uint64_t padded = (size + 511) / 512 * 512;
        int64_t mtime = (int64_t)oct_parse(hd.mtime, sizeof hd.mtime);

        if (hd.type == 'L') {          /* długa nazwa następnego wpisu */
            if (size > 8192) { rc = -1; break; }
            free(longname);
            longname = (char *)calloc(1, (size_t)padded + 1);
            if (!longname || !read_full(h, longname, (DWORD)padded)) { rc = -1; break; }
            continue;
        }
        char name[8300];
        if (longname) { snprintf(name, sizeof name, "%s", longname); free(longname); longname = NULL; }
        else if (hd.prefix[0] && memcmp(hd.magic, "ustar\0", 6) == 0)
            snprintf(name, sizeof name, "%.155s/%.100s", hd.prefix, hd.name);
        else snprintf(name, sizeof name, "%.100s", hd.name);

        if (!strcmp(name, "savesync.json")) {
            if (size > 65536) { rc = -1; break; }
            char *j = (char *)calloc(1, (size_t)padded + 1);
            if (!j || !read_full(h, j, (DWORD)padded)) { free(j); rc = -1; break; }
            char id[64] = "";
            json_str(json_get(j, "id"), id, sizeof id);
            free(j);
            char myid[IDLEN * 3];
            w2u(e->id, myid, sizeof myid);
            if (strcmp(id, myid)) {
                swprintf(err, errn, TRW(L"This backup belongs to a different game/folder", L"Ta kopia należy do innej gry/folderu"));
                rc = -3;
                break;
            }
            manifest_ok = true;
            continue;
        }

        if (strncmp(name, "data/", 5)) { if (!skip_bytes(h, padded)) { rc = -1; break; } continue; }
        const char *rel = name + 5;
        if (!*rel) { if (!skip_bytes(h, padded)) { rc = -1; break; } continue; }
        wchar_t wrel[PATHLEN], out[PATHLEN];
        if (!safe_rel(rel, wrel, PATHLEN)) { swprintf(err, errn, TRW(L"Unsafe path in the archive", L"Niebezpieczna ścieżka w archiwum")); rc = -1; break; }
        path_join(out, dst, wrel);

        if (hd.type == '5') {
            mkdirs_w(out);
            if (!skip_bytes(h, padded)) { rc = -1; break; }
            continue;
        }
        if (hd.type != '0' && hd.type != 0) { if (!skip_bytes(h, padded)) { rc = -1; break; } continue; }

        wchar_t parent[PATHLEN];
        wcscpy(parent, out);
        wchar_t *sl = wcsrchr(parent, L'\\');
        if (sl) { *sl = 0; mkdirs_w(parent); }
        HANDLE o = CreateFileW(out, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (o == INVALID_HANDLE_VALUE) { swprintf(err, errn, TRW(L"Cannot write a file (error %lu)", L"Nie mogę zapisać pliku (błąd %lu)"), GetLastError()); rc = -1; break; }
        uint64_t left = size;
        while (left) {
            DWORD chunk = left < BUFSZ ? (DWORD)left : BUFSZ, wr;
            if (!read_full(h, buf, chunk) || !WriteFile(o, buf, chunk, &wr, NULL) || wr != chunk) { rc = -1; break; }
            left -= chunk;
            done += chunk;
            if (prog) prog(done, (uint64_t)total.QuadPart);
        }
        if (!rc) {
            FILETIME ft = unix_to_ft(mtime);
            SetFileTime(o, NULL, NULL, &ft);
        }
        CloseHandle(o);
        if (rc) break;
        if (padded > size && !skip_bytes(h, padded - size)) { rc = -1; break; }
    }
    free(longname);
    free(buf);
    CloseHandle(h);
    if (!rc && !manifest_ok) { swprintf(err, errn, TRW(L"This is not a PC SaveSync backup", L"To nie jest kopia z PC SaveSync")); rc = -3; }
    if (rc == -1 && !err[0]) swprintf(err, errn, TRW(L"Damaged archive", L"Uszkodzone archiwum"));
    return rc;
}

/* przenosi pomijane pliki/foldery (nie ma ich w kopii) ze starego folderu do przywróconego */
static void keep_excluded(const wchar_t *from, const wchar_t *to, const wchar_t *excl) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", from);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        wchar_t src[PATHLEN], dst[PATHLEN];
        path_join(src, from, fd.cFileName);
        path_join(dst, to, fd.cFileName);
        if (path_excluded(excl, fd.cFileName, dir)) {
            mkdirs_w(to);
            if (!dir || !dir_exists(dst)) MoveFileExW(src, dst, 0);
        } else if (dir) {
            keep_excluded(src, dst, excl);
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

int tar_restore(const entry_t *e, const wchar_t *tar_path, const wchar_t *safety_path,
                progress_fn prog, wchar_t *err, int errn) {
    err[0] = 0;
    wchar_t tmp[PATHLEN], old[PATHLEN];
    swprintf(tmp, PATHLEN, L"%s.ssync_new", e->path);
    swprintf(old, PATHLEN, L"%s.ssync_old", e->path);
    rm_rf_w(tmp);
    rm_rf_w(old);
    if (mkdirs_w(tmp)) { swprintf(err, errn, TRW(L"Cannot create a temporary folder", L"Nie mogę utworzyć folderu tymczasowego")); return -1; }

    int rc = extract(e, tar_path, tmp, prog, err, errn);
    if (rc) { rm_rf_w(tmp); return rc; }

    /* kopia bezpieczeństwa obecnego stanu */
    if (dir_exists(e->path)) {
        wchar_t sd[PATHLEN];
        wcscpy(sd, safety_path);
        wchar_t *sl = wcsrchr(sd, L'\\');
        if (sl) { *sl = 0; mkdirs_w(sd); }
        if (tar_pack(e, safety_path, NULL)) {
            swprintf(err, errn, TRW(L"Could not make a safety copy - aborted", L"Nie udało się zrobić kopii bezpieczeństwa - przerwano"));
            rm_rf_w(tmp);
            return -1;
        }
    }

    bool moved = false;
    if (dir_exists(e->path)) {
        if (!MoveFileExW(e->path, old, 0)) {
            swprintf(err, errn, TRW(L"The folder is in use (close the game and launcher) - error %lu", L"Folder jest używany (zamknij grę i launcher) - błąd %lu"), GetLastError());
            rm_rf_w(tmp);
            return -1;
        }
        moved = true;
    }
    if (!MoveFileExW(tmp, e->path, 0)) {
        DWORD le = GetLastError();
        if (moved) MoveFileExW(old, e->path, 0);
        rm_rf_w(tmp);
        swprintf(err, errn, TRW(L"Cannot replace the folder (error %lu)", L"Nie mogę podmienić folderu (błąd %lu)"), le);
        return -1;
    }
    if (moved) {
        wchar_t *excl = (wchar_t *)malloc(sizeof(wchar_t) * EXCL_LEN);
        if (excl) {
            EnterCriticalSection(&g_cfg_lock);
            wcscpy(excl, g_cfg.exclude);
            LeaveCriticalSection(&g_cfg_lock);
            keep_excluded(old, e->path, excl);       /* cache shaderów itp. nie było w kopii - zostaw stare */
            free(excl);
        }
    }
    rm_rf_w(old);
    return 0;
}
