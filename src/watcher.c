/* PC SaveSync - wykrywanie uruchomionych i zamkniętych gier
 *
 * Co poll_seconds pobiera listę procesów (CreateToolhelp32Snapshot). Grą jest proces,
 * którego .exe leży w folderze z grami (Steam, Epic, GOG, Ubisoft, Xbox, X:\Games,
 * foldery dodane w ustawieniach). Ścieżka procesu jest odczytywana raz (cache po PID).
 */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>

void engine_on_game_exit(void);   /* engine.c */

#define MAX_ROOTS 96
#define MAX_PIDS  1024

typedef struct { DWORD pid; signed char is_game; wchar_t exe[64]; } pidinfo_t;

static wchar_t  roots[MAX_ROOTS][PATHLEN];   /* małe litery, zakończone \ */
static int      nroots;
static DWORD    roots_at;
static pidinfo_t cache[MAX_PIDS];
static int      ncache;
static CRITICAL_SECTION w_lock;
static wchar_t  running_exe[64];
static bool     running;
static volatile LONG invalidate;

static const wchar_t *const EXCLUDE_PARTS[] = {
    L"\\epic games\\launcher\\", L"\\rockstar games\\launcher\\", L"\\steamapps\\common\\steamworks shared\\",
    L"\\steamapps\\common\\steam controller configs\\", L"\\steamapps\\common\\steamvr\\",
    L"\\ubisoft game launcher\\", L"\\ea desktop\\", L"\\gog galaxy\\galaxyclient", NULL,
};

static const wchar_t *const EXCLUDE_EXE[] = {
    L"unitycrashhandler64.exe", L"unitycrashhandler32.exe", L"crashreportclient.exe",
    L"easyanticheat.exe", L"easyanticheat_eos.exe", L"beservice.exe", L"start_protected_game.exe", NULL,
};

static void add_root(const wchar_t *p) {
    if (!p || !*p || nroots >= MAX_ROOTS) return;
    wchar_t full[PATHLEN];
    if (!GetFullPathNameW(p, PATHLEN - 2, full, NULL)) return;
    for (wchar_t *c = full; *c; c++) if (*c == L'/') *c = L'\\';
    size_t l = wcslen(full);
    while (l && full[l - 1] == L'\\') full[--l] = 0;
    if (!dir_exists(full)) return;
    wcscat(full, L"\\");
    CharLowerW(full);
    for (int i = 0; i < nroots; i++) if (!wcscmp(roots[i], full)) return;
    wcscpy(roots[nroots++], full);
}

