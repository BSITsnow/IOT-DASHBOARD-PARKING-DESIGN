#include <WiFi.h>                                 // ESP32 Wi-Fi library
#include <WiFiUdp.h>                              // UDP messages, used to find the backend
#include <WiFiManager.h>                          // creates the setup page for choosing a Wi-Fi network
#include <WiFiClientSecure.h>                     // needed to talk to https:// servers, in case you use a cloud backend later
#include <HTTPClient.h>                           // lets the ESP32 send HTTP requests
#include <Preferences.h>                          // saves small values in the ESP32's flash memory
#include <Wire.h>                                 // I2C communication library, used by the LCD
#include <hd44780.h>                              // LCD library
#include <hd44780ioClass/hd44780_I2Cexp.h>        // support for LCDs with an I2C backpack
#include <ESP32Servo.h>                           // servo library for the ESP32

const int NUM_SLOTS = 2;                          // number of parking slots, must equal the slot count in lot-layout.txt
const char* SLOT_NAMES[NUM_SLOTS] = {"P1", "P2"}; // slot names, same order and names as lot-layout.txt
const int IR_PINS[NUM_SLOTS] = {13, 14};          // OUT pin of each slot's IR sensor, index 0 is P1, index 1 is P2
const int OBSTACLE_LEVEL = LOW;                   // pin level when a sensor sees an object, change to HIGH if your modules are opposite
const int CONFIRM_COUNT = 10;                     // a slot change must appear this many readings in a row, 10 readings is about 0.2 seconds

const int GATE_SENSOR_A_PIN = 2;                 // gate sensor 1, on the outside of the gate
const int GATE_SENSOR_B_PIN = 4;                  // gate sensor 2, on the inside of the gate
const int SERVO_PIN = 5;                         // signal wire of the servo
const int RED_LED_PIN = 18;                       // red LED, on while the gate is closed or cannot open
const int GREEN_LED_PIN = 19;                     // green LED, on while the gate is open
const int BUZZER_PIN = 23;                        // active buzzer, beeps when the gate opens
const bool BUZZER_PASSIVE = true;                 // true = passive buzzer (needs a tone), false = active buzzer (plain on/off level)
const int BUZZER_FREQ = 2000;                     // tone pitch in Hz, only used for a passive buzzer
const int BUZZER_LEDC_CH = 8;                     // PWM channel for the tone on ESP32 core 2.x, kept away from the servo's channel 0
const int BUZZER_ON_LEVEL = HIGH;                 // active buzzer only: pin level that makes it sound, change to LOW if the module is active-low
const int GATE_CLOSED_ANGLE = 0;                  // servo angle when the gate is closed, change if your arm needs a different angle
const int GATE_OPEN_ANGLE = 90;                   // servo angle when the gate is open
const int SERVO_STEP_DEG = 3;                     // the arm moves this many degrees per step
const unsigned long SERVO_STEP_MS = 20;           // time between steps, 3 degrees per 20 ms means about 0.6 seconds for a full swing
const int GATE_DEBOUNCE = 3;                      // a gate sensor change must appear this many readings in a row, about 60 ms
const unsigned long MIN_OPEN_MS = 1500;           // keep the gate open at least this long, so it cannot flicker
const unsigned long CLOSE_DELAY_MS = 1500;        // close only after both sensors have been clear for this long
const unsigned long STUCK_AFTER_MS = 8000;        // a sensor busy longer than this counts as a parked car, and no longer keeps the gate open
const int BEEPS_ON_OPEN = 2;                      // number of beeps when the gate opens
const int BEEPS_ON_CLOSE = 1;                     // number of beeps when the gate starts closing
const int BEEPS_ON_FULL = 3;                      // number of beeps when a car arrives and the parking is full
const unsigned long BEEP_ON_MS = 300;             // length of one beep
const unsigned long BEEP_OFF_MS = 300;            // pause between beeps

const bool DEBUG_VIEW = true;                     // true = readable view in the Serial Monitor, false = "S:1,0" lines over USB
const unsigned long SUMMARY_EVERY_MS = 5000;      // how often the status table prints, in milliseconds
const unsigned long SEND_EVERY_MS = 1000;         // how often a frame is sent, the backend treats frames older than 3 s as lost
const unsigned long WIFI_RETRY_MS = 10000;        // wait between reconnect attempts when the Wi-Fi drops
const unsigned long RESET_HOLD_MS = 5000;         // hold the BOOT button this long to forget the saved Wi-Fi
const int BOOT_BUTTON_PIN = 0;                    // the BOOT button on the board is wired to GPIO 0

