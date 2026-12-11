// ─────────────────────────────────────────────
//  INCLUDES
// ─────────────────────────────────────────────

// Adafruit_NeoPixel: Drives WS2812B addressable RGB LEDs over a single data wire.
// Handles the precise timing protocol required by NeoPixels.
#include <Adafruit_NeoPixel.h>

// Wire: Arduino's built-in I2C library. Used here to communicate with the
// 24LC02B EEPROM chips AND the ADS1015 ADC over the shared I2C bus (SDA + SCL lines).
#include <Wire.h>

// Adafruit_ADS1X15: Driver for the ADS1015/ADS1115 I2C ADC breakout boards.
// The gauge potentiometers now feed into an ADS1015 instead of the ESP32's
// own analogRead() pins, so this library replaces the built-in ADC calls.
#include <Adafruit_ADS1X15.h>
                                                                                                                                                                                                                                                 
// Adafruit_GFX: Base graphics library providing text, shapes, and drawing primitives.
// Required by Adafruit_ST7789 — it acts as the abstract drawing layer.
#include <Adafruit_GFX.h>

// Adafruit_ST7789: Display driver for ST7789-based TFT LCD screens.
// Built on top of Adafruit_GFX and handles the SPI communication to the display.
#include <Adafruit_ST7789.h>

// SPI: Arduino's built-in SPI (Serial Peripheral Interface) library.
// Required to configure and use the hardware SPI bus that drives both TFT displays.
#include <SPI.h>

// driver/i2s.h: ESP-IDF I2S driver. Streams 16-bit samples by DMA to the
// MAX98357A class-D amplifier, so audio generation never blocks other tasks.
// Arduino-ESP32 core 3.x (ESP-IDF 5) removed the legacy driver/i2s.h, so the
#include <driver/i2s_std.h>

// esp_timer_get_time(): 64-bit microsecond timer, safe to call from an ISR.
// Used to timestamp the VSS and tach edges.
#include <esp_timer.h>

// ─────────────────────────────────────────────
//  STEPPER MOTOR DEFINITIONS (6x 28BYJ-48, one L293D each)
//
//  Signal chain:  ESP32 SPI (MOSI=DA/GPIO3, SCK=CL/GPIO7)
//                   -> U7 -> U8 -> U9  (3x 74HC595 daisy-chained via QH'->SER)
//                   -> 24 outputs -> 6 x L293D (4 inputs each) -> 6 x 28BYJ-48
//  The '595 RCLK (latch) pins are all tied to the CS2 net = GPIO15.
//  Because the shift registers share MOSI/SCK with the TFT displays, every
//  update shifts out all 24 bits in ONE SPI transaction and latches before
//  the transaction ends, so TFT traffic can never reach the outputs.
//
//  Motor order (same as the old servo order):
//    0=Oil, 1=Fuel, 2=Speed, 3=Tach, 4=Temp, 5=Batt
// ─────────────────────────────────────────────

#define NUM_STEPPERS        6

// Latch pin for all three 74HC595s (CS2 net -> RCLK). Pulsed HIGH to
// transfer the shifted bits to the outputs. (GPIO15 was a servo pin before.)
#define STEPPER_LATCH_PIN   15

// Optional: GPIO driving the '595 /OE pins. As drawn in the schematic, /OE
// (pin 13) is only pulled up to +5V through R50-R52, which keeps every
// output tri-stated. Either tie /OE to GND, or wire it to a spare GPIO and
// put that GPIO number here (driven LOW once the outputs are loaded).
// -1 = not used (you must tie /OE low in hardware).
#define STEPPER_OE_PIN      -1

// SPI clock used for the shift registers. 1 MHz is plenty (24 bits = ~24 us)
// and is safe with 3.3V logic driving 5V '595s.
#define STEPPER_SPI_HZ      1000000

// Half-steps per output-shaft revolution of a 28BYJ-48 (64:1 gearbox,
// 64 half-steps per motor-shaft turn).
#define STEPS_PER_REV       4096

// Time between half-steps, in ms. 2 ms = 500 half-steps/s, a conservative
// speed for a 28BYJ-48 on 5V. Lower it for a faster needle if the motors
// keep up; raise it if they stall. (Assumes a 1 kHz FreeRTOS tick, which is
// the Arduino-ESP32 default.)
#define STEPPER_STEP_MS     2

// Extra half-steps driven past full travel while homing, to guarantee each
// needle reaches its mechanical stop (~5 degrees).
#define STEPPER_HOME_MARGIN 60

// A new pot-driven target must differ from the current one by at least this
// many half-steps before the needle moves (prevents ADC noise from
// buzzing the motor). Endpoints (0 and full scale) always pass through.
#define STEPPER_DEADBAND    4

// Needle travel from home (0) to full scale, in degrees, per motor. These
// are the old servo travels (|SERVO_MIN - SERVO_MAX|). Adjust to your dials.
const int GAUGE_SWEEP_DEG[NUM_STEPPERS] = {89, 96, 83, 75, 115, 82};

// The same travel converted to half-steps (computed at compile time).
const int32_t STEPPER_SWEEP_STEPS[NUM_STEPPERS] = {
  (int32_t)GAUGE_SWEEP_DEG[0] * STEPS_PER_REV / 360,
  (int32_t)GAUGE_SWEEP_DEG[1] * STEPS_PER_REV / 360,
  (int32_t)GAUGE_SWEEP_DEG[2] * STEPS_PER_REV / 360,
  (int32_t)GAUGE_SWEEP_DEG[3] * STEPS_PER_REV / 360,
  (int32_t)GAUGE_SWEEP_DEG[4] * STEPS_PER_REV / 360,
  (int32_t)GAUGE_SWEEP_DEG[5] * STEPS_PER_REV / 360
};

// Set an entry true to flip that needle's direction (home end <-> full end)
// if a motor turns the wrong way for its dial.
const bool STEPPER_REVERSE[NUM_STEPPERS] = {false, false, false, false, false, false};

// Which shift-register output drives each L293D input.
// Entry = global bit number 0..23:  bit = 8 * register + output,
//   register 0 = U7 (first in chain, fed by DA), 1 = U8, 2 = U9
//   output    0..7 = QA..QH
// Columns = L293D inputs 1A, 2A, 3A, 4A for that motor.
// Matches the schematic (two L293Ds per '595, outputs in order QA..QD -> 1A..4A,
// QE..QH -> 1A..4A of the next chip):
//   U7 QA-QD -> U10 (J6)   Oil      U7 QE-QH -> U11 (J7)   Fuel
//   U8 QA-QD -> U12 (J8)   Speed    U8 QE-QH -> U13 (J9)   Tach
//   U9 QA-QD -> U14 (J10)  Temp     U9 QE-QH -> U15 (J11)  Batt
// Which gauge plugs into which connector is up to you — if a gauge is on a
// different socket, just swap the rows below. Nothing else needs to change.
const uint8_t STEPPER_COIL_BIT[NUM_STEPPERS][4] = {
  { 0,  1,  2,  3},   // Oil   : U7 QA QB QC QD
  { 4,  5,  6,  7},   // Fuel  : U7 QE QF QG QH
  { 8,  9, 10, 11},   // Speed : U8 QA QB QC QD
  {12, 13, 14, 15},   // Tach  : U8 QE QF QG QH
  {16, 17, 18, 19},   // Temp  : U9 QA QB QC QD
  {20, 21, 22, 23}    // Batt  : U9 QE QF QG QH
};

// 8-phase half-step sequence. bit0=1A, bit1=2A, bit2=3A, bit3=4A.
// Assumes each 28BYJ-48 is wired bipolar: blue/pink (coil A) to 1Y/2Y,
// yellow/orange (coil B) to 3Y/4Y, red centre-tap NOT connected. Two inputs
// of a pair being equal = that coil off; different = current one way or the other.
// If a motor just buzzes or turns erratically, swap two of its coil wires.
const uint8_t STEP_SEQ[8] = {
  0b0001,  // A+
  0b0101,  // A+ B+
  0b0100,  //    B+
  0b0110,  // A- B+
  0b0010,  // A-
  0b1010,  // A- B-
  0b1000,  //    B-
  0b1001   // A+ B-
};

// Runtime stepper state. Position is in half-steps from the home stop.
// target is written by the pot readers / VSS-tach frequency logic, pos by the stepping loop.
volatile int32_t stepperPos[NUM_STEPPERS]    = {0, 0, 0, 0, 0, 0};
volatile int32_t stepperTarget[NUM_STEPPERS] = {0, 0, 0, 0, 0, 0};
uint8_t stepperPhase[NUM_STEPPERS]           = {0, 0, 0, 0, 0, 0};

// ─────────────────────────────────────────────
//  GAUGE POTENTIOMETER DEFINITIONS
//  Oil, Fuel, Temp (stepper indices 0, 1, 4) are driven live by a
//  potentiometer instead of the preprogrammed sweep. Wire each pot as a
//  simple voltage divider: outer legs to +5V and GND, wiper to the ADC
//  pin below. The pot's total resistance value doesn't matter (10K, 100
//  ohm, etc.) — only the wiper's position along that range, read as a
//  voltage ratio.
//  Batt (stepper index 5) is also driven live, but from a fixed 51k/10k
//  resistor divider straight off VAA (battery voltage) rather than a pot —
//  there are only three physical potentiometers on this board.
//  Speed and Tach (indices 2, 3) are not pot-driven; they follow the VSS and
//  tach frequency inputs — see the SPEED (VSS) AND TACH SIGNAL INPUTS block
//  below and updateSpeedTachTargets().
//  None of these four inputs use the ESP32's own ADC pins — they wire
//  into an ADS1015 I2C ADC breakout board (address 0x48), channels A0–A3.
//  ALERT, A+, and A- on the breakout are left unconnected.
// ─────────────────────────────────────────────
// I2C address of the ADS1015 breakout. 0x48 corresponds to the ADDR pin
// tied to GND (the board's default).
#define ADS1015_ADDR 0x48

// ADS1015 driver object, shared over the same I2C bus (Wire) as the EEPROMs.
Adafruit_ADS1015 ads;

// IMPORTANT: this array uses the pot-slot order Oil, Fuel, Temp, Batt
// (see POT_STEPPER_INDEX below for how that maps onto the stepper array).
// Values are ADS1015 input channels (0=A0, 1=A1, 2=A2, 3=A3), NOT GPIO
// numbers. Per the wiring schematic: AIN0=Temp (RV1), AIN1=Batt (fixed
// 51k/10k divider off VAA — no pot), AIN2=Fuel (RV2), AIN3=Oil (RV3).
const int POT_PINS[4] = {3, 2, 0, 1};

// Per-channel ADC calibration. If a pot does not quite reach an endpoint,
// replace these with the observed raw values printed on the [GAUGE] serial
// lines. Each channel remains independently calibrated.
// NOTE: the ADS1015 result is a SIGNED 12-bit number, so a single-ended input
// only uses the positive half: 0..2047. With GAIN_ONE (set in setup()),
// 2047 = 4.096 V. (The old 0..4095 range meant a pot could only ever move its
// needle about halfway.) If your pots run from 3.3 V, the top of the pot reads
// about 1650 — put that observed value here for full needle travel.
const int POT_ADC_MIN[4] = {0, 0, 0, 0};
const int POT_ADC_MAX[4] = {2047, 2047, 2047, 2047};

// Set false if the ADS1015 does not answer at boot. While false the pot
// gauges hold their last position instead of freezing the stepper task, and
// the stepper task retries the ADS1015 every ADS_RETRY_MS.
volatile bool adsOk = false;
#define ADS_RETRY_MS        2000
// Longest wait for one ADS1015 conversion (one takes ~1 ms at the default
// 1600 samples/s). A read that takes longer is treated as a failure.
#define ADS_READ_TIMEOUT_MS 10

// Maps each "pot slot" above (0=Oil, 1=Fuel, 2=Temp, 3=Batt — same order as
// POT_PINS) to that gauge's actual index within the stepper arrays
// (Oil=0, Fuel=1, Speed=2, Tach=3, Temp=4, Batt=5). Needed because Speed and
// Tach sit in the middle, so the pot slots are not a contiguous 0–3 range.
const int POT_STEPPER_INDEX[4] = {0, 1, 4, 5};

// ─────────────────────────────────────────────
//  SPEED (VSS) AND TACH SIGNAL INPUTS
//  Speed (stepper index 2) and Tach (stepper index 3) are driven by square-wave
//  signals whose FREQUENCY is measured on two GPIOs:
//    VSS_INPUT_PIN  <- vehicle speed sensor (or the VSS/Tach simulator's VSS output)
//    TACH_INPUT_PIN <- tach signal          (or the simulator's Tach output)
//  Share GND between the simulator and this board. Signals must be 3.3 V logic;
//  use a level shifter / divider for 5 V or 12 V sources (the S2 is NOT 5 V tolerant).
//  Per the schematic: "Speed Adjusted" = GPIO 41, "Tach Adjusted" = GPIO 42.
//
//  Conversion equations (same as the simulator, solved for MPH / RPM):
//    MPH = (VSS_Hz * 3600) / (PPR * FDR * (63360 / (pi * TireDia)))
//    RPM = (Freq_Hz * 60) / (Cylinders / RevsPerIgnition)
// ─────────────────────────────────────────────
#define VSS_INPUT_PIN        41
#define TACH_INPUT_PIN       42

