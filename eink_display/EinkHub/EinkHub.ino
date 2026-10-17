#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include "mtb_e2271cs021_pervasive_hardware_driver.h"

#define FW_VERSION "2.1"

#ifndef USER_BTN
#define USER_BTN PC13
#endif

static const uint8_t  MAX_PAGES            = 8;
static const uint8_t  FULL_EVERY_N_PARTIAL = 10;
static const uint32_t OFFLINE_AFTER_MS     = 120000;
static const uint32_t LONG_PRESS_MS        = 700;
static const uint32_t BATCH_TIMEOUT_MS     = 3000;
static const uint32_t MENU_TIMEOUT_MS      = 45000;
static const uint8_t  TREND_MAX            = 96;
static const uint8_t  TREND_GAP            = 0xFF;

#ifndef JOY_ENABLED
#define JOY_ENABLED 1
#endif
static const uint32_t JOY_X_PIN  = PB1;
static const uint32_t JOY_Y_PIN  = PA1;
static const uint32_t JOY_SW_PIN = PG8;
static const int      JOY_ON     = 1100;
static const int      JOY_OFF    = 500;
static const uint32_t JOY_REPEAT_FIRST_MS = 550, JOY_REPEAT_MS = 260;

#define EPD_W 264
#define EPD_H 176
#define FRAME_BYTES ((EPD_W * EPD_H) / 8)
#define WHITE 1
#define BLACK 0

static const mtb_e2271cs021_pins_t PINS = {
   D10,  D2,  D3,  D5,
   D4,   D6,  D7,
};

GFXcanvas1 canvas(EPD_W, EPD_H);
static uint8_t shownFrame[FRAME_BYTES];
static uint8_t outFrame[FRAME_BYTES];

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
};
PageData pages[MAX_PAGES];
uint8_t  pageCount = 0;
uint8_t  page = 0;
uint32_t lastDataAt = 0;
bool     everGotData = false;
bool     offlineShown = false;
uint8_t  partialsSinceFull = 0;
uint32_t pageHash = 0;

struct Settings { uint16_t cycle; bool invert; uint8_t rotate; };
Settings cfg = {0, false, 0};
static const uint16_t CYCLES[] = {0, 30, 60, 300};
char info[3][40] = {"", "", ""};

enum Mode : uint8_t { M_PAGES, M_MENU, M_PAGELIST, M_ABOUT };
enum Item : uint8_t { MI_PAGES, MI_CYCLE, MI_REFRESH, MI_INVERT, MI_ROTATE, MI_CLEAN, MI_ABOUT, MI_CLOSE, MI_N };
Mode     mode = M_PAGES;
uint8_t  menuSel = 0, menuTop = 0, listSel = 0, listTop = 0;
uint32_t lastInputAt = 0, lastPageTurnAt = 0;
char     toast[32] = "";
uint32_t toastUntil = 0;

enum Ev : uint8_t { EV_NONE, EV_UP, EV_DOWN, EV_LEFT, EV_RIGHT, EV_PRESS, EV_HOLD };

static bool pushFrame(bool full) {
  uint32_t t0 = millis();
  digitalWrite(LED_BUILTIN, HIGH);
  pv_eink_status_t s = Pv_EINK_HardwarePowerOn();
  if (s != PV_EINK_RES_OK) {
    Pv_EINK_HardwarePowerOff();
    digitalWrite(LED_BUILTIN, LOW);
    Serial.print("ERR eink power-on status "); Serial.println((int)s);
    return false;
  }
  const uint8_t* src = canvas.getBuffer();
  for (uint32_t i = 0; i < FRAME_BYTES; i++) outFrame[i] = cfg.invert ? (uint8_t)~src[i] : src[i];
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
  partialsSinceFull = full ? 0 : partialsSinceFull + 1;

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

static void tiny(int16_t x, int16_t y, const char* s, uint16_t c) {
  canvas.setFont(NULL); canvas.setTextSize(1); canvas.setTextColor(c);
  canvas.setCursor(x, y); canvas.print(s);
}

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

void drawPage(const PageData& p, uint8_t idx, uint8_t count) {
  char pos[8];
  snprintf(pos, sizeof pos, "%u/%u", (unsigned)(idx + 1), (unsigned)count);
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
  centered(158, "joystick press: menu", &FreeSansBold9pt7b, BLACK);
}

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
    case MI_ROTATE:  left = "Rotate joystick"; snprintf(right, rn, "%u deg", (unsigned)cfg.rotate * 90); break;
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
  drawFooter("up/down move   press choose   left back");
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
  drawFooter("up/down move   press open   left back");
}

