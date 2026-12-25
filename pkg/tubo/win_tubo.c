// Native Windows helpers for Tubo (Blood).
// Provides:
//   - Fast process liveness & termination (no tasklist.exe / taskkill.exe spawn)
//   - UTF-8 clipboard copy
//   - Bidirectional mpv JSON IPC + background state poller
//   - Async YouTube InnerTube search via WinHTTP (gzip/deflate + keep-alive)
//     with hidden yt-dlp fallback
//   - 4-worker WinHTTP keep-alive thumbnail downloader with atomic .tmp -> .jpg
//     writes and background cache pruning
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif
#include <windows.h>
#include <winhttp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#endif
#ifndef WINHTTP_DECOMPRESSION_FLAG_GZIP
#define WINHTTP_DECOMPRESSION_FLAG_GZIP 0x0001
#endif
#ifndef WINHTTP_DECOMPRESSION_FLAG_DEFLATE
#define WINHTTP_DECOMPRESSION_FLAG_DEFLATE 0x0002
#endif

static void tb_widen(const uint8_t *s, uint64_t len, wchar_t *dst, int cap) {
    if (cap <= 0) return;
    int n = 0;
    if (s && len > 0u) {
        n = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, dst, cap - 1);
        if (n < 0) n = 0;
    }
    dst[n] = 0;
}

static void tb_utf8(const wchar_t *w, char *out, int cap) {
    if (cap <= 0) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL);
    if (n <= 0) out[0] = 0;
    else out[cap - 1] = 0;
}

static HINTERNET g_tb_session = NULL;
static SRWLOCK g_tb_http_lock = SRWLOCK_INIT;

static HINTERNET tb_http_session(void) {
    AcquireSRWLockShared(&g_tb_http_lock);
    HINTERNET s = g_tb_session;
    ReleaseSRWLockShared(&g_tb_http_lock);
    if (s) return s;

    AcquireSRWLockExclusive(&g_tb_http_lock);
    if (!g_tb_session) {
        HINTERNET ns = WinHttpOpen(
            L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (!ns) {
            ns = WinHttpOpen(
                L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0);
        }
        if (ns) {
            DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
            WinHttpSetOption(ns, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
            DWORD max_conns = 8u;
            WinHttpSetOption(ns, 103 /* WINHTTP_OPTION_MAX_CONNS_PER_SERVER */, &max_conns, sizeof(max_conns));
            g_tb_session = ns;
        }
    }
    s = g_tb_session;
    ReleaseSRWLockExclusive(&g_tb_http_lock);
    return s;
}

/* ---------- Process liveness & kill ---------- */

int32_t tb_win_proc_alive(uint32_t pid) {
    if (pid == 0u) return 0;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return 0;
    DWORD w = WaitForSingleObject(h, 0u);
    CloseHandle(h);
    return w == WAIT_TIMEOUT ? 1 : 0;
}

void tb_win_proc_kill(uint32_t pid) {
    if (pid == 0u) return;
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return;
    TerminateProcess(h, 0u);
    WaitForSingleObject(h, 500u);
    CloseHandle(h);
}

/* ---------- Clipboard ---------- */

int32_t tb_win_clipboard_set(const uint8_t *text, uint64_t len) {
    if (!text) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, NULL, 0);
    if (wlen <= 0) return 0;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wlen + 1u) * sizeof(wchar_t));
    if (!h) return 0;
    wchar_t *p = (wchar_t *)GlobalLock(h);
    if (!p) { GlobalFree(h); return 0; }
    MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, p, wlen);
    p[wlen] = 0;
    GlobalUnlock(h);
    if (!OpenClipboard(NULL)) { GlobalFree(h); return 0; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, h)) { CloseClipboard(); GlobalFree(h); return 0; }
    CloseClipboard();
    return 1;
}

/* ---------- mpv JSON IPC + background state poller ---------- */

static SRWLOCK g_ipc_lock = SRWLOCK_INIT;
static HANDLE g_ipc_wake = NULL;
static volatile LONG g_ipc_started = 0;
static wchar_t g_ipc_pipe[128] = L"";
static uint32_t g_ipc_pid = 0;
// [connected, paused, time_ms, duration_ms, volume_pct, muted]
static int64_t g_ipc_state[6] = { 0, 0, 0, 0, 100, 0 };

static void tb_ipc_pipe_path(const wchar_t *name, wchar_t *out, int cap) {
    _snwprintf(out, (size_t)cap - 1u, L"\\\\.\\pipe\\%ls", name);
    out[cap - 1] = 0;
}

int32_t tb_win_ipc_send(const uint8_t *pipe, uint64_t plen, const uint8_t *line, uint64_t llen) {
    if (!pipe || plen == 0u || !line || llen == 0u) return 0;
    wchar_t wname[128], wpath[160];
    tb_widen(pipe, plen, wname, 128);
    tb_ipc_pipe_path(wname, wpath, 160);
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
        if (WaitNamedPipeW(wpath, 80u)) {
            h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        }
    }
    if (h == INVALID_HANDLE_VALUE) return 0;
    size_t total = (size_t)llen + 1u;
    char stack_buf[512];
    char *buf = total <= sizeof(stack_buf) ? stack_buf : (char *)malloc(total);
    if (!buf) { CloseHandle(h); return 0; }
    memcpy(buf, line, (size_t)llen);
    buf[llen] = '\n';
    DWORD wr = 0;
    BOOL ok = WriteFile(h, buf, (DWORD)total, &wr, NULL);
    if (buf != stack_buf) free(buf);
    CloseHandle(h);
    if (g_ipc_wake) SetEvent(g_ipc_wake);
    return (ok && wr == (DWORD)total) ? 1 : 0;
}

