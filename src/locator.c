/* PC SaveSync - wyszukiwanie folderów z save'ami w najczęstszych miejscach */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shlobj.h>

/* ------------------------------------------------------------------ */
/* Identyfikator i odcisk                                              */
/* ------------------------------------------------------------------ */
void make_id(const wchar_t *path, wchar_t out[IDLEN]) {
    wchar_t full[PATHLEN];
    if (!GetFullPathNameW(path, PATHLEN, full, NULL)) wcsncpy(full, path, PATHLEN - 1);
    full[PATHLEN - 1] = 0;
    size_t l = wcslen(full);
    while (l > 3 && (full[l - 1] == L'\\' || full[l - 1] == L'/')) full[--l] = 0;
    CharLowerW(full);
    char u[PATHLEN * 3];
    w2u(full, u, sizeof u);
    uint64_t h = fnv1a(0, u, strlen(u));
    swprintf(out, IDLEN, L"e%016llx", (unsigned long long)h);
}

static void fp_walk(const wchar_t *dir, const wchar_t *rel, uint64_t *h, uint64_t *size, int *files, int64_t *maxmt) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        wchar_t sub[PATHLEN], r2[PATHLEN];
        path_join(sub, dir, fd.cFileName);
        if (*rel) swprintf(r2, PATHLEN, L"%s\\%s", rel, fd.cFileName);
        else wcsncpy(r2, fd.cFileName, PATHLEN - 1), r2[PATHLEN - 1] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { fp_walk(sub, r2, h, size, files, maxmt); continue; }
        CharLowerW(r2);
        uint64_t fsz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        uint64_t mt = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        uint64_t fh = fnv1a(0, r2, wcslen(r2) * sizeof(wchar_t));
        fh = fnv1a(fh, &fsz, sizeof fsz);
        fh = fnv1a(fh, &mt, sizeof mt);
        *h ^= fh;
        *size += fsz;
        (*files)++;
        int64_t ut = ft_to_unix(fd.ftLastWriteTime);
        if (ut > *maxmt) *maxmt = ut;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

void entry_fingerprint(entry_t *e) {
    uint64_t h = 0x5EED, sz = 0;
    int n = 0;
    int64_t mt = 0;
    fp_walk(e->path, L"", &h, &sz, &n, &mt);
    e->fp = h;
    e->size = sz;
    e->files = n;
    e->mtime = mt;
}

/* ------------------------------------------------------------------ */
/* Lista wyników                                                       */
/* ------------------------------------------------------------------ */
typedef struct { entry_t *v; int n, cap; } elist_t;

static entry_t *add(elist_t *L, const wchar_t *name, const wchar_t *source, const wchar_t *path, int prio) {
    if (!path || !*path || !dir_exists(path) || !dir_has_files(path, true)) return NULL;
    if (L->n == L->cap) {
        int nc = L->cap ? L->cap * 2 : 64;
        entry_t *nv = (entry_t *)realloc(L->v, sizeof(entry_t) * (size_t)nc);
        if (!nv) return NULL;
        L->v = nv;
        L->cap = nc;
    }
    entry_t *e = &L->v[L->n++];
    memset(e, 0, sizeof *e);
    wcsncpy(e->name, name, 127);
    wcsncpy(e->source, source, 63);
    if (!GetFullPathNameW(path, PATHLEN, e->path, NULL)) wcsncpy(e->path, path, PATHLEN - 1);
    size_t l = wcslen(e->path);
    while (l > 3 && e->path[l - 1] == L'\\') e->path[--l] = 0;
    e->prio = prio;
    e->installed = true;
    make_id(e->path, e->id);
    return e;
}

/* podkatalogi (bez . i ..) - malloc, zwalniać free_dirs */
typedef struct { wchar_t (*v)[PATHLEN]; int n; } dirs_t;

static dirs_t list_dirs(const wchar_t *root) {
    dirs_t d = { NULL, 0 };
    int cap = 0;
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", root);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchLimitToDirectories, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) return d;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (d.n == cap) {
            cap = cap ? cap * 2 : 32;
            void *nv = realloc(d.v, sizeof(*d.v) * (size_t)cap);
            if (!nv) break;
            d.v = (wchar_t (*)[PATHLEN])nv;
        }
        path_join(d.v[d.n++], root, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return d;
}

static void free_dirs(dirs_t *d) { free(d->v); d->v = NULL; d->n = 0; }

