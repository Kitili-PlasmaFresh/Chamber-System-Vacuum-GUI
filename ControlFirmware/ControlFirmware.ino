#include <Wire.h>

// ==================================================
// MONROE CONTROLLER FIRMWARE (thin I/O layer)
// ==================================================
// The treatment sequence (evacuate -> plasma -> vent -> count cycles)
// runs in the Python GUI. This sketch only:
//   1. streams sensor and output state to the PC, and
//   2. applies commands sent by the PC.
//
// Serial: 115200 baud, one command per line (case-insensitive)
//
// COOLANT ON | COOLANT OFF   -> Coolant pump relay on D2
// PUMP ON | PUMP OFF         -> Vacuum pump on D7
// BRIDGE ON | BRIDGE OFF     -> Half-bridge power on D8
// VALVE <0-100> or <0-100>   -> Proportional valve opening via GP8302
// FREQ <0-40000>             -> Gate signal on D9 in Hz, 50% duty (Timer1)
//                               0 = gate stopped, D9 held LOW
// ALL OFF                    -> Bridge, gate, vacuum pump, coolant pump off,
//                               valve 0%
// STREAM <ms>                -> DATA line period (0 = off, default 200 ms)
// WATCHDOG <s>               -> ALL OFF if no command received for <s>
//                               seconds (0 = disabled, default 5 s)
// PING                       -> Does nothing; keeps the watchdog fed
// STATUS                     -> Send one DATA line now
//
// DATA line (sent every STREAM ms):
// DATA MS=12345 COOLANT=0 PUMP=1 BRIDGE=0 VALVE=0.0 FREQ=20000 AFREQ=20000.0
//      FLOWOK=1 FLOW=12.345 FTEMP=23.10
//      HUMOK=1 HUM=45.12 HTEMP=22.85
//      TC1OK=1 TC1=85.25 TC2OK=1 TC2=84.75 TC3OK=0 TC3F=1
// FLOW (slm) and FTEMP (deg C) come from the Sensirion SFM4300-50-P on the
// I2C bus; they are only sent when FLOWOK=1.
// HUM (%RH) and HTEMP (deg C) come from the Sensylink CHT832X humidity
// sensor; they are only sent when HUMOK=1 and update once per second.
//
// TCINFO                     -> Print each thermocouple converter's address,
//                               ID, configuration and conversions per second
//
// I2C bus (Uno R3 SDA/SCL header pins, same lines as A4/A5), 100 kHz:
//   GP8302 DAC        0x58
//   SFM4300-50-P      0x2A
//   CHT832X           0x44 (0x45/0x46/0x47 for B/C/D address variants)
//   MCP96L01 x 3      0x60 / 0x61 / 0x62 (Chamber Temp Sensors 1-3, set by ADDR pin)
//
// Chamber Temp Sensors 1-3: Microchip MCP96L01 thermocouple EMF-to-temperature
//   converters, K-type, 16-bit ADC (one conversion every 80 ms, ~12.5 per s).
//   A reading is taken only when the converter flags a new conversion, so each
//   value sent is fresh. TCn (deg C, 0.0625 C steps) is sent when TCnOK=1;
//   otherwise TCnF is a fault bitfield:
//   1 = open circuit / input range, 2 = short circuit, 8 = no response
//   (not on the bus or not configured), 16 = no new conversion for 1 s
//
// Chamber pressure is NOT read here: the Omega PXM409-USBH transmitter
// plugs into the PC by USB and the GUI reads it directly.

// ==================================================
// GP8302 CONFIGURATION
// ==================================================

const uint8_t DAC_ADDR = 0x58;
const uint8_t CURRENT_REG = 0x02;

const float MAX_VOLTAGE = 10.0;     // V
const float MAX_CURRENT = 25.0;     // mA
const float LOAD_RESISTOR = 460.0;  // Ohms

// ==================================================
// SFM4300-50-P FLOW SENSOR CONFIGURATION
// ==================================================

const uint8_t FLOW_ADDR = 0x2A;

// Continuous-measurement command selects the gas calibration.
//   0x3603 O2   0x3608 Air   0x3615 N2O   0x361E CO2
const uint16_t FLOW_CMD_START = 0x3608;   // Air
const uint16_t FLOW_CMD_STOP = 0x3FF9;
const uint16_t FLOW_CMD_READ_SCALE = 0x3661;

const float FLOW_TEMP_SCALE = 200.0;      // raw / 200 = deg C
const unsigned long FLOW_RETRY_MS = 2000; // retry init if sensor missing

