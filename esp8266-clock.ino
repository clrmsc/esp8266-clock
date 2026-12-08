/*
  Часы на ESP8266 + MAX7219 (4 модуля 8x8, FC-16)
  - время по NTP (двоеточие не мигает)
  - город выбирается в настройках, по нему же определяются уличная температура
    (Open-Meteo, без ключа) и часовой пояс (с переходом на летнее время, где он есть)
  - шрифты из библиотеки U8g2 (только те, что влезают в 8 px высоты), выбор в настройках
  - дата бегущей строкой раз в минуту, ночная яркость

  Настройки: веб-страница http://clock.local/ (или по IP из лога / роутера).

  Обновления по воздуху: часы раз в сутки (в 04:10) и через минуту после включения
  смотрят последний релиз https://github.com/clrmsc/esp8266-clock/releases и, если
  версия новее установленной, сами скачивают firmware.bin и перезагружаются.
  Релиз собирает GitHub Actions при пуше тега vX.Y.Z.

  Подключение (программный SPI):
    MAX7219  VCC -> 5V (VIN)
             GND -> GND
             DIN -> D7
             CLK -> D5
             CS  -> D3 (GPIO0, он же кнопка FLASH)

  Wi-Fi: WiFiManager. Если сохранённая сеть недоступна, часы поднимают точку
  доступа "Clock-Setup" (на экране "AP") — подключись к ней с телефона.

  Библиотеки: MD_MAX72XX, U8g2, WiFiManager (tzapu).
  Плата: NodeMCU 1.0, Flash Size 4MB (FS:2MB).
*/

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WiFiManager.h>
#include <LittleFS.h>
#include <time.h>
#include <MD_MAX72xx.h>
#include <U8g2lib.h>
#include <ESP8266httpUpdate.h>
#include "version.h"
#include "tz_db.h"

// ---------- железо ----------
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW
#define MAX_DEVICES   4
#define DATA_PIN      D7
#define CLK_PIN       D5
#define CS_PIN        D3
#define WIDTH         (MAX_DEVICES * 8)
#define BR_MIN        (-4)   // уровни ниже 0 — программное затемнение

const char* AP_NAME = "Clock-Setup";
const uint16_t PORTAL_TIMEOUT = 180;   // с; после — перезагрузка и новая попытка
const char* HOSTNAME = "clock";        // http://clock.local/
const char* NTP1 = "pool.ntp.org";
const char* NTP2 = "time.google.com";
const uint32_t WEATHER_PERIOD = 10UL * 60 * 1000;   // как часто обновлять температуру
const uint16_t SCROLL_STEP_MS = 35;
const char* GH_REPO = "clrmsc/esp8266-clock";
const uint8_t OTA_HOUR = 4, OTA_MIN = 10;          // ежедневная проверка обновлений

// ---------- шрифты U8g2, которые влезают в 8 px ----------
struct FontItem { const char* name; const uint8_t* font; const uint8_t* cyr; };   // cyr — похожий шрифт с кириллицей для даты
const FontItem FONTS[] = {
  {"5x7",                 u8g2_font_5x7_tf, u8g2_font_5x7_t_cyrillic},
  {"5x8",                 u8g2_font_5x8_tf, u8g2_font_5x8_t_cyrillic},
  {"4x6",                 u8g2_font_4x6_tf, u8g2_font_4x6_t_cyrillic},
  {"tom_thumb_4x6",       u8g2_font_tom_thumb_4x6_tf, u8g2_font_4x6_t_cyrillic},
  {"6x10",                u8g2_font_6x10_tf, u8g2_font_6x12_t_cyrillic},
  {"6x12",                u8g2_font_6x12_tf, u8g2_font_6x12_t_cyrillic},
  {"t0_11",               u8g2_font_t0_11_tf, u8g2_font_6x12_t_cyrillic},
  {"t0_11b (жирный)",     u8g2_font_t0_11b_tf, u8g2_font_6x12_t_cyrillic},
  {"t0_12",               u8g2_font_t0_12_tf, u8g2_font_6x12_t_cyrillic},
  {"t0_12b (жирный)",     u8g2_font_t0_12b_tf, u8g2_font_6x12_t_cyrillic},
  {"profont10",           u8g2_font_profont10_tf, u8g2_font_5x8_t_cyrillic},
  {"profont11",           u8g2_font_profont11_tf, u8g2_font_6x12_t_cyrillic},
  {"profont12",           u8g2_font_profont12_tf, u8g2_font_6x12_t_cyrillic},
  {"synchronizer_nbp",    u8g2_font_synchronizer_nbp_tf, u8g2_font_5x7_t_cyrillic},
  {"smolfont",            u8g2_font_smolfont_tf, u8g2_font_4x6_t_cyrillic},
  {"NokiaSmallPlain",     u8g2_font_NokiaSmallPlain_tf, u8g2_font_6x12_t_cyrillic},
  {"boutique_bitmap_7x7", u8g2_font_boutique_bitmap_7x7_tf, u8g2_font_5x8_t_cyrillic},
  {"courR08",             u8g2_font_courR08_tf, u8g2_font_5x7_t_cyrillic},
  {"trixel_square",       u8g2_font_trixel_square_tf, u8g2_font_4x6_t_cyrillic},
  {"helvR08",             u8g2_font_helvR08_tf, u8g2_font_5x8_t_cyrillic},
  {"helvB08 (жирный)",    u8g2_font_helvB08_tf, u8g2_font_5x8_t_cyrillic},
};
const uint8_t FONT_COUNT = sizeof(FONTS) / sizeof(FONTS[0]);

// ---------- настройки (хранятся в LittleFS /config.txt) ----------
struct Config {
  char    tz[48]     = "MSK-3";            // POSIX TZ, вычисляется из tzName
  char    tzName[40] = "Europe/Moscow";    // зона IANA города (из геокодера)
  uint8_t font       = 0;
  char    city[48]   = "Москва";
  char    place[96]  = "Москва, Россия";
  float   lat        = 55.7522;
  float   lon        = 37.6156;
  bool    showTemp   = true;   // отдельный экран с температурой на 15–19 и 45–49 с
  bool    scroll     = true;   // бегущая строка с датой раз в минуту
  bool    scrollNight = true;  // и ночью тоже
  bool    dateWeather = true;
  uint8_t lang       = 0;      // язык надписей на матрице: 0 — русский, 1 — английский  // погода словами и температура в бегущей строке после даты
  int8_t  brDay      = 4;    // -4..15, ниже 0 — программное затемнение
  int8_t  brNight    = 0;
  bool    nightOn    = true;
  uint8_t nightMode  = 1;    // 0 — по часам, 1 — по восходу и закату
  bool    icons      = true; // иконка погоды рядом с температурой
  uint8_t anim       = 1;    // анимация смены цифр: 0 нет, 1 вверх, 2 вниз, 3 рассыпание
  uint8_t nightFrom  = 22;
  uint8_t nightTo    = 7;
  bool    flipX      = false;
  bool    flipY      = false;
  char    monUrl[96] = "";   // сервер мониторинга, например https://clocks.example.com; пусто — выключено
  char    monKey[33] = "";   // личный ключ, который выдал сервер при первом сигнале
} cfg;
const char* CFG_FILE = "/config.txt";

// выбор текста по языку настроек (страница и сообщения). Строки лежат во флеше, а не в ОЗУ:
// ОЗУ нужно под TLS при загрузке обновлений.
#define T(ru, en) (cfg.lang ? FPSTR(PSTR(en)) : FPSTR(PSTR(ru)))

// ---------- глобальные ----------
MD_MAX72XX mx(HARDWARE_TYPE, DATA_PIN, CLK_PIN, CS_PIN, MAX_DEVICES);

