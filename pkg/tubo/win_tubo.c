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
#include <shlobj.h>
#include <shellapi.h>
#include <tlhelp32.h>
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

typedef struct {
    wchar_t pipe[128];
    uint32_t pid;
} TbStopArgs;

static DWORD WINAPI tb_stop_thread(LPVOID param) {
    TbStopArgs *args = (TbStopArgs *)param;
    if (!args) return 0;
    if (args->pipe[0] != 0) {
        wchar_t wpath[160];
        _snwprintf(wpath, 159u, L"\\\\.\\pipe\\%ls", args->pipe);
        wpath[159] = 0;
        HANDLE hp = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (hp == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(wpath, 80u);
            hp = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        }
        if (hp != INVALID_HANDLE_VALUE) {
            static const char QUIT_CMD[] = "{\"command\":[\"quit\"]}\n";
            DWORD wr = 0;
            WriteFile(hp, QUIT_CMD, (DWORD)(sizeof(QUIT_CMD) - 1u), &wr, NULL);
            CloseHandle(hp);
        }
    }
    HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)args->pid);
    if (h) {
        if (WaitForSingleObject(h, 250u) == WAIT_TIMEOUT) {
            TerminateProcess(h, 0u);
            WaitForSingleObject(h, 300u);
        }
        CloseHandle(h);
    }
    free(args);
    return 0;
}

void tb_win_proc_stop_async(const uint8_t *pipe, uint64_t plen, uint32_t pid) {
    if (pid == 0u) return;
    TbStopArgs *args = (TbStopArgs *)malloc(sizeof(TbStopArgs));
    if (!args) {
        tb_win_proc_kill(pid);
        return;
    }
    args->pipe[0] = 0;
    args->pid = pid;
    if (pipe && plen > 0u) {
        tb_widen(pipe, plen, args->pipe, 128);
    }
    HANDLE t = CreateThread(NULL, 0, tb_stop_thread, args, 0, NULL);
    if (t) {
        CloseHandle(t);
    } else {
        free(args);
        tb_win_proc_kill(pid);
    }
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
static SRWLOCK g_ipc_io_lock = SRWLOCK_INIT;
static HANDLE g_ipc_wake = NULL;
static volatile LONG g_ipc_started = 0;
static volatile LONG64 g_ipc_gen = 0;
static wchar_t g_ipc_pipe[128] = L"";
static uint32_t g_ipc_pid = 0;
// [connected, paused, time_ms, duration_ms, volume_pct, muted, eof]
static int64_t g_ipc_state[7] = { 0, 0, 0, 0, 100, 0, 0 };

#define TB_IPC_TX_CAP 64

typedef struct {
    wchar_t pipe[128];
    char *payload;
    size_t len;
} TbIpcTxItem;

static SRWLOCK g_ipc_tx_lock = SRWLOCK_INIT;
static HANDLE g_ipc_tx_ev = NULL;
static volatile LONG g_ipc_tx_started = 0;
static TbIpcTxItem g_ipc_tx_q[TB_IPC_TX_CAP];
static int g_ipc_tx_head = 0;
static int g_ipc_tx_tail = 0;
static int g_ipc_tx_count = 0;

static void tb_ipc_pipe_path(const wchar_t *name, wchar_t *out, int cap) {
    _snwprintf(out, (size_t)cap - 1u, L"\\\\.\\pipe\\%ls", name);
    out[cap - 1] = 0;
}

static DWORD WINAPI tb_ipc_tx_thread(LPVOID param) {
    (void)param;
    for (;;) {
        TbIpcTxItem item;
        item.pipe[0] = 0;
        item.payload = NULL;
        item.len = 0u;

        AcquireSRWLockExclusive(&g_ipc_tx_lock);
        if (g_ipc_tx_count > 0) {
            item = g_ipc_tx_q[g_ipc_tx_head];
            g_ipc_tx_q[g_ipc_tx_head].payload = NULL;
            g_ipc_tx_q[g_ipc_tx_head].len = 0u;
            g_ipc_tx_head = (g_ipc_tx_head + 1) % TB_IPC_TX_CAP;
            g_ipc_tx_count--;
        }
        ReleaseSRWLockExclusive(&g_ipc_tx_lock);

        if (!item.payload) {
            WaitForSingleObject(g_ipc_tx_ev, 250u);
            continue;
        }

        wchar_t wpath[160];
        tb_ipc_pipe_path(item.pipe, wpath, 160);
        AcquireSRWLockExclusive(&g_ipc_io_lock);
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < 3; attempt++) {
            h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (h != INVALID_HANDLE_VALUE) break;
            if (GetLastError() == ERROR_PIPE_BUSY) {
                WaitNamedPipeW(wpath, 150u);
            } else {
                break;
            }
        }
        if (h != INVALID_HANDLE_VALUE) {
            DWORD wr = 0;
            WriteFile(h, item.payload, (DWORD)item.len, &wr, NULL);
            CloseHandle(h);
        }
        ReleaseSRWLockExclusive(&g_ipc_io_lock);
        free(item.payload);
        InterlockedIncrement64(&g_ipc_gen);
        if (g_ipc_wake) SetEvent(g_ipc_wake);
    }
    return 0;
}

