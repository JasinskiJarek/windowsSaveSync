/* PC SaveSync - lista gier, kolejka zadań, backup i przywracanie
 * Jeden wątek roboczy w trybie tła (niski priorytet CPU i dysku).
 */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    jobtype_t type;
    wchar_t id[IDLEN];
    char file_id[128];
} job_t;

#define QMAX 512
#define FREE_RESERVE (1024ull * 1024 * 1024)    /* zostaw 1 GB wolnego miejsca */

static entry_t *g_entries;           /* lista widoczna w oknie: lokalne + tylko na Drive */
static int g_nentries;
static entry_t *g_local;             /* foldery znalezione na tym PC */
static int g_nlocal;
static usage_t *g_usage;             /* gry z kopiami na Drive (JOB_USAGE) */
static int g_nusage = -1;            /* -1 = jeszcze nie policzono */
static CRITICAL_SECTION e_lock;      /* listy + status */

static job_t q[QMAX];
static int q_head, q_len;
static job_t deferred[QMAX];
static int n_deferred;
static CRITICAL_SECTION q_lock;
static CONDITION_VARIABLE q_cond;

static engine_status_t g_st;
static volatile LONG g_login_cancel;

progress_fn g_upload_progress;

/* ---------------- status ---------------- */
static void set_op(const wchar_t *op) {
    EnterCriticalSection(&e_lock);
    wcsncpy(g_st.op, op ? op : L"", 191);
    g_st.op[191] = 0;
    g_st.done = g_st.total = 0;
    LeaveCriticalSection(&e_lock);
    ui_dirty(DIRTY_STATUS);
}

static void progress(uint64_t done, uint64_t total) {
    g_st.done = done;      /* zapis bez blokady - wartość tylko do wyświetlenia */
    g_st.total = total;
    ui_dirty(DIRTY_STATUS);
}

static void set_error(const wchar_t *msg) {
    EnterCriticalSection(&e_lock);
    wcsncpy(g_st.error, msg, 255);
    g_st.error[255] = 0;
    LeaveCriticalSection(&e_lock);
    log_w(TRW(L"ERROR: %s", L"BŁĄD: %s"), msg);
    ui_dirty(DIRTY_STATUS);
}

/* powiadomienia: błędy zawsze (gdy włączone), sukcesy pojedynczych zadań, reszta tylko w trybie szczegółowym */
enum { N_OK, N_FAIL, N_DEBUG };
static void notify(int kind, const wchar_t *msg) {
    if (!g_cfg.notify) return;
    if (kind == N_DEBUG && !g_cfg.debug) return;
    ui_notify(msg);
}

static void on_retry(const wchar_t *why) {
    wchar_t m[300];
    swprintf(m, 300, TRW(L"Upload interrupted - resuming (%s)", L"Wysyłanie przerwane - wznawiam (%s)"), why);
    notify(N_DEBUG, m);
}

void engine_status(engine_status_t *st) {
    EnterCriticalSection(&e_lock);
    *st = g_st;
    LeaveCriticalSection(&e_lock);
    EnterCriticalSection(&q_lock);
    st->deferred = n_deferred;
    LeaveCriticalSection(&q_lock);
}

static void entry_state(const wchar_t *id, int state, const wchar_t *msg) {
    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nentries; i++) {
        if (wcscmp(g_entries[i].id, id)) continue;
        g_entries[i].state = state;
        wcsncpy(g_entries[i].msg, msg ? msg : L"", 159);
        g_entries[i].msg[159] = 0;
        break;
    }
    LeaveCriticalSection(&e_lock);
    ui_dirty(DIRTY_LIST);
}

static bool find_entry(const wchar_t *id, entry_t *out) {
    bool ok = false;
    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nentries; i++)
        if (!wcscmp(g_entries[i].id, id)) { *out = g_entries[i]; ok = true; break; }
    if (!ok)   /* np. ukryta przez filtr "tylko zainstalowane" */
        for (int i = 0; i < g_nlocal; i++)
            if (!wcscmp(g_local[i].id, id)) { *out = g_local[i]; ok = true; break; }
    LeaveCriticalSection(&e_lock);
    return ok;
}

int engine_snapshot(entry_t **out) {
    EnterCriticalSection(&e_lock);
    int n = g_nentries;
    *out = (entry_t *)malloc(sizeof(entry_t) * (size_t)(n ? n : 1));
    if (*out && n) memcpy(*out, g_entries, sizeof(entry_t) * (size_t)n);
    LeaveCriticalSection(&e_lock);
    return *out ? n : 0;
}

bool engine_changed(const entry_t *e) {
    if (e->remote) return false;
    EnterCriticalSection(&g_cfg_lock);
    synced_t *s = cfg_synced(e->id, false);
    bool ch = !s || !s->fp || s->fp != e->fp;
    LeaveCriticalSection(&g_cfg_lock);
    return ch;
}

/* ostatni backup: z tego PC (synced) albo najnowsza kopia na Drive */
int64_t engine_last_sync(const entry_t *e) {
    EnterCriticalSection(&g_cfg_lock);
    synced_t *s = cfg_synced(e->id, false);
    int64_t t = s ? s->ts : 0;
    LeaveCriticalSection(&g_cfg_lock);
    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nusage; i++)
        if (!wcscmp(g_usage[i].id, e->id)) { if (g_usage[i].newest > t) t = g_usage[i].newest; break; }
    LeaveCriticalSection(&e_lock);
    return t;
}

/* czy w folderze nadrzędnym są pliki poza folderem gry (wtedy jego stara kopia zawiera coś więcej) */
static bool files_outside(const wchar_t *dir, const wchar_t *inner) {
    wchar_t pat[PATHLEN];
    swprintf(pat, PATHLEN, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool out = false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t sub[PATHLEN];
        path_join(sub, dir, fd.cFileName);
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out = !path_excluded(g_cfg.exclude, fd.cFileName, false);
        else if (path_related(sub, inner)) out = path_inside(inner, sub) && files_outside(sub, inner);
        else if (!path_excluded(g_cfg.exclude, fd.cFileName, true)) out = dir_has_files(sub, true);
    } while (!out && FindNextFileW(f, &fd));
    FindClose(f);
    return out;
}

