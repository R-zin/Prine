#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>




// CONFIG
RTC_DATA_ATTR uint32_t bootCount = 0;

const char* WIFI_SSID = "";
const char* WIFI_PASS = "";

const char* WORKER_HOST = "";
const uint16_t WORKER_TLS_PORT = 443;
const char* WS_PATH = "/ws";
const char* DEVICE_SECRET = "";

const char* PRINTER_IP = "";
const uint16_t PRINTER_PORT = 631;
const char* PRINTER_URI = "";

#define SINGLE_TLS_MODE 1
const char* WORKER_ROOT_CA = "erer";

WebSocketsClient webSocket;
static uint8_t s_chunkBuf[4096];



bool wsConnected = false;
uint32_t lastAppPingMs = 0;
uint32_t ippRequestId = 1;

struct PrintJob{
  bool pending = false;
  char id[64] = {0};
  char path[160] = {0};
  char token[96] = {0};
  char mime[48] = {0};
  uint16_t bytes = 0;
};
PrintJob activejob;


// IPP Binary Packet Builder

static bool appendU8(uint8_t* buf, size_t& len, size_t cap, uint8_t v) {
  if (len+1>cap) {
    return false;
  }
  buf[len++] = v;
  return true;
}
static bool appendBe16(uint8_t* buf,size_t& len, size_t cap, uint16_t v) {
  if (len + 2 > cap) {
    return false;
  }
  buf[len++] = (uint8_t)(v>>8);
  buf[len++] = (uint8_t)(v & 0xFF);
  return true;
}
static bool appendBe32(uint8_t* buf,size_t& len, size_t cap,uint32_t v) {
  if (len + 4 > cap) {
    return false;
  }
  buf[len++] = (uint8_t)((v >> 24) & 0xFF);
  buf[len++] = (uint8_t)((v >> 16) & 0xFF);
  buf[len++] = (uint8_t)((v >> 8) & 0xFF);
  buf[len++] = (uint8_t)(v & 0xFF);
  return true;
}
static bool appendIppAttr(uint8_t* buf, size_t& len, size_t cap,
                          uint8_t tag, const char* name, const char* val) {
  size_t nLen = strlen(name);
  size_t vLen = strlen(val);
  if (len + 5 + nLen + vLen > cap) return false;
  buf[len++] = tag;
  appendBe16(buf, len, cap, (uint16_t)nLen);
  memcpy(buf + len, name, nLen);
  len += nLen;
  appendBe16(buf, len, cap, (uint16_t)vLen);
  memcpy(buf + len, val, vLen);
  len += vLen;
  return true;
}
static size_t buildIppPrintJobHeader(uint8_t* buf, size_t cap,
                                     uint32_t reqId, const char* mimeType) {
  size_t len = 0;
  if (!appendBe16(buf, len, cap, 0x0200)) return 0; // IPP 2.0
  if (!appendBe16(buf, len, cap, 0x0002)) return 0; // Print-Job
  if (!appendBe32(buf, len, cap, reqId))  return 0;
  if (!appendU8(buf, len, cap, 0x01))     return 0; // Operation Attributes

  if (!appendIppAttr(buf, len, cap, 0x47, "attributes-charset", "utf-8")) return 0;
  if (!appendIppAttr(buf, len, cap, 0x48, "attributes-natural-language", "en")) return 0;
  if (!appendIppAttr(buf, len, cap, 0x45, "printer-uri", PRINTER_URI)) return 0;
  if (!appendIppAttr(buf, len, cap, 0x42, "requesting-user-name", "esp32-relay")) return 0;
  if (!appendIppAttr(buf, len, cap, 0x49, "document-format", mimeType)) return 0;

  if (!appendU8(buf, len, cap, 0x03)) return 0; // End-of-Attributes
  return len;
}

static bool writeAll(WiFiClient& sock,const uint8_t* data, size_t len,uint32_t timeoutMs = 15000) {
  size_t sent = 0;
  uint32_t start = millis();
  while (sent<len) {
    if (!sock.connected()) {
      return false;
    }
    size_t n = sock.write(data + sent,len - sent);
    if (n > 0) {
      sent += n;
      start = millis();
    }
    else {
      if (millis()-start > timeoutMs) {
        return false;
        delay(1);
      }
    }
  }
  return true;
} 

