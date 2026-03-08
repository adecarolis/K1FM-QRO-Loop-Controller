#include "automation.h"
#include <sys/socket.h>
#include <netdb.h>

bool wfwebActive;
String wfweb_base_url;

unsigned long lastUpdate = 0;
const unsigned long UPDATE_INTERVAL = 300; // 300ms poll interval (was 1000ms with rigctld)

// Simple JSON helper functions to avoid ArduinoJson dependency
float extractJsonFloat(const String& json, const String& key) {
    String searchKey = "\"" + key + "\"";
    int keyPos = json.indexOf(searchKey);
    if (keyPos == -1) return -1;

    int colonPos = json.indexOf(':', keyPos + searchKey.length());
    if (colonPos == -1) return -1;

    int commaPos = json.indexOf(',', colonPos);
    int bracePos = json.indexOf('}', colonPos);
    int endPos = (commaPos != -1 && commaPos < bracePos) ? commaPos : bracePos;
    if (endPos == -1) endPos = json.length();

    String value = json.substring(colonPos + 1, endPos);
    value.trim();
    return value.toFloat();
}

String extractJsonString(const String& json, const String& key) {
    String searchKey = "\"" + key + "\"";
    int keyPos = json.indexOf(searchKey);
    if (keyPos == -1) return "";

    int colonPos = json.indexOf(':', keyPos + searchKey.length());
    if (colonPos == -1) return "";

    int quoteStart = json.indexOf('"', colonPos);
    if (quoteStart == -1) return "";

    int quoteEnd = json.indexOf('"', quoteStart + 1);
    if (quoteEnd == -1) return "";

    return json.substring(quoteStart + 1, quoteEnd);
}

bool extractJsonBool(const String& json, const String& key) {
    String searchKey = "\"" + key + "\"";
    int keyPos = json.indexOf(searchKey);
    if (keyPos == -1) return false;

    int colonPos = json.indexOf(':', keyPos + searchKey.length());
    if (colonPos == -1) return false;

    int commaPos = json.indexOf(',', colonPos);
    int bracePos = json.indexOf('}', colonPos);
    int endPos = (commaPos != -1 && commaPos < bracePos) ? commaPos : bracePos;
    if (endPos == -1) endPos = json.length();

    String value = json.substring(colonPos + 1, endPos);
    value.trim();
    value.toLowerCase();
    return value == "true";
}

// Cached DNS resolution — gethostbyname is slow, only resolve when host changes
static uint32_t cachedServerIp = 0;
static String   cachedHost = "";

