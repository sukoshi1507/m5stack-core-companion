// M5Stack Core (Basic gen.1) + M5GO Bottom — companion firmware (v0.3)
//
// Transport: USB serial (CH9102, UART0) NDJSON at 115200 baud, or Wi-Fi
// (ESP32 STA polls the host bridge HTTP device API; captive portal config in
// NVS). The host bridge sends full snapshots of cards; the device renders them,
// reports button actions and opens a full-screen news reader. Default view is
// an interactive face (avatar) with comic-style speech bubbles; A/B open the
// card pages. See docs/protocol.md.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <M5Unified.h>
#include <Adafruit_NeoPixel.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr char kFwVersion[] = "0.3.0";
constexpr uint8_t kDisplayRotation = 0;  // landscape 320x240, buttons at the bottom
constexpr int kMaxCards = 8;
constexpr int kMaxLines = 6;
constexpr size_t kLineBufSize = 13312;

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

// News reader (full text sent alongside news cards in the state snapshot).
constexpr int kMaxNewsItems = 5;
constexpr int kNewsTitleChars = 180;
constexpr int kNewsBodyChars = 600;
constexpr int kMaxNewsCards = 4;
constexpr int kReaderLineChars = 76;  // max chars par ligne (le retour se fait en pixels)
constexpr int kReaderMarginX = 10;
constexpr int kReaderMaxLines = 36;
constexpr int kReaderLineH = 17;
constexpr int kReaderViewY = 28;
constexpr int kReaderViewH = 176;
constexpr uint32_t kReaderFrameMs = 40;
constexpr float kReaderScrollPxPerMs = 0.018f;  // ~18 px/s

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

struct NewsItem {
  char title[kNewsTitleChars + 1];
  char body[kNewsBodyChars + 1];
};

Card gCards[kMaxCards];
Card gIncoming[kMaxCards];
int gCardCount = 0;
int gActiveIndex = 0;
char gActiveId[24] = {0};

NewsItem gNewsItems[kMaxNewsCards][kMaxNewsItems];
uint8_t gNewsCounts[kMaxNewsCards] = {0};
int8_t gCardNewsSlot[kMaxCards];
int8_t gIncomingNewsSlot[kMaxCards];

bool gOnAvatar = true;  // page 0 = face, pages 1..N = cards
bool gReaderOpen = false;
uint8_t gNewsSel = 0;
uint8_t gReaderItem = 0;
uint32_t gLastNavMs = 0;
uint32_t gLastAvatarDrawMs = 0;

// Full-screen news reader state.
char gReaderLines[kReaderMaxLines][kReaderLineChars + 2];
uint16_t gReaderLineY[kReaderMaxLines];
uint8_t gReaderTitleLines = 0;
uint8_t gReaderTotalLines = 0;
uint16_t gReaderContentH = 0;
uint16_t gReaderTitleEndY = 0;
uint16_t gReaderMaxScroll = 0;
float gReaderScroll = 0.0f;
uint32_t gReaderStartMs = 0;
uint32_t gLastReaderDrawMs = 0;

// Wi-Fi transport and captive portal configuration (NVS namespace "companion").
bool gWifiConfigured = false;
bool gModeWifi = true;   // selected transport mode: WiFi (MiSTer-style) vs USB
bool gWifiMode = false;  // WiFi stack active (STA polling the host bridge)
bool gWifiConnected = false;
bool gPortalActive = false;
bool gPortalRoutes = false;
String gWifiSsid;
String gWifiPass;
String gBridgeHost;
String gBridgeToken;
uint16_t gBridgePort = 8766;
Preferences gPrefs;
WebServer gPortalServer(80);
DNSServer gDnsServer;
WiFiClient gHttpClient;
uint8_t gHttpState = 0;  // 0 idle, 1 receiving state response, 2 receiving event response
bool gHttpIsEvent = false;
int gLastHttpStatus = 0;
size_t gHttpLen = 0;
uint32_t gHttpStartMs = 0;
uint32_t gLastWifiPollMs = 0;
uint32_t gWifiConnectStartMs = 0;
uint32_t gWifiDownSinceMs = 0;
uint32_t gLastWifiSeq = 0;
uint32_t gPortalRetryMs = 0;
uint32_t gPortalRebootAtMs = 0;
uint8_t gHttpFailCount = 0;
char gPendingEvent[16] = {0};
char gApSsid[32] = {0};
char gApPass[32] = {0};
uint32_t gLastSplashDrawMs = 0;
uint32_t gComboStartMs = 0;
uint32_t gSuppressInputsUntilMs = 0;
bool gComboDone = false;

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
uint32_t gLastSerialStateMs = 0;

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
  out["transport"] = gWifiMode ? "wifi-http" : "usb-serial";
  out["max_cards"] = kMaxCards;
  out["max_lines"] = kMaxLines;
  out["max_items"] = kMaxNewsItems;
  out["face_frame"] = gFaceFrameMode;
  out["heap_free"] = (uint32_t)esp_get_free_heap_size();
  out["dma_largest"] = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
  JsonArray caps = out["caps"].to<JsonArray>();
  caps.add("display");
  caps.add("buttons");
  caps.add("leds");
  caps.add("avatar");
  caps.add("reader");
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

const char* linkTag() {
  return gWifiConnected ? "WIFI" : "USB";
}

void handleState(JsonDocument& doc) {
  const uint32_t now = millis();
  int count = 0;
  int newsSlotCount = 0;
  memset(gIncomingNewsSlot, -1, sizeof(gIncomingNewsSlot));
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

    if (strcmp(d.kind, "news") == 0 && newsSlotCount < kMaxNewsCards) {
      const int slot = newsSlotCount++;
      gIncomingNewsSlot[count] = (int8_t)slot;
      uint8_t ic = 0;
      JsonArrayConst items = c["items"].as<JsonArrayConst>();
      for (JsonVariantConst it : items) {
        if (ic >= kMaxNewsItems) break;
        NewsItem& ni = gNewsItems[slot][ic];
        memset(&ni, 0, sizeof(ni));
        copyJsonString(ni.title, sizeof(ni.title), it["title"]);
        copyJsonString(ni.body, sizeof(ni.body), it["body"]);
        ic++;
      }
      gNewsCounts[slot] = ic;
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
  memcpy(gCardNewsSlot, gIncomingNewsSlot, sizeof(gCardNewsSlot));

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
    gNewsSel = 0;
    gReaderOpen = false;
    gLastNavMs = now;
    enqueueBubble(gWifiConnected ? "Coucou ! Connecte en WiFi." : "Coucou ! Connecte en USB.", MOOD_HAPPY, kGreetingMs, now, true);
  } else if (agentIndex >= 0) {
    // Agent notification: jump to the face and show it as a speech bubble.
    enqueueBubble(agentText, agentMood, 7000, now, true);
    gOnAvatar = true;
    gReaderOpen = false;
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

  const bool activeIdSame = previousId[0] != '\0' && gCardCount > 0 &&
                            strcmp(gCards[gActiveIndex].id, previousId) == 0;
  if (gReaderOpen && (firstState || agentIndex >= 0 || newsChanged || !activeIdSame)) {
    gReaderOpen = false;
  }
  if (gCardCount > 0) {
    const Card& active = gCards[gActiveIndex];
    const int slot = gCardNewsSlot[gActiveIndex];
    const int itemCount = (strcmp(active.kind, "news") == 0 && slot >= 0) ? (int)gNewsCounts[slot] : 0;
    if (itemCount > 0) {
      if (gNewsSel >= itemCount) gNewsSel = (uint8_t)(itemCount - 1);
      if (gReaderOpen && gReaderItem >= itemCount) gReaderOpen = false;
    } else {
      gNewsSel = 0;
      gReaderOpen = false;
    }
  } else {
    gNewsSel = 0;
    gReaderOpen = false;
    gOnAvatar = true;
  }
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
    gLastSerialStateMs = gLastHostMs;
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

// --- Wi-Fi transport and captive portal ------------------------------------

void abortHttp();
void startPortal();
void startWifiSta();

void loadWifiConfig() {
  gPrefs.begin("companion", true);
  gWifiSsid = gPrefs.getString("ssid", "");
  gWifiPass = gPrefs.getString("pass", "");
  gBridgeHost = gPrefs.getString("host", "");
  gBridgeToken = gPrefs.getString("token", "");
  const String mode = gPrefs.getString("mode", "");
  uint16_t port = gPrefs.getUShort("port", 8766);
  gPrefs.end();
  if (port == 0) port = 8766;
  gBridgePort = port;
  gWifiConfigured = gWifiSsid.length() > 0 && gBridgeHost.length() > 0;
  if (mode == "usb") gModeWifi = false;
  else if (mode == "wifi") gModeWifi = true;
  else gModeWifi = true;  // first boot: propose WiFi setup unless told otherwise
}

void saveTransportMode() {
  gPrefs.begin("companion", false);
  gPrefs.putString("mode", gModeWifi ? "wifi" : "usb");
  gPrefs.end();
}

void toggleTransportMode(uint32_t now) {
  if (gModeWifi) {
    // Switch to plain USB companion mode.
    gModeWifi = false;
    saveTransportMode();
    gWifiMode = false;
    gWifiConnected = false;
    gPendingEvent[0] = '\0';
    abortHttp();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    gReaderOpen = false;
    gOnAvatar = true;
    gLastNavMs = now;
    gDirty = true;
    enqueueBubble("Mode USB", MOOD_HAPPY, 2500, now, true);
  } else {
    // Switch to WiFi (MiSTer Monitor style) mode.
    gModeWifi = true;
    saveTransportMode();
    gReaderOpen = false;
    gOnAvatar = true;
    gLastNavMs = now;
    if (!gWifiConfigured) {
      startPortal();
    } else {
      startWifiSta();
      gDirty = true;
      enqueueBubble("Mode WiFi MiSTer", MOOD_HAPPY, 3000, now, true);
    }
  }
}

String htmlEscape(const String& in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); ++i) {
    const char c = in[i];
    if (c == '&') out += F("&amp;");
    else if (c == '<') out += F("&lt;");
    else if (c == '>') out += F("&gt;");
    else if (c == '"') out += F("&quot;");
    else if (c == '\'') out += F("&#39;");
    else out += c;
  }
  return out;
}

