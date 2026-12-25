/*
 * Transcribe (Whisper) — plugin SERVICE
 * =====================================
 * Offline speech-to-text transcription via whisper.cpp (whisper-cli.exe).
 *
 *   GET  /health                   → {"ok":1}
 *   GET  /models                   → available .ggml models
 *   POST /transcribe               → {"path","lang","model"} → full result
 *   GET  /transcripts              → saved transcripts list
 *   GET  /transcript?file=<urlenc> → saved transcript content
 *   GET  /progress                 → current task state
 *
 * Pipeline: source → ffmpeg (WAV 16 kHz mono PCM) → whisper-cli.exe (-oj)
 * → JSON → %APPDATA%\Cantus\transcripts\<hash>.json
 *
 * One file at a time: if /progress says busy, the client must wait.
 */
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/plugin.h"
#include "http_util.h"
#include "../src/json_mini.h"

#define TRANSCRIBE_PORT 8083
#define MAX_OUT 16777216      /* 16 Mo max pour un JSON de sortie */
#define EXTRACT_TIMEOUT 1800  /* s : l'épisode peut être lu sur le réseau */
/* whisper : au moins 10 min, et 10 fois la durée de l'audio (les gros
 * modèles sont plus lents que le temps réel sur un PC sans GPU) */
#define WHISPER_MIN_TIMEOUT 600
#define WHISPER_MAX_TIMEOUT (24 * 3600)

static const mp_host_api* g_h = NULL;
static volatile LONG g_running = 0;
static SOCKET g_listen = INVALID_SOCKET;
static HANDLE g_thread = NULL;

/* état de la tâche courante (pour /progress) */
static volatile LONG g_busy = 0;
static char g_stage[64] = "";
static char g_source[1024] = "";
/* dernier résultat réussi, champs "full_text" et "segments" en JSON
 * (renvoyé par /progress quand busy passe à false — le POST /transcribe
 * peut avoir été interrompu par le timeout du client) */
static char* g_last_json = NULL;
static CRITICAL_SECTION g_last_lock;
/* progression de la transcription : durée totale (parse du stderr
 * ffmpeg) et % courant (parse des lignes [a --> b] de whisper-cli) */
static double g_dur_sec = 0.0;
static volatile LONG g_progress = 0;

/* parse "HH:MM:SS.mmm" → secondes ; -1 si invalide */
static double parse_ts(const char* s)
{
    int h = 0, m = 0, sec = 0, ms = 0;
    if (sscanf(s, "%d:%d:%d.%d", &h, &m, &sec, &ms) >= 3)
        return h * 3600.0 + m * 60.0 + sec + ms / 1000.0;
    return -1.0;
}

/* ------------------------------------------------------------------ */
static void log_line(const char* msg)
{
    if (g_h && g_h->log) g_h->log(msg);
}

/* ------------------------------------------------------------------ */
static void send_body(SOCKET c, const char* body, const char* ctype)
{
    http_response(c, 200, ctype, body);
}

static void send_404(SOCKET c)
{
    http_response(c, 404, "application/json", "{\"error\":\"not found\"}");
}

/* {"ok":0,"error":"…"} + détail facultatif ; à libérer */
static char* error_json(const char* error, const char* detail)
{
    http_buf b = { 0 };
    http_buf_printf(&b, "{\"ok\":0,\"error\":");
    http_buf_json(&b, error);
    if (detail) {
        http_buf_printf(&b, ",\"stderr\":");
        http_buf_json(&b, detail);
    }
    http_buf_printf(&b, "}");
    if (b.oom) { free(b.p); return NULL; }
    return b.p;
}

static void send_buf(SOCKET c, http_buf* b)
{
    if (b->oom) http_response(c, 500, "text/plain", "out of memory");
    else http_response_len(c, 200, "application/json", b->p, (int)b->len);
    free(b->p);
}

/* ------------------------------------------------------------------ */
/* Lecture JSON                                                        */
/* ------------------------------------------------------------------ */
/* Laisse out inchangé si la clé est absente. */
static void json_str(const char* body, const char* key, char* out, int outsz)
{
    const char* v = json_get(body, key);
    if (v) json_string(v, out, (size_t)outsz);
}

static double json_num(const char* body, const char* key, double def)
{
    return json_number(json_get(body, key), def);
}

/* ------------------------------------------------------------------ */
/* FNV-1a 64-bit hash → hex string (file naming, no external lib)     */
/* ------------------------------------------------------------------ */
static void hash_hex(const char* s, char* out, int outsz)
{
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    snprintf(out, outsz, "%016llx", h);
}

