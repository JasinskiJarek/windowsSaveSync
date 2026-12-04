/* PC SaveSync - interfejs Win32: okno główne, ustawienia, przywracanie, usuwanie, zasobnik
 * Teksty: angielski (domyślnie) albo polski - TRW(en, pl), przełącznik w oknie głównym.
 */
#include "app.h"
#include "resource.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WM_APP_REFRESH (WM_APP + 1)
#define WM_APP_NOTIFY  (WM_APP + 2)
#define WM_APP_TRAY    (WM_APP + 3)
#define WM_APP_LISTED  (WM_APP + 4)
#define TIMER_STATS    1
#define TIMER_AUTH     2
#define LANG_COMBO_EN  0
#define NCOLS          7

static HINSTANCE g_inst;
static HWND g_hwnd, g_list;
static NOTIFYICONDATAW g_nid;
static volatile LONG g_dirty, g_post_pending;
static UINT WM_TASKBAR_CREATED, WM_SHOW_OTHER;
static bool g_hint_shown, g_drive_ok;
static HFONT g_bold;
static HICON g_icon_big, g_icon_small;

/* układ okna (piksele, z WM_INITDIALOG) */
static int g_init_w, g_init_h;

typedef struct { wchar_t id[IDLEN]; COLORREF color; } view_t;
typedef struct { int id; const wchar_t *en, *pl; } txt_t;
static view_t *g_view;
static int g_nview;

/* pomiar CPU */
static ULONGLONG g_last_cpu, g_last_wall;

/* ================================================================== */
/* Wywołania z wątków tła                                              */
/* ================================================================== */
void ui_dirty(int what) {
    InterlockedOr(&g_dirty, what);
    if (g_hwnd && InterlockedExchange(&g_post_pending, 1) == 0)
        PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
}

void ui_notify(const wchar_t *msg) {
    if (!g_hwnd) return;
    wchar_t *dup = _wcsdup(msg);
    if (dup && !PostMessageW(g_hwnd, WM_APP_NOTIFY, 0, (LPARAM)dup)) free(dup);
}

/* ================================================================== */
/* Pomocnicze                                                          */
/* ================================================================== */
static int dpi_scale(int px) {
    UINT dpi = g_hwnd ? GetDpiForWindow(g_hwnd) : 96;
    return MulDiv(px, (int)dpi, 96);
}

static void fmt_size(uint64_t b, wchar_t *out, int n) {
    if (b >= 1073741824ull) swprintf(out, n, L"%.2f GB", (double)b / 1073741824.0);
    else if (b >= 1048576ull) swprintf(out, n, L"%.1f MB", (double)b / 1048576.0);
    else swprintf(out, n, L"%llu KB", (unsigned long long)(b / 1024 ? b / 1024 : 1));
}

static void fmt_unix(int64_t t, wchar_t *out, int n) {
    if (!t) { wcsncpy(out, TRW(L"never", L"nigdy"), (size_t)n); out[n - 1] = 0; return; }
    FILETIME ft = unix_to_ft(t), lft;
    SYSTEMTIME st;
    FileTimeToLocalFileTime(&ft, &lft);
    FileTimeToSystemTime(&lft, &st);
    swprintf(out, n, L"%02d.%02d.%04d %02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
}

static void apply_texts(HWND h, const txt_t *t, int n) {
    for (int i = 0; i < n; i++) SetDlgItemTextW(h, t[i].id, IS_PL ? t[i].pl : t[i].en);
}

/* okno większe niż ekran (duże skalowanie, TV): zmieść je w obszarze roboczym, góra zawsze widoczna */
static void fit_to_screen(HWND h) {
    RECT r;
    GetWindowRect(h, &r);
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    int w = r.right - r.left, hh = r.bottom - r.top;
    int sw = mi.rcWork.right - mi.rcWork.left, sh = mi.rcWork.bottom - mi.rcWork.top;
    int x = r.left, y = r.top;
    if (w > sw) w = sw;
    if (hh > sh) hh = sh;
    if (x + w > mi.rcWork.right) x = mi.rcWork.right - w;
    if (y + hh > mi.rcWork.bottom) y = mi.rcWork.bottom - hh;
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;
    SetWindowPos(h, NULL, x, y, w, hh, SWP_NOZORDER);
}

static bool confirm(HWND owner, const wchar_t *msg) {
    return MessageBoxW(owner, msg, APP_NAME, MB_YESNO | MB_ICONQUESTION) == IDYES;
}

static void info(HWND owner, const wchar_t *msg) { MessageBoxW(owner, msg, APP_NAME, MB_OK | MB_ICONINFORMATION); }

static void open_path(const wchar_t *p) { ShellExecuteW(NULL, L"open", p, NULL, NULL, SW_SHOWNORMAL); }

static void copy_to_clipboard(HWND h, const wchar_t *text) {
    if (!OpenClipboard(h)) return;
    EmptyClipboard();
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (g) {
        void *p = GlobalLock(g);
        memcpy(p, text, bytes);
        GlobalUnlock(g);
        if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
    }
    CloseClipboard();
}

/* ---------------- okno z pytaniem o tekst ---------------- */
typedef struct { const wchar_t *label; wchar_t *value; int n; } prompt_t;

static INT_PTR CALLBACK prompt_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    prompt_t *p = (prompt_t *)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(h, GWLP_USERDATA, l);
        p = (prompt_t *)l;
        SetDlgItemTextW(h, IDC_PLABEL, p->label);
        SetDlgItemTextW(h, IDCANCEL, TRW(L"Cancel", L"Anuluj"));
        SetDlgItemTextW(h, IDC_PEDIT, p->value);
        SendDlgItemMessageW(h, IDC_PEDIT, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(h, IDC_PEDIT));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) { GetDlgItemTextW(h, IDC_PEDIT, p->value, p->n); EndDialog(h, IDOK); return TRUE; }
        if (LOWORD(w) == IDCANCEL) { EndDialog(h, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

/* -1 anulowano, 0 puste pole, 1 wpisano tekst */
static int prompt(HWND owner, const wchar_t *label, wchar_t *value, int n) {
    prompt_t p = { label, value, n };
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_PROMPT), owner, prompt_proc, (LPARAM)&p) != IDOK) return -1;
    /* przytnij spacje */
    wchar_t *s = value;
    while (*s == L' ') s++;
    memmove(value, s, (wcslen(s) + 1) * sizeof(wchar_t));
    size_t len = wcslen(value);
    while (len && value[len - 1] == L' ') value[--len] = 0;
    return len > 0;
}

/* ---------------- wybór folderu ---------------- */
static bool pick_folder(HWND owner, wchar_t *out) {
    IFileOpenDialog *d = NULL;
    bool ok = false;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d)))
        return false;
    DWORD opts = 0;
    d->lpVtbl->GetOptions(d, &opts);
    d->lpVtbl->SetOptions(d, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->lpVtbl->SetTitle(d, TRW(L"Choose the game's save folder", L"Wybierz folder z save'ami gry"));
    if (SUCCEEDED(d->lpVtbl->Show(d, owner))) {
        IShellItem *it = NULL;
        if (SUCCEEDED(d->lpVtbl->GetResult(d, &it))) {
            PWSTR p = NULL;
            if (SUCCEEDED(it->lpVtbl->GetDisplayName(it, SIGDN_FILESYSPATH, &p))) {
                wcsncpy(out, p, PATHLEN - 1);
                out[PATHLEN - 1] = 0;
                CoTaskMemFree(p);
                ok = true;
            }
            it->lpVtbl->Release(it);
        }
    }
    d->lpVtbl->Release(d);
    return ok;
}

/* ================================================================== */
/* Teksty okna głównego                                                */
/* ================================================================== */
static const txt_t MAIN_TXT[] = {
    { IDC_SYNC_SEL,     L"Sync selected",     L"Synchronizuj zaznaczone" },
    { IDC_SYNC_CHANGED, L"Sync changed",      L"Synchronizuj zmienione" },
    { IDC_SYNC_ALL,     L"Sync all",          L"Synchronizuj wszystkie" },
    { IDC_RESTORE,      L"Restore…",          L"Przywróć…" },
    { IDC_DELETE,       L"Delete…",           L"Usuń…" },
    { IDC_SETTINGS,     L"Settings…",         L"Ustawienia…" },
    { IDC_REFRESH,      L"Refresh",           L"Odśwież" },
    { IDC_ADD,          L"Add folder…",       L"Dodaj folder…" },
    { IDC_RENAME,       L"Rename",            L"Zmień nazwę" },
    { IDC_HIDE,         L"Hide",              L"Ukryj" },
    { IDC_OPEN,         L"Open folder",       L"Otwórz folder" },
    { IDC_DEDUP,        L"Remove duplicates", L"Usuń duplikaty" },
    { IDC_NAMES,        L"Names from Steam",  L"Nazwy ze Steam" },
    { IDC_LBL_SORT,     L"Sort:",             L"Sortuj:" },
    { IDC_LBL_LANG,     L"Language:",         L"Język:" },
    { IDC_USAGE,        L"Recount",           L"Przelicz" },
};

static const txt_t COL_TXT[NCOLS] = {
    { 260, L"Game", L"Gra" }, { 120, L"Source", L"Źródło" }, { 72, L"Size", L"Rozmiar" },
    { 110, L"Last saved", L"Ostatni zapis" }, { 110, L"Last backup", L"Ostatni backup" },
    { 100, L"On Drive", L"Na Drive" }, { 260, L"Status", L"Stan" },
};

static void fill_combo(int id, const txt_t *items, int n, int sel) {
    HWND cb = GetDlgItem(g_hwnd, id);
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < n; i++) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)(IS_PL ? items[i].pl : items[i].en));
    SendMessageW(cb, CB_SETCURSEL, (WPARAM)(sel >= 0 && sel < n ? sel : 0), 0);
}

static const txt_t FILTER_TXT[] = {
    { 0, L"All", L"Wszystkie" }, { 1, L"With changes", L"Ze zmianami" }, { 2, L"Without backup", L"Bez kopii" },
    { 3, L"With errors", L"Z błędem" }, { 4, L"Only on Drive", L"Tylko na Drive" },
};
static const txt_t SORT_TXT[] = {
    { 0, L"Last saved", L"Ostatni zapis" }, { 1, L"Last backup", L"Ostatni backup" }, { 2, L"Name", L"Nazwa" },
    { 3, L"Size", L"Rozmiar" }, { 4, L"Space on Drive", L"Miejsce na Drive" },
};

