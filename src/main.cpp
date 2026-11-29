#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"

const size_t MAX_BT_DEVICES = 32;

struct DiscoveredBluetoothDevice {
  uint8_t mac[6];
  char name[64];
};

struct RuntimeSettings {
  String wifiSsid;
  String wifiPass;
  String protectHost;
  String protectUser;
  String protectPass;
  String cameraIds;
  String bluetoothMacs;
  String bluetoothDeviceNames[MAX_BT_DEVICES];
};

RuntimeSettings settings;
Preferences preferences;
WebServer webServer(80);
DiscoveredBluetoothDevice discoveredBluetoothDevices[MAX_BT_DEVICES];
volatile size_t discoveredBluetoothCount = 0;
volatile bool bluetoothInquiryActive = false;
volatile bool bluetoothInquiryDone = false;
bool bluetoothReady = false;
bool wifiSetupAccessPoint = false;
String wifiSetupSsid;

const int STATUS_LED_PIN              = 2;     // Onboard blue LED
const int FACTORY_RESET_BUTTON_PIN    = 0;     // BOOT button on NodeMCU-32S
const unsigned long CHECK_INTERVAL_MS = 5000; // 5 seconds between inquiries
const int AWAY_THRESHOLD              = 4;    // 4 misses (~60-100s) -> privacy OFF
const unsigned long FACTORY_RESET_HOLD_MS = 5000;
const unsigned long BOOT_DOUBLE_CLICK_MS = 500;

int currentState = -1;
int missCount    = 0;
String pendingCameraUnblocks;
unsigned long lastCameraUnblockAttempt = 0;
bool statusLedBlinking = false;
unsigned long statusLedBlinkStartedAt = 0;
unsigned long factoryResetButtonPressedAt = 0;
bool factoryResetButtonTiming = false;
bool factoryResetButtonHandled = false;
bool factoryResetButtonWasPressed = false;
unsigned long bootDoubleClickFirstAt = 0;
uint8_t bootDoubleClickCount = 0;
bool manualPrivacyOverride = false;
bool manualPrivacyEnabled = false;

String formatBluetoothMac(const uint8_t macAddress[6]);
bool normalizeBluetoothMacs(const String& values, String& normalized);
String cameraIdsNotIn(const String& candidates, const String& retainedIds);
bool setCameraPrivacy(const String& cameraIds, bool enable);
bool setFullPrivacy(bool enable);
bool processPendingCameraUnblocks();

void updateStatusLed() {
  bool shouldBlink = wifiSetupAccessPoint ||
                     digitalRead(FACTORY_RESET_BUTTON_PIN) == LOW;
  if (shouldBlink != statusLedBlinking) {
    statusLedBlinking = shouldBlink;
    statusLedBlinkStartedAt = millis();
  }

  if (shouldBlink) {
    bool ledOn = (millis() - statusLedBlinkStartedAt) % 2000 < 1000;
    digitalWrite(STATUS_LED_PIN, ledOn ? HIGH : LOW);
  } else {
    digitalWrite(STATUS_LED_PIN, currentState == 1 ? HIGH : LOW);
  }
}

String bluetoothMacToken(const String& address) {
  String token;
  token.reserve(12);
  for (size_t i = 0; i < address.length(); i++) {
    if (address[i] != ':') token += static_cast<char>(toupper(address[i]));
  }
  return token;
}

String bluetoothNamePreferenceKey(const String& address) {
  return String("bn") + bluetoothMacToken(address);
}

String bluetoothNameFormField(const String& address) {
  return String("bt_name_") + bluetoothMacToken(address);
}

String bluetoothCheckboxFormField(const String& address) {
  return String("monitored_mac_") + bluetoothMacToken(address);
}

String configuredBluetoothName(const String& address) {
  size_t deviceIndex = 0;
  int start = 0;
  while (start < settings.bluetoothMacs.length() &&
         deviceIndex < MAX_BT_DEVICES) {
    int separator = settings.bluetoothMacs.indexOf(',', start);
    String savedAddress = separator < 0 ? settings.bluetoothMacs.substring(start) :
                                         settings.bluetoothMacs.substring(start, separator);
    savedAddress.trim();
    if (savedAddress.equalsIgnoreCase(address)) {
      return settings.bluetoothDeviceNames[deviceIndex];
    }
    deviceIndex++;
    if (separator < 0) break;
    start = separator + 1;
  }
  return "";
}

bool performFactoryReset(String& failureReason) {
  String cameraIdsToClear = settings.cameraIds;
  if (pendingCameraUnblocks.length() > 0) {
    if (cameraIdsToClear.length() > 0) cameraIdsToClear += ',';
    cameraIdsToClear += pendingCameraUnblocks;
  }
  cameraIdsToClear = cameraIdsNotIn(cameraIdsToClear, "");
  if (cameraIdsToClear.length() > 0 &&
      !setCameraPrivacy(cameraIdsToClear, false)) {
    failureReason = "could not clear Protect camera privacy";
    return false;
  }

  if (!preferences.begin("privacy", false)) {
    failureReason = "could not open settings storage";
    return false;
  }
  bool cleared = preferences.clear();
  preferences.end();
  if (!cleared) {
    failureReason = "could not clear saved settings";
    return false;
  }

  Serial.println("Saved settings cleared; restarting");
  return true;
}

void handleBootDoubleClick() {
  if (manualPrivacyOverride) {
    currentState = manualPrivacyEnabled ? 1 : 0;
    missCount = 0;
  } else if (settings.cameraIds.length() == 0) {
    Serial.println("Could not toggle privacy: no cameras are configured");
    return;
  }

  bool nextPrivacyState = manualPrivacyOverride
    ? !manualPrivacyEnabled
    : true;

  if (!setFullPrivacy(nextPrivacyState)) {
    Serial.printf("Could not %s camera privacy with BOOT double click\n",
                  nextPrivacyState ? "enable" : "disable");
    return;
  }

  manualPrivacyOverride = true;
  manualPrivacyEnabled = nextPrivacyState;
  currentState = nextPrivacyState ? 1 : 0;
  missCount = 0;
  Serial.printf("Privacy %s by BOOT double click\n",
                nextPrivacyState ? "enabled" : "disabled");
}

void pollFactoryResetButton() {
  updateStatusLed();
  bool buttonPressed = digitalRead(FACTORY_RESET_BUTTON_PIN) == LOW;

  if (!buttonPressed) {
    if (factoryResetButtonWasPressed &&
        millis() - factoryResetButtonPressedAt < FACTORY_RESET_HOLD_MS &&
        !factoryResetButtonHandled) {
      if (bootDoubleClickCount == 0) {
        bootDoubleClickFirstAt = millis();
      }
      bootDoubleClickCount++;
      if (bootDoubleClickCount == 2 &&
          millis() - bootDoubleClickFirstAt <= BOOT_DOUBLE_CLICK_MS) {
        bootDoubleClickCount = 0;
        bootDoubleClickFirstAt = 0;
        handleBootDoubleClick();
      } else if (bootDoubleClickCount > 1) {
        bootDoubleClickCount = 0;
        bootDoubleClickFirstAt = 0;
      }
    }

    factoryResetButtonWasPressed = false;
    factoryResetButtonTiming = false;
    factoryResetButtonHandled = false;

    if (bootDoubleClickCount == 1 &&
        millis() - bootDoubleClickFirstAt > BOOT_DOUBLE_CLICK_MS) {
      bootDoubleClickCount = 0;
      bootDoubleClickFirstAt = 0;
    }
    return;
  }

  if (!factoryResetButtonWasPressed) {
    factoryResetButtonWasPressed = true;
    factoryResetButtonTiming = true;
    factoryResetButtonPressedAt = millis();
    factoryResetButtonHandled = false;
  }
  if (factoryResetButtonHandled ||
      millis() - factoryResetButtonPressedAt < FACTORY_RESET_HOLD_MS) {
    return;
  }

  factoryResetButtonHandled = true;
  Serial.println("Factory reset requested");
  String failureReason;
  if (!performFactoryReset(failureReason)) {
    Serial.printf("Factory reset aborted: %s\n", failureReason.c_str());
    return;
  }

  delay(300);
  ESP.restart();
}

bool hasConfiguredWifiCredentials() {
  return settings.wifiSsid.length() > 0 &&
         settings.wifiSsid != "YOUR_WIFI_SSID" &&
         settings.wifiPass != "YOUR_WIFI_PASSWORD";
}

