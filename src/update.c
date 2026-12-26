/* src/update.c — vérification de mises à jour via l'API GitHub Releases.
 *
 * La dernière release est comparée à la version locale (MP_VERSION,
 * format AAAA.MM.NNN). La requête se fait sur un thread détaché :
 * l'interface ne bloque jamais. */
#include <windows.h>
#include <wininet.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "update.h"
#include "client_core.h"
#include "http_fetch.h"
#include "json_mini.h"
#include "sha256.h"

#ifndef MP_VERSION
#define MP_VERSION "0.0.0"
#endif

/* remplaçables par les tests (tests/update_test.c) */
#ifndef API_RELEASES
#define API_RELEASES L"https://api.github.com/repos/LostInTheBugs/Cantus/releases"
#endif
#ifndef DOWNLOADS
#define DOWNLOADS L"https://github.com/LostInTheBugs/Cantus/releases/download"
#endif

static char          g_latest[32];
static char*         g_notes = NULL; /* notes des versions à venir (UTF-8) */
static volatile LONG g_checking = 0;
static int           g_mode = -1;   /* cache : 0 désactivé, 1 auto, 2 manuel, 3 autonome */
static int           g_type = -1;   /* 0 toutes, 1 correctives (-cX) */
static int           g_lag = -1;    /* jours : 0, 1, 7, 30 */
static int           g_plugins = -1; /* 0 seul, 1 plugins avec le programme */
static int           g_channel = -1; /* 0 release (stable), 1 pre-release (test) */
static int           g_interval = -1; /* minutes entre deux vérifications ; 0 = au démarrage seulement */

/* ------------------------------------------------------------------ */
/* Comparaison de versions "AAAA.MM.NNN[-cX][-pre]"                     */
/*   pairs (NNN) : releases (2026.08.100) + hotfix (2026.08.100-c1)     */
/*   impairs : tests (2026.08.101-pre) + hotfix (2026.08.101-c1-pre)    */
/* ------------------------------------------------------------------ */
static int parse_ver(const char* s, int* y, int* m, int* r, int* c,
                     int* pre)
{
    *c = 0;
    *pre = 0;
    if (sscanf(s, "%d.%d.%d-c%d", y, m, r, c) == 4) {
        /* -cX ou -cX-pre */
        const char* tail = strstr(s, "-c");
        if (tail && strstr(tail, "-pre")) *pre = 1;
        return 1;
    }
    if (sscanf(s, "%d.%d.%d", y, m, r) == 3) {
        /* rien ou -pre */
        const char* tail = strstr(s, "-");
        if (tail && !strncmp(tail, "-pre", 4)) *pre = 1;
        return 1;
    }
    return 0;
}

/* niveau du suffixe : rien < -pre < -cX < -cX-pre */
static int suffix_level(int c, int pre)
{
    if (c > 0) return pre ? 3 : 2;
    return pre ? 1 : 0;
}

/* retourne 1 si `lat` est plus récente que `cur`, sinon 0 */
static int cmp_ver(const char* cur, const char* lat)
{
    int cy, cm, cr, cc, ly, lm, lr, lc;
    int cpre = 0, lpre = 0;
    if (!parse_ver(cur, &cy, &cm, &cr, &cc, &cpre) ||
        !parse_ver(lat, &ly, &lm, &lr, &lc, &lpre))
        return 0;
    if (ly != cy) return ly > cy ? 1 : 0;
    if (lm != cm) return lm > cm ? 1 : 0;
    if (lr != cr) return lr > cr ? 1 : 0;
    {
        int cl = suffix_level(cc, cpre);
        int ll = suffix_level(lc, lpre);
        if (ll != cl) return ll > cl ? 1 : 0;
        return lc > cc ? 1 : 0;
    }
}

/* ------------------------------------------------------------------ */
/* Préférence « vérifier au démarrage » (fichier %APPDATA%\Cantus) */
/* ------------------------------------------------------------------ */
static void appdata_path(wchar_t* out, size_t cap, const wchar_t* file)
{
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, out) == S_OK) {
        wcscat_s(out, cap, L"\\Cantus");
        CreateDirectoryW(out, NULL);
        wcscat_s(out, cap, file);
    } else {
        wcscpy_s(out, cap, file);
    }
}

static void cfg_save(void)
{
    wchar_t path[MAX_PATH];
    appdata_path(path, MAX_PATH, L"\\upd.txt");
    FILE* f = _wfopen(path, L"wb");
    if (f) {
        fprintf(f, "mode=%d\ntype=%d\nlag=%d\nplugins=%d\nchannel=%d\ninterval=%d\n",
                g_mode, g_type, g_lag, g_plugins > 0 ? 1 : 0,
                g_channel > 0 ? 1 : 0, g_interval);
        fclose(f);
    }
}