int32_t tb_win_ipc_send(const uint8_t *pipe, uint64_t plen, const uint8_t *line, uint64_t llen) {
    if (!pipe || plen == 0u || !line || llen == 0u) return 0;
    size_t total = (size_t)llen + 1u;
    char *buf = (char *)malloc(total);
    if (!buf) return 0;
    memcpy(buf, line, (size_t)llen);
    buf[llen] = '\n';

    if (!g_ipc_tx_ev) {
        g_ipc_tx_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    }

    AcquireSRWLockExclusive(&g_ipc_tx_lock);
    if (g_ipc_tx_count >= TB_IPC_TX_CAP) {
        if (g_ipc_tx_q[g_ipc_tx_head].payload) {
            free(g_ipc_tx_q[g_ipc_tx_head].payload);
            g_ipc_tx_q[g_ipc_tx_head].payload = NULL;
        }
        g_ipc_tx_head = (g_ipc_tx_head + 1) % TB_IPC_TX_CAP;
        g_ipc_tx_count--;
    }
    TbIpcTxItem *slot = &g_ipc_tx_q[g_ipc_tx_tail];
    tb_widen(pipe, plen, slot->pipe, 128);
    slot->payload = buf;
    slot->len = total;
    g_ipc_tx_tail = (g_ipc_tx_tail + 1) % TB_IPC_TX_CAP;
    g_ipc_tx_count++;
    ReleaseSRWLockExclusive(&g_ipc_tx_lock);

    if (InterlockedCompareExchange(&g_ipc_tx_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_ipc_tx_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    InterlockedIncrement64(&g_ipc_gen);
    if (g_ipc_tx_ev) SetEvent(g_ipc_tx_ev);
    return 1;
}

void tb_win_ipc_reset(int64_t start_ms) {
    InterlockedIncrement64(&g_ipc_gen);
    AcquireSRWLockExclusive(&g_ipc_lock);
    g_ipc_state[1] = 0;
    g_ipc_state[2] = start_ms > 0 ? start_ms : 0;
    g_ipc_state[3] = 0;
    g_ipc_state[6] = 0;
    ReleaseSRWLockExclusive(&g_ipc_lock);
    if (g_ipc_wake) SetEvent(g_ipc_wake);
}

static int tb_parse_ipc_line(const char *line, int64_t *st) {
    const char *rp = strstr(line, "\"request_id\":");
    if (!rp) return 0;
    int rid = atoi(rp + 13);
    if (rid < 1 || rid > 6) return 0;
    const char *dp = strstr(line, "\"data\":");
    if (!dp) {
        if (rid == 6) st[6] = 0;
        return 1;
    }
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
    } else if (rid == 6) { // eof-reached
        if (strncmp(dp, "true", 4) == 0) st[6] = 1;
        else if (strncmp(dp, "false", 5) == 0) st[6] = 0;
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
        "{\"command\":[\"get_property\",\"mute\"],\"request_id\":5}\n"
        "{\"command\":[\"get_property\",\"eof-reached\"],\"request_id\":6}\n";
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
                g_ipc_state[6] = 0;
            }
            ReleaseSRWLockExclusive(&g_ipc_lock);
            continue;
        }

        uint64_t snap_gen = (uint64_t)InterlockedCompareExchange64(&g_ipc_gen, 0, 0);
        wchar_t wpath[160];
        tb_ipc_pipe_path(wname, wpath, 160);
        AcquireSRWLockExclusive(&g_ipc_io_lock);
        HANDLE h = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            ReleaseSRWLockExclusive(&g_ipc_io_lock);
            WaitForSingleObject(g_ipc_wake, 250u);
            continue;
        }

        int64_t next[7];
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
            while (GetTickCount64() < deadline && got_count < 6) {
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
                // Count only complete newline-terminated lines carrying request_id.
                int c = 0;
                char *scan = buf;
                while (scan && *scan) {
                    char *nl = strchr(scan, '\n');
                    if (!nl) break;
                    char saved = *nl;
                    *nl = 0;
                    if (strstr(scan, "\"request_id\":") != NULL) c++;
                    *nl = saved;
                    scan = nl + 1;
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
            CloseHandle(h);
            ReleaseSRWLockExclusive(&g_ipc_io_lock);
            AcquireSRWLockExclusive(&g_ipc_lock);
            if (g_ipc_pid == pid && (uint64_t)InterlockedCompareExchange64(&g_ipc_gen, 0, 0) == snap_gen) {
                memcpy(g_ipc_state, next, sizeof(next));
            }
            ReleaseSRWLockExclusive(&g_ipc_lock);
        } else {
            CloseHandle(h);
            ReleaseSRWLockExclusive(&g_ipc_io_lock);
        }
        WaitForSingleObject(g_ipc_wake, 350u);
    }
    return 0;
}

void tb_win_ipc_watch(const uint8_t *pipe, uint64_t plen, uint32_t pid) {
    if (!g_ipc_wake) {
        g_ipc_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    InterlockedIncrement64(&g_ipc_gen);
    AcquireSRWLockExclusive(&g_ipc_lock);
    if (pid == 0u || !pipe || plen == 0u) {
        g_ipc_pid = 0;
        g_ipc_pipe[0] = 0;
        g_ipc_state[0] = 0;
        g_ipc_state[1] = 0;
        g_ipc_state[2] = 0;
        g_ipc_state[3] = 0;
        g_ipc_state[5] = 0;
        g_ipc_state[6] = 0;
    } else {
        tb_widen(pipe, plen, g_ipc_pipe, 128);
        g_ipc_pid = pid;
        g_ipc_state[0] = 0;
        g_ipc_state[1] = 0;
        g_ipc_state[2] = 0;
        g_ipc_state[3] = 0;
        g_ipc_state[5] = 0;
        g_ipc_state[6] = 0;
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
    int count = cap >= 7u ? 7 : 6;
    AcquireSRWLockShared(&g_ipc_lock);
    for (int i = 0; i < count; i++) out[i] = g_ipc_state[i];
    ReleaseSRWLockShared(&g_ipc_lock);
    return count;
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

/* ---------- Async YouTube Storyboard spec fetcher ---------- */

static SRWLOCK g_sb_lock = SRWLOCK_INIT;
static HANDLE g_sb_ev = NULL;
static volatile LONG g_sb_started = 0;
static volatile LONG64 g_sb_gen = 0;
static uint64_t g_sb_req_gen = 0;
static char *g_sb_vid = NULL;
static uint64_t g_sb_res_gen = 0;
static int32_t g_sb_status = 0;
static char *g_sb_buf = NULL;
static uint64_t g_sb_len = 0;

static char *tb_extract_storyboard_spec(const char *html, uint64_t *out_len) {
    if (!html) return NULL;
    const char *key = "\"playerStoryboardSpecRenderer\":{\"spec\":\"";
    const char *p = strstr(html, key);
    if (!p) return NULL;
    p += strlen(key);
    size_t cap = 512u, len = 0u;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    while (*p && *p != '"') {
        char ch = *p++;
        if (ch == '\\' && *p) {
            char nx = *p++;
            if (nx == '/') ch = '/';
            else if (nx == '\\') ch = '\\';
            else if (nx == '"') ch = '"';
            else if (nx == 'u' && strncmp(p, "0026", 4) == 0) { ch = '&'; p += 4; }
            else if (nx == 'u' && strncmp(p, "002f", 4) == 0) { ch = '/'; p += 4; }
            else if (nx == 'u' && strncmp(p, "002F", 4) == 0) { ch = '/'; p += 4; }
            else if (nx == 'u' && strncmp(p, "003d", 4) == 0) { ch = '='; p += 4; }
            else if (nx == 'u' && strncmp(p, "003D", 4) == 0) { ch = '='; p += 4; }
            else { ch = nx; }
        }
        if (len + 2u >= cap) {
            cap *= 2u;
            char *nb = (char *)realloc(out, cap);
            if (!nb) { free(out); return NULL; }
            out = nb;
        }
        out[len++] = ch;
    }
    out[len] = 0;
    if (len < 12u) { free(out); return NULL; }
    if (out_len) *out_len = (uint64_t)len;
    return out;
}

static char *tb_fetch_sb_spec(const char *vid, uint64_t *out_len) {
    if (!vid || !vid[0]) return NULL;
    HINTERNET ses = tb_http_session();
    if (!ses) return NULL;
    HINTERNET conn = WinHttpConnect(ses, L"www.youtube.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!conn) return NULL;
    wchar_t wvid[48], path[128];
    tb_widen((const uint8_t *)vid, strlen(vid), wvid, 48);
    _snwprintf(path, 127, L"/watch?v=%ls&hl=es", wvid);
    path[127] = 0;
    HINTERNET req = WinHttpOpenRequest(
        conn, L"GET", path, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(conn); return NULL; }
    WinHttpSetTimeouts(req, 6000, 6000, 6000, 10000);
    const wchar_t *hdrs = L"Accept-Encoding: gzip, deflate\r\nAccept-Language: es-AR,es;q=0.9,en;q=0.8\r\n";
    BOOL ok = WinHttpSendRequest(req, hdrs, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    DWORD status = 0, ssz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    }
    char *spec = NULL;
    if (ok && status == 200u) {
        uint64_t hlen = 0;
        char *html = tb_http_read_all(req, 2u * 1024u * 1024u, &hlen);
        if (html) {
            spec = tb_extract_storyboard_spec(html, out_len);
            free(html);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return spec;
}

static DWORD WINAPI tb_sb_thread(LPVOID param) {
    (void)param;
    uint64_t last_seen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_sb_lock);
        uint64_t gen = g_sb_req_gen;
        if (gen == 0u || gen == last_seen) {
            ReleaseSRWLockExclusive(&g_sb_lock);
            WaitForSingleObject(g_sb_ev, 250u);
            continue;
        }
        last_seen = gen;
        char *vid = g_sb_vid ? _strdup(g_sb_vid) : NULL;
        ReleaseSRWLockExclusive(&g_sb_lock);

        uint64_t slen = 0;
        char *spec = vid ? tb_fetch_sb_spec(vid, &slen) : NULL;
        int32_t st = (spec && slen > 0u) ? 1 : 2;
        free(vid);

        AcquireSRWLockExclusive(&g_sb_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_sb_gen, 0, 0) == gen) {
            free(g_sb_buf);
            g_sb_buf = spec;
            g_sb_len = slen;
            g_sb_res_gen = gen;
            g_sb_status = st;
        } else {
            free(spec);
        }
        ReleaseSRWLockExclusive(&g_sb_lock);
    }
    return 0;
}

uint64_t tb_win_sb_start(const uint8_t *vid, uint64_t vlen) {
    if (!g_sb_ev) g_sb_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_sb_gen);

    AcquireSRWLockExclusive(&g_sb_lock);
    free(g_sb_vid); g_sb_vid = tb_dup_bytes(vid, vlen);
    g_sb_req_gen = gen;
    g_sb_status = 0;
    ReleaseSRWLockExclusive(&g_sb_lock);

    if (InterlockedCompareExchange(&g_sb_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_sb_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    SetEvent(g_sb_ev);
    return gen;
}

int32_t tb_win_sb_poll(uint64_t gen) {
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_sb_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_sb_lock);
    int32_t st = (g_sb_res_gen == gen) ? g_sb_status : 0;
    ReleaseSRWLockShared(&g_sb_lock);
    return st;
}

uint64_t tb_win_sb_len(uint64_t gen) {
    AcquireSRWLockShared(&g_sb_lock);
    uint64_t n = (g_sb_res_gen == gen && g_sb_buf) ? g_sb_len : 0u;
    ReleaseSRWLockShared(&g_sb_lock);
    return n;
}

uint64_t tb_win_sb_copy(uint64_t gen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_sb_lock);
    uint64_t n = 0;
    if (g_sb_res_gen == gen && g_sb_buf) {
        n = g_sb_len < cap ? g_sb_len : cap;
        memcpy(out, g_sb_buf, (size_t)n);
    }
    ReleaseSRWLockShared(&g_sb_lock);
    return n;
}

/* ---------- Async YouTube Storyboard JPEG sheet downloader ---------- */

static SRWLOCK g_sbs_lock = SRWLOCK_INIT;
static HANDLE g_sbs_ev = NULL;
static volatile LONG g_sbs_started = 0;
static volatile LONG64 g_sbs_gen = 0;
static uint64_t g_sbs_req_gen = 0;
static char *g_sbs_url = NULL;
static char *g_sbs_path = NULL;
static uint64_t g_sbs_res_gen = 0;
static int32_t g_sbs_status = 0;

static int tb_download_url_to_file(const char *url, const char *path) {
    if (!url || !url[0] || !path || !path[0]) return 0;
    wchar_t wpath[640], wtmp[640], wurl[2048];
    tb_widen((const uint8_t *)path, strlen(path), wpath, 640);
    if (GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) {
        return 1;
    }
    tb_widen((const uint8_t *)url, strlen(url), wurl, 2048);
    URL_COMPONENTSW uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = (DWORD)sizeof(uc);
    wchar_t host[256], upath[1792];
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = upath; uc.dwUrlPathLength = 1791;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return 0;

    HINTERNET ses = tb_http_session();
    if (!ses) return 0;
    HINTERNET conn = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!conn) return 0;
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(
        conn, L"GET", upath, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!req) { WinHttpCloseHandle(conn); return 0; }
    WinHttpSetTimeouts(req, 5000, 5000, 5000, 8000);
    BOOL ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (ok) ok = WinHttpReceiveResponse(req, NULL);
    DWORD status = 0, ssz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    }
    int saved = 0;
    if (ok && status == 200u) {
        uint64_t blen = 0;
        char *img = tb_http_read_all(req, 1024u * 1024u, &blen);
        if (img && blen > 128u) {
            // Ensure parent directory exists.
            wchar_t wdir[640];
            wcscpy_s(wdir, 640, wpath);
            wchar_t *slash = wcsrchr(wdir, L'\\');
            if (slash) { *slash = 0; CreateDirectoryW(wdir, NULL); }
            _snwprintf(wtmp, 639, L"%ls.%lu.tmp", wpath, (unsigned long)GetCurrentThreadId());
            wtmp[639] = 0;
            HANDLE f = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                BOOL wok = WriteFile(f, img, (DWORD)blen, &wr, NULL);
                CloseHandle(f);
                if (wok && wr == (DWORD)blen) {
                    MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING);
                    saved = 1;
                } else {
                    DeleteFileW(wtmp);
                }
            }
        }
        if (img) free(img);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return saved;
}

