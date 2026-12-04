/* PC SaveSync - HTTPS przez WinHTTP (wbudowane w Windows, bez dodatkowych bibliotek) */
#include "app.h"

#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_MEM_BODY (8 * 1024 * 1024)

static HINTERNET g_session;

int http_init(void) {
    g_session = WinHttpOpen(L"PcSaveSync/" TEXT(APP_VERSION), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!g_session)   /* starsze Windows: bez automatycznego proxy */
        g_session = WinHttpOpen(L"PcSaveSync", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!g_session) return -1;
    WinHttpSetTimeouts(g_session, 15000, 15000, 60000, 60000);
    return 0;
}

void http_free(http_resp_t *rs) {
    free(rs->body);
    rs->body = NULL;
    rs->body_len = 0;
}

int http_request(const http_req_t *rq, http_resp_t *rs) {
    memset(rs, 0, sizeof *rs);
    if (!g_session) return -1;

    wchar_t url[4096];
    u2w(rq->url, url, 4096);
    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof uc);
    uc.dwStructSize = sizeof uc;
    wchar_t host[256], path[4096];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    wchar_t extra[2048];
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return -1;
    wcscat(path, extra);   /* ścieżka + ?zapytanie */

    /* treść z pliku */
    HANDLE bf = INVALID_HANDLE_VALUE;
    uint64_t blen = rq->body_len;
    if (rq->body_file) {
        bf = CreateFileW(rq->body_file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (bf == INVALID_HANDLE_VALUE) return -1;
        LARGE_INTEGER sz;
        GetFileSizeEx(bf, &sz);
        blen = (uint64_t)sz.QuadPart;
        if (rq->body_n) {                        /* fragment pliku (wysyłanie kawałkami) */
            if (rq->body_off + rq->body_n > blen) { CloseHandle(bf); return -1; }
            blen = rq->body_n;
            LARGE_INTEGER off;
            off.QuadPart = (LONGLONG)rq->body_off;
            if (!SetFilePointerEx(bf, off, NULL, FILE_BEGIN)) { CloseHandle(bf); return -1; }
        }
        if (blen > 0xFFFFFFFFull) { CloseHandle(bf); log_w(TRW(L"File too large (>4 GB)", L"Plik za duży (>4 GB)")); return -1; }
    }

    int rc = -1;
    HINTERNET con = WinHttpConnect(g_session, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, rq->method, path, NULL, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : NULL;
    char *buf = NULL;
    HANDLE of = INVALID_HANDLE_VALUE;
    sb_t mem;
    sb_init(&mem);
    if (!req) goto done;
    if (rq->no_redirect) {
        DWORD opt = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &opt, sizeof opt);
    }

    if (rq->headers && *rq->headers) {
        int wl = MultiByteToWideChar(CP_UTF8, 0, rq->headers, -1, NULL, 0);
        wchar_t *wh = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)wl);
        if (!wh) goto done;
        MultiByteToWideChar(CP_UTF8, 0, rq->headers, -1, wh, wl);
        BOOL ok = WinHttpAddRequestHeaders(req, wh, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        free(wh);
        if (!ok) goto done;
    }

#define IOBUF (256 * 1024)
    buf = (char *)malloc(IOBUF);
    if (!buf) goto done;

    if (bf != INVALID_HANDLE_VALUE) {
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, (DWORD)blen, 0))
            goto done;
        uint64_t sent = 0;
        DWORD rd;
        while (sent < blen) {
            DWORD want = (blen - sent) < IOBUF ? (DWORD)(blen - sent) : IOBUF;
            if (!ReadFile(bf, buf, want, &rd, NULL) || rd == 0) break;
            DWORD wr = 0;
            if (!WinHttpWriteData(req, buf, rd, &wr) || wr != rd) goto done;
            sent += rd;
            if (rq->progress) rq->progress(rq->prog_base + sent, rq->prog_total ? rq->prog_total : blen);
        }
        if (sent != blen) goto done;
    } else {
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)rq->body, (DWORD)blen, (DWORD)blen, 0))
            goto done;
    }
    if (!WinHttpReceiveResponse(req, NULL)) goto done;

    DWORD status = 0, sl = sizeof status;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sl, WINHTTP_NO_HEADER_INDEX);
    rs->status = (int)status;

    wchar_t loc[2048];
    DWORD ll = sizeof loc;
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc, &ll, WINHTTP_NO_HEADER_INDEX))
        w2u(loc, rs->location, sizeof rs->location);
    {
        wchar_t rg[64];
        DWORD rl = sizeof rg;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, L"Range", rg, &rl, WINHTTP_NO_HEADER_INDEX))
            w2u(rg, rs->range, sizeof rs->range);
    }

    uint64_t clen = 0;
    {
        wchar_t cl[32];
        DWORD cll = sizeof cl;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, cl, &cll, WINHTTP_NO_HEADER_INDEX))
            clen = _wcstoui64(cl, NULL, 10);
    }

    bool to_file = rq->resp_file && status >= 200 && status < 300;
    if (to_file) {
        of = CreateFileW(rq->resp_file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (of == INVALID_HANDLE_VALUE) goto done;
    }

    uint64_t got = 0;
    for (;;) {
        DWORD rd = 0;
        if (!WinHttpReadData(req, buf, IOBUF, &rd)) goto done;
        if (rd == 0) break;
        got += rd;
        if (to_file) {
            DWORD wr;
            if (!WriteFile(of, buf, rd, &wr, NULL) || wr != rd) goto done;
            if (rq->progress) rq->progress(got, clen);
        } else if (mem.len + rd <= MAX_MEM_BODY) {
            sb_addn(&mem, buf, rd);
        }
    }
    rc = 0;

done:
    if (rc) log_w(TRW(L"HTTP: network error %lu (%s)", L"HTTP: błąd sieci %lu (%s)"), GetLastError(), host);
    if (of != INVALID_HANDLE_VALUE) { FlushFileBuffers(of); CloseHandle(of); }
    if (bf != INVALID_HANDLE_VALUE) CloseHandle(bf);
    free(buf);
    if (!mem.buf) sb_add(&mem, "");
    rs->body = mem.buf;
    rs->body_len = mem.len;
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    return rc;
}
