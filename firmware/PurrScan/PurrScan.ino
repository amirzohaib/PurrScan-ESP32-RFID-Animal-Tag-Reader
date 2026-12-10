// SPDX-License-Identifier: MIT

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <time.h>
#include <ctype.h>

// -------- ESP32 DevKit Pin Mapping --------
static const int PIN_RFID_RX = 16; // ESP32 RX2 <- Module Pin 3 (TXD)
static const int PIN_RFID_TX = 17; // ESP32 TX2 -> Module Pin 2 (RXD)
static const int PIN_RFID_EN = 4;  // ESP32 GPIO4 -> Module Pin 6 (ON/OFF)
static const int PIN_RFID_LED = 15; // Optional Module Pin 1 (LED) status input
static const unsigned long TAG_ABSENCE_MS = 1000;
static const unsigned long FRAME_TIMEOUT_MS = 100;
static const uint16_t MAX_HISTORY_RECORDS = 1000;
static const char* HISTORY_FILE = "/tag-history.bin";

// GPIO 15 is a strapping pin; keep disabled until voltage and reset behavior are verified.
#define RFID_LED_INPUT_ENABLED 0

// -------- Network & Captive Portal --------
static const char* AP_SSID = "CatTag-RFID-Setup"; // Open AP (no password)
static const char* MDNS_HOST = "catrfid";         // http://catrfid.local
static const byte DNS_PORT = 53;

HardwareSerial RfidSerial(2);
WebServer server(80);
DNSServer dnsServer;
Preferences prefs;

String savedSsid = "";
String savedPass = "";
bool apMode = false;
bool readerEnabled = true;

// -------- Decoded State --------
struct DecodedView {
  bool valid = false;
  String fullId = "—";
  String countryCode = "—";
  String animalId = "—";
  char type = 'F';
  char wireFormat = 'A';
  String checksumStatus = "—";
  String rawData = "—";
  String lastError = "—";
  uint32_t readCount = 0;
  uint32_t errorCount = 0;
};

struct TagHistoryRecord {
  uint32_t epochSeconds;
  char tagId[16];
  char countryCode[4];
  char type;
};

DecodedView currentTag;
enum ReaderProtocolMode : uint8_t {
  PROTOCOL_AUTO,
  PROTOCOL_FORMAT_A,
  PROTOCOL_FORMAT_B
};
ReaderProtocolMode readerProtocolMode = PROTOCOL_AUTO;
unsigned long lastTagMs = 0;
bool historyReady = false;
uint16_t historyNext = 0;
uint16_t historyCount = 0;

// Serial stream buffers
String dollarBuf = "";
bool inDollar = false;
unsigned long lastDollarByteMs = 0;
String binaryBuf = "";
bool inBinary = false;
unsigned long lastBinaryByteMs = 0;

const char* protocolModeName(ReaderProtocolMode mode) {
  if (mode == PROTOCOL_FORMAT_A) return "format-a";
  if (mode == PROTOCOL_FORMAT_B) return "format-b";
  return "auto";
}

bool parseProtocolMode(const String& value, ReaderProtocolMode& mode) {
  if (value == "auto") mode = PROTOCOL_AUTO;
  else if (value == "format-a") mode = PROTOCOL_FORMAT_A;
  else if (value == "format-b") mode = PROTOCOL_FORMAT_B;
  else return false;
  return true;
}