const bool AUTO_DISCOVER = true;                  // true = find the backend on the local network by itself, set false for a cloud URL
const int DISCOVERY_PORT = 4210;                  // UDP port the backend listens on, must match DiscoveryResponder.java
const int DISCOVERY_REPLY_PORT = 4211;            // UDP port the ESP32 listens on for the backend's answer
const int FAILS_BEFORE_DISCOVERY = 3;             // after this many failed sends in a row, search again
const unsigned long DISCOVERY_COOLDOWN_MS = 10000;   // wait at least this long between searches

const char* PORTAL_NAME = "Parking-Setup";        // name of the Wi-Fi network the ESP32 creates for setup
const char* PORTAL_PASS = "parking123";           // password for that setup network, at least 8 characters
const char* DEFAULT_URL = "http://192.168.1.50:8080/api/frame";   // fallback address, only used if discovery finds nothing

int state[NUM_SLOTS] = {0, 0};                    // confirmed status per slot, 1 = occupied, 0 = free
int counter[NUM_SLOTS] = {0, 0};                  // counts consecutive readings that disagree with the confirmed status
unsigned long lastSummary = 0;                    // time of the last status table
unsigned long lastWifiTry = 0;                    // time of the last reconnect attempt
unsigned long lastDiscovery = 0;                  // time of the last backend search
unsigned long bootHeldSince = 0;                  // when the BOOT button was first seen pressed, 0 = not pressed
int lastHttpCode = 0;                             // last HTTP result, so we only print when it changes
int failCount = 0;                                // failed sends in a row
volatile bool sendNow = false;                    // set to true to make the network task send immediately after a slot change
String serverUrl = DEFAULT_URL;                   // the backend address currently in use

hd44780_I2Cexp lcd;                               // the LCD object, its I2C address is found automatically
bool lcdOk = false;                               // true if the LCD was found at startup
String lastLine1 = "";                            // text currently shown on LCD row 1, used to avoid redrawing
String lastLine2 = "";                            // text currently shown on LCD row 2

Servo gateServo;                                  // the servo object
bool gateOpen = false;                            // true while the gate is commanded open, false when closed or closing
int gateAngle = GATE_CLOSED_ANGLE;                // the angle the servo is at now
int servoTarget = GATE_CLOSED_ANGLE;              // the angle the servo is moving towards
unsigned long lastServoStep = 0;                  // time of the last servo step
unsigned long gateOpenedAt = 0;                   // when the gate was last commanded open
unsigned long lastFreshBusy = 0;                  // last time a gate sensor was busy with a car that is not parked
bool gateSeen[2] = {false, false};                // debounced gate sensor states, index 0 is A (outside), index 1 is B (inside)
int gateChange[2] = {0, 0};                       // counts readings that disagree with the debounced state
unsigned long busySince[2] = {0, 0};              // when each gate sensor became busy, 0 = clear
bool latched[2] = {false, false};                 // a sensor busy when the gate closed must clear before it can open the gate again
bool deniedBeeped = false;                        // true once the "parking full" beeps played for the car now waiting at sensor A

int beepsLeft = 0;                                // beeps still to play
bool buzzerOn = false;                            // true while the buzzer is sounding
unsigned long beepToggleAt = 0;                   // when to switch the buzzer on or off next

int countOccupied() {                             // counts how many slots are occupied
  int n = 0;                                      // start at zero
  for (int i = 0; i < NUM_SLOTS; i++) {           // go through every slot
    if (state[i]) n++;                            // add one for each occupied slot
  }
  return n;                                       // give the count back
}

String pad16(String s) {                          // makes a text exactly 16 characters, so old characters get overwritten
  while (s.length() < 16) s += ' ';               // add spaces until it is 16 long
  return s.substring(0, 16);                      // cut it off at 16 in case it was longer
}

void lcdMessage(String a, String b) {             // shows a two-line message, used during startup and Wi-Fi setup
  if (!lcdOk) return;                             // no LCD, nothing to do
  lcd.setCursor(0, 0);                            // go to column 0, row 1
  lcd.print(pad16(a));                            // print the first line
  lcd.setCursor(0, 1);                            // go to column 0, row 2
  lcd.print(pad16(b));                            // print the second line
  lastLine1 = "";                                 // force the normal display to redraw later
  lastLine2 = "";                                 // same for row 2
}