// ==================================================
// CHT832X HUMIDITY SENSOR CONFIGURATION
// ==================================================

// 7-bit address set by part number: A=0x44, B=0x45, C=0x46, D=0x47
// (datasheet lists 8-bit write addresses 0x88/0x8A/0x8C/0x8E)
const uint8_t HUM_ADDR = 0x44;

const uint16_t HUM_CMD_ONESHOT = 0x2400;  // T + RH, no clock stretching
const uint16_t HUM_CMD_BREAK = 0x3093;    // stop any periodic mode
const uint16_t HUM_CMD_SOFT_RESET = 0x30A2;
const uint16_t HUM_CMD_MANUFACTURER_ID = 0x3781;
const uint16_t HUM_MANUFACTURER_ID = 0x5959;

const unsigned long HUM_PERIOD_MS = 1000;   // datasheet: <= 1 measurement/s
const unsigned long HUM_CONVERT_MS = 20;    // wait after one-shot trigger
const unsigned long HUM_RETRY_MS = 2000;

// ==================================================
// MCP96L01 CHAMBER TEMPERATURE SENSORS (I2C)
// ==================================================

// 7-bit address 0b1100 A2 A1 A0 = 0x60-0x67, set by the ADDR pin
// (GND = 0x60, VDD = 0x67, resistor divider for the others; see datasheet).
// Change these to match how each board's ADDR pin is strapped.
const uint8_t TC_COUNT = 3;
const uint8_t TC_ADDR[TC_COUNT] = {0x60, 0x61, 0x62};  // Chamber Temp Sensor 1, 2, 3

// Register pointers (MCP960X/L0X/RL0X datasheet DS20005426)
const uint8_t MCP_REG_HOT = 0x00;       // TH, hot-junction temperature
const uint8_t MCP_REG_STATUS = 0x04;
const uint8_t MCP_REG_SENSOR_CFG = 0x05;
const uint8_t MCP_REG_DEVICE_CFG = 0x06;
const uint8_t MCP_REG_ID = 0x20;        // device ID, revision
const uint8_t MCP_ID_MCP9601 = 0x41;    // MCP9601 / MCP96L01 / MCP96RL01 (open + short detect)
const uint8_t MCP_ID_MCP9600 = 0x40;    // MCP9600 family: no short-circuit detection

// STATUS bits
const uint8_t MCP_ST_TH_UPDATE = 0x40;  // new TH conversion ready (write 0 to clear)
const uint8_t MCP_ST_SHORT = 0x20;      // short circuit (MCP9601/L01/RL01 only)
const uint8_t MCP_ST_OPEN = 0x10;       // open circuit / input range exceeded

// Thermocouple sensor configuration: type in bits 6-4, filter in bits 2-0
const uint8_t MCP_TYPE_K = 0x00;
const uint8_t TC_FILTER = 0;            // 0 = off, 1 = minimum ... 7 = maximum
// Device configuration:
//   bit 7    cold-junction resolution 0 = 0.0625 C (250 ms)
//   bits 6-5 ADC resolution 00 = 18-bit (320 ms), 01 = 16-bit (80 ms),
//            10 = 14-bit (20 ms), 11 = 12-bit (5 ms)
//   bits 1-0 mode 00 = normal (continuous conversion)
// 16-bit gives a new hot-junction value every 80 ms (~12.5 per s), faster than
// the 200 ms DATA stream and GUI log, at ~0.2 C resolution for K-type, well
// inside the MCP96L01's +/-4 C accuracy. 18-bit (320 ms) would be slower than
// the log rate and repeat values in the log.
const uint8_t TC_DEVICE_CFG = 0x20;     // CJ 0.0625 C, 16-bit ADC, normal mode
const unsigned long TC_CONVERSION_MS = 80;

const unsigned long TC_POLL_MS = 40;    // check for new conversions at 2x the rate
const unsigned long TC_STALE_MS = 1000; // fault if no new conversion this long
const unsigned long TC_RETRY_MS = 2000; // retry init if a converter is missing

const uint8_t TC_FAULT_OPEN = 1;
const uint8_t TC_FAULT_SHORT = 2;
const uint8_t TC_FAULT_NO_RESPONSE = 8;
const uint8_t TC_FAULT_STALE = 16;

// ==================================================
// PINS
// ==================================================

