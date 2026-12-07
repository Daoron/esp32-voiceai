// VoiceAI: ESP32-S3 SuperMini. Кнопка: старт/стоп записи, голос -> бесплатная ИИ (Groq или Gemini) -> ответ на OLED 0.96".
// Пины, тип экрана, тип микрофона, Wi-Fi и ключ API задаются на странице настройки устройства (Wi-Fi "VoiceAI-Setup").
// Arduino core ESP32 3.x. Библиотеки: U8g2, ArduinoJson 7, WiFiManager (tzapu).

#include <Arduino.h>
#include <vector>
#include <WiFi.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include "mbedtls/base64.h"

static const uint32_t SAMPLE_RATE = 16000;
static const char* AP_NAME = "VoiceAI-Setup";
static const char* AP_PASS = "voiceai123";
static const char* SYS_PROMPT =
  "Ты голосовой помощник. Отвечай по-русски, коротко (до 300 символов), "
  "простым текстом без markdown, списков и эмодзи. Ответ показывается на маленьком экране.";

struct Config {
  int btn = -1, sda = -1, scl = -1;
  int oled = 1;               // 1 = SSD1306, 2 = SH1106
  int mic = 1;                // 1 = INMP441 (I2S), 2 = аналоговый
  int sck = -1, ws = -1, sd = -1, adc = -1;
  int ai = 1;                 // 1 = Groq, 2 = Gemini
  String key, model;
} cfg;

Preferences prefs;
U8G2* disp = nullptr;
I2SClass i2s;
uint8_t* wavBuf = nullptr;    // 44 байта WAV-заголовка + семплы
int16_t* audio = nullptr;
size_t maxSamples = 0, nSamples = 0;

// ---------- память ----------
void* bigAlloc(size_t n) {
  void* p = psramFound() ? ps_malloc(n) : nullptr;
  if (!p) p = malloc(n);
  return p;
}

// ---------- настройки ----------
void loadCfg() {
  prefs.begin("vai", true);
  cfg.btn = prefs.getInt("btn", -1);  cfg.sda = prefs.getInt("sda", -1); cfg.scl = prefs.getInt("scl", -1);
  cfg.oled = prefs.getInt("oled", 1); cfg.mic = prefs.getInt("mic", 1);
  cfg.sck = prefs.getInt("sck", -1);  cfg.ws = prefs.getInt("ws", -1);   cfg.sd = prefs.getInt("sd", -1);
  cfg.adc = prefs.getInt("adc", -1);  cfg.ai = prefs.getInt("ai", 1);
  cfg.key = prefs.getString("key", ""); cfg.model = prefs.getString("model", "");
  prefs.end();
}

void saveCfg() {
  prefs.begin("vai", false);
  prefs.putInt("btn", cfg.btn);  prefs.putInt("sda", cfg.sda); prefs.putInt("scl", cfg.scl);
  prefs.putInt("oled", cfg.oled); prefs.putInt("mic", cfg.mic);
  prefs.putInt("sck", cfg.sck);  prefs.putInt("ws", cfg.ws);   prefs.putInt("sd", cfg.sd);
  prefs.putInt("adc", cfg.adc);  prefs.putInt("ai", cfg.ai);
  prefs.putString("key", cfg.key); prefs.putString("model", cfg.model);
  prefs.end();
}

bool cfgOk() {
  if (cfg.btn < 0 || cfg.sda < 0 || cfg.scl < 0) return false;
  if (cfg.mic == 1 && (cfg.sck < 0 || cfg.ws < 0 || cfg.sd < 0)) return false;
  if (cfg.mic == 2 && cfg.adc < 0) return false;
  return cfg.key.length() >= 10;
}

// ---------- экран ----------
std::vector<String> lines;
size_t scrollPos = 0;
uint32_t lastScroll = 0;
const int VISIBLE = 5;

int utf8Len(uint8_t c) { return c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4; }
int textW(const String& s) { return disp->getUTF8Width(s.c_str()); }