void updateLcd() {                                // shows the slot status and gate state, only redraws when the text changes
  if (!lcdOk) return;                             // no LCD, nothing to do
  String line1 = "";                              // row 1 text, e.g. "P1:FREE P2:USED"
  for (int i = 0; i < NUM_SLOTS; i++) {           // go through every slot
    if (i > 0) line1 += " ";                      // a space between slots
    line1 += String(SLOT_NAMES[i]) + ":" + (state[i] ? "USED" : "FREE");   // slot name and its status
  }
  int freeCount = NUM_SLOTS - countOccupied();    // free slots
  String line2;                                   // row 2 text
  if (freeCount == 0) {                           // no free slots
    line2 = "PARKING FULL!";                      // tell drivers it is full
  } else {
    line2 = "Free:" + String(freeCount) + "/" + String(NUM_SLOTS) + " G:" + (gateOpen ? "OPEN" : "SHUT");   // e.g. "Free:1/2 G:SHUT"
  }
  line1 = pad16(line1);                           // make both rows 16 characters
  line2 = pad16(line2);
  if (line1 != lastLine1) {                       // row 1 changed
    lcd.setCursor(0, 0);                          // go to row 1
    lcd.print(line1);                             // draw it
    lastLine1 = line1;                            // remember it
  }
  if (line2 != lastLine2) {                       // row 2 changed
    lcd.setCursor(0, 1);                          // go to row 2
    lcd.print(line2);                             // draw it
    lastLine2 = line2;                            // remember it
  }
}

bool sensorSees(int pin) {                        // true if the IR sensor on this pin sees an object
  return digitalRead(pin) == OBSTACLE_LEVEL;      // compare the pin level with the "object seen" level
}

void setGateLeds(bool open) {                     // green while the gate is open, red when it is closed or cannot open
  digitalWrite(RED_LED_PIN, open ? LOW : HIGH);   // red on only when the gate is not open
  digitalWrite(GREEN_LED_PIN, open ? HIGH : LOW); // green on only when the gate is open
}

void buzzerWrite(bool on) {                       // switches the buzzer on or off
  if (BUZZER_PASSIVE) {                           // a passive buzzer needs a tone, not just a level
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcWriteTone(BUZZER_PIN, on ? BUZZER_FREQ : 0);        // ESP32 core 3.x: the tone is set per pin, 0 = silent
#else
    ledcWriteTone(BUZZER_LEDC_CH, on ? BUZZER_FREQ : 0);    // ESP32 core 2.x: the tone is set per channel, 0 = silent
#endif
  } else {                                        // an active buzzer has its own oscillator
    digitalWrite(BUZZER_PIN, on ? BUZZER_ON_LEVEL : !BUZZER_ON_LEVEL);   // sound level when on, the opposite level when off
  }
  buzzerOn = on;                                  // remember the state
}

void buzzerBegin() {                              // prepares the buzzer pin, called once in setup()
  pinMode(BUZZER_PIN, OUTPUT);                    // the buzzer is an output
  if (BUZZER_PASSIVE) {                           // a passive buzzer gets its own PWM channel
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach(BUZZER_PIN, BUZZER_FREQ, 8);       // ESP32 core 3.x: attach the pin, 8-bit resolution
#else
    ledcSetup(BUZZER_LEDC_CH, BUZZER_FREQ, 8);    // ESP32 core 2.x: set up the channel
    ledcAttachPin(BUZZER_PIN, BUZZER_LEDC_CH);    // and attach the pin to it
#endif
  }
  buzzerWrite(false);                             // start silent
}

void startBeeps(int count) {                      // starts a series of beeps without waiting for them to finish
  beepsLeft = count;                              // how many beeps to play
  buzzerWrite(true);                              // the first beep starts now
  beepToggleAt = millis() + BEEP_ON_MS;           // switch it off after one beep length
}

void updateBuzzer() {                             // runs on every pass of loop() and times the beeps
  if (beepsLeft == 0 && !buzzerOn) return;        // nothing is beeping
  if (millis() < beepToggleAt) return;            // not time to switch yet
  if (buzzerOn) {                                 // a beep just ended
    buzzerWrite(false);                           // silence
    beepsLeft--;                                  // one beep less to play
    if (beepsLeft < 0) beepsLeft = 0;             // never go negative
    beepToggleAt = millis() + BEEP_OFF_MS;        // wait before the next beep
  } else if (beepsLeft > 0) {                     // the pause ended and more beeps are left
    buzzerWrite(true);                            // start the next beep
    beepToggleAt = millis() + BEEP_ON_MS;         // switch it off after one beep length
  }
}

