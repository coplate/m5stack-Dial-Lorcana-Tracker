// Lorcana lore tracker for the M5Stack Dial v1.1 (ESP32-S3)
//
//  - Spin the knob  : change the selected player's lore
//  - Click the knob : switch between ME (bottom half) and OPPONENT (top half)
//  - Hold the knob  : undo the last lore change
//  - Tap the centre pill : open the menu (History, Undo, Restart, Settings, Power off)
//  - Tap a half     : select that player
//
// Rules-friendly by design: the only thing recorded is WHO gained/lost lore, by
// how much, in what order. There are no turn trackers, timers or timestamps.

#include <Arduino.h>
#include <Preferences.h>
#include <vector>
#include "M5Dial.h"

// ---------------------------------------------------------------- config ----
#ifndef BAT_ADC_PIN
#define BAT_ADC_PIN -1          // GPIO wired to the battery divider, -1 = none
#endif
#ifndef BAT_DIVIDER
#define BAT_DIVIDER 2.0f        // battery volts = pin volts * BAT_DIVIDER
#endif

#ifndef BAT_GAUGE_MAX17048
#define BAT_GAUGE_MAX17048 1    // MAX17048 fuel gauge on Port A (I2C 0x36); takes priority over BAT_ADC_PIN
#endif
constexpr uint8_t  MAX17048_ADDR           = 0x36;

constexpr int      HOLD_PIN                = 46;  // Dial v1.1: must be HIGH to stay on battery power
constexpr int      ENCODER_COUNTS_PER_CLICK = 4;  // tune with -DENCODER_DEBUG if one click != one point
constexpr bool     ENCODER_REVERSE         = false;
constexpr int      MAX_LORE                = 99;
constexpr size_t   MAX_HISTORY             = 300;
constexpr int      SCORE_NUDGE             = 4;   // vertical fine-tune for the big score text
constexpr uint8_t  DIM_BRIGHTNESS          = 10;  // 0-255 when dimmed

// Battery thresholds (LiPo volts, rough resting values)
constexpr float    BAT_GREEN_MIN  = 3.80f;
constexpr float    BAT_YELLOW_MIN = 3.55f;

// ------------------------------------------------------------- settings -----
const uint8_t  BRIGHT_PCT[] = {20, 40, 60, 80, 100};
const uint32_t DIM_MS[]     = {15000, 30000, 60000, 120000, 0};  // 0 = never dim
const uint16_t PAUSE_MS[]   = {400, 800, 1200, 2000};            // spin-grouping pause

struct Settings {
  uint8_t bright = 3;   // index into BRIGHT_PCT
  uint8_t dim    = 1;   // index into DIM_MS
  uint8_t pause  = 1;   // index into PAUSE_MS
  bool    sound  = true;
  uint8_t cpc    = ENCODER_COUNTS_PER_CLICK;  // raw encoder counts per detent (tuned on the Encoder test screen)
  uint8_t rot    = 0;   // screen rotation: 0..3 = 0, 90, 180, 270 degrees
} S;

Preferences prefs;

void loadSettings() {
  prefs.begin("lore", true);
  S.bright = prefs.getUChar("br", S.bright);
  S.dim    = prefs.getUChar("dim", S.dim);
  S.pause  = prefs.getUChar("pz", S.pause);
  S.sound  = prefs.getBool("snd", S.sound);
  S.cpc    = prefs.getUChar("cpc", S.cpc);
  S.rot    = prefs.getUChar("rot", S.rot);
  prefs.end();
  if (S.rot > 3) S.rot = 0;
  if (S.cpc < 1 || S.cpc > 16) S.cpc = ENCODER_COUNTS_PER_CLICK;
  if (S.bright >= sizeof(BRIGHT_PCT)) S.bright = 3;
  if (S.dim >= sizeof(DIM_MS) / sizeof(DIM_MS[0])) S.dim = 1;
  if (S.pause >= sizeof(PAUSE_MS) / sizeof(PAUSE_MS[0])) S.pause = 1;
}

void saveSettings() {
  prefs.begin("lore", false);
  prefs.putUChar("br", S.bright);
  prefs.putUChar("dim", S.dim);
  prefs.putUChar("pz", S.pause);
  prefs.putBool("snd", S.sound);
  prefs.putUChar("cpc", S.cpc);
  prefs.putUChar("rot", S.rot);
  prefs.end();
}