#define SPEED_STEPPER_INDEX  2
#define TACH_STEPPER_INDEX   3

// Speed calibration
const float VSS_PULSES_PER_REV   = 16.0f;   // VSS pulses per driveshaft revolution
const float FINAL_DRIVE_RATIO    = 3.0f;
const float TIRE_DIAMETER_IN     = 24.0f;
const float SPEED_FULL_SCALE_MPH = 160.0f;  // needle at full travel

// Tach calibration
const float NUM_CYLINDERS        = 8.0f;
const float REVS_PER_IGNITION    = 2.0f;
const float TACH_FULL_SCALE_RPM  = 8000.0f; // needle at full travel

// Frequency measurement tuning
#define FREQ_SAMPLE_MS       50       // how often the frequency is recomputed
#define FREQ_TIMEOUT_US      300000UL // no edge for this long = signal lost = 0 Hz
#define FREQ_MIN_EDGE_US     100      // ignore edges closer than this (glitch filter, ~10 kHz max)
const float FREQ_ALPHA       = 0.35f; // low-pass on the measured Hz (1.0 = none, lower = smoother)

// Per-input capture state. edgeCount / lastEdgeUs are written by the ISR;
// everything else is touched only by stepperTask.
struct FreqInput {
  volatile uint32_t edgeCount;   // total rising edges seen
  volatile uint32_t lastEdgeUs;  // timestamp of the most recent edge (us)
  uint32_t prevCount;            // edgeCount at the previous sample
  uint32_t prevEdgeUs;           // lastEdgeUs at the previous sample
  bool     haveBaseline;         // true once prevCount/prevEdgeUs are valid
  float    rawHz;                // last unfiltered measurement
  float    hz;                   // filtered frequency
};
FreqInput vssIn  = {0, 0, 0, 0, false, 0.0f, 0.0f};
FreqInput tachIn = {0, 0, 0, 0, false, 0.0f, 0.0f};

// Spinlock so the task reads edgeCount + lastEdgeUs as a consistent pair.
portMUX_TYPE freqMux = portMUX_INITIALIZER_UNLOCKED;

// Latest converted values (for debug output).
volatile float speedMph = 0.0f;
volatile float tachRpm  = 0.0f;

// ─────────────────────────────────────────────
//  NEOPIXEL DEFINITIONS
// ─────────────────────────────────────────────

// GPIO pin connected to the NeoPixel data-in line.
// This single wire carries the timed serial signal for all 10 LEDs in the chain.
#define NEO_PIN        1

// Total number of NeoPixel LEDs in the strip.
// The library needs this at construction time to allocate the right buffer size.
#define NEO_COUNT      10

// Construct the NeoPixel strip object.
// NEO_COUNT sets how many LEDs, NEO_PIN is the data pin,
// NEO_GRB means data is sent Green-Red-Blue order (WS2812B spec),
// NEO_KHZ800 sets the 800 kHz signal rate required by WS2812B chips.
Adafruit_NeoPixel strip(NEO_COUNT, NEO_PIN, NEO_GRB + NEO_KHZ800);

// Array of pre-defined 24-bit RGB colors used across the LED strip.
// Stored as hex values in 0xRRGGBB format.
const uint32_t LED_COLORS[5] = {
  0x00FF00,  // Red (correct for this LED hardware/channel order)
  0xFFFF00,  // Yellow
  0xFF0000,  // Green (correct for this LED hardware/channel order)
  0x0000FF,  // Blue
  0xFFFFFF,  // White
};

// ─────────────────────────────────────────────
//  BUTTON / INTERRUPT DEFINITIONS
//  GPIO 37 (left turn) drives LED 5 (strip index 4).
//  GPIO 36 (right turn) drives LED 6 (strip index 5).
//  Both pins use the internal pull-up resistor so no external
//  resistor is needed; pressing the button pulls the line LOW.
// ─────────────────────────────────────────────

// GPIO pin for the button that controls LED 5 (left turn indicator).
// Wired as active-LOW: pin reads HIGH at rest, LOW when pressed.
#define BTN_LED5_PIN   37

// GPIO pin for the button that controls LED 6 (right turn indicator).
// Same wiring convention as BTN_LED6_PIN.
#define BTN_LED6_PIN   36

// GPIO pin for the button that controls LED 7 (low beam indicator).
// Wired as active-LOW: pin reads HIGH at rest, LOW when pressed.
#define BTN_LED7_PIN   40

// GPIO pin for the button that controls LED 8 (high beam indicator).
// Same wiring convention as BTN_LED8_PIN.
#define BTN_LED8_PIN   34

// GPIO pin for the hazard light switch. Same wiring convention as the turn
// signal inputs: the pin reads HIGH when the hazard switch is ON.
#define BTN_HAZARD_PIN 39

// PLACEHOLDER: brake light input ("Brake Adjusted" on the schematic).
// Assumed HIGH = brake pedal pressed, same convention as the other inputs.
// The state is read into brakeState but nothing uses it yet.
#define BRAKE_PIN      35

// PLACEHOLDER: trip odometer reset button ("Trip Reset" on the schematic).
// Assumed HIGH = button pressed. The state is read into tripResetState but
// nothing uses it yet.
#define TRIP_RESET_PIN 21

// Color applied to LEDs 5 and 6 when their respective button is held.
// 0xFF0000 is the green entry already defined in LED_COLORS[] (index 2).
// Using the same constant keeps the color consistent across the codebase.
#define TURN_LED_COLOR  0xFF0000   // Green (matches LED_COLORS[2])

// Color applied to the turn LED on the side of the active turn signal when
// the hazards are also on (the other side keeps flashing green).
// This strip's red and green channels are swapped (see LED_COLORS[]), so the
// value is written as 0xGGRRBB: half red + full blue = purple.
// Use 0x00FFFF instead for a brighter magenta.
#define HAZARD_TURN_LED_COLOR  0x0080FF   // Purple

// Defines a half second flash timer for the Turn LEDs
#define FLASH_INTERVAL_MS 500

// Color applied to LEDs 7 and 8 when their respective button is held.
// 0x0000FF is the "BLUE" entry already defined in LED_COLORS[] (index 3).
// 0xFFFFFF is "WHITE" for the backlight when the headlight switch is "ON"
// Using the same constant keeps the color consistent across the codebase.
#define HEADLIGHT_LED_COLOR  0x0000FF
#define BACKLIGHT_LED_COLOR 0xFFFFFF

// ─── POWER LATCH ───
#define IGNITION_PIN          18    // input from optocoupler: HIGH = key on
#define POWER_OFF_PIN         17    // output: HIGH holds the power latch on
#define SHUTDOWN_DELAY_MS     3000  // placeholder for real shutdown work
#define IGNITION_DEBOUNCE_MS  100   // ignore brief dips (e.g. cranking)

TaskHandle_t hPowerTask;

// ─────────────────────────────────────────────
//  I2C / EEPROM DEFINITIONS
// ─────────────────────────────────────────────

// GPIO pin used for I2C SDA (Serial Data). This is the bidirectional data line
// over which bytes are transferred between the ESP32 and the EEPROM chips.
#define I2C_SDA        8

// GPIO pin used for I2C SCL (Serial Clock). This line is driven by the ESP32
// (as I2C master) to pace all data transfers on the bus.
#define I2C_SCL        9

// I2C address of the first 24LC02B EEPROM. The 24LC02B has 3 address pins (A0-A2)
// that set the lower bits of the address. 0x50 corresponds to all address pins LOW.
#define EEPROM_ADDR_0  0x50

// I2C address of the second 24LC02B EEPROM. 0x51 means A0 is HIGH, A1 and A2 LOW.
// This allows both chips to share the same I2C bus without address collision.
#define EEPROM_ADDR_1  0x51

// ─────────────────────────────────────────────
//  HC-SR04 ULTRASONIC DISTANCE SENSOR DEFINITIONS
// ─────────────────────────────────────────────

// GPIO pin that drives the HC-SR04's TRIG input. The ESP32 pulses this
// HIGH for 10 µs to start each ranging cycle.
#define ULTRASONIC_TRIG_PIN    16

// GPIO pin connected to the HC-SR04's ECHO output. The sensor holds this
// HIGH for the duration of the sound wave's round trip; pulseIn() times it.
#define ULTRASONIC_ECHO_PIN    38

// Max time (µs) to wait for an echo before giving up. 30000 µs (~30 ms)
// corresponds to roughly 5 m round trip, beyond the sensor's usable ~4 m
// range, so a valid reading is never cut off early.
#define ULTRASONIC_TIMEOUT_US  30000UL

// Bench scale: every 1 cm the sensor measures represents 1 ft on the road.
#define ULTRASONIC_FT_PER_CM   1.0f

// Stopping distance model (speed in mph, result in ft):
//   d = 1.47 * V * t  +  V^2 / (30 * (f + G))
//       (reaction)       (braking)
#define REACTION_TIME_S        2.5f
#define ROAD_FRICTION          0.7f
#define ROAD_GRADE             0.0f   // decimal: +0.05 = 5% uphill, -0.05 = 5% downhill

// Alert thresholds, relative to the stopping distance at the current speed:
//   obstacle <= stopping distance                      -> red    (fast beeping)
//   obstacle <= stopping distance * STOP_YELLOW_FACTOR -> yellow (slower beeping)
#define STOP_YELLOW_FACTOR     1.25f  // "close" = within 25% beyond stopping distance
#define STOP_MIN_SPEED_MPH     1.0f   // below this the vehicle is treated as stopped

// How often the TFT distance screen is refreshed.
#define ULTRASONIC_DRAW_MS     200

// How often the dedicated ultrasonic task takes a reading. HC-SR04 needs
// >= 60 ms between pings; 100 ms gives 10 Hz, fast enough for 5 beeps/s.
#define ULTRASONIC_PERIOD_MS   100

// ─────────────────────────────────────────────
//  AUDIO DEFINITIONS  (Adafruit MAX98357A I2S amp, mono)
// ─────────────────────────────────────────────
#define AUDIO_DIN_PIN          33    // I2S data out  -> amp DIN
#define AUDIO_SD_MODE_PIN      12    // amp shutdown / channel select (HIGH = on)
#define AUDIO_BCLK_PIN         13    // I2S bit clock -> amp BCLK
#define AUDIO_LRCLK_PIN        14    // I2S word select -> amp LRC

#define AUDIO_SAMPLE_RATE      16000 // Hz; plenty for tones below ~3 kHz
#define AUDIO_FRAMES           128   // frames per DMA block (8 ms at 16 kHz)
#define AUDIO_VOLUME_PCT       60    // master volume 0-100

// Turn-signal "tick-tock": TICK (higher) when the lamp comes ON,
// TOCK (lower) when it goes OFF. Short decaying burst, like a relay.
#define TICK_HZ                2000
#define TOCK_HZ                1200
#define CLICK_MS               40
#define CLICK_DECAY_Q16        65000 // per-sample decay (65536 = none); ~-45 dB over CLICK_MS

// Gauge warning beeps (worst of the four gauges)
#define GAUGE_BEEP_HZ          880
#define GAUGE_BEEP_MS          150
#define GAUGE_YELLOW_INTERVAL_MS 5000  // one beep every 5 s
#define GAUGE_RED_INTERVAL_MS    1000  // one beep every 1 s

// Distance warning beeps
#define DIST_BEEP_HZ           2000
#define DIST_BEEP_MS           80
#define DIST_YELLOW_INTERVAL_MS  500   // 2 beeps per second
#define DIST_RED_INTERVAL_MS     200   // 5 beeps per second

// Beep envelope (avoids pops at start/end of each tone)
#define AUDIO_ATTACK_MS        5
#define AUDIO_RELEASE_MS       15

// Events sent to the audio task through its queue
#define AUDIO_EV_TICK          0
#define AUDIO_EV_TOCK          1

TaskHandle_t hAudioTask;
TaskHandle_t hUltrasonicTask;
QueueHandle_t audioQueue = NULL;

// Alert levels published to the audio task: 0 = none, 1 = yellow, 2 = red.
volatile uint8_t gaugeAlertLevel    = 0;   // written by neoTask
volatile uint8_t distanceAlertLevel = 0;   // written by ultrasonicTask
// Latest scaled obstacle distance (ft, -1 = no echo) and the stopping distance
// (ft) it was compared against, both written by ultrasonicTask.
volatile float   obstacleFt         = -1.0f;
volatile float   stoppingFt         = 0.0f;
// Set by stepperTask once the first real pot readings exist, so the gauges'
// power-up position (0 = "red") doesn't trigger beeps during homing.
volatile bool    gaugesValid        = false;

