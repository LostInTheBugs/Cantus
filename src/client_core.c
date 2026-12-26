/* src/client_core.c — pont client → moteur (cantus-core.exe).
 *
 * Le client (Cantus.exe) :
 *   - lance le moteur au démarrage (cc_start) s'il ne tourne pas ;
 *   - pilote par POST /api/cmd (JSON, anti-CSRF) ;
 *   - lit l'état par GET /api/state (polling ~4×/s) ;
 *   - rafraîchit sa playlist locale via GET /api/plist.
 *
 * En mode service (phase 3), cc_start se contente de se connecter. */
#include <windows.h>
#include <wininet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client_core.h"
#include "config.h"
#include "json_mini.h"
#include "svc.h"
/* playlist locale du client (cache de /api/plist) */
#define PLAYLIST_MAX 4096
extern wchar_t* g_plist[PLAYLIST_MAX];
extern wchar_t* g_plist_title[PLAYLIST_MAX];   /* titres d'épisodes */
extern int g_plist_n;
extern int g_plist_idx;
extern void playlist_win_rebuild(void);   /* fenêtre playlist (main.c) */

static cc_state_t g_cc;
static int g_plist_rev = -1;        /* révision de la copie locale */
static volatile LONG g_started = 0;
static HANDLE g_core_proc = NULL;   /* processus du moteur (si lancé ici) */

/* ------------------------------------------------------------------ */
/* HTTP minimal (WinINet, tout en char : l'URL est ASCII)              */
/* ------------------------------------------------------------------ */
typedef struct {
    int    code;        /* 200, 403… */
    char*  body;        /* malloc, NUL-terminé */
    size_t len;
} http_resp;

/* Fixé par cc_start : un port changé dans les réglages ne vaut qu'au
 * prochain démarrage du moteur. */
static int g_port = CC_DEFAULT_PORT;

int cc_port(void) { return g_port; }

static http_resp cc_http2(const char* method, const char* path,
                          const char* body)
{
    http_resp r = { 0, NULL, 0 };
    HINTERNET inet = InternetOpenA("Cantus-Client/1.0",
                                   INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!inet) return r;
    DWORD to = 3000;
    InternetSetOption(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &to, sizeof(to));
    InternetSetOption(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &to, sizeof(to));

    HINTERNET conn = InternetConnectA(inet, "127.0.0.1", (INTERNET_PORT)cc_port(),
                                      NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (conn) {
        HINTERNET h = HttpOpenRequestA(conn, method, path, NULL, NULL, NULL,
                                       INTERNET_FLAG_RELOAD |
                                       INTERNET_FLAG_NO_CACHE_WRITE, 0);
        if (h) {
            BOOL ok = body
                ? HttpSendRequestA(h, "Content-Type: application/json\r\n",
                                   (DWORD)-1L, (LPVOID)body, (DWORD)strlen(body))
                : HttpSendRequestA(h, NULL, 0, NULL, 0);
            if (ok) {
                DWORD code = 0, cbs = sizeof(code);
                HttpQueryInfoA(h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                               &code, &cbs, NULL);
                r.code = (int)code;
                char buf[8192];
                DWORD rd = 0;
                size_t cap = 0;
                while (InternetReadFile(h, buf, sizeof(buf), &rd) && rd > 0) {
                    char* nb = (char*)realloc(r.body, cap + rd + 1);
                    if (!nb) break;
                    r.body = nb;
                    memcpy(r.body + cap, buf, rd);
                    cap += rd;
                    r.body[cap] = 0;
                }
                r.len = cap;
            }
            InternetCloseHandle(h);
        }
        InternetCloseHandle(conn);
    }
    InternetCloseHandle(inet);
    return r;
}

/* Pousse la configuration réseau vers le core (le core ne relit pas
 * config.yml de lui-même). */
void cc_push_web_config(int enabled, int port, const char* ips)
{
    /* ips : adresses séparées par « ; », code : lettres et chiffres
     * (aucun caractère à échapper) */
    char body[1400];
    snprintf(body, sizeof(body),
             "{\"web_enabled\":%d,\"web_port\":%d,\"web_ips\":\"%s\","
             "\"web_code\":\"%s\"}",
             enabled ? 1 : 0, port, ips ? ips : "", g_cfg.web_code);
    http_resp r = cc_http2("POST", "/api/config", body);
    free(r.body);
}

void cc_push_log_level(int lvl)
{
    char body[64];
    snprintf(body, sizeof(body), "{\"log_level\":%d}", lvl);
    http_resp r = cc_http2("POST", "/api/config", body);
    free(r.body);
}

/* ------------------------------------------------------------------ */
/* Cycle de vie du moteur                                              */
/* ------------------------------------------------------------------ */
int cc_ping(void)
{
    http_resp r = cc_http2("GET", "/health", NULL);
    int ok = (r.code == 200 && r.body && !strcmp(r.body, "ok"));
    free(r.body);
    return ok;
}

int cc_start(void)
{
    if (InterlockedCompareExchange(&g_started, 1, 0) == 1)
        return cc_ping() ? 0 : -1;

    g_port = g_cfg.svc_rest_port > 0 ? g_cfg.svc_rest_port : CC_DEFAULT_PORT;
    if (g_port != CC_DEFAULT_PORT && !cc_ping()) {
        /* moteur déjà lancé (service) avant le changement de port ? */
        int want = g_port;
        g_port = CC_DEFAULT_PORT;
        if (cc_ping()) return 0;
        g_port = want;
    }

    if (!cc_ping()) {
        /* mode service : le moteur tourne déjà comme service Windows :
         * on s'y connecte sans rien lancer */
        if (svc_running() == 1) {
            for (int i = 0; i < 50; i++) {
                if (cc_ping()) return 0;
                Sleep(200);
            }
            return -1;
        }
        /* lance cantus-core.exe à côté de l'exe */
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        wchar_t* slash = wcsrchr(exe, L'\\');
        if (slash) *slash = 0;
        wchar_t core[MAX_PATH];
        swprintf(core, MAX_PATH, L"%ls\\cantus-core.exe", exe);
        if (GetFileAttributesW(core) != INVALID_FILE_ATTRIBUTES) {
            STARTUPINFOW si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof(si));
            memset(&pi, 0, sizeof(pi));
            si.cb = sizeof(si);
            if (CreateProcessW(core, NULL, NULL, NULL, FALSE, 0, NULL, NULL,
                               &si, &pi)) {
                CloseHandle(pi.hThread);
                g_core_proc = pi.hProcess;   /* arrêt garanti à la fermeture */
            }
        }
        /* attend que le moteur réponde (jusqu'à ~10 s) */
        for (int i = 0; i < 50; i++) {
            if (cc_ping()) return 0;
            Sleep(200);
        }
        return -1;
    }
    return 0;
}