static bool in_list(const wchar_t *name, const wchar_t *const *list) {
    for (; *list; list++) if (!_wcsicmp(name, *list)) return true;
    return false;
}

static const wchar_t *const SKIP_NAMES[] = {
    L"Launcher", L"Social Club", L"Logs", L"Log", L"Cache", L"Crashes", L"CrashDumps", L"Screenshots",
    L"Downloads", L"Temp", L"EA Desktop", L"Origin", NULL,
};

static const wchar_t *const LOCALLOW_SKIP[] = {
    L"Microsoft", L"Sun", L"Oracle", L"Adobe", L"Intel", L"AMD", L"NVIDIA", L"Mozilla", L"Google",
    L"Unity", L"Temp", L"IGDump", L"Packages", L"Apple", L"Apple Computer", L"Autodesk", L"Java",
    L"Microsoft Help", L"LogiShrd", L"Logitech", L"Razer", L"Corsair", L"Steam", NULL,
};

static const wchar_t *const UNREAL_SKIP[] = {
    L"UnrealEngine", L"EpicGamesLauncher", L"Microsoft", L"Google", L"Temp", L"Packages", NULL,
};

static const wchar_t *const PUBLISHERS[] = {
    L"Rockstar Games", L"Electronic Arts", L"EA Games", L"BioWare", L"Paradox Interactive",
    L"Klei", L"Larian Studios", L"Square Enix", L"CD Projekt Red", L"NBGI", L"FromSoftware",
    L"SEGA", L"Bethesda", L"Ubisoft", L"Remedy", L"Techland", L"11 bit studios", NULL,
};

/* znane gry z nietypowymi lokalizacjami */
static const struct { const wchar_t *name, *path; } KNOWN[] = {
    { L"Minecraft",                     L"%APPDATA%\\.minecraft\\saves" },
    { L"Stardew Valley",                L"%APPDATA%\\StardewValley\\Saves" },
    { L"Factorio",                      L"%APPDATA%\\Factorio\\saves" },
    { L"Elden Ring",                    L"%APPDATA%\\EldenRing" },
    { L"Dark Souls III",                L"%APPDATA%\\DarkSoulsIII" },
    { L"Sekiro",                        L"%APPDATA%\\Sekiro" },
    { L"Armored Core VI",               L"%APPDATA%\\ArmoredCore6" },
    { L"Dark Souls Remastered",         L"%DOCUMENTS%\\NBGI\\DARK SOULS REMASTERED" },
    { L"Baldur's Gate 3",               L"%LOCALAPPDATA%\\Larian Studios\\Baldur's Gate 3\\PlayerProfiles" },
    { L"Divinity: Original Sin 2",      L"%DOCUMENTS%\\Larian Studios\\Divinity Original Sin 2 Definitive Edition\\PlayerProfiles" },
    { L"The Witcher 3",                 L"%DOCUMENTS%\\The Witcher 3\\gamesaves" },
    { L"The Witcher 2",                 L"%DOCUMENTS%\\Witcher 2\\gamesaves" },
    { L"Cyberpunk 2077",                L"%SAVEDGAMES%\\CD Projekt Red\\Cyberpunk 2077" },
    { L"GTA V",                         L"%DOCUMENTS%\\Rockstar Games\\GTA V\\Profiles" },
    { L"Red Dead Redemption 2",         L"%DOCUMENTS%\\Rockstar Games\\Red Dead Redemption 2\\Profiles" },
    { L"Euro Truck Simulator 2",        L"%DOCUMENTS%\\Euro Truck Simulator 2\\profiles" },
    { L"American Truck Simulator",      L"%DOCUMENTS%\\American Truck Simulator\\profiles" },
    { L"Hades",                         L"%DOCUMENTS%\\Saved Games\\Hades" },
    { L"The Sims 4",                    L"%DOCUMENTS%\\Electronic Arts\\The Sims 4\\saves" },
    { L"Mass Effect Legendary Edition", L"%DOCUMENTS%\\BioWare\\Mass Effect Legendary Edition\\Save" },
    { L"Kingdom Come: Deliverance",     L"%SAVEDGAMES%\\kingdomcome\\saves" },
    { L"Hollow Knight",                 L"%LOCALLOW%\\Team Cherry\\Hollow Knight" },
    { L"Satisfactory",                  L"%LOCALAPPDATA%\\FactoryGame\\Saved\\SaveGames" },
    { L"Palworld",                      L"%LOCALAPPDATA%\\Pal\\Saved\\SaveGames" },
};

