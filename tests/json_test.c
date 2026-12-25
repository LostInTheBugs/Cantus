/* tests/json_test.c — vérifie src/json_mini.h (compilé pour l'hôte). */
#include <stdio.h>
#include "../src/json_mini.h"

static int bad = 0;
#define CHECK(c) do { if (!(c)) { printf("KO ligne %d : %s\n", __LINE__, #c); bad++; } } while (0)

static const char* str(const char* v)
{
    static char b[256];
    json_string(v, b, sizeof(b));
    return b;
}

int main(void)
{
    const char* o = "{ \"a\" : 1, \"t\":\"x ] } \\\"b\\\":2\", \"b\":[{\"url\":\"u1\","
                    "\"title\":\"A [Rediff] }\"}, \"u2\"], \"n\":\"3\", \"z\":true }";
    CHECK(json_number(json_get(o, "a"), 0) == 1);
    CHECK(json_number(json_get(o, "n"), 0) == 3);
    CHECK(json_number(json_get(o, "z"), 0) == 1);
    CHECK(json_number(json_get(o, "absent"), 7) == 7);
    CHECK(!strcmp(str(json_get(o, "t")), "x ] } \"b\":2"));
    const char* v = json_first(json_get(o, "b"));
    CHECK(v && !strcmp(str(json_get(v, "title")), "A [Rediff] }"));
    CHECK(v && !json_get(v, "b"));
    v = v ? json_next(v) : NULL;
    CHECK(v && !strcmp(str(v), "u2"));
    CHECK(v && !json_next(v));
    CHECK(!json_first("[]") && !json_first("{}") && !json_first(NULL));
    CHECK(!strcmp(str("\"\\u00e9\\ud83d\\ude00\\n\\/\""), "\xc3\xa9\xf0\x9f\x98\x80\n/"));
    CHECK(!strcmp(str("\"C:\\\\new\""), "C:\\new"));
    CHECK(!json_get(NULL, "a") && !json_first(NULL));
    CHECK(!strcmp(str("\"C:\\Music\""), "C:\\Music"));
    /* textes tronqués ou invalides : jamais de lecture hors limites */
    const char* cut[] = { "", "{", "{\"a\"", "{\"a\":", "{\"a\":\"x", "{\"a\":[1,",
                          "{\"a\":\"\\", "{\"a\":\"\\u12", "[1,[2", "\"", "]" };
    for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) {
        str(json_get(cut[i], "a"));
        json_get(cut[i], "b");
        for (v = json_first(cut[i]); v; v = json_next(v)) {}
    }
    /* un caractère UTF-8 n'est jamais coupé */
    char s[4];
    json_string("\"ab\xc3\xa9\"", s, sizeof(s));
    CHECK(!strcmp(s, "ab"));
    json_string("\"a\xc3\xa9z\"", s, sizeof(s));
    CHECK(!strcmp(s, "a\xc3\xa9"));
    puts(bad ? "JSON FAIL" : "JSON PASS");
    return bad != 0;
}
