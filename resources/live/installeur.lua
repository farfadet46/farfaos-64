-- @nom: Installer FarfaOS 64
-- @id: installeur-farfaos
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: systeme
-- @description: Installe FarfaOS 64 sur un disque de ce PC, depuis le CD ou la clé USB live.

-- Ce programme n'existe que sur le système live (scripts/make-iso.sh) :
-- il copie le système en mémoire sur le disque choisi, après s'en être retiré.

local f = fenetre.ouvrir("Installer FarfaOS 64", 600, 460)
local ecran = "accueil"     -- accueil, confirmer, copie, fini, erreur
local disques, choix, survol = {}, nil, nil
local message = ""

local function mo(octets) return octets // (1024 * 1024) end
local function taille_lisible(octets)
  local g = octets / (1024 * 1024 * 1024)
  if g >= 10 then return string.format("%d Go", math.floor(g + 0.5)) end
  if g >= 1 then return string.format("%.1f Go", g) end
  return string.format("%d Mo", mo(octets))
end

local function lister()
  disques = installeur and installeur.disques() or {}
  choix = nil
  for i, d in ipairs(disques) do
    if d.assez and not choix then choix = i end
  end
end

if not installeur or not installeur.disponible() then
  ecran = "erreur"
  message = "Les fichiers d'installation n'ont pas été chargés au démarrage. Démarrez sur l'ISO FarfaOS 64 (CD, clé USB ou Ventoy)."
else
  lister()
  local etat, _, _, err = installeur.etat()   -- rouvert pendant ou après une copie
  if etat == "en_cours" then ecran = "copie"
  elseif etat == "fini" then ecran = "fini"
  elseif etat == "erreur" then ecran = "erreur" ; message = err end
end

