/* Mises à jour, contre le serveur local de tests/update_test.py :
 * vérification de l'archive, choix de la version, notes, plugins. */
#undef MP_VERSION
#define MP_VERSION "2026.09.100"
#define API_RELEASES        L"http://127.0.0.1:18090/releases"
#define DOWNLOADS           L"http://127.0.0.1:18090/download"
#define PLUGIN_MANIFEST_URL L"http://127.0.0.1:18090/plugins.json"
#define g_plugins g_upd_plugins   /* même nom dans les deux fichiers */
#include "../src/update.c"
#undef g_plugins
#include "../src/plugin_loader.c"

/* non utilisés ici */
void cc_stop_engine(void) {}

static int g_fail = 0;
static void check(const char* name, int ok)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
    fflush(stdout);
    if (!ok) g_fail = 1;
}

static int check_update(void)
{
    MSG m;
    HWND w = CreateWindowW(L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                           NULL, NULL);
    mp_update_check_async(w, 0);
    while (GetMessageW(&m, w, 0, 0) > 0)
        if (m.message == MP_UPDATE_DONE) break;
    DestroyWindow(w);
    return (int)m.lParam;
}

static const char* pv(void) { return "2026.09.100"; }
static const mp_plugin_api g_fake = { .version = pv };

static void add_plugin(const wchar_t* path)
{
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD wr;
    WriteFile(f, "ancien", 6, &wr, NULL);
    CloseHandle(f);
    GetFullPathNameW(path, MAX_PATH, g_plugins[g_count].path, NULL);
    g_plugins[g_count++].api = &g_fake;
}

static long file_size(const wchar_t* path)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExW(path, GetFileExInfoStandard, &d)
         ? (long)d.nFileSizeLow : -1;
}

int main(void)
{
    const wchar_t* zip = L"update.zip";
    check("archive conforme acceptee", mp_update_download("ok", zip) == 0 &&
          file_size(zip) > 2000000);
    DeleteFileW(zip);
    check("archive alteree refusee",
          mp_update_download("altered", zip) != 0 && file_size(zip) < 0);
    check("archive tronquee refusee",
          mp_update_download("short", zip) != 0 && file_size(zip) < 0);
    check("coupure reseau refusee",
          mp_update_download("cut", zip) != 0 && file_size(zip) < 0);
    check("sans empreinte refusee",
          mp_update_download("nodigest", zip) != 0 && file_size(zip) < 0);

    mp_update_set_lag(0);
    mp_update_set_channel(0);
    check("canal stable : derniere version stable", check_update() == 1 &&
          !strcmp(mp_update_latest(), "2026.10.002"));
    const char* n = mp_update_notes();
    const char* a = strstr(n, "=== 2026.10.002 ===\r\nligne 1\r\nligne \"2\"");
    const char* b = strstr(n, "=== 2026.10.001 ===");
    check("notes de toutes les versions manquees", a && b && a < b &&
          !strstr(n, "2026.09.100") && !strstr(n, "-pre"));
    mp_update_set_channel(1);
    check("canal test : pre-release", check_update() == 1 &&
          !strcmp(mp_update_latest(), "2026.11.001-pre"));
    mp_update_set_channel(0);
    mp_update_set_lag(7);
    check("delai : version trop recente", check_update() == 0);
    mp_update_set_interval(360);
    g_mode = g_interval = -1;
    check("intervalle memorise", mp_update_get_interval() == 360);

    CreateDirectoryW(L"skins", NULL);
    CreateDirectoryW(L"plugins", NULL);
    add_plugin(L"skins\\a.dll");
    add_plugin(L"plugins\\b.dll");
    add_plugin(L"plugins\\bad.dll");
    check("plugins : un seul mis a jour", mp_plugins_check_updates() == 1);
    check("plugins : version plus recente installee",
          file_size(L"skins\\a.dll") == 5000);
    check("plugins : fichier identique ignore", mp_plugins_check_updates() == 0);
    check("plugins : version locale en avance gardee",
          file_size(L"plugins\\b.dll") == 6);
    check("plugins : page d'erreur refusee",
          file_size(L"plugins\\bad.dll") == 6);
    check("plugins : rien d'autre telecharge",
          file_size(L"skins\\absent.dll") < 0);

    for (int i = 0; i < 60; i++) {
        char k[16];
        sprintf(k, "p%d", i);
        cfg_set(k, 0);
    }
    cfg_set("p0", 1);
    int kept = cfg_get("p0") == 1;
    for (int i = 1; i < 60; i++) {
        char k[16];
        sprintf(k, "p%d", i);
        kept = kept && cfg_get(k) == 0;
    }
    check("reglages de 60 plugins conserves", kept);
    puts(g_fail ? "UPDATE FAIL" : "UPDATE PASS");
    return g_fail;
}