static DWORD WINAPI tb_sbs_thread(LPVOID param) {
    (void)param;
    uint64_t last_seen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&g_sbs_lock);
        uint64_t gen = g_sbs_req_gen;
        if (gen == 0u || gen == last_seen) {
            ReleaseSRWLockExclusive(&g_sbs_lock);
            WaitForSingleObject(g_sbs_ev, 250u);
            continue;
        }
        last_seen = gen;
        char *url = g_sbs_url ? _strdup(g_sbs_url) : NULL;
        char *path = g_sbs_path ? _strdup(g_sbs_path) : NULL;
        ReleaseSRWLockExclusive(&g_sbs_lock);

        int ok = tb_download_url_to_file(url, path);
        free(url);
        free(path);

        AcquireSRWLockExclusive(&g_sbs_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_sbs_gen, 0, 0) == gen) {
            g_sbs_res_gen = gen;
            g_sbs_status = ok ? 1 : 2;
        }
        ReleaseSRWLockExclusive(&g_sbs_lock);
    }
    return 0;
}

uint64_t tb_win_sb_sheet_start(const uint8_t *url, uint64_t ulen, const uint8_t *path, uint64_t plen) {
    if (!g_sbs_ev) g_sbs_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_sbs_gen);

    AcquireSRWLockExclusive(&g_sbs_lock);
    free(g_sbs_url);  g_sbs_url  = tb_dup_bytes(url, ulen);
    free(g_sbs_path); g_sbs_path = tb_dup_bytes(path, plen);
    g_sbs_req_gen = gen;
    g_sbs_status = 0;
    ReleaseSRWLockExclusive(&g_sbs_lock);

    if (InterlockedCompareExchange(&g_sbs_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, tb_sbs_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    SetEvent(g_sbs_ev);
    return gen;
}

int32_t tb_win_sb_sheet_poll(uint64_t gen) {
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_sbs_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_sbs_lock);
    int32_t st = (g_sbs_res_gen == gen) ? g_sbs_status : 0;
    ReleaseSRWLockShared(&g_sbs_lock);
    return st;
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

static int g_tb_pip = 0;
static LONG_PTR g_tb_pip_style = 0;
static LONG_PTR g_tb_pip_exstyle = 0;
static WINDOWPLACEMENT g_tb_pip_wp;

static int g_tb_lm_watch = 0;
static int g_tb_lm_theater = 0;
static int g_tb_lm_fs = 0;
static int g_tb_lm_pip = 0;
static int g_tb_lm_audio = 0;

static WNDPROC g_tb_orig_wndproc = NULL;
static int g_tb_subclassed = 0;
static int g_tb_drag_mode = 0; // 0 none, 1 resize, 2 move (PiP)
static int g_tb_drag_edge = 0;
static int g_tb_drag_moved = 0;
static ULONGLONG g_tb_pip_last_up_ms = 0;
static volatile LONG g_tb_pip_toggle_req = 0;
static POINT g_tb_drag_pt;
static RECT g_tb_drag_rc;

static void tb_apply_video_px(int vis, int px, int py, int pw, int ph) {
    if (!g_tb_video_hwnd || !IsWindow(g_tb_video_hwnd)) return;
    if (!vis) {
        if (g_tb_last_vis != 0) {
            ShowWindow(g_tb_video_hwnd, SW_HIDE);
            g_tb_last_vis = 0;
        }
        return;
    }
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
    SetWindowPos(g_tb_video_hwnd, HWND_BOTTOM, px, py, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOCOPYBITS);
}

static void tb_recalc_video_rect(HWND main_h) {
    if (!main_h || !g_tb_video_hwnd || !IsWindow(g_tb_video_hwnd)) return;
    if (!g_tb_lm_watch || g_tb_lm_audio) {
        tb_apply_video_px(0, 0, 0, 1, 1);
        return;
    }
    RECT cr;
    if (!GetClientRect(main_h, &cr)) return;
    UINT dpi = tb_dpi_of(main_h);
    double scale = (double)dpi / 96.0;
    double ww = (double)(cr.right - cr.left) / scale;
    double wh = (double)(cr.bottom - cr.top) / scale;
    if (ww < 10.0 || wh < 10.0) return;

    double vx = 0.0, vy = 0.0, vw = ww, vh = wh;
    if (g_tb_lm_pip || g_tb_pip) {
        vx = 0.0; vy = 0.0; vw = ww; vh = wh;
    } else if (g_tb_lm_fs || g_tb_fullscreen) {
        vh = wh - 50.0;
        if (vh < 120.0) vh = 120.0;
        vx = 0.0; vy = 0.0; vw = ww;
    } else {
        double margin = 20.0, header_h = 56.0, video_tab_h = 34.0, ctrl_h = 50.0, info_h = 82.0;
        int show_side = (!g_tb_lm_theater && ww >= 880.0);
        double side_w = 0.0;
        if (show_side) {
            side_w = ww * 0.31;
            if (side_w < 300.0) side_w = 300.0;
            if (side_w > 380.0) side_w = 380.0;
        }
        double gap = show_side ? 18.0 : 0.0;
        double pw = ww - margin * 2.0 - gap - side_w;
        if (pw < 320.0) pw = 320.0;
        double px = margin;
        double py = header_h + video_tab_h + 6.0;
        double max_vh = g_tb_lm_theater ? (wh - py - ctrl_h - 86.0) : (wh - py - ctrl_h - info_h - 8.0);
        if (max_vh < 200.0) max_vh = 200.0;
        double want_vh = pw * 9.0 / 16.0;
        vh = want_vh;
        if (vh < 180.0) vh = 180.0;
        if (vh > max_vh) vh = max_vh;
        vw = vh * 16.0 / 9.0;
        if (vw > pw) vw = pw;
        vx = px + (pw - vw) * 0.5;
        vy = py;
    }
    tb_apply_video_px(1, (int)(vx * scale + 0.5), (int)(vy * scale + 0.5),
                      (int)(vw * scale + 0.5), (int)(vh * scale + 0.5));
}

void tb_win_set_layout_mode(int32_t watch_open, int32_t theater, int32_t fs, int32_t pip, int32_t audio_only) {
    g_tb_lm_watch = watch_open;
    g_tb_lm_theater = theater;
    g_tb_lm_fs = fs;
    g_tb_lm_pip = pip;
    g_tb_lm_audio = audio_only;
    HWND h = tb_main_window();
    if (h) tb_recalc_video_rect(h);
}

static LRESULT CALLBACK tb_main_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_tb_pip) {
        if (msg == WM_NCCALCSIZE && wp == TRUE) {
            return 0;
        }
        if (msg == WM_NCHITTEST) {
            POINT pt;
            pt.x = (int)(short)LOWORD(lp);
            pt.y = (int)(short)HIWORD(lp);
            RECT rc;
            GetWindowRect(hwnd, &rc);
            int m = 8;
            int l = (pt.x < rc.left + m);
            int r = (pt.x >= rc.right - m);
            int t = (pt.y < rc.top + m);
            int b = (pt.y >= rc.bottom - m);
            if (t && l) return HTTOPLEFT;
            if (t && r) return HTTOPRIGHT;
            if (b && l) return HTBOTTOMLEFT;
            if (b && r) return HTBOTTOMRIGHT;
            if (l) return HTLEFT;
            if (r) return HTRIGHT;
            if (t) return HTTOP;
            if (b) return HTBOTTOM;
            return HTCLIENT;
        }
    }

    if (msg == WM_NCLBUTTONDOWN && !g_tb_fullscreen && !IsZoomed(hwnd) && wp >= HTLEFT && wp <= HTBOTTOMRIGHT) {
        g_tb_drag_mode = 1;
        g_tb_drag_edge = (int)wp;
        GetCursorPos(&g_tb_drag_pt);
        GetWindowRect(hwnd, &g_tb_drag_rc);
        SetCapture(hwnd);
        return 0;
    }

    if (g_tb_pip && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)) {
        POINT pt;
        pt.x = (int)(short)LOWORD(lp);
        pt.y = (int)(short)HIWORD(lp);
        RECT cr;
        GetClientRect(hwnd, &cr);
        UINT dpi = tb_dpi_of(hwnd);
        double scale = (double)dpi / 96.0;
        double lx = (double)pt.x / scale;
        double ly = (double)pt.y / scale;
        double ww = (double)(cr.right - cr.left) / scale;
        double wh = (double)(cr.bottom - cr.top) / scale;
        int on_top_btns = (lx >= ww - 78.0 && ly <= 44.0);
        int on_bot_bar = (ly >= wh - 46.0);
        if (!on_top_btns && !on_bot_bar) {
            if (msg == WM_LBUTTONDBLCLK) {
                InterlockedExchange(&g_tb_pip_toggle_req, 1);
                return 0;
            }
            g_tb_drag_mode = 2;
            g_tb_drag_moved = 0;
            GetCursorPos(&g_tb_drag_pt);
            GetWindowRect(hwnd, &g_tb_drag_rc);
            SetCapture(hwnd);
            return 0;
        }
    }

    if (msg == WM_MOUSEMOVE && g_tb_drag_mode != 0) {
        POINT cur;
        GetCursorPos(&cur);
        int dx = cur.x - g_tb_drag_pt.x;
        int dy = cur.y - g_tb_drag_pt.y;
        if (g_tb_drag_mode == 2) {
            if (dx > 3 || dx < -3 || dy > 3 || dy < -3) g_tb_drag_moved = 1;
            SetWindowPos(hwnd, NULL, g_tb_drag_rc.left + dx, g_tb_drag_rc.top + dy, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (g_tb_drag_mode == 1) {
            RECT nr = g_tb_drag_rc;
            int e = g_tb_drag_edge;
            int min_w = g_tb_pip ? 280 : 520;
            int min_h = g_tb_pip ? 158 : 340;
            if (e == HTLEFT || e == HTTOPLEFT || e == HTBOTTOMLEFT) {
                nr.left += dx;
                if (nr.right - nr.left < min_w) nr.left = nr.right - min_w;
            }
            if (e == HTRIGHT || e == HTTOPRIGHT || e == HTBOTTOMRIGHT) {
                nr.right += dx;
                if (nr.right - nr.left < min_w) nr.right = nr.left + min_w;
            }
            if (e == HTTOP || e == HTTOPLEFT || e == HTTOPRIGHT) {
                nr.top += dy;
                if (nr.bottom - nr.top < min_h) nr.top = nr.bottom - min_h;
            }
            if (e == HTBOTTOM || e == HTBOTTOMLEFT || e == HTBOTTOMRIGHT) {
                nr.bottom += dy;
                if (nr.bottom - nr.top < min_h) nr.bottom = nr.top + min_h;
            }
            SetWindowPos(hwnd, NULL, nr.left, nr.top, nr.right - nr.left, nr.bottom - nr.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
    }

    if ((msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) && g_tb_drag_mode != 0) {
        int was_mode = g_tb_drag_mode;
        int was_moved = g_tb_drag_moved;
        g_tb_drag_mode = 0;
        g_tb_drag_moved = 0;
        if (msg == WM_LBUTTONUP) ReleaseCapture();
        if (was_mode == 2 && msg == WM_LBUTTONUP && !was_moved) {
            ULONGLONG now = GetTickCount64();
            if (g_tb_pip_last_up_ms != 0ull && (now - g_tb_pip_last_up_ms) <= 400ull) {
                g_tb_pip_last_up_ms = 0ull;
                InterlockedExchange(&g_tb_pip_toggle_req, 1);
            } else {
                g_tb_pip_last_up_ms = now;
            }
        }
        return 0;
    }

    LRESULT res = g_tb_orig_wndproc ? CallWindowProcW(g_tb_orig_wndproc, hwnd, msg, wp, lp)
                                    : DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED) {
        tb_recalc_video_rect(hwnd);
    }
    return res;
}

int32_t tb_win_init_window(void) {
    HWND h = tb_main_window();
    if (!h) return 0;
    if (!g_tb_icon_set) {
        g_tb_icon_set = 1;
        HINSTANCE hi = GetModuleHandleW(NULL);
        int cx_big = GetSystemMetrics(SM_CXICON);
        int cy_big = GetSystemMetrics(SM_CYICON);
        int cx_sml = GetSystemMetrics(SM_CXSMICON);
        int cy_sml = GetSystemMetrics(SM_CYSMICON);
        if (cx_big <= 0) cx_big = 32;
        if (cy_big <= 0) cy_big = 32;
        if (cx_sml <= 0) cx_sml = 16;
        if (cy_sml <= 0) cy_sml = 16;
        HICON big = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, cx_big, cy_big, LR_DEFAULTCOLOR);
        HICON sml = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, cx_sml, cy_sml, LR_DEFAULTCOLOR);
        if (!big) big = tb_make_logo_icon(cx_big);
        if (!sml) sml = tb_make_logo_icon(cx_sml);
        if (big) {
            SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)big);
            SetClassLongPtrW(h, GCLP_HICON, (LONG_PTR)big);
        }
        if (sml) {
            SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)sml);
            SetClassLongPtrW(h, GCLP_HICONSM, (LONG_PTR)sml);
        }
    }
    if (!g_tb_subclassed) {
        g_tb_orig_wndproc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)tb_main_wndproc);
        if (g_tb_orig_wndproc) g_tb_subclassed = 1;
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
        tb_apply_video_px(0, 0, 0, 1, 1);
        return;
    }
    UINT dpi = tb_dpi_of(main_h);
    double scale = (double)dpi / 96.0;
    tb_apply_video_px(1, (int)((double)x_pt * scale + 0.5), (int)((double)y_pt * scale + 0.5),
                      (int)((double)w_pt * scale + 0.5), (int)((double)h_pt * scale + 0.5));
}