static void cfg_load(void)
{
    wchar_t path[MAX_PATH];
    appdata_path(path, MAX_PATH, L"\\upd.txt");
    FILE* f = _wfopen(path, L"rb");
    g_mode = 1;                    /* défaut : automatique */
    g_type = 0;                    /* défaut : toutes les mises à jour */
    g_lag = 7;                     /* défaut : 1 semaine */
    g_plugins = 1;                 /* défaut : plugins avec le programme */
    g_channel = 0;                 /* défaut : release (stable) */
    g_interval = 60;               /* défaut : toutes les heures */
    if (f) {
        char buf[128] = "";
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        char* p;
        if ((p = strstr(buf, "mode="))) g_mode = atoi(p + 5);
        if ((p = strstr(buf, "type="))) g_type = atoi(p + 5);
        if ((p = strstr(buf, "lag=")))  g_lag  = atoi(p + 4);
        if ((p = strstr(buf, "plugins="))) g_plugins = atoi(p + 8);
        if ((p = strstr(buf, "channel="))) g_channel = atoi(p + 8);
        if ((p = strstr(buf, "interval="))) g_interval = atoi(p + 9);
        if (g_interval < 0) g_interval = 60;
        if (!strstr(buf, "mode=")) {
            /* ancien format : un seul caractère '0'/'1'/'2' */
            int c = buf[0];
            g_mode = (c == '0' || c == '2') ? 2 : 1;
        }
    }
}

int mp_update_get_mode(void)
{
    if (g_mode < 0) cfg_load();
    return g_mode;
}

void mp_update_set_mode(int mode)
{
    if (mode < 0 || mode > 3) return;
    g_mode = mode;
    cfg_save();
}

int mp_update_get_type(void)
{
    if (g_type < 0) cfg_load();
    return g_type;
}

void mp_update_set_type(int type)
{
    g_type = type ? 1 : 0;
    cfg_save();
}

int mp_update_get_plugins(void)
{
    if (g_plugins < 0) cfg_load();
    return g_plugins > 0 ? 1 : 0;
}

void mp_update_set_plugins(int on)
{
    g_plugins = on ? 1 : 0;
    cfg_save();
}

int mp_update_get_channel(void)
{
    if (g_channel < 0) cfg_load();
    return g_channel > 0 ? 1 : 0;
}

void mp_update_set_channel(int ch)
{
    g_channel = ch ? 1 : 0;
    cfg_save();
}

int mp_update_get_interval(void)
{
    if (g_interval < 0) cfg_load();
    return g_interval;
}

void mp_update_set_interval(int minutes)
{
    if (minutes < 0) minutes = 0;
    g_interval = minutes;
    cfg_save();
}

int mp_update_get_lag(void)
{
    if (g_lag < 0) cfg_load();
    return g_lag;
}

void mp_update_set_lag(int days)
{
    if (days < 0) days = 0;
    g_lag = days;
    cfg_save();
}

int mp_update_auto_enabled(void)
{
    return mp_update_get_mode() == 1;
}

void mp_update_set_auto(int on)
{
    mp_update_set_mode(on ? 1 : 2);
}

/* ------------------------------------------------------------------ */
/* Versions ignorées (skip.txt) : l'utilisateur a refusé une version,  */
/* seules les suivantes seront proposées                               */
/* ------------------------------------------------------------------ */
static int is_skipped(const char* ver)
{
    wchar_t path[MAX_PATH];
    appdata_path(path, MAX_PATH, L"\\skip.txt");
    FILE* f = _wfopen(path, L"r");
    if (!f) return 0;
    char line[256];
    int skip = 0;
    while (fgets(line, sizeof(line), f)) {
        char v[64];
        if (sscanf(line, "%63s", v) == 1 && !strcmp(v, ver)) { skip = 1; break; }
    }
    fclose(f);
    return skip;
}

void mp_update_skip(const char* ver)
{
    wchar_t path[MAX_PATH];
    appdata_path(path, MAX_PATH, L"\\skip.txt");
    FILE* f = _wfopen(path, L"a");
    if (f) {
        fprintf(f, "%s\n", ver);
        fclose(f);
    }
}

/* Taille et empreinte SHA-256 publiées par GitHub pour un fichier d'une
 * release. Retourne 0 si les deux sont connues. */