void computeApCredentials() {
  const uint64_t mac = ESP.getEfuseMac();
  const uint16_t a = (uint16_t)(mac & 0xFFFF);
  const uint16_t b = (uint16_t)((mac >> 16) & 0xFFFF);
  snprintf(gApSsid, sizeof(gApSsid), "CoreCompanion-%04X", a);
  snprintf(gApPass, sizeof(gApPass), "core-%04X%04X", a, b);
}

void drawPortalScreen() {
  auto& d = M5.Display;
  const uint16_t bg = rgb565(kColBg);
  d.startWrite();
  d.fillScreen(bg);
  d.setTextSize(1);
  d.setTextDatum(top_left);
  d.setFont(&fonts::Font2);
  d.setTextColor(rgb565(kColAmber), bg);
  d.drawString("CONFIG WIFI", 12, 10);
  d.drawFastHLine(12, 30, d.width() - 24, rgb565(kColLine));

  d.setFont(&fonts::Font0);
  d.setTextColor(rgb565(kColText), bg);
  d.drawString("1. Connectez-vous au reseau :", 12, 42);
  d.setTextColor(rgb565(kColWhite), bg);
  d.drawString(gApSsid, 22, 58);
  d.setTextColor(rgb565(kColMuted), bg);
  d.drawString("Cle :", 12, 76);
  d.setTextColor(rgb565(kColWhite), bg);
  d.drawString(gApPass, 52, 76);

  d.setTextColor(rgb565(kColText), bg);
  d.drawString("2. Ouvrez http://192.168.4.1", 12, 102);
  d.setTextColor(rgb565(kColMuted), bg);
  d.drawString("(portail captif automatique)", 22, 118);

  d.setTextColor(rgb565(kColText), bg);
  d.drawString("3. Renseignez WiFi + pont :", 12, 144);
  d.drawString("IP du PC, port 8766, jeton", 22, 160);

  d.setTextColor(rgb565(kColAmber), bg);
  d.drawString("Enregistrer -> redemarrage auto", 12, 194);
  d.setTextColor(rgb565(kColDim), bg);
  d.drawString("Configuration stockee dans cet appareil", 12, 216);
  d.endWrite();
}

void setupPortalRoutes() {
  if (gPortalRoutes) return;
  gPortalRoutes = true;

  gPortalServer.on("/", HTTP_GET, []() {
    String page;
    page.reserve(3600);
    page += F("<!doctype html><html><head><meta charset=utf-8>");
    page += F("<meta name=viewport content=\"width=device-width,initial-scale=1\">");
    page += F("<title>Core Companion</title><style>");
    page += F("body{font-family:sans-serif;background:#0b0f14;color:#e8eef7;margin:0;padding:18px}");
    page += F("label{display:block;margin:12px 0 4px;color:#8a98ad}");
    page += F("input{width:100%;box-sizing:border-box;padding:10px;border-radius:6px;border:1px solid #2a3a4d;background:#111821;color:#e8eef7}");
    page += F("button{margin-top:18px;width:100%;padding:12px;border:0;border-radius:6px;background:#ff9f43;color:#111;font-weight:bold;font-size:16px}");
    page += F("h1{font-size:20px;color:#ff9f43}small{color:#8a98ad}</style></head><body>");
    page += F("<h1>Core Companion</h1><form method=post action=/save>");
    page += F("<label>Reseau WiFi (SSID)</label><input name=ssid value=\"");
    page += htmlEscape(gWifiSsid);
    page += F("\" maxlength=32 required>");
    page += F("<label>Mot de passe WiFi</label><input name=pass type=password maxlength=63 placeholder=\"(inchange si vide)\">");
    page += F("<label>IP du pont (PC)</label><input name=host value=\"");
    page += htmlEscape(gBridgeHost);
    page += F("\" maxlength=64 placeholder=\"192.168.1.10\" required>");
    page += F("<label>Port du pont</label><input name=port type=number min=1 max=65535 value=\"");
    page += String(gBridgePort);
    page += F("\">");
    page += F("<label>Jeton (X-Companion-Token)</label><input name=token value=\"");
    page += htmlEscape(gBridgeToken);
    page += F("\" maxlength=64 placeholder=\"jeton optionnel\">");
    page += F("<label>Mode</label><select name=mode style=\"width:100%;padding:10px;border-radius:6px;border:1px solid #2a3a4d;background:#111821;color:#e8eef7\">");
    if (gModeWifi) page += F("<option value=wifi selected>WiFi (style MiSTer Monitor)</option><option value=usb>USB (cable, pont local)</option>");
    else page += F("<option value=usb selected>USB (cable, pont local)</option><option value=wifi>WiFi (style MiSTer Monitor)</option>");
    page += F("</select>");
    page += F("<button type=submit>Enregistrer et redemarrer</button></form>");
    page += F("<p><small>Les identifiants WiFi sont stockes uniquement dans la NVS dediee de cet appareil (namespace companion).</small></p>");
    page += F("</body></html>");
    gPortalServer.send(200, "text/html; charset=utf-8", page);
  });

  gPortalServer.on("/save", HTTP_POST, []() {
    String ssid = gPortalServer.arg("ssid");
    ssid.trim();
    String pass = gPortalServer.arg("pass");
    String host = gPortalServer.arg("host");
    host.trim();
    String token = gPortalServer.arg("token");
    token.trim();
    const String mode = gPortalServer.arg("mode");
    const bool wifiMode = (mode != "usb");
    const long port = (long)gPortalServer.arg("port").toInt();
    bool ok = true;
    if (ssid.length() > 32) ok = false;
    if (pass.length() > 63 || (pass.length() > 0 && pass.length() < 8)) ok = false;
    if (host.length() > 64) ok = false;
    if (token.length() > 64) ok = false;
    if (wifiMode && (ssid.length() == 0 || host.length() == 0)) ok = false;
    if (port < 1 || port > 65535) ok = false;
    if (!ok) {
      gPortalServer.send(400, "text/html; charset=utf-8",
                         F("<!doctype html><meta charset=utf-8><body style=\"font-family:sans-serif;background:#0b0f14;color:#e8eef7;padding:18px\"><h3>Champs invalides</h3><p>SSID et IP obligatoires, mot de passe WiFi 8 a 63 caracteres (ou vide), port 1-65535.</p><a style=\"color:#ff9f43\" href=/>Retour</a></body>"));
      return;
    }
    if (pass.length() == 0 && ssid == gWifiSsid) pass = gWifiPass;

    gPrefs.begin("companion", false);
    gPrefs.putString("ssid", ssid);
    gPrefs.putString("pass", pass);
    gPrefs.putString("host", host);
    gPrefs.putString("token", token);
    gPrefs.putUShort("port", (uint16_t)port);
    gPrefs.putString("mode", wifiMode ? "wifi" : "usb");
    gPrefs.end();

    gWifiSsid = ssid;
    gWifiPass = pass;
    gBridgeHost = host;
    gBridgeToken = token;
    gBridgePort = (uint16_t)port;
    gModeWifi = wifiMode;
    gPortalRebootAtMs = millis() + 1500;
    gPortalServer.send(200, "text/html; charset=utf-8",
                       F("<!doctype html><meta charset=utf-8><body style=\"font-family:sans-serif;background:#0b0f14;color:#e8eef7;padding:18px\"><h3>Configuration enregistree</h3><p>L'appareil redemarre et se connecte au WiFi.</p></body>"));
  });

  gPortalServer.onNotFound([]() {
    gPortalServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    gPortalServer.send(302, "text/plain", "");
  });
}

