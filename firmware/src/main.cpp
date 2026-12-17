// M5Stack Core (Basic gen.1) + M5GO Bottom — USB companion firmware (v0.2)
//
// USB serial (CH9102, UART0) carries newline-delimited JSON at 115200 baud.
// The host bridge sends full snapshots of cards; the device renders them and
// reports button actions back. Default view is an interactive face (avatar)
// with comic-style speech bubbles; A/B open the card pages. See docs/protocol.md.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <M5Unified.h>
#include <Adafruit_NeoPixel.h>
#include <esp_heap_caps.h>
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr char kFwVersion[] = "0.2.1";
constexpr uint8_t kDisplayRotation = 0;  // landscape 320x240, buttons at the bottom
constexpr int kMaxCards = 8;
constexpr int kMaxLines = 6;
constexpr size_t kLineBufSize = 4096;

constexpr uint32_t kHostTimeoutMs = 30000;
constexpr uint32_t kHelloIntervalMs = 3000;
constexpr uint32_t kAvatarFrameMs = 70;
constexpr uint32_t kCardViewTimeoutMs = 15000;
constexpr uint32_t kBlinkDurationMs = 170;
constexpr uint32_t kGreetingMs = 4000;
constexpr int kBubbleLineChars = 36;
constexpr int kBubbleMaxLines = 4;
constexpr int kBubbleQueueSize = 6;
constexpr uint32_t kBubbleQueueTtlMs = 25000;

// Palette (24-bit RGB, converted to RGB565 at draw time).
constexpr uint32_t kColBg = 0x0B0F14;
constexpr uint32_t kColPanel = 0x111821;
constexpr uint32_t kColLine = 0x1E2A38;
constexpr uint32_t kColText = 0xE8EEF7;
constexpr uint32_t kColMuted = 0x8A98AD;
constexpr uint32_t kColDim = 0x5F7086;
constexpr uint32_t kColGreen = 0x67EA94;
constexpr uint32_t kColBlue = 0x4CC9F0;
constexpr uint32_t kColAmber = 0xF2C94C;
constexpr uint32_t kColRed = 0xFF5D5D;
constexpr uint32_t kColViolet = 0xB388FF;
constexpr uint32_t kColOrange = 0xFF9F43;
constexpr uint32_t kColIndigo = 0x7C8CFF;

// Avatar palette (comic paper look).
constexpr uint32_t kColPaper = 0xFFF6E4;
constexpr uint32_t kColInk = 0x1B1B1B;
constexpr uint32_t kColWhite = 0xFFFFFF;
constexpr uint32_t kColPaperMuted = 0x8A7A62;
constexpr uint32_t kColCheek = 0xFFB3A7;

struct Card {
  char id[24];
  char kind[16];
  char title[40];
  char subtitle[48];
  char footer[48];
  char level[8];
  char lines[kMaxLines][64];
  uint8_t lineCount;
  uint32_t accent;  // 0 = derive from level/kind
};

enum FaceMood : uint8_t {
  MOOD_NEUTRAL = 0,
  MOOD_HAPPY,
  MOOD_ANGRY,
  MOOD_SAD,
  MOOD_DOUBT,
  MOOD_SLEEPY,
  MOOD_SURPRISED,
};

struct BubbleMsg {
  char text[160];
  uint8_t mood;
  uint32_t durationMs;
  uint32_t expiresMs;
};

Card gCards[kMaxCards];
Card gIncoming[kMaxCards];
int gCardCount = 0;
int gActiveIndex = 0;
char gActiveId[24] = {0};

bool gOnAvatar = true;  // page 0 = face, pages 1..N = cards
uint32_t gLastNavMs = 0;
uint32_t gLastAvatarDrawMs = 0;

bool gDirty = true;
bool gHostSeen = false;
bool gHadState = false;
bool gOnlinePrev = false;
bool gEverOnline = false;
uint32_t gLastHostMs = 0;
uint32_t gLastHelloMs = 0;

// Face animation state.
uint32_t gRngState = 0xC0FFEE42;
bool gBlinking = false;
uint32_t gBlinkStartMs = 0;
uint32_t gNextBlinkMs = 0;
int gGazeTargetX = 0;
int gGazeTargetY = 0;
int gGazeX = 0;
int gGazeY = 0;
uint32_t gNextGazeMs = 0;
constexpr float kFaceBaseDy = -34.0f;  // vertically centre the face group on 320x240
float gFaceDy = kFaceBaseDy;           // animated: ducks under a tall speech bubble

// Speech bubbles.
BubbleMsg gBubbleQueue[kBubbleQueueSize];
int gBubbleHead = 0;
int gBubbleCount = 0;
bool gBubbleActive = false;
char gBubbleText[160] = {0};
uint8_t gBubbleMood = MOOD_NEUTRAL;
uint32_t gBubbleUntilMs = 0;
uint32_t gBubbleStartMs = 0;

bool gRefreshPending = false;
uint32_t gRefreshPendingMs = 0;

bool gBacklightOn = true;
uint8_t gBrightness = 200;  // 0..255

char gLineBuf[kLineBufSize];
size_t gLineLen = 0;
bool gLineOverflow = false;

// M5GO Bottom: 10 x SK6812 on GPIO15, 5 on each side of the base.
constexpr int kLedCount = 10;
constexpr uint32_t kLedFrameMs = 40;  // 25 i/s
constexpr uint8_t kLedMasterBrightness = 96;  // 0..255, patterns scale below it
Adafruit_NeoPixel gStrip(kLedCount, 15, NEO_GRB + NEO_KHZ800);
uint32_t gLastLedMs = 0;
bool gLastLedOnline = false;

// Off-screen frame for the animated face: drawn in RAM then pushed in one go
// (avoids the full-screen erase/repaint tearing of direct rendering). 16bpp is
// tried first; without PSRAM it may not fit, so we fall back to 8bpp RGB332.
M5Canvas gCanvas;
bool gCanvasReady = false;
const char* gFaceFrameMode = "direct";