static int tb_parse_ipc_line(const char *line, int64_t *st) {
    const char *rp = strstr(line, "\"request_id\":");
    if (!rp) return 0;
    int rid = atoi(rp + 13);
    if (rid < 1 || rid > 5) return 0;
    const char *dp = strstr(line, "\"data\":");
    if (!dp) return 0;
    dp += 7;
    while (*dp == ' ' || *dp == '\t') dp++;
    if (rid == 1) { // pause
        if (strncmp(dp, "true", 4) == 0) st[1] = 1;
        else if (strncmp(dp, "false", 5) == 0) st[1] = 0;
    } else if (rid == 2) { // time-pos (seconds float -> ms)
        if (*dp != 'n') {
            double v = strtod(dp, NULL);
            if (v >= 0.0 && v < 1e9) st[2] = (int64_t)(v * 1000.0);
        }
    } else if (rid == 3) { // duration (seconds float -> ms)
        if (*dp != 'n') {
            double v = strtod(dp, NULL);
            if (v >= 0.0 && v < 1e9) st[3] = (int64_t)(v * 1000.0);
        }
    } else if (rid == 4) { // volume
        if (*dp != 'n') {
            double v = strtod(dp, NULL);
            if (v >= 0.0 && v <= 200.0) st[4] = (int64_t)(v + 0.5);
        }
    } else if (rid == 5) { // mute
        if (strncmp(dp, "true", 4) == 0) st[5] = 1;
        else if (strncmp(dp, "false", 5) == 0) st[5] = 0;
    }
    return 1;
}

static DWORD WINAPI tb_ipc_thread(LPVOID param) {
    (void)param;
    static const char *PROBES =
        "{\"command\":[\"get_property\",\"pause\"],\"request_id\":1}\n"
        "{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":2}\n"
        "{\"command\":[\"get_property\",\"duration\"],\"request_id\":3}\n"
        "{\"command\":[\"get_property\",\"volume\"],\"request_id\":4}\n"
        "{\"command\":[\"get_property\",\"mute\"],\"request_id\":5}\n";
    DWORD probes_len = (DWORD)strlen(PROBES);

    for (;;) {
        wchar_t wname[128];
        uint32_t pid = 0;
        AcquireSRWLockShared(&g_ipc_lock);
        wcscpy_s(wname, 128, g_ipc_pipe);
        pid = g_ipc_pid;
        ReleaseSRWLockShared(&g_ipc_lock);

        if (pid == 0u || wname[0] == 0) {
            WaitForSingleObject(g_ipc_wake, 500u);
            continue;
        }
        if (!tb_win_proc_alive(pid)) {
            AcquireSRWLockExclusive(&g_ipc_lock);
            if (g_ipc_pid == pid) {
                g_ipc_pid = 0;
                g_ipc_pipe[0] = 0;
                g_ipc_state[0] = 0;
            }
            ReleaseSRWLockExclusive(&g_ipc_lock);
            continue;
        }

        wchar_t wpath[160];
        tb_ipc_pipe_path(wname, wpath, 160);
        HANDLE h = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            WaitForSingleObject(g_ipc_wake, 250u);
            continue;
        }

        int64_t next[6];
        AcquireSRWLockShared(&g_ipc_lock);
        memcpy(next, g_ipc_state, sizeof(next));
        ReleaseSRWLockShared(&g_ipc_lock);
        next[0] = 1;

        DWORD wr = 0;
        if (WriteFile(h, PROBES, probes_len, &wr, NULL)) {
            char buf[4096];
            size_t len = 0;
            int got_count = 0;
            ULONGLONG deadline = GetTickCount64() + 150ull;
            while (GetTickCount64() < deadline && got_count < 5) {
                DWORD avail = 0;
                if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) break;
                if (avail == 0) {
                    Sleep(5u);
                    continue;
                }
                DWORD want = (DWORD)(sizeof(buf) - 1u - len);
                if (want == 0u) break;
                if (want > avail) want = avail;
                DWORD rd = 0;
                if (!ReadFile(h, buf + len, want, &rd, NULL) || rd == 0) break;
                len += (size_t)rd;
                buf[len] = 0;
                // Count parsed request_id lines so far
                int c = 0;
                char *scan = buf;
                while ((scan = strstr(scan, "\"request_id\":")) != NULL) {
                    c++;
                    scan += 13;
                }
                got_count = c;
            }
            if (len > 0) {
                char *line = buf;
                while (line && *line) {
                    char *nl = strchr(line, '\n');
                    if (nl) *nl = 0;
                    tb_parse_ipc_line(line, next);
                    line = nl ? (nl + 1) : NULL;
                }
            }
            AcquireSRWLockExclusive(&g_ipc_lock);
            if (g_ipc_pid == pid) {
                memcpy(g_ipc_state, next, sizeof(next));
            }
            ReleaseSRWLockExclusive(&g_ipc_lock);
        }
        CloseHandle(h);
        WaitForSingleObject(g_ipc_wake, 350u);
    }
    return 0;
}

void tb_win_ipc_watch(const uint8_t *pipe, uint64_t plen, uint32_t pid) {
    if (!g_ipc_wake) {
        g_ipc_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    AcquireSRWLockExclusive(&g_ipc_lock);
    if (pid == 0u || !pipe || plen == 0u) {
        g_ipc_pid = 0;
        g_ipc_pipe[0] = 0;
        g_ipc_state[0] = 0;
        g_ipc_state[1] = 0;
        g_ipc_state[2] = 0;
        g_ipc_state[3] = 0;
        g_ipc_state[5] = 0;
    } else {
        tb_widen(pipe, plen, g_ipc_pipe, 128);
        g_ipc_pid = pid;
        g_ipc_state[0] = 0;
        g_ipc_state[1] = 0;
        g_ipc_state[2] = 0;
        g_ipc_state[3] = 0;
        g_ipc_state[5] = 0;
    }
    ReleaseSRWLockExclusive(&g_ipc_lock);
    if (InterlockedCompareExchange(&g_ipc_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_ipc_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    if (g_ipc_wake) SetEvent(g_ipc_wake);
}

int32_t tb_win_ipc_state(int64_t *out, uint64_t cap) {
    if (!out || cap < 6u) return 0;
    AcquireSRWLockShared(&g_ipc_lock);
    for (int i = 0; i < 6; i++) out[i] = g_ipc_state[i];
    ReleaseSRWLockShared(&g_ipc_lock);
    return 6;
}

/* ---------- Async YouTube InnerTube search + yt-dlp fallback ---------- */

static SRWLOCK g_srch_lock = SRWLOCK_INIT;
static HANDLE g_srch_ev = NULL;
static volatile LONG g_srch_started = 0;
static volatile LONG64 g_srch_gen = 0;

static uint64_t g_srch_req_gen = 0;
static char *g_srch_query = NULL;
static char *g_srch_cont = NULL;
static char *g_srch_ytdlp = NULL;
static char *g_srch_tmp = NULL;

static uint64_t g_srch_res_gen = 0;
static int32_t g_srch_status = 0; // 0 pending, 1 ok, 2 err
static char *g_srch_buf = NULL;
static uint64_t g_srch_len = 0;

static char *tb_dup_bytes(const uint8_t *p, uint64_t n) {
    char *s = (char *)malloc((size_t)n + 1u);
    if (!s) return NULL;
    if (p && n > 0u) memcpy(s, p, (size_t)n);
    s[n] = 0;
    return s;
}

static char *tb_json_escape_c(const char *s) {
    size_t n = strlen(s);
    char *out = (char *)malloc(n * 2u + 4u);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r') { out[j++] = '\\'; out[j++] = 'r'; }
        else if (c == '\t') { out[j++] = '\\'; out[j++] = 't'; }
        else if (c < 0x20u) { out[j++] = ' '; }
        else out[j++] = (char)c;
    }
    out[j] = 0;
    return out;
}

static char *tb_http_read_all(HINTERNET req, uint64_t max_bytes, uint64_t *out_len) {
    size_t cap = 65536u;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) break;
        if (avail == 0u) break;
        if (len + (size_t)avail + 1u > (size_t)max_bytes) break;
        if (len + (size_t)avail + 1u > cap) {
            size_t nc = cap * 2u;
            while (nc < len + (size_t)avail + 1u) nc *= 2u;
            char *nb = (char *)realloc(buf, nc);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
            cap = nc;
        }
        DWORD rd = 0;
        if (!WinHttpReadData(req, buf + len, avail, &rd) || rd == 0u) break;
        len += (size_t)rd;
    }
    buf[len] = 0;
    if (out_len) *out_len = (uint64_t)len;
    return buf;
}

