#include "memories.h"
#include "automation.h"

StepData memoryArray[MEMORY_MAX_SIZE];
u_int16_t previewMemoryIndex = 0;
u_int16_t currentMemoryIndex = 0;
u_int32_t currentFrequency = 0;
u_int16_t memoryArraySize = 0;
bool adjusting = false;
bool automaticMemorySelection = false;
u_int16_t adjustPosition = 0;

void debugPrintMemoryArray() {
    // Create a temporary array to store the saved memory array
    StepData tempMemoryArray[MEMORY_MAX_SIZE];

    // Load the saved memory array into the temporary array
    retrieveStructArray(MEMORIES_KEY, tempMemoryArray, MEMORY_MAX_SIZE);

    // Print the temporary array
    Serial.println("\nMemory Array Size: " + String(memoryArraySize));
    Serial.println("Saved Memory Array Size: " + String(retrieveInt(CURRENT_MEMORY_SIZE_KEY, 0)));
    Serial.println("Saved Current Memory Index: " + String(retrieveInt(CURRENT_MEMORY_INDEX_KEY, 0)));  
    Serial.println("Saved Current Frequency: " + String(retrieveInt(KHZ_KEY, 0)));
    Serial.println("Saved Memory Array Contents:");
    for (size_t i = 0; i < memoryArraySize; ++i) {
        if (tempMemoryArray[i].steps != 0 || tempMemoryArray[i].khz != 0) {
            Serial.print("Index ");
            Serial.print(i);
            Serial.print(": kHz = ");
            Serial.print(tempMemoryArray[i].khz);
            Serial.print(", Steps = ");
            Serial.println(tempMemoryArray[i].steps);
        }
    }
}

void storeLong(const char* key, long value) {
    preferences.putLong(key, value);
}

// Last value written to STEPS_KEY.  Every write must go through
// savePosition() so this cache never disagrees with what is in flash.
static long lastSavedValue = -1;

void savePosition(long steps) {
    #ifdef DEBUG
        Serial.print("Saving stepper position: ");
        Serial.println(steps);
    #endif
    storeLong(STEPS_KEY, steps);
    lastSavedValue = steps;
}

void updatePosition() {
    // Save the motor's own position, not the rotary encoder's: the encoder
    // count is clamped to its bounds and is not always in sync.
    long value = stepper.currentPosition();
    if (value != lastSavedValue) {
        savePosition(value);
    }
}

void storeMemories() {
    storeStructArray(MEMORIES_KEY, memoryArray, MEMORY_MAX_SIZE);
    preferences.putInt(CURRENT_MEMORY_INDEX_KEY, currentMemoryIndex);
    preferences.putInt(KHZ_KEY, currentFrequency);
    preferences.putInt(CURRENT_MEMORY_SIZE_KEY, memoryArraySize);
    #ifdef DEBUG
    debugPrintMemoryArray();
    #endif
}

bool retrieveBool(const char* key, bool defaultValue) {
    return preferences.getBool(key, defaultValue);
}

int retrieveInt(const char* key, int defaultValue) {
    return preferences.getInt(key, defaultValue);
}

long retrieveLong(const char* key, long defaultValue) {
    return preferences.getLong(key, defaultValue);
}

void storeStructArray(const char* key, StepData* array, size_t length) {
    preferences.putBytes(key, array, sizeof(StepData) * length);
}

void retrieveStructArray(const char* key, StepData* array, size_t length) {
    preferences.getBytes(key, array, sizeof(StepData) * length);
}

void storeCurrentMemoryIndex(u_int16_t index) {
    currentMemoryIndex = index;
    #ifdef DEBUG
    Serial.print("Current Memory Index: ");
    Serial.println(currentMemoryIndex);
    #endif
    preferences.putInt(CURRENT_MEMORY_INDEX_KEY, currentMemoryIndex);
}

