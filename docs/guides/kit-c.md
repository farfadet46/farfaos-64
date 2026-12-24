# Le kit FarfaOS 64 : écrire une application en C

Ce kit sert à écrire une application pour FarfaOS 64 en **C**, à la compiler sur un PC sous **Linux**, puis à l'installer dans **Mes applications**. Pour une application plus simple, sans rien installer sur un PC, voyez plutôt le guide des applications en Lua (**Atelier Lua > Aide > Tutoriel** dans FarfaOS).

Une application en C est un vrai programme : elle a sa mémoire à elle, ses fils d'exécution tournent sur tous les cœurs, et si elle plante, elle n'emporte que ses propres fenêtres. Elle utilise les mêmes outils que les applications de FarfaOS (Explorateur, Bloc-notes, Paramètres...).

## 1. Ce qu'il faut

- Un PC sous Linux (Debian, Ubuntu, Linux Mint...). Sous Windows, WSL avec Ubuntu fait aussi l'affaire.
- `clang`, `lld`, `make` et `python3` :

```sh
sudo apt install clang lld make python3
```

La version 19 de clang est celle avec laquelle FarfaOS est compilé ; une autre version récente marche en principe.

- Le kit : `farfaos64-kit.tar.gz`, joint à chaque version sur la page **Releases** du projet. Prenez le kit de la même version que votre FarfaOS.

```sh
tar xzf farfaos64-kit.tar.gz
cd farfaos64-kit
```

## 2. Compiler l'exemple

```sh
cd exemple
make paquet
```

Cela donne `bonjour.exe` (le programme), puis `bonjour.fapp` (le paquet à installer).

Pour l'essayer, copiez `bonjour.fapp` dans FarfaOS (une clé USB, par exemple), puis double-cliquez dessus dans l'Explorateur. **Installer** l'ajoute à **Mes applications**, **Essayer** le lance sans l'installer.

## 3. Ce que contient le kit

| Élément | Rôle |
|---|---|
| `include/` | Les en-têtes à inclure : `farfa.h`, `desktop/appwin.h`, `desktop/wm.h`... |
| `lib/libfarfa.a` | La bibliothèque des applications : fenêtres, dessin, texte, fichiers, mémoire. |
| `lib/crt.o`, `lib/app.ld` | Le point de départ du programme, et l'adresse où il est chargé. |
| `farfa-app.mk` | Les règles de compilation, à inclure depuis votre Makefile. |
| `farfapack.py` | Fait le paquet `.fapp` à partir du programme et du manifeste. |
| `exemple/` | L'application Bonjour, à copier pour démarrer la vôtre. |

## 4. Votre application

1. Copiez le dossier `exemple` sous un autre nom, par exemple `mon-jeu`.
2. Dans le `Makefile`, changez `NOM` et `SOURCES`.
3. Dans `manifeste.txt`, changez le nom, l'identifiant et la description :

```
@nom: Mon jeu
@id: mon-jeu
@version: 1.0
@auteur: Moi
@description: Ce que fait mon application.
@icone: icone.png
```

- `@id` identifie l'application : 31 caractères au plus, en minuscules sans accents, chiffres et tirets.
- `@version` s'écrit `1.0` ou `1.2.3`. Une version plus récente du même `@id` remplace l'ancienne à l'installation.
- `@icone`, facultatif, est une image PNG ou JPEG posée à côté du manifeste.

Si le dossier n'est plus à l'intérieur du kit, mettez dans le `Makefile` le chemin du kit : `KIT := /chemin/vers/farfaos64-kit`.

## 5. Comment marche un programme

Le programme commence par `farfa_app_main`. Elle ouvre une fenêtre, lui donne ses fonctions, puis **rend la main**. libfarfa fait ensuite tourner la fenêtre, et le programme s'arrête quand sa dernière fenêtre est fermée.

```c
#include "farfa.h"
#include "desktop/appwin.h"
#include "desktop/wm.h"

static void paint(int h, void *ctx)
{
    app_canvas_t c;
    if (app_canvas(h, &c)) return;
    app_fill(&c, 0, 0, (int)c.w, (int)c.h, AW_BG);
    app_text(&c, 32, 28, "Bonjour !", 28, AF_BOLD, AW_TEXT);
}

static const appwin_ops_t ops = { .paint = paint };

int farfa_app_main(int argc, char **argv)
{
    int h = wm_create_window("Bonjour", 300, 200, 460, 260, WM_DEFAULT_FLAGS);
    if (h < 0) return 1;
    appwin_attach(h, &ops, NULL);
    return 0;
}
```

Les fonctions de la fenêtre (`appwin_ops_t`, dans `desktop/appwin.h`) :

