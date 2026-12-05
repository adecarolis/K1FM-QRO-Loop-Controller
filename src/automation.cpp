#include "automation.h"
#include "remote.h"
#include "buttons.h"
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <errno.h>
#include <algorithm>

bool wfwebActive;
String wfweb_base_url;

unsigned long lastUpdate = 0;
const unsigned long UPDATE_INTERVAL = 300; // 300ms poll interval (was 1000ms with rigctld)

// ── Following the radio ("Memory: Auto") ─────────────────────────────────────
// Frequency the motor was last positioned for: by an automatic move, by
// selecting a memory, or by a tune.
// Persisted: a restart must not move the motor off the spot it was left on.
static uint32_t positionedKhz = 0;
static bool     adoptFirstFrequency = false;   // nothing stored yet (first boot)
void motorPositionedFor(uint32_t khz) {
    if (khz == positionedKhz) return;
    positionedKhz = khz;
    preferences.putInt(POSITIONED_KHZ_KEY, khz);
}

// A correction (tune or jog) is kept only while the motor is this close to
// the expected position; further away it has been moved elsewhere by hand.
static const long AUTO_KEEP_STEPS = 100;

// The VFO must rest this long on a frequency before the motor follows, so
// turning the dial does not drag the motor along.
static const unsigned long AUTO_SETTLE_MS = 600;
static bool followPending = false;
static unsigned long followSince = 0;

// What the automatic selection last did, for the web page:
// "memory", "interpolated", "nearest" (moved), "hold" (close enough),
// "none" (no memory to go by), "tx" (waiting for the transmission to end),
// "range" (the frequency is outside the loop's tuning range).
const char *autoState = "";
uint32_t    autoKhz = 0;

static long learnedHalfWindow(uint32_t khz);
static int  bandOf(uint32_t khz);

// ── Loop tuning range and per-band tune power ────────────────────────────────
// The loop only resonates between these two frequencies: outside them a tune
// is refused and the motor does not follow the radio.
// The tune power is the highest power a tune ends with on that band, in
// watts on a 100 W radio.  4 = the low-power sweep only.
#define TUNE_RANGE_LO_KEY "range_lo"
#define TUNE_RANGE_HI_KEY "range_hi"
static const uint32_t TUNE_RANGE_LO_DEFAULT = 1300, TUNE_RANGE_HI_DEFAULT = 6100;
static const int      TUNE_BASE_WATTS = 4;
const int TUNE_BANDS[] = {160, 80, 60, 40, 30, 20, 0};   // 0 = everything above
const int TUNE_BAND_COUNT = sizeof(TUNE_BANDS) / sizeof(TUNE_BANDS[0]);
static uint32_t rangeLoKhz = 0, rangeHiKhz = 0;          // 0 = not read yet
static int      bandWatts[sizeof(TUNE_BANDS) / sizeof(TUNE_BANDS[0])];
static bool     tuneSettingsLoaded = false;

static long storedLong(const char *key, long fallback) {
    return preferences.isKey(key) ? retrieveLong(key, fallback) : fallback;
}
static void loadTuneSettings() {
    if (tuneSettingsLoaded) return;
    rangeLoKhz = storedLong(TUNE_RANGE_LO_KEY, TUNE_RANGE_LO_DEFAULT);
    rangeHiKhz = storedLong(TUNE_RANGE_HI_KEY, TUNE_RANGE_HI_DEFAULT);
    for (int i = 0; i < TUNE_BAND_COUNT; i++) {
        bandWatts[i] = constrain(storedLong(("tpw" + String(TUNE_BANDS[i])).c_str(), TUNE_BASE_WATTS), (long)TUNE_BASE_WATTS, 100L);
    }
    tuneSettingsLoaded = true;
}
uint32_t tuneRangeLo() { loadTuneSettings(); return rangeLoKhz; }
uint32_t tuneRangeHi() { loadTuneSettings(); return rangeHiKhz; }
bool inTuneRange(uint32_t khz) { loadTuneSettings(); return khz >= rangeLoKhz && khz <= rangeHiKhz; }
bool setTuneRange(uint32_t lo, uint32_t hi) {
    if (lo < 100 || hi > 60000 || lo >= hi) return false;
    loadTuneSettings();
    if (lo != rangeLoKhz) storeLong(TUNE_RANGE_LO_KEY, lo);
    if (hi != rangeHiKhz) storeLong(TUNE_RANGE_HI_KEY, hi);
    rangeLoKhz = lo; rangeHiKhz = hi;
    return true;
}
int tunePowerWatts(int band) {
    loadTuneSettings();
    for (int i = 0; i < TUNE_BAND_COUNT; i++) if (TUNE_BANDS[i] == band) return bandWatts[i];
    return TUNE_BASE_WATTS;
}
// How many steps the dip moves up once the antenna is warm at the band's tune
// power, learned by the tuner's power step ("hot<band>" keys).
static const long NO_WARM_SHIFT = -100000;
bool warmShiftKnown(int band, long &steps) {
    steps = storedLong(("hot" + String(band)).c_str(), NO_WARM_SHIFT);
    return steps != NO_WARM_SHIFT;
}
bool setTunePowerWatts(int band, int watts) {
    if (watts < TUNE_BASE_WATTS || watts > 100) return false;
    loadTuneSettings();
    for (int i = 0; i < TUNE_BAND_COUNT; i++) {
        if (TUNE_BANDS[i] != band) continue;
        if (bandWatts[i] != watts) {
            storeLong(("tpw" + String(band)).c_str(), watts);
            // the shift belongs to the old power
            String key = "hot" + String(band);
            if (preferences.isKey(key.c_str())) preferences.remove(key.c_str());
        }
        bandWatts[i] = watts;
        return true;
    }
    return false;
}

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

// ─────────────────────────────────────────────────────────────────────────────
// Minimal HTTP/1.0 client on raw lwIP sockets.
//
// Replaces Arduino HTTPClient for all wfweb traffic.  Polling wfweb with
// HTTPClient (a new WiFiClient every 300 ms) made the controller's own web
// server reset most incoming connections: with polling on, ~50 of 60 status
// requests failed; with polling off, 0 of 60.  This client opens one socket
// per request, reads the whole response (wfweb always answers
// "Connection: close"), and closes with RST so no TIME_WAIT state is kept.
// Connect, send and receive all honour a single timeout.
// ─────────────────────────────────────────────────────────────────────────────

// Cached DNS resolution — gethostbyname is slow, only resolve when host changes
static uint32_t cachedServerIp = 0;
static String   cachedHost = "";

static const size_t HTTP_MAX_RESPONSE = 16384;

static bool parseUrl(const String& fullUrl, String& host, int& port, String& path) {
    String url = fullUrl;
    port = 80;
    int protocolEnd = url.indexOf("://");
    if (protocolEnd > 0) {
        if (url.substring(0, protocolEnd) == "https") return false;  // not supported
        url = url.substring(protocolEnd + 3);
    }
    int pathStart = url.indexOf('/');
    host = (pathStart > 0) ? url.substring(0, pathStart) : url;
    path = (pathStart > 0) ? url.substring(pathStart) : "/";
    int portSep = host.indexOf(':');
    if (portSep > 0) {
        port = host.substring(portSep + 1).toInt();
        host = host.substring(0, portSep);
    }
    return host.length() > 0;
}

static bool resolveHost(const String& host, uint32_t& ip) {
    if (host == cachedHost && cachedServerIp != 0) {
        ip = cachedServerIp;
        return true;
    }
    struct hostent *he = gethostbyname(host.c_str());
    if (!he || !he->h_addr_list[0]) {
        Serial.println("DNS failed for: " + host);
        return false;
    }
    memcpy(&cachedServerIp, he->h_addr_list[0], sizeof(cachedServerIp));
    cachedHost = host;
    ip = cachedServerIp;
    return true;
}

static void closeWithReset(int sock) {
    struct linger sl = {1, 0};
    setsockopt(sock, SOL_SOCKET, SO_LINGER, &sl, sizeof(sl));
    close(sock);
}

// Wait until the socket is readable (forWrite=false) or writable, or the
// deadline passes.  Returns true when ready.
static bool waitSocket(int sock, bool forWrite, unsigned long deadline) {
    long remaining = (long)(deadline - millis());
    if (remaining <= 0) return false;
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(sock, &fds);
    struct timeval tv = {remaining / 1000, (remaining % 1000) * 1000};
    int r = forWrite ? select(sock + 1, nullptr, &fds, nullptr, &tv)
                     : select(sock + 1, &fds, nullptr, nullptr, &tv);
    return r > 0;
}

// Perform one request.  Returns the HTTP status code, or a negative value on
// a network error (-1 URL/DNS, -2 socket, -3 connect, -4 send, -5 receive).
// If response is not null it receives the body.
int httpRequest(const char* method, const String& fullUrl, const String* body,
                String* response, uint32_t timeoutMs) {
    unsigned long deadline = millis() + timeoutMs;
    String host, path;
    int port;
    uint32_t ip;
    if (!parseUrl(fullUrl, host, port, path) || !resolveHost(host, ip)) return -1;

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) return -2;
    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = ip;
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0 && errno != EINPROGRESS) {
        closeWithReset(sock);
        return -3;
    }
    if (!waitSocket(sock, true, deadline)) { closeWithReset(sock); return -3; }
    int soErr = 0;
    socklen_t len = sizeof(soErr);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &len);
    if (soErr != 0) { closeWithReset(sock); return -3; }

    // Headers and body in one buffer so they leave in a single segment.
    String req = String(method) + " " + path + " HTTP/1.0\r\n"
               + "Host: " + host + "\r\n"
               + "Connection: close\r\n";
    if (body) {
        req += "Content-Type: application/json\r\nContent-Length: " + String(body->length()) + "\r\n\r\n";
        req += *body;
    } else {
        req += "\r\n";
    }
    size_t sent = 0;
    while (sent < req.length()) {
        int n = send(sock, req.c_str() + sent, req.length() - sent, 0);
        if (n > 0) { sent += n; continue; }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { closeWithReset(sock); return -4; }
        if (!waitSocket(sock, true, deadline)) { closeWithReset(sock); return -4; }
    }

    // Read until the server closes the connection (HTTP/1.0 + Connection: close)
    String raw;
    raw.reserve(512);
    char buf[512];
    bool eof = false;
    while (!eof && raw.length() < HTTP_MAX_RESPONSE) {
        if (!waitSocket(sock, false, deadline)) break;
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.concat(buf, n);
        } else if (n == 0) {
            eof = true;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            break;
        }
    }
    closeWithReset(sock);

    // Status line: "HTTP/1.x NNN ..."
    int sp = raw.indexOf(' ');
    if (sp < 0) return -5;
    int code = raw.substring(sp + 1, sp + 4).toInt();
    if (code <= 0) return -5;
    if (response) {
        int hdrEnd = raw.indexOf("\r\n\r\n");
        *response = (hdrEnd >= 0) ? raw.substring(hdrEnd + 4) : "";
        if (!eof) {
            // Timed out before the server closed: accept only if the body is
            // complete according to Content-Length.
            int cl = raw.indexOf("Content-Length:");
            if (cl < 0 || hdrEnd < 0 ||
                (int)response->length() < raw.substring(cl + 15, raw.indexOf('\r', cl)).toInt()) {
                return -5;
            }
        }
    }
    return code;
}

