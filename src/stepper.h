#ifndef STEPPER_H
#define STEPPER_H

#include <AccelStepper.h>
#include "debug.h"
#include "rotary.h"
#include "lcd.h"
#include "memories.h"
#include "remote.h"

#define STEPPER_DIR_PIN    27
#define STEPPER_STEP_PIN   25
#define STEPPER_ENABLE_PIN 12

// Delay between energizing the driver and the first step pulse.
#define STEPPER_ENABLE_SETTLE_MS 20

// Programmed stepper position (steps)
extern u_int16_t stepper_programmed_steps;

// Stepper endstop position (steps)
extern u_int16_t stepper_endstop_steps;

// time since the stepper was last enabled
extern uint32_t last_stepper_keep_enabled;

extern AccelStepper stepper;

// Set at boot when the previous session ended with the motor energized.
extern bool positionUnsure;

void stepper_loop();
void stepper_stop();
void stepper_keep_enabled();
void stepper_set_moving_flag(bool moving);
// Read the persisted moving flag (call once at boot, after preferences.begin).
bool stepper_load_moving_flag();

#endif