void startPortal() {
  if (gPortalActive) return;
  gWifiMode = false;
  gWifiConnected = false;
  computeApCredentials();
  WiFi.disconnect();
  WiFi.mode(WIFI_AP);
  WiFi.softAP(gApSsid, gApPass);
  delay(80);
  const IPAddress apIp = WiFi.softAPIP();
  gDnsServer.start(53, "*", apIp);
  setupPortalRoutes();
  gPortalServer.begin();
  gPortalActive = true;
  gPortalRebootAtMs = 0;
  drawPortalScreen();
  gDirty = true;
}

void servicePortal(uint32_t now) {
  if (!gPortalActive) return;
  gDnsServer.processNextRequest();
  gPortalServer.handleClient();
  if (gPortalRebootAtMs != 0 && (int32_t)(now - gPortalRebootAtMs) >= 0) {
    Serial.flush();
    delay(50);
    ESP.restart();
  }
}

void drawWifiSplash(uint32_t now) {
  auto& d = M5.Display;
  const uint16_t bg = rgb565(kColBg);
  d.startWrite();
  d.fillScreen(bg);
  d.setTextSize(1);
  d.setTextDatum(top_center);
  d.setFont(&fonts::Font2);
  d.setTextColor(rgb565(kColBlue), bg);
  d.drawString("CORE COMPANION", d.width() / 2, 54);
  d.setFont(&fonts::Font0);
  d.setTextColor(rgb565(kColText), bg);
  d.drawString("Connexion WiFi...", d.width() / 2, 96);
  d.setTextColor(rgb565(kColMuted), bg);
  d.drawString(gWifiSsid, d.width() / 2, 116);
  char bridge[80];
  snprintf(bridge, sizeof(bridge), "Pont: %s:%u", gBridgeHost.c_str(), (unsigned)gBridgePort);
  d.drawString(bridge, d.width() / 2, 132);
  const int dots = (int)((now / 350) % 4);
  char dotbuf[5] = {0};
  for (int i = 0; i < dots; ++i) dotbuf[i] = '.';
  d.drawString(dotbuf, d.width() / 2, 160);
  d.setTextColor(rgb565(kColDim), bg);
  d.drawString("Portail WiFi de secours apres 25 s", d.width() / 2, 210);
  d.setTextDatum(top_left);
  d.endWrite();
}

void startWifiSta() {
  gWifiMode = true;
  gWifiConnected = false;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(gWifiSsid.c_str(), gWifiPass.c_str());
  gWifiConnectStartMs = millis();
  gWifiDownSinceMs = gWifiConnectStartMs;
}

void abortHttp() {
  if (gHttpState != 0) {
    gHttpClient.stop();
    gHttpState = 0;
  }
  gHttpLen = 0;
}

void startHttpGet(uint32_t now) {
  if (!gHttpClient.connect(gBridgeHost.c_str(), gBridgePort, 250)) {
    gHttpFailCount = (gHttpFailCount < 250) ? (uint8_t)(gHttpFailCount + 1) : 250;
    gLastWifiPollMs = now;
    return;
  }
  gHttpClient.printf("GET /state?seq=%lu HTTP/1.0\r\nHost: %s:%u\r\nConnection: close\r\n",
                     (unsigned long)gLastWifiSeq, gBridgeHost.c_str(), (unsigned)gBridgePort);
  if (gBridgeToken.length() > 0) gHttpClient.printf("X-Companion-Token: %s\r\n", gBridgeToken.c_str());
  gHttpClient.print("\r\n");
  gHttpLen = 0;
  gHttpStartMs = now;
  gHttpIsEvent = false;
  gHttpState = 1;
}

void startHttpPost(uint32_t now, const char* eventId) {
  if (!gHttpClient.connect(gBridgeHost.c_str(), gBridgePort, 250)) {
    gHttpFailCount = (gHttpFailCount < 250) ? (uint8_t)(gHttpFailCount + 1) : 250;
    return;
  }
  char body[96];
  const int blen = snprintf(body, sizeof(body),
                            "{\"type\":\"event\",\"name\":\"action\",\"id\":\"%s\"}", eventId);
  gHttpClient.printf("POST /event HTTP/1.0\r\nHost: %s:%u\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n",
                     gBridgeHost.c_str(), (unsigned)gBridgePort, blen);
  if (gBridgeToken.length() > 0) gHttpClient.printf("X-Companion-Token: %s\r\n", gBridgeToken.c_str());
  gHttpClient.print("\r\n");
  gHttpClient.write((const uint8_t*)body, (size_t)blen);
  gHttpLen = 0;
  gHttpStartMs = now;
  gHttpIsEvent = true;
  gHttpState = 2;
}

void finishHttp() {
  gHttpClient.stop();
  const uint8_t state = gHttpState;
  gHttpState = 0;
  gLineBuf[gHttpLen] = '\0';
  if (state == 1) {
    int status = 0;
    if (strncmp(gLineBuf, "HTTP/", 5) == 0) {
      const char* sp = strchr(gLineBuf, ' ');
      if (sp != nullptr) status = atoi(sp + 1);
    }
    gLastHttpStatus = status;
    char* sep = strstr(gLineBuf, "\r\n\r\n");
    if (status == 204) {
      gLastHostMs = millis();
      gHostSeen = true;
      gHttpFailCount = 0;
    } else if (status == 200 && sep != nullptr) {
      char* body = sep + 4;
      JsonDocument doc;
      if (deserializeJson(doc, body) == DeserializationError::Ok) {
        const char* type = doc["type"].is<const char*>() ? doc["type"].as<const char*>() : nullptr;
        if (type != nullptr && strcmp(type, "state") == 0) {
          gLastHostMs = millis();
          gHostSeen = true;
          gHttpFailCount = 0;
          if (doc["seq"].is<unsigned long>()) gLastWifiSeq = doc["seq"].as<unsigned long>();
          handleState(doc);
        } else {
          gHttpFailCount = (gHttpFailCount < 250) ? (uint8_t)(gHttpFailCount + 1) : 250;
        }
      } else {
        gHttpFailCount = (gHttpFailCount < 250) ? (uint8_t)(gHttpFailCount + 1) : 250;
      }
    } else {
      gHttpFailCount = (gHttpFailCount < 250) ? (uint8_t)(gHttpFailCount + 1) : 250;
    }
  }
  gHttpLen = 0;
}