static int release_asset(const char* tag, const char* name,
                         double* size, char sha[65])
{
    wchar_t url[256];
    swprintf(url, 256, API_RELEASES L"/tags/%hs", tag);
    char* json = NULL;
    size_t len = 0;
    if (http_fetch(url, 15000, &json, &len) != 0) return -1;
    int rc = -1;
    for (const char* a = json_first(json_get(json, "assets")); a;
         a = json_next(a)) {
        char n[128], digest[128];
        json_string(json_get(a, "name"), n, sizeof(n));
        if (strcmp(n, name) != 0) continue;
        json_string(json_get(a, "digest"), digest, sizeof(digest));
        *size = json_number(json_get(a, "size"), -1);
        if (!strncmp(digest, "sha256:", 7) && strlen(digest) == 7 + 64) {
            memcpy(sha, digest + 7, 65);
            rc = 0;
        }
        break;
    }
    free(json);
    return rc;
}

/* Télécharge le zip d'une release GitHub vers out_path. Le fichier n'est
 * écrit que s'il correspond exactement à celui qui a été publié (taille
 * et SHA-256) : une archive tronquée ou altérée n'est jamais déployée. */
int mp_update_download(const char* tag, const wchar_t* out_path)
{
    char name[96], want[65], got[65];
    double size = -1;
    snprintf(name, sizeof(name), "Cantus-%s-win64.zip", tag);
    if (release_asset(tag, name, &size, want) != 0) return -1;

    wchar_t url[512];
    swprintf(url, 512,
        DOWNLOADS L"/%hs/%hs",
        tag, name);
    char* body = NULL;
    size_t len = 0;
    if (http_fetch(url, 60000, &body, &len) != 0) return -1;
    int rc = -1;
    if ((double)len == size && sha256_hex(body, len, got) == 0 &&
        !_stricmp(got, want))
        rc = file_install(out_path, body, len, 0);
    free(body);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Thread de vérification                                              */
/* ------------------------------------------------------------------ */
typedef struct {
    HWND hwnd;
    int  manual;
} upd_ctx;

/* ------------------------------------------------------------------ */
/* Filtres : type (toutes / correctives) et délai (lag)                */
/* ------------------------------------------------------------------ */
static int update_allowed(const char* ver)
{
    /* correctives seulement : la release doit porter un -cX */
    if (mp_update_get_type() == 1) {
        int y, m, r, c, pre;
        if (!parse_ver(ver, &y, &m, &r, &c, &pre) || c == 0) return 0;
    }
    return 1;
}

/* "2026-08-04T09:13:13Z" → temps UNIX (UTC) */
static time_t parse_iso8601(const char* s)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6)
        return 0;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    return _mkgmtime(&t);
}

static int update_in_lag(const char* published_at, int lag_days)
{
    if (lag_days <= 0) return 0;
    time_t rel = parse_iso8601(published_at);
    if (rel <= 0) return 0;
    return (time(NULL) - rel) < (time_t)lag_days * 86400;
}

/* Ajoute "── version ──\r\nnotes\r\n\r\n" à *notes */
static void notes_add(char** notes, size_t* n, const char* tag,
                      const char* release)
{
    const char* v = json_get(release, "body");
    /* un texte JSON décodé n'est jamais plus long que sa source ; un \n
     * seul devient \r\n (champ d'édition Windows) */
    const char* end = v ? json_skip(v) : NULL;
    size_t cap = end ? (size_t)(end - v) + 1 : 1;
    char* body = (char*)malloc(cap);
    char* nb = (char*)realloc(*notes, *n + cap * 2 + strlen(tag) + 32);
    if (nb) *notes = nb;
    if (!body || !nb) { free(body); return; }
    json_string(end ? v : NULL, body, cap);
    *n += (size_t)sprintf(nb + *n, "=== %s ===\r\n", tag);
    for (const char* p = body; *p; p++) {
        if (*p == '\r') continue;
        if (*p == '\n') nb[(*n)++] = '\r';
        nb[(*n)++] = *p;
    }
    memcpy(nb + *n, "\r\n\r\n", 5);
    *n += 4;
    free(body);
}

