#include <Wire.h>
#include <math.h>
#include <Adafruit_NeoPixel.h>

// ================= PIN & HARDWARE CONFIG =================
#define SWITCH_PIN       2     // sw1:2 -> D2, sw1:3 -> GND (Right = ON)
#define LED_PIN          3     // strip1:DIN -> D3
#define NUM_LEDS         16    // strip1 (8) + strip2 (8)
#define MODE_BTN_PIN     4     // btn1 -> D4 & GND (White -> Red -> Blue -> Green -> Off)
#define FLASH_BTN_PIN    5     // btn2 -> D5 & GND (Toggle 80ms flash for active colour)
#define BUZZER_PIN       9     // bz1 -> D9 & GND

// ================= TONE CONFIG (Hz & ms) =================
#define TONE_SWING_LEFT  262   // Sound 1 (C4)
#define TONE_SWING_RIGHT 330   // Sound 2 (E4)
#define TONE_SWING_UP    440   // Sound 3 (A4)
#define TONE_SWING_DOWN  587   // Sound 4 (D5)
#define TONE_DURATION    250   // Tone length in ms

// ================= TUNING PARAMETERS =====================
#define MPU_ADDR         0x68  // MPU6050 I2C address
#define MOTION_DEADZONE  20.0  // deg/s: below this = stationary (silence piezo)
#define SWING_THRESHOLD  150.0 // deg/s: above this = trigger swing tone
#define SWING_COOLDOWN   400   // Min ms between swing tones
#define BLINK_INTERVAL   80    // 80ms flash interval
#define DEBOUNCE_DELAY   50    // Switch & button debounce time (ms)

// ================= OBJECTS & STATE =======================
Adafruit_NeoPixel strip(NUM_LEDS, LED_PIN, NEO_GRB + NEO_KHZ800);

enum SaberMode {
  MODE_OFF,
  MODE_WHITE,
  MODE_RED,
  MODE_BLUE,
  MODE_GREEN
};

SaberMode currentMode = MODE_OFF;
bool gyroActive = false;
bool isFlashing = false;
bool flashLedOn = true;

// Debounce state: Slide Switch (D2)
bool lastSwitchReading = HIGH;
bool switchState = HIGH;
unsigned long lastSwitchDebounceTime = 0;

// Debounce state: LED Colour Button (D4)
bool lastModeBtnReading = HIGH;
bool modeBtnState = HIGH;
unsigned long lastModeBtnDebounceTime = 0;

// Debounce state: Flash Button (D5)
bool lastFlashBtnReading = HIGH;
bool flashBtnState = HIGH;
unsigned long lastFlashBtnDebounceTime = 0;

// Non-blocking timers
unsigned long lastBlinkTime = 0;
unsigned long lastSwingTime = 0;

// ================= SETUP =================================
void setup() {
  Serial.begin(9600);

  pinMode(SWITCH_PIN, INPUT_PULLUP);
  pinMode(MODE_BTN_PIN, INPUT_PULLUP);
  pinMode(FLASH_BTN_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  noTone(BUZZER_PIN);

  // Initialize LED strips
  strip.begin();
  strip.setBrightness(200);
  setBladeColor(0, 0, 0);

  // Wake up MPU6050 (SDA=A4, SCL=A5)
  Wire.begin();
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0x00);
  Wire.endTransmission(true);

  // Capture initial slide switch state
  switchState = digitalRead(SWITCH_PIN);
  lastSwitchReading = switchState;

  if (switchState == LOW) {
    gyroActive = true;
    Serial.println("Switch ON - Gyroscope ON, LEDs OFF. Press D4 for colours, D5 to flash.");
  } else {
    turnOffAll();
    Serial.println("Switch OFF - Gyroscope OFF, LEDs OFF.");
  }
}

// ================= MAIN LOOP =============================
void loop() {
  // 1. Check main switch (debounced)
  handleSwitch();
  if (switchState == HIGH) {
    return; // Switch OFF -> Gyroscope OFF & LED strips OFF -> loop back to Start
  }

  // 2. Check both pushbuttons (debounced)
  handleModeButton();
  handleFlashButton();

  // 3. Handle 80ms flashing for whichever colour is currently ON
  if (currentMode != MODE_OFF && isFlashing) {
    if (millis() - lastBlinkTime >= BLINK_INTERVAL) {
      lastBlinkTime = millis();
      flashLedOn = !flashLedOn;
      updateBlade();
    }
  }

  // 4. Gyroscope active whenever Switch is ON (silent when stationary)
  if (gyroActive) {
    checkGyroSwings();
  }
}

// ================= INPUT HANDLERS ========================
void handleSwitch() {
  bool reading = digitalRead(SWITCH_PIN);

  if (reading != lastSwitchReading) {
    lastSwitchDebounceTime = millis();
  }

  if ((millis() - lastSwitchDebounceTime) > DEBOUNCE_DELAY) {
    if (reading != switchState) {
      switchState = reading;

      if (switchState == LOW) {
        gyroActive = true;
        Serial.println("Switch ON - Gyroscope ON, LEDs OFF.");
      } else {
        turnOffAll();
        Serial.println("Switch OFF - Gyroscope OFF, LEDs OFF.");
      }
    }
  }
  lastSwitchReading = reading;
}