static char *tb_innertube_search(const char *query, const char *cont, uint64_t *out_len) {
    HINTERNET ses = tb_http_session();
    if (!ses) return NULL;
    HINTERNET conn = WinHttpConnect(ses, L"www.youtube.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) return NULL;
    HINTERNET req = WinHttpOpenRequest(
        conn, L"POST", L"/youtubei/v1/search?prettyPrint=false",
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); return NULL; }
    WinHttpSetTimeouts(req, 6000, 6000, 6000, 10000);

    char *esc = NULL;
    const char *key = NULL;
    if (cont && cont[0]) {
        esc = tb_json_escape_c(cont);
        key = "continuation";
    } else {
        esc = tb_json_escape_c(query ? query : "");
        key = "query";
    }
    if (!esc) { WinHttpCloseHandle(req); WinHttpCloseHandle(conn); return NULL; }
    size_t blen = strlen(esc) + 192u;
    char *body = (char *)malloc(blen);
    if (!body) { free(esc); WinHttpCloseHandle(req); WinHttpCloseHandle(conn); return NULL; }
    snprintf(body, blen,
             "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20260101.00.00\",\"hl\":\"es\",\"gl\":\"AR\"}},\"%s\":\"%s\"}",
             key, esc);
    free(esc);

    const wchar_t *hdrs = L"Content-Type: application/json\r\nAccept-Encoding: gzip, deflate\r\n";
    BOOL ok = WinHttpSendRequest(req, hdrs, (DWORD)-1L, body, (DWORD)strlen(body), (DWORD)strlen(body), 0);
    free(body);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    DWORD status = 0, ssz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    }
    char *resp = NULL;
    if (ok && status == 200u) {
        resp = tb_http_read_all(req, 6u * 1024u * 1024u, out_len);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return resp;
}

static char *tb_innertube_next(const char *video_id, uint64_t *out_len) {
    if (!video_id || !video_id[0]) return NULL;
    HINTERNET ses = tb_http_session();
    if (!ses) return NULL;
    HINTERNET conn = WinHttpConnect(ses, L"www.youtube.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) return NULL;
    HINTERNET req = WinHttpOpenRequest(
        conn, L"POST", L"/youtubei/v1/next?prettyPrint=false",
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); return NULL; }
    WinHttpSetTimeouts(req, 6000, 6000, 6000, 10000);

    char *esc = tb_json_escape_c(video_id);
    if (!esc) { WinHttpCloseHandle(req); WinHttpCloseHandle(conn); return NULL; }
    size_t blen = strlen(esc) + 192u;
    char *body = (char *)malloc(blen);
    if (!body) { free(esc); WinHttpCloseHandle(req); WinHttpCloseHandle(conn); return NULL; }
    snprintf(body, blen,
             "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20260101.00.00\",\"hl\":\"es\",\"gl\":\"AR\"}},\"videoId\":\"%s\"}",
             esc);
    free(esc);

    const wchar_t *hdrs = L"Content-Type: application/json\r\nAccept-Encoding: gzip, deflate\r\n";
    BOOL ok = WinHttpSendRequest(req, hdrs, (DWORD)-1L, body, (DWORD)strlen(body), (DWORD)strlen(body), 0);
    free(body);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    DWORD status = 0, ssz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    }
    char *resp = NULL;
    if (ok && status == 200u) {
        resp = tb_http_read_all(req, 6u * 1024u * 1024u, out_len);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return resp;
}

static void tb_arg_quote_w(wchar_t *dst, size_t *pos, size_t cap, const wchar_t *arg) {
    if (*pos + 1u < cap) dst[(*pos)++] = L'"';
    size_t bs = 0;
    for (const wchar_t *p = arg; *p; ++p) {
        if (*p == L'\\') { bs++; continue; }
        if (*p == L'"') {
            for (size_t i = 0; i < bs * 2u + 1u && *pos + 1u < cap; ++i) dst[(*pos)++] = L'\\';
            if (*pos + 1u < cap) dst[(*pos)++] = L'"';
            bs = 0;
            continue;
        }
        for (size_t i = 0; i < bs && *pos + 1u < cap; ++i) dst[(*pos)++] = L'\\';
        bs = 0;
        if (*pos + 1u < cap) dst[(*pos)++] = *p;
    }
    for (size_t i = 0; i < bs * 2u && *pos + 1u < cap; ++i) dst[(*pos)++] = L'\\';
    if (*pos + 1u < cap) dst[(*pos)++] = L'"';
}

static void tb_append_w(wchar_t *dst, size_t *pos, size_t cap, const wchar_t *s) {
    for (const wchar_t *p = s; *p && *pos + 1u < cap; ++p) dst[(*pos)++] = *p;
}

