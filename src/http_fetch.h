/* src/http_fetch.h — téléchargement HTTP(S) complet en mémoire (WinINet).
 *
 * Une connexion coupée ne doit jamais passer pour un fichier entier : le
 * code HTTP et la longueur annoncée par le serveur sont vérifiés.
 * Header-only : partagé par le client, le moteur et le lanceur. */
#ifndef MP_HTTP_FETCH_H
#define MP_HTTP_FETCH_H

#include <windows.h>
#include <wininet.h>
#include <stdlib.h>
#include <string.h>

/* Télécharge url dans *body (malloc, terminé par \0 ; à libérer).
 * Retourne 0, ou -1 (réseau, code autre que 200, réponse incomplète). */
static inline int http_fetch(const wchar_t* url, DWORD timeout_ms,
                             char** body, size_t* len)
{
    *body = NULL;
    *len = 0;
    HINTERNET inet = InternetOpenW(L"Cantus", INTERNET_OPEN_TYPE_PRECONFIG,
                                   NULL, NULL, 0);
    if (!inet) return -1;
    InternetSetOptionW(inet, INTERNET_OPTION_CONNECT_TIMEOUT,
                       &timeout_ms, sizeof(timeout_ms));
    InternetSetOptionW(inet, INTERNET_OPTION_RECEIVE_TIMEOUT,
                       &timeout_ms, sizeof(timeout_ms));
    HINTERNET h = InternetOpenUrlW(inet, url, NULL, 0,
                                   INTERNET_FLAG_RELOAD |
                                   INTERNET_FLAG_NO_CACHE_WRITE, 0);
    char*  buf = NULL;
    size_t n = 0, cap = 0;
    int ok = 0;
    if (h) {
        DWORD code = 0, sz = sizeof(code);
        ok = HttpQueryInfoW(h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                            &code, &sz, NULL) && code == 200;
        DWORD want = 0;
        sz = sizeof(want);
        int has_len = HttpQueryInfoW(h, HTTP_QUERY_CONTENT_LENGTH |
                                     HTTP_QUERY_FLAG_NUMBER, &want, &sz, NULL);
        while (ok) {
            if (n + 65536 + 1 > cap) {
                size_t nc = (n + 65536 + 1) * 2;
                char* nb = (char*)realloc(buf, nc);
                if (!nb) { ok = 0; break; }
                buf = nb;
                cap = nc;
            }
            DWORD rd = 0;
            if (!InternetReadFile(h, buf + n, 65536, &rd)) { ok = 0; break; }
            if (rd == 0) break;
            n += rd;
        }
        if (ok && has_len && n != want) ok = 0;
        InternetCloseHandle(h);
    }
    InternetCloseHandle(inet);
    if (!ok) { free(buf); return -1; }
    buf[n] = 0;
    *body = buf;
    *len = n;
    return 0;
}

/* Écrit un fichier à côté de dest puis le met en place d'un coup : dest
 * n'est jamais à moitié écrit. move_aside = 1 : un fichier en cours
 * d'utilisation (DLL chargée) est d'abord renommé en « .old ».
 * Retourne 0 si OK, -1 sinon (dest reste alors intact). */
static inline int file_install(const wchar_t* dest, const void* data,
                               size_t len, int move_aside)
{
    wchar_t tmp[MAX_PATH * 2], old[MAX_PATH * 2];
    if (wcslen(dest) + 5 > MAX_PATH * 2) return -1;
    wcscat(wcscpy(tmp, dest), L".new");
    wcscat(wcscpy(old, dest), L".old");
    HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    DWORD wr = 0;
    BOOL ok = WriteFile(f, data, (DWORD)len, &wr, NULL) && wr == len;
    CloseHandle(f);
    if (ok && MoveFileExW(tmp, dest, MOVEFILE_REPLACE_EXISTING)) return 0;
    if (ok && move_aside &&
        MoveFileExW(dest, old, MOVEFILE_REPLACE_EXISTING)) {
        if (MoveFileExW(tmp, dest, MOVEFILE_REPLACE_EXISTING)) return 0;
        MoveFileExW(old, dest, 0);
    }
    DeleteFileW(tmp);
    return -1;
}

/* 1 si le fichier contient déjà exactement ces octets */
static inline int file_same(const wchar_t* path, const void* data, size_t len)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    int same = GetFileSize(f, NULL) == len;
    size_t off = 0;
    while (same && off < len) {
        char buf[16384];
        DWORD rd = 0;
        same = ReadFile(f, buf, sizeof(buf), &rd, NULL) && rd > 0 &&
               !memcmp(buf, (const char*)data + off, rd);
        off += rd;
    }
    CloseHandle(f);
    return same;
}

#endif /* MP_HTTP_FETCH_H */