static void add_registry_paths(const wchar_t *key, const wchar_t *val) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    wchar_t sub[256];
    for (DWORD i = 0;; i++) {
        DWORD n = 256;
        if (RegEnumKeyExW(k, i, sub, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        wchar_t path[PATHLEN];
        DWORD bytes = sizeof path;
        if (RegGetValueW(k, sub, val, RRF_RT_REG_SZ, NULL, path, &bytes) == ERROR_SUCCESS) add_root(path);
    }
    RegCloseKey(k);
}

static void find_roots(void) {
    nroots = 0;

    /* Steam */
    wchar_t libs[16][PATHLEN];
    int nl;
    steam_libraries(libs, &nl, 16);
    for (int i = 0; i < nl; i++) {
        wchar_t p[PATHLEN];
        path_join(p, libs[i], L"steamapps\\common");
        add_root(p);
    }

    /* Epic: manifesty *.item z polem InstallLocation */
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests\\*.item", &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t f[PATHLEN];
            swprintf(f, PATHLEN, L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests\\%s", fd.cFileName);
            char *t = read_file_w(f, NULL);
            if (!t) continue;
            char loc[PATHLEN * 2];
            if (json_str(json_get(t, "InstallLocation"), loc, sizeof loc) == 0 && loc[0]) {
                wchar_t w[PATHLEN];
                u2w(loc, w, PATHLEN);
                add_root(w);
            }
            free(t);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    /* GOG, Ubisoft */
    add_registry_paths(L"SOFTWARE\\WOW6432Node\\GOG.com\\Games", L"path");
    add_registry_paths(L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs", L"InstallDir");

    /* typowe foldery na dyskach stałych */
    DWORD mask = GetLogicalDrives();
    for (int d = 0; d < 26; d++) {
        if (!(mask & (1u << d))) continue;
        wchar_t root[8];
        swprintf(root, 8, L"%c:\\", L'A' + d);
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        static const wchar_t *const SUBS[] = {
            L"Games", L"XboxGames", L"GOG Games", L"Epic Games", L"SteamLibrary\\steamapps\\common", NULL,
        };
        for (int s = 0; SUBS[s]; s++) {
            wchar_t p[PATHLEN];
            swprintf(p, PATHLEN, L"%s%s", root, SUBS[s]);
            add_root(p);
        }
    }
    wchar_t pf[PATHLEN], pf86[PATHLEN];
    GetEnvironmentVariableW(L"ProgramFiles", pf, PATHLEN);
    GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, PATHLEN);
    static const wchar_t *const PF_SUBS[] = {
        L"Epic Games", L"EA Games", L"Electronic Arts", L"Rockstar Games", L"GOG Galaxy\\Games", NULL,
    };
    for (int s = 0; PF_SUBS[s]; s++) {
        wchar_t p[PATHLEN];
        path_join(p, pf, PF_SUBS[s]);
        add_root(p);
        path_join(p, pf86, PF_SUBS[s]);
        add_root(p);
    }
    wchar_t p[PATHLEN];
    path_join(p, pf86, L"Origin Games");
    add_root(p);
    path_join(p, pf86, L"Ubisoft\\Ubisoft Game Launcher\\games");
    add_root(p);

    /* foldery z ustawień */
    EnterCriticalSection(&g_cfg_lock);
    int ng = g_cfg.ngamedirs;
    static wchar_t extra[MAX_GAMEDIRS][PATHLEN];
    memcpy(extra, g_cfg.gamedirs, sizeof(extra[0]) * (size_t)ng);
    LeaveCriticalSection(&g_cfg_lock);
    for (int i = 0; i < ng; i++) add_root(extra[i]);
}

static signed char classify(DWORD pid, wchar_t *exe_out) {
    exe_out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    wchar_t path[PATHLEN];
    DWORD n = PATHLEN;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &n);
    CloseHandle(h);
    if (!ok) return 0;
    CharLowerW(path);
    const wchar_t *name = path_name(path);
    for (int i = 0; EXCLUDE_EXE[i]; i++) if (!wcscmp(name, EXCLUDE_EXE[i])) return 0;
    for (int i = 0; EXCLUDE_PARTS[i]; i++) if (wcsstr(path, EXCLUDE_PARTS[i])) return 0;
    for (int i = 0; i < nroots; i++) {
        if (!wcsncmp(path, roots[i], wcslen(roots[i]))) {
            wcsncpy(exe_out, name, 63);
            exe_out[63] = 0;
            return 1;
        }
    }
    return 0;
}

static void tick(void) {
    if (!roots_at || GetTickCount() - roots_at > 10 * 60 * 1000 || InterlockedExchange(&invalidate, 0)) {
        EnterCriticalSection(&w_lock);
        find_roots();
        ncache = 0;
        LeaveCriticalSection(&w_lock);
        roots_at = GetTickCount() | 1;
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    static pidinfo_t next[MAX_PIDS];
    int nnext = 0;
    int games_now = 0;
    wchar_t first_game[64] = L"";
    bool exited = false;

    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    EnterCriticalSection(&w_lock);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID <= 4 || nnext >= MAX_PIDS) continue;
            pidinfo_t *found = NULL;
            for (int i = 0; i < ncache; i++) if (cache[i].pid == pe.th32ProcessID) { found = &cache[i]; break; }
            pidinfo_t pi;
            if (found) pi = *found;
            else {
                pi.pid = pe.th32ProcessID;
                pi.is_game = classify(pe.th32ProcessID, pi.exe);
                if (pi.is_game) log_w(TRW(L"Game started: %s", L"Uruchomiono grę: %s"), pi.exe);
            }
            next[nnext++] = pi;
            if (pi.is_game) {
                if (!games_now) wcscpy(first_game, pi.exe);
                games_now++;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    /* gry, które zniknęły */
    for (int i = 0; i < ncache; i++) {
        if (!cache[i].is_game) continue;
        bool alive = false;
        for (int j = 0; j < nnext; j++) if (next[j].pid == cache[i].pid) { alive = true; break; }
        if (!alive) { log_w(TRW(L"Game closed: %s", L"Zamknięto grę: %s"), cache[i].exe); exited = true; }
    }
    memcpy(cache, next, sizeof(pidinfo_t) * (size_t)nnext);
    ncache = nnext;
    bool was = running;
    running = games_now > 0;
    wcscpy(running_exe, first_game);
    LeaveCriticalSection(&w_lock);

    if (was != running) ui_dirty(DIRTY_STATUS);
    if (exited) engine_on_game_exit();
}

static DWORD WINAPI watcher_thread(LPVOID arg) {
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        tick();
        int s = g_cfg.poll_seconds < 2 ? 2 : g_cfg.poll_seconds;
        Sleep((DWORD)s * 1000);
    }
    return 0;
}

void watcher_start(void) {
    InitializeCriticalSection(&w_lock);
    HANDLE t = CreateThread(NULL, 256 * 1024, watcher_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t) CloseHandle(t);
}

bool watcher_running(wchar_t *exe, int n) {
    EnterCriticalSection(&w_lock);
    bool r = running;
    if (exe && n) { wcsncpy(exe, running_exe, (size_t)n - 1); exe[n - 1] = 0; }
    LeaveCriticalSection(&w_lock);
    return r;
}

void watcher_invalidate(void) { InterlockedExchange(&invalidate, 1); }

void watcher_roots_text(wchar_t *out, int n) {
    out[0] = 0;
    EnterCriticalSection(&w_lock);
    for (int i = 0; i < nroots; i++) {
        size_t l = wcslen(out);
        if (l + wcslen(roots[i]) + 3 >= (size_t)n) break;
        wcscat(out, roots[i]);
        wcscat(out, L"\r\n");
    }
    if (!nroots) wcsncpy(out, TRW(L"(not detected yet - wait a few seconds)", L"(jeszcze nie wykryto - poczekaj kilka sekund)"), (size_t)n - 1);
    LeaveCriticalSection(&w_lock);
}