std::vector<String> wrapText(const String& t) {
  std::vector<String> out;
  String line, word;
  auto flushWord = [&]() {
    if (!word.length()) return;
    String cand = line.length() ? line + " " + word : word;
    if (textW(cand) <= 128) { line = cand; word = ""; return; }
    if (line.length()) out.push_back(line);
    line = "";
    String part;
    for (size_t i = 0; i < word.length();) {
      int n = utf8Len(word[i]);
      String ch = word.substring(i, i + n);
      if (part.length() && textW(part + ch) > 128) { out.push_back(part); part = ""; }
      part += ch; i += n;
    }
    line = part; word = "";
  };
  for (size_t i = 0; i < t.length(); i++) {
    char c = t[i];
    if (c == '\n') { flushWord(); out.push_back(line); line = ""; }
    else if (c == ' ' || c == '\t' || c == '\r') flushWord();
    else word += c;
  }
  flushWord();
  if (line.length()) out.push_back(line);
  return out;
}

void drawLines() {
  disp->clearBuffer();
  for (int i = 0; i < VISIBLE; i++) {
    size_t k = scrollPos + i;
    if (k >= lines.size()) break;
    disp->setCursor(0, 10 + i * 13);
    disp->print(lines[k]);
  }
  disp->sendBuffer();
}

void showText(const String& t) {
  Serial.println(t);
  if (!disp) return;
  lines = wrapText(t);
  scrollPos = 0; lastScroll = millis();
  drawLines();
}

void tickScroll() {  // длинный ответ прокручивается сам
  if (!disp || lines.size() <= (size_t)VISIBLE) return;
  bool edge = scrollPos == 0 || scrollPos + VISIBLE >= lines.size();
  if (millis() - lastScroll < (edge ? 3500UL : 1800UL)) return;
  lastScroll = millis();
  scrollPos = (scrollPos + VISIBLE >= lines.size()) ? 0 : scrollPos + 1;
  drawLines();
}

String cleanText(String s) {
  s.replace("**", ""); s.replace("*", ""); s.replace("#", ""); s.replace("`", "");
  s.trim();
  return s;
}

void initDisplay() {
  if (cfg.sda < 0 || cfg.scl < 0) return;
  Wire.begin(cfg.sda, cfg.scl);
  if (cfg.oled == 2) disp = new U8G2_SH1106_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE, cfg.scl, cfg.sda);
  else               disp = new U8G2_SSD1306_128X64_NONAME_F_HW_I2C(U8G2_R0, U8X8_PIN_NONE, cfg.scl, cfg.sda);
  disp->setBusClock(400000);
  disp->begin();
  disp->enableUTF8Print();
  disp->setFont(u8g2_font_6x12_t_cyrillic);
}

// ---------- кнопка ----------
bool buttonPressed() {  // true в момент нажатия (кнопка замыкает на GND)
  static int stable = HIGH, lastRead = HIGH;
  static uint32_t changed = 0;
  int r = digitalRead(cfg.btn);
  if (r != lastRead) { lastRead = r; changed = millis(); }
  if (millis() - changed > 30 && r != stable) {
    stable = r;
    if (stable == LOW) return true;
  }
  return false;
}

// ---------- микрофон ----------
void initMic() {
  if (cfg.mic == 1) {
    i2s.setPins(cfg.sck, cfg.ws, -1, cfg.sd);
    if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT))
      showText("Ошибка микрофона I2S. Проверьте пины.");
  } else {
    analogReadResolution(12);
  }
}

void recordI2S() {
  static int32_t buf[512];
  for (int i = 0; i < 4; i++) i2s.readBytes((char*)buf, sizeof(buf));  // сбросить старые данные
  while (nSamples < maxSamples) {
    size_t n = i2s.readBytes((char*)buf, sizeof(buf)) / 4;
    for (size_t i = 0; i < n && nSamples < maxSamples; i++) {
      int32_t v = buf[i] >> 14;
      if (v > 32767) v = 32767; if (v < -32768) v = -32768;
      audio[nSamples++] = (int16_t)v;
    }
    if (buttonPressed()) break;
  }
}

void recordADC() {
  float dc = analogRead(cfg.adc);
  uint32_t t0 = micros();
  uint64_t k = 0;
  while (nSamples < maxSamples) {
    uint32_t target = t0 + (uint32_t)((k * 1000000ULL) / SAMPLE_RATE);
    while ((int32_t)(micros() - target) < 0) {}
    k++;
    int x = analogRead(cfg.adc);
    dc += (x - dc) * 0.001f;
    int32_t v = (int32_t)((x - dc) * 16.0f);
    if (v > 32767) v = 32767; if (v < -32768) v = -32768;
    audio[nSamples++] = (int16_t)v;
    if ((nSamples & 63) == 0 && buttonPressed()) break;
  }
}

