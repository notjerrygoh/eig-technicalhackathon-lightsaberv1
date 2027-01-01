// Does not include the led strips, uses RGB led as a test

#include <Wire.h>
#include <SoftwareSerial.h>

// ================= RGB LED CONFIG ========================
#define RED_PIN          6      // Red leg   -> D6 (via 220-330 ohm resistor)
#define GREEN_PIN        7      // Green leg -> D7 (via 220-330 ohm resistor)
#define BLUE_PIN         8      // Blue leg  -> D8 (via 220-330 ohm resistor)
#define COMMON_ANODE     false  // false = longest leg -> GND | true = longest leg -> 5V

// ================= OTHER PINS (UNO & NANO) ===============
#define POWER_BTN_PIN    2      // D2 & GND: Falling-edge master power toggle (ON <-> OFF)
#define MODE_BTN_PIN     4      // D4 & GND: WHITE -> RED -> BLUE -> GREEN -> OFF
#define FLASH_BTN_PIN    5      // D5 & GND: Toggle 80 ms flash on active RGB colour
#define MP3_RX_PIN       10     // Unused at runtime (RX interrupts disabled)
#define MP3_TX_PIN       11     // Arduino D11 -> OPEN-SMART MP3 RX

// ================= OPEN-SMART MP3 CONFIG =================
#define MP3_VOLUME         18   // Lowered from 25 to prevent USB 5V brown-out crashes (0..30)
#define TRACK_SWING_LEFT   1    // Swing Left & Yaw Left
#define TRACK_SWING_RIGHT  2    // Swing Right & Yaw Right
#define TRACK_SWING_UP     3
#define TRACK_SWING_DOWN   4

// ================= TIMING & GYRO CONFIG ==================
const uint8_t MPU_ADDR              = 0x68;
const float   GYRO_SCALE            = 65.5f;  // +/-500 deg/s (FS_SEL = 1)
const float   DEADZONE_DPS          = 12.0f;  // deg/s: below this = STILL
const float   SWING_THRESHOLD_DPS   = 80.0f;  // deg/s: ~50 (gentle) to ~150 (hard)
const bool    INVERT_X_YAW          = false;  // Set true if yaw left/right sounds are reversed
const unsigned long SAMPLE_MS       = 10;     // 100 Hz gyro polling
const unsigned long SWING_COOLDOWN  = 800;    // Min ms between swing tracks
const unsigned long BLINK_INTERVAL  = 80;     // RGB flash speed (ms)
const unsigned long DEBOUNCE_MS     = 50;     // Button debounce window (ms)
const unsigned long HEALTH_CHECK_MS = 2000;   // Auto-wake sleep check interval
const unsigned long ERR_PRINT_MS    = 1000;   // Rate-limit I2C error prints
const uint8_t       CONFIRM_SAMPLES = 2;      // Consecutive hits to reject spikes

const int32_t DEADZONE_RAW     = (int32_t)(DEADZONE_DPS * GYRO_SCALE);
const int32_t SWING_THRESH_RAW = (int32_t)(SWING_THRESHOLD_DPS * GYRO_SCALE);

const uint8_t ERR_SHORT_READ = 9;
const uint8_t ERR_GLITCH     = 10;

// MPU6050 registers
const uint8_t REG_SMPLRT_DIV = 0x19;
const uint8_t REG_CONFIG     = 0x1A;
const uint8_t REG_GYRO_CFG   = 0x1B;
const uint8_t REG_GYRO_XOUT  = 0x43;
const uint8_t REG_PWR_MGMT_1 = 0x6B;

// ================= TYPES & OBJECTS =======================
enum SaberMode : uint8_t {
  MODE_OFF,
  MODE_WHITE,
  MODE_RED,
  MODE_BLUE,
  MODE_GREEN
};

enum SwingDir : uint8_t {
  DIR_NONE,
  DIR_LEFT,
  DIR_RIGHT,
  DIR_UP,
  DIR_DOWN,
  DIR_YAW_LEFT,
  DIR_YAW_RIGHT
};

