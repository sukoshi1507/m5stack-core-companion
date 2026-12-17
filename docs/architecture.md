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
   │  NewsProvider (RSS/Atom, 1 carte par flux)                 │
   │  Bridge: priorité, snapshot JSON, heartbeat 5 s            │
   └───────────────────────────┬─────────────────────────────────┘
                               │ USB série 115200 8N1 (NDJSON)
                               ▼
   ┌───────────────────── M5Stack Core noire ────────────────────┐
   │  UART0 / CH9102 ──> parseur JSON (ArduinoJson, tampon 4 Ko) │
   │  cartes en RAM fixe (8 × ~590 o, pas de PSRAM)              │
   │  rendu M5GFX/ILI9342C 320×240, boutons, 10 LED SK6812       │
   └──────────────────────────────────────────────────────────────┘
```

## Choix de conception

- **Pont hôte plutôt que Wi-Fi dans le firmware** : l'appareil est déjà branché en USB pour
  l'alimentation et le compagnon ; le pont Python gère le réseau, les flux RSS, la météo et
  les intégrations sans consommer la RAM de l'ESP32 ni stocker de secrets Wi-Fi. Un mode
  Wi-Fi autonome pourra être ajouté plus tard côté firmware.
- **Snapshots complets** : le pont envoie l'état complet des cartes (max 8, ~1,3 Ko en
  pratique). Le firmware n'a pas de logique de fusion : moins de bugs, pas de fuite mémoire.
- **RAM fixe côté firmware** : aucune `String` pour les cartes ; `char[]` + `strlcpy` +
  `ArduinoJson` suffisent sur un ESP32 sans PSRAM (40 900 o de RAM statique mesurés en
  v0.2.1 avec visage, bulles, LED et canvas). Le tampon du visage est alloué sur le tas :
  16 bits (320×240×2 = 153,6 Ko) ne tient pas dans le plus gros bloc DMA libre (~110 Ko
  mesuré), le repli 8 bits RGB332 (76,8 Ko) est donc utilisé (`face_frame: "rgb332"`,
  `heap_free` ≈ 174 Ko restants).
- **ASCII côté appareil** : `ascii_fold()` + `wrap_text()` côté pont garantissent des lignes
  de 46 caractères affichables avec `Font2` ; le firmware tronque de toute façon par
  `setClipRect`.
- **HTTP sur `127.0.0.1`** : l'API de notification est locale à la machine. Aucune
  authentification n'est nécessaire tant que le bind reste sur loopback.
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
3. Démarrage du lien série (ou `PrintLink` en `--simulate`).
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
  repli 8 bpp RGB332 (77 Ko, suffisant sans PSRAM), sinon rendu direct. `drawAvatar()` cible
  `gCanvas` puis `pushSprite(&M5.Display, 0, 0)` une fois l'image terminée (une image toutes
  les 70 ms, ~14 i/s) : supprime l'effacement/redessin plein écran qui scintillait.
  `gFaceFrameMode` (`rgb565`/`rgb332`/`direct`) et les stats mémoire sont exposés dans `hello`.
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

- `host/tests/` : 23 tests `unittest` (protocole, repli ASCII, limites, fournisseurs avec
  HTTP simulé, TTL/ordre du store, serveur HTTP local, orchestration du pont avec lien et
  fournisseurs factices). Aucun test n'ouvre de port série.
- Firmware : `pio run` vérifie la compilation et la taille ; les tests matériels restent à
  faire sur la Core noire branchée.
