/* PC SaveSync (natywna wersja Win32) - wspólne definicje
 * Licencja: MIT
 */
#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS

#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <wchar.h>

#define APP_NAME     L"PC SaveSync"
#define APP_VERSION  "0.3.7"
#define PATHLEN      1024
#define IDLEN        20

typedef void (*progress_fn)(uint64_t done, uint64_t total);

/* ------------------------------------------------------------------ */
/* util.c                                                              */
/* ------------------------------------------------------------------ */
typedef struct { char *buf; size_t len, cap; } sb_t;
void sb_init(sb_t *s);
void sb_free(sb_t *s);
void sb_addn(sb_t *s, const char *p, size_t n);
void sb_add(sb_t *s, const char *p);
void sb_printf(sb_t *s, const char *fmt, ...);
void sb_json_str(sb_t *s, const char *utf8);

void w2u(const wchar_t *w, char *out, int outsz);         /* UTF-16 -> UTF-8 */
void u2w(const char *u, wchar_t *out, int outch);         /* UTF-8 -> UTF-16 */

extern wchar_t g_dir_roaming[PATHLEN];   /* %APPDATA%\PcSaveSync */
extern wchar_t g_dir_local[PATHLEN];     /* %LOCALAPPDATA%\PcSaveSync */
void app_dirs_init(void);

void log_w(const wchar_t *fmt, ...);
void log_path(wchar_t *out, int n);

bool dir_exists(const wchar_t *p);
bool file_exists(const wchar_t *p);
int  mkdirs_w(const wchar_t *p);
int  rm_rf_w(const wchar_t *p);
char *read_file_w(const wchar_t *p, size_t *len);       /* malloc, zakończone \0 */
int  write_file_atomic_w(const wchar_t *p, const void *data, size_t len);
void path_join(wchar_t *out, const wchar_t *a, const wchar_t *b);   /* out: PATHLEN */
const wchar_t *path_name(const wchar_t *p);              /* ostatni element */
bool dir_has_files(const wchar_t *p, bool recursive);
/* pomijane pliki/foldery: wzorce rozdzielone ";", "nazwa\\" = folder (np. "*.mcache;ShaderCache\\") */
bool path_excluded(const wchar_t *excl, const wchar_t *name, bool dir);
bool path_inside(const wchar_t *child, const wchar_t *parent);   /* child w parent (bez wielkości liter, / = \\) */
bool path_related(const wchar_t *a, const wchar_t *b);           /* ta sama ścieżka albo jedna w drugiej */

uint64_t fnv1a(uint64_t h, const void *data, size_t n);
int64_t  unix_now(void);
int64_t  ft_to_unix(FILETIME ft);
FILETIME unix_to_ft(int64_t t);

bool reg_str(HKEY root, const wchar_t *key, const wchar_t *val, wchar_t *out, DWORD cch);

void url_encode(const char *in, char *out, size_t n);

/* minimalny parser JSON (UTF-8, tylko odczyt) */
const char *json_ws(const char *p);
const char *json_skip(const char *p);
const char *json_get(const char *obj, const char *key);
int  json_str(const char *val, char *out, size_t n);
long long json_int(const char *val, long long def);
const char *json_arr_first(const char *arr);
const char *json_arr_next(const char *elem);

/* ------------------------------------------------------------------ */
/* config.c                                                            */
/* ------------------------------------------------------------------ */
#define MAX_CUSTOM   128
#define MAX_HIDDEN   512
#define MAX_GAMEDIRS 32
#define MAX_SYNCED   1024
#define MAX_RENAMED  256
#define MAX_NAMES    512
#define EXCL_LEN     1024
#define EXCL_DEFAULT L"*.mcache;*.log;*.dmp;*.tmp;ShaderCache\\;Shaders\\;Cache\\;Caches\\;GPUCache\\;DXCache\\;" \
                     L"PipelineCache\\;Logs\\;CrashDumps\\;CrashReports\\;Crashes\\"

typedef struct { wchar_t name[128]; wchar_t path[PATHLEN]; } custom_t;
typedef struct { wchar_t id[IDLEN]; uint64_t fp; int64_t ts; } synced_t;
typedef struct { wchar_t id[IDLEN]; wchar_t name[128]; } renamed_t;
typedef struct { char appid[16]; wchar_t name[128]; } appname_cache_t;