// ---------------------------------------------------------------- colors ----
constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
const uint16_t C_BLACK  = 0x0000;
const uint16_t C_WHITE  = 0xFFFF;
const uint16_t C_ME     = rgb(0, 140, 130);
const uint16_t C_OPP    = rgb(210, 100, 20);
const uint16_t C_OFF    = rgb(28, 28, 34);
const uint16_t C_OFFTXT = rgb(110, 110, 125);
const uint16_t C_BTN    = rgb(45, 45, 62);
const uint16_t C_DANGER = rgb(170, 40, 40);
const uint16_t C_GREEN  = rgb(40, 200, 70);
const uint16_t C_YELLOW = rgb(240, 200, 0);
const uint16_t C_RED    = rgb(230, 40, 40);
const uint16_t C_GREY   = rgb(120, 120, 130);

// ------------------------------------------------------------ game state ----
enum Player : uint8_t { ME = 0, OPP = 1 };
enum Screen : uint8_t { SCR_GAME, SCR_MENU, SCR_HISTORY, SCR_SETTINGS, SCR_CONFIRM, SCR_ENCODER };

struct Entry {
  uint8_t player;   // who gained/lost lore
  int16_t delta;    // how much (+/-)
  uint8_t total;    // that player's lore after the change
};

int     score[2]   = {0, 0};
Player  selected   = ME;
std::vector<Entry> history;
int     pending       = 0;      // uncommitted spin total for pendingPlayer
Player  pendingPlayer = ME;
uint32_t lastSpinMs   = 0;

Screen  screen     = SCR_GAME;
int     histScroll = 0;
bool    dirty      = true;

// encoder test screen state
long    encTestRaw    = 0;      // cumulative raw counts since entering / last reset
long    encTestAccum  = 0;      // leftover counts toward the next "point"
int     encTestPoints = 0;      // points the game would have scored with the current counts-per-click
int     encTestLast[6] = {0};   // most recent raw steps, oldest first
int     encTestN      = 0;

M5Canvas canvas;                // full-screen off-screen buffer (no flicker)
long    lastEncPos = 0;
bool    dimmed     = false;
uint32_t lastInput = 0;

// battery
float    batV     = 0;
bool     batValid = false;
uint32_t lastBat  = 0;

// ---------------------------------------------------------------- sound -----
void beep(int freq, int ms) {
  if (S.sound) M5Dial.Speaker.tone(freq, ms);
}

// ----------------------------------------------------------- lore logic -----
void commitPending() {
  if (pending != 0) {
    if (history.size() >= MAX_HISTORY) history.erase(history.begin());
    history.push_back({(uint8_t)pendingPlayer, (int16_t)pending, (uint8_t)score[pendingPlayer]});
  }
  pending = 0;
}

void applyClicks(int clicks) {
  int before = score[selected];
  int after  = constrain(before + clicks, 0, MAX_LORE);
  int applied = after - before;
  if (applied == 0) return;
  score[selected] = after;
  pendingPlayer = selected;
  pending += applied;
  lastSpinMs = millis();
  dirty = true;
}

void switchTo(Player p) {
  commitPending();
  if (selected != p) {
    selected = p;
    beep(p == ME ? 880 : 660, 40);  // different pitch per player
  }
  dirty = true;
}

void undoLast() {
  if (pending != 0) {                    // still-grouping spin: just take it back
    score[pendingPlayer] -= pending;
    pending = 0;
    beep(500, 50);
  } else if (!history.empty()) {
    Entry e = history.back();
    history.pop_back();
    score[e.player] -= e.delta;
    beep(500, 50);
  } else {
    beep(200, 80);                       // nothing to undo
  }
  dirty = true;
}

void restartGame() {
  score[0] = score[1] = 0;
  history.clear();
  pending = 0;
  selected = ME;
  histScroll = 0;
  beep(400, 120);
  dirty = true;
}