static char *tb_ytdlp_fallback(const char *ytdlp, const char *query, const char *tmpfile, uint64_t *out_len) {
    if (!ytdlp || !ytdlp[0] || !tmpfile || !tmpfile[0]) return NULL;
    wchar_t wy[1024], wq[1024], wt[1024], wsearch[1100];
    tb_widen((const uint8_t *)ytdlp, strlen(ytdlp), wy, 1024);
    tb_widen((const uint8_t *)query, strlen(query), wq, 1024);
    tb_widen((const uint8_t *)tmpfile, strlen(tmpfile), wt, 1024);
    DeleteFileW(wt);

    _snwprintf(wsearch, 1099, L"ytsearch20:%ls", wq);
    wsearch[1099] = 0;

    wchar_t line[4096];
    size_t pos = 0;
    tb_arg_quote_w(line, &pos, 4096u, wy);
    tb_append_w(line, &pos, 4096u, L" ");
    tb_arg_quote_w(line, &pos, 4096u, wsearch);
    tb_append_w(line, &pos, 4096u, L" --flat-playlist --ignore-errors --no-warnings --no-update --socket-timeout 15 --print-to-file \"%(id)s\t%(duration_string)s\t%(view_count)s\t%(channel)s\t%(title)s\" ");
    tb_arg_quote_w(line, &pos, 4096u, wt);
    line[pos] = 0;

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = nul;
    si.hStdError = nul;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        return NULL;
    }
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    DWORD wr = WaitForSingleObject(pi.hProcess, 30000u);
    if (wr == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1u);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    HANDLE f = CreateFileW(wt, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    DWORD sz = GetFileSize(f, NULL);
    if (sz == INVALID_FILE_SIZE || sz == 0u || sz > 2u * 1024u * 1024u) { CloseHandle(f); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { CloseHandle(f); return NULL; }
    DWORD rd = 0;
    ReadFile(f, buf, sz, &rd, NULL);
    CloseHandle(f);
    buf[rd] = 0;
    if (out_len) *out_len = (uint64_t)rd;
    return buf;
}

static char *tb_prefix_str(const char *prefix, const char *body, uint64_t body_len, uint64_t *out_len) {
    size_t pl = strlen(prefix);
    char *res = (char *)malloc(pl + (size_t)body_len + 1u);
    if (!res) return NULL;
    memcpy(res, prefix, pl);
    if (body && body_len > 0u) memcpy(res + pl, body, (size_t)body_len);
    res[pl + (size_t)body_len] = 0;
    if (out_len) *out_len = (uint64_t)(pl + (size_t)body_len);
    return res;
}

static DWORD WINAPI tb_srch_thread(LPVOID param) {
    (void)param;
    uint64_t last_seen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_srch_lock);
        uint64_t gen = g_srch_req_gen;
        if (gen == 0u || gen == last_seen) {
            ReleaseSRWLockExclusive(&g_srch_lock);
            WaitForSingleObject(g_srch_ev, 250u);
            continue;
        }
        last_seen = gen;
        char *q = g_srch_query ? _strdup(g_srch_query) : NULL;
        char *c = g_srch_cont ? _strdup(g_srch_cont) : NULL;
        char *y = g_srch_ytdlp ? _strdup(g_srch_ytdlp) : NULL;
        char *t = g_srch_tmp ? _strdup(g_srch_tmp) : NULL;
        ReleaseSRWLockExclusive(&g_srch_lock);

        int32_t st = 2;
        char *payload = NULL;
        uint64_t plen = 0;

        uint64_t rlen = 0;
        char *json = tb_innertube_search(q, c, &rlen);
        if (json && strstr(json, "\"videoRenderer\"")) {
            payload = tb_prefix_str("IT\n", json, rlen, &plen);
            st = payload ? 1 : 2;
        }
        if (json) free(json);

        if (st != 1 && (!c || !c[0]) && y && y[0]) {
            uint64_t tlen = 0;
            char *tsv = tb_ytdlp_fallback(y, q ? q : "", t ? t : "", &tlen);
            if (tsv && tlen > 0u) {
                payload = tb_prefix_str("TSV\n", tsv, tlen, &plen);
                st = payload ? 1 : 2;
            }
            if (tsv) free(tsv);
        }

        if (st != 1) {
            const char *msg = (c && c[0])
                ? "No se pudieron cargar más resultados."
                : "No se pudo buscar en YouTube (sin conexión o yt-dlp no disponible).";
            payload = _strdup(msg);
            plen = payload ? (uint64_t)strlen(payload) : 0u;
        }

        free(q); free(c); free(y); free(t);

        AcquireSRWLockExclusive(&g_srch_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_srch_gen, 0, 0) == gen) {
            free(g_srch_buf);
            g_srch_buf = payload;
            g_srch_len = plen;
            g_srch_res_gen = gen;
            g_srch_status = st;
        } else {
            free(payload);
        }
        ReleaseSRWLockExclusive(&g_srch_lock);
    }
    return 0;
}

uint64_t tb_win_search_start(const uint8_t *query, uint64_t qlen,
                             const uint8_t *cont, uint64_t clen,
                             const uint8_t *ytdlp, uint64_t ylen,
                             const uint8_t *tmpfile, uint64_t tlen) {
    if (!g_srch_ev) g_srch_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_srch_gen);

    AcquireSRWLockExclusive(&g_srch_lock);
    free(g_srch_query); g_srch_query = tb_dup_bytes(query, qlen);
    free(g_srch_cont);  g_srch_cont  = tb_dup_bytes(cont, clen);
    free(g_srch_ytdlp); g_srch_ytdlp = tb_dup_bytes(ytdlp, ylen);
    free(g_srch_tmp);   g_srch_tmp   = tb_dup_bytes(tmpfile, tlen);
    g_srch_req_gen = gen;
    g_srch_status = 0;
    ReleaseSRWLockExclusive(&g_srch_lock);

    if (InterlockedCompareExchange(&g_srch_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_srch_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    SetEvent(g_srch_ev);
    return gen;
}

void tb_win_search_cancel(void) {
    InterlockedIncrement64(&g_srch_gen);
    AcquireSRWLockExclusive(&g_srch_lock);
    g_srch_status = 0;
    ReleaseSRWLockExclusive(&g_srch_lock);
}

int32_t tb_win_search_poll(uint64_t gen) {
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_srch_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_srch_lock);
    int32_t st = (g_srch_res_gen == gen) ? g_srch_status : 0;
    ReleaseSRWLockShared(&g_srch_lock);
    return st;
}