uint16_t rgb565(uint32_t rgb) {
  uint8_t r = (rgb >> 16) & 0xFF;
  uint8_t g = (rgb >> 8) & 0xFF;
  uint8_t b = rgb & 0xFF;
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

uint32_t nextRandom() {
  gRngState ^= gRngState << 13;
  gRngState ^= gRngState >> 17;
  gRngState ^= gRngState << 5;
  return gRngState;
}

void copyField(char* dst, size_t dstSize, const char* src) {
  if (dstSize == 0) return;
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  strlcpy(dst, src, dstSize);
}

void copyJsonString(char* dst, size_t dstSize, JsonVariantConst value) {
  if (value.is<const char*>()) {
    copyField(dst, dstSize, value.as<const char*>());
  } else {
    if (dstSize > 0) dst[0] = '\0';
  }
}

uint32_t parseHexColor(const char* s) {
  if (s == nullptr) return 0;
  if (*s == '#') ++s;
  char* end = nullptr;
  unsigned long v = strtoul(s, &end, 16);
  if (end == s) return 0;
  return (uint32_t)(v & 0xFFFFFFUL);
}

const char* levelName(const Card& c) {
  return c.level[0] ? c.level : "info";
}

uint32_t cardAccent(const Card& c) {
  if (strcmp(levelName(c), "error") == 0) return c.accent ? c.accent : kColRed;
  if (strcmp(levelName(c), "warn") == 0) return c.accent ? c.accent : kColAmber;
  if (strcmp(levelName(c), "ok") == 0) return c.accent ? c.accent : kColGreen;
  if (c.accent) return c.accent;

  if (strcmp(c.kind, "weather") == 0) return kColBlue;
  if (strcmp(c.kind, "news") == 0) return kColOrange;
  if (strcmp(c.kind, "agent") == 0) return kColViolet;
  if (strcmp(c.kind, "clock") == 0) return kColGreen;
  return kColBlue;
}

FaceMood moodForLevel(const char* level) {
  if (level == nullptr) return MOOD_NEUTRAL;
  if (strcmp(level, "ok") == 0) return MOOD_HAPPY;
  if (strcmp(level, "warn") == 0) return MOOD_DOUBT;
  if (strcmp(level, "error") == 0) return MOOD_ANGRY;
  return MOOD_NEUTRAL;
}

uint32_t moodAccent(FaceMood mood) {
  switch (mood) {
    case MOOD_HAPPY: return kColGreen;
    case MOOD_ANGRY: return kColRed;
    case MOOD_SAD: return kColIndigo;
    case MOOD_DOUBT: return kColAmber;
    case MOOD_SLEEPY: return 0x6C7BFF;
    case MOOD_SURPRISED: return kColOrange;
    default: return kColBlue;
  }
}

const Card* findOldCard(const char* id) {
  for (int i = 0; i < gCardCount; ++i) {
    if (strcmp(gCards[i].id, id) == 0) return &gCards[i];
  }
  return nullptr;
}

bool linesEqual(const Card& a, const Card& b) {
  if (a.lineCount != b.lineCount) return false;
  for (uint8_t i = 0; i < a.lineCount; ++i) {
    if (strcmp(a.lines[i], b.lines[i]) != 0) return false;
  }
  return true;
}

void clearBubbleQueue() {
  gBubbleHead = 0;
  gBubbleCount = 0;
}

void startBubble(const char* text, FaceMood mood, uint32_t duration, uint32_t now) {
  if (text == nullptr || text[0] == '\0') return;
  copyField(gBubbleText, sizeof(gBubbleText), text);
  gBubbleMood = (uint8_t)mood;
  gBubbleActive = true;
  gBubbleUntilMs = now + duration;
  gBubbleStartMs = now;
  gDirty = true;
}

void enqueueBubble(const char* text, FaceMood mood, uint32_t duration, uint32_t now, bool interrupt) {
  if (text == nullptr || text[0] == '\0') return;
  if (interrupt) {
    clearBubbleQueue();
    startBubble(text, mood, duration, now);
    return;
  }
  if (gBubbleCount >= kBubbleQueueSize) {
    gBubbleHead = (gBubbleHead + 1) % kBubbleQueueSize;
    gBubbleCount--;
  }
  int slot = (gBubbleHead + gBubbleCount) % kBubbleQueueSize;
  BubbleMsg& m = gBubbleQueue[slot];
  copyField(m.text, sizeof(m.text), text);
  m.mood = (uint8_t)mood;
  m.durationMs = duration;
  m.expiresMs = now + kBubbleQueueTtlMs;
  gBubbleCount++;
}

void serviceBubbles(uint32_t now) {
  if (gBubbleActive && (int32_t)(now - gBubbleUntilMs) >= 0) {
    gBubbleActive = false;
    gDirty = true;
  }
  if (!gBubbleActive && gOnAvatar) {
    while (gBubbleCount > 0) {
      BubbleMsg m = gBubbleQueue[gBubbleHead];
      gBubbleHead = (gBubbleHead + 1) % kBubbleQueueSize;
      gBubbleCount--;
      if ((int32_t)(now - m.expiresMs) >= 0) continue;
      startBubble(m.text, (FaceMood)m.mood, m.durationMs, now);
      break;
    }
  }
}

void sendJson(JsonDocument& doc) {
  serializeJson(doc, Serial);
  Serial.println();
}

void sendHello() {
  JsonDocument out;
  out["type"] = "hello";
  out["fw"] = kFwVersion;
  out["device"] = "m5stack-core-basic";
  out["transport"] = "usb-serial";
  out["max_cards"] = kMaxCards;
  out["max_lines"] = kMaxLines;
  out["face_frame"] = gFaceFrameMode;
  out["heap_free"] = (uint32_t)esp_get_free_heap_size();
  out["dma_largest"] = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
  JsonArray caps = out["caps"].to<JsonArray>();
  caps.add("display");
  caps.add("buttons");
  caps.add("leds");
  caps.add("avatar");
  sendJson(out);
}

void sendAction(const char* id) {
  JsonDocument out;
  out["type"] = "event";
  out["name"] = "action";
  out["id"] = id;
  sendJson(out);
}

void sendPong(JsonVariantConst id) {
  JsonDocument out;
  out["type"] = "pong";
  out["id"] = id;
  out["uptime_ms"] = (uint32_t)millis();
  sendJson(out);
}

void sendPongFallback() {
  JsonDocument out;
  out["type"] = "pong";
  out["id"] = 0;
  out["uptime_ms"] = (uint32_t)millis();
  sendJson(out);
}

bool hostOnline(uint32_t now) {
  return gHostSeen && (uint32_t)(now - gLastHostMs) < kHostTimeoutMs;
}

void handleState(JsonDocument& doc) {
  const uint32_t now = millis();
  int count = 0;
  JsonArrayConst cards = doc["cards"].as<JsonArrayConst>();
  for (JsonObjectConst c : cards) {
    if (count >= kMaxCards) break;
    Card& d = gIncoming[count];
    memset(&d, 0, sizeof(d));

    copyJsonString(d.id, sizeof(d.id), c["id"]);
    copyJsonString(d.kind, sizeof(d.kind), c["kind"]);
    copyJsonString(d.title, sizeof(d.title), c["title"]);
    copyJsonString(d.subtitle, sizeof(d.subtitle), c["subtitle"]);
    copyJsonString(d.footer, sizeof(d.footer), c["footer"]);
    copyJsonString(d.level, sizeof(d.level), c["level"]);
    if (d.level[0] == '\0') copyField(d.level, sizeof(d.level), "info");
    if (d.id[0] == '\0') snprintf(d.id, sizeof(d.id), "card-%d", count + 1);
    if (d.kind[0] == '\0') copyField(d.kind, sizeof(d.kind), "status");

    const char* accent = c["accent"].is<const char*>() ? c["accent"].as<const char*>() : nullptr;
    d.accent = parseHexColor(accent);

    JsonArrayConst lines = c["lines"].as<JsonArrayConst>();
    for (JsonVariantConst l : lines) {
      if (d.lineCount >= kMaxLines) break;
      const char* s = l.as<const char*>();
      if (s == nullptr) continue;
      copyField(d.lines[d.lineCount], sizeof(d.lines[0]), s);
      d.lineCount++;
    }
    count++;
  }

  const bool firstState = !gHadState;
  char previousId[24];
  previousId[0] = '\0';
  if (gCardCount > 0 && gActiveIndex >= 0 && gActiveIndex < gCardCount) {
    copyField(previousId, sizeof(previousId), gCards[gActiveIndex].id);
  }

  const bool refreshWasPending = gRefreshPending;
  if (refreshWasPending) {
    gRefreshPending = false;
    // Drop the "Je rafraichis..." bubble so fresh headlines show right away.
    gBubbleActive = false;
    clearBubbleQueue();
  }

  int agentIndex = -1;
  FaceMood agentMood = MOOD_NEUTRAL;
  char agentText[160] = {0};
  bool newsChanged = false;

  if (!firstState) {
    // Newest/newly changed agent notification (cards are ordered newest first).
    for (int i = 0; i < count; ++i) {
      const Card& c = gIncoming[i];
      if (strcmp(c.kind, "agent") != 0) continue;
      const Card* old = findOldCard(c.id);
      bool changed = (old == nullptr) || strcmp(old->title, c.title) != 0 ||
                     strcmp(old->level, c.level) != 0 || !linesEqual(*old, c);
      if (!changed) continue;
      agentIndex = i;
      agentMood = moodForLevel(c.level);
      if (c.lineCount > 0 && c.lines[0][0]) {
        snprintf(agentText, sizeof(agentText), "%s - %s", c.title, c.lines[0]);
      } else {
        copyField(agentText, sizeof(agentText), c.title);
      }
      break;
    }

    // Refreshed news feeds: one bubble per feed whose headlines changed.
    for (int i = 0; i < count; ++i) {
      const Card& c = gIncoming[i];
      if (strcmp(c.kind, "news") != 0) continue;
      const Card* old = findOldCard(c.id);
      bool isError = strcmp(c.level, "error") == 0 || strcmp(c.level, "warn") == 0;
      if (old == nullptr) {
        // A new error card (e.g. all feeds failing) is worth a bubble; a newly
        // added healthy feed is not.
        if (!isError) continue;
      } else {
        if (linesEqual(*old, c) && strcmp(old->level, c.level) == 0) continue;
      }
      char text[160];
      if (isError || c.lineCount == 0 || c.lines[0][0] == '\0') {
        if (c.lineCount > 0 && c.lines[0][0]) copyField(text, sizeof(text), c.lines[0]);
        else copyField(text, sizeof(text), c.title);
      } else {
        snprintf(text, sizeof(text), "%s : %s", c.title, c.lines[0]);
      }
      FaceMood mood = moodForLevel(c.level);
      if (mood == MOOD_NEUTRAL) mood = MOOD_HAPPY;
      enqueueBubble(text, mood, 6000, now, false);
      newsChanged = true;
    }
  }

  for (int i = 0; i < count; ++i) gCards[i] = gIncoming[i];
  gCardCount = count;

  int newIndex = 0;
  if (gCardCount > 0) {
    if (previousId[0] != '\0') {
      for (int i = 0; i < gCardCount; ++i) {
        if (strcmp(gCards[i].id, previousId) == 0) {
          newIndex = i;
          break;
        }
      }
    }
    if (newIndex >= gCardCount) newIndex = gCardCount - 1;
  }
  gActiveIndex = (gCardCount > 0) ? newIndex : 0;
  if (gCardCount > 0) copyField(gActiveId, sizeof(gActiveId), gCards[gActiveIndex].id);
  else gActiveId[0] = '\0';

  if (firstState) {
    gHadState = true;
    gOnAvatar = true;
    gLastNavMs = now;
    enqueueBubble("Coucou ! Connecte en USB.", MOOD_HAPPY, kGreetingMs, now, true);
  } else if (agentIndex >= 0) {
    // Agent notification: jump to the face and show it as a speech bubble.
    enqueueBubble(agentText, agentMood, 7000, now, true);
    gOnAvatar = true;
    gLastNavMs = now;
    if (agentIndex < gCardCount) {
      gActiveIndex = agentIndex;
      copyField(gActiveId, sizeof(gActiveId), gCards[gActiveIndex].id);
    }
  } else if (refreshWasPending) {
    if (!newsChanged) {
      enqueueBubble("Tout est a jour !", MOOD_HAPPY, 3000, now, true);
    }
  }

  if (gCardCount == 0) gOnAvatar = true;
  gDirty = true;
}

void handleLine(const char* line) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, line);
  if (err) return;

  const char* type = doc["type"].is<const char*>() ? doc["type"].as<const char*>() : nullptr;
  if (type == nullptr) return;

  if (strcmp(type, "state") == 0) {
    gLastHostMs = millis();
    gHostSeen = true;
    handleState(doc);
  } else if (strcmp(type, "ping") == 0) {
    gLastHostMs = millis();
    gHostSeen = true;
    if (doc["id"].isNull()) sendPongFallback();
    else sendPong(doc["id"]);
  } else if (strcmp(type, "hello") == 0) {
    // Host explicitly asks for a fresh hello/state.
    gLastHostMs = millis();
    gHostSeen = true;
    sendHello();
    gDirty = true;
  }
}

