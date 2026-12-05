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
// State, outcome, report and raw sweep samples of the last tune, as JSON.
String lastTuneJson();

// Tune jobs: request a tune (or an SWR measurement); tune_loop() runs it
// from the main loop once the motor has stopped and, if expectKhz is not 0,
// once the radio reports that frequency.  A pending job is replaced by a
// new request; returns false only while a tune is running.
bool requestTune(bool measureOnly, bool save, bool preposition, uint32_t expectKhz);
void cancelPendingTune();
// Abort a running tune (or cancel a pending one).  False if idle.
bool abortTune();
bool tuneBusy();      // pending or running
bool tuneRunning();
void tune_loop();
// Tune automatically after a memory is selected (persisted, default on).
extern bool tuneOnSelect;

// Loop tuning range (kHz): outside it tunes are refused and the motor does
// not follow the radio.  Persisted; defaults 1300-6100.
uint32_t tuneRangeLo();
uint32_t tuneRangeHi();
bool inTuneRange(uint32_t khz);
bool setTuneRange(uint32_t loKhz, uint32_t hiKhz);
// Highest power a tune ends with on a band, in watts on a 100 W radio
// (4 = low-power sweep only).  Bands are the entries of TUNE_BANDS.
extern const int TUNE_BANDS[];
extern const int TUNE_BAND_COUNT;
int  tunePowerWatts(int band);
bool setTunePowerWatts(int band, int watts);
// Steps the dip moves up on a warm antenna at that power, once the tuner has
// measured it (false until then).  Cleared when the band's power changes.
bool warmShiftKnown(int band, long &steps);

// Automatic memory selection: what it last did and for which frequency.
extern const char *autoState;
extern uint32_t    autoKhz;
// Record the frequency the motor was just positioned for (0 = unknown, the
// next frequency change repositions it).
void motorPositionedFor(uint32_t khz);

#endif