void loadSettings() {
  preferences.begin("privacy", true);
  settings.wifiSsid = preferences.isKey("wifi_ssid")
    ? preferences.getString("wifi_ssid") : "";
  settings.wifiPass = preferences.isKey("wifi_pass")
    ? preferences.getString("wifi_pass") : "";
  settings.protectHost = preferences.isKey("protect_host")
    ? preferences.getString("protect_host") : "";
  settings.protectUser = preferences.isKey("protect_user")
    ? preferences.getString("protect_user") : "admin";
  settings.protectPass = preferences.isKey("protect_pass")
    ? preferences.getString("protect_pass") : "admin";
  if (preferences.isKey("camera_ids")) {
    settings.cameraIds = preferences.getString("camera_ids");
  } else {
    settings.cameraIds = preferences.isKey("camera_id")
      ? preferences.getString("camera_id") : "";
  }
  pendingCameraUnblocks = preferences.isKey("cam_unblock")
    ? preferences.getString("cam_unblock") : "";
  String bluetoothMacs;
  if (preferences.isKey("bt_macs")) {
    bluetoothMacs = preferences.getString("bt_macs");
  } else if (preferences.isKey("phone_macs")) {
    bluetoothMacs = preferences.getString("phone_macs");
  } else if (preferences.isKey("phone_mac")) {
    bluetoothMacs = preferences.getString("phone_mac");
  }
  preferences.end();

  if (preferences.begin("privacy", false)) {
    if (preferences.isKey("cam_leds") && !preferences.remove("cam_leds")) {
      Serial.println("Could not remove obsolete camera LED state from storage");
    }
    preferences.end();
  } else {
    Serial.println("Could not open settings storage to remove obsolete camera LED state");
  }

  if (!normalizeBluetoothMacs(bluetoothMacs, settings.bluetoothMacs)) {
    settings.bluetoothMacs = "";
  }

  if (preferences.begin("privacy", true)) {
    size_t deviceIndex = 0;
    int start = 0;
    while (start < settings.bluetoothMacs.length() &&
           deviceIndex < MAX_BT_DEVICES) {
      int separator = settings.bluetoothMacs.indexOf(',', start);
      String address = separator < 0 ? settings.bluetoothMacs.substring(start) :
                                      settings.bluetoothMacs.substring(start, separator);
      address.trim();
      settings.bluetoothDeviceNames[deviceIndex] =
        preferences.getString(bluetoothNamePreferenceKey(address).c_str(), "");
      deviceIndex++;
      if (separator < 0) break;
      start = separator + 1;
    }
    preferences.end();
  } else {
    Serial.println("Could not read monitored Bluetooth device names");
  }
}

String htmlEscape(const String& value) {
  String escaped;
  escaped.reserve(value.length());
  for (size_t i = 0; i < value.length(); i++) {
    switch (value[i]) {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += value[i]; break;
    }
  }
  return escaped;
}

bool hasCsvValue(const String& values, const String& target) {
  int start = 0;
  while (start < values.length()) {
    int separator = values.indexOf(',', start);
    String value = separator < 0 ? values.substring(start) : values.substring(start, separator);
    value.trim();
    if (value == target) return true;
    if (separator < 0) break;
    start = separator + 1;
  }
  return false;
}

void appendUniqueCsvValue(String& values, const String& value) {
  if (value.length() == 0 || hasCsvValue(values, value)) return;
  if (values.length() > 0) values += ',';
  values += value;
}

bool isValidCameraId(const String& id) {
  if (id.length() != 24) return false;
  for (size_t i = 0; i < id.length(); i++) {
    char value = id[i];
    if (!((value >= '0' && value <= '9') ||
          (value >= 'a' && value <= 'f') ||
          (value >= 'A' && value <= 'F'))) return false;
  }
  return true;
}

String cameraIdsNotIn(const String& candidates, const String& retainedIds) {
  String result;
  int start = 0;
  while (start < candidates.length()) {
    int separator = candidates.indexOf(',', start);
    String id = separator < 0 ? candidates.substring(start) :
                               candidates.substring(start, separator);
    id.trim();
    if (isValidCameraId(id) && !hasCsvValue(retainedIds, id)) {
      appendUniqueCsvValue(result, id);
    }
    if (separator < 0) break;
    start = separator + 1;
  }
  return result;
}

String formatBluetoothMac(const uint8_t macAddress[6]) {
  char mac[18];
  snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
           macAddress[0], macAddress[1], macAddress[2],
           macAddress[3], macAddress[4], macAddress[5]);
  return String(mac);
}

bool parseBluetoothMac(const String& value, uint8_t mac[6]) {
  if (value.length() != 17) return false;

  for (int i = 0; i < 6; i++) {
    int position = i * 3;
    if (i > 0 && value[position - 1] != ':') return false;
    int high = value[position];
    int low = value[position + 1];
    high = high >= '0' && high <= '9' ? high - '0' :
           high >= 'a' && high <= 'f' ? high - 'a' + 10 :
           high >= 'A' && high <= 'F' ? high - 'A' + 10 : -1;
    low = low >= '0' && low <= '9' ? low - '0' :
          low >= 'a' && low <= 'f' ? low - 'a' + 10 :
          low >= 'A' && low <= 'F' ? low - 'A' + 10 : -1;
    if (high < 0 || low < 0) return false;
    mac[i] = static_cast<uint8_t>((high << 4) | low);
  }
  return true;
}

bool parseBluetoothMacToken(const String& token, uint8_t mac[6]) {
  if (token.length() != 12) return false;
  String address;
  address.reserve(17);
  for (size_t i = 0; i < 6; i++) {
    if (i > 0) address += ':';
    address += token.substring(i * 2, i * 2 + 2);
  }
  return parseBluetoothMac(address, mac);
}

bool normalizeBluetoothMacs(const String& values, String& normalized) {
  normalized = "";
  size_t count = 0;
  int start = 0;
  while (start < values.length()) {
    int separator = values.indexOf(',', start);
    String value = separator < 0 ? values.substring(start) :
                                  values.substring(start, separator);
    value.trim();
    if (value.length() > 0) {
      uint8_t mac[6];
      if (!parseBluetoothMac(value, mac)) return false;
      String canonicalMac = formatBluetoothMac(mac);
      if (!hasCsvValue(normalized, canonicalMac)) {
        if (count >= MAX_BT_DEVICES) return false;
        appendUniqueCsvValue(normalized, canonicalMac);
        count++;
      }
    }
    if (separator < 0) break;
    start = separator + 1;
  }
  return normalized.length() > 0;
}

void appendBluetoothOption(String& options, const String& address,
                           const String& name, bool checked,
                           const String& rememberedName) {
  String visibleName = name.length() > 0 ? name : "Unnamed device";
  String visibleAddress = address.length() > 0 ? address : "Address unavailable";
  options.reserve(options.length() + visibleName.length() * 6 +
                  visibleAddress.length() + 240);
  options += F("<label class='bt-option'><input type='checkbox' name='");
  options += bluetoothCheckboxFormField(address);
  options += F("' value='");
  options += address;
  options += '\'';
  if (checked) options += F(" checked");
  options += F("><span class='bt-name'>");
  options += htmlEscape(visibleName);
  options += F("</span><code class='bt-address'>");
  options += htmlEscape(visibleAddress);
  options += F("</code></label><input type='hidden' name='");
  options += bluetoothNameFormField(address);
  options += F("' value='");
  options += htmlEscape(rememberedName);
  options += F("'>");
}

bool authenticateWebRequest() {
  if (webServer.authenticate(settings.protectUser.c_str(), settings.protectPass.c_str())) {
    return true;
  }
  webServer.requestAuthentication(BASIC_AUTH, "ESP32 Privacy Monitor");
  return false;
}

bool readLineWithWatchdog(WiFiClientSecure& client, String& line) {
  line = "";
  unsigned long lastByte = millis();
  while (millis() - lastByte < 10000) {
    while (client.available()) {
      int value = client.read();
      if (value < 0) break;
      lastByte = millis();
      if (value == '\n') return true;
      if (value != '\r') line += static_cast<char>(value);
    }
    if (!client.connected()) return line.length() > 0;
    pollFactoryResetButton();
    esp_task_wdt_reset();
    delay(1);
  }
  return line.length() > 0;
}