// U8g2 используется только как растеризатор шрифтов: рисуем в буфер 128x32
// (формат «вертикальные байты», бит 0 — верхняя строка) и переносим первые 8 строк на матрицу.
class U8G2_FB : public U8G2 {
 public:
  U8G2_FB() { u8g2_Setup_ssd1306_128x32_univision_f(&u8g2, U8G2_R0, u8x8_byte_empty, u8x8_dummy_cb); }
};
U8G2_FB fb;
const int FB_W = 128;

ESP8266WebServer server(80);

float   tempC = 0;
bool    tempValid = false;
time_t  tempTime = 0;
int     weatherCode = -1;
bool    isDay = true;
int     sunriseMin = -1, sunsetMin = -1;   // минуты от полуночи, местное время города
uint8_t cur[WIDTH];                        // что сейчас на матрице (до отражений)
uint32_t lastWeatherTry = 0;
bool    weatherDue = true;
String  lastMsg;
int     previewBright = 0;     // предпросмотр яркости со страницы настроек
uint32_t previewUntil = 0;
String  otaStatus;              // пусто — ещё не проверялось
bool    otaRequested = false;
const char* OTA_FILE = "/ota.txt";   // просьба проверить обновление сразу после перезагрузки
int     otaLastDay = -1;
uint32_t otaRetryAt = 0;          // millis() следующей попытки после сбоя, 0 — не нужна
uint8_t otaRetries = 0;
const uint32_t OTA_RETRY_MS = 30UL * 60 * 1000;
const uint8_t OTA_MAX_RETRIES = 6; // не больше 6 повторов (3 часа) до следующей плановой проверки

enum Mode { M_TIME, M_TEMP, M_SCROLL };
Mode    mode = M_TIME;
String  shown;              // что сейчас на экране (чтобы не перерисовывать зря)
bool    forceRedraw = true;
int     scrollOff = 0, scrollEnd = 0;
uint32_t scrollLast = 0;
int     lastScrollMin = -1;
int     lastIntensity = 99;     // 99 — «ещё не задано»
char    chipId[7];               // заводской номер ESP8266 — постоянный ID часов для мониторинга
const uint32_t PING_PERIOD = 5UL * 60 * 1000;
uint32_t lastPing = 0;
bool    pingDue = true;
String  monStatus;               // результат последнего сигнала для страницы
volatile bool mxBusy = false;   // идёт передача на матрицу — прерывание затемнения ждёт