bool selectMemoryByFrequency(u_int32_t khz) {
    if (memoryArraySize == 0) {
        return false;
    }

    #ifdef DEBUG
    Serial.println("\nselectMemoryByFrequency()");
    #endif

    // Find the memory with the exact frequency
    for (size_t i = 0; i < memoryArraySize; ++i) {
        if (memoryArray[i].khz == khz) {
            if (memoryArray[i].steps > stepper_endstop_steps || memoryArray[i].steps < 0) {
                #ifdef DEBUG
                Serial.println("Invalid memory! (steps out of range)");
                Serial.println("closestIndex: " + String(i));
                Serial.println("memoryArray[closestIndex].steps:" + String(memoryArray[i].steps));
                #endif
                return false;
            }

            currentMemoryIndex = i;
            storeCurrentMemoryIndex(currentMemoryIndex);
            previewMemoryIndex = currentMemoryIndex;
            stepper_programmed_steps = constrain(memoryArray[currentMemoryIndex].steps, 0, stepper_endstop_steps);
            currentFrequency = khz;
            #ifdef DEBUG
            Serial.println("New Memory Index: " + String(currentMemoryIndex));
            Serial.println("New Frequency: " + String(currentFrequency));
            Serial.println("New Stepper Programmed Position: " + String(stepper_programmed_steps));
            #endif
            stepper_keep_enabled();
            stepper.moveTo(stepper_programmed_steps);
            preferences.putInt(KHZ_KEY, currentFrequency);
            refreshTuningScreen();
            return true;
        }
    }
    #ifdef DEBUG
    Serial.println("No matching memory found");
    #endif
    return false;
}

void selectMemoryByIndex(u_int16_t index) {
    
    if (memoryArraySize == 0) {
        return;
    }

    #ifdef DEBUG
    Serial.println("\nselectMemoryByIndex()");
    #endif

    if (index < 0 ||
        index >= memoryArraySize) {
        #ifdef DEBUG
        Serial.println("Invalid index!");
        Serial.println("index: " + String(index));       
        #endif
        return;
    }

    if (memoryArray[index].steps > stepper_endstop_steps ||
        memoryArray[index].steps < 0) {
        #ifdef DEBUG
        Serial.println("Invalid memory! (steps out of range)");
        Serial.println("index: " + String(index));
        Serial.println("memoryArray[index].steps:" + String(memoryArray[currentMemoryIndex].steps));
        #endif
        return;
    }

    currentMemoryIndex = index;
    storeCurrentMemoryIndex(currentMemoryIndex);
    previewMemoryIndex = currentMemoryIndex;
    stepper_programmed_steps = constrain(memoryArray[currentMemoryIndex].steps, 0, stepper_endstop_steps);
    
    currentFrequency = memoryArray[currentMemoryIndex].khz;
    
    if (wfwebActive) {
        setFrequencyByWfweb(currentFrequency);
    }

    #ifdef DEBUG
    Serial.println("New Memory Index: " + String(currentMemoryIndex));
    Serial.println("New Frequency: " + String(memoryArray[currentMemoryIndex].khz));
    Serial.println("New Stepper Programmed Position: " + String(stepper_programmed_steps));
    #endif
    stepper_keep_enabled();
    stepper.moveTo(stepper_programmed_steps);
    motorPositionedFor(currentFrequency);
    preferences.putInt(KHZ_KEY, currentFrequency);
    refreshTuningScreen();

    // Explicit selection (buttons, web page, API): the motor only lands
    // close to the dip, so finish with a tune once it has arrived and the
    // radio is on the memory's frequency.  (Automatic selection while the
    // operator turns the VFO goes through selectMemoryByFrequency and does
    // not transmit.)
    if (wfwebActive && tuneOnSelect) {
        requestTune(false, true, false, currentFrequency);
    }
}

void addMemory(long steps, u_int32_t khz) {

    #ifdef DEBUG
    Serial.println("\naddMemory()");
    #endif

    // Check for invalid step count
    if (steps >= stepper_endstop_steps) {
        #ifdef DEBUG
        Serial.println("Invalid memory! (steps out of range)");
        Serial.println("steps: " + String(steps));
        Serial.println("stepper_endstop_steps: " + String(stepper_endstop_steps));
        #endif
        return;
    }

    // Check for duplicate khz and update if necessary
    for (size_t i = 0; i < memoryArraySize; ++i) {
        if (memoryArray[i].khz == khz) {
            memoryArray[i].steps = steps;
            #ifdef DEBUG
            Serial.println("\nDuplicate Memory found, updated existing memory!");
            debugPrintMemoryArray();
            #endif
            storeMemories();
            return;
        }
    }

    // Add new memory if no duplicate found
    if (memoryArraySize < MEMORY_MAX_SIZE) {
        memoryArray[memoryArraySize].steps = steps;
        memoryArray[memoryArraySize].khz = khz;
        memoryArraySize++;
    }

    // Sort the array by khz, leaving empty slots at the end
    std::sort(memoryArray, memoryArray + memoryArraySize,
              [](const StepData& a, const StepData& b) {
                  if (a.khz == 0) return false;
                  if (b.khz == 0) return true;
                  return a.khz < b.khz;
              });

    selectMemoryByFrequency(khz);
    storeMemories();
    #ifdef DEBUG
    Serial.println("\nMemory added successfully!");
    Serial.println("Memory Array Size: " + String(memoryArraySize));
    debugPrintMemoryArray();
    #endif
}