bool protectLogin(WiFiClientSecure& client, String& allCookies, String& csrfToken,
                  String& failureReason) {
  esp_task_wdt_reset();
  if (!client.connect(settings.protectHost.c_str(), 443, 10000)) {
    char error[128] = "";
    int errorCode = client.lastError(error, sizeof(error));
    failureReason = errorCode == 0 ? "Could not connect to Protect." : error;
    Serial.printf("Protect login TLS connection failed: %s (code %d)\n",
                  failureReason.c_str(), errorCode);
    return false;
  }

  String loginBody = String("{\"username\":\"") + settings.protectUser +
                     "\",\"password\":\"" + settings.protectPass + "\",\"rememberMe\":false}";
  client.println("POST /api/auth/login HTTP/1.1");
  client.println(String("Host: ") + settings.protectHost);
  client.println("Accept: application/json");
  client.println("Content-Type: application/json");
  client.println(String("Origin: https://") + settings.protectHost);
  client.println(String("Referer: https://") + settings.protectHost + "/");
  client.println("User-Agent: ESP32-UniFi-Privacy-Monitor");
  client.println(String("Content-Length: ") + loginBody.length());
  client.println("Connection: keep-alive");
  client.println();
  client.print(loginBody);

  esp_task_wdt_reset();

  String statusLine;
  if (!readLineWithWatchdog(client, statusLine)) {
    failureReason = "Timed out waiting for the login response.";
    Serial.printf("Protect login failed: %s\n", failureReason.c_str());
    client.stop();
    return false;
  }
  statusLine.trim();
  if (!statusLine.startsWith("HTTP/1.1 200") && !statusLine.startsWith("HTTP/1.0 200")) {
    failureReason = String("Protect returned ") + statusLine;
    Serial.printf("Protect login failed: %s\n", failureReason.c_str());
    client.stop();
    return false;
  }

  allCookies = "";
  csrfToken = "";
  int contentLength = 0;
  while (client.connected() || client.available()) {
    String line;
    if (!readLineWithWatchdog(client, line)) {
      failureReason = "Timed out reading login response headers.";
      Serial.printf("Protect login failed: %s\n", failureReason.c_str());
      client.stop();
      return false;
    }
    line.trim();
    if (line.length() == 0) break;

    String lowerLine = line;
    lowerLine.toLowerCase();
    if (lowerLine.startsWith("set-cookie:")) {
      String cookieVal = line.substring(11);
      cookieVal.trim();
      int semiIdx = cookieVal.indexOf(';');
      if (semiIdx > 0) cookieVal = cookieVal.substring(0, semiIdx);
      if (allCookies.length() > 0) allCookies += "; ";
      allCookies += cookieVal;
    } else if (lowerLine.startsWith("x-csrf-token:")) {
      csrfToken = line.substring(13);
      csrfToken.trim();
    } else if (lowerLine.startsWith("content-length:")) {
      contentLength = line.substring(15).toInt();
    }
  }

  for (int i = 0; i < contentLength && client.connected(); i++) client.read();
  while (client.available()) client.read();
  esp_task_wdt_reset();
  return true;
}

bool readHttpHeaders(WiFiClientSecure& client, int& status, int& contentLength,
                     bool& chunked, String& failureReason) {
  String statusLine;
  if (!readLineWithWatchdog(client, statusLine)) {
    failureReason = "Timed out reading HTTP status line";
    return false;
  }
  statusLine.trim();
  int firstSpace = statusLine.indexOf(' ');
  if (firstSpace < 0) {
    failureReason = String("Invalid HTTP status line: ") + statusLine.substring(0, 60);
    return false;
  }
  status = statusLine.substring(firstSpace + 1, firstSpace + 4).toInt();

  contentLength = -1;
  chunked = false;
  while (client.connected() || client.available()) {
    String line;
    if (!readLineWithWatchdog(client, line)) {
      failureReason = "Timed out reading HTTP headers";
      return false;
    }
    line.trim();
    if (line.length() == 0) break;

    String lowerLine = line;
    lowerLine.toLowerCase();
    if (lowerLine.startsWith("content-length:")) {
      contentLength = line.substring(15).toInt();
    } else if (lowerLine.startsWith("transfer-encoding:") && lowerLine.indexOf("chunked") >= 0) {
      chunked = true;
    }
  }
  return true;
}

class HttpBodyReader {
public:
  HttpBodyReader(WiFiClientSecure& client, int contentLength, bool chunked)
      : client_(client), remaining_(contentLength), chunked_(chunked),
        chunkRemaining_(0), bytesRead_(0), ended_(false), readError_(false) {}

  bool read(char& value) {
    if (ended_) return false;

    if (chunked_) {
      if (chunkRemaining_ == 0 && !readChunkSize()) return false;
      if (!readRaw(value)) return false;
      chunkRemaining_--;
      if (chunkRemaining_ == 0) {
        char ignored;
        if (!readRaw(ignored) || ignored != '\r' ||
            !readRaw(ignored) || ignored != '\n') {
          ended_ = true;
          readError_ = true;
          return false;
        }
      }
      bytesRead_++;
      return true;
    }

    if (remaining_ == 0) {
      ended_ = true;
      return false;
    }
    if (!readRaw(value)) return false;
    if (remaining_ > 0) remaining_--;
    bytesRead_++;
    return true;
  }

  size_t bytesRead() const { return bytesRead_; }
  bool readError() const { return readError_; }

private:
  bool readRaw(char& value) {
    unsigned long start = millis();
    while (client_.available() == 0) {
      if (!client_.connected() || millis() - start > 15000) {
        ended_ = true;
        readError_ = true;
        return false;
      }
      pollFactoryResetButton();
      esp_task_wdt_reset();
      delay(1);
    }
    int byteValue = client_.read();
    if (byteValue < 0) {
      readError_ = true;
      return false;
    }
    value = static_cast<char>(byteValue);
    return true;
  }

  bool readChunkSize() {
    String sizeLine;
    char value;
    while (readRaw(value) && value != '\n') {
      if (value != '\r') sizeLine += value;
    }
    int extension = sizeLine.indexOf(';');
    if (extension >= 0) sizeLine.remove(extension);
    if (sizeLine.length() == 0) {
      ended_ = true;
      readError_ = true;
      return false;
    }
    char* end = NULL;
    chunkRemaining_ = strtoul(sizeLine.c_str(), &end, 16);
    if (end == sizeLine.c_str() || *end != '\0') {
      ended_ = true;
      readError_ = true;
      return false;
    }
    if (chunkRemaining_ != 0) return true;

    sizeLine = "";
    while (readRaw(value)) {
      if (value == '\n') {
        if (sizeLine.length() == 0) break;
        sizeLine = "";
      } else if (value != '\r') {
        sizeLine += value;
      }
    }
    ended_ = true;
    return false;
  }

  WiFiClientSecure& client_;
  int remaining_;
  bool chunked_;
  unsigned long chunkRemaining_;
  size_t bytesRead_;
  bool ended_;
  bool readError_;
};

String readHttpResponseBodyPreview(WiFiClientSecure& client, size_t maxLength) {
  int contentLength = -1;
  bool chunked = false;
  while (client.connected() || client.available()) {
    String line;
    if (!readLineWithWatchdog(client, line)) return "";
    line.trim();
    if (line.length() == 0) break;

    String lowerLine = line;
    lowerLine.toLowerCase();
    if (lowerLine.startsWith("content-length:")) {
      contentLength = line.substring(15).toInt();
    } else if (lowerLine.startsWith("transfer-encoding:") &&
               lowerLine.indexOf("chunked") >= 0) {
      chunked = true;
    }
  }

  HttpBodyReader body(client, contentLength, chunked);
  String preview;
  char value;
  while (preview.length() < maxLength && body.read(value)) {
    if (static_cast<uint8_t>(value) < ' ' && value != '\t') value = ' ';
    preview += value;
  }
  return preview;
}

bool sendCameraPatch(WiFiClientSecure& client, const String& cameraId,
                     const String& cookies, const String& csrfToken,
                     const String& patchBody, int& statusCode,
                     String& statusLine, String& responseBody) {
  statusCode = 0;
  responseBody = "";
  if (!client.connected()) {
    client.stop();
    if (!client.connect(settings.protectHost.c_str(), 443, 10000)) {
      char error[128] = "";
      int errorCode = client.lastError(error, sizeof(error));
      statusLine = errorCode == 0 ? "connection failed" : error;
      Serial.printf("Could not connect to PATCH camera %s: %s (code %d)\n",
                    cameraId.c_str(), statusLine.c_str(), errorCode);
      return false;
    }
  }

  client.println(String("PATCH /proxy/protect/api/cameras/") + cameraId + " HTTP/1.1");
  client.println(String("Host: ") + settings.protectHost);
  client.println("Accept: application/json");
  client.println("Content-Type: application/json");
  client.println(String("Origin: https://") + settings.protectHost);
  client.println(String("Referer: https://") + settings.protectHost + "/");
  client.println("User-Agent: ESP32-UniFi-Privacy-Monitor");
  if (cookies.length() > 0) client.println("Cookie: " + cookies);
  if (csrfToken.length() > 0) client.println("X-CSRF-Token: " + csrfToken);
  client.println(String("Content-Length: ") + patchBody.length());
  client.println("Connection: close");
  client.println();
  client.print(patchBody);

  esp_task_wdt_reset();
  if (!readLineWithWatchdog(client, statusLine)) {
    statusLine = "No HTTP response";
    client.stop();
    return false;
  }
  statusLine.trim();
  int firstSpace = statusLine.indexOf(' ');
  statusCode = firstSpace >= 0
    ? statusLine.substring(firstSpace + 1, firstSpace + 4).toInt() : 0;
  if (statusCode < 200 || statusCode >= 300) {
    responseBody = readHttpResponseBodyPreview(client, 240);
  }
  client.stop();
  return statusCode >= 200 && statusCode < 300;
}