// --------------------------------------------------------------- battery ----
void updateBattery() {
#if BAT_GAUGE_MAX17048
  uint32_t nowMs = millis();
  if (lastBat != 0 && nowMs - lastBat < 2000) return;
  lastBat = nowMs;
  uint8_t ver[2], vcell[2];
  bool ok = M5.Ex_I2C.readRegister(MAX17048_ADDR, 0x08, ver, 2, 100000) &&          // VERSION (0x001x)
            ((((ver[0] << 8) | ver[1]) & 0xFFF0) == 0x0010) &&
            M5.Ex_I2C.readRegister(MAX17048_ADDR, 0x02, vcell, 2, 100000);          // VCELL, 78.125 uV/LSB
  if (ok) {
    float v = ((vcell[0] << 8) | vcell[1]) * 78.125e-6f;
    batV = batValid ? (batV * 0.7f + v * 0.3f) : v;
    batValid = true;
  } else {
    batValid = false;                       // gauge missing/unreachable -> grey dot, "--.--V"
  }
  dirty = true;
#elif BAT_ADC_PIN >= 0
  uint32_t now = millis();
  if (lastBat != 0 && now - lastBat < 2000) return;
  lastBat = now;
  uint32_t mv = 0;
  for (int i = 0; i < 16; i++) mv += analogReadMilliVolts(BAT_ADC_PIN);
  float v = (mv / 16.0f) * BAT_DIVIDER / 1000.0f;
  batV = batValid ? (batV * 0.7f + v * 0.3f) : v;
  batValid = true;
  dirty = true;
#endif
}

uint16_t batColor() {
  if (!batValid) return C_GREY;
  if (batV >= BAT_GREEN_MIN) return C_GREEN;
  if (batV >= BAT_YELLOW_MIN) return C_YELLOW;
  return C_RED;
}

// ------------------------------------------------------------ brightness ----
void applyBrightness() {
  M5Dial.Display.setBrightness(dimmed ? DIM_BRIGHTNESS : (BRIGHT_PCT[S.bright] * 255 / 100));
}

void wake() {
  lastInput = millis();
  if (dimmed) {
    dimmed = false;
    applyBrightness();
  }
}

// --------------------------------------------------------------- drawing ----
struct Row { int16_t x, y, w, h; };
// Button lists on the round screen: 5 rows (menu) or 7 rows (settings)
const int ROW_W5[5] = {140, 170, 170, 170, 120};
const int ROW_W7[7] = {120, 170, 170, 170, 170, 170, 120};

Row rowRect(int i, int n) {
  int w   = (n == 7) ? ROW_W7[i] : ROW_W5[i];
  int h   = (n == 7) ? 26 : 34;
  int gap = (n == 7) ? 3 : 6;
  int y0  = 120 - (n * h + (n - 1) * gap) / 2;
  return {(int16_t)(120 - w / 2), (int16_t)(y0 + i * (h + gap)), (int16_t)w, (int16_t)h};
}

int hitRow(int x, int y, int n) {
  for (int i = 0; i < n; i++) {
    Row r = rowRect(i, n);
    int pad = (n == 7) ? 1 : 3;          // vertical slop; keep it under half the row gap
    if (x >= r.x - 5 && x < r.x + r.w + 5 && y >= r.y - pad && y < r.y + r.h + pad) return i;
  }
  return -1;
}

void drawRows(const char* const* labels, int n, int dangerIdx = -1) {
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextSize(1);
  canvas.setTextDatum(middle_center);
  for (int i = 0; i < n; i++) {
    Row r = rowRect(i, n);
    canvas.fillRoundRect(r.x, r.y, r.w, r.h, 10, i == dangerIdx ? C_DANGER : C_BTN);
    canvas.setTextColor(C_WHITE);
    canvas.drawString(labels[i], 120, r.y + r.h / 2);
  }
}

void drawStatusPill() {
  canvas.fillRoundRect(60, 106, 120, 28, 14, C_BLACK);
  canvas.drawRoundRect(60, 106, 120, 28, 14, C_GREY);
  canvas.fillCircle(80, 120, 7, batColor());
  char vb[12];
  if (batValid) snprintf(vb, sizeof(vb), "%.2fV", batV);
  else          snprintf(vb, sizeof(vb), "--.--V");
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextSize(1);
  canvas.setTextColor(C_WHITE);
  canvas.setTextDatum(middle_center);
  canvas.drawString(vb, 122, 120);
  // hamburger icon = "tap for menu"
  for (int i = 0; i < 3; i++) canvas.fillRect(154, 113 + i * 6, 14, 2, C_WHITE);
}