int httpGet(const String& fullUrl, String& response, uint32_t timeoutMs) {
    return httpRequest("GET", fullUrl, nullptr, &response, timeoutMs);
}

bool httpPutJson(const String& fullUrl, const String& jsonPayload) {
    #ifdef DEBUG
    unsigned long t0 = millis();
    #endif
    int httpCode = httpRequest("PUT", fullUrl, &jsonPayload, nullptr, 3000);
    #ifdef DEBUG
    Serial.println("HTTP code: " + String(httpCode));
    Serial.println("[T] PUT total: " + String(millis() - t0) + "ms");
    #endif
    return httpCode >= 200 && httpCode < 300;  // wfweb answers 202 Accepted
}

bool isRadioConnected() {
    String payload;
    int httpCode = httpGet(wfweb_base_url + "/info", payload, 2000);
    // Check if "connected":true in response
    return httpCode == 200 && extractJsonBool(payload, "connected");
}

void setupAutomation() {
    #ifdef DEBUG
    Serial.println("Initializing automation...");
    #endif

    preferences.begin("wifi", true);
    wfweb_base_url = preferences.getString(WFWEB_URL_KEY, "http://radio.k1fm.us:8081/api/v1/radio");
    wfwebActive = preferences.getBool(RIGCTLD_ACTIVE_KEY, false);
    // The motor is where the last session left it.
    adoptFirstFrequency = !preferences.isKey(POSITIONED_KHZ_KEY);
    positionedKhz = preferences.getInt(POSITIONED_KHZ_KEY, 0);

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

enum AutoAction { AUTO_NONE, AUTO_HOLD, AUTO_MOVE };

// Should the motor move for khz, and where to?  A memory at exactly khz
// moves unless the motor was last positioned for that same frequency.
// Otherwise move when the expected position has shifted by more than
// `threshold` steps since the frequency the motor was last positioned for.
// In both cases a motor that is nowhere near the target moves.  Comparing expected positions (not the motor's actual one)
// keeps a manual or tuned correction while the VFO moves a little; counting
// in steps (not kHz) works on every band: 50 kHz is ~600 steps on 160 m.
static AutoAction decideFollow(uint32_t khz, uint32_t refKhz, long motor, long threshold, long &target, const char *&why) {
    target = positionForFrequency(khz, &why);
    if (target < 0) return AUTO_NONE;
    if (labs(motor - target) > AUTO_KEEP_STEPS) return AUTO_MOVE;
    if (strcmp(why, "memory") == 0) return khz == refKhz ? AUTO_HOLD : AUTO_MOVE;
    long ref = refKhz ? positionForFrequency(refKhz, nullptr) : -1;
    if (ref >= 0 && labs(target - ref) <= threshold) return AUTO_HOLD;
    return AUTO_MOVE;
}

static void followRadio() {
    long target;
    const char *why;
    if (!inTuneRange(currentFrequency)) {
        // the loop cannot resonate here: leave the motor where it is
        autoKhz = currentFrequency;
        autoState = "range";
        return;
    }
    // a third of the sweep half-window = half the dip width at SWR 1.4
    AutoAction a = decideFollow(currentFrequency, positionedKhz, stepper.currentPosition(), learnedHalfWindow(currentFrequency) / 3, target, why);
    autoKhz = currentFrequency;
    if (a == AUTO_NONE) { autoState = "none"; return; }
    // The nearest memory becomes the current one even when the position is
    // interpolated (shown on the page; not written to flash).
    int nearest = findNearestMemoryByFrequency(currentFrequency, 50);
    if (nearest >= 0) { currentMemoryIndex = nearest; previewMemoryIndex = nearest; }
    if (a == AUTO_HOLD) { autoState = strcmp(why, "nearest") == 0 ? why : "hold"; return; }
    autoState = why;
    Serial.println("[auto] " + String(currentFrequency) + " kHz -> " + String(target) + " (" + why + ")");
    if (strcmp(why, "memory") == 0) {
        selectMemoryByFrequency(currentFrequency);
    } else {
        stepper_keep_enabled();
        stepper_programmed_steps = target;
        stepper.moveTo(stepper_programmed_steps);
    }
    motorPositionedFor(currentFrequency);
}

void automation_loop() {
    unsigned long currentTime = millis();
    // while wfwebActive is set we check the current frequency every 300ms.
    // Not while a tune is waiting: right after a memory selection the radio
    // may still report the previous frequency, and following that would
    // move the motor back.
    if (currentTime - lastUpdate > UPDATE_INTERVAL
        && wfwebActive
        && stepper.distanceToGo() == 0
        && !tuneBusy()
        && !settingFrequency
        && !settingEndstop
        && !adjusting) {
        lastUpdate = currentTime;

        u_int32_t frequency = getFrequencyByWfweb();
        if (frequency == 0) return;

        if (currentFrequency != frequency) {
            currentFrequency = frequency;
            printFrequency();
            #ifdef DEBUG
            Serial.println("new frequency (wfweb): " + String(frequency));
            #endif
            if (adoptFirstFrequency) motorPositionedFor(frequency);
            adoptFirstFrequency = false;
            followPending = true;
            followSince = millis();
        }
        if (!automaticMemorySelection) {
            followPending = false;
            autoState = "";
        }
        if (followPending && millis() - followSince >= AUTO_SETTLE_MS) {
            // Never move under RF (split operation also changes the reported
            // frequency for the length of a transmission).
            String payload;
            if (httpGet(wfweb_base_url + "/ptt", payload, 800) == 200 &&
                extractJsonBool(payload, "transmitting")) {
                autoState = "tx";
                return;
            }
            followPending = false;
            followRadio();
        }
    }
}

u_int32_t getFrequencyByWfweb() {
    #ifdef DEBUG
    Serial.println("\ngetFrequencyByWfweb()");
    #endif

    String url = wfweb_base_url + "/frequency";
    String payload;
    int httpCode = httpGet(url, payload);

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        return 0;
    }


    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    u_int32_t hz = (u_int32_t)extractJsonFloat(payload, "hz");
    return (hz + 500) / 1000; // Hz to kHz, rounded like the tuner and the web page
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

    String url = wfweb_base_url + "/meters";
    String payload;
    int httpCode = httpGet(url, payload);

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        return -1;
    }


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

    String url = wfweb_base_url + "/mode";
    String payload;
    int httpCode = httpGet(url, payload);

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        return false;
    }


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

    String url = wfweb_base_url + "/ptt";
    String payload;
    int httpCode = httpGet(url, payload);

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        return false;
    }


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
    int rfPower = (int)lroundf(power * 255.0f);   // round: 192/255 must come back as 192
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

    String url = wfweb_base_url + "/gains";
    String payload;
    int httpCode = httpGet(url, payload);

    if (httpCode != 200) {
        #ifdef DEBUG
        Serial.println("HTTP GET failed, code: " + String(httpCode));
        #endif
        return -1;
    }


    #ifdef DEBUG
    Serial.println("Response: " + payload);
    #endif

    float rfPower = extractJsonFloat(payload, "rfPower");
    return rfPower / 255.0; // Convert 0-255 to 0.0-1.0
}

// ─────────────────────────────────────────────────────────────────────────────
// Sweep tuner
//
// Tuning the way an operator does it: one carrier, turn the capacitor
// through the dip while watching SWR, then go back to the bottom.
//
//   1. Key one low-power carrier (only once the radio confirms frequency,
//      mode and power) and read SWR where the motor is.  At or below
//      TUNE_SKIP_SWR the antenna is already tuned and the tune ends there
//      (about a second of carrier).
//   2. If SWR says the motor is not near the dip, unkey, move to the memory /
//      interpolated position (always finishing from below) and key again.
//      On a flank of the dip the motor stays: measuring here beats a memory,
//      which is only good to a few steps: the drive has a history-dependent
//      offset of up to ~8 steps (measured on 80 m, 2026-11-23).
//   3. Sweep up through a window of ±TUNE_SWEEP_HALF_WINDOW steps at
//      TUNE_SWEEP_SPEED while sampling SWR, then sweep back down.
//   4. Fit a line to each flank of the dip.  The IC-7300 SWR meter reads a
//      flat 1.00 across the bottom, so the minimum itself cannot be located;
//      the midpoint between the flanks at equal SWR can, to a fraction of a
//      step.  Averaging the up and down sweeps cancels both the meter lag
//      (~150-300 ms) and the gear backlash.
//   5. If the dip is not inside the window, move the window and sweep
//      again (up to TUNE_MAX_SWEEPS):
//        - the bottom is outside the window (misleading memory): turn
//          towards the lower SWR at twice the measuring speed and stop as
//          soon as SWR rises again past a dip, then measure around its
//          lowest point; reverse once if SWR only grows;
//        - one flank seen: centre the next window just past it;
//        - no flank, low SWR all along: the window sits inside a dip wider
//          than itself (160 m), so widen it;
//        - SWR falling towards one end: shift a full window that way;
//        - flat high SWR (meter pinned, no clue): search a window three
//          times wider around the start.
//      The window half-width is learned per band from the last good tune
//      (1.5x the measured dip width) and the sweep speed scales with it, so
//      every pass takes about the same time and gets the same number of
//      meter readings across the dip.  A centre found with a window much
//      wider than the dip is refined with a window that fits.
//      Simulated (loop model, 5 Hz lagging meter, backlash) with the
//      band's window learned: memories up to 150 steps off on 80 m and 200
//      on 160 m converge within ~1 step in 6-16 s of carrier.
//   6. Approach the centre from below, read the final SWR, unkey.
//   7. Power step, only on a band whose tune power is set above 4 W.  On
//      160 m the dip drops 2.3 kHz (27 steps) in the first 3-4 s of a 100 W
//      carrier and then holds; it comes back in about two minutes (measured
//      2026-12-05).  So a 4 W centre is not where the antenna sits while
//      transmitting, and memories on such a band hold the warm position.
//      After the 4 W centre is confirmed: key once at the band's tune power
//      (never above the power the radio was set to).  For TRIM_WARMUP_MS
//      the motor follows the dip: it can only move up while the antenna
//      warms, so whenever SWR reaches TRIM_FOLLOW_SWR the motor steps up.
//      That keeps the radio at full power and the motor near the dip.
//      Then, with the dip standing still: down to the lower flank and one
//      slow pass (~20 steps/s) up through the dip, turning at
//      TRIM_STOP_SWR; the centre is the midpoint of the two crossings less
//      the meter lag; approach from below and confirm.  About 10 s of
//      carrier.  How far the dip moved is remembered per band, roughly (it
//      differs across the band).  A power step that fails leaves the motor
//      on the 4 W centre and nothing is saved.
//      Before the 4 W part, a motor parked on the memory (the warm
//      position) is moved down by the shift, where the cold dip is.
//
// Every carrier is bounded by TUNE_MAX_CARRIER_MS and PTT-off is retried
// until wfweb confirms it.  A carrier that produces no RF power (radio
// not actually transmitting) aborts the tune instead of being mistaken for
// a perfect match (no power reads as SWR 1.0).
// ─────────────────────────────────────────────────────────────────────────────