void cc_stop(void)
{
    if (!g_core_proc) {
        /* le moteur est un SERVICE Windows : on ne l'arrête pas (24/7) */
        InterlockedExchange(&g_started, 0);
        return;
    }
    /* 1) arrêt propre par l'API */
    cc_http2("POST", "/api/cmd", "{\"cmd\":\"shutdown\"}");
    /* 2) si le moteur a été lancé par CE client et ne s'arrête pas :
     * arrêt forcé (le moteur est conçu pour être relancé) */
    if (g_core_proc) {
        if (WaitForSingleObject(g_core_proc, 1500) != WAIT_OBJECT_0)
            TerminateProcess(g_core_proc, 0);
        CloseHandle(g_core_proc);
        g_core_proc = NULL;
    }
    InterlockedExchange(&g_started, 0);
}

/* Arrêt du moteur AVANT une mise à jour. cc_stop laisse le SERVICE
 * Windows tourner (24/7 voulu), mais la MAJ doit remplacer les DLL de
 * core_plugins/ : un moteur vivant (surtout un service LocalSystem que
 * le taskkill du script ne peut pas tuer sans elevation) verrouille les
 * fichiers → extraction impossible. Le shutdown REST fonctionne dans les
 * deux cas (même utilisateur ou service) : c'est l'arrêt de référence. */
void cc_stop_engine(void)
{
    cc_http2("POST", "/api/cmd", "{\"cmd\":\"shutdown\"}");
    if (g_core_proc) {
        /* moteur lancé par CE client : attendre l'arrêt propre, sinon
         * arrêt forcé (le moteur est conçu pour être relancé) */
        if (WaitForSingleObject(g_core_proc, 2000) != WAIT_OBJECT_0)
            TerminateProcess(g_core_proc, 0);
        CloseHandle(g_core_proc);
        g_core_proc = NULL;
    } else {
        /* moteur = service : attendre qu'il ne réponde plus (jusqu'à
         * ~6 s), puis repli sur un arrêt SCM propre si besoin */
        for (int i = 0; i < 30; i++) {
            if (cc_ping() == 0) break;
            Sleep(200);
        }
        if (svc_running() == 1) svc_stop();
    }
    InterlockedExchange(&g_started, 0);
}

void cc_cmd(const char* cmd)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"cmd\":\"%s\"}", cmd);
    http_resp r = cc_http2("POST", "/api/cmd", body);
    free(r.body);
}

void cc_cmd_val(const char* cmd, double value)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"cmd\":\"%s\",\"value\":%g}", cmd, value);
    http_resp r = cc_http2("POST", "/api/cmd", body);
    free(r.body);
}

void cc_cmd_raw(const char* body)
{
    http_resp r = cc_http2("POST", "/api/cmd", body);
    free(r.body);
}

void cc_cmd_path(const char* cmd, const char* path)
{
    /* échappement JSON du chemin */
    char esc[2048];
    int o = 0;
    for (const char* p = path; *p && o < (int)sizeof(esc) - 8; p++) {
        if (*p == '"' || *p == '\\') { esc[o++] = '\\'; esc[o++] = *p; }
        else esc[o++] = *p;
    }
    esc[o] = 0;
    char body[2304];
    snprintf(body, sizeof(body), "{\"cmd\":\"%s\",\"path\":\"%s\"}", cmd, esc);
    http_resp r = cc_http2("POST", "/api/cmd", body);
    free(r.body);
}