static bool readIppResponse(WiFiClient& sock,int& httpStatusOut,uint16_t& ippStatusOut) {
  httpStatusOut = -1;
  ippStatusOut = 0xFFFF;
  uint32_t start = millis();
  while (!sock.available() && sock.connected() && (millis() - start < 15000)) {
    delay(5);
  }
  if (!sock.available()) {
    return false;
  }
  String statusLine = sock.readStringUntil('\n');
  int sp = statusLine.indexOf(' ');
  if (sp > 0) {
    httpStatusOut = statusLine.substring(sp + 1).toInt();
  }
  while (sock.connected() && (millis()-start < 15000)) {
    String line = sock.readStringUntil('\n');
    if(line == "\r" || line.length() == 0) {
      break;
    }
  }
  uint8_t hdr[4];
  if (sock.readBytes(hdr,4) < 4) {
    return false;
  }
  ippStatusOut = ((uint16_t)hdr[2] << 8) | hdr[3];
  return true;
}
static bool streamJobToPrinter(const PrintJob& job, String& errMsg, uint16_t& ippStatusOut) {
  errMsg = "";
  ippStatusOut = 0xFFFF;

  uint8_t ippHdr[512];
  size_t ippLen = buildIppPrintJobHeader(ippHdr, sizeof(ippHdr), ippRequestId++, job.mime);
  if (ippLen == 0) {
    errMsg = "ipp_header_overflow";
    return false;
  }

  WiFiClient printer;
  printer.setTimeout(15000);
  if (!printer.connect(PRINTER_IP, PRINTER_PORT)) {
    errMsg = "printer_unreachable";
    return false;
  }

  WiFiClientSecure tlsClient;
  tlsClient.setCACert(WORKER_ROOT_CA);

  HTTPClient http;
  String url = String("https://") + WORKER_HOST + job.path;
  if (!http.begin(tlsClient, url)) {
    printer.stop();
    errMsg = "http_begin_failed";
    return false;
  }

  http.setTimeout(15000);
  http.addHeader("Authorization", String("Bearer ") + DEVICE_SECRET);
  http.addHeader("X-Job-Token", job.token);

  int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    http.end();
    printer.stop();
    errMsg = String("worker_http_") + httpCode;
    return false;
  }

  int remoteLen = http.getSize();
  uint32_t payloadBytes = (remoteLen > 0) ? (uint32_t)remoteLen : job.bytes;
  if (payloadBytes == 0) {
    http.end();
    printer.stop();
    errMsg = "empty_payload";
    return false;
  }

  uint32_t totalIppBody = (uint32_t)ippLen + payloadBytes;
  String httpReq =
      "POST /ipp/print HTTP/1.1\r\n"
      "Host: " + String(PRINTER_IP) + ":" + String(PRINTER_PORT) + "\r\n"
      "Content-Type: application/ipp\r\n"
      "Content-Length: " + String(totalIppBody) + "\r\n"
      "Connection: close\r\n\r\n";

  if (!writeAll(printer, (const uint8_t*)httpReq.c_str(), httpReq.length()) ||
      !writeAll(printer, ippHdr, ippLen)) {
    http.end();
    printer.stop();
    errMsg = "printer_header_write_failed";
    return false;
  }

  Stream* stream = http.getStreamPtr();
  uint32_t sent = 0;
  uint32_t lastProgress = millis();

  while (sent < payloadBytes) {
    size_t avail = stream->available();
    if (avail > 0) {
      uint32_t remaining = payloadBytes - sent;
      size_t toRead = avail;
      if (toRead > sizeof(s_chunkBuf)) toRead = sizeof(s_chunkBuf);
      if (toRead > remaining)        toRead = remaining;

      size_t n = stream->readBytes(s_chunkBuf, toRead);
      if (n == 0) {
        errMsg = "stream_read_zero";
        break;
      }
      if (!writeAll(printer, s_chunkBuf, n)) {
        errMsg = "printer_stream_write_failed";
        break;
      }
      sent += n;
      lastProgress = millis();
      yield();
    } else {
      if (!http.connected()) {
        errMsg = "worker_stream_closed_early";
        break;
      }
      if (millis() - lastProgress > 20000) {
        errMsg = "stream_timeout";
        break;
      }
      delay(1);
    }
  }
  http.end();
  if (sent != payloadBytes) {
    printer.stop();
    if (errMsg.isEmpty()) errMsg = "incomplete_transfer";
    return false;
  }
  printer.flush();
  int printerHttp = -1;
  bool parsed = readIppResponse(printer, printerHttp, ippStatusOut);
  printer.stop();
  if (!parsed || printerHttp != 200 || ippStatusOut > 0x00FF) {
    errMsg = "ipp_rejected_" + String(ippStatusOut, HEX);
    return false;
  }
  return true;
}
static String buildAckJson(const char* jobId, bool ok, uint16_t ippStatus, const String& err) {
  JsonDocument doc;
  doc["type"] = "ACK";
  doc["jobId"] = jobId;
  doc["ok"] = ok;
  doc["ippStatus"] = ippStatus;
  if (!ok) doc["error"] = err;
  String out;
  serializeJson(doc, out);
  return out;
}

