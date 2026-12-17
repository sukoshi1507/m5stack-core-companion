# M5Stack Core Companion

Transformer l'appareil **noir** (M5Stack Core/Basic gen.1 sur base M5GO Bottom) en petit
compagnon USB : un écran 320×240, trois boutons et dix LED branchés sur l'ordinateur, qui
affiche le statut de la machine, la météo, les actualités et les messages d'OpenCode / Claude.

> **État au 18/12/2026** — firmware **v0.3.0 flashé sur la Core noire** (17/12 à 23:46, puis
> reflash à 00:00 avec le visage kawaii et la césure du lecteur corrigée ; « Hash of data
> verified », sauvegarde 16 Mo re-vérifiée `1159d5b4…`). La v0.3.0 ajoute le visage pastel
> façon chibi, le lecteur de news plein écran, le mode Wi-Fi style MiSTer Monitor et la
> bascule USB ↔ Wi-Fi. Compilation : 1 043 857 o de flash (33,2 %), 92 976 o de RAM
> statique (17,5 %). Pont reconnecté, `hello fw=0.3.0` reçu ; validation matérielle du
> visage, du lecteur et du Wi-Fi en cours.

## Ce que fait le MVP

| Élément | Comportement |
|---|---|
| Écran par défaut | **Visage animé kawaii** 320×240 façon chibi : cheveux rose pastel avec reflets, couettes et nœuds cyan, ahoge, immenses yeux pétillants (iris violet/cyan, grands reflets), cils, joues roses avec blush, nez minuscule, bouche « chat » ; clignements, regard qui vagabonde, respiration et étincelles animées. Humeurs (`Happy`, `Angry`, `Sad`, `Doubt`, `Sleepy`, `Surprised`, `Neutral`). Rendu hors écran en canvas 8 bits RGB332 puis envoyé en une fois pour éviter le scintillement. |
| Bulles BD | À l'arrivée d'une notification agent ou quand des titres d'actualités changent : bulle style bande dessinée avec le titre / la une, et humeur associée (`ok` → sourire, `warn` → doute, `error` → colère). Aussi : « Coucou ! Connecte en USB/WiFi. », « Je rafraichis... », « Tout est a jour ! », « Me revoila ! », « Message efface ! », « Mode USB / WiFi MiSTer ». |
| Pages de cartes | Visibles en appuyant sur A ou B : notifications agents, statut ordinateur, météo, actualités (une page par flux). |
| Lecteur de news plein écran | Sur une carte actualités, A/B sélectionnent un titre (aux extrémités A/B changent de page). C court ouvre le lecteur : étoiles scintillantes, barres de cuivre animées, titre ambre, résumé blanc qui défile verticalement en douceur (~18 px/s), barre de progression, compteur d'articles. A/B passent à l'article précédent/suivant (boucle), C revient à la liste, C long efface la dernière notif agent. |
| Bouton A (gauche) | Visage : appui court ouvre la dernière carte. Cartes : page précédente (depuis la première → retour au visage) ; sur une carte news, sélectionne le titre précédent. Lecteur : article précédent. Appui long : éteint / rallume l'écran. |
| Bouton B (milieu) | Visage : appui court ouvre la première carte. Cartes : page suivante (depuis la dernière → retour au visage) ; sur une carte news, sélectionne le titre suivant. Lecteur : article suivant. Appui long : cycle de luminosité (200 → 100 → 35). |
| Bouton C (droite) | Appui court : rafraîchit les données (météo, actus, statut) ou ouvre le lecteur sur une news sélectionnée / revient à la liste. Appui long : efface la notification agent la plus récente. |
| A+B maintenus ~1,1 s | Bascule le mode de transport **USB ↔ Wi-Fi (style MiSTer Monitor)** à chaud, mémorisé dans la NVS dédiée `companion`. |
| Retour automatique | Après 15 s sans appui dans les cartes, retour au visage (désactivé pendant la lecture d'un article). |
| 10 LED M5GO Bottom | 5 LED par côté. **Hors ligne** : respiration bleue lente. **Rafraîchissement** : comète bleu/blanc. **Visage** : onde colorée selon l'humeur, éclair blanc à l'apparition d'une bulle. **Cartes** : accent en respiration + marqueur de page. **Lecteur** : vague ambre/orange qui parcourt les LED. **Portail Wi-Fi** : respiration violet/ambre. |
| USB série | CH9102, 115200 8N1, JSON par ligne (NDJSON). |
| Wi-Fi | Mode client 2,4 GHz **style MiSTer Monitor** : l'appareil interroge le pont hôte en HTTP (`/state?seq=`) et lui envoie les événements boutons (`/event`). Provisionnement par **portail captif** (AP WPA2 dédié, NVS `companion`, sans lire la NVS d'origine du launcher). |

