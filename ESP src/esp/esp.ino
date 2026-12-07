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
  uint16_t Job_Id;
}