static DWORD WINAPI upd_thread(LPVOID arg)
{
    upd_ctx* ctx = (upd_ctx*)arg;
    HWND hwnd = ctx->hwnd;
    int  manual = ctx->manual;
    int  state = 2;                    /* erreur par défaut */
    g_latest[0] = 0;

    char* json = NULL;
    size_t len = 0;
    if (http_fetch(API_RELEASES L"?per_page=30", 15000, &json, &len) == 0) {
        /* toute la liste est lue : le tri de GitHub n'est pas garanti
         * juste après une publication */
        char published[40] = "";
        char* notes = NULL;
        size_t nn = 0;
        struct { char tag[32]; const char* json; } newer[30];
        int nnew = 0;
        for (const char* r = json_first(json); r; r = json_next(r)) {
            char tag[32], date[40];
            json_string(json_get(r, "tag_name"), tag, sizeof(tag));
            json_string(json_get(r, "published_at"), date, sizeof(date));
            /* canal stable : pas de pre-release */
            if (!tag[0] || json_number(json_get(r, "draft"), 0) ||
                (mp_update_get_channel() != 1 &&
                 json_number(json_get(r, "prerelease"), 0)))
                continue;
            if (cmp_ver(MP_VERSION, tag) && nnew < 30) {
                /* tri par insertion, de la plus récente à la plus ancienne */
                int k = nnew++;
                for (; k > 0 && cmp_ver(newer[k - 1].tag, tag); k--)
                    newer[k] = newer[k - 1];
                strcpy(newer[k].tag, tag);
                newer[k].json = r;
            }
            if (!g_latest[0] || cmp_ver(g_latest, tag)) {
                strcpy(g_latest, tag);
                strcpy(published, date);
            }
        }
        for (int i = 0; i < nnew; i++)
            notes_add(&notes, &nn, newer[i].tag, newer[i].json);
        /* lu par l'interface après MP_UPDATE_DONE seulement, et une seule
         * vérification tourne à la fois */
        free(g_notes);
        g_notes = notes;
        if (g_latest[0]) {
            state = (cmp_ver(MP_VERSION, g_latest) &&
                     !is_skipped(g_latest) &&
                     update_allowed(g_latest)) ? 1 : 0;
            /* délai : ne pas signaler une release trop fraîche */
            if (state == 1 && update_in_lag(published, mp_update_get_lag()))
                state = 0;
        }
        free(json);
    }

    InterlockedExchange(&g_checking, 0);
    PostMessageW(hwnd, MP_UPDATE_DONE, (WPARAM)manual, (LPARAM)state);
    free(ctx);
    return 0;
}

void mp_update_check_async(HWND hwnd, int manual)
{
    if (InterlockedCompareExchange(&g_checking, 1, 0) != 0)
        return;                        /* une vérification est déjà en cours */

    upd_ctx* ctx = (upd_ctx*)malloc(sizeof(*ctx));
    if (!ctx) {
        InterlockedExchange(&g_checking, 0);
        return;
    }
    ctx->hwnd = hwnd;
    ctx->manual = manual;

    HANDLE h = CreateThread(NULL, 0, upd_thread, ctx, 0, NULL);
    if (!h) {
        free(ctx);
        InterlockedExchange(&g_checking, 0);
    } else {
        CloseHandle(h);
    }
}

const char* mp_update_latest(void) { return g_latest; }
const char* mp_update_notes(void) { return g_notes ? g_notes : ""; }