struct EdgeButton {
  uint8_t       pin;
  bool          lastRaw;
  bool          stableState;
  unsigned long lastChangeMs;
};

SoftwareSerial mp3Serial(MP3_RX_PIN, MP3_TX_PIN);

// Pushbuttons (all INPUT_PULLUP, falling-edge triggered)
EdgeButton btnPower = { POWER_BTN_PIN, HIGH, HIGH, 0 };
EdgeButton btnMode  = { MODE_BTN_PIN,  HIGH, HIGH, 0 };
EdgeButton btnFlash = { FLASH_BTN_PIN, HIGH, HIGH, 0 };

// Saber state
bool      saberOn      = false;
SaberMode currentMode  = MODE_OFF;
bool      isFlashing   = false;
bool      flashLedOn   = true;
bool      heartbeatOn  = false;

// Gyro & diagnostic state
int16_t  biasX = 0, biasY = 0, biasZ = 0;
SwingDir lastCandidate = DIR_NONE;
uint8_t  confirmCount  = 0;
uint8_t  errStreak     = 0;
uint32_t okCount       = 0;
uint32_t dropCount     = 0;
uint16_t recCount      = 0;
uint16_t timeoutCount  = 0;

// Timers
unsigned long lastBlinkMs     = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastSampleMs    = 0;
unsigned long lastSwingMs     = 0;
unsigned long lastHealthMs    = 0;
unsigned long lastErrPrintMs  = 0;

// ================= FALLING-EDGE BUTTONS ==================
void initButton(EdgeButton &btn, unsigned long now) {
  pinMode(btn.pin, INPUT_PULLUP);
  bool initial     = digitalRead(btn.pin);
  btn.lastRaw      = initial;
  btn.stableState  = initial;
  btn.lastChangeMs = now;
}

bool detectFallingEdge(EdgeButton &btn, unsigned long now) {
  bool raw = digitalRead(btn.pin);

  if (raw != btn.lastRaw) {
    btn.lastChangeMs = now;
    btn.lastRaw      = raw;
  }

  if ((now - btn.lastChangeMs) >= DEBOUNCE_MS && raw != btn.stableState) {
    bool prevStable = btn.stableState;
    btn.stableState = raw;
    if (prevStable == HIGH && btn.stableState == LOW) {
      return true;
    }
  }
  return false;
}

// ================= OPEN-SMART MP3 UART (TX-ONLY) =========
void sendMp3Cmd(uint8_t cmd) {
  uint8_t pkt[4] = { 0x7E, 0x02, cmd, 0xEF };
  mp3Serial.write(pkt, 4);
}

void sendMp3Cmd1(uint8_t cmd, uint8_t p1) {
  uint8_t pkt[5] = { 0x7E, 0x03, cmd, p1, 0xEF };
  mp3Serial.write(pkt, 5);
}

void sendMp3Cmd2(uint8_t cmd, uint8_t p1, uint8_t p2) {
  uint8_t pkt[6] = { 0x7E, 0x04, cmd, p1, p2, 0xEF };
  mp3Serial.write(pkt, 6);
}

void initMp3Player() {
  mp3Serial.begin(9600);
  mp3Serial.stopListening();      // Disable D10 RX interrupts so MP3 never clashes with I2C
  delay(500);
  sendMp3Cmd1(0x35, 0x01);        // Select microSD / TF card
  delay(200);
  sendMp3Cmd1(0x31, MP3_VOLUME);  // Set volume (0..30)
  delay(100);
}

void playTrack(uint16_t trackNum, const __FlashStringHelper* label) {
  sendMp3Cmd2(0x41, (uint8_t)(trackNum >> 8), (uint8_t)(trackNum & 0xFF));
  Serial.print(F(">>> "));
  Serial.print(label);
  Serial.print(F(" -> Track "));
  Serial.println(trackNum);
}

