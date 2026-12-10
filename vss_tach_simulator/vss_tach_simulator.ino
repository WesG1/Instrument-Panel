    /*
  VSS + Tachometer Signal Simulator
  Board: ESP32-S2 (Arduino-ESP32 core 2.x or 3.x)

  Two potentiometers each control a square-wave output (50% duty):
    - Pot 1 -> Vehicle speed sensor (0-160 MPH)
    - Pot 2 -> Tachometer signal    (0-8000 RPM)

  Equations (solved for frequency):

    Speed (MPH) = [ (VSS_Hz * 60 / PPR) * 60 ] / [ FDR * (63360 / (pi * TireDia)) ]
      =>  VSS_Hz = MPH * FDR * (63360 / (pi * TireDia)) * PPR / 3600

    RPM = (Freq * 60) / (Cylinders / RevsPerIgnition)
      =>  Freq = RPM * (Cylinders / RevsPerIgnition) / 60

  Wiring (change pins below if needed):
    Speed pot wiper  -> GPIO1 (ADC1_CH0)
    Tach pot wiper   -> GPIO2 (ADC1_CH1)
    VSS output       -> GPIO5
    Tach output      -> GPIO6
    Pot ends         -> 3V3 and GND

  NOTE: Outputs are 3.3 V logic. Use a transistor / level shifter if the
  device you are driving expects 5 V or 12 V signals.
*/


// ---------------- Pins ----------------
const int POT_SPEED_PIN = 1;
const int POT_RPM_PIN   = 2;
const int VSS_OUT_PIN   = 5;
const int TACH_OUT_PIN  = 6;

// ---------------- Speed parameters ----------------
const float VSS_PULSES_PER_REV = 16.0;
const float FINAL_DRIVE_RATIO  = 3.0;
const float TIRE_DIAMETER_IN   = 24.0;
const float MAX_MPH            = 160.0;

// ---------------- Tach parameters ----------------
const float NUM_CYLINDERS     = 8.0;
const float REVS_PER_IGNITION = 2.0;
const float MAX_RPM           = 8000.0;

// ---------------- ADC settings ----------------
const int   ADC_BITS       = 12;
const int   ADC_MAX        = (1 << ADC_BITS) - 1;  // 4095
const int   ADC_DEADBAND   = 40;    // counts treated as 0 at the bottom
const int   ADC_TOP_CLAMP  = 4050;  // counts treated as full scale at the top
const int   OVERSAMPLES    = 16;
const float SMOOTHING      = 0.15;  // 0..1, lower = smoother

// ---------------- Timing ----------------
const uint32_t UPDATE_MS = 20;
const uint32_t PRINT_MS  = 250;

// ---------------- State ----------------
float speedFiltered = 0;
float rpmFiltered   = 0;
uint32_t lastSpeedHz = 0xFFFFFFFF;
uint32_t lastTachHz  = 0xFFFFFFFF;

// ---------------- Helpers ----------------
float readPotNormalized(int pin, float &filtered) {
  uint32_t sum = 0;
  for (int i = 0; i < OVERSAMPLES; i++) sum += analogRead(pin);
  float raw = (float)sum / OVERSAMPLES;

  filtered += SMOOTHING * (raw - filtered);

  if (filtered < ADC_DEADBAND) return 0.0;
  if (filtered > ADC_TOP_CLAMP) return 1.0;
  return (filtered - ADC_DEADBAND) / (float)(ADC_TOP_CLAMP - ADC_DEADBAND);
}

float mphToVssHz(float mph) {
  float revsPerMile = 63360.0 / (PI * TIRE_DIAMETER_IN);
  return mph * FINAL_DRIVE_RATIO * revsPerMile * VSS_PULSES_PER_REV / 3600.0;
}

float rpmToTachHz(float rpm) {
  return rpm * (NUM_CYLINDERS / REVS_PER_IGNITION) / 60.0;
}

// ---------------- LEDC wrappers (core 2.x / 3.x) ----------------
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  void toneSetup() {
    ledcAttach(VSS_OUT_PIN, 1000, 10);
    ledcAttach(TACH_OUT_PIN, 1000, 10);
    ledcWriteTone(VSS_OUT_PIN, 0);
    ledcWriteTone(TACH_OUT_PIN, 0);
  }
  void setTone(int pin, int /*channel*/, uint32_t hz) { ledcWriteTone(pin, hz); }
#else
  const int VSS_CH = 0;
  const int TACH_CH = 2;  // separate timer so frequencies are independent
  void toneSetup() {
    ledcSetup(VSS_CH, 1000, 10);
    ledcSetup(TACH_CH, 1000, 10);
    ledcAttachPin(VSS_OUT_PIN, VSS_CH);
    ledcAttachPin(TACH_OUT_PIN, TACH_CH);
    ledcWriteTone(VSS_CH, 0);
    ledcWriteTone(TACH_CH, 0);
  }
  void setTone(int /*pin*/, int channel, uint32_t hz) { ledcWriteTone(channel, hz); }
#endif

void setup() {
  Serial.begin(115200);
  analogReadResolution(ADC_BITS);
  analogSetAttenuation(ADC_11db);  // full 0-3.3 V range
  pinMode(POT_SPEED_PIN, INPUT);
  pinMode(POT_RPM_PIN, INPUT);

  speedFiltered = analogRead(POT_SPEED_PIN);
  rpmFiltered   = analogRead(POT_RPM_PIN);

  toneSetup();

  Serial.println("VSS / Tach simulator ready");
  Serial.printf("Max VSS freq:  %.1f Hz (%.0f MPH)\n", mphToVssHz(MAX_MPH), MAX_MPH);
  Serial.printf("Max Tach freq: %.1f Hz (%.0f RPM)\n", rpmToTachHz(MAX_RPM), MAX_RPM);
}

void loop() {
  static uint32_t lastUpdate = 0;
  static uint32_t lastPrint  = 0;
  uint32_t now = millis();

  if (now - lastUpdate >= UPDATE_MS) {
    lastUpdate = now;

    float mph = readPotNormalized(POT_SPEED_PIN, speedFiltered) * MAX_MPH;
    float rpm = readPotNormalized(POT_RPM_PIN, rpmFiltered) * MAX_RPM;

    uint32_t vssHz  = (uint32_t)(mphToVssHz(mph) + 0.5);
    uint32_t tachHz = (uint32_t)(rpmToTachHz(rpm) + 0.5);

    if (vssHz != lastSpeedHz) {
      setTone(VSS_OUT_PIN, 0, vssHz);
      lastSpeedHz = vssHz;
    }
    if (tachHz != lastTachHz) {
      setTone(TACH_OUT_PIN, 2, tachHz);
      lastTachHz = tachHz;
    }

    if (now - lastPrint >= PRINT_MS) {
      lastPrint = now;
      Serial.printf("Speed: %6.1f MPH -> %7lu Hz | RPM: %6.0f -> %5lu Hz\n",
                    mph, (unsigned long)vssHz, rpm, (unsigned long)tachHz);
    }
  }
}