/* ------------------------------------------------------------------ */
/* Mode autonome : télécharge, déploie via un script, relance          */
/* ------------------------------------------------------------------ */
int mp_update_apply_and_restart(void)
{
    wchar_t appdir[MAX_PATH];
    GetModuleFileNameW(NULL, appdir, MAX_PATH);
    wchar_t* slash = wcsrchr(appdir, L'\\');
    if (slash) *slash = 0;

    wchar_t zip_path[MAX_PATH];
    wcscpy(zip_path, appdir);
    wcscat(zip_path, L"\\update.zip");
    if (mp_update_download(mp_update_latest(), zip_path) != 0) return -1;

    /* arrête le moteur (enfant OU service Windows) : un moteur vivant
     * verrouille les DLL de core_plugins et ferait échouer l'extraction.
     * cc_stop ne suffit pas : il laisse le SERVICE tourner (24/7 voulu) ;
     * le taskkill du script, lui, échoue sur un service LocalSystem sans
     * elevation. Le shutdown REST couvre les deux cas. */
    cc_stop_engine();

    /* script : arrête le client ET le moteur (le moteur lancé au login
     * verrouille les DLL des core_plugins et ferait échouer
     * l'extraction), extrait le zip avec tar.exe (intégré à Windows 10+,
     * pas de dépendance PowerShell), vérifie le résultat, relance, puis
     * se supprime. Le résultat est noté dans updater.log (relu au
     * démarrage suivant). */
    wchar_t bat[MAX_PATH];
    wcscpy(bat, appdir);
    wcscat(bat, L"\\updater.bat");
    FILE* f = _wfopen(bat, L"w");
    if (!f) return -1;
    fwprintf(f,
        L"@echo off\r\n"
        L"rem ===== Cantus updater =====\r\n"
        L"rem arrete le moteur : service Windows d'abord (un taskkill sans\r\n"
        L"rem elevation echoue sur un service LocalSystem), puis kill des\r\n"
        L"rem processus avec VERIFICATION (le tar ne doit jamais partir en\r\n"
        L"rem course avec un processus mourant qui verrouille ses fichiers)\r\n"
        L"sc stop CantusCore >nul 2>&1\r\n"
        L"sc stop MusicPlayerCore >nul 2>&1\r\n"   /* ancien nom (renommage 2026.09.100) */
        L"taskkill /IM Cantus.exe /F >nul 2>&1\r\n"
        L"taskkill /IM CantusApp.exe /F >nul 2>&1\r\n"
        L"taskkill /IM cantus-core.exe /F >nul 2>&1\r\n"
        L"for /l %%%%i in (1,1,10) do (\r\n"
        L"  tasklist /FI \"IMAGENAME eq CantusApp.exe\" 2>nul | find /i \"CantusApp.exe\" >nul || goto :apps_dead\r\n"
        L"  taskkill /IM CantusApp.exe /F >nul 2>&1\r\n"
        L"  ping -n 2 127.0.0.1 >nul\r\n"
        L")\r\n"
        L":apps_dead\r\n"
        L"for /l %%%%i in (1,1,10) do (\r\n"
        L"  tasklist /FI \"IMAGENAME eq cantus-core.exe\" 2>nul | find /i \"cantus-core.exe\" >nul || goto :core_dead\r\n"
        L"  taskkill /IM cantus-core.exe /F >nul 2>&1\r\n"
        L"  ping -n 2 127.0.0.1 >nul\r\n"
        L")\r\n"
        L"rem le moteur est encore vivant (service qui redemarre ?) : une\r\n"
        L"rem extraction partielle laisserait un MELANGE de versions — on\r\n"
        L"rem abandonne proprement et on relance l'appli\r\n"
        L"echo FAIL: engine still running, update aborted > updater.log\r\n"
        L"goto :relaunch\r\n"
        L":core_dead\r\n"
        L"ping -n 2 127.0.0.1 >nul\r\n"
        L"cd /d \"%~dp0\"\r\n"
        L"tar -xf update.zip >updater.err 2>&1\r\n"
        L"if errorlevel 1 (\r\n"
        L"  echo FAIL: tar errorlevel %errorlevel% > updater.log\r\n"
        L"  type updater.err >> updater.log\r\n"
        L") else (\r\n"
        L"  if exist Cantus.exe (\r\n"
        L"    setlocal enabledelayedexpansion\r\n"
        L"    set /p VER=<VERSION\r\n"
        L"    echo OK: !VER! > updater.log\r\n"
        L"  ) else (\r\n"
        L"    echo FAIL: Cantus.exe absent apres extraction >> updater.log\r\n"
        L"  )\r\n"
        L")\r\n"
        L"del update.zip >nul 2>&1\r\n"
        L"del updater.err >nul 2>&1\r\n"
        L":relaunch\r\n");
    /* relance : sans --update-plugins l'UI revient directement ; avec,
     * le client met à jour les plugins PUIS démarre l'UI (il ne sort
     * plus sans fenêtre — la relance doit TOUJOURS ramener l'appli) */
    if (mp_update_get_plugins())
        fwprintf(f, L"start \"\" \"%%~dp0Cantus.exe\" --update-plugins\r\n");
    else
        fwprintf(f, L"start \"\" \"%%~dp0Cantus.exe\"\r\n");
    fwprintf(f, L"del \"%%~f0\"\r\n");
    fclose(f);

    /* lancement direct via cmd.exe : plus fiable que ShellExecute
     * (qui peut ne pas exécuter le .bat selon le shell/l'association) ;
     * le cwd est le dossier d'installation pour que le script trouve
     * update.zip */
    wchar_t cmdline[MAX_PATH + 32];
    swprintf(cmdline, MAX_PATH + 32, L"cmd.exe /c \"%ls\"", bat);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, appdir, &si, &pi)) {
        /* repli : ShellExecute */
        SHELLEXECUTEINFOW sei;
        memset(&sei, 0, sizeof(sei));
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"open";
        sei.lpFile = bat;
        sei.lpDirectory = appdir;
        sei.nShow = SW_HIDE;
        if (!ShellExecuteExW(&sei)) return -1;
        if (sei.hProcess) CloseHandle(sei.hProcess);
        return 0;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