// ─────────────────────────────────────────────
//  TFT DISPLAY DEFINITIONS
//  Both displays share: DA(MOSI)=GPIO 3, DC=GPIO 2, CL(SCK)=GPIO 7
//  (no backlight pin; BL is not wired to the ESP32)
//  CS: Display 0 = GPIO 5 (CS0), Display 1 = GPIO 4 (CS1)
// ─────────────────────────────────────────────

// MOSI (Master Out Slave In) pin — carries pixel data FROM the ESP32 TO the displays.
// Both displays share this line since only one CS is active at a time.
#define TFT_DA         3   // MOSI

// SCK (SPI Clock) pin — synchronizes data transfer between ESP32 and the TFT displays.
// Shared between both displays, again safe because CS controls which is listening.
#define TFT_CL         7   // SCK

// Data/Command pin — tells the display whether the incoming byte is a command
// (e.g., set cursor) or pixel data. Both displays share this line.
#define TFT_DC         2

// Backlight pin — drives the LED backlight of both TFT panels.
// Setting this HIGH turns the backlight on; the displays would be invisible without it.
//#define TFT_BL         

// Chip Select for Display 0 — when pulled LOW, this selects Display 0 for SPI communication.
// When HIGH, Display 0 ignores SPI bus traffic, allowing Display 1 to be addressed.
#define TFT_CS0        5   // Display 0  (EEPROM 0x50)

// Chip Select for Display 1 — same role as TFT_CS0, but for the second display.
// The library manages toggling CS0 and CS1 automatically when you call tft0 vs tft1.
#define TFT_CS1        4   // Display 1  (EEPROM 0x51)

// Reset pin — set to -1 because the display's RESET pin is tied to 3.3V (always-high)
// or shared with the ESP32's EN line, meaning no software-controlled reset is needed.
#define TFT_RST        -1   // Tie to 3.3 V or share ESP32 EN

// Create a custom SPI bus instance using the ESP32's HSPI peripheral.
// The ESP32-S2 has multiple SPI hardware blocks; HSPI is used here so the
// TFT displays get their own dedicated bus, separate from any other SPI devices.
SPIClass tftSPI(HSPI);

// Instantiate the first ST7789 display object, bound to the shared SPI bus.
// Passing TFT_CS0 and TFT_DC tells the driver which pins control this specific display.
// TFT_RST = -1 tells the driver not to perform a hardware reset.
Adafruit_ST7789 tft0 = Adafruit_ST7789(&tftSPI, TFT_CS0, TFT_DC, TFT_RST);

// Instantiate the second ST7789 display object on the same SPI bus.
// Only the CS pin differs (TFT_CS1), which is how the library targets each display separately.
Adafruit_ST7789 tft1 = Adafruit_ST7789(&tftSPI, TFT_CS1, TFT_DC, TFT_RST);

// ─────────────────────────────────────────────
//  STEPPER OUTPUT STATE
// ─────────────────────────────────────────────

// Fan-out of all 24 coil drive bits (bit n = U7/U8/U9 output n, see
// STEPPER_COIL_BIT). Rebuilt every step and shifted out to the '595 chain.
uint32_t stepperOutputWord = 0;

// ─────────────────────────────────────────────
//  TASK HANDLES
// ─────────────────────────────────────────────

// Handle for the stepper FreeRTOS task. TaskHandle_t is an opaque pointer
// that lets you reference, suspend, resume, or delete the task later if needed.
TaskHandle_t hStepperTask;

// Handle for the NeoPixel FreeRTOS task. Stored globally so it can be
// managed from setup() or loop() if future control logic is needed.
TaskHandle_t hNeoTask;

// Handle for the EEPROM + TFT display FreeRTOS task.
// This task is given extra stack (8192 bytes) due to the heavier display operations.
TaskHandle_t hEepromTask;

TaskHandle_t hTurnSignalTask;

// ─────────────────────────────────────────────
//  BUTTON INTERRUPT STATE
//  Written inside ISRs (interrupt context), read by neoTask.
//  volatile prevents the compiler from caching these in a register —
//  the ISR and the task run in different execution contexts, so every
//  read must go back to actual memory to get the latest value.
// ─────────────────────────────────────────────

// True while the GPIO 37 (left turn) button is physically held down.
// Updated unconditionally on every neoTask tick by polling the pin directly,
// so the LED state always matches the live hardware level regardless of any
// interrupt timing edge cases.
volatile bool leftTurnState = false;

// True while the GPIO 36 (right turn) button is physically held down.
// Same polling strategy as btn5State.
volatile bool rightTurnState = false;

// True while the hazard switch (GPIO 39) is ON.
volatile bool hazardState = false;

// PLACEHOLDER: true while the brake input (GPIO 35) is active.
// Updated by neoTask polling. TODO: drive a brake indicator / brake lights.
volatile bool brakeState = false;

// PLACEHOLDER: true while the trip reset button (GPIO 21) is pressed.
// Updated by neoTask polling. TODO: reset the trip odometer on a press.
volatile bool tripResetState = false;

// Variable to define whether or not the left turn LED is currently ON
// used to determine flashing based on FLASH_INTERVAL_MS 
volatile bool leftLedOn = false;

// Variable to define whether or not the right turn LED is currently ON
// used to determine flashing based on FLASH_INTERVAL_MS 
volatile bool rightLedOn = false;

// True while the GPIO 40 (low beam) button is physically held down.
// Same polling strategy as lowBeamState.
volatile bool lowBeamState = false;

// True while the GPIO 34 (high beam) button is physically held down.
// Same polling strategy as highBeamState.
volatile bool highBeamState = false;

// ─────────────────────────────────────────────
//  SHARED GAUGE STATE
//  Written by stepperTask, read by neoTask.
//  volatile tells the compiler to re-read from memory on every access
//  rather than caching the value in a CPU register — essential when two
//  FreeRTOS tasks running on separate scheduler time-slices share a variable.
// ─────────────────────────────────────────────

// Commanded needle angle (in degrees from the home stop) of gauges 1, 2, 5, 6
// (stepper indices 0, 1, 4, 5). Starts at 0 (home) so the LED state is valid
// before the stepper task has read its first pot value.
volatile int gaugeAngle[4] = { 0, 0, 0, 0 };

// Position along each pot's calibrated sweep, 0..1000. The LED task uses
// this directly so its thresholds are exactly 10% and 20%, independent of
// stepper direction and integer angle rounding.
volatile int gaugePosition[4] = {0, 0, 0, 0};
volatile int gaugeRaw[4] = {0, 0, 0, 0};

// ════════════════════════════════════════════════════════════
//  HARDWARE INTERRUPT SERVICE ROUTINES
//  Attached to the two button GPIOs via attachInterrupt() in setup().
//  IRAM_ATTR places each function in IRAM (Internal RAM) so it can
//  execute even when the flash cache is temporarily unavailable —
//  a hard requirement for ISRs on the ESP32/ESP32-S2.
//  The ISRs are intentionally empty stubs. Button state is read by
//  neoTask via direct pin polling every 50 ms — this is reliable and
//  more than fast enough for human button interaction. The interrupts
//  are still registered and fire correctly; they simply don't need to
//  carry state because the polling covers it without any timing
//  ambiguity about when the GPIO level is sampled.
// ════════════════════════════════════════════════════════════

// ISR for the GPIO 37 button (LED 5 controller). State is read by neoTask.
void IRAM_ATTR isr_btn5() { /* state read by neoTask polling */ }

// ISR for the GPIO 36 button (LED 6 controller). State is read by neoTask.
void IRAM_ATTR isr_btn6() { /* state read by neoTask polling */ }

// ISR for the GPIO 40 button (LED 7 controller). State is read by neoTask.
void IRAM_ATTR isr_btn7() { /* state read by neoTask polling */ }

// ISR for the GPIO 34 button (LED 8 controller). State is read by neoTask.
void IRAM_ATTR isr_btn8() { /* state read by neoTask polling */ }

// ISR for the GPIO 39 hazard switch. State is read by turnSignalTask polling.
void IRAM_ATTR isr_hazard() { /* state read by turnSignalTask polling */ }

// ════════════════════════════════════════════════════════════
//  EEPROM HELPERS
// ════════════════════════════════════════════════════════════

// Writes a single byte of data to a specific memory address on a 24LC02B EEPROM.
// devAddr: the I2C address of the target EEPROM chip (0x50 or 0x51)
// memAddr: the byte location within the EEPROM to write (0x00–0xFF, 256 bytes total)
// data:    the byte value to store at that location
void eepromWrite(uint8_t devAddr, uint8_t memAddr, uint8_t data) {
  // Begin an I2C transmission to the specified device address. p
  // This pulls SDA low (START condition) and sends the 7-bit address + write bit.
  Wire.beginTransmission(devAddr);

  // Send the memory address byte — tells the EEPROM which internal register to write to.
  // The 24LC02B expects the memory address as the first byte after the device address.
  Wire.write(memAddr);

  // Send the actual data byte to be stored at memAddr inside the EEPROM.
  Wire.write(data);

  // End the transmission by sending a STOP condition on the I2C bus.
  // This triggers the EEPROM to commit the byte to non-volatile memory.
  Wire.endTransmission();

  // Wait 5 ms to respect the 24LC02B's internal write cycle time.
  // The datasheet specifies a maximum write cycle of 5 ms; writing again before
  // this completes could corrupt the data or cause a NACK from the device.
  delay(5);  // 24LC02B write cycle time ≤ 5 ms
}

// Reads a single byte from a specific memory address on a 24LC02B EEPROM.
// Returns the byte stored at memAddr, or 0xFF if no byte was received (error sentinel).
// devAddr: the I2C address of the target EEPROM chip
// memAddr: the byte location within the EEPROM to read from
uint8_t eepromRead(uint8_t devAddr, uint8_t memAddr) {
  // Begin a write transmission to tell the EEPROM which address we want to read.
  // On I2C EEPROMs, a read is a two-phase operation: first write the address pointer,
  // then do a read request. This first phase sets the internal address pointer.
  Wire.beginTransmission(devAddr);

  // Send the memory address we want to read from.
  // This sets the EEPROM's internal "current address" register.
  Wire.write(memAddr);

  // End transmission with false = send a REPEATED START instead of a full STOP.
  // This keeps the I2C bus "owned" by the master (ESP32) so the next requestFrom
  // doesn't lose the address pointer we just set. A full STOP would also work on
  // most EEPROMs, but repeated start is cleaner and more spec-compliant.
  Wire.endTransmission(false);

  // Request exactly 1 byte from the EEPROM device.
  // The cast to uint8_t is needed because Wire.requestFrom is overloaded and
  // passing plain integer literals can cause ambiguity warnings on ESP32.
  Wire.requestFrom((uint8_t)devAddr, (uint8_t)1);

  // If a byte is available in the receive buffer, read and return it.
  // If nothing arrived (device not present or NAK), return 0xFF as an error indicator.
  // 0xFF is a natural "blank" value for EEPROMs (all bits high = erased state),
  // so receiving it could mean either "blank cell" or "no response" — use Serial
  // debug output to distinguish in practice.
  return Wire.available() ? Wire.read() : 0xFF;
}

// ════════════════════════════════════════════════════════════
//  TFT HELPERS
// ════════════════════════════════════════════════════════════

// Renders EEPROM read-back information onto one TFT display.
// Designed to be called with either tft0 or tft1, making it reusable for both screens.
// tft:     reference to the display object to draw on (tft0 or tft1)
// devAddr: the EEPROM's I2C address, shown in the header so you know which chip
// memAddr: the memory address that was read, displayed for traceability
// value:   the byte value that was read back from the EEPROM, shown prominently
void tftShowEEPROM(Adafruit_ST7789 &tft, uint8_t devAddr,
                   uint8_t memAddr, uint8_t value) {
  // Clear the entire screen by filling it with solid black.
  // This erases any previous content before drawing the new frame of data.
  tft.fillScreen(ST77XX_BLACK);

  // ── Header row: shows which EEPROM chip this display is monitoring ──

  // Set the text color to cyan for the header — visually distinct from other rows.
  tft.setTextColor(ST77XX_CYAN);

  // Set font scale to 2x (each character is 12×16 pixels at this scale).
  // Larger text is easier to read at a glance during hardware testing.
  tft.setTextSize(2);

  // Position the text cursor 10 pixels from the left, 10 pixels from the top.
  // This gives a small margin so text doesn't start at the very edge of the panel.
  tft.setCursor(10, 10);

  // Print the label "EEPROM 0x" as a static string prefix.
  tft.print("EEPROM 0x");

  // Append the device I2C address in hexadecimal (e.g., "50" or "51").
  // HEX is a format specifier telling print() to use base-16 representation.
  tft.print(devAddr, HEX);

  // ── Address row: shows which memory cell was written/read ──

  // Switch to yellow for the address row — distinct from the cyan header above.
  tft.setTextColor(ST77XX_YELLOW);

  // Keep text size at 2x for consistent readability.
  tft.setTextSize(2);

  // Move cursor down to y=50, leaving space between header and this row.
  tft.setCursor(10, 50);

  // Print the memory address label and value in hex.
  tft.print("Addr: 0x");
  tft.print(memAddr, HEX);

  // ── Value row: the actual byte read from EEPROM, shown large ──

  // Green for the value — draws the eye to the most important data point.
  tft.setTextColor(ST77XX_GREEN);

  // Scale 4x (each character is 24×32 pixels) to make the value clearly visible.
  tft.setTextSize(4);

  // Move cursor further down to y=100 to separate visually from the address row.
  tft.setCursor(10, 100);

  // Print "Val: " label followed by the numeric byte value in decimal.
  tft.print("Val: ");
  tft.print(value);

  // ── Decimal & Hex row: same value shown in two bases for cross-reference ──

  // White for supplementary information — less visually dominant than the green value above.
  tft.setTextColor(ST77XX_WHITE);

  // Back to 2x size for the smaller supplementary row.
  tft.setTextSize(2);

  // Position at y=160, below the large value block.
  tft.setCursor(10, 160);

  // Print decimal representation.
  tft.print("Dec:");
  tft.print(value);

  // Print hex representation on the same line for side-by-side comparison.
  tft.print("  Hex:0x");
  tft.print(value, HEX);
}

