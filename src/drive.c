/* PC SaveSync - Google Drive (OAuth "TV and Limited Input devices", zakres drive.file) */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define OAUTH "https://oauth2.googleapis.com"
#define API   "https://www.googleapis.com/drive/v3"
#define UPL   "https://www.googleapis.com/upload/drive/v3"
#define SCOPE "https://www.googleapis.com/auth/drive.file"

static CRITICAL_SECTION tok_lock;
static LONG tok_inited;
static char g_access[2048];
static int64_t g_access_exp;

/* ostatni błąd Drive (do komunikatów i powiadomień) - per wątek */
static __declspec(thread) wchar_t g_err[256];
const wchar_t *drive_last_error(void) { return g_err; }

/* "Upload start: 403 The user's Drive storage quota has been exceeded." */
static void set_err(const wchar_t *what, int rc, const http_resp_t *r) {
    char msg[200] = "";
    if (r && r->body) {
        const char *e = json_get(r->body, "error");
        if (e && *e == '{') json_str(json_get(e, "message"), msg, sizeof msg);
        else if (e) json_str(e, msg, sizeof msg);
        if (!msg[0]) json_str(json_get(r->body, "error_description"), msg, sizeof msg);
    }
    if (rc || !r || !r->status) swprintf(g_err, 256, TRW(L"%s: no connection", L"%s: brak połączenia"), what);
    else swprintf(g_err, 256, L"%s: %d %hs", what, r->status, msg);
}

static void tok_init(void) {
    if (InterlockedCompareExchange(&tok_inited, 1, 0) == 0) InitializeCriticalSection(&tok_lock);
}

bool drive_logged_in(void) { return g_cfg.refresh_token[0] != 0; }
bool drive_has_creds(void) { return g_cfg.client_id[0] && g_cfg.client_secret[0]; }

void drive_logout(void) {
    tok_init();
    EnterCriticalSection(&tok_lock);
    g_access[0] = 0;
    LeaveCriticalSection(&tok_lock);
    EnterCriticalSection(&g_cfg_lock);
    g_cfg.refresh_token[0] = 0;
    g_cfg.folder_id[0] = 0;
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
}

static int post_form(const char *url, const char *form, http_resp_t *rs) {
    http_req_t rq = { 0 };
    rq.method = L"POST";
    rq.url = url;
    rq.headers = "Content-Type: application/x-www-form-urlencoded\r\n";
    rq.body = form;
    rq.body_len = (DWORD)strlen(form);
    return http_request(&rq, rs);
}

/* ---------------- logowanie kodem ---------------- */
int drive_device_start(char *device_code, int dcn, char *user_code, int ucn,
                       char *verify_url, int vun, int *interval, int *expires) {
    char cid[600], scope[200];
    url_encode(g_cfg.client_id, cid, sizeof cid);
    url_encode(SCOPE, scope, sizeof scope);
    sb_t f;
    sb_init(&f);
    sb_printf(&f, "client_id=%s&scope=%s", cid, scope);
    http_resp_t r;
    int rc = post_form(OAUTH "/device/code", f.buf, &r);
    sb_free(&f);
    if (rc || r.status != 200) {
        char err[128] = "";
        json_str(json_get(r.body, "error"), err, sizeof err);
        log_w(TRW(L"Google rejected the code request (%d %hs)", L"Google odrzucił żądanie kodu (%d %hs)"), r.status, err);
        http_free(&r);
        return -1;
    }
    json_str(json_get(r.body, "device_code"), device_code, (size_t)dcn);
    json_str(json_get(r.body, "user_code"), user_code, (size_t)ucn);
    json_str(json_get(r.body, "verification_url"), verify_url, (size_t)vun);
    if (!verify_url[0]) snprintf(verify_url, (size_t)vun, "https://www.google.com/device");
    *interval = (int)json_int(json_get(r.body, "interval"), 5);
    *expires = (int)json_int(json_get(r.body, "expires_in"), 1800);
    http_free(&r);
    return 0;
}

