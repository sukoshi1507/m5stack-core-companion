# M5Stack Core Companion

Transformer l'appareil **noir** (M5Stack Core/Basic gen.1 sur base M5GO Bottom) en petit
compagnon USB : un écran 320×240, trois boutons et dix LED branchés sur l'ordinateur, qui
affiche le statut de la machine, la météo, les actualités et les messages d'OpenCode / Claude.

> **État au 17/12/2026** — firmware **v0.2.1 (visage animé, bulles BD, LED latérales animées)
> flashé sur la Core noire** et reconnu par le pont (`hello fw=0.2.1`, canvas
> `rgb332`). Sauvegarde 16 Mo vérifiée avant chaque écriture. Validation visuelle en cours
> (visage, bulles, boutons A/B, animations LED).

## Ce que fait le MVP

| Élément | Comportement |
|---|---|
| Écran par défaut | **Visage animé** 320×240 façon Stack-chan sur fond noir : traits blancs centrés (yeux, sourcils, bouche, clignements, regard qui vagabonde, respiration) ; humeurs (`Happy`, `Angry`, `Sad`, `Doubt`, `Sleepy`, `Surprised`, `Neutral`) ; joues roses, point de statut et bulles gardent leurs couleurs. Rendu hors écran en canvas 8 bits (RGB332) puis envoyé en une fois pour éviter le scintillement. |
| Bulles BD | À l'arrivée d'une notification agent ou quand des titres d'actualités changent : bulle style bande dessinée avec le titre / la une, et humeur associée (`ok` → sourire, `warn` → doute, `error` → colère). Aussi : « Coucou ! Connecte en USB. », « Je rafraichis... », « Tout est a jour ! », « Me revoila ! », « Message efface ! ». |
| Pages de cartes | Visibles en appuyant sur A ou B : notifications agents, statut ordinateur, météo, actualités (une page par flux). |
| Bouton A (gauche) | Visage : appui court ouvre la dernière carte. Cartes : page précédente (depuis la première → retour au visage). Appui long : éteint / rallume l'écran. |
| Bouton B (milieu) | Visage : appui court ouvre la première carte. Cartes : page suivante (depuis la dernière → retour au visage). Appui long : cycle de luminosité (200 → 100 → 35). |
| Bouton C (droite) | Appui court : rafraîchit les données (météo, actus, statut). Appui long : efface la notification agent la plus récente. |
| Retour automatique | Après 15 s sans appui dans les cartes, retour au visage. |
| 10 LED M5GO Bottom | 5 LED par côté. **Hors ligne** : respiration bleue lente. **Rafraîchissement** (C court) : comète bleu/blanc qui balaie de gauche à droite. **Visage** : onde colorée selon l'humeur (vert joyeux qui ondule, rouge colère qui bat vite, ambre doute en balancier gauche/droite, indigo lent pour tristesse/sommeil, orange scintillant pour surprise, cyan neutre qui respire) ; à l'apparition d'une bulle, éclair blanc qui se propage depuis le centre. **Cartes** : couleur d'accent en respiration douce + LED marqueur vive pour la page active. |
| USB série | CH9102, 115200 8N1, JSON par ligne (NDJSON). |

Le pont tourne sur l'ordinateur (Python) et pousse des **snapshots** de cartes à l'appareil.
Les fournisseurs sont :

- `status` : date/heure, nom d'hôte, charge moyenne (local, aucune donnée sensible) ;
- `weather` : Open-Meteo, sans clé API (lieu ou coordonnées dans la config locale) ;
- `news` : flux RSS/Atom configurables (Hacker News et Le Monde par défaut) ;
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

- Le firmware ne va pas sur Internet tout seul : l'appareil n'a ni Wi-Fi configuré ni stockage
  pour les actualités/météo. Le mode « autonome » actuel = branché en USB, alimenté par
  l'ordinateur, avec le pont qui fournit les données. Un vrai mode Wi-Fi autonome est en
  feuille de route (`docs/roadmap.md`).
- Le GPS n'est plus sur cet appareil (utilisé sur la Core Fire).
- La v0.2.1 a été flashée et le clignotement du rendu direct a été corrigé par le canvas
  hors écran ; restent à confirmer à l'œil le confort du visage (~14 i/s), la lisibilité des
  bulles, les boutons A/B, les motifs des 10 LED latérales et l'ordre physique des LED.
- Sans PSRAM, le canvas 16 bits (154 Ko) ne tient pas dans le plus gros bloc DMA libre
  (~110 Ko) : le repli 8 bits RGB332 (77 Ko) est utilisé (`face_frame: "rgb332"` dans
  `hello`).
- Les bulles sont déduites côté appareil en comparant les snapshots `state` (aucun changement
  de protocole) ; voir `docs/protocol.md`.
