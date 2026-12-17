# Architecture — Core Companion

## Vue d'ensemble

```
   OpenCode (plugin) ─┐
   Claude Code (hook) ─┤ HTTP localhost:8765
   CLI notify / curl ──┘          │
                                   ▼
   ┌───────────────────── Pont hôte Python ─────────────────────┐
   │  ControlServer ──> CardStore (cartes agent, TTL)           │
   │  StatusProvider (local)                                    │
   │  WeatherProvider (Open-Meteo, cache implicite)             │
   │  NewsProvider (RSS/Atom + résumés nettoyés, 1 carte/flux)  │
   │  DeviceServer HTTP 0.0.0.0:8766 (/state, /event, jeton)    │
   │  Bridge: priorité, snapshot JSON, heartbeat 5 s            │
   └───────────────┬───────────────────────────────┬────────────┘
                   │ USB série 115200 8N1 (NDJSON) │ Wi-Fi LAN HTTP :8766
                   ▼                               ▼
   ┌───────────────────── M5Stack Core noire ────────────────────┐
   │  UART0 / CH9102 ou client HTTP (WiFi), parseur tampon 13 Ko │
   │  cartes en RAM fixe + lecteur news (ArduinoJson, no PSRAM)  │
   │  visage kawaii, cartes, lecteur plein écran 8bpp            │
   │  M5GFX/ILI9342C 320×240, boutons, 10 LED SK6812             │
   │  portail captif AP WPA2 (provisionnement, NVS "companion")   │
   └──────────────────────────────────────────────────────────────┘
```

## Choix de conception

- **Pont hôte pour les données, deux transports vers l'appareil** : le pont Python gère le
  réseau, les flux RSS, la météo et les intégrations sans consommer la RAM de l'ESP32. En
  USB, il pousse les `state` et `ping` en NDJSON ; en Wi-Fi (style `MiSTer_monitor`),
  l'appareil tire l'état par `GET /state?seq=` (204 si inchangé) et poste les événements
  boutons par `POST /event`, ce qui permet de l'utiliser sans câble sur batterie. Un mode
  totalement autonome (sans pont, TLS embarqué) reste en feuille de route.
- **Snapshots complets** : le pont envoie l'état complet des cartes (max 8, jusqu'à
  12 288 octets avec les résumés d'articles). Le firmware n'a pas de logique de fusion :
  moins de bugs, pas de fuite mémoire.
- **RAM fixe côté firmware** : aucune `String` pour les cartes ; `char[]` + `strlcpy` +
  `ArduinoJson` suffisent sur un ESP32 sans PSRAM (91 752 o de RAM statique en v0.3.0 avec
  Wi-Fi/WebServer, soit 17,2 %). Un unique tampon `gLineBuf` de 13 312 octets sert à la
  fois de ligne série et de réponse HTTP (jamais les deux à la fois : une réception série
  interrompt une requête HTTP en cours). Le visage et le lecteur utilisent un canvas 8 bits
  RGB332 (76,8 Ko) : le 16 bits (153,6 Ko) ne tient pas dans le plus gros bloc DMA libre
  (~110 Ko mesuré), d'où `face_frame: "rgb332"`. Le lecteur réutilise le même canvas 8 bits.
- **ASCII côté appareil** : `ascii_fold()` + `wrap_text()` côté pont garantissent des lignes
  de 46 caractères affichables avec `Font2` ; le firmware tronque de toute façon par
  `setClipRect`.
- **HTTP sur `127.0.0.1`** : l'API de notification est locale à la machine. Aucune
  authentification n'est nécessaire tant que le bind reste sur loopback.