/* stara kopia z ścieżki rpath jest zbędna, bo gra z lpath (na liście) obejmuje wszystko, co w niej było */
static bool superseded(const wchar_t *lpath, const wchar_t *rpath) {
    if (!rpath[0] || !path_related(lpath, rpath)) return false;
    if (!path_inside(lpath, rpath)) return true;          /* ta sama ścieżka albo stara kopia była podfolderem */
    return !files_outside(rpath, lpath);                  /* stara kopia była folderem nadrzędnym */
}

/* ---------------- lista: lokalne + tylko na Drive ---------------- */
/* wywoływane tylko z wątku roboczego */
static void merge(void) {
    /* stan "zainstalowana" dla gier tylko na Drive (pliki - bez blokady) */
    EnterCriticalSection(&e_lock);
    int nu = g_nusage > 0 ? g_nusage : 0;
    usage_t *u = (usage_t *)malloc(sizeof(usage_t) * (size_t)(nu ? nu : 1));
    if (u && nu) memcpy(u, g_usage, sizeof(usage_t) * (size_t)nu);
    LeaveCriticalSection(&e_lock);
    if (!u) return;
    bool *inst = (bool *)calloc((size_t)(nu ? nu : 1), sizeof(bool));
    if (!inst) { free(u); return; }
    wchar_t (*libs)[PATHLEN] = (wchar_t (*)[PATHLEN])malloc(sizeof(wchar_t) * PATHLEN * 16);
    int nl = 0;
    if (libs && nu) steam_libraries(libs, &nl, 16);
    for (int i = 0; i < nu; i++) {
        inst[i] = !u[i].appid[0];
        for (int k = 0; libs && k < nl && !inst[i]; k++) {
            wchar_t f[PATHLEN];
            swprintf(f, PATHLEN, L"%s\\steamapps\\appmanifest_%hs.acf", libs[k], u[i].appid);
            inst[i] = file_exists(f);
        }
    }
    free(libs);

    EnterCriticalSection(&g_cfg_lock);
    bool only = g_cfg.only_installed != 0;
    EnterCriticalSection(&e_lock);
    int cap = g_nlocal + nu;
    entry_t *v = (entry_t *)calloc((size_t)(cap ? cap : 1), sizeof(entry_t));
    int n = 0;
    for (int i = 0; v && i < g_nlocal; i++) {
        if (only && !g_local[i].installed) continue;
        entry_t *e = &v[n++];
        *e = g_local[i];
        e->remote = false;
        e->drive_count = 0;
        e->drive_bytes = 0;
        for (int k = 0; k < nu; k++)
            if (!wcscmp(u[k].id, e->id)) { e->drive_count = u[k].count; e->drive_bytes = u[k].bytes; break; }
    }
    for (int k = 0; v && k < nu; k++) {
        bool local = false;
        for (int i = 0; i < g_nlocal && !local; i++) local = !wcscmp(g_local[i].id, u[k].id);
        /* stare kopie folderu nadrzędnego/podrzędnego gry, która jest na liście - scalone (do sprzątnięcia) */
        for (int i = 0; i < g_nlocal && !local && u[k].path[0]; i++) local = superseded(g_local[i].path, u[k].path);
        if (local || cfg_hidden(u[k].id) || (only && !inst[k])) continue;
        entry_t *e = &v[n++];
        memset(e, 0, sizeof *e);
        wcscpy(e->id, u[k].id);
        snprintf(e->appid, sizeof e->appid, "%s", u[k].appid);
        const wchar_t *cn = u[k].appid[0] ? cfg_name(u[k].appid) : NULL;
        wcsncpy(e->auto_name, cn ? cn : (u[k].name[0] ? u[k].name : u[k].id), 127);
        const wchar_t *rn = cfg_renamed(e->id);
        wcsncpy(e->name, rn && *rn ? rn : e->auto_name, 127);
        wcsncpy(e->source, L"Google Drive", 63);
        wcsncpy(e->path, u[k].path, PATHLEN - 1);
        e->prio = 9;
        e->remote = true;
        e->installed = inst[k];
        e->mtime = u[k].newest;
        e->size = 0;
        e->drive_count = u[k].count;
        e->drive_bytes = u[k].bytes;
        e->state = ST_IDLE;
        wcscpy(e->msg, TRW(L"Only on Drive - restore to bring it back", L"Tylko na Drive - przywróć, aby odzyskać"));
    }
    /* zachowaj stan i komunikaty z poprzedniej listy */
    for (int i = 0; v && i < n; i++)
        for (int j = 0; j < g_nentries; j++)
            if (!wcscmp(v[i].id, g_entries[j].id)) {
                if (g_entries[j].state != ST_IDLE || !v[i].remote) {
                    v[i].state = g_entries[j].state;
                    wcscpy(v[i].msg, g_entries[j].msg);
                }
                break;
            }
    if (v) {
        free(g_entries);
        g_entries = v;
        g_nentries = n;
    }
    LeaveCriticalSection(&e_lock);
    LeaveCriticalSection(&g_cfg_lock);
    free(u);
    free(inst);
    ui_dirty(DIRTY_LIST);
}

/* po zmianie wersji / utracie settings.ini: rozpoznaj, które save'y już są na Drive */
static void recover(void) {
    int fixed = 0;
    EnterCriticalSection(&g_cfg_lock);
    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nlocal; i++) {
        entry_t *e = &g_local[i];
        synced_t *s = cfg_synced(e->id, false);
        if (s && s->fp == e->fp) continue;
        for (int k = 0; k < g_nusage; k++) {
            if (wcscmp(g_usage[k].id, e->id)) continue;
            /* ten sam odcisk, albo (stare kopie bez odcisku) save nie zmienił się od ostatniej kopii */
            bool same = g_usage[k].fp ? g_usage[k].fp == e->fp
                                      : (!s && e->mtime && e->mtime <= g_usage[k].newest);
            if (same) {
                s = cfg_synced(e->id, true);
                if (s) { s->fp = e->fp; s->ts = g_usage[k].newest; fixed++; }
            }
            break;
        }
    }
    LeaveCriticalSection(&e_lock);
    LeaveCriticalSection(&g_cfg_lock);
    if (fixed) {
        config_save();
        log_w(TRW(L"Recognised %d saves already backed up on Drive", L"Rozpoznano %d save'ów, które już są na Drive"), fixed);
    }
}

