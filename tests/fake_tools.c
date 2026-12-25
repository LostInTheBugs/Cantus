/* Faux ffmpeg.exe / whisper-cli.exe pour tests/engine_test.py : même
 * programme, le nom de l'exe décide du rôle. */
#include <stdio.h>
#include <string.h>
#include <wchar.h>

int wmain(int argc, wchar_t** argv)
{
    if (!wcsstr(argv[0], L"whisper-cli")) {
        /* ffmpeg … sortie.wav */
        FILE* f = _wfopen(argv[argc - 1], L"wb");
        if (!f) return 1;
        fwrite("RIFF\0\0\0\0WAVEfmt ", 1, 16, f);
        fclose(f);
        fprintf(stderr, "  Duration: 04:10:00.00, start: 0.0\n");
        return 0;
    }
    /* whisper-cli … -of <base> : écrit <base>.json */
    for (int i = 1; i + 1 < argc; i++) {
        if (wcscmp(argv[i], L"-of")) continue;
        wchar_t path[1024];
        swprintf(path, 1024, L"%ls.json", argv[i + 1]);
        FILE* f = _wfopen(path, L"wb");
        if (!f) return 1;
        fprintf(f, "{\"model\":{\"type\":\"medium\"},\n\"transcription\": [\n");
        for (int k = 0; k < 3000; k++)
            fprintf(f, "%s{\"timestamps\": {\"from\": \"00:00:00,000\"}, "
                       "\"offsets\": {\"from\": %d, \"to\": %d}, "
                       "\"text\": \" Phrase \\\"%d\\\" \\\\ \xc3\xa9t\xc3\xa9\"}\n",
                    k ? "," : "", k * 5000, k * 5000 + 5000, k);
        fprintf(f, "]}\n");
        fclose(f);
        return 0;
    }
    return 1;
}