const uint8_t COOLANT_PUMP_PIN = 2;   // D2 - Relay controlling coolant pump
const uint8_t VACUUM_PUMP_PIN = 7;    // D7
const uint8_t HALF_BRIDGE_PIN = 8;    // D8
const uint8_t PWM_PIN = 9;            // D9 - Timer1 OC1A (Uno/Nano)

// ==================================================
// STATE
// ==================================================

const uint32_t MAX_GATE_FREQ = 40000; // Hz

float openingPercent = 0.0;
bool coolantState = false;
bool pumpState = false;
bool bridgeState = false;
uint32_t gateFrequency = 0;   // Hz, requested
float actualFrequency = 0.0;  // Hz, produced by Timer1

unsigned long streamPeriodMs = 200;
unsigned long lastStreamMs = 0;

unsigned long watchdogMs = 5000;
unsigned long lastCommandMs = 0;
bool watchdogTripped = false;

bool flowReady = false;        // sensor initialised and measuring
bool flowValid = false;        // last read succeeded
int16_t flowScale = 1;         // read from sensor at init
int16_t flowOffset = 0;
float flowSlm = 0.0;
float flowTempC = 0.0;
unsigned long lastFlowInitMs = 0;

bool humReady = false;         // sensor detected
bool humValid = false;         // last read succeeded
bool humPending = false;       // one-shot triggered, waiting for result
float humRh = 0.0;
float humTempC = 0.0;
unsigned long humTriggerMs = 0;
unsigned long lastHumMs = 0;

float tcTempC[TC_COUNT] = {0.0, 0.0, 0.0};
uint8_t tcFault[TC_COUNT] = {TC_FAULT_NO_RESPONSE, TC_FAULT_NO_RESPONSE,
                             TC_FAULT_NO_RESPONSE};   // 0 = reading valid
bool tcReady[TC_COUNT] = {false, false, false};       // detected and configured
uint8_t tcId[TC_COUNT] = {0, 0, 0};
unsigned long tcLastNewMs[TC_COUNT] = {0, 0, 0};      // time of last fresh conversion
unsigned int tcCount[TC_COUNT] = {0, 0, 0};           // conversions this second
unsigned int tcRate[TC_COUNT] = {0, 0, 0};            // conversions in the last second
unsigned long lastTcMs = 0;
unsigned long lastTcRateMs = 0;
unsigned long lastTcInitMs = 0;

// ==================================================
// TIMER1 GATE PWM (D9, 50% duty)
// ==================================================

const uint16_t PRESCALERS[] = {1, 8, 64, 256, 1024};
const uint8_t PRESCALER_BITS[] = {
  _BV(CS10),
  _BV(CS11),
  _BV(CS11) | _BV(CS10),
  _BV(CS12),
  _BV(CS12) | _BV(CS10)
};

void gateStop()
{
  TCCR1A = 0;
  TCCR1B = 0;
  digitalWrite(PWM_PIN, LOW);
  actualFrequency = 0.0;
}

void setGateFrequency(long hz)
{
  if (hz < 0 || hz > (long)MAX_GATE_FREQ)
  {
    Serial.println(F("ERROR: Frequency must be 0 to 40000 Hz."));
    return;
  }

  gateFrequency = (uint32_t)hz;

  if (gateFrequency == 0)
  {
    gateStop();
    Serial.println(F("Gate: OFF"));
    return;
  }

  // Smallest prescaler whose TOP fits in 16 bits
  for (uint8_t i = 0; i < 5; i++)
  {
    uint32_t top =
        (uint32_t)((F_CPU / (float)PRESCALERS[i] / gateFrequency) + 0.5) - 1;

    if (top <= 65535UL && top >= 1)
    {
      TCCR1B = 0;                         // stop timer while reconfiguring
      ICR1 = (uint16_t)top;
      OCR1A = (uint16_t)((top + 1) / 2);  // 50% duty
      if (TCNT1 > top) TCNT1 = 0;

      // Fast PWM mode 14 (TOP = ICR1), non-inverting on OC1A (D9)
      TCCR1A = _BV(COM1A1) | _BV(WGM11);
      TCCR1B = _BV(WGM13) | _BV(WGM12) | PRESCALER_BITS[i];

      actualFrequency = F_CPU / (float)PRESCALERS[i] / (top + 1);

      Serial.print(F("Gate frequency: "));
      Serial.print(actualFrequency, 1);
      Serial.println(F(" Hz"));
      return;
    }
  }

  gateStop();
  Serial.println(F("ERROR: Frequency too low."));
}

// ==================================================
// GP8302 / PROPORTIONAL VALVE
// ==================================================

