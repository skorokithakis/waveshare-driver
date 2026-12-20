/**
 ******************************************************************************
  * @file    srvr.h
  * @author  Waveshare Team
  * @version V1.0.0
  * @date    23-January-2018
  * @brief   ESP8266 WiFi server.
  *          This file provides firmware functions:
  *           + Sending web page of the tool to a client's browser
  *           + Uploading images from client part by part
  *
  ******************************************************************************
  */

/* Includes ------------------------------------------------------------------*/
//#include <ESP8266WiFi.h>// ESP8266 and WiFi classes
#include <WiFi.h>
#include <WiFiManager.h>
#include <esp_system.h>
#include <strings.h>
#include "ping/ping_sock.h"

#include "buff.h" // POST request data accumulator
#include "epd.h"  // e-Paper driver

#include "scripts.h" // JavaScript code
#include "css.h"     // Cascading Style Sheets
#include "html.h"    // HTML page of the tool

/* Server and IP address ------------------------------------------------------*/
WiFiManager wifiManager;
WiFiServer server(80); // Wifi server exemplar using port 80
IPAddress myIP;        // IP address in your local wifi net

/* The 'index' page flag ------------------------------------------------------*/
bool isIndexPage = true; // true : GET  request, client needs 'index' page;
// false: POST request, server sends empty page.

// A raw frame owns the panel until a browser EPD command starts a new upload.
bool frameDisplayActive = false;
// Browser uploads own the panel from EPD init until SHOW or inactivity timeout.
bool browserUploadActive = false;
unsigned long browserUploadLastActivityAt = 0;

/* WiFi recovery ---------------------------------------------------------------*/
const unsigned long WIFI_RETRY_INTERVAL_MS = 30000UL;
const unsigned long WIFI_RESTART_TIMEOUT_MS = 300000UL;
const unsigned long WIFI_SIGNAL_LOG_INTERVAL_MS = 30000UL;
const unsigned long WIFI_CONFIG_PORTAL_TIMEOUT_SECONDS = 120UL;

bool wifiOutageActive = false;
unsigned long wifiOutageStartedAt = 0;
unsigned long wifiLastRetryAt = 0;
unsigned long wifiLastSignalLogAt = 0;

/* Frame upload ---------------------------------------------------------------*/
// The 7.5 inch three-colour panel is 640x384, two 4-bit pixels per controller byte.
const size_t FRAME_BYTE_COUNT = 640 * 384 / 2;
const int FRAME_DISPLAY_INDEX = 20;
const unsigned long FRAME_STALL_TIMEOUT_MS = 5000UL;
const size_t FRAME_READ_BLOCK_SIZE = 512;
const size_t FRAME_MAX_HEADER_LINES = 32;
const unsigned long BROWSER_UPLOAD_INACTIVITY_TIMEOUT_MS = 30000UL;

/* Gateway ping monitoring -----------------------------------------------------*/
const unsigned long GATEWAY_PING_INTERVAL_MS = 60000UL;
const uint32_t GATEWAY_PING_TIMEOUT_MS = 1000UL;
const uint8_t GATEWAY_RECONNECT_MISSES = 3;
const uint8_t GATEWAY_RESTART_MISSES = 5;

portMUX_TYPE gatewayPingMux = portMUX_INITIALIZER_UNLOCKED;
esp_ping_handle_t gatewayPingHandle = NULL;
IPAddress gatewayPingTarget;
unsigned long gatewayPingLastStartedAt = 0;
bool gatewayPingDone = false;
uint32_t gatewayPingRequests = 0;
uint32_t gatewayPingReplies = 0;
uint32_t gatewayPingLastReplyMs = 0;
uint32_t wifiEventGeneration = 0;
uint32_t gatewayPingGenerationAtStart = 0;
uint8_t gatewayMissedReplies = 0;

void Wifi__onEvent(arduino_event_id_t event) {
    (void)event;
    portENTER_CRITICAL(&gatewayPingMux);
    wifiEventGeneration++;
    portEXIT_CRITICAL(&gatewayPingMux);
}