bool httpPutJson(const String& fullUrl, const String& jsonPayload) {
    // Parse URL
    String url = fullUrl;
    int port = 80;
    int protocolEnd = url.indexOf("://");
    if (protocolEnd > 0) {
        if (url.substring(0, protocolEnd) == "https") port = 443;
        url = url.substring(protocolEnd + 3);
    }
    int pathStart = url.indexOf('/');
    String host = (pathStart > 0) ? url.substring(0, pathStart) : url;
    String path = (pathStart > 0) ? url.substring(pathStart) : "/";
    int portSep = host.indexOf(':');
    if (portSep > 0) {
        port = host.substring(portSep + 1).toInt();
        host = host.substring(0, portSep);
    }

    #ifdef DEBUG
    unsigned long t0 = millis();
    #endif

    // Resolve hostname once and cache the result
    if (host != cachedHost || cachedServerIp == 0) {
        struct hostent *he = gethostbyname(host.c_str());
        if (!he || !he->h_addr_list[0]) {
            Serial.println("DNS failed for: " + host);
            return false;
        }
        memcpy(&cachedServerIp, he->h_addr_list[0], sizeof(cachedServerIp));
        cachedHost = host;
    }

    // Open raw socket
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) return false;

    struct sockaddr_in serverAddr;
    memset(&serverAddr, 0, sizeof(serverAddr));
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port   = htons(port);
    serverAddr.sin_addr.s_addr = cachedServerIp;

    if (connect(sock, (struct sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
        close(sock);
        return false;
    }

    #ifdef DEBUG
    Serial.println("[T] TCP connect: " + String(millis() - t0) + "ms");
    unsigned long t1 = millis();
    #endif

    // Send headers+body in one write so they arrive in a single TCP segment
    String request = String("PUT ") + path + " HTTP/1.0\r\n" +
        "Host: " + host + "\r\n" +
        "Content-Type: application/json\r\n" +
        "Content-Length: " + String(jsonPayload.length()) + "\r\n" +
        "Connection: close\r\n" +
        "\r\n" +
        jsonPayload;
    send(sock, request.c_str(), request.length(), 0);

    // Wait for response (5 s timeout via select)
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(sock, &readfds);
    struct timeval tv = {5, 0};
    if (select(sock + 1, &readfds, nullptr, nullptr, &tv) <= 0) {
        close(sock);
        return false;
    }

    #ifdef DEBUG
    Serial.println("[T] send+wait: " + String(millis() - t1) + "ms");
    #endif

    // Read enough bytes to extract the HTTP status code
    char buf[64];
    int n = recv(sock, buf, sizeof(buf) - 1, 0);
    int httpCode = 0;
    if (n > 0) {
        buf[n] = '\0';
        const char *sp = strchr(buf, ' ');
        if (sp) httpCode = atoi(sp + 1);
    }

    // RST close: sends TCP RST, returns instantly — no TIME_WAIT
    struct linger sl = {1, 0};
    setsockopt(sock, SOL_SOCKET, SO_LINGER, &sl, sizeof(sl));
    close(sock);

    #ifdef DEBUG
    Serial.println("HTTP code: " + String(httpCode));
    Serial.println("[T] PUT total: " + String(millis() - t0) + "ms");
    #endif

    return (httpCode == 202);
}

bool isRadioConnected() {
    HTTPClient http;
    String url = wfweb_base_url + "/info";
    http.begin(url);
    http.setTimeout(2000);
    int httpCode = http.GET();

    if (httpCode == 200) {
        String payload = http.getString();
        http.end();
        // Check if "connected":true in response
        return extractJsonBool(payload, "connected");
    }
    http.end();
    return false;
}

void setupAutomation() {
    #ifdef DEBUG
    Serial.println("Initializing automation...");
    #endif

    preferences.begin("wifi", true);
    wfweb_base_url = preferences.getString(WFWEB_URL_KEY, "http://radio.k1fm.us:8081/api/v1/radio");
    wfwebActive = preferences.getBool(RIGCTLD_ACTIVE_KEY, false);

    #ifdef DEBUG
    Serial.print("Loaded wfweb_base_url: ");
    Serial.println(wfweb_base_url);
    Serial.print("wfwebActive: ");
    Serial.println(wfwebActive ? "true" : "false");
    if (isRadioConnected()) {
        Serial.println("Radio is connected to wfview");
    } else {
        Serial.println("WARNING: Radio is NOT connected to wfview");
    }
    #endif
}

void automation_loop() {
    unsigned long currentTime = millis();
    // while wfwebActive is set we check the current frequency every 300ms
    if (currentTime - lastUpdate > UPDATE_INTERVAL
        && wfwebActive
        && stepper.distanceToGo() == 0
        && !settingFrequency
        && !settingEndstop
        && !adjusting) {
        lastUpdate = currentTime;

        u_int32_t frequency = getFrequencyByWfweb();

        if (currentFrequency != frequency && frequency != 0) {
            // if the frequency changed, we update currentFrequency
            Serial.println("\nautomation_loop()");
            #ifdef DEBUG
            Serial.println("new frequency (wfweb):" + String(frequency));
            #endif
            currentFrequency = frequency;
            printFrequency();

            // if automaticMemorySelection is also set
            // we call selectMemoryByFrequency
            if (automaticMemorySelection) {
                #ifdef DEBUG
                Serial.println("wfweb Frequency: " + String(currentFrequency));
                Serial.println("setting memory automatically");
                #endif
                selectMemoryByFrequency(currentFrequency);
            }
        }
    }
}

u_int32_t getFrequencyByWfweb() {
    #ifdef DEBUG
    Serial.println("\ngetFrequencyByWfweb()");
    #endif

    HTTPClient http;
    String url = wfweb_base_url + "/frequency";
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        http.end();
        return 0;
    }

    String payload = http.getString();
    http.end();

    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    u_int32_t hz = (u_int32_t)extractJsonFloat(payload, "hz");
    return hz / 1000; // Convert Hz to kHz
}