int drive_device_wait(const char *device_code, int interval, int expires, volatile LONG *cancel,
                      wchar_t *err, int errn) {
    tok_init();
    char cid[600], sec[300], dc[1200];
    url_encode(g_cfg.client_id, cid, sizeof cid);
    url_encode(g_cfg.client_secret, sec, sizeof sec);
    url_encode(device_code, dc, sizeof dc);
    sb_t f;
    sb_init(&f);
    sb_printf(&f, "client_id=%s&client_secret=%s&device_code=%s"
                  "&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code", cid, sec, dc);
    int64_t end = unix_now() + expires;
    int rc = -1;
    if (interval < 2) interval = 2;
    swprintf(err, errn, L"%s", TRW(L"The code expired - try again", L"Kod wygasł - spróbuj ponownie"));
    while (unix_now() < end) {
        for (int i = 0; i < interval * 10 && !*cancel; i++) Sleep(100);
        if (*cancel) { swprintf(err, errn, L"%s", TRW(L"Cancelled", L"Anulowano")); break; }
        http_resp_t r;
        if (post_form(OAUTH "/token", f.buf, &r)) { http_free(&r); continue; }
        if (r.status == 200) {
            EnterCriticalSection(&g_cfg_lock);
            json_str(json_get(r.body, "refresh_token"), g_cfg.refresh_token, sizeof g_cfg.refresh_token);
            g_cfg.folder_id[0] = 0;
            LeaveCriticalSection(&g_cfg_lock);
            EnterCriticalSection(&tok_lock);
            json_str(json_get(r.body, "access_token"), g_access, sizeof g_access);
            g_access_exp = unix_now() + json_int(json_get(r.body, "expires_in"), 3600);
            LeaveCriticalSection(&tok_lock);
            http_free(&r);
            config_save();
            rc = g_cfg.refresh_token[0] ? 0 : -1;
            if (rc) swprintf(err, errn, L"%s", TRW(L"Google did not return a token", L"Google nie zwrócił tokenu"));
            break;
        }
        char e[64] = "";
        json_str(json_get(r.body, "error"), e, sizeof e);
        http_free(&r);
        if (!strcmp(e, "authorization_pending")) continue;
        if (!strcmp(e, "slow_down")) { interval += 5; continue; }
        swprintf(err, errn, TRW(L"Sign-in failed: %hs", L"Logowanie nieudane: %hs"), e[0] ? e : "?");
        break;
    }
    sb_free(&f);
    return rc;
}

/* ---------------- token dostępu ---------------- */
static int auth_header(char *out, size_t n) {
    tok_init();
    if (!drive_logged_in()) return -1;
    EnterCriticalSection(&tok_lock);
    int rc = 0;
    if (!g_access[0] || unix_now() > g_access_exp - 60) {
        char cid[600], sec[300], rt[1200];
        url_encode(g_cfg.client_id, cid, sizeof cid);
        url_encode(g_cfg.client_secret, sec, sizeof sec);
        url_encode(g_cfg.refresh_token, rt, sizeof rt);
        sb_t f;
        sb_init(&f);
        sb_printf(&f, "client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token", cid, sec, rt);
        http_resp_t r;
        rc = post_form(OAUTH "/token", f.buf, &r);
        sb_free(&f);
        if (!rc && r.status == 200) {
            json_str(json_get(r.body, "access_token"), g_access, sizeof g_access);
            g_access_exp = unix_now() + json_int(json_get(r.body, "expires_in"), 3600);
        } else {
            char e[64] = "";
            json_str(json_get(r.body, "error"), e, sizeof e);
            log_w(TRW(L"Token refresh failed (%d %hs)", L"Odświeżenie tokenu nieudane (%d %hs)"), r.status, e);
            set_err(TRW(L"Google token", L"Token Google"), rc, &r);
            if (!strcmp(e, "invalid_grant")) {
                EnterCriticalSection(&g_cfg_lock);
                g_cfg.refresh_token[0] = 0;
                LeaveCriticalSection(&g_cfg_lock);
                config_save();
                ui_notify(TRW(L"Google session expired - sign in again in Settings",
                              L"Sesja Google wygasła - zaloguj się ponownie w Ustawieniach"));
                ui_dirty(DIRTY_STATUS);
            }
            rc = -1;
        }
        http_free(&r);
    }
    if (!rc) snprintf(out, n, "Authorization: Bearer %s\r\n", g_access);
    LeaveCriticalSection(&tok_lock);
    return rc;
}

