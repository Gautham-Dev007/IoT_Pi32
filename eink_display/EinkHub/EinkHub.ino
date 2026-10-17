/*
  EinkHub 2.4 — big, simple status pages on the CY8CKIT-028-EPD e-ink shield,
  fed by the Raspberry Pi hub over USB serial (the Nucleo's ST-LINK port).
  Everything is driven by the blue USER button; nothing else to wire.

  Board: NUCLEO-U575ZI-Q (STM32duino)   Library: Adafruit GFX (+ Adafruit BusIO)

  Blue USER button
    On the pages:  tap = next page, double-tap = previous page, hold = menu
    In a list:     tap = next item, hold = choose, double-tap = back
  (hold = keep it pressed until the screen reacts, about 0.7 s)

  Refreshing: every change of screen (another page, opening or closing the menu,
  About...) is a full refresh, so each screen starts clean. Changes within the same
  screen (new readings, moving the highlight in the menu) use quick partial
  refreshes, with a full one once enough has changed.

  Serial protocol (115200 baud, one command per line, Pi -> board, each answered OK):
    HELLO                                   start of a batch
    PAGE|n|title|value|unit|line1|line2     page n (0..MAX_PAGES-1)
    TREND|n|lo|hi|span|points               chart for page n (send after its PAGE):
                                            one char per point, '0'+v with v 0..63
                                            scaled between lo and hi, '~' = no data
    COUNT|n                                 number of pages in use
    INFO|line1|line2|line3                  text for the About screen
    CFG|key|value                           apply a saved setting (cycle, invert)
    KIND|n|node/home/hub                    how page n is drawn (2.4; default node)
    TAG|n|chip+sensor|detail                node page: pill and the text after it
    BANNER|n|text|right                     node page: alert banner under the header
    ROW|n|r|name|sub|temp|hum|flags         home page row r (0..3); flags: o = online, a = alert
    FOOT|n|text                             home page: line at the bottom
    KV|n|r|key|value                        hub page row r (0..5): 0-3 beside the value, 4-5 below
    VER                                     board answers "VER EinkHub <version>" then OK
    END                                     batch done -> board redraws
  Board -> Pi:  OK, ERR <reason>, BOOT EinkHub <version>,
                REFRESH <full|partial> <ms> <page>, BUTTON <page>,
                REQ refresh (menu: refresh from hub), SET <key> <value> (a setting changed)
*/

#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include "mtb_e2271cs021_pervasive_hardware_driver.h"

#define FW_VERSION "2.4"

#ifndef USER_BTN
#define USER_BTN PC13
#endif

// ---------------------------------------------------------------- settings
static const uint8_t  MAX_PAGES            = 8;
static const uint32_t OFFLINE_AFTER_MS     = 120000;  // no data this long -> "waiting" screen
static const uint32_t LONG_PRESS_MS        = 700;     // hold
static const uint32_t DOUBLE_TAP_MS        = 380;     // second tap within this = double-tap
static const uint32_t BATCH_TIMEOUT_MS     = 3000;
static const uint32_t MENU_TIMEOUT_MS      = 45000;   // menu closes itself after this long untouched
static const uint8_t  TREND_MAX            = 96;
static const uint8_t  TREND_GAP            = 0xFF;

// ---------------------------------------------------------------- refresh policy
// A new screen is always a full refresh. Within one screen, partial refreshes are
// used and the changed area is added up ("ghosting"); a full one follows once:
static const float    FULL_IF_CHANGED      = 0.55f;  // one change this big (share of the screen)
static const float    DEBT_BACKGROUND      = 0.35f;  // new readings / data updates
static const float    DEBT_INTERACTIVE     = 1.20f;  // moving the menu highlight
static const uint8_t  MAX_PARTIALS         = 30;     // never more partials than this in a row

// ---------------------------------------------------------------- display
#define EPD_W 264
#define EPD_H 176
#define FRAME_BYTES ((EPD_W * EPD_H) / 8)
#define WHITE 1
#define BLACK 0

static const mtb_e2271cs021_pins_t PINS = {
  /* spi_cs */ D10, /* reset */ D2, /* busy */ D3, /* discharge */ D5,
  /* enable */ D4,  /* border */ D6, /* io_enable */ D7,
};

GFXcanvas1 canvas(EPD_W, EPD_H);
static uint8_t shownFrame[FRAME_BYTES];
static uint8_t outFrame[FRAME_BYTES];       // what is sent (inverted copy when "invert" is on)

// ---------------------------------------------------------------- page data
struct PageData {
  char title[20];
  char value[20];
  char unit[10];
  char line1[32];
  char line2[32];
  bool    hasTrend;
  uint8_t trendN;
  uint8_t trend[TREND_MAX];
  char    lo[10], hi[10], span[8];
  // 2.4 layouts
  uint8_t kind;                   // K_NODE, K_HOME, K_HUB
  char    tag[20], tag2[30];      // node: "ESP8266 DHT11", "today 26.0 - 29.0 C"
  char    banner[30], bannerR[10];
  struct Row { char name[14], sub[22], val[8], hum[6]; uint8_t flags; } rows[4];
  uint8_t rowN;
  struct Kv { char k[16], v[18]; } kv[6];
  uint8_t kvN;
  char    foot[44];
};
enum : uint8_t { K_NODE = 0, K_HOME = 1, K_HUB = 2 };
PageData pages[MAX_PAGES];
uint8_t  pageCount = 0;
uint8_t  page = 0;
uint32_t lastDataAt = 0;
bool     everGotData = false;
bool     offlineShown = false;
uint8_t  partialsSinceFull = 0;
float    ghostDebt = 0;            // changed area since the last full refresh, in screens
bool     wantFull = false;         // next redraw must be full (invert, clean screen)
int16_t  shownScreen = -1;         // which screen is on the panel (see screenId)