/* Server initialization -------------------------------------------------------*/
void Srvr__setup() {
    // WiFiManager needs an initialised station to read stored credentials.
    WiFi.mode(WIFI_STA);
    // The ESP32 core defaults to modem sleep; disable it before any station
    // connection path so every association uses WIFI_PS_NONE.
    WiFi.setSleep(false);
    // Mark in-flight gateway probes interrupted by station disconnect or IP loss.
    WiFi.onEvent(Wifi__onEvent, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.onEvent(Wifi__onEvent, ARDUINO_EVENT_WIFI_STA_LOST_IP);
    bool hasSavedCredentials = wifiManager.getWiFiIsSaved();

    // The outage recovery uses ESP.restart(), which reports ESP_RST_SW. Skip the
    // blocking setup portal on that path so recovery is not delayed, while cold
    // boots and first-time provisioning still use autoConnect.
    bool recoveryRestart = esp_reset_reason() == ESP_RST_SW;

    if (recoveryRestart && hasSavedCredentials) {
        Serial.println("Recovery restart, reconnecting to saved network");
        WiFi.begin();
    } else {
        // Keep the setup portal reachable for changing credentials, but bound it
        // (including web client timer resets) when credentials already exist so
        // an outage boot cannot trap the device there indefinitely.
        if (hasSavedCredentials) {
            wifiManager.setConfigPortalTimeout(WIFI_CONFIG_PORTAL_TIMEOUT_SECONDS);
            wifiManager.setWebPortalClientCheck(false);
        }

        bool connected = wifiManager.autoConnect("Waveshare");
        if (!connected) {
            if (!hasSavedCredentials) {
                Serial.println("Failed to connect");
                ESP.restart();
            }
            Serial.println("WiFi setup portal timed out, retrying saved network");
            WiFi.mode(WIFI_STA);
            WiFi.begin();
        }
    }
    WiFi.setAutoReconnect(false);

    bool wifiConnected = WiFi.isConnected();
    Serial.println("");
    if (wifiConnected) {
        Serial.println("WiFi connected");
    } else {
        wifiOutageActive = true;
        wifiOutageStartedAt = millis();
        wifiLastRetryAt = wifiOutageStartedAt;
    }

    // Start the server
    server.begin();
    Serial.println("Server started");

    // Show obtained IP address in local Wifi net
    myIP = WiFi.localIP();
    if (wifiConnected) {
        Serial.println(myIP);
    }
}

/* WiFi connection recovery ----------------------------------------------------*/
void Wifi__loop() {
    unsigned long now = millis();

    if (WiFi.isConnected()) {
        if (wifiOutageActive) {
            wifiOutageActive = false;
            myIP = WiFi.localIP();
            Serial.print("WiFi connection recovered, IP: ");
            Serial.println(myIP);
        }
        if ((now - wifiLastSignalLogAt) >= WIFI_SIGNAL_LOG_INTERVAL_MS) {
            wifiLastSignalLogAt = now;
            int rssi = WiFi.RSSI();
            if (rssi != 0) {
                Serial.printf("WiFi signal: %d dBm\n", rssi);
            }
        }
        return;
    }

    if (!wifiOutageActive) {
        wifiOutageActive = true;
        wifiOutageStartedAt = now;
        wifiLastRetryAt = now;
        Serial.println("WiFi connection lost");
        return;
    }

    // Unsigned subtraction keeps these comparisons correct when millis() wraps.
    if ((now - wifiOutageStartedAt) >= WIFI_RESTART_TIMEOUT_MS) {
        Serial.println("WiFi offline for five minutes, restarting");
        Serial.flush();
        ESP.restart();
    }

    if ((now - wifiLastRetryAt) >= WIFI_RETRY_INTERVAL_MS) {
        wifiLastRetryAt = now;
        Serial.println("Retrying WiFi connection");
        WiFi.reconnect();
    }
}

/* Gateway ping monitoring -----------------------------------------------------*/
void GatewayPing__onSuccess(esp_ping_handle_t handle, void *args) {
    uint32_t elapsedMs = 0;
    esp_ping_get_profile(handle, ESP_PING_PROF_TIMEGAP, &elapsedMs, sizeof(elapsedMs));
    portENTER_CRITICAL(&gatewayPingMux);
    gatewayPingLastReplyMs = elapsedMs;
    portEXIT_CRITICAL(&gatewayPingMux);
}

void GatewayPing__onEnd(esp_ping_handle_t handle, void *args) {
    uint32_t requests = 0;
    uint32_t replies = 0;
    esp_ping_get_profile(handle, ESP_PING_PROF_REQUEST, &requests, sizeof(requests));
    esp_ping_get_profile(handle, ESP_PING_PROF_REPLY, &replies, sizeof(replies));
    portENTER_CRITICAL(&gatewayPingMux);
    gatewayPingRequests = requests;
    gatewayPingReplies = replies;
    gatewayPingDone = true;
    portEXIT_CRITICAL(&gatewayPingMux);
}

void GatewayPing__loop() {
    unsigned long now = millis();

    if (gatewayPingHandle != NULL) {
        bool done;
        uint32_t requests;
        uint32_t replies;
        uint32_t replyMs;
        uint32_t generationNow;
        portENTER_CRITICAL(&gatewayPingMux);
        done = gatewayPingDone;
        requests = gatewayPingRequests;
        replies = gatewayPingReplies;
        replyMs = gatewayPingLastReplyMs;
        generationNow = wifiEventGeneration;
        portEXIT_CRITICAL(&gatewayPingMux);
        if (!done) {
            return;
        }
        bool connectedNow = WiFi.isConnected();

        esp_ping_delete_session(gatewayPingHandle);
        gatewayPingHandle = NULL;

        if (generationNow != gatewayPingGenerationAtStart || !connectedNow) {
            Serial.printf("Gateway ping %s: skipped (WiFi interrupted)\n",
                          gatewayPingTarget.toString().c_str());
        } else if (replies > 0) {
            Serial.printf("Gateway ping %s: %u/%u replies, last %u ms\n",
                          gatewayPingTarget.toString().c_str(),
                          (unsigned)replies, (unsigned)requests, (unsigned)replyMs);
            gatewayMissedReplies = 0;
        } else {
            Serial.printf("Gateway ping %s: 0/%u replies (timeout)\n",
                          gatewayPingTarget.toString().c_str(), (unsigned)requests);
            if (requests > 0) {
                gatewayMissedReplies++;
                Serial.printf("Gateway missed reply: %u/%u\n",
                              (unsigned)gatewayMissedReplies,
                              (unsigned)GATEWAY_RESTART_MISSES);
                if (gatewayMissedReplies >= GATEWAY_RESTART_MISSES) {
                    Serial.println("Gateway unreachable for five checks, restarting");
                    Serial.flush();
                    ESP.restart();
                } else if (gatewayMissedReplies == GATEWAY_RECONNECT_MISSES) {
                    Serial.println("Gateway unreachable for three checks, reconnecting WiFi");
                    WiFi.reconnect();
                }
            }
        }
        return;
    }

    if (!WiFi.isConnected()) {
        return;
    }

    if ((now - gatewayPingLastStartedAt) < GATEWAY_PING_INTERVAL_MS) {
        return;
    }
    gatewayPingLastStartedAt = now;

    IPAddress gateway = WiFi.gatewayIP();
    if ((uint32_t)gateway == 0) {
        Serial.println("Gateway unavailable, skipping ping");
        return;
    }

    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    config.count = 1;
    config.timeout_ms = GATEWAY_PING_TIMEOUT_MS;
    config.target_addr.type = IPADDR_TYPE_V4;
    config.target_addr.u_addr.ip4.addr = (uint32_t)gateway;

    esp_ping_callbacks_t callbacks = {};
    callbacks.on_ping_success = GatewayPing__onSuccess;
    callbacks.on_ping_end = GatewayPing__onEnd;

    portENTER_CRITICAL(&gatewayPingMux);
    gatewayPingDone = false;
    gatewayPingRequests = 0;
    gatewayPingReplies = 0;
    gatewayPingLastReplyMs = 0;
    gatewayPingGenerationAtStart = wifiEventGeneration;
    portEXIT_CRITICAL(&gatewayPingMux);

    if (!WiFi.isConnected()) {
        return;
    }

    esp_ping_handle_t handle = NULL;
    esp_err_t err = esp_ping_new_session(&config, &callbacks, &handle);
    if (err != ESP_OK) {
        Serial.printf("Gateway ping session failed: %d\n", (int)err);
        return;
    }

    gatewayPingTarget = gateway;
    gatewayPingHandle = handle;
    err = esp_ping_start(handle);
    if (err != ESP_OK) {
        Serial.printf("Gateway ping start failed: %d\n", (int)err);
        esp_ping_delete_session(handle);
        gatewayPingHandle = NULL;
    }
}

/* Sending a script to the client's browser ------------------------------------*/
bool Srvr__file(WiFiClient client, int fileIndex, char *fileName) {
    // Print log message: sending of script file
    Serial.print(fileName);

    // Sent to the 'client' the header describing the type of data.
    client.print(fileIndex == 0
                 ? "HTTP/1.1 200 OK\r\nContent-Type: text/css\r\n\r\n"
                 : "HTTP/1.1 200 OK\r\nContent-Type: text/javascript\r\n\r\n");

    // Choose the index of script
    // (ESP8266 can't to send all of code by one file
    // and needs split it on a few parts)
    switch (fileIndex) {
    case 0:
        sendCSS(client);
        break;
    case 1:
        sendJS_A(client);
        break;
    case 2:
        sendJS_B(client);
        break;
    case 3:
        sendJS_C(client);
        break;
    case 4:
        sendJS_D(client);
        break;
    }

    client.print("\r\n");
    delay(1);

    // Print log message: the end of request processing
    Serial.println(">>>");

    return true;
}

bool Srvr__readLine(WiFiClient& client, char* line, size_t capacity, unsigned long stallTimeoutMs) {
    size_t length = 0;
    unsigned long lastByteAt = millis();
    while (true) {
        if (!client.available()) {
            if (!client.connected()) {
                return false;
            }
            if ((millis() - lastByteAt) >= stallTimeoutMs) {
                return false;
            }
            delay(1);
            continue;
        }
        int value = client.read();
        if (value < 0) {
            delay(1);
            continue;
        }
        lastByteAt = millis();
        if (value == '\0') {
            return false;
        }
        if (value == '\n') {
            if ((length > 0) && (line[length - 1] == '\r')) {
                length--;
            }
            line[length] = '\0';
            return true;
        }
        if ((length + 1) >= capacity) {
            return false;
        }
        line[length++] = (char)value;
    }
}

void Srvr__sendFrameResponse(WiFiClient& client, const char* response) {
    client.print(response);
    delay(1);
    client.stop();
}

bool Srvr__isHeaderNameChar(char value) {
    if ((value >= 'a') && (value <= 'z')) {
        return true;
    }
    if ((value >= 'A') && (value <= 'Z')) {
        return true;
    }
    if ((value >= '0') && (value <= '9')) {
        return true;
    }
    switch (value) {
    case '!': case '#': case '$': case '%': case '&': case '\'':
    case '*': case '+': case '-': case '.': case '^': case '_':
    case '`': case '|': case '~':
        return true;
    }
    return false;
}

bool Srvr__browserUploadIsActive(unsigned long now) {
    if (!browserUploadActive) {
        return false;
    }
    if ((now - browserUploadLastActivityAt) >= BROWSER_UPLOAD_INACTIVITY_TIMEOUT_MS) {
        browserUploadActive = false;
        return false;
    }
    return true;
}

void Srvr__markBrowserActivity() {
    if (browserUploadActive) {
        browserUploadLastActivityAt = millis();
    }
}

bool Srvr__readFrameBody(WiFiClient& client, bool writeToPanel, size_t& received) {
    unsigned long lastDataAt = millis();
    received = 0;
    uint8_t block[FRAME_READ_BLOCK_SIZE];

    while (received < FRAME_BYTE_COUNT) {
        if (!client.available()) {
            if (!client.connected()) {
                break;
            }
            if ((millis() - lastDataAt) >= FRAME_STALL_TIMEOUT_MS) {
                break;
            }
            delay(1);
            continue;
        }

        size_t remaining = FRAME_BYTE_COUNT - received;
        size_t toRead = (size_t)client.available();
        if (toRead > remaining) {
            toRead = remaining;
        }
        if (toRead > sizeof(block)) {
            toRead = sizeof(block);
        }
        int count = client.read(block, toRead);
        if (count <= 0) {
            delay(1);
            continue;
        }
        lastDataAt = millis();
        if (writeToPanel) {
            for (int i = 0; i < count; i++) {
                EPD_SendData(block[i]);
            }
        }
        received += (size_t)count;
    }
    return received == FRAME_BYTE_COUNT;
}

/* Streams a full frame into panel RAM, refreshing only after the last byte ---*/
bool Srvr__handleFrame(WiFiClient& client) {
    char line[128];

    // The request handler was entered after matching "POST /frame", so only the
    // HTTP version rests on the request line.
    if (!Srvr__readLine(client, line, sizeof(line), FRAME_STALL_TIMEOUT_MS)
            || ((strcmp(line, " HTTP/1.0") != 0) && (strcmp(line, " HTTP/1.1") != 0))) {
        Srvr__sendFrameResponse(client, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
        return true;
    }

    bool headersComplete = false;
    bool headersValid = true;
    bool contentLengthSeen = false;
    unsigned long contentLength = 0;

    for (size_t headerLine = 0; headerLine <= FRAME_MAX_HEADER_LINES; headerLine++) {
        if (!Srvr__readLine(client, line, sizeof(line), FRAME_STALL_TIMEOUT_MS)) {
            headersValid = false;
            break;
        }
        if (line[0] == '\0') {
            headersComplete = true;
            break;
        }
        if (headerLine == FRAME_MAX_HEADER_LINES) {
            headersValid = false;
            break;
        }

        char* colon = strchr(line, ':');
        if ((colon == NULL) || (colon == line)) {
            headersValid = false;
            break;
        }
        for (char* nameChar = line; nameChar < colon; nameChar++) {
            if (!Srvr__isHeaderNameChar(*nameChar)) {
                headersValid = false;
                break;
            }
        }
        if (!headersValid) {
            break;
        }
        for (char* valueChar = colon + 1; *valueChar != '\0'; valueChar++) {
            unsigned char value = (unsigned char)*valueChar;
            if (((value < 0x20) && (value != '\t')) || (value == 0x7F)) {
                headersValid = false;
                break;
            }
        }
        if (!headersValid) {
            break;
        }

        size_t nameLength = (size_t)(colon - line);
        if ((nameLength == 14) && (strncasecmp(line, "Content-Length", 14) == 0)) {
            if (contentLengthSeen) {
                headersValid = false;
                break;
            }
            const char* value = colon + 1;
            while ((*value == ' ') || (*value == '\t')) {
                value++;
            }
            if ((*value < '0') || (*value > '9')) {
                headersValid = false;
                break;
            }
            char* end = NULL;
            unsigned long parsed = strtoul(value, &end, 10);
            while ((*end == ' ') || (*end == '\t')) {
                end++;
            }
            if (*end != '\0') {
                headersValid = false;
                break;
            }
            contentLengthSeen = true;
            contentLength = parsed;
        } else if ((nameLength == 17) && (strncasecmp(line, "Transfer-Encoding", 17) == 0)) {
            headersValid = false;
            break;
        }
    }

    if (!headersValid || !headersComplete) {
        Srvr__sendFrameResponse(client, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n");
        return true;
    }
    if (!contentLengthSeen) {
        Srvr__sendFrameResponse(client, "HTTP/1.1 411 Length Required\r\nConnection: close\r\n\r\n");
        return true;
    }
    if (contentLength != FRAME_BYTE_COUNT) {
        Srvr__sendFrameResponse(client,
            "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n"
            "Content-Length: 29\r\n\r\nContent-Length must be 122880");
        return true;
    }
    if (Srvr__browserUploadIsActive(millis())) {
        size_t received = 0;
        if (!Srvr__readFrameBody(client, false, received)) {
            Serial.printf("\r\nFrame conflict aborted after %u bytes\n", (unsigned)received);
            Srvr__sendFrameResponse(client, "HTTP/1.1 408 Request Timeout\r\nConnection: close\r\n\r\nFrame transfer incomplete\r\n");
            return true;
        }
        Srvr__sendFrameResponse(client,
            "HTTP/1.1 409 Conflict\r\nContent-Type: text/plain\r\nConnection: close\r\n"
            "Content-Length: 24\r\n\r\nBrowser upload is active");
        return true;
    }

    browserUploadActive = false;
    frameDisplayActive = true;
    EPD_dispIndex = FRAME_DISPLAY_INDEX;
    EPD_dispInit();

    unsigned long transferStartedAt = millis();
    size_t received = 0;
    if (!Srvr__readFrameBody(client, true, received)) {
        Serial.printf("\r\nFrame aborted after %u bytes\n", (unsigned)received);
        Srvr__sendFrameResponse(client, "HTTP/1.1 408 Request Timeout\r\nConnection: close\r\n\r\nFrame transfer incomplete\r\n");
        return true;
    }
    unsigned long transferMs = millis() - transferStartedAt;
    Serial.printf("\r\nFrame transfer: %lu ms (%u bytes)\n",
                  transferMs, (unsigned)FRAME_BYTE_COUNT);

    unsigned long refreshStartedAt = millis();
    EPD_dispMass[EPD_dispIndex].show();
    unsigned long refreshMs = millis() - refreshStartedAt;
    Serial.printf("Frame refresh: %lu ms\n", refreshMs);

    Srvr__sendFrameResponse(client, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: 8\r\n\r\nFRAME_OK");
    return true;
}

/* The server state observation loop -------------------------------------------*/
bool Srvr__loop() {
    // Looking for a client trying to connect to the server
    WiFiClient client = server.available();

    // Exit if there is no any clients
    if (!client) {
        return false;
    }

    // Print log message: the start of request processing
    Serial.print("<<<");

    // Waiting the client is ready to send data
    unsigned long firstByteStartedAt = millis();
    while (!client.available()) {
        if (!client.connected()
                || ((millis() - firstByteStartedAt) >= FRAME_STALL_TIMEOUT_MS)) {
            client.stop();
            return false;
        }
        delay(1);
    }

    // Set buffer's index to zero
    // It means the buffer is empty initially
    Buff__bufInd = 0;

    // While the stream of 'client' has some data do...
    unsigned long lastClientByteAt = millis();
    while (true) {
        if (!client.available()) {
            // Keep waiting when a fragmented request line could still become
            // "POST /frame", so early TCP segments are not mistaken for a
            // complete request.
            bool partialFramePrefix = (Buff__bufInd > 0) && (Buff__bufInd < 11)
                    && (memcmp(Buff__bufArr, "POST /frame", Buff__bufInd) == 0);
            if (!partialFramePrefix || !client.connected()
                    || ((millis() - lastClientByteAt) >= FRAME_STALL_TIMEOUT_MS)) {
                break;
            }
            delay(1);
            continue;
        }
        // Read a character from 'client'
        int q = client.read();
        lastClientByteAt = millis();

        // Save it in the buffer and increment its index
        Buff__bufArr[Buff__bufInd++] = (byte)q;

        // If the carachter means the end of line, then...
        if ((q == 10) || (q == 13)) {
            // Clean the buffer
            Buff__bufInd = 0;
            continue;
        }

        // Requests of files
        if (Buff__bufInd >= 11) {
            if (Buff__signature(Buff__bufInd - 11, "/styles.css")) {
                return Srvr__file(client, 0, "styles.css");
            }

            if (Buff__signature(Buff__bufInd - 11, "/scriptA.js")) {
                return Srvr__file(client, 1, "scriptA.js");
            }

            if (Buff__signature(Buff__bufInd - 11, "/scriptB.js")) {
                return Srvr__file(client, 2, "scriptB.js");
            }

            if (Buff__signature(Buff__bufInd - 11, "/scriptC.js")) {
                return Srvr__file(client, 3, "scriptC.js");
            }

            if (Buff__signature(Buff__bufInd - 11, "/scriptD.js")) {
                return Srvr__file(client, 4, "scriptD.js");
            }
        }

        if ((Buff__bufInd == 11) && (memcmp(Buff__bufArr, "POST /frame", 11) == 0)) {
            return Srvr__handleFrame(client);
        }

        // If the buffer's length is larger, than 4 (length of command's name), then...
        if (Buff__bufInd > 4) {
            // It is probably POST request, no need to send the 'index' page
            isIndexPage = false;

            // e-Paper driver initialization
            if (Buff__signature(Buff__bufInd - 4, "EPD")) {
                Serial.print("\r\nEPD\r\n");
                frameDisplayActive = false;
                browserUploadActive = true;
                browserUploadLastActivityAt = millis();
                // Getting of e-Paper's type
                EPD_dispIndex = (int)Buff__bufArr[Buff__bufInd - 1] - (int)'a';
                if (EPD_dispIndex < 0) {
                    EPD_dispIndex = (int)Buff__bufArr[Buff__bufInd - 1] - (int)'A' + 26;
                }
                // Print log message: initialization of e-Paper (e-Paper's type)
                Serial.printf("EPD %s", EPD_dispMass[EPD_dispIndex].title);

                // Initialization
                EPD_dispInit();
                //client.print("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
                break;
            }

            // Image loading
            if (Buff__signature(Buff__bufInd - 4, "LOAD")) {
                // Print log message: image loading
                Serial.print("LOAD");

                if (!frameDisplayActive) {
                    // Load data into the e-Paper
                    // if there is loading function for current channel (black or red)
                    if (EPD_dispLoad != 0) {
                        EPD_dispLoad();
                    }
                    Srvr__markBrowserActivity();
                }
                //client.print("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
                break;
            }

            // Select the next data channel
            if (Buff__signature(Buff__bufInd - 4, "NEXT")) {
                // Print log message: next data channel
                Serial.print("NEXT");

                if (!frameDisplayActive) {
                    // Instruction code for for writting data into
                    // e-Paper's memory
                    int code = EPD_dispMass[EPD_dispIndex].next;
                    if (EPD_dispIndex == 34) {
                        if (flag == 0) {
                            code = 0x26;
                        } else {
                            code = 0x13;
                        }
                    }

                    // If the instruction code isn't '-1', then...
                    if (code != -1) {
                        // Print log message: instruction code
                        Serial.printf(" %x", code);

                        // Do the selection of the next data channel
                        EPD_SendCommand(code);
                        delay(2);
                    }

                    // Setup the function for loading choosen channel's data
                    EPD_dispLoad = EPD_dispMass[EPD_dispIndex].chRd;
                    Srvr__markBrowserActivity();
                }
                //client.print("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
                break;
            }

            // If the loading is complete, then...
            if (Buff__signature(Buff__bufInd - 4, "SHOW")) {
                if (!frameDisplayActive) {
                    // Show results and Sleep
                    EPD_dispMass[EPD_dispIndex].show();
                    browserUploadActive = false;
                }

                //Print log message: show
                Serial.print("\r\nSHOW");
                //client.print("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");
                break;
            }

            // If the routine reaches this code,
            // it means the there is no known commands,
            // the server has to send the 'index' page
            isIndexPage = true;
        }
    }

    // Clear data stream of the 'client'
    client.flush();

    // Sent to the 'client' the header describing the type of data.
    // In this case 'Content-Type' is 'text/html'
    client.print("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n");

    // Send the 'index' page if it's needed
    if (isIndexPage) {
        sendHtml(client, myIP);
    } else {
        client.print("Ok!");
    }

    client.print("\r\n");
    delay(1);

    // Print log message: the end of request processing
    Serial.println(">>>");
    return true;
}