const char* DOW[2][7] = {{"Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"},
                         {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"}};
const char* MON[2][12] = {{"января", "февраля", "марта", "апреля", "мая", "июня",
                           "июля", "августа", "сентября", "октября", "ноября", "декабря"},
                          {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"}};
// бегущая строка из двух кусков: текст кириллическим шрифтом + температура шрифтом с «°»
String  scrollText[2];
const uint8_t* scrollFont[2] = {nullptr, nullptr};

// ================= конфиг =================
void loadConfig() {
  File f = LittleFS.open(CFG_FILE, "r");
  if (!f) return;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq < 1) continue;
    String k = line.substring(0, eq), v = line.substring(eq + 1);
    if      (k == "tz")        strlcpy(cfg.tz, v.c_str(), sizeof(cfg.tz));
    else if (k == "tzName")    strlcpy(cfg.tzName, v.c_str(), sizeof(cfg.tzName));
    else if (k == "nightOn")   cfg.nightOn = v.toInt();
    else if (k == "nightMode") cfg.nightMode = constrain(v.toInt(), 0, 1);
    else if (k == "icons")     cfg.icons = v.toInt();
    else if (k == "anim")      cfg.anim = constrain(v.toInt(), 0, 3);
    else if (k == "font")      cfg.font = constrain(v.toInt(), 0, FONT_COUNT - 1);
    else if (k == "city")      strlcpy(cfg.city, v.c_str(), sizeof(cfg.city));
    else if (k == "place")     strlcpy(cfg.place, v.c_str(), sizeof(cfg.place));
    else if (k == "lat")       cfg.lat = v.toFloat();
    else if (k == "lon")       cfg.lon = v.toFloat();
    else if (k == "showTemp")  cfg.showTemp = v.toInt();
    else if (k == "dateWeather") cfg.dateWeather = v.toInt();
    else if (k == "scroll")    cfg.scroll = v.toInt();
    else if (k == "scrollNight") cfg.scrollNight = v.toInt();
    else if (k == "monUrl")    strlcpy(cfg.monUrl, v.c_str(), sizeof(cfg.monUrl));
    else if (k == "monKey")    strlcpy(cfg.monKey, v.c_str(), sizeof(cfg.monKey));
    else if (k == "lang")      cfg.lang = constrain(v.toInt(), 0, 1);
    else if (k == "brDay")     cfg.brDay = constrain(v.toInt(), BR_MIN, 15);
    else if (k == "brNight")   cfg.brNight = constrain(v.toInt(), BR_MIN, 15);
    else if (k == "nightFrom") cfg.nightFrom = constrain(v.toInt(), 0, 23);
    else if (k == "nightTo")   cfg.nightTo = constrain(v.toInt(), 0, 23);
    else if (k == "flipX")     cfg.flipX = v.toInt();
    else if (k == "flipY")     cfg.flipY = v.toInt();
  }
  f.close();
}

void saveConfig() {
  File f = LittleFS.open(CFG_FILE, "w");
  if (!f) { Serial.println(F("[clock] config save failed")); return; }
  f.printf("tzName=%s\nnightOn=%d\nnightMode=%u\nicons=%d\nanim=%u\n", cfg.tzName, cfg.nightOn, cfg.nightMode,
           cfg.icons, cfg.anim);
  f.printf("dateWeather=%d\nlang=%u\nscroll=%d\nscrollNight=%d\n", cfg.dateWeather, cfg.lang, cfg.scroll, cfg.scrollNight);
  f.printf("monUrl=%s\nmonKey=%s\n", cfg.monUrl, cfg.monKey);
  f.printf("tz=%s\nfont=%u\ncity=%s\nplace=%s\nlat=%.5f\nlon=%.5f\nshowTemp=%d\n"
           "brDay=%d\nbrNight=%d\nnightFrom=%u\nnightTo=%u\nflipX=%d\nflipY=%d\n",
           cfg.tz, cfg.font, cfg.city, cfg.place, cfg.lat, cfg.lon, cfg.showTemp,
           cfg.brDay, cfg.brNight, cfg.nightFrom, cfg.nightTo, cfg.flipX, cfg.flipY);
  f.close();
}

// иконки погоды 8x8 в формате XBM (бит 0 — левый пиксель строки)
enum Icon { IC_SUN, IC_MOON, IC_PART, IC_CLOUD, IC_FOG, IC_RAIN, IC_SNOW, IC_STORM };
const uint8_t ICONS[][8] PROGMEM = {
  {0x99, 0x42, 0x3C, 0xBD, 0xBD, 0x3C, 0x42, 0x99},  // SUN
  {0x1C, 0x46, 0x03, 0x03, 0x23, 0x03, 0x06, 0x1C},  // MOON
  {0x60, 0xF0, 0xDC, 0x62, 0x81, 0x81, 0x7E, 0x00},  // PART
  {0x00, 0x1C, 0x62, 0x81, 0x81, 0x7E, 0x00, 0x00},  // CLOUD
  {0x00, 0x3F, 0x00, 0xFC, 0x00, 0x3F, 0x00, 0xFC},  // FOG
  {0x1C, 0x62, 0x81, 0x7E, 0x00, 0x24, 0x92, 0x49},  // RAIN
  {0x49, 0x2A, 0x1C, 0x7F, 0x1C, 0x2A, 0x49, 0x00},  // SNOW
  {0x1C, 0x62, 0x81, 0x7E, 0x18, 0x0C, 0x18, 0x04},  // STORM
};

// ================= вывод на матрицу =================
uint8_t rev8(uint8_t b) {
  b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
  b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
  b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
  return b;
}

// вывести 32 столбца на матрицу (бит 0 — верхняя строка)
void outCols(const uint8_t* cols) {
  for (int x = 0; x < WIDTH; x++) {
    uint8_t v = cols[x];
    if (cfg.flipY) v = rev8(v);
    mx.setColumn(cfg.flipX ? x : WIDTH - 1 - x, v);   // у MD_MAX72XX столбец 0 — справа
  }
  mxBusy = true;
  mx.update();
  mxBusy = false;
  memcpy(cur, cols, WIDTH);
}

// показать на матрице окно буфера U8g2, начиная со столбца off
void pushWindow(int off) {
  const uint8_t* buf = fb.getBufferPtr();
  uint8_t cols[WIDTH];
  for (int x = 0; x < WIDTH; x++) {
    int i = off + x;
    cols[x] = (i >= 0 && i < FB_W) ? buf[i] : 0;
  }
  outCols(cols);
}

int baselineY() {
  int asc = fb.getAscent();
  if (asc > 8) asc = 8;
  return (8 - asc) / 2 + asc;     // цифры по центру по вертикали
}

int textX(const String& s) {
  int x = (WIDTH - (int)fb.getUTF8Width(s.c_str())) / 2;
  return x < 0 ? 0 : x;
}

// нарисовать строку по центру; если icon >= 0 — иконка 8x8 слева от текста
void renderText(const String& s, int icon, uint8_t* dst) {
  fb.clearBuffer();
  fb.setFont(FONTS[cfg.font].font);
  if (icon >= 0) {
    uint8_t bits[8];
    memcpy_P(bits, ICONS[icon], 8);
    int w = 9 + fb.getUTF8Width(s.c_str());
    int x = (WIDTH - w) / 2;
    if (x < 0) x = 0;
    fb.drawXBM(x, 0, 8, 8, bits);
    fb.drawUTF8(x + 9, baselineY(), s.c_str());
  } else {
    fb.drawUTF8(textX(s), baselineY(), s.c_str());
  }
  memcpy(dst, fb.getBufferPtr(), WIDTH);
}

// экран состояния: мелкое слово сверху, под ним ряд точек:
// через пиксель (до 16) или сплошной полосой (solid, до 32)
const uint8_t STATUS_DOTS = WIDTH / 2;
void statusScreen(const char* word, int dots, bool solid = false) {
  fb.clearBuffer();
  fb.setFont(u8g2_font_4x6_tf);
  int w = fb.getStrWidth(word);
  fb.drawStr((WIDTH - w) / 2, 6, word);       // строки 1–6, хвостик «p» — в строке 6
  if (solid) for (int i = 0; i < dots && i < WIDTH; i++) fb.drawPixel(i, 7);
  else       for (int i = 0; i < dots && i < STATUS_DOTS; i++) fb.drawPixel(1 + i * 2, 7);
  uint8_t cols[WIDTH];
  memcpy(cols, fb.getBufferPtr(), WIDTH);
  outCols(cols);
}

void showCentered(const String& s) {
  uint8_t cols[WIDTH];
  renderText(s, -1, cols);
  outCols(cols);
}

// столбцы, где поменялись символы (для "12:34" -> "12:35" — только последняя цифра)
void changedMask(const String& a, const String& b, bool* mask) {
  bool sameShape = a.length() == b.length() && a.length() > 0;
  for (size_t i = 0; sameShape && i < a.length(); i++) if ((uint8_t)a[i] > 127 || (uint8_t)b[i] > 127) sameShape = false;
  for (int x = 0; x < WIDTH; x++) mask[x] = !sameShape;
  if (!sameShape) return;
  fb.setFont(FONTS[cfg.font].font);
  int xa = textX(a), xb = textX(b);
  for (size_t i = 0; i < b.length(); i++) {
    if (a[i] == b[i]) continue;
    int a0 = xa + fb.getUTF8Width(a.substring(0, i).c_str()), a1 = xa + fb.getUTF8Width(a.substring(0, i + 1).c_str());
    int b0 = xb + fb.getUTF8Width(b.substring(0, i).c_str()), b1 = xb + fb.getUTF8Width(b.substring(0, i + 1).c_str());
    for (int x = min(a0, b0); x < max(a1, b1) && x < WIDTH; x++) if (x >= 0) mask[x] = true;
  }
}

// плавно сменить картинку на матрице: только в столбцах mask, видом cfg.anim
void animateTo(const uint8_t* nxt, const bool* mask) {
  if (cfg.anim == 0) { outCols(nxt); return; }
  uint8_t from[WIDTH], frame[WIDTH];
  memcpy(from, cur, WIDTH);
  const int steps = cfg.anim == 3 ? 10 : 8;
  for (int k = 1; k < steps; k++) {
    for (int x = 0; x < WIDTH; x++) {
      if (!mask[x]) { frame[x] = nxt[x]; continue; }
      if (cfg.anim == 1)      frame[x] = (from[x] >> k) | (nxt[x] << (8 - k));   // уезжает вверх
      else if (cfg.anim == 2) frame[x] = (from[x] << k) | (nxt[x] >> (8 - k));   // уезжает вниз
      else {                                                                       // рассыпание
        uint8_t v = 0;
        for (int y = 0; y < 8; y++) {
          uint32_t h = (uint32_t)(x * 8 + y) * 2654435761u;
          bool takeNew = (int)((h >> 24) % steps) < k;
          v |= ((takeNew ? nxt[x] : from[x]) >> y & 1) << y;
        }
        frame[x] = v;
      }
    }
    outCols(frame);
    delay(cfg.anim == 3 ? 30 : 40);
  }
  outCols(nxt);
}

// бегущая строка любой длины: на каждом шаге текст перерисовывается со сдвигом.
// Второй кусок (температура) рисуется своим шрифтом: в кириллических шрифтах U8g2 нет знака «°».
void startScroll(const String& a, const uint8_t* fa, const String& b = "", const uint8_t* fbFont = nullptr) {
  scrollText[0] = a; scrollFont[0] = fa;
  scrollText[1] = b; scrollFont[1] = fbFont;
  int w = 0;
  for (int k = 0; k < 2; k++) {
    if (!scrollFont[k] || !scrollText[k].length()) continue;
    fb.setFont(scrollFont[k]);
    w += fb.getUTF8Width(scrollText[k].c_str());
  }
  scrollOff = 0;
  scrollEnd = WIDTH + w;
  scrollLast = 0;
  mode = M_SCROLL;
}

void scrollStep() {
  fb.clearBuffer();
  int x = WIDTH - scrollOff;                       // x уходит в минус — U8g2 обрезает сам
  for (int k = 0; k < 2; k++) {
    if (!scrollFont[k] || !scrollText[k].length()) continue;
    fb.setFont(scrollFont[k]);
    fb.drawUTF8(x, baselineY(), scrollText[k].c_str());
    x += fb.getUTF8Width(scrollText[k].c_str());
  }
  pushWindow(0);
}

// Программное затемнение ниже уровня 0: прерывание таймера то гасит матрицу
// (режим shutdown MAX7219), то включает. Фаза «вкл» ~ один полный проход строк
// микросхемы, фаза «выкл» в 1/2/3/5 раз длиннее — яркость 1/2, 1/3, 1/4, 1/6 от уровня 0.
const uint8_t DIM_OFF_MULT[] = {0, 1, 2, 3, 5};
const uint32_t DIM_ON_TICKS = 1250 * 5;    // 1.25 мс при 5 МГц (80 МГц / 16)
volatile uint8_t dimLevel = 0;              // 0 — выключено, 1..4
volatile bool dimLit = true;

#define DIM_NOP() asm volatile("nop; nop; nop; nop; nop; nop; nop; nop;")
IRAM_ATTR void dimSend(bool on) {
  GPOC = 1u << CS_PIN;
  for (uint8_t m = 0; m < MAX_DEVICES; m++) {
    uint16_t v = 0x0C00 | (on ? 1 : 0);      // регистр Shutdown
    for (int b = 15; b >= 0; b--) {
      if (v & (1u << b)) GPOS = 1u << DATA_PIN; else GPOC = 1u << DATA_PIN;
      DIM_NOP();
      GPOS = 1u << CLK_PIN;
      DIM_NOP();
      GPOC = 1u << CLK_PIN;
    }
  }
  DIM_NOP();
  GPOS = 1u << CS_PIN;                       // фронт LOAD
}

IRAM_ATTR void dimIsr() {
  uint8_t lvl = dimLevel;
  if (!lvl) return;
  if (mxBusy) { timer1_write(50 * 5); return; }   // основной код шлёт данные — повторим через 50 мкс
  dimLit = !dimLit;
  dimSend(dimLit);
  timer1_write(dimLit ? DIM_ON_TICKS : DIM_ON_TICKS * DIM_OFF_MULT[lvl]);
}

void dimSet(uint8_t lvl) {
  if (lvl == dimLevel) return;
  if (!lvl) {
    timer1_disable();
    dimLevel = 0;
    dimLit = true;
    mxBusy = true;
    mx.control(MD_MAX72XX::SHUTDOWN, MD_MAX72XX::OFF);
    mxBusy = false;
  } else if (!dimLevel) {
    dimLevel = lvl;
    dimLit = true;
    timer1_attachInterrupt(dimIsr);
    timer1_enable(TIM_DIV16, TIM_EDGE, TIM_SINGLE);
    timer1_write(DIM_ON_TICKS);
  } else {
    dimLevel = lvl;
  }
}

void setIntensity(int v) {
  if (v == lastIntensity) return;
  lastIntensity = v;
  mxBusy = true;
  mx.control(MD_MAX72XX::INTENSITY, v < 0 ? 0 : v);
  mxBusy = false;
  dimSet(v < 0 ? -v : 0);
}

// ================= сеть: погода =================
String httpsGet(const String& url) {
  WiFiClientSecure client;
  client.setInsecure();                    // без проверки сертификата — для погоды достаточно
  HTTPClient http;
  http.setTimeout(6000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);   // github.com отдаёт релизы через редирект
  String body;
  if (http.begin(client, url)) {
    int code = http.GET();
    if (code == 200) body = http.getString();
    Serial.printf("[clock] GET %d heap=%u %s\n", code, ESP.getFreeHeap(), url.c_str());
    http.end();
  }
  return body;
}

// ================= мониторинг: сигнал «я жив» =================
String jsonEsc(const char* s) {
  String r;
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') r += '\\';
    if ((uint8_t)*s >= 0x20) r += *s;
  }
  return r;
}

void sendPing() {
  String url = cfg.monUrl;
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += F("/api/ping");
  String body = String(F("{\"id\":\"")) + chipId + F("\",\"key\":\"") + jsonEsc(cfg.monKey) +
                F("\",\"ver\":\"" FW_VERSION "\",\"city\":\"") + jsonEsc(cfg.place) +
                F("\",\"up\":") + (millis() / 1000) + F(",\"rssi\":") + WiFi.RSSI() +
                F(",\"heap\":") + ESP.getFreeHeap() + F("}");
  bool tls = url.startsWith(F("https://"));
  WiFiClientSecure sclient;
  WiFiClient pclient;
  if (tls) sclient.setInsecure();
  HTTPClient http;
  http.setTimeout(6000);
  int code = -1;
  String resp;
  if (http.begin(tls ? (WiFiClient&)sclient : pclient, url)) {
    http.addHeader(F("Content-Type"), F("application/json"));
    code = http.POST(body);
    if (code == 200) resp = http.getString();
    http.end();
  }
  Serial.printf("[clock] ping %d heap=%u\n", code, ESP.getFreeHeap());
  struct tm t;
  time_t now = time(nullptr);
  localtime_r(&now, &t);
  char hm[6];
  snprintf(hm, sizeof(hm), "%02d:%02d", t.tm_hour, t.tm_min);
  if (code == 200) {
    monStatus = String(T("на связи, последний сигнал в ", "connected, last ping at ")) + hm;
    int k = resp.indexOf(F("\"key\":\""));
    if (k >= 0) {
      k += 7;
      int e = resp.indexOf('"', k);
      String key = resp.substring(k, e);
      if (e > k && key.length() < sizeof(cfg.monKey) && key != cfg.monKey) {
        strlcpy(cfg.monKey, key.c_str(), sizeof(cfg.monKey));
        saveConfig();
        Serial.println(F("[clock] ping: got new key"));
      }
    }
  } else if (code == 403) {
    monStatus = String(T("сервер не принял ключ (", "server rejected the key (")) + hm + ")";
  } else {
    monStatus = String(T("нет ответа сервера, код ", "no server response, code ")) + code + " (" + hm + ")";
  }
}

String urlEncode(const char* s) {
  String r;
  const char* hex = "0123456789ABCDEF";
  for (; *s; s++) {
    uint8_t c = *s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') r += (char)c;
    else { r += '%'; r += hex[c >> 4]; r += hex[c & 15]; }
  }
  return r;
}

bool jsonNum(const String& s, const char* key, int from, float& out) {
  String k = String('"') + key + "\":";
  int i = s.indexOf(k, from);
  if (i < 0) return false;
  out = s.substring(i + k.length(), i + k.length() + 16).toFloat();
  return true;
}

String jsonStr(const String& s, const char* key, int from) {
  String k = String('"') + key + "\":\"";
  int i = s.indexOf(k, from);
  if (i < 0) return "";
  int a = i + k.length(), b = s.indexOf('"', a);
  return b > a ? s.substring(a, b) : "";
}

// зона IANA ("Europe/Moscow") -> строка POSIX TZ из таблицы tz_db.h
bool lookupPosixTz(const String& iana, char* out, size_t outSize) {
  String key = iana;
  key.replace('/', '_');
  key.replace('-', 'm');   // так в TZ.h: Port-au-Prince -> PortmaumPrince
  key.replace('+', 'p');
  const char* p = TZ_DB;
  while (pgm_read_byte(p)) {
    size_t i = 0;
    while (i < key.length() && pgm_read_byte(p + i) == (uint8_t)key[i]) i++;
    const char* q = p + i;
    bool match = i == key.length() && pgm_read_byte(q) == '\t';
    while (pgm_read_byte(q) && pgm_read_byte(q) != '\t') q++;   // к значению
    if (pgm_read_byte(q) == '\t') q++;
    size_t n = 0;
    while (pgm_read_byte(q) && pgm_read_byte(q) != '\n') {
      if (match && n + 1 < outSize) out[n++] = pgm_read_byte(q);
      q++;
    }
    if (match) { out[n] = 0; return true; }
    p = pgm_read_byte(q) ? q + 1 : q;
  }
  return false;
}

// запасной путь, если зоны нет в таблице: текущее смещение от Open-Meteo (без правил летнего времени)
bool offsetPosixTz(float lat, float lon, char* out, size_t outSize) {
  char url[160];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto&forecast_days=1",
           lat, lon);
  float off;
  if (!jsonNum(httpsGet(url), "utc_offset_seconds", 0, off)) return false;
  int m = (int)off / 60, am = abs(m);
  // в POSIX знак обратный: UTC+3 -> "<+03>-3"
  if (am % 60) snprintf(out, outSize, "<%c%02d%02d>%c%d:%02d", m >= 0 ? '+' : '-', am / 60, am % 60, m >= 0 ? '-' : '+', am / 60, am % 60);
  else         snprintf(out, outSize, "<%c%02d>%c%d", m >= 0 ? '+' : '-', am / 60, m >= 0 ? '-' : '+', am / 60);
  return true;
}