Le pont tourne sur l'ordinateur (Python) et pousse des **snapshots** de cartes à l'appareil.
Les fournisseurs sont :

- `status` : date/heure, nom d'hôte, charge moyenne (local, aucune donnée sensible) ;
- `weather` : Open-Meteo, sans clé API (lieu ou coordonnées dans la config locale) ;
- `news` : flux RSS/Atom configurables (Hacker News et Le Monde par défaut), avec pour
  chaque une le titre complet et un résumé nettoyé (jusqu'à 180 + 600 caractères ASCII)
  envoyés dans `items` pour le lecteur plein écran ;
- `agent` : cartes poussées par OpenCode, Claude Code ou n'importe quel script via l'API HTTP
  locale `http://127.0.0.1:8765/notify` (TTL par défaut 900 s, 2 cartes agent max).

L'écran et les cartes sont volontairement en ASCII : les accents sont repliés côté pont
(`Météo` → `Meteo`) pour rester compatibles avec les polices de l'écran.

## Arborescence

```
m5stack-core-companion/
├── README.md
├── config.example.json
├── assets/cover.svg
├── docs/
│   ├── architecture.md
│   ├── hardware.md
│   ├── protocol.md
│   └── roadmap.md
├── firmware/               # PlatformIO (Arduino ESP32)
│   ├── platformio.ini
│   ├── partitions.csv
│   └── src/main.cpp
├── host/                   # pont Python
│   ├── pyproject.toml
│   ├── requirements.txt
│   ├── companion_bridge/
│   └── tests/
└── integrations/
    ├── opencode/core-companion/index.ts   # plugin OpenCode V2 (outil companion_notify)
    └── claude-code/notify_hook.py         # hook Claude Code -> /notify
```

Notes matérielles et décisions : dossier `notes/` local du projet (non publié).

## Démarrage rapide — côté ordinateur (sans appareil)

```bash
cd host
python3 -m venv .venv && . .venv/bin/activate
pip install -e .
companion-bridge doctor
companion-bridge run --simulate --no-http   # affiche les trames NDJSON, aucun port série ouvert
```

Pour utiliser une configuration personnelle (lieu météo, flux, port) :

```bash
mkdir -p ~/.config/m5stack-core-companion
cp config.example.json ~/.config/m5stack-core-companion/config.json
# éditer le fichier, puis :
companion-bridge run                       # ouvre le port configuré et l'API HTTP locale
```

En simulation avec l'API HTTP, dans un autre terminal :

```bash
companion-bridge notify --source opencode --title "Build termine" \
  --body "Le portage avance bien" --level ok
companion-bridge notify --source claude --title "Question" \
  --body "Valider le plan de test ?" --level warn
curl -s http://127.0.0.1:8765/health
companion-bridge clear                    # efface la notification la plus recente
```

### Intégration OpenCode

Copier le plugin local :

```bash
mkdir -p ~/.config/opencode/plugins/core-companion
cp integrations/opencode/core-companion/index.ts ~/.config/opencode/plugins/core-companion/index.ts
```

OpenCode V2 charge automatiquement les dossiers de `~/.config/opencode/plugins/`. Le plugin
enregistre l'outil `companion_notify` (namespace `companion`, outil `notify`) que l'agent peut
appeler pour afficher un titre, un corps et un niveau (`info`, `ok`, `warn`, `error`) sur
l'écran. Si le pont n'est pas lancé, l'outil répond simplement que le compagnon est injoignable.
Endpoint par défaut : `http://127.0.0.1:8765` (surchargeable via l'option `endpoint` du plugin).
Le plugin n'a pas encore été chargé dans une session OpenCode réelle (à valider à la prochaine
utilisation) ; le hook Claude Code, lui, a été testé en simulation contre l'API HTTP locale.

### Intégration Claude Code

Ajouter les hooks dans `~/.claude/settings.json` (remplacer `/ABS/PATH` par le chemin réel) :

```json
{
  "hooks": {
    "Notification": [
      { "matcher": "", "hooks": [{ "type": "command", "command": "python3 /ABS/PATH/integrations/claude-code/notify_hook.py" }] }
    ],
    "Stop": [
      { "hooks": [{ "type": "command", "command": "python3 /ABS/PATH/integrations/claude-code/notify_hook.py --event Stop" }] }
    ]
  }
}
```

Le script lit le JSON du hook sur `stdin`, en extrait un titre et un message, poste sur
`/notify` puis sort toujours avec le code 0 pour ne jamais bloquer Claude Code.

### Depuis n'importe quel outil

```bash
curl -s -X POST http://127.0.0.1:8765/notify \
  -H 'Content-Type: application/json' \
  -d '{"source":"mon-outil","title":"Termine","body":"Rapport disponible","level":"ok","ttl":600}'
```

## Mode Wi-Fi style MiSTer Monitor

Inspiré de `chipster6502/MiSTer_monitor` : un serveur hôte expose l'état en JSON et le
firmware ESP32 l'interroge en HTTP, au lieu de dépendre du câble USB.

1. Côté PC, dans `~/.config/m5stack-core-companion/config.json`, activer `device_http`
   (défaut : `0.0.0.0:8766`) et **définir un `token`** si le réseau local n'est pas de
   confiance. Lancer `companion-bridge run`.
2. Côté appareil : au premier démarrage sans configuration, ou en **maintenant C ~1,6 s au
   démarrage**, l'écran affiche `CONFIG WIFI` avec le nom de l'AP
   (`CoreCompanion-XXXX`) et sa clé (`core-XXXXXXXXXXXX`).
3. Se connecter à cet AP en WPA2, ouvrir `http://192.168.4.1` (le portail captif s'ouvre
   souvent seul), saisir le SSID/mot de passe Wi-Fi 2,4 GHz, l'IP du PC, le port 8766, le
   jeton et le mode **WiFi (style MiSTer Monitor)**, puis enregistrer : l'appareil redémarre.
4. L'appareil sonde `GET /state?seq=<n>` (204 si inchangé) et poste les actions sur
   `POST /event` avec l'en-tête `X-Companion-Token`. Le câble USB reste utilisable en
   secours ; **A+B maintenus ~1,1 s** bascule à chaud entre USB et Wi-Fi.

Les identifiants sont stockés uniquement dans la NVS `companion` du firmware ; la NVS
d'origine du launcher (Wi-Fi, clés Meshtastic) n'est jamais lue ni modifiée. Le portail AP
est protégé par WPA2 et la configuration se fait sur l'appareil lui-même, sans publier de
secrets dans le dépôt.

## Utilisation avec la Core noire (plus tard)

Quand la Core noire sera branchée à la place de la Fire, demander le port série à l'utilisateur
(les deux appareils utilisent le même CH9102 `1a86:55d4`). Puis :

```bash
# 1) vérifier la sauvegarde avant toute écriture
sha256sum ../backups/black-core-m5launcher-16MB.bin
cat ../backups/black-core-m5launcher-16MB.sha256

# 2) compiler (déjà validé)
cd firmware
uvx --from platformio pio run

# 3) flasher seulement après accord explicite (remplace M5Launcher)
uvx --from platformio pio run -t upload --upload-port /dev/ttyACM0

# 4) lancer le pont sur le même port
cd ../host
companion-bridge run --port /dev/ttyACM0
```

Restauration de l'état d'origine si besoin : `esptool.py -p <port> -b 460800 write-flash 0x0
../backups/black-core-m5launcher-16MB.bin` (voir `docs/hardware.md`). Le détail du protocole,
des broches et de la table de partitions est dans `docs/`.

## Limites actuelles

- La v0.3.0 (visage kawaii, lecteur news, Wi-Fi style MiSTer Monitor, bascule USB ↔ Wi-Fi)
  est **flashée sur la Core noire** (17/12, `Hash of data verified`) et testée côté hôte
  (30 tests OK). La validation à l'œil sur matériel (visage, lecteur, portail, Wi-Fi) est en
  cours. Sans configuration dans la NVS `companion`, le premier démarrage lance le portail
  captif ; choisir « USB » dans le formulaire (ou y saisir le Wi-Fi) puis enregistrer.
- En mode Wi-Fi, l'appareil **ne va pas sur Internet tout seul** : il interroge le pont
  Python sur le réseau local (météo, RSS et statut restent gérés par le PC). Un mode
  autonome sans pont (Wi-Fi + HTTP/TLS embarqué) reste en feuille de route.
- Le GPS n'est plus sur cet appareil (utilisé sur la Core Fire).
- Sans PSRAM, le canvas 16 bits (154 Ko) ne tient pas : le repli 8 bits RGB332 (77 Ko) est
  utilisé (`face_frame: "rgb332"` dans `hello`). La v0.3.0 reste à valider à l'œil sur
  matériel (nouveau visage, lecteur, portail, mémoire libre réelle).
- La lecture d'un article utilise un tampon de 13 312 octets partagé entre la ligne série
  et la réponse HTTP ; les corps RSS sont limités à 600 caractères et 5 articles par flux.
- Les bulles sont déduites côté appareil en comparant les snapshots `state` (aucun changement
  de protocole) ; voir `docs/protocol.md`.