void pollSerial() {
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c < 0) break;
    if (c == '\n') {
      if (!gLineOverflow && gLineLen > 0) {
        gLineBuf[gLineLen] = '\0';
        handleLine(gLineBuf);
      }
      gLineLen = 0;
      gLineOverflow = false;
    } else if (c != '\r') {
      if (gLineLen < kLineBufSize - 1) {
        gLineBuf[gLineLen++] = (char)c;
      } else {
        gLineOverflow = true;
      }
    }
  }
}

// --- Card rendering --------------------------------------------------------

void drawHeader(uint32_t now) {
  auto& d = M5.Display;
  const int W = d.width();
  const bool online = hostOnline(now);

  d.fillRect(0, 0, W, 26, rgb565(kColBg));
  d.drawFastHLine(0, 26, W, rgb565(kColLine));
  d.fillCircle(12, 13, 4, rgb565(online ? kColGreen : kColAmber));

  d.setFont(&fonts::Font0);
  d.setTextSize(1);
  d.setTextDatum(top_left);
  d.setTextColor(rgb565(kColText), rgb565(kColBg));
  d.drawString("CORE COMPANION", 22, 9);

  d.setTextColor(rgb565(online ? kColGreen : kColAmber), rgb565(kColBg));
  d.drawString(online ? "USB OK" : "USB --", W - 82, 9);

  char page[16];
  if (gCardCount > 0) snprintf(page, sizeof(page), "%d/%d", gActiveIndex + 1, gCardCount);
  else snprintf(page, sizeof(page), "0/0");
  d.setTextDatum(top_right);
  d.setTextColor(rgb565(kColMuted), rgb565(kColBg));
  d.drawString(page, W - 8, 9);
  d.setTextDatum(top_left);
}

