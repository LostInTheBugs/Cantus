/* src/core/core_playlist.c — playlist du moteur (core).
 * Extraite de main.c : mêmes règles (scan récursif, tri, aléatoire,
 * enchaînement) mais sans UI. Protégée par un verrou : les threads
 * HTTP (/api/cmd) et le timer d'enchaînement s'y côtoient. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core_playlist.h"
#include "../player.h"
#include "../cd.h"

wchar_t* g_plist[PLAYLIST_MAX];
wchar_t* g_plist_title[PLAYLIST_MAX];   /* titre d'épisode (podcasts) */
int  g_plist_n = 0;
int  g_plist_idx = -1;
int  g_cd_mode = 0;

static int g_shuffle = 0;
static CRITICAL_SECTION g_plist_cs;    /* données (tenu brièvement) */
static CRITICAL_SECTION g_nav_cs;      /* navigation ; pris AVANT g_plist_cs */
static volatile LONG g_plist_rev = 0;

/* ------------------------------------------------------------------ */
/* Helpers UTF-8 <-> UTF-16                                            */
/* ------------------------------------------------------------------ */
static void wide_to_utf8(const wchar_t* in, char* out, int out_bytes)
{
    WideCharToMultiByte(CP_UTF8, 0, in, -1, out, out_bytes, NULL, NULL);
}

/* ------------------------------------------------------------------ */
void core_plist_init(void)
{
    InitializeCriticalSection(&g_plist_cs);
    InitializeCriticalSection(&g_nav_cs);
}

void core_plist_lock(void)   { EnterCriticalSection(&g_plist_cs); }
void core_plist_unlock(void) { LeaveCriticalSection(&g_plist_cs); }

LONG core_plist_revision(void)
{
    return InterlockedCompareExchange(&g_plist_rev, 0, 0);
}

void core_plist_clear(void)
{
    InterlockedIncrement(&g_plist_rev);
    for (int i = 0; i < g_plist_n; i++) {
        free(g_plist[i]);
        free(g_plist_title[i]);
        g_plist_title[i] = NULL;
    }
    g_plist_n = 0;
    g_plist_idx = -1;
}

void core_plist_add(const wchar_t* path)
{
    core_plist_add2(path, NULL);
}

void core_plist_add2(const wchar_t* path, const wchar_t* title)
{
    if (g_plist_n >= PLAYLIST_MAX) return;
    g_plist[g_plist_n] = _wcsdup(path);
    g_plist_title[g_plist_n] = title && title[0]
        ? _wcsdup(title) : NULL;
    if (g_plist[g_plist_n]) g_plist_n++;
    else {
        free(g_plist_title[g_plist_n]);
        g_plist_title[g_plist_n] = NULL;
    }
}

static void playlist_scan(const wchar_t* dir)
{
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                wchar_t sub[MAX_PATH];
                swprintf(sub, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
                playlist_scan(sub);
            }
        } else {
            const wchar_t* e = wcsrchr(fd.cFileName, L'.');
            if (e && (!_wcsicmp(e, L".mp3") || !_wcsicmp(e, L".mp4")) &&
                g_plist_n < PLAYLIST_MAX) {
                size_t cap = wcslen(dir) + wcslen(fd.cFileName) + 2;
                wchar_t* full = (wchar_t*)malloc(cap * sizeof(wchar_t));
                if (full) {
                    swprintf(full, cap, L"%ls\\%ls", dir, fd.cFileName);
                    g_plist[g_plist_n++] = full;
                }
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int playlist_cmp(const void* a, const void* b)
{
    return _wcsicmp(*(const wchar_t* const*)a, *(const wchar_t* const*)b);
}

/* Ouvre l'index i. Verrou de navigation tenu, pas celui des données. */
static int play_index_nav(int i)
{
    char utf8[MAX_PATH * 6];
    core_plist_lock();
    if (i < 0 || i >= g_plist_n) {
        core_plist_unlock();
        return -1;
    }
    g_plist_idx = i;
    int cd = g_cd_mode;
    if (!cd) wide_to_utf8(g_plist[i], utf8, sizeof(utf8));
    core_plist_unlock();
    if (cd) {
        /* CD audio : la piste i+1 via MCI */
        cd_play(i + 1);
        return 0;
    }
    return mp_open(utf8);
}

int core_plist_play_index(int i)
{
    EnterCriticalSection(&g_nav_cs);
    int rc = play_index_nav(i);
    LeaveCriticalSection(&g_nav_cs);
    return rc;
}

int core_plist_open_file(const char* utf8)
{
    EnterCriticalSection(&g_nav_cs);
    int rc = mp_open(utf8);
    LeaveCriticalSection(&g_nav_cs);
    return rc;
}

void core_plist_replace_begin(void)
{
    EnterCriticalSection(&g_nav_cs);
    core_plist_lock();
    core_plist_clear();
}

int core_plist_replace_end(int start)
{
    core_plist_unlock();
    int rc = start >= 0 ? play_index_nav(start) : 0;
    LeaveCriticalSection(&g_nav_cs);
    return rc;
}

int core_plist_open_folder(const wchar_t* dir)
{
    core_plist_replace_begin();
    playlist_scan(dir);
    if (g_plist_n > 0)
        qsort(g_plist, g_plist_n, sizeof(wchar_t*), playlist_cmp);
    return core_plist_replace_end(0);
}

void core_plist_set_shuffle(int on)
{
    g_shuffle = on ? 1 : 0;
}

int core_plist_get_shuffle(void)
{
    return g_shuffle;
}

static void plist_next_nav(void)
{
    core_plist_lock();
    int n = g_plist_n, cur = g_plist_idx, shuffle = g_shuffle;
    core_plist_unlock();
    if (n == 0) return;
    if (shuffle && n > 1) {
        int ni;
        do { ni = rand() % n; } while (ni == cur);
        if (play_index_nav(ni) == 0) return;
        cur = ni;
    }
    /* fichier illisible : on essaie le suivant */
    while (cur + 1 < n) {
        if (play_index_nav(++cur) == 0) return;
    }
    core_plist_lock();
    g_plist_idx = g_plist_n;           /* marque la fin de la playlist */
    core_plist_unlock();
    mp_stop();
}

void core_plist_next(void)
{
    EnterCriticalSection(&g_nav_cs);
    plist_next_nav();
    LeaveCriticalSection(&g_nav_cs);
}

void core_plist_tick(void)
{
    /* une navigation est déjà en cours : rien à enchaîner */
    if (!TryEnterCriticalSection(&g_nav_cs)) return;
    core_plist_lock();
    int active = g_plist_n > 0 && g_plist_idx >= 0 && g_plist_idx < g_plist_n;
    core_plist_unlock();
    if (active && mp_get_state() == MP_STATE_FINISHED)
        plist_next_nav();
    LeaveCriticalSection(&g_nav_cs);
}

void core_plist_prev(void)
{
    EnterCriticalSection(&g_nav_cs);
    core_plist_lock();
    int n = g_plist_n, i = g_plist_idx;
    core_plist_unlock();
    /* un tour complet au plus : une liste entièrement illisible ne doit
     * pas boucler */
    for (int tries = 0; tries < n; tries++) {
        i = i - 1 < 0 ? n - 1 : i - 1;
        if (play_index_nav(i) == 0) break;
    }
    LeaveCriticalSection(&g_nav_cs);
}
