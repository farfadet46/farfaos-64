const BOOT_ERROR_PAGES = {
    '0000': {
        symbol: 'BOOT_ERR_OK',
        title: 'Aucune erreur de démarrage enregistrée',
        summary: 'Le registre d\'erreurs du chargeur ne contient aucun échec pour ce démarrage. Cette page existe surtout pour que le QR code et la procédure de dépannage aient toujours une adresse stable.',
        stage: 'État du registre',
        screen: 'Aucun écran d\'échec du chargeur ne devrait s\'afficher pour ce code.',
        checks: [
            'Si vous venez d\'un QR code, vérifiez que le code scanné est bien 0000.',
            'Si la machine n\'a quand même pas démarré, récupérez le journal série : l\'échec s\'est sans doute produit après le passage au noyau.',
            'Éteignez complètement puis rallumez une fois, pour écarter une valeur NVRAM périmée.'
        ],
        recovery: [
            'Relancez le démarrage une fois.',
            'Si l\'échec se répète, récupérez le journal série ou une photo de l\'erreur à l\'écran.',
            'Signalez la plateforme exacte, la version du firmware et la disposition des disques.'
        ]
    },
    '0001': {
        symbol: 'BOOT_ERR_ELF_CORRUPT',
        title: 'L\'image du noyau n\'a pas passé la vérification ELF',
        summary: 'Le chargeur a refusé kernel.exe : ses en-têtes ELF ou ses segments chargeables étaient malformés, hors limites, trop grands, ou chevauchaient la mémoire protégée du démarrage.',
        stage: 'Vérification de l\'image du noyau',
        screen: 'Cherchez un message du type « Kernel ELF corrupt » sur le port série ou l\'écran d\'erreur.',
        checks: [
            'Vérifiez que kernel.exe a été copié en entier sur la partition système EFI.',
            'Recompilez avec la procédure normale du projet, pour que BOOTX64.EFI et kernel.exe viennent du même état des sources.',
            'Si vous avez copié les fichiers à la main, remplacez le fichier plutôt que d\'écraser une image montée à moitié.'
        ],
        recovery: [
            'Démarrez un autre système et montez la partition système EFI.',
            'Remplacez kernel.exe par une copie fraîchement compilée.',
            'Si le fichier recompilé échoue encore, examinez les changements récents du script de liaison ou de la disposition ELF.'
        ]
    },
    '0002': {
        symbol: 'BOOT_ERR_EXIT_BS_FAIL',
        title: 'L\'UEFI n\'a pas pu terminer ExitBootServices',
        summary: 'Le firmware a continué de modifier la carte mémoire, ou a refusé le passage des services de démarrage au noyau, même après que le chargeur a réessayé avec une nouvelle clé de carte.',
        stage: 'Passage UEFI vers le noyau',
        screen: 'Le journal série montre en général plusieurs tentatives d\'ExitBootServices suivies d\'un échec critique.',
        checks: [
            'Débranchez les périphériques USB, stations d\'accueil et supports amovibles inutiles.',
            'Désactivez les options inhabituelles du firmware qui modifient la carte mémoire pendant le démarrage.',
            'Mettez à jour le firmware UEFI de la carte mère ou du portable si une mise à jour existe.'
        ],
        recovery: [
            'Éteignez complètement la machine, puis redémarrez.',
            'Essayez le même support sur une autre machine ou dans un autre mode du firmware, pour distinguer un bogue du chargeur d\'un bogue du firmware.',
            'Récupérez le journal série pour analyser le nombre de tentatives et le dernier état renvoyé par le firmware.'
        ]
    },
    '0003': {
        symbol: 'BOOT_ERR_KERNEL_NOT_FOUND',
        title: 'L\'image du noyau demandée est introuvable',
        summary: 'Le chargeur n\'a pas trouvé l\'image du noyau nécessaire à ce démarrage. Quand une entrée de démarrage SPLIT ou SAFE impose un chemin de noyau, seul ce chemin sur le disque de démarrage est vérifié ; sinon le chargeur cherche à ses emplacements par défaut.',
        stage: 'Recherche du noyau',
        screen: 'L\'écran d\'erreur affiche « Kernel load failed » et le journal série donne soit le chemin imposé qui manquait, soit les chemins par défaut essayés.',
        checks: [
            'Cherchez « authoritative SPLIT path » dans le journal série pour savoir si une entrée de démarrage imposait un chemin précis sur le disque de démarrage.',
            'Sans chemin imposé, vérifiez que l\'un de ces fichiers existe sur le volume de démarrage ou le volume de secours prévu : \\boot\\kernel.exe, \\kernel.exe ou \\EFI\\FarfaOS\\kernel.exe.',
            'Vérifiez que le firmware démarre bien sur la partition système EFI voulue : les entrées à chemin imposé et les charges préparées exigent le noyau sur le disque de démarrage.'
        ],
        recovery: [
            'Depuis un autre système, montez le volume qui contient le noyau de FarfaOS 64.',
            'Si une entrée SPLIT ou SAFE imposait un chemin, remettez l\'image du noyau à cet endroit exact sur le disque de démarrage, ou corrigez l\'entrée choisie.',
            'Sinon, remettez un kernel.exe neuf à l\'emplacement mis à jour par votre installation (dans l\'ordre : \\boot\\kernel.exe, \\kernel.exe, \\EFI\\FarfaOS\\kernel.exe ; une copie sur le disque de démarrage passe avant les autres volumes), ou refaites le support de démarrage si le fichier est déjà là.'
        ]
    },
    '0004': {
        symbol: 'BOOT_ERR_NO_SERIAL',
        title: 'Aucun port série utilisable détecté',
        summary: 'Le chargeur n\'a trouvé aucune console série en état de marche, ni par la table SPCR ni en testant COM1 et COM2. Sur beaucoup de machines ce n\'est pas bloquant, mais le code reste réservé aux échecs de détection du port série.',
        stage: 'Diagnostic précoce',
        screen: 'Le système peut continuer sans sortie série : pour ce code, ce qui s\'affiche à l\'écran compte plus que le port série.',
        checks: [
            'Si vous attendiez un journal série, vérifiez que la machine possède vraiment un UART.',
            'Cherchez dans le firmware une option de console série ou de redirection de console.',
            'Dans une machine virtuelle, vérifiez que la redirection série est activée dans ses réglages.'
        ],
        recovery: [
            'Réessayez avec l\'affichage graphique activé, pour garder l\'écran d\'erreur graphique.',
            'Activez ou rebranchez la console série attendue.',
            'Si la machine n\'a pas d\'UART, c\'est une limite du diagnostic, pas la cause de l\'échec.'
        ]
    },
    '0005': {
        symbol: 'BOOT_ERR_NO_GOP',
        title: 'Aucun affichage GOP utilisable',
        summary: 'Le firmware n\'a fourni aucun mode Graphics Output Protocol utilisable par le chargeur. Le démarrage peut continuer sans écran, mais le code reste documenté car l\'écran d\'erreur graphique dépend du GOP.',
        stage: 'Mise en route de l\'affichage',
        screen: 'Sur les machines touchées, le QR code ou l\'écran graphique peuvent manquer, faute d\'affichage.',
        checks: [
            'Vérifiez que le démarrage UEFI est activé et que les modes VGA hérité ou CSM sont désactivés.',
            'Mettez à jour le firmware de la carte graphique ou de la carte mère si son GOP est connu pour être défaillant.',
            'Dans une machine virtuelle, vérifiez que la carte graphique choisie fournit le GOP au firmware UEFI.'
        ],
        recovery: [
            'Démarrez une fois avec le journal série activé, pour voir les erreurs même sans affichage.',
            'Essayez un autre mode d\'affichage du firmware ou une autre carte graphique.',
            'Si un démarrage sans écran suffit pour le test, continuez avec le journal série plutôt qu\'avec le QR code.'
        ]
    },
    '0006': {
        symbol: 'BOOT_ERR_MMAP_OVERFLOW',
        title: 'La carte mémoire du firmware dépasse la capacité du chargeur',
        summary: 'Le firmware a signalé plus de descripteurs de mémoire que le chargeur ne peut en transmettre sans risque au noyau dans boot_info. Le code est réservé aux échecs dus à ce débordement.',
        stage: 'Lecture de la carte mémoire',
        screen: 'Le journal série peut indiquer que la carte mémoire dépassait le nombre d\'entrées pris en charge.',
        checks: [
            'Redémarrez après avoir débranché les cartes PCIe, périphériques USB ou Thunderbolt en trop, qui peuvent gonfler la carte du firmware.',
            'Sur un serveur ou une station de travail, notez combien de descripteurs le firmware a signalés.',
            'Vérifiez que le chargeur et le noyau viennent d\'une version qui accepte 512 entrées.'
        ],
        recovery: [
            'Réessayez après un arrêt complet.',
            'Réduisez le matériel branché et réessayez.',
            'Récupérez la sortie série qui montre le nombre de descripteurs avant de signaler un bogue du chargeur.'
        ]
    },
    '0007': {
        symbol: 'BOOT_ERR_CONF_INVALID',
        title: 'boot.conf contient des valeurs invalides',
        summary: 'Le fichier de configuration du démarrage contenait des réglages malformés ou hors limites, assez graves pour arrêter le démarrage ou invalider le mode demandé.',
        stage: 'Lecture de la configuration',
        screen: 'Les avertissements du journal série nomment en général la clé fautive avant l\'arrêt du chargeur.',
        checks: [
            'Cherchez dans boot.conf des clés inconnues, des booléens invalides ou des nombres hors de leurs limites.',
            'Si le fichier a été modifié à la main, repartez d\'une configuration minimale.',
            'S\'il a été produit par un outil, vérifiez qu\'il est resté en texte brut (fins de ligne, encodage).'
        ],
        recovery: [
            'Renommez le boot.conf actuel et réessayez avec un fichier minimal qui fonctionne.',
            'Remettez seulement les réglages dont vous avez vraiment besoin.',
            'Si le démarrage réussit, rajoutez vos clés une par une.'
        ]
    },
    '0008': {
        symbol: 'BOOT_ERR_ALLOC_FAIL',
        title: 'Le chargeur n\'a pas pu réserver la mémoire du noyau',
        summary: 'Toutes les tailles de réservation essayées pour le noyau ont échoué : la mémoire du firmware était trop morcelée, ou une réservation en conflit bloquait les zones possibles.',
        stage: 'Réservation de la mémoire du noyau',
        screen: 'Le journal série doit indiquer l\'échec des tentatives à 32, 16 et 8 Mio.',
        checks: [
            'Éteignez et rallumez la machine pour effacer le morcellement côté firmware.',
            'Pour le nouvel essai, retirez les périphériques en trop, surtout les gros périphériques DMA.',
            'Vérifiez que le chargeur n\'est pas mélangé avec un ancien noyau qui attend une autre disposition de passage.'
        ],
        recovery: [
            'Réessayez après un arrêt complet plutôt qu\'un simple redémarrage.',
            'Testez la même image dans une machine virtuelle ou sur une autre machine, pour distinguer un problème de mémoire de la plateforme d\'un problème d\'image.',
            'Si cela n\'arrive que sur une machine, récupérez le journal série et la version du firmware.'
        ]
    },
    '0009': {
        symbol: 'BOOT_ERR_MMAP_GEOMETRY',
        title: 'Le firmware a fourni une carte mémoire incohérente',
        summary: 'La taille des descripteurs, leur nombre ou la taille totale de la carte mémoire ne concordaient pas : la carte ne pouvait pas être lue ni copiée sans risque dans boot_info.',
        stage: 'Vérification de la carte mémoire',
        screen: 'Le journal série affiche en général « Memory map geometry invalid » avant l\'arrêt du chargeur.',
        checks: [
            'Mettez à jour le firmware de la machine si possible.',
            'Désactivez les options expérimentales du firmware qui modifient la détection de la mémoire.',
            'Si cela n\'arrive que sur une machine, comparez la taille des descripteurs et de la carte dans le journal série.'
        ],
        recovery: [
            'Réessayez une fois après un arrêt complet.',
            'Si l\'échec persiste, notez le code exact et la version du firmware pour le signalement.',
            'Testez une autre version du firmware ou une autre machine si possible.'
        ]
    },
    '000a': {
        symbol: 'BOOT_ERR_MMAP_GETMAP_FAIL',
        title: 'GetMemoryMap a échoué avant le passage au noyau',
        summary: 'L\'UEFI a renvoyé une erreur quand le chargeur a demandé la carte mémoire : il n\'a pas pu préparer un passage fiable vers le noyau.',
        stage: 'Lecture de la carte mémoire',
        screen: 'L\'écran d\'erreur ou la sortie série doit mentionner l\'échec de GetMemoryMap.',
        checks: [
            'Réessayez après avoir retiré les disques et périphériques USB en trop.',
            'Vérifiez que le firmware n\'est pas dans un mode de compatibilité défaillant.',
            'Si le problème est apparu après une mise à jour du firmware, essayez si possible la version précédente.'
        ],
        recovery: [
            'Éteignez complètement et réessayez une fois.',
            'Mettez à jour ou revenez à l\'ancien firmware si l\'échec a commencé après un changement de la machine.',
            'Récupérez le code d\'état EFI et le journal série pour le diagnostic.'
        ]
    },
    '000b': {
        symbol: 'BOOT_ERR_WATCHDOG_TIMEOUT',
        title: 'Le chien de garde UEFI a redémarré la machine',
        summary: 'Le chargeur a mis trop longtemps dans une étape avant le noyau, et le firmware a redémarré le système par son minuteur de sécurité (watchdog UEFI).',
        stage: 'Délai dépassé avant le noyau',
        screen: 'Il est possible qu\'aucun écran d\'erreur ne reste affiché : le firmware redémarre tout seul à l\'expiration du minuteur.',
        checks: [
            'Repérez des redémarrages en boucle qui s\'arrêtent avant le lancement du noyau.',
            'Débranchez les périphériques lents ou capricieux qui peuvent bloquer l\'affichage, les disques ou l\'USB.',
            'Si possible, récupérez les dernières lignes du journal série avant le redémarrage.'
        ],
        recovery: [
            'Réessayez avec le minimum de matériel branché.',
            'Si la machine boucle tout de suite, essayez un autre port USB, un autre disque ou une autre configuration du firmware.',
            'Signalez l\'étape exacte où le journal série s\'arrête.'
        ]
    },
    '000c': {
        symbol: 'BOOT_ERR_EBS_MMAP_FAIL',
        title: 'GetMemoryMap a échoué pendant une nouvelle tentative d\'ExitBootServices',
        summary: 'Le chargeur réessayait ExitBootServices mais n\'a pas pu obtenir une nouvelle carte mémoire pour la tentative suivante : il n\'y avait plus de moyen sûr de continuer.',
        stage: 'Nouvelle tentative de passage au noyau',
        screen: 'Le journal série doit montrer les tentatives d\'ExitBootServices puis l\'échec de GetMemoryMap pendant l\'une d\'elles.',
        checks: [
            'Traitez-le d\'abord comme une instabilité du firmware : débranchez les périphériques branchables à chaud et réessayez.',
            'Évitez les simples redémarrages si le firmware modifie ses tables d\'un démarrage à l\'autre.',
            'Récupérez le journal série complet : l\'ordre des échecs compte.'
        ],
        recovery: [
            'Éteignez complètement la machine et réessayez.',
            'Si cela se reproduit, essayez la même image sur une autre machine ou une machine virtuelle pour isoler le firmware.',
            'Joignez le code 000C et les dernières lignes des tentatives à votre signalement.'
        ]
    },
    '000d': {
        symbol: 'BOOT_ERR_BOOT_INFO_RESERVED',
        title: 'La zone de passage boot_info était déjà occupée',
        summary: 'Le firmware, ou une réservation précoce, occupait déjà les pages physiques prévues pour boot_info : le chargeur s\'est arrêté plutôt que d\'abîmer le bloc transmis au noyau.',
        stage: 'Réservation de boot_info',
        screen: 'Le journal série doit indiquer que la zone boot_info appartenait déjà au firmware.',
        checks: [
            'Vérifiez que BOOTX64.EFI et kernel.exe ont été compilés ensemble.',
            'Réessayez sur une autre machine pour savoir si le conflit vient de ce firmware.',
            'Si vous enchaînez un autre gestionnaire de démarrage ou des outils de firmware, désactivez-les pour le prochain essai.'
        ],
        recovery: [
            'Recompilez le projet et remplacez ensemble les fichiers de démarrage EFI.',
            'Éteignez et rallumez, puis réessayez une fois, pour effacer des réservations passagères du firmware.',
            'Si l\'échec persiste, signalez la machine, la version du firmware et la présence éventuelle d\'un autre gestionnaire de démarrage.'
        ]
    },
    '000e': {
        symbol: 'BOOT_ERR_ESP_TYPE_GUID',
        title: 'La partition système EFI n\'a pas le bon type GPT',
        summary: 'La partition système EFI du disque de démarrage ne portait pas l\'identifiant standard (C12A7328-F81F-11D2-BA4B-00A0C93EC93B) : le chargeur a refusé de lui faire confiance.',
        stage: 'Vérification de la partition EFI',
        screen: 'Le journal série nomme la partition qui a échoué au contrôle du type.',
        checks: [
            'Vérifiez que le disque de démarrage est en GPT (pas en MBR) avec une partition EFI correctement typée.',
            'Contrôlez l\'identifiant de la partition EFI avec un outil de partitionnement (gdisk, parted, diskpart).',
            'Vérifiez que le firmware démarre sur le bon disque, et pas sur un volume de secours organisé autrement.'
        ],
        recovery: [
            'Recréez la partition EFI avec le bon type « EFI System Partition ».',
            'Réécrivez ou restaurez l\'image du disque de démarrage si l\'outil utilisé a écrit un mauvais type de partition.',
            'Si la machine le permet, passez le firmware en mode UEFI (pas en mode hérité/CSM).'
        ]
    },
    '000f': {
        symbol: 'BOOT_ERR_ESP_BPB',
        title: 'Le système de fichiers FAT de la partition EFI est incohérent',
        summary: 'Le bloc de paramètres FAT (BPB) de la partition EFI n\'a pas passé les contrôles de base (signature, taille de secteur, nombre de clusters) : le chargeur a refusé de lire kernel.exe sur un système de fichiers peut-être abîmé.',
        stage: 'Vérification de la partition EFI',
        screen: 'Le journal série indique quel champ du BPB a échoué.',
        checks: [
            'Réparez le système de fichiers de la partition EFI depuis un système qui marche (chkdsk, fsck.vfat).',
            'Vérifiez que la partition EFI est formatée en FAT32 avec des paramètres standard.',
            'Essayez la même image sur une autre machine pour écarter un disque abîmé.'
        ],
        recovery: [
            'Reformatez la partition EFI en FAT32 et recopiez les fichiers de démarrage depuis une source saine.',
            'Si le disque est défaillant, remplacez-le avant de recréer la partition EFI.',
            'Indiquez le champ du BPB en cause dans votre signalement.'
        ]
    },
    '0010': {
        symbol: 'BOOT_ERR_ESP_MISSING_FILES',
        title: 'Des fichiers de démarrage manquent sur la partition EFI',
        summary: 'Le chargeur a cherché les fichiers de démarrage de FarfaOS 64 sur la partition EFI et au moins l\'un d\'eux manquait : il s\'est arrêté plutôt que de démarrer une installation incomplète.',
        stage: 'Vérification de la partition EFI',
        screen: 'Le journal série nomme le fichier attendu mais absent.',
        checks: [
            'Depuis un système qui marche, montez la partition EFI et vérifiez que \\EFI\\BOOT\\BOOTX64.EFI et \\boot\\kernel.exe existent.',
            'Vérifiez que l\'étape d\'installation ou de copie de ces fichiers s\'est bien terminée.',
            'Avec une disposition personnalisée, vérifiez que l\'entrée de démarrage du firmware vise bien le fichier copié.'
        ],
        recovery: [
            'Copiez les fichiers manquants sur la partition EFI depuis une version saine.',
            'Relancez l\'étape d\'installation qui produit les fichiers de démarrage.',
            'Avec les emplacements A/B, vérifiez que l\'emplacement actif a toujours tous ses fichiers.'
        ]
    },
    '0011': {
        symbol: 'BOOT_ERR_ROLLBACK_REFUSE',
        title: 'Retour à une version plus ancienne refusé',
        summary: 'La protection anti-retour du chargeur a comparé la version de l\'emplacement choisi au minimum exigé par la machine, et a refusé une image plus ancienne que ce minimum.',
        stage: 'Contrôle anti-retour des emplacements A/B',
        screen: 'Le journal série montre la version livrée et le minimum exigé.',
        checks: [
            'Vérifiez quel emplacement démarre (ordre de démarrage du firmware ou indicateur \\boot\\bootmgr).',
            'Vérifiez si vous avez volontairement voulu revenir à un emplacement plus ancien.',
            'Vérifiez si ce dépannage demande un retour forcé.'
        ],
        recovery: [
            'Démarrez l\'emplacement le plus récent (actif ou de secours) plutôt que l\'ancien.',
            'Si un retour en arrière est voulu, suivez la procédure documentée de retour forcé.',
            'Si c\'est le minimum lui-même qui est faux, restaurez une copie fiable de la variable de la politique anti-retour.'
        ]
    },
    '0012': {
        symbol: 'BOOT_ERR_UKI_PAYLOAD',
        title: 'Copie ou réservation du contenu signé de l\'UKI impossible',
        summary: 'En dépaquetant une image noyau unifiée (UKI), le chargeur n\'a pas pu réserver ou copier la section signée dans une zone mesurée et adressable : le démarrage s\'est arrêté avant le lancement du noyau.',
        stage: 'Extraction de l\'UKI',
        screen: 'Le journal série indique la section de l\'UKI en cause et le code d\'état EFI.',
        checks: [
            'Vérifiez que l\'UKI sur le disque n\'est pas tronquée (taille attendue et taille réelle).',
            'Vérifiez que le firmware annonce assez de pages libres EfiLoaderData/EfiLoaderCode.',
            'Essayez une autre machine pour écarter un manque de mémoire propre à la plateforme.'
        ],
        recovery: [
            'Réécrivez l\'UKI depuis une version saine.',
            'Libérez de la place dans le stockage des variables du firmware si la plateforme l\'indique comme cause possible.',
            'Passez temporairement à un démarrage sans UKI si votre version le permet.'
        ]
    },
    '0013': {
        symbol: 'BOOT_ERR_UKI_DISK_OVERRIDE',
        title: 'Le contenu de l\'UKI sur le disque contredit la politique de confiance',
        summary: 'L\'UKI du disque contenait quelque chose que la politique de confiance refuse (signature différente, empreinte PCR absente, ou remplacement non autorisé) : le chargeur s\'est arrêté plutôt que de mesurer une image non fiable.',
        stage: 'Politique de confiance de l\'UKI',
        screen: 'Le journal série indique quel contrôle de confiance a rejeté l\'UKI.',
        checks: [
            'Comparez la signature ou l\'empreinte PCR de l\'UKI à la valeur sur laquelle la machine a été scellée.',
            'Vérifiez si le fichier de politique (boot.conf ou remplacement enregistré en NVRAM) a été modifié par erreur.',
            'Vérifiez que les clés Secure Boot de la machine font toujours confiance à la chaîne qui a signé l\'UKI.'
        ],
        recovery: [
            'Réécrivez l\'UKI depuis une version signée par la chaîne de confiance.',
            'Si la politique de confiance a été changée par erreur, restaurez une copie fiable.',
            'Ne rescellez la machine sur les nouvelles mesures qu\'après avoir vérifié le changement.'
        ]
    },
    '0014': {
        symbol: 'BOOT_ERR_FW_SETUP_RESET_RET',
        title: 'Le firmware n\'a pas redémarré dans ses réglages',
        summary: 'Vous avez demandé les réglages du firmware avec F10, le chargeur a demandé au firmware de redémarrer, et l\'appel de redémarrage est revenu au lieu de redémarrer. L\'UEFI ne permet pas ce retour.',
        stage: 'Passage aux réglages du firmware',
        screen: 'L\'écran indique que le passage aux réglages du firmware par F10 a échoué.',
        checks: [
            'Éteignez et rallumez la machine : la demande est déjà enregistrée, le prochain démarrage peut entrer dans les réglages.',
            'Vérifiez si une mise à jour du firmware existe pour cette machine.',
            'Notez le fabricant et la version du firmware si cela arrive à chaque fois.'
        ],
        recovery: [
            'Faites un arrêt complet puis rallumez.',
            'Entrez dans les réglages du firmware avec la touche du fabricant affichée à l\'allumage, plutôt que F10 dans le menu de démarrage.',
            'Signalez la machine et la version du firmware si l\'échec se répète.'
        ]
    },
    '0015': {
        symbol: 'BOOT_ERR_TFTP_NOT_FOUND',
        title: 'Le serveur de démarrage réseau n\'a pas le fichier',
        summary: 'Le démarrage réseau a joint le serveur, qui a répondu qu\'il n\'avait pas ce fichier.',
        stage: 'Démarrage réseau',
        screen: 'Le journal série montre l\'échec du démarrage réseau et le fichier demandé.',
        checks: [
            'Vérifiez que le fichier existe sur le serveur TFTP, au chemin demandé par la machine.',
            'Vérifiez le dossier racine du serveur TFTP et les droits du fichier.',
            'Vérifiez le nom du fichier de démarrage donné par votre serveur DHCP.'
        ],
        recovery: [
            'Copiez le fichier manquant sur le serveur et réessayez.',
            'Corrigez le nom du fichier de démarrage dans le DHCP s\'il est faux.',
            'En attendant, démarrez depuis un support local si vous en avez un.'
        ]
    },
    '0016': {
        symbol: 'BOOT_ERR_TFTP_TIMEOUT',
        title: 'Le serveur de démarrage réseau ne répond pas',
        summary: 'Le démarrage réseau n\'a reçu aucune réponse du serveur après plusieurs essais.',
        stage: 'Démarrage réseau',
        screen: 'Le journal série montre l\'échec du démarrage réseau.',
        checks: [
            'Vérifiez que le serveur TFTP tourne et qu\'il est joignable depuis ce réseau.',
            'Vérifiez le câble, le port du commutateur et les pare-feu entre la machine et le serveur.',
            'Vérifiez que le DHCP donne à la machine la bonne adresse de serveur.'
        ],
        recovery: [
            'Démarrez ou redémarrez le service TFTP et réessayez.',
            'Réparez le chemin réseau, puis redémarrez.',
            'En attendant, démarrez depuis un support local si vous en avez un.'
        ]
    },
    '0017': {
        symbol: 'BOOT_ERR_TFTP_OVER_CAP',
        title: 'Un fichier de démarrage réseau est trop gros',
        summary: 'Le serveur propose un fichier plus gros que la limite par fichier acceptée par le démarrage réseau : il a été refusé.',
        stage: 'Démarrage réseau',
        screen: 'Le journal série montre l\'échec du démarrage réseau.',
        checks: [
            'Comparez le fichier du serveur avec celui produit par votre compilation.',
            'Vérifiez que le chemin du serveur vise bien le bon fichier, et pas une image disque entière.',
            'Vérifiez si le fichier a été abîmé ou rallongé sur le serveur.'
        ],
        recovery: [
            'Remplacez le fichier du serveur par le bon résultat de compilation.',
            'Corrigez le chemin s\'il visait le mauvais fichier.',
            'En attendant, démarrez depuis un support local si vous en avez un.'
        ]
    },
    '0018': {
        symbol: 'BOOT_ERR_TFTP_DEVICE',
        title: 'Le transfert du démarrage réseau a échoué',
        summary: 'La carte réseau ou le protocole réseau du firmware a signalé un échec pendant le transfert, pour une autre raison qu\'un fichier absent, un délai dépassé ou un fichier trop gros.',
        stage: 'Démarrage réseau',
        screen: 'Le journal série montre l\'échec du démarrage réseau.',
        checks: [
            'Réessayez une fois pour écarter une panne réseau passagère.',
            'Vérifiez que le démarrage réseau est activé dans les réglages du firmware.',
            'Vérifiez si une mise à jour du firmware existe pour la carte réseau.'
        ],
        recovery: [
            'Éteignez et rallumez la machine, puis réessayez.',
            'Essayez un autre port ou une autre carte réseau si possible.',
            'En attendant, démarrez depuis un support local si vous en avez un.'
        ]
    },
    '0019': {
        symbol: 'BOOT_ERR_HHDM_FAIL',
        title: 'Le chargeur n\'a pas pu préparer la mémoire du noyau',
        summary: 'Le chargeur n\'a pas pu construire la projection directe de la mémoire (HHDM) dont le noyau a besoin. Causes possibles : un processeur sans NX, NX qui ne s\'active pas, une zone qui chevauche de la mémoire réservée ou manque de place, ou plus de 64 Tio de mémoire physique.',
        stage: 'Préparation des tables de pages',
        screen: 'L\'écran et le journal série donnent la cause, par exemple « CPU lacks NX support » ou « HHDM arena exhausted ».',
        checks: [
            'Lisez le message exact à l\'écran ou dans le journal série.',
            'S\'il parle de NX, vérifiez que NX ou XD est activé dans les réglages du firmware.',
            'Notez la quantité de mémoire installée et la version du firmware.'
        ],
        recovery: [
            'Activez NX ou XD dans les réglages du firmware s\'il est désactivé, puis redémarrez.',
            'Mettez à jour le firmware si la disposition de la mémoire semble fausse.',
            'Signalez le message exact et la machine si l\'échec se répète.'
        ]
    },
    '001a': {
        symbol: 'BOOT_ERR_STORE_REJECTED',
        title: 'Le fichier des entrées de démarrage est inutilisable',
        summary: 'Le fichier EFI/FarfaOS/bootentries.json existe mais n\'a pas pu être lu ou n\'a pas passé la vérification : la machine a démarré sur son entrée de secours. Ce n\'est pas bloquant : elle démarre, mais votre choix enregistré est ignoré tant que le fichier n\'est pas réparé.',
        stage: 'Choix de l\'entrée de démarrage',
        screen: 'Un avertissement s\'affiche huit secondes avec la raison et, si elle est connue, la ligne et la colonne dans le fichier. Le journal série dit la même chose.',
        checks: [
            'Lisez la raison et la position dans l\'avertissement ou le journal série.',
            'Si vous avez modifié le fichier à la main, vérifiez d\'abord cette modification, puis sa somme de contrôle : un crc32 périmé est signalé comme une somme qui ne correspond pas, sans position.',
            'Validez le fichier avec tools/boot-entry-validate.'
        ],
        recovery: [
            'Démarrez normalement (l\'entrée de secours fonctionne) et réparez le fichier depuis le système.',
            'Supprimez le fichier si vous n\'avez pas besoin d\'entrées personnalisées : son absence est normale.',
            'Restaurez le fichier depuis une sauvegarde si vous en avez une.'
        ]
    },
    '001b': {
        symbol: 'BOOT_ERR_KERNEL_ACCESS',
        title: 'L\'image du noyau n\'a pas pu être ouverte ou lue',
        summary: 'Le firmware a refusé l\'accès à l\'image du noyau, ou a renvoyé une erreur de support, de système de fichiers ou d\'entrée/sortie pendant sa lecture. Contrairement à 0x0003 (fichier absent) ou 0x0001 (ELF abîmé), le chargeur n\'a jamais reçu d\'image complète à vérifier.',
        stage: 'Chargement de l\'image du noyau',
        screen: 'L\'écran d\'erreur affiche 0x001B avec le détail du chargeur et attend dix secondes avant de redémarrer. Le journal série donne l\'opération en échec et la valeur status=0x... de l\'UEFI.',
        checks: [
            'Cherchez dans le journal série [FAIL] Security/policy denial, [FAIL] Cannot open root volume, [FAIL] Kernel load search failed ou [FAIL] Cannot read the kernel file, avec son code UEFI status=0x....',
            'Vérifiez la politique Secure Boot et les journaux de sécurité du firmware si status=0x... indique EFI_SECURITY_VIOLATION ou EFI_ACCESS_DENIED.',
            'Vérifiez le câble du disque de démarrage, le contrôleur de stockage et le système de fichiers de la partition EFI si status=0x... indique une erreur de support ou d\'entrée/sortie.'
        ],
        recovery: [
            'Vérifiez le système de fichiers de la partition EFI depuis un support de secours ou un autre système.',
            'Rebranchez ou testez le disque de démarrage si le firmware a signalé une erreur de support ou d\'entrée/sortie.',
            'Si la politique Secure Boot a refusé le fichier, enregistrez la clé de signature attendue ou remettez l\'image du noyau signée.'
        ]
    },
    '001c': {
        symbol: 'BOOT_ERR_AB_METADATA',
        title: 'Les informations des emplacements A/B ne sont pas fiables',
        summary: 'Le disque de démarrage utilise deux emplacements système (A/B) et le chargeur n\'a pas pu lire ou enregistrer lequel démarrer : disque parent introuvable, deux tables de partitions en désaccord ou qui se chevauchent, copies des informations illisibles ou abîmées, disque changé pendant le choix, ou tentative de démarrage impossible à enregistrer. Démarrer quand même pourrait sauter un retour en arrière qui devait avoir lieu : le chargeur s\'arrête.',
        stage: 'Choix de l\'emplacement A/B',
        screen: 'L\'écran d\'erreur affiche 0x001C avec la ligne de détail A/B (par exemple « A/B: boot attempt not recorded ») et attend dix secondes avant de redémarrer.',
        checks: [
            'Lisez la ligne A/B du journal série : elle dit si c\'est le disque, les tables de partitions, les copies des informations ou l\'écriture de la tentative qui a échoué.',
            'Vérifiez que le disque de démarrage n\'a pas été retiré ou changé pendant le démarrage.',
            'Si l\'écriture de la tentative a échoué, testez le disque pour des erreurs d\'écriture.'
        ],
        recovery: [
            'Démarrez sur un support de secours et réparez ou réécrivez le disque de démarrage, ce qui réécrit les deux tables de partitions et les informations A/B.',
            'Remplacez le disque de démarrage s\'il signale des erreurs d\'écriture.'
        ]
    }
};