bool setVoltage(float voltage)
{
  voltage = constrain(voltage, 0.0, MAX_VOLTAGE);

  float current_mA = (voltage / LOAD_RESISTOR) * 1000.0;
  uint16_t dacValue = (uint16_t)((current_mA / MAX_CURRENT) * 4095.0);

  uint8_t lowByte = (dacValue << 4) & 0xF0;
  uint8_t highByte = (dacValue >> 4) & 0xFF;

  Wire.beginTransmission(DAC_ADDR);
  Wire.write(CURRENT_REG);
  Wire.write(lowByte);
  Wire.write(highByte);

  uint8_t error = Wire.endTransmission();

  if (error != 0)
  {
    Serial.print(F("ERROR: DAC communication error "));
    Serial.println(error);
    return false;
  }

  return true;
}

void setValveOpening(float percentage)
{
  if (percentage < 0.0 || percentage > 100.0)
  {
    Serial.println(F("ERROR: Valve must be 0 to 100%."));
    return;
  }

  if (setVoltage(MAX_VOLTAGE * (percentage / 100.0)))
  {
    openingPercent = percentage;
    Serial.print(F("Valve: "));
    Serial.print(openingPercent, 1);
    Serial.println(F("%"));
  }
}

// ==================================================
// SFM4300-50-P FLOW SENSOR (I2C)
// ==================================================

// Sensirion CRC-8: polynomial 0x31, init 0xFF
uint8_t sensirionCrc(uint8_t msb, uint8_t lsb)
{
  uint8_t crc = 0xFF;
  uint8_t data[2] = {msb, lsb};
  for (uint8_t i = 0; i < 2; i++)
  {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
  }
  return crc;
}

bool i2cWriteCommand(uint8_t addr, uint16_t cmd)
{
  Wire.beginTransmission(addr);
  Wire.write((uint8_t)(cmd >> 8));
  Wire.write((uint8_t)(cmd & 0xFF));
  return Wire.endTransmission() == 0;
}

bool flowWriteCommandArg(uint16_t cmd, uint16_t arg)
{
  uint8_t msb = arg >> 8, lsb = arg & 0xFF;
  Wire.beginTransmission(FLOW_ADDR);
  Wire.write((uint8_t)(cmd >> 8));
  Wire.write((uint8_t)(cmd & 0xFF));
  Wire.write(msb);
  Wire.write(lsb);
  Wire.write(sensirionCrc(msb, lsb));
  return Wire.endTransmission() == 0;
}

// Reads `count` CRC-protected 16-bit words (Sensirion-style framing,
// shared by the SFM4300 and CHT832X)
bool i2cReadWords(uint8_t addr, uint16_t *words, uint8_t count)
{
  uint8_t len = count * 3;
  if (Wire.requestFrom(addr, len) != len) return false;

  for (uint8_t i = 0; i < count; i++)
  {
    uint8_t msb = Wire.read();
    uint8_t lsb = Wire.read();
    uint8_t crc = Wire.read();
    if (sensirionCrc(msb, lsb) != crc) return false;
    words[i] = ((uint16_t)msb << 8) | lsb;
  }
  return true;
}

bool flowInit()
{
  flowReady = false;
  flowValid = false;

  // Stop any measurement left running (e.g. after an Arduino reset)
  i2cWriteCommand(FLOW_ADDR, FLOW_CMD_STOP);
  delay(1);

  // Scale factor and offset for the selected gas: flow = (raw - offset) / scale
  uint16_t w[3];
  if (!flowWriteCommandArg(FLOW_CMD_READ_SCALE, FLOW_CMD_START)) return false;
  delay(1);
  if (!i2cReadWords(FLOW_ADDR, w, 3)) return false;

  flowScale = (int16_t)w[0];
  flowOffset = (int16_t)w[1];
  if (flowScale == 0) return false;

  if (!i2cWriteCommand(FLOW_ADDR, FLOW_CMD_START)) return false;
  delay(15);  // first measurement ready ~12 ms after start

  flowReady = true;
  Serial.print(F("SFM4300 detected at 0x2A (scale "));
  Serial.print(flowScale);
  Serial.print(F(", offset "));
  Serial.print(flowOffset);
  Serial.println(F(")."));
  return true;
}