| Fonction | Quand elle est appelée |
|---|---|
| `paint(h, ctx)` | La fenêtre doit être redessinée. |
| `mouse(h, ctx, x, y, boutons)` | La souris bouge ou un bouton change ; `boutons & 1` : le bouton gauche est enfoncé. |
| `key(h, ctx, touche)` | Une touche est appuyée ; renvoyez 1 si vous l'avez utilisée. |
| `wheel(h, ctx, x, y, crans)` | La molette tourne ; `crans > 0` : vers le bas. |
| `tick(h, ctx)` | À chaque image de l'écran, pour une animation ou un travail en fond. |
| `close_request(h, ctx)` | L'utilisateur ferme la fenêtre ; renvoyez 0 pour la garder (demander d'enregistrer...). |
| `destroyed(h, ctx)` | La fenêtre est fermée : libérez `ctx`. |

`appwin_invalidate(h)` demande un nouveau dessin. Toutes ces fonctions sont appelées par le même fil d'exécution : elles ne doivent jamais attendre longtemps. Pour un long travail (un calcul, un téléchargement), lancez un fil avec `farfa_thread`, puis appelez `appwin_invalidate` quand il a fini.

## 6. Les outils

- **Dessin** (`desktop/appwin.h`) : `app_fill`, `app_round`, `app_frame`, `app_text`, `app_text_fit`, `app_text_wrap`, `app_icon_farfa`, `app_button`. Le champ de saisie `app_field_t` gère le curseur, la sélection, le copier-coller. Les couleurs du thème sont `AW_BG`, `AW_CARD`, `AW_TEXT`, `AW_TEXT2`, `AW_TEXT3` et `AW_ACCENT` (la couleur choisie dans Paramètres).
- **Fenêtres** (`desktop/wm.h`) : `wm_create_window`, `wm_destroy_window`, `wm_get_client_width`. Une barre de menus se donne avec `appwin_set_menubar` (`desktop/appwin.h`).
- **Mémoire** (`kernel/mm/heap.h`) : `kmalloc`, `kmalloc_zeroed`, `kfree`.
- **Texte** (`libc/string.h`) : `snprintf`, `strlen`, `strcmp`, `memcpy`...
- **Fichiers** (`kernel/fs/vfs.h`) : `vfs_open`, `vfs_read`, `vfs_write`, `vfs_close`, `vfs_stat`, `vfs_create`. Les chemins s'écrivent `C:\\Users\\Default\\Documents\\...`. Rangez les données de votre application dans `C:\\Users\\Default\\AppData\\<votre id>`.
- **Journal** (`kernel/klog.h`) : `klog(LOG_INFO, "mon-jeu", "score %d", s)` écrit dans le journal du système, utile pour chercher un problème.
- **Autres** (`farfa.h`) : `farfa_thread` (un fil d'exécution), `farfa_open_app` (ouvrir une autre application sur un fichier), `farfa_ui` (la couleur d'accent et la taille du texte), `farfa_quit`.

Pour voir ces outils en vrai, le code des applications de FarfaOS est dans le dépôt, dossier `src/desktop/apps` : `imageview.c` et `taskmgr.c` sont les plus simples.

## 7. Ce qu'une application en C peut faire, ou pas

- Elle peut lire et modifier les fichiers de l'utilisateur, comme n'importe quel programme. N'installez donc que des applications venant de quelqu'un de confiance ; FarfaOS le rappelle à l'installation.
- Elle **ne peut pas** changer la machine : l'heure, le clavier, le fond d'écran, les réglages du système, un redémarrage. Ces demandes sont refusées aux programmes qui ne font pas partie de FarfaOS.
- Le programme fait 16 Mo au plus, et son icône 2 Mo au plus.

## 8. La licence

`libfarfa` fait partie de FarfaOS 64 et est sous licence **GNU GPL version 3** (fichier `LICENCE.txt`). Une application liée à libfarfa et distribuée doit donc l'être sous la GPL version 3 elle aussi, avec son code source. Pour un usage personnel, sans la distribuer, il n'y a rien à faire.

## 9. Si quelque chose ne marche pas

| Message | Cause |
|---|---|
| `clang: not found`, `ld.lld: not found` | Installez `clang` et `lld` (voir la partie 1). |
| `farfapack : le programme doit être lié avec le app.ld du kit` | Le programme n'a pas été lié par les règles du kit : compilez avec `make`. |
| `Paquet d'un format inconnu (FarfaOS plus récent ?)` | Ce FarfaOS est plus ancien que le kit : mettez FarfaOS à jour, ou prenez le kit de sa version. |
| L'application ne s'ouvre pas | Vérifiez que le paquet a été fait avec le kit de la même version. La raison du refus est écrite dans le journal du système (sortie série, sous QEMU : `-serial stdio`). |