void drawEmpty(uint32_t now) {
  auto& d = M5.Display;
  const int W = d.width();
  const bool online = hostOnline(now);

  d.setFont(&fonts::Font2);
  d.setTextSize(1);
  d.setTextDatum(top_center);
  d.setTextColor(rgb565(kColBlue), rgb565(kColBg));
  d.drawString("CORE COMPANION", W / 2, 58);

  d.setTextColor(rgb565(kColText), rgb565(kColBg));
  d.drawString("En attente de l'ordinateur", W / 2, 98);

  char dots[5] = {0};
  uint32_t phase = (now / 350) % 4;
  for (uint32_t i = 0; i < phase; ++i) dots[i] = '.';
  d.setTextColor(rgb565(kColBlue), rgb565(kColBg));
  d.drawString(dots, W / 2, 126);

  d.setFont(&fonts::Font0);
  d.setTextColor(rgb565(kColMuted), rgb565(kColBg));
  d.drawString(online ? "Pont connecte - aucune carte recue" : "Branchez l'USB puis lancez companion-bridge", W / 2, 166);
  d.drawString("A/B: pages  C: refresh  hold A: ecran", W / 2, 190);
  d.setTextDatum(top_left);
}

void drawCard(uint32_t now) {
  auto& d = M5.Display;
  const int W = d.width();
  const int H = d.height();
  const Card& c = gCards[gActiveIndex];
  const uint32_t accent = cardAccent(c);
  const uint16_t bg = rgb565(kColBg);
  const uint16_t text = rgb565(kColText);
  const uint16_t muted = rgb565(kColMuted);

  d.fillRect(0, 27, W, 198 - 27, bg);

  const int x = 10;
  d.setFont(&fonts::Font0);
  d.setTextSize(1);
  d.setTextDatum(top_left);

  // Kind label, uppercase, accent colour.
  char kind[16];
  copyField(kind, sizeof(kind), c.kind);
  for (char* p = kind; *p; ++p) *p = (char)toupper((unsigned char)*p);
  d.setTextColor(rgb565(accent), bg);
  d.drawString(kind, x, 33);

  // Title.
  d.setFont(&fonts::Font2);
  d.setTextColor(text, bg);
  d.setClipRect(8, 45, W - 16, 20);
  d.drawString(c.title, x, 45);
  d.clearClipRect();

  // Subtitle.
  d.setFont(&fonts::Font0);
  d.setTextColor(muted, bg);
  d.setClipRect(8, 66, W - 16, 10);
  d.drawString(c.subtitle, x, 66);
  d.clearClipRect();

  // Divider.
  d.drawFastHLine(x, 80, 24, rgb565(accent));
  d.drawFastHLine(x + 28, 80, W - 2 * x - 28, rgb565(kColLine));

  // Body lines.
  d.setFont(&fonts::Font2);
  d.setTextColor(text, bg);
  for (int i = 0; i < c.lineCount; ++i) {
    int y = 86 + i * 18;
    if (y + 16 > 198) break;
    d.setClipRect(8, y, W - 16, 18);
    d.drawString(c.lines[i], x, y);
    d.clearClipRect();
  }

  // Footer bar.
  const uint16_t panel = rgb565(kColPanel);
  d.fillRect(0, 198, W, H - 198, panel);
  d.drawFastHLine(0, 198, W, rgb565(kColLine));

  d.setFont(&fonts::Font0);
  d.setTextColor(muted, panel);
  d.setClipRect(8, 205, W - 16, 10);
  d.drawString(c.footer, x, 205);
  d.clearClipRect();

  d.setTextColor(rgb565(kColDim), panel);
  d.drawString("A/B pages   C refresh   C hold dismiss", x, 223);

  // Page dots (top-right of footer).
  int dots = gCardCount;
  if (dots > 1) {
    const int spacing = 9;
    int startX = W - 12 - (dots - 1) * spacing;
    for (int i = 0; i < dots; ++i) {
      int cx = startX + i * spacing;
      if (i == gActiveIndex) d.fillCircle(cx, 210, 2, rgb565(accent));
      else d.fillCircle(cx, 210, 1, rgb565(kColDim));
    }
  }
}