void drawGame() {
  canvas.fillScreen(C_BLACK);
  for (int p = 0; p < 2; p++) {
    bool top = (p == OPP);
    int y0 = top ? 0 : 120;
    bool act = (selected == p);
    canvas.fillRect(0, y0, 240, 120, act ? (p == ME ? C_ME : C_OPP) : C_OFF);
    canvas.setTextColor(act ? C_WHITE : C_OFFTXT);
    canvas.setTextDatum(middle_center);

    canvas.setFont(&fonts::FreeSansBold9pt7b);
    canvas.setTextSize(1);
    canvas.drawString(p == ME ? "ME" : "OPPONENT", 120, top ? 20 : 220);

    char buf[8];
    snprintf(buf, sizeof(buf), "%d", score[p]);
    canvas.setFont(&fonts::FreeSansBold24pt7b);
    canvas.setTextSize(2);
    canvas.drawString(buf, 120, (top ? 66 : 174) + SCORE_NUDGE);
    canvas.setTextSize(1);

    if (act && pending != 0) {      // live total of the spin that is still grouping
      char pb[8];
      snprintf(pb, sizeof(pb), "%+d", pending);
      canvas.setFont(&fonts::FreeSansBold12pt7b);
      canvas.drawString(pb, 182, top ? 42 : 150);
    }
  }
  drawStatusPill();
}

void drawMenu() {
  canvas.fillScreen(C_BLACK);
  static const char* labels[5] = {"History", "Undo", "Restart", "Settings", "Power off"};
  drawRows(labels, 5);
}

void drawSettings() {
  canvas.fillScreen(C_BLACK);
  static char l0[24], l1[24], l2[24], l3[24], l4[24];
  snprintf(l0, sizeof(l0), "Bright: %d%%", BRIGHT_PCT[S.bright]);
  if (DIM_MS[S.dim] == 0) snprintf(l1, sizeof(l1), "Dim: never");
  else                    snprintf(l1, sizeof(l1), "Dim: %lus", (unsigned long)(DIM_MS[S.dim] / 1000));
  snprintf(l2, sizeof(l2), "Group: %ums", PAUSE_MS[S.pause]);
  snprintf(l3, sizeof(l3), "Sound: %s", S.sound ? "On" : "Off");
  snprintf(l4, sizeof(l4), "Rotate: %d", S.rot * 90);
  const char* labels[7] = {l0, l1, l2, l3, l4, "Encoder test", "Back"};
  drawRows(labels, 7);
}

// Raw encoder view: shows every individual step so you can see what one detent really sends.
const int ENC_MINUS_X = 34, ENC_PLUS_X = 146, ENC_BTN_Y = 116, ENC_BTN_W = 60, ENC_BTN_H = 32;

void drawEncoder() {
  canvas.fillScreen(C_BLACK);
  canvas.setTextDatum(middle_center);
  canvas.setTextSize(1);
  char buf[40];

  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_GREY);
  canvas.drawString("ENCODER TEST", 120, 20);

  canvas.setFont(&fonts::FreeSansBold24pt7b);
  canvas.setTextColor(C_WHITE);
  snprintf(buf, sizeof(buf), "%ld", encTestRaw);
  canvas.drawString(buf, 120, 58);

  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(C_GREEN);
  snprintf(buf, sizeof(buf), "Points: %+d", encTestPoints);
  canvas.drawString(buf, 120, 92);

  canvas.setFont(&fonts::FreeSans9pt7b);
  canvas.setTextColor(C_GREY);
  canvas.drawString("counts per click", 120, 106);

  canvas.fillRoundRect(ENC_MINUS_X, ENC_BTN_Y, ENC_BTN_W, ENC_BTN_H, 10, C_BTN);
  canvas.fillRoundRect(ENC_PLUS_X,  ENC_BTN_Y, ENC_BTN_W, ENC_BTN_H, 10, C_BTN);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(C_WHITE);
  canvas.drawString("-", ENC_MINUS_X + ENC_BTN_W / 2, ENC_BTN_Y + ENC_BTN_H / 2);
  canvas.drawString("+", ENC_PLUS_X + ENC_BTN_W / 2,  ENC_BTN_Y + ENC_BTN_H / 2);
  snprintf(buf, sizeof(buf), "%d", S.cpc);
  canvas.drawString(buf, 120, ENC_BTN_Y + ENC_BTN_H / 2);

  // last raw steps, newest on the right
  canvas.setFont(&fonts::FreeSans9pt7b);
  canvas.setTextColor(C_WHITE);
  if (encTestN == 0) {
    canvas.setTextColor(C_GREY);
    canvas.drawString("spin the knob...", 120, 172);
  } else {
    char line[40] = "";
    int start = 6 - min(encTestN, 6);
    for (int i = start; i < 6; i++) {
      char one[8];
      snprintf(one, sizeof(one), "%+d ", encTestLast[i]);
      strlcat(line, one, sizeof(line));
    }
    canvas.drawString(line, 120, 172);
  }

  canvas.setTextColor(C_GREY);
  canvas.drawString("tap # = reset", 120, 202);
  canvas.drawString("knob = done", 120, 222);
}