void readFlow()
{
  if (!flowReady)
  {
    if (millis() - lastFlowInitMs >= FLOW_RETRY_MS)
    {
      lastFlowInitMs = millis();
      flowInit();
    }
    return;
  }

  // Flow, temperature, status word
  uint16_t w[3];
  if (!i2cReadWords(FLOW_ADDR, w, 3))
  {
    if (flowValid) Serial.println(F("ERROR: SFM4300 read failed."));
    flowValid = false;
    flowReady = false;            // re-initialise on next retry
    lastFlowInitMs = millis();
    return;
  }

  flowSlm = ((int16_t)w[0] - flowOffset) / (float)flowScale;
  flowTempC = (int16_t)w[1] / FLOW_TEMP_SCALE;
  flowValid = true;
}

// ==================================================
// CHT832X HUMIDITY SENSOR (I2C)
// ==================================================

bool humInit()
{
  humReady = false;
  humValid = false;
  humPending = false;

  i2cWriteCommand(HUM_ADDR, HUM_CMD_BREAK);
  delay(1);
  if (!i2cWriteCommand(HUM_ADDR, HUM_CMD_SOFT_RESET)) return false;
  delay(5);  // soft reset time <= 1 ms, power-up <= 3 ms

  uint16_t id;
  if (!i2cWriteCommand(HUM_ADDR, HUM_CMD_MANUFACTURER_ID)) return false;
  if (!i2cReadWords(HUM_ADDR, &id, 1)) return false;
  if (id != HUM_MANUFACTURER_ID)
  {
    Serial.print(F("ERROR: Unexpected device at humidity address, ID 0x"));
    Serial.println(id, HEX);
    return false;
  }

  humReady = true;
  Serial.print(F("CHT832X detected at 0x"));
  Serial.print(HUM_ADDR, HEX);
  Serial.println(F("."));
  return true;
}

void humFail()
{
  if (humValid) Serial.println(F("ERROR: CHT832X read failed."));
  humValid = false;
  humReady = false;
  humPending = false;
  lastHumMs = millis();
}

// Non-blocking: trigger a one-shot, collect it HUM_CONVERT_MS later
void serviceHumidity()
{
  unsigned long now = millis();

  if (!humReady)
  {
    if (now - lastHumMs >= HUM_RETRY_MS)
    {
      lastHumMs = now;
      humInit();
    }
    return;
  }

  if (humPending)
  {
    if (now - humTriggerMs < HUM_CONVERT_MS) return;
    humPending = false;

    uint16_t w[2];  // temperature, humidity
    if (!i2cReadWords(HUM_ADDR, w, 2)) { humFail(); return; }

    humTempC = -45.0 + 175.0 * (w[0] / 65535.0);
    humRh = 100.0 * (w[1] / 65535.0);
    humValid = true;
    return;
  }

  if (now - lastHumMs >= HUM_PERIOD_MS)
  {
    lastHumMs = now;
    if (!i2cWriteCommand(HUM_ADDR, HUM_CMD_ONESHOT)) { humFail(); return; }
    humTriggerMs = now;
    humPending = true;
  }
}

// ==================================================
// MCP96L01 THERMOCOUPLES (I2C)
// ==================================================

bool mcpWrite(uint8_t addr, uint8_t reg, uint8_t value)
{
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

// Sets the register pointer, then reads `count` bytes. The converter stretches
// SCL for >= 60 us before each read byte; the AVR TWI hardware waits for it.
bool mcpRead(uint8_t addr, uint8_t reg, uint8_t *buf, uint8_t count)
{
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(addr, count) != count) return false;
  for (uint8_t i = 0; i < count; i++) buf[i] = Wire.read();
  return true;
}

