-- @nom: Bonjour
-- @id: bonjour-lua
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: bureautique
-- @description: Une fenêtre, un champ de saisie et un bouton : le point de départ.

-- Une fenêtre de 420 × 220 points
local f = fenetre.ouvrir("Bonjour", 420, 220)
local nom = champ.creer(30)          -- zone de saisie (30 caractères au plus)
local message = "Comment vous appelez-vous ?"
local survol = false                 -- la souris est-elle sur le bouton ?

-- Le bouton occupe ce rectangle
local bx, by, bl, bh = 290, 80, 110, 34
local function dans_bouton(x, y)
  return x >= bx and x < bx + bl and y >= by and y < by + bh
end

local function saluer()
  local n = nom:texte()
  if n == "" then
    message = "Écrivez d'abord votre prénom."
  else
    message = "Bonjour, " .. n .. " !"
  end
end

-- FarfaOS appelle dessiner chaque fois que la fenêtre doit être redessinée
function f:dessiner()
  local t = theme()                  -- les couleurs du thème (clair ou sombre)
  dessin.fond(t.fond)
  dessin.texte(20, 20, message, t.texte, "titre")
  nom:dessiner(20, 80, 260, 34, true)
  dessin.bouton(bx, by, bl, bh, "Saluer", survol and "accent survol" or "accent")
  dessin.texte(20, 150, "Astuce : appuyez sur Entrée.", t.texte3, "petite")
end

-- Souris : renvoyer true pour redessiner la fenêtre
function f:souris(evt, x, y)
  if evt == "deplace" then
    local s = dans_bouton(x, y)
    if s ~= survol then
      survol = s
      return true
    end
  elseif evt == "appui" and dans_bouton(x, y) then
    saluer()
    return true
  end
end

-- Clavier : Entrée salue, les autres touches vont dans le champ
function f:clavier(t)
  if t.touche == "entree" then
    saluer()
    return true
  end
  return nom:clavier(t)
end