uint64_t tb_win_search_len(uint64_t gen) {
    AcquireSRWLockShared(&g_srch_lock);
    uint64_t n = (g_srch_res_gen == gen && g_srch_buf) ? g_srch_len : 0u;
    ReleaseSRWLockShared(&g_srch_lock);
    return n;
}

uint64_t tb_win_search_copy(uint64_t gen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_srch_lock);
    uint64_t n = 0;
    if (g_srch_res_gen == gen && g_srch_buf) {
        n = g_srch_len < cap ? g_srch_len : cap;
        memcpy(out, g_srch_buf, (size_t)n);
    }
    ReleaseSRWLockShared(&g_srch_lock);
    return n;
}

/* ---------- Async YouTube InnerTube /next (Watch related + real title) ---------- */

static SRWLOCK g_next_lock = SRWLOCK_INIT;
static HANDLE g_next_ev = NULL;
static volatile LONG g_next_started = 0;
static volatile LONG64 g_next_gen = 0;
static uint64_t g_next_req_gen = 0;
static char *g_next_vid = NULL;
static uint64_t g_next_res_gen = 0;
static int32_t g_next_status = 0;
static char *g_next_buf = NULL;
static uint64_t g_next_len = 0;

static DWORD WINAPI tb_next_thread(LPVOID param) {
    (void)param;
    uint64_t last_seen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_next_lock);
        uint64_t gen = g_next_req_gen;
        if (gen == 0u || gen == last_seen) {
            ReleaseSRWLockExclusive(&g_next_lock);
            WaitForSingleObject(g_next_ev, 250u);
            continue;
        }
        last_seen = gen;
        char *vid = g_next_vid ? _strdup(g_next_vid) : NULL;
        ReleaseSRWLockExclusive(&g_next_lock);

        uint64_t rlen = 0;
        char *json = vid ? tb_innertube_next(vid, &rlen) : NULL;
        int32_t st = (json && rlen > 16u) ? 1 : 2;
        if (st != 1 && json) { free(json); json = NULL; rlen = 0; }
        free(vid);

        AcquireSRWLockExclusive(&g_next_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_next_gen, 0, 0) == gen) {
            free(g_next_buf);
            g_next_buf = json;
            g_next_len = rlen;
            g_next_res_gen = gen;
            g_next_status = st;
        } else {
            free(json);
        }
        ReleaseSRWLockExclusive(&g_next_lock);
    }
    return 0;
}

uint64_t tb_win_next_start(const uint8_t *vid, uint64_t vlen) {
    if (!g_next_ev) g_next_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_next_gen);

    AcquireSRWLockExclusive(&g_next_lock);
    free(g_next_vid); g_next_vid = tb_dup_bytes(vid, vlen);
    g_next_req_gen = gen;
    g_next_status = 0;
    ReleaseSRWLockExclusive(&g_next_lock);

    if (InterlockedCompareExchange(&g_next_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_next_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    SetEvent(g_next_ev);
    return gen;
}

int32_t tb_win_next_poll(uint64_t gen) {
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_next_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_next_lock);
    int32_t st = (g_next_res_gen == gen) ? g_next_status : 0;
    ReleaseSRWLockShared(&g_next_lock);
    return st;
}

uint64_t tb_win_next_len(uint64_t gen) {
    AcquireSRWLockShared(&g_next_lock);
    uint64_t n = (g_next_res_gen == gen && g_next_buf) ? g_next_len : 0u;
    ReleaseSRWLockShared(&g_next_lock);
    return n;
}

uint64_t tb_win_next_copy(uint64_t gen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_next_lock);
    uint64_t n = 0;
    if (g_next_res_gen == gen && g_next_buf) {
        n = g_next_len < cap ? g_next_len : cap;
        memcpy(out, g_next_buf, (size_t)n);
    }
    ReleaseSRWLockShared(&g_next_lock);
    return n;
}

/* ---------- Async YouTube suggestions feed (mode 0 = /next, mode 1 = /search) ---------- */

static SRWLOCK g_sug_lock = SRWLOCK_INIT;
static HANDLE g_sug_ev = NULL;
static volatile LONG g_sug_started = 0;
static volatile LONG64 g_sug_gen = 0;
static uint64_t g_sug_req_gen = 0;
static int32_t g_sug_mode = 1;
static char *g_sug_arg = NULL;
static uint64_t g_sug_res_gen = 0;
static int32_t g_sug_status = 0;
static char *g_sug_buf = NULL;
static uint64_t g_sug_len = 0;

static DWORD WINAPI tb_sug_thread(LPVOID param) {
    (void)param;
    uint64_t last_seen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_sug_lock);
        uint64_t gen = g_sug_req_gen;
        if (gen == 0u || gen == last_seen) {
            ReleaseSRWLockExclusive(&g_sug_lock);
            WaitForSingleObject(g_sug_ev, 250u);
            continue;
        }
        last_seen = gen;
        int32_t mode = g_sug_mode;
        char *arg = g_sug_arg ? _strdup(g_sug_arg) : NULL;
        ReleaseSRWLockExclusive(&g_sug_lock);

        int32_t st = 2;
        char *payload = NULL;
        uint64_t plen = 0;
        uint64_t rlen = 0;
        char *json = NULL;
        if (arg && arg[0]) {
            if (mode == 0) {
                json = tb_innertube_next(arg, &rlen);
                if (json && rlen > 16u) {
                    payload = tb_prefix_str("NEXT\n", json, rlen, &plen);
                    st = payload ? 1 : 2;
                }
            } else {
                json = tb_innertube_search(arg, "", &rlen);
                if (json && strstr(json, "\"videoRenderer\"")) {
                    payload = tb_prefix_str("SEARCH\n", json, rlen, &plen);
                    st = payload ? 1 : 2;
                }
            }
        }
        if (json) free(json);
        free(arg);

        AcquireSRWLockExclusive(&g_sug_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_sug_gen, 0, 0) == gen) {
            free(g_sug_buf);
            g_sug_buf = payload;
            g_sug_len = plen;
            g_sug_res_gen = gen;
            g_sug_status = st;
        } else {
            free(payload);
        }
        ReleaseSRWLockExclusive(&g_sug_lock);
    }
    return 0;
}

