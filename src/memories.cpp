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

bool saveTunedMemory(long steps, uint32_t khz, long averageWithinSteps) {
    // A tune at khz is saved at khz: the memory at exactly that frequency is
    // updated, or a new one is added.  Memories at other frequencies are
    // never replaced (the previous version overwrote the nearest memory
    // within 50 kHz, so a tune at 3557 turned the 3573 memory into 3557).
    int exact = -1;
    for (size_t i = 0; i < memoryArraySize; i++) {
        if (memoryArray[i].khz == khz) { exact = (int)i; break; }
    }
    if (exact >= 0) {
        long old = memoryArray[exact].steps;
        if (labs(old - steps) <= averageWithinSteps) {
            // Inside the drive's positioning scatter: average, so the memory
            // converges instead of carrying whichever offset the last move had.
            steps = lroundf((old + steps) / 2.0f);
        }
        #ifdef DEBUG
        Serial.println("[tune] updating memory " + String(khz) + " kHz steps " + String(old)
                       + " -> " + String(steps));
        #endif
        memoryArray[exact].steps = steps;
    } else {
        if (memoryArraySize >= MEMORY_MAX_SIZE) {
            Serial.println("[tune] memory full, " + String(khz) + " kHz not saved");
            return false;
        }
        #ifdef DEBUG
        Serial.println("[tune] saving new memory " + String(khz) + " kHz steps=" + String(steps));
        #endif
        memoryArray[memoryArraySize].steps = steps;
        memoryArray[memoryArraySize].khz   = khz;
        memoryArraySize++;
    }

    // Remove any other entries that share the same motor position as the one
    // we just saved.  Two memories at the same step count are physically
    // redundant — the antenna resonates identically at both frequencies.
    size_t i = 0;
    while (i < memoryArraySize) {
        if (memoryArray[i].khz != khz && memoryArray[i].steps == steps) {
            #ifdef DEBUG
            Serial.println("[tune] removing duplicate position memory "
                         + String(memoryArray[i].khz) + " kHz steps=" + String(steps));
            #endif
            for (size_t j = i; j < memoryArraySize - 1; j++) {
                memoryArray[j] = memoryArray[j + 1];
            }
            memoryArray[memoryArraySize - 1] = {0, 0};
            memoryArraySize--;
        } else {
            i++;
        }
    }

    // Sort by frequency and point the current memory at the saved entry
    std::sort(memoryArray, memoryArray + memoryArraySize,
              [](const StepData& a, const StepData& b) {
                  if (a.khz == 0) return false;
                  if (b.khz == 0) return true;
                  return a.khz < b.khz;
              });
    for (size_t i = 0; i < memoryArraySize; i++) {
        if (memoryArray[i].khz == khz) {
            currentMemoryIndex = (u_int16_t)i;
            previewMemoryIndex = currentMemoryIndex;
            break;
        }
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