void appendCameraOption(String& options, String& discoveredIds, const String& id,
                         const String& name, const String& type) {
  if (id.length() == 0) return;

  appendUniqueCsvValue(discoveredIds, id);
  options += F("<label class='camera-option'><input type='checkbox' name='camera_id' value=\"");
  options += htmlEscape(id);
  options += '"';
  if (hasCsvValue(settings.cameraIds, id)) options += F(" checked");
  options += F("> ");
  options += htmlEscape(name.length() > 0 ? name : id);
  if (type.length() > 0) {
    options += F(" - ");
    options += htmlEscape(type);
  }
  options += F(" (");
  options += htmlEscape(id);
  options += F(")</label>");
}

class BootstrapJsonReader {
public:
  explicit BootstrapJsonReader(HttpBodyReader& body) : body_(body), hasPeek_(false) {}

  bool findCameras(String& options, String& discoveredIds, size_t& count, bool& found) {
    found = false;
    if (!expect('{')) return false;
    while (true) {
      if (!skipWhitespace()) return false;
      if (consume('}')) return true;
      String key;
      if (!readString(key) || !expect(':')) return false;
      if (key == "cameras") {
        found = true;
        return parseCameraCollection(options, discoveredIds, count);
      }
      if (!skipValue() || !skipWhitespace()) return false;
      if (consume(',')) continue;
      if (consume('}')) return true;
      return false;
    }
  }

private:
  bool peek(char& value) {
    if (!hasPeek_) {
      if (!body_.read(peeked_)) return false;
      hasPeek_ = true;
    }
    value = peeked_;
    return true;
  }

  bool get(char& value) {
    if (hasPeek_) {
      value = peeked_;
      hasPeek_ = false;
      return true;
    }
    return body_.read(value);
  }

  bool consume(char expected) {
    char value;
    if (!peek(value) || value != expected) return false;
    return get(value);
  }

  bool skipWhitespace() {
    char value;
    while (peek(value) && value <= ' ') get(value);
    return true;
  }

  bool expect(char expected) {
    return skipWhitespace() && consume(expected);
  }

  static void appendCodePoint(String& value, uint32_t point) {
    if (point >= 0xD800 && point <= 0xDFFF) point = 0xFFFD;
    if (point <= 0x7F) {
      value += static_cast<char>(point);
    } else if (point <= 0x7FF) {
      value += static_cast<char>(0xC0 | (point >> 6));
      value += static_cast<char>(0x80 | (point & 0x3F));
    } else {
      value += static_cast<char>(0xE0 | (point >> 12));
      value += static_cast<char>(0x80 | ((point >> 6) & 0x3F));
      value += static_cast<char>(0x80 | (point & 0x3F));
    }
  }

  bool readHexCodePoint(uint32_t& point) {
    point = 0;
    for (int i = 0; i < 4; i++) {
      char value;
      if (!get(value)) return false;
      int digit = value >= '0' && value <= '9' ? value - '0' :
                  value >= 'a' && value <= 'f' ? value - 'a' + 10 :
                  value >= 'A' && value <= 'F' ? value - 'A' + 10 : -1;
      if (digit < 0) return false;
      point = (point << 4) | digit;
    }
    return true;
  }

  bool readString(String& result) {
    if (!expect('"')) return false;
    result = "";
    while (true) {
      char value;
      if (!get(value)) return false;
      if (value == '"') return true;
      if (value != '\\') {
        result += value;
        continue;
      }
      if (!get(value)) return false;
      switch (value) {
        case '"': result += '"'; break;
        case '\\': result += '\\'; break;
        case '/': result += '/'; break;
        case 'b': result += '\b'; break;
        case 'f': result += '\f'; break;
        case 'n': result += '\n'; break;
        case 'r': result += '\r'; break;
        case 't': result += '\t'; break;
        case 'u': {
          uint32_t point;
          if (!readHexCodePoint(point)) return false;
          appendCodePoint(result, point);
          break;
        }
        default: return false;
      }
    }
  }

  bool skipString() {
    if (!expect('"')) return false;
    bool escaped = false;
    char value;
    while (get(value)) {
      if (escaped) escaped = false;
      else if (value == '\\') escaped = true;
      else if (value == '"') return true;
    }
    return false;
  }

  bool skipValue() {
    if (!skipWhitespace()) return false;
    char value;
    if (!peek(value)) return false;
    if (value == '"') return skipString();
    if (value == '{' || value == '[') {
      get(value);
      int depth = 1;
      while (depth > 0 && peek(value)) {
        if (value == '"') {
          if (!skipString()) return false;
        } else {
          get(value);
          if (value == '{' || value == '[') depth++;
          else if (value == '}' || value == ']') depth--;
        }
      }
      return depth == 0;
    }
    while (peek(value) && value > ' ' && value != ',' && value != '}' && value != ']') get(value);
    return true;
  }

  bool parseCameraObject(const String& fallbackId, String& options,
                         String& discoveredIds, size_t& count) {
    if (!expect('{')) return false;
    String id = fallbackId;
    String name;
    String type;
    while (true) {
      if (!skipWhitespace()) return false;
      if (consume('}')) {
        if (id.length() > 0) {
          appendCameraOption(options, discoveredIds, id, name, type);
          count++;
        }
        return true;
      }

      String key;
      if (!readString(key) || !expect(':')) return false;
      if (key == "id" || key == "name" || key == "type") {
        if (!skipWhitespace()) return false;
        char next;
        if (peek(next) && next == '"') {
          String value;
          if (!readString(value)) return false;
          if (key == "id") id = value;
          else if (key == "name") name = value;
          else type = value;
        } else if (!skipValue()) {
          return false;
        }
      } else if (!skipValue()) {
        return false;
      }

      if (!skipWhitespace()) return false;
      if (consume(',')) continue;
      if (consume('}')) {
        if (id.length() > 0) {
          appendCameraOption(options, discoveredIds, id, name, type);
          count++;
        }
        return true;
      }
      return false;
    }
  }

  bool parseCameraCollection(String& options, String& discoveredIds, size_t& count) {
    if (!skipWhitespace()) return false;
    char collectionType;
    if (!peek(collectionType)) return false;
    if (collectionType == '{') {
      get(collectionType);
      while (true) {
        if (!skipWhitespace()) return false;
        if (consume('}')) return true;
        String id;
        if (!readString(id) || !expect(':') ||
            !parseCameraObject(id, options, discoveredIds, count)) return false;
        if (!skipWhitespace()) return false;
        if (consume(',')) continue;
        return consume('}');
      }
    }
    if (collectionType == '[') {
      get(collectionType);
      while (true) {
        if (!skipWhitespace()) return false;
        if (consume(']')) return true;
        if (!parseCameraObject("", options, discoveredIds, count) || !skipWhitespace()) return false;
        if (consume(',')) continue;
        return consume(']');
      }
    }
    return false;
  }

  HttpBodyReader& body_;
  bool hasPeek_;
  char peeked_;
};

bool fetchProtectCameras(String& options, String& discoveredIds, String& statusMessage) {
  if (WiFi.status() != WL_CONNECTED) {
    statusMessage = "ESP32 is disconnected from Wi-Fi.";
    return false;
  }
  if (settings.protectHost.length() == 0) {
    statusMessage = "Configure the Protect host in settings.";
    return false;
  }

  String cookies;
  String csrfToken;
  String loginFailure;
  WiFiClientSecure protectClient;
  protectClient.setInsecure();
  protectClient.setTimeout(10);
  protectClient.setHandshakeTimeout(10);
  if (!protectLogin(protectClient, cookies, csrfToken, loginFailure)) {
    statusMessage = String("Protect login failed: ") + loginFailure;
    return false;
  }

  if (!protectClient.connected()) {
    protectClient.stop();
    esp_task_wdt_reset();
    if (!protectClient.connect(settings.protectHost.c_str(), 443, 10000)) {
      char error[128] = "";
      int errorCode = protectClient.lastError(error, sizeof(error));
      statusMessage = errorCode == 0
        ? "Could not resolve or connect to Protect for bootstrap."
        : String("Could not reconnect to Protect for bootstrap: ") + error;
      return false;
    }
  }

  protectClient.println("GET /proxy/protect/api/bootstrap HTTP/1.1");
  protectClient.println(String("Host: ") + settings.protectHost);
  protectClient.println("Accept: application/json");
  protectClient.println("Accept-Encoding: identity");
  protectClient.println(String("Origin: https://") + settings.protectHost);
  protectClient.println(String("Referer: https://") + settings.protectHost + "/");
  protectClient.println("User-Agent: ESP32-UniFi-Privacy-Monitor");
  if (cookies.length() > 0) protectClient.println("Cookie: " + cookies);
  if (csrfToken.length() > 0) protectClient.println("X-CSRF-Token: " + csrfToken);
  protectClient.println("Connection: close");
  protectClient.println();

  int status = 0;
  int contentLength = -1;
  bool chunked = false;
  String readFailure;
  if (!readHttpHeaders(protectClient, status, contentLength, chunked, readFailure)) {
    statusMessage = String("Could not read Protect bootstrap response: ") + readFailure;
    protectClient.stop();
    return false;
  }
  if (status != 200) {
    protectClient.stop();
    statusMessage = String("Protect bootstrap request returned HTTP ") + status + ".";
    return false;
  }

  HttpBodyReader body(protectClient, contentLength, chunked);
  BootstrapJsonReader json(body);
  size_t count = 0;
  bool cameraListFound = false;
  if (!json.findCameras(options, discoveredIds, count, cameraListFound)) {
    Serial.printf("Protect bootstrap JSON parse failed after %u bytes (%s)\n",
                  static_cast<unsigned int>(body.bytesRead()),
                  body.readError() ? "response read failed" : "invalid JSON");
    protectClient.stop();
    statusMessage = cameraListFound
      ? "Could not parse the cameras in Protect bootstrap."
      : "Protect bootstrap response has no cameras map.";
    return false;
  }
  protectClient.stop();
  if (!cameraListFound) {
    statusMessage = "Protect bootstrap response has no cameras map.";
    return false;
  }

  if (count == 0 || options.length() == 0) {
    statusMessage = "Protect bootstrap returned no cameras.";
    return false;
  }
  statusMessage = String("Loaded ") + count + " camera(s) from Protect.";
  return true;
}

