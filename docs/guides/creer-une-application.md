# Créer une application pour FarfaOS 64

Ce guide montre comment écrire votre propre application, l'essayer, puis l'installer dans **Mes applications** ou la donner à quelqu'un. Il se lit dans FarfaOS : **Atelier Lua > Aide > Tutoriel**.

Ce guide montre les applications en **Lua 5.4**, un langage simple et rapide : tout se fait dans FarfaOS, sans rien installer sur un PC. Pour une application en **C**, compilée sur un PC sous Linux, voyez le guide du kit : [kit-c.md](kit-c.md) (le kit est joint à chaque version, page Releases du projet). Les applications en **Python** (MicroPython) arriveront dans une version suivante.

## 1. Votre premier programme

1. Ouvrez le menu **Démarrer**, puis **Atelier Lua**. Un programme d'exemple est déjà écrit.
2. Appuyez sur **F5** (ou **Programme > Exécuter**). Sa fenêtre s'ouvre : cliquez sur le bouton.
3. Les `print(...)` du programme s'affichent dans la **console**, en bas de l'Atelier.
4. Modifiez le texte `"Bonjour !"`, puis appuyez de nouveau sur **F5** : l'ancienne fenêtre se ferme, la nouvelle version s'ouvre.
5. **Fichier > Enregistrer sous...** garde votre programme, par exemple dans `C:\Users\Default\Documents\mon-appli.lua`.

Le menu **Exemples** de l'Atelier contient six programmes complets : Bonjour, Ardoise (dessin à la souris), Balles (animation), Horloge, Devine le nombre (menus et boîtes de dialogue) et Mémo (fichier et clic droit). Lisez-les, modifiez-les, appuyez sur F5.

## 2. Le manifeste : nom, identifiant, version

Les premières lignes du programme le décrivent. Ce sont des commentaires Lua (`--`) :

```lua
-- @nom: Mon application
-- @id: mon-application
-- @version: 1.0
-- @auteur: Moi
-- @description: Ce que fait mon application.
-- @icone: icone.png
```

- `@nom` est le nom affiché.
- `@id` identifie l'application : 31 caractères au plus, en minuscules sans accents, chiffres et tirets.
- `@version` s'écrit `1.0` ou `1.2.3`.
- `@icone`, facultatif, est une image PNG ou JPEG posée à côté du programme.
- Les lignes `@nom` et `@id` sont obligatoires pour créer l'application. Pour un simple essai avec F5, elles ne le sont pas.

## 3. La fenêtre et ses fonctions

Un programme ouvre une fenêtre, puis donne à FarfaOS les fonctions qu'il doit appeler :

```lua
local f = fenetre.ouvrir("Titre", 420, 240)    -- largeur et hauteur de la zone de dessin

function f:dessiner()                  -- chaque fois que la fenêtre doit être redessinée
  dessin.fond(theme().fond)
  dessin.texte(20, 20, "Bonjour", theme().texte, "titre")
end

function f:souris(evt, x, y)           -- evt : "appui", "relache", "deplace" ou "droit"
  if evt == "appui" then
    print("clic en", x, y)
    return true                        -- true : redessiner la fenêtre
  end
end
```

| Fonction | Quand FarfaOS l'appelle |
|---|---|
| `f:dessiner()` | La fenêtre doit être redessinée. |
| `f:souris(evt, x, y)` | Un clic ou un mouvement de la souris : `"appui"`, `"relache"`, `"deplace"` ou `"droit"` (clic droit). |
| `f:molette(n, x, y)` | La molette tourne : `n > 0` vers le bas. |
| `f:clavier(t)` | Une touche est appuyée. `t.touche` vaut `"entree"`, `"echap"`, `"gauche"`, `"a"`... ; `t.car` est le caractère tapé ; `t.ctrl`, `t.maj` et `t.alt` disent si ces touches sont tenues. |
| `f:animer()` | Environ 25 fois par seconde. Avec `temps.rapide(true)`, à chaque image de l'écran. |
| `f:seconde()` | Une fois par seconde (une horloge, par exemple). |
| `f:menu(id)` | Un élément de la barre de menus est choisi. |
| `f:fermeture()` | L'utilisateur ferme la fenêtre. `return false` la garde ouverte. |

Quand une fonction renvoie `true`, la fenêtre est redessinée. `f:redessiner()` demande aussi un nouveau dessin.

Autres fonctions de la fenêtre :
- `f:taille()` renvoie la largeur et la hauteur ;
- `f:titre("...")` change le titre ;
- `f:dimensions(l, h)` change la taille ;
- `f:fermer()` ferme la fenêtre ;
- `f:ouverte()` et `f:active()` disent si elle est encore ouverte, et si elle est au premier plan.