- **API appareil sur le LAN (`DeviceServer`, port 8766)** : `GET /state` et `POST /event`
  acceptent un jeton optionnel `X-Companion-Token` (recommandé hors réseau de confiance) ;
  `/health` reste ouvert. Le firmware stocke SSID/mot de passe Wi-Fi, hôte, port et jeton
  dans la NVS dédiée `companion` (jamais la NVS d'origine du launcher). Le portail captif
  (AP `CoreCompanion-XXXX` en WPA2, clé dérivée du MAC) ne sert qu'au provisionnement.
- **Pas de secret dans le dépôt** : la configuration locale
  (`~/.config/m5stack-core-companion/config.json`) peut contenir des coordonnées ou des flux
  privés ; le fichier `config.example.json` n'en contient pas. Les sauvegardes `backups/`
  restent hors publication.
- **Résilience** : erreur d'un flux RSS → les autres continuent ; erreur météo → carte
  d'erreur ou dernière carte conservée ; pont arrêté → l'appareil affiche l'attente et
  réessaie `hello` toutes les 3 s ; débranchement → reconnexion série automatique.

## Cycle de vie du pont

1. Chargement config (défauts ← `config.json` local).
2. Démarrage du serveur HTTP local (si activé).
3. Démarrage du lien série (ou `PrintLink` en `--simulate`) et du serveur HTTP appareil
   (`device_http`, si activé).
4. Rafraîchissement initial de tous les fournisseurs.
5. Boucle 50 ms :
   - traite les messages de l'appareil (`hello`, `event`, `pong`, reconnexion) ;
   - rafraîchit les fournisseurs dont le timer est échu ;
   - envoie un `state` si sale ou toutes les 20 s ;
   - envoie un `ping` toutes les 5 s.
6. Arrêt propre sur SIGINT/SIGTERM : fermeture du port série et du serveur HTTP.

## Firmware : visage, machines à états

- `gHostSeen` + `gLastHostMs` : hôte considéré en ligne si une trame valide a été reçue
  depuis moins de 30 s.
- `gCards[]` / `gIncoming[]`, `gActiveIndex`, `gActiveId` : état d'affichage ; l'index est
  retrouvé par `id` après un nouveau snapshot. `gIncoming[]` permet de comparer l'ancien et
  le nouveau snapshot avant de remplacer `gCards[]`.
- `gOnAvatar` : page 0 = visage (défaut) ; `false` = page carte `gActiveIndex`. Retour au
  visage depuis la première/dernière carte ou après 15 s sans appui.
- **Visage** : renderer maison dans `main.cpp` (aucune bibliothèque externe, aucune tâche
  FreeRTOS concurrente). Fond noir, traits blancs, joues/statut/bulle colorés ; groupe
  centré verticalement (`kFaceBaseDy = -34`, respiration ±3 px) et décalé vers le bas de
  `8 px` par ligne de bulle (`gFaceDy`, lissé) pour laisser voir les sourcils. Clignements,
  regard par pas de 1 px, humeurs `Neutral`, `Happy`, `Angry`, `Sad`, `Doubt`, `Sleepy`,
  `Surprised` ; `Sleepy` + `z z` hors-ligne.
- **Canvas hors écran** : `M5Canvas gCanvas` en 16 bpp si `createSprite()` réussit, sinon
  repli 8 bpp RGB332 (77 Ko, suffisant sans PSRAM), sinon rendu direct. `drawAvatar()` et
  `drawReader()` ciblent `gCanvas` puis `pushSprite(&M5.Display, 0, 0)` une fois l'image
  terminée (visage : toutes les 70 ms, ~14 i/s) : supprime l'effacement/redessin plein
  écran qui scintillait. `gFaceFrameMode` (`rgb565`/`rgb332`/`direct`) et les stats mémoire
  sont exposés dans `hello`.
- **Visage v0.3.0** : kawaii façon chibi — cheveux rose pastel, couettes avec nœuds cyan,
  ahoge, immenses yeux pétillants (iris violet/cyan, grands reflets, cils), joues roses,
  nez minuscule et bouche « chat » ; sourcils et bouche suivent l'humeur, étincelles
  animées autour du visage. Le groupe descend sous les bulles (`gFaceDy` lissé) ; le canvas
  étant à 256 couleurs, les dégradés sont simulés par aplats et les couleurs restent pastel.
- **Cartes news et lecteur** : sur une carte `news`, les titres de `lines` sont surlignables
  (`gNewsSel`), A/B changent la sélection (et de page aux extrémités). C court ouvre le
  lecteur : `wrapReaderText()` replie titre (180 car.) et corps (600 car.) **en pixels**
  (`textWidth` de `Font2`) sur la largeur utile de 300 px, donc les lignes remplissent
  l'écran au lieu de s'arrêter à un nombre fixe de caractères, `drawReader()` peint étoiles scintillantes, barres de cuivre, titre ambre et
  corps blanc qui défile à ~18 px/s ; la progression est en bas. A/B passent d'un article à
  l'autre, C ferme. Le lecteur est conservé à travers un `state` (même `id` de carte,
  articles mis à jour) et se ferme si la carte disparaît ; le timeout de 15 s est désactivé
  pendant la lecture.