static void main_texts(void) {
    apply_texts(g_hwnd, MAIN_TXT, (int)(sizeof MAIN_TXT / sizeof MAIN_TXT[0]));
    for (int i = 0; i < NCOLS; i++) {
        LVCOLUMNW c = { 0 };
        c.mask = LVCF_TEXT;
        c.pszText = (LPWSTR)(IS_PL ? COL_TXT[i].pl : COL_TXT[i].en);
        ListView_SetColumn(g_list, i, &c);
    }
    int f = (int)SendDlgItemMessageW(g_hwnd, IDC_FILTER, CB_GETCURSEL, 0, 0);
    fill_combo(IDC_FILTER, FILTER_TXT, 5, f);
    fill_combo(IDC_SORT, SORT_TXT, 5, g_cfg.sort);
    SendDlgItemMessageW(g_hwnd, IDC_SEARCH, EM_SETCUEBANNER, TRUE, (LPARAM)TRW(L"Search games…", L"Szukaj gry…"));
}

/* ================================================================== */
/* Lista gier                                                          */
/* ================================================================== */
static bool id_in(wchar_t (*ids)[IDLEN], int n, const wchar_t *id) {
    for (int i = 0; i < n; i++) if (!wcscmp(ids[i], id)) return true;
    return false;
}

typedef struct { entry_t *e; bool changed; int64_t last; } row_t;
static int g_sort_mode;

static int cmp_i64_desc(int64_t a, int64_t b) { return a < b ? 1 : a > b ? -1 : 0; }

static int cmp_rows(const void *pa, const void *pb) {
    const row_t *a = (const row_t *)pa, *b = (const row_t *)pb;
    int r = 0;
    switch (g_sort_mode) {
    case 0: r = cmp_i64_desc(a->e->mtime, b->e->mtime); break;
    case 1: r = cmp_i64_desc(a->last, b->last); break;
    case 3: r = cmp_i64_desc((int64_t)a->e->size, (int64_t)b->e->size); break;
    case 4: r = cmp_i64_desc((int64_t)a->e->drive_bytes, (int64_t)b->e->drive_bytes); break;
    }
    return r ? r : lstrcmpiW(a->e->name, b->e->name);
}

static void rebuild_list(void) {
    int cnt = ListView_GetItemCount(g_list);
    wchar_t (*chk)[IDLEN] = (wchar_t (*)[IDLEN])malloc(sizeof(*chk) * (size_t)(cnt + 1));
    wchar_t (*sel)[IDLEN] = (wchar_t (*)[IDLEN])malloc(sizeof(*sel) * (size_t)(cnt + 1));
    int nchk = 0, nsel = 0;
    for (int i = 0; chk && sel && i < cnt; i++) {
        LVITEMW it = { 0 };
        it.mask = LVIF_PARAM;
        it.iItem = i;
        if (!ListView_GetItem(g_list, &it) || it.lParam < 0 || it.lParam >= g_nview) continue;
        if (ListView_GetCheckState(g_list, i)) wcscpy(chk[nchk++], g_view[it.lParam].id);
        if (ListView_GetItemState(g_list, i, LVIS_SELECTED)) wcscpy(sel[nsel++], g_view[it.lParam].id);
    }
    int top = ListView_GetTopIndex(g_list);

    entry_t *es = NULL;
    int n = engine_snapshot(&es);
    wchar_t q[128];
    GetDlgItemTextW(g_hwnd, IDC_SEARCH, q, 128);
    int filter = (int)SendDlgItemMessageW(g_hwnd, IDC_FILTER, CB_GETCURSEL, 0, 0);

    row_t *rows = (row_t *)malloc(sizeof(row_t) * (size_t)(n ? n : 1));
    int nr = 0;
    for (int i = 0; rows && es && i < n; i++) {
        entry_t *e = &es[i];
        bool changed = engine_changed(e);
        int64_t last = engine_last_sync(e);
        if (q[0] && !StrStrIW(e->name, q) && !StrStrIW(e->path, q)) continue;
        if (filter == 1 && !changed) continue;
        if (filter == 2 && (last || e->remote)) continue;
        if (filter == 3 && e->state != ST_ERROR) continue;
        if (filter == 4 && !e->remote) continue;
        rows[nr].e = e;
        rows[nr].changed = changed;
        rows[nr].last = last;
        nr++;
    }
    g_sort_mode = g_cfg.sort;
    if (nr > 1) qsort(rows, (size_t)nr, sizeof(row_t), cmp_rows);

    free(g_view);
    g_view = (view_t *)malloc(sizeof(view_t) * (size_t)(nr ? nr : 1));
    g_nview = 0;

    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g_list);
    int row = 0;
    for (int r = 0; g_view && rows && r < nr; r++) {
        entry_t *e = rows[r].e;
        bool changed = rows[r].changed;
        int64_t last = rows[r].last;

        wchar_t state[220];
        COLORREF color;
        switch (e->state) {
        case ST_QUEUED:
        case ST_WORKING: wcsncpy(state, e->msg, 219); state[219] = 0; color = RGB(30, 90, 200); break;
        case ST_ERROR:   swprintf(state, 220, TRW(L"Error: %s", L"Błąd: %s"), e->msg); color = RGB(190, 30, 30); break;
        default:
            if (e->remote) {
                swprintf(state, 220, L"☁ %s", TRW(L"Only on Drive - restore to bring it back", L"Tylko na Drive - przywróć, aby odzyskać"));
                color = RGB(110, 110, 160);
            } else if (changed) {
                wcscpy(state, last ? TRW(L"Changes to upload", L"Zmiany do wysłania") : TRW(L"No backup", L"Brak kopii"));
                color = RGB(200, 110, 0);
            } else {
                if (e->state == ST_OK && e->msg[0]) swprintf(state, 220, L"✓ %s · %s", TRW(L"Up to date", L"Aktualny"), e->msg);
                else swprintf(state, 220, L"✓ %s", TRW(L"Up to date", L"Aktualny"));
                color = RGB(30, 130, 60);
            }
        }

        wcscpy(g_view[g_nview].id, e->id);
        g_view[g_nview].color = color;

        LVITEMW it = { 0 };
        it.mask = LVIF_TEXT | LVIF_PARAM;
        it.iItem = row;
        it.pszText = e->name;
        it.lParam = g_nview;
        int idx = ListView_InsertItem(g_list, &it);
        if (idx < 0) continue;
        g_nview++;
        row++;
        wchar_t sz[32], ms[32], ls[32], dr[48];
        if (e->remote) { wcscpy(sz, L"—"); wcscpy(ms, L"—"); }
        else {
            fmt_size(e->size, sz, 32);
            if (e->mtime) fmt_unix(e->mtime, ms, 32); else wcscpy(ms, L"—");
        }
        fmt_unix(last, ls, 32);
        if (e->drive_count) {
            wchar_t b[32];
            fmt_size(e->drive_bytes, b, 32);
            swprintf(dr, 48, L"%d × · %s", e->drive_count, b);
        } else wcscpy(dr, L"—");
        ListView_SetItemText(g_list, idx, 1, e->source);
        ListView_SetItemText(g_list, idx, 2, sz);
        ListView_SetItemText(g_list, idx, 3, ms);
        ListView_SetItemText(g_list, idx, 4, ls);
        ListView_SetItemText(g_list, idx, 5, dr);
        ListView_SetItemText(g_list, idx, 6, state);
        if (chk && id_in(chk, nchk, e->id)) ListView_SetCheckState(g_list, idx, TRUE);
        if (sel && id_in(sel, nsel, e->id)) ListView_SetItemState(g_list, idx, LVIS_SELECTED, LVIS_SELECTED);
    }
    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    if (top > 0 && row > 0) {
        int last_vis = top + ListView_GetCountPerPage(g_list) - 1;
        ListView_EnsureVisible(g_list, last_vis < row ? last_vis : row - 1, FALSE);
    }
    InvalidateRect(g_list, NULL, TRUE);
    free(rows);
    free(es);
    free(chk);
    free(sel);
}

/* zaznaczone (pole wyboru), a jeśli brak - podświetlone */
static int collect_ids(wchar_t (**out)[IDLEN], bool use_checks) {
    int cnt = ListView_GetItemCount(g_list);
    wchar_t (*ids)[IDLEN] = (wchar_t (*)[IDLEN])malloc(sizeof(*ids) * (size_t)(cnt + 1));
    int n = 0;
    for (int pass = use_checks ? 0 : 1; ids && pass < 2 && n == 0; pass++) {
        for (int i = 0; i < cnt; i++) {
            bool on = pass == 0 ? ListView_GetCheckState(g_list, i) != 0
                                : ListView_GetItemState(g_list, i, LVIS_SELECTED) != 0;
            if (!on) continue;
            LVITEMW it = { 0 };
            it.mask = LVIF_PARAM;
            it.iItem = i;
            if (ListView_GetItem(g_list, &it) && it.lParam >= 0 && it.lParam < g_nview)
                wcscpy(ids[n++], g_view[it.lParam].id);
        }
    }
    *out = ids;
    return n;
}

static bool entry_by_id(const wchar_t *id, entry_t *out) {
    entry_t *es = NULL;
    int n = engine_snapshot(&es);
    bool ok = false;
    for (int k = 0; es && k < n; k++)
        if (!wcscmp(es[k].id, id)) { *out = es[k]; ok = true; break; }
    free(es);
    return ok;
}

static bool selected_entry(entry_t *out) {
    int i = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (i < 0) { info(g_hwnd, TRW(L"Click a game in the list.", L"Kliknij grę na liście.")); return false; }
    LVITEMW it = { 0 };
    it.mask = LVIF_PARAM;
    it.iItem = i;
    if (!ListView_GetItem(g_list, &it) || it.lParam < 0 || it.lParam >= g_nview) return false;
    return entry_by_id(g_view[it.lParam].id, out);
}