void renderCards(uint32_t now) {
  auto& d = M5.Display;
  d.startWrite();
  d.fillScreen(rgb565(kColBg));
  drawHeader(now);
  if (gCardCount <= 0) drawEmpty(now);
  else drawCard(now);
  d.endWrite();
}

// --- Avatar rendering ------------------------------------------------------

int wrapBubble(const char* text, char out[kBubbleMaxLines][kBubbleLineChars + 2]) {
  int n = 0;
  int i = 0;
  const int len = (int)strlen(text);
  while (i < len && n < kBubbleMaxLines) {
    while (i < len && text[i] == ' ') i++;
    if (i >= len) break;
    char* line = out[n];
    int l = 0;
    while (i < len && l < kBubbleLineChars) {
      const int start = i;
      while (i < len && text[i] != ' ') i++;
      int wlen = i - start;
      if (l > 0 && l + 1 + wlen > kBubbleLineChars) {
        i = start;  // keep this word for the next line
        break;
      }
      if (l > 0) line[l++] = ' ';
      int take = wlen;
      if (l + take > kBubbleLineChars) take = kBubbleLineChars - l;
      memcpy(line + l, text + start, take);
      l += take;
      if (take < wlen) {
        i = start + take;  // hard-split an overlong word
        break;
      }
    }
    line[l] = '\0';
    n++;
    while (i < len && text[i] == ' ') i++;
  }
  if (i < len && n > 0) {
    char* last = out[n - 1];
    int l = (int)strlen(last);
    if (l > kBubbleLineChars - 3) l = kBubbleLineChars - 3;
    last[l] = '.';
    last[l + 1] = '.';
    last[l + 2] = '.';
    last[l + 3] = '\0';
  }
  return n;
}