// город -> координаты и часовой пояс (Open-Meteo Geocoding)
bool geocode(const char* city) {
  String body = httpsGet(String("https://geocoding-api.open-meteo.com/v1/search?count=1&language=") + (cfg.lang ? "en" : "ru") + "&format=json&name=" +
                         urlEncode(city));
  int r = body.indexOf("\"results\"");
  if (r < 0) return false;
  float lat, lon;
  if (!jsonNum(body, "latitude", r, lat) || !jsonNum(body, "longitude", r, lon)) return false;
  String name = jsonStr(body, "name", r), country = jsonStr(body, "country", r), adm = jsonStr(body, "admin1", r);
  String place = name;
  if (adm.length() && adm != name) place += ", " + adm;
  if (country.length()) place += ", " + country;
  cfg.lat = lat;
  cfg.lon = lon;
  strlcpy(cfg.place, place.c_str(), sizeof(cfg.place));

  String zone = jsonStr(body, "timezone", r);
  char posix[48];
  if (zone.length() && lookupPosixTz(zone, posix, sizeof(posix))) {
    strlcpy(cfg.tzName, zone.c_str(), sizeof(cfg.tzName));
    strlcpy(cfg.tz, posix, sizeof(cfg.tz));
  } else if (offsetPosixTz(lat, lon, posix, sizeof(posix))) {
    strlcpy(cfg.tzName, zone.length() ? zone.c_str() : "по смещению", sizeof(cfg.tzName));
    strlcpy(cfg.tz, posix, sizeof(cfg.tz));
  }
  Serial.printf("[clock] geocode '%s' -> %s (%.4f, %.4f) tz=%s %s\n", city, cfg.place, lat, lon, cfg.tzName, cfg.tz);
  return true;
}