typedef struct {
    char client_id[256];
    char client_secret[128];
    char refresh_token[512];     /* w pliku zaszyfrowany DPAPI */
    char folder_id[128];
    wchar_t drive_folder[64];
    int auto_sync, pause_gaming, start_windows, start_min, notify;
    int keep_versions, poll_seconds, max_mb;
    char lang[4];                /* en / pl */
    int debug;                   /* szczegółowe powiadomienia */
    int only_installed;          /* ukryj save'y odinstalowanych gier Steam */
    int start_delay;             /* sekundy (0-60) czekania po starcie */
    wchar_t exclude[EXCL_LEN];   /* pomijane pliki (cache shaderów, logi...) */
    int sort;                    /* 0 ostatni zapis, 1 ostatni backup, 2 nazwa, 3 rozmiar, 4 miejsce na Drive */

    custom_t  custom[MAX_CUSTOM];      int ncustom;
    wchar_t   hidden[MAX_HIDDEN][IDLEN]; int nhidden;
    wchar_t   gamedirs[MAX_GAMEDIRS][PATHLEN]; int ngamedirs;
    synced_t  synced[MAX_SYNCED];      int nsynced;
    renamed_t renamed[MAX_RENAMED];    int nrenamed;
    appname_cache_t names[MAX_NAMES];  int nnames;   /* zapamiętane nazwy gier Steam */
} config_t;

extern config_t g_cfg;
extern CRITICAL_SECTION g_cfg_lock;

/* język komunikatów: TRW(L"English", L"Polski") */
#define IS_PL      (g_cfg.lang[0] == 'p')
#define TRW(en, pl) (IS_PL ? (pl) : (en))

void config_load(void);
void config_save(void);
synced_t   *cfg_synced(const wchar_t *id, bool create);   /* lock held */
bool        cfg_hidden(const wchar_t *id);
const wchar_t *cfg_renamed(const wchar_t *id);
void        cfg_set_renamed(const wchar_t *id, const wchar_t *name);   /* pusta nazwa = usuń */
const wchar_t *cfg_name(const char *appid);                            /* lock held */
void        cfg_set_name(const char *appid, const wchar_t *name);     /* lock held */
void        cfg_hide(const wchar_t *id);
void        cfg_add_custom(const wchar_t *name, const wchar_t *path);
void        cfg_remove_custom_by_id(const wchar_t *id);
void        set_autostart(bool on, bool minimized);

/* ------------------------------------------------------------------ */
/* Save'y: locator.c, archive.c                                        */
/* ------------------------------------------------------------------ */
enum { ST_IDLE = 0, ST_QUEUED, ST_WORKING, ST_OK, ST_ERROR };

typedef struct {
    wchar_t  id[IDLEN];
    wchar_t  name[128];
    wchar_t  source[64];
    wchar_t  path[PATHLEN];
    int      prio;
    uint64_t size;
    uint64_t fp;
    int      files;
    int      state;
    wchar_t  msg[160];
    char     appid[16];          /* gra Steam (Steam Cloud) albo "" */
    bool     installed;          /* gra Steam zainstalowana (dla innych zawsze true) */
    bool     remote;             /* folderu nie ma na PC - są tylko kopie na Drive */
    int64_t  mtime;              /* najnowsza modyfikacja plików save'a */
    int      drive_count;        /* kopie na Drive */
    uint64_t drive_bytes;
    wchar_t  auto_name[128];     /* nazwa bez zmian użytkownika */
} entry_t;

void make_id(const wchar_t *path, wchar_t out[IDLEN]);
void entry_fingerprint(entry_t *e);
int  locate_saves(entry_t **out);                 /* zwraca liczbę, *out = malloc */

void steam_libraries(wchar_t libs[][PATHLEN], int *n, int max);
bool steam_installed(const char *appid);           /* jest appmanifest_<appid>.acf */

int  tar_pack(const entry_t *e, const wchar_t *tar_path, progress_fn prog);
/* pliki tylko w chmurze (OneDrive "na żądanie" itp.) - odczyt = pobieranie z internetu */
uint64_t cloud_only_bytes(const wchar_t *dir, const wchar_t *excl, int *files);
int  tar_restore(const entry_t *e, const wchar_t *tar_path, const wchar_t *safety_path,
                 progress_fn prog, wchar_t *err, int errn);

/* ------------------------------------------------------------------ */
/* watcher.c                                                           */
/* ------------------------------------------------------------------ */
void watcher_start(void);
bool watcher_running(wchar_t *exe, int n);
void watcher_invalidate(void);
void watcher_roots_text(wchar_t *out, int n);

/* ------------------------------------------------------------------ */
/* http.c / drive.c                                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    const wchar_t *method;
    const char    *url;          /* UTF-8, https://... */
    const char    *headers;      /* UTF-8, linie zakończone \r\n */
    const void    *body;
    DWORD          body_len;
    const wchar_t *body_file;    /* treść z pliku (strumieniowo) */
    const wchar_t *resp_file;    /* odpowiedź 2xx do pliku */
    progress_fn    progress;
    uint64_t       body_off;     /* fragment pliku body_file: od ... */
    uint64_t       body_n;       /* ... tyle bajtów (0 = cały plik) */
    uint64_t       prog_base;    /* postęp = prog_base + wysłane ... */
    uint64_t       prog_total;   /* ... z prog_total (0 = rozmiar treści) */
    bool           no_redirect;  /* nie podążaj za 3xx (np. 308 przy wysyłaniu kawałkami) */
} http_req_t;

