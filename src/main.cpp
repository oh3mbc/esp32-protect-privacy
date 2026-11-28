#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_task_wdt.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "secrets.h"

uint8_t PHONE_BT_MAC[] = SECRET_PHONE_BT_MAC;

const int STATUS_LED_PIN              = 2;     // Onboard blue LED
const unsigned long CHECK_INTERVAL_MS = 20000; // 20 seconds
const int AWAY_THRESHOLD              = 4;     // 4 misses (~80-100s) -> privacy OFF

volatile bool btReplyReceived = false;
volatile bool btScanDone      = false;

int currentState = -1;
int missCount    = 0;

void btGapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  if (event == ESP_BT_GAP_READ_REMOTE_NAME_EVT) {
    if (memcmp(param->read_rmt_name.bda, PHONE_BT_MAC, 6) == 0) {
      if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
        btReplyReceived = true;
      }
      btScanDone = true;
    }
  }
}

bool isPhoneNearby() {
  btReplyReceived = false;
  btScanDone      = false;

  esp_err_t err = esp_bt_gap_read_remote_name(PHONE_BT_MAC);
  if (err != ESP_OK) {
    Serial.printf("[BT] Query failed to start: %d\n", err);
    return false;
  }

  unsigned long start = millis();
  while (!btScanDone && (millis() - start < 5000)) {
    esp_task_wdt_reset();
    delay(50);
  }
  return btReplyReceived;
}

bool setFullPrivacy(bool enable) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WiFi] Disconnected, skipping API call");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(10);

  HTTPClient http;
  const char* headerKeys[] = {"Set-Cookie", "X-CSRF-Token"};
  http.collectHeaders(headerKeys, 2);

  String loginUrl = String("https://") + SECRET_PROTECT_HOST + "/api/auth/login";
  if (!http.begin(client, loginUrl)) {
    Serial.println("[HTTP] Failed to begin login request");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  String loginBody = String("{\"username\":\"") + SECRET_PROTECT_USER +
                     "\",\"password\":\"" + SECRET_PROTECT_PASS + "\",\"rememberMe\":false}";

  int loginCode = http.POST(loginBody);
  esp_task_wdt_reset();

  if (loginCode != 200) {
    Serial.printf("[HTTP] Login failed, status: %d\n", loginCode);
    http.end();
    return false;
  }

  String cookie    = http.header("Set-Cookie");
  String csrfToken = http.header("X-CSRF-Token");
  http.end();

  int semiIdx = cookie.indexOf(';');
  if (semiIdx > 0) {
    cookie = cookie.substring(0, semiIdx);
  }

  String patchUrl = String("https://") + SECRET_PROTECT_HOST + "/proxy/protect/api/cameras/" + SECRET_CAMERA_ID;
  if (!http.begin(client, patchUrl)) {
    Serial.println("[HTTP] Failed to begin PATCH request");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  if (cookie.length() > 0)    http.addHeader("Cookie", cookie);
  if (csrfToken.length() > 0) http.addHeader("X-CSRF-Token", csrfToken);

  String patchBody;
  if (enable) {
    String ob = "[";
    String cb = "]";
    String p1 = ob + "0,0" + cb;
    String p2 = ob + "1,0" + cb;
    String p3 = ob + "1,1" + cb;
    String p4 = ob + "0,1" + cb;
    String pts = ob + p1 + "," + p2 + "," + p3 + "," + p4 + cb;
    patchBody = String("{\"privacyZones\":") + ob + "{\"id\":1,\"name\":\"Privacy\",\"color\":\"#000000\",\"points\":" + pts + "}" + cb + ",\"micVolume\":0}";
  } else {
    patchBody = "{\"privacyZones\":[],\"micVolume\":100}";
  }

  int patchCode = http.PATCH(patchBody);
  esp_task_wdt_reset();
  http.end();

  if (patchCode == 200 || patchCode == 204) {
    digitalWrite(STATUS_LED_PIN, enable ? HIGH : LOW);
    Serial.printf("[Protect] Success: Full-screen Privacy %s\n", enable ? "ENABLED" : "DISABLED");
    return true;
  }

  Serial.printf("[Protect] PATCH failed, status: %d\n", patchCode);
  return false;
}

void setup() {
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  Serial.begin(115200);
  delay(500);
  Serial.println("\nStarting ESP32S UniFi Protect Bluetooth Privacy Monitor...");

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  esp_task_wdt_config_t wdt_config = {
    .timeout_ms = 30000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_init(&wdt_config);
#else
  esp_task_wdt_init(30, true);
#endif
  esp_task_wdt_add(NULL);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(SECRET_WIFI_SSID, SECRET_WIFI_PASS);
  Serial.print("[WiFi] Connecting");

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - wifiStart > 30000) {
      Serial.println("\n[WiFi] Connection timeout, restarting...");
      ESP.restart();
    }
    esp_task_wdt_reset();
    delay(500);
    Serial.print(".");
  }
  Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());

  if (!btStart()) {
    Serial.println("[BT] Controller start failed!");
  }
  if (esp_bluedroid_init() != ESP_OK || esp_bluedroid_enable() != ESP_OK) {
    Serial.println("[BT] Bluedroid init failed!");
  }
  esp_bt_gap_register_callback(btGapCallback);
  Serial.println("[BT] Ready.");
}

void loop() {
  esp_task_wdt_reset();

  bool nearby = isPhoneNearby();
  if (nearby) {
    missCount = 0;
    if (currentState != 1) {
      Serial.println("[State] Phone detected nearby -> Enabling privacy...");
      if (setFullPrivacy(true)) {
        currentState = 1;
      }
    }
  } else {
    missCount++;
    if (currentState != 0 && missCount >= AWAY_THRESHOLD) {
      Serial.printf("[State] Phone away (%d misses) -> Disabling privacy...\n", missCount);
      if (setFullPrivacy(false)) {
        currentState = 0;
      }
    }
  }

  unsigned long waitStart = millis();
  while (millis() - waitStart < CHECK_INTERVAL_MS) {
    esp_task_wdt_reset();
    delay(250);
  }
}