/* ------------------------------------------------------------------ */
/* Dossiers                                                            */
/* ------------------------------------------------------------------ */
static int appdata_path(const wchar_t* sub, wchar_t* out, int out_chars)
{
    wchar_t base[MAX_PATH];
    /* S_OK == 0 : le test était INVERSÉ (!resultat) → appdata jamais
     * trouvé → ffmpeg.exe / whisper-cli.exe / modèles dans %APPDATA%
     * jamais localisés (bug depuis la création du plugin) */
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, base) != S_OK)
        return -1;
    _snwprintf(out, out_chars, L"%ls\\Cantus\\%ls", base, sub);
    return 0;
}

static void mkdirs(const wchar_t* dir)
{
    wchar_t tmp[MAX_PATH];
    _snwprintf(tmp, MAX_PATH, L"%ls", dir);
    for (wchar_t* p = tmp + 1; *p; p++) {
        if (*p == L'\\') {
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static void store_dir(wchar_t* out, int out_chars)
{
    if (appdata_path(L"transcripts", out, out_chars) != 0)
        _snwprintf(out, out_chars, L"%ls\\transcripts",
                   L"C:\\Users\\Public\\Cantus");
    mkdirs(out);
}

static void models_dir(wchar_t* out, int out_chars)
{
    if (appdata_path(L"whisper-models", out, out_chars) != 0)
        _snwprintf(out, out_chars, L"%ls\\whisper-models",
                   L"C:\\Users\\Public\\Cantus");
    mkdirs(out);
}

/* ------------------------------------------------------------------ */
/* Recherche des exécutables                                           */
/* ------------------------------------------------------------------ */
static int find_exe(const wchar_t* names[], int n_names, wchar_t* out,
                    int out_chars)
{
    wchar_t base[MAX_PATH];
    wchar_t appdir[MAX_PATH];
    GetModuleFileNameW(NULL, base, MAX_PATH);
    wchar_t* sl = wcsrchr(base, L'\\');
    if (sl) *sl = 0;
    _snwprintf(appdir, MAX_PATH, L"%ls", base);

    /* 1) %APPDATA%\Cantus\whisper\  (ou ffmpeg\) */
    if (appdata_path(names[0], out, out_chars) == 0)
        if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
            return 0;

    /* 2) core_plugins\whisper-cli.exe */
    _snwprintf(out, out_chars, L"%ls\\core_plugins\\%ls", appdir,
               names[1]);
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
        return 0;

    /* 3) ..\whisper-cli.exe */
    _snwprintf(out, out_chars, L"%ls\\..\\%ls", appdir, names[1]);
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
        return 0;

    /* 4) à côté de l'exe */
    _snwprintf(out, out_chars, L"%ls\\%ls", appdir, names[1]);
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
        return 0;

    (void)n_names;
    return -1;
}

static int whisper_exe(wchar_t* out, int out_chars)
{
    const wchar_t* names[] = {
        L"whisper\\whisper-cli.exe", L"whisper-cli.exe"
    };
    return find_exe(names, 2, out, out_chars);
}

static int ffmpeg_exe(wchar_t* out, int out_chars)
{
    const wchar_t* names[] = {
        L"ffmpeg\\ffmpeg.exe", L"ffmpeg.exe"
    };
    return find_exe(names, 2, out, out_chars);
}

/* ------------------------------------------------------------------ */
/* Sous-processus : lance une commande, capture stdout+stderr          */
/* Retour : 0 = ok (exit 0), -1 = lancement/échec, -2 = timeout        */
/* ------------------------------------------------------------------ */
typedef struct {
    HANDLE pipe;
    char* buf;
    int cap;
    int len;
} reader_t;

static DWORD WINAPI pipe_reader(LPVOID arg)
{
    reader_t* r = (reader_t*)arg;
    for (;;) {
        if (r->len + 4096 >= r->cap) {
            int ncap = r->cap * 2;
            if (ncap > MAX_OUT) break;
            char* nb = (char*)realloc(r->buf, ncap);
            if (!nb) break;
            r->buf = nb;
            r->cap = ncap;
        }
        DWORD rd = 0;
        if (!ReadFile(r->pipe, r->buf + r->len,
                      (DWORD)(r->cap - r->len - 1), &rd, NULL) || rd == 0)
            break;
        r->len += (int)rd;
        r->buf[r->len] = 0;
        /* progression whisper : "--> HH:MM:SS.mmm" dans la sortie */
        if (rd >= 8 && g_dur_sec > 0.0) {
            const char* q = r->buf + r->len - (int)rd;
            const char* arrow = strstr(q, "-->");
            if (arrow) {
                const char* t = arrow + 3;
                while (*t == ' ') t++;
                double sec = parse_ts(t);
                if (sec > 0.0) {
                    int pct = (int)(sec / g_dur_sec * 100.0);
                    if (pct > 100) pct = 100;
                    InterlockedExchange(&g_progress, pct);
                }
            }
        }
    }
    return 0;
}

static int run_proc(wchar_t* cmdline, int timeout_s, char** out_buf,
                    int* out_len)
{
    HANDLE hOutR = NULL, hOutW = NULL;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = NULL;
    if (!CreatePipe(&hOutR, &hOutW, &sa, 0)) return -1;
    SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hOutW;
    si.hStdError = hOutW;

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(hOutR);
        CloseHandle(hOutW);
        return -1;
    }
    CloseHandle(hOutW);

    reader_t rd;
    rd.pipe = hOutR;
    rd.cap = 16384;
    rd.len = 0;
    rd.buf = (char*)malloc(rd.cap);
    if (!rd.buf) {
        CloseHandle(hOutR);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return -1;
    }
    rd.buf[0] = 0;

    HANDLE rt = CreateThread(NULL, 0, pipe_reader, &rd, 0, NULL);
    DWORD wait = WaitForSingleObject(pi.hProcess, (DWORD)timeout_s * 1000);
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (rt) {
        WaitForSingleObject(rt, 2000);
        CloseHandle(rt);
    }
    CloseHandle(hOutR);

    *out_buf = rd.buf;
    *out_len = rd.len;
    if (wait == WAIT_TIMEOUT) return -2;
    return code == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Extraction audio : source → WAV 16 kHz mono PCM                     */
/* ------------------------------------------------------------------ */
static int extract_audio(const wchar_t* input, const wchar_t* wav,
                         char** err_out)
{
    wchar_t fexe[MAX_PATH];
    if (ffmpeg_exe(fexe, MAX_PATH) != 0) {
        if (err_out) *err_out = _strdup("ffmpeg.exe not found");
        return -1;
    }
    wchar_t cmd[4096];
    _snwprintf(cmd, 4096,
               L"\"%ls\" -y -i \"%ls\" -ar 16000 -ac 1 -c:a pcm_s16le \"%ls\"",
               fexe, input, wav);
    char* out = NULL;
    int len = 0;
    int rc = run_proc(cmd, EXTRACT_TIMEOUT, &out, &len);
    /* durée totale de l'audio (pour la progression) : "Duration:
     * HH:MM:SS.mm" dans la sortie ffmpeg */
    if (out) {
        const char* d = strstr(out, "Duration: ");
        if (d) {
            double sec = parse_ts(d + 10);
            if (sec > 0.0) g_dur_sec = sec;
        }
    }
    if (rc == 0) {
        /* vérifie le header RIFF du FICHIER WAV produit — la sortie du
         * process est textuelle (logs ffmpeg), le check sur le pipe ne
         * peut jamais passer */
        HANDLE hf = CreateFileW(wav, GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, 0, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            char hdr[12];
            DWORD rd = 0;
            BOOL ok = ReadFile(hf, hdr, sizeof(hdr), &rd, NULL) &&
                      rd == sizeof(hdr);
            CloseHandle(hf);
            if (!ok || memcmp(hdr, "RIFF", 4) != 0 ||
                memcmp(hdr + 8, "WAVE", 4) != 0)
                rc = -1;
        } else {
            rc = -1;   /* pas de fichier produit : extraction ratée */
        }
    }
    if (rc != 0 && err_out) {
        char msg[512];
        if (rc == -2) {
            snprintf(msg, sizeof(msg), "Audio extraction timed out");
        } else if (out && out[0]) {
            snprintf(msg, sizeof(msg), "Audio extraction failed: %.400s",
                     out);
        } else {
            snprintf(msg, sizeof(msg), "Audio extraction failed");
        }
        *err_out = _strdup(msg);
    }
    free(out);
    return rc == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Whisper : lance whisper-cli.exe, lit <out>.json (le -oj écrit le    */
/* JSON dans le fichier de sortie)                                     */
/* ------------------------------------------------------------------ */
static int read_file_alloc(const wchar_t* path, char** out, int* out_len)
{
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) return -1;
    DWORD sz = GetFileSize(hf, NULL);
    if (sz == INVALID_FILE_SIZE || sz > MAX_OUT) {
        CloseHandle(hf);
        return -1;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { CloseHandle(hf); return -1; }
    DWORD rd = 0;
    BOOL ok = ReadFile(hf, buf, sz, &rd, NULL) && rd == sz;
    CloseHandle(hf);
    if (!ok) { free(buf); return -1; }
    buf[sz] = 0;
    *out = buf;
    *out_len = (int)sz;
    return 0;
}

static int whisper_run(const wchar_t* model, const wchar_t* wav,
                       const wchar_t* lang, const wchar_t* out_dir,
                       const wchar_t* out_name, char** json_out,
                       char** stderr_out)
{
    wchar_t wexe[MAX_PATH];
    if (whisper_exe(wexe, MAX_PATH) != 0) {
        if (stderr_out) *stderr_out = _strdup("whisper-cli.exe not found");
        return -1;
    }
    wchar_t of[MAX_PATH];
    _snwprintf(of, MAX_PATH, L"%ls\\%ls", out_dir, out_name);
    wchar_t cmd[4096];
    _snwprintf(cmd, 4096,
               L"\"%ls\" -m \"%ls\" -f \"%ls\" -l %ls -oj -of \"%ls\"",
               wexe, model, wav, lang, of);
    double t = g_dur_sec * 10.0;
    int timeout = t < WHISPER_MIN_TIMEOUT ? WHISPER_MIN_TIMEOUT :
                  t > WHISPER_MAX_TIMEOUT ? WHISPER_MAX_TIMEOUT : (int)t;
    char* out = NULL;
    int len = 0;
    int rc = run_proc(cmd, timeout, &out, &len);
    if (stderr_out) *stderr_out = out ? _strdup(out) : _strdup("");
    if (rc != 0) {
        free(out);
        return rc;   /* -1 échec, -2 timeout */
    }
    /* le JSON est écrit dans <of>.json par -oj */
    wchar_t jpath[MAX_PATH];
    _snwprintf(jpath, MAX_PATH, L"%ls.json", of);
    char* jbuf = NULL;
    int jlen = 0;
    if (read_file_alloc(jpath, &jbuf, &jlen) != 0) {
        free(out);
        return -1;
    }
    free(out);
    *json_out = jbuf;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Transcription : chemin source → hash → fichier <hash>.json          */
/* ------------------------------------------------------------------ */
static void index_path(wchar_t* out)
{
    wchar_t dir[MAX_PATH];
    store_dir(dir, MAX_PATH);
    _snwprintf(out, MAX_PATH, L"%ls\\transcripts_index.json", dir);
}

static int write_file(const wchar_t* path, const http_buf* b)
{
    if (b->oom) return -1;
    HANDLE hf = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0,
                            NULL);
    if (hf == INVALID_HANDLE_VALUE) return -1;
    DWORD wr = 0;
    BOOL ok = WriteFile(hf, b->p, (DWORD)b->len, &wr, NULL) && wr == b->len;
    CloseHandle(hf);
    return ok ? 0 : -1;
}

/* {"entries":[{"source":"…","hash":"…"},…]} : remplace ou ajoute */
static void index_update(const char* source, const char* hash)
{
    wchar_t ipath[MAX_PATH];
    index_path(ipath);
    char* content = NULL;
    int len = 0;
    if (read_file_alloc(ipath, &content, &len) != 0) content = NULL;
    http_buf b = { 0 };
    http_buf_printf(&b, "{\"entries\":[{\"source\":");
    http_buf_json(&b, source);
    http_buf_printf(&b, ",\"hash\":\"%s\"}", hash);
    for (const char* e = json_first(json_get(content, "entries")); e;
         e = json_next(e)) {
        char src[2048], h[64];
        json_string(json_get(e, "source"), src, sizeof(src));
        json_string(json_get(e, "hash"), h, sizeof(h));
        if (!src[0] || !strcmp(src, source)) continue;
        http_buf_printf(&b, ",{\"source\":");
        http_buf_json(&b, src);
        http_buf_printf(&b, ",\"hash\":\"%s\"}", h);
    }
    http_buf_printf(&b, "]}");
    write_file(ipath, &b);
    free(b.p);
    free(content);
}

static int index_find(const char* source, char* hash_out, int hash_sz)
{
    hash_out[0] = 0;
    wchar_t ipath[MAX_PATH];
    index_path(ipath);
    char* content = NULL;
    int len = 0;
    if (read_file_alloc(ipath, &content, &len) != 0) return -1;
    for (const char* e = json_first(json_get(content, "entries")); e;
         e = json_next(e)) {
        char src[2048];
        json_string(json_get(e, "source"), src, sizeof(src));
        if (strcmp(src, source) != 0) continue;
        json_string(json_get(e, "hash"), hash_out, (size_t)hash_sz);
        break;
    }
    free(content);
    return hash_out[0] ? 0 : -1;
}

/* result : champs "segments" et "full_text" déjà en JSON */
static int transcript_save(const char* source, const char* lang,
                           const char* model, double duration_s,
                           const char* result, char* hash, int hash_sz)
{
    hash_hex(source, hash, hash_sz);
    SYSTEMTIME st;
    GetSystemTime(&st);
    http_buf b = { 0 };
    http_buf_printf(&b, "{\"source\":");
    http_buf_json(&b, source);
    http_buf_printf(&b, ",\"date\":\"%04d-%02d-%02dT%02d:%02d:%02dZ\",\"lang\":",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                    st.wSecond);
    http_buf_json(&b, lang);
    http_buf_printf(&b, ",\"model\":");
    http_buf_json(&b, model);
    http_buf_printf(&b, ",\"duration_s\":%.1f,%s}", duration_s, result);

    wchar_t dir[MAX_PATH], fpath[MAX_PATH];
    store_dir(dir, MAX_PATH);
    _snwprintf(fpath, MAX_PATH, L"%ls\\%hs.json", dir, hash);
    int rc = write_file(fpath, &b);
    free(b.p);
    if (rc == 0) index_update(source, hash);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Sortie de whisper → champs "segments" et "full_text"                 */
/* ------------------------------------------------------------------ */
/* {"transcription":[{"timestamps":{…},"offsets":{"from":0,"to":5200},
 *  "text":"…"},…]}. Le résultat (à libérer) n'est jamais tronqué. */
static char* parse_whisper_json(const char* json, double* duration_out)
{
    const char* list = json_get(json, "transcription");
    if (!list) return NULL;
    http_buf segs = { 0 }, full = { 0 };
    double max_to = 0.0;
    int first = 1;
    http_buf_printf(&segs, "\"segments\":[");
    http_buf_add(&full, "", 0);
    for (const char* e = json_first(list); e; e = json_next(e)) {
        const char* off = json_get(e, "offsets");
        double from = json_num(off, "from", 0.0);
        double to = json_num(off, "to", 0.0);
        char txt[8192];
        json_string(json_get(e, "text"), txt, sizeof(txt));
        char* ts = txt + strspn(txt, " \n");
        size_t tl = strlen(ts);
        while (tl > 0 && (ts[tl - 1] == ' ' || ts[tl - 1] == '\n'))
            ts[--tl] = 0;
        if (!ts[0]) continue;
        http_buf_printf(&segs, "%s{\"start\":%.1f,\"end\":%.1f,\"text\":",
                        first ? "" : ",", from / 1000.0, to / 1000.0);
        http_buf_json(&segs, ts);
        http_buf_add(&segs, "}", 1);
        if (!first) http_buf_add(&full, " ", 1);
        http_buf_add(&full, ts, tl);
        first = 0;
        if (to > max_to) max_to = to;
    }
    http_buf_printf(&segs, "],\"full_text\":");
    http_buf_json(&segs, full.p);
    int oom = segs.oom || full.oom;
    free(full.p);
    if (oom) { free(segs.p); return NULL; }
    *duration_out = max_to / 1000.0;
    return segs.p;
}

/* ------------------------------------------------------------------ */
/* POST /transcribe                                                    */
/* ------------------------------------------------------------------ */
static void handle_transcribe(SOCKET c, const char* body)
{
    char path[1024] = "", lang[32] = "auto", model[64] = "medium";
    json_str(body, "path", path, sizeof(path));
    json_str(body, "lang", lang, sizeof(lang));
    json_str(body, "model", model, sizeof(model));

    if (!path[0]) {
        send_body(c, "{\"ok\":0,\"error\":\"path required\"}",
                  "application/json");
        return;
    }
    /* ces valeurs vont sur une ligne de commande */
    static const char safe[] = "abcdefghijklmnopqrstuvwxyz"
                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    if (strchr(path, '"') || lang[strspn(lang, safe)] ||
        model[strspn(model, safe)]) {
        send_body(c, "{\"ok\":0,\"error\":\"invalid parameter\"}",
                  "application/json");
        return;
    }
    wchar_t wpath[1024];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024);
    /* les URL http(s) (épisodes de podcasts en streaming) sont acceptées :
     * ffmpeg les lit directement — pas de contrôle de fichier local */
    int is_url = _strnicmp(path, "http://", 7) == 0 ||
                 _strnicmp(path, "https://", 8) == 0;
    if (!is_url && GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) {
        send_body(c, "{\"ok\":0,\"error\":\"File not found\"}",
                  "application/json");
        return;
    }
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) {
        send_body(c, "{\"ok\":0,\"error\":\"Transcription in progress\"}",
                  "application/json");
        return;
    }
    EnterCriticalSection(&g_last_lock);
    free(g_last_json);
    g_last_json = NULL;
    LeaveCriticalSection(&g_last_lock);
    g_dur_sec = 0.0;
    InterlockedExchange(&g_progress, 0);

    snprintf(g_source, sizeof(g_source), "%s", path);
    char* resp = NULL;
    char* err = NULL;
    char* jbuf = NULL;
    char* serr = NULL;
    char* result = NULL;

    /* dossier temporaire */
    char hash[64];
    hash_hex(path, hash, sizeof(hash));
    wchar_t tmpbase[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpbase);
    wchar_t tmpdir[MAX_PATH];
    _snwprintf(tmpdir, MAX_PATH,
               L"%lscantus_transcribe\\%hs_%lld",
               tmpbase, hash, (long long)GetTickCount64());
    mkdirs(tmpdir);

    wchar_t wav[MAX_PATH];
    _snwprintf(wav, MAX_PATH, L"%ls\\audio.wav", tmpdir);

    /* 1) extraction audio */
    snprintf(g_stage, sizeof(g_stage), "extracting");
    log_line("Transcribe: extracting audio...");
    if (extract_audio(wpath, wav, &err) != 0) {
        resp = error_json(err ? err : "extract failed", NULL);
        goto cleanup;
    }
    log_line("Transcribe: audio extracted");

    /* 2) modèle */
    wchar_t mdir[MAX_PATH];
    models_dir(mdir, MAX_PATH);
    wchar_t mpath[MAX_PATH];
    _snwprintf(mpath, MAX_PATH, L"%ls\\ggml-%hs.bin", mdir, model);
    if (GetFileAttributesW(mpath) == INVALID_FILE_ATTRIBUTES) {
        /* le modèle demandé est absent : on prend le premier modèle
         * disponible du dossier (n'importe quelle taille) */
        wchar_t pat[MAX_PATH];
        _snwprintf(pat, MAX_PATH, L"%ls\\ggml-*.bin", mdir);
        WIN32_FIND_DATAW fd;
        HANDLE hf = FindFirstFileW(pat, &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            FindClose(hf);
            _snwprintf(mpath, MAX_PATH, L"%ls\\%ls", mdir, fd.cFileName);
            log_line("Transcribe: requested model missing, using first "
                     "available model from the models folder");
        } else {
            resp = error_json("Model not found - download a whisper.cpp "
                              "model (e.g. ggml-medium.bin) into "
                              "%APPDATA%\\Cantus\\whisper-models\\", NULL);
            goto cleanup;
        }
    }

    /* 3) whisper */
    snprintf(g_stage, sizeof(g_stage), "transcribing");
    log_line("Transcribe: running whisper...");
    wchar_t wlang[32];
    MultiByteToWideChar(CP_UTF8, 0, lang[0] ? lang : "auto", -1,
                        wlang, 32);
    int wrc = whisper_run(mpath, wav, wlang, tmpdir, L"out",
                          &jbuf, &serr);
    if (wrc == -2) {
        resp = error_json("Transcription timed out", NULL);
        goto cleanup;
    }
    if (wrc != 0 || !jbuf) {
        resp = error_json("Whisper process failed", serr ? serr : "");
        goto cleanup;
    }

    /* 4) lecture + sauvegarde */
    double dur = 0.0;
    result = parse_whisper_json(jbuf, &dur);
    if (!result) {
        resp = error_json("Whisper output parse failed", NULL);
        goto cleanup;
    }
    char mname[80], hash2[64];
    snprintf(mname, sizeof(mname), "ggml-%s.bin", model);
    if (transcript_save(path, lang, mname, dur, result, hash2,
                        sizeof(hash2)) != 0) {
        resp = error_json("Transcript save failed", NULL);
        goto cleanup;
    }
    log_line("Transcribe: done");
    {
        http_buf b = { 0 };
        http_buf_printf(&b, "{\"ok\":1,\"hash\":\"%s\",\"lang\":", hash2);
        http_buf_json(&b, lang);
        http_buf_printf(&b, ",\"model\":");
        http_buf_json(&b, mname);
        http_buf_printf(&b, ",\"duration_s\":%.1f,%s}", dur, result);
        if (b.oom) free(b.p);
        else resp = b.p;
    }
    EnterCriticalSection(&g_last_lock);
    g_last_json = result;
    LeaveCriticalSection(&g_last_lock);
    result = NULL;

cleanup:
    /* nettoie le dossier temporaire */
    {
        wchar_t jp[MAX_PATH];
        _snwprintf(jp, MAX_PATH, L"%ls\\out.json", tmpdir);
        DeleteFileW(jp);
        DeleteFileW(wav);
        RemoveDirectoryW(tmpdir);
    }
    free(err);
    free(jbuf);
    free(serr);
    free(result);
    InterlockedExchange(&g_busy, 0);
    g_stage[0] = 0;
    g_source[0] = 0;
    if (resp) {
        send_body(c, resp, "application/json");
        free(resp);
    } else {
        send_body(c, "{\"ok\":0,\"error\":\"internal error\"}",
                  "application/json");
    }
}

/* ------------------------------------------------------------------ */
/* GET /models                                                         */
/* ------------------------------------------------------------------ */
static void handle_models(SOCKET c)
{
    wchar_t dir[MAX_PATH];
    models_dir(dir, MAX_PATH);
    http_buf b = { 0 };
    http_buf_printf(&b, "{\"models\":[");
    wchar_t pat[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%ls\\ggml-*.bin", dir);
    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(pat, &fd);
    int first = 1;
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                char name[512];
                WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name,
                                    sizeof(name), NULL, NULL);
                http_buf_printf(&b, "%s{\"name\":", first ? "" : ",");
                http_buf_json(&b, name);
                unsigned long long size =
                    ((unsigned long long)fd.nFileSizeHigh << 32) |
                    fd.nFileSizeLow;
                http_buf_printf(&b, ",\"size_mb\":%llu}", size / 1000000ULL);
                first = 0;
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    char dirc[1024];
    WideCharToMultiByte(CP_UTF8, 0, dir, -1, dirc, sizeof(dirc), NULL, NULL);
    http_buf_printf(&b, "],\"dir\":");
    http_buf_json(&b, dirc);
    http_buf_printf(&b, "}");
    send_buf(c, &b);
}

/* ------------------------------------------------------------------ */
/* GET /transcripts                                                    */
/* ------------------------------------------------------------------ */
static void handle_transcripts(SOCKET c)
{
    wchar_t dir[MAX_PATH];
    store_dir(dir, MAX_PATH);
    http_buf b = { 0 };
    http_buf_add(&b, "[", 1);
    wchar_t pat[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%ls\\*.json", dir);
    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(pat, &fd);
    int first = 1;
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!_wcsicmp(fd.cFileName, L"transcripts_index.json"))
                continue;
            wchar_t fp[MAX_PATH];
            _snwprintf(fp, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
            char* content = NULL;
            int len = 0;
            if (read_file_alloc(fp, &content, &len) != 0) continue;
            char src[1024] = "", date[64] = "", lang[32] = "",
                 model[128] = "";
            double dur = 0.0;
            json_str(content, "source", src, sizeof(src));
            json_str(content, "date", date, sizeof(date));
            json_str(content, "lang", lang, sizeof(lang));
            json_str(content, "model", model, sizeof(model));
            dur = json_num(content, "duration_s", 0.0);
            free(content);
            char hash[128];
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, hash,
                                sizeof(hash), NULL, NULL);
            char* dot = strchr(hash, '.');
            if (dot) *dot = 0;
            http_buf_printf(&b, "%s{\"hash\":\"%s\",\"source\":",
                            first ? "" : ",", hash);
            http_buf_json(&b, src);
            http_buf_printf(&b, ",\"date\":");
            http_buf_json(&b, date);
            http_buf_printf(&b, ",\"lang\":");
            http_buf_json(&b, lang);
            http_buf_printf(&b, ",\"model\":");
            http_buf_json(&b, model);
            http_buf_printf(&b, ",\"duration_s\":%.1f}", dur);
            first = 0;
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    http_buf_add(&b, "]", 1);
    send_buf(c, &b);
}

/* ------------------------------------------------------------------ */
/* GET /transcript?file=<urlenc>                                       */
/* ------------------------------------------------------------------ */
static void url_decode(const char* in, char* out, int outsz)
{
    int o = 0;
    for (const char* p = in; *p && o < outsz - 1; p++) {
        if (*p == '%' && p[1] && p[2]) {
            char h[3] = { p[1], p[2], 0 };
            out[o++] = (char)strtol(h, NULL, 16);
            p += 2;
        } else if (*p == '+') {
            out[o++] = ' ';
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
}

static void handle_transcript(SOCKET c, const char* path)
{
    const char* eq = strchr(path, '=');
    if (!eq) {
        send_body(c, "{\"ok\":0,\"error\":\"file parameter required\"}",
                  "application/json");
        return;
    }
    char file[MAX_PATH * 2];
    url_decode(eq + 1, file, sizeof(file));
    char hash[64];
    if (index_find(file, hash, sizeof(hash)) != 0) {
        send_body(c, "{\"ok\":0,\"error\":\"No transcript for this file\"}",
                  "application/json");
        return;
    }
    wchar_t dir[MAX_PATH];
    store_dir(dir, MAX_PATH);
    wchar_t fp[MAX_PATH];
    _snwprintf(fp, MAX_PATH, L"%ls\\%hs.json", dir, hash);
    char* content = NULL;
    int len = 0;
    if (read_file_alloc(fp, &content, &len) != 0) {
        send_body(c, "{\"ok\":0,\"error\":\"Transcript file missing\"}",
                  "application/json");
        return;
    }
    send_body(c, content, "application/json");
    free(content);
}

/* ------------------------------------------------------------------ */
/* GET /progress                                                       */
/* ------------------------------------------------------------------ */
static void handle_progress(SOCKET c)
{
    http_buf b = { 0 };
    if (g_busy) {
        http_buf_printf(&b, "{\"busy\":true,\"stage\":\"%s\",\"progress\":%d,"
                            "\"source\":", g_stage, (int)g_progress);
        http_buf_json(&b, g_source);
        http_buf_printf(&b, "}");
    } else {
        EnterCriticalSection(&g_last_lock);
        http_buf_printf(&b, "{\"busy\":false,%s}", g_last_json
                            ? g_last_json : "\"segments\":[],\"full_text\":\"\"");
        LeaveCriticalSection(&g_last_lock);
    }
    send_buf(c, &b);
}

/* ------------------------------------------------------------------ */
static void handle_client(SOCKET c)
{
    char req[16384];
    int got = http_read_request(c, req, sizeof(req));
    if (got < 8) { closesocket(c); return; }
    char method[16] = "", path[1024] = "";
    sscanf(req, "%15s %1023s", method, path);

    if (!strcmp(method, "POST") && !strcmp(path, "/transcribe")) {
        if (!http_post_is_json(req)) {
            send_body(c, "{\"ok\":0,\"error\":\"forbidden\"}",
                      "application/json");
        } else {
            const char* body = strstr(req, "\r\n\r\n");
            if (!body) body = strstr(req, "\n\n");
            handle_transcribe(c, body ? body + (body[0] == '\r' ? 4 : 2)
                                      : "");
        }
    } else if (!strcmp(method, "GET") && !strcmp(path, "/health")) {
        send_body(c, "{\"ok\":1}", "application/json");
    } else if (!strcmp(method, "GET") && !strcmp(path, "/models")) {
        handle_models(c);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/transcripts")) {
        handle_transcripts(c);
    } else if (!strcmp(method, "GET") &&
               !strncmp(path, "/transcript", 11)) {
        handle_transcript(c, path);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/progress")) {
        handle_progress(c);
    } else {
        send_404(c);
    }
    closesocket(c);
}

static DWORD WINAPI client_thread(LPVOID arg)
{
    SOCKET c = (SOCKET)(SIZE_T)arg;
    handle_client(c);
    return 0;
}

static DWORD WINAPI accept_loop(LPVOID arg)
{
    (void)arg;
    while (g_running) {
        SOCKET c = accept(g_listen, NULL, NULL);
        if (c == INVALID_SOCKET) break;
        HANDLE t = CreateThread(NULL, 0, client_thread,
                                (LPVOID)(SIZE_T)c, 0, NULL);
        if (t) CloseHandle(t);
        else closesocket(c);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
static int server_start(void)
{
    if (g_running) return 0;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) { WSACleanup(); return -1; }
    int yes = 1;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(TRANSCRIBE_PORT);
    if (bind(g_listen, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
        WSACleanup();
        return -1;
    }
    listen(g_listen, 8);
    InterlockedExchange(&g_running, 1);
    g_thread = CreateThread(NULL, 0, accept_loop, NULL, 0, NULL);
    return 0;
}

static void server_stop(void)
{
    if (!g_running) return;
    InterlockedExchange(&g_running, 0);
    if (g_listen != INVALID_SOCKET) {
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
    }
    if (g_thread) {
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    WSACleanup();
}

/* ------------------------------------------------------------------ */
static const char* pl_name(void) { return "Transcribe (Whisper)"; }
static const char* pl_version(void)
{
#ifdef MP_BUILD_VERSION
    return MP_BUILD_VERSION;
#else
    return "1.0";
#endif
}
static const char* pl_description(void)
{
    return "Offline speech-to-text transcription via whisper.cpp "
           "(port 8083)";
}
static unsigned pl_type(void) { return MP_PLUGIN_SERVICE; }

static int pl_init(mp_plugin* self, const mp_host_api* host)
{
    (void)self;
    g_h = host;
    InitializeCriticalSection(&g_last_lock);
    return 0;
}

static void pl_destroy(mp_plugin* self)
{
    (void)self;
    server_stop();
    g_h = NULL;
}

static void pl_service(mp_plugin* self, int event, void* data)
{
    (void)data;
    if (!g_h) return;
    if (event != MP_SERVICE_WEB_APPLY && event != MP_SERVICE_CLICK) return;
    if (self->enabled) {
        if (!g_running) {
            if (server_start() == 0) {
                log_line("Transcribe (Whisper) listening on port 8083");
            } else {
                log_line("Transcribe (Whisper): port unavailable");
            }
        }
    } else {
        server_stop();
    }
}

static const mp_plugin_api g_api = {
    MP_PLUGIN_API_VERSION,
    pl_name, pl_version, pl_description, pl_type,
    pl_init, pl_destroy,
    NULL, NULL, NULL, NULL,   /* process, audio_frames, render, apply_skin */
    pl_service, NULL          /* service, get_title */
};

const mp_plugin_api* mp_plugin_entry(void) { return &g_api; }