void normalize() {
  int32_t peak = 1;
  for (size_t i = 0; i < nSamples; i++) { int32_t a = abs(audio[i]); if (a > peak) peak = a; }
  float g = 20000.0f / peak;
  if (g > 16) g = 16;
  if (g <= 1.05f) return;
  for (size_t i = 0; i < nSamples; i++) audio[i] = (int16_t)(audio[i] * g);
}

void writeWavHeader(uint8_t* h, uint32_t dataLen) {
  auto u32 = [&](int off, uint32_t v) { memcpy(h + off, &v, 4); };
  auto u16 = [&](int off, uint16_t v) { memcpy(h + off, &v, 2); };
  memcpy(h, "RIFF", 4); u32(4, 36 + dataLen); memcpy(h + 8, "WAVEfmt ", 8);
  u32(16, 16); u16(20, 1); u16(22, 1); u32(24, SAMPLE_RATE); u32(28, SAMPLE_RATE * 2);
  u16(32, 2); u16(34, 16); memcpy(h + 36, "data", 4); u32(40, dataLen);
}

// ---------- HTTP ----------
String httpPost(const String& url, const String& ctype, const uint8_t* body, size_t len,
                const char* hName, const String& hVal, int& code) {
  WiFiClientSecure cl;
  cl.setInsecure();  // без проверки сертификата: проще, но менее безопасно
  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(60000);
  if (!http.begin(cl, url)) { code = -1; return "нет соединения"; }
  http.addHeader("Content-Type", ctype);
  if (hName) http.addHeader(hName, hVal);
  code = http.POST((uint8_t*)body, len);
  String r = code > 0 ? http.getString() : http.errorToString(code);
  http.end();
  return r;
}

String apiError(const String& resp, int code) {
  JsonDocument d;
  String msg = resp.substring(0, 120);
  if (!deserializeJson(d, resp) && d["error"]["message"].is<const char*>()) msg = d["error"]["message"].as<String>();
  return String("Ошибка ") + code + ": " + msg;
}

// Groq: Whisper распознаёт речь, затем языковая модель отвечает
String groqAsk(size_t wavLen) {
  const String B = "vaiBoundary7MA4YWxkTrZu0gW";
  String pre;
  auto field = [&](const char* name, const char* val) {
    pre += "--"; pre += B; pre += "\r\nContent-Disposition: form-data; name=\""; pre += name;
    pre += "\"\r\n\r\n"; pre += val; pre += "\r\n";
  };
  field("model", "whisper-large-v3-turbo");
  field("language", "ru");
  field("response_format", "json");
  pre += "--"; pre += B;
  pre += "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"rec.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  String post = "\r\n--"; post += B; post += "--\r\n";

  size_t total = pre.length() + wavLen + post.length();
  uint8_t* body = (uint8_t*)bigAlloc(total);
  if (!body) return "Ошибка: мало памяти";
  memcpy(body, pre.c_str(), pre.length());
  memcpy(body + pre.length(), wavBuf, wavLen);
  memcpy(body + pre.length() + wavLen, post.c_str(), post.length());
  int code;
  String auth = String("Bearer ") + cfg.key;
  String resp = httpPost("https://api.groq.com/openai/v1/audio/transcriptions",
                         String("multipart/form-data; boundary=") + B, body, total, "Authorization", auth, code);
  free(body);
  if (code != 200) return apiError(resp, code);

  JsonDocument d;
  if (deserializeJson(d, resp)) return "Ошибка: ответ не разобран";
  String q = d["text"] | "";
  q.trim();
  if (!q.length()) return "Речь не распознана";
  showText(String("Вы: ") + q + "\n\nДумаю...");

  JsonDocument req;
  req["model"] = cfg.model.length() ? cfg.model : String("llama-3.3-70b-versatile");
  req["max_tokens"] = 300;
  JsonArray m = req["messages"].to<JsonArray>();
  JsonObject s = m.add<JsonObject>(); s["role"] = "system"; s["content"] = SYS_PROMPT;
  JsonObject u = m.add<JsonObject>(); u["role"] = "user";   u["content"] = q;
  String rb;
  serializeJson(req, rb);
  resp = httpPost("https://api.groq.com/openai/v1/chat/completions", "application/json",
                  (const uint8_t*)rb.c_str(), rb.length(), "Authorization", auth, code);
  if (code != 200) return apiError(resp, code);
  JsonDocument r;
  if (deserializeJson(r, resp)) return "Ошибка: ответ не разобран";
  String a = r["choices"][0]["message"]["content"] | "";
  return a.length() ? a : String("Пустой ответ");
}

