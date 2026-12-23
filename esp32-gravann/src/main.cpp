// Gråvannsveksler: teller pulser fra vannmåleren, leser tre DS18B20 og regner ut spart energi.
// Kortet er en ESP32-C3 SuperMini. Kommandoer over seriell (115200): skriv "hjelp".
//
// Wi-Fi-passordet ligger aldri i koden. Finner ikke kortet et kjent nett, lager det nettet
// "Gravann-oppsett", der passordet skrives inn fra en mobil.

#include <Arduino.h>
#include <OneWire.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <driver/gpio.h>

constexpr uint8_t PIN_TEMP = 1;       // felles dataledning for DS18B20
constexpr uint8_t PIN_FLOW = 3;       // pulser fra vannmåleren
constexpr uint8_t PIN_TEST = 10;      // testpulser, lages av kortet selv, ingenting kobles hit
constexpr float PULSES_PER_LITER = 440.0f;  // startverdi, justeres etter bøttetesten
constexpr float KWH_PER_LITER_K = 0.001163f;
constexpr uint32_t MIN_PULSE_GAP_US = 1000;  // kortere avstand er støy, 30 l/min gir over 4000
constexpr uint32_t TEMP_INTERVAL_MS = 2000;
constexpr uint32_t CONVERSION_MS = 800;      // DS18B20 bruker inntil 750 ms
constexpr uint32_t IDLE_BEFORE_SAVE_MS = 10000;

// ---------- Pulstelling ----------
// Pulsene telles i et avbrudd. Skriving til flash kan forsinke det, så totalene lagres bare når
// vannet står (se updateTotals).

struct PulseCounter {
  volatile uint32_t count = 0;
  volatile uint32_t lastUs = 0;
};

PulseCounter flowCounter;
PulseCounter testCounter;

void IRAM_ATTR onPulse(void *arg) {
  auto *counter = static_cast<PulseCounter *>(arg);
  const uint32_t now = micros();
  if (now - counter->lastUs < MIN_PULSE_GAP_US) return;
  counter->lastUs = now;
  counter->count = counter->count + 1;
}

// ---------- Temperatur ----------

enum Role : uint8_t { INLET, OUTLET, TANK, ROLE_COUNT };
const char *const ROLE_NAMES[ROLE_COUNT] = {"inn", "ut", "tank"};
constexpr uint8_t MAX_SENSORS = 8;

struct Sensor {
  uint8_t rom[8];
  float celsius;
};

OneWire bus(PIN_TEMP);
Sensor sensors[MAX_SENSORS];
uint8_t sensorCount = 0;
uint8_t roleRom[ROLE_COUNT][8] = {};
bool converting = false;
uint32_t conversionStartedMs = 0;
uint32_t lastTempMs = 0;

void searchSensors() {
  sensorCount = 0;
  bus.reset_search();
  uint8_t rom[8];
  while (sensorCount < MAX_SENSORS && bus.search(rom)) {
    if (OneWire::crc8(rom, 7) != rom[7] || rom[0] != 0x28) continue;
    memcpy(sensors[sensorCount].rom, rom, 8);
    sensors[sensorCount].celsius = NAN;
    sensorCount++;
  }
}

float readSensor(const uint8_t *rom) {
  uint8_t data[9];
  if (!bus.reset()) return NAN;
  bus.select(rom);
  bus.write(0xBE);
  bus.read_bytes(data, sizeof(data));
  if (OneWire::crc8(data, 8) != data[8]) return NAN;
  const float celsius = static_cast<int16_t>((data[1] << 8) | data[0]) / 16.0f;
  // 85,0 er verdien føleren har før første måling.
  if (celsius == 85.0f || celsius < -20.0f || celsius > 100.0f) return NAN;
  return celsius;
}

float roleTemperature(Role role) {
  for (uint8_t i = 0; i < sensorCount; i++) {
    if (memcmp(sensors[i].rom, roleRom[role], 8) == 0) return sensors[i].celsius;
  }
  return NAN;
}

// Starter målingen og henter svaret senere, slik at programmet aldri står og venter.
void updateTemperatures() {
  const uint32_t now = millis();
  if (converting) {
    if (now - conversionStartedMs < CONVERSION_MS) return;
    for (uint8_t i = 0; i < sensorCount; i++) sensors[i].celsius = readSensor(sensors[i].rom);
    converting = false;
    return;
  }
  if (now - lastTempMs < TEMP_INTERVAL_MS) return;
  lastTempMs = now;
  if (sensorCount == 0) searchSensors();
  if (sensorCount == 0) return;
  bus.reset();
  bus.skip();
  bus.write(0x44);
  conversionStartedMs = now;
  converting = true;
}