void updateServo() {                              // moves the arm one small step towards its target, without blocking
  if (gateAngle == servoTarget) return;           // already there
  unsigned long now = millis();                   // current time
  if (now - lastServoStep < SERVO_STEP_MS) return;   // not time for the next step yet
  lastServoStep = now;                            // remember this step
  int diff = servoTarget - gateAngle;             // how far we still have to go
  if (abs(diff) <= SERVO_STEP_DEG) {              // close enough for one last step
    gateAngle = servoTarget;                      // land exactly on the target
  } else {
    gateAngle += (diff > 0) ? SERVO_STEP_DEG : -SERVO_STEP_DEG;   // one step up or down
  }
  gateServo.write(gateAngle);                     // tell the servo to go to this angle
}

void openGate(bool entering, bool leaving) {      // commands the gate open, the arguments say who asked
  unsigned long now = millis();                   // current time
  gateOpen = true;                                // the gate is commanded open
  gateOpenedAt = now;                             // remember when
  lastFreshBusy = now;                            // count the car that triggered the opening as fresh
  for (int i = 0; i < 2; i++) {                   // for both gate sensors
    if (gateSeen[i]) busySince[i] = now;          // a car that waited gets a new timer, so it is not treated as parked
  }
  servoTarget = GATE_OPEN_ANGLE;                  // the arm moves up, the movement happens in updateServo()
  setGateLeds(true);                              // green on, red off
  startBeeps(BEEPS_ON_OPEN);                      // beep to warn people the gate is moving
  if (DEBUG_VIEW) {                               // report it
    if (entering && leaving) Serial.println("[GATE] OPEN, cars entering and leaving");   // both directions at once
    else if (entering) Serial.println("[GATE] OPEN, car entering");                      // car coming in
    else Serial.println("[GATE] OPEN, car leaving");                                     // car going out
  }
}

void closeGate() {                                // commands the gate closed
  gateOpen = false;                               // the gate is commanded closed, a new car can still reverse it
  for (int i = 0; i < 2; i++) {                   // for both gate sensors
    latched[i] = gateSeen[i];                     // a sensor still busy now must clear before it can open the gate again
  }
  servoTarget = GATE_CLOSED_ANGLE;                // the arm moves down, the movement happens in updateServo()
  setGateLeds(false);                             // red on, green off, as a warning before the arm comes down
  startBeeps(BEEPS_ON_CLOSE);                     // beep to warn people the gate is about to come down
  if (DEBUG_VIEW) Serial.println("[GATE] CLOSING");   // report it
}

void readGateSensors() {                          // reads both gate sensors with a small debounce
  const int pins[2] = {GATE_SENSOR_A_PIN, GATE_SENSOR_B_PIN};   // the two sensor pins
  unsigned long now = millis();                   // current time
  for (int i = 0; i < 2; i++) {                   // for each sensor
    bool raw = sensorSees(pins[i]);               // what the sensor reads right now
    if (raw == gateSeen[i]) {                     // same as the accepted state
      gateChange[i] = 0;                          // nothing is changing
    } else if (++gateChange[i] >= GATE_DEBOUNCE) {   // a different reading, seen long enough in a row
      gateSeen[i] = raw;                          // accept the change
      gateChange[i] = 0;                          // reset the counter
      busySince[i] = raw ? now : 0;               // remember when it became busy, 0 when it clears
      if (DEBUG_VIEW) {                           // report every gate sensor change
        Serial.print("[GATE SENSOR] ");           // tag
        Serial.print(i == 0 ? "A (outside)" : "B (inside)");   // which sensor
        Serial.println(raw ? " BUSY" : " clear"); // what it changed to
      }
    }
  }
}