// ════════════════════════════════════════════════════════════
//  HC-SR04 HELPERS
// ════════════════════════════════════════════════════════════

// Triggers the HC-SR04 and measures the echo pulse width to compute
// distance in centimeters. Returns -1.0 if no echo was received within
// ULTRASONIC_TIMEOUT_US (out of range, no target, or sensor not wired).
float readUltrasonicDistanceCM() {
  // Force TRIG low first so the pulse below starts from a clean, known edge.
  digitalWrite(ULTRASONIC_TRIG_PIN, LOW);
  delayMicroseconds(2);

  // HC-SR04 datasheet: a >=10 µs HIGH pulse on TRIG starts one ranging cycle.
  digitalWrite(ULTRASONIC_TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(ULTRASONIC_TRIG_PIN, LOW);

  // ECHO goes HIGH for exactly the round-trip time of the sound pulse.
  // pulseIn() blocks until it sees that HIGH pulse end, or times out.
  unsigned long duration = pulseIn(ULTRASONIC_ECHO_PIN, HIGH, ULTRASONIC_TIMEOUT_US);

  // duration == 0 means pulseIn() timed out — no echo came back.
  if (duration == 0) {
    return -1.0;
  }

  // Speed of sound ≈ 0.0343 cm/µs. Divide by 2 since duration covers the
  // trip out AND back.
  return (duration * 0.0343f) / 2.0f;
}

// Draws one text row padded with spaces to a fixed width. The black text
// background overwrites the previous value, so no screen clear (and no
// flicker) is needed between refreshes.
void tftPrintRow(Adafruit_ST7789 &tft, int16_t y, uint8_t size,
                 uint16_t color, const char *text) {
  char row[24];
  int width = 228 / (6 * size);          // characters that fit from x = 6
  snprintf(row, sizeof(row), "%-*.*s", width, width, text);
  tft.setTextColor(color, ST77XX_BLACK);
  tft.setTextSize(size);
  tft.setCursor(6, y);
  tft.print(row);
}

// Renders the obstacle / stopping distance screen on Display 1 (240x135).
// distanceFt: scaled obstacle distance, or -1.0 if out of range
// stopFt:     stopping distance at the current speed
// mph:        speed from the VSS input
// level:      0 = clear, 1 = yellow, 2 = red (same level the beeper uses)
void tftShowUltrasonic(Adafruit_ST7789 &tft, float distanceFt, float stopFt,
                       float mph, uint8_t level) {
  uint16_t color = (level >= 2) ? ST77XX_RED
                 : (level == 1) ? ST77XX_YELLOW
                 : ST77XX_GREEN;
  char buf[24];

  tftPrintRow(tft, 4, 2, ST77XX_CYAN, "Obstacle Distance");

  if (distanceFt < 0) {
    tftPrintRow(tft, 28, 4, ST77XX_WHITE, "No echo");
  } else {
    snprintf(buf, sizeof(buf), "%.1f ft", distanceFt);
    tftPrintRow(tft, 28, 4, color, buf);
  }

  snprintf(buf, sizeof(buf), "Stop:  %.0f ft", stopFt);
  tftPrintRow(tft, 68, 2, ST77XX_WHITE, buf);
  snprintf(buf, sizeof(buf), "Speed: %.1f mph", mph);
  tftPrintRow(tft, 90, 2, ST77XX_WHITE, buf);

  const char *status = (level >= 2)      ? "STOP! BRAKE NOW"
                     : (level == 1)      ? "CAUTION"
                     : (distanceFt < 0)  ? "OUT OF RANGE"
                     : "CLEAR";
  tftPrintRow(tft, 114, 2, (distanceFt < 0) ? ST77XX_WHITE : color, status);
}

// ════════════════════════════════════════════════════════════
//  STOPPING DISTANCE
// ════════════════════════════════════════════════════════════

// Reaction distance + braking distance, in feet, for a speed in mph.
float stoppingDistanceFt(float mph) {
  if (mph < STOP_MIN_SPEED_MPH) return 0.0f;
  float reactionFt = 1.47f * mph * REACTION_TIME_S;
  float brakingFt  = (mph * mph) / (30.0f * (ROAD_FRICTION + ROAD_GRADE));
  return reactionFt + brakingFt;
}

// 0 = clear, 1 = yellow (close), 2 = red (at or inside stopping distance).
uint8_t distanceLevel(float distanceFt, float stopFt) {
  if (distanceFt < 0 || stopFt <= 0) return 0;   // no target, or not moving
  if (distanceFt <= stopFt)                      return 2;
  if (distanceFt <= stopFt * STOP_YELLOW_FACTOR) return 1;
  return 0;
}

// ════════════════════════════════════════════════════════════
//  FREERTOS TASK: ULTRASONIC
//  Reads the HC-SR04 at 10 Hz, computes the stopping distance from the VSS
//  speed (speedMph, written by stepperTask) and publishes the distances plus
//  a debounced alert level (0 none / 1 yellow / 2 red) used by both the TFT
//  and the audio task. A level change must be seen on 2 consecutive readings,
//  which filters out the odd bad HC-SR04 ping.
// ════════════════════════════════════════════════════════════
void ultrasonicTask(void *param) {
  uint8_t level = 0, prevRaw = 0;

  for (;;) {
    float cm = readUltrasonicDistanceCM();
    float ft = (cm < 0) ? -1.0f : cm * ULTRASONIC_FT_PER_CM;
    float stopFt = stoppingDistanceFt(speedMph);
    obstacleFt = ft;
    stoppingFt = stopFt;

    uint8_t raw = distanceLevel(ft, stopFt);

    // Rise once two readings in a row are above the current level (even if one
    // says yellow and the other red); fall once two in a row are below it.
    uint8_t lower  = (raw < prevRaw) ? raw : prevRaw;
    uint8_t higher = (raw > prevRaw) ? raw : prevRaw;
    if      (lower  > level) level = lower;
    else if (higher < level) level = higher;
    prevRaw = raw;
    distanceAlertLevel = level;

    vTaskDelay(pdMS_TO_TICKS(ULTRASONIC_PERIOD_MS));
  }
}

// ════════════════════════════════════════════════════════════
//  AUDIO ENGINE  (MAX98357A over I2S)
//
//  Two tone "voices" are mixed together:
//    VOICE_CLICK : turn-signal tick/tock (fast exponential decay)
//    VOICE_BEEP  : gauge / distance beeps (attack - sustain - release)
//  Samples come from a sine lookup table with integer math only, because the
//  ESP32-S2 has no hardware FPU and calling sinf() 16000x/s would be too slow.
//  All voice state is touched ONLY by audioTask; other tasks send events
//  through audioQueue or publish the volatile alert levels above.
// ════════════════════════════════════════════════════════════

#define VOICE_BEEP         0
#define VOICE_CLICK        1
#define SINE_TABLE_BITS    9
#define SINE_TABLE_SIZE    (1 << SINE_TABLE_BITS)

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static i2s_chan_handle_t i2sTx = NULL;   // I2S TX channel (new driver)
#endif

static int16_t  sineTable[SINE_TABLE_SIZE];
static bool     vActive[2];
static uint32_t vPhase[2];       // 32-bit phase accumulator
static uint32_t vPhaseInc[2];    // phase added per sample (sets the pitch)
static int32_t  vLeft[2];        // samples remaining
static int32_t  vEnv[2];         // envelope, Q15 (0..32767)
static uint32_t vDecay[2];       // nonzero = exponential-decay (click) voice
static int32_t  vAttack[2];      // envelope step per sample while attacking
static int32_t  vRelSamples[2];  // length of the release at the end
static int32_t  vRelStep[2];     // envelope step per sample while releasing

// Starts (or restarts) a tone on voice v. decayQ16 != 0 selects the click shape.
static void voiceStart(int v, uint32_t hz, uint32_t ms, uint32_t decayQ16) {
  vActive[v]   = false;
  vPhase[v]    = 0;
  vPhaseInc[v] = (uint32_t)(((uint64_t)hz << 32) / AUDIO_SAMPLE_RATE);
  vLeft[v]     = (int32_t)((uint32_t)AUDIO_SAMPLE_RATE * ms / 1000);
  vDecay[v]    = decayQ16;
  if (decayQ16) {
    vEnv[v] = 32767;
  } else {
    int32_t att = AUDIO_SAMPLE_RATE * AUDIO_ATTACK_MS / 1000;
    int32_t rel = AUDIO_SAMPLE_RATE * AUDIO_RELEASE_MS / 1000;
    vEnv[v]        = 0;
    vAttack[v]     = 32767 / att;
    vRelSamples[v] = rel;
    vRelStep[v]    = 32767 / rel;
  }
  vActive[v] = true;
}

// Fills 'frames' stereo frames. The same sample goes to both channels so the
// amp's channel-select/mix setting on SD_MODE makes no difference.
static void audioRender(int16_t *out, int frames) {
  for (int n = 0; n < frames; n++) {
    int32_t mix = 0;
    for (int v = 0; v < 2; v++) {
      if (!vActive[v]) continue;
      if (vLeft[v] <= 0) { vActive[v] = false; continue; }

      mix += ((int32_t)sineTable[vPhase[v] >> (32 - SINE_TABLE_BITS)] * vEnv[v]) >> 15;
      vPhase[v] += vPhaseInc[v];
      vLeft[v]--;

      if (vDecay[v]) {
        vEnv[v] = (int32_t)(((uint32_t)vEnv[v] * vDecay[v]) >> 16);
      } else if (vLeft[v] > vRelSamples[v]) {
        vEnv[v] += vAttack[v];
        if (vEnv[v] > 32767) vEnv[v] = 32767;
      } else {
        vEnv[v] -= vRelStep[v];
        if (vEnv[v] < 0) vEnv[v] = 0;
      }
    }
    mix = (mix * AUDIO_VOLUME_PCT) / 100;
    if (mix > 32767)  mix = 32767;
    if (mix < -32768) mix = -32768;
    out[2 * n]     = (int16_t)mix;
    out[2 * n + 1] = (int16_t)mix;
  }
}

// Called by other tasks (turnSignalTask): on = true -> TICK, false -> TOCK.
// Non-blocking; if the queue is full the click is simply dropped.
void audioTurnClick(bool on) {
  if (audioQueue == NULL) return;
  uint8_t ev = on ? AUDIO_EV_TICK : AUDIO_EV_TOCK;
  xQueueSend(audioQueue, &ev, 0);
}

// Decides when the next warning beep is due. Distance warnings take priority
// over gauge warnings (a nearby obstacle is more urgent): while a distance
// alert is active, gauge beeps are held off and resume right after it clears.
static void audioUpdateBeeps(uint32_t now) {
  static uint8_t  gLast = 0, dLast = 0;
  static uint32_t gTime = 0, dTime = 0;

  uint8_t d = distanceAlertLevel;
  uint8_t g = gaugeAlertLevel;

  if (d) {
    uint32_t interval = (d >= 2) ? DIST_RED_INTERVAL_MS : DIST_YELLOW_INTERVAL_MS;
    // Beep immediately when an alert starts, then every 'interval' ms.
    if (dLast == 0 || (now - dTime) >= interval) {
      voiceStart(VOICE_BEEP, DIST_BEEP_HZ, DIST_BEEP_MS, 0);
      dTime = now;
    }
    dLast = d;
    gLast = 0;
  } else {
    dLast = 0;
    if (g) {
      uint32_t interval = (g >= 2) ? GAUGE_RED_INTERVAL_MS : GAUGE_YELLOW_INTERVAL_MS;
      if (gLast == 0 || (now - gTime) >= interval) {
        voiceStart(VOICE_BEEP, GAUGE_BEEP_HZ, GAUGE_BEEP_MS, 0);
        gTime = now;
      }
      gLast = g;
    } else {
      gLast = 0;
    }
  }
}

// Installs the I2S driver and enables the amp. Returns false on failure.
bool audioBegin() {
  // Keep the amp shut down while the I2S clocks are started.
  pinMode(AUDIO_SD_MODE_PIN, OUTPUT);
  digitalWrite(AUDIO_SD_MODE_PIN, LOW);

  for (int i = 0; i < SINE_TABLE_SIZE; i++) {
    sineTable[i] = (int16_t)(32767.0f * sinf((2.0f * PI * i) / SINE_TABLE_SIZE));
  }

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  // ── New I2S driver (core 3.x): create a TX channel, then configure it as
  // standard Philips I2S, 16-bit stereo (same sample on both channels). ──
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chanCfg.dma_desc_num  = 4;
  chanCfg.dma_frame_num = AUDIO_FRAMES;
  chanCfg.auto_clear    = true;   // underrun = silence, not repeated noise
  if (i2s_new_channel(&chanCfg, &i2sTx, NULL) != ESP_OK) {
    Serial.println("  WARNING: I2S channel create failed - no audio");
    return false;
  }

  i2s_std_config_t stdCfg = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,                  // MAX98357A needs no master clock
      .bclk = (gpio_num_t)AUDIO_BCLK_PIN,
      .ws   = (gpio_num_t)AUDIO_LRCLK_PIN,
      .dout = (gpio_num_t)AUDIO_DIN_PIN,
      .din  = I2S_GPIO_UNUSED,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
    },
  };
  if (i2s_channel_init_std_mode(i2sTx, &stdCfg) != ESP_OK ||
      i2s_channel_enable(i2sTx) != ESP_OK) {
    Serial.println("  WARNING: I2S init failed - no audio");
    return false;
  }
