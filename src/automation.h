#ifndef AUTOMATION_H
#define AUTOMATION_H

#include <WString.h>
#include "memories.h"
#include <Preferences.h>

float extractJsonFloat(const String& json, const String& key);
String extractJsonString(const String& json, const String& key);
bool extractJsonBool(const String& json, const String& key);

u_int32_t getFrequencyByWfweb();
bool setFrequencyByWfweb(uint32_t frequency);

extern bool wfwebActive;
extern String wfweb_base_url;
extern Preferences preferences;

float getSWRByWfweb();
bool setModeByWfweb(String mode, u_int16_t filter);
bool getModeByWfweb(String &mode, u_int16_t &filter);
bool setTransmitByWfweb(bool transmit);
bool getTransmitByWfweb();
bool setPowerByWfweb(float power);
float getPowerByWfweb();
bool isRadioConnected();
bool httpPutJson(const String& fullUrl, const String& jsonPayload);
int  httpRequest(const char* method, const String& fullUrl, const String* body,
                 String* response, uint32_t timeoutMs);
int  httpGet(const String& fullUrl, String& response, uint32_t timeoutMs = 2000);
void automation_loop();
float transmitAndReturnSWRByWfweb();
float findMinimumSWRByWfweb(bool measureOnly = false, bool save = true, bool preposition = true);
void setupAutomation();
// Report and raw sweep samples of the last tune, as JSON.
String lastTuneJson();

#endif
