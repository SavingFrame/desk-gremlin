#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <Wire.h>

#include "config.h"

namespace {
constexpr int kWidth = 128;
constexpr int kHeight = 64;
constexpr int kSda = 21;
constexpr int kScl = 22;
constexpr uint8_t kOledAddress = 0x3C;
constexpr unsigned long kPollMs = 3000;
constexpr unsigned long kPageMs = 5000;
constexpr unsigned long kErrorVisibleMs = 60000;
constexpr unsigned long kPixelShiftMs = 60000;
constexpr uint8_t kOledContrast = 0x60;
constexpr uint8_t kMaxAgents = 3;
constexpr uint8_t kMaxUsageWindows = 2;
constexpr uint8_t kHistorySize = 60;
constexpr uint8_t kPageCount = 3;

Adafruit_SSD1306 display(kWidth, kHeight, &Wire, -1);

struct AgentStatus {
  String name;
  String state;
  String tool;
};

struct UsageWindow {
  String label;
  int remaining = 0;
  int resetMinutes = 0;
};

struct History {
  float cpu[kHistorySize] = {};
  float temperature[kHistorySize] = {};
  float ram[kHistorySize] = {};
  float netDown[kHistorySize] = {};
  float netUp[kHistorySize] = {};
  uint8_t next = 0;
  uint8_t count = 0;
};

struct Stats {
  float cpu = 0;
  float temp = 0;
  float ramUsed = 0;
  float ramTotal = 0;
  float netDown = 0;
  float netUp = 0;
  String clock = "--:--";
  String date = "Waiting for PC";
  String weatherCity;
  String weatherCondition;
  int weatherTemp = 0;
  String eventTitle;
  String eventWhen;
  AgentStatus agents[kMaxAgents];
  uint8_t agentCount = 0;
  uint8_t agentBusy = 0;
  uint8_t agentIdle = 0;
  bool codexUsageAvailable = false;
  String codexPlan;
  String codexCredits;
  UsageWindow usageWindows[kMaxUsageWindows];
  uint8_t usageWindowCount = 0;
  bool valid = false;
};

Stats stats;
History history;
unsigned long lastPoll = 0;
unsigned long lastPageChange = 0;
uint8_t page = 0;
bool panelPowered = true;
bool invalidTimerActive = false;
unsigned long invalidSince = 0;
int8_t pixelShiftX = 0;
int8_t pixelShiftY = 0;

void setPanelPower(bool powered) {
  if (panelPowered == powered) return;
  display.ssd1306_command(powered ? SSD1306_DISPLAYON : SSD1306_DISPLAYOFF);
  panelPowered = powered;
}

void updatePixelShift() {
  const uint8_t phase = (millis() / kPixelShiftMs) % 4;
  pixelShiftX = phase == 1 || phase == 2 ? 1 : 0;
  pixelShiftY = phase >= 2 ? 1 : 0;
}

void cursor(int x, int y) {
  display.setCursor(x + pixelShiftX, y + pixelShiftY);
}

void divider(int y) {
  display.drawLine(1 + pixelShiftX, y + pixelShiftY,
                   125 + pixelShiftX, y + pixelShiftY, SSD1306_WHITE);
}

void bar(int x, int y, int width, int height, float value, float maximum) {
  display.drawRect(x + pixelShiftX, y + pixelShiftY, width, height, SSD1306_WHITE);
  if (maximum <= 0 || width <= 2 || height <= 2) return;
  const int fill = constrain(static_cast<int>((width - 2) * value / maximum), 0, width - 2);
  if (fill > 0) {
    display.fillRect(x + 1 + pixelShiftX, y + 1 + pixelShiftY,
                     fill, height - 2, SSD1306_WHITE);
  }
}

void sparkline(int x, int y, int width, int height, const float *values,
               float maximum = 0) {
  if (history.count < 2 || width < 2 || height < 2) return;
  if (maximum <= 0) {
    for (uint8_t i = 0; i < history.count; ++i) {
      const uint8_t index = (history.next + kHistorySize - history.count + i) % kHistorySize;
      maximum = max(maximum, values[index]);
    }
  }
  maximum = max(maximum, 0.1f);
  int previousX = x;
  int previousY = y + height - 1;
  for (uint8_t i = 0; i < history.count; ++i) {
    const uint8_t index = (history.next + kHistorySize - history.count + i) % kHistorySize;
    const int pointX = x + static_cast<int>((width - 1L) * i / (kHistorySize - 1));
    const int pointY = y + height - 1 - constrain(
        static_cast<int>((height - 1) * values[index] / maximum), 0, height - 1);
    if (i > 0) {
      display.drawLine(previousX + pixelShiftX, previousY + pixelShiftY,
                       pointX + pixelShiftX, pointY + pixelShiftY, SSD1306_WHITE);
    }
    previousX = pointX;
    previousY = pointY;
  }
}

void recordHistory() {
  history.cpu[history.next] = stats.cpu;
  history.temperature[history.next] = stats.temp;
  history.ram[history.next] = stats.ramTotal > 0
      ? 100.0f * stats.ramUsed / stats.ramTotal : 0;
  history.netDown[history.next] = stats.netDown;
  history.netUp[history.next] = stats.netUp;
  history.next = (history.next + 1) % kHistorySize;
  history.count = min<uint8_t>(history.count + 1, kHistorySize);
}

void markStatsInvalid() {
  if (!invalidTimerActive) {
    invalidTimerActive = true;
    invalidSince = millis();
  }
  stats.valid = false;
}

String clipped(const String &value, size_t maxChars) {
  if (value.length() <= maxChars) return value;
  if (maxChars < 4) return value.substring(0, maxChars);
  return value.substring(0, maxChars - 3) + "...";
}

void centered(const String &text, int y, uint8_t size = 1) {
  display.setTextSize(size);
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(text, 0, y, &x1, &y1, &w, &h);
  cursor(max(0, (kWidth - static_cast<int>(w)) / 2), y);
  display.print(text);
}

String resetLabel(int minutes) {
  if (minutes < 60) return String(minutes) + "m";
  if (minutes < 1440) return String((minutes + 59) / 60) + "h";
  return String((minutes + 1439) / 1440) + "d";
}

String agentLabel(const AgentStatus &agent) {
  if (agent.state == "waiting") return "WAIT";
  if (agent.state == "thinking") return "THINK";
  if (agent.state == "idle") return "IDLE";
  if (agent.tool.length()) {
    String label = agent.tool;
    label.replace("_", " ");
    label.toUpperCase();
    return clipped(label, 7);
  }
  return "WORK";
}

void drawSetup() {
  display.clearDisplay();
  centered("DESK GREMLIN", 0);
  centered("needs Wi-Fi", 18, 2);
  centered("Edit", 43);
  centered("include/config.h", 53);
  display.display();
}

void drawConnecting() {
  display.clearDisplay();
  centered("DESK GREMLIN", 0);
  centered("o     o", 19, 2);
  centered("Finding Wi-Fi...", 52);
  display.display();
}

void drawOffline() {
  display.clearDisplay();
  centered("PC DISAPPEARED", 0);
  centered("x     x", 18, 2);
  centered("___", 39, 2);
  centered(WiFi.status() == WL_CONNECTED ? "HTTP went bonk" : "Wi-Fi went bonk", 55);
  display.display();
}

void drawSystem() {
  display.setTextSize(1);
  cursor(0, 0);
  display.print("SYSTEM");
  cursor(92, 0);
  display.printf("%2.0f C", stats.temp);
  divider(10);

  cursor(0, 14);
  display.printf("CPU%2.0f", stats.cpu);
  sparkline(40, 12, 87, 12, history.cpu, 100);

  const float ramPercent = stats.ramTotal > 0
      ? 100.0f * stats.ramUsed / stats.ramTotal : 0;
  cursor(0, 28);
  display.printf("RAM%2.0f", ramPercent);
  bar(40, 27, 87, 7, ramPercent, 100);

  cursor(0, 41);
  display.print("DOWN");
  sparkline(28, 37, 99, 11, history.netDown);
  cursor(0, 54);
  display.print("UP");
  sparkline(28, 50, 99, 11, history.netUp);
}

void drawActivity() {
  display.setTextSize(1);
  cursor(0, 0);
  display.print("ACTIVITY");
  const String plan = clipped(stats.codexPlan, 8);
  cursor(128 - plan.length() * 6, 0);
  display.print(plan);
  divider(10);

  int y = 14;
  if (stats.agentCount) {
    const AgentStatus &agent = stats.agents[0];
    const String label = agentLabel(agent);
    cursor(0, y);
    display.print(clipped(agent.name, 12));
    cursor(128 - label.length() * 6, y);
    display.print(label);
    y += 14;
  }

  if (!stats.codexUsageAvailable) {
    for (uint8_t i = 1; i < stats.agentCount && y <= 54; ++i, y += 14) {
      const String label = agentLabel(stats.agents[i]);
      cursor(0, y);
      display.print(clipped(stats.agents[i].name, 12));
      cursor(128 - label.length() * 6, y);
      display.print(label);
    }
    return;
  }

  if (!stats.usageWindowCount) {
    centered(stats.codexCredits.length() ? stats.codexCredits : "Usage based plan", y + 8);
    return;
  }

  const int availableHeight = 63 - y;
  const int rowHeight = availableHeight / stats.usageWindowCount;
  for (uint8_t i = 0; i < stats.usageWindowCount; ++i) {
    const UsageWindow &window = stats.usageWindows[i];
    const int textY = y + i * rowHeight;
    cursor(0, textY);
    display.printf("%s %d%%", clipped(window.label, 5).c_str(), window.remaining);
    const String reset = "R" + resetLabel(window.resetMinutes);
    cursor(128 - reset.length() * 6, textY);
    display.print(reset);
    bar(0, textY + 9, 127, 5, window.remaining, 100);
  }
}

void drawClock() {
  centered(stats.clock, 0, 2);
  centered(stats.date, 18);
  divider(29);

  cursor(0, 33);
  display.printf("%d C  %s", stats.weatherTemp,
                 clipped(stats.weatherCondition, 14).c_str());
  cursor(0, 45);
  if (stats.eventWhen.length()) {
    display.print(clipped(stats.eventWhen + "  " + stats.eventTitle, 21));
  } else {
    display.print(clipped(stats.eventTitle, 21));
  }
  cursor(0, 55);
  display.print(clipped(stats.weatherCity, 21));
}

void drawScreen() {
  updatePixelShift();
  if (!stats.valid) {
    if (!invalidTimerActive) {
      invalidTimerActive = true;
      invalidSince = millis();
    }
    if (millis() - invalidSince >= kErrorVisibleMs) {
      setPanelPower(false);
      return;
    }
  }

  setPanelPower(true);
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextWrap(false);
  if (!stats.valid) {
    drawOffline();
    return;
  }

  if (page == 0) drawSystem();
  else if (page == 1) drawActivity();
  else drawClock();
  display.display();
}

bool pageAvailable(uint8_t candidate) {
  if (candidate == 1) return stats.agentCount > 0 || stats.codexUsageAvailable;
  return true;
}

void advancePage() {
  do {
    page = (page + 1) % kPageCount;
  } while (!pageAvailable(page));
}

bool fetchStats() {
  if (WiFi.status() != WL_CONNECTED) {
    markStatsInvalid();
    return false;
  }

  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(4000);
  if (!http.begin(STATS_URL)) {
    markStatsInvalid();
    return false;
  }
  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    Serial.printf("Stats request failed: HTTP %d\n", status);
    http.end();
    markStatsInvalid();
    return false;
  }

  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, http.getStream());
  http.end();
  if (error) {
    Serial.printf("Bad JSON: %s\n", error.c_str());
    markStatsInvalid();
    return false;
  }

  stats.cpu = doc["cpu"] | 0.0f;
  stats.temp = doc["cpu_temp"] | 0.0f;
  stats.ramUsed = doc["ram_used_gb"] | 0.0f;
  stats.ramTotal = doc["ram_total_gb"] | 0.0f;
  stats.netDown = doc["net_down"] | 0.0f;
  stats.netUp = doc["net_up"] | 0.0f;
  stats.clock = doc["clock"] | "--:--";
  stats.date = doc["date"] | "Waiting for PC";
  stats.weatherCity = doc["weather"]["city"] | "";
  stats.weatherCondition = doc["weather"]["condition"] | "Unavailable";
  stats.weatherTemp = doc["weather"]["temp"] | 0;
  stats.eventTitle = doc["calendar"]["title"] | "";
  stats.eventWhen = doc["calendar"]["when"] | "";
  stats.agentBusy = doc["agents"]["busy"] | 0;
  stats.agentIdle = doc["agents"]["idle"] | 0;
  stats.agentCount = 0;
  for (JsonObject agent : doc["agents"]["items"].as<JsonArray>()) {
    const String state = agent["state"] | "idle";
    if (state == "idle") continue;
    if (stats.agentCount >= kMaxAgents) break;
    AgentStatus &target = stats.agents[stats.agentCount++];
    target.name = agent["name"] | "pi";
    target.state = state;
    target.tool = agent["tool"] | "";
  }
  stats.codexUsageAvailable = doc["codex_usage"]["available"] | false;
  stats.codexPlan = doc["codex_usage"]["plan"] | "";
  stats.codexCredits = doc["codex_usage"]["credits"] | "";
  stats.usageWindowCount = 0;
  for (JsonObject window : doc["codex_usage"]["windows"].as<JsonArray>()) {
    if (stats.usageWindowCount >= kMaxUsageWindows) break;
    UsageWindow &target = stats.usageWindows[stats.usageWindowCount++];
    target.label = window["label"] | "Limit";
    target.remaining = window["remaining"] | 0;
    target.resetMinutes = window["reset_minutes"] | 0;
  }
  stats.valid = true;
  recordHistory();
  invalidTimerActive = false;
  setPanelPower(true);
  return true;
}
}  // namespace

void setup() {
  Serial.begin(115200);
  Wire.begin(kSda, kScl);
  if (!display.begin(SSD1306_SWITCHCAPVCC, kOledAddress)) {
    Serial.println("SSD1306 not found at address 0x3C");
    while (true) delay(1000);
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.ssd1306_command(SSD1306_SETCONTRAST);
  display.ssd1306_command(kOledContrast);

  if (strlen(WIFI_SSID) == 0) {
    invalidTimerActive = true;
    invalidSince = millis();
    drawSetup();
    return;
  }

  drawConnecting();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 15000) delay(250);
  Serial.printf("Wi-Fi status: %d, IP: %s\n", WiFi.status(), WiFi.localIP().toString().c_str());
  fetchStats();
  drawScreen();
}

void loop() {
  if (strlen(WIFI_SSID) == 0) {
    if (millis() - invalidSince >= kErrorVisibleMs) setPanelPower(false);
    delay(1000);
    return;
  }

  const unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) WiFi.reconnect();
  if (now - lastPoll >= kPollMs) {
    lastPoll = now;
    fetchStats();
    drawScreen();
  }
  if (now - lastPageChange >= kPageMs) {
    lastPageChange = now;
    advancePage();
    drawScreen();
  }
  delay(20);
}