// ---------------------------------------------------------------- settings kept by the Pi
struct Settings { uint16_t cycle; bool invert; };
Settings cfg = {0, false};
static const uint16_t CYCLES[] = {0, 30, 60, 300};
char info[3][40] = {"", "", ""};

// ---------------------------------------------------------------- UI state
enum Mode : uint8_t { M_PAGES, M_MENU, M_PAGELIST, M_ABOUT };
enum Item : uint8_t { MI_PAGES, MI_CYCLE, MI_REFRESH, MI_INVERT, MI_CLEAN, MI_ABOUT, MI_CLOSE, MI_N };
Mode     mode = M_PAGES;
uint8_t  menuSel = 0, menuTop = 0, listSel = 0, listTop = 0;
uint32_t lastInputAt = 0, lastPageTurnAt = 0;
char     toast[32] = "";
uint32_t toastUntil = 0;

enum Ev : uint8_t { EV_NONE, EV_TAP, EV_DOUBLE, EV_HOLD };

// ================================================================ panel
static void buildOut() {
  const uint8_t* src = canvas.getBuffer();
  for (uint32_t i = 0; i < FRAME_BYTES; i++) outFrame[i] = cfg.invert ? (uint8_t)~src[i] : src[i];
}

static float changedShare() {          // share of pixels that differ from what is on the panel
  uint32_t n = 0;
  for (uint32_t i = 0; i < FRAME_BYTES; i++) n += __builtin_popcount((uint8_t)(outFrame[i] ^ shownFrame[i]));
  return (float)n / (EPD_W * EPD_H);
}

static bool pushOut(bool full) {
  uint32_t t0 = millis();
  digitalWrite(LED_BUILTIN, HIGH);
  pv_eink_status_t s = Pv_EINK_HardwarePowerOn();
  if (s != PV_EINK_RES_OK) {
    Pv_EINK_HardwarePowerOff();
    digitalWrite(LED_BUILTIN, LOW);
    Serial.print("ERR eink power-on status "); Serial.println((int)s);
    return false;
  }
  if (full) {
    Pv_EINK_FullStageHandler(shownFrame, PV_EINK_STAGE1);
    Pv_EINK_FullStageHandler(shownFrame, PV_EINK_STAGE2);
    Pv_EINK_FullStageHandler(outFrame,   PV_EINK_STAGE3);
    Pv_EINK_FullStageHandler(outFrame,   PV_EINK_STAGE4);
  } else {
    Pv_EINK_PartialStageHandler(shownFrame, outFrame);
  }
  Pv_EINK_HardwarePowerOff();
  memcpy(shownFrame, outFrame, FRAME_BYTES);
  digitalWrite(LED_BUILTIN, LOW);

  Serial.print("REFRESH "); Serial.print(full ? "full " : "partial ");
  Serial.print(millis() - t0); Serial.print(" "); Serial.println(page);
  return true;
}

static void clearToWhite() {
  if (Pv_EINK_HardwarePowerOn() != PV_EINK_RES_OK) { Pv_EINK_HardwarePowerOff(); return; }
  Pv_EINK_FullStageHandler(PV_EINK_WHITE_FRAME_ADDRESS, PV_EINK_STAGE4);
  Pv_EINK_FullStageHandler(PV_EINK_WHITE_FRAME_ADDRESS, PV_EINK_STAGE4);
  Pv_EINK_HardwarePowerOff();
  memset(shownFrame, 0xFF, FRAME_BYTES);
}

// ================================================================ text helpers
static int16_t textW(const char* s, const GFXfont* f) {
  int16_t x1, y1; uint16_t w, h;
  canvas.setFont(f); canvas.setTextSize(1);
  canvas.getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  return (int16_t)w;
}

static void textAt(int16_t x, int16_t baseline, const char* s, const GFXfont* f, uint16_t c) {
  canvas.setFont(f); canvas.setTextSize(1); canvas.setTextColor(c);
  canvas.setCursor(x, baseline); canvas.print(s);
}

static const GFXfont* fitFont(const char* s, int16_t maxW, const GFXfont* const* fonts, uint8_t n) {
  for (uint8_t i = 0; i < n; i++) if (textW(s, fonts[i]) <= maxW) return fonts[i];
  return fonts[n - 1];
}

static void centered(int16_t baseline, const char* s, const GFXfont* f, uint16_t c) {
  textAt((EPD_W - textW(s, f)) / 2, baseline, s, f, c);
}

static void tiny(int16_t x, int16_t y, const char* s, uint16_t c) {   // built-in 6x8 font, y = top
  canvas.setFont(NULL); canvas.setTextSize(1); canvas.setTextColor(c);
  canvas.setCursor(x, y); canvas.print(s);
}

// ================================================================ screens
static const GFXfont* const BIG[]   = {&FreeSansBold24pt7b, &FreeSansBold18pt7b, &FreeSansBold12pt7b};
static const GFXfont* const SMALL[] = {&FreeSansBold12pt7b, &FreeSansBold9pt7b};

static void drawHeaderBar(const char* title, const char* right) {
  canvas.fillRect(0, 0, EPD_W, 30, BLACK);
  int16_t rw = right && right[0] ? textW(right, &FreeSansBold12pt7b) : 0;
  if (rw) textAt(EPD_W - 8 - rw, 22, right, &FreeSansBold12pt7b, WHITE);
  const GFXfont* tf = fitFont(title, EPD_W - 26 - rw, SMALL, 2);
  textAt(8, 22, title, tf, WHITE);
}