/* ================================================================== */
/* Status                                                              */
/* ================================================================== */
static void update_tray_tip(const engine_status_t *st) {
    wchar_t tip[128];
    if (st->busy && st->op[0]) swprintf(tip, 128, L"PC SaveSync – %.90s", st->op);
    else wcscpy(tip, L"PC SaveSync");
    if (wcscmp(tip, g_nid.szTip)) {
        wcsncpy(g_nid.szTip, tip, 127);
        g_nid.uFlags = NIF_TIP;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void update_status(void) {
    engine_status_t st;
    engine_status(&st);
    update_tray_tip(&st);
    if (!IsWindowVisible(g_hwnd)) return;

    g_drive_ok = drive_logged_in();
    SetDlgItemTextW(g_hwnd, IDC_LBL_DRIVE, g_drive_ok ? TRW(L"● Google Drive: connected", L"● Google Drive: połączono")
                                                      : TRW(L"● Google Drive: not connected", L"● Google Drive: niepołączono"));
    wchar_t exe[64], t[400];
    if (watcher_running(exe, 64)) swprintf(t, 400, TRW(L"▶ Game: %s", L"▶ Gra: %s"), exe);
    else t[0] = 0;
    SetDlgItemTextW(g_hwnd, IDC_LBL_GAME, t);
    if (st.deferred) swprintf(t, 400, TRW(L"⏸ %d job(s) wait for the game to close", L"⏸ %d zad. czeka na zamknięcie gry"), st.deferred);
    else t[0] = 0;
    SetDlgItemTextW(g_hwnd, IDC_LBL_DEFER, t);

    /* miejsce na Drive */
    if (!g_drive_ok) t[0] = 0;
    else if (st.usage_ok) {
        wchar_t a[32], b[32], c[32];
        fmt_size(st.drive_bytes, a, 32);
        swprintf(t, 400, TRW(L"Backups on Drive: %s in %d files", L"Kopie na Drive: %s w %d plikach"), a, st.drive_files);
        if (st.quota_used) {
            wchar_t u[120];
            fmt_size(st.quota_used, b, 32);
            if (st.quota_limit) {
                fmt_size(st.quota_limit, c, 32);
                swprintf(u, 120, TRW(L"  ·  account: %s of %s used", L"  ·  konto: zajęte %s z %s"), b, c);
            } else swprintf(u, 120, TRW(L"  ·  account: %s used", L"  ·  konto: zajęte %s"), b);
            wcsncat(t, u, 399 - wcslen(t));
        }
    } else wcscpy(t, TRW(L"Backups on Drive: counting…", L"Kopie na Drive: liczenie…"));
    SetDlgItemTextW(g_hwnd, IDC_LBL_USAGE, t);

    EnableWindow(GetDlgItem(g_hwnd, IDC_SYNC_SEL), g_drive_ok);
    EnableWindow(GetDlgItem(g_hwnd, IDC_SYNC_CHANGED), g_drive_ok);
    EnableWindow(GetDlgItem(g_hwnd, IDC_SYNC_ALL), g_drive_ok);
    EnableWindow(GetDlgItem(g_hwnd, IDC_RESTORE), g_drive_ok && !st.busy);
    EnableWindow(GetDlgItem(g_hwnd, IDC_DEDUP), g_drive_ok);
    EnableWindow(GetDlgItem(g_hwnd, IDC_USAGE), g_drive_ok);

    HWND prog = GetDlgItem(g_hwnd, IDC_PROGRESS);
    /* prędkość: średnia od początku bieżącej operacji */
    static wchar_t sp_op[192];
    static ULONGLONG sp_t0;
    static uint64_t sp_d0;
    if (wcscmp(sp_op, st.op) || st.done < sp_d0) {
        wcscpy(sp_op, st.op);
        sp_t0 = GetTickCount64();
        sp_d0 = st.done;
    }
    if (st.busy) {
        wchar_t d[32], tt[32];
        if (st.total) {
            /* bajty albo sztuki (duplikaty, nazwy) */
            if (st.total > 100000) {
                fmt_size(st.done, d, 32);
                fmt_size(st.total, tt, 32);
            } else {
                swprintf(d, 32, L"%llu", (unsigned long long)st.done);
                swprintf(tt, 32, L"%llu", (unsigned long long)st.total);
            }
            swprintf(t, 400, L"%s  —  %s / %s", st.op, d, tt);
            double el = (double)(GetTickCount64() - sp_t0) / 1000.0;
            if (st.total > 100000 && el >= 2 && st.done > sp_d0) {
                double bps = (double)(st.done - sp_d0) / el;
                double left = (double)(st.total - st.done) / bps;
                wchar_t sp[80];
                if (left >= 90) swprintf(sp, 80, L"  ·  %.1f MB/s  ·  ~%.0f min", bps / 1048576.0, left / 60.0);
                else swprintf(sp, 80, L"  ·  %.1f MB/s  ·  ~%.0f s", bps / 1048576.0, left);
                wcsncat(t, sp, 399 - wcslen(t));
            }
            SendMessageW(prog, PBM_SETRANGE32, 0, 1000);
            SendMessageW(prog, PBM_SETPOS, (WPARAM)(st.done * 1000 / st.total), 0);
        } else {
            wcsncpy(t, st.op, 399);
            t[399] = 0;
            SendMessageW(prog, PBM_SETPOS, 0, 0);
        }
        ShowWindow(prog, SW_SHOWNA);
    } else {
        if (st.error[0]) swprintf(t, 400, TRW(L"Error: %s", L"Błąd: %s"), st.error);
        else if (st.op[0]) wcsncpy(t, st.op, 399);          /* np. odliczanie opóźnienia startu */
        else wcscpy(t, TRW(L"Ready", L"Gotowe"));
        t[399] = 0;
        ShowWindow(prog, SW_HIDE);
    }
    SetDlgItemTextW(g_hwnd, IDC_STATUS, t);
}

static void update_stats(void) {
    PROCESS_MEMORY_COUNTERS_EX pm;
    pm.cb = sizeof pm;
    double mb = 0;
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm))
        mb = (double)pm.PrivateUsage / 1048576.0;
    FILETIME c, x, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u);
    ULONGLONG cpu = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                    (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
    ULONGLONG wall = GetTickCount64();
    double pct = 0;
    if (g_last_wall && wall > g_last_wall) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        pct = (double)(cpu - g_last_cpu) / 10000.0 / (double)(wall - g_last_wall) * 100.0 / si.dwNumberOfProcessors;
    }
    g_last_cpu = cpu;
    g_last_wall = wall;
    wchar_t t[80];
    swprintf(t, 80, L"RAM %.1f MB · CPU %.1f%%", mb, pct);
    SetDlgItemTextW(g_hwnd, IDC_LBL_STATS, t);
}

/* ================================================================== */
/* Lista kopii z Drive (w tle) - dla okien przywracania i usuwania      */
/* ================================================================== */
typedef struct { wchar_t id[IDLEN]; HWND dlg; } list_job_t;
typedef struct { entry_t e; drive_file_t *files; int n; } restore_ctx_t;

static DWORD WINAPI list_thread(LPVOID arg) {
    list_job_t *j = (list_job_t *)arg;
    drive_file_t *files = (drive_file_t *)calloc(100, sizeof(drive_file_t));
    int n = files ? drive_list(j->id, files, 100) : -1;
    if (!PostMessageW(j->dlg, WM_APP_LISTED, (WPARAM)(INT_PTR)n, (LPARAM)files)) free(files);
    free(j);
    return 0;
}