void handleSettingsPage() {
  if (!authenticateWebRequest()) return;

  String cameraOptions;
  String discoveredCameraIds;
  String cameraStatus;
  String monitoredBluetoothOptions;
  int macStart = 0;
  size_t deviceIndex = 0;
  while (macStart < settings.bluetoothMacs.length()) {
    int separator = settings.bluetoothMacs.indexOf(',', macStart);
    String address = separator < 0 ? settings.bluetoothMacs.substring(macStart) :
                                    settings.bluetoothMacs.substring(macStart, separator);
    address.trim();
    String rememberedName = settings.bluetoothDeviceNames[deviceIndex];
    String name = rememberedName;
    if (name.length() == 0) name = "Configured device";
    appendBluetoothOption(monitoredBluetoothOptions, address, name, true,
                          rememberedName);
    deviceIndex++;
    if (separator < 0) break;
    macStart = separator + 1;
  }
  bool camerasLoaded = fetchProtectCameras(cameraOptions, discoveredCameraIds, cameraStatus);
  String page = F(
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Privacy Monitor Settings</title><style>"
    "body{font:16px sans-serif;max-width:620px;margin:2em auto;padding:0 1em;color:#222}"
    "label{display:block;margin:1em 0 .3em}input{box-sizing:border-box;width:100%;padding:.65em}"
    ".section-heading{font-size:1.15em;font-weight:700}"
    ".network-option input{width:auto;margin-right:.5em}"
    ".camera-option input{width:auto;margin-right:.5em}.bt-option{display:flex;align-items:center;gap:.5em;color:#222}"
    ".bt-option input{width:auto;margin:0}.bt-name{display:inline}.bt-address{font-size:.9em;color:#555}"
    ".save-button{background:#218838;color:white;border:1px solid #1e7e34}"
    ".reset-button{background:#c62828;color:white;border:1px solid #b71c1c}"
    "button{margin-top:1.5em;padding:.7em 1.2em}small{color:#555}</style></head><body>"
    "<h1>Privacy Monitor Settings</h1><form method='post' action='/save'>");
  page += F("<label>Wi-Fi network</label><input id='wifi_ssid' name='wifi_ssid' required value='");
  page += htmlEscape(settings.wifiSsid);
  page += F("'><button type='button' onclick='scanWifiNetworks()'>Scan available Wi-Fi networks</button>"
            "<div id='wifi_networks'></div>"
            "<label>Wi-Fi password</label><input type='password' name='wifi_pass' autocomplete='new-password' placeholder='Leave blank to keep current'>");
  page += F("<label>Protect host (IP or hostname)</label><input name='protect_host' required value='");
  page += htmlEscape(settings.protectHost);
  page += F("'><label>Protect username</label><input name='protect_user' required value='");
  page += htmlEscape(settings.protectUser);
  page += F("'><label>Protect password</label><input type='password' name='protect_pass' autocomplete='new-password' placeholder='Leave blank to keep current'>");
  page += F("<label class='section-heading'>Cameras to block (optional)</label><p><strong>Camera discovery:</strong> ");
  page += htmlEscape(cameraStatus);
  page += F("</p><p>Leave all cameras unchecked to save settings without camera control.</p><div class='camera-list'>");
  if (camerasLoaded && cameraOptions.length() > 0) {
    page += cameraOptions;
    page += F("<input type='hidden' name='camera_list_loaded' value='1'>");
  } else {
    page += F("<p>Camera list unavailable. Check Protect connectivity and reload to discover cameras.</p>");
  }
  page += F("</div>");
  page += F("<label class='section-heading'>Monitored Bluetooth devices (optional)</label><p>Leave all devices unchecked to save settings without proximity monitoring.</p>"
            "<div id='bt_devices'>");
  page += monitoredBluetoothOptions;
  page += F("</div>"
            "<button type='button' onclick='scanBluetooth()'>Scan nearby Bluetooth devices</button>"
            "<script>async function scanWifiNetworks(){const d=document.getElementById('wifi_networks');"
            "d.textContent='Scanning Wi-Fi networks...';"
            "try{const r=await fetch('/wifi-scan');d.innerHTML=await r.text();}"
            "catch(e){d.textContent='Wi-Fi scan failed: '+(e.message||e);}}"
            "async function scanBluetooth(){const d=document.getElementById('bt_devices');"
            "d.textContent='Scanning Classic Bluetooth devices...';"
            "try{const checked=Array.from(document.querySelectorAll(\"input[name^='monitored_mac_']:checked\")).map(x=>x.value);"
            "const selected=encodeURIComponent(checked.join(','));"
            "const r=await fetch('/bt-scan?selected='+selected);d.innerHTML=await r.text();"
            "}"
            "catch(e){d.textContent='Bluetooth scan request failed: '+(e.message||e);}}</script>"
            "<br><button class='save-button' type='submit'>Save and restart</button></form>"
            "<form method='post' action='/factory-reset' "
            "onsubmit=\"return confirm('Factory reset will erase all saved settings. Continue?')\">"
            "<input type='hidden' name='confirm' value='1'>"
            "<button class='reset-button' type='submit'>Factory reset</button></form></body></html>");
  webServer.send(200, "text/html; charset=utf-8", page);
}