bool setFrequencyByWfweb(uint32_t frequency) {
    #ifdef DEBUG
    Serial.println("\nsetFrequencyByWfweb()");
    #endif

    String url = wfweb_base_url + "/frequency";
    String jsonPayload = "{\"hz\":" + String(frequency * 1000) + "}";

    #ifdef DEBUG
    Serial.println("PUT " + url);
    Serial.println("Payload: " + jsonPayload);
    #endif

    return httpPutJson(url, jsonPayload);
}

float getSWRByWfweb() {
    #ifdef DEBUG
    Serial.println("\ngetSWRByWfweb()");
    unsigned long t0 = millis();
    #endif

    HTTPClient http;
    String url = wfweb_base_url + "/meters";
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        http.end();
        return -1;
    }

    String payload = http.getString();
    http.end();

    #ifdef DEBUG
    Serial.println("Response: " + payload);
    Serial.println("[T] GET /meters: " + String(millis() - t0) + "ms");
    #endif

    return extractJsonFloat(payload, "swrMeter");
}

bool getModeByWfweb(String &mode, u_int16_t &filter) {
    #ifdef DEBUG
    Serial.println("\ngetModeByWfweb()");
    #endif

    HTTPClient http;
    String url = wfweb_base_url + "/mode";
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        http.end();
        return false;
    }

    String payload = http.getString();
    http.end();

    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    mode = extractJsonString(payload, "mode");
    filter = (u_int16_t)extractJsonFloat(payload, "filter");

    return !mode.isEmpty();
}

bool setModeByWfweb(String mode, u_int16_t filter) {
    #ifdef DEBUG
    Serial.println("\nsetModeByWfweb()");
    #endif

    String url = wfweb_base_url + "/mode";

    // Build JSON payload - filter is optional per API docs
    String jsonPayload;
    if (filter > 0) {
        jsonPayload = "{\"mode\":\"" + mode + "\",\"filter\":" + String(filter) + "}";
    } else {
        jsonPayload = "{\"mode\":\"" + mode + "\"}";
    }

    #ifdef DEBUG
    Serial.println("Payload: " + jsonPayload);
    #endif

    return httpPutJson(url, jsonPayload);
}

bool setTransmitByWfweb(bool transmit) {
    #ifdef DEBUG
    Serial.println("\nsetTransmitByWfweb()");
    #endif

    String url = wfweb_base_url + "/ptt";
    String jsonPayload = transmit ? "{\"transmitting\":true}" : "{\"transmitting\":false}";

    #ifdef DEBUG
    Serial.println("PUT " + url);
    Serial.println("Payload: " + jsonPayload);
    #endif

    return httpPutJson(url, jsonPayload);
}

bool getTransmitByWfweb() {
    #ifdef DEBUG
    Serial.println("\ngetTransmitByWfweb()");
    #endif

    HTTPClient http;
    String url = wfweb_base_url + "/ptt";
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        http.end();
        return false;
    }

    String payload = http.getString();
    http.end();

    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    return extractJsonBool(payload, "transmitting");
}

bool setPowerByWfweb(float power) {
    #ifdef DEBUG
    Serial.println("\nsetPowerByWfweb()");
    #endif

    // Convert 0.0-1.0 to 0-255 range
    int rfPower = (int)(power * 255.0);
    if (rfPower < 0) rfPower = 0;
    if (rfPower > 255) rfPower = 255;

    String url = wfweb_base_url + "/gains";
    String jsonPayload = "{\"rfPower\":" + String(rfPower) + "}";

    #ifdef DEBUG
    Serial.println("PUT " + url);
    Serial.println("Payload: " + jsonPayload);
    #endif

    return httpPutJson(url, jsonPayload);
}