typedef struct {
    wchar_t appdata[PATHLEN], local[PATHLEN], docs[PATHLEN], saved[PATHLEN], locallow[PATHLEN];
} folders_t;

static void known_folder(const KNOWNFOLDERID *id, wchar_t *out) {
    PWSTR p = NULL;
    out[0] = 0;
    if (SHGetKnownFolderPath(id, 0, NULL, &p) == S_OK) {
        wcsncpy(out, p, PATHLEN - 1);
        out[PATHLEN - 1] = 0;
        CoTaskMemFree(p);
    }
}

static void expand(const folders_t *f, const wchar_t *tpl, wchar_t *out) {
    static const struct { const wchar_t *tok; size_t off; } T[] = {
        { L"%APPDATA%", offsetof(folders_t, appdata) },
        { L"%LOCALAPPDATA%", offsetof(folders_t, local) },
        { L"%DOCUMENTS%", offsetof(folders_t, docs) },
        { L"%SAVEDGAMES%", offsetof(folders_t, saved) },
        { L"%LOCALLOW%", offsetof(folders_t, locallow) },
    };
    out[0] = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        size_t tl = wcslen(T[i].tok);
        if (!wcsncmp(tpl, T[i].tok, tl)) {
            const wchar_t *base = (const wchar_t *)((const char *)f + T[i].off);
            if (!*base) return;
            swprintf(out, PATHLEN, L"%s%s", base, tpl + tl);
            return;
        }
    }
    wcsncpy(out, tpl, PATHLEN - 1);
}

/* dzieci katalogu jako gry; katalog bez plików z podfolderami = folder wydawcy */
static void add_children(elist_t *L, const wchar_t *root, const wchar_t *source, int prio) {
    dirs_t d = list_dirs(root);
    for (int i = 0; i < d.n; i++) {
        const wchar_t *nm = path_name(d.v[i]);
        if (in_list(nm, SKIP_NAMES)) continue;
        bool files = dir_has_files(d.v[i], false);
        dirs_t subs = list_dirs(d.v[i]);
        if (!files && subs.n > 0) {
            for (int j = 0; j < subs.n; j++) {
                const wchar_t *sn = path_name(subs.v[j]);
                if (in_list(sn, SKIP_NAMES)) continue;
                wchar_t label[128];
                swprintf(label, 128, L"%s (%s)", sn, nm);
                add(L, label, source, subs.v[j], prio);
            }
        } else {
            add(L, nm, source, d.v[i], prio);
        }
        free_dirs(&subs);
    }
    free_dirs(&d);
}

/* ------------------------------------------------------------------ */
/* Steam                                                               */
/* ------------------------------------------------------------------ */
static bool steam_path(wchar_t *out) {
    if (reg_str(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", out, PATHLEN)) {
        for (wchar_t *p = out; *p; p++) if (*p == L'/') *p = L'\\';
        return dir_exists(out);
    }
    wcscpy(out, L"C:\\Program Files (x86)\\Steam");
    return dir_exists(out);
}

/* wartość "klucz" "wartość" z pliku VDF/ACF, zaczynając od p */
static const char *vdf_value(const char *p, const char *key, char *out, size_t n) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return NULL;
    const char *q = k + strlen(pat);
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '"') return NULL;
    q++;
    size_t o = 0;
    while (*q && *q != '"' && o + 1 < n) {
        if (*q == '\\' && q[1] == '\\') q++;
        out[o++] = *q++;
    }
    out[o] = 0;
    return q;
}

void steam_libraries(wchar_t libs[][PATHLEN], int *n, int max) {
    *n = 0;
    wchar_t steam[PATHLEN];
    if (!steam_path(steam) || max < 1) return;
    wcscpy(libs[(*n)++], steam);
    wchar_t vdf[PATHLEN];
    path_join(vdf, steam, L"steamapps\\libraryfolders.vdf");
    char *t = read_file_w(vdf, NULL);
    if (!t) return;
    const char *p = t;
    char val[PATHLEN * 2];
    while (*n < max && (p = vdf_value(p, "path", val, sizeof val))) {
        wchar_t w[PATHLEN];
        u2w(val, w, PATHLEN);
        bool dup = false;
        for (int i = 0; i < *n; i++) if (!_wcsicmp(libs[i], w)) dup = true;
        if (!dup && dir_exists(w)) wcscpy(libs[(*n)++], w);
    }
    free(t);
}