// ---------- Totaler ----------

Preferences store;
uint64_t totalPulses = 0;
double totalKwh = 0;
uint32_t handledPulses = 0;
uint32_t lastFlowMs = 0;
bool unsaved = false;
float litersPerMinute = 0;

void loadState() {
  store.begin("gravann");
  totalPulses = store.getULong64("pulser", 0);
  totalKwh = store.getDouble("kwh", 0);
  for (uint8_t r = 0; r < ROLE_COUNT; r++) store.getBytes(ROLE_NAMES[r], roleRom[r], 8);
}

void saveTotals() {
  store.putULong64("pulser", totalPulses);
  store.putDouble("kwh", totalKwh);
  unsaved = false;
}

void updateTotals() {
  static uint32_t lastMs = 0;
  const uint32_t now = millis();
  if (now - lastMs < 1000) return;
  const uint32_t elapsedMs = now - lastMs;
  lastMs = now;

  const uint32_t count = flowCounter.count;
  const uint32_t pulses = count - handledPulses;
  handledPulses = count;
  const float liters = pulses / PULSES_PER_LITER;
  litersPerMinute = liters * 60000.0f / elapsedMs;

  if (pulses > 0) {
    totalPulses += pulses;
    const float gain = roleTemperature(OUTLET) - roleTemperature(INLET);
    if (!isnan(gain)) totalKwh += liters * gain * KWH_PER_LITER_K;
    lastFlowMs = now;
    unsaved = true;
  } else if (unsaved && now - lastFlowMs > IDLE_BEFORE_SAVE_MS) {
    saveTotals();  // bare når vannet står, fordi skriving til flash tar tid
  }
}

// ---------- Pulstest ----------
// RMT-kretsen lager et nøyaktig antall pulser på PIN_TEST uten hjelp fra programmet. Samtidig
// kjøres 1-Wire-avlesning uten pause, også uten følere tilkoblet, siden sperrene er de samme.

void runPulseTest(uint32_t pulses, uint32_t hz) {
  constexpr uint32_t TICK_HZ = 1000000;
  constexpr size_t BATCH = 200;
  static rmt_data_t symbols[BATCH];
  if (hz < 20 || hz > 900 || pulses == 0 || pulses > 100000) {
    Serial.println("Ugyldig test. Bruk 1-100000 pulser og 20-900 Hz.");
    return;
  }
  const uint32_t half = TICK_HZ / hz / 2;
  for (auto &s : symbols) {
    s.level0 = 1;
    s.duration0 = half;
    s.level1 = 0;
    s.duration1 = half;
  }
  if (!rmtInit(PIN_TEST, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, TICK_HZ)) {
    Serial.println("Pulstest: kunne ikke starte pulsgeneratoren");
    return;
  }
  gpio_input_enable(static_cast<gpio_num_t>(PIN_TEST));
  testCounter.count = 0;
  testCounter.lastUs = micros() - MIN_PULSE_GAP_US;
  attachInterruptArg(PIN_TEST, onPulse, &testCounter, RISING);

  Serial.printf("Pulstest: %lu pulser, %lu Hz\n", pulses, hz);
  uint8_t rom[8] = {0x28};
  uint32_t reads = 0;
  bool sent = true;
  for (uint32_t left = pulses; left > 0 && sent;) {
    const size_t batch = min<size_t>(left, BATCH);
    sent = rmtWriteAsync(PIN_TEST, symbols, batch);
    if (!sent) break;
    while (!rmtTransmitCompleted(PIN_TEST)) {
      uint8_t data[9];
      bus.reset();
      bus.select(rom);
      bus.write(0xBE);
      bus.read_bytes(data, sizeof(data));
      reads++;
      yield();
    }
    left -= batch;
  }
  delay(20);
  detachInterrupt(PIN_TEST);
  rmtDeinit(PIN_TEST);
  const uint32_t counted = testCounter.count;
  if (!sent) {
    Serial.println("Pulstest: AVBRUTT, pulsgeneratoren stoppet");
    return;
  }
  Serial.printf("Pulstest: %s, sendt %lu, talt %lu, temperaturavlesninger %lu, Wi-Fi %s\n",
                counted == pulses ? "OK" : "FEIL", pulses, counted, reads,
                WiFi.isConnected() ? "tilkoblet" : "ikke tilkoblet");
  converting = false;
}

// ---------- Status ----------