uint64_t tb_win_suggest_start(int32_t mode, const uint8_t *arg, uint64_t alen) {
    if (!g_sug_ev) g_sug_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_sug_gen);

    AcquireSRWLockExclusive(&g_sug_lock);
    g_sug_mode = mode;
    free(g_sug_arg); g_sug_arg = tb_dup_bytes(arg, alen);
    g_sug_req_gen = gen;
    g_sug_status = 0;
    ReleaseSRWLockExclusive(&g_sug_lock);

    if (InterlockedCompareExchange(&g_sug_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_sug_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    SetEvent(g_sug_ev);
    return gen;
}

int32_t tb_win_suggest_poll(uint64_t gen) {
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_sug_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_sug_lock);
    int32_t st = (g_sug_res_gen == gen) ? g_sug_status : 0;
    ReleaseSRWLockShared(&g_sug_lock);
    return st;
}

uint64_t tb_win_suggest_len(uint64_t gen) {
    AcquireSRWLockShared(&g_sug_lock);
    uint64_t n = (g_sug_res_gen == gen && g_sug_buf) ? g_sug_len : 0u;
    ReleaseSRWLockShared(&g_sug_lock);
    return n;
}

uint64_t tb_win_suggest_copy(uint64_t gen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_sug_lock);
    uint64_t n = 0;
    if (g_sug_res_gen == gen && g_sug_buf) {
        n = g_sug_len < cap ? g_sug_len : cap;
        memcpy(out, g_sug_buf, (size_t)n);
    }
    ReleaseSRWLockShared(&g_sug_lock);
    return n;
}

/* ---------- 4-worker WinHTTP thumbnail pool + atomic write + prune ---------- */

#define TB_THUMB_CAP 128
#define TB_THUMB_WORKERS 4

typedef struct {
    uint64_t gen;
    wchar_t dir[512];
    char id[32];
} TbThumbTask;

static SRWLOCK g_th_lock = SRWLOCK_INIT;
static HANDLE g_th_sem = NULL;
static volatile LONG g_th_started = 0;
static volatile LONG64 g_th_gen = 1;
static volatile LONG64 g_th_ready_seq = 0;
static volatile LONG g_th_inflight = 0;
static TbThumbTask g_th_q[TB_THUMB_CAP];
static int g_th_head = 0, g_th_tail = 0, g_th_count = 0;

static void tb_download_one_thumb(const TbThumbTask *task) {
    if ((uint64_t)InterlockedCompareExchange64(&g_th_gen, 0, 0) != task->gen) return;
    wchar_t final_path[640], tmp_path[640], wid[48], path_url[96];
    tb_widen((const uint8_t *)task->id, strlen(task->id), wid, 48);
    _snwprintf(final_path, 639, L"%ls\\%ls.jpg", task->dir, wid);
    final_path[639] = 0;
    if (GetFileAttributesW(final_path) != INVALID_FILE_ATTRIBUTES) {
        InterlockedIncrement64(&g_th_ready_seq);
        return;
    }
    HINTERNET ses = tb_http_session();
    if (!ses) return;
    HINTERNET conn = WinHttpConnect(ses, L"i.ytimg.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) return;
    _snwprintf(path_url, 95, L"/vi/%ls/mqdefault.jpg", wid);
    path_url[95] = 0;
    HINTERNET req = WinHttpOpenRequest(
        conn, L"GET", path_url, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); return; }
    WinHttpSetTimeouts(req, 5000, 5000, 5000, 8000);

    BOOL ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    DWORD status = 0, ssz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    }
    if (ok && status == 200u) {
        uint64_t blen = 0;
        char *img = tb_http_read_all(req, 512u * 1024u, &blen);
        if (img && blen > 128u && (uint64_t)InterlockedCompareExchange64(&g_th_gen, 0, 0) == task->gen) {
            _snwprintf(tmp_path, 639, L"%ls\\%ls.jpg.%lu.tmp", task->dir, wid, (unsigned long)GetCurrentThreadId());
            tmp_path[639] = 0;
            HANDLE f = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                BOOL wok = WriteFile(f, img, (DWORD)blen, &wr, NULL);
                CloseHandle(f);
                if (wok && wr == (DWORD)blen) {
                    MoveFileExW(tmp_path, final_path, MOVEFILE_REPLACE_EXISTING);
                    InterlockedIncrement64(&g_th_ready_seq);
                } else {
                    DeleteFileW(tmp_path);
                }
            }
        }
        if (img) free(img);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
}

static DWORD WINAPI tb_thumb_worker(LPVOID param) {
    (void)param;
    for (;;) {
        WaitForSingleObject(g_th_sem, INFINITE);
        TbThumbTask task;
        int has = 0;
        AcquireSRWLockExclusive(&g_th_lock);
        if (g_th_count > 0) {
            task = g_th_q[g_th_head];
            g_th_head = (g_th_head + 1) % TB_THUMB_CAP;
            g_th_count--;
            has = 1;
        }
        ReleaseSRWLockExclusive(&g_th_lock);
        if (has) {
            tb_download_one_thumb(&task);
            InterlockedDecrement(&g_th_inflight);
        }
    }
    return 0;
}

