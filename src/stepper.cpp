#include "stepper.h"

uint32_t last_stepper_keep_enabled = 0;
u_int16_t stepper_current_steps;
u_int16_t stepper_programmed_steps;
u_int16_t stepper_endstop_steps;
AccelStepper stepper(AccelStepper::DRIVER, STEPPER_STEP_PIN, STEPPER_DIR_PIN);

// True when the last session ended (power loss, reset, crash) while the motor
// was energized, i.e. possibly mid-move, so the saved position may not match
// the capacitor.  Cleared by anything that re-establishes the position: a
// successful tune, setting the position explicitly, or adjust mode.
bool positionUnsure = false;

// Mirror of the MOVING_KEY flag in NVS, so we only write on transitions.
static bool movingFlagStored = false;

bool stepper_load_moving_flag() {
    movingFlagStored = preferences.getBool(MOVING_KEY, false);
    return movingFlagStored;
}

void stepper_set_moving_flag(bool moving) {
    if (moving == movingFlagStored) return;
    preferences.putBool(MOVING_KEY, moving);
    movingFlagStored = moving;
}

void stepper_loop() {

    if (millis() - last_stepper_keep_enabled > 500 &&
        digitalRead(STEPPER_ENABLE_PIN) == LOW &&
        stepper.distanceToGo() == 0) {

        digitalWrite(STEPPER_ENABLE_PIN, HIGH);

        // Sync the programmed position and the rotary encoder with where the
        // motor actually is, at every position including 0 and the endstop.
        // fireCallback=false is essential: resetPosition() would otherwise
        // call rotate(), which re-enables the motor and runs it to the
        // encoder's value (clamped to the encoder's bounds).
        stepper_programmed_steps = stepper.currentPosition();
        r.resetPosition(stepper_programmed_steps, false);
        #ifdef DEBUG
        Serial.println("\nstepper_loop()");
        Serial.println("Disabled Stepper");
        Serial.println("Stepper Programmed Position: " + String(stepper_programmed_steps));
        #endif

        printStepperPosition();
        if (!adjusting) {
            printCapacity();
            printSelectedMemory();
            updatePosition();
            // Position is safely stored: a power loss from here on is clean.
            stepper_set_moving_flag(false);
        }
    }

    if (stepper.distanceToGo() != 0) {

       stepper.run();

    } else {
        // only poll the rotary encoder when the stepper is not moving
        r.loop();
    }

}

void stepper_stop() {

    #ifdef DEBUG
    Serial.println("Stop pressed at " + String(stepper.currentPosition()));
    #endif
    stepper.setAcceleration(4000);
    stepper.stop();
    while (stepper.distanceToGo() != 0) {
        stepper.run();
    }
    stepper_programmed_steps = stepper.currentPosition();
    Serial.println("Stopped at " + String(stepper_programmed_steps));
    r.resetPosition(stepper_programmed_steps);
    stepper.setAcceleration(500);
    lcd.clear();
    lcd.print("STOP! ");
    delay(2000);

}

void stepper_keep_enabled() {
  if (digitalRead(STEPPER_ENABLE_PIN) == HIGH) {
    // Coming out of the disabled state: record that a move is in progress
    // (before any step is issued), energize the coils, and give the coil
    // current and the rotor time to settle before the first step pulse.
    stepper_set_moving_flag(true);
    digitalWrite(STEPPER_ENABLE_PIN, LOW);
    delay(STEPPER_ENABLE_SETTLE_MS);
  }
  last_stepper_keep_enabled = millis();
}