static const char*    TUNE_MODE               = "FM";    // unmodulated carrier (REST keying in RTTY gives no RF since wfweb 78e08482)
static const uint16_t TUNE_FILTER             = 1;
static const float    TUNE_POWER              = 0.05f;   // rfPower 13/255, ~4 W on an IC-7300
static const long     TUNE_SWEEP_HALF_WINDOW  = 35;      // default steps either side of the window centre
static const long     TUNE_MIN_HALF_WINDOW    = 30;
static const long     TUNE_MAX_HALF_WINDOW    = 300;
static const long     TUNE_MAX_SEARCH         = 400;     // never look further than this from the start
static const float    TUNE_SWEEP_SPEED        = 30.0f;   // steps/s at the default window (scales with it)
static const float    TUNE_SWEEP_ACCEL        = 400.0f;  // steps/s^2 at the default window
static const float    TUNE_MAX_SWEEP_ACCEL    = 2000.0f;
static const long     TUNE_APPROACH_STEPS     = 30;      // final approach from below
static const unsigned long TUNE_KEYUP_SETTLE_MS = 300;   // SWR valid ~200 ms after key-up
static const unsigned long TUNE_SAMPLE_INTERVAL_MS = 40;
static const unsigned long TUNE_MAX_CARRIER_MS  = 20000; // hard cap per tune
static const int      TUNE_MAX_SWEEPS         = 4;
static const float    TUNE_MAX_POWER          = 15.0f;   // W: more than this means the tune power was not applied
static const float    TUNE_MIN_POWER          = 0.5f;    // power meter reading that proves RF is present
static const float    TUNE_TARGET_SWR         = 1.2f;    // save the result only at or below this
static const float    TUNE_SKIP_SWR           = 1.1f;    // already this good at the start: no sweep
static const float    TUNE_CROSSING_ABOVE_MIN = 0.4f;    // flank crossing level above the lowest SWR
static const float    TUNE_MAX_DIP_SWR        = 2.0f;    // a "dip" whose bottom reads higher is not the dip
static const float    TUNE_DESCENT_SPEEDUP    = 2.0f;    // descent sweeps run at twice the measuring speed
static const float    TUNE_DESCENT_RISE       = 0.6f;    // stop the descent this far above its lowest SWR
static const float    TUNE_METER_LAG_S        = 0.2f;    // SWR reading lags the motor by about this
static const long     TUNE_MEMORY_AVERAGE_WINDOW = 8;    // steps: blend with the memory inside this
// Power steps (bands with a tune power above 4 W, see "5b" in the tuner):
static const float    TRIM_STOP_SWR           = 1.7f;    // a power-step sweep turns back at this SWR
static const float    TRIM_MAX_START_SWR      = 3.0f;    // the follower gives up if SWR stays at or above this ...
static const unsigned long TRIM_MAX_HIGH_SWR_MS = 2000;  // ... for this long
static const unsigned long TRIM_MAX_CARRIER_MS = 15000;  // hard cap for the power step
static const unsigned long TRIM_WARMUP_MS     = 4000;    // the dip stops moving about this long after key-up at power
static const float    TRIM_FOLLOW_SWR         = 1.3f;    // while warming up, step after the dip when SWR reaches this
static const long     TRIM_FOLLOW_MAX_STEPS   = 100;     // furthest the follower goes from the 4 W centre
static const float    TRIM_UP_PASS_LAG_STEPS  = 2.0f;    // an up pass at ~20 steps/s reads the dip this much too high
                                                         // (half the up/down difference of 2026-12-05, less half the backlash)
static const long     TRIM_SETTLED_STEPS      = 4;       // a stored shift or a parking error smaller than this is ignored
// The dip is narrower at power (about 30 steps at 100 W on 160 m) and the
// meter gives 5 readings a second: at the 4 W sweep speed of that band (66
// steps/s) only two or three readings fell inside it and the centres of the
// up and down passes were 18 steps apart (2026-12-05).  ~20 steps/s gives a
// reading every 4 steps.
static const long     TRIM_SPEED_WINDOW       = 23;      // sweepCollect speed scale: 30 * 23/35 steps/s
static const float    TRIM_CONFIRM_ABOVE_MIN  = 0.2f;    // accept the new centre up to this above the sweep's lowest SWR
static const float    TRIM_MAX_CONFIRM_SWR    = 1.5f;    // ... but never above this
static const long     TRIM_SETTLE_STEP        = 3;       // after the confirmation: follow a dip that is still rising in steps of this
static const long     TRIM_SETTLE_MAX_STEPS   = 30;      // ... no further than this from the pass centre

struct SweepSample {
    long  pos;
    float swr;
};
static const int SWEEP_MAX_SAMPLES = 200;
static SweepSample sweepUp[SWEEP_MAX_SAMPLES];    // working buffers
static SweepSample sweepDown[SWEEP_MAX_SAMPLES];
static SweepSample lastUp[SWEEP_MAX_SAMPLES];     // last completed pair, for diagnostics
static SweepSample lastDown[SWEEP_MAX_SAMPLES];
static int sweepUpN = 0, sweepDownN = 0;

// Learned sweep half-width per band.  The dip is ~25 steps wide at the
// crossing level on 80 m but the capacitor moves ~10x more steps per kHz on
// 160 m, so one fixed window cannot fit every band.
static int bandOf(uint32_t khz) {
    if (khz < 2500)  return 160;
    if (khz < 4500)  return 80;
    if (khz < 6500)  return 60;   // the loop tops out a little above 6 MHz: no separate group for that
    if (khz < 8500)  return 40;
    if (khz < 12000) return 30;
    if (khz < 16000) return 20;
    return 0;
}
static String halfWindowKey(uint32_t khz) { return "dipw" + String(bandOf(khz)); }
static long learnedHalfWindow(uint32_t khz) {
    long w = retrieveLong(halfWindowKey(khz).c_str(), TUNE_SWEEP_HALF_WINDOW);
    return constrain(w, TUNE_MIN_HALF_WINDOW, TUNE_MAX_HALF_WINDOW);
}
// Remember 1.5x the measured dip width; only write when it changed by more
// than 20 % (flash wear).
static void learnHalfWindow(uint32_t khz, float dipWidth) {
    long w = constrain(lroundf(1.5f * dipWidth), TUNE_MIN_HALF_WINDOW, TUNE_MAX_HALF_WINDOW);
    long old = learnedHalfWindow(khz);
    if (labs(w - old) * 5 > old) storeLong(halfWindowKey(khz).c_str(), w);
}

// Human-readable account of the last tune, one line per step (also printed
// on the serial port).  Served with the raw samples by lastTuneJson().
static String tuneReport;
static void report(const String& line) {
    Serial.println("[tune] " + line);
    if (tuneReport.length() < 2000) tuneReport += line + "\n";
}

// Tune job state (see "Tune jobs" at the end of this file).
enum TuneJobState { JOB_IDLE, JOB_PENDING, JOB_RUNNING };
static TuneJobState jobState = JOB_IDLE;

// Live sample counts of the sweep in progress (the page draws the curve as
// it is measured) and the numbers behind the last result, for the chart.
static volatile int liveUpN = 0, liveDownN = 0;
static long  tuneWindowLo = 0, tuneWindowHi = 0;
static float tuneLevel = 0, tuneCentre = -1;
static float tuneXL[2] = {NAN, NAN}, tuneXR[2] = {NAN, NAN};   // [up, down] flank crossings
static unsigned long tuneCarrierMs = 0;
static uint32_t tuneKhz = 0;

// Outcome of the last tune ("ok", "measured", "not found", "aborted", ...).
static String tuneOutcome = "none";
static float  tuneLastResult = 0;
static volatile bool tuneAbortRequested = false;

// While a tune job runs, waits inside the tuner call this: it keeps the web
// server answering and lets the menu button abort the tune.
static void (*tuneServiceHook)() = nullptr;

static void tuneDelay(unsigned long ms) {
    unsigned long end = millis() + ms;
    while ((long)(end - millis()) > 0) {
        if (tuneServiceHook) tuneServiceHook();
        delay(2);
    }
}

static void appendSamples(String& json, const SweepSample* s, int n) {
    json += "[";
    for (int i = 0; i < n; i++) {
        if (i) json += ",";
        json += "[" + String(s[i].pos) + "," + String(s[i].swr, 3) + "]";
    }
    json += "]";
}

static String jsonNum(float v, int decimals) {
    return isnan(v) ? String("null") : String(v, decimals);
}

String lastTuneJson() {
    const char* state = jobState == JOB_RUNNING ? "running" : jobState == JOB_PENDING ? "pending" : "idle";
    String esc = tuneReport;
    esc.replace("\\", "\\\\");
    esc.replace("\"", "\\\"");
    esc.replace("\n", "\\n");
    bool live = jobState == JOB_RUNNING;
    String json = "{\"state\":\"" + String(state) + "\""
                + ",\"outcome\":\"" + tuneOutcome + "\""
                + ",\"swr\":" + String(tuneLastResult, 2)
                + ",\"khz\":" + String(tuneKhz)
                + ",\"currentSteps\":" + String(stepper.currentPosition())
                + ",\"windowLo\":" + String(tuneWindowLo)
                + ",\"windowHi\":" + String(tuneWindowHi)
                + ",\"level\":" + String(tuneLevel, 2)
                + ",\"centre\":" + (tuneCentre >= 0 ? String(tuneCentre, 1) : String("null"))
                + ",\"crossings\":{\"up\":[" + jsonNum(tuneXL[0], 1) + "," + jsonNum(tuneXR[0], 1)
                + "],\"down\":[" + jsonNum(tuneXL[1], 1) + "," + jsonNum(tuneXR[1], 1) + "]}"
                + ",\"carrierMs\":" + String(tuneCarrierMs)
                + ",\"report\":\"" + esc + "\",\"up\":";
    // While a tune runs, serve the sweep being measured so the page can draw
    // the curve as it grows.
    if (live) appendSamples(json, sweepUp, liveUpN); else appendSamples(json, lastUp, sweepUpN);
    json += ",\"down\":";
    if (live) appendSamples(json, sweepDown, liveDownN); else appendSamples(json, lastDown, sweepDownN);
    json += "}";
    return json;
}