String jsonNumber(double value, uint8_t decimals) {
  return isnan(value) ? String("null") : String(value, static_cast<unsigned int>(decimals));
}

String statusJson() {
  String json = "{\"liter\":" + jsonNumber(totalPulses / static_cast<double>(PULSES_PER_LITER), 2);
  json += ",\"liter_per_minutt\":" + jsonNumber(litersPerMinute, 2);
  json += ",\"spart_kwh\":" + jsonNumber(totalKwh, 4);
  for (uint8_t r = 0; r < ROLE_COUNT; r++) {
    json += String(",\"temp_") + ROLE_NAMES[r] + "\":" +
            jsonNumber(roleTemperature(static_cast<Role>(r)), 2);
  }
  json += ",\"folere\":" + String(sensorCount);
  json += ",\"wifi_dbm\":" + (WiFi.isConnected() ? String(WiFi.RSSI()) : String("null"));
  json += ",\"oppetid_s\":" + String(millis() / 1000) + "}";
  return json;
}

void printSensors() {
  searchSensors();
  converting = false;
  Serial.printf("Fant %u temperaturfølere\n", sensorCount);
  for (uint8_t i = 0; i < sensorCount; i++) {
    Serial.printf("  %u: ", i);
    for (uint8_t b : sensors[i].rom) Serial.printf("%02X", b);
    for (uint8_t r = 0; r < ROLE_COUNT; r++) {
      if (memcmp(sensors[i].rom, roleRom[r], 8) == 0) Serial.printf(" (%s)", ROLE_NAMES[r]);
    }
    Serial.println();
  }
}

void assignRole(const String &name, int index) {
  for (uint8_t r = 0; r < ROLE_COUNT; r++) {
    if (name != ROLE_NAMES[r]) continue;
    if (index < 0 || index >= sensorCount) break;
    memcpy(roleRom[r], sensors[index].rom, 8);
    store.putBytes(ROLE_NAMES[r], roleRom[r], 8);
    printSensors();
    return;
  }
  Serial.println("Bruk: rolle inn|ut|tank <nummer fra folere>");
}

// ---------- Wi-Fi og kommandoer ----------

WiFiManager wifiManager;
WebServer server(80);
bool serverStarted = false;

void updateNetwork() {
  wifiManager.process();
  if (!serverStarted && WiFi.isConnected() && !wifiManager.getConfigPortalActive()) {
    server.on("/", []() { server.send(200, "application/json", statusJson()); });
    server.begin();
    serverStarted = true;
    Serial.printf("Wi-Fi: tilkoblet, http://%s/, signal %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  }
  if (serverStarted) server.handleClient();
}

void handleCommand(String line) {
  line.trim();
  if (line == "status") {
    Serial.println(statusJson());
  } else if (line == "folere") {
    printSensors();
  } else if (line.startsWith("rolle ")) {
    const int space = line.indexOf(' ', 6);
    if (space > 0 && isDigit(line[space + 1])) {
      assignRole(line.substring(6, space), line.substring(space + 1).toInt());
    } else {
      assignRole("", -1);
    }
  } else if (line == "test") {
    runPulseTest(5000, 250);
  } else if (line.startsWith("test ")) {
    const int space = line.indexOf(' ', 5);
    runPulseTest(line.substring(5).toInt(), space > 0 ? line.substring(space + 1).toInt() : 250);
  } else if (line == "wifi-glem") {
    wifiManager.resetSettings();
    Serial.println("Wi-Fi-nettet er glemt, starter på nytt");
    delay(200);
    ESP.restart();
  } else if (line.length() > 0) {
    Serial.println("Kommandoer: status | folere | rolle inn|ut|tank <nr> | test [pulser] [Hz] | wifi-glem");
  }
}

void readCommands() {
  static String line;
  while (Serial.available()) {
    const char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (line.length() > 0) handleCommand(line);
      line = "";
    } else if (line.length() < 80) {
      line += c;
    }
  }
}

void setup() {
  Serial.begin(115200);
  loadState();

  pinMode(PIN_FLOW, INPUT_PULLUP);
  attachInterruptArg(PIN_FLOW, onPulse, &flowCounter, FALLING);

  WiFi.mode(WIFI_STA);
  wifiManager.setConfigPortalBlocking(false);
  wifiManager.setConnectTimeout(20);
  if (!wifiManager.autoConnect("Gravann-oppsett")) {
    Serial.println("Wi-Fi: ikke satt opp. Koble mobilen til nettet Gravann-oppsett.");
  }
}

void loop() {
  readCommands();
  updateTemperatures();
  updateTotals();
  updateNetwork();
  delay(2);
}