void serviceHttp(uint32_t now) {
  if (gHttpState == 0) {
    if (gPendingEvent[0] != '\0') {
      char ev[16];
      copyField(ev, sizeof(ev), gPendingEvent);
      gPendingEvent[0] = '\0';
      startHttpPost(now, ev);
      return;
    }
    const uint32_t interval = (gHttpFailCount > 0) ? 1800u : 800u;
    if ((uint32_t)(now - gLastWifiPollMs) >= interval) {
      gLastWifiPollMs = now;
      startHttpGet(now);
    }
    return;
  }

  if ((uint32_t)(now - gHttpStartMs) > 1500u) {
    abortHttp();
    if (gHttpFailCount < 250) gHttpFailCount++;
    return;
  }

  bool overflow = false;
  while (gHttpClient.available() > 0) {
    const int c = gHttpClient.read();
    if (c < 0) break;
    if (gHttpLen < sizeof(gLineBuf) - 1) gLineBuf[gHttpLen++] = (char)c;
    else {
      overflow = true;
      break;
    }
  }
  if (overflow) {
    abortHttp();
    if (gHttpFailCount < 250) gHttpFailCount++;
    return;
  }
  gLineBuf[gHttpLen] = '\0';
  if (gHttpState != 0 && !gHttpClient.connected() && !gHttpClient.available()) {
    finishHttp();
  }
}

void serviceWifi(uint32_t now) {
  if (!gWifiMode || gPortalActive) return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!gWifiConnected) {
      gWifiConnected = true;
      gHttpFailCount = 0;
      gLastWifiPollMs = 0;
      gDirty = true;
    }
    serviceHttp(now);
    return;
  }
  if (gWifiConnected) {
    gWifiConnected = false;
    gWifiDownSinceMs = now;
    abortHttp();
  }
  if ((uint32_t)(now - gWifiConnectStartMs) >= 10000u) {
    gWifiConnectStartMs = now;
    WiFi.reconnect();
  }
  const bool serialRecent = gLastSerialStateMs != 0 &&
                            (uint32_t)(now - gLastSerialStateMs) < kHostTimeoutMs;
  if (!serialRecent && (uint32_t)(now - gWifiDownSinceMs) >= 25000u) {
    startPortal();
  }
}

