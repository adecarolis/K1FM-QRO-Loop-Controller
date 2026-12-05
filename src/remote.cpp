#include "remote.h"
#include <web_page.h>  // generated from web/index.html by tools/embed_web.py
#include "version.h"
#include <Preferences.h>
#include "automation.h"
#include "menu.h"
#include <Update.h>

WebServer server(80);

// While a tune runs, the tuner keeps serving the web server; requests that
// would move the motor, key the radio or change memories/settings are
// refused with 409 until it finishes.
static bool refuseWhileTuning() {
    if (!tuneRunning()) return false;
    server.send(409, "application/json",
                "{\"status\":\"ERROR\",\"error\":\"tuning in progress\",\"description\":\"Tuning in progress\"}");
    return true;
}

// WiFi credentials and intent, kept for background reconnection.
static String wifiSsid;
static String wifiPassword;
static bool   wifiWanted = false;  // false = AP-only (never configured, or "disconnect" chosen)

// How long the station must stay disconnected before we force a new attempt,
// and the minimum spacing between attempts.  Each attempt scans channels,
// which briefly disturbs the fallback access point, so keep this generous.
static const unsigned long WIFI_RETRY_INTERVAL_MS = 30000;

// The page is static and pre-compressed at build time; everything dynamic
// (version, AP mode, saved SSID, ...) comes from /api/v1/info and friends.
void sendHtml() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", (const char*)WEB_PAGE_GZ, WEB_PAGE_GZ_LEN);
}

void handleAdjustCommand() {
  if (refuseWhileTuning()) return;
  cancelPendingTune();  // a manual move supersedes a pending tune
  String command = server.pathArg(0);

  if (command == "set") {
    uint16_t result = adjustingSet();
    server.send(200, "text/plain", String(result));
  } else if (command == "unset") {
    uint16_t result = adjustingUnset();
    server.send(200, "text/plain", String(result));
  } else if (command == "status") {
    bool status = adjusting;
    server.send(200, "text/plain", status ? "1" : "0");
  } else {
    server.send(400, "text/plain", "Invalid command");
  }
}

void handleDeleteCommand() {
  if (refuseWhileTuning()) return;
  u_int16_t index = server.pathArg(0).toInt();
  if (index < memoryArraySize) {
    #ifdef DEBUG
    Serial.print("Deleting memory at index: ");
    Serial.println(index);
    #endif
    currentMemoryIndex = index;
    deleteMemory();
    server.send(200, "text/plain", "Memory deleted");
  } else {
    server.send(400, "text/plain", "Invalid memory index");
  }
}


void handleSaveCommand() {
  if (refuseWhileTuning()) return;
  u_int32_t khz = server.pathArg(0).toInt();
  u_int16_t steps = server.pathArg(1).toInt();
  #ifdef DEBUG
  Serial.print("Received save command: ");
  Serial.print(khz);
  Serial.print(" ");
  Serial.println(steps);
  #endif
  addMemory(steps, khz);
  server.send(200, "text/plain", "OK");
  refreshTuningScreen();
}

void handleMemoryListCommand() {
  String json = "[";
  for (size_t i = 0; i < memoryArraySize; ++i) {
    json += "{\"index\":";
    json += String(i);
    json += ",\"steps\":";
    json += String(memoryArray[i].steps);
    json += ",\"khz\":";
    json += String(memoryArray[i].khz);
    json += ",\"selected\":";
    json += currentMemoryIndex == i ? "true" : "false";
    json += "}";
    if (i < memoryArraySize - 1) {
      json += ",";
    }
  }
  json += "]";
  server.send(200, "application/json", json);
}

void handleStatusCommand() {
  String json = "{\"currentSteps\":";
  json += String(stepper.currentPosition());
  json += ",\"currentFrequency\":";
  json += String(currentFrequency);
  json += ",\"currentMemory\":";
  json += String(currentMemoryIndex);
  json += ",\"capacity\":\"";
  json += String(calculatePF(stepper.currentPosition()), 2);
  json += "\",\"endstopSteps\":";
  json += String(stepper_endstop_steps);
  json += ",\"rigctldActive\":";
  json += wfwebActive ? "true" : "false";
  json += ",\"automaticMemorySelection\":";
  json += automaticMemorySelection ? "true" : "false";
  json += ",\"positionUnsure\":";
  json += positionUnsure ? "true" : "false";
  json += ",\"moving\":";
  json += stepper.isRunning() ? "true" : "false";
  json += ",\"tuning\":";
  json += tuneBusy() ? "true" : "false";
  json += "}";
  server.send(200, "application/json", json);
}

void handleStepCommand() {
  if (refuseWhileTuning()) return;
  cancelPendingTune();  // a manual move supersedes a pending tune
  String command = server.pathArg(0);
  int step = server.pathArg(1).toInt();
  #ifdef DEBUG
  Serial.print("Received step command: ");
  Serial.print(command);
  Serial.print(" ");
  Serial.println(step);
  #endif
  stepper_keep_enabled();
  if (command == "increase") {
    stepper_programmed_steps = constrain(stepper_programmed_steps + step, 0, stepper_endstop_steps);
    stepper.moveTo(stepper_programmed_steps);
    String json = "{\"status\":\"OK\",\"currentSteps\":";
    json += String(stepper_programmed_steps);
    json += "}";
    server.send(200, "application/json", json);
  } else if (command == "decrease") {
    stepper_programmed_steps = constrain(stepper_programmed_steps - step, 0, stepper_endstop_steps);
    stepper.moveTo(stepper_programmed_steps);
    String json = "{\"status\":\"OK\",\"currentSteps\":";
    json += String(stepper_programmed_steps);
    json += "}";
    server.send(200, "application/json", json);
  } else {
    server.send(400, "application/json", "{\"status\":\"ERROR\",\"description\":\"Invalid step command\"}");
  }
}