// Gemini: аудио отправляется напрямую, модель сразу отвечает
String geminiAsk(size_t wavLen) {
  String model = cfg.model.length() ? cfg.model : String("gemini-2.5-flash");
  String pre = "{\"system_instruction\":{\"parts\":[{\"text\":\"";
  pre += SYS_PROMPT;
  pre += "\"}]},\"contents\":[{\"parts\":[{\"text\":\"Ответь на вопрос из аудиозаписи.\"},"
         "{\"inline_data\":{\"mime_type\":\"audio/wav\",\"data\":\"";
  String post = "\"}}]}],\"generationConfig\":{\"maxOutputTokens\":400";
  if (model.startsWith("gemini-2.5-flash")) post += ",\"thinkingConfig\":{\"thinkingBudget\":0}";
  post += "}}";

  size_t b64cap = 4 * ((wavLen + 2) / 3) + 1;
  uint8_t* body = (uint8_t*)bigAlloc(pre.length() + b64cap + post.length());
  if (!body) return "Ошибка: мало памяти";
  memcpy(body, pre.c_str(), pre.length());
  size_t olen = 0;
  if (mbedtls_base64_encode(body + pre.length(), b64cap, &olen, wavBuf, wavLen) != 0) { free(body); return "Ошибка base64"; }
  memcpy(body + pre.length() + olen, post.c_str(), post.length());
  size_t len = pre.length() + olen + post.length();
  int code;
  String resp = httpPost(String("https://generativelanguage.googleapis.com/v1beta/models/") + model + ":generateContent",
                         "application/json", body, len, "x-goog-api-key", cfg.key, code);
  free(body);
  if (code != 200) return apiError(resp, code);
  JsonDocument d;
  if (deserializeJson(d, resp)) return "Ошибка: ответ не разобран";
  String out;
  for (JsonObject p : d["candidates"][0]["content"]["parts"].as<JsonArray>()) out += (const char*)(p["text"] | "");
  return out.length() ? out : String("Пустой ответ");
}

// ---------- Wi-Fi и страница настройки ----------
bool paramsSaved = false;
String sv(int v) { return v < 0 ? String("") : String(v); }
int toNum(const char* s) { String v(s); v.trim(); return v.length() ? v.toInt() : -1; }
String portalMsg() { return String("Настройка:\nWi-Fi ") + AP_NAME + "\nПароль " + AP_PASS + "\nОткройте 192.168.4.1"; }

