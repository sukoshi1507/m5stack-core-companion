# Feuille de route — Core Companion

## v0.1 — Préparation (fait, 17/12/2026)

- [x] Projet `m5stack-core-companion/` créé (firmware PlatformIO + pont Python + docs).
- [x] Firmware MVP : écran 320×240, 3 boutons, 10 LED, protocole NDJSON, tampons fixes
      sans PSRAM. **Compilé** (`pio run` → 505 581 octets, 34 684 o RAM), **non flashé**.
- [x] Pont hôte : statut ordinateur, météo Open-Meteo, actualités RSS/Atom,
      notifications agent via HTTP local, CLI `run` / `notify` / `clear` / `doctor`.
- [x] Plugin OpenCode V2 (outil `companion_notify`) et hook Claude Code fournis.
- [x] 23 tests unitaires OK ; simulation `--simulate` et API HTTP testées hors appareil.
- [x] Docs : architecture, protocole, matériel, roadmap ; sauvegarde noire vérifiée.

## v0.2 — Premier flash et validation matérielle (prochaine étape)

- [x] Core noire identifiée par son MAC (`08:f9:e0:d1:f2:84`), sauvegarde SHA-256 vérifiée.
- [x] Firmware compagnon flashé (`pio run -t upload --upload-port /dev/ttyACM0`) ; hashes
      esptool vérifiés ; `hello` `fw=0.1.0` et `pong` reçus par le pont.
- [x] Rotation validée sur matériel : `setRotation(0)` → paysage 320×240, boutons en bas.
- [ ] Valider : boutons A/B/C (court/long), luminosité, couleurs/ordre des LED.
      (Bouton C `action refresh` déjà reçu par le pont ; LED à confirmer.)
- [x] Correctif rotation appliqué et reflashé (v0.1.0) ; reste `NEO_RGB` si couleurs inversées.
- [ ] Documenter le retour matériel complet dans `docs/hardware.md` et `notes/`.

## v0.2.x — Visage par défaut + bulles BD + LED animées + rendu canvas (flashé, validation en cours)

Implémenté le 17/12/2026 après retours utilisateur : « le mode par défaut c'est le visage et
si on appuie on peut voir le reste ; le robot doit être interactif avec des bulles comme une
bande dessinée quand une news est rafraîchie », puis « écran noir avec des éléments de visage
en blanc (et garder les autres éléments en couleur) », « le visage est mal centré » et
« le rafraîchissement est clignotant ».

- [x] Renderer visage maison dans `firmware/src/main.cpp` (pas de dépendance
      `m5stack-avatar` finalement : contrôle total du layout, des bulles et du rendu sans
      tâche FreeRTOS concurrente) : yeux, sourcils, bouche, clignements, regard, respiration,
      humeurs `Neutral`, `Happy`, `Angry`, `Sad`, `Doubt`, `Sleepy`, `Surprised`.
- [x] Visage = page 0 par défaut ; A/B ouvrent les cartes puis naviguent ; retour au visage
      depuis les extrémités ou après 15 s sans appui ; C refresh / C long dismiss conservés.
- [x] Bulles BD : notif agent (saut au visage), actualités rafraîchies (une bulle par flux),
      « Je rafraichis... », « Tout est a jour ! », « Coucou ! Connecte en USB. »,
      « Me revoila ! », « Message efface ! » ; file de 6 bulles, 4 lignes × 36 caractères.
- [x] Humeurs mappées sur les niveaux (`ok` → Happy, `warn` → Doubt, `error` → Angry) et LED
      alignées sur l'humeur / l'accent de carte ; mode hors-ligne `Sleepy` avec `z z`.
- [x] Animations des 10 LED latérales (5 par côté, G15, 25 i/s) : respiration bleue hors ligne,
      comète bleu/blanc pendant un rafraîchissement, vague colorée selon l'humeur, éclair
      blanc centripète à l'apparition d'une bulle, respiration d'accent + marqueur de page en
      mode cartes. Aucun changement de protocole.
- [x] v0.2.1 : fond noir, traits du visage blancs, joues/statut/bulle colorés, visage recentré
      verticalement (`kFaceBaseDy = -34`, descente animée sous les bulles).
- [x] v0.2.1 : rendu hors écran `M5Canvas` 8 bits RGB332 (77 Ko, le 16 bits de 154 Ko ne rentre
      pas sans PSRAM) poussé en un `pushSprite` toutes les ~70 ms → plus d'effacement plein
      écran, clignotement corrigé. `hello` expose `face_frame` + diagnostics mémoire.
- [x] Compilation validée : `firmware.bin` 529 440 o, RAM statique 40 900 o (7,7 %), flash
      529 081 o (16,8 %), sans PSRAM.
- [x] Flashé sur la **Core noire** : v0.2.0 à 22:50, v0.2.1 à 22:58 (sauvegarde vérifiée avant
      chaque écriture, « Hash of data verified ») ; pont reconnecté, `hello fw=0.2.1`,
      `face_frame: "rgb332"`, `heap_free: 174236`, `dma_largest: 110580` reçus.
- [ ] Valider à l'œil le rendu (~14 i/s), les bulles, les boutons A/B, les motifs des LED et
      l'ordre physique gauche/droite (permuter les index si un motif est inversé d'un côté).
- [ ] Option : réactions aux appuis A/B (« caresse » → Happy), petits sons via G25.
      Pas de servos : on garde le compagnon écran + 3 boutons + LED.

Note : le firmware Stack-chan actuel (`stack-chan/stack-chan`, Moddable/JS, MODs, WebRTC)
est une autre base, orientée CoreS3 avec servos ; il ne se greffe pas tel quel sur notre
firmware Arduino C++ et notre pont USB. On reprend le rendu du visage, pas l'écosystème.

## v0.5 — Mode autonome Wi-Fi (sans pont)

Objectif : l'appareil se connecte au Wi-Fi et récupère lui-même météo + RSS.

- [ ] Provisionnement Wi-Fi (portail captif ou commandes série) avec stockage dédié, sans
      lire la NVS du launcher d'origine.
- [ ] Client HTTP(S) + parsing JSON/RSS côté ESP32 (attention RAM sans PSRAM, TLS coûteux).
- [ ] Horloge NTP, rafraîchissement périodique, cache dans la partition `spiffs`.
- [ ] Bascule automatique : mode USB compagnon si l'hôte est présent, sinon mode autonome.
- [ ] Bouton C long en mode autonome pour rafraîchir / changer de mode.

## v0.6 — Confort et périphériques M5GO Bottom

- [ ] Jauge batterie via IP5306 (I2C 0x75) ou tension batterie.
- [ ] Veille / extinction automatique après inactivité.
- [ ] Volume sonore / bips discrets via le haut-parleur G25 (bouton ou niveau).
- [ ] Page horloge, minuteur, ou niveau micro (VU-mètre) si utile.
- [ ] Thème clair/sombre ou contraste configurable.

## v1.0 — Publication éventuelle

- [ ] README, captures/maquettes, binaire prêt à flasher + `m5burner.json`.
- [ ] Vérifier qu'aucune sauvegarde, clé, SSID ou coordonnée réelle n'est publiée.