// Read SWR and power in one request without the per-call debug output.
static bool readMeters(float &swr, float &power) {
    String payload;
    if (httpGet(wfweb_base_url + "/meters", payload, 800) != 200) return false;
    swr   = extractJsonFloat(payload, "swrMeter");
    power = extractJsonFloat(payload, "powerMeter");
    return swr > 0;
}

// Unkey and make sure wfweb agrees.  Retries for up to ~3 s.
static bool pttOffVerified() {
    for (int i = 0; i < 10; i++) {
        setTransmitByWfweb(false);
        delay(80);
        String payload;
        if (httpGet(wfweb_base_url + "/ptt", payload, 800) == 200 &&
            !extractJsonBool(payload, "transmitting")) {
            return true;
        }
        delay(200);
    }
    Serial.println("[tune] ERROR: could not confirm PTT off");
    return false;
}

// Key only if the radio confirms it is on the expected frequency, in the tune
// mode and at tune power: the operator's own setting may be 100 W, and the
// antenna may be far off resonance.  The settings take a moment to apply.
static bool readyToKey(int exactRf = -1) {
    String why = "radio unreachable";
    for (int i = 0; i < 10; i++) {
        if (tuneAbortRequested) return false;
        tuneDelay(150);
        String payload;
        if (httpGet(wfweb_base_url + "/status", payload, 1500) != 200) continue;
        uint32_t khz = (uint32_t)(extractJsonFloat(payload, "frequency") / 1000.0f + 0.5f);
        float power = extractJsonFloat(payload, "rfPower");
        why = extractJsonString(payload, "mode") + " " + String(khz) + " kHz power " + String(power, 0);
        if (khz != tuneKhz || extractJsonBool(payload, "transmitting")) break;
        if (extractJsonString(payload, "mode") != TUNE_MODE || power < 0) continue;
        // a power step needs exactly its own power, the first carrier at most tune power
        if (exactRf >= 0 ? fabsf(power - exactRf) <= 1 : power <= lroundf(TUNE_POWER * 255.0f) + 1) return true;
    }
    report("not keying, radio reports " + why);
    return false;
}

// Move with the normal motion profile and wait.
static void tuneMoveToPosition(long pos) {
    stepper_keep_enabled();
    stepper.runToNewPosition(constrain(pos, 0L, (long)stepper_endstop_steps));
    stepper_keep_enabled();  // restart the disable timer from the end of the move
}

// Move to pos finishing with an upward approach of at least
// TUNE_APPROACH_STEPS, so the gear train is always loaded the same way.
static void tuneMoveFromBelow(long pos) {
    long cur = stepper.currentPosition();
    if (cur > pos - TUNE_APPROACH_STEPS) {
        tuneMoveToPosition(pos - TUNE_APPROACH_STEPS);
    }
    tuneMoveToPosition(pos);
}

// Sweep from the current position to `to` at sweep speed, sampling SWR.
// Returns the number of samples, or -1 if the carrier deadline passed, -2 on
// a meter read failure, -3 if no RF power is seen.
//
// With `descent` set the sweep is the operator's "turn towards lower SWR":
// it stops (decelerating) as soon as SWR has passed through a dip and risen
// TUNE_DESCENT_RISE above its lowest reading, and sets *wrongWay if SWR only
// grows (the dip is the other way).
//
// With `stopAbove` set the sweep turns back at a flank: it stops once SWR has
// been below that level and reaches it again, or, when it started above the
// level, as soon as SWR clearly rises (the dip is behind).
static int sweepCollect(long to, long halfWindow, SweepSample *buf, unsigned long deadline, volatile int *live,
                        bool descent = false, bool *wrongWay = nullptr, float stopAbove = 0) {
    *live = 0;
    int n = 0, noPower = 0, readFailures = 0;
    float lowest = 99;
    long  from = stepper.currentPosition();
    float k = (float)halfWindow / TUNE_SWEEP_HALF_WINDOW * (descent ? TUNE_DESCENT_SPEEDUP : 1.0f);
    stepper.setMaxSpeed(TUNE_SWEEP_SPEED * k);
    stepper.setAcceleration(min(TUNE_SWEEP_ACCEL * k, TUNE_MAX_SWEEP_ACCEL));
    stepper_keep_enabled();
    stepper.moveTo(constrain(to, 0L, (long)stepper_endstop_steps));
    while (stepper.isRunning()) {
        if (tuneAbortRequested) { stepper.stop(); stepper.runToPosition(); return -4; }
        if (millis() > deadline) { stepper.stop(); stepper.runToPosition(); return -1; }
        float swr, power;
        long before = stepper.currentPosition();
        if (!readMeters(swr, power)) {
            if (++readFailures > 5) { stepper.stop(); stepper.runToPosition(); return -2; }
            continue;
        }
        long after = stepper.currentPosition();
        if (power < TUNE_MIN_POWER) {
            // about a second without RF, not a single dropped reading
            if (++noPower > 10) { stepper.stop(); stepper.runToPosition(); return -3; }
            tuneDelay(TUNE_SAMPLE_INTERVAL_MS);
            continue;
        }
        noPower = 0;
        if (n < SWEEP_MAX_SAMPLES) {
            buf[n].pos = (before + after) / 2;
            buf[n].swr = swr;
            n++;
            *live = n;
        }
        if (descent) {
            lowest = min(lowest, swr);
            bool passedDip = lowest < TUNE_MAX_DIP_SWR && swr > lowest + TUNE_DESCENT_RISE;
            // Wrong way: SWR clearly rising, or two windows travelled
            // without it falling (far from the dip the meter compresses,
            // ~5.6-5.8 at 170-250 steps on 160 m, so it barely rises).
            bool worse = n >= 4 && lowest >= buf[0].swr - 0.1f &&
                         (swr > buf[0].swr + 1.0f || labs(after - from) >= 2 * halfWindow);
            if (passedDip || worse || n >= SWEEP_MAX_SAMPLES) {
                if (worse && wrongWay) *wrongWay = true;
                stepper.stop();
                stepper.runToPosition();
                break;
            }
        }
        if (stopAbove > 0 && n > 0) {
            lowest = min(lowest, swr);
            bool pastFlank = lowest < stopAbove && swr >= stopAbove;
            bool rising = lowest >= stopAbove && swr > buf[0].swr + 0.3f;
            if (pastFlank || rising || n >= SWEEP_MAX_SAMPLES) {
                stepper.stop();
                stepper.runToPosition();
                break;
            }
        }
        stepper.run();
        tuneDelay(TUNE_SAMPLE_INTERVAL_MS);
    }
    stepper_keep_enabled();
    return n;
}

// Analysis of one sweep direction.
//
// The meter updates only ~5 times a second, so at sweep speed each value is
// read several times at different positions.  Only the first reading of
// each new value is kept: it is the one closest to when the radio measured
// it.  Each flank is then located by interpolating where it crosses a given
// SWR level; no line fitting, so two distinct readings per flank suffice.
struct SweepResult {
    bool  hasL = false, hasR = false;  // flank crossings found below / above the dip
    float xL = 0, xR = 0;
    int   edge = 0;          // -1 dip below the window, +1 above, 0 unknown
    float minSwr = 99;
    float floorCentre = 0;   // centre of the lowest readings (the flat bottom)
    long  lo = 0, hi = 0;    // positions covered
};

// Keep the first sample of each run of identical readings, sorted by position.
static int dedupeSorted(const SweepSample *in, int n, SweepSample *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (i > 0 && in[i].swr == in[i - 1].swr) continue;
        out[m++] = in[i];
    }
    std::sort(out, out + m, [](const SweepSample &a, const SweepSample &b) { return a.pos < b.pos; });
    return m;
}

// Largest distance between consecutive raw readings (in time order, so a
// sweep in either direction) that overlaps the span a..b.  A run of
// identical readings is not a hole; a stalled meter request is.
static float largestGap(const SweepSample *raw, int n, float a, float b) {
    float lo = min(a, b), hi = max(a, b), g = 0;
    for (int i = 1; i < n; i++) {
        float p = min(raw[i - 1].pos, raw[i].pos), q = max(raw[i - 1].pos, raw[i].pos);
        if (q > lo && p < hi) g = max(g, q - p);
    }
    return g;
}

// A crossing interpolated across a hole in the readings (a meter request
// that stalled for a second left 60 steps unsampled on 2026-11-23) is not
// trusted: the gap may be at most maxGap steps.
static SweepResult analyzeSweep(const SweepSample *raw, int n, float level, float maxGap) {
    SweepResult res;
    if (n < 4) return res;
    static SweepSample s[SWEEP_MAX_SAMPLES];
    int m = dedupeSorted(raw, n, s);
    res.lo = raw[0].pos; res.hi = raw[0].pos;
    for (int i = 0; i < n; i++) { res.lo = min(res.lo, raw[i].pos); res.hi = max(res.hi, raw[i].pos); }
    for (int i = 0; i < m; i++) res.minSwr = min(res.minSwr, s[i].swr);
    float floorSum = 0; int floorN = 0;
    for (int i = 0; i < m; i++) {
        if (s[i].swr <= res.minSwr + 0.05f) { floorSum += s[i].pos; floorN++; }
    }
    res.floorCentre = floorSum / floorN;

    // index of the first floor sample from the left and the last from the right
    int iLeft = -1, iRight = -1;
    for (int i = 0; i < m; i++) if (s[i].swr <= res.minSwr + 0.05f) { if (iLeft < 0) iLeft = i; iRight = i; }

    // Lower flank: walk down from the floor until SWR reaches the level.
    for (int i = iLeft; i > 0; i--) {
        if (s[i - 1].swr >= level && s[i].swr < level) {
            if (largestGap(raw, n, s[i - 1].pos, s[i].pos) > maxGap) break;
            float t = (level - s[i].swr) / (s[i - 1].swr - s[i].swr);
            res.xL = s[i].pos + t * (s[i - 1].pos - s[i].pos);
            res.hasL = true;
            break;
        }
    }
    // Upper flank: walk up from the floor.
    for (int i = iRight; i < m - 1; i++) {
        if (s[i + 1].swr >= level && s[i].swr < level) {
            if (largestGap(raw, n, s[i].pos, s[i + 1].pos) > maxGap) break;
            float t = (level - s[i].swr) / (s[i + 1].swr - s[i].swr);
            res.xR = s[i].pos + t * (s[i + 1].pos - s[i].pos);
            res.hasR = true;
            break;
        }
    }
    if (res.hasR && !res.hasL)      res.edge = -1;   // only the upper flank: dip is lower
    else if (res.hasL && !res.hasR) res.edge = +1;
    else if (!res.hasL && !res.hasR && m >= 2) {
        // no crossing at all: the lower SWR end tells the direction
        res.edge = (s[0].swr < s[m - 1].swr) ? -1 : +1;
        if (res.minSwr < level) res.edge = 0;  // whole window inside the dip
    }
    return res;
}

