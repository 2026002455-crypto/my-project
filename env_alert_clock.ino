/*
 * 쾌적도/불쾌지수 기반 환경 알림 시계
 * Board : ESP8266 (NodeMCU 계열, Arduino core for ESP8266)
 *
 * 필요 라이브러리 (라이브러리 매니저)
 *   - DHT sensor library (Adafruit)  + Adafruit Unified Sensor
 *   - LiquidCrystal            (병렬 LCD, Arduino IDE 기본 포함)
 *   - LiquidCrystal_I2C        (I2C LCD를 쓸 때만, Frank de Brabander)
 *
 * 구조: delay()를 쓰지 않고 millis() 기반으로
 *       [시계 갱신] [센서 읽기/판정] [부저 패턴] [Supabase 전송 큐] 를 loop()에서 번갈아 처리
 */

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <DHT.h>
#include "secrets.h"

// ============================================================
// 1) 하드웨어 선택 / 핀 설정  (PCB 배선에 맞게 여기만 수정)
// ============================================================

// LCD 방식 선택: 0 = 병렬(4-bit, 16핀 LCD)  /  1 = I2C 백팩(PCF8574)
#define USE_I2C_LCD 1

#if USE_I2C_LCD
  // ---- I2C LCD ----
  #include <Wire.h>
  #include <LiquidCrystal_I2C.h>
  #define LCD_I2C_ADDR 0x27          // 안 보이면 0x3F 시도
  #define PIN_I2C_SDA  D2            // GPIO4
  #define PIN_I2C_SCL  D1            // GPIO5
  LiquidCrystal_I2C lcd(LCD_I2C_ADDR, 16, 2);
#else
  // ---- 병렬 LCD (HD44780, 4-bit 모드, RW는 GND에 연결) ----
  #include <LiquidCrystal.h>
  #define PIN_LCD_RS  D0             // GPIO16
  #define PIN_LCD_E   D1             // GPIO5
  #define PIN_LCD_D4  D2             // GPIO4
  #define PIN_LCD_D5  D5             // GPIO14
  #define PIN_LCD_D6  D6             // GPIO12
  #define PIN_LCD_D7  D7             // GPIO13
  LiquidCrystal lcd(PIN_LCD_RS, PIN_LCD_E, PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7);
#endif

// ---- DHT11 ----
#define PIN_DHT      D4              // GPIO2 (부팅 시 HIGH 필요 -> DHT 모듈의 풀업과 궁합 OK)
#define DHT_TYPE     DHT11
DHT dht(PIN_DHT, DHT_TYPE);

// ---- 부저 ----
#define PIN_BUZZER   D8              // GPIO15 (부팅 시 LOW 필요 -> 부저는 GND쪽으로 연결)
#define BUZZER_PASSIVE 1             // 1 = 패시브 부저(tone), 0 = 액티브 부저(HIGH=ON)
#define BUZZER_FREQ    2000          // 패시브 부저 주파수(Hz)

// ---- 알람 ----
#define ENV_BUZZER     0             // 0 = 부저는 "설정한 알람 시각"에만 울림 / 1 = 환경 경고(DRY·HUMID·HOT) 때도 울림
#ifndef SUPABASE_ALARM_TABLE
  #define SUPABASE_ALARM_TABLE "alarm_settings"   // HTML 페이지가 저장하는 알람 설정 테이블
#endif

// ---- 모드 스위치 (3핀 슬라이드 스위치: 가운데 핀 -> 이 핀, 바깥 핀 하나 -> GND, 나머지 바깥 핀은 비움) ----
#if USE_I2C_LCD
  #define PIN_MODE_SWITCH D5         // GPIO14 (I2C 모드에서는 비어 있음)
#else
  #define PIN_MODE_SWITCH D3         // GPIO0  (주의: 전원 켤 때 스위치가 GND쪽이면 부팅 안 됨 -> 반대쪽에 두고 켜기)
#endif
#define MODE_B_LEVEL   LOW           // 스위치가 GND쪽일 때 "코치 모드". 반대로 쓰려면 HIGH로 변경