typedef struct {
    int    status;
    char   location[2048];
    char   range[64];            /* nagłówek Range odpowiedzi */
    char  *body;                 /* malloc, zakończone \0 */
    size_t body_len;
} http_resp_t;

int  http_init(void);
int  http_request(const http_req_t *rq, http_resp_t *rs);
void http_free(http_resp_t *rs);

typedef struct {
    char    id[128];
    wchar_t name[160];
    long long size;
    wchar_t created[40];         /* sformatowana data lokalna */
} drive_file_t;

bool drive_logged_in(void);
bool drive_has_creds(void);
void drive_logout(void);
int  drive_device_start(char *device_code, int dcn, char *user_code, int ucn,
                        char *verify_url, int vun, int *interval, int *expires);
int  drive_device_wait(const char *device_code, int interval, int expires, volatile LONG *cancel,
                       wchar_t *err, int errn);
int  drive_upload(const entry_t *e, const wchar_t *path, wchar_t *err, int errn);
int  drive_list(const wchar_t *entry_id, drive_file_t *out, int max);
int  drive_download(const char *file_id, const wchar_t *path);
int  drive_prune(const wchar_t *entry_id, int keep);
int  drive_delete(const char *file_id);                   /* 0 = usunięto (albo już nie było) */
int  drive_dedup(int *found, int *deleted);               /* ta sama nazwa i rozmiar = duplikat */

typedef struct {
    wchar_t  id[IDLEN];
    int      count;
    uint64_t bytes;
    int64_t  newest;             /* czas najnowszej kopii */
    uint64_t fp;                 /* jej odcisk (0 = brak, starsze wersje) */
    char     appid[16];
    wchar_t  name[128];          /* z opisu kopii */
    wchar_t  path[PATHLEN];      /* pierwotny folder */
} usage_t;
/* wszystkie kopie: *out = malloc (per gra), zwraca liczbę gier albo -1 */
int  drive_usage(usage_t **out, uint64_t *total, int *files, uint64_t *qused, uint64_t *qlimit);
int  steam_store_name(const char *appid, wchar_t *out, int n);   /* 0 jest, 1 brak, -1 błąd */
const wchar_t *drive_last_error(void);
extern progress_fn g_upload_progress;      /* engine.c: postęp wysyłania/pobierania */
typedef void (*retry_fn)(const wchar_t *why);
extern retry_fn g_upload_retry;            /* engine.c: powiadomienie o wznowieniu */

/* ------------------------------------------------------------------ */
/* engine.c                                                            */
/* ------------------------------------------------------------------ */
typedef enum {
    JOB_SCAN = 1, JOB_SYNC_ONE, JOB_SYNC_CHANGED, JOB_SYNC_ALL, JOB_RESTORE, JOB_LOGIN,
    JOB_DELETE,          /* file_id = jedna kopia albo "*" = wszystkie kopie gry */
    JOB_DELETE_LOCAL,    /* file_id "1" = także bez aktualnej kopii */
    JOB_DEDUP, JOB_USAGE,
    JOB_NAMES,           /* id = jedna gra, puste = wszystkie bez nazwy */
} jobtype_t;

typedef struct {
    bool     busy;
    wchar_t  op[192];
    uint64_t done, total;
    wchar_t  error[256];
    char     user_code[32];
    char     verify_url[128];
    int      deferred;
    /* miejsce na Drive (JOB_USAGE) */
    bool     usage_ok;
    uint64_t drive_bytes, quota_used, quota_limit;
    int      drive_files;
    int64_t  usage_time;
} engine_status_t;

void engine_start(void);
void engine_enqueue(jobtype_t t, const wchar_t *id, const char *file_id);
void engine_enqueue_batch(jobtype_t t, const wchar_t *id, const char (*file_ids)[128], int n);
int  engine_snapshot(entry_t **out);             /* kopia listy, malloc */
bool engine_changed(const entry_t *e);
int64_t engine_last_sync(const entry_t *e);
void engine_status(engine_status_t *st);
void engine_cancel_login(void);
void engine_release_deferred(void);

/* ------------------------------------------------------------------ */
/* ui.c - wywołania z wątków tła                                       */
/* ------------------------------------------------------------------ */
#define DIRTY_STATUS 1
#define DIRTY_LIST   2
void ui_dirty(int what);
void ui_notify(const wchar_t *msg);