void handleMemoryAutoCommand() {
  if (refuseWhileTuning()) return;
  bool command = server.pathArg(0) == "true";
  setAutoMemorySelection(command);
  String json = "{\"status\":\"OK\",\"automaticMemorySelection\":";
  json += automaticMemorySelection ? "true" : "false";
  json += "}";
  server.send(200, "application/json", json);
}

void handleRigctldControlCommand() {
  if (refuseWhileTuning()) return;
  String command = server.pathArg(0);
  if (command == "true") {
    setWfwebActive(true);
  } else if (command == "false") {
    setWfwebActive(false);
  } else {
    server.send(400, "application/json", "{\"status\":\"ERROR\",\"description\":\"Invalid command\"}");
  }
  String json = "{\"status\":\"OK\",\"rigctldActive\":";
  json += wfwebActive ? "true" : "false";
  json += "}";
  server.send(200, "application/json", json);
}

void handleTuningCommand() {
  if (refuseWhileTuning()) return;
  if (!wfwebActive) {
    server.send(400, "application/json", "{\"status\":\"ERROR\",\"description\":\"RIG control not active\"}");
    return;
  }
  // /tune/ tunes, /tune/swr only measures.  The job runs in the background:
  // poll /api/v1/tune/last for its state and result.
  bool measureOnly = server.pathArg(0) == "swr";
  requestTune(measureOnly, true, true, 0);
  server.send(202, "application/json", "{\"status\":\"started\"}");
}

void handleDisconnectWifi() {
  if (refuseWhileTuning()) return;
  preferences.putBool("connect_to_wifi", false);
  server.send(200, "text/html", "<html><body><h1>WiFi Disconnected</h1><p>The controller will restart now.</p></body></html>");
  delay(2000);
  ESP.restart();
}

void handleSetupWifi() {
  if (refuseWhileTuning()) return;
  if (server.method() == HTTP_POST) {
    String newSsid = server.arg("ssid");
    String newPassword = server.arg("password");
    String newWfwebUrl = server.arg("wfweb_url");
    #ifdef DEBUG
    Serial.print("Received WiFi setup: ");
    Serial.print(newSsid);
    Serial.print(" ");
    Serial.print(newPassword);
    Serial.print(" ");
    Serial.println(newWfwebUrl);
    #endif

    if (newPassword.isEmpty()) {
      // The page no longer embeds the saved password: blank keeps it.
      newPassword = preferences.getString(PASSWORD_KEY, "");
    }
    if (newSsid.isEmpty() || newPassword.isEmpty()) {
      server.send(400, "text/plain", "SSID and Password cannot be empty");
      return;
    }

    preferences.putString(SSID_KEY, newSsid);
    preferences.putString(PASSWORD_KEY, newPassword);
    preferences.putString(WFWEB_URL_KEY, newWfwebUrl);
    preferences.putBool("connect_to_wifi", true);

    String html = "<html><body><h1>WiFi Settings Saved</h1>";
    html += "<p>SSID: " + newSsid + "</p>";
    html += "<p>wfview API URL: " + newWfwebUrl + "</p>";
    html += "<p>The controller will restart now.</p>";
    html += "</body></html>";
    server.send(200, "text/html", html);
    delay(2000);
    ESP.restart();
  } else {
    server.send(405, "text/plain", "Method Not Allowed");
  }
}

void handleUpdateendstop() {
  if (refuseWhileTuning()) return;
  if (server.method() == HTTP_POST) {
    String newendstop = server.arg("endstop");
    if (newendstop.isEmpty() || !newendstop.toInt()) {
      server.send(400, "text/plain", "Invalid endstop value");
      return;
    }

    int endstopValue = newendstop.toInt();
    preferences.putInt(ENDSTOP_KEY, endstopValue); // Save as integer
    stepper_endstop_steps = endstopValue; // Update the stepper endstop steps

    #ifdef DEBUG
    Serial.print("Updated endstop to: ");
    Serial.println(endstopValue);
    #endif

    server.send(200, "text/plain", "Endstop updated successfully");
  } else {
    server.send(405, "text/plain", "Method Not Allowed");
  }
}

void handleGetEndstop() {
  int currentEndstop = preferences.getInt(ENDSTOP_KEY, 0); // Retrieve as integer
  server.send(200, "text/plain", String(currentEndstop));
}

void handleSetPosition() {
  if (refuseWhileTuning()) return;
  cancelPendingTune();  // a manual move supersedes a pending tune
  if (server.method() == HTTP_POST) {
    if (stepper.isRunning()) {
      server.send(409, "text/plain", "Motor is moving");
      return;
    }
    String newPosition = server.arg("position");
    int positionValue = newPosition.toInt();
    if (newPosition.isEmpty() || positionValue < 0 || (stepper_endstop_steps > 0 && positionValue > stepper_endstop_steps)) {
      server.send(400, "text/plain", "Position must be between 0 and the endstop");
      return;
    }
    stepper.setCurrentPosition(positionValue);
    stepper_programmed_steps = positionValue;
    r.resetPosition(positionValue, false);
    savePosition(positionValue);
    positionUnsure = false;
    server.send(200, "text/plain", "Position updated successfully");
  } else {
    server.send(405, "text/plain", "Method Not Allowed");
  }
}