function escapeHtml(value) {
    return String(value).replace(/[&<>"']/g, (ch) => ({
        '&': '&amp;',
        '<': '&lt;',
        '>': '&gt;',
        '"': '&quot;',
        "'": '&#39;'
    })[ch]);
}

function normalizeCode(value) {
    if (!value) {
        return '';
    }
    const match = String(value).trim().match(/^[0-9a-fA-F]{4}$/);
    return match ? match[0].toLowerCase() : '';
}

function formatCode(code) {
    return code.toUpperCase();
}

function getRequestedCode() {
    const params = new URLSearchParams(window.location.search);
    const queryCode = normalizeCode(params.get('code'));
    if (queryCode) {
        return queryCode;
    }
    return normalizeCode(document.body.dataset.errorCode);
}

function getHomeHref() {
    return document.body.dataset.homeHref || '../';
}

function getRegistryHref() {
    return document.body.dataset.registryHref || './';
}

function buildOverview() {
    const homeHref = getHomeHref();
    const entries = Object.entries(BOOT_ERROR_PAGES).sort(([a], [b]) => a.localeCompare(b));
    return `
        <section class="hero-card">
            <span class="eyebrow"><span class="dot"></span> Dépannage du démarrage</span>
            <div class="overview-copy">
                <h1><span class="gradient-text">FarfaOS 64</span><br>Erreurs de démarrage</h1>
                <p>Ces pages correspondent aux QR codes affichés par le chargeur de démarrage. Scannez le code de l'écran d'erreur, ou ouvrez une adresse <code>/err/XXXX</code>, pour obtenir la marche à suivre.</p>
                <p>Si vous dépannez une vraie machine, gardez ensemble le code exact, le titre affiché à l'écran et les dernières lignes du journal série. Chaque code est volontairement précis : il mène à peu de pistes possibles.</p>
            </div>
            <div class="hero-actions">
                <a class="btn btn-primary" href="${escapeHtml(homeHref)}">Accueil du projet</a>
                <a class="btn btn-secondary" href="https://github.com/farfadet46/farfaos-64" target="_blank" rel="noopener">Code source</a>
            </div>
        </section>
        <section class="registry-grid">
            ${entries.map(([code, entry]) => `
                <a class="registry-link" href="./${code}/">
                    <span class="registry-code">0x${formatCode(code)}</span>
                    <h2>${escapeHtml(entry.title)}</h2>
                    <p>${escapeHtml(entry.summary)}</p>
                    <div class="registry-symbol">${escapeHtml(entry.symbol)}</div>
                </a>
            `).join('')}
        </section>
    `;
}