void handleSaveSettings() {
  if (!authenticateWebRequest()) return;

  String wifiSsid = webServer.arg("wifi_ssid");
  String protectHost = webServer.arg("protect_host");
  String protectUser = webServer.arg("protect_user");
  String protectPass = webServer.arg("protect_pass");
  String cameraIds;
  String bluetoothMacs;
  String nextBluetoothDeviceNames[MAX_BT_DEVICES];
  size_t bluetoothDeviceCount = 0;
  wifiSsid.trim();
  protectHost.trim();
  protectUser.trim();

  for (int i = 0; i < webServer.args(); i++) {
    String argumentName = webServer.argName(i);
    uint8_t mac[6];
    bool selectedBluetoothDevice = false;
    if (argumentName.startsWith("monitored_mac_")) {
      String token = argumentName.substring(strlen("monitored_mac_"));
      if (!parseBluetoothMacToken(token, mac)) {
        webServer.send(400, "text/plain; charset=utf-8",
                       "Invalid Bluetooth device selection. Scan again and select listed devices.");
        return;
      }
      selectedBluetoothDevice = true;
    } else if (argumentName == "monitored_mac") {
      String address = webServer.arg(i);
      address.trim();
      if (!parseBluetoothMac(address, mac)) {
        webServer.send(400, "text/plain; charset=utf-8",
                       "Invalid Bluetooth device selection. Scan again and select listed devices.");
        return;
      }
      selectedBluetoothDevice = true;
    }

    if (selectedBluetoothDevice) {
      String canonicalMac = formatBluetoothMac(mac);
      if (!hasCsvValue(bluetoothMacs, canonicalMac)) {
        if (bluetoothDeviceCount >= MAX_BT_DEVICES) {
          webServer.send(400, "text/plain; charset=utf-8",
                         "Too many Bluetooth devices selected.");
          return;
        }
        appendUniqueCsvValue(bluetoothMacs, canonicalMac);
        bluetoothDeviceCount++;
      }
      continue;
    }

    if (argumentName != "camera_id") continue;
    String id = webServer.arg(i);
    id.trim();
    if (!isValidCameraId(id)) {
      webServer.send(400, "text/plain; charset=utf-8", "Invalid camera ID.");
      return;
    }
    appendUniqueCsvValue(cameraIds, id);
  }

  if (cameraIds.length() == 0 &&
      webServer.arg("camera_list_loaded") != "1") {
    cameraIds = settings.cameraIds;
  }

  if (wifiSsid.length() == 0 || protectHost.length() == 0 ||
      protectUser.length() == 0) {
    webServer.send(400, "text/plain; charset=utf-8",
                   "Wi-Fi network, Protect host, and Protect username are required.");
    return;
  }
  if (protectUser != settings.protectUser && protectPass.length() == 0) {
    webServer.send(400, "text/plain; charset=utf-8",
                   "Enter the Protect password when changing the username.");
    return;
  }
  size_t bluetoothDeviceIndex = 0;
  int bluetoothMacStart = 0;
  while (bluetoothMacStart < bluetoothMacs.length() &&
         bluetoothDeviceIndex < MAX_BT_DEVICES) {
    int separator = bluetoothMacs.indexOf(',', bluetoothMacStart);
    String address = separator < 0 ? bluetoothMacs.substring(bluetoothMacStart) :
                                    bluetoothMacs.substring(bluetoothMacStart, separator);
    address.trim();
    String name = webServer.arg(bluetoothNameFormField(address));
    name.trim();
    if (name.length() == 0) name = configuredBluetoothName(address);
    if (name.length() > 63) name.remove(63);
    nextBluetoothDeviceNames[bluetoothDeviceIndex++] = name;
    if (separator < 0) break;
    bluetoothMacStart = separator + 1;
  }

  String nextPendingUnblocks = cameraIdsNotIn(pendingCameraUnblocks, cameraIds);
  String deselectedCameraIds = cameraIdsNotIn(settings.cameraIds, cameraIds);
  int deselectedStart = 0;
  while (deselectedStart < deselectedCameraIds.length()) {
    int separator = deselectedCameraIds.indexOf(',', deselectedStart);
    String id = separator < 0 ? deselectedCameraIds.substring(deselectedStart) :
                               deselectedCameraIds.substring(deselectedStart, separator);
    appendUniqueCsvValue(nextPendingUnblocks, id);
    if (separator < 0) break;
    deselectedStart = separator + 1;
  }

  String previousBluetoothMacs = settings.bluetoothMacs;
  settings.wifiSsid = wifiSsid;
  settings.protectHost = protectHost;
  settings.protectUser = protectUser;
  settings.cameraIds = cameraIds;
  settings.bluetoothMacs = bluetoothMacs;
  for (size_t i = 0; i < MAX_BT_DEVICES; i++) {
    settings.bluetoothDeviceNames[i] = nextBluetoothDeviceNames[i];
  }
  pendingCameraUnblocks = nextPendingUnblocks;
  if (webServer.arg("wifi_pass").length() > 0) settings.wifiPass = webServer.arg("wifi_pass");
  if (protectPass.length() > 0) settings.protectPass = protectPass;

  if (!preferences.begin("privacy", false)) {
    webServer.send(500, "text/plain; charset=utf-8",
                   "Could not open settings storage.");
    return;
  }
  preferences.putString("wifi_ssid", settings.wifiSsid);
  preferences.putString("wifi_pass", settings.wifiPass);
  preferences.putString("protect_host", settings.protectHost);
  preferences.putString("protect_user", settings.protectUser);
  preferences.putString("protect_pass", settings.protectPass);
  preferences.putString("camera_ids", settings.cameraIds);
  if (preferences.isKey("camera_id")) preferences.remove("camera_id");
  preferences.putString("bt_macs", settings.bluetoothMacs);
  bool bluetoothNamesSaved = true;
  int previousMacStart = 0;
  while (previousMacStart < previousBluetoothMacs.length()) {
    int separator = previousBluetoothMacs.indexOf(',', previousMacStart);
    String address = separator < 0 ? previousBluetoothMacs.substring(previousMacStart) :
                                     previousBluetoothMacs.substring(previousMacStart, separator);
    address.trim();
    String key = bluetoothNamePreferenceKey(address);
    if (!hasCsvValue(settings.bluetoothMacs, address) &&
        preferences.isKey(key.c_str())) {
      preferences.remove(key.c_str());
    }
    if (separator < 0) break;
    previousMacStart = separator + 1;
  }
  bluetoothMacStart = 0;
  bluetoothDeviceIndex = 0;
  while (bluetoothMacStart < settings.bluetoothMacs.length() &&
         bluetoothDeviceIndex < MAX_BT_DEVICES) {
    int separator = settings.bluetoothMacs.indexOf(',', bluetoothMacStart);
    String address = separator < 0 ? settings.bluetoothMacs.substring(bluetoothMacStart) :
                                    settings.bluetoothMacs.substring(bluetoothMacStart, separator);
    address.trim();
    String key = bluetoothNamePreferenceKey(address);
    if (settings.bluetoothDeviceNames[bluetoothDeviceIndex].length() > 0) {
      if (preferences.putString(
            key.c_str(), settings.bluetoothDeviceNames[bluetoothDeviceIndex]) == 0) {
        bluetoothNamesSaved = false;
      }
    } else {
      if (preferences.isKey(key.c_str())) preferences.remove(key.c_str());
    }
    bluetoothDeviceIndex++;
    if (separator < 0) break;
    bluetoothMacStart = separator + 1;
  }
  if (pendingCameraUnblocks.length() > 0) {
    preferences.putString("cam_unblock", pendingCameraUnblocks);
  } else if (preferences.isKey("cam_unblock")) {
    preferences.remove("cam_unblock");
  }
  preferences.end();

  if (!bluetoothNamesSaved) {
    webServer.send(500, "text/plain; charset=utf-8",
                   "Settings saved, but one or more Bluetooth device names could not be saved.");
    return;
  }

  bool cleanupComplete = processPendingCameraUnblocks();
  if (cleanupComplete) {
    webServer.send(200, "text/plain; charset=utf-8", "Settings saved. Restarting...");
  } else {
    webServer.send(202, "text/plain; charset=utf-8",
                   "Settings saved. Could not clear privacy from every deselected camera; cleanup will retry after restart.");
  }
  delay(800);
  ESP.restart();
}

void handleWifiSetupPage() {
  String page = F(
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Wi-Fi Setup</title><style>"
    "body{font:16px sans-serif;max-width:620px;margin:2em auto;padding:0 1em;color:#222}"
    "label{display:block;margin:1em 0 .3em}input{box-sizing:border-box;width:100%;padding:.65em}"
    ".network-option input{width:auto;margin-right:.5em}button{margin-top:1em;padding:.7em 1.2em}"
    "</style></head><body><h1>Privacy Monitor Wi-Fi Setup</h1>"
    "<p>This temporary setup network is open. Use it only in a trusted location.</p>"
    "<p>Select a network or enter its name manually.</p>"
    "<form method='post' action='/wifi-save'>"
    "<label>Wi-Fi network name (SSID)</label><input id='wifi_ssid' name='wifi_ssid' required value='");
  page += htmlEscape(settings.wifiSsid == "YOUR_WIFI_SSID" ? "" : settings.wifiSsid);
  page += F("'><label>Wi-Fi password</label><input type='password' name='wifi_pass' autocomplete='new-password'>"
            "<small>Leave blank only for an open network.</small><br>"
            "<button type='button' onclick='scanNetworks()'>Scan available Wi-Fi networks</button>"
            "<div id='wifi_networks'></div><br><button type='submit'>Save and restart</button></form>"
            "<script>async function scanNetworks(){const d=document.getElementById('wifi_networks');"
            "d.textContent='Scanning Wi-Fi networks...';"
            "try{const r=await fetch('/wifi-scan');d.innerHTML=await r.text();}"
            "catch(e){d.textContent='Wi-Fi scan failed.';}}</script></body></html>");
  webServer.send(200, "text/html; charset=utf-8", page);
}

void handleFactoryResetRequest() {
  if (!authenticateWebRequest()) return;
  if (webServer.arg("confirm") != "1") {
    webServer.send(400, "text/plain; charset=utf-8", "Factory reset confirmation is required.");
    return;
  }

  String failureReason;
  if (!performFactoryReset(failureReason)) {
    webServer.send(500, "text/plain; charset=utf-8",
                   String("Factory reset aborted: ") + failureReason);
    return;
  }
  webServer.send(200, "text/plain; charset=utf-8", "Factory reset complete. Restarting...");
  delay(300);
  ESP.restart();
}

void handleWifiNetworkScan() {
  if (!wifiSetupAccessPoint && !authenticateWebRequest()) return;
  esp_task_wdt_reset();
  int networkCount = WiFi.scanNetworks();
  esp_task_wdt_reset();
  if (networkCount < 0) {
    webServer.send(500, "text/html; charset=utf-8", "<p>Could not scan for Wi-Fi networks.</p>");
    return;
  }

  String result;
  if (networkCount == 0) {
    result = F("<p>No Wi-Fi networks found.</p>");
  } else {
    for (int i = 0; i < networkCount; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;
      result += F("<label class='network-option'><input type='radio' name='wifi_choice' value='");
      result += htmlEscape(ssid);
      result += F("' onchange=\"document.getElementById('wifi_ssid').value=this.value\"> ");
      result += htmlEscape(ssid);
      result += String(" (") + WiFi.RSSI(i) + " dBm)</label>";
    }
    if (result.length() == 0) result = F("<p>No named Wi-Fi networks found.</p>");
  }
  WiFi.scanDelete();
  webServer.send(200, "text/html; charset=utf-8", result);
}