bool steam_installed(const char *appid) {
    wchar_t libs[16][PATHLEN], f[PATHLEN];
    int nl;
    steam_libraries(libs, &nl, 16);
    for (int i = 0; i < nl; i++) {
        swprintf(f, PATHLEN, L"%s\\steamapps\\appmanifest_%hs.acf", libs[i], appid);
        if (file_exists(f)) return true;
    }
    return false;
}

typedef struct { char appid[16]; wchar_t name[128]; } appname_t;

static int steam_app_names(appname_t **out) {
    wchar_t libs[16][PATHLEN];
    int nl;
    steam_libraries(libs, &nl, 16);
    appname_t *v = NULL;
    int n = 0, cap = 0;
    for (int i = 0; i < nl; i++) {
        wchar_t pat[PATHLEN];
        swprintf(pat, PATHLEN, L"%s\\steamapps\\appmanifest_*.acf", libs[i]);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t f[PATHLEN];
            swprintf(f, PATHLEN, L"%s\\steamapps\\%s", libs[i], fd.cFileName);
            char *t = read_file_w(f, NULL);
            if (!t) continue;
            char id[16] = "", nm[256] = "";
            vdf_value(t, "appid", id, sizeof id);
            vdf_value(t, "name", nm, sizeof nm);
            free(t);
            if (!id[0] || !nm[0]) continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                appname_t *nv = (appname_t *)realloc(v, sizeof(appname_t) * (size_t)cap);
                if (!nv) break;
                v = nv;
            }
            strcpy(v[n].appid, id);
            u2w(nm, v[n].name, 128);
            n++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    *out = v;
    return n;
}

static void add_steam_cloud(elist_t *L) {
    wchar_t steam[PATHLEN], userdata[PATHLEN];
    if (!steam_path(steam)) return;
    path_join(userdata, steam, L"userdata");
    appname_t *names = NULL;
    int nn = steam_app_names(&names);
    /* zapamiętaj nazwy - przydadzą się po odinstalowaniu gry */
    EnterCriticalSection(&g_cfg_lock);
    for (int i = 0; i < nn; i++) cfg_set_name(names[i].appid, names[i].name);
    LeaveCriticalSection(&g_cfg_lock);
    dirs_t users = list_dirs(userdata);
    for (int u = 0; u < users.n; u++) {
        dirs_t apps = list_dirs(users.v[u]);
        for (int a = 0; a < apps.n; a++) {
            const wchar_t *appid = path_name(apps.v[a]);
            bool digits = *appid != 0;
            for (const wchar_t *c = appid; *c; c++) if (*c < L'0' || *c > L'9') digits = false;
            if (!digits || !wcscmp(appid, L"7") || !wcscmp(appid, L"760") ||
                !wcscmp(appid, L"241100") || !wcscmp(appid, L"228980")) continue;
            wchar_t remote[PATHLEN];
            path_join(remote, apps.v[a], L"remote");
            char aid[16];
            w2u(appid, aid, sizeof aid);
            wchar_t label[128];
            swprintf(label, 128, TRW(L"Steam game %s", L"Gra Steam %s"), appid);
            bool known = false;
            for (int i = 0; i < nn; i++) if (!strcmp(names[i].appid, aid)) { wcscpy(label, names[i].name); known = true; break; }
            bool inst = known || steam_installed(aid);
            if (!known) {
                EnterCriticalSection(&g_cfg_lock);
                const wchar_t *cn = cfg_name(aid);
                if (cn) { wcsncpy(label, cn, 127); label[127] = 0; }
                LeaveCriticalSection(&g_cfg_lock);
            }
            entry_t *e = add(L, label, L"Steam Cloud", remote, 2);
            if (e) { snprintf(e->appid, sizeof e->appid, "%s", aid); e->installed = inst; }
        }
        free_dirs(&apps);
    }
    free_dirs(&users);
    free(names);
}