void stopTrack() {
  sendMp3Cmd(0x0E);
}

// ================= RGB LED & POWER CONTROL ===============
void setRgbColor(bool rOn, bool gOn, bool bOn) {
  if (COMMON_ANODE) {
    digitalWrite(RED_PIN,   rOn ? LOW : HIGH);
    digitalWrite(GREEN_PIN, gOn ? LOW : HIGH);
    digitalWrite(BLUE_PIN,  bOn ? LOW : HIGH);
  } else {
    digitalWrite(RED_PIN,   rOn ? HIGH : LOW);
    digitalWrite(GREEN_PIN, gOn ? HIGH : LOW);
    digitalWrite(BLUE_PIN,  bOn ? HIGH : LOW);
  }
}

void updateRgbLed() {
  if (!saberOn || currentMode == MODE_OFF || (isFlashing && !flashLedOn)) {
    setRgbColor(false, false, false);
    return;
  }

  switch (currentMode) {
    case MODE_WHITE: setRgbColor(true,  true,  true);  break;
    case MODE_RED:   setRgbColor(true,  false, false); break;
    case MODE_BLUE:  setRgbColor(false, false, true);  break;
    case MODE_GREEN: setRgbColor(false, true,  false); break;
    default:         setRgbColor(false, false, false); break;
  }
}

void turnOffRgbOnly() {
  currentMode = MODE_OFF;
  isFlashing  = false;
  flashLedOn  = true;
  setRgbColor(false, false, false);
}

void setSaberPower(bool on, unsigned long now) {
  saberOn       = on;
  lastCandidate = DIR_NONE;
  confirmCount  = 0;

  if (saberOn) {
    lastSampleMs = now;
    Serial.println(F("Power: ON  (Gyro ON | D4: colour, D5: flash)"));
  } else {
    turnOffRgbOnly();
    stopTrack();
    Serial.println(F("Power: OFF (Gyro OFF | RGB OFF | Audio Stopped)"));
  }
}

void advanceMode() {
  switch (currentMode) {
    case MODE_OFF:   currentMode = MODE_WHITE; Serial.println(F("RGB: WHITE")); break;
    case MODE_WHITE: currentMode = MODE_RED;   Serial.println(F("RGB: RED"));   break;
    case MODE_RED:   currentMode = MODE_BLUE;  Serial.println(F("RGB: BLUE"));  break;
    case MODE_BLUE:  currentMode = MODE_GREEN; Serial.println(F("RGB: GREEN")); break;
    case MODE_GREEN:
      turnOffRgbOnly();
      Serial.println(F("RGB: OFF (Gyro still ON)"));
      return;
  }
  updateRgbLed();
}

void toggleFlash(unsigned long now) {
  if (currentMode == MODE_OFF) return;

  isFlashing  = !isFlashing;
  lastBlinkMs = now;
  flashLedOn  = !isFlashing;
  Serial.println(isFlashing ? F("RGB Flash: ON (80 ms)") : F("RGB Flash: OFF"));
  updateRgbLed();
}

// ================= MPU6050 + I2C RECOVERY ================
// Manually clocks SCL up to 9 times + STOP to free a slave holding SDA low
void unstickI2CBus() {
  Wire.end();
  pinMode(SDA, INPUT_PULLUP);
  pinMode(SCL, OUTPUT);
  digitalWrite(SCL, HIGH);
  delayMicroseconds(10);

  for (uint8_t i = 0; i < 9; i++) {
    if (digitalRead(SDA) == HIGH) break;
    digitalWrite(SCL, LOW);
    delayMicroseconds(10);
    digitalWrite(SCL, HIGH);
    delayMicroseconds(10);
  }

  // Manual STOP condition (SDA LOW -> HIGH while SCL HIGH)
  pinMode(SDA, OUTPUT);
  digitalWrite(SDA, LOW);
  delayMicroseconds(10);
  digitalWrite(SCL, HIGH);
  delayMicroseconds(10);
  digitalWrite(SDA, HIGH);
  delayMicroseconds(10);

  pinMode(SDA, INPUT_PULLUP);
  pinMode(SCL, INPUT_PULLUP);
}

