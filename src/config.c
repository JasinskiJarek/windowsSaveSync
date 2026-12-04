/* PC SaveSync - konfiguracja (%APPDATA%\PcSaveSync\config.ini, UTF-8)
 * Token Google jest szyfrowany DPAPI (odczyta go tylko Twoje konto Windows).
 */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wincrypt.h>

config_t g_cfg;
CRITICAL_SECTION g_cfg_lock;

static void defaults(void) {
    memset(&g_cfg, 0, sizeof g_cfg);
    wcscpy(g_cfg.drive_folder, L"PC SaveSync");
    g_cfg.auto_sync = 1;
    g_cfg.pause_gaming = 1;
    g_cfg.start_min = 1;
    g_cfg.notify = 1;
    g_cfg.keep_versions = 5;
    g_cfg.poll_seconds = 5;
    g_cfg.max_mb = 1024;
    strcpy(g_cfg.lang, "en");
    g_cfg.only_installed = 1;
    wcscpy(g_cfg.exclude, EXCL_DEFAULT);
}

/* ---------------- DPAPI ---------------- */
static void hex_enc(const BYTE *d, DWORD n, char *out, size_t outsz) {
    static const char hx[] = "0123456789abcdef";
    size_t o = 0;
    /* 2 znaki na bajt + \0 (wcześniej "o + 3" gubiło ostatni bajt -> token nie dawał się odszyfrować) */
    for (DWORD i = 0; i < n && o + 2 < outsz; i++) { out[o++] = hx[d[i] >> 4]; out[o++] = hx[d[i] & 15]; }
    out[o] = 0;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void protect(const char *plain, sb_t *out) {
    DATA_BLOB in = { (DWORD)strlen(plain), (BYTE *)plain }, enc = { 0 };
    if (!plain[0]) return;
    if (CryptProtectData(&in, L"PcSaveSync", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &enc)) {
        char *hex = (char *)malloc(enc.cbData * 2 + 1);
        if (hex) {
            hex_enc(enc.pbData, enc.cbData, hex, enc.cbData * 2 + 1);
            sb_add(out, hex);
            free(hex);
        }
        LocalFree(enc.pbData);
    }
}

static void unprotect(const char *hex, char *out, size_t outsz) {
    out[0] = 0;
    size_t n = strlen(hex) / 2;
    if (!n) return;
    BYTE *bin = (BYTE *)malloc(n);
    if (!bin) return;
    for (size_t i = 0; i < n; i++) bin[i] = (BYTE)(hexv(hex[2 * i]) * 16 + hexv(hex[2 * i + 1]));
    DATA_BLOB in = { (DWORD)n, bin }, dec = { 0 };
    if (CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dec)) {
        size_t l = dec.cbData < outsz - 1 ? dec.cbData : outsz - 1;
        memcpy(out, dec.pbData, l);
        out[l] = 0;
        SecureZeroMemory(dec.pbData, dec.cbData);
        LocalFree(dec.pbData);
    } else {
        log_w(TRW(L"Could not decrypt the saved Google token (error %lu) - sign in again",
                  L"Nie udało się odszyfrować zapisanego tokenu Google (błąd %lu) - zaloguj się ponownie"), GetLastError());
    }
    free(bin);
}