void drawConfirm() {
  canvas.fillScreen(C_BLACK);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(C_WHITE);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextSize(1);
  canvas.drawString("Restart game?", 120, 62);
  canvas.setFont(&fonts::FreeSans9pt7b);
  canvas.drawString("Clears both scores", 120, 96);
  canvas.drawString("and the lore history.", 120, 118);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.fillRoundRect(30, 150, 85, 40, 10, C_DANGER);
  canvas.fillRoundRect(125, 150, 85, 40, 10, C_BTN);
  canvas.drawString("Yes", 72, 170);
  canvas.drawString("No", 167, 170);
}

constexpr int HIST_VISIBLE = 5;

void drawHistory() {
  canvas.fillScreen(C_BLACK);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(C_WHITE);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextSize(1);
  canvas.drawString("LORE HISTORY", 120, 20);

  int n = (int)history.size();
  if (n == 0) {
    canvas.setFont(&fonts::FreeSans9pt7b);
    canvas.setTextColor(C_GREY);
    canvas.drawString("No lore changes yet", 120, 120);
    return;
  }
  canvas.setFont(&fonts::FreeSans9pt7b);
  for (int i = 0; i < HIST_VISIBLE; i++) {
    int idx = n - 1 - (histScroll + i);          // newest first
    if (idx < 0) break;
    const Entry& e = history[idx];
    int cy = 54 + i * 34;
    canvas.fillRoundRect(36, cy - 15, 168, 30, 8, C_BTN);
    char buf[28];
    snprintf(buf, sizeof(buf), "%d. %s %+d (%d)", idx + 1, e.player == ME ? "ME" : "OPP", e.delta, e.total);
    canvas.setTextColor(e.player == ME ? rgb(80, 220, 205) : rgb(255, 160, 70));
    canvas.drawString(buf, 120, cy);
  }
  canvas.setTextColor(C_GREY);
  char foot[16];
  snprintf(foot, sizeof(foot), "%d / %d", histScroll + 1, n);
  canvas.drawString(foot, 120, 224);
}

void render() {
  switch (screen) {
    case SCR_GAME:     drawGame();     break;
    case SCR_MENU:     drawMenu();     break;
    case SCR_SETTINGS: drawSettings(); break;
    case SCR_CONFIRM:  drawConfirm();  break;
    case SCR_HISTORY:  drawHistory();  break;
    case SCR_ENCODER:  drawEncoder();  break;
  }
  canvas.pushSprite(&M5Dial.Display, 0, 0);
}

// ---------------------------------------------------------------- input -----
void gotoScreen(Screen s) {
  if (screen == SCR_GAME) commitPending();   // close out any grouped spin first
  screen = s;
  dirty = true;
}