void initBus() {
  Wire.begin();
  Wire.setClock(50000UL);
#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(15000, true); // 15 ms timeout + auto TWI hardware reset
  Wire.clearWireTimeoutFlag();
#endif
}

void checkWireTimeout() {
#if defined(WIRE_HAS_TIMEOUT)
  if (Wire.getWireTimeoutFlag()) {
    Wire.clearWireTimeoutFlag();
    timeoutCount++;
  }
#endif
}

uint8_t writeReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(val);
  uint8_t err = Wire.endTransmission(true);
  checkWireTimeout();
  return err;
}

bool readReg(uint8_t reg, uint8_t &outVal) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  uint8_t err = Wire.endTransmission(true);
  checkWireTimeout();
  if (err != 0) return false;

  uint8_t got = Wire.requestFrom(MPU_ADDR, (uint8_t)1, (uint8_t)true);
  checkWireTimeout();
  if (got != 1 || !Wire.available()) {
    while (Wire.available()) Wire.read();
    return false;
  }
  outVal = Wire.read();
  return true;
}

bool initMPU() {
  if (writeReg(REG_PWR_MGMT_1, 0x01) != 0) return false; // Wake + X-gyro PLL
  delay(20);
  if (writeReg(REG_CONFIG,     0x03) != 0) return false; // DLPF ~42 Hz
  if (writeReg(REG_SMPLRT_DIV, 0x09) != 0) return false; // 100 Hz
  if (writeReg(REG_GYRO_CFG,   0x08) != 0) return false; // +/-500 deg/s
  return true;
}

void recoverBusAndMPU() {
  unstickI2CBus();
  delay(2);
  initBus();
  if (initMPU()) {
    recCount++;
    Serial.print(F("[I2C/MPU RECOVERED #"));
    Serial.print(recCount);
    Serial.println(']');
  }
}

uint8_t readGyroRaw(int16_t &rx, int16_t &ry, int16_t &rz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(REG_GYRO_XOUT);
  uint8_t err = Wire.endTransmission(true);
  checkWireTimeout();
  if (err != 0) return err;

  uint8_t got = Wire.requestFrom(MPU_ADDR, (uint8_t)6, (uint8_t)true);
  checkWireTimeout();
  if (got != 6 || Wire.available() < 6) {
    while (Wire.available()) Wire.read();
    return ERR_SHORT_READ;
  }

  uint8_t xH = Wire.read(); uint8_t xL = Wire.read();
  uint8_t yH = Wire.read(); uint8_t yL = Wire.read();
  uint8_t zH = Wire.read(); uint8_t zL = Wire.read();

  rx = (int16_t)(((uint16_t)xH << 8) | xL);
  ry = (int16_t)(((uint16_t)yH << 8) | yL);
  rz = (int16_t)(((uint16_t)zH << 8) | zL);

  if (rx == -1 && ry == -1 && rz == -1) return ERR_GLITCH;
  return 0;
}

void calibrateGyro() {
  Serial.println(F("Calibrating gyro (keep still ~1s)..."));
  int32_t sumX = 0, sumY = 0, sumZ = 0;
  uint8_t good = 0;
  unsigned long startMs = millis();

  while (good < 60 && (millis() - startMs < 1200)) {
    int16_t rx, ry, rz;
    if (readGyroRaw(rx, ry, rz) == 0) {
      sumX += rx; sumY += ry; sumZ += rz;
      good++;
    }
    delay(10);
  }

  if (good >= 15) {
    biasX = (int16_t)(sumX / good);
    biasY = (int16_t)(sumY / good);
    biasZ = (int16_t)(sumZ / good);
    Serial.print(F("Calibration OK ("));
    Serial.print(good);
    Serial.println(F(" samples)."));
  } else {
    biasX = biasY = biasZ = 0;
    Serial.println(F("Calibration skipped (check MPU6050 wiring)."));
  }
}

