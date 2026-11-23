#include "automation.h"
#include <sys/socket.h>
#include <netdb.h>

bool wfwebActive;
String wfweb_base_url;

unsigned long lastUpdate = 0;
const unsigned long UPDATE_INTERVAL = 300; // 300ms poll interval (was 1000ms with rigctld)

// Frequency of the last automatic motor move (exact memory or interpolation).
// Used to enforce a minimum frequency delta before triggering another
// interpolated move, preventing the stepper from chasing every small VFO step.
static uint32_t lastAutoMovedFrequency = 0;

// Minimum frequency change required to trigger an interpolated auto-position.
// Exact memory matches are not subject to this guard — they always move.
static const uint32_t AUTO_INTERPOLATE_MIN_DELTA_KHZ = 50;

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
    // Seed from the last known frequency so the 50 kHz guard is meaningful
    // from the very first frequency change after power-on.
    lastAutoMovedFrequency = currentFrequency;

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
            currentFrequency = frequency;
            printFrequency();
            Serial.println("\nautomation_loop()");
            #ifdef DEBUG
            Serial.println("new frequency (wfweb): " + String(frequency));
            #endif

            if (automaticMemorySelection) {
                // ── Exact memory match: always move, no hysteresis guard ──────
                bool matched = selectMemoryByFrequency(currentFrequency);

                if (!matched) {
                    // ── No exact memory: try interpolation from bracketing ─────
                    // Only move if the new frequency is far enough from the last
                    // automatic move.  This prevents the stepper from chasing
                    // every small VFO step while the operator scans the band.
                    uint32_t delta = (currentFrequency > lastAutoMovedFrequency)
                                     ? currentFrequency - lastAutoMovedFrequency
                                     : lastAutoMovedFrequency - currentFrequency;

                    if (delta > AUTO_INTERPOLATE_MIN_DELTA_KHZ) {
                        long interpolated = interpolatePositionByFrequency(currentFrequency, 1000);
                        if (interpolated >= 0) {
                            #ifdef DEBUG
                            Serial.println("[auto] interpolated pos=" + String(interpolated)
                                         + " for " + String(currentFrequency) + " kHz"
                                         + " (delta=" + String(delta) + " kHz)");
                            #endif
                            stepper_keep_enabled();
                            stepper_programmed_steps = interpolated;
                            stepper.moveTo(stepper_programmed_steps);
                            lastAutoMovedFrequency = currentFrequency;
                        }
                    } else {
                        #ifdef DEBUG
                        Serial.println("[auto] skipping interpolation — delta " + String(delta)
                                     + " kHz < " + String(AUTO_INTERPOLATE_MIN_DELTA_KHZ) + " kHz");
                        #endif
                    }
                } else {
                    // Exact match moved the motor — update the hysteresis reference
                    lastAutoMovedFrequency = currentFrequency;
                }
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

// ─────────────────────────────────────────────────────────────────────────────
// Tuning algorithm constants
// ─────────────────────────────────────────────────────────────────────────────

// Step sizes for the three search phases.
// Coarse: gets us into the right neighbourhood quickly even when starting far
//         from the minimum (e.g. daily weather drift on magnetic loops).
// Medium: narrows in once the basin has been found.
// Fine:   single-step precision for the final lock-in.
static const int      TUNE_COARSE_STEP      = 50;
static const int      TUNE_MEDIUM_STEP      = 10;
static const int      TUNE_FINE_STEP        =  1;

// Maximum RF probes per phase (each probe ≈ 500 ms of transmit + HTTP time).
// 20 probes × 3 phases = 60 probes worst-case ≈ 30 s.
static const int      TUNE_MAX_PROBES       = 20;

// SWR below this value is considered "good enough" — stop early.
static const float    TUNE_TARGET_SWR       = 1.2f;

// When pre-positioning before a tune, jump to the nearest saved memory only
// if its frequency is within this window.  50 kHz keeps us within the same
// band segment; going wider risks jumping to a memory from a completely
// different band whose position would be far from optimal.
static const uint32_t TUNE_MEMORY_DELTA_KHZ = 50;


// ─────────────────────────────────────────────────────────────────────────────
// tuneMoveToPosition()
//
// Move the stepper to an absolute position, resetting AccelStepper's internal
// ramp state first.  Without the setCurrentPosition() call, a direction
// reversal causes AccelStepper to spend ~1020 ms "unwinding" the previous
// acceleration ramp before it can actually move the other way.
// ─────────────────────────────────────────────────────────────────────────────
static void tuneMoveToPosition(long pos) {
    stepper_keep_enabled();
    stepper.setCurrentPosition(stepper.currentPosition()); // reset _n, _speed, _stepInterval
    stepper.moveTo(pos);
    stepper.runToPosition();
}


// ─────────────────────────────────────────────────────────────────────────────
// hillClimbPhase()
//
// One phase of the adaptive hill-climb.  Operates at a fixed step size and
// updates minSWR / bestPos in-place so progress carries across phases.
//
// Strategy
// --------
//   1. Probe both directions (+ then -) from the current best position to
//      determine which way SWR improves.  If neither helps, the minimum is
//      already bracketed within ±stepSize — return immediately so the next
//      (finer) phase can refine without wasting probes.
//
//   2. Once a direction is found, keep moving that way.  After the first probe
//      that does not improve SWR, reverse direction once (we may have
//      overshot).  After a second consecutive non-improvement, the minimum is
//      bracketed — stop and return to bestPos.
//
// Returns false only on a radio communication error (SWR < 0).
// ─────────────────────────────────────────────────────────────────────────────
static bool hillClimbPhase(int stepSize, int maxProbes, float &minSWR, long &bestPos) {
    long startPos  = bestPos;
    int  direction = 0;   // determined by the two-probe bracket below
    int  probesUsed = 0;

    // ── Step 1: two-probe direction finder ────────────────────────────────────
    // Probe A: positive direction
    long posA = constrain(startPos + stepSize, 0L, (long)stepper_endstop_steps);
    if (posA != startPos) {
        tuneMoveToPosition(posA);
        probesUsed++;
        float swrA = transmitAndReturnSWRByWfweb();
        if (swrA < 0) return false;  // radio unreachable
        #ifdef DEBUG
        Serial.println("[tune] step=" + String(stepSize)
                     + " probe+ pos=" + String(posA) + " swr=" + String(swrA, 2));
        #endif
        if (swrA < minSWR) {
            minSWR    = swrA;
            bestPos   = posA;
            direction = +1;
        }
    }

    if (direction == 0) {
        // Positive didn't help — return to start, then try negative
        tuneMoveToPosition(startPos);
        long posB = constrain(startPos - stepSize, 0L, (long)stepper_endstop_steps);
        if (posB != startPos) {
            tuneMoveToPosition(posB);
            probesUsed++;
            float swrB = transmitAndReturnSWRByWfweb();
            if (swrB < 0) return false;
            #ifdef DEBUG
            Serial.println("[tune] step=" + String(stepSize)
                         + " probe- pos=" + String(posB) + " swr=" + String(swrB, 2));
            #endif
            if (swrB < minSWR) {
                minSWR    = swrB;
                bestPos   = posB;
                direction = -1;
            }
        }
    }

    if (direction == 0) {
        // Neither direction improved at this step size — the minimum is already
        // bracketed within ±stepSize of bestPos.  Return so the caller moves to
        // the next (finer) phase.
        tuneMoveToPosition(bestPos);
        return true;
    }

    // ── Step 2: follow the improving direction ────────────────────────────────
    int probesWithoutImprovement = 0;

    for (int probe = probesUsed; probe < maxProbes; probe++) {
        long nextPos = constrain(stepper.currentPosition() + direction * stepSize,
                                 0L, (long)stepper_endstop_steps);
        if (nextPos == stepper.currentPosition()) break;  // hit an endstop

        tuneMoveToPosition(nextPos);
        float swr = transmitAndReturnSWRByWfweb();
        if (swr < 0) return false;

        #ifdef DEBUG
        Serial.println("[tune] step=" + String(stepSize)
                     + " probe " + String(probe)
                     + " pos=" + String(nextPos)
                     + " swr=" + String(swr, 2)
                     + " dir=" + String(direction));
        #endif

        if (swr < minSWR) {
            minSWR    = swr;
            bestPos   = stepper.currentPosition();
            probesWithoutImprovement = 0;
        } else {
            probesWithoutImprovement++;
            if (probesWithoutImprovement >= 2) {
                // We overshot and came back: minimum is bracketed between the
                // last two positions.  Hand off to the next (finer) phase.
                break;
            }
            // First probe without improvement — reverse and try the other side
            // before concluding we have overshot.
            direction = -direction;
        }
    }

    // Return stepper to the best position found in this phase before the next
    // phase begins, so each phase always starts from a known-good position.
    if (stepper.currentPosition() != bestPos) {
        tuneMoveToPosition(bestPos);
    }

    return true;
}


// ─────────────────────────────────────────────────────────────────────────────
// findMinimumSWRByWfweb()
//
// Full tuning sequence:
//   1. Confirm radio is reachable; save current mode / filter / power.
//   2. Pre-position motor to the nearest saved memory within TUNE_MEMORY_DELTA_KHZ
//      as a starting hint (magnetic loop positions drift daily with weather).
//   3. Switch radio to FM at low power for safe tuning probes.
//   4. Run coarse → medium → fine hill-climb phases until SWR meets target
//      or all probes are exhausted.
//   5. Persist the result: replace the nearest stale memory or add a new one.
//   6. Restore radio to original mode / filter / power.
// ─────────────────────────────────────────────────────────────────────────────
float findMinimumSWRByWfweb(bool measureOnly) {
    #ifdef DEBUG
    unsigned long tTotal = millis();
    #endif

    // ── 1. Confirm radio is reachable; save current mode / power ─────────────
    String    savedMode   = "";
    u_int16_t savedFilter = 1;
    float     savedPower  = -1;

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
        Serial.println("[tune] ERROR: radio not reachable");
        return 0;
    }

    // ── 2. Pre-position: jump to the best available starting estimate ──────────
    // Memories are treated as hints, not guarantees — daily weather drift means
    // saved positions may be off by tens of steps.  The adaptive search corrects
    // for any drift, but a good starting point avoids wasting coarse probes.
    //
    // Strategy (in priority order):
    //   a) Nearest memory within TUNE_MEMORY_DELTA_KHZ (50 kHz) — most accurate.
    //   b) Linear interpolation between the closest memory below and the closest
    //      above, both within 1 MHz — good estimate when the target frequency
    //      sits between two known positions (e.g. tuning 28.300 with memories
    //      at 28.000 and 28.800).
    //   c) Stay at current position — coarse search handles it from scratch.
    //
    // measureOnly skips this entirely: no motor movement when just reading SWR.
    if (!measureOnly) {
        int nearestIdx = findNearestMemoryByFrequency(currentFrequency, TUNE_MEMORY_DELTA_KHZ);
        if (nearestIdx >= 0) {
            // (a) close memory found — jump directly to it
            #ifdef DEBUG
            Serial.println("[tune] pre-position to memory idx=" + String(nearestIdx)
                         + " freq=" + String(memoryArray[nearestIdx].khz) + " kHz"
                         + " steps=" + String(memoryArray[nearestIdx].steps));
            #endif
            tuneMoveToPosition(memoryArray[nearestIdx].steps);
        } else {
            // (b) try interpolation from bracketing memories within 1 MHz
            long interpolated = interpolatePositionByFrequency(currentFrequency, 1000);
            if (interpolated >= 0) {
                #ifdef DEBUG
                Serial.println("[tune] pre-position via interpolation to steps=" + String(interpolated));
                #endif
                tuneMoveToPosition(interpolated);
            } else {
                // (c) no useful reference — coarse search starts from here
                #ifdef DEBUG
                Serial.println("[tune] no nearby memory or interpolation — searching from current position");
                #endif
            }
        }
    }

    // ── 3. Switch radio to FM at low power for tuning ─────────────────────────
    setModeByWfweb("FM", 1);
    setPowerByWfweb(0.1);

    // Initial SWR measurement at the (possibly pre-positioned) starting point
    float minSWR    = transmitAndReturnSWRByWfweb();
    long  bestPos   = stepper.currentPosition();
    float initialSWR = minSWR;  // kept to decide whether the result is worth saving

    #ifdef DEBUG
    Serial.println("[tune] initial pos=" + String(bestPos) + " swr=" + String(minSWR, 2));
    #endif

    // ── 4. Adaptive coarse → medium → fine hill-climb ────────────────────────
    // Each phase probes both directions, follows the improving one, and stops
    // when the minimum is bracketed.  The finer phase then refines from where
    // the coarser phase left off.  Early exit if SWR already meets target.
    // A radio error in any phase aborts the remaining phases gracefully.
    bool radioOk = true;

    if (radioOk && !measureOnly && minSWR > TUNE_TARGET_SWR)
        radioOk = hillClimbPhase(TUNE_COARSE_STEP, TUNE_MAX_PROBES, minSWR, bestPos);

    if (radioOk && !measureOnly && minSWR > TUNE_TARGET_SWR)
        radioOk = hillClimbPhase(TUNE_MEDIUM_STEP, TUNE_MAX_PROBES, minSWR, bestPos);

    if (radioOk && !measureOnly && minSWR > TUNE_TARGET_SWR)
        radioOk = hillClimbPhase(TUNE_FINE_STEP,   TUNE_MAX_PROBES, minSWR, bestPos);

    // ── 5. Persist result — only on success ───────────────────────────────────
    // Only save when SWR actually reached the target.  A failed tune (SWR still
    // above target after all phases) must not overwrite a good existing memory
    // or create a new one with a useless position.
    if (radioOk && !measureOnly && minSWR <= TUNE_TARGET_SWR) {
        upsertNearestMemory(bestPos, currentFrequency, TUNE_MEMORY_DELTA_KHZ);
        positionUnsure = false;  // a good SWR dip confirms the position
    }

    // ── 6. Restore radio to original mode and power ───────────────────────────
    setModeByWfweb(savedMode, savedFilter);
    setPowerByWfweb(savedPower);

    // Sync encoder position to where the motor actually ended up so the
    // rotary knob reflects reality after tuning moved the stepper.
    r.resetPosition(bestPos);
    stepper_programmed_steps = bestPos;

    #ifdef DEBUG
    Serial.println("[tune] done pos=" + String(bestPos)
                 + " swr=" + String(minSWR, 2)
                 + " total=" + String(millis() - tTotal) + "ms");
    #endif

    return minSWR;
}