static void start_list(HWND dlg, const wchar_t *id) {
    list_job_t *j = (list_job_t *)calloc(1, sizeof(list_job_t));
    if (!j) return;
    wcscpy(j->id, id);
    j->dlg = dlg;
    HANDLE th = CreateThread(NULL, 256 * 1024, list_thread, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (th) CloseHandle(th); else free(j);
}

static void backups_columns(HWND lv) {
    LVCOLUMNW col = { 0 };
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = (LPWSTR)TRW(L"Backup date", L"Data kopii");
    col.cx = dpi_scale(190);
    ListView_InsertColumn(lv, 0, &col);
    col.pszText = (LPWSTR)TRW(L"Size", L"Rozmiar");
    col.cx = dpi_scale(100);
    ListView_InsertColumn(lv, 1, &col);
    col.pszText = L"";
    col.cx = dpi_scale(110);
    ListView_InsertColumn(lv, 2, &col);
    LVITEMW it = { 0 };
    it.mask = LVIF_TEXT | LVIF_PARAM;
    it.pszText = (LPWSTR)TRW(L"Getting the list from Google Drive…", L"Pobieranie listy z Google Drive…");
    it.lParam = -1;
    ListView_InsertItem(lv, &it);
}

/* wypełnia listę kopii; zwraca ich liczbę */
static int backups_fill(HWND lv, restore_ctx_t *c, int n, drive_file_t *files) {
    free(c->files);
    c->files = files;
    c->n = n > 0 ? n : 0;
    ListView_DeleteAllItems(lv);
    LVITEMW it = { 0 };
    it.mask = LVIF_TEXT | LVIF_PARAM;
    if (n < 0) {
        it.pszText = (LPWSTR)TRW(L"Could not get the list (details in the log)", L"Błąd pobierania listy (szczegóły w dzienniku)");
        it.lParam = -1;
        ListView_InsertItem(lv, &it);
    } else if (n == 0) {
        it.pszText = (LPWSTR)TRW(L"No backups on Google Drive", L"Brak kopii na Google Drive");
        it.lParam = -1;
        ListView_InsertItem(lv, &it);
    }
    for (int i = 0; i < c->n; i++) {
        it.iItem = i;
        it.pszText = c->files[i].created;
        it.lParam = i;
        int idx = ListView_InsertItem(lv, &it);
        wchar_t sz[32];
        fmt_size((uint64_t)c->files[i].size, sz, 32);
        ListView_SetItemText(lv, idx, 1, sz);
        if (i == 0) ListView_SetItemText(lv, idx, 2, (LPWSTR)TRW(L"newest", L"najnowsza"));
    }
    return c->n;
}

/* ================================================================== */
/* Okno przywracania                                                   */
/* ================================================================== */
static INT_PTR CALLBACK restore_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    restore_ctx_t *c = (restore_ctx_t *)GetWindowLongPtrW(h, GWLP_USERDATA);
    HWND lv = GetDlgItem(h, IDC_RLIST);
    switch (m) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, GWLP_USERDATA, l);
        c = (restore_ctx_t *)l;
        wchar_t t[PATHLEN + 400];
        if (c->e.remote)
            swprintf(t, PATHLEN + 400, TRW(L"%s - not on this PC. The save will be restored to:\n%s",
                                           L"%s - nie ma go na tym PC. Save zostanie przywrócony do:\n%s"), c->e.name, c->e.path);
        else
            swprintf(t, PATHLEN + 400, TRW(L"%s\n%s\nThe current state is packed into the safety-copy folder first. Close the game (and preferably its launcher).",
                                           L"%s\n%s\nObecny stan zostanie najpierw spakowany do folderu kopii bezpieczeństwa. Zamknij grę (i najlepiej launcher)."),
                     c->e.name, c->e.path);
        SetDlgItemTextW(h, IDC_RINFO, t);
        fit_to_screen(h);
        swprintf(t, 300, TRW(L"Restore: %s", L"Przywróć: %s"), c->e.name);
        SetWindowTextW(h, t);
        SetDlgItemTextW(h, IDC_RDO, TRW(L"Restore selected backup", L"Przywróć wybraną kopię"));
        SetDlgItemTextW(h, IDCANCEL, TRW(L"Close", L"Zamknij"));
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        backups_columns(lv);
        EnableWindow(GetDlgItem(h, IDC_RDO), FALSE);
        start_list(h, c->e.id);
        return TRUE;
    }
    case WM_APP_LISTED:
        if (backups_fill(lv, c, (int)(INT_PTR)w, (drive_file_t *)l)) {
            ListView_SetItemState(lv, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            EnableWindow(GetDlgItem(h, IDC_RDO), TRUE);
        }
        return TRUE;
    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)l;
        if (nh->idFrom == IDC_RLIST && nh->code == NM_DBLCLK) SendMessageW(h, WM_COMMAND, IDC_RDO, 0);
        break;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDC_RDO) {
            int i = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
            if (i < 0 || i >= c->n) return TRUE;
            if (watcher_running(NULL, 0)) {
                MessageBoxW(h, TRW(L"Close the game before restoring.", L"Zamknij grę przed przywracaniem."), APP_NAME, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            wchar_t q[PATHLEN + 400];
            if (c->e.remote)
                swprintf(q, PATHLEN + 400, TRW(L"Restore \"%s\" from the backup of %s into:\n%s ?",
                                               L"Przywrócić „%s” z kopii z %s do:\n%s ?"), c->e.name, c->files[i].created, c->e.path);
            else
                swprintf(q, PATHLEN + 400, TRW(L"Overwrite the current saves of \"%s\" with the backup of %s?\n\nThe current state will be kept in the safety-copy folder.",
                                               L"Nadpisać obecne save'y gry „%s” kopią z %s?\n\nObecny stan zostanie zachowany w folderze kopii bezpieczeństwa."),
                         c->e.name, c->files[i].created);
            if (MessageBoxW(h, q, TRW(L"Restore", L"Przywracanie"), MB_YESNO | MB_ICONWARNING) != IDYES) return TRUE;
            engine_enqueue(JOB_RESTORE, c->e.id, c->files[i].id);
            EndDialog(h, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(h, IDCANCEL); return TRUE; }
        break;
    case WM_DESTROY:
        if (c) { free(c->files); c->files = NULL; }
        break;
    }
    return FALSE;
}

/* ================================================================== */
/* Okno usuwania: wybrane / wszystkie kopie z Drive + save z tego PC     */
/* ================================================================== */
static INT_PTR CALLBACK delete_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    restore_ctx_t *c = (restore_ctx_t *)GetWindowLongPtrW(h, GWLP_USERDATA);
    HWND lv = GetDlgItem(h, IDC_DLIST);
    switch (m) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(h, GWLP_USERDATA, l);
        c = (restore_ctx_t *)l;
        static const txt_t T[] = {
            { IDC_DGRP_DRIVE, L"Backups on Google Drive", L"Kopie na Google Drive" },
            { IDC_DSELALL,    L"Select all",              L"Zaznacz wszystkie" },
            { IDC_DDEL,       L"Delete selected",         L"Usuń zaznaczone" },
            { IDC_DDELALL,    L"Delete all",              L"Usuń wszystkie" },
            { IDC_DGRP_LOCAL, L"This PC",                 L"Ten komputer" },
            { IDC_DLOCAL,     L"Delete from this PC",     L"Usuń z tego PC" },
            { IDCANCEL,       L"Close",                   L"Zamknij" },
        };
        apply_texts(h, T, (int)(sizeof T / sizeof T[0]));
        fit_to_screen(h);
        wchar_t t[PATHLEN + 300];
        swprintf(t, 300, TRW(L"Delete: %s", L"Usuń: %s"), c->e.name);
        SetWindowTextW(h, t);
        swprintf(t, PATHLEN + 300, L"%s\n%s", c->e.name, c->e.path);
        SetDlgItemTextW(h, IDC_DINFO, t);

        if (c->e.remote) {
            wcscpy(t, TRW(L"There is no save of this game on this PC.", L"Na tym PC nie ma save'a tej gry."));
            EnableWindow(GetDlgItem(h, IDC_DLOCAL), FALSE);
        } else if (engine_changed(&c->e)) {
            wcscpy(t, TRW(L"⚠ This save has changes that are NOT on Google Drive - deleting it loses them.",
                          L"⚠ Ten save ma zmiany, których NIE ma na Google Drive - usunięcie je straci."));
        } else {
            wcscpy(t, TRW(L"✓ The current state is backed up on Google Drive.", L"✓ Aktualny stan jest na Google Drive."));
        }
        SetDlgItemTextW(h, IDC_DLOCALTXT, t);

        ListView_SetExtendedListViewStyle(lv, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        backups_columns(lv);
        EnableWindow(GetDlgItem(h, IDC_DDEL), FALSE);
        EnableWindow(GetDlgItem(h, IDC_DDELALL), FALSE);
        EnableWindow(GetDlgItem(h, IDC_DSELALL), FALSE);
        if (drive_logged_in()) start_list(h, c->e.id);
        else {
            ListView_DeleteAllItems(lv);
            LVITEMW it = { 0 };
            it.mask = LVIF_TEXT | LVIF_PARAM;
            it.pszText = (LPWSTR)TRW(L"Not signed in to Google Drive", L"Nie zalogowano do Google Drive");
            it.lParam = -1;
            ListView_InsertItem(lv, &it);
        }
        return TRUE;
    }
    case WM_APP_LISTED: {
        bool any = backups_fill(lv, c, (int)(INT_PTR)w, (drive_file_t *)l) > 0;
        EnableWindow(GetDlgItem(h, IDC_DDEL), any);
        EnableWindow(GetDlgItem(h, IDC_DDELALL), any);
        EnableWindow(GetDlgItem(h, IDC_DSELALL), any);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_DSELALL: {
            int cnt = ListView_GetItemCount(lv);
            bool all = true;
            for (int i = 0; i < cnt && all; i++) all = ListView_GetCheckState(lv, i) != 0;
            for (int i = 0; i < cnt; i++) ListView_SetCheckState(lv, i, !all);
            return TRUE;
        }
        case IDC_DDEL: {
            char (*ids)[128] = (char (*)[128])calloc((size_t)(c->n ? c->n : 1), 128);
            if (!ids) return TRUE;
            int k = 0;
            for (int pass = 0; pass < 2 && !k; pass++)            /* pola wyboru, a jak brak - podświetlone */
                for (int i = 0; i < c->n; i++) {
                    LVITEMW it = { 0 };
                    it.mask = LVIF_PARAM;
                    it.iItem = i;
                    if (!ListView_GetItem(lv, &it) || it.lParam < 0 || it.lParam >= c->n) continue;
                    bool on = pass == 0 ? ListView_GetCheckState(lv, i) != 0 : ListView_GetItemState(lv, i, LVIS_SELECTED) != 0;
                    if (on) strcpy(ids[k++], c->files[it.lParam].id);
                }
            if (!k) {
                MessageBoxW(h, TRW(L"Tick the backups to delete.", L"Zaznacz kopie do usunięcia."), APP_NAME, MB_OK);
                free(ids);
                return TRUE;
            }
            wchar_t q[300];
            swprintf(q, 300, TRW(L"Delete %d of %d backups of \"%s\" from Google Drive?\nThis cannot be undone.",
                                 L"Usunąć %d z %d kopii gry „%s” z Google Drive?\nTego nie można cofnąć."), k, c->n, c->e.name);
            if (MessageBoxW(h, q, APP_NAME, MB_YESNO | MB_ICONWARNING) == IDYES) {
                if (k == c->n) engine_enqueue(JOB_DELETE, c->e.id, "*");
                else engine_enqueue_batch(JOB_DELETE, c->e.id, (const char (*)[128])ids, k);
                EndDialog(h, IDOK);
            }
            free(ids);
            return TRUE;
        }
        case IDC_DDELALL: {
            wchar_t q[300];
            swprintf(q, 300, TRW(L"Delete ALL %d backups of \"%s\" from Google Drive?\nThis cannot be undone.",
                                 L"Usunąć WSZYSTKIE kopie (%d) gry „%s” z Google Drive?\nTego nie można cofnąć."), c->n, c->e.name);
            if (MessageBoxW(h, q, APP_NAME, MB_YESNO | MB_ICONWARNING) == IDYES) {
                engine_enqueue(JOB_DELETE, c->e.id, "*");
                EndDialog(h, IDOK);
            }
            return TRUE;
        }
        case IDC_DLOCAL: {
            if (watcher_running(NULL, 0)) {
                MessageBoxW(h, TRW(L"Close the game first.", L"Najpierw zamknij grę."), APP_NAME, MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            wchar_t q[PATHLEN + 300];
            swprintf(q, PATHLEN + 300, TRW(L"Delete the save folder of \"%s\" from this PC?\n%s\n\nThe backups on Google Drive stay.",
                                           L"Usunąć folder save'a gry „%s” z tego PC?\n%s\n\nKopie na Google Drive zostaną."),
                     c->e.name, c->e.path);
            if (MessageBoxW(h, q, APP_NAME, MB_YESNO | MB_ICONWARNING) != IDYES) return TRUE;
            entry_fingerprint(&c->e);
            bool risky = engine_changed(&c->e);
            if (risky && MessageBoxW(h, TRW(L"This save has NO current backup on Google Drive.\nDelete it anyway? The changes will be lost for good.",
                                            L"Ten save NIE MA aktualnej kopii na Google Drive.\nUsunąć mimo to? Zmiany przepadną na zawsze."),
                                     APP_NAME, MB_YESNO | MB_ICONERROR | MB_DEFBUTTON2) != IDYES)
                return TRUE;
            engine_enqueue(JOB_DELETE_LOCAL, c->e.id, risky ? "1" : "0");
            EndDialog(h, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        if (c) { free(c->files); c->files = NULL; }
        break;
    }
    return FALSE;
}

/* ================================================================== */
/* Ustawienia                                                          */
/* ================================================================== */
static char g_shown_code[32];

static void settings_auth_update(HWND h) {
    engine_status_t st;
    engine_status(&st);
    wchar_t t[400];
    if (st.user_code[0]) {
        swprintf(t, 400, TRW(L"Go to %hs and enter the code:   %hs\n(the code was copied to the clipboard)",
                             L"Wejdź na %hs i wpisz kod:   %hs\n(kod skopiowano do schowka)"), st.verify_url, st.user_code);
        SetDlgItemTextW(h, IDC_LOGIN, TRW(L"Cancel sign-in", L"Anuluj logowanie"));
        ShowWindow(GetDlgItem(h, IDC_OPENAUTH), SW_SHOWNA);
        if (strcmp(g_shown_code, st.user_code)) {
            snprintf(g_shown_code, sizeof g_shown_code, "%s", st.user_code);
            wchar_t wc[32], wu[128];
            u2w(st.user_code, wc, 32);
            u2w(st.verify_url, wu, 128);
            copy_to_clipboard(h, wc);
            open_path(wu);
        }
    } else {
        g_shown_code[0] = 0;
        if (drive_logged_in()) wcscpy(t, TRW(L"Connected to Google Drive.", L"Połączono z Google Drive."));
        else if (st.busy && st.user_code[0] == 0 && (wcsstr(st.op, L"Google…"))) wcscpy(t, TRW(L"Connecting to Google…", L"Łączenie z Google…"));
        else if (st.error[0]) swprintf(t, 400, L"%s", st.error);
        else wcscpy(t, TRW(L"Enter the Client ID and Client secret (client type \"TVs and Limited Input devices\"), then click \"Connect to Google Drive\".",
                           L"Wpisz Client ID i Client secret (klient typu „TV i urządzenia z ograniczonym wprowadzaniem”), potem kliknij „Połącz z Google Drive”."));
        SetDlgItemTextW(h, IDC_LOGIN, TRW(L"Connect to Google Drive", L"Połącz z Google Drive"));
        ShowWindow(GetDlgItem(h, IDC_OPENAUTH), SW_HIDE);
    }
    SetDlgItemTextW(h, IDC_AUTHTXT, t);
    EnableWindow(GetDlgItem(h, IDC_LOGOUT), drive_logged_in());
}

static void save_creds_from(HWND h) {
    wchar_t w[256];
    EnterCriticalSection(&g_cfg_lock);
    GetDlgItemTextW(h, IDC_CID, w, 256);
    w2u(w, g_cfg.client_id, sizeof g_cfg.client_id);
    GetDlgItemTextW(h, IDC_CSEC, w, 256);
    w2u(w, g_cfg.client_secret, sizeof g_cfg.client_secret);
    /* usuń spacje z końców */
    char *fields[2] = { g_cfg.client_id, g_cfg.client_secret };
    for (int i = 0; i < 2; i++) {
        char *s = fields[i];
        size_t l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = 0;
        size_t lead = strspn(s, " \t");
        if (lead) memmove(s, s + lead, strlen(s + lead) + 1);
    }
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
}

static const txt_t SET_TXT[] = {
    { IDC_LOGOUT,      L"Sign out",                 L"Wyloguj" },
    { IDC_OPENAUTH,    L"Open sign-in page",        L"Otwórz stronę logowania" },
    { IDC_S_GRP_WORK,  L"Behaviour",                L"Działanie" },
    { IDC_CB_AUTO,     L"Automatic backup after a game closes", L"Automatyczny backup po zamknięciu gry" },
    { IDC_CB_PAUSE,    L"Don't upload while a game is running (jobs wait)", L"Nie wysyłaj, gdy działa gra (zadania czekają)" },
    { IDC_CB_NOTIFY,   L"Notifications",            L"Powiadomienia" },
    { IDC_CB_DEBUG,    L"Detailed notifications (every game, retries)", L"Szczegółowe powiadomienia (każda gra, ponowienia)" },
    { IDC_CB_ONLYINST, L"Show only installed Steam games", L"Pokazuj tylko zainstalowane gry Steam" },
    { IDC_CB_STARTUP,  L"Start with Windows",       L"Uruchamiaj z Windows" },
    { IDC_CB_MIN,      L"On autostart, start hidden in the tray", L"Przy autostarcie uruchamiaj ukryty w zasobniku" },
    { IDC_S_LBL_KEEP,  L"Backups of each game on Drive:", L"Kopie każdej gry na Drive:" },
    { IDC_S_LBL_MAXMB, L"Folder size limit (MB, 0 = none):", L"Limit rozmiaru folderu (MB, 0 = brak):" },
    { IDC_S_LBL_DELAY, L"Start delay (seconds, 0-60):", L"Opóźnienie startu (sekundy, 0-60):" },
    { IDC_S_GRP_DIRS,  L"Extra folders with installed games (one per line)", L"Dodatkowe foldery z zainstalowanymi grami (jeden na linię)" },
    { IDC_SHOWROOTS,   L"Show detected game folders", L"Pokaż wykryte foldery gier" },
    { IDC_UNHIDE,      L"Show hidden games",        L"Pokaż ukryte gry" },
    { IDC_SAFETY,      L"Safety copies",            L"Kopie bezpieczeństwa" },
    { IDC_LOGFILE,     L"Log",                      L"Dziennik" },
    { IDC_S_GRP_EXCL,  L"Skip in backups (cache, logs)", L"Pomijaj w kopiach (cache, logi)" },
    { IDC_S_LBL_EXCL,  L"Patterns separated by ;   *.ext = files,  Name\\ = whole folder (e.g. ShaderCache\\)",
                       L"Wzorce rozdzielone ;   *.rozszerzenie = pliki,  Nazwa\\ = cały folder (np. ShaderCache\\)" },
    { IDC_EXCL_RESET,  L"Default",                  L"Domyślne" },
    { IDOK,            L"Save",                     L"Zapisz" },
    { IDCANCEL,        L"Cancel",                   L"Anuluj" },
};

static INT_PTR CALLBACK settings_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    (void)l;
    switch (m) {
    case WM_INITDIALOG: {
        apply_texts(h, SET_TXT, (int)(sizeof SET_TXT / sizeof SET_TXT[0]));
        fit_to_screen(h);
        SetWindowTextW(h, TRW(L"Settings - PC SaveSync", L"Ustawienia - PC SaveSync"));
        wchar_t t[PATHLEN];
        EnterCriticalSection(&g_cfg_lock);
        u2w(g_cfg.client_id, t, PATHLEN);
        SetDlgItemTextW(h, IDC_CID, t);
        u2w(g_cfg.client_secret, t, PATHLEN);
        SetDlgItemTextW(h, IDC_CSEC, t);
        CheckDlgButton(h, IDC_CB_AUTO, g_cfg.auto_sync ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_PAUSE, g_cfg.pause_gaming ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_NOTIFY, g_cfg.notify ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_DEBUG, g_cfg.debug ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_ONLYINST, g_cfg.only_installed ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_STARTUP, g_cfg.start_windows ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, IDC_CB_MIN, g_cfg.start_min ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemInt(h, IDC_KEEP, (UINT)g_cfg.keep_versions, FALSE);
        SetDlgItemInt(h, IDC_MAXMB, (UINT)g_cfg.max_mb, FALSE);
        SetDlgItemInt(h, IDC_DELAY, (UINT)g_cfg.start_delay, FALSE);
        SetDlgItemTextW(h, IDC_EXCLUDE, g_cfg.exclude);
        sb_t s;
        sb_init(&s);
        for (int i = 0; i < g_cfg.ngamedirs; i++) {
            char u[PATHLEN * 3];
            w2u(g_cfg.gamedirs[i], u, sizeof u);
            sb_add(&s, u);
            sb_add(&s, "\r\n");
        }
        LeaveCriticalSection(&g_cfg_lock);
        if (s.buf) {
            int wl = MultiByteToWideChar(CP_UTF8, 0, s.buf, -1, NULL, 0);
            wchar_t *wb = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)wl);
            if (wb) {
                MultiByteToWideChar(CP_UTF8, 0, s.buf, -1, wb, wl);
                SetDlgItemTextW(h, IDC_GAMEDIRS, wb);
                free(wb);
            }
        }
        sb_free(&s);
        EnableWindow(GetDlgItem(h, IDC_CB_DEBUG), IsDlgButtonChecked(h, IDC_CB_NOTIFY) == BST_CHECKED);
        g_shown_code[0] = 0;
        settings_auth_update(h);
        SetTimer(h, TIMER_AUTH, 500, NULL);
        return TRUE;
    }
    case WM_TIMER:
        if (w == TIMER_AUTH) settings_auth_update(h);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_EXCL_RESET:
            SetDlgItemTextW(h, IDC_EXCLUDE, EXCL_DEFAULT);
            return TRUE;
        case IDC_CB_NOTIFY:
            EnableWindow(GetDlgItem(h, IDC_CB_DEBUG), IsDlgButtonChecked(h, IDC_CB_NOTIFY) == BST_CHECKED);
            return TRUE;
        case IDC_LOGIN: {
            engine_status_t st;
            engine_status(&st);
            if (st.user_code[0]) { engine_cancel_login(); return TRUE; }
            save_creds_from(h);
            if (!drive_has_creds()) {
                MessageBoxW(h, TRW(L"Enter the Client ID and Client secret.", L"Wpisz Client ID i Client secret."), APP_NAME, MB_OK);
                return TRUE;
            }
            engine_enqueue(JOB_LOGIN, NULL, NULL);
            return TRUE;
        }
        case IDC_LOGOUT:
            if (confirm(h, TRW(L"Sign out of Google Drive?", L"Wylogować z Google Drive?"))) { drive_logout(); ui_dirty(DIRTY_STATUS); }
            return TRUE;
        case IDC_OPENAUTH: {
            engine_status_t st;
            engine_status(&st);
            wchar_t wu[128];
            u2w(st.verify_url[0] ? st.verify_url : "https://www.google.com/device", wu, 128);
            open_path(wu);
            return TRUE;
        }
        case IDC_SHOWROOTS: {
            wchar_t *t = (wchar_t *)malloc(sizeof(wchar_t) * 32768);
            if (!t) return TRUE;
            wcscpy(t, TRW(L"A game is a program started from one of these folders:\r\n\r\n",
                          L"Grą jest program uruchomiony z jednego z tych folderów:\r\n\r\n"));
            watcher_roots_text(t + wcslen(t), 32768 - (int)wcslen(t));
            MessageBoxW(h, t, TRW(L"Detected game folders", L"Wykryte foldery z grami"), MB_OK);
            free(t);
            return TRUE;
        }
        case IDC_UNHIDE:
            EnterCriticalSection(&g_cfg_lock);
            g_cfg.nhidden = 0;
            LeaveCriticalSection(&g_cfg_lock);
            config_save();
            engine_enqueue(JOB_SCAN, NULL, NULL);
            info(h, TRW(L"Hidden games will come back to the list.", L"Ukryte gry wrócą na listę."));
            return TRUE;
        case IDC_SAFETY: {
            wchar_t p[PATHLEN];
            swprintf(p, PATHLEN, L"%s\\safety", g_dir_local);
            mkdirs_w(p);
            open_path(p);
            return TRUE;
        }
        case IDC_LOGFILE: {
            wchar_t p[PATHLEN];
            log_path(p, PATHLEN);
            open_path(p);
            return TRUE;
        }
        case IDOK: {
            save_creds_from(h);
            BOOL ok1, ok2, ok3;
            UINT keep = GetDlgItemInt(h, IDC_KEEP, &ok1, FALSE);
            UINT maxmb = GetDlgItemInt(h, IDC_MAXMB, &ok2, FALSE);
            UINT delay = GetDlgItemInt(h, IDC_DELAY, &ok3, FALSE);
            int len = GetWindowTextLengthW(GetDlgItem(h, IDC_GAMEDIRS));
            wchar_t *dirs = (wchar_t *)calloc((size_t)len + 2, sizeof(wchar_t));
            if (dirs) GetDlgItemTextW(h, IDC_GAMEDIRS, dirs, len + 1);
            wchar_t *excl = (wchar_t *)calloc(EXCL_LEN, sizeof(wchar_t));
            if (excl) GetDlgItemTextW(h, IDC_EXCLUDE, excl, EXCL_LEN);

            EnterCriticalSection(&g_cfg_lock);
            int was_pause = g_cfg.pause_gaming, was_only = g_cfg.only_installed;
            g_cfg.auto_sync = IsDlgButtonChecked(h, IDC_CB_AUTO) == BST_CHECKED;
            g_cfg.pause_gaming = IsDlgButtonChecked(h, IDC_CB_PAUSE) == BST_CHECKED;
            g_cfg.notify = IsDlgButtonChecked(h, IDC_CB_NOTIFY) == BST_CHECKED;
            g_cfg.debug = IsDlgButtonChecked(h, IDC_CB_DEBUG) == BST_CHECKED;
            g_cfg.only_installed = IsDlgButtonChecked(h, IDC_CB_ONLYINST) == BST_CHECKED;
            g_cfg.start_windows = IsDlgButtonChecked(h, IDC_CB_STARTUP) == BST_CHECKED;
            g_cfg.start_min = IsDlgButtonChecked(h, IDC_CB_MIN) == BST_CHECKED;
            if (ok1 && keep >= 1 && keep <= 50) g_cfg.keep_versions = (int)keep;
            if (ok2) g_cfg.max_mb = (int)maxmb;
            if (ok3) g_cfg.start_delay = delay > 60 ? 60 : (int)delay;
            g_cfg.ngamedirs = 0;
            if (dirs) {
                wchar_t *ctx = NULL;
                for (wchar_t *line = wcstok_s(dirs, L"\r\n", &ctx); line && g_cfg.ngamedirs < MAX_GAMEDIRS;
                     line = wcstok_s(NULL, L"\r\n", &ctx)) {
                    while (*line == L' ') line++;
                    size_t ll = wcslen(line);
                    while (ll && line[ll - 1] == L' ') line[--ll] = 0;
                    if (ll) {
                        wcsncpy(g_cfg.gamedirs[g_cfg.ngamedirs], line, PATHLEN - 1);
                        g_cfg.gamedirs[g_cfg.ngamedirs][PATHLEN - 1] = 0;
                        g_cfg.ngamedirs++;
                    }
                }
            }
            bool sw = g_cfg.start_windows, smin = g_cfg.start_min, pause_now = g_cfg.pause_gaming;
            bool only_changed = was_only != g_cfg.only_installed;
            if (excl && wcscmp(excl, g_cfg.exclude)) { wcscpy(g_cfg.exclude, excl); only_changed = true; }   /* nowe odciski */
            LeaveCriticalSection(&g_cfg_lock);
            free(dirs);
            free(excl);
            config_save();
            set_autostart(sw, smin);
            watcher_invalidate();
            if (was_pause && !pause_now) engine_release_deferred();
            if (only_changed) engine_enqueue(JOB_SCAN, NULL, NULL);
            ui_dirty(DIRTY_STATUS | DIRTY_LIST);
            EndDialog(h, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(h, IDCANCEL);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        KillTimer(h, TIMER_AUTH);
        break;
    }
    return FALSE;
}

/* ================================================================== */
/* Akcje okna głównego                                                 */
/* ================================================================== */
static void act_sync_selected(bool use_checks) {
    wchar_t (*ids)[IDLEN] = NULL;
    int n = collect_ids(&ids, use_checks);
    if (!n) info(g_hwnd, TRW(L"Tick games (checkbox) or click a game in the list.", L"Zaznacz gry (pole wyboru) albo kliknij grę na liście."));
    int skipped = 0;
    for (int i = 0; i < n; i++) {
        entry_t e;
        if (entry_by_id(ids[i], &e) && e.remote) { skipped++; continue; }
        engine_enqueue(JOB_SYNC_ONE, ids[i], NULL);
    }
    free(ids);
    if (skipped && skipped == n)
        info(g_hwnd, TRW(L"These games are only on Google Drive - there is nothing to upload. Use Restore.",
                         L"Te gry są tylko na Google Drive - nie ma czego wysłać. Użyj Przywróć."));
    int cnt = ListView_GetItemCount(g_list);
    for (int i = 0; i < cnt; i++) ListView_SetCheckState(g_list, i, FALSE);
}

static void act_restore(void) {
    restore_ctx_t *c = (restore_ctx_t *)calloc(1, sizeof(restore_ctx_t));
    if (!c) return;
    if (selected_entry(&c->e))
        DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_RESTORE), g_hwnd, restore_proc, (LPARAM)c);
    free(c->files);
    free(c);
}

static void act_delete(void) {
    wchar_t (*ids)[IDLEN] = NULL;
    int n = collect_ids(&ids, true);
    if (!n) { info(g_hwnd, TRW(L"Click a game in the list.", L"Kliknij grę na liście.")); free(ids); return; }
    if (n > 1) {
        /* kilka zaznaczonych gier: wszystkie ich kopie z Drive */
        if (!drive_logged_in()) { info(g_hwnd, TRW(L"Not signed in to Google Drive.", L"Nie zalogowano do Google Drive.")); free(ids); return; }
        wchar_t q[300];
        swprintf(q, 300, TRW(L"Delete ALL backups of %d ticked games from Google Drive?\nThis cannot be undone. (Saves on this PC stay.)",
                             L"Usunąć WSZYSTKIE kopie %d zaznaczonych gier z Google Drive?\nTego nie można cofnąć. (Save'y na tym PC zostaną.)"), n);
        if (MessageBoxW(g_hwnd, q, APP_NAME, MB_YESNO | MB_ICONWARNING) == IDYES) {
            for (int i = 0; i < n; i++) engine_enqueue(JOB_DELETE, ids[i], "*");
            int cnt = ListView_GetItemCount(g_list);
            for (int i = 0; i < cnt; i++) ListView_SetCheckState(g_list, i, FALSE);
        }
        free(ids);
        return;
    }
    restore_ctx_t *c = (restore_ctx_t *)calloc(1, sizeof(restore_ctx_t));
    if (c && entry_by_id(ids[0], &c->e))
        DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DELETE), g_hwnd, delete_proc, (LPARAM)c);
    if (c) free(c->files);
    free(c);
    free(ids);
}