void tb_win_set_fullscreen(int32_t on) {
    HWND h = tb_main_window();
    if (!h) return;
    if (on && g_tb_pip) {
        SetWindowLongPtrW(h, GWL_STYLE, g_tb_pip_style);
        SetWindowPlacement(h, &g_tb_pip_wp);
        SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        g_tb_pip = 0;
        g_tb_lm_pip = 0;
    }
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
            g_tb_lm_fs = 1;
            tb_recalc_video_rect(h);
        }
    } else if (!on && g_tb_fullscreen) {
        SetWindowLongPtrW(h, GWL_STYLE, g_tb_saved_style);
        SetWindowPlacement(h, &g_tb_saved_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_tb_fullscreen = 0;
        g_tb_lm_fs = 0;
        tb_recalc_video_rect(h);
    }
}

void tb_win_set_pip(int32_t on) {
    HWND h = tb_main_window();
    if (!h) return;
    if (on && !g_tb_pip) {
        if (g_tb_fullscreen) {
            tb_win_set_fullscreen(0);
        }
        g_tb_pip_wp.length = (UINT)sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(h, &g_tb_pip_wp);
        g_tb_pip_style = GetWindowLongPtrW(h, GWL_STYLE);
        g_tb_pip_exstyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi;
        mi.cbSize = (DWORD)sizeof(mi);
        UINT dpi = tb_dpi_of(h);
        double scale = (double)dpi / 96.0;
        int pw = (int)(480.0 * scale + 0.5);
        int ph = (int)(270.0 * scale + 0.5);
        int margin = (int)(24.0 * scale + 0.5);
        int px = 100, py = 100;
        if (GetMonitorInfoW(mon, &mi)) {
            px = mi.rcWork.right - pw - margin;
            py = mi.rcWork.bottom - ph - margin;
        }
        g_tb_pip = 1;
        g_tb_lm_pip = 1;
        SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(WS_POPUP | WS_THICKFRAME | WS_VISIBLE));
        SetWindowPos(h, HWND_TOPMOST, px, py, pw, ph, SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
        tb_recalc_video_rect(h);
    } else if (!on && g_tb_pip) {
        g_tb_pip = 0;
        g_tb_lm_pip = 0;
        g_tb_drag_mode = 0;
        g_tb_drag_moved = 0;
        g_tb_pip_last_up_ms = 0ull;
        InterlockedExchange(&g_tb_pip_toggle_req, 0);
        SetWindowLongPtrW(h, GWL_STYLE, g_tb_pip_style);
        SetWindowPlacement(h, &g_tb_pip_wp);
        SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        tb_recalc_video_rect(h);
    }
}

