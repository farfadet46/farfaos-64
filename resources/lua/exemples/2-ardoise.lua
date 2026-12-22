-- @nom: Ardoise
-- @id: ardoise
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: multimedia
-- @description: Dessinez à la souris, changez de couleur, effacez.

local L, H = 560, 380
local f = fenetre.ouvrir("Ardoise", L, H + 50)
local toile = image.creer(L, H, 0xFFFFFF)    -- les pixels de la toile (blanche)
local couleurs = { 0x202020, 0xE53935, 0xFB8C00, 0xFDD835, 0x43A047, 0x1E88E5, 0x8E24AA, 0xFFFFFF }
local choix = 1
local appui, px, py = false, 0, 0

-- un disque de rayon r dans la toile
local function point(x, y, r, c)
  toile:rect(x - r + 1, y - r + 1, 2 * r - 1, 2 * r - 1, c)
  for d = 1, r - 1 do                        -- coins arrondis
    toile:rect(x - d, y - r, 2 * d + 1, 1, c)
    toile:rect(x - d, y + r, 2 * d + 1, 1, c)
  end
end

-- un trait épais : des disques rapprochés entre les deux points
local function trait(x0, y0, x1, y1)
  local n = math.max(math.abs(x1 - x0), math.abs(y1 - y0), 1)
  local c = couleurs[choix]
  local r = c == 0xFFFFFF and 9 or 3         -- la gomme (blanc) est plus large
  for i = 0, n, 2 do
    point(x0 + (x1 - x0) * i // n, y0 + (y1 - y0) * i // n, r, c)
  end
  point(x1, y1, r, c)
end

function f:dessiner()
  local t = theme()
  dessin.fond(t.fond)
  dessin.image(toile, 0, 50)
  for i, c in ipairs(couleurs) do
    local x = 12 + (i - 1) * 40
    if i == choix then dessin.rect_arrondi(x - 3, 7, 36, 36, 8, t.accent) end
    dessin.rect_arrondi(x, 10, 30, 30, 6, c)
    dessin.contour(x, 10, 30, 30, 6, t.bordure)
  end
  dessin.texte(340, 18, "Blanc : la gomme", t.texte3, "petite")
  dessin.bouton(L - 100, 10, 88, 30, "Effacer")
end

function f:souris(evt, x, y)
  if evt == "appui" then
    if y < 50 then
      if x >= L - 100 then
        toile:remplir(0xFFFFFF)
        return true
      end
      local i = (x - 12) // 40 + 1
      if i >= 1 and i <= #couleurs then
        choix = i
        return true
      end
    else
      appui, px, py = true, x, y - 50
      trait(px, py, px, py)
      return true
    end
  elseif evt == "deplace" and appui then
    trait(px, py, x, y - 50)
    px, py = x, y - 50
    return true
  elseif evt == "relache" or evt == "sortie" then
    appui = false
  end
end