String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    const uint8_t c = static_cast<uint8_t>(s[i]);
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\b') out += "\\b";
    else if (c == '\f') out += "\\f";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c < 0x20) {
      char escaped[7];
      snprintf(escaped, sizeof(escaped), "\\u%04X", c);
      out += escaped;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

void setReaderPower(bool on) {
  readerEnabled = on;
  digitalWrite(PIN_RFID_EN, on ? HIGH : LOW);
}

void recordFrameError(DecodedView& view, const String& error) {
  view.errorCount++;
  view.lastError = error;
}

bool isAsciiDigits(const String& value, size_t start, size_t length) {
  for (size_t i = start; i < start + length; i++) {
    if (value[i] < '0' || value[i] > '9') return false;
  }
  return true;
}

bool saveHistoryMetadata(uint16_t next, uint16_t count) {
  if (!prefs.begin("catrfid", false)) return false;
  const uint32_t state = (static_cast<uint32_t>(count) << 16) | next;
  const size_t stateBytes = prefs.putUInt("histState", state);
  prefs.end();
  return stateBytes > 0;
}

void loadTagHistory() {
  if (!LittleFS.begin(false)) {
    if (!prefs.begin("catrfid", true)) {
      Serial.println("Could not read tag history initialization state; refusing to format storage.");
      return;
    }
    const bool initialized = prefs.getBool("histInit", false);
    prefs.end();
    if (initialized || !LittleFS.begin(true)) {
      Serial.println("Tag history filesystem unavailable; history/export disabled.");
      return;
    }
    if (!prefs.begin("catrfid", false)) {
      Serial.println("Could not initialize tag history metadata.");
      return;
    }
    const size_t initializedBytes = prefs.putBool("histInit", true);
    prefs.end();
    if (initializedBytes == 0) {
      Serial.println("Could not mark tag history filesystem initialized.");
      return;
    }
  }
  if (!LittleFS.exists(HISTORY_FILE)) {
    File file = LittleFS.open(HISTORY_FILE, FILE_WRITE);
    if (!file) {
      Serial.println("Could not create tag history file.");
      return;
    }
    file.close();
  }
  if (!prefs.begin("catrfid", true)) {
    Serial.println("Could not read tag history metadata from NVS.");
    return;
  }
  const uint32_t state = prefs.getUInt("histState", 0);
  historyNext = static_cast<uint16_t>(state & 0xFFFF);
  historyCount = static_cast<uint16_t>(state >> 16);
  prefs.end();

  if (historyNext >= MAX_HISTORY_RECORDS ||
      historyCount > MAX_HISTORY_RECORDS ||
      (historyCount < MAX_HISTORY_RECORDS && historyNext != historyCount)) {
    Serial.println("Tag history metadata is invalid; refusing to overwrite history.");
    return;
  }
  File file = LittleFS.open(HISTORY_FILE, FILE_READ);
  const size_t requiredBytes = static_cast<size_t>(historyCount) * sizeof(TagHistoryRecord);
  if (!file || file.size() < requiredBytes) {
    Serial.println("Tag history file is incomplete; history/export disabled.");
    if (file) file.close();
    return;
  }
  file.close();
  historyReady = true;
}

bool readHistoryRecord(uint16_t chronologicalIndex, TagHistoryRecord& record) {
  if (!historyReady || chronologicalIndex >= historyCount) return false;
  const uint16_t oldest = historyCount == MAX_HISTORY_RECORDS ? historyNext : 0;
  const uint16_t slot = (oldest + chronologicalIndex) % MAX_HISTORY_RECORDS;
  File file = LittleFS.open(HISTORY_FILE, FILE_READ);
  if (!file) return false;
  const size_t offset = static_cast<size_t>(slot) * sizeof(TagHistoryRecord);
  const bool sought = file.seek(offset, SeekSet);
  const size_t bytesRead = sought
    ? file.read(reinterpret_cast<uint8_t*>(&record), sizeof(record))
    : 0;
  file.close();
  if (bytesRead != sizeof(record)) return false;
  record.tagId[sizeof(record.tagId) - 1] = '\0';
  record.countryCode[sizeof(record.countryCode) - 1] = '\0';
  return (record.type == 'F' || record.type == 'E') &&
         strlen(record.tagId) == 15 &&
         strlen(record.countryCode) == 3;
}

void storeTagVisit(const String& tagId, const String& countryCode, char type) {
  if (!historyReady) return;

  TagHistoryRecord record = {};
  const time_t now = time(nullptr);
  if (now >= 1700000000) {
    record.epochSeconds = static_cast<uint32_t>(now);
  }
  tagId.toCharArray(record.tagId, sizeof(record.tagId));
  countryCode.toCharArray(record.countryCode, sizeof(record.countryCode));
  record.type = type;

  File file = LittleFS.open(HISTORY_FILE, "r+");
  if (!file) {
    Serial.println("Could not open tag history for writing.");
    return;
  }
  const size_t offset = static_cast<size_t>(historyNext) * sizeof(record);
  const bool sought = file.seek(offset, SeekSet);
  const size_t written = sought
    ? file.write(reinterpret_cast<const uint8_t*>(&record), sizeof(record))
    : 0;
  file.close();
  if (written != sizeof(record)) {
    Serial.println("Could not write complete tag history record.");
    return;
  }

  const uint16_t next = (historyNext + 1) % MAX_HISTORY_RECORDS;
  const uint16_t count = historyCount < MAX_HISTORY_RECORDS
    ? historyCount + 1
    : historyCount;
  if (!saveHistoryMetadata(next, count)) {
    Serial.println("Tag was written, but history metadata could not be saved.");
  }
  historyNext = next;
  historyCount = count;
}

void recordAcceptedFrame(DecodedView& view, const String& fullId,
                         const String& countryCode, char type,
                         char wireFormat, unsigned long& lastMs) {
  const unsigned long now = millis();
  const bool newVisit = !view.valid || view.fullId != fullId || lastMs == 0 ||
                        now - lastMs >= TAG_ABSENCE_MS;
  view.valid = true;
  view.fullId = fullId;
  view.countryCode = countryCode;
  view.animalId = fullId.substring(3);
  view.type = type;
  view.wireFormat = wireFormat;
  lastMs = now;
  if (newVisit) {
    view.readCount++;
    storeTagVisit(fullId, countryCode, type);
  }
}

// -------- Format A Parser: $F9000026000969327C# --------
void parseDollarFrame(const String& inner) {
  if (readerProtocolMode == PROTOCOL_FORMAT_B) {
    recordFrameError(currentTag, "Format A frame received while Format B is selected");
    return;
  }
  if (inner.length() != 18) {
    recordFrameError(currentTag, "Expected 18 bytes between '$' and '#'");
    return;
  }

  char typeChar = inner[0];
  String chkHex = inner.substring(inner.length() - 2);
  String payload = inner.substring(0, inner.length() - 2);
  if (typeChar != 'F' && typeChar != 'E') {
    recordFrameError(currentTag, "Unsupported ASCII frame type");
    return;
  }
  if (!isAsciiDigits(inner, 1, 15) ||
      !isxdigit(static_cast<unsigned char>(chkHex[0])) ||
      !isxdigit(static_cast<unsigned char>(chkHex[1]))) {
    recordFrameError(currentTag, "Invalid ASCII payload or checksum characters");
    return;
  }

  uint8_t xorCalc = 0;
  for (size_t i = 0; i < payload.length(); i++) {
    xorCalc ^= static_cast<uint8_t>(payload[i]);
  }
  uint8_t chkGiven = static_cast<uint8_t>(strtoul(chkHex.c_str(), nullptr, 16));
  if (xorCalc != chkGiven) {
    recordFrameError(currentTag, "ASCII checksum mismatch");
    return;
  }

  String digits = payload.substring(1);
  const String countryCode = digits.substring(0, 3);
  currentTag.rawData = "$" + inner + "#";
  currentTag.checksumStatus = "OK (0x" + chkHex + ")";
  currentTag.lastError = "—";
  recordAcceptedFrame(currentTag, digits, countryCode, typeChar, 'A', lastTagMs);
}

uint64_t reversedHexValue(const String& value) {
  String reversed;
  reversed.reserve(value.length());
  for (int i = value.length() - 1; i >= 0; i--) {
    reversed += value[i];
  }
  return strtoull(reversed.c_str(), nullptr, 16);
}

void parseBinaryFrame(const String& body) {
  if (readerProtocolMode == PROTOCOL_FORMAT_A) {
    recordFrameError(currentTag, "Format B frame received while Format A is selected");
    return;
  }
  if (body.length() != 28) {
    recordFrameError(currentTag, "Expected 28 bytes in Format B frame body");
    return;
  }

  const String payload = body.substring(0, 26);
  const uint8_t checksum = static_cast<uint8_t>(body[26]);
  const uint8_t inverse = static_cast<uint8_t>(body[27]);
  uint8_t calculated = 0;
  for (size_t i = 0; i < payload.length(); i++) {
    if (!isxdigit(static_cast<unsigned char>(payload[i]))) {
      recordFrameError(currentTag, "Invalid Format B payload characters");
      return;
    }
    calculated ^= static_cast<uint8_t>(payload[i]);
  }
  if ((payload[14] != '0' && payload[14] != '1') ||
      (payload[15] != '0' && payload[15] != '1')) {
    recordFrameError(currentTag, "Invalid Format B flag fields");
    return;
  }
  if (calculated != checksum ||
      inverse != static_cast<uint8_t>(~checksum)) {
    recordFrameError(currentTag, "Format B checksum mismatch");
    return;
  }

  const uint64_t animalIdValue = reversedHexValue(payload.substring(0, 10));
  const uint64_t countryCodeValue = reversedHexValue(payload.substring(10, 14));
  if (animalIdValue > 999999999999ULL || countryCodeValue > 999) {
    recordFrameError(currentTag, "Format B ID is outside supported range");
    return;
  }

  char countryCodeBuffer[4];
  char animalIdBuffer[13];
  snprintf(countryCodeBuffer, sizeof(countryCodeBuffer), "%03u",
           static_cast<unsigned int>(countryCodeValue));
  snprintf(animalIdBuffer, sizeof(animalIdBuffer), "%012llu",
           static_cast<unsigned long long>(animalIdValue));
  const String countryCode(countryCodeBuffer);
  const String fullId = countryCode + animalIdBuffer;

  char checksumText[3];
  char inverseText[3];
  snprintf(checksumText, sizeof(checksumText), "%02X", checksum);
  snprintf(inverseText, sizeof(inverseText), "%02X", inverse);
  currentTag.rawData = "STX " + payload + " CHK " + checksumText +
                       " INV " + inverseText + " ETX";
  currentTag.checksumStatus = "OK (0x" + String(checksumText) + ")";
  currentTag.lastError = "—";
  recordAcceptedFrame(currentTag, fullId, countryCode, 'F', 'B', lastTagMs);
}

void pollRfid() {
  while (RfidSerial.available() > 0) {
    uint8_t b = static_cast<uint8_t>(RfidSerial.read());
    const unsigned long now = millis();

    if (inDollar && now - lastDollarByteMs > FRAME_TIMEOUT_MS) {
      inDollar = false;
      dollarBuf = "";
      recordFrameError(currentTag, "ASCII frame timed out");
    }
    if (inBinary && now - lastBinaryByteMs > FRAME_TIMEOUT_MS) {
      inBinary = false;
      binaryBuf = "";
      recordFrameError(currentTag, "Format B frame timed out");
    }

    if (inBinary) {
      lastBinaryByteMs = now;
      if (binaryBuf.length() < 28) {
        binaryBuf += static_cast<char>(b);
      } else {
        if (b == 0x03) {
          parseBinaryFrame(binaryBuf);
        } else {
          recordFrameError(currentTag, "Format B frame missing ETX");
          if (b == 0x02) {
            binaryBuf = "";
            inBinary = true;
            lastBinaryByteMs = now;
            continue;
          }
        }
        inBinary = false;
        binaryBuf = "";
      }
      continue;
    }

    if (b == 0x02) {
      inBinary = true;
      binaryBuf = "";
      lastBinaryByteMs = now;
      inDollar = false;
      dollarBuf = "";
      continue;
    }

    // Stream 1: "$ ... #"
    if (b == '$') {
      inDollar = true;
      dollarBuf = "";
      lastDollarByteMs = now;
    } else if (inDollar) {
      lastDollarByteMs = now;
      if (b == '#') {
        parseDollarFrame(dollarBuf);
        inDollar = false;
        dollarBuf = "";
      } else if (dollarBuf.length() < 96) {
        dollarBuf += static_cast<char>(b);
      } else {
        inDollar = false;
        dollarBuf = "";
        recordFrameError(currentTag, "ASCII frame exceeded buffer limit");
      }
    }
  }
}

void startCaptiveAp() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(AP_SSID)) {
    apMode = false;
    Serial.println("Failed to start setup AP.");
    return;
  }
  delay(100);

  // Redirect all DNS queries to ESP32 AP IP for captive portal popup
  if (!dnsServer.start(DNS_PORT, "*", WiFi.softAPIP())) {
    Serial.println("Failed to start captive DNS; browse directly to the AP IP.");
  }
  apMode = true;

  Serial.print("Captive AP active: ");
  Serial.print(AP_SSID);
  Serial.print(" -> http://");
  Serial.println(WiFi.softAPIP());
}