static bool sendAckOverHttps(const char* jobId, bool ok, uint16_t ippStatus, const String& err) {
  WiFiClientSecure tlsClient;
  tlsClient.setCACert(WORKER_ROOT_CA);

  HTTPClient http;
  String url = String("https://") + WORKER_HOST + "/jobs/" + jobId + "/ack";
  if (!http.begin(tlsClient, url)) return false;

  http.setTimeout(10000);
  http.addHeader("Authorization", String("Bearer ") + DEVICE_SECRET);
  http.addHeader("Content-Type", "application/json");

  int code = http.POST(buildAckJson(jobId, ok, ippStatus, err));
  http.end();
  return code >= 200 && code < 300;
}



// ---------------- WebSocket Event Handler (Non-Blocking) ----------------
void onWebSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      wsConnected = false;
      Serial.println("[WSS] Disconnected");
      break;

    case WStype_CONNECTED:
      wsConnected = true;
      lastAppPingMs = millis();
      Serial.printf("[WSS] Connected: %s\n", payload);
      webSocket.sendTXT("{\"type\":\"READY\"}");
      break;

    case WStype_TEXT: {
      if (length == 4 && memcmp(payload, "pong", 4) == 0) {
        return; // Edge auto-response keepalive reply
      }

      JsonDocument doc;
      if (deserializeJson(doc, payload, length)) return;

      const char* msgType = doc["type"] | "";
      if (strcmp(msgType, "JOB") == 0) {
        if (activejob.pending) {
          String ack = buildAckJson(doc["id"] | "", false, 0x0507, "busy");
          webSocket.sendTXT(ack);
          return;
        }
        strlcpy(activejob.id,    doc["id"]    | "", sizeof(activejob.id));
        strlcpy(activejob.path,  doc["url"]   | "", sizeof(activejob.path));
        strlcpy(activejob.token, doc["token"] | "", sizeof(activejob.token));
        strlcpy(activejob.mime,  doc["mime"]  | "image/jpeg", sizeof(activejob.mime));
        activejob.bytes   = doc["bytes"] | 0;
        activejob.pending = true;
        Serial.printf("[JOB] Received id=%s bytes=%u mime=%s\n",
                      activejob.id, activejob.bytes, activejob.mime);
      }
      break;
    }

    default:
      break;
  }
}

void ensureWifiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }
  wsConnected = false;
  Serial.print("[Wifi] Reconnecting");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID,WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
}

void setup() {
  Serial.begin(115200);
  Serial.printf("[CHIP] Version: %s", ESP.getChipModel());
  WiFi.mode(WIFI_MODE_STA);
  WiFi.begin(WIFI_SSID,WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print(".");
    delay(500);
  }
  Serial.println("Connected IP address: %s",WiFi.localIP().toString().c_str());
  String headers = String("Authorization: Bearer ") + DEVICE_SECRET;
  webSocket.setExtraHeaders(headers.c_str());
  webSocket.onEvent(onWebSocketEvent);
  webSocket.setReconnectInterval(5000);
  webSocket.enableHeartbeat(15000, 5000, 2);
  webSocket.beginSslWithCA(WORKER_HOST,WORKER_TLS_PORT,WORKER,WS_PATH,WORKER_ROOT_CA);
  
  bootCount++;
}
void loop() {
  ensureWifiConnected();
  webSocket.loop();
}
























































