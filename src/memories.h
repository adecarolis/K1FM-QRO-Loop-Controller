#ifndef MEMORIES_H
#define MEMORIES_H

#include <Preferences.h>
#include "rotary.h"
#include "stepper.h"
#include "lcd.h"
#include "debug.h"

#define NAMESPACE "loop-memory"
#define MEMORIES_KEY "memories"
#define CURRENT_MEMORY_INDEX_KEY "memory_index"
#define CURRENT_MEMORY_SIZE_KEY "memory_array"
#define STEPS_KEY "steps"
#define KHZ_KEY "khz"
#define ENDSTOP_KEY "endstop"
#define MEMORY_MAX_SIZE 50
#define AUTOMATIC_MEMORY_SELECTION_KEY "auto_mem"
#define RIGCTLD_ACTIVE_KEY "rigctld_on"  // Kept for backward compatibility
#define TUNE_ON_SELECT_KEY "tune_on_sel"  // tune automatically after a memory is selected
#define POSITIONED_KHZ_KEY "pos_khz"  // frequency the motor was last positioned for
#define MOVING_KEY "moving"  // true while the motor is energized (unclean-shutdown detection)
struct StepData {
    long steps;
    u_int32_t khz;
};

extern StepData memoryArray[];
extern Preferences preferences;
extern u_int16_t currentMemoryIndex;
extern u_int32_t currentFrequency;
extern u_int16_t memoryArraySize;
extern u_int16_t previewMemoryIndex;
extern bool automaticMemorySelection;
extern bool wfwebActive;
extern bool adjusting;
extern u_int16_t adjustPosition;

void storeLong(const char* key, long value);

bool retrieveBool(const char* key, bool defaultValue);

int retrieveInt(const char* key, int defaultValue);

long retrieveLong(const char* key, long defaultValue);

void storeStructArray(const char* key, StepData* array, size_t length);

void retrieveStructArray(const char* key, StepData* array, size_t length);

void addMemory(long steps, u_int32_t khz);

void deleteMemory();

void deleteAllMemories();

void memoryUp();

void memoryDown();

void updateCurrentMemoryIndex(u_int16_t index);

void selectMemoryByIndex(u_int16_t index);

bool selectMemoryByFrequency(u_int32_t khz);

void debugPrintMemoryArray();

void storeStructArray(const char* key, StepData* array, size_t length);

void updatePosition();

// Persist a stepper position and keep updatePosition()'s cache in sync.
void savePosition(long steps);

void storeMemories();

void memory_loop();

// Find the memory with the smallest frequency distance to khz, within
// maxDeltaKhz.  Returns the array index, or -1 if none qualifies.
int findNearestMemoryByFrequency(uint32_t khz, uint32_t maxDeltaKhz);

// If no memory exists within the proximity window, look for one memory below
// and one above khz, both within maxSpanKhz.  Linearly interpolate the motor
// position between them.  Returns the interpolated step count, or -1 if the
// required bracketing memories do not exist.
long interpolatePositionByFrequency(uint32_t khz, uint32_t maxSpanKhz);

// Where the motor belongs for khz: the memory at exactly khz, otherwise
// interpolated between the neighbouring memories (within 1 MHz each side),
// otherwise the nearest memory within 50 kHz, otherwise -1.  Used by the
// automatic selection and by the tuner; the web page mirrors it
// (landingFor in web/index.html).
long positionForFrequency(uint32_t khz, const char **why = nullptr);

// After a successful tune, persist the result if it is useful (see the rules
// above the function).  `tol` is half the dip's width in steps.  `note` says
// what was done, for the tune report.  Returns false only when the result
// should have been stored and could not be.
bool saveTunedMemory(long steps, uint32_t khz, long averageWithinSteps, long tol, String &note);

#endif