int32_t tb_win_pip_take_toggle(void) {
    return (int32_t)InterlockedExchange(&g_tb_pip_toggle_req, 0);
}

void tb_win_start_drag(void) {
    HWND h = tb_main_window();
    if (!h) return;
    g_tb_drag_mode = 2;
    g_tb_drag_moved = 0;
    GetCursorPos(&g_tb_drag_pt);
    GetWindowRect(h, &g_tb_drag_rc);
    SetCapture(h);
}

/* ---------- Downloads folder, native picker & open Explorer ---------- */

static uint64_t tb_narrow_out(const wchar_t *ws, uint8_t *out, uint64_t cap) {
    if (!ws || !out || cap == 0u) return 0u;
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, (char *)out, (int)cap, NULL, NULL);
    if (n <= 1) return 0u;
    return (uint64_t)(n - 1);
}

uint64_t tb_win_downloads_dir(uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    static const GUID kFolderDownloads = {
        0x374DE290u, 0x123Fu, 0x4565u, { 0x91u, 0x64u, 0x39u, 0xC4u, 0x92u, 0x5Eu, 0x46u, 0x7Bu }
    };
    typedef HRESULT (WINAPI *FnKnownFolder)(const GUID *, DWORD, HANDLE, PWSTR *);
    HMODULE sh = GetModuleHandleW(L"shell32.dll");
    if (!sh) sh = LoadLibraryW(L"shell32.dll");
    if (sh) {
        FnKnownFolder fn = (FnKnownFolder)(void *)GetProcAddress(sh, "SHGetKnownFolderPath");
        if (fn) {
            PWSTR p = NULL;
            if (SUCCEEDED(fn(&kFolderDownloads, 0u, NULL, &p)) && p) {
                uint64_t n = tb_narrow_out(p, out, cap);
                CoTaskMemFree(p);
                if (n > 0u) return n;
            }
        }
    }
    wchar_t up[512];
    DWORD ul = GetEnvironmentVariableW(L"USERPROFILE", up, 512u);
    if (ul > 0u && ul < 480u) {
        wchar_t path[540];
        _snwprintf(path, 539u, L"%ls\\Downloads", up);
        path[539] = 0;
        return tb_narrow_out(path, out, cap);
    }
    return 0u;
}

