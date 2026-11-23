#include "stepper.h"

uint32_t last_stepper_keep_enabled = 0;
u_int16_t stepper_current_steps;
u_int16_t stepper_programmed_steps;
u_int16_t stepper_endstop_steps;
LoopStepper stepper;
void (*stepper_wait_hook)() = nullptr;
static FastAccelStepperEngine stepperEngine;

// ---------------------------------------------------------------------------
// LoopStepper
// ---------------------------------------------------------------------------

bool LoopStepper::begin(uint8_t stepPin, uint8_t dirPin) {
    stepperEngine.init();
    _s = stepperEngine.stepperConnectToPin(stepPin);
    if (!_s) {
        Serial.println("ERROR: FastAccelStepper could not attach to the step pin");
        return false;
    }
    // HIGH on DIR counts up, as with AccelStepper's DRIVER mode.
    _s->setDirectionPin(dirPin, true, STEPPER_DIR_CHANGE_DELAY_US);
    return true;
}

long LoopStepper::currentPosition() const {
    return _s ? _s->getCurrentPosition() : 0;
}

long LoopStepper::targetPosition() const {
    if (!_s) return 0;
    return _hasPending ? _pending : _s->targetPos();
}

bool LoopStepper::isRunning() const {
    return _s && (_s->isRunning() || _hasPending);
}

long LoopStepper::distanceToGo() const {
    if (!_s) return 0;
    long cur = _s->getCurrentPosition();
    if (_hasPending) {
        long d = _pending - cur;
        if (d != 0) return d;
    }
    if (_s->isRunning()) {
        long d = _s->targetPos() - cur;
        return d != 0 ? d : 1;  // still finishing (e.g. last step in flight)
    }
    return 0;
}

void LoopStepper::moveTo(long position) {
    if (!_s) return;
    if (_s->isRunning()) {
        long cur = _s->getCurrentPosition();
        bool movingUp = _s->targetPos() > cur;
        bool reverses = movingUp ? (position < cur) : (position > cur);
        if (!reverses) {
            _hasPending = false;
            _s->moveTo(position);
            if (_s->targetPos() == position) return;
            // Not accepted (e.g. inside the stopping distance): fall through
            // and treat it like a reversal.
        }
        // Reversal: decelerate to a stop, run() starts the move afterwards.
        _pending = position;
        _hasPending = true;
        _s->stopMove();
        return;
    }
    _hasPending = false;
    MoveResultCode rc = _s->moveTo(position);
    if (rc != MOVE_OK) {
        Serial.println("ERROR: moveTo(" + String(position) + ") failed, code "
                       + String((int)rc));
    }
}

void LoopStepper::run() {
    if (_s && _hasPending && !_s->isRunning()) {
        _hasPending = false;
        _s->moveTo(_pending);
    }
}

void LoopStepper::runToPosition() {
    while (distanceToGo() != 0) {
        run();
        if (stepper_wait_hook) stepper_wait_hook();
        delay(1);  // yields to WiFi/RTOS; steps are generated in hardware
    }
}

void LoopStepper::runToNewPosition(long position) {
    moveTo(position);
    runToPosition();
}

void LoopStepper::setCurrentPosition(long position) {
    if (!_s) return;
    _hasPending = false;
    _s->setCurrentPosition(position);
}

void LoopStepper::stop() {
    if (!_s) return;
    _hasPending = false;
    _s->stopMove();
}

void LoopStepper::setMaxSpeed(float stepsPerSecond) {
    if (!_s) return;
    _s->setSpeedInHz((uint32_t)lroundf(stepsPerSecond));
    if (_s->isRunning()) _s->applySpeedAcceleration();
}

void LoopStepper::setAcceleration(float stepsPerSecond2) {
    if (!_s) return;
    _s->setAcceleration((int32_t)lroundf(stepsPerSecond2));
    if (_s->isRunning()) _s->applySpeedAcceleration();
}

// True when the last session ended (power loss, reset, crash) while the motor
// was energized, i.e. possibly mid-move, so the saved position may not match
// the capacitor.  Cleared by anything that re-establishes the position: a
// successful tune, setting the position explicitly, or adjust mode.
bool positionUnsure = false;

float motionMaxSpeed = STEPPER_DEFAULT_MAX_SPEED;
float motionAcceleration = STEPPER_DEFAULT_ACCELERATION;

void stepper_set_motion(float maxSpeed, float acceleration) {
    motionMaxSpeed = constrain(maxSpeed, STEPPER_MIN_SPEED, STEPPER_MAX_SPEED);
    motionAcceleration = constrain(acceleration, STEPPER_MIN_ACCEL, STEPPER_MAX_ACCEL);
    stepper.setMaxSpeed(motionMaxSpeed);
    stepper.setAcceleration(motionAcceleration);
    #ifdef DEBUG
    Serial.println("Motion profile: maxSpeed=" + String(motionMaxSpeed, 0)
                   + " acceleration=" + String(motionAcceleration, 0));
    #endif
}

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

    // Keep the driver energized while moving and for 500 ms after the move
    // ends (the rotor settles before the coils are released).  With hardware
    // step generation a move can outlast the command by many seconds.
    if (stepper.isRunning()) {
        last_stepper_keep_enabled = millis();
    }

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
    stepper.setAcceleration(motionAcceleration);  // back to the normal profile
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
