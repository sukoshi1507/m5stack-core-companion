# Protocole — Core Companion v0.3.0

Deux transports :

- **USB série** (CH9102) : **115200 bauds, 8N1**, trames **NDJSON** (une ligne = un objet
  JSON ASCII terminé par `\n`), dans les deux sens.
- **Wi-Fi** (style MiSTer Monitor) : l'appareil interroge le pont en HTTP sur le LAN
  (`GET /state?seq=n`, `POST /event`) ; voir la section « API HTTP appareil » plus bas.

Les lignes non-JSON (logs de boot ROM) sont ignorées par le pont. Le câble USB reste
utilisable en secours même quand le Wi-Fi est configuré.

Constantes firmware (v0.3.0) :

| Limite | Valeur |
|---|---|
| Cartes max | 8 (`kMaxCards`) |
| Lignes par carte | 5 côté pont, 6 côté firmware |
| Longueur ligne écran | 46 caractères (police `Font2`) |
| Articles par carte news | 5 (`kMaxNewsItems`) |
| Titre / résumé d'article | 180 / 600 caractères ASCII |
| Cartes news avec lecteur | 4 max (`kMaxNewsCards`, soit 20 articles en RAM) |
| Tampon de ligne / réponse HTTP | 13 312 octets (`gLineBuf` partagé) |
| Taille max d'une trame `state` | 12 288 octets (`MAX_WIRE_BYTES`) |
| Timeout hôte côté appareil | 30 s sans `state`/`ping` (ou sans réponse HTTP) |

## Appareil → hôte

### `hello`

Envoyé au démarrage, puis toutes les 3 s tant qu'aucun hôte n'a parlé (ou après 30 s de silence).

```json
{"type":"hello","fw":"0.3.0","device":"m5stack-core-basic","transport":"usb-serial","max_cards":8,"max_lines":6,"max_items":5,"face_frame":"rgb332","heap_free":123456,"dma_largest":60000,"caps":["display","buttons","leds","avatar","reader"]}
```

`transport` vaut `usb-serial` ou `wifi-http` selon le mode actif. `max_items` et la
capacité `reader` annoncent le lecteur de news. `face_frame` indique le tampon hors écran
du visage : `rgb565` (16 bits, si la RAM le permet), `rgb332` (8 bits, cas réel sans
PSRAM) ou `direct` (repli sans canvas). `heap_free` et `dma_largest` sont des diagnostics
mémoire facultatifs (octets), ignorables par le pont.

### `event`

```json
{"type":"event","name":"action","id":"refresh"}
{"type":"event","name":"action","id":"dismiss"}
```

- `refresh` : appui court sur C sur le visage ou une carte non-news → le pont force le
  rafraîchissement de tous les fournisseurs puis renvoie un `state`.
- `dismiss` : appui long sur C → le pont efface la carte agent la plus récente puis renvoie
  un `state`.

En Wi-Fi, les mêmes événements sont envoyés en JSON par `POST /event` (corps identique,
en-tête `X-Companion-Token` si configuré).

### `pong`

Réponse à un `ping` de l'hôte : `{"type":"pong","id":1,"uptime_ms":12345}`.

## Hôte → appareil

### `state` (snapshot complet)

Le pont envoie un snapshot dès qu'une carte change, toutes les 20 s, et en réponse à `hello`.
L'appareil affiche la carte active ; l'index est conservé par `id` quand les cartes changent.

```json
{"type":"state","v":1,"seq":7,"updated":1797542504,"cards":[
  {"id":"opencode","kind":"agent","title":"Build termine","subtitle":"OpenCode",
   "lines":["Le portage avance bien"],"footer":"opencode - maj","level":"ok"},
  {"id":"status","kind":"status","title":"ORDINATEUR","subtitle":"Compagnon USB",
   "lines":["jeu 17 dec 22:21","Hote: machine","Charge: 0.42 0.38 0.31"],
   "footer":"Maj 22:21","level":"info","accent":"#4cc9f0"}
]}
```

Champs d'une carte :