bool tcInit(uint8_t i)
{
  tcReady[i] = false;
  tcFault[i] = TC_FAULT_NO_RESPONSE;

  uint8_t id[2];
  if (!mcpRead(TC_ADDR[i], MCP_REG_ID, id, 2)) return false;
  tcId[i] = id[0];
  if (id[0] != MCP_ID_MCP9601 && id[0] != MCP_ID_MCP9600)
  {
    Serial.print(F("ERROR: Unexpected device at thermocouple address 0x"));
    Serial.print(TC_ADDR[i], HEX);
    Serial.print(F(", ID 0x"));
    Serial.println(id[0], HEX);
    return false;
  }

  uint8_t cfg = 0;
  if (!mcpWrite(TC_ADDR[i], MCP_REG_SENSOR_CFG, (uint8_t)((MCP_TYPE_K << 4) | (TC_FILTER & 0x07))) ||
      !mcpWrite(TC_ADDR[i], MCP_REG_DEVICE_CFG, TC_DEVICE_CFG) ||
      !mcpWrite(TC_ADDR[i], MCP_REG_STATUS, 0x00) ||
      !mcpRead(TC_ADDR[i], MCP_REG_DEVICE_CFG, &cfg, 1) || cfg != TC_DEVICE_CFG)
  {
    Serial.print(F("ERROR: Could not configure thermocouple converter at 0x"));
    Serial.println(TC_ADDR[i], HEX);
    return false;
  }

  Serial.print(F("Chamber Temp Sensor "));
  Serial.print(i + 1);
  Serial.print(id[0] == MCP_ID_MCP9601 ? F(": MCP9601/MCP96L01 at 0x") : F(": MCP9600 family at 0x"));
  Serial.print(TC_ADDR[i], HEX);
  Serial.print(F(", K-type, 16-bit, new value every "));
  Serial.print(TC_CONVERSION_MS);
  Serial.println(F(" ms."));
  if (id[0] == MCP_ID_MCP9600)
    Serial.println(F("WARNING: MCP9600 family has no short-circuit detection."));

  tcReady[i] = true;
  tcLastNewMs[i] = millis();
  tcFault[i] = TC_FAULT_STALE;   // until the first conversion arrives
  return true;
}

void tcFail(uint8_t i)
{
  tcReady[i] = false;
  tcFault[i] = TC_FAULT_NO_RESPONSE;
}

// Reads STATUS; when a new conversion is flagged, reads TH and clears the flag.
void pollThermocouple(uint8_t i)
{
  uint8_t st;
  if (!mcpRead(TC_ADDR[i], MCP_REG_STATUS, &st, 1)) { tcFail(i); return; }

  if (st & (MCP_ST_OPEN | MCP_ST_SHORT))
  {
    tcFault[i] = ((st & MCP_ST_OPEN) ? TC_FAULT_OPEN : 0) |
                 ((st & MCP_ST_SHORT) ? TC_FAULT_SHORT : 0);
    if (st & MCP_ST_TH_UPDATE) mcpWrite(TC_ADDR[i], MCP_REG_STATUS, 0x00);
    tcLastNewMs[i] = millis();   // converter is alive; the fault is the wiring
    return;
  }

  if (st & MCP_ST_TH_UPDATE)
  {
    uint8_t b[2];
    if (!mcpRead(TC_ADDR[i], MCP_REG_HOT, b, 2)) { tcFail(i); return; }
    if (!mcpWrite(TC_ADDR[i], MCP_REG_STATUS, 0x00)) { tcFail(i); return; }
    int16_t raw = (int16_t)(((uint16_t)b[0] << 8) | b[1]);   // two's complement
    tcTempC[i] = raw * 0.0625;
    tcFault[i] = 0;
    tcLastNewMs[i] = millis();
    tcCount[i]++;
  }
  else if (millis() - tcLastNewMs[i] > TC_STALE_MS)
  {
    tcFault[i] = TC_FAULT_STALE;
  }
}

void serviceThermocouples()
{
  unsigned long now = millis();

  if (now - lastTcInitMs >= TC_RETRY_MS)
  {
    lastTcInitMs = now;
    for (uint8_t i = 0; i < TC_COUNT; i++)
      if (!tcReady[i]) tcInit(i);
  }

  if (now - lastTcMs >= TC_POLL_MS)
  {
    lastTcMs = now;
    for (uint8_t i = 0; i < TC_COUNT; i++)
      if (tcReady[i]) pollThermocouple(i);
  }

  if (now - lastTcRateMs >= 1000)
  {
    lastTcRateMs = now;
    for (uint8_t i = 0; i < TC_COUNT; i++)
    {
      tcRate[i] = tcCount[i];
      tcCount[i] = 0;
    }
  }
}

void printTcInfo()
{
  for (uint8_t i = 0; i < TC_COUNT; i++)
  {
    uint8_t cfg[2] = {0, 0};
    bool ok = tcReady[i] && mcpRead(TC_ADDR[i], MCP_REG_SENSOR_CFG, cfg, 2);
    Serial.print(F("TCINFO "));
    Serial.print(i + 1);
    Serial.print(F(" ADDR=0x"));
    Serial.print(TC_ADDR[i], HEX);
    Serial.print(F(" READY="));
    Serial.print(tcReady[i] ? 1 : 0);
    Serial.print(F(" ID=0x"));
    Serial.print(tcId[i], HEX);
    if (ok)
    {
      Serial.print(F(" SENSORCFG=0x"));
      Serial.print(cfg[0], HEX);
      Serial.print(F(" DEVICECFG=0x"));
      Serial.print(cfg[1], HEX);
    }
    Serial.print(F(" PERSEC="));
    Serial.print(tcRate[i]);
    Serial.print(F(" EXPECTED="));
    Serial.println(1000.0 / TC_CONVERSION_MS, 1);
  }
}