// Combine the four flank crossings of an up and a down sweep.  The meter
// lag (and backlash) shifts every up crossing by +d and every down crossing
// by -d, so the average of all four is the true centre.  With three of
// them, d follows from the complete pair.  Returns true with `centre`.
static bool combineSweeps(SweepResult u, SweepResult d, float &centre, bool &biased) {
    biased = false;
    int have = u.hasL + u.hasR + d.hasL + d.hasR;
    if (have == 3) {
        if (!u.hasL) { u.xL = d.xL + (u.xR - d.xR); u.hasL = true; }
        else if (!u.hasR) { u.xR = d.xR + (u.xL - d.xL); u.hasR = true; }
        else if (!d.hasL) { d.xL = u.xL - (u.xR - d.xR); d.hasL = true; }
        else { d.xR = u.xR - (u.xL - d.xL); d.hasR = true; }
        have = 4;
    }
    if (have == 4) { centre = (u.xL + u.xR + d.xL + d.xR) / 4; return true; }
    // one direction complete: lag not cancelled
    if (u.hasL && u.hasR) { centre = (u.xL + u.xR) / 2; biased = true; return true; }
    if (d.hasL && d.hasR) { centre = (d.xL + d.xR) / 2; biased = true; return true; }
    return false;
}

// Which way does SWR fall across a sweep?  Least-squares slope of the raw
// readings: -1 towards lower positions, +1 towards higher, 0 if flat.
static int fallingDirection(const SweepSample *raw, int n) {
    if (n < 4) return 0;
    float mx = 0, my = 0;
    for (int i = 0; i < n; i++) { mx += raw[i].pos; my += raw[i].swr; }
    mx /= n; my /= n;
    float sxx = 0, sxy = 0;
    for (int i = 0; i < n; i++) { sxx += (raw[i].pos - mx) * (raw[i].pos - mx); sxy += (raw[i].pos - mx) * (raw[i].swr - my); }
    if (sxx <= 0) return 0;
    float span = sxy / sxx * (sqrtf(sxx / n) * 3.4f);   // SWR change across the window
    if (fabsf(span) < 0.05f) return 0;
    return span > 0 ? -1 : +1;
}

// One SWR reading on a single short carrier at the current position.
static float measureSwrOnce(bool &unkeyed) {
    float swr = -1, power = 0;
    setTransmitByWfweb(true);
    unsigned long deadline = millis() + 3000;
    tuneDelay(TUNE_KEYUP_SETTLE_MS);
    float best[3]; int n = 0;
    while (n < 3 && millis() < deadline) {
        if (readMeters(swr, power) && power >= TUNE_MIN_POWER) best[n++] = swr;
        tuneDelay(60);
    }
    unkeyed = pttOffVerified();
    if (n == 0) return -1;
    // median of up to three
    if (n == 3) {
        float a = best[0], b = best[1], c = best[2];
        return max(min(a, b), min(max(a, b), c));
    }
    return best[0];
}

// Kept for API compatibility: one carrier, one SWR reading.
float transmitAndReturnSWRByWfweb() {
    bool unkeyed;
    return measureSwrOnce(unkeyed);
}