void powerOff() {
  canvas.fillScreen(C_BLACK);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(C_WHITE);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.drawString("Powering off", 120, 120);
  canvas.pushSprite(&M5Dial.Display, 0, 0);
  beep(600, 80);
  delay(800);
  digitalWrite(HOLD_PIN, LOW);     // cuts battery power; wake with the WAKE button
  delay(500);
  // Still running => USB is plugged in, so the board can't cut its own power.
  canvas.fillScreen(C_BLACK);
  canvas.setFont(&fonts::FreeSans9pt7b);
  canvas.drawString("USB connected -", 120, 105);
  canvas.drawString("unplug to power off", 120, 135);
  canvas.pushSprite(&M5Dial.Display, 0, 0);
  delay(2500);
  digitalWrite(HOLD_PIN, HIGH);
  screen = SCR_GAME;
  dirty = true;
}

void handleSpin(int clicks) {
  if (screen == SCR_GAME) {
    applyClicks(clicks);
  } else if (screen == SCR_HISTORY) {
    int maxScroll = max(0, (int)history.size() - HIST_VISIBLE);
    histScroll = constrain(histScroll + clicks, 0, maxScroll);
    dirty = true;
  }
}

void handleKnobClick() {
  switch (screen) {
    case SCR_GAME:     switchTo(selected == ME ? OPP : ME); break;
    case SCR_SETTINGS: gotoScreen(SCR_MENU); break;
    case SCR_CONFIRM:  gotoScreen(SCR_MENU); break;
    case SCR_ENCODER:
      saveSettings();
      lastEncPos = M5Dial.Encoder.read();   // don't let test spins leak into the game
      gotoScreen(SCR_SETTINGS);
      break;
    default:           gotoScreen(SCR_GAME); break;
  }
}

void handleKnobHold() {
  if (screen == SCR_GAME) undoLast();
}

void handleTap(int x, int y) {
  switch (screen) {
    case SCR_GAME:
      if (y >= 98 && y <= 142 && x >= 45 && x <= 195) {
        beep(1800, 15);
        gotoScreen(SCR_MENU);
      } else if (y < 98) {
        switchTo(OPP);
      } else if (y > 142) {
        switchTo(ME);
      }
      break;

    case SCR_MENU: {
      int r = hitRow(x, y, 5);
      if (r < 0) { gotoScreen(SCR_GAME); break; }
      beep(1800, 15);
      if (r == 0)      { histScroll = 0; gotoScreen(SCR_HISTORY); }
      else if (r == 1) { undoLast(); gotoScreen(SCR_GAME); }
      else if (r == 2) { gotoScreen(SCR_CONFIRM); }
      else if (r == 3) { gotoScreen(SCR_SETTINGS); }
      else if (r == 4) { powerOff(); }
      break;
    }

    case SCR_SETTINGS: {
      int r = hitRow(x, y, 7);
      if (r < 0) break;
      beep(1800, 15);
      if (r == 0)      { S.bright = (S.bright + 1) % sizeof(BRIGHT_PCT); applyBrightness(); }
      else if (r == 1) { S.dim = (S.dim + 1) % (sizeof(DIM_MS) / sizeof(DIM_MS[0])); }
      else if (r == 2) { S.pause = (S.pause + 1) % (sizeof(PAUSE_MS) / sizeof(PAUSE_MS[0])); }
      else if (r == 3) { S.sound = !S.sound; }
      else if (r == 4) { S.rot = (S.rot + 1) % 4; M5Dial.Display.setRotation(S.rot); }
      else if (r == 5) {
        encTestRaw = encTestAccum = 0; encTestPoints = 0; encTestN = 0;
        lastEncPos = M5Dial.Encoder.read();
        gotoScreen(SCR_ENCODER);
        break;
      }
      else if (r == 6) { saveSettings(); gotoScreen(SCR_MENU); break; }
      saveSettings();
      dirty = true;
      break;
    }

    case SCR_CONFIRM:
      if (y >= 145 && y <= 195) {
        if (x >= 25 && x <= 118)       { restartGame(); gotoScreen(SCR_GAME); }
        else if (x >= 122 && x <= 215) { beep(1800, 15); gotoScreen(SCR_MENU); }
      }
      break;

    case SCR_ENCODER:
      if (y >= ENC_BTN_Y && y <= ENC_BTN_Y + ENC_BTN_H) {
        if (x >= ENC_MINUS_X - 8 && x <= ENC_MINUS_X + ENC_BTN_W + 8 && S.cpc > 1) {
          S.cpc--; encTestAccum = 0; beep(1800, 15);
        } else if (x >= ENC_PLUS_X - 8 && x <= ENC_PLUS_X + ENC_BTN_W + 8 && S.cpc < 16) {
          S.cpc++; encTestAccum = 0; beep(1800, 15);
        }
        dirty = true;
      } else if (y >= 34 && y <= 84) {            // tap the big number to reset the counters
        encTestRaw = encTestAccum = 0; encTestPoints = 0; encTestN = 0;
        beep(1200, 20);
        dirty = true;
      }
      break;

    case SCR_HISTORY:
      gotoScreen(SCR_GAME);
      break;
  }
}