static int CALLBACK tb_browse_cb(HWND hwnd, UINT umsg, LPARAM lp, LPARAM data) {
    (void)lp;
    if (umsg == BFFM_INITIALIZED && data != 0) {
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

uint64_t tb_win_pick_folder(const uint8_t *init, uint64_t ilen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    wchar_t winit[512];
    winit[0] = 0;
    if (init && ilen > 0u) tb_widen(init, ilen, winit, 512);

    BROWSEINFOW bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.hwndOwner = tb_main_window();
    bi.lpszTitle = L"Elegí la carpeta de descargas";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    bi.lpfn = tb_browse_cb;
    bi.lParam = (LPARAM)(winit[0] ? winit : NULL);
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return 0u;
    wchar_t picked[MAX_PATH * 2];
    picked[0] = 0;
    uint64_t n = 0u;
    if (SHGetPathFromIDListW(pidl, picked)) {
        n = tb_narrow_out(picked, out, cap);
    }
    CoTaskMemFree(pidl);
    return n;
}

int32_t tb_win_open_folder(const uint8_t *path, uint64_t plen) {
    if (!path || plen == 0u) return 0;
    wchar_t wpath[1024];
    tb_widen(path, plen, wpath, 1024);
    HINSTANCE r = ShellExecuteW(tb_main_window(), L"open", wpath, NULL, NULL, SW_SHOWNORMAL);
    return ((intptr_t)r > 32) ? 1 : 0;
}

/* ---------- Process tree kill helper ---------- */

static void tb_kill_tree(DWORD root_pid) {
    if (root_pid == 0u) return;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0u);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        pe.dwSize = (DWORD)sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ParentProcessID == root_pid && pe.th32ProcessID != root_pid) {
                    tb_kill_tree(pe.th32ProcessID);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    tb_win_proc_kill((uint32_t)root_pid);
}

/* ---------- Async yt-dlp JSON probe (-J) ---------- */

static SRWLOCK g_dlp_lock = SRWLOCK_INIT;
static volatile LONG64 g_dlp_gen = 0;
static uint64_t g_dlp_res_gen = 0;
static int32_t g_dlp_status = 0; // 0 pending, 1 ok, 2 err
static char *g_dlp_buf = NULL;
static uint64_t g_dlp_len = 0;

typedef struct {
    uint64_t gen;
    char *ytdlp;
    char *url;
} TbProbeArgs;

static DWORD WINAPI tb_dl_probe_thread(LPVOID param) {
    TbProbeArgs *a = (TbProbeArgs *)param;
    if (!a) return 0;

    wchar_t wy[1024], wu[1024], line[2400];
    tb_widen((const uint8_t *)a->ytdlp, strlen(a->ytdlp), wy, 1024);
    tb_widen((const uint8_t *)a->url, strlen(a->url), wu, 1024);
    size_t pos = 0;
    tb_arg_quote_w(line, &pos, 2400u, wy);
    tb_append_w(line, &pos, 2400u, L" -J --no-playlist --no-warnings --no-update --socket-timeout 15 --skip-download ");
    tb_arg_quote_w(line, &pos, 2400u, wu);
    line[pos] = 0;

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rpipe = NULL, wpipe = NULL;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (!CreatePipe(&rpipe, &wpipe, &sa, 0u)) {
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        AcquireSRWLockExclusive(&g_dlp_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_dlp_gen, 0, 0) == a->gen) {
            g_dlp_res_gen = a->gen;
            g_dlp_status = 2;
        }
        ReleaseSRWLockExclusive(&g_dlp_lock);
        free(a->ytdlp); free(a->url); free(a);
        return 0;
    }
    SetHandleInformation(rpipe, HANDLE_FLAG_INHERIT, 0u);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = wpipe;
    si.hStdError = nul;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wpipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);

    char *buf = NULL;
    uint64_t len = 0u;
    int32_t st = 2;
    if (ok) {
        size_t cap = 65536u;
        size_t max_b = 16u * 1024u * 1024u;
        buf = (char *)malloc(cap);
        if (buf) {
            for (;;) {
                char chunk[8192];
                DWORD rd = 0;
                if (!ReadFile(rpipe, chunk, (DWORD)sizeof(chunk), &rd, NULL) || rd == 0u) break;
                if (len + (uint64_t)rd + 1u > (uint64_t)max_b) break;
                if (len + (uint64_t)rd + 1u > (uint64_t)cap) {
                    size_t nc = cap * 2u;
                    while (nc < (size_t)len + (size_t)rd + 1u) nc *= 2u;
                    char *nb = (char *)realloc(buf, nc);
                    if (!nb) break;
                    buf = nb;
                    cap = nc;
                }
                memcpy(buf + len, chunk, (size_t)rd);
                len += (uint64_t)rd;
            }
            buf[len] = 0;
        }
        WaitForSingleObject(pi.hProcess, 15000u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (buf && len > 20u) st = 1;
    }
    CloseHandle(rpipe);

    AcquireSRWLockExclusive(&g_dlp_lock);
    if ((uint64_t)InterlockedCompareExchange64(&g_dlp_gen, 0, 0) == a->gen) {
        free(g_dlp_buf);
        g_dlp_buf = (st == 1) ? buf : NULL;
        g_dlp_len = (st == 1) ? len : 0u;
        if (st != 1 && buf) free(buf);
        g_dlp_res_gen = a->gen;
        g_dlp_status = st;
    } else {
        if (buf) free(buf);
    }
    ReleaseSRWLockExclusive(&g_dlp_lock);
    free(a->ytdlp); free(a->url); free(a);
    return 0;
}

uint64_t tb_win_dl_probe_start(const uint8_t *ytdlp, uint64_t ylen, const uint8_t *url, uint64_t ulen) {
    if (!ytdlp || ylen == 0u || !url || ulen == 0u) return 0u;
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_dlp_gen);
    AcquireSRWLockExclusive(&g_dlp_lock);
    g_dlp_status = 0;
    g_dlp_res_gen = 0;
    ReleaseSRWLockExclusive(&g_dlp_lock);
    TbProbeArgs *a = (TbProbeArgs *)malloc(sizeof(TbProbeArgs));
    if (!a) return 0u;
    a->gen = gen;
    a->ytdlp = tb_dup_bytes(ytdlp, ylen);
    a->url = tb_dup_bytes(url, ulen);
    HANDLE t = CreateThread(NULL, 0, tb_dl_probe_thread, a, 0, NULL);
    if (t) CloseHandle(t);
    else { free(a->ytdlp); free(a->url); free(a); return 0u; }
    return gen;
}