function buildErrorPage(code, entry) {
    const homeHref = getHomeHref();
    const registryHref = getRegistryHref();
    return `
        <section class="hero-shell">
            <section class="hero-card">
                <span class="eyebrow"><span class="dot"></span> Code de dépannage du démarrage</span>
                <h1><span class="gradient-text">Erreur 0x${formatCode(code)}</span><br>${escapeHtml(entry.title)}</h1>
                <p class="hero-summary">${escapeHtml(entry.summary)}</p>
                <div class="code-banner">
                    <span>0x${formatCode(code)}</span>
                    <span>-</span>
                    <span>${escapeHtml(entry.symbol)}</span>
                </div>
                <div class="hero-actions">
                    <a class="btn btn-primary" href="${escapeHtml(registryHref)}">Tous les codes</a>
                    <a class="btn btn-secondary" href="${escapeHtml(homeHref)}">Accueil du projet</a>
                </div>
            </section>

            <section class="meta-grid">
                <article class="meta-card">
                    <span class="label">Étape du démarrage</span>
                    <strong>${escapeHtml(entry.stage)}</strong>
                </article>
                <article class="meta-card">
                    <span class="label">Ce qu'on voit</span>
                    <strong>${escapeHtml(entry.screen)}</strong>
                </article>
            </section>

            <section class="panel-grid">
                <article class="panel">
                    <h2>À vérifier d'abord</h2>
                    <ul>
                        ${entry.checks.map((item) => `<li>${escapeHtml(item)}</li>`).join('')}
                    </ul>
                    <div class="panel-callout">
                        <p><strong>Astuce :</strong> joignez le code exact <code>0x${formatCode(code)}</code> à tout journal série ou photo que vous partagez. C'est le moyen le plus rapide de retrouver l'endroit de l'échec dans le chargeur.</p>
                    </div>
                </article>
                <article class="panel">
                    <h2>Pour s'en sortir</h2>
                    <ol>
                        ${entry.recovery.map((item) => `<li>${escapeHtml(item)}</li>`).join('')}
                    </ol>
                    <div class="panel-callout">
                        <p><strong>Toujours bloqué ?</strong> Signalez le modèle de la machine, la version du firmware, la disposition des disques, et si la même image démarre dans une machine virtuelle ou sur une autre machine.</p>
                    </div>
                </article>
            </section>
        </section>
    `;
}

