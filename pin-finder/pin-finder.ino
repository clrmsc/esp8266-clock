/*
  Поиск пинов MAX7219 на ESP8266.

  Фаза 1 (DIN/CLK): перебирает пары пинов. Все остальные пины одновременно
  дёргаются как CS, поэтому настоящий CS сработает при любой паре.
  На правильной паре матрица ВСЯ загорится на 2 с и погаснет — в этот момент
  нажми FLASH.
  Фаза 2 (CS): перебирает оставшиеся пины по одному. Матрица снова мигнёт
  на правильном — нажми FLASH ещё раз.
  Итог печатается в Serial (115200) и матрица дальше мигает раз в 2 с.

  Кнопка FLASH = GPIO0 (D3), поэтому D3 в переборе не участвует.
*/

const uint8_t PINS[]  = {D0, D1, D2, D4, D5, D6, D7, D8};
const char*   NAMES[] = {"D0", "D1", "D2", "D4", "D5", "D6", "D7", "D8"};
const uint8_t N = sizeof(PINS);
const uint8_t MODULES = 8;          // с запасом: лишние копии просто уходят дальше по цепочке
const uint8_t BTN = 0;
const uint16_t LIT_MS = 2000, DARK_MS = 1000;

int dinIdx = -1, clkIdx = -1, csIdx = -1;

void shift16(uint8_t din, uint8_t clk, uint16_t v) {
  for (int b = 15; b >= 0; b--) {
    digitalWrite(din, (v >> b) & 1);
    delayMicroseconds(2);
    digitalWrite(clk, HIGH);
    delayMicroseconds(2);
    digitalWrite(clk, LOW);
  }
}

// csMask — биты индексов в PINS, которые дёргаем как CS/LOAD
void sendReg(int din, int clk, uint16_t csMask, uint8_t reg, uint8_t val) {
  for (uint8_t i = 0; i < N; i++) if (csMask & (1 << i)) digitalWrite(PINS[i], LOW);
  digitalWrite(PINS[clk], LOW);
  for (uint8_t m = 0; m < MODULES; m++) shift16(PINS[din], PINS[clk], (reg << 8) | val);
  delayMicroseconds(2);
  for (uint8_t i = 0; i < N; i++) if (csMask & (1 << i)) digitalWrite(PINS[i], HIGH);  // фронт LOAD
}

void testOn(int din, int clk, uint16_t mask)  { sendReg(din, clk, mask, 0x0F, 1); }
void testOff(int din, int clk, uint16_t mask) {
  sendReg(din, clk, mask, 0x0F, 0);
  sendReg(din, clk, mask, 0x0C, 1);       // выйти из shutdown
  sendReg(din, clk, mask, 0x09, 0);       // без декодера
  sendReg(din, clk, mask, 0x0B, 7);       // все 8 строк
  sendReg(din, clk, mask, 0x0A, 2);       // яркость
  for (uint8_t r = 1; r <= 8; r++) sendReg(din, clk, mask, r, 0);
}

// ждёт ms миллисекунд; true, если за это время нажали FLASH
bool waitPress(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (digitalRead(BTN) == LOW) {
      delay(30);
      if (digitalRead(BTN) == LOW) {
        while (digitalRead(BTN) == LOW) delay(10);
        return true;
      }
    }
    delay(5);
    yield();
  }
  return false;
}

bool step(int din, int clk, uint16_t mask) {
  testOn(din, clk, mask);
  bool p = waitPress(LIT_MS);
  testOff(din, clk, mask);
  return p || waitPress(DARK_MS);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  pinMode(BTN, INPUT_PULLUP);
  for (uint8_t i = 0; i < N; i++) { pinMode(PINS[i], OUTPUT); digitalWrite(PINS[i], HIGH); }
  Serial.println(F("\n[finder] start, phase 1: DIN/CLK"));

  uint16_t all = (1 << N) - 1;
  while (dinIdx < 0) {
    for (int d = 0; d < N && dinIdx < 0; d++)
      for (int c = 0; c < N && dinIdx < 0; c++) {
        if (d == c) continue;
        Serial.printf("[finder] p1 DIN=%s CLK=%s\n", NAMES[d], NAMES[c]);
        if (step(d, c, all & ~(1 << d) & ~(1 << c))) {
          dinIdx = d; clkIdx = c;
          Serial.printf("[finder] PRESS p1 -> DIN=%s CLK=%s\n", NAMES[d], NAMES[c]);
        }
      }
    if (dinIdx < 0) Serial.println(F("[finder] p1 loop again"));
  }

  Serial.println(F("[finder] phase 2: CS"));
  while (csIdx < 0) {
    for (int s = 0; s < N && csIdx < 0; s++) {
      if (s == dinIdx || s == clkIdx) continue;
      Serial.printf("[finder] p2 CS=%s\n", NAMES[s]);
      if (step(dinIdx, clkIdx, 1 << s)) {
        csIdx = s;
        Serial.printf("[finder] PRESS p2 -> CS=%s\n", NAMES[s]);
      }
    }
    if (csIdx < 0) Serial.println(F("[finder] p2 loop again"));
  }
}

void loop() {
  Serial.printf("[finder] RESULT DIN=%s CLK=%s CS=%s\n", NAMES[dinIdx], NAMES[clkIdx], NAMES[csIdx]);
  testOn(dinIdx, clkIdx, 1 << csIdx);
  delay(1000);
  testOff(dinIdx, clkIdx, 1 << csIdx);
  delay(1000);
}