-- les boutons de l'écran : { x, y, l, h, texte, style, action }
local boutons = {}
local function bouton(x, y, l, h, texte, style, action)
  boutons[#boutons + 1] = { x, y, l, h, texte, style, action }
  local st = style
  if survol == #boutons and not (style or ""):find("inactif") then st = (style or "") .. " survol" end
  dessin.bouton(x, y, l, h, texte, st)
end

local function ligne_disque(t, i, d, y, l)
  local fond = (i == choix) and t.survol or t.carte
  dessin.rect_arrondi(24, y, l - 48, 56, 8, fond)
  if i == choix then dessin.anneau(48, y + 28, 9, 2, t.accent) ; dessin.cercle(48, y + 28, 5, t.accent)
  else dessin.anneau(48, y + 28, 9, 2, t.texte3) end
  dessin.texte(70, y + 9, d.type .. " (" .. d.nom .. ")", d.assez and t.texte or t.texte3, "gras")
  local info = taille_lisible(d.octets)
  if not d.assez then info = info .. " : trop petit" end
  dessin.texte(70, y + 31, info, t.texte3, "petit")
end

function f:dessiner()
  local t = theme()
  local l, h = f:taille()
  boutons = {}
  dessin.fond(t.fond)
  dessin.texte(24, 22, "Installer FarfaOS 64", t.texte, "titre")

  if ecran == "accueil" then
    dessin.texte_long(24, 62, l - 48,
      "FarfaOS 64 va être copié sur le disque choisi. Vous pourrez ensuite démarrer ce PC "
      .. "sans le CD ou la clé USB. Il faut " .. taille_lisible(installeur.taille()) .. " d'espace.", t.texte2)
    if #disques == 0 then
      dessin.texte_long(24, 140, l - 48, "Aucun disque n'a été trouvé sur ce PC.", t.erreur)
    end
    for i, d in ipairs(disques) do
      if i > 4 then break end
      ligne_disque(t, i, d, 120 + (i - 1) * 64, l)
    end
    bouton(l - 264, h - 60, 110, 36, "Fermer", "", function() f:fermer() end)
    bouton(l - 144, h - 60, 120, 36, "Installer", choix and "accent" or "inactif",
           function() if choix then ecran = "confirmer" end end)

  elseif ecran == "confirmer" then
    local d = disques[choix]
    dessin.rect_arrondi(24, 70, l - 48, 120, 8, t.carte)
    dessin.texte(44, 88, "Attention : tout sera effacé", t.erreur, "grand")
    dessin.texte_long(44, 120, l - 88,
      "Tout le contenu du disque « " .. d.type .. " (" .. d.nom .. ", " .. taille_lisible(d.octets)
      .. ") » sera remplacé par FarfaOS 64. Cela ne peut pas être annulé.", t.texte2)
    bouton(l - 344, h - 60, 110, 36, "Retour", "", function() ecran = "accueil" end)
    bouton(l - 224, h - 60, 200, 36, "Effacer et installer", "accent", function()
      local ok, err = installeur.installer(d.nom)
      if ok then ecran = "copie" else ecran = "erreur" ; message = err end
    end)

  elseif ecran == "copie" then
    local _, fait, total = installeur.etat()
    local part = (total > 0) and (fait / total) or 0
    dessin.texte_long(24, 70, l - 48, "Copie de FarfaOS 64 sur le disque… Ne retirez pas le support "
      .. "et n'éteignez pas le PC.", t.texte2)
    dessin.rect_arrondi(24, 140, l - 48, 18, 9, t.carte)
    if part > 0 then dessin.rect_arrondi(24, 140, math.max(18, math.floor((l - 48) * part)), 18, 9, t.accent) end
    dessin.texte(24, 170, string.format("%d %%  (%d Mo sur %d Mo)", math.floor(part * 100), mo(fait), mo(total)),
                 t.texte3)

  elseif ecran == "fini" then
    dessin.texte(24, 70, "Installation terminée", t.succes, "grand")
    dessin.texte_long(24, 104, l - 48,
      "FarfaOS 64 est installé. Retirez le CD ou la clé USB, puis redémarrez : le PC démarrera "
      .. "sur le disque. Si ce n'est pas le cas, choisissez ce disque dans le menu de démarrage "
      .. "du PC (UEFI).", t.texte2)
    bouton(l - 264, h - 60, 110, 36, "Plus tard", "", function() f:fermer() end)
    bouton(l - 144, h - 60, 120, 36, "Redémarrer", "accent", function() installeur.redemarrer() end)

  else -- erreur
    dessin.texte(24, 70, "L'installation n'est pas possible", t.erreur, "grand")
    dessin.texte_long(24, 104, l - 48, message ~= "" and message or "Erreur inconnue.", t.texte2)
    if installeur and installeur.disponible() and installeur.etat() ~= "en_cours" then
      bouton(l - 264, h - 60, 110, 36, "Retour", "", function() lister() ; ecran = "accueil" end)
    end
    bouton(l - 144, h - 60, 120, 36, "Fermer", "", function() f:fermer() end)
  end
end

local function bouton_sous(x, y)
  for i, b in ipairs(boutons) do
    if x >= b[1] and x < b[1] + b[3] and y >= b[2] and y < b[2] + b[4] then return i end
  end
end

function f:souris(evt, x, y)
  if evt == "deplace" then
    local s = bouton_sous(x, y)
    if s ~= survol then survol = s ; return true end
  elseif evt == "appui" then
    local i = bouton_sous(x, y)
    if i then
      local b = boutons[i]
      if not (b[6] or ""):find("inactif") then b[7]() end
      return true
    end
    if ecran == "accueil" then
      local l = f:taille()
      for k, d in ipairs(disques) do
        local dy = 120 + (k - 1) * 64
        if k <= 4 and x >= 24 and x < l - 24 and y >= dy and y < dy + 56 and d.assez then
          choix = k ; return true
        end
      end
    end
  end
end

-- pendant la copie : la barre avance, puis l'écran de fin (ou l'erreur)
function f:seconde()
  if ecran ~= "copie" then return false end
  local etat, _, _, err = installeur.etat()
  if etat == "fini" then ecran = "fini"
  elseif etat == "erreur" then ecran = "erreur" ; message = err end
  return true
end