/* ---------------- odczyt ---------------- */
static void kv(char *k, char *v) {
    wchar_t w[PATHLEN];
    if (!strcmp(k, "client_id")) snprintf(g_cfg.client_id, sizeof g_cfg.client_id, "%s", v);
    else if (!strcmp(k, "client_secret")) snprintf(g_cfg.client_secret, sizeof g_cfg.client_secret, "%s", v);
    else if (!strcmp(k, "refresh_token_dpapi")) unprotect(v, g_cfg.refresh_token, sizeof g_cfg.refresh_token);
    else if (!strcmp(k, "folder_id")) snprintf(g_cfg.folder_id, sizeof g_cfg.folder_id, "%s", v);
    else if (!strcmp(k, "drive_folder")) u2w(v, g_cfg.drive_folder, 64);
    else if (!strcmp(k, "auto_sync")) g_cfg.auto_sync = atoi(v);
    else if (!strcmp(k, "pause_gaming")) g_cfg.pause_gaming = atoi(v);
    else if (!strcmp(k, "start_windows")) g_cfg.start_windows = atoi(v);
    else if (!strcmp(k, "start_min")) g_cfg.start_min = atoi(v);
    else if (!strcmp(k, "notify")) g_cfg.notify = atoi(v);
    else if (!strcmp(k, "keep_versions")) g_cfg.keep_versions = atoi(v);
    else if (!strcmp(k, "poll_seconds")) g_cfg.poll_seconds = atoi(v);
    else if (!strcmp(k, "max_mb")) g_cfg.max_mb = atoi(v);
    else if (!strcmp(k, "lang")) snprintf(g_cfg.lang, sizeof g_cfg.lang, "%s", strcmp(v, "pl") ? "en" : "pl");
    else if (!strcmp(k, "debug")) g_cfg.debug = atoi(v);
    else if (!strcmp(k, "only_installed")) g_cfg.only_installed = atoi(v);
    else if (!strcmp(k, "start_delay")) g_cfg.start_delay = atoi(v);
    else if (!strcmp(k, "sort")) g_cfg.sort = atoi(v);
    else if (!strcmp(k, "exclude")) u2w(v, g_cfg.exclude, EXCL_LEN);
    else if (!strcmp(k, "name") && g_cfg.nnames < MAX_NAMES) {
        char *bar = strchr(v, '|');
        if (!bar || bar - v >= 16) return;
        *bar = 0;
        appname_cache_t *a = &g_cfg.names[g_cfg.nnames++];
        snprintf(a->appid, sizeof a->appid, "%s", v);
        u2w(bar + 1, a->name, 128);
    }
    else if (!strcmp(k, "custom") && g_cfg.ncustom < MAX_CUSTOM) {
        char *bar = strchr(v, '|');
        if (!bar) return;
        *bar = 0;
        custom_t *c = &g_cfg.custom[g_cfg.ncustom++];
        u2w(v, c->name, 128);
        u2w(bar + 1, c->path, PATHLEN);
    } else if (!strcmp(k, "hidden") && g_cfg.nhidden < MAX_HIDDEN) {
        u2w(v, g_cfg.hidden[g_cfg.nhidden++], IDLEN);
    } else if (!strcmp(k, "gamedir") && g_cfg.ngamedirs < MAX_GAMEDIRS) {
        u2w(v, w, PATHLEN);
        wcscpy(g_cfg.gamedirs[g_cfg.ngamedirs++], w);
    } else if (!strcmp(k, "synced") && g_cfg.nsynced < MAX_SYNCED) {
        char id[IDLEN];
        unsigned long long fp;
        long long ts;
        if (sscanf(v, "%19[^|]|%llx|%lld", id, &fp, &ts) == 3) {
            synced_t *s = &g_cfg.synced[g_cfg.nsynced++];
            u2w(id, s->id, IDLEN);
            s->fp = fp;
            s->ts = ts;
        }
    } else if (!strcmp(k, "renamed") && g_cfg.nrenamed < MAX_RENAMED) {
        char *bar = strchr(v, '|');
        if (!bar) return;
        *bar = 0;
        renamed_t *r = &g_cfg.renamed[g_cfg.nrenamed++];
        u2w(v, r->id, IDLEN);
        u2w(bar + 1, r->name, 128);
    }
}

