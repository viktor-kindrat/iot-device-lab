#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>

#include <WiFi.h>
#include <PubSubClient.h>

/* ==== WiFi/MQTT ==== */
const char* WIFI_SSID   = "Pixel_7776";
const char* WIFI_PASS   = "1234567890";

const char* MQTT_HOST   = "test.mosquitto.org";
const int   MQTT_PORT   = 1883;
/* Якщо брокер без пароля — залиш порожнім */
const char* MQTT_USER   = "";
const char* MQTT_PASSWD = "";

const char* DEVICE_ID   = "esp32-water-01";

WiFiClient   wifiClient;
PubSubClient mqtt(wifiClient);
unsigned long lastPublishMs = 0;
const uint32_t PUBLISH_EVERY_MS = 1000;

/* ==== Monitors ==== */
#define PIN_LEVEL_ADC   34
#define PIN_TURBID_OUT  36

/* ==== TFT ==== */
#define TFT_CS   27
#define TFT_DC   26
#define TFT_RST  33
#define TFT_BL   25

/* ==== LEDs ==== */
#define CLARITY_GREEN_LED  5
#define CLARITY_YELLOW_LED 19
#define CLARITY_RED_LED    13
#define LEVEL_GREEN_LED    14
#define LEVEL_RED_LED      12

/* ==== Calibration / Filters ==== */
int   adcDryAir      = 1200;
int   adcFullWet     = 690;
bool  invertPercent  = false;

const int   adcSamples     = 16;
const float emaAlphaLevel  = 0.25f;
float       fillPctEma     = 0.0f;

// ==== Turbidity (analog) ====
const float emaAlphaTurb = 0.25f;
float turbPctEma = 0.0f;

// сирі значення АЦП для КАЛІБРАЦІЇ
int turbAdcClear = 1600;  // тут буде значення для чистої води
int turbAdcDirty = 0;  // тут буде значення для максимально брудної


/* ==== Helpers ==== */
int readAdcAveraged(int pin, int n = adcSamples){
  long sum = 0;
  for (int i = 0; i < n; ++i){ sum += analogRead(pin); delay(2); }
  return sum / n;
}
int clampInt(int v, int lo, int hi){ return v < lo ? lo : (v > hi ? hi : v); }
int mapToPercent(int raw, int dry, int wet){
  long num = (long)(raw - dry) * 100L;
  long den = (long)(wet - dry);
  if (den == 0) return 0;
  int p = (int)(num / den);
  p = clampInt(p, 0, 100);
  return invertPercent ? (100 - p) : p;
}
int readTurbidityPercent(){
  // читаємо середнє значення з АЦП (як ти робиш для рівня)
  int raw = readAdcAveraged(PIN_TURBID_OUT);

  // мапимо "чиста вода" → 100%, "дуже брудна" → 0%
  long num = (long)(raw - turbAdcDirty) * 100L;
  long den = (long)(turbAdcClear - turbAdcDirty);
  if (den == 0) return 0;
  int pct = (int)(num / den);

  // обмежуємо 0..100
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;

  return pct;
}


/* ==== TFT UI ==== */
Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);
uint16_t COL_BG       = ST77XX_BLACK;
uint16_t COL_TXT      = ST77XX_WHITE;
uint16_t COL_LVL_EDGE = ST77XX_CYAN;
uint16_t COL_TRB_EDGE = ST77XX_YELLOW;
uint16_t COL_LVL_FILL = ST77XX_CYAN;
uint16_t COL_TRB_FILL = ST77XX_YELLOW;
uint16_t COL_LVL_BG   = 0x0841;  // темно-сірий
uint16_t COL_TRB_BG   = 0x2104;  // ще темніший

int lastLevelBar = -1;
int lastTurbBar  = -1;