// ============================================================
// 2) 판정 기준 / 타이밍 상수
// ============================================================
const float DI_HOT      = 75.0f;     // 불쾌지수 이상이면 HOT (75~: 약 절반이 불쾌)
const float HUM_HIGH    = 70.0f;     // 습도 이상이면 HUMID
const float HUM_LOW     = 30.0f;     // 습도 이하이면 DRY
const uint8_t CONFIRM_COUNT = 2;     // 같은 판정이 연속 N회여야 확정 (DHT11 튐 방지)

const unsigned long SENSOR_INTERVAL_MS   = 3000UL;        // DHT11은 최소 ~1~2초 간격
const unsigned long CLOCK_REFRESH_MS     = 200UL;
const unsigned long SAME_STATUS_COOLDOWN = 10UL * 60UL * 1000UL; // 같은 상태 재알림 간격 (시연 시 20000UL 정도로 줄이기)
const unsigned long ANY_ALERT_MIN_GAP    = 30UL * 1000UL;        // 상태가 바뀌어도 최소 이 간격
const unsigned long POST_RETRY_MS        = 10000UL;
const uint8_t       POST_MAX_TRIES       = 3;
const int           HTTP_TIMEOUT_MS      = 4000;               // POST가 loop를 막는 최대 시간

// 한국 시간 (UTC+9)
const long GMT_OFFSET_SEC = 9 * 3600;

// 컴포트 코치 모드: 게이지가 채워지는 불쾌지수 범위 (왼쪽 끝 = MIN, 오른쪽 끝 = MAX)
const float GAUGE_MIN = 55.0f;
const float GAUGE_MAX = 85.0f;
// 상태별 행동 조언 (LCD 둘째 줄: "DI68 " + 최대 11자)
const char* ADVICE[] = { "Feels good!", "Humidify!", "Open window", "Cool down!" };

// ============================================================
// 3) 상태 정의
// ============================================================
enum Status : uint8_t { ST_GOOD = 0, ST_DRY, ST_HUMID, ST_HOT };
const char* STATUS_NAME[] = { "GOOD", "DRY", "HUMID", "HOT" };

// 상태별 부저 패턴 {횟수, ON(ms), OFF(ms)}
struct BeepPattern { uint8_t count; uint16_t onMs; uint16_t offMs; };
const BeepPattern PATTERNS[] = {
  {0,   0,   0},    // GOOD  : 무음
  {1, 600,   0},    // DRY   : 길게 1번
  {2, 200, 150},    // HUMID : 2번
  {3, 120, 100},    // HOT   : 빠르게 3번
};
const BeepPattern ALARM_PATTERN = {3, 150, 100};   // 알람: 삑삑삑 (1.2초마다 반복)

const unsigned long ALARM_POLL_MS = 15000UL;       // 알람 설정을 Supabase에서 읽어 오는 간격
const unsigned long ALARM_RING_MS = 30000UL;       // 알람이 울리는 최대 시간 (스위치를 움직이면 바로 끔)
const unsigned long MSG_SHOW_MS   = 3000UL;        // 둘째 줄 안내 문구 표시 시간

// 경고 기록 구조체 (함수 선언보다 위에 있어야 컴파일 오류가 없음)
struct AlertRec {
  time_t  ts;
  float   temp, hum, di;
  Status  st;
  char    reason[48];
  uint8_t tries;
};

void drawStatus();   // 앞쪽 선언

// 알람 상태 (Supabase의 alarm_settings 값을 15초마다 받아 옴)
bool alarmEnabled = false, alarmSynced = false, alarmRinging = false;
uint8_t alarmH = 7, alarmM = 0;
unsigned long alarmRingStart = 0, alarmRingLast = 0, lastPollMs = 0;
long alarmFiredKey = -1;                       // 같은 분에 두 번 울리지 않게 하는 표시
char msgBuf[17] = "";                          // 둘째 줄에 잠깐 보여 줄 안내 문구
unsigned long msgUntil = 0;
bool msgActive = false;