bool connectWifi(uint32_t timeoutMs = 15000) {
  if (savedSsid.length() == 0) return false;

  dnsServer.stop();
  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  Serial.print("Connecting to WiFi: ");
  Serial.println(savedSsid);

  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - t0) < timeoutMs) {
    delay(200);
    pollRfid();
  }

  if (WiFi.status() == WL_CONNECTED) {
    apMode = false;
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    if (!MDNS.begin(MDNS_HOST)) {
      Serial.println("mDNS startup failed; use the ESP32 IP address.");
    }
    Serial.print("Connected! IP: http://");
    Serial.print(WiFi.localIP());
    Serial.print(" or http://");
    Serial.print(MDNS_HOST);
    Serial.println(".local");
    return true;
  }
  Serial.print("Wi-Fi connection failed; status=");
  Serial.println(static_cast<int>(WiFi.status()));
  return false;
}

String countryName(const String& code, char type) {
  if (type != 'F' || code.toInt() >= 900) return "Manufacturer code";
  if (code == "040") return "Austria";
  if (code == "642") return "Romania";
  if (code == "004") return "Afghanistan";
  if (code == "008") return "Albania";
  if (code == "012") return "Algeria";
  if (code == "036") return "Australia";
  if (code == "056") return "Belgium";
  if (code == "076") return "Brazil";
  if (code == "124") return "Canada";
  if (code == "156") return "China";
  if (code == "250") return "France";
  if (code == "276") return "Germany";
  if (code == "356") return "India";
  if (code == "392") return "Japan";
  if (code == "528") return "Netherlands";
  if (code == "616") return "Poland";
  if (code == "643") return "Russia";
  if (code == "724") return "Spain";
  if (code == "756") return "Switzerland";
  if (code == "826") return "United Kingdom";
  if (code == "840") return "United States";
  return "Country code";
}