void checkGyroSwings(unsigned long now) {
  if (now - lastSampleMs < SAMPLE_MS) return;
  lastSampleMs = now;

  int16_t rx, ry, rz;
  uint8_t err = readGyroRaw(rx, ry, rz);
  if (err != 0) err = readGyroRaw(rx, ry, rz); // 1 silent retry

  if (err != 0) {
    dropCount++;
    errStreak++;
    if (now - lastErrPrintMs >= ERR_PRINT_MS) {
      lastErrPrintMs = now;
      Serial.print(F("MPU ERR="));  Serial.print(err);
      Serial.print(F(" drop="));    Serial.print(dropCount);
      Serial.print(F(" rec="));     Serial.print(recCount);
      Serial.print(F(" to="));      Serial.println(timeoutCount);
    }
    if (errStreak >= 3) {
      errStreak = 0;
      recoverBusAndMPU();
    }
    return;
  }
  errStreak = 0;
  okCount++;

  if (now - lastHealthMs >= HEALTH_CHECK_MS) {
    lastHealthMs = now;
    uint8_t pwr = 0;
    if (readReg(REG_PWR_MGMT_1, pwr) && (pwr & 0x40)) {
      initMPU();
      recCount++;
      Serial.println(F("[MPU AUTO-WAKE]"));
    }
  }

  int32_t gx = (int32_t)rx - biasX;
  int32_t gy = (int32_t)ry - biasY;
  int32_t gz = (int32_t)rz - biasZ;

  int32_t ax = labs(gx), ay = labs(gy), az = labs(gz);
  int32_t peak = ax;
  if (ay > peak) peak = ay;
  if (az > peak) peak = az;

  if (peak < DEADZONE_RAW) {
    lastCandidate = DIR_NONE;
    confirmCount  = 0;
    return;
  }

  SwingDir candidate = DIR_NONE;
  if (peak >= SWING_THRESH_RAW) {
    if (az >= ax && az >= ay) {
      candidate = (gz > 0) ? DIR_LEFT : DIR_RIGHT;
    } else if (ay >= ax && ay >= az) {
      candidate = (gy > 0) ? DIR_UP : DIR_DOWN;
    } else {
      bool yawLeft = INVERT_X_YAW ? (gx < 0) : (gx > 0);
      candidate = yawLeft ? DIR_YAW_LEFT : DIR_YAW_RIGHT;
    }
  }

  if (candidate != DIR_NONE && candidate == lastCandidate) {
    if (confirmCount < 255) confirmCount++;
  } else {
    lastCandidate = candidate;
    confirmCount  = (candidate == DIR_NONE) ? 0 : 1;
  }

  if (candidate != DIR_NONE && confirmCount >= CONFIRM_SAMPLES && (now - lastSwingMs >= SWING_COOLDOWN)) {
    lastSwingMs = now;
    switch (candidate) {
      case DIR_LEFT:      playTrack(TRACK_SWING_LEFT,  F("SWING LEFT"));  break;
      case DIR_RIGHT:     playTrack(TRACK_SWING_RIGHT, F("SWING RIGHT")); break;
      case DIR_UP:        playTrack(TRACK_SWING_UP,    F("SWING UP"));    break;
      case DIR_DOWN:      playTrack(TRACK_SWING_DOWN,  F("SWING DOWN"));  break;
      case DIR_YAW_LEFT:  playTrack(TRACK_SWING_LEFT,  F("YAW LEFT"));    break;
      case DIR_YAW_RIGHT: playTrack(TRACK_SWING_RIGHT, F("YAW RIGHT"));   break;
      default: break;
    }
  }
}