Le programme s'arrête quand sa dernière fenêtre se ferme.

## 4. Dessiner

Les fonctions `dessin.*` ne marchent que dans `f:dessiner()`. Les coordonnées partent du coin en haut à gauche, en points.

| Fonction | Dessine |
|---|---|
| `dessin.fond(c)` | Toute la fenêtre d'une couleur. |
| `dessin.rect(x, y, l, h, c)` | Un rectangle plein. |
| `dessin.rect_arrondi(x, y, l, h, rayon, c)` | Un rectangle aux coins arrondis. |
| `dessin.contour(x, y, l, h, [rayon,] c)` | Le bord d'un rectangle. |
| `dessin.cercle(x, y, r, c)` | Un disque de centre (x, y). |
| `dessin.anneau(x, y, r, epaisseur, c)` | Un cercle (le bord seulement). |
| `dessin.ligne(x1, y1, x2, y2, c, [epaisseur])` | Une ligne. |
| `dessin.texte(x, y, texte, c, [style])` | Du texte. Renvoie le x de la fin du texte. |
| `dessin.texte_centre(x, y, largeur, texte, c, [style])` | Du texte centré dans une largeur. |
| `dessin.texte_tronque(x, y, texte, largeur, c, [style])` | Du texte coupé par « … » s'il est trop long. |
| `dessin.texte_long(x, y, largeur, texte, c, [style])` | Un paragraphe, qui va à la ligne tout seul. |
| `dessin.largeur_texte(texte, [style])` | Rien : renvoie la largeur du texte. |
| `dessin.hauteur_police([style])` | Rien : renvoie la hauteur d'une ligne. |
| `dessin.bouton(x, y, l, h, texte, [style])` | Un bouton. Styles : `"accent"`, `"survol"`, `"inactif"`, ou plusieurs (`"accent survol"`). |
| `dessin.image(img, x, y)` | Une image (voir plus bas). |

**Styles de texte** : `"normale"`, `"grasse"`, `"petite"`, `"titre"`, `"grande"`, `"enorme"` et `"fixe"` (chasse fixe, pour du code). Ils se combinent, par exemple `"grande grasse"`.

**Couleurs** : `0xRRGGBB` (par exemple `0xE53935` pour du rouge), ou `rvb(229, 57, 53)`. `rvb(r, v, b, opacite)` donne une couleur transparente (opacité de 0 à 255). `theme()` renvoie les couleurs de FarfaOS :
- pour les fonds : `fond`, `carte`, `champ` et `survol` ;
- pour le texte : `texte`, `texte2` et `texte3`, du plus visible au plus discret ;
- les autres : `accent`, `bordure`, `lien`, `erreur` et `succes`.

**Images** :
- `image.creer(l, h, [couleur])` crée une image vide ;
- `image.charger("images", "photo.png")` ou `image.charger("C:\\...\\photo.png")` lit une image PNG, JPEG, BMP ou GIF.

Une image se modifie avec `img:rect(x, y, l, h, c)`, `img:remplir(c)` et `img:pixel(x, y, [c])`. `img:taille()` renvoie ses dimensions. Voyez l'exemple Ardoise.

## 5. Saisie, menus et boîtes de dialogue

```lua
local nom = champ.creer()                       -- une zone de saisie d'une ligne
function f:dessiner()
  nom:dessiner(20, 60, 260, 34, true)            -- true : le champ a le clavier
end
function f:clavier(t)
  return nom:clavier(t)                          -- les touches vont dans le champ
end
-- nom:texte() lit le texte, nom:definir("...") le remplace
```

La barre de menus de la fenêtre se déclare ainsi :

```lua
f:menus {
  { "Partie", { "Nouvelle partie\tCtrl+N", 1 }, { "-" }, { "Quitter", 2 } },
}
function f:menu(id) if id == 2 then f:fermer() end end
```

`"-"` ajoute une ligne de séparation. Ce qui suit `\t` s'affiche à droite (le raccourci).

Les boîtes de dialogue et le menu du clic droit ne bloquent pas le programme. La réponse arrive dans la fonction qu'on leur donne :

```lua
f:message("Bravo", "Vous avez gagné !")
f:saisie("Votre nom", "Comment vous appelez-vous ?", "", function(reponse)
  if reponse then print("Bonjour " .. reponse) end   -- nil si Annuler
end)
f:menu_contextuel(x, y, { { "Copier", 1 }, { "Supprimer", 2 } }, function(choix)
  print("choix", choix)                              -- nil si rien n'est choisi
end)
```

## 6. Fichiers, réglages, presse-papiers, temps

