-- @nom: Balles rebondissantes
-- @id: balles
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: jeux
-- @description: Une animation : cliquez pour ajouter des balles.

local f = fenetre.ouvrir("Balles rebondissantes", 520, 360)
f:limites(300, 200)                -- la fenêtre peut être agrandie
temps.rapide(true)                 -- horloge rapide : animation fluide
local balles = {}
local avant = temps.ms()

local function ajouter(x, y)
  balles[#balles + 1] = {
    x = x, y = y, r = math.random(8, 22),
    vx = math.random(-220, 220), vy = math.random(-260, -80),
    c = rvb(math.random(60, 255), math.random(60, 255), math.random(60, 255)),
  }
end
for i = 1, 5 do ajouter(math.random(40, 480), math.random(40, 200)) end

-- animer est appelée très souvent : on avance d'après le temps écoulé
function f:animer()
  local maintenant = temps.ms()
  local dt = math.min((maintenant - avant) / 1000, 0.1)   -- secondes
  avant = maintenant
  local l, h = f:taille()
  for _, b in ipairs(balles) do
    b.vy = b.vy + 600 * dt                                -- la gravité
    b.x, b.y = b.x + b.vx * dt, b.y + b.vy * dt
    if b.x < b.r then b.x, b.vx = b.r, -b.vx end
    if b.x > l - b.r then b.x, b.vx = l - b.r, -b.vx end
    if b.y > h - b.r then b.y, b.vy = h - b.r, -b.vy * 0.9 end
    if b.y < b.r then b.y, b.vy = b.r, -b.vy end
  end
  return true                                             -- redessiner
end

function f:dessiner()
  local t = theme()
  dessin.fond(t.fond)
  for _, b in ipairs(balles) do dessin.cercle(b.x, b.y, b.r, b.c) end
  dessin.texte(12, 10, #balles .. " balles : cliquez pour en ajouter", t.texte3, "petite")
end

function f:souris(evt, x, y)
  if evt == "appui" then
    ajouter(x, y)
    return true
  end
end

function f:fermeture()
  temps.rapide(false)              -- remettre l'horloge normale
  return true                      -- d'accord pour fermer
end
