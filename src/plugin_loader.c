/*
 * Cantus — chargeur de plugins
 * Scanne le répertoire "plugins/" (à côté de l'exe), charge chaque DLL
 * exportant mp_plugin_entry et l'enregistre. Rechargement à chaud via
 * le menu Plugins > Recharger. Chemins en UTF-16, logs en UTF-8.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plugin_loader.h"

#define MP_MAX_PLUGINS 32

static mp_plugin g_plugins[MP_MAX_PLUGINS];
static int g_count = 0;
static const mp_host_api* g_host = NULL;

/* convertit un nom UTF-16 en UTF-8 pour le journal */
static void name_to_utf8(const wchar_t* in, char* out, int out_bytes)
{
    WideCharToMultiByte(CP_UTF8, 0, in, -1, out, out_bytes, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* Activation persistée : %APPDATA%\Cantus\plugins.ini            */
/* ------------------------------------------------------------------ */
static void cfg_path(wchar_t* out, int chars)
{
    out[0] = 0;
    DWORD n = GetEnvironmentVariableW(L"APPDATA", out, (DWORD)chars);
    if (n == 0 || n >= (DWORD)chars) {
        /* %APPDATA% absent : repli sur le dossier de l'exe */
        GetModuleFileNameW(NULL, out, (DWORD)chars);
        wchar_t* slash = wcsrchr(out, L'\\');
        if (slash) *slash = 0;
    }
    wcscat(out, L"\\Cantus");
    CreateDirectoryW(out, NULL);
    wcscat(out, L"\\plugins.ini");
}

/* 1 si le plugin est activé (défaut : activé) */
static int cfg_get(const char* key)
{
    wchar_t path[MAX_PATH];
    cfg_path(path, MAX_PATH);
    FILE* f = _wfopen(path, L"r");
    if (!f) return 1;
    char line[512];
    int v = 1;
    while (fgets(line, sizeof(line), f)) {
        char k[256];
        int val = 0;
        if (sscanf(line, "%255[^=]=%d", k, &val) == 2 && !strcmp(k, key)) {
            v = val ? 1 : 0;
            break;
        }
    }
    fclose(f);
    return v;
}

static void cfg_set(const char* key, int on)
{
    wchar_t path[MAX_PATH];
    cfg_path(path, MAX_PATH);
    /* fichier relu en entier : aucune ligne ne doit être perdue */
    char* old = NULL;
    FILE* f = _wfopen(path, L"rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        old = (char*)calloc(1, (size_t)(sz > 0 ? sz : 0) + 1);
        size_t rd = old && sz > 0 ? fread(old, 1, (size_t)sz, f) : 0;
        fclose(f);
        if (!old || (long)rd != sz) { free(old); return; }
    }
    FILE* out = _wfopen(path, L"w");
    if (!out) { free(old); return; }
    int written = 0;
    for (char* line = old ? strtok(old, "\r\n") : NULL; line;
         line = strtok(NULL, "\r\n")) {
        char k[256];
        int val;
        if (sscanf(line, "%255[^=]=%d", k, &val) == 2 && !strcmp(k, key)) {
            if (!written) fprintf(out, "%s=%d\n", key, on ? 1 : 0);
            written = 1;
        } else {
            fprintf(out, "%s\n", line);
        }
    }
    free(old);
    if (!written) fprintf(out, "%s=%d\n", key, on ? 1 : 0);
    fclose(out);
}

/* 1 si le plugin est visible dans le menu Plugins (clé "key.vis",
 * défaut : visible) */
static int cfg_get_vis(const char* key)
{
    char k[320];
    _snprintf(k, sizeof(k), "%s.vis", key);
    return cfg_get(k);
}

/* clé de configuration d'un plugin : nom du fichier sans ".dll" */
static void plugin_key(const wchar_t* dll_path, char* out, int out_bytes)
{
    const wchar_t* slash = wcsrchr(dll_path, L'\\');
    const wchar_t* base = slash ? slash + 1 : dll_path;
    char u8[256];
    name_to_utf8(base, u8, sizeof(u8));
    strncpy(out, u8, (size_t)out_bytes - 1);
    out[out_bytes - 1] = 0;
    char* dot = strrchr(out, '.');
    if (dot && !_stricmp(dot, ".dll")) *dot = 0;
}

static void unload(mp_plugin* p)
{
    if (p->dll) {
        if (p->api && p->api->destroy)
            p->api->destroy(p);
        FreeLibrary(p->dll);
    }
    memset(p, 0, sizeof(*p));
}

static int load_one(const wchar_t* dir, const wchar_t* name, const mp_host_api* host)
{
    char name_u8[256];
    name_to_utf8(name, name_u8, sizeof(name_u8));

    if (g_count >= MP_MAX_PLUGINS) return -1;

    wchar_t full[MAX_PATH];
    swprintf(full, MAX_PATH, L"%ls\\%ls", dir, name);

    /* les DLL doivent être de vraies images (magic MZ) : un fichier
     * corrompu (404 téléchargé, etc.) ne doit pas déclencher le dialog
     * système ni le chargement */
    {
        HANDLE hf = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, 0, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            char mz[2] = { 0, 0 };
            DWORD rd = 0;
            ReadFile(hf, mz, 2, &rd, NULL);
            CloseHandle(hf);
            if (rd != 2 || mz[0] != 'M' || mz[1] != 'Z') {
                char msg[512];
                _snprintf(msg, sizeof(msg),
                          "Plugin %s : invalid image (not MZ), skipped",
                          name_u8);
                if (host && host->log) host->log(msg);
                return -1;
            }
        }
    }

    HMODULE dll = LoadLibraryW(full);
    if (!dll) {
        char msg[512];
        _snprintf(msg, sizeof(msg), "Plugin %s : LoadLibrary failed (err=%lu)", name_u8, GetLastError());
        if (host && host->log) host->log(msg);
        return -1;
    }

    mp_plugin_entry_fn entry;
    /* GetProcAddress retourne FARPROC : passage par copie mémoire pour
       éviter le warning de cast de pointeur de fonction (C11) */
    FARPROC fp = GetProcAddress(dll, MP_PLUGIN_ENTRY);
    memcpy(&entry, &fp, sizeof(entry));
    if (!entry) {
        char msg[512];
        _snprintf(msg, sizeof(msg), "Plugin %s : symbol %s not found, ignored", name_u8, MP_PLUGIN_ENTRY);
        if (host && host->log) host->log(msg);
        FreeLibrary(dll);
        return -1;
    }

    const mp_plugin_api* api = entry();
    if (!api || api->api_version != MP_PLUGIN_API_VERSION || !api->name || !api->name()) {
        char msg[512];
        _snprintf(msg, sizeof(msg), "Plugin %s : incompatible API version (expected %d), ignored",
                  name_u8, MP_PLUGIN_API_VERSION);
        if (host && host->log) host->log(msg);
        FreeLibrary(dll);
        return -1;
    }

    mp_plugin* p = &g_plugins[g_count];
    memset(p, 0, sizeof(*p));
    p->dll = dll;
    p->api = api;
    wcsncpy(p->path, full, MAX_PATH - 1);
    p->path[MAX_PATH - 1] = L'\0';
    {
        char key[256];
        plugin_key(full, key, sizeof(key));
        p->enabled = cfg_get(key);
        p->visible = cfg_get_vis(key);
        if (api->type() & MP_PLUGIN_SKIN) p->visible = 1;  /* skins : toujours au menu */
    }

    if (api->init && api->init(p, host) != 0) {
        char msg[512];
        _snprintf(msg, sizeof(msg), "Plugin %s : init() failed, disabled", api->name());
        if (host && host->log) host->log(msg);
        p->enabled = 0;
    }

    char msg[512];
    _snprintf(msg, sizeof(msg), "Plugin loaded : %s v%s — %s",
              api->name(), api->version ? api->version() : "?",
              api->description ? api->description() : "");
    if (host && host->log) host->log(msg);

    g_count++;
    return 0;
}

/* Plugins réseau (hébergés par le CORE dans core_plugins/) : le client
 * ne doit pas les charger (double serveur, ports en conflit). */
static const char* g_net_plugins[] = {
    "webserver", "restapi", "upnp", "rtp", "multiroom", NULL
};

static int is_net_plugin(const wchar_t* dll_name)
{
    char b[64];
    WideCharToMultiByte(CP_UTF8, 0, dll_name, -1, b, sizeof(b), NULL, NULL);
    char* dot = strrchr(b, '.');
    if (dot) *dot = 0;
    for (int i = 0; g_net_plugins[i]; i++)
        if (!_stricmp(b, g_net_plugins[i])) return 1;
    return 0;
}

/* Analyse un répertoire <dir> (UTF-16) et charge chaque DLL exportant
 * mp_plugin_entry. net_services = 0 : les plugins réseau sont ignorés
 * (client) ; 1 : ils sont chargés (core). */
static void scan_dir(const wchar_t* dir, const mp_host_api* host,
                     int net_services)
{
    wchar_t pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;

    /* DLL mises de côté par la dernière mise à jour */
    swprintf(pattern, MAX_PATH, L"%ls\\*.dll.old", dir);
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t old[MAX_PATH * 2];
            swprintf(old, MAX_PATH * 2, L"%ls\\%ls", dir, fd.cFileName);
            DeleteFileW(old);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    swprintf(pattern, MAX_PATH, L"%ls\\*.dll", dir);
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        if (host && host->log) host->log("No plugin found (plugins/ folder empty or missing)");
        return;
    }
    do {
        if (!net_services && is_net_plugin(fd.cFileName)) continue;
        load_one(dir, fd.cFileName, host);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void mp_plugins_scan(const wchar_t* dir, const wchar_t* skins_dir,
                     const mp_host_api* host, int net_services)
{
    /* décharge tout d'abord */
    for (int i = 0; i < g_count; i++) unload(&g_plugins[i]);
    g_count = 0;
    g_host = host;

    scan_dir(dir, host, net_services);         /* plugins/ */
    if (skins_dir && skins_dir[0])
        scan_dir(skins_dir, host, net_services); /* skins/ (à côté de l'exe) */
}

int mp_plugins_count(void) { return g_count; }

mp_plugin* mp_plugins_get(int i)
{
    if (i < 0 || i >= g_count) return NULL;
    return &g_plugins[i];
}

/* Décharge un plugin (FreeLibrary) et le retire de la liste. L'appelant
 * supprime ensuite le fichier (Settings ▸ Plugins… ▸ Delete). */
void mp_plugins_unload(int i)
{
    if (i < 0 || i >= g_count) return;
    mp_plugin* p = &g_plugins[i];
    if (p->dll) FreeLibrary((HMODULE)p->dll);
    p->dll = NULL;
    p->api = NULL;
    for (int j = i; j < g_count - 1; j++)
        g_plugins[j] = g_plugins[j + 1];
    g_count--;
}

void mp_plugins_set_enabled(int i, int on)
{
    mp_plugin* p = mp_plugins_get(i);
    if (!p) return;
    p->enabled = on ? 1 : 0;
    char key[256];
    plugin_key(p->path, key, sizeof(key));
    cfg_set(key, p->enabled);
}

int mp_plugins_is_visible(int i)
{
    mp_plugin* p = mp_plugins_get(i);
    return p ? p->visible : 0;
}

void mp_plugins_set_visible(int i, int on)
{
    mp_plugin* p = mp_plugins_get(i);
    if (!p) return;
    p->visible = on ? 1 : 0;
    char key[256];
    plugin_key(p->path, key, sizeof(key));
    char k[320];
    _snprintf(k, sizeof(k), "%s.vis", key);
    cfg_set(k, p->visible);
}

/* Diffuse un événement aux plugins SERVICE actifs. */
void mp_plugins_service(int event, void* data)
{
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_SERVICE)) continue;
        if (p->api->service) p->api->service(p, event, data);
    }
}