/* ---------------- kolejka ---------------- */
static void push(const job_t *j) {
    EnterCriticalSection(&q_lock);
    for (int i = 0; i < q_len; i++) {              /* bez duplikatów */
        job_t *o = &q[(q_head + i) % QMAX];
        if (o->type == j->type && !wcscmp(o->id, j->id) && !strcmp(o->file_id, j->file_id)) {
            LeaveCriticalSection(&q_lock);
            return;
        }
    }
    if (q_len < QMAX) {
        q[(q_head + q_len) % QMAX] = *j;
        q_len++;
        WakeConditionVariable(&q_cond);
    }
    LeaveCriticalSection(&q_lock);
}

static void pop(job_t *out) {
    EnterCriticalSection(&q_lock);
    while (!q_len) SleepConditionVariableCS(&q_cond, &q_lock, INFINITE);
    *out = q[q_head];
    q_head = (q_head + 1) % QMAX;
    q_len--;
    LeaveCriticalSection(&q_lock);
}

/* czy w kolejce czeka jeszcze zadanie tego typu (dla tej gry; id NULL = dowolnej) */
static bool queued(jobtype_t t, const wchar_t *id) {
    bool r = false;
    EnterCriticalSection(&q_lock);
    for (int i = 0; i < q_len && !r; i++) {
        job_t *o = &q[(q_head + i) % QMAX];
        r = o->type == t && (!id || !wcscmp(o->id, id));
    }
    LeaveCriticalSection(&q_lock);
    return r;
}

static void make_job(job_t *j, jobtype_t t, const wchar_t *id, const char *file_id) {
    memset(j, 0, sizeof *j);
    j->type = t;
    if (id) wcsncpy(j->id, id, IDLEN - 1);
    if (file_id) snprintf(j->file_id, sizeof j->file_id, "%s", file_id);
}

void engine_enqueue(jobtype_t t, const wchar_t *id, const char *file_id) {
    job_t j;
    make_job(&j, t, id, file_id);
    if (t == JOB_SYNC_ONE) entry_state(j.id, ST_QUEUED, TRW(L"Queued", L"W kolejce"));
    push(&j);
}

void engine_enqueue_batch(jobtype_t t, const wchar_t *id, const char (*file_ids)[128], int n) {
    for (int i = 0; i < n; i++) {
        job_t j;
        make_job(&j, t, id, file_ids[i]);
        push(&j);
    }
    if (n && id) entry_state(id, ST_QUEUED, TRW(L"Queued", L"W kolejce"));
}

static bool should_pause(void) { return g_cfg.pause_gaming && watcher_running(NULL, 0); }

static void defer(const job_t *j) {
    EnterCriticalSection(&q_lock);
    bool dup = false;
    for (int i = 0; i < n_deferred; i++)
        if (deferred[i].type == j->type && !wcscmp(deferred[i].id, j->id)) dup = true;
    if (!dup && n_deferred < QMAX) deferred[n_deferred++] = *j;
    LeaveCriticalSection(&q_lock);
    if (j->type == JOB_SYNC_ONE) entry_state(j->id, ST_QUEUED, TRW(L"Waiting for the game to close", L"Czeka na zamknięcie gry"));
    log_w(TRW(L"A game is running - job postponed until it closes", L"Gra uruchomiona - zadanie odłożone do jej zamknięcia"));
    ui_dirty(DIRTY_STATUS);
}

void engine_release_deferred(void) {
    job_t *tmp = (job_t *)malloc(sizeof(job_t) * QMAX);
    if (!tmp) return;
    EnterCriticalSection(&q_lock);
    int n = n_deferred;
    memcpy(tmp, deferred, sizeof(job_t) * (size_t)n);
    n_deferred = 0;
    LeaveCriticalSection(&q_lock);
    if (n) log_w(TRW(L"Resuming %d postponed jobs", L"Wznawiam %d odłożonych zadań"), n);
    for (int i = 0; i < n; i++) push(&tmp[i]);
    free(tmp);
    ui_dirty(DIRTY_STATUS);
}

/* wywoływane przez watcher po zamknięciu procesu gry */
static DWORD WINAPI after_exit(LPVOID arg) {
    (void)arg;
    Sleep(5000);                       /* daj grze dokończyć zapis */
    bool still = watcher_running(NULL, 0);
    if (!still) engine_release_deferred();
    if (g_cfg.auto_sync && drive_logged_in() && (!still || !g_cfg.pause_gaming))
        engine_enqueue(JOB_SYNC_CHANGED, NULL, NULL);
    return 0;
}

void engine_on_game_exit(void) {
    HANDLE t = CreateThread(NULL, 64 * 1024, after_exit, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t) CloseHandle(t);
}

void engine_cancel_login(void) { InterlockedExchange(&g_login_cancel, 1); }

static void fmt_size(uint64_t b, wchar_t *out, int n) {
    if (b >= 1024ull * 1024 * 1024) swprintf(out, n, L"%.2f GB", (double)b / 1073741824.0);
    else swprintf(out, n, L"%.1f MB", (double)b / 1048576.0);
}

/* ---------------- skan ---------------- */
static void do_scan(void) {
    set_op(TRW(L"Looking for save folders…", L"Szukanie folderów z save'ami…"));
    entry_t *found = NULL;
    int n = locate_saves(&found);
    for (int i = 0; i < n; i++) entry_fingerprint(&found[i]);
    EnterCriticalSection(&e_lock);
    free(g_local);
    g_local = found;
    g_nlocal = n;
    LeaveCriticalSection(&e_lock);
    if (g_nusage > 0) recover();
    merge();
    log_w(TRW(L"Found %d save folders", L"Znaleziono %d folderów z save'ami"), n);
}