void wifiSetup(bool force) {
  WiFiManager wm;
  String s_btn = sv(cfg.btn), s_sda = sv(cfg.sda), s_scl = sv(cfg.scl), s_oled = String(cfg.oled), s_mic = String(cfg.mic),
         s_sck = sv(cfg.sck), s_ws = sv(cfg.ws), s_sd = sv(cfg.sd), s_adc = sv(cfg.adc), s_ai = String(cfg.ai);
  WiFiManagerParameter h1("<hr><b>Пины (номера GPIO)</b>");
  WiFiManagerParameter p_btn("btn", "Кнопка записи (второй вывод на GND)", s_btn.c_str(), 3);
  WiFiManagerParameter p_sda("sda", "OLED SDA", s_sda.c_str(), 3);
  WiFiManagerParameter p_scl("scl", "OLED SCL", s_scl.c_str(), 3);
  WiFiManagerParameter p_oled("oled", "Экран: 1 = SSD1306, 2 = SH1106", s_oled.c_str(), 1);
  WiFiManagerParameter p_mic("mic", "Микрофон: 1 = INMP441 (I2S), 2 = аналоговый (MAX9814/MAX4466)", s_mic.c_str(), 1);
  WiFiManagerParameter p_sck("sck", "INMP441 SCK", s_sck.c_str(), 3);
  WiFiManagerParameter p_ws("ws", "INMP441 WS", s_ws.c_str(), 3);
  WiFiManagerParameter p_sd("sd", "INMP441 SD", s_sd.c_str(), 3);
  WiFiManagerParameter p_adc("adc", "Аналоговый микрофон OUT (только GPIO 1-10)", s_adc.c_str(), 3);
  WiFiManagerParameter h2("<hr><b>ИИ</b>");
  WiFiManagerParameter p_ai("ai", "Сервис: 1 = Groq, 2 = Gemini", s_ai.c_str(), 1);
  WiFiManagerParameter p_key("key", "Ключ API", cfg.key.c_str(), 200);
  WiFiManagerParameter p_model("model", "Модель (пусто = по умолчанию)", cfg.model.c_str(), 64);
  WiFiManagerParameter* all[] = {&h1, &p_btn, &p_sda, &p_scl, &p_oled, &p_mic, &p_sck, &p_ws, &p_sd, &p_adc,
                                 &h2, &p_ai, &p_key, &p_model};
  for (auto p : all) wm.addParameter(p);

  wm.setSaveConfigCallback([]() { paramsSaved = true; });
  wm.setSaveParamsCallback([]() { paramsSaved = true; });
  wm.setAPCallback([](WiFiManager*) { showText(portalMsg()); });
  wm.setBreakAfterConfig(true);
  wm.setConfigPortalTimeout(force ? 0 : 300);

  bool ok = force ? wm.startConfigPortal(AP_NAME, AP_PASS) : wm.autoConnect(AP_NAME, AP_PASS);

  if (paramsSaved) {
    cfg.btn = toNum(p_btn.getValue()); cfg.sda = toNum(p_sda.getValue()); cfg.scl = toNum(p_scl.getValue());
    cfg.oled = toNum(p_oled.getValue()) == 2 ? 2 : 1;
    cfg.mic = toNum(p_mic.getValue()) == 2 ? 2 : 1;
    cfg.sck = toNum(p_sck.getValue()); cfg.ws = toNum(p_ws.getValue()); cfg.sd = toNum(p_sd.getValue());
    cfg.adc = toNum(p_adc.getValue());
    cfg.ai = toNum(p_ai.getValue()) == 2 ? 2 : 1;
    cfg.key = String(p_key.getValue()); cfg.key.trim();
    cfg.model = String(p_model.getValue()); cfg.model.trim();
    saveCfg();
    showText("Сохранено.\nПерезагрузка...");
    delay(1000);
    ESP.restart();
  }
  if (!ok) ESP.restart();
}

// ---------- основное ----------
void setup() {
  Serial.begin(115200);
  delay(300);
  loadCfg();
  initDisplay();

  size_t maxSec = psramFound() ? 20 : 4;
  maxSamples = SAMPLE_RATE * maxSec;
  wavBuf = (uint8_t*)bigAlloc(44 + maxSamples * 2);
  if (!wavBuf) { maxSamples = SAMPLE_RATE * 2; wavBuf = (uint8_t*)malloc(44 + maxSamples * 2); }
  audio = (int16_t*)(wavBuf + 44);

  bool force = !cfgOk();
  if (cfg.btn >= 0) {  // кнопка зажата при включении 3 с -> страница настройки
    pinMode(cfg.btn, INPUT_PULLUP);
    delay(20);
    if (digitalRead(cfg.btn) == LOW) {
      showText("Держите кнопку 3 с\nдля настройки");
      uint32_t t = millis();
      while (digitalRead(cfg.btn) == LOW && millis() - t < 3000) delay(10);
      if (millis() - t >= 3000) force = true;
    }
  }
  showText(force ? portalMsg() : String("Подключаюсь к Wi-Fi..."));
  wifiSetup(force);
  initMic();
  showText("Готово.\nНажмите кнопку\nи говорите.");
}

void loop() {
  tickScroll();
  if (!buttonPressed()) { delay(5); return; }

  nSamples = 0;
  showText("Запись...\nНажмите кнопку,\nчтобы остановить.");
  if (cfg.mic == 1) recordI2S(); else recordADC();
  bool full = nSamples >= maxSamples;
  if (nSamples < SAMPLE_RATE / 3) { showText("Слишком коротко.\nНажмите и говорите."); return; }

  normalize();
  size_t dataLen = nSamples * 2;
  writeWavHeader(wavBuf, dataLen);

  if (WiFi.status() != WL_CONNECTED) {
    showText("Нет Wi-Fi,\nпереподключаюсь...");
    WiFi.reconnect();
    uint32_t t = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t < 10000) delay(200);
    if (WiFi.status() != WL_CONNECTED) { showText("Нет Wi-Fi."); return; }
  }
  showText(full ? "Лимит записи.\nОтправляю..." : "Отправляю...");
  String ans = cfg.ai == 2 ? geminiAsk(44 + dataLen) : groqAsk(44 + dataLen);
  showText(cleanText(ans));
}