static void act_open(void) {
    entry_t e;
    if (!selected_entry(&e)) return;
    if (dir_exists(e.path)) open_path(e.path);
    else info(g_hwnd, TRW(L"This folder does not exist on this PC (the save is only on Drive).",
                          L"Tego folderu nie ma na tym PC (save jest tylko na Drive)."));
}

static void act_rename(void) {
    entry_t e;
    if (!selected_entry(&e)) return;
    wchar_t name[128], label[300];
    wcscpy(name, e.name);
    swprintf(label, 300, TRW(L"Game name (empty = automatic: %s):", L"Nazwa gry (puste = automatyczna: %s):"),
             e.auto_name[0] ? e.auto_name : e.name);
    int r = prompt(g_hwnd, label, name, 128);
    if (r < 0) return;
    EnterCriticalSection(&g_cfg_lock);
    cfg_set_renamed(e.id, r ? name : L"");
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
    engine_enqueue(JOB_SCAN, NULL, NULL);
}

static void act_hide(void) {
    wchar_t (*ids)[IDLEN] = NULL;
    int n = collect_ids(&ids, true);
    if (!n) { info(g_hwnd, TRW(L"Select a game in the list.", L"Zaznacz grę na liście.")); free(ids); return; }
    wchar_t q[200];
    swprintf(q, 200, TRW(L"Hide %d item(s) from the list? (Bring them back in Settings)",
                         L"Ukryć %d poz. z listy? (Przywrócisz je w Ustawieniach)"), n);
    if (confirm(g_hwnd, q)) {
        EnterCriticalSection(&g_cfg_lock);
        for (int i = 0; i < n; i++) { cfg_hide(ids[i]); cfg_remove_custom_by_id(ids[i]); }
        LeaveCriticalSection(&g_cfg_lock);
        config_save();
        engine_enqueue(JOB_SCAN, NULL, NULL);
    }
    free(ids);
}