static void drawTrendPage(const PageData& p) {
  const GFXfont* vf = fitFont(p.value, 128, BIG, 3);
  textAt(6, 74, p.value, vf, BLACK);
  int16_t vw = textW(p.value, vf);
  if (p.unit[0]) textAt(6 + vw + 4, 74, p.unit, &FreeSansBold12pt7b, BLACK);

  const int16_t rx = 150, rw = EPD_W - rx - 4;
  if (p.line1[0]) textAt(rx, 52, p.line1, fitFont(p.line1, rw, SMALL, 2), BLACK);
  if (p.line2[0]) textAt(rx, 76, p.line2, fitFont(p.line2, rw, SMALL, 2), BLACK);

  const int16_t X0 = 4, X1 = 214, Y0 = 92, Y1 = 170;
  canvas.drawFastHLine(X0, Y1, X1 - X0 + 1, BLACK);
  for (int16_t x = X0; x <= X1; x += 4) canvas.drawPixel(x, Y0, BLACK);
  for (int16_t x = X0; x <= X1; x += 4) canvas.drawPixel(x, (Y0 + Y1) / 2, BLACK);
  textAt(EPD_W - 4 - textW(p.hi, &FreeSansBold9pt7b), Y0 + 12, p.hi, &FreeSansBold9pt7b, BLACK);
  textAt(EPD_W - 4 - textW(p.lo, &FreeSansBold9pt7b), Y1, p.lo, &FreeSansBold9pt7b, BLACK);
  tiny(EPD_W - 4 - 6 * strlen(p.span), (Y0 + Y1) / 2 - 3, p.span, BLACK);

  if (p.trendN < 2) return;
  int16_t px = 0, py = 0; bool havePrev = false;
  for (uint8_t i = 0; i < p.trendN; i++) {
    int16_t x = X0 + (int32_t)(X1 - X0) * i / (p.trendN - 1);
    if (p.trend[i] == TREND_GAP) { havePrev = false; continue; }
    int16_t y = Y1 - 2 - (int32_t)(Y1 - Y0 - 4) * p.trend[i] / 63;
    if (havePrev) {
      for (int16_t xx = px; xx <= x; xx++) {
        int16_t yl = (x == px) ? y : py + (int32_t)(y - py) * (xx - px) / (x - px);
        for (int16_t yy = yl + 3; yy < Y1; yy++)
          if (((xx + yy) % 4) == 0 && (yy & 1) == 0) canvas.drawPixel(xx, yy, BLACK);
      }
      for (int8_t t = -1; t <= 1; t++) canvas.drawLine(px, py + t, x, y + t, BLACK);
    }
    px = x; py = y; havePrev = true;
  }
  if (havePrev) canvas.fillCircle(px, py, 4, BLACK);
}

// ---------------------------------------------------------------- 2.4 layouts
static void humRH(int16_t xr, int16_t baseline, const char* h, const GFXfont* f) {   // "61" + "%RH", right-aligned at xr
  int16_t sw = textW("%RH", &FreeSansBold9pt7b);
  textAt(xr - sw, baseline, "%RH", &FreeSansBold9pt7b, BLACK);
  textAt(xr - sw - 2 - textW(h, f), baseline, h, f, BLACK);
}

static void degC(int16_t x, int16_t top, uint16_t c) {   // small superscript "C" after a big number
  canvas.setFont(NULL); canvas.setTextSize(1); canvas.setTextColor(c); canvas.setCursor(x, top); canvas.print("C");
}

static void trendChart(const PageData& p, int16_t Y0, int16_t Y1) {
  const int16_t X0 = 4, X1 = 214;
  canvas.drawFastHLine(X0, Y1, X1 - X0 + 1, BLACK);
  for (int16_t x = X0; x <= X1; x += 4) { canvas.drawPixel(x, Y0, BLACK); canvas.drawPixel(x, (Y0 + Y1) / 2, BLACK); }
  textAt(EPD_W - 4 - textW(p.hi, &FreeSansBold9pt7b), Y0 + 12, p.hi, &FreeSansBold9pt7b, BLACK);
  textAt(EPD_W - 4 - textW(p.lo, &FreeSansBold9pt7b), Y1, p.lo, &FreeSansBold9pt7b, BLACK);
  tiny(EPD_W - 4 - 6 * strlen(p.span), (Y0 + Y1) / 2 - 3, p.span, BLACK);
  if (p.trendN < 2) return;
  int16_t px = 0, py = 0; bool havePrev = false;
  for (uint8_t i = 0; i < p.trendN; i++) {
    int16_t x = X0 + (int32_t)(X1 - X0) * i / (p.trendN - 1);
    if (p.trend[i] == TREND_GAP) { havePrev = false; continue; }
    int16_t y = Y1 - 2 - (int32_t)(Y1 - Y0 - 4) * p.trend[i] / 63;
    if (havePrev) {
      for (int16_t xx = px; xx <= x; xx++) {
        int16_t yl = (x == px) ? y : py + (int32_t)(y - py) * (xx - px) / (x - px);
        for (int16_t yy = yl + 3; yy < Y1; yy++)
          if (((xx + yy) % 4) == 0 && (yy & 1) == 0) canvas.drawPixel(xx, yy, BLACK);
      }
      for (int8_t t = -1; t <= 0; t++) canvas.drawLine(px, py + t, x, y + t, BLACK);
    }
    px = x; py = y; havePrev = true;
  }
  if (havePrev) canvas.fillCircle(px, py, 3, BLACK);
}

