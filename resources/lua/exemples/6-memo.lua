-- @nom: Mémo
-- @id: memo
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: bureautique
-- @description: Une liste de choses à faire, gardée dans un fichier.

local f = fenetre.ouvrir("Mémo", 420, 400)
f:limites(320, 240)
local saisie = champ.creer(80)
local notes = {}
local survol = 0

-- une note par ligne, dans le dossier de données de l'application
local function charger()
  local texte = fichier.lire("donnees", "notes.txt")
  if texte then
    for ligne in texte:gmatch("[^\n]+") do notes[#notes + 1] = ligne end
  end
end
local function enregistrer()
  fichier.ecrire("donnees", "notes.txt", table.concat(notes, "\n"))
end
charger()

local function ajouter()
  local s = saisie:texte()
  if s ~= "" then
    notes[#notes + 1] = s
    saisie:definir("")
    enregistrer()
  end
end

-- numéro de la note sous la souris (ou nil)
local function note_sous(y)
  local i = (y - 62) // 36 + 1
  if y >= 62 and notes[i] then return i end
end

function f:dessiner()
  local t = theme()
  local l, h = f:taille()
  dessin.fond(t.fond)
  saisie:dessiner(16, 16, l - 120, 34, true)
  dessin.bouton(l - 96, 16, 80, 34, "Ajouter", "accent")
  if #notes == 0 then
    dessin.texte(16, 70, "Rien à faire ! Écrivez une note, puis Entrée.", t.texte3)
  end
  for i, n in ipairs(notes) do
    local y = 62 + (i - 1) * 36
    if y > h - 40 then break end
    if i == survol then dessin.rect_arrondi(10, y, l - 20, 32, 6, t.survol) end
    dessin.texte_tronque(20, y + 7, i .. ". " .. n, l - 60, t.texte)
  end
  dessin.texte(16, h - 24, "Clic droit sur une note pour la supprimer.", t.texte3, "petite")
end

function f:souris(evt, x, y)
  local l = f:taille()
  if evt == "appui" and y >= 16 and y < 50 and x >= l - 96 then
    ajouter()
    return true
  elseif evt == "deplace" then
    local s = note_sous(y) or 0
    if s ~= survol then
      survol = s
      return true
    end
  elseif evt == "droit" then
    local i = note_sous(y)
    if i then
      f:menu_contextuel(x, y, { { "Supprimer", 1 }, { "Copier", 2 } }, function(choix)
        if choix == 1 then
          table.remove(notes, i)
          enregistrer()
        elseif choix == 2 then
          presse_papiers.copier(notes[i])
        end
        f:redessiner()
      end)
    end
  end
end

function f:clavier(t)
  if t.touche == "entree" then
    ajouter()
    return true
  end
  return saisie:clavier(t)
end