static void act_add(void) {
    wchar_t path[PATHLEN];
    if (!pick_folder(g_hwnd, path)) return;
    wchar_t name[128];
    wcsncpy(name, path_name(path), 127);
    name[127] = 0;
    if (prompt(g_hwnd, TRW(L"What should this game be called?", L"Jak nazwać tę grę?"), name, 128) <= 0) return;
    EnterCriticalSection(&g_cfg_lock);
    cfg_add_custom(name, path);
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
    engine_enqueue(JOB_SCAN, NULL, NULL);
}

static void act_get_name(void) {
    entry_t e;
    if (!selected_entry(&e)) return;
    if (!e.appid[0]) {
        info(g_hwnd, TRW(L"This is not a Steam game - use Rename.", L"To nie jest gra Steam - użyj Zmień nazwę."));
        return;
    }
    engine_enqueue(JOB_NAMES, e.id, NULL);
}

static void set_language(int pl) {
    EnterCriticalSection(&g_cfg_lock);
    snprintf(g_cfg.lang, sizeof g_cfg.lang, "%s", pl ? "pl" : "en");
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
    main_texts();
    engine_enqueue(JOB_SCAN, NULL, NULL);     /* nazwy źródeł itp. w nowym języku */
    ui_dirty(DIRTY_STATUS | DIRTY_LIST);
}