void sendUserAction(const char* id, uint32_t now) {
  const bool serialActive = gLastSerialStateMs != 0 &&
                            (uint32_t)(now - gLastSerialStateMs) < 8000u;
  if (gWifiConnected && !serialActive) {
    copyField(gPendingEvent, sizeof(gPendingEvent), id);
    return;
  }
  sendAction(id);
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

  char tagLine[16];
  snprintf(tagLine, sizeof(tagLine), "%s %s", linkTag(), online ? "OK" : "--");
  d.setTextColor(rgb565(online ? kColGreen : kColAmber), rgb565(kColBg));
  d.drawString(tagLine, W - 82, 9);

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
  const int slot = gCardNewsSlot[gActiveIndex];
  const bool newsSelectable = strcmp(c.kind, "news") == 0 && slot >= 0 && gNewsCounts[slot] > 0;
  if (newsSelectable) {
    const int sel = (gNewsSel < c.lineCount) ? (int)gNewsSel : 0;
    const int sy = 86 + sel * 18;
    d.fillRoundRect(5, sy - 2, W - 10, 18, 3, rgb565(kColPanel));
    d.drawRoundRect(5, sy - 2, W - 10, 18, 3, rgb565(accent));
  }
  d.setFont(&fonts::Font2);
  d.setTextColor(text, bg);
  for (int i = 0; i < c.lineCount; ++i) {
    int y = 86 + i * 18;
    if (y + 16 > 198) break;
    if (newsSelectable && i == (int)gNewsSel) d.setTextColor(rgb565(accent), bg);
    else d.setTextColor(text, bg);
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
  if (newsSelectable) d.drawString("A/B titre   C lire   C hold dismiss", x, 223);
  else d.drawString("A/B pages   C refresh   C hold dismiss", x, 223);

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
    gGazeTargetX = (int)(nextRandom() % 7) - 3;
    gGazeTargetY = (int)(nextRandom() % 5) - 2;
    gNextGazeMs = now + 1500 + nextRandom() % 2200;
  }
  if (gGazeX < gGazeTargetX) gGazeX++;
  else if (gGazeX > gGazeTargetX) gGazeX--;
  if (gGazeY < gGazeTargetY) gGazeY++;
  else if (gGazeY > gGazeTargetY) gGazeY--;

  // Blink: 0..1 eye opening, eased with a quick close and slower reopen.
  float eyeOpen = 1.0f;
  if (!gBlinking && (int32_t)(now - gNextBlinkMs) >= 0) {
    gBlinking = true;
    gBlinkStartMs = now;
  }
  if (gBlinking) {
    uint32_t elapsed = now - gBlinkStartMs;
    if (elapsed >= kBlinkDurationMs) {
      gBlinking = false;
      gNextBlinkMs = now + 2200 + nextRandom() % 2800;
    } else {
      float p = (float)elapsed / (float)kBlinkDurationMs;
      float o = (p < 0.35f) ? (1.0f - p / 0.35f) : ((p - 0.35f) / 0.65f);
      if (o < 0.05f) o = 0.05f;
      eyeOpen = o;
    }
  }

  uint32_t bt = (now / 90) % 32;
  int breath = (bt < 16) ? (int)((bt * 3 + 8) / 16) : (int)(((31 - bt) * 3 + 8) / 16);

  char bLines[kBubbleMaxLines][kBubbleLineChars + 2];
  int bCount = 0;
  if (online && gBubbleActive) bCount = wrapBubble(gBubbleText, bLines);

  // Chibi face group: a cheerful kawaii girl with pastel pink hair, twin tails,
  // big sparkling eyes and a little bow. Slides down under tall speech bubbles.
  float targetDy = kFaceBaseDy;
  if (bCount > 0) targetDy += (float)(bCount * 9);
  gFaceDy += (targetDy - gFaceDy) * 0.35f;
  const int off = (int)(gFaceDy >= 0.0f ? gFaceDy + 0.5f : gFaceDy - 0.5f) + breath;
  const int cx = 160;
  const int cy = 176 + off;        // base centre ~142
  const int hy = cy + 2;           // hair centre
  const int fy = hy + 5;           // face centre
  const int ey = hy - 4;           // eye centre line
  const int exL = cx - 36;
  const int exR = cx + 36;

  // Palette (all pastel, quantised cleanly by the RGB332 canvas).
  const uint16_t bg = rgb565(0x070B12);
  const uint16_t glowA = rgb565(0x0C1628);
  const uint16_t glowB = rgb565(0x142040);
  const uint16_t hair = rgb565(0xFF9EC8);
  const uint16_t hairDark = rgb565(0xC2578C);
  const uint16_t hairHi = rgb565(0xFFE2F0);
  const uint16_t skin = rgb565(0xFFE6D5);
  const uint16_t skinShade = rgb565(0xF6C6B2);
  const uint16_t ink = rgb565(0x6B3550);
  const uint16_t irisDark = rgb565(0x33286B);
  const uint16_t irisMid = rgb565(0x6D5CD6);
  const uint16_t irisGlow = rgb565(0x9BE8FF);
  const uint16_t pupil = rgb565(0x140F2E);
  const uint16_t cheek = rgb565(0xFF8FB0);
  const uint16_t mouthDark = rgb565(0xB83A5E);
  const uint16_t tongue = rgb565(0xFF8FA8);
  const uint16_t bow = rgb565(0x8FE8FF);
  const uint16_t bowDark = rgb565(0x3C8FB8);
  const uint16_t bowKnot = rgb565(0xFFE066);
  const uint16_t star = rgb565(0xFFE066);
  const uint16_t tear = rgb565(0x9BE8FF);
  const uint16_t white = rgb565(0xFFFFFF);
  const uint16_t paper = rgb565(kColPaper);
  const uint16_t bubbleInk = rgb565(kColInk);

  d.startWrite();
  d.fillScreen(bg);
  d.fillCircle(cx, hy + 6, 134, glowA);
  d.fillCircle(cx, hy + 6, 104, glowB);

  // Twin tails behind the head, with round tips.
  for (int side = -1; side <= 1; side += 2) {
    const int tx = cx + side * 102;
    d.fillEllipse(tx, hy + 28, 19, 46, hair);
    d.fillCircle(cx + side * 108, hy + 66, 21, hair);
    d.drawEllipse(tx, hy + 28, 19, 46, hairDark);
    d.drawEllipse(tx, hy + 28, 20, 47, hairDark);
    d.drawCircle(cx + side * 108, hy + 66, 21, hairDark);
    d.drawCircle(cx + side * 108, hy + 66, 22, hairDark);
    // Tail highlight.
    d.drawWideLine(tx + side * 4, hy + 8, tx + side * 6, hy + 34, 3.0f, hairHi);
    d.drawWideLine(cx + side * 108 - 8, hy + 62, cx + side * 108 - 2, hy + 78, 2.4f, hairHi);
  }

  // Main hair silhouette.
  d.fillEllipse(cx, hy - 4, 98, 92, hair);
  d.drawEllipse(cx, hy - 4, 98, 92, hairDark);
  d.drawEllipse(cx, hy - 4, 99, 93, hairDark);

  // Face with soft shading.
  d.fillEllipse(cx, fy, 74, 66, skin);
  d.fillEllipse(cx - 28, fy - 22, 24, 15, rgb565(0xFFF1E6));
  d.fillEllipse(cx - 64, fy + 14, 8, 15, skinShade);
  d.fillEllipse(cx + 64, fy + 14, 8, 15, skinShade);
  d.drawEllipse(cx, fy, 74, 66, ink);
  d.drawEllipse(cx, fy, 75, 67, ink);

  // Fringe: rounded bangs above the eyes and side locks along the cheeks.
  d.fillEllipse(cx, hy - 62, 82, 35, hair);
  d.fillCircle(cx - 58, hy - 40, 19, hair);
  d.fillCircle(cx + 58, hy - 40, 19, hair);
  d.fillEllipse(cx - 74, hy + 4, 15, 40, hair);
  d.fillEllipse(cx + 74, hy + 4, 15, 40, hair);
  d.drawEllipse(cx - 74, hy + 4, 15, 40, hairDark);
  d.drawEllipse(cx + 74, hy + 4, 15, 40, hairDark);
  // Glossy hair highlights.
  d.drawArc(cx - 6, hy - 26, 70, 52, 205.0f, 292.0f, hairHi);
  d.drawWideLine(cx + 30, hy - 68, cx + 56, hy - 54, 3.0f, hairHi);
  d.drawWideLine(cx + 26, hy - 62, cx + 46, hy - 50, 1.6f, hairHi);
  d.drawArc(cx - 74, hy + 6, 10, 26, 100.0f, 190.0f, hairHi);

  // Ahoge (little curl on top).
  d.drawArc(cx + 6, hy - 98, 12, 13, 210.0f, 345.0f, hairDark);
  d.drawArc(cx + 6, hy - 98, 11, 12, 210.0f, 345.0f, hair);
  d.fillCircle(cx + 17, hy - 92, 3, hair);
  d.drawCircle(cx + 17, hy - 92, 3, hairDark);

  // Ribbon bows at the twin-tail roots.
  for (int side = -1; side <= 1; side += 2) {
    const int bx = cx + side * 92;
    const int by = hy - 2;
    d.fillTriangle(bx, by, bx + side * 20, by - 13, bx + side * 20, by + 11, bow);
    d.fillTriangle(bx, by, bx + side * 14, by - 9, bx + side * 14, by + 9, bow);
    d.drawLine(bx, by, bx + side * 20, by - 13, bowDark);
    d.drawLine(bx, by, bx + side * 20, by + 11, bowDark);
    d.drawLine(bx + side * 20, by - 13, bx + side * 20, by + 11, bowDark);
    d.fillCircle(bx, by, 4, bowKnot);
    d.drawCircle(bx, by, 4, bowDark);
  }

  // Brows.
  const int browY = ey - 29;
  switch (mood) {
    case MOOD_HAPPY:
      d.drawWideLine(exL - 12, browY + 2, exL + 12, browY - 2, 2.6f, ink);
      d.drawWideLine(exR - 12, browY - 2, exR + 12, browY + 2, 2.6f, ink);
      break;
    case MOOD_ANGRY:
      d.drawWideLine(exL - 12, browY - 3, exL + 12, browY + 4, 3.0f, ink);
      d.drawWideLine(exR - 12, browY + 4, exR + 12, browY - 3, 3.0f, ink);
      break;
    case MOOD_SAD:
      d.drawWideLine(exL - 12, browY + 5, exL + 12, browY - 2, 2.6f, ink);
      d.drawWideLine(exR - 12, browY - 2, exR + 12, browY + 5, 2.6f, ink);
      break;
    case MOOD_DOUBT:
      d.drawWideLine(exL - 12, browY + 1, exL + 12, browY + 1, 2.6f, ink);
      d.drawWideLine(exR - 12, browY - 5, exR + 12, browY - 8, 2.6f, ink);
      break;
    case MOOD_SURPRISED:
      d.drawArc(exL, browY - 1, 11, 6, 200.0f, 340.0f, ink);
      d.drawArc(exR, browY - 1, 11, 6, 200.0f, 340.0f, ink);
      break;
    case MOOD_SLEEPY:
      d.drawWideLine(exL - 11, browY + 3, exL + 11, browY + 3, 2.2f, ink);
      d.drawWideLine(exR - 11, browY + 3, exR + 11, browY + 3, 2.2f, ink);
      break;
    default:
      d.drawWideLine(exL - 12, browY + 2, exL + 12, browY, 2.6f, ink);
      d.drawWideLine(exR - 12, browY, exR + 12, browY + 2, 2.6f, ink);
      break;
  }

  // Big sparkling eyes.
  const int eyeXs[2] = {exL, exR};
  const bool eyesClosed = (mood == MOOD_SLEEPY) || (eyeOpen < 0.34f);
  for (int i = 0; i < 2; ++i) {
    const int ex = eyeXs[i];
    if (eyesClosed) {
      // Happy closed arcs (curved upward).
      d.drawArc(ex, ey + 5, 15, 10, 205.0f, 335.0f, ink);
      d.drawArc(ex, ey + 5, 14, 9, 205.0f, 335.0f, ink);
      d.drawWideLine(ex + (i == 0 ? -17 : 17), ey + 2,
                     ex + (i == 0 ? -21 : 21), ey - 3, 2.2f, ink);
      continue;
    }
    const int ry = (int)(19.0f * eyeOpen);
    const int rx = (int)(15.0f * (0.88f + 0.12f * eyeOpen));
    const int gx = gGazeX;
    const int gy = gGazeY;

    // Iris: dark top, glowing violet middle, cyan crescent at the bottom.
    d.fillEllipse(ex, ey, rx + 1, ry + 1, ink);
    d.fillEllipse(ex, ey, rx, ry, irisDark);
    if (ry > 8) {
      d.fillEllipse(ex + gx, ey + (ry * 2) / 5 + gy, rx - 3, ry / 2, irisMid);
      d.fillEllipse(ex + gx, ey + (ry * 3) / 5 + gy, rx - 5, ry / 4, irisGlow);
    }
    d.fillEllipse(ex + gx, ey + gy, 6, (ry > 12 ? 9 : ry - 2), pupil);

    // Sparkling highlights (big upper-left, small lower-right).
    const int hr = (ry > 12) ? 5 : 3;
    d.fillCircle(ex - 5 + gx / 2, ey - ry / 2 + gy / 2, hr, white);
    if (ry > 12) {
      d.fillCircle(ex + 5 + gx / 2, ey + ry / 2 + gy / 2, 2, white);
      d.fillCircle(ex - 8 + gx / 2, ey - ry / 2 + 6, 2, white);
      d.drawPixel(ex + 1 + gx / 2, ey - ry / 2 - 4, white);
    }
    // Thick upper lash line with a tiny outer wing.
    d.drawWideLine(ex - rx, ey - ry + 4, ex, ey - ry, 2.6f, ink);
    d.drawWideLine(ex, ey - ry, ex + rx, ey - ry + 4, 2.6f, ink);
    d.drawWideLine(ex + (i == 0 ? -rx : rx), ey - ry + 4,
                   ex + (i == 0 ? -rx - 5 : rx + 5), ey - ry + 1, 2.4f, ink);
  }

  // Rosy cheeks with little blush strokes.
  d.fillEllipse(cx - 54, fy + 24, 13, 7, cheek);
  d.fillEllipse(cx + 54, fy + 24, 13, 7, cheek);
  d.drawLine(cx - 60, fy + 22, cx - 56, fy + 26, rgb565(0xE86A90));
  d.drawLine(cx - 55, fy + 22, cx - 51, fy + 26, rgb565(0xE86A90));
  d.drawLine(cx + 51, fy + 22, cx + 55, fy + 26, rgb565(0xE86A90));
  d.drawLine(cx + 56, fy + 22, cx + 60, fy + 26, rgb565(0xE86A90));

  // Tiny nose and mouth.
  d.fillCircle(cx, fy + 21, 1, ink);
  const int my = fy + 37;
  switch (mood) {
    case MOOD_HAPPY:
      d.fillEllipse(cx, my + 1, 14, 9, mouthDark);
      d.fillEllipse(cx, my + 5, 9, 4, tongue);
      d.drawArc(cx, my, 14, 9, 10.0f, 170.0f, ink);
      break;
    case MOOD_ANGRY:
      d.drawArc(cx, my + 6, 10, 6, 205.0f, 335.0f, ink);
      d.drawWideLine(cx - 9, my + 2, cx - 5, my + 4, 2.0f, ink);
      d.drawWideLine(cx + 9, my + 2, cx + 5, my + 4, 2.0f, ink);
      break;
    case MOOD_SAD:
      d.drawArc(cx, my + 6, 10, 6, 205.0f, 335.0f, ink);
      d.fillEllipse(exL - 3, ey + 18, 3, 5, tear);
      d.fillCircle(exL - 3, ey + 23, 2, tear);
      break;
    case MOOD_DOUBT:
      d.drawWideLine(cx - 9, my + 1, cx + 8, my - 1, 2.4f, ink);
      break;
    case MOOD_SLEEPY:
      d.fillEllipse(cx, my, 6, 4, mouthDark);
      break;
    case MOOD_SURPRISED:
      d.fillEllipse(cx, my, 7, 9, mouthDark);
      d.fillEllipse(cx, my + 3, 4, 3, tongue);
      break;
    default:
      // Cat-like little smile: two small arcs.
      d.drawArc(cx - 7, my, 7, 5, 15.0f, 165.0f, ink);
      d.drawArc(cx + 7, my, 7, 5, 15.0f, 165.0f, ink);
      break;
  }

  // Twinkling kawaii sparkles around the face.
  for (int i = 0; i < 4; ++i) {
    int sx, sy;
    switch (i) {
      case 0: sx = cx - 122; sy = hy - 62; break;
      case 1: sx = cx + 126; sy = hy - 48; break;
      case 2: sx = cx - 112; sy = hy + 62; break;
      default: sx = cx + 118; sy = hy + 70; break;
    }
    const float tw = 0.5f + 0.5f * sinf((float)now * 0.0035f + (float)i * 1.9f);
    const int r = 2 + (int)(tw * 3.0f);
    const uint16_t col = (i == 1) ? star : white;
    d.drawFastHLine(sx - r, sy, 2 * r + 1, col);
    d.drawFastVLine(sx, sy - r, 2 * r + 1, col);
    d.fillCircle(sx, sy, 1, col);
  }

  // Sleepy zzz when the host bridge is offline.
  if (!online) {
    d.setFont(&fonts::Font2);
    d.setTextColor(rgb565(kColText), bg);
    d.setTextDatum(top_left);
    const int zphase = (int)((now / 600) % 3);
    d.drawString("z", 262, 108 - zphase * 5);
    d.drawString("z", 280, 88 - zphase * 4);
  }

  // Comic speech bubble.
  if (bCount > 0) {
    const int bx = 14;
    const int by2 = 8;
    const int bw = W - 28;
    const int bh = bCount * 18 + 14;
    const int r = 16;
    d.fillRoundRect(bx, by2, bw, bh, r, paper);
    d.drawRoundRect(bx, by2, bw, bh, r, bubbleInk);
    d.drawRoundRect(bx + 1, by2 + 1, bw - 2, bh - 2, r - 1, bubbleInk);

    const int tx = 160;
    const int baseY = by2 + bh - 1;
    d.fillTriangle(tx - 15, baseY - 2, tx + 15, baseY - 2, tx, baseY + 14, paper);
    d.drawWideLine(tx - 15, baseY, tx, baseY + 14, 1.5f, bubbleInk);
    d.drawWideLine(tx + 15, baseY, tx, baseY + 14, 1.5f, bubbleInk);

    d.setFont(&fonts::Font2);
    d.setTextColor(bubbleInk, paper);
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
  char tagLine[16];
  snprintf(tagLine, sizeof(tagLine), "%s %s", linkTag(), online ? "OK" : "--");
  d.drawString(tagLine, 26, 230);
  d.setTextColor(rgb565(kColMuted), bg);
  d.setTextDatum(top_right);
  d.drawString("A/B cartes  C refresh  A+B mode", W - 10, 230);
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

  if (gPortalActive) {
    for (int i = 0; i < kLedCount; ++i) {
      float ph = t * kPi2 / 2.8f - (float)i * 0.32f;
      uint32_t col = mixRgb(kColViolet, kColAmber, 0.5f + 0.5f * sinf(ph * 0.5f));
      px[i] = scaleRgb(col, 0.14f + 0.36f * (0.5f + 0.5f * sinf(ph)));
    }
  } else if (!online) {
    for (int i = 0; i < kLedCount; ++i) {
      float ph = t * kPi2 / 3.2f - (float)i * 0.25f;
      px[i] = scaleRgb(0x2F6BFF, 0.10f + 0.34f * (0.5f + 0.5f * sinf(ph)));
    }
  } else if (gReaderOpen) {
    const uint32_t base = (gCardCount > 0 && gActiveIndex < gCardCount)
                              ? cardAccent(gCards[gActiveIndex])
                              : kColAmber;
    float head = fmodf(t * 1.9f, 1.0f) * (float)(kLedCount + 4) - 2.0f;
    for (int i = 0; i < kLedCount; ++i) {
      float d = fabsf((float)i - head);
      float f = 0.13f;
      uint32_t col = base;
      if (d < 2.2f) {
        f = 0.90f - d * 0.32f;
        col = mixRgb(base, kColWhite, 0.35f * (1.0f - d / 2.2f));
      }
      px[i] = scaleRgb(col, f);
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

// --- Full-screen news reader ----------------------------------------------

bool readerIsSpace(char ch) {
  return ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t';
}

int wrapReaderText(const char* text, char out[][kReaderLineChars + 2], int start) {
  int n = start;
  const int len = (int)strlen(text);
  const int avail = M5.Display.width() - 2 * kReaderMarginX;
  M5.Display.setFont(&fonts::Font2);
  int i = 0;
  while (i < len && n < kReaderMaxLines) {
    while (i < len && readerIsSpace(text[i])) i++;
    if (i >= len) break;
    char* line = out[n];
    int l = 0;
    while (i < len) {
      while (i < len && readerIsSpace(text[i])) i++;
      if (i >= len) break;
      const int wstart = i;
      while (i < len && !readerIsSpace(text[i])) i++;
      const int wlen = i - wstart;
      if (wlen == 0) break;

      char wbuf[kReaderLineChars + 1];
      int wn = (wlen < kReaderLineChars) ? wlen : kReaderLineChars;
      for (int k = 0; k < wn; ++k) {
        const char ch = text[wstart + k];
        wbuf[k] = (ch >= 32 && ch < 127) ? ch : ' ';
      }
      wbuf[wn] = '\0';

      const int extra = (l > 0) ? 1 : 0;
      if (l + extra >= kReaderLineChars) {
        i = wstart;
        break;
      }
      if (l + extra + wn > kReaderLineChars) wn = kReaderLineChars - l - extra;

      char cand[kReaderLineChars + 2];
      int cl = 0;
      if (l > 0) {
        memcpy(cand, line, (size_t)l);
        cl = l;
        cand[cl++] = ' ';
      }
      memcpy(cand + cl, wbuf, (size_t)wn);
      cl += wn;
      cand[cl] = '\0';

      if (M5.Display.textWidth(cand) <= avail) {
        memcpy(line, cand, (size_t)cl + 1);
        l = cl;
        if (wn < wlen) {
          // Mot plus long que la place restante : on coupe et on reprend au caractere suivant.
          i = wstart + wn;
          break;
        }
      } else if (l == 0) {
        // Mot seul plus large que la ligne : on garde le maximum de caracteres qui tient.
        int fit = wn;
        while (fit > 1) {
          cand[fit] = '\0';
          if (M5.Display.textWidth(cand) <= avail) break;
          fit--;
        }
        memcpy(line, wbuf, (size_t)fit);
        l = fit;
        line[l] = '\0';
        i = wstart + fit;
        break;
      } else {
        // Le mot ne tient pas sur la ligne courante : il passera a la suivante.
        i = wstart;
        break;
      }
    }
    line[l] = '\0';
    if (l > 0) n++;
  }
  return n - start;
}

const Card* activeCard() {
  if (gCardCount <= 0 || gActiveIndex < 0 || gActiveIndex >= gCardCount) return nullptr;
  return &gCards[gActiveIndex];
}

int activeNewsCount() {
  const Card* c = activeCard();
  if (c == nullptr || strcmp(c->kind, "news") != 0) return 0;
  const int slot = gCardNewsSlot[gActiveIndex];
  if (slot < 0 || slot >= kMaxNewsCards) return 0;
  return (int)gNewsCounts[slot];
}

void buildReaderContent() {
  const Card* c = activeCard();
  if (c == nullptr) return;
  const int slot = gCardNewsSlot[gActiveIndex];
  if (slot < 0 || slot >= kMaxNewsCards || gReaderItem >= gNewsCounts[slot]) return;
  const NewsItem& item = gNewsItems[slot][gReaderItem];

  gReaderTitleLines = 0;
  gReaderTotalLines = 0;
  int n = wrapReaderText(item.title, gReaderLines, 0);
  gReaderTitleLines = (uint8_t)n;
  if (n > 0 && n < kReaderMaxLines) {
    const char* body = item.body;
    if (body[0] == '\0') body = "Pas de resume disponible pour cet article.";
    const int added = wrapReaderText(body, gReaderLines, n);
    n += added;
  }
  gReaderTotalLines = (uint8_t)n;

  uint16_t y = 0;
  for (int i = 0; i < n; ++i) {
    gReaderLineY[i] = y;
    y += kReaderLineH;
    if (i + 1 == (int)gReaderTitleLines) y += 7;  // gap between title and body
  }
  gReaderContentH = y;
  gReaderMaxScroll = (y > kReaderViewH) ? (uint16_t)(y - kReaderViewH) : 0;
}

void openReader(uint8_t item) {
  const int count = activeNewsCount();
  if (count <= 0 || item >= count) return;
  gReaderItem = item;
  gNewsSel = item;
  buildReaderContent();
  gReaderScroll = 0.0f;
  gReaderStartMs = millis();
  gLastReaderDrawMs = 0;
  gReaderOpen = true;
  gDirty = true;
}

void readerChange(int delta) {
  const int count = activeNewsCount();
  if (count <= 1) return;
  int next = (int)gReaderItem + delta;
  if (next < 0) next = count - 1;
  if (next >= count) next = 0;
  openReader((uint8_t)next);
}

void drawReader(uint32_t now) {
  const Card* c = activeCard();
  if (c == nullptr) return;
  LovyanGFX& d = gCanvasReady ? (LovyanGFX&)gCanvas : (LovyanGFX&)M5.Display;
  const int W = M5.Display.width();
  const int H = M5.Display.height();
  const uint32_t accent = cardAccent(*c);
  const uint32_t accent2 = mixRgb(accent, kColViolet, 0.55f);
  const uint16_t bg = rgb565(0x05070D);
  const uint16_t panel = rgb565(0x0B1220);
  const uint16_t accentC = rgb565(accent);
  const uint16_t textC = rgb565(kColText);
  const uint16_t mutedC = rgb565(kColMuted);

  const uint32_t elapsed = now - gReaderStartMs;
  float scroll = (float)elapsed * kReaderScrollPxPerMs;
  if (scroll > (float)gReaderMaxScroll) scroll = (float)gReaderMaxScroll;
  if (scroll < 0.0f) scroll = 0.0f;
  gReaderScroll = scroll;

  d.startWrite();
  d.fillScreen(bg);

  // Header: feed name + article index.
  d.fillRect(0, 0, W, 26, panel);
  d.setFont(&fonts::Font0);
  d.setTextSize(1);
  d.setTextDatum(top_left);
  d.setTextColor(accentC, panel);
  d.setClipRect(8, 0, W - 92, 26);
  d.drawString(c->title, 10, 9);
  d.clearClipRect();
  char idx[16];
  snprintf(idx, sizeof(idx), "%d/%d", (int)gReaderItem + 1, activeNewsCount());
  d.setTextDatum(top_right);
  d.setTextColor(rgb565(kColText), panel);
  d.drawString(idx, W - 10, 9);
  d.setTextDatum(top_left);
  d.drawFastHLine(0, 25, W, accentC);

  // Content window background + twinkling starfield.
  d.fillRect(0, 26, W, kReaderViewY + kReaderViewH - 26, bg);
  for (int i = 0; i < 36; ++i) {
    uint32_t h = (uint32_t)i * 2654435761u + 0x9E3779B9u;
    const int sx = (int)(h % (uint32_t)W);
    const int sy = kReaderViewY + (int)((h >> 9) % (uint32_t)kReaderViewH);
    const float phase = (float)now * 0.0032f + (float)i * 1.73f;
    const float tw = 0.5f + 0.5f * sinf(phase);
    uint32_t col = mixRgb(kColBlue, kColWhite, (float)((h >> 5) & 0xFF) / 255.0f * 0.45f);
    col = mixRgb(bg, col, 0.12f + 0.34f * tw);
    const uint16_t px = rgb565(col);
    d.drawPixel(sx, sy, px);
    if ((i % 5) == 0 && tw > 0.6f) {
      d.drawPixel(sx + 1, sy, px);
      d.drawPixel(sx, sy + 1, px);
    }
  }

  // Smoothly scrolling title (accent) and body (white).
  d.setClipRect(0, kReaderViewY, W, kReaderViewH);
  d.setFont(&fonts::Font2);
  d.setTextDatum(top_left);
  for (int i = 0; i < (int)gReaderTotalLines; ++i) {
    const int y = kReaderViewY + (int)gReaderLineY[i] - (int)scroll;
    if (y + kReaderLineH < kReaderViewY || y > kReaderViewY + kReaderViewH) continue;
    d.setTextColor((i < (int)gReaderTitleLines) ? accentC : textC, bg);
    d.drawString(gReaderLines[i], kReaderMarginX, y);
  }
  d.clearClipRect();

  // Bottom demoscene strip: reading progress, copper bars, hint.
  d.fillRect(0, kReaderViewY + kReaderViewH, W, H - (kReaderViewY + kReaderViewH), panel);
  const int progY = kReaderViewY + kReaderViewH;
  d.drawFastHLine(0, progY, W, rgb565(kColLine));
  float progress = (gReaderMaxScroll > 0) ? (gReaderScroll / (float)gReaderMaxScroll) : 1.0f;
  if (progress < 0.0f) progress = 0.0f;
  if (progress > 1.0f) progress = 1.0f;
  const int progW = (int)(progress * (float)W + 0.5f);
  if (progW > 0) d.fillRect(0, progY, progW, 2, accentC);

  const float t = (float)now * 0.001f;
  const int barTop = progY + 5;
  for (int b = 0; b < 5; ++b) {
    const float phase = t * (1.7f + 0.23f * (float)b) + (float)b * 0.63f;
    uint32_t col = mixRgb(accent, accent2, 0.5f + 0.5f * sinf(phase * 0.8f));
    col = mixRgb(col, kColBlue, 0.30f + 0.30f * sinf(phase * 0.45f + 1.0f));
    const uint16_t colC = rgb565(col);
    const int baseY = barTop + b * 3;
    for (int x = 0; x < W; x += 8) {
      const float xf = (float)x * 0.028f;
      const float wave = sinf(xf * 1.9f + t * 2.6f + (float)b * 0.7f) * 2.4f +
                         sinf(xf * 0.8f - t * 1.5f + (float)b) * 1.3f;
      const int y = baseY + (int)(wave + (wave >= 0.0f ? 0.5f : -0.5f));
      d.fillRect(x, y, 8, 2, colC);
    }
  }

  d.setFont(&fonts::Font0);
  d.setTextDatum(top_left);
  d.setTextColor(mutedC, panel);
  d.drawString("A/B article   C retour", 10, H - 12);
  d.setTextDatum(top_right);
  d.setTextColor(rgb565(kColDim), panel);
  d.drawString("C hold dismiss", W - 10, H - 12);
  d.setTextDatum(top_left);
  d.endWrite();
  if (gCanvasReady) gCanvas.pushSprite(&M5.Display, 0, 0);
}

void showCard(int index) {
  if (gCardCount <= 0) {
    gOnAvatar = true;
    return;
  }
  if (index < 0) index = 0;
  if (index >= gCardCount) index = gCardCount - 1;
  if (index != gActiveIndex) {
    gNewsSel = 0;
    gReaderOpen = false;
  }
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

bool bootPortalRequested() {
  M5.update();
  if (!M5.BtnC.isPressed()) return false;
  const uint32_t start = millis();
  while ((uint32_t)(millis() - start) < 1600u) {
    M5.update();
    if (!M5.BtnC.isPressed()) return false;
    delay(10);
  }
  return true;
}

void handleButtons() {
  const uint32_t now = millis();

  // A+B held together toggles between USB and WiFi (MiSTer-style) mode.
  const bool both = M5.BtnA.isPressed() && M5.BtnB.isPressed();
  if (both) {
    if (!gComboDone) {
      if (gComboStartMs == 0) gComboStartMs = now;
      else if ((uint32_t)(now - gComboStartMs) >= 1100u) {
        gComboDone = true;
        gSuppressInputsUntilMs = now + 200u;
        toggleTransportMode(now);
        return;
      }
    } else {
      gSuppressInputsUntilMs = now + 200u;
    }
    return;
  }
  if ((int32_t)(now - gSuppressInputsUntilMs) < 0) return;
  gComboStartMs = 0;
  gComboDone = false;

  const int itemCount = gReaderOpen ? 0 : activeNewsCount();

  if (M5.BtnA.wasHold()) {
    toggleBacklight();
  } else if (M5.BtnA.wasClicked()) {
    if (gReaderOpen) {
      readerChange(-1);
    } else if (!gOnAvatar && itemCount > 0) {
      if (gNewsSel > 0) {
        gNewsSel--;
        gLastNavMs = now;
        gDirty = true;
      } else {
        prevPage();
      }
    } else {
      prevPage();
    }
  }

  if (M5.BtnB.wasHold()) {
    cycleBrightness();
  } else if (M5.BtnB.wasClicked()) {
    if (gReaderOpen) {
      readerChange(1);
    } else if (!gOnAvatar && itemCount > 0) {
      if ((int)gNewsSel < itemCount - 1) {
        gNewsSel++;
        gLastNavMs = now;
        gDirty = true;
      } else {
        nextPage();
      }
    } else {
      nextPage();
    }
  }

  if (M5.BtnC.wasHold()) {
    if (gReaderOpen) {
      gReaderOpen = false;
      gNewsSel = gReaderItem;
      gLastNavMs = now;
    }
    sendUserAction("dismiss", now);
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
    gDirty = true;
  } else if (M5.BtnC.wasClicked()) {
    if (gReaderOpen) {
      gReaderOpen = false;
      gNewsSel = gReaderItem;
      gLastNavMs = now;
      gDirty = true;
    } else if (!gOnAvatar && itemCount > 0) {
      openReader(gNewsSel);
    } else {
      sendUserAction("refresh", now);
      if (gOnAvatar) {
        gRefreshPending = true;
        gRefreshPendingMs = now;
        enqueueBubble("Je rafraichis...", MOOD_NEUTRAL, 3000, now, true);
      }
    }
  }
}

}  // namespace

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  const bool forcePortal = bootPortalRequested();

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

  loadWifiConfig();
  if (forcePortal || (gModeWifi && !gWifiConfigured)) {
    if (!gWifiConfigured && !forcePortal) gModeWifi = true;
    startPortal();
  } else if (gModeWifi) {
    startWifiSta();
  } else {
    gWifiMode = false;  // plain USB companion mode
  }

  gLastHelloMs = millis();
  gLastNavMs = millis();
  gOnAvatar = true;
  gDirty = true;
  sendHello();
}

void loop() {
  if (gHttpState != 0 && Serial.available() > 0) abortHttp();
  M5.update();
  pollSerial();
  handleButtons();

  uint32_t now = millis();
  serviceWifi(now);
  if (gPortalActive) {
    servicePortal(now);
    updateLeds(now);
    delay(5);
    return;
  }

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
  if (!gOnAvatar && !gReaderOpen && (uint32_t)(now - gLastNavMs) >= kCardViewTimeoutMs) {
    gOnAvatar = true;
    gDirty = true;
  }

  serviceBubbles(now);

  const bool splash = gWifiMode && !gWifiConnected && !gHostSeen;
  if (splash) {
    if (gDirty || (uint32_t)(now - gLastSplashDrawMs) >= 350) {
      drawWifiSplash(now);
      gLastSplashDrawMs = now;
      gDirty = false;
    }
  } else if (gReaderOpen) {
    if (gDirty || (uint32_t)(now - gLastReaderDrawMs) >= kReaderFrameMs) {
      drawReader(now);
      gLastReaderDrawMs = now;
      gDirty = false;
    }
  } else if (gOnAvatar) {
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