void updateGate() {                               // the gate logic, called on every pass of loop()
  readGateSensors();                              // update the debounced sensor states
  unsigned long now = millis();                   // current time
  bool seesA = gateSeen[0];                       // a car at the outside sensor
  bool seesB = gateSeen[1];                       // a car at the inside sensor

  bool freshBusy = false;                         // true if a sensor is busy with a car that is not parked
  for (int i = 0; i < 2; i++) {                   // for both sensors
    if (!gateSeen[i]) {                           // the sensor is clear
      latched[i] = false;                         // release it, it may open the gate again
    } else if (now - busySince[i] < STUCK_AFTER_MS) {   // busy, but not for too long
      freshBusy = true;                           // a car is passing, or just arrived
    }
  }
  if (freshBusy) lastFreshBusy = now;             // remember the last moment the gate area was in use

  if (!seesA) deniedBeeped = false;               // the outside car left, so the next one gets a new warning

  if (!gateOpen) {                                // the gate is closed, or closing
    bool lotFull = countOccupied() >= NUM_SLOTS;  // no free slot left
    bool wantEntry = seesA && !latched[0] && !lotFull;   // a car outside, and there is a free slot
    bool wantLeave = seesB && !latched[1];        // a car inside, leaving is always allowed

    if (seesA && !latched[0] && lotFull && !deniedBeeped) {   // a car arrived but there is no room
      deniedBeeped = true;                        // only warn once per car
      startBeeps(BEEPS_ON_FULL);                  // beep to tell the driver the parking is full
      if (DEBUG_VIEW) Serial.println("[GATE] Car refused, parking is full");   // report it
    }

    if (wantEntry || wantLeave) {                 // someone should pass
      openGate(wantEntry, wantLeave);             // open, or reverse the arm if it was closing
    }
    return;                                       // nothing more to do while closed
  }

  if (now - gateOpenedAt >= MIN_OPEN_MS && now - lastFreshBusy >= CLOSE_DELAY_MS) {   // open long enough, and the area has been quiet
    closeGate();                                  // close the gate
  }
}

void saveServerUrl() {                            // stores the current backend address in flash memory
  Preferences prefs;                              // access to the saved values
  prefs.begin("parking", false);                  // open the storage area named "parking", false = read and write
  prefs.putString("server", serverUrl);           // save the address
  prefs.end();                                    // close the storage area
}

bool discoverBackend() {                          // shouts on the network and waits for the backend to answer
  WiFiUDP udp;                                    // a UDP socket
  udp.begin(DISCOVERY_REPLY_PORT);                // listen on port 4211 so the backend can reply to us

  IPAddress ip = WiFi.localIP();                  // the ESP32's own address on this network
  IPAddress mask = WiFi.subnetMask();             // the network's subnet mask
  IPAddress broadcast((uint8_t)(ip[0] | ~mask[0]), (uint8_t)(ip[1] | ~mask[1]),
                      (uint8_t)(ip[2] | ~mask[2]), (uint8_t)(ip[3] | ~mask[3]));   // the broadcast address, reaches every device here

  for (int attempt = 0; attempt < 3; attempt++) { // try up to 3 times
    udp.beginPacket(broadcast, DISCOVERY_PORT);   // start a message to everyone on the network, port 4210
    udp.print("PARKING_DISCOVER");                // the message text the backend is waiting for
    udp.endPacket();                              // send it

    unsigned long start = millis();               // remember when we started waiting
    while (millis() - start < 1000) {             // wait up to 1 second for an answer
      if (udp.parsePacket() > 0) {                // a reply arrived
        char buf[64];                             // space for the reply text
        int len = udp.read(buf, sizeof(buf) - 1); // read the reply into the buffer
        if (len > 0) {                            // the reply is not empty
          buf[len] = 0;                           // end the text properly
          String reply = String(buf);             // convert to a String for easy handling
          if (reply.startsWith("PARKING_BACKEND:")) {   // it is our backend answering
            int port = reply.substring(reply.indexOf(':') + 1).toInt();   // the number after the colon is the web port
            serverUrl = "http://" + udp.remoteIP().toString() + ":" + String(port) + "/api/frame";   // sender's address + port + endpoint
            udp.stop();                           // close the UDP socket
            saveServerUrl();                      // remember it for the next power-on
            return true;                          // found it
          }
        }
      }
      delay(20);                                  // short pause between checks
    }
  }
  udp.stop();                                     // close the UDP socket
  return false;                                   // nobody answered
}

String buildFrame() {                             // builds the text the backend expects, e.g. "S:1,0"
  String frame = "S:";                            // every frame starts with the prefix
  for (int i = 0; i < NUM_SLOTS; i++) {           // add every slot's status
    if (i > 0) frame += ",";                      // comma between values, but not before the first
    frame += String(state[i]);                    // append 1 or 0
  }
  return frame;                                   // give the finished text back
}