static void set_sort(int s) {
    if (s < 0 || s > 4) return;
    EnterCriticalSection(&g_cfg_lock);
    g_cfg.sort = s;
    LeaveCriticalSection(&g_cfg_lock);
    config_save();
    SendDlgItemMessageW(g_hwnd, IDC_SORT, CB_SETCURSEL, (WPARAM)s, 0);
    rebuild_list();
}

static void show_main(void) {
    ShowWindow(g_hwnd, IsIconic(g_hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

static void exit_app(void) {
    engine_status_t st;
    engine_status(&st);
    if (st.busy && !confirm(g_hwnd, TRW(L"An upload or restore is in progress. Quit anyway?",
                                        L"Trwa wysyłanie lub przywracanie. Zakończyć mimo to?"))) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    DestroyWindow(g_hwnd);
}

static void tray_add(void) {
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon = g_icon_small;
    wcscpy(g_nid.szTip, L"PC SaveSync");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void tray_menu(void) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, 1, TRW(L"Open PC SaveSync", L"Otwórz PC SaveSync"));
    AppendMenuW(m, MF_STRING | (drive_logged_in() ? 0 : MF_GRAYED), 2, TRW(L"Sync changed", L"Synchronizuj zmienione"));
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, 3, TRW(L"Quit", L"Zakończ"));
    SetMenuDefaultItem(m, 1, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, g_hwnd, NULL);
    DestroyMenu(m);
    if (cmd == 1) show_main();
    else if (cmd == 2) engine_enqueue(JOB_SYNC_CHANGED, NULL, NULL);
    else if (cmd == 3) exit_app();
}

static void list_menu(void) {
    entry_t e;
    int i = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    bool have = false;
    if (i >= 0) {
        LVITEMW it = { 0 };
        it.mask = LVIF_PARAM;
        it.iItem = i;
        if (ListView_GetItem(g_list, &it) && it.lParam >= 0 && it.lParam < g_nview) have = entry_by_id(g_view[it.lParam].id, &e);
    }
    if (!have) return;
    HMENU m = CreatePopupMenu();
    UINT drv = drive_logged_in() ? 0 : MF_GRAYED;
    AppendMenuW(m, MF_STRING | drv | (e.remote ? MF_GRAYED : 0), IDC_SYNC_SEL, TRW(L"Sync", L"Synchronizuj"));
    AppendMenuW(m, MF_STRING | drv, IDC_RESTORE, TRW(L"Restore…", L"Przywróć…"));
    AppendMenuW(m, MF_STRING, IDC_DELETE, TRW(L"Delete…", L"Usuń…"));
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (e.remote ? MF_GRAYED : 0), IDC_OPEN, TRW(L"Open folder", L"Otwórz folder"));
    AppendMenuW(m, MF_STRING, IDC_RENAME, TRW(L"Rename…", L"Zmień nazwę…"));
    AppendMenuW(m, MF_STRING | (e.appid[0] ? 0 : MF_GRAYED), IDC_GETNAME, TRW(L"Get name from Steam", L"Pobierz nazwę ze Steam"));
    AppendMenuW(m, MF_STRING, IDC_HIDE, TRW(L"Hide", L"Ukryj"));
    POINT pt;
    GetCursorPos(&pt);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, NULL);
    DestroyMenu(m);
    switch (cmd) {
    case IDC_SYNC_SEL: act_sync_selected(false); break;
    case IDC_RESTORE:  act_restore(); break;
    case IDC_DELETE: {
        /* tylko kliknięta gra, nie zaznaczone pola */
        restore_ctx_t *c = (restore_ctx_t *)calloc(1, sizeof(restore_ctx_t));
        if (c) {
            c->e = e;
            DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DELETE), g_hwnd, delete_proc, (LPARAM)c);
            free(c->files);
            free(c);
        }
        break;
    }
    case IDC_OPEN:     act_open(); break;
    case IDC_RENAME:   act_rename(); break;
    case IDC_GETNAME:  act_get_name(); break;
    case IDC_HIDE:     act_hide(); break;
    }
}

/* ================================================================== */
/* Okno główne                                                         */
/* ================================================================== */
static void child_rect(int id, RECT *r) {
    GetWindowRect(GetDlgItem(g_hwnd, id), r);
    MapWindowPoints(NULL, g_hwnd, (POINT *)r, 2);
}

/* układ liczony od bieżącego rozmiaru okna i kontrolek (działa też po zmianie DPI / skalowania) */
static void layout(int cx, int cy) {
    if (!g_init_w) return;
    RECT m = { 6, 4, 0, 0 };                 /* marginesy w jednostkach okna dialogowego */
    MapDialogRect(g_hwnd, &m);
    int mx = m.left, my = m.top;
    HWND st = GetDlgItem(g_hwnd, IDC_STATUS), pr = GetDlgItem(g_hwnd, IDC_PROGRESS), sl = GetDlgItem(g_hwnd, IDC_LBL_STATS);
    RECT rl, rs, rp, rt;
    child_rect(IDC_LIST, &rl);
    child_rect(IDC_STATUS, &rs);
    child_rect(IDC_PROGRESS, &rp);
    child_rect(IDC_LBL_STATS, &rt);
    int hs = rs.bottom - rs.top, wp = rp.right - rp.left, hp = rp.bottom - rp.top, wt = rt.right - rt.left;
    int ys = cy - my - hs;                                   /* wiersz stanu przy dolnej krawędzi */
    int lh = ys - my - rl.top;
    if (lh < 40) lh = 40;
    int sw = cx - 3 * mx - wp;
    if (sw < 40) sw = 40;
    HDWP d = BeginDeferWindowPos(4);
    d = DeferWindowPos(d, g_list, NULL, rl.left, rl.top, cx - rl.left - mx, lh, SWP_NOZORDER);
    d = DeferWindowPos(d, st, NULL, mx, ys, sw, hs, SWP_NOZORDER);
    d = DeferWindowPos(d, pr, NULL, cx - mx - wp, ys + (hs - hp) / 2, wp, hp, SWP_NOZORDER);
    d = DeferWindowPos(d, sl, NULL, cx - mx - wt, rt.top, wt, rt.bottom - rt.top, SWP_NOZORDER);
    EndDeferWindowPos(d);
}

static void init_main(HWND h) {
    g_hwnd = h;
    g_list = GetDlgItem(h, IDC_LIST);

    int cxs = GetSystemMetrics(SM_CXSMICON), cys = GetSystemMetrics(SM_CYSMICON);
    g_icon_big = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    g_icon_small = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, cxs, cys, 0);
    SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)g_icon_big);
    SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)g_icon_small);

    /* pogrubiona czcionka dla stanu Drive */
    HFONT f = (HFONT)SendMessageW(h, WM_GETFONT, 0, 0);
    LOGFONTW lf;
    if (f && GetObjectW(f, sizeof lf, &lf)) {
        lf.lfWeight = FW_BOLD;
        g_bold = CreateFontIndirectW(&lf);
        SendDlgItemMessageW(h, IDC_LBL_DRIVE, WM_SETFONT, (WPARAM)g_bold, FALSE);
    }

    ListView_SetExtendedListViewStyle(g_list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP);
    for (int i = 0; i < NCOLS; i++) {
        LVCOLUMNW c = { 0 };
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.pszText = (LPWSTR)COL_TXT[i].en;
        c.cx = dpi_scale(COL_TXT[i].id);          /* id = szerokość kolumny */
        c.fmt = (i == 2 || i == 5) ? LVCFMT_RIGHT : LVCFMT_LEFT;
        ListView_InsertColumn(g_list, i, &c);
    }

    HWND lc = GetDlgItem(h, IDC_LANG);
    SendMessageW(lc, CB_ADDSTRING, 0, (LPARAM)L"English");
    SendMessageW(lc, CB_ADDSTRING, 0, (LPARAM)L"Polski");
    SendMessageW(lc, CB_SETCURSEL, IS_PL ? 1 : LANG_COMBO_EN, 0);
    main_texts();
    ShowWindow(GetDlgItem(h, IDC_PROGRESS), SW_HIDE);

    /* zapamiętaj układ i powiększ okno */
    RECT rc;
    GetClientRect(h, &rc);
    g_init_w = rc.right;
    g_init_h = rc.bottom;
    RECT wr;
    GetWindowRect(h, &wr);
    int w = (wr.right - wr.left) * 9 / 8, hh = (wr.bottom - wr.top) * 5 / 4;
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoW(mon, &mi);
    int sx = mi.rcWork.right - mi.rcWork.left, sy = mi.rcWork.bottom - mi.rcWork.top;
    if (w > sx) w = sx;
    if (hh > sy) hh = sy;
    SetWindowPos(h, NULL, mi.rcWork.left + (sx - w) / 2, mi.rcWork.top + (sy - hh) / 2, w, hh, SWP_NOZORDER);

    tray_add();
}