/* ---------------- scalone duplikaty ----------------
 * Kopie na Drive z folderu nadrzędnego albo podrzędnego względem gry z listy (np. starsza wersja wykryła
 * "Gra\\Profil", teraz "Gra") są zbędne, gdy ta gra ma już aktualną kopię - usuń je z Drive. */
static void cleanup_merged(void) {
    /* kopie list bez trzymania blokady (engine_changed bierze blokadę ustawień) */
    EnterCriticalSection(&e_lock);
    int nl = g_nlocal, nu = g_nusage > 0 ? g_nusage : 0;
    entry_t *loc = (entry_t *)malloc(sizeof(entry_t) * (size_t)(nl ? nl : 1));
    usage_t *us = (usage_t *)malloc(sizeof(usage_t) * (size_t)(nu ? nu : 1));
    if (loc && nl) memcpy(loc, g_local, sizeof(entry_t) * (size_t)nl);
    if (us && nu) memcpy(us, g_usage, sizeof(usage_t) * (size_t)nu);
    LeaveCriticalSection(&e_lock);
    for (int k = 0; loc && us && k < nu; k++) {
        usage_t *u = &us[k];
        if (!u->path[0]) continue;
        bool exact = false;
        for (int i = 0; i < nl && !exact; i++) exact = !wcscmp(loc[i].id, u->id);
        if (exact) continue;
        for (int i = 0; i < nl; i++) {
            if (!superseded(loc[i].path, u->path)) continue;
            if (engine_changed(&loc[i])) break;                  /* najpierw aktualna kopia scalonej gry */
            if (queued(JOB_DELETE, u->id)) break;
            log_w(TRW(L"Duplicate: %d old backups of \"%s\" are covered by \"%s\" - deleting them from Drive",
                      L"Duplikat: %d starych kopii „%s” zawiera się w „%s” - usuwam je z Drive"),
                  u->count, u->name[0] ? u->name : u->id, loc[i].name);
            engine_enqueue(JOB_DELETE, u->id, "*");
            break;
        }
    }
    free(loc);
    free(us);
}

/* ---------------- miejsce na Drive ---------------- */
static void do_usage(void) {
    if (!drive_logged_in()) return;
    set_op(TRW(L"Counting backups on Google Drive…", L"Liczenie kopii na Google Drive…"));
    usage_t *u = NULL;
    uint64_t total = 0, qu = 0, ql = 0;
    int files = 0;
    int n = drive_usage(&u, &total, &files, &qu, &ql);
    if (n < 0) {
        free(u);
        wchar_t m[300];
        swprintf(m, 300, TRW(L"Could not read the backup list: %s", L"Nie udało się odczytać listy kopii: %s"), drive_last_error());
        set_error(m);
        return;
    }
    EnterCriticalSection(&e_lock);
    free(g_usage);
    g_usage = u;
    g_nusage = n;
    g_st.usage_ok = true;
    g_st.drive_bytes = total;
    g_st.drive_files = files;
    g_st.quota_used = qu;
    g_st.quota_limit = ql;
    g_st.usage_time = unix_now();
    LeaveCriticalSection(&e_lock);
    recover();
    merge();
    cleanup_merged();
    wchar_t sz[32];
    fmt_size(total, sz, 32);
    log_w(TRW(L"Google Drive: %d backups of %d games, %s", L"Google Drive: %d kopii %d gier, %s"), files, n, sz);
}