// Node: big temperature, humidity in %RH, chip/sensor pill, optional alert banner, 24 h trend
static void drawNode24(const PageData& p, const char* pos) {
  drawHeaderBar(p.title, pos);
  int16_t top = 28;
  if (p.banner[0]) {
    canvas.fillRect(0, 29, EPD_W, 18, BLACK);
    int16_t rw = p.bannerR[0] ? textW(p.bannerR, &FreeSansBold9pt7b) : 0;
    textAt(6, 43, p.banner, fitFont(p.banner, EPD_W - 18 - rw, SMALL + 1, 1), WHITE);
    if (rw) textAt(EPD_W - 6 - rw, 43, p.bannerR, &FreeSansBold9pt7b, WHITE);
    top = 46;
  }
  const GFXfont* vf = fitFont(p.value, 150, BIG, 3);
  textAt(6, top + 42, p.value, vf, BLACK);
  if (p.unit[0]) degC(6 + textW(p.value, vf) + 3, top + 10, BLACK);
  if (p.line1[0]) humRH(EPD_W - 6, top + 34, p.line1, &FreeSansBold18pt7b);
  int16_t y = top + 50;
  if (p.tag[0]) {
    int16_t w = 6 * strlen(p.tag) + 10;
    canvas.fillRoundRect(6, y, w, 13, 6, BLACK);
    tiny(11, y + 3, p.tag, WHITE);
    if (p.tag2[0]) tiny(6 + w + 6, y + 3, p.tag2, BLACK);
  }
  if (p.hasTrend) trendChart(p, y + 20, EPD_H - 8);
  else {
    if (p.line2[0]) centered(EPD_H - 22, p.line2, fitFont(p.line2, EPD_W - 12, SMALL, 2), BLACK);
  }
}

// Home: every node on one screen
static void drawHome(const PageData& p, const char* pos) {
  drawHeaderBar(p.title, p.value[0] ? p.value : pos);
  int16_t y = 31;
  for (uint8_t i = 0; i < p.rowN && i < 4; i++) {
    const PageData::Row& r = p.rows[i];
    bool alert = r.flags & 2, on = r.flags & 1;
    uint16_t fg = alert ? WHITE : BLACK;
    int16_t h = p.rowN <= 2 ? 38 : p.rowN == 3 ? 30 : 24;
    if (alert) canvas.fillRoundRect(2, y, EPD_W - 4, h - 2, 4, BLACK);
    int16_t cy = y + (h - 2) / 2;
    if (on) canvas.fillCircle(10, cy, 4, fg); else { canvas.drawCircle(10, cy, 4, fg); canvas.drawCircle(10, cy, 3, fg); }
    const GFXfont* tf = h >= 30 ? &FreeSansBold18pt7b : &FreeSansBold12pt7b;
    int16_t humX = EPD_W - 6, humW = r.hum[0] ? textW(r.hum, &FreeSansBold12pt7b) + 2 + 6 * 3 : 0;
    int16_t tRight = humX - humW - 14;
    int16_t tW = textW(r.val, tf);
    int16_t nameMax = tRight - tW - 26;
    if (h >= 30 && r.sub[0]) {
      textAt(20, y + h / 2 + 1, r.name, fitFont(r.name, nameMax, SMALL, 2), fg);
      tiny(21, y + h / 2 + 5, r.sub, fg);
    } else textAt(20, cy + 6, r.name, fitFont(r.name, nameMax, SMALL, 2), fg);
    textAt(tRight - tW, cy + (h >= 30 ? 12 : 8), r.val, tf, fg);
    if (r.val[0] && strcmp(r.val, "--")) degC(tRight + 2, cy - (h >= 30 ? 12 : 8), fg);
    if (r.hum[0]) {
      tiny(humX - 18, cy + (h >= 30 ? 5 : 2), "%RH", fg);
      textAt(humX - 20 - textW(r.hum, &FreeSansBold12pt7b), cy + (h >= 30 ? 10 : 7), r.hum, &FreeSansBold12pt7b, fg);
    }
    y += h;
  }
  if (p.kvN) {
    canvas.drawFastHLine(8, y + 2, EPD_W - 16, BLACK);
    int16_t ky = y + 18;
    for (uint8_t i = 0; i < p.kvN && i < 2 && ky < EPD_H - 14; i++, ky += 18) {
      textAt(8, ky, p.kv[i].k, &FreeSansBold9pt7b, BLACK);
      textAt(EPD_W - 8 - textW(p.kv[i].v, &FreeSansBold9pt7b), ky, p.kv[i].v, &FreeSansBold9pt7b, BLACK);
    }
  }
  canvas.drawFastHLine(0, EPD_H - 12, EPD_W, BLACK);
  tiny(4, EPD_H - 9, p.foot[0] ? p.foot : "all normal", BLACK);
  tiny(EPD_W - 4 - 6 * strlen(pos), EPD_H - 9, pos, BLACK);
}

// Hub: CPU temperature big, four values beside it, two below
static void drawHub(const PageData& p, const char* pos) {
  drawHeaderBar(p.title, pos);
  const GFXfont* vf = fitFont(p.value, 130, BIG, 3);
  textAt(6, 74, p.value, vf, BLACK);
  if (p.unit[0]) degC(6 + textW(p.value, vf) + 3, 42, BLACK);
  if (p.line1[0]) tiny(8, 82, p.line1, BLACK);
  int16_t y = 48;
  for (uint8_t i = 0; i < p.kvN && i < 4; i++, y += 18) {
    textAt(146, y, p.kv[i].k, &FreeSansBold9pt7b, BLACK);
    textAt(EPD_W - 8 - textW(p.kv[i].v, &FreeSansBold9pt7b), y, p.kv[i].v, &FreeSansBold9pt7b, BLACK);
  }
  if (p.kvN > 4) {
    canvas.drawFastHLine(8, 124, EPD_W - 16, BLACK);
    y = 144;
    for (uint8_t i = 4; i < p.kvN && i < 6; i++, y += 20) {
      textAt(8, y, p.kv[i].k, &FreeSansBold9pt7b, BLACK);
      textAt(EPD_W - 8 - textW(p.kv[i].v, &FreeSansBold9pt7b), y, p.kv[i].v, &FreeSansBold9pt7b, BLACK);
    }
  }
}