#else
  i2s_config_t cfg = {};
  cfg.mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate          = AUDIO_SAMPLE_RATE;
  cfg.bits_per_sample      = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format       = I2S_CHANNEL_FMT_RIGHT_LEFT;   // stereo frames, same data both sides
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags     = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count        = 4;
  cfg.dma_buf_len          = AUDIO_FRAMES;
  cfg.use_apll             = false;
  cfg.tx_desc_auto_clear   = true;                         // underrun = silence, not repeated noise

  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) {
    Serial.println("  WARNING: I2S driver install failed - no audio");
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.mck_io_num   = I2S_PIN_NO_CHANGE;   // MAX98357A needs no master clock
  pins.bck_io_num   = AUDIO_BCLK_PIN;
  pins.ws_io_num    = AUDIO_LRCLK_PIN;
  pins.data_out_num = AUDIO_DIN_PIN;
  pins.data_in_num  = I2S_PIN_NO_CHANGE;
  if (i2s_set_pin(I2S_NUM_0, &pins) != ESP_OK) {
    Serial.println("  WARNING: I2S pin setup failed - no audio");
    return false;
  }
  i2s_zero_dma_buffer(I2S_NUM_0);
#endif

  audioQueue = xQueueCreate(8, sizeof(uint8_t));

  // SD_MODE high (> 1.4 V): amp on. Identical data on both channels, so the
  // mono output is correct whichever channel the amp picks.
  digitalWrite(AUDIO_SD_MODE_PIN, HIGH);
  return true;
}

// FreeRTOS task: runs the sound events, schedules beeps, renders a block and
// hands it to the I2S DMA. i2s_write() blocks while the DMA buffers are full,
// which paces the loop at the audio rate (and yields the CPU to other tasks).
void audioTask(void *param) {
  int16_t buf[AUDIO_FRAMES * 2];

  for (;;) {
    uint8_t ev;
    while (xQueueReceive(audioQueue, &ev, 0) == pdTRUE) {
      if (ev == AUDIO_EV_TICK) voiceStart(VOICE_CLICK, TICK_HZ, CLICK_MS, CLICK_DECAY_Q16);
      else                     voiceStart(VOICE_CLICK, TOCK_HZ, CLICK_MS, CLICK_DECAY_Q16);
    }

    audioUpdateBeeps(millis());
    audioRender(buf, AUDIO_FRAMES);

    size_t written = 0;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    i2s_channel_write(i2sTx, buf, sizeof(buf), &written, portMAX_DELAY);
#else
    i2s_write(I2S_NUM_0, buf, sizeof(buf), &written, portMAX_DELAY);
#endif
  }
}

// ════════════════════════════════════════════════════════════
//  74HC595 + L293D STEPPER DRIVE HELPERS
// ════════════════════════════════════════════════════════════

// Shifts a 24-bit word out to the three chained 74HC595s and latches it.
// Bit 0..7 = U7 QA..QH, bit 8..15 = U8, bit 16..23 = U9 (see STEPPER_COIL_BIT).
// The first byte sent travels furthest down the chain, so U9's byte goes first.
// The latch pulse is issued INSIDE the SPI transaction: that holds the SPI bus
// lock so the TFT task cannot clock pixel data into the shift registers between
// the last data bit and the latch (the '595s share MOSI/SCK with the displays).
void shiftRegistersWrite(uint32_t word) {
  tftSPI.beginTransaction(SPISettings(STEPPER_SPI_HZ, MSBFIRST, SPI_MODE0));
  tftSPI.transfer((uint8_t)((word >> 16) & 0xFF));   // -> U9
  tftSPI.transfer((uint8_t)((word >> 8)  & 0xFF));   // -> U8
  tftSPI.transfer((uint8_t)( word        & 0xFF));   // -> U7
  digitalWrite(STEPPER_LATCH_PIN, HIGH);             // RCLK rising edge latches outputs
  delayMicroseconds(1);
  digitalWrite(STEPPER_LATCH_PIN, LOW);
  tftSPI.endTransaction();
}

// Builds the 24-bit output word from every motor's current phase.
uint32_t stepperBuildWord() {
  uint32_t word = 0;
  for (int m = 0; m < NUM_STEPPERS; m++) {
    uint8_t pattern = STEP_SEQ[stepperPhase[m] & 7];
    for (int c = 0; c < 4; c++) {
      if (pattern & (1 << c)) {
        word |= (1UL << STEPPER_COIL_BIT[m][c]);
      }
    }
  }
  return word;
}

// Advances motor m by one half-step. dir = +1 (toward full scale) or -1
// (toward home). STEPPER_REVERSE flips which way the phase sequence runs.
void stepperStep(int m, int dir) {
  int phaseDir = STEPPER_REVERSE[m] ? -dir : dir;
  stepperPhase[m] = (uint8_t)((stepperPhase[m] + 8 + phaseDir) & 7);
  stepperPos[m]   = stepperPos[m] + dir;
}

// Moves every motor that is not yet at its target by ONE half-step, then
// pushes the result to the shift registers if anything changed. Calling this
// once per STEPPER_STEP_MS rate-limits every motor to the same safe speed.
// Returns true if any motor is still away from its target.
bool stepperServiceOnce() {
  bool moving = false;
  for (int m = 0; m < NUM_STEPPERS; m++) {
    int32_t pos    = stepperPos[m];
    int32_t target = stepperTarget[m];
    if (pos < target)      { stepperStep(m, +1); moving = true; }
    else if (pos > target) { stepperStep(m, -1); moving = true; }
  }
  uint32_t word = stepperBuildWord();
  if (word != stepperOutputWord) {
    stepperOutputWord = word;
    shiftRegistersWrite(word);
  }
  return moving;
}

// Steppers have no position feedback, so each needle is driven back against
// its mechanical stop at start-up to establish "home". Every motor is assumed
// to be at worst at full scale, and is stepped back full travel + a margin;
// any extra steps just slip harmlessly against the stop. Afterwards position
// is exactly 0 for every motor.
void stepperHomeAll() {
  for (int m = 0; m < NUM_STEPPERS; m++) {
    stepperPos[m]    = STEPPER_SWEEP_STEPS[m] + STEPPER_HOME_MARGIN;
    stepperTarget[m] = 0;
  }
  while (stepperServiceOnce()) {
    vTaskDelay(pdMS_TO_TICKS(STEPPER_STEP_MS));
  }
}

// ════════════════════════════════════════════════════════════
//  VSS / TACH FREQUENCY CAPTURE
//  Each input timestamps every rising edge in an ISR. Every FREQ_SAMPLE_MS
//  the stepper task computes the frequency as
//      (edges since last sample) / (time between the last edge of each sample)
//  which is exact over whole periods and keeps ~1 Hz resolution even at
//  low frequencies, unlike simply counting edges in a fixed gate time.
// ════════════════════════════════════════════════════════════

// Shared edge handler. IRAM_ATTR keeps it runnable while flash cache is off.
void IRAM_ATTR freqEdge(FreqInput &f) {
  uint32_t now = (uint32_t)esp_timer_get_time();
  // Glitch filter: drop edges implausibly close to the previous one.
  if (f.edgeCount != 0 && (uint32_t)(now - f.lastEdgeUs) < FREQ_MIN_EDGE_US) return;
  f.lastEdgeUs = now;
  f.edgeCount  = f.edgeCount + 1;
}

void IRAM_ATTR isr_vss() {
  portENTER_CRITICAL_ISR(&freqMux);
  freqEdge(vssIn);
  portEXIT_CRITICAL_ISR(&freqMux);
}

void IRAM_ATTR isr_tach() {
  portENTER_CRITICAL_ISR(&freqMux);
  freqEdge(tachIn);
  portEXIT_CRITICAL_ISR(&freqMux);
}

// Updates f.hz from the edges captured since the previous call. Call it at a
// steady rate (FREQ_SAMPLE_MS). Returns the filtered frequency in Hz.
float freqUpdate(FreqInput &f) {
  uint32_t count, lastUs;
  portENTER_CRITICAL(&freqMux);
  count  = f.edgeCount;
  lastUs = f.lastEdgeUs;
  portEXIT_CRITICAL(&freqMux);

  uint32_t nowUs = (uint32_t)esp_timer_get_time();

  if (count == 0 || (uint32_t)(nowUs - lastUs) > FREQ_TIMEOUT_US) {
    // Never seen a signal, or it has gone quiet: 0 Hz. Re-baseline so the first
    // edges after the signal returns are not averaged across the long gap.
    f.rawHz = 0.0f;
    f.haveBaseline = false;
  } else if (!f.haveBaseline) {
    f.prevCount    = count;
    f.prevEdgeUs   = lastUs;
    f.haveBaseline = true;
  } else if (count != f.prevCount) {
    uint32_t dtUs = lastUs - f.prevEdgeUs;
    if (dtUs > 0) {
      f.rawHz = (float)(count - f.prevCount) * 1000000.0f / (float)dtUs;
    }
    f.prevCount  = count;
    f.prevEdgeUs = lastUs;
  }
  // else: no new edge this sample but the signal is not stale yet (very low
  // frequency); keep the previous measurement.

  if (f.rawHz == 0.0f) f.hz = 0.0f;                       // drop to zero immediately
  else                  f.hz += FREQ_ALPHA * (f.rawHz - f.hz);
  return f.hz;
}

// Frequency -> MPH (VSS equation solved for speed).
float vssHzToMph(float hz) {
  float revsPerMile = 63360.0f / (PI * TIRE_DIAMETER_IN);   // wheel revs per mile
  return (hz * 3600.0f) / (VSS_PULSES_PER_REV * FINAL_DRIVE_RATIO * revsPerMile);
}

// Frequency -> RPM (tach equation).
float tachHzToRpm(float hz) {
  return (hz * 60.0f) / (NUM_CYLINDERS / REVS_PER_IGNITION);
}

// Converts value (0..fullScale) to a half-step target for stepper idx.
int32_t valueToSteps(float value, float fullScale, int idx) {
  float frac = value / fullScale;
  if (frac < 0.0f) frac = 0.0f;
  if (frac > 1.0f) frac = 1.0f;
  return (int32_t)(frac * (float)STEPPER_SWEEP_STEPS[idx] + 0.5f);
}

// Sets stepper idx's target, ignoring tiny changes except at the end stops
// (same rule the pot-driven gauges use).
void setTargetWithDeadband(int idx, int32_t newTarget) {
  int32_t diff = newTarget - stepperTarget[idx];
  if (diff < 0) diff = -diff;
  if (diff >= STEPPER_DEADBAND || newTarget == 0 || newTarget == STEPPER_SWEEP_STEPS[idx]) {
    stepperTarget[idx] = newTarget;
  }
}

// Measures both signals and points the Speed and Tach needles at the result.
void updateSpeedTachTargets() {
  float vssHz  = freqUpdate(vssIn);
  float tachHz = freqUpdate(tachIn);

  speedMph = vssHzToMph(vssHz);
  tachRpm  = tachHzToRpm(tachHz);

  setTargetWithDeadband(SPEED_STEPPER_INDEX,
                        valueToSteps(speedMph, SPEED_FULL_SCALE_MPH, SPEED_STEPPER_INDEX));
  setTargetWithDeadband(TACH_STEPPER_INDEX,
                        valueToSteps(tachRpm, TACH_FULL_SCALE_RPM, TACH_STEPPER_INDEX));
}