static double json_num(const char* s, const char* key, double def)
{
    return json_number(json_get(s, key), def);
}

static void json_str(const char* s, const char* key, char* out, int outsz)
{
    json_string(json_get(s, key), out, (size_t)outsz);
}

void cc_poll(void)
{
    http_resp r = cc_http2("GET", "/api/state", NULL);
    if (r.body && r.code == 200) {
        g_cc.state    = (int)json_num(r.body, "state", 0);
        g_cc.pos      = json_num(r.body, "pos", 0);
        g_cc.dur      = json_num(r.body, "dur", 0);
        g_cc.idx      = (int)json_num(r.body, "idx", -1);
        g_cc.count    = (int)json_num(r.body, "count", 0);
        g_cc.speed    = (float)json_num(r.body, "speed", 1.0);
        g_cc.shuffle  = (int)json_num(r.body, "shuffle", 0);
        json_str(r.body, "name",   g_cc.name,   sizeof(g_cc.name));
        json_str(r.body, "title",  g_cc.title,  sizeof(g_cc.title));
        json_str(r.body, "artist", g_cc.artist, sizeof(g_cc.artist));
        json_str(r.body, "album",  g_cc.album,  sizeof(g_cc.album));
        json_str(r.body, "year",   g_cc.year,   sizeof(g_cc.year));
        /* la liste du moteur a changé (« Open folder », playlist d'un
         * podcast…), même à longueur égale : synchronise la copie
         * locale et reconstruit la fenêtre */
        int rev = (int)json_num(r.body, "rev", -1);
        if (g_cc.count != g_plist_n || rev != g_plist_rev) {
            cc_plist_refresh();
            playlist_win_rebuild();
            /* l'index local doit suivre le moteur */
            if (g_cc.idx >= 0 && g_cc.idx < g_plist_n)
                g_plist_idx = g_cc.idx;
        }
    }
    free(r.body);
}

char* cc_http(const char* method, const char* path, const char* body)
{
    return cc_http2(method, path, body).body;
}

const cc_state_t* cc_state(void) { return &g_cc; }

void cc_plist_refresh(void)
{
    http_resp r = cc_http2("GET", "/api/plist", NULL);
    if (!r.body || r.code != 200) {
        { FILE* lf = _wfopen(L"logs\\cantus.log", L"a");
          if (lf) { fprintf(lf, "PLIST: http %d\n", r.code); fclose(lf); } }
        free(r.body); return;
    }
    /* {"items":["path1","path2",...],"titles":["t1",...]} — remplit le
     * cache local. Accès mono-thread (thread UI) : pas de verrou. */
    for (int i = 0; i < g_plist_n; i++) {
        free(g_plist[i]);
        if (g_plist_title[i]) { free(g_plist_title[i]); g_plist_title[i] = NULL; }
    }
    g_plist_n = 0;
    char item[MAX_PATH * 6];
    wchar_t w[MAX_PATH * 4];
    for (const char* v = json_first(json_get(r.body, "items"));
         v && g_plist_n < PLAYLIST_MAX; v = json_next(v)) {
        json_string(v, item, sizeof(item));
        if (!MultiByteToWideChar(CP_UTF8, 0, item, -1, w, MAX_PATH * 4))
            w[0] = 0;
        g_plist[g_plist_n] = _wcsdup(w);
        g_plist_title[g_plist_n] = NULL;
        if (!g_plist[g_plist_n]) break;
        g_plist_n++;
    }
    /* diagnostic : nombre d'items après refresh */
    { FILE* lf = _wfopen(L"logs\\cantus.log", L"a");
      if (lf) { fprintf(lf, "PLIST: %d items\n", g_plist_n); fclose(lf); } }
    /* titres d'épisodes : même ordre, "" si aucun */
    int i = 0;
    for (const char* v = json_first(json_get(r.body, "titles"));
         v && i < g_plist_n; v = json_next(v), i++) {
        json_string(v, item, sizeof(item));
        if (item[0] &&
            MultiByteToWideChar(CP_UTF8, 0, item, -1, w, MAX_PATH * 4))
            g_plist_title[i] = _wcsdup(w);
    }
    g_plist_rev = (int)json_num(r.body, "rev", -1);
    free(r.body);
}

const wchar_t* cc_current_path(void)
{
    if (g_plist_idx >= 0 && g_plist_idx < g_plist_n)
        return g_plist[g_plist_idx];
    return NULL;
}

/* Nom de fichier du morceau courant (sans le dossier). */
const char* cc_name(void)
{
    static char name[512];
    name[0] = 0;
    const wchar_t* full = cc_current_path();
    if (!full) return name;
    char utf8[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, full, -1, utf8, sizeof(utf8), NULL, NULL);
    const char* b = strrchr(utf8, '\\');
    snprintf(name, sizeof(name), "%s", b ? b + 1 : utf8);
    return name;
}

/* Ouvre un fichier (ou un dossier) via le moteur. Retourne 0. */
int cc_open(const char* path)
{
    cc_cmd_path("open", path);
    return 0;
}