void tftDrawBar(int x, int y, int w, int h,
                int percent, uint16_t fillColor, uint16_t innerBgColor,
                int &cache){
  percent = clampInt(percent, 0, 100);
  if (percent == cache) return;
  cache = percent;

  int fillW = (w - 2) * percent / 100;

  tft.fillRect(x+1, y+1, w-2, h-2, innerBgColor);
  if (fillW > 0) tft.fillRect(x+1, y+1, fillW, h-2, fillColor);

  tft.fillRect(x + w + 2, y, 44, h, COL_BG);
  tft.setTextColor(COL_TXT, innerBgColor);
  tft.setTextSize(1);
  tft.setCursor(x + w + 4, y + 2);
  tft.printf("%3d%%", percent);
}

void tftDrawFrame(){
  tft.fillScreen(COL_BG);
  tft.setRotation(1);

  tft.setTextColor(COL_TXT, COL_BG);
  tft.setTextSize(1);
  tft.setCursor(8, 6);  tft.print("Capacity");
  tft.setCursor(8, 68); tft.print("Clarity");

  tft.drawRect(8, 28, 144, 24, COL_LVL_EDGE);
  tft.drawRect(8, 90, 144, 24, COL_TRB_EDGE);

  tft.fillRect(9, 29, 142, 22, COL_LVL_BG);
  tft.fillRect(9, 91, 142, 22, COL_TRB_BG);
}

/* ==== LEDs logic ==== */
void level_alarming(int level_percent) {
  if (level_percent <= 10) {
    digitalWrite(LEVEL_RED_LED, HIGH);
    digitalWrite(LEVEL_GREEN_LED, LOW);
  } else {
    digitalWrite(LEVEL_RED_LED, LOW);
    digitalWrite(LEVEL_GREEN_LED, HIGH);
  }
}
void clarity_alarming(int clarity_percent) {
  if (clarity_percent <= 10) {
    digitalWrite(CLARITY_RED_LED, HIGH);
    digitalWrite(CLARITY_YELLOW_LED, LOW);
    digitalWrite(CLARITY_GREEN_LED, LOW);
  } else if (clarity_percent > 10 && clarity_percent <= 80) {
    digitalWrite(CLARITY_RED_LED, LOW);
    digitalWrite(CLARITY_YELLOW_LED, HIGH);
    digitalWrite(CLARITY_GREEN_LED, LOW);
  } else {
    digitalWrite(CLARITY_RED_LED, LOW);
    digitalWrite(CLARITY_YELLOW_LED, LOW);
    digitalWrite(CLARITY_GREEN_LED, HIGH);
  }
}

/* ==== WiFi/MQTT ==== */
void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) { delay(300); }
  Serial.print("WiFi OK, IP="); Serial.println(WiFi.localIP());
}
void connectMQTT() {
  mqtt.setServer(MQTT_HOST, MQTT_PORT);

  char willTopic[96];
  snprintf(willTopic, sizeof(willTopic), "sensors/%s/status", DEVICE_ID);

  Serial.println("Connecting to MQTT...");

  unsigned long startAttempt = millis();
  while (!mqtt.connected()) {
    String cid = String(DEVICE_ID) + "-" + String((uint32_t)ESP.getEfuseMac(), HEX).substring(6);
    bool ok;
    if (strlen(MQTT_USER)) {
      ok = mqtt.connect(cid.c_str(), MQTT_USER, MQTT_PASSWD, willTopic, 0, true, "offline");
    } else {
      ok = mqtt.connect(cid.c_str(), willTopic, 0, true, "offline");
    }

    if (ok) {
      mqtt.publish(willTopic, "online", false);
      Serial.println("MQTT connected ✅");
      break;
    } else {
      Serial.print("MQTT connect failed, state = ");
      Serial.println(mqtt.state());   // покаже код помилки
    }

    // вийдемо через ~10 секунд, щоб не вішати все
    if (millis() - startAttempt > 10000) {
      Serial.println("MQTT timeout, giving up for now");
      break;
    }

    delay(500);
  }
}