void printSummary() {                             // prints the status table
  Serial.println();                               // blank line before the table
  Serial.println("===== PARKING STATUS =====");   // table header
  for (int i = 0; i < NUM_SLOTS; i++) {           // one row per slot
    Serial.print(SLOT_NAMES[i]);                  // slot name, e.g. P1
    Serial.print(" : ");                          // separator
    Serial.print(state[i] ? "OCCUPIED" : "FREE    ");   // confirmed status
    Serial.print("  (raw pin: ");                 // label for the unfiltered reading
    Serial.print(digitalRead(IR_PINS[i]));        // 0 or 1 straight from the sensor
    Serial.println(")");                          // close the bracket and end the line
  }
  Serial.print("Available: ");                    // free slots summary
  Serial.print(NUM_SLOTS - countOccupied());      // total slots minus occupied slots
  Serial.print(" / ");                            // separator
  Serial.println(NUM_SLOTS);                      // total number of slots
  Serial.print("Gate: ");                         // gate status line
  Serial.println(gateOpen ? "OPEN" : "CLOSED");   // commanded gate state
  Serial.print("Gate sensors: A=");               // raw gate sensor readings, useful for tuning
  Serial.print(digitalRead(GATE_SENSOR_A_PIN));   // sensor 1 raw level
  Serial.print(" B=");                            // separator
  Serial.println(digitalRead(GATE_SENSOR_B_PIN)); // sensor 2 raw level
  Serial.print("Wi-Fi: ");                        // Wi-Fi status line
  if (WiFi.status() == WL_CONNECTED) {            // connected to a network
    Serial.print(WiFi.SSID());                    // name of the network
    Serial.print(", ESP32 IP ");                  // label
    Serial.println(WiFi.localIP());               // the ESP32's own address
  } else {
    Serial.println("NOT connected");              // offline
  }
  Serial.print("Backend: ");                      // backend address line
  Serial.println(serverUrl);                      // where frames are being sent
  Serial.println("==========================");   // table footer
  Serial.println();                               // blank line after the table
}

int sendFrame(const String& frame) {              // posts one frame to the backend, returns the HTTP result
  if (WiFi.status() != WL_CONNECTED) return 0;    // no Wi-Fi, nothing to send, 0 means "not attempted"
  HTTPClient http;                                // create a web client
  WiFiClientSecure secureClient;                  // client used only for https:// addresses
  if (serverUrl.startsWith("https")) {            // a cloud backend with https
    secureClient.setInsecure();                   // encrypt but skip certificate checking, fine for a prototype
    http.begin(secureClient, serverUrl);          // connect using the secure client
  } else {                                        // a plain http:// address such as your laptop
    http.begin(serverUrl);                        // connect normally
  }
  http.setTimeout(2000);                          // give up waiting for a reply after 2 seconds
  http.addHeader("Content-Type", "text/plain");   // the backend expects plain text
  int code = http.POST(frame);                    // send the frame, 200 on success or a negative number on failure
  http.end();                                     // close the connection and free memory
  if (DEBUG_VIEW && code != lastHttpCode) {       // only print when the result changes, to avoid flooding
    Serial.print("[SEND] HTTP result: ");         // label
    Serial.println(code);                         // 200 = OK, negative = could not connect, 400 = bad frame
  }
  lastHttpCode = code;                            // remember this result for next time
  return code;                                    // give the result back to the caller
}