/* Titre (métadonnées) d'un fichier : premier plugin SERVICE actif. */
const char* mp_plugins_get_title(const char* path)
{
    return mp_plugins_get_metadata(path, "title");
}

/* ------------------------------------------------------------------ */
/* Mises à jour des plugins : manifeste plugins.json sur GitHub.       */
/* Chaque plugin a une version "core.NNN" (ex. 2026.08.034-c1.002) :   */
/* seul le plugin (la DLL) est téléchargé, pas le programme.           */
/* ------------------------------------------------------------------ */
#include <shlobj.h>
#include "http_fetch.h"
#include "json_mini.h"

#ifndef PLUGIN_MANIFEST_URL   /* remplaçable par les tests */
#define PLUGIN_MANIFEST_URL \
    L"https://raw.githubusercontent.com/LostInTheBugs/Cantus/master/repo/plugins.json"
#endif

/* Canal pre-release ? (lecture locale de upd.txt : le moteur ne linke
 * pas repo.c/update.c) */
static int pre_channel_local(void)
{
    wchar_t path[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, path) != S_OK)
        return 0;
    wcscat_s(path, MAX_PATH, L"\\Cantus\\upd.txt");
    FILE* f = _wfopen(path, L"r");
    if (!f) return 0;
    char buf[256];
    int pre = 0;
    while (fgets(buf, sizeof(buf), f)) {
        if (strncmp(buf, "channel=1", 9) == 0) { pre = 1; break; }
    }
    fclose(f);
    return pre;
}