/* ------------------------------------------------------------------ */
/* Ubisoft Connect                                                     */
/* ------------------------------------------------------------------ */
static void add_ubisoft(elist_t *L) {
    wchar_t dir[PATHLEN];
    if (!reg_str(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher", L"InstallDir", dir, PATHLEN))
        wcscpy(dir, L"C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher");
    for (wchar_t *p = dir; *p; p++) if (*p == L'/') *p = L'\\';
    wchar_t saves[PATHLEN];
    path_join(saves, dir, L"savegames");
    if (!dir_exists(saves)) return;

    HKEY k = NULL;
    RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs", 0, KEY_READ, &k);

    dirs_t accs = list_dirs(saves);
    for (int a = 0; a < accs.n; a++) {
        dirs_t games = list_dirs(accs.v[a]);
        for (int g = 0; g < games.n; g++) {
            const wchar_t *id = path_name(games.v[g]);
            wchar_t label[128], inst[PATHLEN];
            swprintf(label, 128, TRW(L"Ubisoft – game %s", L"Ubisoft – gra %s"), id);
            if (k) {
                DWORD bytes = sizeof inst;
                if (RegGetValueW(k, id, L"InstallDir", RRF_RT_REG_SZ, NULL, inst, &bytes) == ERROR_SUCCESS && inst[0]) {
                    for (wchar_t *p = inst; *p; p++) if (*p == L'/') *p = L'\\';
                    size_t l = wcslen(inst);
                    while (l && inst[l - 1] == L'\\') inst[--l] = 0;
                    wcsncpy(label, path_name(inst), 127);
                    label[127] = 0;
                }
            }
            add(L, label, L"Ubisoft Connect", games.v[g], 3);
        }
        free_dirs(&games);
    }
    free_dirs(&accs);
    if (k) RegCloseKey(k);
}

/* ------------------------------------------------------------------ */
static bool is_inside(const wchar_t *child, const wchar_t *parent) {
    size_t pl = wcslen(parent);
    return wcslen(child) > pl && !_wcsnicmp(child, parent, pl) && child[pl] == L'\\';
}

static int cmp_prio(const void *a, const void *b) {
    const entry_t *x = (const entry_t *)a, *y = (const entry_t *)b;
    if (x->prio != y->prio) return x->prio - y->prio;
    return (int)wcslen(x->path) - (int)wcslen(y->path);
}

static int cmp_name(const void *a, const void *b) {
    const entry_t *x = (const entry_t *)a, *y = (const entry_t *)b;
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, x->name, -1, y->name, -1, NULL, NULL, 0) - 2;
}

int locate_saves(entry_t **out) {
    elist_t L = { NULL, 0, 0 };
    folders_t *f = (folders_t *)calloc(1, sizeof(folders_t));
    if (!f) { *out = NULL; return 0; }
    known_folder(&FOLDERID_RoamingAppData, f->appdata);
    known_folder(&FOLDERID_LocalAppData, f->local);
    known_folder(&FOLDERID_Documents, f->docs);
    known_folder(&FOLDERID_SavedGames, f->saved);
    known_folder(&FOLDERID_LocalAppDataLow, f->locallow);
    wchar_t p[PATHLEN];

    /* 0. dodane ręcznie */
    EnterCriticalSection(&g_cfg_lock);
    int nc = g_cfg.ncustom;
    custom_t *cust = (custom_t *)malloc(sizeof(custom_t) * (size_t)(nc ? nc : 1));
    if (cust) memcpy(cust, g_cfg.custom, sizeof(custom_t) * (size_t)nc);
    LeaveCriticalSection(&g_cfg_lock);
    for (int i = 0; cust && i < nc; i++)
        add(&L, cust[i].name[0] ? cust[i].name : path_name(cust[i].path), TRW(L"Added manually", L"Dodane ręcznie"), cust[i].path, 0);
    free(cust);

    /* 1. znane gry */
    for (size_t i = 0; i < sizeof KNOWN / sizeof KNOWN[0]; i++) {
        expand(f, KNOWN[i].path, p);
        if (p[0]) add(&L, KNOWN[i].name, TRW(L"Known game", L"Znana gra"), p, 1);
    }

    /* 2. Steam Cloud */
    add_steam_cloud(&L);

    /* 3. Moje gry, Zapisane gry */
    path_join(p, f->docs, L"My Games");
    add_children(&L, p, TRW(L"My Games (Documents)", L"Moje gry (Dokumenty)"), 3);
    if (f->saved[0]) add_children(&L, f->saved, TRW(L"Saved Games", L"Zapisane gry"), 3);
    path_join(p, f->docs, L"Saved Games");
    add_children(&L, p, TRW(L"Saved Games (Documents)", L"Zapisane gry (Dokumenty)"), 3);

    /* 4. foldery wydawców w Dokumentach */
    for (int i = 0; PUBLISHERS[i]; i++) {
        path_join(p, f->docs, PUBLISHERS[i]);
        dirs_t d = list_dirs(p);
        for (int j = 0; j < d.n; j++) {
            const wchar_t *nm = path_name(d.v[j]);
            if (!in_list(nm, SKIP_NAMES)) add(&L, nm, PUBLISHERS[i], d.v[j], 3);
        }
        free_dirs(&d);
    }

    /* 5. Unreal Engine: %LOCALAPPDATA%\<gra>\Saved\SaveGames */
    {
        dirs_t d = list_dirs(f->local);
        for (int j = 0; j < d.n; j++) {
            const wchar_t *nm = path_name(d.v[j]);
            if (in_list(nm, UNREAL_SKIP)) continue;
            path_join(p, d.v[j], L"Saved\\SaveGames");
            if (dir_exists(p)) add(&L, nm, L"Unreal Engine", p, 4);
        }
        free_dirs(&d);
    }

    /* 6. Unity: LocalLow\<firma>\<gra> */
    if (f->locallow[0]) {
        dirs_t comps = list_dirs(f->locallow);
        for (int c = 0; c < comps.n; c++) {
            const wchar_t *cn = path_name(comps.v[c]);
            if (in_list(cn, LOCALLOW_SKIP)) continue;
            dirs_t games = list_dirs(comps.v[c]);
            for (int g = 0; g < games.n; g++) {
                const wchar_t *gn = path_name(games.v[g]);
                if (in_list(gn, SKIP_NAMES) || !_wcsicmp(gn, L"Unity")) continue;
                wchar_t src[64];
                swprintf(src, 64, L"Unity (%s)", cn);
                add(&L, gn, src, games.v[g], 4);
            }
            free_dirs(&games);
        }
        free_dirs(&comps);
    }

    /* 7. Ubisoft Connect */
    add_ubisoft(&L);

    /* 8. Xbox / Game Pass */
    {
        path_join(p, f->local, L"Packages");
        dirs_t d = list_dirs(p);
        for (int j = 0; j < d.n; j++) {
            wchar_t wgs[PATHLEN];
            path_join(wgs, d.v[j], L"SystemAppData\\wgs");
            if (!dir_exists(wgs)) continue;
            /* "BethesdaSoftworks.Starfield_3275kfvn8vcwc" -> "Starfield" */
            wchar_t nm[128];
            wcsncpy(nm, path_name(d.v[j]), 127);
            nm[127] = 0;
            wchar_t *us = wcsrchr(nm, L'_');
            if (us) *us = 0;
            wchar_t *dot = wcschr(nm, L'.');
            const wchar_t *label = (dot && dot[1]) ? dot + 1 : nm;
            add(&L, label, L"Xbox / Game Pass", wgs, 4);
        }
        free_dirs(&d);
    }
    free(f);

    /* ---- duplikaty i zagnieżdżenia: wygrywa niższy priorytet, potem krótsza ścieżka ---- */
    if (L.n) qsort(L.v, (size_t)L.n, sizeof(entry_t), cmp_prio);
    int w = 0;
    for (int i = 0; i < L.n; i++) {
        bool keep = true;
        for (int j = 0; j < w && keep; j++) {
            if (!wcscmp(L.v[i].id, L.v[j].id) || is_inside(L.v[i].path, L.v[j].path) ||
                is_inside(L.v[j].path, L.v[i].path)) keep = false;
        }
        if (keep) { if (w != i) L.v[w] = L.v[i]; w++; }
    }
    L.n = w;

    /* nazwy zmienione przez użytkownika + ukryte */
    EnterCriticalSection(&g_cfg_lock);
    w = 0;
    for (int i = 0; i < L.n; i++) {
        if (cfg_hidden(L.v[i].id)) continue;
        wcscpy(L.v[i].auto_name, L.v[i].name);
        const wchar_t *rn = cfg_renamed(L.v[i].id);
        if (rn && *rn) { wcsncpy(L.v[i].name, rn, 127); L.v[i].name[127] = 0; }
        if (w != i) L.v[w] = L.v[i];
        w++;
    }
    LeaveCriticalSection(&g_cfg_lock);
    L.n = w;

    if (L.n) qsort(L.v, (size_t)L.n, sizeof(entry_t), cmp_name);
    *out = L.v;
    return L.n;
}