// "sunrise":["2026-12-06T08:52"] -> 532 (минуты от полуночи)
int isoMinutes(const String& body, const char* key) {
  int i = body.indexOf(String('"') + key + "\":[\"");
  if (i < 0) return -1;
  int tpos = body.indexOf('T', i + strlen(key) + 4);
  if (tpos < 0 || tpos + 5 >= (int)body.length()) return -1;
  return body.substring(tpos + 1, tpos + 3).toInt() * 60 + body.substring(tpos + 4, tpos + 6).toInt();
}

// код погоды WMO -> слово на выбранном языке
struct WeatherWord { uint8_t from, to; const char* ru; const char* en; };
const WeatherWord WORDS[] = {
  {0, 0,   "ясно",                  "clear"},
  {1, 1,   "малооблачно",           "mostly clear"},
  {2, 2,   "переменная облачность", "partly cloudy"},
  {3, 3,   "пасмурно",              "overcast"},
  {45, 48, "туман",                 "fog"},
  {51, 55, "морось",                "drizzle"},
  {56, 57, "ледяная морось",        "freezing drizzle"},
  {61, 61, "небольшой дождь",       "light rain"},
  {63, 63, "дождь",                 "rain"},
  {65, 65, "сильный дождь",         "heavy rain"},
  {66, 67, "ледяной дождь",         "freezing rain"},
  {71, 71, "небольшой снег",        "light snow"},
  {73, 73, "снег",                  "snow"},
  {75, 75, "сильный снег",          "heavy snow"},
  {77, 77, "снежная крупа",         "snow grains"},
  {80, 81, "ливень",                "showers"},
  {82, 82, "сильный ливень",        "heavy showers"},
  {85, 86, "снегопад",              "snow showers"},
  {95, 95, "гроза",                 "thunderstorm"},
  {96, 99, "гроза с градом",        "thunderstorm with hail"},
};

const char* weatherWord() {
  if (weatherCode < 0) return "";
  for (const auto& w : WORDS)
    if (weatherCode >= w.from && weatherCode <= w.to) return cfg.lang ? w.en : w.ru;
  return "";
}

// код погоды WMO -> иконка
int weatherIcon() {
  int c = weatherCode;
  if (c < 0) return -1;
  if (c == 0) return isDay ? IC_SUN : IC_MOON;
  if (c <= 2) return isDay ? IC_PART : IC_CLOUD;
  if (c == 3) return IC_CLOUD;
  if (c == 45 || c == 48) return IC_FOG;
  if ((c >= 71 && c <= 77) || c == 85 || c == 86) return IC_SNOW;
  if (c >= 95) return IC_STORM;
  return IC_RAIN;   // морось 51–57, дождь 61–67, ливни 80–82
}

bool fetchWeather() {
  char url[160];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,weather_code,is_day&daily=sunrise,sunset&timezone=auto&forecast_days=1",
           cfg.lat, cfg.lon);
  String body = httpsGet(url);
  int c = body.indexOf("\"current\":{");
  float t, code, day;
  if (c < 0 || !jsonNum(body, "temperature_2m", c, t)) return false;
  tempC = t;
  tempValid = true;
  tempTime = time(nullptr);
  weatherCode = jsonNum(body, "weather_code", c, code) ? (int)code : -1;
  isDay = jsonNum(body, "is_day", c, day) ? day > 0.5f : true;
  sunriseMin = isoMinutes(body, "sunrise");
  sunsetMin = isoMinutes(body, "sunset");
  Serial.printf("[clock] temp %.1f C code=%d day=%d sun %d..%d\n", t, weatherCode, isDay, sunriseMin, sunsetMin);
  return true;
}

String tempText(bool withC = true) {
  int t = (int)lroundf(tempC);
  char b[16];
  snprintf(b, sizeof(b), t > 0 ? "+%d°%s" : "%d°%s", t, withC ? "C" : "");
  return b;
}

String hhmm(int m) {
  char b[8];
  snprintf(b, sizeof(b), "%02d:%02d", m / 60, m % 60);
  return b;
}

// ================= обновление из GitHub Releases =================
void otaProgress(int cur, int total) {
  static int lastPct = -1;
  int pct = total > 0 ? (int)((int64_t)cur * 100 / total) : 0;
  int dots = pct * WIDTH / 100;
  if (dots != lastPct) { lastPct = dots; statusScreen("update", dots, true); }
}

void otaScheduleRetry() {
  if (otaRetries >= OTA_MAX_RETRIES) { otaRetryAt = 0; return; }
  otaRetries++;
  otaRetryAt = millis() + OTA_RETRY_MS;
  if (!otaRetryAt) otaRetryAt = 1;
  otaStatus += T(", повтор через 30 минут", ", retrying in 30 minutes");
}

// Проверка и загрузка обновления идут сразу после старта, до веб-сервера и mDNS:
// HTTPS-загрузке нужно ~25 КБ ОЗУ одним куском, а после часов работы память дробится.
// Поэтому плановая проверка, повтор и кнопка не проверяют сами, а перезагружают часы с пометкой в файле.
void otaRebootForCheck(bool manual, uint8_t retries) {
  File f = LittleFS.open(OTA_FILE, "w");
  if (f) { f.printf("%d %u\n", manual, retries); f.close(); }
  Serial.printf("[clock] reboot for update check (manual=%d, retry=%u)\n", manual, retries);
  statusScreen("update", 0);
  delay(300);
  ESP.restart();
}