void drawAbout() {
  drawHeaderBar("About", "v" FW_VERSION);
  char l[48];
  int16_t y = 52;
  snprintf(l, sizeof l, "Firmware EinkHub %s", FW_VERSION);
  textAt(8, y, l, &FreeSansBold9pt7b, BLACK); y += 20;
  extern bool joyPresent;
  snprintf(l, sizeof l, "Joystick: %s", joyPresent ? "connected" : "not found");
  textAt(8, y, l, &FreeSansBold9pt7b, BLACK); y += 20;
  for (uint8_t i = 0; i < 3; i++) if (info[i][0]) { textAt(8, y, info[i], fitFont(info[i], EPD_W - 16, SMALL + 1, 1), BLACK); y += 20; }
  uint32_t up = millis() / 60000;
  snprintf(l, sizeof l, "Board up %luh %02lum", (unsigned long)(up / 60), (unsigned long)(up % 60));
  if (y < EPD_H - 16) textAt(8, y, l, &FreeSansBold9pt7b, BLACK);
  drawFooter("left or press to go back");
}

static uint32_t hashScreen() {
  uint32_t h = 2166136261u ^ (cfg.invert ? 0x55u : 0u);
  const uint8_t* b = canvas.getBuffer();
  for (uint32_t i = 0; i < FRAME_BYTES; i++) { h ^= b[i]; h *= 16777619u; }
  return h;
}

void show(bool full) {
  canvas.fillScreen(WHITE);
  canvas.setTextWrap(false);
  bool online = pageCount > 0 && (millis() - lastDataAt) < OFFLINE_AFTER_MS;
  if (mode == M_MENU) drawMenu();
  else if (mode == M_PAGELIST) drawPageList();
  else if (mode == M_ABOUT) drawAbout();
  else if (online) { if (page >= pageCount) page = 0; drawPage(pages[page], page, pageCount); }
  else drawWaiting();
  uint32_t h = hashScreen();
  if (!full && h == pageHash) return;
  if (partialsSinceFull >= FULL_EVERY_N_PARTIAL) full = true;
  if (pushFrame(full)) pageHash = h;
}

volatile uint32_t btnDownAt = 0, btnLastEdge = 0;
volatile uint8_t  btnEvent = 0;
bool btnPressedLevel = HIGH;

void buttonISR() {
  uint32_t now = millis();
  if (now - btnLastEdge < 25) return;
  btnLastEdge = now;
  if (digitalRead(USER_BTN) == btnPressedLevel) {
    btnDownAt = now;
  } else if (btnDownAt) {
    uint32_t held = now - btnDownAt;
    btnDownAt = 0;
    btnEvent = (held >= LONG_PRESS_MS) ? 2 : 1;
  }
}

bool     joyPresent = false;
int      joyCx = 2048, joyCy = 2048;
Ev       joyHeld = EV_NONE;
uint32_t joyHeldSince = 0, joyLastRepeat = 0, joyLastProbe = 0;
bool     swDown = false, swLongSent = false;
uint32_t swEdgeAt = 0, swDownAt = 0;