void publishMetrics(int levelPct, int turbPct, int rawLevel){
  if (!mqtt.connected()) connectMQTT();
  mqtt.loop();

  char base[64];  snprintf(base, sizeof(base), "sensors/%s", DEVICE_ID);
  char topic[128], payload[192];

  // Зведений JSON (цілі відсотки)
  snprintf(topic, sizeof(topic), "%s/metrics", base);
  snprintf(payload, sizeof(payload),
           "{\"level\":%d,\"clarity\":%d}",
           levelPct, turbPct);
  mqtt.publish(topic, payload, false);

  // Окремі поля
  snprintf(topic, sizeof(topic), "%s/levelPct", base);
  snprintf(payload, sizeof(payload), "%d", levelPct);
  mqtt.publish(topic, payload, false);

  snprintf(topic, sizeof(topic), "%s/turbidityPct", base);
  snprintf(payload, sizeof(payload), "%d", turbPct);
  mqtt.publish(topic, payload, false);

  snprintf(topic, sizeof(topic), "%s/rawLevel", base);
  snprintf(payload, sizeof(payload), "%d", rawLevel);
  mqtt.publish(topic, payload, false);
}


/* ==== Arduino lifecycle ==== */
void setup(){
  Serial.begin(115200);

  connectWiFi();
  connectMQTT();

  analogReadResolution(12);
  analogSetPinAttenuation(PIN_LEVEL_ADC,   ADC_11db);
  analogSetPinAttenuation(PIN_TURBID_OUT,  ADC_11db);   // ← додали

  pinMode(PIN_TURBID_OUT, INPUT);  // для АЦП цього достатньо


  pinMode(LEVEL_RED_LED, OUTPUT);
  pinMode(LEVEL_GREEN_LED, OUTPUT);
  pinMode(CLARITY_RED_LED, OUTPUT);
  pinMode(CLARITY_YELLOW_LED, OUTPUT);
  pinMode(CLARITY_GREEN_LED, OUTPUT);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  SPI.begin(18, -1, 23, TFT_CS);
  tft.initR(INITR_GREENTAB);
  SPI.setFrequency(8000000);

  tft.fillScreen(ST77XX_RED);   delay(120);
  tft.fillScreen(ST77XX_GREEN); delay(120);
  tft.fillScreen(ST77XX_BLUE);  delay(120);

  tftDrawFrame();
}

void loop() {
  // WiFi / MQTT
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqtt.connected()) connectMQTT();
  mqtt.loop();

  // ==== Читання датчиків ====
  int rawLevel = readAdcAveraged(PIN_LEVEL_ADC);
  int fillPct  = mapToPercent(rawLevel, adcDryAir, adcFullWet);

  // EMA згладжування рівня
  fillPctEma = (1.0f - emaAlphaLevel) * fillPctEma + emaAlphaLevel * fillPct;
  int levelOut = (int)fillPctEma;   // округляємо в int 0–100

  // Каламутність
  int turbPct = readTurbidityPercent();

  // EMA згладжування каламутності
  turbPctEma = (1.0f - emaAlphaTurb) * turbPctEma + emaAlphaTurb * turbPct;
  int turbOut = (int)turbPctEma;    // округляємо в int 0–100

  // ==== TFT відображення ====
  const int barW = 144, barH = 24;
  tftDrawBar(8, 28, barW, barH, levelOut, COL_LVL_FILL, COL_LVL_BG, lastLevelBar);
  tftDrawBar(8, 90, barW, barH, turbOut, COL_TRB_FILL, COL_TRB_BG, lastTurbBar);

  // ==== LED індикація ====
  level_alarming(levelOut);
  clarity_alarming(turbOut);

  // ==== Публікація MQTT один раз на секунду ====
  unsigned long now = millis();
  if (now - lastPublishMs >= PUBLISH_EVERY_MS) {
    lastPublishMs = now;
    publishMetrics(levelOut, turbOut, rawLevel);
  }
  int rawTurb = readAdcAveraged(PIN_TURBID_OUT);
  Serial.printf("rawTurb = %d\n", rawTurb);


  // ==== Debug у Serial ====
  Serial.printf("Level=%3d%% (raw=%d)  Turb=%3d%%\n",
                levelOut, rawLevel, turbOut);

  delay(60);
}