void deleteMemory() {
    if (memoryArraySize > 0) {
        // Fill the position to be deleted with zeros to mark it as empty
        memoryArray[currentMemoryIndex].steps = 0;
        memoryArray[currentMemoryIndex].khz = 0;
        // Shift all elements after the deleted position to the left
        for (size_t i = currentMemoryIndex; i < memoryArraySize - 1; ++i) {
            memoryArray[i] = memoryArray[i + 1];
        }
        memoryArraySize--;
        if (currentMemoryIndex >= memoryArraySize) {
            if (currentMemoryIndex > 0) {
                currentMemoryIndex = memoryArraySize - 1;
            }
        }
        storeMemories();
        #ifdef DEBUG
        Serial.println("\nMemory " + String(currentMemoryIndex) + " deleted successfully!");
        debugPrintMemoryArray();
        #endif
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Memory ");
        lcd.print(currentMemoryIndex);
        lcd.setCursor(0, 1);
        lcd.print(" deleted");
        delay(1000);
        // select an adiancent memory
        memoryDown();
        // avoid movement triggered by memory_loop()
        currentMemoryIndex = previewMemoryIndex;
        refreshTuningScreen();
    }
}

int findNearestMemoryByFrequency(uint32_t khz, uint32_t maxDeltaKhz) {
    if (memoryArraySize == 0) return -1;

    int      bestIndex = -1;
    uint32_t bestDelta = maxDeltaKhz + 1;  // one more than threshold so the
                                            // first qualifying candidate wins

    for (size_t i = 0; i < memoryArraySize; i++) {
        uint32_t delta = (memoryArray[i].khz > khz)
                         ? memoryArray[i].khz - khz
                         : khz - memoryArray[i].khz;
        if (delta <= maxDeltaKhz && delta < bestDelta) {
            bestDelta = delta;
            bestIndex = (int)i;
        }
    }

    return bestIndex;
}

long interpolatePositionByFrequency(uint32_t khz, uint32_t maxSpanKhz) {
    if (memoryArraySize < 2) return -1;

    // Find the closest memory strictly below khz and the closest strictly above,
    // both within maxSpanKhz.  We need both sides to interpolate.
    int      belowIdx   = -1;
    uint32_t belowDelta = maxSpanKhz + 1;
    int      aboveIdx   = -1;
    uint32_t aboveDelta = maxSpanKhz + 1;

    for (size_t i = 0; i < memoryArraySize; i++) {
        if (memoryArray[i].khz < khz) {
            uint32_t delta = khz - memoryArray[i].khz;
            if (delta <= maxSpanKhz && delta < belowDelta) {
                belowDelta = delta;
                belowIdx   = (int)i;
            }
        } else if (memoryArray[i].khz > khz) {
            uint32_t delta = memoryArray[i].khz - khz;
            if (delta <= maxSpanKhz && delta < aboveDelta) {
                aboveDelta = delta;
                aboveIdx   = (int)i;
            }
        }
    }

    if (belowIdx < 0 || aboveIdx < 0) return -1;  // need both sides

    // Linear interpolation: estimate the motor position proportional to where
    // khz sits between the two bracketing frequencies.
    float ratio       = (float)(khz - memoryArray[belowIdx].khz)
                      / (float)(memoryArray[aboveIdx].khz - memoryArray[belowIdx].khz);
    long  interpolated = memoryArray[belowIdx].steps
                       + (long)(ratio * (memoryArray[aboveIdx].steps - memoryArray[belowIdx].steps));

    #ifdef DEBUG
    Serial.println("[tune] interpolated position: below=" + String(memoryArray[belowIdx].khz)
                 + " kHz steps=" + String(memoryArray[belowIdx].steps)
                 + " above=" + String(memoryArray[aboveIdx].khz)
                 + " kHz steps=" + String(memoryArray[aboveIdx].steps)
                 + " → " + String(khz) + " kHz steps=" + String(interpolated));
    #endif

    return constrain(interpolated, 0L, (long)stepper_endstop_steps);
}