String countryFlag(const String& code, char type) {
  if (type != 'F' || code.toInt() >= 900) return "🏭";
  if (code == "040") return "🇦🇹";
  if (code == "642") return "🇷🇴";
  if (code == "004") return "🇦🇫";
  if (code == "008") return "🇦🇱";
  if (code == "012") return "🇩🇿";
  if (code == "036") return "🇦🇺";
  if (code == "056") return "🇧🇪";
  if (code == "076") return "🇧🇷";
  if (code == "124") return "🇨🇦";
  if (code == "156") return "🇨🇳";
  if (code == "250") return "🇫🇷";
  if (code == "276") return "🇩🇪";
  if (code == "356") return "🇮🇳";
  if (code == "392") return "🇯🇵";
  if (code == "528") return "🇳🇱";
  if (code == "616") return "🇵🇱";
  if (code == "643") return "🇷🇺";
  if (code == "724") return "🇪🇸";
  if (code == "756") return "🇨🇭";
  if (code == "826") return "🇬🇧";
  if (code == "840") return "🇺🇸";
  return "🌍";
}

String epochToText(uint32_t epochSeconds) {
  if (epochSeconds == 0) return "Time unavailable";
  const time_t timestamp = static_cast<time_t>(epochSeconds);
  struct tm utc;
  if (gmtime_r(&timestamp, &utc) == nullptr) return "Time unavailable";
  char text[24];
  if (strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", &utc) == 0) {
    return "Time unavailable";
  }
  return String(text);
}

String tagToJson(const DecodedView& tag) {
  const unsigned long age = (tag.valid && lastTagMs > 0)
    ? ((millis() - lastTagMs) / 1000)
    : 0;
  const bool tagPresent = tag.valid && lastTagMs > 0 &&
                          millis() - lastTagMs < TAG_ABSENCE_MS;
  String j = "{";
  j += "\"valid\":" + String(tag.valid ? "true" : "false") + ",";
  j += "\"present\":" + String(tagPresent ? "true" : "false") + ",";
  j += "\"tagId\":\"" + jsonEscape(tag.fullId) + "\",";
  j += "\"countryCode\":\"" + jsonEscape(tag.countryCode) + "\",";
  j += "\"countryName\":\"" + jsonEscape(countryName(tag.countryCode, tag.type)) + "\",";
  j += "\"countryFlag\":\"" + jsonEscape(countryFlag(tag.countryCode, tag.type)) + "\",";
  j += "\"animalId\":\"" + jsonEscape(tag.animalId) + "\",";
  j += "\"type\":\"" + String(tag.type) + "\",";
  j += "\"wireFormat\":\"" + String(tag.wireFormat) + "\",";
  j += "\"checksum\":\"" + jsonEscape(tag.checksumStatus) + "\",";
  j += "\"raw\":\"" + jsonEscape(tag.rawData) + "\",";
  j += "\"lastError\":\"" + jsonEscape(tag.lastError) + "\",";
  j += "\"count\":" + String(tag.readCount) + ",";
  j += "\"errors\":" + String(tag.errorCount) + ",";
  j += "\"age\":" + String(age);
  j += "}";
  return j;
}

void handleApiState() {
  String json = "{";
  json += "\"apMode\":" + String(apMode ? "true" : "false") + ",";
  json += "\"ssid\":\"" + jsonEscape(apMode ? String(AP_SSID) : savedSsid) + "\",";
  json += "\"ip\":\"" + jsonEscape(apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString()) + "\",";
  json += "\"readerOn\":" + String(readerEnabled ? "true" : "false") + ",";
  json += "\"protocolMode\":\"" + String(protocolModeName(readerProtocolMode)) + "\",";
  json += "\"historyReady\":" + String(historyReady ? "true" : "false") + ",";
  json += "\"historyCount\":" + String(historyCount) + ",";
  json += "\"tag\":" + tagToJson(currentTag) + ",";
#if RFID_LED_INPUT_ENABLED
  json += "\"readerLedConfigured\":true,";
  json += "\"readerLedOn\":" + String(digitalRead(PIN_RFID_LED) == HIGH ? "true" : "false");
#else
  json += "\"readerLedConfigured\":false,";
  json += "\"readerLedOn\":false";
#endif
  json += "}";
  server.send(200, "application/json", json);
}

bool readHistoryRecordByIndex(uint16_t index, TagHistoryRecord& record) {
  return readHistoryRecord(index, record);
}

void handleHistoryCsv() {
  if (!historyReady) {
    server.send(503, "text/plain", "Tag history is unavailable.");
    return;
  }
  server.sendHeader("Content-Disposition", "attachment; filename=purrscan-tags.csv");
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv; charset=utf-8", "");
  server.sendContent("Timestamp UTC,Tag ID,Country code,Country name,Flag,Type\r\n");
  for (uint16_t i = 0; i < historyCount; i++) {
    TagHistoryRecord record = {};
    if (!readHistoryRecordByIndex(i, record)) {
      Serial.println("Could not read a tag history record for CSV export.");
      break;
    }
    const String code = String(record.countryCode);
    String row = "\"" + epochToText(record.epochSeconds) + "\",";
    row += "\"" + String(record.tagId) + "\",";
    row += "\"" + code + "\",";
    row += "\"" + countryName(code, record.type) + "\",";
    row += "\"" + countryFlag(code, record.type) + "\",";
    row += String(record.type) + "\r\n";
    server.sendContent(row);
  }
  server.sendContent("");
}