void checkUpdate(bool manual) {
  otaRetryAt = 0;
  String base = String("https://github.com/") + GH_REPO + "/releases/latest/download/";
  String latest = httpsGet(base + "version.txt");
  latest.trim();
  if (!latest.length() || latest.length() > 32) {
    otaStatus = T("не удалось проверить (нет связи с GitHub)", "check failed (can't reach GitHub)");
    otaScheduleRetry();
    return;
  }
  otaRetries = 0;
  if (latest == FW_VERSION) { otaStatus = String(T("установлена последняя версия ", "up to date, ")) + latest; return; }
  if (!manual && strcmp(FW_VERSION, "dev") == 0) {
    otaStatus = String(T("dev-сборка, автообновление выключено; в релизе ", "dev build, auto-update off; latest release ")) + latest;
    return;
  }
  Serial.printf("[clock] OTA %s -> %s\n", FW_VERSION, latest.c_str());
  statusScreen("update", 0);
  WiFiClientSecure client;
  client.setInsecure();
  ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  ESPhttpUpdate.rebootOnUpdate(true);
  ESPhttpUpdate.onProgress(otaProgress);
  t_httpUpdate_return r = ESPhttpUpdate.update(client, base + "firmware.bin");
  // сюда попадаем только при ошибке или если обновлять нечего
  otaStatus = String(T("ошибка обновления до ", "update to ")) + latest + T(": ", " failed: ") + ESPhttpUpdate.getLastErrorString();
  Serial.printf("[clock] OTA failed (%d): %s\n", (int)r, ESPhttpUpdate.getLastErrorString().c_str());
  otaScheduleRetry();
  forceRedraw = true;
}

// ================= веб-настройки =================
String esc(const String& s) {
  String r;
  for (char c : s) {
    if (c == '&') r += "&amp;"; else if (c == '<') r += "&lt;"; else if (c == '>') r += "&gt;";
    else if (c == '"') r += "&quot;"; else r += c;
  }
  return r;
}

String rangeInput(const char* name, const __FlashStringHelper* label, int v) {
  return String("<label>") + label + ": <b id=" + name + "V>" + v + "</b><br><input type=range style='width:100%' name=" +
         name + " min=" + BR_MIN + " max=15 value=" + v + "></label>";
}

String numInput(const char* name, int v, int mn, int mx) {
  return String("<input type=number name=") + name + " min=" + mn + " max=" + mx + " value=" + v + ">";
}


// общая шапка страниц: тёмная тема
void pageHead(String& h) {
  h += F("<!doctype html><html lang=");
  h += T("ru", "en");
  h += F("><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
         "<meta name=theme-color content='#121212'><title>");
  h += T("Часы", "Clock");
  h += F("</title><style>"
         ":root{color-scheme:dark}"
         "body{font-family:system-ui,sans-serif;max-width:480px;margin:0 auto;padding:16px;background:#121212;color:#e6e6e6}"
         "h2{color:#fff}fieldset{border:1px solid #333;border-radius:8px;margin:0 0 14px;background:#1c1c1c}legend{color:#bbb}"
         "label{display:block;margin:8px 0}input,select{font-size:16px;padding:6px;box-sizing:border-box;"
         "background:#2a2a2a;color:#eee;border:1px solid #444;border-radius:6px}"
         "input[type=text],select{width:100%}input[type=number]{width:70px}input[type=range]{accent-color:#3b82f6;padding:0;border:0;background:none}"
         "input[type=checkbox],input[type=radio]{accent-color:#3b82f6}"
         "button{font-size:17px;padding:10px 18px;border:0;border-radius:8px;background:#2563eb;color:#fff}"
         ".msg{padding:10px;border-radius:8px;background:#3a3000;color:#ffe9a6;margin-bottom:12px}.s{color:#9a9a9a;font-size:14px}"
         ".top{display:flex;align-items:center;justify-content:space-between;gap:12px}.top select{width:auto}"
         "</style></head><body>");
}