// ==================================================
// DIGITAL OUTPUTS
// ==================================================

void setCoolantPump(bool state)
{
  // HIGH energises relay: COM1 -> NO1 supplies 12 V to the coolant pump.
  digitalWrite(COOLANT_PUMP_PIN, state ? HIGH : LOW);
  coolantState = state;
  Serial.print(F("Coolant pump: "));
  Serial.println(state ? "ON" : "OFF");
}

void setVacuumPump(bool state)
{
  digitalWrite(VACUUM_PUMP_PIN, state ? HIGH : LOW);
  pumpState = state;
  Serial.print(F("Vacuum pump: "));
  Serial.println(state ? "ON" : "OFF");
}

void setHalfBridge(bool state)
{
  digitalWrite(HALF_BRIDGE_PIN, state ? HIGH : LOW);
  bridgeState = state;
  Serial.print(F("Bridge: "));
  Serial.println(state ? "ON" : "OFF");
}

void allOff()
{
  setHalfBridge(false);   // power off before stopping the gate
  setGateFrequency(0);
  setVacuumPump(false);
  setValveOpening(0.0);
  setCoolantPump(false);
}

// ==================================================
// DATA STREAM
// ==================================================

void sendData()
{
  Serial.print(F("DATA MS="));
  Serial.print(millis());
  Serial.print(F(" COOLANT="));
  Serial.print(coolantState ? 1 : 0);
  Serial.print(F(" PUMP="));
  Serial.print(pumpState ? 1 : 0);
  Serial.print(F(" BRIDGE="));
  Serial.print(bridgeState ? 1 : 0);
  Serial.print(F(" VALVE="));
  Serial.print(openingPercent, 1);
  Serial.print(F(" FREQ="));
  Serial.print(gateFrequency);
  Serial.print(F(" AFREQ="));
  Serial.print(actualFrequency, 1);
  Serial.print(F(" FLOWOK="));
  Serial.print(flowValid ? 1 : 0);
  if (flowValid)
  {
    Serial.print(F(" FLOW="));
    Serial.print(flowSlm, 3);
    Serial.print(F(" FTEMP="));
    Serial.print(flowTempC, 2);
  }
  Serial.print(F(" HUMOK="));
  Serial.print(humValid ? 1 : 0);
  if (humValid)
  {
    Serial.print(F(" HUM="));
    Serial.print(humRh, 2);
    Serial.print(F(" HTEMP="));
    Serial.print(humTempC, 2);
  }
  for (uint8_t i = 0; i < TC_COUNT; i++)
  {
    Serial.print(F(" TC"));
    Serial.print(i + 1);
    if (tcFault[i]) Serial.print(F("OK=0 TC"));
    else Serial.print(F("OK=1 TC"));
    Serial.print(i + 1);
    if (tcFault[i])
    {
      Serial.print(F("F="));
      Serial.print(tcFault[i]);
    }
    else
    {
      Serial.print(F("="));
      Serial.print(tcTempC[i], 2);
    }
  }
  Serial.println();
}

// ==================================================
// COMMAND HANDLING
// ==================================================

bool isNumber(const String &s, bool allowDecimal)
{
  if (s.length() == 0) return false;

  bool dot = false;
  for (unsigned int i = 0; i < s.length(); i++)
  {
    char c = s.charAt(i);
    if (c == '.' && allowDecimal && !dot) dot = true;
    else if (c < '0' || c > '9') return false;
  }
  return true;
}

// Returns the argument after "<KEYWORD> ", or "" if the prefix doesn't match
String argAfter(const String &input, const char *keyword)
{
  String prefix = String(keyword) + " ";
  if (!input.startsWith(prefix)) return "";
  String arg = input.substring(prefix.length());
  arg.trim();
  return arg;
}