void handleHistoryPrint() {
  if (!historyReady) {
    server.send(503, "text/plain", "Tag history is unavailable.");
    return;
  }
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  server.sendContent(
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>PurrScan tag history</title><style>"
    "body{font:14px Arial,sans-serif;margin:24px;color:#111}"
    "h1{font-size:22px}button{padding:10px 16px;margin:0 0 16px}"
    "table{border-collapse:collapse;width:100%}th,td{border:1px solid #999;padding:6px;text-align:left}"
    "thead{display:table-header-group}@media print{button{display:none}body{margin:8mm}}"
    "</style></head><body><h1>PurrScan tag history</h1>"
    "<p>Most recent " + String(historyCount) + " tag visits (maximum 1000).</p>"
    "<button onclick=\"window.print()\">Print / Save as PDF</button>"
    "<table><thead><tr><th>Timestamp UTC</th><th>Tag ID</th><th>Country code</th><th>Country</th><th>Type</th></tr></thead><tbody>");
  for (uint16_t i = 0; i < historyCount; i++) {
    TagHistoryRecord record = {};
    if (!readHistoryRecordByIndex(i, record)) {
      Serial.println("Could not read a tag history record for print view.");
      break;
    }
    const String code = String(record.countryCode);
    String row = "<tr><td>" + htmlEscape(epochToText(record.epochSeconds)) + "</td><td>";
    row += htmlEscape(String(record.tagId)) + "</td><td>" + htmlEscape(code);
    row += "</td><td>" + htmlEscape(countryName(code, record.type));
    row += "</td><td>" + String(record.type) + "</td></tr>";
    server.sendContent(row);
  }
  server.sendContent("</tbody></table></body></html>");
  server.sendContent("");
}

void handleClearHistory() {
  if (!historyReady || !LittleFS.remove(HISTORY_FILE)) {
    server.send(500, "text/plain", "Could not clear tag history.");
    return;
  }
  File file = LittleFS.open(HISTORY_FILE, FILE_WRITE);
  if (!file) {
    historyReady = false;
    historyNext = 0;
    historyCount = 0;
    server.send(500, "text/plain", "Could not recreate tag history file.");
    return;
  }
  file.close();
  if (!saveHistoryMetadata(0, 0)) {
    historyReady = false;
    historyNext = 0;
    historyCount = 0;
    server.send(500, "text/plain", "History file cleared, but metadata update failed.");
    return;
  }
  historyNext = 0;
  historyCount = 0;
  server.send(200, "text/plain", "Tag history cleared.");
}