// ════════════════════════════════════════════════════════════
//  FREERTOS TASK: STEPPERS
//  Oil, Fuel, Temp, Batt (indices 0, 1, 4, 5): needle target follows their
//    potentiometers (Batt reads the fixed VAA divider, not a real pot).
//  Speed, Tach (indices 2, 3): needle target follows the frequency measured
//    on VSS_INPUT_PIN / TACH_INPUT_PIN (see updateSpeedTachTargets()).
//  Note the 28BYJ-48 limits needle slew to 1000/STEPPER_STEP_MS half-steps
//    per second, so a full-scale jump takes roughly 1.5-2 s.
// ════════════════════════════════════════════════════════════

// Reads one ADS1015 single-ended channel with a timeout.
// The library's readADC_SingleEnded() waits FOREVER for the conversion to
// finish, so if the ADS1015 is missing or the I2C bus glitches, the whole
// stepper task (pots, speed and tach) freezes. This version gives up after
// ADS_READ_TIMEOUT_MS. Returns true and fills 'out' on success.
bool adsReadChannel(uint8_t channel, int16_t &out) {
  static const uint16_t MUX[4] = {
    ADS1X15_REG_CONFIG_MUX_SINGLE_0, ADS1X15_REG_CONFIG_MUX_SINGLE_1,
    ADS1X15_REG_CONFIG_MUX_SINGLE_2, ADS1X15_REG_CONFIG_MUX_SINGLE_3
  };
  if (!adsOk || channel > 3) return false;
  ads.startADCReading(MUX[channel], /*continuous=*/false);
  uint32_t start = millis();
  while (!ads.conversionComplete()) {
    if ((millis() - start) > ADS_READ_TIMEOUT_MS) return false;
    delayMicroseconds(200);
  }
  out = ads.getLastConversionResults();
  return true;
}

// Reads potentiometer slot i (0=Oil,1=Fuel,2=Temp,3=Batt — see POT_PINS),
// low-pass filters it, and converts it to a target position in half-steps
// for that gauge's stepper. Also updates gaugeAngle[i] / gaugePosition[i]
// so neoTask's LED-color logic keeps working unchanged.
// potSmooth[] must be a 4-element float array persisted by the caller.
int32_t readGaugeTarget(int i, float potSmooth[4]) {
  // Raw ADC reading from the ADS1015 (single-ended → range 0-2047 with
  // GAIN_ONE). On a failed read, keep the needle where it is.
  int16_t raw16;
  if (!adsReadChannel(POT_PINS[i], raw16)) {
    return stepperTarget[POT_STEPPER_INDEX[i]];
  }
  int raw = raw16;
  gaugeRaw[i] = raw;

  // Exponential moving-average filter to smooth out ADC/wiper noise so the
  // needle doesn't twitch. ALPHA closer to 1.0 = snappier but jitterier;
  // closer to 0.0 = smoother but slower to respond to fast pot movements.
  const float ALPHA = 0.15;
  potSmooth[i] += ALPHA * ((float)raw - potSmooth[i]);

  // This pot slot's index within the stepper arrays — slot order
  // (Oil,Fuel,Temp,Batt) isn't the same as the stepper order.
  int stepperIdx = POT_STEPPER_INDEX[i];

  // Map the smoothed ADC range onto 0..1000 (0.1% resolution).
  int filteredRaw = constrain((int)potSmooth[i], POT_ADC_MIN[i], POT_ADC_MAX[i]);
  int position = map(filteredRaw, POT_ADC_MIN[i], POT_ADC_MAX[i], 0, 1000);
  position = constrain(position, 0, 1000);

  // Convert to half-steps from home, and to degrees of needle travel for
  // the debug output.
  int32_t steps = (int32_t)position * STEPPER_SWEEP_STEPS[stepperIdx] / 1000;
  int angleDeg  = (int)((int32_t)steps * 360 / STEPS_PER_REV);

  // Publish for neoTask (LED proximity-color logic reads these).
  gaugeAngle[i]    = angleDeg;
  gaugePosition[i] = position;
  return steps;
}

// FreeRTOS task function. The void* param argument is required by the
// FreeRTOS API but unused here.
void stepperTask(void *param) {
  // The pots/ADC are re-read every POT_EVERY steps (10 x 2 ms = 20 ms). Reading
  // four ADS1015 channels takes several ms, so doing it every step would slow
  // the stepping rate.
  const int POT_EVERY = 10;

  // Home all six needles against their stops (takes a few seconds).
  stepperHomeAll();

  // Per-channel smoothing state for the 4 potentiometers, seeded with a real
  // first reading so the gauges don't glitch on power-up.
  static float potSmooth[4];
  for (int i = 0; i < 4; i++) {
    int16_t v = 0;
    adsReadChannel(POT_PINS[i], v);   // stays 0 if the ADS1015 is missing
    potSmooth[i] = (float)v;
  }

  int potCounter = 0;
  uint32_t lastAdsRetryMs = millis();

  // Timers for the Speed/Tach frequency update and its serial readout.
  uint32_t lastFreqMs      = millis();
  uint32_t lastFreqPrintMs = millis();

  // Infinite loop — FreeRTOS tasks must never return, so they loop forever.
  for (;;) {
    // ── ADS1015 missing? Retry it every ADS_RETRY_MS ──
    if (!adsOk && (millis() - lastAdsRetryMs) >= ADS_RETRY_MS) {
      lastAdsRetryMs = millis();
      if (ads.begin(ADS1015_ADDR)) {
        ads.setGain(GAIN_ONE);
        adsOk = true;
        Serial.println("[ADS1015] found — pot gauges active");
        for (int i = 0; i < 4; i++) {        // re-seed the smoothing filters
          int16_t v = 0;
          adsReadChannel(POT_PINS[i], v);
          potSmooth[i] = (float)v;
        }
      } else {
        Serial.println("[ADS1015] NOT responding at 0x48 — pot gauges disabled");
      }
    }

    // ── Oil, Fuel, Temp, Batt: update targets from the pots ──
    if (potCounter == 0 && adsOk) {
      for (int i = 0; i < 4; i++) {
        int32_t newTarget = readGaugeTarget(i, potSmooth);
        int     idx       = POT_STEPPER_INDEX[i];
        int32_t current   = stepperTarget[idx];
        int32_t diff      = newTarget - current;
        if (diff < 0) diff = -diff;
        // Ignore tiny changes (ADC noise) except when landing on an end stop.
        if (diff >= STEPPER_DEADBAND || newTarget == 0 || newTarget == STEPPER_SWEEP_STEPS[idx]) {
          stepperTarget[idx] = newTarget;
        }
      }
    }
    if (adsOk) gaugesValid = true;   // first pot pass is done; gauge alerts (LEDs + beeps) are now meaningful
    potCounter = (potCounter + 1) % POT_EVERY;

    // ── Speed, Tach: follow the measured VSS and tach signal frequencies ──
    // Recomputed every FREQ_SAMPLE_MS; the needles then slew to the new targets
    // at the normal stepping rate below.
    if ((millis() - lastFreqMs) >= FREQ_SAMPLE_MS) {
      lastFreqMs = millis();
      updateSpeedTachTargets();
    }

    // Periodic readout of the decoded signals (every 500 ms).
    if ((millis() - lastFreqPrintMs) >= 500) {
      lastFreqPrintMs = millis();
      Serial.printf("[SIGNAL] VSS %7.1f Hz -> %6.1f MPH | Tach %7.1f Hz -> %5.0f RPM\n",
                    vssIn.hz, speedMph, tachIn.hz, tachRpm);
    }

    // ── Take one half-step on every motor that needs it, update the '595s ──
    stepperServiceOnce();

    // Plain vTaskDelay (not vTaskDelayUntil) on purpose: if the TFT task holds
    // the SPI bus for a while, the stepper loop just pauses and resumes at the
    // normal rate, instead of bursting catch-up steps that could stall a motor.
    vTaskDelay(pdMS_TO_TICKS(STEPPER_STEP_MS));
  }
}

// ════════════════════════════════════════════════════════════
//  NEO HELPERS
// ════════════════════════════════════════════════════════════

// Returns a short human-readable label for the three possible gauge LED colors.
// Used exclusively by the Serial debug output in neoTask so the monitor shows
// "WHITE", "YELLOW", or "RED" instead of raw hex values like "0xFFFFFF".
// Any unexpected color value falls through to "UNKNOWN" as a safety catch.
const char* colorName(uint32_t color) {
  switch (color) {
    case 0xFFFFFF: return "WHITE ";   // Trailing space aligns columns in Serial output
    case 0xFFFF00: return "YELLOW";
    case 0x00FF00: return "RED   ";   // Correct for this LED hardware/channel order
    default:       return "UNKNOWN";
  }
}

// ════════════════════════════════════════════════════════════
//  FREERTOS TASK: NEOPIXELS
//  LEDs 1–4  (indices 0–3): gauge proximity indicators.
//    White  = normal range  (> 20% from either limit)
//    Yellow = approaching   (≤ 20% but > 10% from either limit)
//    Red    = near limit    (≤ 10% from either limit)
// ════════════════════════════════════════════════════════════

// FreeRTOS task function that drives the NeoPixel strip.
// LEDs 1–4 reflect the commanded position of their paired gauge stepper
// relative to the needle's mechanical limits.
void neoTask(void *param) {
  // Brief startup delay to let stepperTask start up and write the first
  // angles into gaugeAngle[] before neoTask tries to read them.
  vTaskDelay(pdMS_TO_TICKS(600));

  // Clear the strip and push the blank state before entering the main loop.
  strip.clear();
  strip.show();

  // How often gauge colors are re-evaluated. 50 ms gives ~20 samples across the
  // gauge's travel, so the LED color tracks the commanded needle position in
  // near real-time.
  const int NEO_SAMPLE_MS = 50;

  // Infinite loop — FreeRTOS tasks must never return.
  for (;;) {

    // ── Button state: direct pin poll ──
    // Rather than relying on the ISR to capture the exact transition moment,
    // the pin level is read unconditionally on every 50 ms tick. At that
    // rate the LED responds within one tick of any press or release —
    // imperceptible to a human — while completely avoiding any ambiguity
    // about whether the GPIO settled before the ISR read it.
    // INPUT_PULLUP means the pin rests HIGH; pressing the button pulls it
    // LOW through GND, so LOW == pressed, HIGH == released.
    // If your buttons are wired to VCC instead of GND, change LOW to HIGH.
    // Worst gauge state this tick (0 none, 1 yellow, 2 red) for the audio task.
    uint8_t worstGauge = 0;

    lowBeamState = (digitalRead(BTN_LED7_PIN) == HIGH); //true = low beams on
    highBeamState = (digitalRead(BTN_LED8_PIN) == HIGH);  //true = high beams on

    // PLACEHOLDER inputs: read so the states are available, not yet acted on.
    brakeState     = (digitalRead(BRAKE_PIN)      == HIGH);  // TODO: brake indicator
    tripResetState = (digitalRead(TRIP_RESET_PIN) == HIGH);  // TODO: trip odometer reset

    // ── LEDs 1–4 (indices 0–3): gauge proximity indicators ──

    for (int i = 0; i < 4; i++) {
      // Read the most-recently-published angle for this gauge.
      // The volatile qualifier on gaugeAngle ensures we always get the latest
      // value written by stepperTask rather than a stale cached copy.
      int angle = gaugeAngle[i];
      int position = gaugePosition[i];
      int nearestEdgePercent = min(position, 1000 - position) / 10;

      // Select LED color based on proximity to the nearest limit.
      uint32_t color;
      if (nearestEdgePercent <= 10) {
        // Within 10% of min or max → Red (critical: gauge is very close to its limit)
        color = 0x00FF00;
      } else if (nearestEdgePercent <= 20) {
        // Within 20% but more than 10% away → Yellow (caution: approaching limit)
        color = 0xFFFF00;
      } else {
        // More than 20% from either limit → White (normal operating range)
        color = 0xFFFFFF;
      }

      // Print one debug line per gauge to the Serial monitor each update cycle.
      // Printed on every tick so you can see the angle moving in real-time.
      // Format: [NEO] G1  angle=  95°  range=89°  edge=  0°  → RED
      // Columns are fixed-width (%3d) so values stay vertically aligned across
      // the four gauge lines, making it easy to compare them at a glance.
      Serial.printf("[GAUGE] G%d ADS1015 A%d raw=%4d pos=%3d%% angle=%3d\xC2\xB0 -> %s\n",
                    i + 1, POT_PINS[i], gaugeRaw[i],
                    position / 10, angle, colorName(color));
      // Note: \xC2\xB0 is the UTF-8 encoding of the degree symbol (°).
      // Most serial monitors (Arduino IDE, VSCode, PlatformIO) handle UTF-8 correctly.

      // Write the computed status color into the NeoPixel buffer for this LED.
      // strip.show() at the end of the loop pushes all buffered changes at once.
      strip.setPixelColor(i, color);

      // Track the most severe gauge for the warning beeper.
      uint8_t level = (nearestEdgePercent <= 10) ? 2 : (nearestEdgePercent <= 20) ? 1 : 0;
      if (level > worstGauge) worstGauge = level;
    }

    // Publish for audioTask. Held at 0 until the first real pot readings exist
    // so the power-up position (0 = "red") doesn't beep during homing.
    gaugeAlertLevel = gaugesValid ? worstGauge : 0;

    // ── LEDs 7–8 (indices 6–7): hardware interrupt button indicators ──

    // LED 7 (index 6) is controlled exclusively by the GPIO 40 button interrupt.
    // When lowBeamState is true (button held), the LED lights blue (BTN_LED_COLOR).
    // When lowBeamState is false (button released), 0 turns the LED fully off.
    strip.setPixelColor(6, lowBeamState ? HEADLIGHT_LED_COLOR : 0);
    strip.setPixelColor(10, lowBeamState ? BACKLIGHT_LED_COLOR : 0);

    // LED 8 (index 7) is controlled exclusively by the GPIO 34 button interrupt.
    // Same active-LOW logic: blue while pressed, off while released.
    strip.setPixelColor(7, highBeamState ? HEADLIGHT_LED_COLOR : 0);
    strip.setPixelColor(10, highBeamState ? BACKLIGHT_LED_COLOR : 0);

    // Transmit the complete updated buffer — gauge LEDs (0–3) and remaining
    // status LEDs (4–9) — to all NeoPixels in one call. Batching into one
    // show() call prevents visible flicker that would occur if the two
    // segments were pushed separately.
    strip.show();

    // Sleep for NEO_SAMPLE_MS (50 ms) before the next gauge color evaluation.
    // At 50 ms per tick the gauge color is re-evaluated ~20 times per sweep cycle,
    // giving near real-time LED response to needle position changes.
    vTaskDelay(pdMS_TO_TICKS(NEO_SAMPLE_MS));
  }
}