void handleCommand(String input)
{
  input.trim();
  input.toUpperCase();
  if (input.length() == 0) return;

  if (input == "PING") return;
  if (input == "STATUS") { readFlow(); sendData(); return; }
  if (input == "TCINFO") { printTcInfo(); return; }

  if (input == "COOLANT ON")   { setCoolantPump(true);    return; }
  if (input == "COOLANT OFF")  { setCoolantPump(false);   return; }
  if (input == "PUMP ON")      { setVacuumPump(true);     return; }
  if (input == "PUMP OFF")     { setVacuumPump(false);    return; }
  if (input == "BRIDGE ON")    { setHalfBridge(true);     return; }
  if (input == "BRIDGE OFF")   { setHalfBridge(false);    return; }
  if (input == "ALL OFF")      { allOff();                return; }

  String arg;

  if ((arg = argAfter(input, "FREQ")).length())
  {
    if (isNumber(arg, false)) setGateFrequency(arg.toInt());
    else Serial.println(F("ERROR: Usage FREQ 0-40000"));
    return;
  }

  if ((arg = argAfter(input, "STREAM")).length())
  {
    if (isNumber(arg, false)) streamPeriodMs = arg.toInt();
    else Serial.println(F("ERROR: Usage STREAM <ms>"));
    return;
  }

  if ((arg = argAfter(input, "WATCHDOG")).length())
  {
    if (isNumber(arg, false)) watchdogMs = arg.toInt() * 1000UL;
    else Serial.println(F("ERROR: Usage WATCHDOG <seconds>"));
    return;
  }

  if ((arg = argAfter(input, "VALVE")).length())
  {
    input = arg;
  }

  if (isNumber(input, true))
  {
    setValveOpening(input.toFloat());
    return;
  }

  Serial.println(F("ERROR: Invalid command."));
}

// ==================================================
// SETUP
// ==================================================

void setup()
{
  Serial.begin(115200);
  Serial.setTimeout(100);

  Wire.begin();
  Wire.setClock(100000);   // MCP96L01 maximum SCL is 100 kHz
#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(25000, true);   // recover if a device holds the bus
#endif

  pinMode(COOLANT_PUMP_PIN, OUTPUT);
  pinMode(VACUUM_PUMP_PIN, OUTPUT);
  pinMode(HALF_BRIDGE_PIN, OUTPUT);
  pinMode(PWM_PIN, OUTPUT);

  digitalWrite(COOLANT_PUMP_PIN, LOW);
  digitalWrite(VACUUM_PUMP_PIN, LOW);
  digitalWrite(HALF_BRIDGE_PIN, LOW);
  gateStop();

  delay(1000);

  Serial.println();
  Serial.println(F("Monroe Controller (thin firmware)"));

  Wire.beginTransmission(DAC_ADDR);
  if (Wire.endTransmission() != 0)
  {
    Serial.println(F("ERROR: GP8302 not detected."));
    while (true)
    {
      delay(1000);
    }
  }
  Serial.println(F("GP8302 detected at 0x58."));

  // Flow sensor is optional: keep running without it and retry in loop()
  lastFlowInitMs = millis();
  if (!flowInit())
    Serial.println(F("ERROR: SFM4300 not detected at 0x2A, will retry."));

  // Humidity sensor is optional too
  lastHumMs = millis();
  if (!humInit())
    Serial.println(F("ERROR: CHT832X not detected, will retry."));

  // Thermocouple converters are optional: missing ones report TCnF=8, retried every 2 s
  lastTcInitMs = millis();
  for (uint8_t i = 0; i < TC_COUNT; i++)
  {
    if (!tcInit(i))
    {
      Serial.print(F("ERROR: Chamber Temp Sensor "));
      Serial.print(i + 1);
      Serial.print(F(" (MCP96L01) not detected at 0x"));
      Serial.print(TC_ADDR[i], HEX);
      Serial.println(F(", will retry."));
    }
  }

  setValveOpening(0.0);
  setCoolantPump(false);

  lastCommandMs = millis();
  Serial.println(F("READY"));
}

// ==================================================
// MAIN LOOP
// ==================================================

void loop()
{
  if (Serial.available() > 0)
  {
    String line = Serial.readStringUntil('\n');
    lastCommandMs = millis();
    watchdogTripped = false;
    handleCommand(line);
  }

  // Safety: if the PC stops talking, shut everything off once
  if (watchdogMs > 0 && !watchdogTripped &&
      millis() - lastCommandMs >= watchdogMs)
  {
    watchdogTripped = true;
    if (bridgeState || pumpState || coolantState || gateFrequency || openingPercent > 0)
    {
      Serial.println(F("WATCHDOG: no commands from PC, ALL OFF"));
      allOff();
    }
  }

  serviceHumidity();
  serviceThermocouples();

  if (streamPeriodMs > 0 && millis() - lastStreamMs >= streamPeriodMs)
  {
    lastStreamMs = millis();
    readFlow();
    sendData();
  }
}