/* ---------------- backup ---------------- */
static int do_sync_one(const wchar_t *id, bool manual) {
    entry_t e;
    wchar_t m[300];
    if (!find_entry(id, &e)) return -1;
    if (e.remote) { entry_state(id, ST_ERROR, TRW(L"No save on this PC - only on Drive", L"Brak save'a na tym PC - jest tylko na Drive")); return -1; }
    if (!drive_logged_in()) { entry_state(id, ST_ERROR, TRW(L"Not signed in to Google Drive", L"Nie zalogowano do Google Drive")); return -1; }

    entry_fingerprint(&e);
    if (!e.files) { entry_state(id, ST_ERROR, TRW(L"The folder is empty", L"Folder jest pusty")); return -1; }
    if (g_cfg.max_mb > 0 && e.size > (uint64_t)g_cfg.max_mb * 1024 * 1024) {
        swprintf(m, 300, TRW(L"Too large (%llu MB, limit %d MB - change it in Settings)",
                             L"Za duże (%llu MB, limit %d MB - zmień w Ustawieniach)"),
                 (unsigned long long)(e.size >> 20), g_cfg.max_mb);
        entry_state(id, ST_ERROR, m);
        if (manual) notify(N_FAIL, m);
        return -1;
    }

    wchar_t tmpdir[PATHLEN], tar[PATHLEN], op[192];
    swprintf(tmpdir, PATHLEN, L"%s\\tmp", g_dir_local);
    mkdirs_w(tmpdir);
    swprintf(tar, PATHLEN, L"%s\\%s.tar", tmpdir, e.id);

    ULARGE_INTEGER fr;
    if (GetDiskFreeSpaceExW(tmpdir, &fr, NULL, NULL) && fr.QuadPart < e.size + FREE_RESERVE) {
        wchar_t a[32], b[32];
        fmt_size(e.size + FREE_RESERVE, a, 32);
        fmt_size(fr.QuadPart, b, 32);
        swprintf(m, 300, TRW(L"Not enough disk space (needs %s, free %s)", L"Za mało miejsca na dysku (potrzeba %s, wolne %s)"), a, b);
        entry_state(id, ST_ERROR, m);
        notify(N_FAIL, m);
        return -1;
    }

    entry_state(id, ST_WORKING, TRW(L"Packing…", L"Pakowanie…"));
    swprintf(op, 192, TRW(L"Packing: %s", L"Pakowanie: %s"), e.name);
    set_op(op);
    swprintf(m, 300, TRW(L"Backing up: %s", L"Kopia: %s"), e.name);
    notify(N_DEBUG, m);
    uint64_t fp_before = e.fp;
    /* OneDrive "pliki na żądanie": pliki tylko w chmurze są przy odczycie pobierane z internetu - bardzo wolno */
    int cfiles = 0;
    wchar_t *excl = (wchar_t *)malloc(sizeof(wchar_t) * EXCL_LEN);
    if (excl) {
        EnterCriticalSection(&g_cfg_lock);
        wcscpy(excl, g_cfg.exclude);
        LeaveCriticalSection(&g_cfg_lock);
    }
    uint64_t cbytes = cloud_only_bytes(e.path, excl, &cfiles);
    free(excl);
    if (cbytes) {
        wchar_t cs[32];
        fmt_size(cbytes, cs, 32);
        log_w(TRW(L"%s: %d files (%s) are cloud-only (OneDrive?) - Windows downloads them while packing, this is slow. "
                  L"Fix: right-click the folder -> \"Always keep on this device\".",
                  L"%s: %d plików (%s) jest tylko w chmurze (OneDrive?) - Windows pobiera je przy pakowaniu, to wolne. "
                  L"Rozwiązanie: prawy klik na folder -> \"Zawsze zachowuj na tym urządzeniu\"."),
              e.name, cfiles, cs);
        swprintf(op, 192, TRW(L"Packing (downloading %s from the cloud): %s", L"Pakowanie (pobieranie %s z chmury): %s"), cs, e.name);
        set_op(op);
    }
    ULONGLONG p0 = GetTickCount64();
    if (tar_pack(&e, tar, progress)) {
        DeleteFileW(tar);
        entry_state(id, ST_ERROR, TRW(L"Could not read the files (locked by the game?)", L"Nie udało się odczytać plików (zablokowane przez grę?)"));
        return -1;
    }

    {
        double ps = (double)(GetTickCount64() - p0) / 1000.0;
        log_w(TRW(L"Packed %s: %llu MB in %.0f s (%.1f MB/s)", L"Spakowano %s: %llu MB w %.0f s (%.1f MB/s)"), e.name,
              (unsigned long long)(e.size >> 20), ps, ps > 0.5 ? (double)e.size / 1048576.0 / ps : 0.0);
    }
    entry_state(id, ST_WORKING, TRW(L"Uploading…", L"Wysyłanie…"));
    swprintf(op, 192, TRW(L"Uploading: %s", L"Wysyłanie: %s"), e.name);
    set_op(op);
    wchar_t err[256] = L"";
    ULONGLONG t0 = GetTickCount64();
    int rc = drive_upload(&e, tar, err, 256);
    double secs = (double)(GetTickCount64() - t0) / 1000.0;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    uint64_t tsz = 0;
    if (GetFileAttributesExW(tar, GetFileExInfoStandard, &fa)) tsz = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    DeleteFileW(tar);
    if (rc) {
        entry_state(id, ST_ERROR, err[0] ? err : TRW(L"Upload failed", L"Wysyłanie nieudane"));
        swprintf(m, 300, L"%s: %s", e.name, err[0] ? err : TRW(L"upload failed", L"wysyłanie nieudane"));
        notify(N_FAIL, m);
        return -1;
    }

    swprintf(op, 192, TRW(L"Cleaning up Drive: %s", L"Porządki na Drive: %s"), e.name);
    set_op(op);
    drive_prune(e.id, g_cfg.keep_versions);

    EnterCriticalSection(&g_cfg_lock);
    synced_t *s = cfg_synced(e.id, true);
    if (s) { s->fp = fp_before; s->ts = unix_now(); }
    LeaveCriticalSection(&g_cfg_lock);
    config_save();

    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nlocal; i++)
        if (!wcscmp(g_local[i].id, id)) { g_local[i].fp = fp_before; g_local[i].size = e.size; break; }
    for (int i = 0; i < g_nentries; i++)
        if (!wcscmp(g_entries[i].id, id)) { g_entries[i].fp = fp_before; g_entries[i].size = e.size; break; }
    LeaveCriticalSection(&e_lock);

    wchar_t sz[32];
    fmt_size(tsz, sz, 32);
    if (secs > 0.5) swprintf(m, 300, TRW(L"Uploaded %s · %.1f MB/s", L"Wysłano %s · %.1f MB/s"), sz, (double)tsz / 1048576.0 / secs);
    else swprintf(m, 300, TRW(L"Uploaded %s", L"Wysłano %s"), sz);
    entry_state(id, ST_OK, m);
    log_w(TRW(L"Backup OK: %s (%s in %.0f s, %.1f MB/s)", L"Backup OK: %s (%s w %.0f s, %.1f MB/s)"),
          e.name, sz, secs, secs > 0.5 ? (double)tsz / 1048576.0 / secs : 0.0);
    swprintf(m, 300, TRW(L"Saved to Google Drive: %s", L"Zapisano na Google Drive: %s"), e.name);
    notify(manual ? N_OK : N_DEBUG, m);
    return 0;
}

static void do_sync_many(bool all) {
    if (!drive_logged_in()) { set_error(TRW(L"Not signed in to Google Drive", L"Nie zalogowano do Google Drive")); return; }
    do_scan();
    entry_t *snap = NULL;
    int n = engine_snapshot(&snap);
    int ok = 0, fail = 0, todo = 0;
    for (int i = 0; i < n; i++) {
        if (snap[i].remote) continue;
        if (!all && !engine_changed(&snap[i])) continue;
        todo++;
        if (should_pause()) {
            job_t j;
            make_job(&j, all ? JOB_SYNC_ALL : JOB_SYNC_CHANGED, NULL, NULL);
            defer(&j);
            break;
        }
        if (do_sync_one(snap[i].id, false) == 0) ok++; else fail++;
    }
    free(snap);
    if (!todo) log_w(TRW(L"No changed saves", L"Brak zmienionych save'ów"));
    wchar_t m[200];
    if (fail) {
        swprintf(m, 200, TRW(L"Uploaded %d, errors: %d (details in the window)", L"Wysłano %d, błędy: %d (szczegóły w oknie)"), ok, fail);
        notify(N_FAIL, m);
    } else if (ok) {
        if (ok == 1) swprintf(m, 200, L"%s", TRW(L"Saved to Google Drive: 1 game", L"Zapisano na Google Drive: 1 gra"));
        else swprintf(m, 200, TRW(L"Saved to Google Drive: %d games", L"Zapisano na Google Drive: %d gier"), ok);
        notify(N_OK, m);
    }
}