// ============================================================
// 4) LCD 출력 헬퍼 (16자 고정폭, 공백 패딩, 바뀔 때만 갱신)
// ============================================================
char lcdCache[2][17];

void lcdInvalidate() { memset(lcdCache, 0, sizeof(lcdCache)); }

void lcdPrintLine(uint8_t row, const char* text) {
  char buf[17];
  memset(buf, ' ', 16);
  buf[16] = '\0';
  size_t n = strlen(text);
  if (n > 16) n = 16;               // 16자 초과분은 잘라서 겹침 방지
  memcpy(buf, text, n);
  if (strcmp(buf, lcdCache[row]) == 0) return;  // 변화 없으면 쓰지 않음 (깜빡임 방지)
  lcd.setCursor(0, row);
  lcd.print(buf);
  strcpy(lcdCache[row], buf);
}

// ============================================================
// 5) 부저: 논블로킹 패턴 상태머신
// ============================================================
bool beepActive = false, beepOn = false;
uint8_t beepLeft = 0;
unsigned long beepT = 0;
BeepPattern curBeep = {0, 0, 0};

void buzzerWrite(bool on) {
#if BUZZER_PASSIVE
  if (on) tone(PIN_BUZZER, BUZZER_FREQ); else noTone(PIN_BUZZER);
#else
  digitalWrite(PIN_BUZZER, on ? HIGH : LOW);
#endif
}

void beepPattern(const BeepPattern& bp) {
  curBeep = bp;
  if (curBeep.count == 0) return;
  beepActive = true;
  beepOn = true;
  beepLeft = curBeep.count;
  beepT = millis();
  buzzerWrite(true);
}

void beepStart(Status s) { beepPattern(PATTERNS[s]); }

void beepUpdate() {
  if (!beepActive) return;
  unsigned long now = millis();
  if (beepOn) {
    if (now - beepT >= curBeep.onMs) {
      buzzerWrite(false);
      beepOn = false;
      beepT = now;
      if (--beepLeft == 0) beepActive = false;
    }
  } else if (now - beepT >= curBeep.offMs) {
    buzzerWrite(true);
    beepOn = true;
    beepT = now;
  }
}

// ============================================================
// 6) Supabase 전송 큐 (경고를 쌓아두고, 여유 있을 때 1건씩 POST)
// ============================================================

#define QUEUE_SIZE 4
AlertRec alertQueue[QUEUE_SIZE];
uint8_t qHead = 0, qCount = 0;
unsigned long nextSendMs = 0;

void enqueueAlert(const AlertRec& r) {
  if (qCount == QUEUE_SIZE) { qHead = (qHead + 1) % QUEUE_SIZE; qCount--; } // 가득 차면 가장 오래된 것 버림
  alertQueue[(qHead + qCount) % QUEUE_SIZE] = r;
  qCount++;
}

bool timeIsValid(time_t t) { return t > 100000; }   // NTP 동기화 전에는 1970년 근처 값

bool postAlert(const AlertRec& r) {
  // --- JSON 만들기 ---
  char tsPart[56] = "";
  if (timeIsValid(r.ts)) {
    struct tm tmv;
    localtime_r(&r.ts, &tmv);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%S+09:00", &tmv);
    snprintf(tsPart, sizeof(tsPart), "\"alert_time\":\"%s\",", tbuf);
  } // 시간이 없으면 생략 -> DB default now()가 채움

  char body[300];
  snprintf(body, sizeof(body),
           "{%s\"temperature\":%.1f,\"humidity\":%.1f,\"discomfort_index\":%.1f,"
           "\"status\":\"%s\",\"reason\":\"%s\",\"device_id\":\"%s\"}",
           tsPart, r.temp, r.hum, r.di, STATUS_NAME[r.st], r.reason, DEVICE_ID);

  // --- HTTPS POST (이 구간은 블로킹: 핸드셰이크 포함 보통 1~2초, 최대 HTTP_TIMEOUT_MS) ---
  WiFiClientSecure client;
  client.setInsecure();                 // 과제용: 인증서 검증 생략 (보고서에 한계로 기재)
  client.setBufferSizes(1024, 512);     // RAM 절약

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  String url = String("https://") + SUPABASE_HOST + "/rest/v1/" + SUPABASE_TABLE;
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("apikey", SUPABASE_ANON_KEY);
  if (strncmp(SUPABASE_ANON_KEY, "eyJ", 3) == 0) {   // 옛 JWT 형식 키일 때만 Authorization 사용
    http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
  }                                                   // sb_publishable_ 키는 apikey 헤더만 사용
  http.addHeader("Prefer", "return=minimal");

  int code = http.POST((uint8_t*)body, strlen(body));
  http.end();

  Serial.printf("[POST] code=%d body=%s\n", code, body);
  return code == 201;                   // Created
}