void networkTask(void* param) {                   // runs forever in its own task, so slow network calls never freeze the gate
  for (;;) {                                      // loop forever
    if (DEBUG_VIEW) {                             // readable mode
      if (millis() - lastSummary >= SUMMARY_EVERY_MS) {   // enough time passed since the last table
        lastSummary = millis();                   // remember when this table printed
        printSummary();                           // print the table
      }
    } else {                                      // USB dashboard mode
      Serial.println(buildFrame());               // print "S:1,0" for SerialDataSource to read
    }

    if (WiFi.status() != WL_CONNECTED) {          // offline
      if (millis() - lastWifiTry >= WIFI_RETRY_MS) {   // time to retry
        lastWifiTry = millis();                   // remember this attempt
        WiFi.reconnect();                         // try to rejoin the saved network
      }
      vTaskDelay(pdMS_TO_TICKS(500));             // wait half a second
      continue;                                   // start the loop again
    }

    int code = sendFrame(buildFrame());           // build "S:1,0" and post it
    if (code < 0) failCount++;                    // a negative result means we could not reach the backend
    else if (code > 0) failCount = 0;             // any real reply means the backend is reachable

    if (AUTO_DISCOVER && failCount >= FAILS_BEFORE_DISCOVERY &&   // the backend seems to have moved
        millis() - lastDiscovery >= DISCOVERY_COOLDOWN_MS) {      // and we have not searched too recently
      lastDiscovery = millis();                   // remember this search
      if (DEBUG_VIEW) Serial.println("[DISCOVERY] Backend not reachable, searching again...");   // progress message
      if (discoverBackend()) {                    // found it again, maybe at a new address
        failCount = 0;                            // start fresh
        if (DEBUG_VIEW) {                         // report the new address
          Serial.print("[DISCOVERY] Found backend: ");   // label
          Serial.println(serverUrl);              // the new address
        }
      }
    }

    unsigned long waitStart = millis();           // wait for the next send, but wake up early on a slot change
    while (millis() - waitStart < SEND_EVERY_MS && !sendNow) {   // until the time is up or a slot changed
      vTaskDelay(pdMS_TO_TICKS(50));              // check every 50 ms
    }
    sendNow = false;                              // clear the flag
  }
}

void checkResetButton() {                         // holding BOOT for 5 seconds forgets the saved Wi-Fi
  if (digitalRead(BOOT_BUTTON_PIN) == LOW) {      // the button is pressed, it pulls the pin LOW
    if (bootHeldSince == 0) {                     // first moment it was seen pressed
      bootHeldSince = millis();                   // remember the time
    } else if (millis() - bootHeldSince >= RESET_HOLD_MS) {   // held long enough
      Serial.println("[RESET] Forgetting Wi-Fi, restarting into setup mode");   // tell the user
      lcdMessage("Resetting Wi-Fi", "Restarting...");   // tell the LCD too
      WiFiManager wm;                             // create a manager object
      wm.resetSettings();                         // erase the saved Wi-Fi name and password
      delay(500);                                 // let the message show
      ESP.restart();                              // reboot, the setup network will appear
    }
  } else {
    bootHeldSince = 0;                            // button released, start counting again next time
  }
}