static INT_PTR CALLBACK main_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TASKBAR_CREATED && WM_TASKBAR_CREATED) { tray_add(); return TRUE; }
    if (m == WM_SHOW_OTHER && WM_SHOW_OTHER) { show_main(); return TRUE; }

    switch (m) {
    case WM_INITDIALOG:
        init_main(h);
        return TRUE;

    case WM_SIZE:
        if (w != SIZE_MINIMIZED) layout(LOWORD(l), HIWORD(l));
        return TRUE;

    case WM_DPICHANGED: {                 /* przeniesienie na ekran z innym skalowaniem */
        RECT *r = (RECT *)l;
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        fit_to_screen(h);
        return TRUE;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l;
        mm->ptMinTrackSize.x = dpi_scale(900);
        mm->ptMinTrackSize.y = dpi_scale(440);
        /* nigdy większe niż ekran (duże skalowanie na TV) */
        MONITORINFO mi = { sizeof mi };
        if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
            int sw = mi.rcWork.right - mi.rcWork.left, sh = mi.rcWork.bottom - mi.rcWork.top;
            if (mm->ptMinTrackSize.x > sw) mm->ptMinTrackSize.x = sw;
            if (mm->ptMinTrackSize.y > sh) mm->ptMinTrackSize.y = sh;
        }
        return TRUE;
    }

    case WM_SHOWWINDOW:
        if (w) {
            SetTimer(h, TIMER_STATS, 1000, NULL);
            g_last_wall = 0;
            update_stats();
            ui_dirty(DIRTY_STATUS | DIRTY_LIST);
        } else {
            KillTimer(h, TIMER_STATS);
        }
        return FALSE;

    case WM_TIMER:
        if (w == TIMER_STATS) update_stats();
        return TRUE;

    case WM_APP_REFRESH: {
        InterlockedExchange(&g_post_pending, 0);
        LONG bits = InterlockedExchange(&g_dirty, 0);
        update_status();            /* aktualizuje też podpowiedź w zasobniku */
        if ((bits & DIRTY_LIST) && IsWindowVisible(h)) rebuild_list();
        else if (bits & DIRTY_LIST) InterlockedOr(&g_dirty, DIRTY_LIST);   /* odśwież po pokazaniu okna */
        return TRUE;
    }

    case WM_APP_NOTIFY: {
        wchar_t *msg = (wchar_t *)l;
        if (msg) {
            g_nid.uFlags = NIF_INFO;
            wcsncpy(g_nid.szInfo, msg, 255);
            g_nid.szInfo[255] = 0;
            wcscpy(g_nid.szInfoTitle, L"PC SaveSync");
            g_nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
            Shell_NotifyIconW(NIM_MODIFY, &g_nid);
            free(msg);
        }
        return TRUE;
    }

    case WM_APP_TRAY:
        if (l == WM_LBUTTONUP || l == WM_LBUTTONDBLCLK) show_main();
        else if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU) tray_menu();
        return TRUE;

    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        int id = GetDlgCtrlID((HWND)l);
        if (id == IDC_LBL_DRIVE) SetTextColor(dc, g_drive_ok ? RGB(30, 130, 60) : RGB(190, 30, 30));
        else if (id == IDC_LBL_GAME || id == IDC_LBL_DEFER) SetTextColor(dc, RGB(200, 110, 0));
        else if (id == IDC_LBL_STATS || id == IDC_LBL_USAGE) SetTextColor(dc, RGB(110, 110, 110));
        else return FALSE;
        SetBkMode(dc, TRANSPARENT);
        return (INT_PTR)GetSysColorBrush(COLOR_BTNFACE);
    }

    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)l;
        if (nh->idFrom != IDC_LIST) break;
        if (nh->code == NM_DBLCLK) { act_open(); return TRUE; }
        if (nh->code == NM_RCLICK) { list_menu(); return TRUE; }
        if (nh->code == LVN_COLUMNCLICK) {
            static const int COL_SORT[NCOLS] = { 2, -1, 3, 0, 1, 4, -1 };
            int col = ((NMLISTVIEW *)l)->iSubItem;
            if (col >= 0 && col < NCOLS) set_sort(COL_SORT[col]);
            return TRUE;
        }
        if (nh->code == NM_CUSTOMDRAW) {
            NMLVCUSTOMDRAW *cd = (NMLVCUSTOMDRAW *)l;
            LRESULT r = CDRF_DODEFAULT;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) r = CDRF_NOTIFYITEMDRAW;
            else if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) r = CDRF_NOTIFYSUBITEMDRAW;
            else if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                LPARAM p = cd->nmcd.lItemlParam;
                if (cd->iSubItem == 6 && p >= 0 && p < g_nview) cd->clrText = g_view[p].color;
                else cd->clrText = GetSysColor(COLOR_WINDOWTEXT);
                r = CDRF_NEWFONT;
            }
            SetWindowLongPtrW(h, DWLP_MSGRESULT, r);
            return TRUE;
        }
        break;
    }

    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_SYNC_SEL:     act_sync_selected(true); return TRUE;
        case IDC_SYNC_CHANGED: engine_enqueue(JOB_SYNC_CHANGED, NULL, NULL); return TRUE;
        case IDC_SYNC_ALL:
            if (confirm(h, TRW(L"Upload the saves of ALL games, including unchanged ones?",
                               L"Wysłać save'y WSZYSTKICH gier, także tych bez zmian?")))
                engine_enqueue(JOB_SYNC_ALL, NULL, NULL);
            return TRUE;
        case IDC_RESTORE:  act_restore(); return TRUE;
        case IDC_DELETE:   act_delete(); return TRUE;
        case IDC_SETTINGS: DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), h, settings_proc, 0); return TRUE;
        case IDC_REFRESH:
            engine_enqueue(JOB_SCAN, NULL, NULL);
            if (drive_logged_in()) engine_enqueue(JOB_USAGE, NULL, NULL);
            return TRUE;
        case IDC_ADD:      act_add(); return TRUE;
        case IDC_RENAME:   act_rename(); return TRUE;
        case IDC_HIDE:     act_hide(); return TRUE;
        case IDC_OPEN:     act_open(); return TRUE;
        case IDC_DEDUP:
            if (confirm(h, TRW(L"Find and delete duplicate backups on Google Drive?\n(Same file name and size - the newest copy stays.)",
                               L"Znaleźć i usunąć zduplikowane kopie na Google Drive?\n(Ta sama nazwa i rozmiar - zostaje najnowsza.)")))
                engine_enqueue(JOB_DEDUP, NULL, NULL);
            return TRUE;
        case IDC_NAMES:    engine_enqueue(JOB_NAMES, NULL, NULL); return TRUE;
        case IDC_USAGE:    engine_enqueue(JOB_USAGE, NULL, NULL); return TRUE;
        case IDC_SEARCH:   if (HIWORD(w) == EN_CHANGE) rebuild_list(); return TRUE;
        case IDC_FILTER:   if (HIWORD(w) == CBN_SELCHANGE) rebuild_list(); return TRUE;
        case IDC_SORT:
            if (HIWORD(w) == CBN_SELCHANGE) set_sort((int)SendDlgItemMessageW(h, IDC_SORT, CB_GETCURSEL, 0, 0));
            return TRUE;
        case IDC_LANG:
            if (HIWORD(w) == CBN_SELCHANGE) set_language((int)SendDlgItemMessageW(h, IDC_LANG, CB_GETCURSEL, 0, 0) == 1);
            return TRUE;
        case IDCANCEL:     /* Esc */
            ShowWindow(h, SW_HIDE);
            return TRUE;
        }
        break;

    case WM_CLOSE:
        ShowWindow(h, SW_HIDE);
        if (!g_hint_shown) {
            g_hint_shown = true;
            ui_notify(TRW(L"Still running in the background. Click the tray icon to open.",
                          L"Działa dalej w tle. Kliknij ikonę w zasobniku, aby otworzyć."));
        }
        /* zwolnij pamięć używaną przez okno, gdy jest schowane */
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        return TRUE;

    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_bold) DeleteObject(g_bold);
        PostQuitMessage(0);
        return TRUE;
    }
    return FALSE;
}

/* ================================================================== */
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)prev;
    (void)show;
    WM_SHOW_OTHER = RegisterWindowMessageW(L"PcSaveSync_Show");
    HANDLE mtx = CreateMutexW(NULL, TRUE, L"PcSaveSync_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        PostMessageW(HWND_BROADCAST, WM_SHOW_OTHER, 0, 0);
        return 0;
    }
    (void)mtx;

    g_inst = inst;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    app_dirs_init();
    config_load();
    log_w(L"Start PC SaveSync %hs", APP_VERSION);
    if (http_init()) log_w(TRW(L"Could not initialise WinHTTP", L"Nie udało się zainicjować WinHTTP"));

    WM_TASKBAR_CREATED = RegisterWindowMessageW(L"TaskbarCreated");
    bool minimized = cmd && wcsstr(cmd, L"--minimized") != NULL;

    HWND h = CreateDialogParamW(inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, main_proc, 0);
    if (!h) {
        MessageBoxW(NULL, TRW(L"Could not create the window.", L"Nie udało się utworzyć okna."), APP_NAME, MB_ICONERROR);
        return 1;
    }
    if (!minimized) ShowWindow(h, SW_SHOW);
    engine_start();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(h, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    CoUninitialize();
    return 0;
}
