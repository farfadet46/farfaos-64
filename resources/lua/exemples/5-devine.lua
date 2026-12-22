-- @nom: Devine le nombre
-- @id: devine
-- @version: 1.0
-- @auteur: FarfaOS
-- @categorie: jeux
-- @description: Trouvez le nombre secret : boîtes de dialogue, menus et record.

local f = fenetre.ouvrir("Devine le nombre", 400, 220)
local secret, essais, texte
local record = reglage.lire("record", 0)       -- gardé d'un lancement à l'autre

local function nouvelle_partie()
  secret = math.random(1, 100)
  essais = 0
  texte = "J'ai choisi un nombre entre 1 et 100."
end

local function proposer()
  -- la réponse arrive plus tard, dans la fonction donnée à f:saisie
  f:saisie("Votre proposition", "Un nombre entre 1 et 100 :", "", function(reponse)
    if not reponse then return end             -- Annuler
    local n = tonumber(reponse)
    if not n then
      texte = "« " .. reponse .. " » n'est pas un nombre."
    else
      essais = essais + 1
      if n < secret then
        texte = n .. " : c'est plus !"
      elseif n > secret then
        texte = n .. " : c'est moins !"
      else
        texte = "Bravo ! Trouvé en " .. essais .. " essais."
        if record == 0 or essais < record then
          record = essais
          reglage.ecrire("record", record)
          f:message("Nouveau record", "Trouvé en " .. essais .. " essais : votre meilleur score !")
        end
      end
    end
    f:redessiner()
  end)
end

nouvelle_partie()
f:menus {
  { "Partie", { "Nouvelle partie\tCtrl+N", 1 }, { "-" }, { "Quitter", 2 } },
}

function f:menu(id)
  if id == 1 then
    nouvelle_partie()
    return true
  elseif id == 2 then
    f:fermer()
  end
end

function f:dessiner()
  local t = theme()
  dessin.fond(t.fond)
  dessin.texte(24, 20, texte, t.texte, "grasse")
  dessin.texte(24, 54, "Essais : " .. essais, t.texte2)
  dessin.texte(24, 80, record > 0 and ("Record : " .. record .. " essais") or "Pas encore de record", t.texte3)
  dessin.bouton(24, 130, 170, 36, "Proposer un nombre", "accent")
  dessin.bouton(206, 130, 170, 36, "Nouvelle partie")
end

function f:souris(evt, x, y)
  if evt ~= "appui" or y < 130 or y > 166 then return end
  if x >= 24 and x < 194 then
    proposer()
  elseif x >= 206 and x < 376 then
    nouvelle_partie()
    return true
  end
end

function f:clavier(t)
  if t.ctrl and t.touche == "n" then
    nouvelle_partie()
    return true
  elseif t.touche == "entree" then
    proposer()
  end
end