| Champ | Type | Limite | Notes |
|---|---|---|---|
| `id` | string | 23 car. | Identifiant stable ; utilisé pour conserver la page active. |
| `kind` | string | 15 car. | `status`, `weather`, `news`, `agent`, `clock`… |
| `title` | string | 39 car. | Titre principal. |
| `subtitle` | string | 47 car. | Sous-titre. |
| `lines` | string[] | 5 × 63 car. | Corps / une par ligne. Pour une carte `news`, une ligne = un titre abrégé (46 car.). |
| `footer` | string | 47 car. | Pied de carte (source, heure). |
| `level` | `info`\|`ok`\|`warn`\|`error` | 7 car. | Pilote la couleur si `accent` absent. |
| `accent` | string `#rrggbb` | 7 car. | Optionnel ; couleur d'accent. |
| `items` | objet[] | 5 max | Optionnel (cartes `news`) : `{"title":"…","body":"…"}` ASCII, titre ≤ 180 car., corps ≤ 600 car. pour le lecteur plein écran. |

Exemple de carte news avec lecteur :

```json
{"id":"news-hacker-news","kind":"news","title":"Hacker News","subtitle":"Actualites",
 "lines":["Premier titre ...","Deuxieme titre ..."],"footer":"Maj 22:21","level":"info",
 "accent":"#ff9f43",
 "items":[{"title":"Premier titre complet","body":"Resume nettoye du contenu RSS."},
          {"title":"Deuxieme titre complet","body":""}]}
```