void drawPage(const PageData& p, uint8_t idx, uint8_t count) {
  char pos[8];
  snprintf(pos, sizeof pos, "%u/%u", (unsigned)(idx + 1), (unsigned)count);
  if (p.kind == K_HOME) { drawHome(p, pos); return; }
  if (p.kind == K_HUB) { drawHub(p, pos); return; }
  if (p.tag[0] || p.banner[0]) { drawNode24(p, pos); return; }
  drawHeaderBar(p.title, pos);
  if (p.hasTrend) { drawTrendPage(p); return; }

  const int16_t gap = 6;
  int16_t unitW = p.unit[0] ? textW(p.unit, &FreeSansBold12pt7b) + gap : 0;
  const GFXfont* vf = fitFont(p.value, EPD_W - 12 - unitW, BIG, 3);
  int16_t valW = textW(p.value, vf);
  int16_t x = (EPD_W - valW - unitW) / 2;
  textAt(x, 92, p.value, vf, BLACK);
  if (p.unit[0]) textAt(x + valW + gap, 92, p.unit, &FreeSansBold12pt7b, BLACK);

  canvas.drawFastHLine(10, 108, EPD_W - 20, BLACK);
  if (p.line1[0]) centered(134, p.line1, fitFont(p.line1, EPD_W - 12, SMALL, 2), BLACK);
  if (p.line2[0]) centered(162, p.line2, fitFont(p.line2, EPD_W - 12, SMALL, 2), BLACK);
}

void drawWaiting() {
  drawHeaderBar("IoT Hub", "");
  centered(84, everGotData ? "Pi offline" : "Waiting for Pi", &FreeSansBold18pt7b, BLACK);
  canvas.drawFastHLine(10, 108, EPD_W - 20, BLACK);
  centered(134, "USB: ST-LINK port", &FreeSansBold9pt7b, BLACK);
  centered(158, "hold blue button: menu", &FreeSansBold9pt7b, BLACK);
}

// ---------------------------------------------------------------- lists (menu, page list)
static const int16_t ROW_H = 22, LIST_Y = 33, LIST_ROWS = 6;

static void drawRow(uint8_t slot, const char* left, const char* right, bool selected) {
  int16_t y = LIST_Y + slot * ROW_H;
  uint16_t fg = selected ? WHITE : BLACK;
  if (selected) canvas.fillRoundRect(3, y, EPD_W - 6, ROW_H - 1, 4, BLACK);
  int16_t rw = right && right[0] ? textW(right, &FreeSansBold9pt7b) : 0;
  textAt(10, y + 16, left, &FreeSansBold9pt7b, fg);
  if (rw) textAt(EPD_W - 12 - rw, y + 16, right, &FreeSansBold9pt7b, fg);
}

static void drawFooter(const char* hint) {
  canvas.drawFastHLine(0, EPD_H - 11, EPD_W, BLACK);
  const char* msg = (toast[0] && millis() < toastUntil) ? toast : hint;
  tiny((EPD_W - 6 * (int16_t)strlen(msg)) / 2, EPD_H - 9, msg, BLACK);
}

static void scrollTo(uint8_t sel, uint8_t& top, uint8_t n) {
  if (sel < top) top = sel;
  if (sel >= top + LIST_ROWS) top = sel - LIST_ROWS + 1;
  if (top + LIST_ROWS > n) top = n > LIST_ROWS ? n - LIST_ROWS : 0;
}

static void itemText(uint8_t i, const char*& left, char* right, size_t rn) {
  right[0] = 0;
  switch (i) {
    case MI_PAGES:   left = "Go to page"; snprintf(right, rn, "%u/%u", (unsigned)(pageCount ? page + 1 : 0), (unsigned)pageCount); break;
    case MI_CYCLE:   left = "Auto-cycle";
                     if (!cfg.cycle) snprintf(right, rn, "Off");
                     else if (cfg.cycle < 60) snprintf(right, rn, "%u s", cfg.cycle);
                     else snprintf(right, rn, "%u min", cfg.cycle / 60);
                     break;
    case MI_REFRESH: left = "Refresh from hub"; break;
    case MI_INVERT:  left = "Invert colours"; snprintf(right, rn, cfg.invert ? "On" : "Off"); break;
    case MI_CLEAN:   left = "Clean screen"; break;
    case MI_ABOUT:   left = "About"; break;
    default:         left = "Close"; break;
  }
}

void drawMenu() {
  char pos[8];
  snprintf(pos, sizeof pos, "%u/%u", (unsigned)(menuSel + 1), (unsigned)MI_N);
  drawHeaderBar("Menu", pos);
  scrollTo(menuSel, menuTop, MI_N);
  char right[16];
  for (uint8_t s = 0; s < LIST_ROWS && menuTop + s < MI_N; s++) {
    const char* left; itemText(menuTop + s, left, right, sizeof right);
    drawRow(s, left, right, menuTop + s == menuSel);
  }
  drawFooter("tap: next   hold: choose   2x tap: back");
}