void turnSignalTask(void *pvParameters) {
  // Clear the strip and push the blank state before entering the main loop.
  strip.clear();
  strip.show();

  // Shared flash phase for both turn LEDs. Using ONE phase (instead of a
  // separate toggle per side) keeps the left and right lamps flashing in
  // perfect sync when the hazards are on, at the same FLASH_INTERVAL_MS rate.
  bool flashPhase = false;

  for (;;) {
    // ── LEDs 5–6 (indices 4–5): turn signal / hazard indicators ──
    // Only one turn signal can be ON at a time (physical switch design);
    // the hazard switch is independent and can be on with either.
    leftTurnState  = (digitalRead(BTN_LED5_PIN)   == HIGH);
    rightTurnState = (digitalRead(BTN_LED6_PIN)   == HIGH);
    hazardState    = (digitalRead(BTN_HAZARD_PIN) == HIGH);

    bool anyActive = leftTurnState || rightTurnState || hazardState;
    bool prevPhase = flashPhase;

    // Advance the flash on every interval while anything is active.
    // When everything is off, reset so the next activation starts with the
    // lamp turning ON immediately (same feel as the original code).
    flashPhase = anyActive ? !flashPhase : false;

    // Which lamps flash:
    //   Hazards on          -> both lamps
    //   Hazards off         -> only the lamp for the active turn signal
    bool leftFlashing  = hazardState || leftTurnState;
    bool rightFlashing = hazardState || rightTurnState;

    // Color, per side:
    //   Hazards on AND this side's turn signal on -> purple
    //   Anything else                             -> green (normal)
    // e.g. hazards + right turn: right flashes purple, left flashes green.
    uint32_t leftColor  = (hazardState && leftTurnState)  ? HAZARD_TURN_LED_COLOR
                                                          : TURN_LED_COLOR;
    uint32_t rightColor = (hazardState && rightTurnState) ? HAZARD_TURN_LED_COLOR
                                                          : TURN_LED_COLOR;

    leftLedOn  = leftFlashing  && flashPhase;
    rightLedOn = rightFlashing && flashPhase;

    // LED 5 (index 4) = left, LED 6 (index 5) = right.
    strip.setPixelColor(4, leftLedOn  ? leftColor  : 0);
    strip.setPixelColor(5, rightLedOn ? rightColor : 0);

    // Tick-tock: while a signal or the hazards are engaged, TICK (high) as the
    // lamps turn ON and TOCK (low) as they turn OFF. Hazards produce one click
    // per flash (both lamps share the phase). Switching off makes no sound.
    if (anyActive && flashPhase != prevPhase) {
      audioTurnClick(flashPhase);
    }

    strip.show();
    // Delays state for one half second
    vTaskDelay(pdMS_TO_TICKS(FLASH_INTERVAL_MS));
  }
}

// ═════════════════════════════════════════════════════════════════
//  FREERTOS TASK: Power Latch Delay
//  Sets power latch so ESP stays on hen key is shut off
//  Delays to complete pre shutdown functions before full power off
// ═════════════════════════════════════════════════════════════════

void powerTask(void *param) {
  const int POLL_MS = 20;
  int lowMs = 0;

  for (;;) {
    // Debounce: ignition must stay LOW before we treat it as a real key-off.
    lowMs = (digitalRead(IGNITION_PIN) == LOW) ? lowMs + POLL_MS : 0;

    if (lowMs >= IGNITION_DEBOUNCE_MS) {
      Serial.println("[POWER] Ignition off, starting shutdown");

      // PLACEHOLDER: later, sweep gauges to 0 and write mileage to EEPROM here.
      uint32_t start = millis();
      bool aborted = false;
      while (millis() - start < SHUTDOWN_DELAY_MS) {
        if (digitalRead(IGNITION_PIN) == HIGH) { aborted = true; break; }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
      }

      if (!aborted) {
        digitalWrite(POWER_OFF_PIN, LOW);   // release the latch; power should drop
        vTaskDelay(pdMS_TO_TICKS(500));
        // Still running means the key came back on at the last moment.
        digitalWrite(POWER_OFF_PIN, HIGH);  // re-latch
      }
      lowMs = 0;
    }
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));
  }
}

// ════════════════════════════════════════════════════════════
//  FREERTOS TASK: EEPROM + TFT DISPLAY
//  Writes incrementing values to both EEPROMs, cycling
//  through all 256 bytes. Displays result on each TFT.
// ════════════════════════════════════════════════════════════

// FreeRTOS task function that writes incrementing values to both EEPROM chips,
// reads them back, and displays the results on the paired TFT display.
// This tests EEPROM write/read integrity and TFT rendering simultaneously.
void eepromDisplayTask(void *param) {
  // Current memory address for EEPROM 0x50. Starts at 0x00 (first byte).
  // Will increment each cycle to walk through all 256 addresses of the chip.
  uint8_t addr0  = 0;   // Current memory address for EEPROM 0x50

  // Current memory address for EEPROM 0x51. Also starts at 0x00.
  // Both chips are walked in lockstep — same address, different values written.
  uint8_t addr1  = 0;   // Current memory address for EEPROM 0x51

  // Value to write to EEPROM 0x50. Starts at 0 and increments each cycle.
  // Using uint8_t means it naturally wraps from 255 back to 0, cycling through all byte values.
  uint8_t value0 = 0;   // Value written to EEPROM 0x50

  // Value to write to EEPROM 0x51. Starts at 128 (midpoint) to make it distinguishable
  // from value0 on the display — if both showed the same number, you couldn't tell them apart.
  uint8_t value1 = 128; // Different starting value for EEPROM 0x51

  // Clear the boot label once; the distance screen then redraws in place.
  tft1.fillScreen(ST77XX_BLACK);

  // Infinite loop — continuously cycles through write → read → display → increment.
  for (;;) {
    // ── Write to both EEPROMs ──

    // Write value0 to address addr0 on EEPROM at I2C address 0x50.
    // This stores the byte in non-volatile memory — it will survive a power cycle.
    eepromWrite(EEPROM_ADDR_0, addr0, value0);

    // Write value1 to address addr1 on EEPROM at I2C address 0x51.
    // Sequential writes are fine because eepromWrite() includes the 5 ms write-cycle delay.
    eepromWrite(EEPROM_ADDR_1, addr1, value1);

    // ── Verify read-back ──

    // Read back the byte we just wrote to EEPROM 0x50 at addr0.
    // Comparing the written and read-back values confirms the write succeeded
    // and the EEPROM is functioning correctly. Any mismatch indicates a fault.
    uint8_t readBack0 = eepromRead(EEPROM_ADDR_0, addr0);

    // Read back the byte written to EEPROM 0x51 at addr1 for the same verification purpose.
    uint8_t readBack1 = eepromRead(EEPROM_ADDR_1, addr1);

    // ── Update both TFT displays ──

    // Render the EEPROM 0x50 read-back data onto Display 0 (tft0).
    // The helper function clears the screen and lays out the address and value in color-coded text.
    tftShowEEPROM(tft0, EEPROM_ADDR_0, addr0, readBack0);

    // Display 1 (tft1 / CS1) shows the obstacle / stopping distance screen
    // instead of the EEPROM 0x51 read-back. EEPROM 0x51 is still written/read
    // above so that chip keeps getting exercised on the bus.
    // It is drawn in the wait loop below so it refreshes faster than 1 Hz.
    float distanceFt = obstacleFt;

    // Print the same information to Serial for monitoring/debugging over USB.
    // %02X formats the address as a 2-digit uppercase hex value (e.g., "0A" not "A").
    // %d formats the value as a decimal integer for easy comparison with the TFT readout.
    if (distanceFt < 0) {
      Serial.printf("[EEPROM] 0x50 @ 0x%02X = %d  |  0x51 @ 0x%02X = %d  |  [HC-SR04] out of range\n",
                    addr0, readBack0, addr1, readBack1);
    } else {
      Serial.printf("[EEPROM] 0x50 @ 0x%02X = %d  |  0x51 @ 0x%02X = %d  |  [HC-SR04] %.1f ft (stop %.0f ft @ %.1f mph)\n",
                    addr0, readBack0, addr1, readBack1, distanceFt, stoppingFt, speedMph);
    }

    // Wait 1 second before the next write cycle, so each EEPROM write stays
    // readable and the chip is not written too rapidly. The distance screen
    // keeps refreshing during the wait.
    for (int t = 0; t < 1000; t += ULTRASONIC_DRAW_MS) {
      tftShowUltrasonic(tft1, obstacleFt, stoppingFt, speedMph, distanceAlertLevel);
      vTaskDelay(pdMS_TO_TICKS(ULTRASONIC_DRAW_MS));
    }

    // ── Increment address and value for next cycle ──

    // Advance addr0 to the next EEPROM memory location, wrapping at 0xFF → 0x00.
    // The & 0xFF mask enforces 8-bit rollover (same as uint8_t overflow, but explicit).
    // The 24LC02B has exactly 256 bytes, so this cycles through the entire chip repeatedly.
    addr0  = (addr0  + 1) & 0xFF;  // 24LC02B has 256 bytes (0x00–0xFF)

    // Advance addr1 in lockstep with addr0 — both chips are tested at the same address.
    addr1  = (addr1  + 1) & 0xFF;

    // Increment value0 with 8-bit rollover so it cycles 0→255→0 continuously.
    // Each address in EEPROM 0x50 gets a unique and predictable value on each pass.
    value0 = (value0 + 1) & 0xFF;

    // Increment value1 with rollover — stays offset from value0 by 128, making it
    // easy to visually distinguish the two EEPROMs' data on the respective TFT screens.
    value1 = (value1 + 1) & 0xFF;
  }
}

// ════════════════════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════════════════════

