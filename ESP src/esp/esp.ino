#include <Arduino.h>
#include <Wifi.h>
#include <WifiClientSecure.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>



// CONFIG

const char* WIFI_SSID = "";
const char* WIFI_PASS = "";

const char* WORKER_HOST = "";
const uint16_t WORKER_TLS_PORT = 443;
const char* WS_PATH = "/ws";
const char* DEVICE_TOKEN = "";

const char* PRINTER_IP = "";
const uint16_t PRINTER_PORT = 631;
const char* PRINTER_URI = "";

const char* WORKER_ROOT_CA = R"";

WebSocketsClient webSocket;

struct PrintJob{
  bool pending = false;
  char id[64] = {0}
  char path[160] = {0};
  char token[96] = {0};
  char mime[48] = {0};
  uint16_t bytes = 0;
}
PrintJob activejob;
uint16_t ippRequestId = 1;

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

static bool writeAll(WifiClient& sock,const uint8_t* data, size_t len, uint32_t,uint32_t timeoutMs = 15000) {
  size_t sent = 0;
  uint32_start = millis();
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

static bool readIppResponse(WifiClient& sock,int& httpStatusOut,uint16_t& ippStatusOut) {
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
























