long positionForFrequency(uint32_t khz, const char **why) {
    const char *w = "none";
    long pos = -1;
    int nearest = findNearestMemoryByFrequency(khz, 50);
    if (nearest >= 0 && memoryArray[nearest].khz == khz) {
        pos = memoryArray[nearest].steps;
        w = "memory";
    } else if ((pos = interpolatePositionByFrequency(khz, 1000)) >= 0) {
        w = "interpolated";
    } else if (nearest >= 0) {
        pos = memoryArray[nearest].steps;
        w = "nearest";
    }
    if (pos > stepper_endstop_steps) { pos = -1; w = "none"; }   // invalid memory
    if (why) *why = w;
    return pos;
}

// ── Saving a tuned result ────────────────────────────────────────────────────
// Until 0.14 every tune at a frequency without a memory added one, so the
// bank filled up with memories 1-2 kHz apart and then nothing could be saved
// any more.  A memory is useful when it tells the motor something the others
// do not.  `tol` is half the dip's width in steps: two positions closer than
// that cannot be told apart on the air.
//   1. A memory at exactly khz is updated.
//   2. Otherwise, if the memories already give this position within tol
//      (exact, interpolated or nearest), nothing is saved.
//   3. Otherwise the result is added.
//   4. Bank full: the memory its two neighbours predict best is dropped,
//      because losing it changes the least.
//   5. The result is also evidence about the memories within 50 kHz.  One is
//      proven wrong when it is on the wrong side of the result (a higher
//      frequency always needs more steps) by more than tol, or when it is
//      less than half a dip away in frequency and more than 1.5 tol from
//      where the result puts it.  One tune is not enough: the drive can be tens of steps off for
//      minutes after a long move (160 m), and then the tune is the one that
//      is wrong.  A memory is removed on its second strike, at least
//      MEMORY_STRIKE_GAP_MS after the first; a tune that agrees with it
//      clears the strike.  Strikes are kept in RAM only.

static const unsigned long MEMORY_STRIKE_GAP_MS = 10UL * 60UL * 1000UL;
struct MemoryStrike { uint32_t khz; unsigned long at; };
static MemoryStrike strikes[MEMORY_MAX_SIZE];
static int strikeCount = 0;

static int findStrike(uint32_t khz) {
    for (int i = 0; i < strikeCount; i++) if (strikes[i].khz == khz) return i;
    return -1;
}
static void clearStrike(uint32_t khz) {
    int i = findStrike(khz);
    if (i >= 0) strikes[i] = strikes[--strikeCount];
}
// Forget strikes of memories that no longer exist (deleted or imported over).
static void pruneStrikes() {
    for (int i = 0; i < strikeCount; ) {
        bool exists = false;
        for (size_t j = 0; j < memoryArraySize; j++) if (memoryArray[j].khz == strikes[i].khz) { exists = true; break; }
        if (exists) i++; else strikes[i] = strikes[--strikeCount];
    }
}

static void removeMemoryAt(size_t i) {
    for (size_t j = i; j + 1 < memoryArraySize; j++) memoryArray[j] = memoryArray[j + 1];
    memoryArraySize--;
    memoryArray[memoryArraySize].steps = 0;
    memoryArray[memoryArraySize].khz = 0;
}

static void sortMemories() {
    std::sort(memoryArray, memoryArray + memoryArraySize,
              [](const StepData& a, const StepData& b) {
                  if (a.khz == 0) return false;
                  if (b.khz == 0) return true;
                  return a.khz < b.khz;
              });
}

// Steps per kHz around khz: the median slope between neighbouring memories
// within 150 kHz (the median ignores a memory that is off).  0 if unknown.
static float localStepsPerKhz(uint32_t khz) {
    float slopes[MEMORY_MAX_SIZE];
    int n = 0;
    int prev = -1;
    for (size_t i = 0; i < memoryArraySize; i++) {
        long d = (long)memoryArray[i].khz - (long)khz;
        if (labs(d) > 150) continue;
        if (prev >= 0 && memoryArray[i].khz >= memoryArray[prev].khz + 2) {
            float sl = (float)(memoryArray[i].steps - memoryArray[prev].steps)
                     / (float)(memoryArray[i].khz - memoryArray[prev].khz);
            if (sl > 0) slopes[n++] = sl;
        }
        prev = (int)i;
    }
    if (n < 3) return 0;
    std::sort(slopes, slopes + n);
    return slopes[n / 2];
}