/* manifeste selon le canal de mise à jour (pre-release → branche
 * pre-release) ; la branche peut ne pas exister : 404 géré plus bas */
static const wchar_t* plugin_manifest_url(void)
{
    if (pre_channel_local())
        return L"https://raw.githubusercontent.com/LostInTheBugs/"
               L"Cantus/pre-release/repo/plugins.json";
    return PLUGIN_MANIFEST_URL;
}

/* 1 si la version `b` ("AAAA.MM.NNN[-cX]") est plus récente que `a`.
 * Une version locale en avance n'est jamais remplacée. */
static int version_newer(const char* a, const char* b)
{
    int x[4] = { 0 }, y[4] = { 0 };
    if (sscanf(a, "%d.%d.%d-c%d", &x[0], &x[1], &x[2], &x[3]) < 3 ||
        sscanf(b, "%d.%d.%d-c%d", &y[0], &y[1], &y[2], &y[3]) < 3)
        return 0;
    for (int i = 0; i < 4; i++)
        if (x[i] != y[i]) return y[i] > x[i];
    return 0;
}

/* Plugin chargé correspondant à une entrée du manifeste : "bin/skins/x.dll"
 * désigne …\\skins\\x.dll. NULL si ce plugin n'est pas installé. */
static const mp_plugin* find_by_file(const char* file)
{
    wchar_t rel[256];
    if (!MultiByteToWideChar(CP_UTF8, 0, file, -1, rel, 256)) return NULL;
    for (wchar_t* c = rel; *c; c++) if (*c == L'/') *c = L'\\';
    const wchar_t* tail = wcsncmp(rel, L"bin\\", 4) ? rel : rel + 3;
    size_t tl = wcslen(tail);
    for (int i = 0; i < g_count; i++) {
        size_t pl = wcslen(g_plugins[i].path);
        if (g_plugins[i].api && pl > tl &&
            !_wcsicmp(g_plugins[i].path + pl - tl, tail))
            return &g_plugins[i];
    }
    return NULL;
}