void handleRoot() {
  String page = R"====(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="theme-color" content="#17151d">
<title>PurrScan</title>
<style>
  :root { color-scheme: dark; --bg:#17151d; --card:#211e29; --soft:#2c2836; --accent:#f6ad55; --text:#f7fafc; --muted:#a0aec0; --border:#393444; --danger:#a83d42; }
  body[data-theme="light"] { color-scheme:light; --bg:#f4f1f7; --card:#fff; --soft:#eee9f2; --accent:#9a5200; --text:#211b28; --muted:#665d70; --border:#d7cfdf; --danger:#a42d36; }
  * { box-sizing:border-box; }
  body { margin:0; padding:16px; background:var(--bg); color:var(--text); font-family:system-ui,-apple-system,"Segoe UI",sans-serif; }
  button,input { font:inherit; }
  button { border:1px solid var(--border); border-radius:10px; padding:10px 14px; background:var(--soft); color:var(--text); cursor:pointer; }
  button:focus-visible,input:focus-visible,a:focus-visible { outline:3px solid var(--accent); outline-offset:2px; }
  .wrap { max-width:760px; margin:0 auto; }
  .topbar { position:relative; display:flex; align-items:center; justify-content:space-between; margin:0 auto 18px; padding:8px 2px; }
  .brand { display:flex; align-items:center; gap:12px; }
  .brand-mark { width:46px; height:46px; border:2px solid var(--accent); border-radius:50%; background:var(--soft); display:grid; place-items:center; }
  .brand-mark svg { width:32px; height:32px; }
  h1 { margin:0; font-size:1.55rem; }
  .menu-button { font-size:1.5rem; line-height:1; padding:9px 12px; }
  .menu-panel { position:absolute; z-index:5; right:0; top:62px; width:min(360px,calc(100vw - 32px)); max-height:80vh; overflow:auto; padding:16px; background:var(--card); border:1px solid var(--border); border-radius:14px; box-shadow:0 12px 40px #0005; }
  [hidden] { display:none !important; }
  .menu-panel h2,.section-title { margin:0 0 12px; font-size:1.05rem; }
  .menu-actions { display:grid; grid-template-columns:1fr; gap:8px; margin-bottom:14px; }
  .menu-panel form { display:grid; gap:9px; }
  .menu-panel input { min-width:0; padding:10px; border:1px solid var(--border); border-radius:8px; background:var(--soft); color:var(--text); }
  .menu-panel select { width:100%; padding:10px; border:1px solid var(--border); border-radius:8px; background:var(--soft); color:var(--text); }
  .menu-panel .menu-status,.help { color:var(--muted); font-size:.88rem; line-height:1.5; }
  .menu-panel hr { border:0; border-top:1px solid var(--border); margin:16px 0; }
  .menu-section { border-top:1px solid var(--border); padding:12px 0; }
  .menu-section summary { cursor:pointer; font-weight:650; }
  .menu-section-body { padding-top:10px; }
  .menu-section-body p { margin:6px 0 12px; }
  .menu-section-body label { display:block; margin-bottom:6px; }
  .menu-section-body .history-actions { display:grid; grid-template-columns:1fr; }
  .menu-section-body a { display:block; padding:10px 14px; border:1px solid var(--border); border-radius:10px; text-align:center; text-decoration:none; background:var(--soft); }
  .about-copy { color:var(--muted); font-size:.88rem; line-height:1.5; }
  .card { padding:clamp(18px,5vw,32px); background:var(--card); border:1px solid var(--border); border-radius:18px; }
  .scanner { text-align:center; }
  .scan-status { display:flex; justify-content:center; align-items:center; gap:7px; margin:12px 0 0; color:var(--muted); font-size:.76rem; }
  .status-dot { width:7px; height:7px; border-radius:50%; background:#87909d; }
  .status-dot.present { background:#38a169; }
  .tag-label { margin:0 0 8px; color:var(--muted); text-transform:uppercase; letter-spacing:.12em; font-size:.78rem; }
  .tag-id { padding:16px 8px; border:1px dashed var(--border); border-radius:12px; background:var(--soft); font:700 clamp(1.45rem,6vw,2.4rem)/1.25 ui-monospace,SFMono-Regular,Consolas,monospace; overflow-wrap:anywhere; user-select:text; -webkit-user-select:text; }
  .copy-button { margin-top:12px; min-width:150px; }
  .copy-status { min-height:1.2em; margin:6px 0 0; color:var(--muted); font-size:.78rem; }
  .country { margin:18px 0 0; font-size:1.25rem; font-weight:650; }
  .details { display:grid; grid-template-columns:1fr 1fr; gap:12px; margin-top:18px; text-align:left; }
  .detail { padding:12px; background:var(--soft); border-radius:10px; }
  .detail-label { display:block; margin-bottom:4px; color:var(--muted); font-size:.78rem; }
  .detail-value { overflow-wrap:anywhere; }
  .scan-meta { margin:16px 0 0; color:var(--muted); font-size:.88rem; }
  .history-actions { display:grid; gap:8px; }
  .primary { background:var(--accent); border-color:var(--accent); color:#1b1710; font-weight:700; }
  .danger { background:var(--danger); color:#fff; }
  a { color:inherit; }
  @media(max-width:420px) { body{padding:10px}.details{grid-template-columns:1fr}.menu-panel{right:0} }
  @media print { body{padding:0;background:#fff;color:#111}.wrap{max-width:none}.topbar,.copy-button,.copy-status,.scan-status{display:none!important}.card{border:0;padding:0}.tag-id,.detail{background:#fff} }
</style>
</head>
<body>
<div class="wrap">
  <header class="topbar">
    <div class="brand">
      <div class="brand-mark" aria-hidden="true">
        <svg viewBox="0 0 64 64" fill="none">
          <path d="M14 26L10 10l15 8c4-1 10-1 14 0l15-8-4 16c3 5 4 11 2 17-3 8-11 12-20 12S15 51 12 43c-2-6-1-12 2-17Z" fill="#f6ad55"/>
          <circle cx="24" cy="34" r="3" fill="#1a1510"/><circle cx="40" cy="34" r="3" fill="#1a1510"/>
          <path d="M29 40h6l-3 3Z" fill="#ed64a6"/><path d="M26 45q6 6 6-2 0 8 6 2" stroke="#1a1510" stroke-width="2" fill="none"/>
        </svg>
      </div>
      <h1>PurrScan</h1>
    </div>
    <button class="menu-button" id="menuToggle" aria-label="Open settings" aria-expanded="false">☰</button>
    <aside class="menu-panel" id="menuPanel" hidden>
      <h2>Menu</h2>
      <div class="menu-actions">
        <button id="themeToggle" type="button">Light mode</button>
      </div>
      <div id="networkStatus" class="menu-status">Checking Wi-Fi…</div>
      <details class="menu-section" id="historySection">
        <summary>Tag history</summary>
        <div class="menu-section-body">
          <p id="historyStatus">Loading local history…</p>
          <div class="history-actions">
            <a href="/history.csv" download>Export CSV</a>
            <a href="/history/print" target="_blank" rel="noopener">Print / Save PDF</a>
            <button class="danger" id="clearHistory" type="button">Clear history…</button>
          </div>
        </div>
      </details>
      <details class="menu-section">
        <summary>Reader protocol</summary>
        <div class="menu-section-body">
          <label for="protocolMode">Input format</label>
          <select id="protocolMode">
            <option value="auto">Auto-detect (A or B)</option>
            <option value="format-a">Format A · ASCII</option>
            <option value="format-b">Format B · experimental</option>
          </select>
          <p id="protocolStatus">Format B is based on the supplied datasheet and is not confirmed on this reader.</p>
          <p id="protocolFeedback">No reader input errors.</p>
        </div>
      </details>
      <details class="menu-section">
        <summary>Wi-Fi setup</summary>
        <div class="menu-section-body">
          <form method="POST" action="/wifi">
            <input type="text" name="ssid" id="ssidInput" placeholder="Wi-Fi network name" required>
            <input type="password" name="pass" id="passInput" placeholder="Wi-Fi password">
            <button class="primary" type="submit">Save &amp; connect</button>
            <button id="apButton" type="button">Open setup AP</button>
          </form>
        </div>
      </details>
      <details class="menu-section">
        <summary>Reader controls</summary>
        <div class="menu-section-body">
          <button id="powerToggle" type="button">Turn reader off</button>
          <p class="menu-status" id="readerLedStatus">Reader LED input disabled on GPIO 15 until verified safe.</p>
        </div>
      </details>
      <details class="menu-section">
        <summary>About</summary>
        <div class="menu-section-body about-copy">
          <p>PurrScan reads animal microchips using the WW-134K-SMD 134.2 kHz reader. Format A has been verified with this reader; Format B is experimental.</p>
          <p>Valid FDX-B IDs show a country flag and name when the numeric code is in the built-in lookup. Other codes remain visible; codes 900 and above are manufacturer codes.</p>
          <p>Up to 1,000 tag visits are stored in the ESP32’s internal flash. CSV export and browser print-to-PDF are available in Tag history.</p>
          <p>The web controls, Wi-Fi setup, and tag history have no authentication or HTTPS. Keep PurrScan on a trusted network; do not expose it to the internet.</p>
          <p>GPIO 15 is a boot-strapping pin. The reader LED input remains disabled until its voltage, polarity, and reset behavior are verified. Do not connect an unverified output.</p>
        </div>
      </details>
      <button id="closeMenu" type="button">Close menu</button>
    </aside>
  </header>

  <main>
    <section class="card scanner" aria-live="polite">
      <p class="tag-label">Tag ID</p>
      <div class="tag-id" id="tagId">—</div>
      <button class="copy-button" id="copyTag" type="button" disabled>Copy tag ID</button>
      <p class="copy-status" id="copyStatus" aria-live="polite"></p>
      <p class="scan-status"><span class="status-dot" id="statusDot"></span><span id="scanStatus">Waiting for tag</span></p>
      <p class="country" id="countryLine" hidden></p>
      <div class="details" id="tagDetails" hidden>
        <div class="detail"><span class="detail-label">Animal ID</span><span class="detail-value" id="animalId">—</span></div>
        <div class="detail"><span class="detail-label">Country / manufacturer code</span><span class="detail-value" id="countryCode">—</span></div>
        <div class="detail"><span class="detail-label">Protocol</span><span class="detail-value" id="tagType">—</span></div>
        <div class="detail"><span class="detail-label">Checksum</span><span class="detail-value" id="checksum">—</span></div>
      </div>
      <p class="scan-meta" id="lastSeen">Bring a tag near the reader coil.</p>
    </section>
  </main>

<script>
const menuPanel = document.getElementById('menuPanel');
const themeKey = 'purrscan-theme';
let ssidPrefilled = false;

function setTextIfChanged(id, value) {
  const element = document.getElementById(id);
  if (element.textContent !== value) element.textContent = value;
}

function setTheme(theme) {
  document.body.dataset.theme = theme;
  setTextIfChanged('themeToggle', theme === 'dark' ? 'Light mode' : 'Dark mode');
  localStorage.setItem(themeKey, theme);
}

setTheme(localStorage.getItem(themeKey) || 'dark');

async function pollState() {
  try {
    const res = await fetch('/api/state');
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const s = await res.json();
    const tag = s.tag;
    setTextIfChanged('scanStatus', tag.present ? 'Tag detected' : 'Waiting for tag');
    document.getElementById('statusDot').classList.toggle('present', tag.present);
    const tagId = tag.valid ? tag.tagId : '—';
    if (document.getElementById('tagId').textContent !== tagId) {
      setTextIfChanged('tagId', tagId);
      setTextIfChanged('copyStatus', '');
    }
    document.getElementById('copyTag').disabled = !tag.valid;
    document.getElementById('countryLine').hidden = !tag.valid;
    setTextIfChanged('countryLine', tag.valid
      ? tag.countryFlag + '  ' + tag.countryName + ' · ' + tag.countryCode
      : '');
    document.getElementById('tagDetails').hidden = !tag.valid;
    setTextIfChanged('animalId', tag.animalId);
    setTextIfChanged('countryCode', tag.countryCode);
    setTextIfChanged('tagType',
      (tag.type === 'F' ? 'FDX-B' : 'EMID') + ' · Format ' + tag.wireFormat);
    setTextIfChanged('checksum', tag.checksum);
    setTextIfChanged('lastSeen', tag.valid
      ? 'Last seen ' + tag.age + 's ago · ' + tag.count + ' tag visits'
      : 'Bring a tag near the reader coil.');
    setTextIfChanged('networkStatus', s.apMode
      ? 'Open setup AP: ' + s.ssid + ' · ' + s.ip
      : 'Wi-Fi: ' + s.ssid + ' · ' + s.ip + ' · catrfid.local');
    setTextIfChanged('historyStatus', s.historyReady
      ? s.historyCount + ' of 1,000 tag visits stored in internal flash.'
      : 'History storage is unavailable; scans are not being saved.');
    document.getElementById('clearHistory').disabled =
      !s.historyReady || s.historyCount === 0;
    setTextIfChanged('readerLedStatus',
      s.readerLedConfigured
        ? 'Module LED input on GPIO 15: ' + (s.readerLedOn ? 'active' : 'inactive')
        : 'LED input on GPIO 15 is disabled pending electrical verification.');
    setTextIfChanged('powerToggle', s.readerOn ? 'Turn reader off' : 'Turn reader on');
    const protocolSelect = document.getElementById('protocolMode');
    if (document.activeElement !== protocolSelect) protocolSelect.value = s.protocolMode;
    setTextIfChanged('protocolStatus', s.protocolMode === 'format-a'
      ? 'Format A ASCII only.'
      : s.protocolMode === 'format-b'
        ? 'Format B decoder is experimental and based on the supplied datasheet.'
        : 'Auto mode accepts Format A and experimental Format B.');
    setTextIfChanged('protocolFeedback', tag.lastError === '—'
      ? 'No reader input errors.'
      : 'Last input: ' + tag.lastError);
    if (!ssidPrefilled && !s.apMode && s.ssid) {
      document.getElementById('ssidInput').value = s.ssid;
      ssidPrefilled = true;
    }
  } catch (e) {
    setTextIfChanged('scanStatus', 'Reader connection lost');
    console.error('PurrScan state poll failed', e);
  }
}

async function copyTagId() {
  const value = document.getElementById('tagId').textContent.trim();
  if (!value || value === '—') return;
  try {
    if (navigator.clipboard && window.isSecureContext) {
      await navigator.clipboard.writeText(value);
    } else {
      const field = document.createElement('textarea');
      field.value = value;
      field.setAttribute('readonly', '');
      field.style.position = 'fixed';
      field.style.left = '-1000px';
      document.body.appendChild(field);
      field.select();
      const copied = document.execCommand('copy');
      field.remove();
      if (!copied) throw new Error('Clipboard access was denied by the browser.');
    }
    setTextIfChanged('copyStatus', 'Tag ID copied');
  } catch (e) {
    setTextIfChanged('copyStatus', 'Copy failed; select the ID and copy it manually.');
    console.error('Could not copy tag ID', e);
  }
}

async function postAction(url) {
  const res = await fetch(url, { method: 'POST' });
  if (!res.ok) throw new Error('Request failed: HTTP ' + res.status);
  return res;
}

document.getElementById('menuToggle').addEventListener('click', () => {
  const open = menuPanel.hidden;
  menuPanel.hidden = !open;
  document.getElementById('menuToggle').setAttribute('aria-expanded', String(open));
});
document.getElementById('closeMenu').addEventListener('click', () => {
  menuPanel.hidden = true;
  document.getElementById('menuToggle').setAttribute('aria-expanded', 'false');
});
document.getElementById('themeToggle').addEventListener('click', () => {
  setTheme(document.body.dataset.theme === 'dark' ? 'light' : 'dark');
});
document.getElementById('copyTag').addEventListener('click', copyTagId);
document.getElementById('protocolMode').addEventListener('change', async (event) => {
  try {
    await postAction('/api/protocol?mode=' + encodeURIComponent(event.target.value));
    await pollState();
  } catch (e) {
    alert('Could not change reader protocol: ' + e.message);
    pollState();
  }
});
document.getElementById('apButton').addEventListener('click', async () => {
  try { await postAction('/ap'); } catch (e) { console.error(e); }
});
document.getElementById('powerToggle').addEventListener('click', async () => {
  try {
    const state = await fetch('/api/state').then((r) => r.json());
    await postAction('/api/power?on=' + (state.readerOn ? '0' : '1'));
    pollState();
  } catch (e) {
    console.error('Could not change reader power', e);
  }
});
document.getElementById('clearHistory').addEventListener('click', async () => {
  if (!confirm('Permanently clear all saved tag history? This cannot be undone.')) return;
  try {
    await postAction('/api/history/clear');
    pollState();
  } catch (e) {
    alert(e.message);
  }
});
document.addEventListener('keydown', (event) => {
  if (event.key === 'Escape') {
    menuPanel.hidden = true;
    document.getElementById('menuToggle').setAttribute('aria-expanded', 'false');
  }
});
setInterval(pollState, 600);
pollState();
</script>
</body>
</html>)====";

  server.send(200, "text/html; charset=utf-8", page);
}

void handleSaveWifi() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  ssid.trim();

  if (ssid.length() == 0) {
    server.send(400, "text/plain", "SSID required");
    return;
  }

  const String previousSsid = savedSsid;
  const String previousPass = savedPass;
  savedSsid = ssid;
  savedPass = pass;

  server.send(200, "text/html",
    "<html><body style='font-family:sans-serif;background:#141218;color:#fff;padding:24px;'>"
    "<h2>Attempting to connect to " + htmlEscape(savedSsid) + "...</h2>"
    "<p>If successful, open <b>http://catrfid.local</b> or the ESP32 IP address.</p>"
    "<p>Credentials are saved only after a successful connection. If it fails, the open setup AP will return.</p>"
    "</body></html>");

  delay(400);
  if (connectWifi()) {
    if (!prefs.begin("catrfid", false)) {
      Serial.println("Failed to open NVS; Wi-Fi will not persist after reboot.");
    } else {
      const size_t ssidBytes = prefs.putString("ssid", savedSsid);
      const size_t passBytes = prefs.putString("pass", savedPass);
      prefs.end();
      if (ssidBytes == 0 || (savedPass.length() > 0 && passBytes == 0)) {
        Serial.println("Failed to persist Wi-Fi credentials to NVS.");
      }
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("Wi-Fi disconnected while saving credentials.");
    }
  } else {
    savedSsid = previousSsid;
    savedPass = previousPass;
    Serial.println("Wi-Fi connection failed; keeping previous credentials.");
    startCaptiveAp();
  }
}

void handleSwitchAp() {
  server.send(200, "text/plain", "OK");
  delay(150);
  startCaptiveAp();
}

void handleApiPower() {
  const String value = server.arg("on");
  if (value != "0" && value != "1") {
    server.send(400, "text/plain", "Expected on=0 or on=1");
    return;
  }
  bool on = (value == "1");
  setReaderPower(on);
  server.send(200, "text/plain", on ? "ON" : "OFF");
}

void handleApiProtocol() {
  ReaderProtocolMode requestedMode;
  if (!parseProtocolMode(server.arg("mode"), requestedMode)) {
    server.send(400, "text/plain", "Expected mode=auto, format-a, or format-b");
    return;
  }
  if (!prefs.begin("catrfid", false)) {
    server.send(500, "text/plain", "Could not open settings storage.");
    return;
  }
  const size_t written = prefs.putString("protocol", protocolModeName(requestedMode));
  prefs.end();
  if (written == 0) {
    server.send(500, "text/plain", "Could not save protocol selection.");
    return;
  }

  readerProtocolMode = requestedMode;
  currentTag = DecodedView();
  lastTagMs = 0;
  inDollar = false;
  dollarBuf = "";
  inBinary = false;
  binaryBuf = "";
  server.send(200, "text/plain", protocolModeName(readerProtocolMode));
}

// Captive portal catch-all: redirects Android/iOS/Windows connectivity checks to "/"
void handleCaptiveRedirect() {
  if (apMode) {
    server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
    server.send(302, "text/plain", "");
  } else {
    handleRoot();
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(PIN_RFID_EN, OUTPUT);
  setReaderPower(true); // Wake module via GPIO 4
#if RFID_LED_INPUT_ENABLED
  pinMode(PIN_RFID_LED, INPUT);
#endif

  // 9600 baud, 8N2 works for 8N2 datasheet streams and reads 8N1 ASCII streams cleanly
  RfidSerial.begin(9600, SERIAL_8N2, PIN_RFID_RX, PIN_RFID_TX);

  loadTagHistory();

  if (prefs.begin("catrfid", true)) {
    savedSsid = prefs.getString("ssid", "");
    savedPass = prefs.getString("pass", "");
    const String storedProtocol = prefs.getString("protocol", "auto");
    if (!parseProtocolMode(storedProtocol, readerProtocolMode)) {
      Serial.println("Invalid saved protocol mode; using automatic detection.");
      readerProtocolMode = PROTOCOL_AUTO;
    }
    prefs.end();
  } else {
    Serial.println("Failed to open NVS; starting without saved Wi-Fi credentials.");
  }

  if (!connectWifi()) {
    startCaptiveAp();
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/state", HTTP_GET, handleApiState);
  server.on("/api/power", HTTP_POST, handleApiPower);
  server.on("/api/protocol", HTTP_POST, handleApiProtocol);
  server.on("/api/history/clear", HTTP_POST, handleClearHistory);
  server.on("/history.csv", HTTP_GET, handleHistoryCsv);
  server.on("/history/print", HTTP_GET, handleHistoryPrint);
  server.on("/wifi", HTTP_POST, handleSaveWifi);
  server.on("/ap", HTTP_POST, handleSwitchAp);

  // Common OS captive-portal probe endpoints
  server.on("/generate_204", HTTP_GET, handleCaptiveRedirect);
  server.on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
  server.on("/ncsi.txt", HTTP_GET, handleCaptiveRedirect);
  server.on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
  server.onNotFound(handleCaptiveRedirect);

  server.begin();
}

void loop() {
  if (apMode) {
    dnsServer.processNextRequest();
  }
  pollRfid();
  server.handleClient();
}