// ─────────────────────────────────────────────────────────────────────────────
// findMinimumSWRByWfweb()
//
//   measureOnly  — just read SWR at the current position (one short carrier)
//   save         — persist the result as a memory (off for testing)
//   preposition  — jump to the nearest memory / interpolation first
//
// Returns the final SWR, the best SWR seen if no centre was found, 0 if the
// radio is unreachable, or -1 if the radio produced no RF power.
// ─────────────────────────────────────────────────────────────────────────────
float findMinimumSWRByWfweb(bool measureOnly, bool save, bool preposition) {
    unsigned long tTotal = millis();
    tuneReport = "";
    tuneOutcome = "";
    liveUpN = liveDownN = 0;
    tuneWindowLo = tuneWindowHi = 0;
    tuneLevel = 0; tuneCentre = -1; tuneCarrierMs = 0;
    tuneXL[0] = tuneXL[1] = tuneXR[0] = tuneXR[1] = NAN;
    sweepUpN = sweepDownN = 0;  // diagnostics show only this tune's sweeps
    report("start pos=" + String(stepper.currentPosition()) + " freq=" + String(currentFrequency)
           + " kHz measureOnly=" + String(measureOnly) + " save=" + String(save)
           + " preposition=" + String(preposition));

    // ── 1. Confirm radio is reachable; save current mode / power ─────────────
    String    savedMode   = "";
    u_int16_t savedFilter = 1;
    float     savedPower  = -1;
    {
        String payload;
        int httpCode = httpGet(wfweb_base_url + "/status", payload, 2000);
        if (httpCode == 200) {
            savedMode   = extractJsonString(payload, "mode");
            savedFilter = (u_int16_t)extractJsonFloat(payload, "filter");
            savedPower  = extractJsonFloat(payload, "rfPower") / 255.0f;
        }
    }
    if (savedMode.isEmpty() || savedPower < 0) {
        report("ERROR: radio not reachable");
        tuneOutcome = "radio unreachable";
        return 0;
    }
    // Never key over the operator.
    {
        String payload;
        if (httpGet(wfweb_base_url + "/ptt", payload, 1000) == 200 &&
            extractJsonBool(payload, "transmitting")) {
            report("radio is transmitting, tune refused");
            tuneOutcome = "radio transmitting";
            return 0;
        }
    }
    // Tune (and save) at the frequency the radio is actually on.
    {
        String payload;
        if (httpGet(wfweb_base_url + "/frequency", payload, 1000) == 200) {
            uint32_t khz = (uint32_t)(extractJsonFloat(payload, "hz") / 1000.0f + 0.5f);
            if (khz > 0 && khz != currentFrequency) {
                report("radio is on " + String(khz) + " kHz (controller had "
                       + String(currentFrequency) + "), tuning there");
                currentFrequency = khz;
            }
        }
    }

    tuneKhz = currentFrequency;
    if (!measureOnly && !inTuneRange(tuneKhz)) {
        report(String(tuneKhz) + " kHz is outside the loop's range (" + String(tuneRangeLo()) + "-"
               + String(tuneRangeHi()) + " kHz), tune refused");
        tuneOutcome = "out of range";
        return 0;
    }

    // ── 3. Low-power carrier settings ─────────────────────────────────────────
    setModeByWfweb(TUNE_MODE, TUNE_FILTER);
    setPowerByWfweb(TUNE_POWER);

    bool  unkeyed = true;      // PTT-off confirmed
    bool  notReady = false;    // radio did not confirm the tune settings
    float result = -1;
    long  bestPos = stepper.currentPosition();
    bool  found = false;
    bool  alreadyTuned = false;   // SWR was already at the bottom of the dip
    bool  powerStepFailed = false; // a power step did not complete (the earlier result stands)
    float dipWidth = -1;   // measured dip width at the crossing level, for learning

    if (measureOnly) {
        if (readyToKey()) result = measureSwrOnce(unkeyed); else notReady = true;
    } else {
        // ── 4. Keyed sweeps ───────────────────────────────────────────────────
        long  startPos = stepper.currentPosition();
        long  centre0 = startPos;
        float bestSeen = 99;
        long  bestSeenPos = startPos;   // floor centre of the lowest sweep
        bool  noRf = false;
        unsigned long carrierBefore = 0, keyTime = 0, deadline = 0;
        bool  keyed = false;
        unsigned long pairTime = 0;
        long  measureW = learnedHalfWindow(currentFrequency);  // window that fits the dip
        long  W = measureW;                                    // window of the next pair

        auto key = [&]() -> bool {
            if (!readyToKey()) { notReady = true; return false; }
            setTransmitByWfweb(true);
            keyed = true;
            keyTime = millis();
            deadline = keyTime + TUNE_MAX_CARRIER_MS - carrierBefore;
            tuneDelay(TUNE_KEYUP_SETTLE_MS);
            return true;
        };
        auto unkey = [&]() {
            if (!keyed) return;
            unkeyed = pttOffVerified();
            keyed = false;
            carrierBefore += millis() - keyTime;
        };
        // SWR where the motor is.  The IC-7300 reads a flat 1.00 across the
        // bottom of the dip (~+/-15 steps on 160 m), so a sweep could not
        // improve a reading at or below TUNE_SKIP_SWR.
        auto readHere = [&]() -> float {
            float swr, power, r[3];
            int n = 0, noPowerReads = 0;
            for (int i = 0; i < 6 && n < 3; i++) {
                if (readMeters(swr, power)) {
                    if (power > TUNE_MAX_POWER) {
                        unkey();
                        notReady = true;
                        report("ERROR: " + String(power, 0) + " W while tuning, stopped");
                        return -1;
                    }
                    if (power >= TUNE_MIN_POWER) r[n++] = swr; else noPowerReads++;
                }
                tuneDelay(60);
            }
            if (n == 0 && noPowerReads > 0) noRf = true;
            if (n < 3) return -1;
            float m = max(min(r[0], r[1]), min(max(r[0], r[1]), r[2]));
            report("SWR " + String(m, 2) + " at " + String(stepper.currentPosition()));
            if (m <= TUNE_SKIP_SWR) {
                alreadyTuned = found = true;
                result = m;
                bestPos = stepper.currentPosition();
                report("already tuned, sweep skipped");
            }
            return m;
        };

        // Power step: tune power of this band, never above the radio's own setting.
        int  band = bandOf(tuneKhz);
        int  topWatts = min(tunePowerWatts(band), (int)lroundf(savedPower * 100.0f));
        long warmShift = 0;
        bool shiftKnown = topWatts > TUNE_BASE_WATTS + 1 && warmShiftKnown(band, warmShift);

        if (key()) {
            float swr0 = readHere();
            const char *why;
            long target = preposition ? positionForFrequency(currentFrequency, &why) : -1;
            // Memories of this band hold the warm position: the cold dip is
            // lower by the shift.  A motor parked on the memory goes there
            // unless the antenna is still warm (SWR good where it is).
            bool parked = false;
            if (target >= 0 && shiftKnown && warmShift > TRIM_SETTLED_STEPS) {
                parked = labs(startPos - target) <= TRIM_SETTLED_STEPS;
                target = max(0L, target - warmShift);
            }
            if (!found && !noRf && !notReady && !tuneAbortRequested && target >= 0 && target != startPos &&
                (swr0 < 0 || swr0 >= TUNE_MAX_DIP_SWR || parked)) {
                // Not near the dip.  Move without a carrier: it may be a long way.
                unkey();
                if (unkeyed) {
                    report("pre-position to " + String(target) + " (" + why
                           + (shiftKnown && warmShift > TRIM_SETTLED_STEPS ? ", less the warm shift of " + String(warmShift) : "") + ")");
                    long parkedAt = startPos;
                    tuneMoveFromBelow(target);
                    startPos = centre0 = bestSeenPos = bestPos = target;
                    float swr1 = (!tuneAbortRequested && key()) ? readHere() : -1;
                    // The memory was not a warm position after all (saved by
                    // a 4 W tune): SWR is worse down here.  Go back and
                    // search from where the motor was parked (seen on 1917
                    // kHz, 2026-12-05: 1.86 parked, 4.24 after moving down).
                    if (parked && swr0 > 0 && swr1 > swr0 && keyed && !found && !noRf && !notReady && !tuneAbortRequested) {
                        unkey();
                        if (unkeyed) {
                            report("  worse here, back to " + String(parkedAt));
                            tuneMoveFromBelow(parkedAt);
                            startPos = centre0 = bestSeenPos = bestPos = parkedAt;
                            if (!tuneAbortRequested && key()) readHere();
                        }
                    }
                }
            }
        }

        for (int attempt = 0; attempt < TUNE_MAX_SWEEPS && keyed && !found && !noRf && !tuneAbortRequested; attempt++) {
            long lo = constrain(centre0 - W, 0L, (long)stepper_endstop_steps);
            long hi = constrain(centre0 + W, 0L, (long)stepper_endstop_steps);
            tuneMoveToPosition(lo);
            // The meter lags: let it catch up with the jump to the window
            // edge, or its first readings describe where the motor came from
            // (that faked flanks and wrong centres).
            tuneDelay(TUNE_KEYUP_SETTLE_MS);
            if (tuneAbortRequested) break;
            unsigned long tSweep = millis();
            tuneWindowLo = lo; tuneWindowHi = hi;
            liveDownN = 0;
            int nUp = sweepCollect(hi, W, sweepUp, deadline, &liveUpN);
            int nDown = (nUp >= 0) ? sweepCollect(lo, W, sweepDown, deadline, &liveDownN) : nUp;
            stepper_set_motion(motionMaxSpeed, motionAcceleration);  // restore profile
            pairTime = millis() - tSweep;
            if (nUp == -3 || nDown == -3) { noRf = true; break; }
            if (nUp == -4 || nDown == -4 || tuneAbortRequested) break;
            if (nUp < 0 || nDown < 0) {
                report("sweep " + String(attempt) + " aborted (" + String(min(nUp, nDown)) + ")");
                break;
            }
            memcpy(lastUp, sweepUp, sizeof(SweepSample) * nUp);
            memcpy(lastDown, sweepDown, sizeof(SweepSample) * nDown);
            sweepUpN = nUp; sweepDownN = nDown;

            // Crossing level: a little above the bottom of the dip (the
            // IC-7300 reads a flat 1.00 there), but low enough that both
            // flanks reach it inside the window.
            float minAll = 99, maxAll = 0;
            for (int i = 0; i < nUp; i++)   { minAll = min(minAll, sweepUp[i].swr);   maxAll = max(maxAll, sweepUp[i].swr); }
            for (int i = 0; i < nDown; i++) { minAll = min(minAll, sweepDown[i].swr); maxAll = max(maxAll, sweepDown[i].swr); }
            float level = minAll + TUNE_CROSSING_ABOVE_MIN;
            // readings normally come every ~0.17 W steps (speed scales with W)
            float maxGap = 0.4f * W;
            SweepResult u = analyzeSweep(sweepUp, nUp, level, maxGap);
            SweepResult d = analyzeSweep(sweepDown, nDown, level, maxGap);
            float c; bool biased;
            bool ok = combineSweeps(u, d, c, biased) && minAll < TUNE_MAX_DIP_SWR;
            tuneLevel = level;
            tuneXL[0] = u.hasL ? u.xL : NAN; tuneXR[0] = u.hasR ? u.xR : NAN;
            tuneXL[1] = d.hasL ? d.xL : NAN; tuneXR[1] = d.hasR ? d.xR : NAN;
            tuneCentre = ok ? c : -1;
            String crossings = String(u.hasL ? String(u.xL, 1) : "-") + "/" + String(u.hasR ? String(u.xR, 1) : "-")
                             + " down " + String(d.hasL ? String(d.xL, 1) : "-") + "/" + String(d.hasR ? String(d.xR, 1) : "-");
            report("sweep " + String(attempt) + " window " + String(lo) + ".." + String(hi)
                   + " samples " + String(nUp) + "/" + String(nDown)
                   + " in " + String(pairTime) + " ms, level " + String(level, 2)
                   + " crossings up " + crossings
                   + (ok ? " -> centre " + String(c, 1) + (biased ? " (one direction)" : "") : ""));
            if (u.minSwr < bestSeen) { bestSeen = u.minSwr; bestSeenPos = lroundf(u.floorCentre); }
            if (d.minSwr < bestSeen) { bestSeen = d.minSwr; bestSeenPos = lroundf(d.floorCentre); }

            bool lastChance = attempt == TUNE_MAX_SWEEPS - 1 ||
                              millis() + pairTime + 1500 > deadline;
            // A centre from a window much wider than the dip rests on too
            // few readings (the sweep was fast): sweep again around it with
            // a window that fits.
            if (ok) {
                float wSum = 0; int wN = 0;
                if (u.hasL && u.hasR) { wSum += u.xR - u.xL; wN++; }
                if (d.hasL && d.hasR) { wSum += d.xR - d.xL; wN++; }
                if (wN && W > 3 * wSum / wN) {
                    if (lastChance) {
                        ok = false;
                        report("  window too coarse for the dip, not trusted");
                    } else {
                        measureW = constrain(lroundf(1.5f * wSum / wN), TUNE_MIN_HALF_WINDOW, TUNE_MAX_HALF_WINDOW);
                        W = measureW;
                        centre0 = lroundf(c);
                        report("  next: window too coarse, refine at " + String(centre0) + " +/- " + String(W));
                        continue;
                    }
                }
            }
            if (ok && (!biased || lastChance)) {
                bestPos = lroundf(c);
                found = true;
                if (biased) report("single-direction result (lag not cancelled)");
                // Dip width at the crossing level, from the complete sweeps.
                float wSum = 0; int wN = 0;
                if (u.hasL && u.hasR) { wSum += u.xR - u.xL; wN++; }
                if (d.hasL && d.hasR) { wSum += d.xR - d.xL; wN++; }
                if (wN) dipWidth = wSum / wN;
                break;
            }
            if (lastChance) break;

            // Choose the next window.  Every flank crossing seen tells where
            // the dip is: it lies on the low-SWR side of it, about a third of
            // the measuring window away (the window is 1.5x the dip width).
            float next;
            int nL = u.hasL + d.hasL, nR = u.hasR + d.hasR;
            float xL = nL ? ((u.hasL ? u.xL : 0) + (d.hasL ? d.xL : 0)) / nL : 0;
            float xR = nR ? ((u.hasR ? u.xR : 0) + (d.hasR ? d.xR : 0)) / nR : 0;
            float floorC = (u.minSwr <= d.minSwr) ? u.floorCentre : d.floorCentre;
            int edge = (u.edge == d.edge) ? u.edge : (u.edge != 0 ? u.edge : d.edge);
            bool floorAtEdge = floorC - lo < W / 4 || hi - floorC < W / 4;
            String why;
            if (ok) {
                next = c; W = measureW; why = "one-direction centre";
            } else if (minAll >= TUNE_MAX_DIP_SWR || floorAtEdge) {
                // The bottom is outside the window (a misleading memory):
                // turn towards the lower SWR until it rises again past a
                // dip, like an operator does, then measure around the
                // lowest point.  Unknown direction: try up, and reverse if
                // SWR only grows.
                // Direction: where the lowest readings are; when SWR is
                // nearly flat (far off, meter compressed) the slope of both
                // sweeps, if they agree; otherwise try up first.
                int dir;
                int du = fallingDirection(sweepUp, nUp), dd = fallingDirection(sweepDown, nDown);
                if (maxAll - minAll >= 0.3f) dir = (hi - floorC < floorC - lo) ? +1 : -1;
                else if (du != 0 && du == dd) dir = du;
                else dir = +1;
                int n = 0;
                bool wrongWay = false;
                for (int turn = 0; turn < 2; turn++) {
                    long far = startPos + dir * TUNE_MAX_SEARCH;
                    tuneDelay(TUNE_KEYUP_SETTLE_MS);
                    tuneWindowLo = min(stepper.currentPosition(), far);
                    tuneWindowHi = max(stepper.currentPosition(), far);
                    liveDownN = 0;
                    wrongWay = false;
                    n = sweepCollect(far, measureW, sweepUp, deadline, &liveUpN, true, &wrongWay);
                    if (n < 0 || !wrongWay || turn == 1) break;
                    report("  descent " + String(dir > 0 ? "up" : "down") + ": SWR only rises, reversing");
                    dir = -dir;
                }
                stepper_set_motion(motionMaxSpeed, motionAcceleration);
                if (n == -3) { noRf = true; break; }
                if (n < 0 || tuneAbortRequested) { report("  descent aborted (" + String(n) + ")"); break; }
                float low = 99;
                for (int i = 0; i < n; i++) low = min(low, sweepUp[i].swr);
                long p0 = -1, p1 = -1;
                for (int i = 0; i < n; i++) if (sweepUp[i].swr <= low + 0.05f) { if (p0 < 0) p0 = sweepUp[i].pos; p1 = sweepUp[i].pos; }
                float speed = TUNE_SWEEP_SPEED * measureW / TUNE_SWEEP_HALF_WINDOW * TUNE_DESCENT_SPEEDUP;
                float lowPos = (p0 + p1) / 2.0f - dir * TUNE_METER_LAG_S * speed;
                report("  descent " + String(dir > 0 ? "up" : "down") + " to " + String(stepper.currentPosition())
                       + ": lowest SWR " + String(low, 2) + " at " + String(lowPos, 0));
                if (low < bestSeen) { bestSeen = low; bestSeenPos = lroundf(lowPos); }
                if (low >= TUNE_MAX_DIP_SWR) { report("  no dip found"); break; }
                next = lowPos; W = measureW; why = "descent";
            } else if (nL && nR) {
                // both flanks, but from different sweeps that do not pair up
                next = (xL + xR) / 2; W = measureW; why = "flanks from different sweeps";
            } else if (nL) {
                // low SWR from the flank to the window end: the dip is at
                // least that wide
                measureW = constrain(max(measureW, lroundf(1.5f * (hi - xL))), TUNE_MIN_HALF_WINDOW, TUNE_MAX_HALF_WINDOW);
                next = xL + measureW / 2.0f; W = measureW; why = "lower flank only";
            } else if (nR) {
                measureW = constrain(max(measureW, lroundf(1.5f * (xR - lo))), TUNE_MIN_HALF_WINDOW, TUNE_MAX_HALF_WINDOW);
                next = xR - measureW / 2.0f; W = measureW; why = "upper flank only";
            } else if (minAll < 1.5f) {
                // low SWR all along: the dip is wider than the window
                measureW = min(lroundf(measureW * 2.5f), TUNE_MAX_HALF_WINDOW);
                W = measureW; next = floorC; why = "inside a wider dip, widening";
            } else if (maxAll - minAll >= 0.3f && edge != 0) {
                next = centre0 + edge * W; W = measureW; why = "SWR falling towards the edge";
            } else {
                // meter pinned high everywhere: no direction, search wider
                W = min(W * 3, TUNE_MAX_HALF_WINDOW); next = startPos; why = "no dip in sight, searching";
            }
            centre0 = constrain(lroundf(next), startPos - TUNE_MAX_SEARCH, startPos + TUNE_MAX_SEARCH);
            report("  next: " + why + ", window " + String(centre0) + " +/- " + String(W));
        }

        // ── 5. Go to the centre (from below) and confirm while still keyed ────
        if (found && keyed && !alreadyTuned && millis() < deadline && !tuneAbortRequested) {
            bestPos = constrain(bestPos, 0L, (long)stepper_endstop_steps);
            tuneMoveFromBelow(bestPos);
            tuneDelay(TUNE_KEYUP_SETTLE_MS);
            float swr, power; float r[3]; int n = 0;
            for (int i = 0; i < 6 && n < 3 && millis() < deadline; i++) {
                if (readMeters(swr, power) && power >= TUNE_MIN_POWER) r[n++] = swr;
                tuneDelay(60);
            }
            if (n == 3)      result = max(min(r[0], r[1]), min(max(r[0], r[1]), r[2]));
            else if (n > 0)  result = r[0];
        }
        // ── 5b. Power steps (see 7 in the description above) ──────────────────
        if (found && result > 0 && result <= TUNE_TARGET_SWR && topWatts > TUNE_BASE_WATTS + 1 &&
            !noRf && !notReady && !tuneAbortRequested) {
            int steps[1] = {topWatts}, nSteps = 1;
            for (int si = 0; si < nSteps && !powerStepFailed && !tuneAbortRequested; si++) {
                int watts = steps[si];
                int rf = (int)lroundf(watts * 2.55f);
                String at = " at " + String(watts) + " W";
                auto fail = [&](const String& why) { report("power step" + at + " failed: " + why); powerStepFailed = true; };
                unkey();
                if (!unkeyed) break;
                setPowerByWfweb(rf / 255.0f);
                if (!readyToKey(rf)) { if (!tuneAbortRequested) fail("the radio did not confirm the power"); break; }
                setTransmitByWfweb(true);
                keyed = true;
                keyTime = millis();
                deadline = keyTime + TRIM_MAX_CARRIER_MS;
                tuneDelay(TUNE_KEYUP_SETTLE_MS);

                // median of three readings; `limit` W or more means the power is not what was set
                auto readMedian = [&](float limit) -> float {
                    float swr, power, r[3];
                    int n = 0;
                    for (int i = 0; i < 6 && n < 3 && millis() < deadline; i++) {
                        if (readMeters(swr, power)) {
                            if (power > limit) return -2;
                            if (power >= TUNE_MIN_POWER) r[n++] = swr;
                        }
                        tuneDelay(60);
                    }
                    if (n < 3) return -1;
                    return max(min(r[0], r[1]), min(max(r[0], r[1]), r[2]));
                };
                float limit = watts * 1.3f + 10;

                // Follow the dip while the antenna warms up: it only moves
                // up, so a rising SWR means the motor has to step up too.
                // This keeps SWR low, so the radio stays at full power and
                // the antenna really warms up, and it leaves the motor near
                // the dip.  It does not have to be exact: the sweep is.
                long cold = stepper.currentPosition();
                long cap = constrain(cold + TRIM_FOLLOW_MAX_STEPS, 0L, (long)stepper_endstop_steps);
                bool tooMuch = false;
                int readings = 0;
                float firstSwr = 0;
                unsigned long highSince = 0;   // SWR at or above TRIM_MAX_START_SWR since then
                bool tooHigh = false;
                while (millis() - keyTime < TRIM_WARMUP_MS && millis() < deadline && !tuneAbortRequested) {
                    float swr, power;
                    bool moved = false;
                    if (readMeters(swr, power) && power >= TUNE_MIN_POWER) {
                        if (power > limit) { tooMuch = true; break; }
                        if (readings++ == 0) firstSwr = swr;
                        if (swr < TRIM_MAX_START_SWR) highSince = 0;
                        else if (!highSince) highSince = millis();
                        else if (millis() - highSince > TRIM_MAX_HIGH_SWR_MS) { tooHigh = true; break; }
                        long cur = stepper.currentPosition();
                        if (swr >= TRIM_FOLLOW_SWR && cur < cap) {
                            tuneMoveToPosition(min(cap, cur + (swr >= 2.5f ? 8L : swr >= 1.8f ? 6L : 4L)));  // further behind: bigger steps
                            moved = true;
                        }
                    }
                    // after a step, wait for a reading that has seen it
                    tuneDelay(moved ? 250 : 100);
                }
                if (tuneAbortRequested) break;
                if (tooMuch) { fail("more power than set"); break; }
                if (tooHigh) { fail("SWR stayed too high while following the dip"); break; }
                if (readings == 0) { fail("no SWR reading"); break; }
                long followed = stepper.currentPosition() - cold;
                report("SWR " + String(firstSwr, 2) + at + " when keyed, followed the dip " + String(followed) + " steps while warming up");

                // The dip now stands still.  Down to the lower flank, then one
                // slow pass up through the dip to the upper flank.
                long c0 = stepper.currentPosition();
                long lo = constrain(c0 - 2 * measureW, 0L, (long)stepper_endstop_steps);
                long hi = constrain(c0 + 2 * measureW, 0L, (long)stepper_endstop_steps);
                long speedW = min(measureW, TRIM_SPEED_WINDOW);
                liveUpN = liveDownN = 0;
                int nPre = sweepCollect(lo, speedW, sweepDown, deadline, &liveDownN, false, nullptr, TRIM_STOP_SWR);
                int nUp = nPre;
                liveDownN = 0;
                if (nPre >= 0) {
                    tuneDelay(TUNE_KEYUP_SETTLE_MS);
                    tuneWindowLo = stepper.currentPosition();
                    nUp = sweepCollect(hi, speedW, sweepUp, deadline, &liveUpN, false, nullptr, TRIM_STOP_SWR);
                    tuneWindowHi = stepper.currentPosition();
                }
                stepper_set_motion(motionMaxSpeed, motionAcceleration);  // restore profile
                if (nUp == -4 || tuneAbortRequested) break;
                if (nUp < 0) { fail(nUp == -3 ? "no RF power" : nUp == -1 ? "ran out of carrier time" : "meter not answering"); break; }
                memcpy(lastUp, sweepUp, sizeof(SweepSample) * nUp);
                sweepUpN = nUp; sweepDownN = 0;

                float minAll = 99;
                for (int i = 0; i < nUp; i++) minAll = min(minAll, sweepUp[i].swr);
                float level = min(minAll + TUNE_CROSSING_ABOVE_MIN, TRIM_STOP_SWR - 0.1f);
                SweepResult u = analyzeSweep(sweepUp, nUp, level, 0.4f * speedW);
                // At power the bottom of the dip does not always read 1.00.
                float accept = min(max(TUNE_TARGET_SWR, minAll + TRIM_CONFIRM_ABOVE_MIN), TRIM_MAX_CONFIRM_SWR);
                bool ok = u.hasL && u.hasR && minAll <= accept;
                // One direction only: the readings lag the motor by a known
                // amount at this speed.
                float c = ok ? (u.xL + u.xR) / 2 - TRIM_UP_PASS_LAG_STEPS : 0;
                tuneLevel = level;
                tuneXL[0] = u.hasL ? u.xL : NAN; tuneXR[0] = u.hasR ? u.xR : NAN;
                tuneXL[1] = tuneXR[1] = NAN;
                report("power step" + at + " samples " + String(nUp) + ", level " + String(level, 2) + " crossings "
                       + (u.hasL ? String(u.xL, 1) : "-") + "/" + (u.hasR ? String(u.xR, 1) : "-")
                       + (ok ? " -> centre " + String(c, 1) + " (" + String(c - cold, 1) + " above the 4 W centre)" : ""));
                if (!ok) { fail("flanks not found"); break; }
                if (millis() >= deadline) { fail("ran out of carrier time"); break; }
                long centre = constrain(lroundf(c), 0L, (long)stepper_endstop_steps);
                tuneMoveFromBelow(centre);
                tuneDelay(TUNE_KEYUP_SETTLE_MS);
                float final = readMedian(limit);
                if (tuneAbortRequested) break;
                report("SWR " + String(final, 2) + at + " at " + String(centre));
                // From a colder start the antenna is still warming up after the
                // pass (2026-12-05, 1840 kHz: the 4 W centre was 74 steps below
                // the pass centre, and the dip rose about 10 more before the
                // confirmation, which read 1.32).  The dip only moves up, and
                // the motor arrived from below: follow it in small steps up for
                // as long as SWR improves.
                long settled = centre;
                while (final > accept && centre < settled + TRIM_SETTLE_MAX_STEPS &&
                       centre + TRIM_SETTLE_STEP <= (long)stepper_endstop_steps &&
                       millis() < deadline && !tuneAbortRequested) {
                    tuneMoveToPosition(centre + TRIM_SETTLE_STEP);
                    tuneDelay(250);
                    float next = readMedian(limit);
                    if (next <= 0) { final = next; break; }
                    if (next > final + 0.05f) {   // past the dip: one step back was better
                        tuneMoveFromBelow(centre);
                        break;
                    }
                    centre += TRIM_SETTLE_STEP;
                    final = next;
                }
                if (tuneAbortRequested) break;
                if (centre != settled) {
                    c = centre;
                    report("still warming up: followed the dip " + String(centre - settled) + " more steps, SWR "
                           + String(final, 2) + " at " + String(centre));
                }
                // A position at power with a usable SWR is kept even when it
                // misses the target: the 4 W centre is far worse at this power.
                // Above TUNE_TARGET_SWR it is not saved as a memory.
                if (final <= 0 || final > max(accept, TRIM_MAX_CONFIRM_SWR)) { fail("SWR " + String(final, 2) + " at the new centre"); break; }
                tuneCentre = c;
                bestPos = centre;
                result = final;
                alreadyTuned = false;   // a centre was measured after all
                // Remember roughly how far the dip moves on this band (it
                // differs across the band: 27 steps at 1840 kHz, 66 at 1811).
                // Only used to find the cold dip again before the next tune.
                long measured = centre - cold;
                long learned = shiftKnown ? lroundf((3 * warmShift + measured) / 4.0f) : measured;
                if (!shiftKnown || learned != warmShift) storeLong(("hot" + String(band)).c_str(), learned);
            }
            if (powerStepFailed) {
                // back to the 4 W centre, without a carrier
                unkey();
                if (unkeyed && stepper.currentPosition() != bestPos) tuneMoveFromBelow(bestPos);
            }
        }
        unkey();
        tuneCarrierMs = carrierBefore;
        report("carrier time " + String(tuneCarrierMs) + " ms");
        if (tuneAbortRequested) {
            report("aborted by the operator");
            found = alreadyTuned = false;
            result = -1;
        } else if (noRf) {
            report("ERROR: no RF power while keyed (radio not transmitting?)");
            result = -1;
            if (stepper.currentPosition() != startPos) tuneMoveFromBelow(startPos);
            bestPos = startPos;
        } else if (notReady || !unkeyed) {
            found = alreadyTuned = false;
            result = -1;
        } else if (result < 0) {
            // No centre (or no confirmation): never leave the motor where the
            // last sweep happened to end.  Go to the lowest SWR seen if it was
            // a real dip, otherwise back to where the tune started.
            found = false;
            bestPos = (bestSeen < 1.5f) ? bestSeenPos : startPos;
            report(String("dip not found, moving to ") + (bestSeen < 1.5f ? "lowest SWR seen " : "start ")
                   + String(bestPos));
            tuneMoveFromBelow(bestPos);
            result = (bestSeen < 99) ? bestSeen : -1;
        }
    }

    // ── 6. Restore radio (and check it took) ──────────────────────────────────
    int wantPower = (int)lroundf(savedPower * 255.0f);
    // Never turn the power back up while the radio may still be keyed.
    if (!unkeyed) unkeyed = pttOffVerified();
    if (!unkeyed) report("ERROR: PTT off not confirmed, radio left at tune power");
    for (int attempt = 0; attempt < 3 && unkeyed; attempt++) {
        setModeByWfweb(savedMode, savedFilter);
        setPowerByWfweb(savedPower);
        tuneDelay(250);
        String payload;
        if (httpGet(wfweb_base_url + "/status", payload, 1500) == 200 &&
            extractJsonString(payload, "mode") == savedMode &&
            (int)extractJsonFloat(payload, "rfPower") == wantPower) {
            break;
        }
        report("radio restore not confirmed, retrying");
    }

    // ── 7. Persist (only a confirmed good result) ─────────────────────────────
    if (!measureOnly && found && !alreadyTuned && !powerStepFailed && save && result > 0 && result <= TUNE_TARGET_SWR) {
        if (dipWidth > 0) learnHalfWindow(currentFrequency, dipWidth);
        String note;
        saveTunedMemory(bestPos, currentFrequency, TUNE_MEMORY_AVERAGE_WINDOW, learnedHalfWindow(currentFrequency) / 3, note);
        report(note);
    }
    if (!measureOnly && powerStepFailed && save) report("power step failed, nothing saved");
    if (!measureOnly && alreadyTuned && !powerStepFailed && save) {
        // No centre was measured, only that SWR is good here.  Create a
        // missing memory; update an existing one only if it is off by more
        // than half the dip width (SWR 1.4), so that a good, centred memory
        // is not replaced by a spot near the edge of the flat bottom.
        int nearest = findNearestMemoryByFrequency(currentFrequency, 50);
        bool exists = nearest >= 0 && memoryArray[nearest].khz == currentFrequency;
        long off = exists ? labs(memoryArray[nearest].steps - bestPos) : 0;
        if (exists && off <= learnedHalfWindow(currentFrequency) / 3) {
            report("memory still good (" + String(off) + " steps away), left as it is");
        } else {
            String note;
            saveTunedMemory(bestPos, currentFrequency, 0, learnedHalfWindow(currentFrequency) / 3, note);
            report(note);
        }
    }
    if (!measureOnly && found && result > 0 && result <= TUNE_TARGET_SWR) {
        positionUnsure = false;  // a confirmed SWR dip confirms the position
    }

    if (!measureOnly)                  motorPositionedFor(found ? currentFrequency : 0);

    if (!unkeyed)                      tuneOutcome = "check radio: ptt";
    else if (tuneAbortRequested)       tuneOutcome = "aborted";
    else if (notReady)                 tuneOutcome = "radio not ready";
    else if (measureOnly)              tuneOutcome = result > 0 ? "measured" : "no rf";
    else if (result == -1 && !found)   tuneOutcome = "no rf";
    else if (found && powerStepFailed) tuneOutcome = "power step failed";
    else if (alreadyTuned)             tuneOutcome = "already tuned";
    else if (found)                    tuneOutcome = "ok";
    else                               tuneOutcome = "not found";

    // Keep encoder and programmed position in sync with the motor.
    stepper_programmed_steps = stepper.currentPosition();
    r.resetPosition(stepper_programmed_steps, false);

    report("done pos=" + String(stepper.currentPosition())
           + " centre=" + String(bestPos) + " found=" + String(found)
           + " swr=" + String(result, 2)
           + " total=" + String(millis() - tTotal) + " ms");
    return result;
}