// ============================================================
// REST API v1
// ============================================================

static void apiJson(int code, const String& body) {
    server.send(code, "application/json", body);
}

// GET /api/v1/status
void handleApiGetStatus() {
    String json = "{";
    json += "\"currentSteps\":"    + String(stepper.currentPosition());
    json += ",\"currentFrequency\":"+ String(currentFrequency);
    json += ",\"currentMemory\":"   + String(currentMemoryIndex);
    json += ",\"capacity\":\""      + String(calculatePF(stepper.currentPosition()), 2) + "\"";
    json += ",\"endstopSteps\":"    + String(stepper_endstop_steps);
    json += ",\"wfwebActive\":"     + String(wfwebActive ? "true" : "false");
    json += ",\"automaticMemorySelection\":" + String(automaticMemorySelection ? "true" : "false");
    json += ",\"positionUnsure\":"   + String(positionUnsure ? "true" : "false");
    json += ",\"moving\":"           + String(stepper.isRunning() ? "true" : "false");
    json += ",\"tuning\":"           + String(tuneBusy() ? "true" : "false");
    json += ",\"targetSteps\":"      + String(stepper.targetPosition());
    json += ",\"auto\":\""           + String(autoState) + "\"";
    json += ",\"autoKhz\":"          + String(autoKhz);
    json += "}";
    apiJson(200, json);
}

// GET /api/v1/memories
void handleApiGetMemories() {
    String json = "[";
    for (size_t i = 0; i < memoryArraySize; ++i) {
        if (i > 0) json += ",";
        json += "{\"index\":"  + String(i);
        json += ",\"khz\":"    + String(memoryArray[i].khz);
        json += ",\"steps\":"  + String(memoryArray[i].steps);
        json += ",\"selected\":" + String(currentMemoryIndex == i ? "true" : "false");
        json += "}";
    }
    json += "]";
    apiJson(200, json);
}

// POST /api/v1/memories  — add or update a single memory
// Body: {"khz":14200,"steps":15000}
void handleApiSaveMemory() {
  if (refuseWhileTuning()) return;
    String body = server.arg("plain");
    float khz   = extractJsonFloat(body, "khz");
    float steps = extractJsonFloat(body, "steps");
    if (khz <= 0 || steps < 0) {
        apiJson(400, "{\"error\":\"Invalid khz or steps\"}");
        return;
    }
    addMemory((long)steps, (u_int32_t)khz);
    apiJson(200, "{\"status\":\"OK\"}");
}

// PUT /api/v1/memories  — replace ALL memories (bulk import)
// Body: [{"khz":14200,"steps":15000},...]
void handleApiImportMemories() {
  if (refuseWhileTuning()) return;
    String body = server.arg("plain");
    if (body.isEmpty()) {
        apiJson(400, "{\"error\":\"Empty body\"}");
        return;
    }
    // Wipe existing memories
    memoryArraySize = 0;
    for (size_t i = 0; i < MEMORY_MAX_SIZE; i++) {
        memoryArray[i].steps = 0;
        memoryArray[i].khz   = 0;
    }
    // Parse each {...} object in the array
    int pos = 0, imported = 0;
    while (pos < (int)body.length() && imported < MEMORY_MAX_SIZE) {
        int objStart = body.indexOf('{', pos);
        if (objStart < 0) break;
        int objEnd = body.indexOf('}', objStart);
        if (objEnd < 0) break;
        String obj  = body.substring(objStart, objEnd + 1);
        float  khz  = extractJsonFloat(obj, "khz");
        float  steps = extractJsonFloat(obj, "steps");
        if (khz > 0 && steps >= 0) {
            memoryArray[imported].khz   = (u_int32_t)khz;
            memoryArray[imported].steps = (long)steps;
            imported++;
        }
        pos = objEnd + 1;
    }
    memoryArraySize = imported;
    std::sort(memoryArray, memoryArray + memoryArraySize,
              [](const StepData& a, const StepData& b) { return a.khz < b.khz; });
    storeMemories();
    apiJson(200, "{\"imported\":" + String(imported) + "}");
}

// GET /api/v1/memories/{index}
void handleApiGetMemory() {
    int index = server.pathArg(0).toInt();
    if (index < 0 || (size_t)index >= memoryArraySize) {
        apiJson(404, "{\"error\":\"Memory not found\"}");
        return;
    }
    String json = "{\"index\":"   + String(index);
    json += ",\"khz\":"           + String(memoryArray[index].khz);
    json += ",\"steps\":"         + String(memoryArray[index].steps);
    json += ",\"selected\":"      + String(currentMemoryIndex == (size_t)index ? "true" : "false");
    json += "}";
    apiJson(200, json);
}