static bool joyProbe() {
#if JOY_ENABLED
  long sx = 0, sy = 0; int mnx = 4095, mxx = 0, mny = 4095, mxy = 0;
  for (int i = 0; i < 24; i++) {
    int x = analogRead(JOY_X_PIN), y = analogRead(JOY_Y_PIN);
    sx += x; sy += y;
    mnx = min(mnx, x); mxx = max(mxx, x); mny = min(mny, y); mxy = max(mxy, y);
    delayMicroseconds(300);
  }
  int cx = sx / 24, cy = sy / 24;
  bool ok = (mxx - mnx) < 220 && (mxy - mny) < 220 && cx > 900 && cx < 3200 && cy > 900 && cy < 3200;
  if (ok) { joyCx = cx; joyCy = cy; }
  return ok;
#else
  return false;
#endif
}

static Ev rotateDir(Ev d) {
  static const Ev order[4] = {EV_UP, EV_RIGHT, EV_DOWN, EV_LEFT};
  for (uint8_t i = 0; i < 4; i++) if (order[i] == d) return order[(i + cfg.rotate) % 4];
  return d;
}

static Ev joyPoll() {
#if JOY_ENABLED
  uint32_t now = millis();
  if (!joyPresent) {
    if (now - joyLastProbe > 4000) {
      joyLastProbe = now;
      if (joyProbe()) { joyPresent = true; Serial.println("JOY connected"); }
    }
    if (!joyPresent) return EV_NONE;
  }
  bool down = digitalRead(JOY_SW_PIN) == LOW;
  if (down != swDown && now - swEdgeAt > 30) {
    swEdgeAt = now; swDown = down;
    if (down) { swDownAt = now; swLongSent = false; }
    else if (!swLongSent) return EV_PRESS;
  }
  if (swDown && !swLongSent && now - swDownAt >= LONG_PRESS_MS) { swLongSent = true; return EV_HOLD; }

  int x = analogRead(JOY_X_PIN) - joyCx, y = analogRead(JOY_Y_PIN) - joyCy;
  int ax = abs(x), ay = abs(y);
  Ev d = EV_NONE;
  if (joyHeld == EV_NONE) {
    if (max(ax, ay) > JOY_ON) d = (ax > ay) ? (x < 0 ? EV_LEFT : EV_RIGHT) : (y < 0 ? EV_UP : EV_DOWN);
  } else if (ax < JOY_OFF && ay < JOY_OFF) {
    joyHeld = EV_NONE;
    return EV_NONE;
  } else {
    if (now - joyHeldSince >= JOY_REPEAT_FIRST_MS && now - joyLastRepeat >= JOY_REPEAT_MS) { joyLastRepeat = now; return rotateDir(joyHeld); }
    return EV_NONE;
  }
  if (d != EV_NONE) { joyHeld = d; joyHeldSince = joyLastRepeat = now; return rotateDir(d); }
#endif
  return EV_NONE;
}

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

static void chooseItem(int dir) {
  switch (menuSel) {
    case MI_PAGES:   mode = M_PAGELIST; listSel = page; listTop = 0; break;
    case MI_CYCLE: {
      uint8_t i = 0; while (i < 4 && CYCLES[i] != cfg.cycle) i++;
      i = (i + (dir > 0 ? 1 : 3)) % 4;
      cfg.cycle = CYCLES[i]; lastPageTurnAt = millis(); sendSetting("cycle", cfg.cycle); break;
    }
    case MI_REFRESH: Serial.println("REQ refresh"); say("Asked the Pi for fresh data"); break;
    case MI_INVERT:  cfg.invert = !cfg.invert; sendSetting("invert", cfg.invert); partialsSinceFull = FULL_EVERY_N_PARTIAL; break;
    case MI_ROTATE:  cfg.rotate = (cfg.rotate + (dir > 0 ? 1 : 3)) % 4; sendSetting("rotate", cfg.rotate); break;
    case MI_CLEAN:   clearToWhite(); mode = M_PAGES; partialsSinceFull = FULL_EVERY_N_PARTIAL; break;
    case MI_ABOUT:   mode = M_ABOUT; break;
    default:         mode = M_PAGES; break;
  }
}