// ─────────────────────────────────────────────────────────────────────────────
// Tune jobs
//
// Every trigger (menu, web page, REST, memory selection) only requests a
// tune; tune_loop() runs it from the main loop once the motor has stopped.
// While it runs, the tuner's waits keep the web server answering (requests
// that would move the motor or edit memories get 409) and the menu button
// aborts the tune.  Running from the main loop instead of inside an HTTP
// handler is what makes serving requests during the tune safe: the ESP32
// WebServer is not re-entrant.
// ─────────────────────────────────────────────────────────────────────────────

static bool     jobMeasureOnly = false, jobSave = true, jobPreposition = true;
static uint32_t jobExpectKhz = 0;          // wait until the radio reports this (0 = any)
static unsigned long jobRequestedAt = 0;
static unsigned long lcdResultUntil = 0;   // when to redraw the tuning screen
static const unsigned long JOB_QSY_TIMEOUT_MS = 5000;

bool tuneOnSelect = true;

bool tuneRunning() { return jobState == JOB_RUNNING; }
bool tuneBusy()    { return jobState != JOB_IDLE; }

bool requestTune(bool measureOnly, bool save, bool preposition, uint32_t expectKhz) {
    if (jobState == JOB_RUNNING) return false;
    // A pending job is simply replaced (e.g. a second memory selected
    // before the first tune started).
    jobMeasureOnly = measureOnly;
    jobSave = save;
    jobPreposition = preposition;
    jobExpectKhz = expectKhz;
    jobRequestedAt = millis();
    jobState = JOB_PENDING;
    report(String("job requested: ") + (measureOnly ? "measure" : "tune")
           + (expectKhz ? " at " + String(expectKhz) + " kHz" : ""));
    return true;
}