// PUT /api/v1/memories/{index}  — update a single memory in-place
// Body: {"khz":14200,"steps":15000}
void handleApiUpdateMemory() {
  if (refuseWhileTuning()) return;
    int index = server.pathArg(0).toInt();
    if (index < 0 || (size_t)index >= memoryArraySize) {
        apiJson(404, "{\"error\":\"Memory not found\"}");
        return;
    }
    String body  = server.arg("plain");
    float  khz   = extractJsonFloat(body, "khz");
    float  steps = extractJsonFloat(body, "steps");
    if (khz <= 0 || steps < 0) {
        apiJson(400, "{\"error\":\"Invalid khz or steps\"}");
        return;
    }
    memoryArray[index].khz   = (u_int32_t)khz;
    memoryArray[index].steps = (long)steps;
    storeMemories();
    apiJson(200, "{\"status\":\"OK\"}");
}

// DELETE /api/v1/memories/{index}
void handleApiDeleteMemory() {
  if (refuseWhileTuning()) return;
    int index = server.pathArg(0).toInt();
    if (index < 0 || (size_t)index >= memoryArraySize) {
        apiJson(404, "{\"error\":\"Memory not found\"}");
        return;
    }
    currentMemoryIndex = index;
    deleteMemory();
    apiJson(200, "{\"status\":\"OK\"}");
}

// POST /api/v1/memories/{index}/select  — move motor to memory position
void handleApiSelectMemory() {
  if (refuseWhileTuning()) return;
    int index = server.pathArg(0).toInt();
    if (index < 0 || (size_t)index >= memoryArraySize) {
        apiJson(404, "{\"error\":\"Memory not found\"}");
        return;
    }
    selectMemoryByIndex(index);
    String json = "{\"status\":\"OK\"";
    json += ",\"currentSteps\":" + String(stepper_programmed_steps);
    json += ",\"khz\":"           + String(memoryArray[index].khz);
    json += "}";
    apiJson(200, json);
}

// GET /api/v1/settings
void handleApiGetSettings() {
    String json = "{";
    json += "\"endstopSteps\":"          + String(stepper_endstop_steps);
    json += ",\"wfwebUrl\":\""           + wfweb_base_url + "\"";
    json += ",\"wfwebActive\":"          + String(wfwebActive ? "true" : "false");
    json += ",\"automaticMemorySelection\":" + String(automaticMemorySelection ? "true" : "false");
    json += ",\"tuneOnSelect\":" + String(tuneOnSelect ? "true" : "false");
    json += ",\"tuneRangeLoKhz\":" + String(tuneRangeLo());
    json += ",\"tuneRangeHiKhz\":" + String(tuneRangeHi());
    for (int i = 0; i < TUNE_BAND_COUNT; i++)
    {
        long shift;
        json += ",\"tunePower" + String(TUNE_BANDS[i]) + "\":" + String(tunePowerWatts(TUNE_BANDS[i]));
        json += ",\"warmShift" + String(TUNE_BANDS[i]) + "\":" + (warmShiftKnown(TUNE_BANDS[i], shift) ? String(shift) : String("null"));
    }
    json += "}";
    apiJson(200, json);
}

// PUT /api/v1/settings  — update one or more settings
// Body: {"endstopSteps":22000,"wfwebUrl":"...","wfwebActive":true,"automaticMemorySelection":false,"tuneOnSelect":true}
void handleApiUpdateSettings() {
  if (refuseWhileTuning()) return;
    String body = server.arg("plain");
    if (body.isEmpty()) {
        apiJson(400, "{\"error\":\"Empty body\"}");
        return;
    }
    // Check the tuning settings first, so a bad value changes nothing.
    float rangeLo = extractJsonFloat(body, "tuneRangeLoKhz"), rangeHi = extractJsonFloat(body, "tuneRangeHiKhz");
    bool hasLo = body.indexOf("\"tuneRangeLoKhz\"") >= 0, hasHi = body.indexOf("\"tuneRangeHiKhz\"") >= 0;
    if (hasLo || hasHi) {
        uint32_t lo = hasLo ? (uint32_t)max(rangeLo, 0.0f) : tuneRangeLo();
        uint32_t hi = hasHi ? (uint32_t)max(rangeHi, 0.0f) : tuneRangeHi();
        if (lo < 100 || hi > 60000 || lo >= hi) {
            apiJson(400, "{\"error\":\"Tuning range must be 100 to 60000 kHz, lowest below highest\"}");
            return;
        }
    }
    for (int i = 0; i < TUNE_BAND_COUNT; i++) {
        String key = "tunePower" + String(TUNE_BANDS[i]);
        if (body.indexOf("\"" + key + "\"") < 0) continue;
        float w = extractJsonFloat(body, key);
        if (w < 4 || w > 100) {
            apiJson(400, "{\"error\":\"Tune power must be 4 to 100 W\"}");
            return;
        }
    }
    if (hasLo || hasHi)
        setTuneRange(hasLo ? (uint32_t)rangeLo : tuneRangeLo(), hasHi ? (uint32_t)rangeHi : tuneRangeHi());
    for (int i = 0; i < TUNE_BAND_COUNT; i++) {
        String key = "tunePower" + String(TUNE_BANDS[i]);
        if (body.indexOf("\"" + key + "\"") >= 0)
            setTunePowerWatts(TUNE_BANDS[i], (int)lroundf(extractJsonFloat(body, key)));
    }
    float endstop = extractJsonFloat(body, "endstopSteps");
    if (endstop > 0) {
        stepper_endstop_steps = (u_int16_t)endstop;
        preferences.putInt(ENDSTOP_KEY, stepper_endstop_steps);
    }
    String wfwebUrl = extractJsonString(body, "wfwebUrl");
    if (!wfwebUrl.isEmpty()) {
        wfweb_base_url = wfwebUrl;
        preferences.putString(WFWEB_URL_KEY, wfwebUrl);
    }
    if (body.indexOf("\"wfwebActive\"") >= 0)
        setWfwebActive(extractJsonBool(body, "wfwebActive"));
    if (body.indexOf("\"automaticMemorySelection\"") >= 0)
        setAutoMemorySelection(extractJsonBool(body, "automaticMemorySelection"));
    if (body.indexOf("\"tuneOnSelect\"") >= 0) {
        tuneOnSelect = extractJsonBool(body, "tuneOnSelect");
        preferences.putBool(TUNE_ON_SELECT_KEY, tuneOnSelect);
    }
    apiJson(200, "{\"status\":\"OK\"}");
}