```lua
fichier.ecrire("donnees", "notes.txt", "Bonjour")   -- le dossier de l'application
local texte = fichier.lire("donnees", "notes.txt")  -- nil et un message si absent
for _, e in ipairs(fichier.lister("documents")) do print(e.nom, e.dossier, e.taille) end
```

**Dossiers** :
- `"donnees"` est le dossier de l'application, `C:\Users\Default\AppData\<id>`, créé au premier enregistrement ;
- `"documents"`, `"images"`, `"bureau"`, `"telechargements"`, `"musique"` et `"videos"` sont les dossiers de l'utilisateur ;
- un chemin complet marche aussi, comme `"C:\\Users\\Default\\Documents\\liste.txt"`.

D'autres fonctions existent : `fichier.existe`, `fichier.creer_dossier`, `fichier.supprimer` et `fichier.chemin` (le chemin complet).

**Réglages** : `reglage.ecrire("record", 12)` garde une valeur d'un lancement à l'autre, et `reglage.lire("record", 0)` la relit, avec 0 si elle n'existe pas encore.

**Presse-papiers** : `presse_papiers.copier(texte)` et `presse_papiers.coller()`.

**Temps** :
- `temps.ms()` donne des millisecondes, pour mesurer une durée ;
- `temps.date()` donne une table avec `annee`, `mois`, `jour`, `heure`, `minute`, `seconde` et `jour_semaine` (1 pour lundi) ;
- `temps.rapide(true)` rend les animations fluides.

**Système** : `systeme.ecran()` renvoie la taille de l'écran, `systeme.memoire()` la mémoire utilisée par le programme, `systeme.notifier(titre, texte)` affiche une notification en bas à droite (une par seconde au plus), et `systeme.quitter()` ferme le programme.

Les bibliothèques Lua habituelles sont là : `string`, `table`, `math`, `utf8` et `coroutine`. Pour la sécurité, `io`, `os` et `require` n'y sont pas : un programme passe par les fonctions de FarfaOS.

## 7. Quand quelque chose ne va pas

- **Une erreur** arrête le programme. Le message, en français, s'affiche dans la console avec son numéro de ligne, par exemple `ligne 12 : appel impossible d'une valeur nil (variable globale 'dessine')`. L'Atelier met cette ligne en évidence ; un clic sur le message y ramène aussi.
- **Programme > Vérifier la syntaxe** cherche les fautes sans lancer le programme.
- **Une boucle sans fin ne bloque pas FarfaOS.** Une fonction qui ne rend pas la main en 3 secondes (5 au lancement) est arrêtée, avec un message.
- **Maj+F5** arrête le programme.
- Un programme a droit à 64 Mo de mémoire au plus, et huit programmes peuvent tourner en même temps.
- Une application installée qui s'arrête sur une erreur affiche le message dans une petite fenêtre.

## 8. Créer l'application et l'installer

Quand le programme marche :

- **Programme > Installer dans Mes applications** le range dans `C:\Programmes`. Il apparaît alors dans **Démarrer > Mes applications** : un clic le lance, un clic droit propose de le désinstaller.
- **Programme > Créer l'application (.fapp)** fabrique un paquet `<id>.fapp` à côté du programme. Copiez ce fichier sur un autre FarfaOS 64 : un double-clic dans l'Explorateur montre son contenu et propose de l'**installer** ou de l'**essayer**.

N'installez que des paquets venant de quelqu'un de confiance : une application peut lire et modifier vos documents.

Le format `.fapp` est celui de FarfaOS 2. Les applications Lua de FarfaOS 2 qui n'utilisent que les fonctions décrites ici marchent donc aussi.

### Sur un PC (facultatif)

Vous pouvez aussi écrire le programme sur un PC avec votre éditeur préféré, puis fabriquer le paquet avec Python 3. Le **kit Lua** (`farfaos64-kit-lua.zip`, joint à chaque version sur la page Releases) contient l'outil, les six exemples et ce guide ; voir [kit-lua.md](kit-lua.md).

```sh
python3 farfapack.py mon-appli.lua
# écrit <id>.fapp à côté du programme
```

Copiez ensuite le `.fapp` sur la clé ou le disque de FarfaOS, puis double-cliquez dessus.

## 9. La suite

- **C** : c'est déjà possible, avec le kit C (`farfaos64-kit.tar.gz`, page Releases) : de vrais programmes compilés sur un PC sous Linux, isolés du système. Voir [kit-c.md](kit-c.md).
- **Python** : MicroPython, avec les mêmes fonctions de fenêtre et de dessin que Lua.

Les programmes Lua écrits aujourd'hui continueront de marcher.