int mp_plugins_check_updates(void)
{
    char* json = NULL;
    size_t len = 0;
    int updated = 0;
    if (http_fetch(plugin_manifest_url(), 15000, &json, &len) != 0) return 0;
    for (const char* e = json_first(json_get(json, "plugins")); e;
         e = json_next(e)) {
        char file[256], ver[64], url[768];
        json_string(json_get(e, "file"), file, sizeof(file));
        json_string(json_get(e, "version"), ver, sizeof(ver));
        json_string(json_get(e, "url"), url, sizeof(url));
        const mp_plugin* p = file[0] && url[0] ? find_by_file(file) : NULL;
        if (!p || !p->api->version || !version_newer(p->api->version(), ver))
            continue;
        wchar_t wurl[800], dest[MAX_PATH];
        wcscpy(dest, p->path);
        MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 800);
        char* dll = NULL;
        size_t dl = 0;
        int ok = http_fetch(wurl, 15000, &dll, &dl) == 0 && dl > 1024 &&
                 dll[0] == 'M' && dll[1] == 'Z';
        /* même fichier sous un numéro mal tenu : rien à installer */
        int same = ok && file_same(dest, dll, dl);
        if (ok && !same) ok = file_install(dest, dll, dl, 1) == 0;
        free(dll);
        if (same) continue;
        char msg[512];
        _snprintf(msg, sizeof(msg), ok
                      ? "Plugin updated: %s -> %s (restart to load)"
                      : "Plugin update failed: %s -> %s", file, ver);
        msg[sizeof(msg) - 1] = 0;
        if (g_host && g_host->log) g_host->log(msg);
        updated += ok;
    }
    free(json);
    return updated;
}

