# Matériel — appareil noir (M5Stack Core/Basic + M5GO Bottom)

Notes issues de l'analyse matérielle du 17/12/2026 (notes locales non publiées), remises à
jour pour le projet compagnon. Le GPS n'est plus sur cet appareil : il est utilisé sur la
Core Fire.

## Identification

- **Boîtier noir**, écran avec **3 boutons physiques** → Core génération 1 (pas Core2/CoreS3).
- **Core** : M5Stack Basic v2.6/v2.7 (SKU K002/K002-V27) ou M5GO dans un boîtier noir
  (SKU K006/K006-V27) — à trancher par l'étiquette sous l'appareil.
- **Base M5GO Bottom (SKU A014)** : 3 ports Grove, 10 LED RGB SK6812, micro, IR TX,
  batterie 500 mAh, compatibilité LEGO.
- **SoC** : ESP32-D0WDQ6-V3 rev 3.1, dual-core 240 MHz, quartz 40 MHz (MAC propre à la carte,
  non publiée).
- **Flash** : 16 Mo GigaDevice (ID `c8 4018`), 3,3 V.
- **PSRAM** : absente (`PSRAM ID read error: 0xffffffff`) → firmware sans PSRAM, buffers
  fixes.
- **Carte SD** : non montée (`Failed to mount SDCARD`).
- **USB** : CH9102, VID:PID `1a86:55d4` (le même que la Core Fire, avec un numéro de série
  distinct ; identités complètes relevées en local, non publiées). Toujours vérifier quel
  appareil est branché avant d'ouvrir le port.

## Broches utiles

| Fonction | Détail |
|---|---|
| Écran | ILI9342C 2.0" 320×240 IPS, SPI : `SCK=G18`, `MISO=G19`, `MOSI=G23`, `CS=G14`, `DC=G27`, `RST=G33`, `BL=G32`. |
| Boutons | Actifs à l'état bas : **A=G39**, **B=G38**, **C=G37**. |
| LED M5GO Bottom | 10 × SK6812 sur **G15** (`Adafruit_NeoPixel`, 10 pixels, `NEO_GRB + NEO_KHZ800`). |
| Haut-parleur | G25 (non utilisé dans ce MVP). |
| Micro / IR | Base M5GO Bottom (non utilisés dans ce MVP). |
| Grove A (I2C) | G21 SDA / G22 SCL. |
| Grove B | G26 / G36. |
| Grove C (UART2) | G17 TX / G16 RX (plus de GPS branché ici). |
| Alimentation | IP5306 (I2C 0x75) sur la base ; gestion batterie à ajouter plus tard. |

Les broches de l'écran (G18/G19/G23) sont partagées avec la carte SD (CS G4) mais le projet
compagnon n'utilise pas la SD. `M5Unified` détecte la Core et pilote l'écran, les boutons et
l'alimentation ; `Adafruit_NeoPixel` pilote les 10 LED du bas sur G15.

## Firmware d'origine de l'appareil (avant flash)

- `app0` (0x10000) = **M5Launcher** de bmorcelli (« Press the button to enter the Launcher! »).
- `wifiha` (0x1a0000, 0xF0000) = ESP32-WiFi-Hash-Monster.
- `spiffs` vide.
- La NVS contient la config Wi-Fi du launcher : **ne pas lire ni publier les SSID/mots de
  passe**. Le nouveau firmware n'utilise pas cette NVS.

### Table de partitions d'origine (16 Mo)

| Partition | Offset | Taille |
|---|---|---|
| nvs | 0x9000 | 0x4000 |
| otadata | 0xd000 | 0x2000 |
| phy_init | 0xf000 | 0x1000 |
| app0 | 0x10000 | 0x180000 |
| coredump | 0x190000 | 0x10000 |
| wifiha | 0x1a0000 | 0xf0000 |
| spiffs | 0x290000 | 0x100000 |

### Table de partitions du firmware compagnon (`firmware/partitions.csv`)

| Partition | Type | Offset | Taille |
|---|---|---|---|
| nvs | data/nvs | 0x9000 | 0x4000 |
| otadata | data/ota | 0xd000 | 0x2000 |
| app0 | app/ota_0 | 0x10000 | 0x300000 |
| app1 | app/ota_1 | 0x310000 | 0x300000 |
| spiffs | data/spiffs | 0x610000 | 0x100000 |
| coredump | data/coredump | 0x710000 | 0x10000 |