void sendQueueUpdate() {
  if (qCount == 0) return;
  if (beepActive || alarmRinging) return;                   // 부저(알람)가 끝난 뒤에 전송
  if (WiFi.status() != WL_CONNECTED) return;
  if ((long)(millis() - nextSendMs) < 0) return;

  AlertRec& r = alertQueue[qHead];
  bool ok = postAlert(r);
  nextSendMs = millis() + 500;
  if (ok || ++r.tries >= POST_MAX_TRIES) {                  // 성공했거나 재시도 초과면 큐에서 제거
    if (!ok) Serial.println("[POST] give up");
    qHead = (qHead + 1) % QUEUE_SIZE;
    qCount--;
  } else {
    nextSendMs = millis() + POST_RETRY_MS;
  }
}

// ============================================================
// 6-2) 알람: Supabase에서 설정 읽기 + 시각 비교 + 울리기
// ============================================================
void showMsg(const char* t) {                     // 둘째 줄에 3초간 안내 문구
  strlcpy(msgBuf, t, sizeof(msgBuf));
  msgUntil = millis() + MSG_SHOW_MS;
  msgActive = true;
  lcdPrintLine(1, msgBuf);
}

void alarmStop() {
  alarmRinging = false;
  beepActive = false;
  buzzerWrite(false);
}

// alarm_settings 한 줄을 읽어 와서 alarmH/alarmM/alarmEnabled 갱신. 성공하면 true
bool fetchAlarm() {
  WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(1024, 512);

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  String url = String("https://") + SUPABASE_HOST + "/rest/v1/" + SUPABASE_ALARM_TABLE +
               "?id=eq.1&select=alarm_time,enabled";
  if (!http.begin(client, url)) return false;
  http.addHeader("apikey", SUPABASE_ANON_KEY);
  if (strncmp(SUPABASE_ANON_KEY, "eyJ", 3) == 0) {
    http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
  }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[ALARM] GET code=%d\n", code);
    http.end();
    return false;
  }
  String body = http.getString();
  http.end();

  // 응답 예: [{"alarm_time":"07:30:00","enabled":true}]
  const char* b = body.c_str();
  bool en = (strstr(b, "\"enabled\":true") != nullptr);
  const char* q = strstr(b, "\"alarm_time\":\"");
  if (!q) return false;
  q += 14;
  if (q[0] < '0' || q[0] > '9' || q[1] < '0' || q[1] > '9' || q[3] < '0' || q[3] > '9' || q[4] < '0' || q[4] > '9') return false;
  int h = (q[0] - '0') * 10 + (q[1] - '0');
  int m = (q[3] - '0') * 10 + (q[4] - '0');
  if (h > 23 || m > 59) return false;

  bool changed = !alarmSynced || h != alarmH || m != alarmM || en != alarmEnabled;
  alarmH = h; alarmM = m; alarmEnabled = en; alarmSynced = true;
  if (changed) {
    char msg[20];
    if (en) snprintf(msg, sizeof(msg), "ALARM %02d:%02d ON", h, m);
    else    snprintf(msg, sizeof(msg), "ALARM OFF");
    Serial.printf("[ALARM] %s\n", msg);
    showMsg(msg);
  }
  return true;
}