// POST /api/v1/step/{direction}/{n}  — jog motor
void handleApiStep() {
  if (refuseWhileTuning()) return;
  cancelPendingTune();  // a manual move supersedes a pending tune
    String direction = server.pathArg(0);
    int    n         = server.pathArg(1).toInt();
    if (n <= 0) {
        apiJson(400, "{\"error\":\"Invalid step count\"}");
        return;
    }
    stepper_keep_enabled();
    if (direction == "increase")
        stepper_programmed_steps = constrain(stepper_programmed_steps + n, 0, stepper_endstop_steps);
    else if (direction == "decrease")
        stepper_programmed_steps = constrain(stepper_programmed_steps - n, 0, stepper_endstop_steps);
    else {
        apiJson(400, "{\"error\":\"direction must be increase or decrease\"}");
        return;
    }
    stepper.moveTo(stepper_programmed_steps);
    apiJson(200, "{\"status\":\"OK\",\"currentSteps\":" + String(stepper_programmed_steps) + "}");
}

// GET /api/v1/motion  — current motion profile
static String motionJson() {
    String json = "{\"maxSpeed\":"     + String(motionMaxSpeed, 0);
    json += ",\"acceleration\":"        + String(motionAcceleration, 0);
    json += ",\"defaults\":{\"maxSpeed\":" + String(STEPPER_DEFAULT_MAX_SPEED, 0);
    json += ",\"acceleration\":"        + String(STEPPER_DEFAULT_ACCELERATION, 0) + "}";
    json += ",\"persisted\":false}";
    return json;
}

void handleApiGetMotion() {
    apiJson(200, motionJson());
}

// PUT /api/v1/motion  — change the motion profile until the next reboot
// Body: {"maxSpeed":1000,"acceleration":300}  (either field optional)
// Refused while the motor is moving.
void handleApiSetMotion() {
  if (refuseWhileTuning()) return;
    if (stepper.isRunning()) {
        apiJson(409, "{\"error\":\"Motor is moving\"}");
        return;
    }
    String body = server.arg("plain");
    bool hasSpeed = body.indexOf("\"maxSpeed\"") >= 0;
    bool hasAccel = body.indexOf("\"acceleration\"") >= 0;
    if (!hasSpeed && !hasAccel) {
        // Also catches a form-encoded body, which WebServer does not expose
        // as "plain": send Content-Type: application/json.
        apiJson(400, "{\"error\":\"JSON body with maxSpeed and/or acceleration required\"}");
        return;
    }
    float speed = motionMaxSpeed, accel = motionAcceleration;
    if (hasSpeed) speed = extractJsonFloat(body, "maxSpeed");
    if (hasAccel) accel = extractJsonFloat(body, "acceleration");
    if (speed < STEPPER_MIN_SPEED || speed > STEPPER_MAX_SPEED ||
        accel < STEPPER_MIN_ACCEL || accel > STEPPER_MAX_ACCEL) {
        apiJson(400, "{\"error\":\"maxSpeed must be " + String(STEPPER_MIN_SPEED, 0) + "-"
                + String(STEPPER_MAX_SPEED, 0) + ", acceleration " + String(STEPPER_MIN_ACCEL, 0)
                + "-" + String(STEPPER_MAX_ACCEL, 0) + "\"}");
        return;
    }
    stepper_set_motion(speed, accel);
    apiJson(200, motionJson());
}

// POST /api/v1/tune  — start a tune in the background (202).  Poll
// GET /api/v1/tune/last for state ("pending", "running", "idle"), outcome
// and SWR.  Query parameters for testing: save=0 keeps the memories
// untouched, preposition=0 tunes from the current position.
void handleApiTune() {
    if (refuseWhileTuning()) return;
    if (!wfwebActive) {
        apiJson(400, "{\"error\":\"The radio connection is off. Turn on Connect to the radio in Settings\"}");
        return;
    }
    bool save = server.arg("save") != "0";
    bool preposition = server.arg("preposition") != "0";
    requestTune(false, save, preposition, 0);
    apiJson(202, "{\"status\":\"started\"}");
}

// POST /api/v1/tune/abort  — stop a running tune (or cancel a pending one)
void handleApiTuneAbort() {
    if (abortTune()) apiJson(200, "{\"status\":\"OK\"}");
    else apiJson(409, "{\"error\":\"no tune in progress\"}");
}

