-- @nom: Horloge à aiguilles
-- @id: horloge-aiguilles
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: bureautique
-- @description: Une horloge dessinée avec des lignes et un peu de trigonométrie.

local f = fenetre.ouvrir("Horloge", 300, 330)

-- une aiguille : position en fraction de tour (0 = midi), longueur, épaisseur, couleur
local function aiguille(cx, cy, tour, long, ep, c)
  local a = tour * 2 * math.pi
  dessin.ligne(cx, cy, cx + math.sin(a) * long, cy - math.cos(a) * long, c, ep)
end

function f:dessiner()
  local t, d = theme(), temps.date()
  dessin.fond(t.fond)
  local cx, cy, r = 150, 150, 120
  dessin.cercle(cx, cy, r, t.carte)
  dessin.anneau(cx, cy, r, 3, t.bordure)
  for i = 0, 59 do                                        -- les graduations
    local a = i / 60 * 2 * math.pi
    local l = i % 5 == 0 and 14 or 6
    dessin.ligne(cx + math.sin(a) * (r - l - 6), cy - math.cos(a) * (r - l - 6),
                 cx + math.sin(a) * (r - 6), cy - math.cos(a) * (r - 6),
                 t.texte2, i % 5 == 0 and 3 or 1)
  end
  aiguille(cx, cy, (d.heure % 12 + d.minute / 60) / 12, 60, 6, t.texte)
  aiguille(cx, cy, (d.minute + d.seconde / 60) / 60, 90, 4, t.texte)
  aiguille(cx, cy, d.seconde / 60, 100, 2, rvb(229, 57, 53))
  dessin.cercle(cx, cy, 6, rvb(229, 57, 53))
  local heure = string.format("%02d:%02d:%02d", d.heure, d.minute, d.seconde)
  dessin.texte_centre(0, 292, 300, heure, t.texte, "grasse")
end

-- chaque seconde : redessiner
function f:seconde()
  return true
end