// 15초마다 설정을 읽어 옴 (전송 큐가 비어 있고 알람이 울리는 중이 아닐 때만)
void pollTask() {
  if (alarmRinging || beepActive || qCount > 0) return;
  if (WiFi.status() != WL_CONNECTED) return;
  unsigned long now = millis();
  if (lastPollMs != 0 && now - lastPollMs < ALARM_POLL_MS) return;   // 처음에는 바로 읽음
  lastPollMs = now ? now : 1;
  fetchAlarm();
}

// 현재 시각이 알람 시각과 같으면 울리기 시작 / 울리는 동안 패턴 반복
void alarmTask() {
  unsigned long now = millis();
  if (alarmRinging) {
    if (now - alarmRingStart >= ALARM_RING_MS) { alarmStop(); drawStatus(); return; }
    if (!beepActive && now - alarmRingLast >= 1200) { alarmRingLast = now; beepPattern(ALARM_PATTERN); }
    return;
  }
  if (!alarmEnabled) return;
  time_t t = time(nullptr);
  if (!timeIsValid(t)) return;
  struct tm tmv;
  localtime_r(&t, &tmv);
  long key = (long)tmv.tm_yday * 1440L + tmv.tm_hour * 60 + tmv.tm_min;
  if (tmv.tm_hour == alarmH && tmv.tm_min == alarmM && key != alarmFiredKey) {
    alarmFiredKey = key;
    alarmRinging = true;
    alarmRingStart = alarmRingLast = now;
    beepPattern(ALARM_PATTERN);
    Serial.println("[ALARM] ringing");
    drawStatus();
  }
}

// ============================================================
// 7) 불쾌지수 / 판정
// ============================================================
float calcDI(float t, float h) {
  return 0.81f * t + 0.01f * h * (0.99f * t - 14.3f) + 46.3f;
}

// 우선순위: HOT > HUMID > DRY > GOOD
Status classify(float t, float h, float di, char* reason, size_t n) {
  if (di >= DI_HOT) { snprintf(reason, n, "DI %.1f >= %.0f", di, DI_HOT);          return ST_HOT; }
  if (h >= HUM_HIGH){ snprintf(reason, n, "Humidity %.0f%% >= %.0f%%", h, HUM_HIGH); return ST_HUMID; }
  if (h <= HUM_LOW) { snprintf(reason, n, "Humidity %.0f%% <= %.0f%%", h, HUM_LOW);  return ST_DRY; }
  snprintf(reason, n, "normal");
  (void)t;
  return ST_GOOD;
}

// ============================================================
// 8) 전역 상태
// ============================================================
float lastT = NAN, lastH = NAN, lastDI = NAN;
uint8_t sensorFail = 0;

Status candidate = ST_GOOD;
uint8_t candCount = 0;
Status stableStatus = ST_GOOD;
char   stableReason[48] = "normal";

bool   hasAlerted = false;
Status lastAlertStatus = ST_GOOD;
unsigned long lastAlertMs = 0;

unsigned long lastClockMs = 0, lastSensorMs = 0;

// 모드 스위치 상태 (디바운스 50ms)
bool modeB = false;          // false = 시계 모드, true = 컴포트 코치 모드
bool swRaw = false;
unsigned long swChangeMs = 0;

// ============================================================
// 9) 화면 그리기
// ============================================================
void drawClock() {
  if (modeB) return;                    // 코치 모드에서는 시계 줄을 그리지 않음
  char line[20];
  char wifiMark = (WiFi.status() == WL_CONNECTED) ? 'W' : '!';
  time_t now = time(nullptr);
  if (timeIsValid(now)) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    // "HH:MM:SS MM/DD W" = 16자
    char sep = alarmEnabled ? '*' : ' ';   // 알람이 켜져 있으면 *
    snprintf(line, sizeof(line), "%02d:%02d:%02d%c%02d/%02d %c",
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, sep, tmv.tm_mon + 1, tmv.tm_mday, wifiMark);
  } else {
    snprintf(line, sizeof(line), "--:--:-- --/-- %c", wifiMark);   // NTP 동기화 전
  }
  lcdPrintLine(0, line);
}

