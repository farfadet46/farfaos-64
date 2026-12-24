# Le kit FarfaOS 64 : écrire une application en Lua sur un PC

Une application en Lua s'écrit d'habitude directement dans FarfaOS, avec l'**Atelier Lua** (Démarrer > Mes applications > Atelier Lua). Ce kit sert à l'écrire **sur votre PC**, sous Windows, Linux ou macOS, avec l'éditeur de votre choix, puis à fabriquer le paquet `.fapp` à installer dans FarfaOS.

Il ne faut rien d'autre que **Python 3** (sous Windows : [python.org](https://www.python.org/downloads/), en cochant « Add python.exe to PATH »).

## Ce que contient le kit

| Élément | Rôle |
|---|---|
| `GUIDE.md` | Le guide complet : la fenêtre, le dessin, la souris et le clavier, les menus, les fichiers... |
| `exemples/` | Six programmes complets : Bonjour, Ardoise, Balles, Horloge, Devine le nombre et Mémo. |
| `farfapack.py` | Fabrique le paquet `.fapp` à partir d'un programme `.lua`. |

## Fabriquer un paquet

Dans un terminal (PowerShell sous Windows), depuis le dossier du kit :

```sh
python3 farfapack.py exemples/1-bonjour.lua
```

Sous Windows, tapez `python` (ou `py`) à la place de `python3`. Le paquet, ici `bonjour-lua.fapp`, est écrit à côté du programme.

Copiez-le ensuite dans FarfaOS (une clé USB, par exemple), puis double-cliquez dessus dans l'Explorateur : **Installer** l'ajoute à **Mes applications**, **Essayer** le lance sans l'installer.

## Votre application

1. Copiez un exemple, par exemple `exemples/1-bonjour.lua`, sous un autre nom.
2. Changez les premières lignes, le **manifeste** :

```lua
-- @nom: Mon application
-- @id: mon-application
-- @version: 1.0
-- @auteur: Moi
-- @description: Ce que fait mon application.
-- @icone: icone.png
```

- `@id` identifie l'application : 31 caractères au plus, en minuscules sans accents, chiffres et tirets.
- `@version` s'écrit `1.0` ou `1.2.3` : une version plus récente du même `@id` remplace l'ancienne à l'installation.
- `@icone`, facultatif, est une image PNG ou JPEG posée à côté du programme.

3. Enregistrez le fichier en **UTF-8** (c'est le réglage par défaut des éditeurs récents, comme Notepad++ ou VS Code).
4. Fabriquez le paquet avec `farfapack.py`, puis essayez-le dans FarfaOS.

Pour mettre au point un programme, l'Atelier Lua reste le plus pratique : F5 le lance tout de suite, et une erreur y est montrée avec son numéro de ligne. Un programme écrit sur le PC s'ouvre aussi dans l'Atelier (Fichier > Ouvrir).

## La licence

Le kit fait partie de FarfaOS 64, sous licence GNU GPL version 3 (`LICENCE.txt`). Un programme Lua que vous écrivez vous-même ne contient pas de code du kit : vous le distribuez sous la licence de votre choix. Les exemples, eux, sont sous GPL-3.0 : un programme qui en reprend le code se distribue sous la même licence.