static void drop_access(void) {
    tok_init();
    EnterCriticalSection(&tok_lock);
    g_access[0] = 0;
    LeaveCriticalSection(&tok_lock);
}

static int drive_get(const char *url, http_resp_t *r) {
    char auth[2200];
    memset(r, 0, sizeof *r);
    if (auth_header(auth, sizeof auth)) return -1;
    http_req_t rq = { 0 };
    rq.method = L"GET";
    rq.url = url;
    rq.headers = auth;
    return http_request(&rq, r);
}

static void q_escape(const char *in, char *out, size_t n) {
    size_t o = 0;
    for (; *in && o + 2 < n; in++) {
        if (*in == '\'' || *in == '\\') out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

/* ---------------- folder na Drive ---------------- */
static int ensure_folder(char *folder, size_t fn) {
    char url[2048];
    http_resp_t r;
    EnterCriticalSection(&g_cfg_lock);
    snprintf(folder, fn, "%s", g_cfg.folder_id);
    LeaveCriticalSection(&g_cfg_lock);

    if (folder[0]) {
        snprintf(url, sizeof url, API "/files/%s?fields=id,trashed", folder);
        if (drive_get(url, &r) == 0 && r.status == 200) {
            const char *t = json_get(r.body, "trashed");
            if (!t || strncmp(t, "true", 4)) { http_free(&r); return 0; }
        }
        http_free(&r);
        folder[0] = 0;
    }

    char name[200], nm[260], q[600], qe[1800];
    w2u(g_cfg.drive_folder, name, sizeof name);
    q_escape(name, nm, sizeof nm);
    snprintf(q, sizeof q, "name='%s' and mimeType='application/vnd.google-apps.folder' and trashed=false", nm);
    url_encode(q, qe, sizeof qe);
    snprintf(url, sizeof url, API "/files?spaces=drive&fields=files(id)&q=%s", qe);
    if (drive_get(url, &r) == 0 && r.status == 200) {
        const char *first = json_arr_first(json_get(r.body, "files"));
        if (first) json_str(json_get(first, "id"), folder, fn);
    }
    http_free(&r);

    if (!folder[0]) {
        char auth[2200];
        if (auth_header(auth, sizeof auth)) return -1;
        sb_t hdr, body;
        sb_init(&hdr);
        sb_init(&body);
        sb_add(&hdr, auth);
        sb_add(&hdr, "Content-Type: application/json; charset=UTF-8\r\n");
        sb_add(&body, "{\"name\":");
        sb_json_str(&body, name);
        sb_add(&body, ",\"mimeType\":\"application/vnd.google-apps.folder\"}");
        http_req_t rq = { 0 };
        rq.method = L"POST";
        rq.url = API "/files?fields=id";
        rq.headers = hdr.buf;
        rq.body = body.buf;
        rq.body_len = (DWORD)body.len;
        if (http_request(&rq, &r) == 0 && r.status == 200) json_str(json_get(r.body, "id"), folder, fn);
        else { log_w(TRW(L"Could not create the Drive folder (%d)", L"Nie udało się utworzyć folderu na Drive (%d)"), r.status);
               set_err(TRW(L"Creating the Drive folder", L"Tworzenie folderu na Drive"), 0, &r); }
        http_free(&r);
        sb_free(&hdr);
        sb_free(&body);
    }
    if (!folder[0]) return -1;
    EnterCriticalSection(&g_cfg_lock);
    snprintf(g_cfg.folder_id, sizeof g_cfg.folder_id, "%s", folder);
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
    return 0;
}

/* ---------------- upload: kawałki po 16 MB w jednej sesji, wznawianie ---------------- */
/* 64 MB: mniej przerw między kawałkami (każdy to osobne żądanie i czekanie na odpowiedź Google);
 * dane idą strumieniowo z pliku, więc rozmiar kawałka nie zwiększa zużycia RAM */
#define UPLOAD_CHUNK (64ull * 1024 * 1024)     /* wielokrotność 256 KB */

retry_fn g_upload_retry;

/* "bytes=0-1234" -> 1235 (następny bajt); brak -> 0 */
static uint64_t range_end(const char *r) {
    const char *d = strchr(r, '-');
    return d ? _strtoui64(d + 1, NULL, 10) + 1 : 0;
}

int drive_upload(const entry_t *e, const wchar_t *path, wchar_t *err, int errn) {
    g_err[0] = 0;
    char folder[128];
    if (ensure_folder(folder, sizeof folder)) {
        swprintf(err, errn, L"%s", g_err[0] ? g_err : TRW(L"No access to the Drive folder", L"Brak dostępu do folderu na Drive"));
        return -1;
    }

    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) return -1;
    uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (!size) return -1;

    /* nazwa pliku: "<gra> 2026-11-29_08-15-00.tar" */
    wchar_t safe[128];
    wcsncpy(safe, e->name, 127);
    safe[127] = 0;
    for (wchar_t *c = safe; *c; c++) if (*c < 32 || wcschr(L"/\\:*?\"<>|", *c)) *c = L'_';
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t wfn[200];
    swprintf(wfn, 200, L"%s %04d-%02d-%02d_%02d-%02d-%02d.tar", safe, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    char fname[600], id[64], name[512], epath[PATHLEN * 3], pc[64] = "";
    w2u(wfn, fname, sizeof fname);
    w2u(e->id, id, sizeof id);
    w2u(e->name, name, sizeof name);
    w2u(e->path, epath, sizeof epath);
    wchar_t pcw[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD pcn = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(pcw, &pcn)) w2u(pcw, pc, sizeof pc);

    char loc[2048] = "";
    uint64_t off = 0;
    int fails = 0, sessions = 0;
    while (fails < 6) {
        char auth[2200];
        if (auth_header(auth, sizeof auth)) {
            swprintf(err, errn, L"%s", g_err[0] ? g_err : TRW(L"Not signed in to Google Drive", L"Nie zalogowano do Google Drive"));
            return -1;
        }
        http_resp_t r;
        int rc, st;

        /* 1. nowa sesja (na start albo gdy stara wygasła) */
        if (!loc[0]) {
            if (++sessions > 3) break;
            sb_t hdr, meta;
            sb_init(&hdr);
            sb_init(&meta);
            sb_add(&hdr, auth);
            sb_add(&hdr, "Content-Type: application/json; charset=UTF-8\r\nX-Upload-Content-Type: application/x-tar\r\n");
            sb_printf(&hdr, "X-Upload-Content-Length: %llu\r\n", (unsigned long long)size);
            sb_add(&meta, "{\"name\":");
            sb_json_str(&meta, fname);
            sb_printf(&meta, ",\"parents\":[\"%s\"],\"mimeType\":\"application/x-tar\",\"description\":", folder);
            {
                sb_t d;
                sb_init(&d);
                sb_printf(&d, "%s\n%s\n%s", name, epath, pc);
                sb_json_str(&meta, d.buf);
                sb_free(&d);
            }
            sb_add(&meta, ",\"appProperties\":{\"app\":\"pcsavesync\",\"id\":");
            sb_json_str(&meta, id);
            sb_add(&meta, ",\"pc\":");
            sb_json_str(&meta, pc);
            sb_printf(&meta, ",\"fp\":\"%llx\"", (unsigned long long)e->fp);
            if (e->appid[0]) { sb_add(&meta, ",\"appid\":"); sb_json_str(&meta, e->appid); }
            sb_add(&meta, "}}");

            http_req_t rq = { 0 };
            rq.method = L"POST";
            rq.url = UPL "/files?uploadType=resumable&fields=id";
            rq.headers = hdr.buf;
            rq.body = meta.buf;
            rq.body_len = (DWORD)meta.len;
            rc = http_request(&rq, &r);
            sb_free(&hdr);
            sb_free(&meta);
            st = r.status;
            if (!rc && st == 200 && !strncmp(r.location, "https://", 8)) snprintf(loc, sizeof loc, "%s", r.location);
            else set_err(TRW(L"Upload start", L"Start wysyłania"), rc, &r);
            http_free(&r);
            if (!loc[0]) {
                fails++;
                log_w(TRW(L"Upload: session start failed (%d), attempt %d", L"Wysyłanie: start sesji nieudany (%d), próba %d"), st, fails);
                if (st == 401) drop_access();
                Sleep(3000);
                continue;
            }
            off = 0;
        }

        /* 2. kolejny kawałek */
        uint64_t n = size - off < UPLOAD_CHUNK ? size - off : UPLOAD_CHUNK;
        char hdr2[2400];
        snprintf(hdr2, sizeof hdr2, "%sContent-Type: application/x-tar\r\nContent-Range: bytes %llu-%llu/%llu\r\n", auth,
                 (unsigned long long)off, (unsigned long long)(off + n - 1), (unsigned long long)size);
        http_req_t up = { 0 };
        up.method = L"PUT";
        up.url = loc;
        up.headers = hdr2;
        up.body_file = path;
        up.body_off = off;
        up.body_n = n;
        up.prog_base = off;
        up.prog_total = size;
        up.progress = g_upload_progress;
        up.no_redirect = true;
        rc = http_request(&up, &r);
        st = r.status;
        if (!rc && (st == 200 || st == 201)) { http_free(&r); return 0; }
        if (!rc && st == 308) {                          /* kawałek przyjęty */
            uint64_t prev = off;
            off = range_end(r.range);
            http_free(&r);
            if (off > prev) fails = 0;
            else fails++;
            continue;
        }
        set_err(TRW(L"File upload", L"Wysyłanie pliku"), rc, &r);
        http_free(&r);
        fails++;
        log_w(TRW(L"Upload interrupted at %llu MB (%d), attempt %d - resuming",
                  L"Wysyłanie przerwane na %llu MB (%d), próba %d - wznawiam"), (unsigned long long)(off >> 20), st, fails);
        if (g_upload_retry) g_upload_retry(g_err);
        if (st == 404 || st == 410) { loc[0] = 0; Sleep(3000); continue; }    /* sesja wygasła */
        if (st == 401) drop_access();
        Sleep(fails < 3 ? 3000 : 10000);

        /* 3. ile dotarło? */
        if (auth_header(auth, sizeof auth)) continue;
        snprintf(hdr2, sizeof hdr2, "%sContent-Range: bytes */%llu\r\n", auth, (unsigned long long)size);
        http_req_t q = { 0 };
        q.method = L"PUT";
        q.url = loc;
        q.headers = hdr2;
        q.no_redirect = true;
        rc = http_request(&q, &r);
        st = r.status;
        if (!rc && (st == 200 || st == 201)) { http_free(&r); return 0; }   /* jednak doszło w całości */
        if (!rc && st == 308) off = range_end(r.range);
        else if (!rc && (st == 404 || st == 410)) loc[0] = 0;
        http_free(&r);
    }
    swprintf(err, errn, TRW(L"Upload failed: %s", L"Wysyłanie nieudane: %s"),
             g_err[0] ? g_err : TRW(L"check the connection", L"sprawdź połączenie"));
    return -1;
}

/* ---------------- lista / pobieranie / sprzątanie ---------------- */
static void iso_to_local(const char *iso, wchar_t *out, int n) {
    /* "2026-11-29T07:15:00.123Z" -> czas lokalny "29.11.2026 08:15:00" */
    SYSTEMTIME u = { 0 }, l;
    if (sscanf(iso, "%hu-%hu-%huT%hu:%hu:%hu", &u.wYear, &u.wMonth, &u.wDay, &u.wHour, &u.wMinute, &u.wSecond) == 6 &&
        SystemTimeToTzSpecificLocalTime(NULL, &u, &l)) {
        swprintf(out, n, L"%02d.%02d.%04d %02d:%02d:%02d", l.wDay, l.wMonth, l.wYear, l.wHour, l.wMinute, l.wSecond);
    } else {
        u2w(iso, out, n);
    }
}

int drive_list(const wchar_t *entry_id, drive_file_t *out, int max) {
    char folder[128];
    if (ensure_folder(folder, sizeof folder)) return -1;
    char id[64], q[600], qe[1800], url[2400];
    w2u(entry_id, id, sizeof id);
    snprintf(q, sizeof q, "'%s' in parents and trashed=false and appProperties has { key='id' and value='%s' }", folder, id);
    url_encode(q, qe, sizeof qe);
    snprintf(url, sizeof url, API "/files?spaces=drive&pageSize=100&orderBy=createdTime%%20desc"
                              "&fields=files(id,name,size,createdTime)&q=%s", qe);
    http_resp_t r;
    if (drive_get(url, &r) || r.status != 200) {
        log_w(TRW(L"Drive backup list failed (%d)", L"Lista kopii z Drive nieudana (%d)"), r.status);
        set_err(TRW(L"Drive backup list", L"Lista kopii z Drive"), 0, &r);
        http_free(&r);
        return -1;
    }
    int n = 0;
    for (const char *e = json_arr_first(json_get(r.body, "files")); e && n < max; e = json_arr_next(e)) {
        drive_file_t *f = &out[n++];
        memset(f, 0, sizeof *f);
        char nm[480], cr[64] = "";
        json_str(json_get(e, "id"), f->id, sizeof f->id);
        json_str(json_get(e, "name"), nm, sizeof nm);
        u2w(nm, f->name, 160);
        json_str(json_get(e, "createdTime"), cr, sizeof cr);
        iso_to_local(cr, f->created, 40);
        f->size = json_int(json_get(e, "size"), 0);
    }
    http_free(&r);
    return n;
}

static bool valid_id(const char *id) {
    if (!*id || strlen(id) > 120) return false;
    for (; *id; id++) if (!isalnum((unsigned char)*id) && *id != '-' && *id != '_') return false;
    return true;
}

int drive_download(const char *file_id, const wchar_t *path) {
    if (!valid_id(file_id)) return -1;
    char auth[2200], url[512];
    if (auth_header(auth, sizeof auth)) return -1;
    snprintf(url, sizeof url, API "/files/%s?alt=media", file_id);
    http_req_t rq = { 0 };
    rq.method = L"GET";
    rq.url = url;
    rq.headers = auth;
    rq.resp_file = path;
    rq.progress = g_upload_progress;
    http_resp_t r;
    int rc = http_request(&rq, &r);
    int st = r.status;
    http_free(&r);
    if (rc || st != 200) {
        log_w(TRW(L"Download failed (%d)", L"Pobieranie nieudane (%d)"), st);
        swprintf(g_err, 256, TRW(L"Download: %d", L"Pobieranie: %d"), st);
        DeleteFileW(path);
        return -1;
    }
    return 0;
}

int drive_delete(const char *file_id) {
    if (!valid_id(file_id)) return -1;
    char auth[2200], url[512];
    if (auth_header(auth, sizeof auth)) return -1;
    snprintf(url, sizeof url, API "/files/%s", file_id);
    http_req_t rq = { 0 };
    rq.method = L"DELETE";
    rq.url = url;
    rq.headers = auth;
    http_resp_t r;
    int rc = http_request(&rq, &r);
    int ok = !rc && (r.status == 204 || r.status == 200 || r.status == 404);   /* 404 = już nie ma */
    if (!ok) set_err(TRW(L"Drive delete", L"Usuwanie z Drive"), rc, &r);
    http_free(&r);
    return ok ? 0 : -1;
}

int drive_prune(const wchar_t *entry_id, int keep) {
    drive_file_t *files = (drive_file_t *)calloc(100, sizeof(drive_file_t));
    if (!files) return -1;
    int n = drive_list(entry_id, files, 100);
    for (int i = keep; i < n; i++)
        if (drive_delete(files[i].id) == 0)
            log_w(TRW(L"Deleted old backup: %s", L"Usunięto starą kopię: %s"), files[i].name);
    free(files);
    return 0;
}

/* "2026-11-29T07:15:00.123Z" -> czas uniksowy */
static int64_t iso_unix(const char *iso) {
    SYSTEMTIME u = { 0 };
    FILETIME ft;
    if (sscanf(iso, "%hu-%hu-%huT%hu:%hu:%hu", &u.wYear, &u.wMonth, &u.wDay, &u.wHour, &u.wMinute, &u.wSecond) != 6 ||
        !SystemTimeToFileTime(&u, &ft)) return 0;
    return ft_to_unix(ft);
}

/* wszystkie pliki w folderze, stronami po 1000; cb(element JSON) dla każdego; -1 = błąd */
static int list_all(const char *fields, void (*cb)(const char *e, void *ctx), void *ctx) {
    char folder[128];
    if (ensure_folder(folder, sizeof folder)) return -1;
    char q[300], qe[900], token[600] = "", te[1800];
    snprintf(q, sizeof q, "'%s' in parents and trashed=false", folder);
    url_encode(q, qe, sizeof qe);
    int n = 0;
    for (;;) {
        char url[4096];
        url_encode(token, te, sizeof te);
        snprintf(url, sizeof url, API "/files?spaces=drive&pageSize=1000&orderBy=createdTime%%20desc"
                                  "&fields=nextPageToken,files(%s)&q=%s%s%s", fields, qe, token[0] ? "&pageToken=" : "", te);
        http_resp_t r;
        if (drive_get(url, &r) || r.status != 200) {
            set_err(TRW(L"Drive backup list", L"Lista kopii z Drive"), 0, &r);
            http_free(&r);
            return -1;
        }
        for (const char *e = json_arr_first(json_get(r.body, "files")); e; e = json_arr_next(e)) { cb(e, ctx); n++; }
        token[0] = 0;
        json_str(json_get(r.body, "nextPageToken"), token, sizeof token);
        http_free(&r);
        if (!token[0]) return n;
    }
}

/* ---- duplikaty: ta sama nazwa i rozmiar (ten sam backup wysłany kilka razy); zostaje najnowszy ---- */
typedef struct { uint64_t h; long long size; char id[128]; } dup_ent_t;
typedef struct { dup_ent_t *v; int n, cap; } dup_list_t;

static void dup_cb(const char *e, void *ctx) {
    dup_list_t *L = (dup_list_t *)ctx;
    if (L->n == L->cap) {
        int nc = L->cap ? L->cap * 2 : 1024;
        dup_ent_t *nv = (dup_ent_t *)realloc(L->v, sizeof(dup_ent_t) * (size_t)nc);
        if (!nv) return;
        L->v = nv;
        L->cap = nc;
    }
    dup_ent_t *d = &L->v[L->n++];
    char nm[600] = "";
    json_str(json_get(e, "name"), nm, sizeof nm);
    d->h = fnv1a(0, nm, strlen(nm));
    d->size = json_int(json_get(e, "size"), -1);
    json_str(json_get(e, "id"), d->id, sizeof d->id);
}

int drive_dedup(int *found, int *deleted) {
    *found = *deleted = 0;
    g_err[0] = 0;
    dup_list_t L = { NULL, 0, 0 };
    if (list_all("id,name,size", dup_cb, &L) < 0) { free(L.v); return -1; }
    for (int i = 0; i < L.n; i++) {
        bool dup = false;
        for (int j = 0; j < i && !dup; j++) dup = L.v[j].h == L.v[i].h && L.v[j].size == L.v[i].size;
        if (!dup) continue;
        (*found)++;
        if (g_upload_progress) g_upload_progress((uint64_t)*found, (uint64_t)L.n);
        if (drive_delete(L.v[i].id) == 0) (*deleted)++;
    }
    log_w(TRW(L"Duplicates: %d of %d files on Drive, deleted %d", L"Duplikaty: %d z %d plików na Drive, usunięto %d"),
          *found, L.n, *deleted);
    free(L.v);
    return 0;
}

/* ---- miejsce na Drive + gry z kopiami ---- */
typedef struct { usage_t *v; int n, cap; uint64_t total; int files; } usage_list_t;

static void usage_cb(const char *e, void *ctx) {
    usage_list_t *U = (usage_list_t *)ctx;
    long long sz = json_int(json_get(e, "size"), 0);
    if (sz < 0) sz = 0;
    U->total += (uint64_t)sz;
    U->files++;
    const char *ap = json_get(e, "appProperties");
    char id[64] = "";
    if (ap) json_str(json_get(ap, "id"), id, sizeof id);
    if (!id[0]) return;
    wchar_t wid[IDLEN];
    u2w(id, wid, IDLEN);
    usage_t *u = NULL;
    for (int i = 0; i < U->n; i++) if (!wcscmp(U->v[i].id, wid)) { u = &U->v[i]; break; }
    if (!u) {
        if (U->n == U->cap) {
            int nc = U->cap ? U->cap * 2 : 64;
            usage_t *nv = (usage_t *)realloc(U->v, sizeof(usage_t) * (size_t)nc);
            if (!nv) return;
            U->v = nv;
            U->cap = nc;
        }
        u = &U->v[U->n++];
        memset(u, 0, sizeof *u);
        wcscpy(u->id, wid);
    }
    u->count++;
    u->bytes += (uint64_t)sz;
    char cr[64] = "";
    json_str(json_get(e, "createdTime"), cr, sizeof cr);
    int64_t ct = iso_unix(cr);
    if (ct > u->newest) {
        u->newest = ct;
        char fp[32] = "", desc[PATHLEN * 4] = "";
        json_str(json_get(ap, "fp"), fp, sizeof fp);
        u->fp = _strtoui64(fp, NULL, 16);
        json_str(json_get(ap, "appid"), u->appid, sizeof u->appid);
        json_str(json_get(e, "description"), desc, sizeof desc);    /* "nazwa\nścieżka\nkomputer" */
        char *nl1 = strchr(desc, '\n');
        if (nl1) {
            *nl1 = 0;
            char *nl2 = strchr(nl1 + 1, '\n');
            if (nl2) *nl2 = 0;
            u2w(nl1 + 1, u->path, PATHLEN);
        }
        u2w(desc, u->name, 128);
    }
}

int drive_usage(usage_t **out, uint64_t *total, int *files, uint64_t *qused, uint64_t *qlimit) {
    g_err[0] = 0;
    usage_list_t U = { NULL, 0, 0, 0, 0 };
    *out = NULL;
    if (list_all("id,size,createdTime,description,appProperties", usage_cb, &U) < 0) { free(U.v); return -1; }
    *total = U.total;
    *files = U.files;
    *qused = *qlimit = 0;
    http_resp_t r;
    if (drive_get(API "/about?fields=storageQuota", &r) == 0 && r.status == 200) {
        const char *sq = json_get(r.body, "storageQuota");
        if (sq) {
            *qused = (uint64_t)json_int(json_get(sq, "usage"), 0);
            *qlimit = (uint64_t)json_int(json_get(sq, "limit"), 0);
        }
    }
    http_free(&r);
    *out = U.v;
    return U.n;
}

/* nazwa gry ze sklepu Steam (publiczne API) */
int steam_store_name(const char *appid, wchar_t *out, int n) {
    out[0] = 0;
    for (const char *c = appid; *c; c++) if (*c < '0' || *c > '9') return 1;
    char url[200];
    snprintf(url, sizeof url, "https://store.steampowered.com/api/appdetails?appids=%s&filters=basic", appid);
    http_req_t rq = { 0 };
    rq.method = L"GET";
    rq.url = url;
    http_resp_t r;
    int rc = http_request(&rq, &r);
    int st = r.status;
    if (rc || st == 429 || st >= 500) {
        swprintf(g_err, 256, TRW(L"Steam store: %d", L"Sklep Steam: %d"), st);
        http_free(&r);
        return -1;
    }
    int res = 1;
    const char *o = st == 200 ? json_get(r.body, appid) : NULL;
    const char *ok = o ? json_get(o, "success") : NULL;
    if (ok && !strncmp(ok, "true", 4)) {
        char nm[400] = "";
        json_str(json_get(json_get(o, "data"), "name"), nm, sizeof nm);
        if (nm[0]) { u2w(nm, out, n); res = 0; }
    }
    http_free(&r);
    return res;
}