void drawStatus();   // 앞쪽 선언 (modeTask에서 먼저 호출)

// 게이지용 사용자 문자: 코드 1~5 = 왼쪽부터 1~5칸 채워진 셀 (0번은 문자열 끝과 겹쳐서 사용 안 함)
void initGaugeChars() {
  for (uint8_t n = 1; n <= 5; n++) {
    uint8_t m = (0x1F << (5 - n)) & 0x1F;
    uint8_t ch[8] = {0, m, m, m, m, m, m, 0};
    lcd.createChar(n, ch);
  }
}

// 컴포트 코치 화면: 1줄 = 불쾌지수 게이지, 2줄 = DI 값 + 행동 조언
void drawCoach() {
  if (sensorFail >= 3) {
    lcdPrintLine(0, "SENSOR ERROR");
    lcdPrintLine(1, "Check DHT11");
    return;
  }
  if (isnan(lastDI)) {
    lcdPrintLine(0, "Comfort Coach");
    lcdPrintLine(1, "Reading...");
    return;
  }
  float p = (lastDI - GAUGE_MIN) / (GAUGE_MAX - GAUGE_MIN) * 80.0f;   // 16칸 x 5열 = 80픽셀
  if (p < 0) p = 0;
  if (p > 80) p = 80;
  int px = (int)p;
  int full = px / 5, rem = px % 5;
  char bar[17];
  for (int i = 0; i < 16; i++) {
    if (i < full)                 bar[i] = 5;          // 가득 찬 셀
    else if (i == full && rem > 0) bar[i] = (char)rem;  // 일부만 찬 셀
    else                          bar[i] = ' ';
  }
  bar[16] = '\0';
  lcdPrintLine(0, bar);

  char line[24];
  snprintf(line, sizeof(line), "DI%d %s", (int)roundf(lastDI), ADVICE[stableStatus]);
  lcdPrintLine(1, line);
}

// 스위치 읽기 + 디바운스. 모드가 바뀌면 화면을 지우고 다시 그림
void modeTask() {
  bool raw = (digitalRead(PIN_MODE_SWITCH) == MODE_B_LEVEL);
  unsigned long now = millis();
  if (raw != swRaw) { swRaw = raw; swChangeMs = now; }
  if (raw != modeB && (now - swChangeMs) >= 50) {
    modeB = raw;
    if (alarmRinging) alarmStop();       // 슬라이드 스위치를 움직이면 알람 끄기
    lcd.clear();
    lcdInvalidate();
    drawClock();
    drawStatus();
    Serial.printf("[MODE] %s\n", modeB ? "coach" : "clock");
  }
}

void drawStatus() {
  if (alarmRinging) { lcdPrintLine(1, "** ALARM! **"); return; }
  if (msgActive)    { lcdPrintLine(1, msgBuf); return; }
  if (modeB) { drawCoach(); return; }
  char line[24];
  if (sensorFail >= 3) {
    snprintf(line, sizeof(line), "SENSOR ERROR");
  } else if (isnan(lastT)) {
    snprintf(line, sizeof(line), "Reading...");
  } else {
    // "24C 55% 68 HUMID" = 16자
    snprintf(line, sizeof(line), "%2dC %2d%% %2d %s",
             (int)roundf(lastT), (int)roundf(lastH), (int)roundf(lastDI),
             STATUS_NAME[stableStatus]);
  }
  lcdPrintLine(1, line);
}

// ============================================================
// 10) 센서 읽기 + 판정 + 경고 트리거
// ============================================================
void triggerAlert() {
  hasAlerted = true;
  lastAlertStatus = stableStatus;
  lastAlertMs = millis();

#if ENV_BUZZER
  beepStart(stableStatus);              // 환경 경고음 (ENV_BUZZER 1일 때만)
#endif

  AlertRec r;
  r.ts = time(nullptr);
  r.temp = lastT; r.hum = lastH; r.di = lastDI;
  r.st = stableStatus;
  strlcpy(r.reason, stableReason, sizeof(r.reason));
  r.tries = 0;
  enqueueAlert(r);                      // 실제 전송은 sendQueueUpdate()가 담당

  Serial.printf("[ALERT] %s (%s)\n", STATUS_NAME[r.st], r.reason);
}