static void tb_thumb_ensure(void) {
    if (InterlockedCompareExchange(&g_th_started, 1, 0) == 0) {
        g_th_sem = CreateSemaphoreW(NULL, 0, 4096, NULL);
        for (int i = 0; i < TB_THUMB_WORKERS; i++) {
            HANDLE t = CreateThread(NULL, 0, tb_thumb_worker, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
}

void tb_win_thumb_clear(void) {
    InterlockedIncrement64(&g_th_gen);
    AcquireSRWLockExclusive(&g_th_lock);
    InterlockedAdd(&g_th_inflight, -g_th_count);
    if (InterlockedCompareExchange(&g_th_inflight, 0, 0) < 0) InterlockedExchange(&g_th_inflight, 0);
    g_th_head = 0;
    g_th_tail = 0;
    g_th_count = 0;
    ReleaseSRWLockExclusive(&g_th_lock);
}

void tb_win_thumb_queue(const uint8_t *dir, uint64_t dlen, const uint8_t *id, uint64_t ilen) {
    if (!dir || dlen == 0u || !id || ilen == 0u || ilen >= 31u) return;
    tb_thumb_ensure();
    TbThumbTask task;
    ZeroMemory(&task, sizeof(task));
    task.gen = (uint64_t)InterlockedCompareExchange64(&g_th_gen, 0, 0);
    tb_widen(dir, dlen, task.dir, 512);
    CreateDirectoryW(task.dir, NULL);
    memcpy(task.id, id, (size_t)ilen);
    task.id[ilen] = 0;

    AcquireSRWLockExclusive(&g_th_lock);
    if (g_th_count < TB_THUMB_CAP) {
        g_th_q[g_th_tail] = task;
        g_th_tail = (g_th_tail + 1) % TB_THUMB_CAP;
        g_th_count++;
        InterlockedIncrement(&g_th_inflight);
        ReleaseSRWLockExclusive(&g_th_lock);
        ReleaseSemaphore(g_th_sem, 1, NULL);
    } else {
        ReleaseSRWLockExclusive(&g_th_lock);
    }
}

uint64_t tb_win_thumb_ready_seq(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_th_ready_seq, 0, 0);
}

int32_t tb_win_thumb_inflight(void) {
    LONG v = InterlockedCompareExchange(&g_th_inflight, 0, 0);
    return v > 0 ? (int32_t)v : 0;
}

typedef struct {
    wchar_t dir[512];
    uint32_t max_files;
} TbPruneArgs;

typedef struct {
    wchar_t name[MAX_PATH];
    ULARGE_INTEGER mtime;
} TbFileEntry;

static int tb_cmp_file(const void *a, const void *b) {
    const TbFileEntry *fa = (const TbFileEntry *)a;
    const TbFileEntry *fb = (const TbFileEntry *)b;
    if (fa->mtime.QuadPart < fb->mtime.QuadPart) return -1;
    if (fa->mtime.QuadPart > fb->mtime.QuadPart) return 1;
    return 0;
}

static DWORD WINAPI tb_prune_thread(LPVOID param) {
    TbPruneArgs *args = (TbPruneArgs *)param;
    wchar_t pat[640], full[768];
    _snwprintf(pat, 639, L"%ls\\*", args->dir);
    pat[639] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { free(args); return 0; }
    size_t cap = 128, n = 0;
    TbFileEntry *list = (TbFileEntry *)malloc(cap * sizeof(TbFileEntry));
    if (!list) { FindClose(h); free(args); return 0; }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        size_t nl = wcslen(fd.cFileName);
        if (nl > 4 && _wcsicmp(fd.cFileName + nl - 4, L".tmp") == 0) {
            _snwprintf(full, 767, L"%ls\\%ls", args->dir, fd.cFileName);
            full[767] = 0;
            DeleteFileW(full);
            continue;
        }
        if (nl > 4 && _wcsicmp(fd.cFileName + nl - 4, L".jpg") == 0) {
            if (n == cap) {
                size_t nc = cap * 2u;
                TbFileEntry *nlst = (TbFileEntry *)realloc(list, nc * sizeof(TbFileEntry));
                if (!nlst) break;
                list = nlst;
                cap = nc;
            }
            wcscpy_s(list[n].name, MAX_PATH, fd.cFileName);
            list[n].mtime.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            list[n].mtime.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            n++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (n > (size_t)args->max_files) {
        qsort(list, n, sizeof(TbFileEntry), tb_cmp_file);
        size_t to_del = n - (size_t)args->max_files;
        for (size_t i = 0; i < to_del; i++) {
            _snwprintf(full, 767, L"%ls\\%ls", args->dir, list[i].name);
            full[767] = 0;
            DeleteFileW(full);
        }
    }
    free(list);
    free(args);
    return 0;
}

void tb_win_thumb_prune(const uint8_t *dir, uint64_t dlen, uint32_t max_files) {
    if (!dir || dlen == 0u) return;
    TbPruneArgs *args = (TbPruneArgs *)malloc(sizeof(TbPruneArgs));
    if (!args) return;
    tb_widen(dir, dlen, args->dir, 512);
    args->max_files = max_files;
    HANDLE t = CreateThread(NULL, 0, tb_prune_thread, args, 0, NULL);
    if (t) CloseHandle(t);
    else free(args);
}

/* ---------- Main window lookup, custom Tubo icon, video HWND & fullscreen ---------- */

static HWND g_tb_main_hwnd = NULL;
static HWND g_tb_video_hwnd = NULL;
static int g_tb_icon_set = 0;
static int g_tb_last_vis = -1;
static int g_tb_last_x = -99999, g_tb_last_y = -99999, g_tb_last_w = -1, g_tb_last_h = -1;
static int g_tb_fullscreen = 0;
static LONG_PTR g_tb_saved_style = 0;
static LONG_PTR g_tb_saved_exstyle = 0;
static WINDOWPLACEMENT g_tb_saved_wp;
static HBRUSH g_tb_black_brush = NULL;

static BOOL CALLBACK tb_enum_main(HWND h, LPARAM lp) {
    (void)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    wchar_t cls[64];
    cls[0] = 0;
    GetClassNameW(h, cls, 64);
    if (wcscmp(cls, L"BloodUiWindowClass") == 0) {
        g_tb_main_hwnd = h;
        return FALSE;
    }
    return TRUE;
}

static HWND tb_main_window(void) {
    if (g_tb_main_hwnd && IsWindow(g_tb_main_hwnd)) return g_tb_main_hwnd;
    g_tb_main_hwnd = NULL;
    EnumWindows(tb_enum_main, 0);
    return g_tb_main_hwnd;
}

static UINT tb_dpi_of(HWND h) {
    typedef UINT (WINAPI *TbGetDpi)(HWND);
    static TbGetDpi f = NULL;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        f = (TbGetDpi)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    }
    if (!f || !h) return 96u;
    UINT d = f(h);
    return d >= 48u ? d : 96u;
}

// Crisp YouTube-style rounded red pill (#ff0033) with centered white play triangle.
static HICON tb_make_logo_icon(int size) {
    BITMAPV5HEADER bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bV5Size = (DWORD)sizeof(BITMAPV5HEADER);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;
    void *bits = NULL;
    HDC dc = GetDC(NULL);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color || !bits) return NULL;
    uint8_t *px = (uint8_t *)bits;
    float s = (float)size;
    float cx = s * 0.5f;
    float cy = s * 0.5f;
    float hw = s * 0.46f;
    float hh = s * 0.34f;
    float rad = s * 0.16f;
    // Play triangle vertices inside pill
    float tx0 = cx - s * 0.13f;
    float tx1 = cx + s * 0.18f;
    float ty0 = cy - s * 0.17f;
    float ty1 = cy + s * 0.17f;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            float fx = (float)x + 0.5f;
            float fy = (float)y + 0.5f;
            float ax = (fx > cx ? fx - cx : cx - fx) - (hw - rad);
            float ay = (fy > cy ? fy - cy : cy - fy) - (hh - rad);
            float qx = ax > 0.0f ? ax : 0.0f;
            float qy = ay > 0.0f ? ay : 0.0f;
            float dist2 = qx * qx + qy * qy;
            uint8_t *o = px + ((size_t)y * (size_t)size + (size_t)x) * 4u;
            if (dist2 <= rad * rad) {
                // Inside triangle test
                int in_tri = 0;
                if (fx >= tx0 && fx <= tx1) {
                    float t = (fx - tx0) / (tx1 - tx0);
                    float half = (ty1 - ty0) * 0.5f * (1.0f - t);
                    if (fy >= cy - half && fy <= cy + half) in_tri = 1;
                }
                if (in_tri) {
                    o[0] = 0xFFu; o[1] = 0xFFu; o[2] = 0xFFu; o[3] = 0xFFu;
                } else {
                    o[0] = 0x33u; o[1] = 0x00u; o[2] = 0xFFu; o[3] = 0xFFu;
                }
            } else {
                o[0] = 0u; o[1] = 0u; o[2] = 0u; o[3] = 0u;
            }
        }
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, NULL);
    ICONINFO ii;
    ZeroMemory(&ii, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON ic = CreateIconIndirect(&ii);
    DeleteObject(color);
    if (mask) DeleteObject(mask);
    return ic;
}