static bool handle(Ev e) {
  lastInputAt = millis();
  switch (mode) {
    case M_PAGES:
      if (e == EV_LEFT || e == EV_UP)    turnPage(-1);
      else if (e == EV_RIGHT || e == EV_DOWN) turnPage(+1);
      else if (e == EV_PRESS) { mode = M_MENU; menuSel = 0; menuTop = 0; }
      else if (e == EV_HOLD) return true;
      return false;
    case M_MENU:
      if (e == EV_UP)    menuSel = (menuSel + MI_N - 1) % MI_N;
      else if (e == EV_DOWN) menuSel = (menuSel + 1) % MI_N;
      else if (e == EV_RIGHT || e == EV_PRESS) chooseItem(+1);
      else if (e == EV_LEFT) { if (menuSel == MI_CYCLE || menuSel == MI_ROTATE) chooseItem(-1); else mode = M_PAGES; }
      else if (e == EV_HOLD) mode = M_PAGES;
      return mode == M_PAGES && menuSel == MI_CLEAN;
    case M_PAGELIST:
      if (!pageCount) { mode = M_MENU; return false; }
      if (e == EV_UP)    listSel = (listSel + pageCount - 1) % pageCount;
      else if (e == EV_DOWN) listSel = (listSel + 1) % pageCount;
      else if (e == EV_RIGHT || e == EV_PRESS) { page = listSel; lastPageTurnAt = millis(); mode = M_PAGES; Serial.print("BUTTON "); Serial.println(page); }
      else if (e == EV_LEFT) mode = M_MENU;
      else if (e == EV_HOLD) mode = M_PAGES;
      return false;
    case M_ABOUT:
      if (e == EV_LEFT || e == EV_PRESS || e == EV_HOLD) mode = (e == EV_HOLD) ? M_PAGES : M_MENU;
      return false;
  }
  return false;
}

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
    Serial.print("VER EinkHub " FW_VERSION " joy="); Serial.println(joyPresent ? 1 : 0);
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
  char* f[8];
  uint8_t n = splitFields(s, f, 8);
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
    else if (!strcmp(f[1], "invert")) { bool nv = v != 0; if (nv != cfg.invert) partialsSinceFull = FULL_EVERY_N_PARTIAL; cfg.invert = nv; }
    else if (!strcmp(f[1], "rotate")) { cfg.rotate = (uint8_t)(v & 3); }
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

void setup() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);

  pinMode(USER_BTN, INPUT);
  btnPressedLevel = (digitalRead(USER_BTN) == HIGH) ? LOW : HIGH;
  attachInterrupt(digitalPinToInterrupt(USER_BTN), buttonISR, CHANGE);

#if JOY_ENABLED
  analogReadResolution(12);
  pinMode(JOY_SW_PIN, INPUT_PULLUP);
  joyPresent = joyProbe();
  joyLastProbe = millis();
#endif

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
  Serial.println(joyPresent ? "JOY connected" : "JOY not found");
}

void loop() {
  pollSerial();

  if (inBatch && millis() - batchStart > BATCH_TIMEOUT_MS) inBatch = false;
  if (inBatch) return;

  Ev e = joyPoll();
  uint8_t b = btnEvent;
  if (b) {
    btnEvent = 0;
    if (b == 2) e = EV_HOLD;
    else e = (mode == M_PAGES) ? EV_RIGHT : (mode == M_ABOUT ? EV_LEFT : EV_DOWN);
  }
  if (e != EV_NONE) {
    bool full = handle(e);
    show(full);
    return;
  }

  uint32_t now = millis();
  if (mode != M_PAGES && now - lastInputAt > MENU_TIMEOUT_MS) { mode = M_PAGES; show(false); return; }
  if (toast[0] && now >= toastUntil) { toast[0] = 0; if (mode != M_PAGES) show(false); }
  if (mode == M_PAGES && cfg.cycle && pageCount > 1 && now - lastPageTurnAt >= (uint32_t)cfg.cycle * 1000) {
    page = (page + 1) % pageCount; lastPageTurnAt = now; show(false); return;
  }

  if (everGotData && !offlineShown && now - lastDataAt >= OFFLINE_AFTER_MS) {
    offlineShown = true;
    show(true);
  }
}