// ================= DIAGNOSTICS & HEARTBEAT ===============
void printDiagnostics() {
  Serial.print(F("DIAG | Power:")); Serial.print(saberOn ? F("ON") : F("OFF"));
  Serial.print(F(" | ok="));        Serial.print(okCount);
  Serial.print(F(" drop="));        Serial.print(dropCount);
  Serial.print(F(" rec="));         Serial.print(recCount);
  Serial.print(F(" to="));          Serial.println(timeoutCount);
}

void handleSerialCommands(unsigned long now) {
  while (Serial.available()) {
    char ch = (char)Serial.read();
    switch (ch) {
      case '1': playTrack(TRACK_SWING_LEFT,  F("MANUAL 1")); break;
      case '2': playTrack(TRACK_SWING_RIGHT, F("MANUAL 2")); break;
      case '3': playTrack(TRACK_SWING_UP,    F("MANUAL 3")); break;
      case '4': playTrack(TRACK_SWING_DOWN,  F("MANUAL 4")); break;
      case 'p':
      case 'P':
        setSaberPower(!saberOn, now);
        break;
      case 's':
      case 'S':
        stopTrack();
        Serial.println(F("Audio stopped."));
        break;
      case 'c':
      case 'C':
        calibrateGyro();
        break;
      case 'd':
      case 'D':
        printDiagnostics();
        break;
      default:
        break;
    }
  }
}

// ================= SETUP & LOOP ==========================
void setup() {
  Serial.begin(115200);
  delay(150);
  Serial.println(F("=== Lightsaber Hardened Build (115200 baud) ==="));
#if defined(WIRE_HAS_TIMEOUT)
  Serial.println(F("I2C hardware timeout: ENABLED"));
#else
  Serial.println(F("WARNING: I2C timeout NOT supported by this AVR core!"));
#endif

  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);

  pinMode(RED_PIN, OUTPUT);
  pinMode(GREEN_PIN, OUTPUT);
  pinMode(BLUE_PIN, OUTPUT);
  setRgbColor(false, false, false);

  unsigned long now = millis();
  initButton(btnPower, now);
  initButton(btnMode,  now);
  initButton(btnFlash, now);

  initMp3Player();
  Serial.println(F("OPEN-SMART MP3 ready (TX-only, vol 18)."));

  unstickI2CBus(); // Clear any slave left holding SDA low across reset
  initBus();
  if (initMPU()) {
    Serial.println(F("MPU6050 init OK."));
  } else {
    Serial.println(F("MPU6050 init FAILED - will retry when ON."));
  }
  calibrateGyro();

  Serial.println(F("Power: OFF - Press D2 to toggle ON."));
  Serial.println(F("Serial cmds: p=Power | 1-4=Play | s=Stop | c=Calibrate | d=Diagnostics"));
}

void loop() {
  unsigned long now = millis();

  // Heartbeat on onboard L LED (1000 ms = OFF, 250 ms = ON)
  unsigned long hbPeriod = saberOn ? 250UL : 1000UL;
  if (now - lastHeartbeatMs >= hbPeriod) {
    lastHeartbeatMs = now;
    heartbeatOn = !heartbeatOn;
    digitalWrite(LED_BUILTIN, heartbeatOn ? HIGH : LOW);
  }

  handleSerialCommands(now);

  bool powerPressed = detectFallingEdge(btnPower, now);
  bool modePressed  = detectFallingEdge(btnMode,  now);
  bool flashPressed = detectFallingEdge(btnFlash, now);

  if (powerPressed) {
    setSaberPower(!saberOn, now);
  }

  if (!saberOn) {
    return;
  }

  if (modePressed) {
    advanceMode();
  }

  if (flashPressed) {
    toggleFlash(now);
  }

  if (currentMode != MODE_OFF && isFlashing) {
    if (now - lastBlinkMs >= BLINK_INTERVAL) {
      lastBlinkMs = now;
      flashLedOn  = !flashLedOn;
      updateRgbLed();
    }
  }

  checkGyroSwings(now);
}