float getPowerByWfweb() {
    #ifdef DEBUG
    Serial.println("\ngetPowerByWfweb()");
    #endif

    HTTPClient http;
    String url = wfweb_base_url + "/gains";
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        http.end();
        return -1;
    }

    String payload = http.getString();
    http.end();

    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    float rfPower = extractJsonFloat(payload, "rfPower");
    return rfPower / 255.0; // Convert 0-255 to 0.0-1.0
}

float transmitAndReturnSWRByWfweb() {
    #ifdef DEBUG
    Serial.println("\ntransmitAndReturnSWRByWfweb()");
    #endif

    #ifdef EMULATOR
    float SWR = 2.7;
    static int16_t startSteps = 0;
    int deltaSteps = stepper.currentPosition() - startSteps;
    if (startSteps == 0) {
        startSteps = stepper.currentPosition();
        return SWR;
    }
    float swrValues[] = { 5.0, 3.5, 3.0, 2.2, 1.7, 1.3, 1.1, 1.3, 2.9, 3.0, 3.4, 3.9, 5.0 };
    int swrValuesCount = sizeof(swrValues) / sizeof(swrValues)[0];
    int swrIndex = (abs(deltaSteps) - 1) / 5 + random(0, swrValuesCount - 1);
    if (swrIndex >= swrValuesCount) {
        swrIndex = swrValuesCount - 1;
    }
    SWR = swrValues[swrIndex];
    return SWR;
    #endif

    #ifdef DEBUG
    unsigned long tTx = millis();
    #endif

    // PTT on — wfweb queues commands asynchronously (202 Accepted)
    setTransmitByWfweb(true);
    #ifdef DEBUG
    Serial.println("[T] PTT on: " + String(millis() - tTx) + "ms");
    unsigned long tDelay = millis();
    #endif

    // Wait for radio to key up and SWR to stabilize before reading
    delay(200);
    #ifdef DEBUG
    Serial.println("[T] key-up delay: " + String(millis() - tDelay) + "ms");
    unsigned long tSwr = millis();
    #endif

    float SWR = getSWRByWfweb();
    // SWR == 1.0 exactly is wfview's uninitialized sentinel value — the radio
    // hasn't finished keying up yet. Retry a couple of times with a short delay.
    for (int retry = 0; retry < 3 && SWR == 1.0f; retry++) {
        delay(75);
        SWR = getSWRByWfweb();
    }
    #ifdef DEBUG
    Serial.println("[T] getSWR: " + String(millis() - tSwr) + "ms");
    unsigned long tPttOff = millis();
    #endif

    // PTT off — fire and forget, API is async
    setTransmitByWfweb(false);
    #ifdef DEBUG
    Serial.println("[T] PTT off: " + String(millis() - tPttOff) + "ms");
    Serial.println("[T] transmitAndReturnSWR total: " + String(millis() - tTx) + "ms");
    #endif

    return SWR;
}