// Arduino's setup() function — runs once after power-on or reset.
// Initializes all hardware peripherals and launches the FreeRTOS tasks.
void setup() {
  // Start Serial communication at 115200 baud for debug output over USB.
  // 115200 is the standard high-speed baud rate that matches most serial monitors.
  Serial.begin(115200);

  // Short delay to let the Serial connection stabilize before printing.
  // Without this, the first few characters can be garbled on some systems.
  delay(500);

  // Print a startup banner so you can identify in the serial monitor
  // that the ESP32 has freshly booted and reached this point in setup().
  Serial.println("\n=== ESP32-S2 N4R2 Component Test ===");

  // ── I2C bus (shared by EEPROMs and the ADS1015 gauge-pot ADC) ──
  // Brought up early, before anything that depends on it, since the
  // ADS1015 init below needs the bus running first.

  Serial.println("Init I2C...");

  // Start the I2C bus using the defined SDA and SCL pins.
  // Wire.begin() sets up the ESP32 as I2C master, which means it drives
  // the clock line and initiates all transactions.
  Wire.begin(I2C_SDA, I2C_SCL);

  // Set the I2C clock speed to 100 kHz (standard mode). Both the 24LC02B
  // EEPROMs and the ADS1015 support faster modes, but 100 kHz is more
  // reliable over longer wires and is more than adequate here.
  Wire.setClock(100000);  // 100 kHz

  // ── Gauge potentiometers (via ADS1015 ADC) ──

  // Initialize the ADS1015 at its I2C address (0x48 = ADDR pin tied to GND).
  Serial.println("Init ADS1015 for gauge pots...");
  adsOk = ads.begin(ADS1015_ADDR);
  if (!adsOk) {
    Serial.println("  WARNING: ADS1015 not found at 0x48 — check wiring!");
  }

  // Set the programmable gain to ±4.096V full-scale (2047 counts = 4.096 V
  // single-ended). Keeps a 3.3V pot signal in range with good resolution.
  // NOTE: the ADS1015 inputs must never go above its own VDD + 0.3 V.
  ads.setGain(GAIN_ONE);

  // ── Backlight ON ──

  // Configure the TFT backlight pin as a digital output.
  // Without this, writing to the pin would have no effect.
  //pinMode(TFT_BL, OUTPUT);

  // Drive the backlight pin HIGH to turn on the LED backlight of both TFT displays.
  // The ST7789 panel is transmissive — without the backlight, the screen appears dark
  // even when correctly initialized and displaying content.
  //digitalWrite(TFT_BL, HIGH);

  // ── SPI for TFTs ──

  // Initialize the HSPI bus with custom pin assignments.
  // Parameters: SCK pin, MISO pin (-1 = not used, displays are write-only),
  // MOSI pin, SS/CS pin (-1 = managed manually per-display via CS0/CS1 pins).
  tftSPI.begin(TFT_CL, -1, TFT_DA, -1);  // SCK, MISO(none), MOSI, SS(none)

  // ── Init Display 0 ──

  Serial.println("Init TFT 0...");

  // Initialize Display 0 with its pixel dimensions: 135 wide × 240 tall.
  // This tells the driver the panel's physical resolution so it calculates
  // memory addresses correctly when drawing to specific pixel coordinates.
  tft0.init(135, 240);

  // Rotate Display 0 by 90° (rotation=1) to put it in landscape orientation.
  // The ST7789 is naturally portrait; rotation=1 makes width=240, height=135 in software.
  tft0.setRotation(1);

  // Fill the screen with black to clear any garbage pixels from initialization.
  // The display memory is undefined on first power-up; filling it prevents visual noise.
  tft0.fillScreen(ST77XX_BLACK);

  // Set the text color to white for good contrast against the black background.
  tft0.setTextColor(ST77XX_WHITE);

  // Set font scale to 2x for readable startup text.
  tft0.setTextSize(2);

  // Move text cursor to the top-left area (10, 10) with a small margin.
  tft0.setCursor(10, 10);

  // Print an identification label on Display 0 so you know which physical screen is which.
  // This persists briefly before the EEPROM task overwrites it with live data.
  tft0.print("TFT 0 - EEPROM 0x50");

  // ── Init Display 1 ──
  // Same initialization sequence as Display 0, targeting tft1 and its paired EEPROM.

  Serial.println("Init TFT 1...");

  // Initialize Display 1 with the same 135×240 resolution.
  tft1.init(135, 240);

  // Rotate to landscape (same as Display 0 for visual consistency).
  tft1.setRotation(1);

  // Clear Display 1 to black.
  tft1.fillScreen(ST77XX_BLACK);

  // White text on black background.
  tft1.setTextColor(ST77XX_WHITE);

  // 2x font scale.
  tft1.setTextSize(2);

  // Position cursor at top-left with margin.
  tft1.setCursor(10, 10);

  // Print identification label for Display 1, now paired with the HC-SR04
  // ultrasonic sensor instead of EEPROM 0x51.
  tft1.print("TFT 1 - HC-SR04");

  // ── EEPROM presence check ──
  // (I2C bus itself was already brought up earlier, before the ADS1015 init.)

  // Scan the I2C bus for both expected EEPROM addresses and report results.
  // This is a diagnostic step — if an EEPROM is missing or miswired,
  // the warning on Serial lets you catch it immediately.
  for (uint8_t addr : {EEPROM_ADDR_0, EEPROM_ADDR_1}) {
    // Attempt to open a transmission to this I2C address.
    Wire.beginTransmission(addr);

    // Immediately end the transmission (no data sent) and capture the error code.
    // A return value of 0 means a device acknowledged at this address (ACK received).
    // Non-zero means no device responded (NACK) or a bus error occurred.
    uint8_t err = Wire.endTransmission();

    if (err == 0) {
      // Device responded — EEPROM is present and reachable on the I2C bus.
      Serial.printf("  EEPROM found at 0x%02X\n", addr);
    } else {
      // No ACK received — either the chip is absent, miswired, or at a different address.
      // Printing the error code (1=too long, 2=NACK on addr, 3=NACK on data, 4=other error)
      // helps narrow down the cause.
      Serial.printf("  WARNING: No device at 0x%02X (err %d)\n", addr, err);
    }
  }

  // ── HC-SR04 Ultrasonic Sensor ──

  Serial.println("Init HC-SR04...");

  // TRIG is an output — the ESP32 drives it to start each ranging cycle.
  pinMode(ULTRASONIC_TRIG_PIN, OUTPUT);
  digitalWrite(ULTRASONIC_TRIG_PIN, LOW);

  // ECHO is an input — the sensor drives it HIGH for the duration of the
  // round-trip pulse, timed by pulseIn() in readUltrasonicDistanceCM().
  pinMode(ULTRASONIC_ECHO_PIN, INPUT);

  // ── NeoPixels ──

  Serial.println("Init NeoPixels...");

  // Initialize the NeoPixel strip (sets up the data pin and internal state).
  // Must be called before any color operations will have any effect.
  strip.begin();

  // Set global brightness to 60 out of 255 (~24%).
  // Full brightness (255) at 10 LEDs can draw ~600 mA, which may exceed USB power limits.
  // A moderate brightness keeps current draw safe while still being clearly visible.
  strip.setBrightness(60);  // 0–255; keep modest for testing

  // Set all LED colors in the buffer to 0 (off/black).
  // Ensures no leftover color data from a previous session causes unexpected LED states.
  strip.clear();

  // Transmit the cleared (all-off) buffer to the physical LEDs.
  // show() must be called after any buffer changes for them to take effect on the hardware.
  strip.show();

  // ── Button Interrupts ──

  Serial.println("Init button interrupts...");

  // Configure GPIO 37 as an input with the internal pull-up resistor enabled.
  // INPUT_PULLUP holds the pin HIGH when the button is open, so connecting the
  // other side of the button to GND naturally pulls it LOW when pressed —
  // no external resistor required.
  pinMode(BTN_LED5_PIN, INPUT);

  // Configure GPIO 36 with the same input pull-up arrangement for the LED 6 button.
  pinMode(BTN_LED6_PIN, INPUT);

  pinMode(BTN_LED7_PIN, INPUT);
  pinMode(BTN_LED8_PIN, INPUT);  

  // Hazard switch input (HIGH = hazards on), same convention as the turn inputs.
  pinMode(BTN_HAZARD_PIN, INPUT);

  // PLACEHOLDER inputs (not yet implemented beyond reading the pin state).
  pinMode(BRAKE_PIN, INPUT);
  pinMode(TRIP_RESET_PIN, INPUT);

  // Attach the ISR for LED 5's button on GPIO 37.
  // digitalPinToInterrupt() translates the GPIO number to the correct hardware
  // interrupt number for this MCU — always use it instead of hard-coding the value.
  // CHANGE fires on both falling (press) and rising (release) edges so the volatile
  // btn5State always reflects the actual live state of the button.
  attachInterrupt(digitalPinToInterrupt(BTN_LED5_PIN), isr_btn5, CHANGE);

  // Attach the ISR for LED 6's button on GPIO 36 using the same strategy.
  attachInterrupt(digitalPinToInterrupt(BTN_LED6_PIN), isr_btn6, CHANGE);

  // Hazard switch on GPIO 39 using the same strategy.
  attachInterrupt(digitalPinToInterrupt(BTN_HAZARD_PIN), isr_hazard, CHANGE);

  // ── VSS and tach signal inputs ──
  // Pull-down so an unconnected input reads as "no signal" (0 Hz) instead of
  // picking up noise. If your real sensor is open-collector, use an external
  // pull-up to 3.3 V and change these to INPUT.
  Serial.println("Init VSS / tach inputs...");
  pinMode(VSS_INPUT_PIN,  INPUT_PULLDOWN);
  pinMode(TACH_INPUT_PIN, INPUT_PULLDOWN);
  attachInterrupt(digitalPinToInterrupt(VSS_INPUT_PIN),  isr_vss,  RISING);
  attachInterrupt(digitalPinToInterrupt(TACH_INPUT_PIN), isr_tach, RISING);

  // ── Stepper drivers (74HC595 chain -> L293D -> 28BYJ-48) ──
  // The shift registers sit on the same SPI bus as the TFTs (tftSPI.begin()
  // has already run above), with CS2 / GPIO15 acting as their latch (RCLK).

  pinMode(IGNITION_PIN, INPUT);        // optocoupler drives it, R63 pulls it down
  pinMode(POWER_OFF_PIN, OUTPUT);
  digitalWrite(POWER_OFF_PIN, HIGH);   // latch power on  

  Serial.println("Init stepper shift registers...");

  // Latch idles LOW; it is pulsed HIGH after each 24-bit shift.
  pinMode(STEPPER_LATCH_PIN, OUTPUT);
  digitalWrite(STEPPER_LATCH_PIN, LOW);

  // Load all-zero (every coil off) into the outputs before enabling them,
  // so the motors never see random power-up bits.
  stepperOutputWord = 0;
  shiftRegistersWrite(0);

  // Optional /OE control: enable the '595 outputs only now that they hold
  // a known state. (/OE is active LOW; the external 10k pull-up keeps it
  // disabled until this pin is driven LOW.)
  if (STEPPER_OE_PIN >= 0) {
    pinMode(STEPPER_OE_PIN, OUTPUT);
    digitalWrite(STEPPER_OE_PIN, LOW);
  }

  // ── Audio (MAX98357A over I2S) ──
  Serial.println("Init audio...");
  bool audioOk = audioBegin();

  Serial.println("Launching FreeRTOS tasks...\n");

  // Create the stepper task and assign it to the FreeRTOS scheduler.
  // Parameters: task function, name (for debug), stack size (bytes), parameter (NULL = none),
  // priority (1 = lowest non-idle), and handle pointer to store the task reference.
  // 4096 bytes of stack is sufficient for the stepping math and ADS1015 reads.
  xTaskCreate(stepperTask,       "StepperTask", 4096, NULL, 1, &hStepperTask);

  // Create the NeoPixel animation task.
  // 4096 bytes is enough for the simple color-buffer loop with no deep call chains.
  xTaskCreate(neoTask,           "NeoTask",    4096, NULL, 1, &hNeoTask);

  // Create the EEPROM + display task with a larger 8192-byte stack.
  // The display helper function (tftShowEEPROM) uses multiple layers of Adafruit_GFX
  // call chains and string formatting, which consumes more stack space than the other tasks.
  xTaskCreate(eepromDisplayTask, "EepromTask", 8192, NULL, 1, &hEepromTask);

  xTaskCreate(turnSignalTask,    "TurnSignalTask", 2048, NULL, 1, &hTurnSignalTask);  

  xTaskCreate(powerTask, "PowerTask", 2048, NULL, 1, &hPowerTask);

  // Ultrasonic sampling (10 Hz) feeds both the TFT and the distance beeper.
  xTaskCreate(ultrasonicTask, "UltrasonicTask", 2048, NULL, 1, &hUltrasonicTask);

  // Audio runs one priority level above the others so its DMA buffer is
  // refilled on time (it spends nearly all its time blocked in i2s_write).
  if (audioOk) {
    xTaskCreate(audioTask, "AudioTask", 4096, NULL, 2, &hAudioTask);
  }

  // Confirm all tasks have been submitted to the scheduler.
  // At this point FreeRTOS begins preemptively running all three tasks concurrently.
  Serial.println("All tasks running. Monitoring on Serial at 115200 baud.");
}

// ════════════════════════════════════════════════════════════
//  LOOP  — tasks own all work; loop just prints a heartbeat
// ════════════════════════════════════════════════════════════

// Arduino's loop() runs repeatedly on the main task (Core 1 by default on ESP32).
// Since all real work is done in FreeRTOS tasks, loop() is kept minimal —
// it only prints a memory health report every 5 seconds as a system heartbeat.
void loop() {
  // Print current and historical minimum free heap memory to Serial.
  // ESP.getFreeHeap() shows how much dynamic RAM is available right now.
  // ESP.getMinFreeHeap() shows the lowest it has ever been since boot —
  // if this approaches 0, you risk stack overflows or heap allocation failures.
  // Monitoring this confirms the tasks aren't leaking memory over time.
  Serial.printf("[Heap] Free: %u bytes  |  Min free: %u bytes\n",
                ESP.getFreeHeap(), ESP.getMinFreeHeap());

  // Wait 5 seconds before printing again.
  // Using Arduino's delay() here is fine since the main loop task doesn't
  // do anything critical — the FreeRTOS tasks keep running during this delay.
  delay(5000);
}