// ----------------------------------------------------------- arduino --------
void setup() {
  pinMode(HOLD_PIN, OUTPUT);
  digitalWrite(HOLD_PIN, HIGH);        // keep the board powered when running from battery

  auto cfg = M5.config();
  M5Dial.begin(cfg, true, false);      // encoder on, RFID off
  Serial.begin(115200);

  loadSettings();
  M5Dial.Display.setRotation(S.rot);   // saved mounting orientation

  canvas.setColorDepth(16);
  if (!canvas.createSprite(240, 240)) {
    canvas.setColorDepth(8);           // fall back to a smaller buffer if RAM is tight
    canvas.createSprite(240, 240);
  }

#if BAT_ADC_PIN >= 0
  pinMode(BAT_ADC_PIN, INPUT);
  analogSetPinAttenuation(BAT_ADC_PIN, ADC_11db);
#endif

  M5Dial.Speaker.setVolume(180);
  lastEncPos = M5Dial.Encoder.read();
  lastInput = millis();
  applyBrightness();
  updateBattery();
  dirty = true;
}

void loop() {
  M5Dial.update();
  uint32_t now = millis();
  bool dimAtStart = dimmed;

  // --- rotary encoder
  long pos = M5Dial.Encoder.read();
  long diff = pos - lastEncPos;
#ifdef ENCODER_DEBUG
  if (diff != 0) Serial.printf("encoder raw=%ld diff=%ld\n", pos, diff);
#endif
  if (screen == SCR_ENCODER) {
    // Test screen: log every raw step, and show what the game would have scored.
    if (diff != 0) {
      long d = ENCODER_REVERSE ? -diff : diff;
      lastEncPos = pos;
      wake();
      encTestRaw += d;
      encTestAccum += d;
      while (encTestAccum >= S.cpc)  { encTestAccum -= S.cpc; encTestPoints++; }
      while (encTestAccum <= -S.cpc) { encTestAccum += S.cpc; encTestPoints--; }
      for (int i = 0; i < 5; i++) encTestLast[i] = encTestLast[i + 1];
      encTestLast[5] = (int)d;
      if (encTestN < 6) encTestN++;
      dirty = true;
    }
  } else {
    int clicks = (int)(diff / S.cpc);
    if (clicks != 0) {
      lastEncPos += (long)clicks * S.cpc;
      if (ENCODER_REVERSE) clicks = -clicks;
      wake();
      handleSpin(clicks);
    }
  }

  // --- knob button (short click = switch player, hold = undo)
  bool hold  = M5Dial.BtnA.wasHold();
  bool click = M5Dial.BtnA.wasClicked();
  if (hold || click) {
    wake();
    if (!dimAtStart) {                 // the press that wakes a dimmed screen is not acted on
      if (hold) handleKnobHold();
      else      handleKnobClick();
    }
  }

  // --- touch
  auto t = M5Dial.Touch.getDetail();
  if (t.wasPressed()) {
    wake();
    if (!dimAtStart) handleTap(t.x, t.y);
  }

  // --- close out a grouped spin after the pause
  if (pending != 0 && now - lastSpinMs > PAUSE_MS[S.pause]) {
    commitPending();
    dirty = true;
  }

  // --- auto-dim
  if (!dimmed && DIM_MS[S.dim] != 0 && now - lastInput > DIM_MS[S.dim]) {
    dimmed = true;
    applyBrightness();
  }

  updateBattery();

  static uint32_t lastDraw = 0;
  if (dirty || now - lastDraw > 500) {
    render();
    lastDraw = now;
    dirty = false;
  }
  delay(2);
}