int32_t tb_win_dl_probe_poll(uint64_t gen) {
    if (gen == 0u) return 2;
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_dlp_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_dlp_lock);
    int32_t st = (g_dlp_res_gen == gen) ? g_dlp_status : 0;
    ReleaseSRWLockShared(&g_dlp_lock);
    return st;
}

uint64_t tb_win_dl_probe_len(uint64_t gen) {
    AcquireSRWLockShared(&g_dlp_lock);
    uint64_t n = (g_dlp_res_gen == gen && g_dlp_buf) ? g_dlp_len : 0u;
    ReleaseSRWLockShared(&g_dlp_lock);
    return n;
}

uint64_t tb_win_dl_probe_copy(uint64_t gen, uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_dlp_lock);
    uint64_t n = 0u;
    if (g_dlp_res_gen == gen && g_dlp_buf) {
        n = g_dlp_len < cap ? g_dlp_len : cap;
        memcpy(out, g_dlp_buf, (size_t)n);
    }
    ReleaseSRWLockShared(&g_dlp_lock);
    return n;
}

/* ---------- Async yt-dlp download runner ---------- */

static SRWLOCK g_dl_lock = SRWLOCK_INIT;
static volatile LONG64 g_dl_gen = 0;
static volatile LONG g_dl_cancel = 0;
static volatile LONG g_dl_pid = 0;
static uint64_t g_dl_res_gen = 0;
static int32_t g_dl_status = 0; // 0 running, 1 done ok, 2 err, 3 cancelled
static int32_t g_dl_permille = 0;
static char g_dl_msg[512] = "";
static char g_dl_file[1024] = "";

static void tb_dl_set_msg(int32_t pm, const char *msg) {
    AcquireSRWLockExclusive(&g_dl_lock);
    if (pm >= 0) g_dl_permille = pm > 1000 ? 1000 : pm;
    if (msg && msg[0]) {
        strncpy_s(g_dl_msg, sizeof(g_dl_msg), msg, _TRUNCATE);
    }
    ReleaseSRWLockExclusive(&g_dl_lock);
}

static void tb_dl_set_file(const char *path) {
    if (!path || !path[0]) return;
    AcquireSRWLockExclusive(&g_dl_lock);
    strncpy_s(g_dl_file, sizeof(g_dl_file), path, _TRUNCATE);
    ReleaseSRWLockExclusive(&g_dl_lock);
}

static void tb_dl_handle_line(const char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r') line++;
    if (!line[0]) return;
    if (strncmp(line, "TBPROG|", 7) == 0) {
        const char *p = line + 7;
        const char *bar1 = strchr(p, '|');
        char pct[48] = "", spd[64] = "", eta[48] = "";
        if (bar1) {
            size_t n1 = (size_t)(bar1 - p);
            if (n1 >= sizeof(pct)) n1 = sizeof(pct) - 1u;
            memcpy(pct, p, n1); pct[n1] = 0;
            const char *p2 = bar1 + 1;
            const char *bar2 = strchr(p2, '|');
            if (bar2) {
                size_t n2 = (size_t)(bar2 - p2);
                if (n2 >= sizeof(spd)) n2 = sizeof(spd) - 1u;
                memcpy(spd, p2, n2); spd[n2] = 0;
                strncpy_s(eta, sizeof(eta), bar2 + 1, _TRUNCATE);
            } else {
                strncpy_s(spd, sizeof(spd), p2, _TRUNCATE);
            }
        } else {
            strncpy_s(pct, sizeof(pct), p, _TRUNCATE);
        }
        // Trim leading/trailing spaces
        char *ps = pct; while (*ps == ' ') ps++;
        double val = strtod(ps, NULL);
        int32_t pm = (val >= 0.0) ? (int32_t)(val * 10.0 + 0.5) : -1;
        if (pm > 1000) pm = 1000;
        char *ss = spd; while (*ss == ' ') ss++;
        char *es = eta; while (*es == ' ') es++;
        char out[256];
        if (ss[0] && strstr(ss, "Unknown") == NULL && es[0] && strstr(es, "Unknown") == NULL) {
            snprintf(out, sizeof(out), "%s · %s · ETA %s", ps[0] ? ps : "Descargando…", ss, es);
        } else if (ss[0] && strstr(ss, "Unknown") == NULL) {
            snprintf(out, sizeof(out), "%s · %s", ps[0] ? ps : "Descargando…", ss);
        } else {
            snprintf(out, sizeof(out), "%s", ps[0] ? ps : "Descargando…");
        }
        tb_dl_set_msg(pm, out);
        return;
    }
    if (strncmp(line, "[Merger]", 8) == 0) {
        tb_dl_set_msg(950, "Uniendo video y audio…");
        const char *q = strchr(line, '"');
        if (q) {
            const char *q2 = strrchr(q + 1, '"');
            if (q2 && q2 > q + 1) {
                char f[1024];
                size_t n = (size_t)(q2 - (q + 1));
                if (n >= sizeof(f)) n = sizeof(f) - 1u;
                memcpy(f, q + 1, n); f[n] = 0;
                tb_dl_set_file(f);
            }
        }
        return;
    }
    if (strncmp(line, "[ExtractAudio]", 14) == 0) {
        tb_dl_set_msg(960, "Convirtiendo audio…");
        const char *dp = strstr(line, "Destination: ");
        if (dp) tb_dl_set_file(dp + 13);
        return;
    }
    if (strncmp(line, "[EmbedSubtitle]", 15) == 0) { tb_dl_set_msg(975, "Incrustando subtítulos…"); return; }
    if (strncmp(line, "[EmbedThumbnail]", 16) == 0) { tb_dl_set_msg(985, "Incrustando portada…"); return; }
    if (strncmp(line, "[Metadata]", 10) == 0) { tb_dl_set_msg(990, "Guardando metadatos…"); return; }
    if (strncmp(line, "[SponsorBlock]", 14) == 0) { tb_dl_set_msg(995, "Quitando sponsors…"); return; }
    if (strncmp(line, "[SubtitlesConvertor]", 20) == 0) { tb_dl_set_msg(940, "Convirtiendo subtítulos…"); return; }
    if (strncmp(line, "[VideoRemuxer]", 14) == 0) { tb_dl_set_msg(955, "Ajustando contenedor…"); return; }
    const char *dst = strstr(line, "Destination: ");
    if (dst) { tb_dl_set_file(dst + 13); return; }
    const char *alr = strstr(line, " has already been downloaded");
    if (alr && strncmp(line, "[download] ", 11) == 0) {
        char f[1024];
        size_t n = (size_t)(alr - (line + 11));
        if (n >= sizeof(f)) n = sizeof(f) - 1u;
        memcpy(f, line + 11, n); f[n] = 0;
        tb_dl_set_file(f);
        tb_dl_set_msg(1000, "El archivo ya estaba descargado");
        return;
    }
    if (strncmp(line, "ERROR:", 6) == 0) {
        tb_dl_set_msg(-1, line);
    }
}

typedef struct {
    uint64_t gen;
    char *ytdlp;
    char *args_nl;
} TbDlArgs;