- **Bulles** : `gBubbleActive` + file circulaire de 6 `BubbleMsg` (TTL 25 s). Les changements
  sont détectés en comparant `gIncoming[]` à `gCards[]` : carte `agent` nouvelle/modifiée
  (saute au visage, bulle 7 s), carte `news` modifiée ou nouvelle carte d'erreur (une bulle
  de 6 s par flux). Le texte est replié sur 4 lignes × 36 caractères.
- **Rafraîchissement** : appui court sur C dans le visage → bulle « Je rafraichis... »,
  `gRefreshPending` ; au `state` suivant les bulles d'actus la remplacent, sinon « Tout est a
  jour ! ». Appui long → « Message efface ! » s'il y a une carte agent.
- **LED de côté** (`updateLeds()`, 10 × SK6812 sur G15, 25 i/s) : motif calculé à partir du
  même état, sans protocole supplémentaire — respiration bleue hors ligne, comète bleu/blanc
  pendant `gRefreshPending`, vague colorée selon l'humeur courante (celle de la bulle active
  sinon `Neutral`), éclair blanc centripète de 550 ms au démarrage d'une bulle
  (`gBubbleStartMs`), accent en respiration + marqueur de page dans les cartes. Le maître est
  fixé à 96/255 et chaque pixel est multiplié par un facteur 0..1 (`scaleRgb`).
- `gDirty` : force un redessin immédiat (cartes) ou le prochain rendu visage. En mode cartes,
  redessin complet en `startWrite()/endWrite()` uniquement à l'état sale ; en mode visage,
  boucle d'animation à 70 ms.

## Tests

- `host/tests/` : 30 tests `unittest` (protocole, repli ASCII, limites, `items` news et
  résumés RSS/HN, fournisseurs avec HTTP simulé, TTL/ordre du store, serveur HTTP local,
  `DeviceServer` : santé, jeton, 204 sur `seq` inchangé, `POST /event`, orchestration du
  pont avec lien et fournisseurs factices). Aucun test n'ouvre de port série.
- Firmware : `pio run` vérifie la compilation et la taille ; les tests matériels restent à
  faire sur la Core noire branchée.

## Mode Wi-Fi et portail captif (firmware v0.3.0)

- Au démarrage, `loadWifiConfig()` lit la NVS `companion` (SSID, mot de passe, hôte, port,
  jeton, mode `wifi`/`usb`). Sans configuration ou si **C est maintenu ~1,6 s au boot**, le
  portail captif démarre : AP `CoreCompanion-XXXX` (WPA2, clé `core-XXXXXXXXXXXX`, dérivées
  du MAC), DNS fourre-tout et `WebServer` sur `192.168.4.1:80` (page de configuration +
  scan des réseaux + redirection captives). L'enregistrement écrit la NVS puis redémarre.
- `startWifiSta()` lance la connexion STA 2,4 GHz (état affiché sur un écran d'attente
  `drawWifiSplash()`). Si la connexion échoue ou que l'hôte ne répond pas pendant 25 s,
  `serviceWifi()` bascule sur le portail de secours.
- `serviceWifi()` interroge `GET /state?seq=<n>` dès que `gDirtyHttp` est posé ou toutes les
  ~1,5 s (réponse 204 = rien de neuf, l'hôte est marqué vivant). `sendUserAction()` poste
  `{"type":"event","name":"action","id":...}` sur `/event`, par série si un état série
  récent existe (<8 s), sinon par HTTP.
- **Bascule à chaud** : A+B maintenus ~1,1 s appellent `toggleTransportMode()` — passage en
  USB (Wi-Fi coupé, `mode=usb` en NVS) ou en Wi-Fi (`startWifiSta()` ou portail si non
  configuré, `mode=wifi` en NVS). Le portail propose aussi le mode dans son formulaire.
- Le câble USB reste actif en permanence (réception série), ce qui permet de revenir en USB
  même si le Wi-Fi est mal configuré.