void config_load(void) {
    InitializeCriticalSection(&g_cfg_lock);
    defaults();
    wchar_t path[PATHLEN];
    swprintf(path, PATHLEN, L"%s\\config.ini", g_dir_roaming);
    char *data = read_file_w(path, NULL);
    if (!data) return;
    char *save = NULL;
    for (char *line = strtok_s(data, "\r\n", &save); line; line = strtok_s(NULL, "\r\n", &save)) {
        if (!*line || *line == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        kv(line, eq + 1);
    }
    free(data);
    if (g_cfg.keep_versions < 1) g_cfg.keep_versions = 1;
    if (g_cfg.poll_seconds < 2) g_cfg.poll_seconds = 2;
    if (g_cfg.start_delay < 0) g_cfg.start_delay = 0;
    if (g_cfg.start_delay > 60) g_cfg.start_delay = 60;
    if (g_cfg.sort < 0 || g_cfg.sort > 4) g_cfg.sort = 0;
}

void config_save(void) {
    sb_t s;
    sb_init(&s);
    char u[PATHLEN * 3];
    EnterCriticalSection(&g_cfg_lock);
    sb_add(&s, "# PC SaveSync\r\n");
    sb_printf(&s, "client_id=%s\r\nclient_secret=%s\r\nrefresh_token_dpapi=", g_cfg.client_id, g_cfg.client_secret);
    protect(g_cfg.refresh_token, &s);
    sb_printf(&s, "\r\nfolder_id=%s\r\n", g_cfg.folder_id);
    w2u(g_cfg.drive_folder, u, sizeof u);
    sb_printf(&s, "drive_folder=%s\r\n", u);
    sb_printf(&s, "auto_sync=%d\r\npause_gaming=%d\r\nstart_windows=%d\r\nstart_min=%d\r\nnotify=%d\r\n",
              g_cfg.auto_sync, g_cfg.pause_gaming, g_cfg.start_windows, g_cfg.start_min, g_cfg.notify);
    sb_printf(&s, "keep_versions=%d\r\npoll_seconds=%d\r\nmax_mb=%d\r\n",
              g_cfg.keep_versions, g_cfg.poll_seconds, g_cfg.max_mb);
    sb_printf(&s, "lang=%s\r\ndebug=%d\r\nonly_installed=%d\r\nstart_delay=%d\r\nsort=%d\r\n",
              g_cfg.lang, g_cfg.debug, g_cfg.only_installed, g_cfg.start_delay, g_cfg.sort);
    w2u(g_cfg.exclude, u, sizeof u);
    sb_printf(&s, "exclude=%s\r\n", u);
    for (int i = 0; i < g_cfg.nnames; i++) {
        char n[400];
        w2u(g_cfg.names[i].name, n, sizeof n);
        sb_printf(&s, "name=%s|%s\r\n", g_cfg.names[i].appid, n);
    }
    for (int i = 0; i < g_cfg.ncustom; i++) {
        char n[400];
        w2u(g_cfg.custom[i].name, n, sizeof n);
        w2u(g_cfg.custom[i].path, u, sizeof u);
        sb_printf(&s, "custom=%s|%s\r\n", n, u);
    }
    for (int i = 0; i < g_cfg.nhidden; i++) {
        w2u(g_cfg.hidden[i], u, sizeof u);
        sb_printf(&s, "hidden=%s\r\n", u);
    }
    for (int i = 0; i < g_cfg.ngamedirs; i++) {
        w2u(g_cfg.gamedirs[i], u, sizeof u);
        sb_printf(&s, "gamedir=%s\r\n", u);
    }
    for (int i = 0; i < g_cfg.nsynced; i++) {
        w2u(g_cfg.synced[i].id, u, sizeof u);
        sb_printf(&s, "synced=%s|%llx|%lld\r\n", u,
                  (unsigned long long)g_cfg.synced[i].fp, (long long)g_cfg.synced[i].ts);
    }
    for (int i = 0; i < g_cfg.nrenamed; i++) {
        char n[400];
        w2u(g_cfg.renamed[i].id, u, sizeof u);
        w2u(g_cfg.renamed[i].name, n, sizeof n);
        sb_printf(&s, "renamed=%s|%s\r\n", u, n);
    }
    LeaveCriticalSection(&g_cfg_lock);

    wchar_t path[PATHLEN];
    swprintf(path, PATHLEN, L"%s\\config.ini", g_dir_roaming);
    if (write_file_atomic_w(path, s.buf, s.len)) log_w(TRW(L"Could not save the configuration", L"Nie udało się zapisać konfiguracji"));
    sb_free(&s);
}

/* ---------------- pomocnicze (wywołujący trzyma g_cfg_lock, jeśli trzeba) ---------------- */
synced_t *cfg_synced(const wchar_t *id, bool create) {
    for (int i = 0; i < g_cfg.nsynced; i++)
        if (!wcscmp(g_cfg.synced[i].id, id)) return &g_cfg.synced[i];
    if (!create || g_cfg.nsynced >= MAX_SYNCED) return NULL;
    synced_t *s = &g_cfg.synced[g_cfg.nsynced++];
    memset(s, 0, sizeof *s);
    wcsncpy(s->id, id, IDLEN - 1);
    return s;
}

bool cfg_hidden(const wchar_t *id) {
    for (int i = 0; i < g_cfg.nhidden; i++) if (!wcscmp(g_cfg.hidden[i], id)) return true;
    return false;
}

void cfg_hide(const wchar_t *id) {
    if (cfg_hidden(id) || g_cfg.nhidden >= MAX_HIDDEN) return;
    wcsncpy(g_cfg.hidden[g_cfg.nhidden++], id, IDLEN - 1);
}

const wchar_t *cfg_renamed(const wchar_t *id) {
    for (int i = 0; i < g_cfg.nrenamed; i++) if (!wcscmp(g_cfg.renamed[i].id, id)) return g_cfg.renamed[i].name;
    return NULL;
}

void cfg_set_renamed(const wchar_t *id, const wchar_t *name) {
    for (int i = 0; i < g_cfg.nrenamed; i++)
        if (!wcscmp(g_cfg.renamed[i].id, id)) {
            if (!name[0]) g_cfg.renamed[i] = g_cfg.renamed[--g_cfg.nrenamed];   /* nazwa automatyczna */
            else wcsncpy(g_cfg.renamed[i].name, name, 127);
            return;
        }
    if (!name[0]) return;
    if (g_cfg.nrenamed >= MAX_RENAMED) return;
    renamed_t *r = &g_cfg.renamed[g_cfg.nrenamed++];
    memset(r, 0, sizeof *r);
    wcsncpy(r->id, id, IDLEN - 1);
    wcsncpy(r->name, name, 127);
}

const wchar_t *cfg_name(const char *appid) {
    for (int i = 0; i < g_cfg.nnames; i++) if (!strcmp(g_cfg.names[i].appid, appid)) return g_cfg.names[i].name;
    return NULL;
}

void cfg_set_name(const char *appid, const wchar_t *name) {
    if (!appid[0] || !name[0] || strlen(appid) >= 16) return;
    for (int i = 0; i < g_cfg.nnames; i++)
        if (!strcmp(g_cfg.names[i].appid, appid)) { wcsncpy(g_cfg.names[i].name, name, 127); g_cfg.names[i].name[127] = 0; return; }
    if (g_cfg.nnames >= MAX_NAMES) return;
    appname_cache_t *a = &g_cfg.names[g_cfg.nnames++];
    snprintf(a->appid, sizeof a->appid, "%s", appid);
    wcsncpy(a->name, name, 127);
    a->name[127] = 0;
}

void cfg_remove_custom_by_id(const wchar_t *id) {
    int w = 0;
    for (int i = 0; i < g_cfg.ncustom; i++) {
        wchar_t cid[IDLEN];
        make_id(g_cfg.custom[i].path, cid);
        if (wcscmp(cid, id)) g_cfg.custom[w++] = g_cfg.custom[i];
    }
    g_cfg.ncustom = w;
}

void cfg_add_custom(const wchar_t *name, const wchar_t *path) {
    wchar_t id[IDLEN];
    make_id(path, id);
    cfg_remove_custom_by_id(id);
    int w = 0;   /* odkryj, jeśli wcześniej ukryto */
    for (int i = 0; i < g_cfg.nhidden; i++)
        if (wcscmp(g_cfg.hidden[i], id)) wcscpy(g_cfg.hidden[w++], g_cfg.hidden[i]);
    g_cfg.nhidden = w;
    if (g_cfg.ncustom >= MAX_CUSTOM) return;
    custom_t *c = &g_cfg.custom[g_cfg.ncustom++];
    wcsncpy(c->name, name, 127);
    c->name[127] = 0;
    wcsncpy(c->path, path, PATHLEN - 1);
    c->path[PATHLEN - 1] = 0;
}

void set_autostart(bool on, bool minimized) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                      KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[PATHLEN], cmd[PATHLEN + 32];
        GetModuleFileNameW(NULL, exe, PATHLEN);
        swprintf(cmd, PATHLEN + 32, L"\"%s\"%s", exe, minimized ? L" --minimized" : L"");
        RegSetValueExW(k, L"PcSaveSync", 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"PcSaveSync");
    }
    RegCloseKey(k);
}