function buildUnknownPage(code) {
    const homeHref = getHomeHref();
    const registryHref = getRegistryHref();
    const label = code ? `0x${formatCode(code)}` : 'inconnu';
    return `
        <section class="hero-shell">
            <section class="hero-card">
                <span class="eyebrow"><span class="dot"></span> Dépannage du démarrage</span>
                <h1><span class="gradient-text">Code inconnu</span><br>${escapeHtml(label)}</h1>
                <p class="hero-summary">Ce code n'est pas encore dans la liste publiée. Il peut venir d'une version plus récente, d'une faute dans l'adresse, ou d'un nouveau code pas encore documenté ici.</p>
                <div class="hero-actions">
                    <a class="btn btn-primary" href="${escapeHtml(registryHref)}">Voir les codes connus</a>
                    <a class="btn btn-secondary" href="${escapeHtml(homeHref)}">Accueil du projet</a>
                </div>
            </section>
            <section class="panel-grid">
                <article class="panel">
                    <h2>Que faire maintenant</h2>
                    <ol>
                        <li>Vérifiez que l'adresse scannée ou tapée contient bien le code hexadécimal à quatre chiffres.</li>
                        <li>Notez le titre complet affiché à l'écran et les dernières lignes du journal série si vous les avez.</li>
                        <li>Signalez le code avec la version du support de démarrage utilisé.</li>
                    </ol>
                </article>
                <article class="panel">
                    <h2>Pourquoi cela arrive</h2>
                    <ul>
                        <li>Le chargeur a reçu un nouveau code avant la mise à jour du site.</li>
                        <li>Le QR code ou l'adresse copiée contient une erreur.</li>
                        <li>L'adresse a abouti à la page de secours, faute de page dédiée.</li>
                    </ul>
                </article>
            </section>
        </section>
    `;
}

function render() {
    const app = document.getElementById('app');
    if (!app) {
        return;
    }

    const code = getRequestedCode();
    if (!code) {
        document.title = 'FarfaOS 64 — Erreurs de démarrage';
        app.innerHTML = buildOverview();
        return;
    }

    const entry = BOOT_ERROR_PAGES[code];
    document.title = entry
        ? `FarfaOS 64 — Erreur 0x${formatCode(code)}`
        : `FarfaOS 64 — Code de démarrage inconnu ${formatCode(code)}`;
    app.innerHTML = entry ? buildErrorPage(code, entry) : buildUnknownPage(code);
}

render();