/* Métadonnée d'un fichier : premier plugin SERVICE actif. Les plugins
 * gardent leurs tags dans des tampons statiques : on les appelle un
 * thread à la fois et on renvoie une copie (64 emplacements tournants). */
const char* mp_plugins_get_metadata(const char* path, const char* field)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static char slots[64][512];
    static unsigned next = 0;
    if (!field) return NULL;
    char* out = NULL;
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < g_count && !out; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_SERVICE)) continue;
        if (p->api->get_metadata) {
            const char* v = p->api->get_metadata(p, path, field);
            if (v && v[0]) {
                out = slots[next++ % 64];
                strncpy(out, v, sizeof(slots[0]) - 1);
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return out;
}

/* Applique les peaux des plugins de type SKIN actifs (appelé par l'UI).
 * Aucun skin actif → palette par défaut de l'hôte. */
void mp_plugins_apply_skins(void* hwnd)
{
    int applied = 0;
    /* remise à zéro : sans cela, un skin hérite des réglages du
     * précédent (zone visuelle, image de fond, menu caché…) */
    if (g_host) {
        if (g_host->skin_set_bg)          g_host->skin_set_bg("");
        if (g_host->skin_set_visual_rect) g_host->skin_set_visual_rect(-1, -1, 0, 0);
        if (g_host->skin_set_layout)      g_host->skin_set_layout(1, 0, 1);
        if (g_host->skin_set_window_size) g_host->skin_set_window_size(0, 0, 0);
    }
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_SKIN)) continue;
        if (p->api->apply_skin) {
            p->api->apply_skin(p, hwnd);
            applied = 1;
            break;   /* un seul skin actif (radio) */
        }
    }
    if (!applied && g_host && g_host->skin_set_colors) {
        /* palette par défaut */
        mp_skin_colors def = {
            RGB(255, 255, 255), RGB(30, 30, 30),
            RGB(238, 240, 246), RGB(210, 214, 224),
            RGB(52, 120, 246), RGB(226, 66, 56),
            RGB(230, 126, 34), RGB(110, 118, 136),
            RGB(205, 210, 222), RGB(120, 126, 140),
            RGB(255, 255, 255), RGB(28, 30, 38),
            RGB(92, 98, 116)
        };
        g_host->skin_set_colors(&def);
    }
    if (!applied && g_host && g_host->skin_set_bg) g_host->skin_set_bg("");
    if (!applied && g_host && g_host->skin_set_layout)
        g_host->skin_set_layout(1, 0, 1);
    if (!applied && g_host && g_host->skin_set_visual_rect)
        g_host->skin_set_visual_rect(-1, -1, -1, -1);
    if (!applied && g_host && g_host->skin_set_window_size)
        g_host->skin_set_window_size(0, 0, 0);
}

void mp_plugins_audio_process(float* samples, unsigned frames,
                              unsigned channels, unsigned sample_rate)
{
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_AUDIO_EFFECT)) continue;
        if (p->api->process)
            p->api->process(p, samples, frames, channels, sample_rate);
    }
}

void mp_plugins_audio_frames(const float* samples, unsigned frames,
                             unsigned channels, unsigned sample_rate)
{
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (p->api->audio_frames)
            p->api->audio_frames(p, samples, frames, channels, sample_rate);
    }
}

int mp_plugins_has_visual(void)
{
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_VISUAL)) continue;
        if (p->api->render) return 1;
    }
    return 0;
}

/* Appelle le hook render() du premier plugin visuel actif (thread UI).
 * Un seul visuel est affiché à la fois : le premier de la liste (on peut
 * choisir lequel en activant/désactivant les plugins via le menu). */
void mp_plugins_visual_render(void* hdc, int width, int height)
{
    for (int i = 0; i < g_count; i++) {
        mp_plugin* p = &g_plugins[i];
        if (!p->enabled || !p->api) continue;
        if (!(p->api->type() & MP_PLUGIN_VISUAL)) continue;
        if (p->api->render) {
            p->api->render(p, hdc, width, height);
            return;
        }
    }
}

void mp_plugins_shutdown(void)
{
    for (int i = 0; i < g_count; i++) unload(&g_plugins[i]);
    g_count = 0;
}
