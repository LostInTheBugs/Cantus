/* src/json_mini.h — lecture JSON minimale, sans allocation.
 * Header-only (partagé par le moteur et les plugins). On travaille sur
 * le texte d'origine : une « valeur » est un pointeur sur son premier
 * caractère. Les chaînes sont réellement parcourues : un « ] », un
 * « } » ou un nom de clé DANS un titre ne perturbe pas la lecture. */
#ifndef MP_JSON_MINI_H
#define MP_JSON_MINI_H

#include <stdlib.h>
#include <string.h>

static inline const char* json_ws(const char* p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* p sur le guillemet ouvrant : renvoie l'après-guillemet fermant. */
static inline const char* json_skip_string(const char* p)
{
    for (p++; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '"') return p + 1;
    }
    return NULL;
}

/* Saute une valeur complète ; NULL si le texte est tronqué. */
static inline const char* json_skip(const char* p)
{
    int depth = 0;
    p = json_ws(p);
    do {
        if (*p == '"') {
            p = json_skip_string(p);
            if (!p) return NULL;
        } else if (*p == '{' || *p == '[') {
            depth++;
            p++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0) return NULL;
            depth--;
            p++;
        } else if (!*p) {
            return NULL;
        } else if (depth > 0) {
            p++;
        } else {                      /* nombre, true, false, null */
            const char* s = p;
            while (*p && !strchr(",]} \t\r\n", *p)) p++;
            return p > s ? p : NULL;
        }
    } while (depth > 0);
    return p;
}

/* Valeur de la clé `key` de l'objet obj (premier niveau), ou NULL. */
static inline const char* json_get(const char* obj, const char* key)
{
    if (!obj) return NULL;
    size_t kl = strlen(key);
    const char* p = json_ws(obj);
    if (*p != '{') return NULL;
    p = json_ws(p + 1);
    while (*p == '"') {
        const char* k = p + 1;
        const char* e = json_skip_string(p);
        if (!e) return NULL;
        p = json_ws(e);
        if (*p != ':') return NULL;
        p = json_ws(p + 1);
        if ((size_t)(e - 1 - k) == kl && !memcmp(k, key, kl)) return p;
        p = json_skip(p);
        if (!p) return NULL;
        p = json_ws(p);
        if (*p != ',') return NULL;
        p = json_ws(p + 1);
    }
    return NULL;
}

/* Parcours d'un tableau : for (v = json_first(a); v; v = json_next(v)) */
static inline const char* json_first(const char* arr)
{
    if (!arr) return NULL;
    arr = json_ws(arr);
    if (*arr != '[') return NULL;
    arr = json_ws(arr + 1);
    return *arr && *arr != ']' ? arr : NULL;
}

static inline const char* json_next(const char* v)
{
    v = json_skip(v);
    if (!v) return NULL;
    v = json_ws(v);
    if (*v != ',') return NULL;
    v = json_ws(v + 1);
    return *v && *v != ']' ? v : NULL;
}

static inline unsigned json_hex4(const char* p, int* ok)
{
    unsigned v = 0;
    *ok = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        if (c >= '0' && c <= '9') v = v * 16 + (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = v * 16 + (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *ok = 1;
    return v;
}

/* Décode la chaîne v (UTF-8) dans out, sans jamais couper un caractère.
 * Retourne 1 si v est une chaîne, 0 sinon (out = ""). */
static inline int json_string(const char* v, char* out, size_t cap)
{
    size_t o = 0;
    out[0] = 0;
    if (!v || *v != '"') return 0;
    for (v++; *v && *v != '"';) {
        char tmp[4];
        size_t n = 1;
        tmp[0] = *v;
        if (*v == '\\' && v[1]) {
            char c = v[1];
            int ok = 0;
            v += 2;
            if (c == 'n') tmp[0] = '\n';
            else if (c == 't') tmp[0] = '\t';
            else if (c == 'r') tmp[0] = '\r';
            else if (c == 'b') tmp[0] = '\b';
            else if (c == 'f') tmp[0] = '\f';
            else if (c == '"' || c == '\\' || c == '/') tmp[0] = c;
            else if (c == 'u') {
                unsigned u = json_hex4(v, &ok);
                if (!ok) continue;
                v += 4;
                if (u >= 0xD800 && u < 0xDC00 && v[0] == '\\' && v[1] == 'u') {
                    unsigned lo = json_hex4(v + 2, &ok);
                    if (ok && lo >= 0xDC00 && lo < 0xE000) {
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        v += 6;
                    }
                }
                if (u == 0 || (u >= 0xD800 && u < 0xE000)) continue;
                if (u < 0x80) {
                    tmp[0] = (char)u;
                } else if (u < 0x800) {
                    n = 2;
                    tmp[0] = (char)(0xC0 | (u >> 6));
                    tmp[1] = (char)(0x80 | (u & 0x3F));
                } else if (u < 0x10000) {
                    n = 3;
                    tmp[0] = (char)(0xE0 | (u >> 12));
                    tmp[1] = (char)(0x80 | ((u >> 6) & 0x3F));
                    tmp[2] = (char)(0x80 | (u & 0x3F));
                } else {
                    n = 4;
                    tmp[0] = (char)(0xF0 | (u >> 18));
                    tmp[1] = (char)(0x80 | ((u >> 12) & 0x3F));
                    tmp[2] = (char)(0x80 | ((u >> 6) & 0x3F));
                    tmp[3] = (char)(0x80 | (u & 0x3F));
                }
            } else {                  /* « \M » non échappé : tolérance */
                tmp[0] = '\\';
                tmp[1] = c;
                n = 2;
            }
        } else {
            v++;
        }
        if (o + n >= cap) {
            /* plein : retire un éventuel caractère UTF-8 entamé */
            size_t s = o;
            while (s > 0 && ((unsigned char)out[s - 1] & 0xC0) == 0x80) s--;
            if (s > 0 && (unsigned char)out[s - 1] >= 0xC0) {
                unsigned char c = (unsigned char)out[s - 1];
                size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
                if (o - (s - 1) < need) o = s - 1;
            }
            break;
        }
        memcpy(out + o, tmp, n);
        o += n;
    }
    out[o] = 0;
    return 1;
}

/* Nombre : accepte 3, "3", true et false. */
static inline double json_number(const char* v, double def)
{
    if (!v) return def;
    if (*v == '"') v++;
    if (!strncmp(v, "true", 4)) return 1.0;
    if (!strncmp(v, "false", 5)) return 0.0;
    char* e = NULL;
    double d = strtod(v, &e);
    return e != v ? d : def;
}

#endif /* MP_JSON_MINI_H */