// The memory that its two neighbours (within 1 MHz) predict best, except
// `keepKhz`.  -1 if no memory has two such neighbours.
static int mostPredictableMemory(uint32_t keepKhz) {
    int best = -1;
    float bestDev = 1e9f;
    for (size_t i = 1; i + 1 < memoryArraySize; i++) {
        const StepData &a = memoryArray[i - 1], &m = memoryArray[i], &b = memoryArray[i + 1];
        if (m.khz == keepKhz || b.khz == a.khz) continue;
        if (m.khz - a.khz > 1000 || b.khz - m.khz > 1000) continue;
        float predicted = a.steps + (float)(m.khz - a.khz) / (float)(b.khz - a.khz) * (b.steps - a.steps);
        float dev = fabsf(m.steps - predicted);
        if (dev < bestDev) { bestDev = dev; best = (int)i; }
    }
    return best;
}

bool saveTunedMemory(long steps, uint32_t khz, long averageWithinSteps, long tol, String &note) {
    note = "";
    auto say = [&](const String &text) { note += (note.length() ? "; " : "") + text; };
    uint32_t selectedKhz = currentMemoryIndex < memoryArraySize ? memoryArray[currentMemoryIndex].khz : 0;
    sortMemories();
    pruneStrikes();
    bool changed = false;

    int exact = -1;
    for (size_t i = 0; i < memoryArraySize; i++) {
        if (memoryArray[i].khz == khz) { exact = (int)i; break; }
    }
    bool add = false;
    if (exact >= 0) {
        long old = memoryArray[exact].steps;
        if (labs(old - steps) <= averageWithinSteps) {
            // Inside the drive's positioning scatter: average, so the memory
            // converges instead of carrying whichever offset the last move had.
            steps = lroundf((old + steps) / 2.0f);
        }
        memoryArray[exact].steps = steps;
        clearStrike(khz);
        changed = true;
        say("memory " + String(khz) + " kHz updated: " + String(old) + " -> " + String(steps));
    } else {
        long predicted = positionForFrequency(khz, nullptr);
        if (predicted >= 0 && labs(predicted - steps) <= tol) {
            say("not saved: the memories already give " + String(predicted) + " for " + String(khz)
                + " kHz, " + String(labs(predicted - steps)) + " steps away");
        } else {
            add = true;
        }
    }

    // What this result says about the memories around it.
    if (!positionUnsure) {
        float slope = localStepsPerKhz(khz);
        long nearKhz = slope > 0 ? constrain(lroundf(tol / slope), 1L, 50L) : 1;
        unsigned long now = millis();
        for (size_t i = 0; i < memoryArraySize; ) {
            long dk = (long)memoryArray[i].khz - (long)khz;
            if (dk == 0 || labs(dk) > 50) { i++; continue; }
            long ds = memoryArray[i].steps - steps;
            bool wrongSide = (dk > 0 && ds < -tol) || (dk < 0 && ds > tol);
            // where this result puts that memory, when the slope is known or it is next door
            bool comparable = slope > 0 || labs(dk) <= nearKhz;
            float off = fabsf(ds - slope * dk);
            // next door, "not where the result puts it" needs a margin: two good
            // memories 1 kHz apart were 28 steps off each other at tol 25 (1835/1836)
            bool wrong = wrongSide || (labs(dk) <= nearKhz && off > 1.5f * tol);
            if (!wrong) {
                if (comparable && off <= tol) clearStrike(memoryArray[i].khz);
                i++;
                continue;
            }
            String which = String(memoryArray[i].khz) + " kHz (" + String(memoryArray[i].steps) + ")";
            int st = findStrike(memoryArray[i].khz);
            if (st < 0) {
                if (strikeCount < MEMORY_MAX_SIZE) strikes[strikeCount++] = { memoryArray[i].khz, now };
                say(which + " looks wrong (1 of 2)");
                i++;
            } else if (now - strikes[st].at >= MEMORY_STRIKE_GAP_MS) {
                say("removed " + which + ": proven wrong twice");
                clearStrike(memoryArray[i].khz);
                removeMemoryAt(i);
                changed = true;
            } else {
                i++;   // same episode as the first strike: no new proof
            }
        }
    }

    if (add) {
        if (memoryArraySize >= MEMORY_MAX_SIZE) {
            int drop = mostPredictableMemory(khz);
            if (drop < 0) {
                say("memory full, result not saved");
                if (changed) storeMemories();
                return false;
            }
            say("memories full: dropped " + String(memoryArray[drop].khz) + " kHz ("
                + String(memoryArray[drop].steps) + "), which its neighbours predict");
            clearStrike(memoryArray[drop].khz);
            removeMemoryAt(drop);
        }
        memoryArray[memoryArraySize].steps = steps;
        memoryArray[memoryArraySize].khz   = khz;
        memoryArraySize++;
        changed = true;
        say("saved new memory " + String(khz) + " kHz at " + String(steps));
    }
    if (!changed) return true;

    // Sort by frequency and point the current memory at the saved entry
    sortMemories();
    if (exact >= 0 || add) {
        for (size_t i = 0; i < memoryArraySize; i++) {
            if (memoryArray[i].khz == khz) {
                currentMemoryIndex = (u_int16_t)i;
                previewMemoryIndex = currentMemoryIndex;
                break;
            }
        }
    } else {
        // a memory was removed: keep the selection on the same memory
        u_int16_t idx = memoryArraySize ? memoryArraySize - 1 : 0;
        for (size_t i = 0; i < memoryArraySize; i++) {
            if (memoryArray[i].khz >= selectedKhz) { idx = (u_int16_t)i; break; }
        }
        currentMemoryIndex = previewMemoryIndex = idx;
    }
    storeMemories();
    return true;
}