void handleModeButton() {
  bool reading = digitalRead(MODE_BTN_PIN);

  if (reading != lastModeBtnReading) {
    lastModeBtnDebounceTime = millis();
  }

  if ((millis() - lastModeBtnDebounceTime) > DEBOUNCE_DELAY) {
    if (reading != modeBtnState) {
      modeBtnState = reading;

      if (modeBtnState == LOW) {
        advanceMode();
      }
    }
  }
  lastModeBtnReading = reading;
}

void handleFlashButton() {
  bool reading = digitalRead(FLASH_BTN_PIN);

  if (reading != lastFlashBtnReading) {
    lastFlashBtnDebounceTime = millis();
  }

  if ((millis() - lastFlashBtnDebounceTime) > DEBOUNCE_DELAY) {
    if (reading != flashBtnState) {
      flashBtnState = reading;

      // Only toggle flashing when an LED colour is ON
      if (flashBtnState == LOW && currentMode != MODE_OFF) {
        isFlashing = !isFlashing;
        lastBlinkTime = millis();

        if (isFlashing) {
          flashLedOn = false;
          Serial.println("Flash: ON (80ms interval)");
        } else {
          flashLedOn = true;
          Serial.println("Flash: OFF (solid colour)");
        }
        updateBlade();
      }
    }
  }
  lastFlashBtnReading = reading;
}

// ================= MODE & LED CONTROL ====================
void advanceMode() {
  switch (currentMode) {
    case MODE_OFF:
      currentMode = MODE_WHITE;
      Serial.println("LED strips: WHITE");
      break;

    case MODE_WHITE:
      currentMode = MODE_RED;
      Serial.println("LED strips: RED");
      break;

    case MODE_RED:
      currentMode = MODE_BLUE;
      Serial.println("LED strips: BLUE");
      break;

    case MODE_BLUE:
      currentMode = MODE_GREEN;
      Serial.println("LED strips: GREEN");
      break;

    case MODE_GREEN:
      turnOffLedsOnly();
      Serial.println("LED strips: OFF (Gyroscope still ON)");
      return;
  }

  updateBlade();
}

void turnOffLedsOnly() {
  currentMode = MODE_OFF;
  isFlashing = false;
  flashLedOn = true;
  setBladeColor(0, 0, 0);
}

void turnOffAll() {
  turnOffLedsOnly();
  gyroActive = false;
  noTone(BUZZER_PIN);
}

void updateBlade() {
  if (currentMode == MODE_OFF || (isFlashing && !flashLedOn)) {
    setBladeColor(0, 0, 0);
    return;
  }

  switch (currentMode) {
    case MODE_WHITE: setBladeColor(255, 255, 255); break;
    case MODE_RED:   setBladeColor(255, 0, 0);     break;
    case MODE_BLUE:  setBladeColor(0, 0, 255);     break;
    case MODE_GREEN: setBladeColor(0, 255, 0);     break;
    default:         setBladeColor(0, 0, 0);       break;
  }
}

void setBladeColor(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < NUM_LEDS; i++) {
    strip.setPixelColor(i, strip.Color(r, g, b));
  }
  strip.show();
}

// ================= GYROSCOPE & AUDIO =====================
void checkGyroSwings() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x43);
  Wire.endTransmission(false);
  Wire.requestFrom(MPU_ADDR, 6, true);

  if (Wire.available() < 6) {
    noTone(BUZZER_PIN);
    return;
  }

  int16_t rawGx = (Wire.read() << 8) | Wire.read();
  int16_t rawGy = (Wire.read() << 8) | Wire.read();
  int16_t rawGz = (Wire.read() << 8) | Wire.read();

  float gx = rawGx / 131.0;
  float gy = rawGy / 131.0;
  float gz = rawGz / 131.0;

  // Silence piezo immediately if no motion is detected
  bool motionDetected = (fabs(gx) > MOTION_DEADZONE) ||
                        (fabs(gy) > MOTION_DEADZONE) ||
                        (fabs(gz) > MOTION_DEADZONE);

  if (!motionDetected) {
    noTone(BUZZER_PIN);
    return;
  }

  if (millis() - lastSwingTime < SWING_COOLDOWN) {
    return;
  }

  if (gz > SWING_THRESHOLD) {
    tone(BUZZER_PIN, TONE_SWING_LEFT, TONE_DURATION);
    Serial.println("SWING LEFT -> Sound 1 (262 Hz)");
    lastSwingTime = millis();
  } else if (gz < -SWING_THRESHOLD) {
    tone(BUZZER_PIN, TONE_SWING_RIGHT, TONE_DURATION);
    Serial.println("SWING RIGHT -> Sound 2 (330 Hz)");
    lastSwingTime = millis();
  } else if (gy > SWING_THRESHOLD) {
    tone(BUZZER_PIN, TONE_SWING_UP, TONE_DURATION);
    Serial.println("SWING UP -> Sound 3 (440 Hz)");
    lastSwingTime = millis();
  } else if (gy < -SWING_THRESHOLD) {
    tone(BUZZER_PIN, TONE_SWING_DOWN, TONE_DURATION);
    Serial.println("SWING DOWN -> Sound 4 (587 Hz)");
    lastSwingTime = millis();
  }
}