float findMinimumSWRByWfweb(bool measureOnly) {
    #ifdef DEBUG
    unsigned long tTotal = millis();
    unsigned long tSetup = millis();
    #endif

    int step = 5;
    int bestStep = stepper.currentPosition();

    // Get current mode, filter, and rfPower in a single HTTP call.
    // Also confirms the radio is reachable (503 if not connected).
    String savedMode = "";
    u_int16_t savedFilter = 1;
    float savedPower = -1;

    {
        HTTPClient http;
        http.begin(wfweb_base_url + "/status");
        http.setTimeout(2000);
        #ifdef DEBUG
        unsigned long tStatus = millis();
        #endif
        int httpCode = http.GET();
        if (httpCode == 200) {
            String payload = http.getString();
            savedMode   = extractJsonString(payload, "mode");
            savedFilter = (u_int16_t)extractJsonFloat(payload, "filter");
            savedPower  = extractJsonFloat(payload, "rfPower") / 255.0f;
        }
        http.end();
        #ifdef DEBUG
        Serial.println("[T] GET /status: " + String(millis() - tStatus) + "ms");
        #endif
    }

    if (savedMode.isEmpty() || savedPower < 0) {
        #ifdef DEBUG
        Serial.println("ERROR: Radio not reachable or not connected");
        #endif
        return 0;
    }

    #ifdef DEBUG
    Serial.println("Saved mode: " + savedMode + " filter: " + String(savedFilter) + " power: " + String(savedPower));
    #endif

    // Switch to FM at low power for tuning
    setModeByWfweb("FM", 1);
    setPowerByWfweb(0.1);
    #ifdef DEBUG
    Serial.println("[T] setup (status+setMode+setPower): " + String(millis() - tSetup) + "ms");
    #endif

    float minSWR = transmitAndReturnSWRByWfweb();
    #ifdef DEBUG
    Serial.println("\nfindMinimumSWRByWfweb()");
    Serial.print("Initial SWR: ");
    Serial.println(minSWR);
    Serial.print("Initial Position: ");
    Serial.println(stepper.currentPosition());
    #endif

    float currentSWR = minSWR;

    int direction = 1;
    int attempt = 0;

    while (minSWR > 1.2 && attempt < 10 && measureOnly == false) {
        #ifdef DEBUG
        unsigned long tStep = millis();
        unsigned long tMove = millis();
        #endif
        stepper_keep_enabled();
        // Reset AccelStepper internal state so each move starts from rest.
        // Without this, _n is non-zero after a completed move and a direction
        // reversal causes AccelStepper to spend ~1020ms "unwinding" the
        // previous ramp before it can move the other way.
        stepper.setCurrentPosition(stepper.currentPosition());
        stepper.move(direction * step);
        stepper.runToPosition();
        #ifdef DEBUG
        Serial.println("[T] stepper move: " + String(millis() - tMove) + "ms");
        #endif
        currentSWR = transmitAndReturnSWRByWfweb();

        // if we moved in the positive direction and the SWR is worse than
        // the minimum so far then we need to move in the negative direction
        // otherwise we move in the positive direction
        if (attempt == 0) {
            if (currentSWR > minSWR) {
                direction = -direction;
            }
            minSWR = currentSWR;
            bestStep = stepper.currentPosition();
        } else if (attempt > 0 and step == 5) {
            if (currentSWR < minSWR) {
                minSWR = currentSWR;
                bestStep = stepper.currentPosition();
            } else {
                direction = -direction;
                step = 1;
            }
        } else if (attempt > 0 and step == 1) {
            if (currentSWR < minSWR) {
                minSWR = currentSWR;
                bestStep = stepper.currentPosition();
            } else {
                stepper_keep_enabled();
                stepper.moveTo(bestStep);
                stepper.setSpeed(100);
                stepper.runToPosition();
                r.resetPosition(bestStep);
                break;
            }
        }

        #ifdef DEBUG
        Serial.print("Attempt: ");
        Serial.print(attempt);
        Serial.print(" Steps: ");
        Serial.print(stepper.currentPosition());
        Serial.print(" SWR: ");
        Serial.println(currentSWR);
        Serial.println("[T] step total: " + String(millis() - tStep) + "ms");
        #endif

        attempt++;
    }
    #ifdef DEBUG
    Serial.print("\nSolution: ");
    Serial.print(stepper.currentPosition());
    Serial.print(" Attempt: ");
    Serial.print(attempt);
    Serial.print(" SWR: ");
    Serial.println(minSWR);
    #endif

    // Restore the radio settings
    #ifdef DEBUG
    unsigned long tRestore = millis();
    #endif
    setModeByWfweb(savedMode, savedFilter);
    setPowerByWfweb(savedPower);
    #ifdef DEBUG
    Serial.println("[T] restore: " + String(millis() - tRestore) + "ms");
    Serial.println("[T] findMinimumSWR total: " + String(millis() - tTotal) + "ms");
    #endif

    return minSWR;
}