void handleWifiSetupSave() {
  String wifiSsid = webServer.arg("wifi_ssid");
  String wifiPass = webServer.arg("wifi_pass");
  wifiSsid.trim();
  if (wifiSsid.length() == 0 || wifiSsid.length() > 32 ||
      (wifiPass.length() > 0 && (wifiPass.length() < 8 || wifiPass.length() > 64))) {
    webServer.send(400, "text/plain; charset=utf-8",
                   "Enter a valid network name and a password of 8 to 64 characters, or leave it blank for an open network.");
    return;
  }
  if (!preferences.begin("privacy", false)) {
    webServer.send(500, "text/plain; charset=utf-8", "Could not open settings storage.");
    return;
  }
  bool ssidSaved = preferences.putString("wifi_ssid", wifiSsid) > 0;
  bool passwordSaved = preferences.putString("wifi_pass", wifiPass) > 0;
  preferences.end();
  if (!ssidSaved || !passwordSaved) {
    webServer.send(500, "text/plain; charset=utf-8", "Could not save Wi-Fi settings.");
    return;
  }

  settings.wifiSsid = wifiSsid;
  settings.wifiPass = wifiPass;
  webServer.send(200, "text/plain; charset=utf-8", "Wi-Fi settings saved. Restarting...");
  delay(800);
  ESP.restart();
}

bool startWifiSetupAccessPoint() {
  char deviceId[13];
  snprintf(deviceId, sizeof(deviceId), "%012llX",
           static_cast<unsigned long long>(ESP.getEfuseMac() & 0xFFFFFFFFFFFFULL));
  wifiSetupSsid = String("PrivacySetup-") + deviceId;

  WiFi.mode(WIFI_AP_STA);
  if (!WiFi.softAP(wifiSetupSsid.c_str())) return false;

  webServer.on("/", HTTP_GET, handleWifiSetupPage);
  webServer.on("/wifi-scan", HTTP_GET, handleWifiNetworkScan);
  webServer.on("/wifi-save", HTTP_POST, handleWifiSetupSave);
  webServer.begin();
  wifiSetupAccessPoint = true;
  Serial.printf("Open Wi-Fi setup AP: %s\n", wifiSetupSsid.c_str());
  Serial.printf("Open http://%s/ to configure Wi-Fi\n", WiFi.softAPIP().toString().c_str());
  return true;
}

void handleBluetoothScan() {
  if (!authenticateWebRequest()) return;
  if (!bluetoothReady) {
    webServer.send(503, "text/html; charset=utf-8", "<p>Bluetooth is not ready.</p>");
    return;
  }

  memset(discoveredBluetoothDevices, 0, sizeof(discoveredBluetoothDevices));
  discoveredBluetoothCount = 0;
  bluetoothInquiryDone = false;
  bluetoothInquiryActive = true;

  esp_err_t err = esp_bt_gap_start_discovery(
    ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, static_cast<uint8_t>(MAX_BT_DEVICES));
  if (err != ESP_OK) {
    bluetoothInquiryActive = false;
    webServer.send(500, "text/html; charset=utf-8", "<p>Could not start Bluetooth discovery.</p>");
    return;
  }

  unsigned long scanStart = millis();
  bool scanTimedOut = false;
  while (!bluetoothInquiryDone && millis() - scanStart < 30000) {
    pollFactoryResetButton();
    esp_task_wdt_reset();
    delay(20);
  }
  if (!bluetoothInquiryDone) {
    esp_bt_gap_cancel_discovery();
    bluetoothInquiryActive = false;
    if (discoveredBluetoothCount == 0) {
      Serial.println("Bluetooth scan timed out without results");
      webServer.send(504, "text/html; charset=utf-8", "<p>Bluetooth scan timed out.</p>");
      return;
    }
    scanTimedOut = true;
    Serial.printf("Bluetooth scan timed out; returning %u partial results\n",
                  static_cast<unsigned int>(discoveredBluetoothCount));
  }

  String result;
  String selectedMacs;
  String discoveredMacs;
  String selectedInput = webServer.arg("selected");
  if (!normalizeBluetoothMacs(selectedInput, selectedMacs) &&
      selectedInput.length() > 0) {
    selectedMacs = settings.bluetoothMacs;
  }
  if (scanTimedOut) {
    result = F("<p>Scan timed out; showing devices found so far.</p>");
  }
  result += F("<p>Select one or more devices:</p>");
  for (size_t i = 0; i < discoveredBluetoothCount; i++) {
    String address = formatBluetoothMac(discoveredBluetoothDevices[i].mac);
    String rememberedName = discoveredBluetoothDevices[i].name;
    if (rememberedName.length() == 0) {
      rememberedName = configuredBluetoothName(address);
    }
    String name = rememberedName;
    if (name.length() == 0) name = "Unnamed device";
    appendUniqueCsvValue(discoveredMacs, address);
    appendBluetoothOption(result, address, name, hasCsvValue(selectedMacs, address),
                          rememberedName);
  }

  int selectedStart = 0;
  while (selectedStart < selectedMacs.length()) {
    int separator = selectedMacs.indexOf(',', selectedStart);
    String address = separator < 0 ? selectedMacs.substring(selectedStart) :
                                    selectedMacs.substring(selectedStart, separator);
    address.trim();
    if (!hasCsvValue(discoveredMacs, address)) {
      String rememberedName = configuredBluetoothName(address);
      String name = rememberedName;
      if (name.length() == 0) name = "Saved device";
      appendBluetoothOption(result, address, name, true, rememberedName);
    }
    if (separator < 0) break;
    selectedStart = separator + 1;
  }

  if (discoveredBluetoothCount == 0 && selectedMacs.length() == 0) {
    result = F("<p>No Classic Bluetooth devices found. Make the monitored device discoverable and scan again.</p>");
  }
  webServer.send(200, "text/html; charset=utf-8", result);
}

void btGapCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
    if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
      bluetoothInquiryActive = false;
      bluetoothInquiryDone = true;
    }
    return;
  }

  if (event == ESP_BT_GAP_DISC_RES_EVT && bluetoothInquiryActive) {
    char deviceName[64] = "";
    for (int i = 0; i < param->disc_res.num_prop; i++) {
      esp_bt_gap_dev_prop_t& property = param->disc_res.prop[i];
      const uint8_t* nameData = NULL;
      size_t nameLength = 0;

      if (property.type == ESP_BT_GAP_DEV_PROP_BDNAME) {
        nameData = static_cast<const uint8_t*>(property.val);
        nameLength = property.len;
      } else if (property.type == ESP_BT_GAP_DEV_PROP_EIR) {
        uint8_t eirLength = 0;
        uint8_t* eir = static_cast<uint8_t*>(property.val);
        nameData = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &eirLength);
        if (nameData == NULL) {
          nameData = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &eirLength);
        }
        nameLength = eirLength;
      }

      if (nameData != NULL && nameLength > 0) {
        if (nameLength >= sizeof(deviceName)) nameLength = sizeof(deviceName) - 1;
        memcpy(deviceName, nameData, nameLength);
        deviceName[nameLength] = '\0';
        break;
      }
    }

    size_t index = 0;
    while (index < discoveredBluetoothCount &&
           memcmp(discoveredBluetoothDevices[index].mac, param->disc_res.bda, 6) != 0) {
      index++;
    }
    if (index == discoveredBluetoothCount && index < MAX_BT_DEVICES) {
      memcpy(discoveredBluetoothDevices[index].mac, param->disc_res.bda, 6);
      discoveredBluetoothCount++;
    }
    if (index < MAX_BT_DEVICES && deviceName[0] != '\0') {
      strncpy(discoveredBluetoothDevices[index].name, deviceName,
              sizeof(discoveredBluetoothDevices[index].name) - 1);
      discoveredBluetoothDevices[index].name[sizeof(discoveredBluetoothDevices[index].name) - 1] = '\0';
    }
    return;
  }

}