// ---------------------------------------------------------------------------
// Firmware update over WiFi:  POST /api/v1/firmware
//
//   curl -F firmware=@.pio/build/esp32/firmware.bin http://<controller>/api/v1/firmware
//   curl --data-binary @.pio/build/esp32/firmware.bin -H 'Content-Type: application/octet-stream' \
//        http://<controller>/api/v1/firmware
//
// The body is a multipart upload (web page, tools/ota_upload.py) or the raw
// image.  It is written to the inactive OTA slot and verified (header and
// SHA-256) by Update.end(); the running firmware is untouched until then, so a
// failed or interrupted upload changes nothing.  Refused while the motor is
// energized, a tune runs or adjust mode is on: the restart must find the
// position already saved and the radio unkeyed.  While the upload streams the
// loop is blocked inside handleClient(), so nothing else can start a move,
// and the restart happens inside the handler for the same reason.
//
// A RequestHandler subclass rather than server.on(uri, fn, uploadFn): with
// server.on() the WebServer also calls uploadFn for any non-multipart POST
// (as a "raw" body), where server.upload() is a null reference and crashes.
// ---------------------------------------------------------------------------
static String otaError;        // empty = OK so far
static int    otaStatus = 0;   // HTTP code to answer when otaError is set
static size_t otaBytes = 0;
static bool   otaStarted = false;  // this request carried a body / file part
static size_t otaLastShown = 0;

static const char* otaBusyReason() {
    if (tuneRunning()) return "tuning in progress";
    if (adjusting) return "adjust mode is on";
    if (stepper.isRunning() || digitalRead(STEPPER_ENABLE_PIN) == LOW) return "motor is moving";
    return nullptr;
}

static void lcdTwoLines(const String& row1, const String& row2) {
    lcd.clear();
    lcd.print(row1);
    lcd.setCursor(0, 1);
    lcd.print(row2);
}

static void restoreTuningScreen() {
    lcd.clear();
    printStepperPosition();
    printCapacity();
    printFrequency(currentFrequency);
    printSelectedMemory(currentMemoryIndex);
}

static void otaFail(int status, const String& error) {
    if (otaError.length()) return;  // keep the first error
    otaStatus = status;
    otaError = error;
    Serial.println("OTA: " + error);
    if (Update.isRunning()) Update.abort();
}

static void otaStart() {
    otaError = "";
    otaStatus = 0;
    otaBytes = 0;
    otaLastShown = 0;
    otaStarted = true;
    const char* busy = otaBusyReason();
    if (busy) { otaFail(409, busy); return; }
    cancelPendingTune();
    Serial.println("OTA: receiving firmware");
    lcdTwoLines("FIRMWARE UPDATE", "RECEIVING...");
}

static void otaWrite(uint8_t* buf, size_t len) {
    if (otaError.length() || len == 0) return;
    if (!Update.isRunning() && !Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
        otaFail(500, Update.errorString());
        return;
    }
    if (Update.write(buf, len) != len) {
        otaFail(400, String("not a valid firmware image (") + Update.errorString() + ")");
        return;
    }
    otaBytes += len;
    if (otaBytes - otaLastShown >= 32 * 1024) {
        otaLastShown = otaBytes;
        lcd.setCursor(0, 1);
        lcd.print(String(otaBytes / 1024) + " KB          ");
    }
}

static void otaEnd() {
    if (otaError.length()) return;
    if (otaBytes == 0) { otaFail(400, "no firmware in the request"); return; }
    // Update.end(true) checks the image (magic, SHA-256) and marks the new
    // slot bootable only if it is valid.
    if (!Update.end(true)) otaFail(400, String("not a valid firmware image (") + Update.errorString() + ")");
    else Serial.println("OTA: " + String(otaBytes) + " bytes written and verified");
}

// The client went away mid-upload: the WebServer drops the request without
// calling handle(), so clean up here.
static void otaAborted() {
    otaStarted = false;
    otaFail(400, "upload interrupted");
    if (otaStatus != 409) restoreTuningScreen();
}

static void otaRespond() {
    if (!otaStarted) {  // e.g. a multipart form without a file part
        apiJson(400, "{\"error\":\"no firmware in the request\"}");
        return;
    }
    otaStarted = false;
    if (otaError.length()) {
        String e = otaError; e.replace("\"", "'");
        apiJson(otaStatus ? otaStatus : 500, "{\"error\":\"" + e + "\"}");
        if (otaStatus != 409) {
            lcdTwoLines("UPDATE FAILED", "OLD FW KEPT");
            delay(2000);
            restoreTuningScreen();
        }
        return;
    }
    apiJson(200, "{\"status\":\"OK\",\"restarting\":true}");
    lcdTwoLines("FIRMWARE UPDATED", "RESTARTING...");
    // Let the response reach the client, then restart without returning to
    // the loop (which could start a move).
    unsigned long t0 = millis();
    while (millis() - t0 < 500) { server.client().flush(); delay(10); }
    server.client().stop();
    delay(200);
    ESP.restart();
}

