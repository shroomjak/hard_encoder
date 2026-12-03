#include <TMCStepper.h>
#include <AccelStepper.h>

// ---------------- Pins ----------------
static constexpr uint8_t DIR_PIN  = 25;
static constexpr uint8_t STEP_PIN = 26;
static constexpr uint8_t EN_PIN   = 27;

static constexpr uint8_t UART_RX_PIN = 16; // ESP32 RX2  <- PDN_UART
static constexpr uint8_t UART_TX_PIN = 17; // ESP32 TX2  -> PDN_UART через 1k

// ---------------- Motor / Driver params ----------------
// Проверь свой модуль: для многих TMC2208 это 0.11 Ом
static constexpr float R_SENSE = 0.11f;

// 17HS8401 = 1.8° = 200 full steps/rev
static constexpr int FULL_STEPS_PER_REV = 200;
static constexpr int MICROSTEPS         = 256;   // честные 1/256 по UART
static constexpr int STEPS_PER_REV      = FULL_STEPS_PER_REV * MICROSTEPS; // 51200

// Начни консервативно
static constexpr uint16_t RMS_CURRENT_MA = 900;

// Настройки кинематики
static constexpr float MAX_SPEED_STEPS_S = 7500.0f;
static constexpr float ACCEL_STEPS_S2    = 5000.0f;

// ---------------- Objects ----------------
HardwareSerial TMCSerial(2);
TMC2208Stepper driver(&TMCSerial, R_SENSE);
AccelStepper stepper(AccelStepper::DRIVER, STEP_PIN, DIR_PIN);

// ---------------- Helpers ----------------
long angleToSteps(float angleDeg) {
  return lroundf(angleDeg * (float)STEPS_PER_REV / 360.0f);
}

float stepsToAngle(long steps) {
  return 360.0f * (float)steps / (float)STEPS_PER_REV;
}

void printStatus() {
  Serial.print("Current steps: ");
  Serial.print(stepper.currentPosition());
  Serial.print(" | Current angle: ");
  Serial.print(stepsToAngle(stepper.currentPosition()), 6);
  Serial.print(" deg | Target angle: ");
  Serial.print(stepsToAngle(stepper.targetPosition()), 6);
  Serial.println(" deg");
}

void setupDriver() {
  pinMode(EN_PIN, OUTPUT);
  digitalWrite(EN_PIN, LOW); // TMC2208 EN active LOW

  TMCSerial.begin(115200, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);

  driver.begin();
  driver.pdn_disable(true);        // PDN_UART используется как UART, не как power-down
  driver.I_scale_analog(false);    // использовать внутреннюю опору тока
  driver.mstep_reg_select(true);   // микрошаги брать из регистра, а не с MS1/MS2
  driver.toff(5);                  // включает драйвер
  driver.blank_time(24);
  driver.rms_current(RMS_CURRENT_MA);
  driver.microsteps(MICROSTEPS);   // честные 1/256
  driver.intpol(false);            // interpolation OFF, иначе будет опять внутренняя интерполяция
  driver.pwm_autoscale(true);
  driver.en_spreadCycle(false);    // stealthChop
}

void setupStepper() {
  stepper.setEnablePin(EN_PIN);
  stepper.setPinsInverted(false, false, true); // enable active LOW
  stepper.enableOutputs();

  stepper.setMaxSpeed(MAX_SPEED_STEPS_S);
  stepper.setAcceleration(ACCEL_STEPS_S2);
  stepper.setCurrentPosition(0);
}

void printHelp() {
  Serial.println("Commands:");
  Serial.println("  90            -> go to absolute angle 90 deg");
  Serial.println("  REL 12.5      -> move +12.5 deg from current position");
  Serial.println("  REL -0.007031 -> move by one 1/256 microstep approx");
  Serial.println("  ZERO          -> set current position as 0 deg");
  Serial.println("  POS           -> print current/target position");
  Serial.println("  STOP          -> stop with deceleration");
}

void setup() {
  Serial.begin(115200);
  delay(300);

  setupDriver();
  setupStepper();

  Serial.println();
  Serial.println("ESP32 + TMC2208 UART + 1/256 ready");
  Serial.print("steps/rev = ");
  Serial.println(STEPS_PER_REV);
  Serial.print("angle per microstep = ");
  Serial.print(360.0f / (float)STEPS_PER_REV, 8);
  Serial.println(" deg");
  printHelp();
}

void loop() {
  stepper.run();

  if (!Serial.available()) return;

  String s = Serial.readStringUntil('\n');
  s.trim();
  if (!s.length()) return;

  if (s.equalsIgnoreCase("ZERO")) {
    stepper.setCurrentPosition(0);
    Serial.println("Current position set to 0 deg");
    return;
  }

  if (s.equalsIgnoreCase("POS")) {
    printStatus();
    return;
  }

  if (s.equalsIgnoreCase("STOP")) {
    stepper.stop();
    Serial.println("Stopping...");
    return;
  }

  if (s.startsWith("REL ") || s.startsWith("rel ")) {
    float deltaDeg = s.substring(4).toFloat();
    long deltaSteps = angleToSteps(deltaDeg);
    stepper.move(deltaSteps);

    Serial.print("REL move: ");
    Serial.print(deltaDeg, 6);
    Serial.print(" deg -> ");
    Serial.print(deltaSteps);
    Serial.println(" steps");
    return;
  }

  // Absolute angle
  float targetDeg = s.toFloat();
  long targetSteps = angleToSteps(targetDeg);
  stepper.moveTo(targetSteps);

  Serial.print("ABS move to: ");
  Serial.print(targetDeg, 6);
  Serial.print(" deg -> ");
  Serial.print(targetSteps);
  Serial.println(" steps");
}