Le pont nettoie le HTML des descriptions RSS/Atom, replie en ASCII, garde jusqu'à 5
articles par flux ; pour Hacker News (`Article URL:` / `Comments URL:`), le corps devient
`Discussion Hacker News: N points, M commentaires`. Un article sans résumé garde un corps
vide (l'écran affiche « Pas de resume disponible pour cet article. »).

Ordre de priorité (les dernières cartes sont retirées si la trame dépasse 12 288 octets) :

1. cartes agent (la plus récente d'abord, 2 max par défaut) ;
2. `status` ;
3. `weather` ;
4. `news` (une carte par flux, dans l'ordre de la config).

### `ping`

Heartbeat toutes les 5 s : `{"type":"ping","id":3}`. Toute trame valide reçue remet le
compteur de silence de l'appareil à zéro. Sans trame pendant 30 s, l'en-tête passe en
`USB --`, la LED respire en bleu et l'appareil recommence à envoyer `hello`.

### `hello`

Un `hello` reçu de l'hôte provoque une réponse `hello` immédiate de l'appareil (débogage).

## Visage, pages et bulles (firmware v0.2.1)

Le protocole ne change pas : le visage est la **page 0** par défaut, les cartes sont les pages
1..N. Le firmware déduit l'animation en comparant les snapshots `state` :

- **Carte agent nouvelle ou modifiée** (`kind: "agent"`, titre/corps/niveau changé) → saut
  immédiat au visage, bulle `<titre> - <première ligne>` (7 s), humeur selon `level`.
- **Carte actu modifiée** (`kind: "news"`, titres ou niveau changés) → une bulle par flux
  `<flux> : <première ligne>` (6 s), mise en file (6 max, valable 25 s). Une nouvelle carte
  d'erreur actu déclenche aussi une bulle ; un flux sain ajouté non.
- **Appui court sur C** (visage) → bulle « Je rafraichis... » ; au `state` suivant, les bulles
  d'actus remplacent cette bulle, ou « Tout est a jour ! » si rien n'a changé.
- **Premier `state`** → « Coucou ! Connecte en USB. » ; **retour du pont** après absence →
  « Me revoila ! » ; **hors-ligne** → visage `Sleepy` avec `z z`, bulles effacées.
- **Appui long sur C** (visage, s'il existe une carte agent) → « Message efface ! ».
- **Bulles** : texte ASCII replié sur 4 lignes × 36 caractères max (tronqué par « ... »),
  cadre blanc à bord noir et queue pointant vers le visage ; 18 px par ligne.
- **Navigation** : depuis le visage, A court → dernière carte, B court → première carte. Dans
  les cartes, A/B naviguent ; depuis la première carte A revient au visage, depuis la dernière
  B revient au visage. Retour automatique après 15 s sans appui.
- **Apparence** : fond **noir**, traits du visage **blancs**, joues roses (`Happy`), point et
  texte de statut colorés, bulle blanche à texte/encre noirs. Le groupe visage est centré
  verticalement (`kFaceBaseDy = -34`) et descend un peu quand une bulle apparaît
  (`+ 8 px` par ligne de bulle) pour ne pas cacher les sourcils.
- **Humeurs** : `Neutral`, `Happy`, `Angry`, `Sad`, `Doubt`, `Sleepy`, `Surprised`. Sans bulle
  et en ligne : `Neutral` ; hors-ligne : `Sleepy` (yeux fermés + `z z`).
- **Animation** : image complète toutes les ~70 ms (~14 i/s) : clignements aléatoires 170 ms
  toutes ~2–5 s, regard par pas de 1 px, respiration ±3 px. Chaque image est dessinée dans un
  `M5Canvas` hors écran (16 bits si possible, sinon 8 bits RGB332) puis poussée en un seul
  `pushSprite` — pas d'effacement plein écran visible, donc pas de scintillement. Repli
  `direct` si aucune allocation n'aboutit.

## Boutons et LED (firmware)

| Contexte | Bouton A (G39) | Bouton B (G38) | Bouton C (G37) |
|---|---|---|---|
| Visage | court : dernière carte | court : première carte | court : `action refresh` ; long : `action dismiss` |
| Cartes | court : page précédente / retour visage | court : page suivante / retour visage | court : `action refresh` ; long : `action dismiss` |
| Partout | long : écran éteint / rallumé | long : luminosité 200 → 100 → 35 | — |

LED SK6812 (GPIO15, 10 pixels, 5 par côté de la base M5GO Bottom), rafraîchies à 25 i/s
(maître 96/255, motifs mis à l'échelle par pixel, aucun changement de protocole) :

| État | Motif |
|---|---|
| Hors ligne | Respiration bleue lente (~3,2 s), léger décalage entre LED. |
| Rafraîchissement (`gRefreshPending`) | Comète bleu/blanc qui balaie la rampe de gauche à droite et revient. |
| Visage, bulle | Vague de l'humeur + éclair blanc en dégradé depuis le centre pendant 550 ms. |
| Visage, `Happy` | Onde verte qui roule le long des côtés. |
| Visage, `Angry` | Battement rouge rapide, moitié côté boutons légèrement plus vive. |
| Visage, `Doubt` | Balancier ambre : un côté s'allume pendant que l'autre faiblit. |
| Visage, `Sad` / `Sleepy` | Respiration indigo lente et basse. |
| Visage, `Surprised` | Scintillement orange rapide. |
| Visage, `Neutral` | Respiration cyan douce avec léger ripple. |
| Cartes | Accent de la carte en respiration douce + marqueur lumineux sur la LED `gActiveIndex % 10`. |

La trame de broches est `NEO_GRB + NEO_KHZ800` ; si les couleurs rouge/vert sont inversées
sur l'exemplaire, passer à `NEO_RGB`. L'ordre physique des 10 LED (5 par côté) reste à
confirmer à l'œil : si un motif paraît inversé d'un côté, permuter les index dans
`updateLeds()` (par ex. `i` ↔ `9 - i`).

## API HTTP locale (pont)

Écoute par défaut sur `127.0.0.1:8765` (jamais exposée au réseau par défaut).

| Méthode | Route | Corps | Réponse |
|---|---|---|---|
| `GET` | `/health` | — | `{"ok":true,"service":"m5stack-core-companion","cards":2}` |
| `POST` | `/notify` | `{"source":"opencode","title":"...","body":"...","level":"ok","ttl":900}` | `{"ok":true,"id":"opencode"}` |
| `POST` | `/clear` | `{"latest":true}` ou `{"id":"opencode"}` | `{"ok":true,"removed":"opencode"}` |

Champs de `/notify` : `source` (défaut `agent`), `id` (défaut = `source`), `title`, `body` ou
`lines`, `subtitle`, `footer`, `level`, `accent`, `ttl` (borné entre 5 s et 24 h).