void drawPageList() {
  char pos[8];
  snprintf(pos, sizeof pos, "%u/%u", (unsigned)(pageCount ? listSel + 1 : 0), (unsigned)pageCount);
  drawHeaderBar("Go to page", pos);
  if (!pageCount) { centered(100, "No pages yet", &FreeSansBold12pt7b, BLACK); drawFooter("left back"); return; }
  scrollTo(listSel, listTop, pageCount);
  char num[6];
  for (uint8_t s = 0; s < LIST_ROWS && listTop + s < pageCount; s++) {
    uint8_t i = listTop + s;
    snprintf(num, sizeof num, "%u", (unsigned)(i + 1));
    drawRow(s, pages[i].title, num, i == listSel);
  }
  drawFooter("tap: next   hold: open   2x tap: back");
}

void drawAbout() {
  drawHeaderBar("About", "v" FW_VERSION);
  char l[48];
  int16_t y = 52;
  snprintf(l, sizeof l, "Firmware EinkHub %s", FW_VERSION);
  textAt(8, y, l, &FreeSansBold9pt7b, BLACK); y += 20;
  for (uint8_t i = 0; i < 3; i++) if (info[i][0]) { textAt(8, y, info[i], fitFont(info[i], EPD_W - 16, SMALL + 1, 1), BLACK); y += 20; }
  uint32_t up = millis() / 60000;
  snprintf(l, sizeof l, "Board up %luh %02lum", (unsigned long)(up / 60), (unsigned long)(up % 60));
  if (y < EPD_H - 16) textAt(8, y, l, &FreeSansBold9pt7b, BLACK);
  drawFooter("tap or hold: back");
}

static void drawCurrent() {
  canvas.fillScreen(WHITE);
  canvas.setTextWrap(false);
  bool online = pageCount > 0 && (millis() - lastDataAt) < OFFLINE_AFTER_MS;
  if (mode == M_MENU) drawMenu();
  else if (mode == M_PAGELIST) drawPageList();
  else if (mode == M_ABOUT) drawAbout();
  else if (online) { if (page >= pageCount) page = 0; drawPage(pages[page], page, pageCount); }
  else drawWaiting();
}

// Which screen is showing: each page, the waiting screen and each menu screen
// count as different screens; a highlight moving inside a list does not.
static int16_t screenId() {
  bool online = pageCount > 0 && (millis() - lastDataAt) < OFFLINE_AFTER_MS;
  if (mode == M_MENU) return 100;
  if (mode == M_PAGELIST) return 101;
  if (mode == M_ABOUT) return 102;
  return online ? page : 99;
}

// Draw the current state and put it on the panel:
//   a different screen than last time -> full refresh
//   same screen -> partial, unless enough has changed since the last full one
//   force -> always full (boot, clean screen)
// Nothing is sent if the screen would not change.
void show(bool force, bool interactive = false) {
  drawCurrent();
  buildOut();
  int16_t id = screenId();
  float c = changedShare();
  bool full = force || wantFull || id != shownScreen;
  if (!full && c == 0) return;
  if (!full) {
    float limit = interactive ? DEBT_INTERACTIVE : DEBT_BACKGROUND;
    full = c >= FULL_IF_CHANGED || ghostDebt + c > limit || partialsSinceFull >= MAX_PARTIALS;
  }
  if (!pushOut(full)) return;
  wantFull = false;
  shownScreen = id;
  if (full) { ghostDebt = 0; partialsSinceFull = 0; }
  else { ghostDebt += c; partialsSinceFull++; }
}

// ================================================================ blue button
// The interrupt notes presses and releases; buttonPoll() turns them into
// tap / double-tap / hold. A hold fires while still pressed, so the screen
// reacts without letting go.
volatile uint32_t btnDownAt = 0, btnLastEdge = 0;
volatile uint8_t  btnReleases = 0;        // short presses finished since last poll
volatile bool     btnHoldUsed = false;    // this press already fired a hold
bool btnPressedLevel = HIGH;
uint32_t tapAt = 0;                       // a single tap waiting to see if a second follows

void buttonISR() {
  uint32_t now = millis();
  if (now - btnLastEdge < 25) return;      // contact bounce
  btnLastEdge = now;
  if (digitalRead(USER_BTN) == btnPressedLevel) {
    btnDownAt = now; btnHoldUsed = false;
  } else if (btnDownAt) {
    if (!btnHoldUsed) btnReleases++;
    btnDownAt = 0;
  }
}

static Ev buttonPoll() {
  uint32_t now = millis();
  noInterrupts();
  uint32_t down = btnDownAt; uint8_t rel = btnReleases; btnReleases = 0;
  if (down && !btnHoldUsed && now - down >= LONG_PRESS_MS) { btnHoldUsed = true; interrupts(); tapAt = 0; return EV_HOLD; }
  interrupts();
  if (rel >= 2 || (rel == 1 && tapAt)) { tapAt = 0; return EV_DOUBLE; }
  if (rel == 1) { tapAt = now ? now : 1; return EV_NONE; }
  if (tapAt && !down && now - tapAt >= DOUBLE_TAP_MS) { tapAt = 0; return EV_TAP; }
  return EV_NONE;
}

// ================================================================ actions
static void sendSetting(const char* k, int v) { Serial.print("SET "); Serial.print(k); Serial.print(" "); Serial.println(v); }

static void say(const char* msg) {
  strncpy(toast, msg, sizeof toast - 1); toast[sizeof toast - 1] = 0;
  toastUntil = millis() + 6000;
}

static void turnPage(int d) {
  if (!pageCount) return;
  page = (page + pageCount + d) % pageCount;
  lastPageTurnAt = millis();
  Serial.print("BUTTON "); Serial.println(page);
}