/* ---------------- przywracanie ---------------- */
static void do_restore(const wchar_t *id, const char *file_id) {
    entry_t e;
    if (!find_entry(id, &e)) return;
    if (watcher_running(NULL, 0)) { entry_state(id, ST_ERROR, TRW(L"Close the game before restoring", L"Zamknij grę przed przywracaniem")); return; }
    if (!e.path[0]) { entry_state(id, ST_ERROR, TRW(L"Unknown target folder", L"Nieznany folder docelowy")); return; }

    wchar_t tmpdir[PATHLEN], tar[PATHLEN], safety[PATHLEN], op[192], m[300];
    swprintf(tmpdir, PATHLEN, L"%s\\tmp", g_dir_local);
    mkdirs_w(tmpdir);
    swprintf(tar, PATHLEN, L"%s\\restore.tar", tmpdir);

    entry_state(id, ST_WORKING, TRW(L"Downloading…", L"Pobieranie…"));
    swprintf(op, 192, TRW(L"Downloading: %s", L"Pobieranie: %s"), e.name);
    set_op(op);
    if (drive_download(file_id, tar)) {
        swprintf(m, 300, TRW(L"Download failed: %s", L"Pobieranie nieudane: %s"), drive_last_error());
        entry_state(id, ST_ERROR, m);
        notify(N_FAIL, m);
        return;
    }

    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf(safety, PATHLEN, L"%s\\safety\\%s_%04d%02d%02d-%02d%02d%02d.tar", g_dir_local, e.id,
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    entry_state(id, ST_WORKING, TRW(L"Restoring…", L"Przywracanie…"));
    swprintf(op, 192, TRW(L"Restoring: %s", L"Przywracanie: %s"), e.name);
    set_op(op);
    wchar_t err[256] = L"";
    int rc = tar_restore(&e, tar, safety, progress, err, 256);
    DeleteFileW(tar);
    if (rc) {
        entry_state(id, ST_ERROR, err[0] ? err : TRW(L"Restore failed", L"Przywracanie nieudane"));
        swprintf(m, 300, L"%s: %s", e.name, err[0] ? err : TRW(L"restore failed", L"przywracanie nieudane"));
        notify(N_FAIL, m);
        return;
    }

    entry_fingerprint(&e);
    EnterCriticalSection(&g_cfg_lock);
    synced_t *s = cfg_synced(e.id, true);
    if (s) { s->fp = e.fp; s->ts = unix_now(); }
    LeaveCriticalSection(&g_cfg_lock);
    config_save();

    /* gra była tylko na Drive: folder wrócił - jeśli wyszukiwanie go nie znajdzie, dodaj ręcznie */
    do_scan();
    bool found = false;
    EnterCriticalSection(&e_lock);
    for (int i = 0; i < g_nlocal && !found; i++) found = !wcscmp(g_local[i].id, id);
    LeaveCriticalSection(&e_lock);
    if (!found) {
        EnterCriticalSection(&g_cfg_lock);
        cfg_add_custom(e.auto_name[0] ? e.auto_name : e.name, e.path);
        LeaveCriticalSection(&g_cfg_lock);
        config_save();
        do_scan();
    }
    entry_state(id, ST_OK, TRW(L"Restored (previous state in the safety-copy folder)", L"Przywrócono (poprzedni stan w folderze kopii bezpieczeństwa)"));
    swprintf(m, 300, TRW(L"Save restored: %s", L"Przywrócono save: %s"), e.name);
    notify(N_OK, m);
}

/* ---------------- usuwanie ---------------- */
static void after_delete(const wchar_t *id) {
    if (queued(JOB_DELETE, id)) return;            /* reszta paczki jeszcze czeka */
    /* nie ma już żadnej kopii -> następny backup wyśle save od nowa */
    drive_file_t *f = (drive_file_t *)calloc(1, sizeof(drive_file_t));
    int left = f ? drive_list(id, f, 1) : -1;
    free(f);
    if (left == 0) {
        EnterCriticalSection(&g_cfg_lock);
        synced_t *s = cfg_synced(id, false);
        if (s) { s->fp = 0; s->ts = 0; }
        LeaveCriticalSection(&g_cfg_lock);
        config_save();
    }
    entry_state(id, ST_OK, left == 0 ? TRW(L"All backups deleted", L"Usunięto wszystkie kopie")
                                     : TRW(L"Backups deleted", L"Usunięto kopie"));
}

static void do_delete(const wchar_t *id, const char *file_id) {
    entry_t e;
    wchar_t m[300], op[192];
    bool have = find_entry(id, &e);
    const wchar_t *nm = have ? e.name : id;
    entry_state(id, ST_WORKING, TRW(L"Deleting from Drive…", L"Usuwanie z Drive…"));
    swprintf(op, 192, TRW(L"Deleting from Drive: %s", L"Usuwanie z Drive: %s"), nm);
    set_op(op);
    int ok = 0, fail = 0;
    if (!strcmp(file_id, "*")) {
        drive_file_t *f = (drive_file_t *)calloc(100, sizeof(drive_file_t));
        if (!f) return;
        for (int round = 0; round < 10; round++) {          /* po 100 */
            int n = drive_list(id, f, 100);
            if (n <= 0) { if (n < 0) fail++; break; }
            for (int i = 0; i < n; i++) {
                progress((uint64_t)(ok + fail + 1), (uint64_t)n);
                if (drive_delete(f[i].id) == 0) ok++; else fail++;
            }
            if (n < 100 || fail) break;
        }
        free(f);
    } else {
        if (drive_delete(file_id) == 0) ok++; else fail++;
    }
    log_w(TRW(L"Deleted %d backups of %s (errors: %d)", L"Usunięto %d kopii: %s (błędy: %d)"), ok, nm, fail);
    if (fail) {
        swprintf(m, 300, TRW(L"Deleting failed: %s", L"Usuwanie nieudane: %s"), drive_last_error());
        entry_state(id, ST_ERROR, m);
        notify(N_FAIL, m);
        return;
    }
    after_delete(id);
    if (!queued(JOB_DELETE, id)) {
        swprintf(m, 300, TRW(L"Deleted from Google Drive: %s", L"Usunięto z Google Drive: %s"), nm);
        notify(N_OK, m);
    }
}

/* usuwa folder save'a z tego PC; force = także gdy nie ma aktualnej kopii */
static void do_delete_local(const wchar_t *id, bool force) {
    entry_t e;
    wchar_t m[300];
    if (!find_entry(id, &e) || e.remote) return;
    if (watcher_running(NULL, 0)) { entry_state(id, ST_ERROR, TRW(L"Close the game first", L"Najpierw zamknij grę")); return; }
    entry_fingerprint(&e);
    if (!force && engine_changed(&e)) {
        entry_state(id, ST_ERROR, TRW(L"Not deleted: this save has no current backup on Drive",
                                      L"Nie usunięto: ten save nie ma aktualnej kopii na Drive"));
        return;
    }
    set_op(TRW(L"Deleting local save…", L"Usuwanie lokalnego save'a…"));
    int rc = rm_rf_w(e.path);
    if (rc || dir_exists(e.path)) {
        swprintf(m, 300, TRW(L"Could not delete the folder (in use?): %s", L"Nie udało się usunąć folderu (w użyciu?): %s"), e.path);
        entry_state(id, ST_ERROR, m);
        notify(N_FAIL, m);
        return;
    }
    log_w(TRW(L"Deleted local save: %s (%s)", L"Usunięto lokalny save: %s (%s)"), e.name, e.path);
    do_scan();
    swprintf(m, 300, TRW(L"Deleted from this PC: %s", L"Usunięto z tego PC: %s"), e.name);
    notify(N_OK, m);
}

static void do_dedup(void) {
    if (!drive_logged_in()) { set_error(TRW(L"Not signed in to Google Drive", L"Nie zalogowano do Google Drive")); return; }
    set_op(TRW(L"Looking for duplicates on Drive…", L"Szukanie duplikatów na Drive…"));
    int found = 0, del = 0;
    wchar_t m[300];
    if (drive_dedup(&found, &del)) {
        swprintf(m, 300, TRW(L"Removing duplicates failed: %s", L"Usuwanie duplikatów nieudane: %s"), drive_last_error());
        set_error(m);
        notify(N_FAIL, m);
        return;
    }
    if (!found) swprintf(m, 300, L"%s", TRW(L"No duplicates on Google Drive", L"Brak duplikatów na Google Drive"));
    else swprintf(m, 300, TRW(L"Duplicates: found %d, deleted %d", L"Duplikaty: znaleziono %d, usunięto %d"), found, del);
    log_w(L"%s", m);
    if (found != del) set_error(m);
    notify(found != del ? N_FAIL : N_OK, m);
}

/* ---------------- nazwy gier ze sklepu Steam ---------------- */
static void do_names(const wchar_t *id) {
    entry_t *snap = NULL;
    int n = engine_snapshot(&snap);
    char (*ids)[16] = (char (*)[16])calloc((size_t)(n ? n : 1), 16);
    int k = 0;
    EnterCriticalSection(&g_cfg_lock);
    for (int i = 0; ids && i < n; i++) {
        if (!snap[i].appid[0]) continue;
        if (id && id[0]) { if (!wcscmp(snap[i].id, id)) strcpy(ids[k++], snap[i].appid); continue; }
        if (cfg_name(snap[i].appid)) continue;                 /* nazwa już znana */
        bool dup = false;
        for (int j = 0; j < k && !dup; j++) dup = !strcmp(ids[j], snap[i].appid);
        if (!dup) strcpy(ids[k++], snap[i].appid);
    }
    LeaveCriticalSection(&g_cfg_lock);
    free(snap);
    if (!ids) return;
    wchar_t m[300];
    if (!k) {
        if (id && id[0]) entry_state(id, ST_ERROR, TRW(L"Not a Steam game - rename it with the pencil", L"To nie jest gra Steam - zmień nazwę ołówkiem"));
        else notify(N_OK, TRW(L"All games already have names", L"Wszystkie gry mają już nazwy"));
        free(ids);
        return;
    }
    set_op(TRW(L"Getting game names from Steam…", L"Pobieranie nazw gier ze Steam…"));
    int got = 0, missing = 0, errors = 0;
    for (int i = 0; i < k; i++) {
        progress((uint64_t)i, (uint64_t)k);
        wchar_t nm[128];
        int rc = steam_store_name(ids[i], nm, 128);
        if (rc < 0) { Sleep(10000); rc = steam_store_name(ids[i], nm, 128); }   /* limit zapytań - spróbuj raz jeszcze */
        if (rc == 0) {
            EnterCriticalSection(&g_cfg_lock);
            cfg_set_name(ids[i], nm);
            LeaveCriticalSection(&g_cfg_lock);
            got++;
        } else if (rc > 0) missing++;
        else if (++errors >= 3) break;
        if (k > 1) Sleep(400);
    }
    free(ids);
    if (got) config_save();
    if (id && id[0] && !got)
        entry_state(id, ST_ERROR, errors ? drive_last_error() : TRW(L"Steam store does not know this game", L"Sklep Steam nie zna tej gry"));
    do_scan();
    if (id && id[0] && got) entry_state(id, ST_OK, TRW(L"Name from Steam", L"Nazwa ze Steam"));
    swprintf(m, 300, TRW(L"Names from Steam: %d found, %d unknown, %d errors", L"Nazwy ze Steam: znaleziono %d, nieznane %d, błędy %d"), got, missing, errors);
    log_w(L"%s", m);
    if (!(id && id[0])) notify(errors ? N_FAIL : N_OK, m);
}

/* ---------------- logowanie ---------------- */
static void do_login(void) {
    if (!drive_has_creds()) {
        set_error(TRW(L"Enter the Client ID and Client secret in Settings first", L"Najpierw wpisz Client ID i Client secret w Ustawieniach"));
        return;
    }
    InterlockedExchange(&g_login_cancel, 0);
    set_op(TRW(L"Signing in to Google…", L"Logowanie do Google…"));
    char dc[512], uc[32], url[128];
    int interval, expires;
    if (drive_device_start(dc, sizeof dc, uc, sizeof uc, url, sizeof url, &interval, &expires)) {
        set_error(TRW(L"Google rejected the sign-in - check the Client ID (type: TVs and Limited Input devices)",
                      L"Google odrzucił logowanie - sprawdź Client ID (typ: TV i urządzenia z ograniczonym wprowadzaniem)"));
        return;
    }
    EnterCriticalSection(&e_lock);
    snprintf(g_st.user_code, sizeof g_st.user_code, "%s", uc);
    snprintf(g_st.verify_url, sizeof g_st.verify_url, "%s", url);
    LeaveCriticalSection(&e_lock);
    ui_dirty(DIRTY_STATUS);

    wchar_t err[256] = L"";
    int rc = drive_device_wait(dc, interval, expires, &g_login_cancel, err, 256);

    EnterCriticalSection(&e_lock);
    g_st.user_code[0] = 0;
    g_st.verify_url[0] = 0;
    LeaveCriticalSection(&e_lock);
    if (rc) { set_error(err); return; }
    log_w(TRW(L"Connected to Google Drive", L"Połączono z Google Drive"));
    notify(N_OK, TRW(L"Connected to Google Drive", L"Połączono z Google Drive"));
    engine_enqueue(JOB_USAGE, NULL, NULL);
    if (g_cfg.auto_sync) engine_enqueue(JOB_SYNC_CHANGED, NULL, NULL);
}

/* ---------------- wątek roboczy ---------------- */
static DWORD WINAPI worker(LPVOID arg) {
    (void)arg;
    /* opóźnienie startu (Ustawienia) - okno działa, praca rusza później */
    int delay = g_cfg.start_delay;
    for (int s = delay; s > 0; s--) {
        wchar_t op[96];
        swprintf(op, 96, TRW(L"Starting in %d s…", L"Start za %d s…"), s);
        set_op(op);
        Sleep(1000);
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    bool bg = false;
    for (;;) {
        job_t j;
        pop(&j);
        bool is_sync = j.type == JOB_SYNC_ONE || j.type == JOB_SYNC_CHANGED || j.type == JOB_SYNC_ALL;
        if (is_sync && should_pause()) { defer(&j); continue; }

        /* gdy działa gra: najniższy priorytet CPU. Bez "trybu tła" Windows - ten dławi dysk do kilku MB/s */
        bool game = watcher_running(NULL, 0);
        if (game != bg) {
            SetThreadPriority(GetCurrentThread(), game ? THREAD_PRIORITY_IDLE : THREAD_PRIORITY_BELOW_NORMAL);
            bg = game;
        }

        EnterCriticalSection(&e_lock);
        g_st.busy = true;
        g_st.error[0] = 0;
        LeaveCriticalSection(&e_lock);
        ui_dirty(DIRTY_STATUS);

        bool drive_changed = false;
        switch (j.type) {
        case JOB_SCAN:         do_scan(); break;
        case JOB_SYNC_ONE:     do_sync_one(j.id, true); drive_changed = true; break;
        case JOB_SYNC_CHANGED: do_sync_many(false); drive_changed = true; break;
        case JOB_SYNC_ALL:     do_sync_many(true); drive_changed = true; break;
        case JOB_RESTORE:      do_restore(j.id, j.file_id); break;
        case JOB_LOGIN:        do_login(); break;
        case JOB_DELETE:       do_delete(j.id, j.file_id); drive_changed = true; break;
        case JOB_DELETE_LOCAL: do_delete_local(j.id, !strcmp(j.file_id, "1")); break;
        case JOB_DEDUP:        do_dedup(); drive_changed = true; break;
        case JOB_USAGE:        do_usage(); break;
        case JOB_NAMES:        do_names(j.id); break;
        }
        /* po zmianach na Drive przelicz miejsce (raz, na końcu kolejki) */
        if (drive_changed && drive_logged_in()) engine_enqueue(JOB_USAGE, NULL, NULL);

        EnterCriticalSection(&e_lock);
        g_st.busy = false;
        g_st.op[0] = 0;
        g_st.done = g_st.total = 0;
        LeaveCriticalSection(&e_lock);
        ui_dirty(DIRTY_STATUS | DIRTY_LIST);

        /* oddaj nieużywaną pamięć po dużej operacji */
        HeapCompact(GetProcessHeap(), 0);
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    }
    return 0;
}

void engine_start(void) {
    InitializeCriticalSection(&e_lock);
    InitializeCriticalSection(&q_lock);
    InitializeConditionVariable(&q_cond);
    g_upload_progress = progress;
    g_upload_retry = on_retry;

    engine_enqueue(JOB_SCAN, NULL, NULL);
    if (drive_logged_in()) {
        engine_enqueue(JOB_USAGE, NULL, NULL);
        if (g_cfg.auto_sync) engine_enqueue(JOB_SYNC_CHANGED, NULL, NULL);   /* zaległości */
    }
    HANDLE t = CreateThread(NULL, 1024 * 1024, worker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t) CloseHandle(t);
    watcher_start();
}