void handleRoot() {
  String h;
  h.reserve(7000);
  pageHead(h);
  // язык — в самом верху, меняется сразу
  h += String("<div class=top><h2>") + T("Часы", "Clock") + "</h2><select aria-label='Language' "
       "onchange=\"fetch('/lang?v='+this.value,{method:'POST'}).then(function(){location.reload()})\">"
       "<option value=0" + (cfg.lang == 0 ? " selected" : "") + ">Русский</option>"
       "<option value=1" + (cfg.lang == 1 ? " selected" : "") + ">English</option></select></div>";
  if (lastMsg.length()) { h += "<div class=msg>" + esc(lastMsg) + "</div>"; lastMsg = ""; }

  h += "<p class=s>";
  if (tempValid) {
    struct tm lt;
    localtime_r(&tempTime, &lt);
    char tb[8];
    strftime(tb, sizeof(tb), "%H:%M", &lt);
    h += String(T("Сейчас ", "Now ")) + esc(tempText()) + " (" + esc(cfg.place) + T(", обновлено в ", ", updated at ") + tb + ")";
  } else {
    h += T("Температура ещё не получена", "No temperature yet");
  }
  h += "<br>IP " + WiFi.localIP().toString() + ", Wi-Fi " + esc(WiFi.SSID()) + "</p>";
  h += String("<p class=s>") + T("Прошивка ", "Firmware ") + FW_VERSION + T(". Обновления: ", ". Updates: ") +
       esc(otaStatus.length() ? otaStatus : String(T("ещё не проверялось", "not checked yet"))) +
       "<form method=post action=/ota style='margin:0 0 14px'><button type=submit>" +
       T("Проверить обновления", "Check for updates") + "</button></form></p>";

  h += F("<form method=post action=/save>");
  h += String("<fieldset><legend>") + T("Шрифт (U8g2)", "Font (U8g2)") + "</legend><label><select name=font>";
  for (uint8_t i = 0; i < FONT_COUNT; i++) {
    h += "<option value=" + String(i) + (i == cfg.font ? " selected>" : ">") + esc(FONTS[i].name) + "</option>";
  }
  h += String("</select></label><span class=s>") +
       T("Только шрифты высотой до 8 пикселей. Применяется сразу после сохранения.",
         "Only fonts up to 8 pixels high. Applied right after saving.") + "</span>";
  h += String("<label>") + T("Смена цифр", "Digit change") + "<br><select name=anim>";
  const char* ANIMS_RU[] = {"без анимации", "уезжают вверх", "уезжают вниз", "рассыпаются"};
  const char* ANIMS_EN[] = {"no animation", "slide up", "slide down", "dissolve"};
  for (uint8_t i = 0; i < 4; i++)
    h += "<option value=" + String(i) + (i == cfg.anim ? " selected>" : ">") + (cfg.lang ? ANIMS_EN[i] : ANIMS_RU[i]) + "</option>";
  h += F("</select></label></fieldset>");

  h += String("<fieldset><legend>") + T("Город", "City") + "</legend>";
  h += "<label><input type=text name=city value=\"" + esc(cfg.city) + "\"></label>";
  h += String("<span class=s>") + T("Найден: ", "Found: ") + esc(cfg.place) + "<br>" + T("Часовой пояс: ", "Time zone: ") +
       esc(cfg.tzName) + " (" + esc(cfg.tz) + ")<br>" +
       T("По городу определяются температура и часовой пояс. Если нашёлся не тот город, уточни: «Киров, Кировская».",
         "The city sets both the temperature and the time zone. If the wrong city is found, add the region: “Portland, Oregon”.") +
       "</span>";
  h += String(F("<label><input type=checkbox name=scroll value=1")) + (cfg.scroll ? " checked" : "") + "> " +
       T("бегущая строка с датой раз в минуту", "scrolling date line once a minute") + "</label>";
  h += String(F("<label><input type=checkbox name=scrollNight value=1")) + (cfg.scrollNight ? " checked" : "") + "> " +
       T("бегущая строка и ночью", "scrolling line at night too") + "</label>";
  h += String("<label><input type=checkbox name=dateWeather value=1") + (cfg.dateWeather ? " checked" : "") + "> " +
       T("погода в бегущей строке после даты: «Вс, 6 декабря, снег, -5°C»",
         "weather in the scrolling line after the date: “Sun, 6 Dec, snow, -5°C”") + "</label>";
  h += String("<label><input type=checkbox name=showTemp value=1") + (cfg.showTemp ? " checked" : "") + "> " +
       T("отдельный экран с температурой (на 15–19 и 45–49 секундах)",
         "separate temperature screen (at seconds 15–19 and 45–49)") + "</label>";
  h += String("<label><input type=checkbox name=icons value=1") + (cfg.icons ? " checked" : "") + "> " +
       T("с иконкой погоды", "with a weather icon") + "</label></fieldset>";

  h += String("<fieldset><legend>") + T("Яркость", "Brightness") + "</legend>";
  h += rangeInput("brDay", T("Днём", "Day"), cfg.brDay);
  h += String("<label><input type=checkbox name=nightOn value=1") + (cfg.nightOn ? " checked" : "") + "> " +
       T("отдельная ночная яркость", "separate night brightness") + "</label>";
  h += rangeInput("brNight", T("Ночью", "Night"), cfg.brNight);
  h += String("<small>") + T("Значения ниже 0 — программное затемнение, возможно лёгкое мерцание.",
                           "Values below 0 use software dimming and may flicker slightly.") + "</small>";
  h += String("<label><input type=radio name=nightMode value=1") + (cfg.nightMode == 1 ? " checked" : "") + "> " +
       T("ночь — от заката до восхода", "night is from sunset to sunrise") +
       (sunriseMin >= 0 ? String(T(" (сегодня восход ", " (today sunrise ")) + hhmm(sunriseMin) + T(", закат ", ", sunset ") +
                          hhmm(sunsetMin) + ")" : String("")) + "</label>";
  h += String("<label><input type=radio name=nightMode value=0") + (cfg.nightMode == 0 ? " checked" : "") + "> " +
       T("ночь по часам: с ", "night by the clock: from ") + numInput("nightFrom", cfg.nightFrom, 0, 23) +
       T(" до ", " to ") + numInput("nightTo", cfg.nightTo, 0, 23) + T(" ч", " h") + "</label>";
  h += String("<span class=s>") + T("Пока двигаешь ползунок, часы показывают эту яркость. Сохранить — кнопкой внизу.",
                                     "While you move a slider, the clock shows that brightness. Save with the button below.") +
       "</span></fieldset>";

  h += String("<fieldset><legend>") + T("Прочее", "Other") + "</legend>";
  h += String("<label><input type=checkbox name=flipX value=1") + (cfg.flipX ? " checked" : "") + "> " +
       T("отразить по горизонтали", "mirror horizontally") + "</label>";
  h += String("<label><input type=checkbox name=flipY value=1") + (cfg.flipY ? " checked" : "") + "> " +
       T("отразить по вертикали", "mirror vertically") + "</label>";
  h += String("</fieldset><button type=submit>") + T("Сохранить", "Save") + "</button></form>"
       "<script>document.querySelectorAll('input[type=range]').forEach(function(r){"
       "var o=document.getElementById(r.name+'V');r.addEventListener('input',function(){o.textContent=r.value;"
       "fetch('/bright?v='+r.value)})})</script></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

// скрытая страница мониторинга: http://clock.local/mon — ссылки на неё нет
void handleMon() {
  String h;
  h.reserve(2500);
  pageHead(h);
  h += String(F("<h2>")) + T("Мониторинг", "Monitoring") + F("</h2>");
  if (lastMsg.length()) { h += "<div class=msg>" + esc(lastMsg) + "</div>"; lastMsg = ""; }
  h += String(F("<form method=post action=/mon><fieldset><span class=s>ID: <b>")) + chipId + "</b><br>" +
       T("Адрес сервера, куда часы раз в 5 минут сообщают, что работают. Пусто — выключено.",
         "Server the clock reports to every 5 minutes. Empty — off.") + F("</span>");
  h += String(F("<label><input type=text name=monUrl placeholder='https://...' value=\"")) + esc(cfg.monUrl) + F("\"></label>");
  if (*cfg.monUrl)
    h += String(F("<span class=s>")) + (monStatus.length() ? monStatus : String(T("ещё не отправлялся", "not sent yet"))) +
         (*cfg.monKey ? T(", ключ получен", ", key received") : T(", ключа ещё нет", ", no key yet")) + F("</span>");
  h += String(F("</fieldset><button type=submit>")) + T("Сохранить", "Save") + F("</button></form><p><a href=/ style='color:#9ab'>") +
       T("← к настройкам", "← back to settings") + F("</a></p></body></html>");
  server.send(200, "text/html; charset=utf-8", h);
}

void handleMonSave() {
  String mu = server.arg("monUrl");
  mu.trim();
  if (mu.length() && mu.indexOf("://") < 0) mu = String(F("https://")) + mu;   // адрес без схемы — считаем HTTPS
  if (mu != cfg.monUrl) {
    strlcpy(cfg.monUrl, mu.c_str(), sizeof(cfg.monUrl));
    monStatus = "";
    pingDue = true;
    saveConfig();
  }
  lastMsg = T("Сохранено", "Saved");
  server.sendHeader("Location", "/mon");
  server.send(303);
}

void handleLang() {
  uint8_t l = server.arg("v") == "1" ? 1 : 0;
  if (l != cfg.lang) {
    cfg.lang = l;
    saveConfig();
    forceRedraw = true;
  }
  server.send(204);
}

void handleSave() {
  int f = server.arg("font").toInt();
  if (f >= 0 && f < FONT_COUNT) cfg.font = f;
  cfg.showTemp = server.hasArg("showTemp");
  cfg.dateWeather = server.hasArg("dateWeather");
  cfg.scroll = server.hasArg("scroll");
  cfg.scrollNight = server.hasArg("scrollNight");
  cfg.flipX = server.hasArg("flipX");
  cfg.flipY = server.hasArg("flipY");
  cfg.brDay = constrain(server.arg("brDay").toInt(), BR_MIN, 15);
  cfg.brNight = constrain(server.arg("brNight").toInt(), BR_MIN, 15);
  cfg.nightFrom = constrain(server.arg("nightFrom").toInt(), 0, 23);
  cfg.nightTo = constrain(server.arg("nightTo").toInt(), 0, 23);

  cfg.nightOn = server.hasArg("nightOn");
  cfg.nightMode = server.arg("nightMode") == "0" ? 0 : 1;
  cfg.icons = server.hasArg("icons");
  cfg.anim = constrain(server.arg("anim").toInt(), 0, 3);
  previewUntil = 0;


  String city = server.arg("city");
  city.trim();
  lastMsg = T("Сохранено", "Saved");
  if (city.length() && city != cfg.city) {
    String oldTz = cfg.tz;
    if (geocode(city.c_str())) {
      strlcpy(cfg.city, city.c_str(), sizeof(cfg.city));
      tempValid = false;
      weatherDue = true;
      if (oldTz != cfg.tz) configTime(cfg.tz, NTP1, NTP2);
    } else {
      lastMsg = String(T("Город «", "City “")) + city + T("» не найден, оставлен прежний", "” not found, kept the previous one");
    }
  }
  saveConfig();
  forceRedraw = true;
  lastIntensity = 99;
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleBright() {
  previewBright = constrain(server.arg("v").toInt(), BR_MIN, 15);
  previewUntil = millis() + 5000;
  setIntensity(previewBright);
  server.send(204);
}

void handleOta() {
  otaRequested = true;
  lastMsg = T("Часы перезагрузятся и проверят обновления. Если есть новая версия, пойдут проценты. Обнови страницу через минуту.",
              "The clock restarts and checks for updates. If there's a new version, it shows progress. Reload this page in a minute.");
  server.sendHeader("Location", "/");
  server.send(303);
}

// ================= Wi-Fi =================
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  // сначала сами подключаемся к сохранённой сети — с точками на экране
  if (WiFi.SSID().length()) {
    WiFi.begin();
    uint32_t t0 = millis();
    int dots = 0;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
      statusScreen("connect", dots);
      dots = dots >= STATUS_DOTS ? 0 : dots + 1;
      delay(250);
    }
    if (WiFi.status() == WL_CONNECTED) {
      statusScreen("connect", STATUS_DOTS);
      delay(300);
      return;
    }
  }
  // не вышло или сети нет — WiFiManager: ещё попытка, потом точка доступа Clock-Setup
  WiFiManager wm;
  wm.setAPCallback([](WiFiManager*) { showCentered("AP"); });
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(PORTAL_TIMEOUT);
  wm.setTitle("Clock");
  statusScreen("connect", 0);
  if (!wm.autoConnect(AP_NAME)) {     // никто не настроил за PORTAL_TIMEOUT — пробуем заново
    showCentered("noWiFi");
    delay(2000);
    ESP.restart();
  }
  statusScreen("connect", STATUS_DOTS);
  delay(300);
}