static void chooseItem(int dir) {        // dir: +1 = next value
  switch (menuSel) {
    case MI_PAGES:   mode = M_PAGELIST; listSel = page; listTop = 0; break;
    case MI_CYCLE: {
      uint8_t i = 0; while (i < 4 && CYCLES[i] != cfg.cycle) i++;
      i = (i + (dir > 0 ? 1 : 3)) % 4;
      cfg.cycle = CYCLES[i]; lastPageTurnAt = millis(); sendSetting("cycle", cfg.cycle); break;
    }
    case MI_REFRESH: Serial.println("REQ refresh"); say("Asked the Pi for fresh data"); break;
    case MI_INVERT:  cfg.invert = !cfg.invert; sendSetting("invert", cfg.invert); wantFull = true; break;
    case MI_CLEAN:   clearToWhite(); mode = M_PAGES; wantFull = true; break;
    case MI_ABOUT:   mode = M_ABOUT; break;
    default:         mode = M_PAGES; break;
  }
}

static void handle(Ev e) {
  lastInputAt = millis();
  switch (mode) {
    case M_PAGES:
      if (e == EV_TAP) turnPage(+1);
      else if (e == EV_DOUBLE) turnPage(-1);
      else if (e == EV_HOLD) { mode = M_MENU; menuSel = 0; menuTop = 0; }
      return;
    case M_MENU:
      if (e == EV_TAP) menuSel = (menuSel + 1) % MI_N;
      else if (e == EV_HOLD) chooseItem(+1);
      else if (e == EV_DOUBLE) mode = M_PAGES;
      return;
    case M_PAGELIST:
      if (!pageCount) { mode = M_MENU; return; }
      if (e == EV_TAP) listSel = (listSel + 1) % pageCount;
      else if (e == EV_HOLD) { page = listSel; lastPageTurnAt = millis(); mode = M_PAGES; Serial.print("BUTTON "); Serial.println(page); }
      else if (e == EV_DOUBLE) mode = M_MENU;
      return;
    case M_ABOUT:
      mode = M_MENU;
      return;
  }
}

// ================================================================ serial protocol
static char    lineBuf[192];
static uint8_t lineLen = 0;
static bool    inBatch = false;
static uint32_t batchStart = 0;
static PageData staging[MAX_PAGES];
static uint8_t  stagingCount = 0;
static bool     stagingCountSet = false;

static void copyField(char* dst, size_t n, const char* src) {
  size_t i = 0;
  for (; src && src[i] && i < n - 1; i++) dst[i] = (src[i] >= 32 && src[i] < 127) ? src[i] : '?';
  dst[i] = 0;
}

static uint8_t splitFields(char* s, char** f, uint8_t maxF) {
  uint8_t n = 0;
  f[n++] = s;
  for (char* p = s; *p && n < maxF; p++)
    if (*p == '|') { *p = 0; f[n++] = p + 1; }
  return n;
}