void drawAvatar(uint32_t now) {
  LovyanGFX& d = gCanvasReady ? (LovyanGFX&)gCanvas : (LovyanGFX&)M5.Display;
  const int W = M5.Display.width();
  const bool online = hostOnline(now);
  const FaceMood mood = online ? (gBubbleActive ? (FaceMood)gBubbleMood : MOOD_NEUTRAL) : MOOD_SLEEPY;

  // Blink, gaze and breathing animation state.
  if (gNextBlinkMs == 0) gNextBlinkMs = now + 1800 + nextRandom() % 1600;
  if (gNextGazeMs == 0) gNextGazeMs = now + 1200;
  if ((int32_t)(now - gNextGazeMs) >= 0) {
    gGazeTargetX = (int)(nextRandom() % 9) - 4;
    gGazeTargetY = (int)(nextRandom() % 5) - 2;
    gNextGazeMs = now + 1500 + nextRandom() % 2000;
  }
  if (gGazeX < gGazeTargetX) gGazeX++;
  else if (gGazeX > gGazeTargetX) gGazeX--;
  if (gGazeY < gGazeTargetY) gGazeY++;
  else if (gGazeY > gGazeTargetY) gGazeY--;

  float eyeOpen = 1.0f;
  if (!gBlinking && (int32_t)(now - gNextBlinkMs) >= 0) {
    gBlinking = true;
    gBlinkStartMs = now;
  }
  if (gBlinking) {
    uint32_t elapsed = now - gBlinkStartMs;
    if (elapsed >= kBlinkDurationMs) {
      gBlinking = false;
      gNextBlinkMs = now + 2200 + nextRandom() % 2600;
    } else {
      float p = (float)elapsed / (float)kBlinkDurationMs;
      float o = (p < 0.35f) ? (1.0f - p / 0.35f) : ((p - 0.35f) / 0.65f);
      if (o < 0.08f) o = 0.08f;
      eyeOpen = o;
    }
  }

  uint32_t bt = (now / 90) % 32;
  int breath = (bt < 16) ? (int)((bt * 3 + 8) / 16) : (int)(((31 - bt) * 3 + 8) / 16);

  char bLines[kBubbleMaxLines][kBubbleLineChars + 2];
  int bCount = 0;
  if (online && gBubbleActive) bCount = wrapBubble(gBubbleText, bLines);

  // Face group: black background, white features, coloured cheeks/status/bubble.
  // When a bubble pops up, slide the face down a little so tall bubbles do not
  // hide the eyebrows.
  float targetDy = kFaceBaseDy;
  if (bCount > 0) targetDy += (float)(bCount * 8);
  gFaceDy += (targetDy - gFaceDy) * 0.35f;
  const int off = (int)(gFaceDy >= 0.0f ? gFaceDy + 0.5f : gFaceDy - 0.5f) + breath;

  const uint16_t bg = rgb565(0x000000);
  const uint16_t face = rgb565(kColWhite);
  const uint16_t paper = rgb565(kColPaper);
  const uint16_t ink = rgb565(kColInk);
  const uint16_t white = rgb565(kColWhite);

  d.startWrite();
  d.fillScreen(bg);
  d.setTextSize(1);

  // Cheeks (kept in colour).
  if (mood == MOOD_HAPPY) {
    uint16_t cheek = rgb565(kColCheek);
    d.fillEllipse(76, 184 + off, 11, 6, cheek);
    d.fillEllipse(244, 184 + off, 11, 6, cheek);
  }

  // Eyes.
  const int eyeY = 154 + off;
  const int eyeCX[2] = {104, 216};
  for (int i = 0; i < 2; ++i) {
    const int cx = eyeCX[i];
    if (mood == MOOD_HAPPY) {
      // Upward arches (^ ^).
      d.drawArc(cx, 160 + off, 15, 23, 200.0f, 340.0f, face);
    } else if (mood == MOOD_SLEEPY) {
      // Closed eyes.
      d.fillRoundRect(cx - 24, eyeY + 2, 48, 8, 4, face);
    } else {
      const int eyeW = (mood == MOOD_SURPRISED) ? 56 : 48;
      const int baseH = (mood == MOOD_SURPRISED) ? 76 : 66;
      int h = (int)(baseH * eyeOpen);
      if (h < 8) {
        d.fillRoundRect(cx - eyeW / 2, eyeY - 3, eyeW, 7, 3, face);
      } else {
        const int ex = cx + gGazeX;
        const int ey = eyeY + gGazeY;
        d.fillRoundRect(ex - eyeW / 2, ey - h / 2, eyeW, h, eyeW / 2, face);
        // Pupil glint cut out of the white eye in the background colour.
        if (h >= 28) d.fillEllipse(ex - 9, ey - h / 4, 5, 7, bg);
      }
    }
  }

  // Eyebrows.
  const float browR = 4.0f;
  const int by = off;
  switch (mood) {
    case MOOD_HAPPY:
      d.drawWideLine(78, 104 + by, 126, 96 + by, browR, face);
      d.drawWideLine(242, 104 + by, 194, 96 + by, browR, face);
      break;
    case MOOD_ANGRY:
      d.drawWideLine(76, 96 + by, 128, 116 + by, browR, face);
      d.drawWideLine(244, 96 + by, 192, 116 + by, browR, face);
      break;
    case MOOD_SAD:
      d.drawWideLine(76, 116 + by, 126, 100 + by, browR, face);
      d.drawWideLine(244, 116 + by, 194, 100 + by, browR, face);
      break;
    case MOOD_DOUBT:
      d.drawWideLine(78, 110 + by, 126, 104 + by, browR, face);
      d.drawWideLine(242, 98 + by, 194, 94 + by, browR, face);
      break;
    case MOOD_SURPRISED:
      d.drawWideLine(78, 98 + by, 126, 94 + by, browR, face);
      d.drawWideLine(242, 98 + by, 194, 94 + by, browR, face);
      break;
    case MOOD_SLEEPY:
      d.drawWideLine(78, 114 + by, 126, 110 + by, browR, face);
      d.drawWideLine(242, 114 + by, 194, 110 + by, browR, face);
      break;
    default:
      d.drawWideLine(78, 110 + by, 126, 104 + by, browR, face);
      d.drawWideLine(242, 110 + by, 194, 104 + by, browR, face);
      break;
  }

  // Mouth.
  switch (mood) {
    case MOOD_HAPPY:
      d.drawArc(160, 190 + off, 17, 25, 20.0f, 160.0f, face);
      break;
    case MOOD_ANGRY:
      d.drawArc(160, 218 + off, 17, 25, 205.0f, 335.0f, face);
      break;
    case MOOD_SAD:
      d.drawArc(160, 214 + off, 16, 23, 200.0f, 340.0f, face);
      break;
    case MOOD_DOUBT:
      d.drawWideLine(146, 204 + off, 174, 200 + off, 4.0f, face);
      break;
    case MOOD_SLEEPY:
      d.fillEllipse(160, 204 + off, 9, 7, face);
      break;
    case MOOD_SURPRISED:
      d.fillEllipse(160, 204 + off, 15, 19, face);
      d.fillEllipse(160, 204 + off, 8, 12, bg);
      break;
    default:
      d.drawArc(160, 194 + off, 10, 15, 35.0f, 145.0f, face);
      break;
  }

  // Sleepy zzz when the host bridge is offline.
  if (!online) {
    d.setFont(&fonts::Font2);
    d.setTextColor(face, bg);
    d.setTextDatum(top_left);
    const int zphase = (int)((now / 600) % 3);
    d.drawString("z", 258, 122 + off - zphase * 5);
    d.drawString("z", 276, 102 + off - zphase * 4);
  }

  // Comic speech bubble.
  if (bCount > 0) {
    const int bx = 14;
    const int by2 = 8;
    const int bw = W - 28;
    const int bh = bCount * 18 + 14;
    const int r = 16;
    d.fillRoundRect(bx, by2, bw, bh, r, white);
    d.drawRoundRect(bx, by2, bw, bh, r, ink);
    d.drawRoundRect(bx + 1, by2 + 1, bw - 2, bh - 2, r - 1, ink);

    const int tx = 160;
    const int baseY = by2 + bh - 1;
    d.fillTriangle(tx - 15, baseY - 2, tx + 15, baseY - 2, tx, baseY + 14, white);
    d.drawWideLine(tx - 15, baseY, tx, baseY + 14, 1.5f, ink);
    d.drawWideLine(tx + 15, baseY, tx, baseY + 14, 1.5f, ink);

    d.setFont(&fonts::Font2);
    d.setTextColor(ink, white);
    d.setTextDatum(top_left);
    for (int i = 0; i < bCount; ++i) {
      d.drawString(bLines[i], bx + 16, by2 + 8 + i * 18);
    }
  }

  // Bottom hint line.
  d.setFont(&fonts::Font0);
  d.setTextSize(1);
  d.setTextDatum(top_left);
  uint32_t dotCol = !online ? kColAmber : (mood == MOOD_HAPPY ? kColGreen : kColBlue);
  d.fillCircle(18, 233, 3, rgb565(dotCol));
  d.setTextColor(rgb565(dotCol), bg);
  d.drawString(online ? "USB OK" : "USB --", 26, 230);
  d.setTextColor(rgb565(kColMuted), bg);
  d.setTextDatum(top_right);
  d.drawString("A/B: cartes  C: refresh", W - 10, 230);
  d.setTextDatum(top_left);

  d.endWrite();
  if (gCanvasReady) gCanvas.pushSprite(&M5.Display, 0, 0);
}

// --- LEDs and buttons ------------------------------------------------------

// --- LEDs ------------------------------------------------------------------