class FirmwareHandler : public RequestHandler {
    static bool mine(const String& uri) { return uri == "/api/v1/firmware"; }
public:
    bool canHandle(HTTPMethod method, String uri) override { return method == HTTP_POST && mine(uri); }
    bool canUpload(String uri) override { return mine(uri); }
    bool canRaw(String uri) override { return mine(uri); }
    bool handle(WebServer&, HTTPMethod method, String uri) override {
        if (!canHandle(method, uri)) return false;
        otaRespond();
        return true;
    }
    void upload(WebServer&, String uri, HTTPUpload& up) override {
        if (!mine(uri)) return;
        switch (up.status) {
            case UPLOAD_FILE_START:   otaStart(); break;
            case UPLOAD_FILE_WRITE:   otaWrite(up.buf, up.currentSize); break;
            case UPLOAD_FILE_END:     otaEnd(); break;
            case UPLOAD_FILE_ABORTED: otaAborted(); break;
        }
    }
    void raw(WebServer&, String uri, HTTPRaw& r) override {
        if (!mine(uri)) return;
        switch (r.status) {
            case RAW_START:   otaStart(); break;
            case RAW_WRITE:   otaWrite(r.buf, r.currentSize); break;
            case RAW_END:     otaEnd(); break;
            case RAW_ABORTED: otaAborted(); break;
        }
    }
};

// Why the controller last started (after an OTA update: "software").
static const char* resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  return "power-on";
        case ESP_RST_EXT:      return "external";
        case ESP_RST_SW:       return "software";
        case ESP_RST_PANIC:    return "crash";
        case ESP_RST_INT_WDT:  return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT:      return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_DEEPSLEEP:return "deep sleep";
        case ESP_RST_SDIO:     return "sdio";
        default:               return "unknown";
    }
}

// GET /api/v1/info  — static facts for the page
void handleApiInfo() {
    bool ap = WiFi.getMode() & WIFI_MODE_AP;
    String json = "{\"version\":\"" + String(VERSION) + "\"";
    json += ",\"apMode\":" + String(ap ? "true" : "false");
    json += ",\"staConnected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false");
    json += ",\"ip\":\"" + (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : WiFi.softAPIP().toString()) + "\"";
    json += ",\"ssid\":\"" + preferences.getString(SSID_KEY, "") + "\"";
    json += ",\"wfwebUrl\":\"" + wfweb_base_url + "\"";
    #ifdef EMULATOR
    json += ",\"emulator\":true";
    #else
    json += ",\"emulator\":false";
    #endif
    json += ",\"uptimeS\":" + String(millis() / 1000);
    json += ",\"sketchBytes\":" + String(ESP.getSketchSize());
    json += ",\"otaMaxBytes\":" + String(ESP.getFreeSketchSpace());
    json += ",\"built\":\"" __DATE__ " " __TIME__ "\"";
    json += ",\"resetReason\":\"" + String(resetReasonName()) + "\"";
    json += "}";
    apiJson(200, json);
}

// POST /api/v1/swr  — measure SWR at the current position (background, 202)
void handleApiSwr() {
    if (refuseWhileTuning()) return;
    if (!wfwebActive) {
        apiJson(400, "{\"error\":\"The radio connection is off. Turn on Connect to the radio in Settings\"}");
        return;
    }
    requestTune(true, false, false, 0);
    apiJson(202, "{\"status\":\"started\"}");
}