static void handleLine(char* s) {
  if (!strcmp(s, "HELLO")) {
    inBatch = true; batchStart = millis();
    memcpy(staging, pages, sizeof pages);
    stagingCount = pageCount; stagingCountSet = false;
    Serial.println("OK");
    return;
  }
  if (!strcmp(s, "VER")) {
    Serial.println("VER EinkHub " FW_VERSION);
    Serial.println("OK");
    return;
  }
  if (!strcmp(s, "END")) {
    if (!inBatch) { Serial.println("ERR no batch"); return; }
    inBatch = false;
    memcpy(pages, staging, sizeof pages);
    if (stagingCountSet) pageCount = stagingCount;
    if (page >= pageCount) page = 0;
    lastDataAt = millis();
    bool cameOnline = !everGotData || offlineShown;
    everGotData = true;
    offlineShown = false;
    Serial.println("OK");
    show(cameOnline);
    return;
  }
  char* f[9];
  uint8_t n = splitFields(s, f, 9);
  if (!strcmp(f[0], "PAGE") && n >= 4) {
    int i = atoi(f[1]);
    if (i < 0 || i >= MAX_PAGES) { Serial.println("ERR page index"); return; }
    PageData& p = inBatch ? staging[i] : pages[i];
    copyField(p.title, sizeof p.title, f[2]);
    copyField(p.value, sizeof p.value, f[3]);
    copyField(p.unit,  sizeof p.unit,  n > 4 ? f[4] : "");
    copyField(p.line1, sizeof p.line1, n > 5 ? f[5] : "");
    copyField(p.line2, sizeof p.line2, n > 6 ? f[6] : "");
    p.hasTrend = false;
    p.trendN = 0;
    p.kind = K_NODE; p.tag[0] = p.tag2[0] = p.banner[0] = p.bannerR[0] = p.foot[0] = 0; p.rowN = p.kvN = 0;
    if (inBatch && !stagingCountSet && i >= stagingCount) stagingCount = i + 1;
    Serial.println("OK");
    return;
  }
  if (!strcmp(f[0], "TREND") && n >= 6) {
    int i = atoi(f[1]);
    if (i < 0 || i >= MAX_PAGES) { Serial.println("ERR page index"); return; }
    PageData& p = inBatch ? staging[i] : pages[i];
    copyField(p.lo, sizeof p.lo, f[2]);
    copyField(p.hi, sizeof p.hi, f[3]);
    copyField(p.span, sizeof p.span, f[4]);
    uint8_t k = 0;
    for (const char* c = f[5]; *c && k < TREND_MAX; c++, k++)
      p.trend[k] = (*c == '~') ? TREND_GAP : (uint8_t)constrain(*c - '0', 0, 63);
    p.trendN = k;
    p.hasTrend = true;
    Serial.println("OK");
    return;
  }
  // 2.4 page details (send after the page's PAGE line)
  if (n >= 2 && (!strcmp(f[0], "KIND") || !strcmp(f[0], "TAG") || !strcmp(f[0], "BANNER") ||
                 !strcmp(f[0], "ROW") || !strcmp(f[0], "FOOT") || !strcmp(f[0], "KV"))) {
    int i = atoi(f[1]);
    if (i < 0 || i >= MAX_PAGES) { Serial.println("ERR page index"); return; }
    PageData& p = inBatch ? staging[i] : pages[i];
    const char* a = n > 2 ? f[2] : "";
    const char* b = n > 3 ? f[3] : "";
    if (!strcmp(f[0], "KIND")) p.kind = !strcmp(a, "home") ? K_HOME : !strcmp(a, "hub") ? K_HUB : K_NODE;
    else if (!strcmp(f[0], "TAG")) { copyField(p.tag, sizeof p.tag, a); copyField(p.tag2, sizeof p.tag2, b); }
    else if (!strcmp(f[0], "BANNER")) { copyField(p.banner, sizeof p.banner, a); copyField(p.bannerR, sizeof p.bannerR, b); }
    else if (!strcmp(f[0], "FOOT")) copyField(p.foot, sizeof p.foot, a);
    else if (!strcmp(f[0], "ROW")) {
      int r = atoi(a);
      if (r < 0 || r >= 4 || n < 8) { Serial.println("ERR row"); return; }
      PageData::Row& w = p.rows[r];
      copyField(w.name, sizeof w.name, f[3]); copyField(w.sub, sizeof w.sub, f[4]);
      copyField(w.val, sizeof w.val, f[5]); copyField(w.hum, sizeof w.hum, f[6]);
      w.flags = (strchr(f[7], 'o') ? 1 : 0) | (strchr(f[7], 'a') ? 2 : 0);
      if (r + 1 > p.rowN) p.rowN = r + 1;
    } else {   // KV
      int r = atoi(a);
      if (r < 0 || r >= 6 || n < 5) { Serial.println("ERR row"); return; }
      copyField(p.kv[r].k, sizeof p.kv[r].k, f[3]); copyField(p.kv[r].v, sizeof p.kv[r].v, f[4]);
      if (r + 1 > p.kvN) p.kvN = r + 1;
    }
    Serial.println("OK");
    return;
  }
  if (!strcmp(f[0], "COUNT") && n >= 2) {
    int c = atoi(f[1]);
    if (c < 1 || c > MAX_PAGES) { Serial.println("ERR count"); return; }
    if (inBatch) { stagingCount = c; stagingCountSet = true; } else pageCount = c;
    Serial.println("OK");
    return;
  }
  if (!strcmp(f[0], "INFO")) {
    for (uint8_t i = 0; i < 3; i++) copyField(info[i], sizeof info[i], (uint8_t)(i + 1) < n ? f[i + 1] : "");
    Serial.println("OK");
    return;
  }
  if (!strcmp(f[0], "CFG") && n >= 3) {
    int v = atoi(f[2]);
    if (!strcmp(f[1], "cycle"))  { cfg.cycle = (v == 30 || v == 60 || v == 300) ? v : 0; }
    else if (!strcmp(f[1], "invert")) { bool nv = v != 0; if (nv != cfg.invert) wantFull = true; cfg.invert = nv; }
    else if (!strcmp(f[1], "rotate") || !strcmp(f[1], "tilt")) { }   // old settings: ignored
    else { Serial.println("ERR setting"); return; }
    Serial.println("OK");
    return;
  }
  Serial.println("ERR unknown");
}

static void pollSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      lineBuf[lineLen] = 0;
      if (lineLen) handleLine(lineBuf);
      lineLen = 0;
    } else if (lineLen < sizeof lineBuf - 1) {
      lineBuf[lineLen++] = c;
    }
  }
}

// ================================================================ setup / loop
void setup() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);

  pinMode(USER_BTN, INPUT);
  btnPressedLevel = (digitalRead(USER_BTN) == HIGH) ? LOW : HIGH;   // idle level = released
  attachInterrupt(digitalPinToInterrupt(USER_BTN), buttonISR, CHANGE);


  pinMode(PINS.spi_cs, OUTPUT);    pinMode(PINS.reset, OUTPUT);
  pinMode(PINS.discharge, OUTPUT); pinMode(PINS.enable, OUTPUT);
  pinMode(PINS.border, OUTPUT);    pinMode(PINS.io_enable, OUTPUT);
  pinMode(PINS.busy, INPUT);
  SPI.begin();
  Pv_EINK_Init(&PINS);
  Pv_EINK_SetTempFactor(20);

  clearToWhite();
  show(true);
  Serial.println("BOOT EinkHub " FW_VERSION);
}

void loop() {
  pollSerial();

  // a batch that never finished (Pi script killed mid-send) is dropped
  if (inBatch && millis() - batchStart > BATCH_TIMEOUT_MS) inBatch = false;
  if (inBatch) return;                        // the Pi is waiting on OKs: no redraws now

  Ev e = buttonPoll();
  if (e != EV_NONE) {
    handle(e);
    show(false, true);
    return;
  }

  uint32_t now = millis();
  if (mode != M_PAGES && now - lastInputAt > MENU_TIMEOUT_MS) { mode = M_PAGES; show(false); return; }
  if (toast[0] && now >= toastUntil) { toast[0] = 0; if (mode != M_PAGES) show(false, true); }
  if (mode == M_PAGES && cfg.cycle && pageCount > 1 && now - lastPageTurnAt >= (uint32_t)cfg.cycle * 1000) {
    page = (page + 1) % pageCount; lastPageTurnAt = now; show(false); return;
  }

  if (everGotData && !offlineShown && now - lastDataAt >= OFFLINE_AFTER_MS) {
    offlineShown = true;
    show(true);
  }
}