void sensorTask() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  if (isnan(h) || isnan(t)) {
    if (sensorFail < 255) sensorFail++;
    Serial.println("[DHT] read failed");
    drawStatus();
    return;
  }
  sensorFail = 0;
  lastT = t; lastH = h; lastDI = calcDI(t, h);

  char reason[48];
  Status s = classify(lastT, lastH, lastDI, reason, sizeof(reason));

  // 연속 N회 같은 판정이어야 확정
  if (s == candidate) { if (candCount < 255) candCount++; }
  else { candidate = s; candCount = 1; }
  if (candCount >= CONFIRM_COUNT) {
    stableStatus = candidate;
    strlcpy(stableReason, reason, sizeof(stableReason));
  }

  Serial.printf("[DHT] T=%.1f H=%.1f DI=%.1f -> %s\n", lastT, lastH, lastDI, STATUS_NAME[stableStatus]);
  drawStatus();

  // --- 쿨다운 판단 ---
  if (stableStatus == ST_GOOD) return;
  unsigned long now = millis();
  bool changed = (stableStatus != lastAlertStatus);
  unsigned long need = changed ? ANY_ALERT_MIN_GAP : SAME_STATUS_COOLDOWN;
  if (!hasAlerted || (now - lastAlertMs) >= need) triggerAlert();
}

// ============================================================
// 11) setup / loop
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(100);

  pinMode(PIN_BUZZER, OUTPUT);
  buzzerWrite(false);

#if USE_I2C_LCD
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  lcd.init();
  lcd.backlight();
#else
  lcd.begin(16, 2);
#endif
  lcd.clear();
  lcdInvalidate();
  initGaugeChars();
  pinMode(PIN_MODE_SWITCH, INPUT_PULLUP);
  dht.begin();

  lcdPrintLine(0, "Env Alert Clock");
  lcdPrintLine(1, "WiFi connecting");

  // Wi-Fi (setup에서만 짧게 대기, 최대 20초)
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  uint8_t dots = 0;
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000UL) {
    delay(250);
    char d[17];
    uint8_t n = (dots++ % 16) + 1;      // 1~16개의 점
    memset(d, '.', n);
    d[n] = '\0';
    lcdPrintLine(1, d);
  }

  // NTP (UTC+9, 한국 시간) - 동기화는 백그라운드로 진행, 시계는 loop에서 "--"로 대기 표시
  configTime(GMT_OFFSET_SEC, 0, "pool.ntp.org", "time.google.com", "time.nist.gov");

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi OK, IP: "); Serial.println(WiFi.localIP());
    lcdPrintLine(1, "WiFi OK");
  } else {
    lcdPrintLine(1, "WiFi FAIL");
  }
  delay(800);                           // 안내 문구 확인용 (setup에서만 사용)
  lcd.clear();
  lcdInvalidate();

  lastSensorMs = millis() - SENSOR_INTERVAL_MS + 2000;  // 첫 측정은 약 2초 후
}

void loop() {
  unsigned long now = millis();

  modeTask();           // 슬라이드 스위치로 시계 / 코치 모드 전환

  if (now - lastClockMs >= CLOCK_REFRESH_MS) {
    lastClockMs = now;
    drawClock();
  }

  if (now - lastSensorMs >= SENSOR_INTERVAL_MS) {
    lastSensorMs = now;
    sensorTask();
  }

  beepUpdate();         // 부저 패턴 진행
  alarmTask();          // 설정한 시각이 되면 알람 시작
  if (msgActive && (long)(now - msgUntil) >= 0) { msgActive = false; drawStatus(); }
  sendQueueUpdate();    // 큐에 쌓인 경고를 Supabase로 전송 (부저 종료 후, 1건씩)
  pollTask();           // 15초마다 HTML 페이지에서 저장한 알람 설정 읽기
  yield();
}