void setupWebServer() {
    preferences.begin("wifi", false);
    String ssid = preferences.getString(SSID_KEY, "defaultSSID");
    String password = preferences.getString(PASSWORD_KEY, "defaultPassword");
    wifiSsid = ssid;
    wifiPassword = password;

    // Wokwi does not support Access Point mode.
    #ifdef EMULATOR
    bool connect_to_wifi = true;
    Serial.println("WARNING: EMULATOR mode is enabled. WiFi credentials are fixed.");
    showMessage("EMULATOR MODE", "DO NOT USE");
    delay(3000); // Display the warning for 3 seconds
    #else
    bool connect_to_wifi = preferences.getBool("connect_to_wifi", false);
    #endif

    wifiWanted = connect_to_wifi;

    if (connect_to_wifi) {
        #ifdef EMULATOR
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD, WIFI_CHANNEL);
        #else
        WiFi.begin(ssid.c_str(), password.c_str());
        #endif
        #ifdef DEBUG
        Serial.print("Connecting to WiFi ");
        Serial.println(ssid);
        Serial.print(" with password ");
        Serial.println(password);
        #endif
        lcd.setCursor(0, 0);
        lcd.println("CONNECTING WIFI ");
        lcd.setCursor(0, 1);
        lcd.println("PLEASE WAIT     ");
        unsigned long startTime = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - startTime < 10000) {
            delay(100);
            #ifdef DEBUG
            Serial.print(".");
            #endif
        }
        if (WiFi.status() != WL_CONNECTED) {
            #ifdef DEBUG
            Serial.println("WiFi Connection failed! Starting the setup access point; will keep retrying in the background.");
            #endif
            // Keep the saved network: a failed connection at boot is usually
            // transient (router still booting after a power cut, weak signal).
            // wifi_loop() retries every WIFI_RETRY_INTERVAL_MS and drops the
            // access point once connected.  Built-in auto-reconnect is turned
            // off meanwhile so it does not rescan continuously and keep
            // disturbing the access point.
            WiFi.setAutoReconnect(false);
        }
    }

    if (WiFi.status() != WL_CONNECTED) {
        #ifdef DEBUG
        Serial.println("Starting in AP mode...");
        #endif
        WiFi.softAP("K1FM Loop Controller");
        IPAddress IP = WiFi.softAPIP();
        #ifdef DEBUG
        Serial.print("AP IP address: ");
        Serial.println(IP);
        #endif

        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.println("AP MODE         ");
        lcd.setCursor(0, 1);
        lcd.print(IP);
        lcd.println("          ");

        server.on("/setup_wifi", handleSetupWifi); // Add handler for WiFi setup

    } else {
        #ifdef DEBUG
        Serial.println("WiFi Connected!");
        Serial.print("IP address: ");
        Serial.println(WiFi.localIP());
        #endif

        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.println("CONNECTED       ");
        lcd.setCursor(0, 1);
        lcd.print(WiFi.localIP());
        lcd.println("          ");
        delay(2000);

    }

    setupAutomation(); // Ensure automation is initialized

    server.on(UriBraces("/select/{}"), []() {
      if (refuseWhileTuning()) return;
      size_t index = server.pathArg(0).toInt();
      #ifdef DEBUG
      Serial.print("Selecting Memory #");
      Serial.println(index);
      #endif
      selectMemoryByIndex(index);
      printFrequency();
      sendHtml();
    });

    server.on(UriBraces("/adjust/{}"), handleAdjustCommand);
    server.on(UriBraces("/delete/{}"), handleDeleteCommand);
    server.on(UriBraces("/save/{}/{}"), handleSaveCommand);
    server.on(UriBraces("/tune/{}"), handleTuningCommand);
    server.on(UriBraces("/memories"), handleMemoryListCommand);
    server.on(UriBraces("/status"), handleStatusCommand);
    server.on(UriBraces("/step/{}/{}"), handleStepCommand);
    server.on(UriBraces("/memory_auto/{}"), handleMemoryAutoCommand);
    server.on(UriBraces("/rigctld_control/{}"), handleRigctldControlCommand);
    server.on("/disconnect_wifi", handleDisconnectWifi);
    server.on("/update_endstop", handleUpdateendstop);
    server.on("/get_endstop", handleGetEndstop);
    server.on("/set_position", handleSetPosition);

    // REST API v1
    server.on("/api/v1/status",                             HTTP_GET,    handleApiGetStatus);
    server.on("/api/v1/memories",                           HTTP_GET,    handleApiGetMemories);
    server.on("/api/v1/memories",                           HTTP_POST,   handleApiSaveMemory);
    server.on("/api/v1/memories",                           HTTP_PUT,    handleApiImportMemories);
    server.on(UriBraces("/api/v1/memories/{}"),             HTTP_GET,    handleApiGetMemory);
    server.on(UriBraces("/api/v1/memories/{}"),             HTTP_PUT,    handleApiUpdateMemory);
    server.on(UriBraces("/api/v1/memories/{}"),             HTTP_DELETE, handleApiDeleteMemory);
    server.on(UriBraces("/api/v1/memories/{}/select"),      HTTP_POST,   handleApiSelectMemory);
    server.on("/api/v1/settings",                           HTTP_GET,    handleApiGetSettings);
    server.on("/api/v1/settings",                           HTTP_PUT,    handleApiUpdateSettings);
    server.on(UriBraces("/api/v1/step/{}/{}"),              HTTP_POST,   handleApiStep);
    server.on("/api/v1/motion",                             HTTP_GET,    handleApiGetMotion);
    server.on("/api/v1/motion",                             HTTP_PUT,    handleApiSetMotion);
    server.on("/api/v1/tune",                               HTTP_POST,   handleApiTune);
    server.on("/api/v1/tune/last",                          HTTP_GET,    []() { apiJson(200, lastTuneJson()); });
    server.on("/api/v1/tune/abort",                         HTTP_POST,   handleApiTuneAbort);
    server.on("/api/v1/info",                               HTTP_GET,    handleApiInfo);
    server.on("/api/v1/swr",                                HTTP_POST,   handleApiSwr);
    server.addHandler(new FirmwareHandler());                // POST /api/v1/firmware

    server.on("/", sendHtml);

    server.begin();
    #ifdef DEBUG
    Serial.println("HTTP server started");
    #endif
    lcd.clear();
}

// Keep the station connected to the saved network.  Covers both a failed
// connection at boot (fallback access point running) and a dropped
// connection at runtime (router reboot) that auto-reconnect did not recover.
static void wifi_loop() {
  #ifndef EMULATOR
  if (!wifiWanted) return;

  static unsigned long disconnectedSince = 0;
  static unsigned long lastAttempt = 0;
  unsigned long now = millis();

  if (WiFi.status() == WL_CONNECTED) {
    disconnectedSince = 0;
    if (WiFi.getMode() & WIFI_MODE_AP) {
      // Back on the network: retire the fallback access point.
      WiFi.softAPdisconnect(true);
      WiFi.setAutoReconnect(true);
      #ifdef DEBUG
      Serial.print("WiFi reconnected, IP address: ");
      Serial.println(WiFi.localIP());
      Serial.println("Setup access point stopped");
      #endif
    }
    return;
  }

  if (disconnectedSince == 0) disconnectedSince = now;
  if (now - disconnectedSince < WIFI_RETRY_INTERVAL_MS) return;
  if (lastAttempt != 0 && now - lastAttempt < WIFI_RETRY_INTERVAL_MS) return;

  lastAttempt = now;
  #ifdef DEBUG
  Serial.println("WiFi not connected, retrying " + wifiSsid);
  #endif
  WiFi.disconnect();
  WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  #endif
}

void remote_loop() {
  // Steps are generated in hardware, so requests can be served while the
  // motor moves (AccelStepper needed the loop to itself during a move,
  // which made clients time out on long moves).
  server.handleClient();
  wifi_loop();
}