float clamp01(float v) {
  return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

uint32_t mixRgb(uint32_t a, uint32_t b, float t) {
  t = clamp01(t);
  int ar = (int)((a >> 16) & 0xFF), ag = (int)((a >> 8) & 0xFF), ab = (int)(a & 0xFF);
  int br = (int)((b >> 16) & 0xFF), bg = (int)((b >> 8) & 0xFF), bb = (int)(b & 0xFF);
  uint8_t r = (uint8_t)(ar + (br - ar) * t + 0.5f);
  uint8_t g = (uint8_t)(ag + (bg - ag) * t + 0.5f);
  uint8_t bl = (uint8_t)(ab + (bb - ab) * t + 0.5f);
  return ((uint32_t)r << 16) | ((uint32_t)g << 8) | bl;
}

uint32_t scaleRgb(uint32_t rgb, float f) {
  f = clamp01(f);
  uint8_t r = (uint8_t)(((rgb >> 16) & 0xFF) * f + 0.5f);
  uint8_t g = (uint8_t)(((rgb >> 8) & 0xFF) * f + 0.5f);
  uint8_t b = (uint8_t)((rgb & 0xFF) * f + 0.5f);
  return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

// Side LEDs (10 x SK6812, 5 per side of the M5GO Bottom): the strip mirrors the
// face mood and the active card without any extra protocol traffic.
//   offline       : slow blue breathing
//   refresh       : blue/white comet chasing side to side
//   face + bubble : mood wave, white ripple from the centre when a bubble pops
//   face idle     : mood wave (Happy green, Angry red throb, Doubt amber see-saw,
//                   Sleepy/Sad indigo, Surprised orange twinkle, Neutral cyan)
//   card page     : soft accent breathing + bright marker for the active page
void updateLeds(uint32_t now) {
  if ((uint32_t)(now - gLastLedMs) < kLedFrameMs) return;
  gLastLedMs = now;

  const bool online = hostOnline(now);
  if (online != gLastLedOnline) {
    gLastLedOnline = online;
  }

  const float t = (float)now * 0.001f;
  const float kPi2 = 6.2831853f;
  uint32_t px[kLedCount];

  if (!online) {
    for (int i = 0; i < kLedCount; ++i) {
      float ph = t * kPi2 / 3.2f - (float)i * 0.25f;
      px[i] = scaleRgb(0x2F6BFF, 0.10f + 0.34f * (0.5f + 0.5f * sinf(ph)));
    }
  } else if (gRefreshPending) {
    int head = (int)((now / 70) % (2 * kLedCount - 2));
    if (head >= kLedCount) head = 2 * kLedCount - 2 - head;
    for (int i = 0; i < kLedCount; ++i) {
      int d = abs(i - head);
      float f = 0.10f;
      if (d == 0) f = 0.95f;
      else if (d == 1) f = 0.50f;
      else if (d == 2) f = 0.24f;
      uint32_t col = mixRgb(kColBlue, kColWhite, d == 0 ? 0.55f : 0.0f);
      px[i] = scaleRgb(col, f);
    }
  } else if (gOnAvatar) {
    const FaceMood mood = gBubbleActive ? (FaceMood)gBubbleMood : MOOD_NEUTRAL;
    const uint32_t base = moodAccent(mood);
    float flash = 0.0f;
    if (gBubbleActive) {
      uint32_t dt = now - gBubbleStartMs;
      if (dt < 550) flash = 1.0f - (float)dt / 550.0f;
    }
    for (int i = 0; i < kLedCount; ++i) {
      const float pos = (float)i / (float)(kLedCount - 1);
      float f;
      switch (mood) {
        case MOOD_HAPPY: {
          float ph = t * kPi2 / 0.95f - pos * 4.2f;
          f = 0.26f + 0.50f * (0.5f + 0.5f * sinf(ph));
          break;
        }
        case MOOD_ANGRY: {
          float pulse = 0.5f + 0.5f * sinf(t * kPi2 / 0.38f);
          float side = (i < kLedCount / 2) ? 1.0f : 0.78f;
          f = (0.22f + 0.62f * pulse) * side;
          break;
        }
        case MOOD_DOUBT: {
          float bal = sinf(t * kPi2 / 1.5f);
          float side = (i < kLedCount / 2) ? 1.0f : -1.0f;
          f = 0.34f + 0.28f * bal * side;
          break;
        }
        case MOOD_SLEEPY: {
          float ph = t * kPi2 / 3.6f - pos * 1.4f;
          f = 0.10f + 0.28f * (0.5f + 0.5f * sinf(ph));
          break;
        }
        case MOOD_SAD: {
          float ph = t * kPi2 / 3.0f - pos * 1.8f;
          f = 0.13f + 0.30f * (0.5f + 0.5f * sinf(ph));
          break;
        }
        case MOOD_SURPRISED: {
          float spark = 0.5f + 0.5f * sinf(t * kPi2 / 0.55f - pos * 3.5f);
          spark *= spark;
          f = 0.24f + 0.58f * spark;
          break;
        }
        default: {
          float ph = t * kPi2 / 2.4f - pos * 1.2f;
          f = 0.22f + 0.30f * (0.5f + 0.5f * sinf(ph));
          break;
        }
      }
      uint32_t col = base;
      if (flash > 0.0f) {
        float edge = fabsf(pos - 0.5f) * 2.0f;  // 0 at centre, 1 at both ends
        float local = flash * (1.0f - 0.45f * edge);
        f += local * 0.55f;
        col = mixRgb(base, kColWhite, local * 0.55f);
      }
      px[i] = scaleRgb(col, f);
    }
  } else if (gCardCount > 0 && gActiveIndex >= 0 && gActiveIndex < gCardCount) {
    const uint32_t base = cardAccent(gCards[gActiveIndex]);
    const float breath = 0.5f + 0.5f * sinf(t * kPi2 / 2.2f);
    const int marker = gActiveIndex % kLedCount;
    for (int i = 0; i < kLedCount; ++i) {
      float f = 0.16f + 0.16f * breath;
      uint32_t col = base;
      int d = abs(i - marker);
      if (d == 0) {
        f = 0.80f;
        col = mixRgb(base, kColWhite, 0.25f);
      } else if (d == 1) {
        f = 0.38f;
      }
      px[i] = scaleRgb(col, f);
    }
  } else {
    for (int i = 0; i < kLedCount; ++i) px[i] = scaleRgb(kColBlue, 0.22f);
  }

  for (int i = 0; i < kLedCount; ++i) {
    gStrip.setPixelColor(i, gStrip.Color((uint8_t)((px[i] >> 16) & 0xFF),
                                         (uint8_t)((px[i] >> 8) & 0xFF),
                                         (uint8_t)(px[i] & 0xFF)));
  }
  gStrip.show();
}

void showCard(int index) {
  if (gCardCount <= 0) {
    gOnAvatar = true;
    return;
  }
  if (index < 0) index = 0;
  if (index >= gCardCount) index = gCardCount - 1;
  gOnAvatar = false;
  gActiveIndex = index;
  copyField(gActiveId, sizeof(gActiveId), gCards[index].id);
  gLastNavMs = millis();
  gDirty = true;
}

void prevPage() {
  if (gCardCount <= 0) {
    gOnAvatar = true;
    return;
  }
  if (gOnAvatar) {
    showCard(gCardCount - 1);
    return;
  }
  if (gActiveIndex <= 0) {
    gOnAvatar = true;
    gLastNavMs = millis();
    gDirty = true;
    return;
  }
  showCard(gActiveIndex - 1);
}

void nextPage() {
  if (gCardCount <= 0) {
    gOnAvatar = true;
    return;
  }
  if (gOnAvatar) {
    showCard(0);
    return;
  }
  if (gActiveIndex >= gCardCount - 1) {
    gOnAvatar = true;
    gLastNavMs = millis();
    gDirty = true;
    return;
  }
  showCard(gActiveIndex + 1);
}

void toggleBacklight() {
  gBacklightOn = !gBacklightOn;
  M5.Display.setBrightness(gBacklightOn ? gBrightness : 0);
}

void cycleBrightness() {
  if (gBrightness == 200) gBrightness = 100;
  else if (gBrightness == 100) gBrightness = 35;
  else gBrightness = 200;
  if (gBacklightOn) M5.Display.setBrightness(gBrightness);
}

void handleButtons() {
  const uint32_t now = millis();

  if (M5.BtnA.wasHold()) {
    toggleBacklight();
  } else if (M5.BtnA.wasClicked()) {
    prevPage();
  }

  if (M5.BtnB.wasHold()) {
    cycleBrightness();
  } else if (M5.BtnB.wasClicked()) {
    nextPage();
  }

  if (M5.BtnC.wasHold()) {
    sendAction("dismiss");
    if (gOnAvatar) {
      bool hasAgent = false;
      for (int i = 0; i < gCardCount; ++i) {
        if (strcmp(gCards[i].kind, "agent") == 0) {
          hasAgent = true;
          break;
        }
      }
      if (hasAgent) enqueueBubble("Message efface !", MOOD_HAPPY, 2500, now, true);
    }
  } else if (M5.BtnC.wasClicked()) {
    sendAction("refresh");
    if (gOnAvatar) {
      gRefreshPending = true;
      gRefreshPendingMs = now;
      enqueueBubble("Je rafraichis...", MOOD_NEUTRAL, 3000, now, true);
    }
  }
}

}  // namespace

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);

  Serial.begin(115200);
  M5.Display.setRotation(kDisplayRotation);
  M5.Display.setBrightness(gBrightness);
  M5.Display.fillScreen(rgb565(0x000000));
  M5.Display.setTextSize(1);

  gCanvas.setColorDepth(16);
  if (gCanvas.createSprite(M5.Display.width(), M5.Display.height()) != nullptr) {
    gCanvasReady = true;
    gFaceFrameMode = "rgb565";
  } else {
    gCanvas.setColorDepth(8);
    if (gCanvas.createSprite(M5.Display.width(), M5.Display.height()) != nullptr) {
      gCanvasReady = true;
      gFaceFrameMode = "rgb332";
    } else {
      gCanvasReady = false;
      gFaceFrameMode = "direct";
    }
  }

  gStrip.begin();
  gStrip.setBrightness(kLedMasterBrightness);
  gStrip.fill(gStrip.Color(0x08, 0x18, 0x40));
  gStrip.show();

  gLastHelloMs = millis();
  gLastNavMs = millis();
  gOnAvatar = true;
  gDirty = true;
  sendHello();
}