void deleteAllMemories() {
    memoryArraySize = 0;
    currentMemoryIndex = 0;
    for (size_t i = 0; i < MEMORY_MAX_SIZE; ++i) {
        memoryArray[i].steps = 0;
        memoryArray[i].khz = 0;
    }
    storeMemories();
    #ifdef DEBUG
    Serial.println("\nAll memories deleted successfully!");
    debugPrintMemoryArray();
    #endif
    lcd.clear();
    lcd.print("ALL MEMORIES");
    lcd.setCursor(0, 1);
    lcd.print("DELETED");
    delay(1000);
}

u_int32_t last_preview_memory_set = 0;

void previewMemoryByIndex(u_int16_t index) {
    last_preview_memory_set = millis();
    printSelectedMemory();
    //printSelectedSteps();
    printFrequency(memoryArray[index].khz);
    previewMemoryIndex = index;
}

void memory_loop() {
    if (currentMemoryIndex != previewMemoryIndex && millis() - last_preview_memory_set > 2000) {
        #ifdef DEBUG
        Serial.println("\nmemory_loop()");
        Serial.println("Selecting Memory: ") + String(previewMemoryIndex + 0);  
        #endif
        selectMemoryByIndex(previewMemoryIndex);
    }
}

void memoryUp() {
    // If there is only one memory, select it
    if (memoryArraySize == 1) {
        previewMemoryByIndex(0);
        return; 
    // If there are no memories, or we are at the last memory, do nothing
    } else if (memoryArraySize == 0 || previewMemoryIndex == memoryArraySize - 1) {
        #ifdef DEBUG
        Serial.println("\nMemory Array Size: " + String(memoryArraySize));
        Serial.println("Preview Memory Index: " + String(previewMemoryIndex));
        #endif
        return;
    // If we are not at the last memory, select the next memory
    } else {
        u_int16_t nextMemoryIndex = previewMemoryIndex + 1;
        previewMemoryByIndex(nextMemoryIndex);
    }   
}

void memoryDown() {
    // If there is only one memory, select it
    if (memoryArraySize == 1) {
        previewMemoryByIndex(0);
        return; 
    // If there are no memories, or we are at the first memory, do nothing
    } else if (memoryArraySize == 0 || previewMemoryIndex == 0) {
        #ifdef DEBUG
        Serial.println("\nMemory Array Size: " + String(memoryArraySize));
        Serial.println("Current Memory Index: " + String(previewMemoryIndex));
        #endif
        return;
    // If we are not at the first memory, select the previous memory
    } else {
        u_int16_t nextMemoryIndex = previewMemoryIndex - 1;
        previewMemoryByIndex(nextMemoryIndex);
    }   
}
