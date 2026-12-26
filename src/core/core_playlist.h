#ifndef MP_CORE_PLAYLIST_H
#define MP_CORE_PLAYLIST_H

#include <windows.h>

/* Playlist du moteur (core). Extraite de main.c — le client (UI) et le
 * core (moteur) partagent le même comportement de playlist. */

#define PLAYLIST_MAX 4096

extern wchar_t* g_plist[PLAYLIST_MAX];
extern wchar_t* g_plist_title[PLAYLIST_MAX];
extern int  g_plist_n;
extern int  g_plist_idx;
extern int  g_cd_mode;      /* 1 = lecture CD audio (MCI) */

/* Vide la playlist (libère les chemins). */
void core_plist_clear(void);

/* Ajoute un chemin (copié). */
void core_plist_add(const wchar_t* path);
void core_plist_add2(const wchar_t* path, const wchar_t* title);

/* Scan récursif d'un dossier (mp3/mp4), tri alphabétique, puis lit le
 * premier morceau. Retourne 0 si OK, -1 si aucun fichier. */
int core_plist_open_folder(const wchar_t* dir);

/* Navigation : une seule à la fois (verrou interne distinct). Elles
 * ouvrent le morceau SANS tenir le verrou des données, pour que l'état
 * et la liste restent lisibles pendant une ouverture lente. Ne jamais
 * les appeler en tenant core_plist_lock(). */

/* Lit l'index i (0 = OK, -1 = erreur). */
int core_plist_play_index(int i);

/* Lit un fichier ou une adresse hors playlist. */
int core_plist_open_file(const char* utf8);

/* Remplacement complet de la playlist : begin() prend les deux verrous
 * et vide la liste, puis core_plist_add2() pour chaque élément ; end()
 * les relâche et lance l'élément `start` (-1 = ne rien lancer). */
void core_plist_replace_begin(void);
int  core_plist_replace_end(int start);

/* Morceau suivant / précédent (aléatoire si activé, boucle). */
void core_plist_next(void);
void core_plist_prev(void);

/* Enchaînement automatique en fin de morceau (appelé par le timer). */
void core_plist_tick(void);

/* Mode aléatoire. */
void core_plist_set_shuffle(int on);
int  core_plist_get_shuffle(void);

/* Compteur incrémenté à chaque changement de contenu : le client sait
 * qu'il doit relire la liste, même si sa longueur est identique. */
LONG core_plist_revision(void);

/* Verrou des données de la playlist (threads HTTP + timer) : à tenir
 * brièvement, pour lire g_plist* ou g_plist_idx. */
void core_plist_lock(void);
void core_plist_unlock(void);

#endif /* MP_CORE_PLAYLIST_H */

/* log du moteur (fichier logs/cantus-core.log) */
void core_log(const char* msg);