bool timeValid(const tm& t) { return t.tm_year + 1900 >= 2024; }

// ================= setup / loop =================
void setup() {
  Serial.begin(115200);
  delay(100);
  snprintf(chipId, sizeof(chipId), "%06x", ESP.getChipId());
  Serial.printf("\n[clock] boot, firmware %s, id %s\n", FW_VERSION, chipId);

  mx.begin();
  mx.control(MD_MAX72XX::UPDATE, MD_MAX72XX::OFF);   // обновляем матрицу вручную через mx.update()
  LittleFS.begin();
  loadConfig();
  setIntensity(max<int>(cfg.brDay, 0));   // затемнение включаем только из loop, не во время OTA
  Serial.printf("[clock] tz=%s font=%s city=%s\n", cfg.tz, FONTS[cfg.font].name, cfg.city);

  connectWiFi();
  Serial.printf("[clock] wifi ssid=%s ip=%s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  WiFi.setAutoReconnect(true);
  configTime(cfg.tz, NTP1, NTP2);

  // проверка обновлений при каждом старте — пока память свободна и не раздроблена
  bool manual = false;
  if (File f = LittleFS.open(OTA_FILE, "r")) {
    manual = f.parseInt();
    otaRetries = f.parseInt();
    f.close();
    LittleFS.remove(OTA_FILE);
  }
  Serial.printf("[clock] update check at boot, heap=%u\n", ESP.getFreeHeap());
  checkUpdate(manual);

  if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/ota", HTTP_POST, handleOta);
  server.on("/bright", HTTP_GET, handleBright);
  server.on("/lang", HTTP_POST, handleLang);
  server.on("/mon", HTTP_GET, handleMon);
  server.on("/mon", HTTP_POST, handleMonSave);
  server.begin();
  Serial.printf("[clock] settings: http://%s.local/ or http://%s/\n", HOSTNAME, WiFi.localIP().toString().c_str());
}

void loop() {
  server.handleClient();
  MDNS.update();

  time_t now = time(nullptr);
  tm t;
  localtime_r(&now, &t);

  static uint32_t lastLog = 0;
  if (millis() - lastLog > 30000) {
    lastLog = millis();
    Serial.printf("[clock] %04d-%02d-%02d %02d:%02d:%02d wifi=%d temp=%s heap=%u\n", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, WiFi.status() == WL_CONNECTED,
                  tempValid ? String(tempC, 1).c_str() : "-", ESP.getFreeHeap());
  }

  if (!timeValid(t)) {
    if (shown != "--:--") { shown = "--:--"; showCentered(shown); }
    return;
  }

  // погода: раз в 10 минут, при ошибке — повтор через минуту; не во время бегущей строки
  bool needWeather = cfg.showTemp || (cfg.scroll && cfg.dateWeather) || (cfg.nightOn && cfg.nightMode == 1);
  if (mode != M_SCROLL && needWeather && WiFi.status() == WL_CONNECTED &&
      (weatherDue || millis() - lastWeatherTry > (tempValid ? WEATHER_PERIOD : 60000UL))) {
    lastWeatherTry = millis();
    weatherDue = false;
    fetchWeather();
  }

  // мониторинг: раз в 5 минут; не во время бегущей строки и не рядом с её стартом на 30-й секунде
  if (*cfg.monUrl && mode != M_SCROLL && WiFi.status() == WL_CONNECTED && (t.tm_sec < 25 || t.tm_sec > 35) &&
      (pingDue || millis() - lastPing > PING_PERIOD)) {
    lastPing = millis();
    pingDue = false;
    sendPing();
  }

  // обновления: по кнопке, повтор после сбоя и раз в сутки — через перезагрузку (см. otaRebootForCheck)
  if (mode != M_SCROLL && WiFi.status() == WL_CONNECTED) {
    if (otaRequested) {
      delay(300);                                  // дать странице получить ответ
      otaRebootForCheck(true, 0);
    } else if (otaRetryAt && (int32_t)(millis() - otaRetryAt) >= 0) {
      otaRebootForCheck(false, otaRetries);
    } else if (t.tm_hour == OTA_HOUR && t.tm_min == OTA_MIN && otaLastDay != t.tm_yday && millis() > 120000) {
      otaLastDay = t.tm_yday;
      otaRebootForCheck(false, 0);
    }
  }

  bool night;
  if (cfg.nightMode == 1 && sunriseMin >= 0 && sunsetMin >= 0) {
    int nowMin = t.tm_hour * 60 + t.tm_min;
    night = nowMin < sunriseMin || nowMin >= sunsetMin;
  } else {
    night = (cfg.nightFrom > cfg.nightTo) ? (t.tm_hour >= cfg.nightFrom || t.tm_hour < cfg.nightTo)
                                          : (t.tm_hour >= cfg.nightFrom && t.tm_hour < cfg.nightTo);
  }
  if (previewUntil && (int32_t)(millis() - previewUntil) < 0) setIntensity(previewBright);
  else setIntensity(cfg.nightOn && night ? cfg.brNight : cfg.brDay);

  if (mode == M_SCROLL) {
    if (millis() - scrollLast >= SCROLL_STEP_MS) {
      scrollLast = millis();
      scrollStep();
      if (++scrollOff > scrollEnd) { mode = M_TIME; forceRedraw = true; }
    }
    return;
  }

  // дата бегущей строкой на 30-й секунде
  if (cfg.scroll && (cfg.scrollNight || !night) && t.tm_sec == 30 && lastScrollMin != t.tm_min) {
    lastScrollMin = t.tm_min;
    String line = String(DOW[cfg.lang][t.tm_wday]) + ", " + t.tm_mday + " " + MON[cfg.lang][t.tm_mon];
    const uint8_t* textFont = cfg.lang ? FONTS[cfg.font].font : FONTS[cfg.font].cyr;   // для английского хватает основного
    if (cfg.dateWeather && tempValid) {
      const char* w = weatherWord();
      if (*w) line += String(", ") + w;
      startScroll(line + ", ", textFont, tempText(true), FONTS[cfg.font].font);
    } else {
      startScroll(line, textFont);
    }
    shown = "";
    return;
  }

  String want;
  int icon = -1;
  bool tempSlot = (t.tm_sec >= 15 && t.tm_sec < 20) || (t.tm_sec >= 45 && t.tm_sec < 50);
  if (cfg.showTemp && tempValid && tempSlot) {
    mode = M_TEMP;
    icon = cfg.icons ? weatherIcon() : -1;
    want = tempText(icon < 0);
    if (icon >= 0) want = "\x01" + want;   // метка, чтобы смена иконки тоже перерисовывала
  } else {
    mode = M_TIME;
    char b[8];
    snprintf(b, sizeof(b), "%02d:%02d", t.tm_hour, t.tm_min);
    want = b;
  }
  if (forceRedraw || want != shown) {
    String text = icon >= 0 ? want.substring(1) : want;
    uint8_t nxt[WIDTH];
    renderText(text, icon, nxt);
    if (forceRedraw) {
      outCols(nxt);                     // после смены настроек — сразу, без анимации
    } else {
      bool mask[WIDTH];
      changedMask(shown, want, mask);
      animateTo(nxt, mask);
    }
    forceRedraw = false;
    shown = want;
  }
}