void setup() {
  Serial.begin(9600);                             // start serial at 9600 baud, matches the dashboard's default for USB mode
  for (int i = 0; i < NUM_SLOTS; i++) {           // repeat for every slot
    pinMode(IR_PINS[i], INPUT);                   // the sensor sends a signal to the ESP32, so the pin is an input
  }
  pinMode(GATE_SENSOR_A_PIN, INPUT);              // gate sensor 1 is an input
  pinMode(GATE_SENSOR_B_PIN, INPUT);              // gate sensor 2 is an input
  pinMode(RED_LED_PIN, OUTPUT);                   // the red LED is an output
  pinMode(GREEN_LED_PIN, OUTPUT);                 // the green LED is an output
  setGateLeds(false);                             // start with red on, the gate is closed
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);         // the BOOT button as an input, pressed means LOW

  lcdOk = (lcd.begin(16, 2) == 0);                // start the LCD, 0 means it was found
  if (!lcdOk) Serial.println("LCD not found, check SDA on D21, SCL on D22, and power");   // warn but keep running
  lcdMessage("Smart Parking", "Starting...");     // first message on the LCD

  ESP32PWM::allocateTimer(0);                     // reserve a hardware timer for the servo signal
  gateServo.setPeriodHertz(50);                   // standard servo signal speed, 50 pulses per second
  gateServo.attach(SERVO_PIN, 500, 2400);         // connect to the servo pin, pulse range 0.5 to 2.4 milliseconds
  gateServo.write(GATE_CLOSED_ANGLE);             // start with the gate closed
  gateAngle = GATE_CLOSED_ANGLE;                  // the arm is at the closed angle
  servoTarget = GATE_CLOSED_ANGLE;                // and it wants to stay there

  buzzerBegin();                                  // set up the buzzer after the servo, so they do not fight over PWM channels
  Serial.println("[BOOT] Buzzer self-test");      // if you hear a beep right after reset, the buzzer works
  buzzerWrite(true);                              // buzzer on
  delay(300);                                     // for 0.3 seconds
  buzzerWrite(false);                             // buzzer off

  Preferences prefs;                              // access to the saved values
  prefs.begin("parking", false);                  // open the storage area named "parking"
  serverUrl = prefs.getString("server", DEFAULT_URL);   // load the last known backend address, or the fallback
  prefs.end();                                    // close the storage area

  WiFi.mode(WIFI_STA);                            // act as a Wi-Fi client, not an access point
  WiFiManager wm;                                 // create the setup page manager
  WiFiManagerParameter serverParam("server", "Backend URL (optional)", serverUrl.c_str(), 95);   // extra text box, can stay as it is
  wm.addParameter(&serverParam);                  // add the text box to the page
  wm.setConfigPortalTimeout(180);                 // close the setup network after 3 minutes with no input
  wm.setAPCallback([](WiFiManager* m) {           // runs only when the setup network opens
    lcdMessage("Join WiFi:", "Parking-Setup");    // tell the user on the LCD what to connect to
  });

  lcdMessage("Connecting WiFi", "Please wait...");   // LCD message while connecting
  Serial.println("Connecting to Wi-Fi, if it cannot join, join the network 'Parking-Setup' with your phone");   // hint
  bool ok = wm.autoConnect(PORTAL_NAME, PORTAL_PASS);   // join the saved Wi-Fi, or open the setup network if that fails
  if (!ok) {                                      // nobody finished setup in time
    Serial.println("Wi-Fi setup timed out, restarting");   // tell the user
    delay(1000);                                  // let the message print
    ESP.restart();                                // reboot and try again
  }

  String entered = String(serverParam.getValue());   // read what is in the backend text box
  entered.trim();                                 // remove accidental spaces
  if (entered.length() > 0 && entered != serverUrl) {   // a new address was typed in
    serverUrl = entered;                          // use it
    saveServerUrl();                              // save it so it survives power-off
  }

  if (DEBUG_VIEW) {                               // report the connection
    Serial.print("Connected to ");                // label
    Serial.println(WiFi.SSID());                  // network name
    Serial.print("ESP32 IP: ");                   // label
    Serial.println(WiFi.localIP());               // the ESP32's own address
  }

  if (AUTO_DISCOVER) {                            // look for the backend on this network
    lcdMessage("Finding backend", "Please wait...");   // LCD message while searching
    if (DEBUG_VIEW) Serial.println("Searching for the backend on this network...");   // progress message
    bool found = discoverBackend();               // shout and wait for an answer
    lastDiscovery = millis();                     // remember when we searched
    if (DEBUG_VIEW) {                             // report the result
      if (found) {                                // the backend answered
        Serial.print("[DISCOVERY] Found backend: ");   // label
        Serial.println(serverUrl);                // the address we will use
      } else {                                    // no answer
        Serial.print("[DISCOVERY] No answer, using saved address: ");   // label
        Serial.println(serverUrl);                // the fallback address
      }
    }
  }
  if (DEBUG_VIEW) printSummary();                 // show the table once at startup
  updateLcd();                                    // switch the LCD to the normal parking display

  xTaskCreatePinnedToCore(networkTask, "network", 10240, NULL, 1, NULL, 0);   // start sending frames in the background
  Serial.println("[SETUP] Done, gate logic is now running");   // loop() only starts after this line
}

void loop() {
  checkResetButton();                                             // watch for the 5-second BOOT hold

  for (int i = 0; i < NUM_SLOTS; i++) {                           // check each slot one by one
    int reading = sensorSees(IR_PINS[i]) ? 1 : 0;                 // 1 if the sensor sees an object, else 0

    if (reading != state[i]) {                                    // the new reading disagrees with the confirmed status
      counter[i]++;                                               // count one more disagreement
      if (counter[i] >= CONFIRM_COUNT) {                          // seen enough times in a row, so trust it
        state[i] = reading;                                       // update the confirmed status
        counter[i] = 0;                                           // reset the counter
        sendNow = true;                                           // tell the network task to send right away
        if (DEBUG_VIEW) {                                         // announce the change immediately
          Serial.print("[CHANGE] ");                              // tag so changes are easy to spot
          Serial.print(SLOT_NAMES[i]);                            // which slot changed
          Serial.println(reading ? " is now OCCUPIED" : " is now FREE");   // what it changed to
        }
      }
    } else {
      counter[i] = 0;                                             // reading agrees again, so it was noise, reset
    }
  }

  updateGate();                                                   // decide whether the gate should be open or closed
  updateServo();                                                  // move the arm one small step towards its target
  updateBuzzer();                                                 // time the beeps without blocking
  updateLcd();                                                    // refresh the LCD if anything changed
  delay(20);                                                      // short pause, so everything is checked about 50 times a second
}