bool abortTune() {
    if (jobState == JOB_PENDING) { cancelPendingTune(); return true; }
    if (jobState != JOB_RUNNING) return false;
    tuneAbortRequested = true;
    stepper.stop();
    return true;
}

void cancelPendingTune() {
    if (jobState == JOB_PENDING) {
        jobState = JOB_IDLE;
        tuneOutcome = "cancelled";
        report("pending job cancelled");
    }
}

static void tuneServiceHookImpl() {
    server.handleClient();
    if (button4.pressed()) {           // the menu button aborts a tune
        tuneAbortRequested = true;
        stepper.stop();
    }
}

static void showTuneResultOnLcd() {
    String line1, line2;
    if (tuneOutcome == "ok")              { line1 = "TUNED"; line2 = "SWR " + String(tuneLastResult, 2); }
    else if (tuneOutcome == "already tuned") { line1 = "ALREADY TUNED"; line2 = "SWR " + String(tuneLastResult, 2); }
    else if (tuneOutcome == "power step failed") { line1 = "TUNED LOW POWER"; line2 = "POWER STEP FAIL"; }
    else if (tuneOutcome == "out of range") { line1 = "OUT OF RANGE"; line2 = "TUNE REFUSED"; }
    else if (tuneOutcome == "measured")   { line1 = "SWR " + String(tuneLastResult, 2); }
    else if (tuneOutcome == "not found")  { line1 = "NO DIP FOUND"; if (tuneLastResult > 0) line2 = "BEST SWR " + String(tuneLastResult, 2); }
    else if (tuneOutcome == "aborted")    { line1 = "TUNE ABORTED"; }
    else if (tuneOutcome == "no rf")      { line1 = "NO RF OUTPUT"; line2 = "CHECK RADIO"; }
    else if (tuneOutcome == "radio transmitting") { line1 = "RADIO IS TX"; line2 = "TUNE REFUSED"; }
    else if (tuneOutcome.startsWith("cancelled")) { line1 = "TUNE CANCELLED"; }
    else                                  { line1 = "TUNE FAILED"; line2 = tuneOutcome.substring(0, 16); }
    lcd.clear();
    lcd.setCursor(0, 0); lcd.print(line1);
    lcd.setCursor(0, 1); lcd.print(line2);
    lcdResultUntil = millis() + 3000;
}

static void finishJobWithoutRunning(const String& outcome) {
    jobState = JOB_IDLE;
    tuneOutcome = outcome;
    tuneLastResult = 0;
    report(outcome);
    showTuneResultOnLcd();
}

void tune_loop() {
    if (jobState == JOB_IDLE) {
        if (lcdResultUntil && (long)(millis() - lcdResultUntil) > 0) {
            lcdResultUntil = 0;
            lcd.clear();
            refreshTuningScreen();
            printCapacity();
            printSelectedMemory();
        }
        return;
    }
    if (jobState != JOB_PENDING) return;
    if (stepper.isRunning()) return;            // e.g. still moving to the selected memory
    if (!wfwebActive) { finishJobWithoutRunning("cancelled: radio control off"); return; }

    if (jobExpectKhz) {
        // Only transmit once the radio has really moved to the memory's
        // frequency: never key on the previous band.
        static unsigned long lastPoll = 0;
        if (millis() - lastPoll < 250) return;
        lastPoll = millis();
        String payload;
        uint32_t khz = 0;
        if (httpGet(wfweb_base_url + "/frequency", payload, 800) == 200) {
            khz = (uint32_t)(extractJsonFloat(payload, "hz") / 1000.0f + 0.5f);
        }
        if (khz != jobExpectKhz) {
            if (millis() - jobRequestedAt > JOB_QSY_TIMEOUT_MS) {
                finishJobWithoutRunning("cancelled: radio not on " + String(jobExpectKhz) + " kHz");
            }
            return;
        }
    }

    jobState = JOB_RUNNING;
    tuneAbortRequested = false;
    lcd.clear();
    lcd.setCursor(0, 0); lcd.print(jobMeasureOnly ? "MEASURING SWR" : "TUNING...");
    lcd.setCursor(0, 1); lcd.print("MENU = ABORT");
    tuneServiceHook = tuneServiceHookImpl;
    stepper_wait_hook = tuneServiceHookImpl;

    tuneLastResult = findMinimumSWRByWfweb(jobMeasureOnly, jobSave, jobPreposition);

    tuneServiceHook = nullptr;
    stepper_wait_hook = nullptr;
    jobState = JOB_IDLE;
    showTuneResultOnLcd();
}