Le firmware compagnon remplace la table de partitions et M5Launcher lors du flash. La
sauvegarde complète permet de revenir à l'état d'origine.

## Sauvegarde et restauration

- Sauvegarde complète 16 Mo : `../backups/black-core-m5launcher-16MB.bin`
- SHA-256 attendu : `1159d5b42e19e28cd699bc20fe0cb02a66a93bb9e7ce017a958aec69a8f82a4e`
- Empreinte : `../backups/black-core-m5launcher-16MB.sha256`
- Restauration : `esptool.py -p <port> -b 460800 write-flash 0x0 ../backups/black-core-m5launcher-16MB.bin`
  (vérifier ensuite avec `verify-flash` ou une relecture de contrôle).

Règle de travail : **toute écriture flash est précédée d'une vérification de la sauvegarde
16 Mo et de son SHA-256**, et n'est faite qu'après accord explicite de l'utilisateur.

## Flash du firmware compagnon

```bash
cd firmware
uvx --from platformio pio run                 # compile (v0.3.0 : 1 041 997 o flash, 91 752 o RAM statique)
uvx --from platformio pio run -t upload --upload-port /dev/ttyACM0
```

Équivalent manuel (adresses PlatformIO pour `m5stack-core-esp32-16M`) :

```
0x1000   .pio/build/m5stack-core-companion/bootloader.bin
0x8000   .pio/build/m5stack-core-companion/partitions.bin
0xe000   <framework>/tools/partitions/boot_app0.bin
0x10000  .pio/build/m5stack-core-companion/firmware.bin
```

Après flash, vérifier au moniteur série 115200 : `{"type":"hello",...}` puis `USB OK` à
l'écran quand le pont tourne.

## Points à valider au premier test matériel

- **Rotation** : `M5.Display.setRotation(0)` (constante `kDisplayRotation`) — validé sur
  l'appareil le 17/12/2026 : paysage 320×240, boutons en bas, lisible. (`1`/`3` donnent du
  portrait 240×320 couché ; `2` serait le paysage à l'envers.)
- **Couleurs LED** : si rouge et vert sont inversés sur les SK6812, remplacer `NEO_GRB` par
  `NEO_RGB`.
- **Boutons** : `wasClicked()` / `wasHold()` de M5Unified ; vérifier les seuils d'appui long.
- **Alimentation** : 500 mAh de la base M5GO Bottom ; l'USB fournit l'alimentation et les
  données via le CH9102. La batterie pourra être affichée plus tard via l'IP5306.
- **Pas de PSRAM** : ne pas ajouter de gros buffers/heap dynamique sans vérifier la RAM.
  La v0.3.0 (visage Arale-chan, bulles, lecteur news, Wi-Fi/portail captif, LED, canvas)
  tient en 91 752 o de RAM statique (17,2 %) et 1 041 997 o de flash (33,1 %) ; le renderer
  visage maison évite la bibliothèque `m5stack-avatar` et ses tâches de dessin concurrentes.
- **Canvas visage** : 16 bpp (153,6 Ko) échoue sans PSRAM (plus gros bloc DMA ~110 Ko) ;
  le repli 8 bpp RGB332 (76,8 Ko) est actif (`hello` → `"face_frame":"rgb332"`). Le tampon
  est dessiné hors écran puis poussé d'un bloc (`pushSprite`) toutes les ~70 ms, ce qui
  supprime le scintillement du rendu direct.
- **Flashs validés** : v0.2.0 le 17/12 vers 22:50, v0.2.1 vers 22:58, puis **v0.3.0 le 17/12
  à 23:46** (1 048 576 octets à 0x10000, « Hash of data verified ») ; sauvegarde 16 Mo
  re-vérifiée juste avant (`1159d5b4…`). Au premier boot de la v0.3.0, la NVS `companion`
  étant vide, l'appareil démarre sur le portail captif `CONFIG WIFI`. Ne jamais écrire sur
  la Core Fire si elle réapparaît sur le port.
- **Wi-Fi / portail** : l'AP du portail ne sert qu'au provisionnement (WPA2 dérivé du MAC,
  NVS `companion`). Les secrets saisis par l'utilisateur restent sur l'appareil ; ne jamais
  les recopier dans `notes/` ni dans le dépôt. À valider sur matériel : portail captif,
  reconnexion STA, portée, et comportement batterie (500 mAh) sans USB.