void loop() {
  M5.update();
  pollSerial();
  handleButtons();

  const uint32_t now = millis();
  const bool online = hostOnline(now);

  if (online && !gOnlinePrev) {
    if (gEverOnline) {
      enqueueBubble("Me revoila !", MOOD_HAPPY, 3000, now, true);
    }
    gEverOnline = true;
    gOnlinePrev = true;
    gDirty = true;
  } else if (!online && gOnlinePrev) {
    gOnlinePrev = false;
    gBubbleActive = false;
    clearBubbleQueue();
    gRefreshPending = false;
    gDirty = true;
  }

  // Keep calling the host until it has sent a state at least once; afterwards
  // only retry when the link has been silent for kHostTimeoutMs.
  if (!online && (uint32_t)(now - gLastHelloMs) >= kHelloIntervalMs) {
    gLastHelloMs = now;
    sendHello();
  }

  if (gRefreshPending && (uint32_t)(now - gRefreshPendingMs) >= 8000) {
    gRefreshPending = false;
  }

  if (gCardCount <= 0) gOnAvatar = true;
  if (!gOnAvatar && (uint32_t)(now - gLastNavMs) >= kCardViewTimeoutMs) {
    gOnAvatar = true;
    gDirty = true;
  }

  serviceBubbles(now);

  if (gOnAvatar) {
    if (gDirty || (uint32_t)(now - gLastAvatarDrawMs) >= kAvatarFrameMs) {
      drawAvatar(now);
      gLastAvatarDrawMs = now;
      gDirty = false;
    }
  } else if (gDirty) {
    renderCards(now);
    gDirty = false;
  }

  updateLeds(now);
  delay(5);
}