int32_t tb_win_init_window(void) {
    HWND h = tb_main_window();
    if (!h) return 0;
    if (!g_tb_icon_set) {
        g_tb_icon_set = 1;
        HICON big = tb_make_logo_icon(32);
        HICON sml = tb_make_logo_icon(16);
        if (big) SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)big);
        if (sml) SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)sml);
    }
    return 1;
}

static LRESULT CALLBACK tb_video_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    if (msg == WM_ERASEBKGND) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (!g_tb_black_brush) g_tb_black_brush = CreateSolidBrush(RGB(0, 0, 0));
        FillRect((HDC)wp, &rc, g_tb_black_brush);
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

uint64_t tb_win_video_ensure(void) {
    HWND main_h = tb_main_window();
    if (!main_h) return 0uLL;
    if (g_tb_video_hwnd && IsWindow(g_tb_video_hwnd)) {
        return (uint64_t)(uintptr_t)g_tb_video_hwnd;
    }
    HINSTANCE hi = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = (UINT)sizeof(wc);
    wc.lpfnWndProc = tb_video_wndproc;
    wc.hInstance = hi;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"TuboVideoHostClass";
    RegisterClassExW(&wc);
    HWND vh = CreateWindowExW(
        WS_EX_NOPARENTNOTIFY,
        L"TuboVideoHostClass",
        L"",
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 1, 1,
        main_h,
        NULL,
        hi,
        NULL);
    if (!vh) return 0uLL;
    g_tb_video_hwnd = vh;
    g_tb_last_vis = -1;
    return (uint64_t)(uintptr_t)vh;
}

// Logical client size of main window in points (96 dpi units).
int32_t tb_win_logical_size(float *out, uint64_t cap) {
    if (!out || cap < 2u) return 0;
    HWND h = tb_main_window();
    if (!h) return 0;
    RECT cr;
    if (!GetClientRect(h, &cr)) return 0;
    UINT dpi = tb_dpi_of(h);
    double k = 96.0 / (double)dpi;
    out[0] = (float)((double)(cr.right - cr.left) * k);
    out[1] = (float)((double)(cr.bottom - cr.top) * k);
    return 2;
}

void tb_win_video_set_rect(int32_t visible, float x_pt, float y_pt, float w_pt, float h_pt, float win_w_pt, float win_h_pt) {
    (void)win_w_pt;
    (void)win_h_pt;
    if (!g_tb_video_hwnd || !IsWindow(g_tb_video_hwnd)) return;
    HWND main_h = tb_main_window();
    if (!main_h) return;
    if (!visible) {
        if (g_tb_last_vis != 0) {
            ShowWindow(g_tb_video_hwnd, SW_HIDE);
            g_tb_last_vis = 0;
        }
        return;
    }
    UINT dpi = tb_dpi_of(main_h);
    double scale = (double)dpi / 96.0;
    int px = (int)((double)x_pt * scale + 0.5);
    int py = (int)((double)y_pt * scale + 0.5);
    int pw = (int)((double)w_pt * scale + 0.5);
    int ph = (int)((double)h_pt * scale + 0.5);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (g_tb_last_vis == 1 && px == g_tb_last_x && py == g_tb_last_y && pw == g_tb_last_w && ph == g_tb_last_h) {
        return;
    }
    g_tb_last_vis = 1;
    g_tb_last_x = px;
    g_tb_last_y = py;
    g_tb_last_w = pw;
    g_tb_last_h = ph;
    SetWindowPos(g_tb_video_hwnd, HWND_BOTTOM, px, py, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void tb_win_set_fullscreen(int32_t on) {
    HWND h = tb_main_window();
    if (!h) return;
    if (on && !g_tb_fullscreen) {
        g_tb_saved_wp.length = (UINT)sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(h, &g_tb_saved_wp);
        g_tb_saved_style = GetWindowLongPtrW(h, GWL_STYLE);
        g_tb_saved_exstyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi;
        mi.cbSize = (DWORD)sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            SetWindowLongPtrW(h, GWL_STYLE, g_tb_saved_style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW);
            SetWindowPos(
                h, HWND_TOP,
                mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_tb_fullscreen = 1;
        }
    } else if (!on && g_tb_fullscreen) {
        SetWindowLongPtrW(h, GWL_STYLE, g_tb_saved_style);
        SetWindowPlacement(h, &g_tb_saved_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_tb_fullscreen = 0;
    }
}