static DWORD WINAPI tb_dl_thread(LPVOID param) {
    TbDlArgs *a = (TbDlArgs *)param;
    if (!a) return 0;

    size_t cmd_cap = 8192u;
    wchar_t *cmd = (wchar_t *)malloc(cmd_cap * sizeof(wchar_t));
    if (!cmd) {
        free(a->ytdlp); free(a->args_nl); free(a);
        return 0;
    }
    size_t pos = 0u;
    wchar_t wy[1024];
    tb_widen((const uint8_t *)a->ytdlp, strlen(a->ytdlp), wy, 1024);
    tb_arg_quote_w(cmd, &pos, cmd_cap, wy);

    char *scan = a->args_nl;
    while (scan && *scan) {
        char *nl = strchr(scan, '\n');
        if (nl) *nl = 0;
        if (scan[0]) {
            wchar_t wa[1536];
            tb_widen((const uint8_t *)scan, strlen(scan), wa, 1536);
            tb_append_w(cmd, &pos, cmd_cap, L" ");
            tb_arg_quote_w(cmd, &pos, cmd_cap, wa);
        }
        scan = nl ? (nl + 1) : NULL;
    }
    cmd[pos] = 0;

    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rpipe = NULL, wpipe = NULL;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (!CreatePipe(&rpipe, &wpipe, &sa, 0u)) {
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        free(cmd);
        AcquireSRWLockExclusive(&g_dl_lock);
        if ((uint64_t)InterlockedCompareExchange64(&g_dl_gen, 0, 0) == a->gen) {
            g_dl_res_gen = a->gen;
            g_dl_status = 2;
            strncpy_s(g_dl_msg, sizeof(g_dl_msg), "No se pudo crear pipe para descarga.", _TRUNCATE);
        }
        ReleaseSRWLockExclusive(&g_dl_lock);
        free(a->ytdlp); free(a->args_nl); free(a);
        return 0;
    }
    SetHandleInformation(rpipe, HANDLE_FLAG_INHERIT, 0u);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = wpipe;
    si.hStdError = wpipe;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    tb_dl_set_msg(0, "Iniciando yt-dlp…");
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    free(cmd);
    CloseHandle(wpipe);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);

    int32_t final_st = 2;
    if (!ok) {
        tb_dl_set_msg(0, "No se pudo ejecutar yt-dlp.exe");
    } else {
        InterlockedExchange(&g_dl_pid, (LONG)pi.dwProcessId);
        char linebuf[2048];
        size_t lpos = 0u;
        char chunk[1024];
        for (;;) {
            if (InterlockedCompareExchange(&g_dl_cancel, 0, 0) != 0) {
                tb_kill_tree(pi.dwProcessId);
                break;
            }
            DWORD rd = 0;
            if (!ReadFile(rpipe, chunk, (DWORD)sizeof(chunk), &rd, NULL) || rd == 0u) break;
            for (DWORD i = 0; i < rd; i++) {
                char c = chunk[i];
                if (c == '\n' || c == '\r') {
                    if (lpos > 0u) {
                        linebuf[lpos] = 0;
                        tb_dl_handle_line(linebuf);
                        lpos = 0u;
                    }
                } else if (lpos + 1u < sizeof(linebuf)) {
                    linebuf[lpos++] = c;
                }
            }
        }
        if (lpos > 0u) {
            linebuf[lpos] = 0;
            tb_dl_handle_line(linebuf);
        }
        WaitForSingleObject(pi.hProcess, 5000u);
        DWORD exit_code = 1u;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        InterlockedExchange(&g_dl_pid, 0);
        if (InterlockedCompareExchange(&g_dl_cancel, 0, 0) != 0) {
            final_st = 3;
            tb_dl_set_msg(-1, "Descarga cancelada");
        } else if (exit_code == 0u) {
            final_st = 1;
            tb_dl_set_msg(1000, "Descarga completada");
        } else {
            final_st = 2;
        }
    }
    CloseHandle(rpipe);

    AcquireSRWLockExclusive(&g_dl_lock);
    if ((uint64_t)InterlockedCompareExchange64(&g_dl_gen, 0, 0) == a->gen) {
        g_dl_res_gen = a->gen;
        g_dl_status = final_st;
    }
    ReleaseSRWLockExclusive(&g_dl_lock);
    free(a->ytdlp); free(a->args_nl); free(a);
    return 0;
}

uint64_t tb_win_dl_start(const uint8_t *ytdlp, uint64_t ylen, const uint8_t *args_nl, uint64_t alen) {
    if (!ytdlp || ylen == 0u || !args_nl || alen == 0u) return 0u;
    LONG prev_pid = InterlockedCompareExchange(&g_dl_pid, 0, 0);
    if (prev_pid != 0) {
        InterlockedExchange(&g_dl_cancel, 1);
        tb_kill_tree((DWORD)prev_pid);
    }
    uint64_t gen = (uint64_t)InterlockedIncrement64(&g_dl_gen);
    InterlockedExchange(&g_dl_cancel, 0);
    AcquireSRWLockExclusive(&g_dl_lock);
    g_dl_res_gen = 0;
    g_dl_status = 0;
    g_dl_permille = 0;
    g_dl_msg[0] = 0;
    g_dl_file[0] = 0;
    ReleaseSRWLockExclusive(&g_dl_lock);

    TbDlArgs *a = (TbDlArgs *)malloc(sizeof(TbDlArgs));
    if (!a) return 0u;
    a->gen = gen;
    a->ytdlp = tb_dup_bytes(ytdlp, ylen);
    a->args_nl = tb_dup_bytes(args_nl, alen);
    HANDLE t = CreateThread(NULL, 0, tb_dl_thread, a, 0, NULL);
    if (t) CloseHandle(t);
    else { free(a->ytdlp); free(a->args_nl); free(a); return 0u; }
    return gen;
}

void tb_win_dl_cancel(void) {
    InterlockedExchange(&g_dl_cancel, 1);
    LONG pid = InterlockedCompareExchange(&g_dl_pid, 0, 0);
    if (pid != 0) tb_kill_tree((DWORD)pid);
}

int32_t tb_win_dl_poll(uint64_t gen) {
    if (gen == 0u) return 2;
    uint64_t cur = (uint64_t)InterlockedCompareExchange64(&g_dl_gen, 0, 0);
    if (cur != gen) return -1;
    AcquireSRWLockShared(&g_dl_lock);
    int32_t st = (g_dl_res_gen == gen) ? g_dl_status : 0;
    ReleaseSRWLockShared(&g_dl_lock);
    return st;
}

int32_t tb_win_dl_permille(void) {
    AcquireSRWLockShared(&g_dl_lock);
    int32_t pm = g_dl_permille;
    ReleaseSRWLockShared(&g_dl_lock);
    return pm;
}

uint64_t tb_win_dl_status_len(void) {
    AcquireSRWLockShared(&g_dl_lock);
    uint64_t n = (uint64_t)strlen(g_dl_msg);
    ReleaseSRWLockShared(&g_dl_lock);
    return n;
}

uint64_t tb_win_dl_status_copy(uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_dl_lock);
    uint64_t n = (uint64_t)strlen(g_dl_msg);
    if (n > cap) n = cap;
    if (n > 0u) memcpy(out, g_dl_msg, (size_t)n);
    ReleaseSRWLockShared(&g_dl_lock);
    return n;
}

uint64_t tb_win_dl_file_len(void) {
    AcquireSRWLockShared(&g_dl_lock);
    uint64_t n = (uint64_t)strlen(g_dl_file);
    ReleaseSRWLockShared(&g_dl_lock);
    return n;
}

uint64_t tb_win_dl_file_copy(uint8_t *out, uint64_t cap) {
    if (!out || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_dl_lock);
    uint64_t n = (uint64_t)strlen(g_dl_file);
    if (n > cap) n = cap;
    if (n > 0u) memcpy(out, g_dl_file, (size_t)n);
    ReleaseSRWLockShared(&g_dl_lock);
    return n;
}