bool isMonitoredDeviceNearby() {
  memset(discoveredBluetoothDevices, 0, sizeof(discoveredBluetoothDevices));
  discoveredBluetoothCount = 0;
  bluetoothInquiryDone = false;
  bluetoothInquiryActive = true;

  esp_err_t err = esp_bt_gap_start_discovery(
    ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, static_cast<uint8_t>(MAX_BT_DEVICES));
  if (err != ESP_OK) {
    bluetoothInquiryActive = false;
    Serial.printf("Bluetooth presence inquiry failed to start: %d\n", err);
    return false;
  }

  unsigned long scanStart = millis();
  size_t checkedCount = 0;
  while (!bluetoothInquiryDone && millis() - scanStart < 20000) {
    size_t resultCount = discoveredBluetoothCount;
    while (checkedCount < resultCount) {
      String address = formatBluetoothMac(discoveredBluetoothDevices[checkedCount].mac);
      if (hasCsvValue(settings.bluetoothMacs, address)) {
        esp_bt_gap_cancel_discovery();
        bluetoothInquiryActive = false;
        Serial.println("Monitored Bluetooth device detected");
        return true;
      }
      checkedCount++;
    }
    pollFactoryResetButton();
    esp_task_wdt_reset();
    delay(20);
  }
  if (!bluetoothInquiryDone) {
    esp_bt_gap_cancel_discovery();
    Serial.printf("Bluetooth presence inquiry timed out after %u result(s)\n",
                  static_cast<unsigned int>(discoveredBluetoothCount));
  }
  bluetoothInquiryActive = false;

  while (checkedCount < discoveredBluetoothCount) {
    String address = formatBluetoothMac(discoveredBluetoothDevices[checkedCount].mac);
    if (hasCsvValue(settings.bluetoothMacs, address)) {
      Serial.println("Monitored Bluetooth device detected");
      return true;
    }
    checkedCount++;
  }
  return false;
}

bool setCameraPrivacy(const String& cameraIds, bool enable) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cannot update camera privacy: Wi-Fi is disconnected");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(10);
  client.setHandshakeTimeout(10);

  String allCookies;
  String csrfToken;
  String loginFailure;
  if (!protectLogin(client, allCookies, csrfToken, loginFailure)) {
    Serial.printf("Protect privacy update login failed: %s\n", loginFailure.c_str());
    return false;
  }

  bool allSucceeded = true;
  bool attempted = false;
  int start = 0;
  while (start < cameraIds.length()) {
    int separator = cameraIds.indexOf(',', start);
    String cameraId = separator < 0 ? cameraIds.substring(start) :
                                      cameraIds.substring(start, separator);
    cameraId.trim();
    if (cameraId.length() > 0) {
      attempted = true;
      if (!isValidCameraId(cameraId)) {
        Serial.println("Cannot update camera privacy: invalid camera ID");
        allSucceeded = false;
      } else {
        String patchBody = enable
          ? "{\"privacyZones\":[{\"id\":1,\"name\":\"Privacy\",\"color\":\"#000000\",\"points\":[[0,0],[1,0],[1,1],[0,1]]}],\"micVolume\":0"
          : "{\"privacyZones\":[],\"micVolume\":100";
        patchBody += '}';
        String patchStatus;
        String responseBody;
        int statusCode = 0;
        if (!sendCameraPatch(client, cameraId, allCookies, csrfToken,
                             patchBody, statusCode, patchStatus, responseBody)) {
          Serial.printf("Camera privacy update failed for camera %s: %s%s%s\n",
                        cameraId.c_str(), patchStatus.c_str(),
                        responseBody.length() > 0 ? "; response: " : "",
                        responseBody.length() > 0 ? responseBody.c_str() : "");
          allSucceeded = false;
        }
      }
    }

    if (separator < 0) break;
    start = separator + 1;
  }

  if (!attempted) {
    Serial.println("Cannot update camera privacy: no camera IDs were provided");
    return false;
  }
  if (!allSucceeded) return false;
  digitalWrite(STATUS_LED_PIN, enable ? HIGH : LOW);
  return true;
}

bool processPendingCameraUnblocks() {
  lastCameraUnblockAttempt = millis();
  if (pendingCameraUnblocks.length() == 0) return true;
  if (!setCameraPrivacy(pendingCameraUnblocks, false)) return false;

  if (!preferences.begin("privacy", false)) return false;
  bool removed = !preferences.isKey("cam_unblock") ||
                 preferences.remove("cam_unblock");
  preferences.end();
  if (!removed) return false;

  pendingCameraUnblocks = "";
  return true;
}

bool setFullPrivacy(bool enable) {
  return setCameraPrivacy(settings.cameraIds, enable);
}

void setup() {
  pinMode(FACTORY_RESET_BUTTON_PIN, INPUT_PULLUP);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  loadSettings();

  Serial.begin(115200);
  delay(500);
  Serial.println("Privacy monitor starting");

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

  if (!hasConfiguredWifiCredentials()) {
    if (!startWifiSetupAccessPoint()) {
      Serial.println("Could not start Wi-Fi setup AP");
      ESP.restart();
    }
    return;
  }

  esp_bt_controller_status_t controllerStatus = esp_bt_controller_get_status();
  bool controllerStarted = false;
  if (controllerStatus == ESP_BT_CONTROLLER_STATUS_IDLE) {
    esp_err_t bleMemoryRelease = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if (bleMemoryRelease == ESP_OK) {
      esp_bt_controller_config_t bluetoothConfig = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
      bluetoothConfig.mode = ESP_BT_MODE_CLASSIC_BT;
      esp_err_t controllerInit = esp_bt_controller_init(&bluetoothConfig);
      if (controllerInit != ESP_OK) {
        Serial.printf("Classic Bluetooth controller init failed: %d\n", controllerInit);
      } else {
        esp_err_t controllerEnable = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
        if (controllerEnable == ESP_OK) {
          controllerStarted = true;
        } else {
          Serial.printf("Classic Bluetooth controller enable failed: %d\n",
                        controllerEnable);
        }
      }
    } else {
      Serial.printf("Could not release unused BLE memory: %d\n", bleMemoryRelease);
      controllerStarted = btStart();
    }
  } else {
    Serial.printf("Bluetooth controller already initialized before Wi-Fi: %d\n",
                  controllerStatus);
    controllerStarted = btStart();
  }
  if (!controllerStarted) {
    Serial.printf("Bluetooth controller start failed; status: %d\n",
                  esp_bt_controller_get_status());
  }
  if (controllerStarted) {
    esp_err_t bluedroidInit = esp_bluedroid_init();
    if (bluedroidInit != ESP_OK) {
      Serial.printf("Bluedroid init failed: %d\n", bluedroidInit);
    } else {
      esp_err_t bluedroidEnable = esp_bluedroid_enable();
      if (bluedroidEnable != ESP_OK) {
        Serial.printf("Bluedroid enable failed: %d\n", bluedroidEnable);
      } else {
        esp_err_t gapCallbackStatus = esp_bt_gap_register_callback(btGapCallback);
        if (gapCallbackStatus == ESP_OK) {
          bluetoothReady = true;
        } else {
          Serial.printf("Classic Bluetooth GAP callback registration failed: %d\n",
                        gapCallbackStatus);
        }
      }
    }
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(settings.wifiSsid.c_str(), settings.wifiPass.c_str());

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - wifiStart > 30000) {
      ESP.restart();
    }
    pollFactoryResetButton();
    esp_task_wdt_reset();
    delay(500);
  }

  if (!processPendingCameraUnblocks()) {
    Serial.println("Camera privacy cleanup pending");
  }
  webServer.on("/", HTTP_GET, handleSettingsPage);
  webServer.on("/save", HTTP_POST, handleSaveSettings);
  webServer.on("/factory-reset", HTTP_POST, handleFactoryResetRequest);
  webServer.on("/bt-scan", HTTP_GET, handleBluetoothScan);
  webServer.on("/wifi-scan", HTTP_GET, handleWifiNetworkScan);
  webServer.begin();
  Serial.printf("Settings page: http://%s/\n", WiFi.localIP().toString().c_str());
  Serial.println("Ready");
}

void loop() {
  esp_task_wdt_reset();
  pollFactoryResetButton();
  if (wifiSetupAccessPoint) {
    webServer.handleClient();
    delay(2);
    return;
  }

  webServer.handleClient();
  if (pendingCameraUnblocks.length() > 0 &&
      millis() - lastCameraUnblockAttempt >= 60000) {
    if (!processPendingCameraUnblocks()) {
      Serial.println("Camera privacy cleanup pending");
    }
  }

  if (manualPrivacyOverride) {
    currentState = manualPrivacyEnabled ? 1 : 0;
    missCount = 0;
  } else if (settings.cameraIds.length() == 0) {
    currentState = 0;
    missCount = 0;
  } else if (settings.bluetoothMacs.length() == 0) {
    missCount = AWAY_THRESHOLD;
    if (currentState != 0 && setFullPrivacy(false)) {
      currentState = 0;
      Serial.println("Privacy disabled");
    }
  } else {
    bool nearby = isMonitoredDeviceNearby();
    if (nearby) {
      missCount = 0;
      if (currentState != 1) {
        if (setFullPrivacy(true)) {
          currentState = 1;
          Serial.println("Privacy enabled");
        } else {
          Serial.println("Could not enable camera privacy for detected device");
        }
      }
    } else {
      missCount++;
      if (currentState != 0 && missCount >= AWAY_THRESHOLD) {
        if (setFullPrivacy(false)) {
          currentState = 0;
          Serial.println("Privacy disabled");
        }
      }
    }
  }

  unsigned long waitStart = millis();
  while (millis() - waitStart < CHECK_INTERVAL_MS) {
    pollFactoryResetButton();
    esp_task_wdt_reset();
    webServer.handleClient();
    delay(10);
  }
}
