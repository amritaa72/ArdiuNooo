/*
  Arduino UNO R4 Minima: joystick pattern + RFID/NFC card (RC522) two-factor lock
  with 3-strike lockout. No WiFi needed.

  Library needed: "MFRC522" (GithubCommunity)  -- no Keypad library any more.

  Password = a sequence of 4-8 joystick moves (U, D, L, R), e.g. Up Up Down Left.

  Joystick controls
    - Move stick: adds one move (return it to centre between moves)
    - Short press of the stick button: submit (enter)
    - Hold button 1 s: clear what you've entered
    - Hold button 3 s (at the password prompt): request a password change

  Flow
    First run: make a pattern, submit, repeat it to confirm, then scan your card.
    Normal   : pattern + submit, then scan card within 10 s -> LED on for 5 s.
    3 wrong tries (pattern or card, shared counter) -> LOCKED (saved in flash).

  Approval (no WiFi, so no email): open the Serial Monitor (115200 baud) and type
    approve
  to unlock after a lockout, or to approve a requested password change.
  NOTE: anyone with USB access to the board can do this, so it is for learning/testing.
*/

#include <SPI.h>
#include <EEPROM.h>
#include <MFRC522.h>

#define CLEAR_ALL 0     // 1 = wipe pattern, card, strikes and lock, then halt
#define SHOW_MOVES 1    // 1 = print each move letter (for testing). Set to 0 for real use!

// ---------- Pins ----------
#define SS_PIN  10
#define RST_PIN 9
#define LED_PIN A1
#define JOY_X   A2
#define JOY_Y   A3
#define JOY_SW  2

// Flip these if Up/Down or Left/Right come out reversed
#define INVERT_X 0
#define INVERT_Y 0

const int DEADZONE  = 150;   // how close to centre counts as "centred"
const int THRESHOLD = 300;   // how far you must push to count as a move
const unsigned long MOVE_DEBOUNCE = 40;

MFRC522 rfid(SS_PIN, RST_PIN);

// ---------- EEPROM layout ----------
const byte MAGIC = 0x42;
const int ADDR_MAGIC  = 0;
const int ADDR_PW     = 1;    // 9 bytes
const int ADDR_UIDLEN = 10;
const int ADDR_UID    = 11;   // up to 10 bytes
const int ADDR_FAILS  = 30;
const int ADDR_LOCKED = 31;

// ---------- Settings ----------
const byte MAX_PW = 8, MIN_PW = 4;
const byte MAX_STRIKES = 3;
const unsigned long CARD_TIMEOUT    = 10000;
const unsigned long LED_ON_TIME     = 5000;
const unsigned long CHANGE_TIMEOUT  = 15UL * 60UL * 1000UL;
const unsigned long CHANGE_COOLDOWN = 5UL * 60UL * 1000UL;

enum State { SET_PW, CONFIRM_PW, ENROLL_CARD, WAIT_PW, WAIT_CARD, UNLOCKED, LOCKED, CHANGE_PENDING };
State state;

char savedPw[MAX_PW + 1];
char newPw[MAX_PW + 1];
byte savedUid[10];
byte savedUidLen = 0;

char entry[MAX_PW + 1];
byte entryLen = 0;
bool wantChange = false;
bool firstSetup = false;
byte fails = 0;

unsigned long cardWaitStart = 0;
unsigned long changeStart = 0;
unsigned long lastChangeRequest = 0;

String serialLine = "";

// ---------- Storage ----------
void saveCreds() {
  EEPROM.write(ADDR_MAGIC, MAGIC);
  for (byte i = 0; i <= MAX_PW; i++) EEPROM.write(ADDR_PW + i, savedPw[i]);
  EEPROM.write(ADDR_UIDLEN, savedUidLen);
  for (byte i = 0; i < savedUidLen; i++) EEPROM.write(ADDR_UID + i, savedUid[i]);
}

void loadCreds() {
  for (byte i = 0; i <= MAX_PW; i++) savedPw[i] = EEPROM.read(ADDR_PW + i);
  savedPw[MAX_PW] = '\0';
  savedUidLen = EEPROM.read(ADDR_UIDLEN);
  if (savedUidLen > 10) savedUidLen = 10;
  for (byte i = 0; i < savedUidLen; i++) savedUid[i] = EEPROM.read(ADDR_UID + i);
}

void saveFails(byte f, bool locked) {
  EEPROM.write(ADDR_FAILS, f);
  EEPROM.write(ADDR_LOCKED, locked ? 1 : 0);
}

// ---------- Joystick ----------
// Returns 'U','D','L','R' for a move, '#' for short press, '*' for 1 s hold,
// 'A' for 3 s hold, or 0 if nothing happened.
char readJoystick() {
  static bool armed = true;          // true once the stick has returned to centre
  static char lastCand = 0;
  static unsigned long since = 0;
  static bool btnDown = false;
  static unsigned long btnStart = 0;

  // ----- button -----
  bool pressed = (digitalRead(JOY_SW) == LOW);
  if (pressed && !btnDown) { btnDown = true; btnStart = millis(); }
  if (!pressed && btnDown) {
    btnDown = false;
    unsigned long d = millis() - btnStart;
    if (d >= 3000) return 'A';
    if (d >= 1000) return '*';
    if (d >= 40)   return '#';
  }

  // ----- direction -----
  int x = analogRead(JOY_X);
  int y = analogRead(JOY_Y);
  if (INVERT_X) x = 1023 - x;
  if (INVERT_Y) y = 1023 - y;
  int dx = x - 512;
  int dy = y - 512;

  bool centred = (abs(dx) < DEADZONE && abs(dy) < DEADZONE);
  char cand = 0;
  if (abs(dx) >= THRESHOLD || abs(dy) >= THRESHOLD) {
    if (abs(dx) > abs(dy)) cand = (dx > 0) ? 'R' : 'L';
    else                   cand = (dy > 0) ? 'D' : 'U';
  }

  if (cand != lastCand) { lastCand = cand; since = millis(); }
  if (centred) armed = true;

  if (cand && armed && millis() - since >= MOVE_DEBOUNCE) {
    armed = false;       // must return to centre before the next move counts
    return cand;
  }
  return 0;
}

// ---------- Input handling ----------
// Collects moves. Returns true when the button is short-pressed; pattern is in `out`.
bool getEntry(char *out) {
  char k = readJoystick();
  if (!k) return false;

  if (k == 'A' && state == WAIT_PW) { wantChange = true; return false; }
  if (k == '#') {
    entry[entryLen] = '\0';
    strcpy(out, entry);
    entryLen = 0;
    return true;
  }
  if (k == '*') { entryLen = 0; Serial.println(F("(cleared)")); return false; }
  if (k == 'U' || k == 'D' || k == 'L' || k == 'R') {
    if (entryLen < MAX_PW) {
      entry[entryLen++] = k;
#if SHOW_MOVES
      Serial.print(k);
#else
      Serial.print('*');
#endif
    }
  }
  return false;
}

// ---------- Card ----------
bool readCard(byte *uid, byte &len) {
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return false;
  len = rfid.uid.size;
  for (byte i = 0; i < len; i++) uid[i] = rfid.uid.uidByte[i];
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return true;
}

bool uidMatches(const byte *uid, byte len) {
  if (len != savedUidLen) return false;
  for (byte i = 0; i < len; i++) if (uid[i] != savedUid[i]) return false;
  return true;
}

// ---------- Feedback / flow ----------
void blinkError() {
  for (byte i = 0; i < 3; i++) {
    digitalWrite(LED_PIN, HIGH); delay(80);
    digitalWrite(LED_PIN, LOW);  delay(80);
  }
}

void promptPassword() {
  entryLen = 0;
  state = WAIT_PW;
  Serial.println(F("\nMove the stick to enter your pattern, then press the button."));
  Serial.println(F("(hold button 1 s = clear, 3 s = request password change)"));
}

void enterLockdown() {
  state = LOCKED;
  entryLen = 0;
  saveFails(fails, true);
  Serial.println(F("\n*** LOCKED: too many wrong attempts. ***"));
  Serial.println(F("Type 'approve' here in the Serial Monitor to unlock."));
}

void registerFailure() {
  fails++;
  saveFails(fails, false);
  blinkError();
  if (fails >= MAX_STRIKES) {
    enterLockdown();
  } else {
    Serial.print(F("Strikes: ")); Serial.print(fails);
    Serial.print(F("/")); Serial.println(MAX_STRIKES);
    promptPassword();
  }
}

void requestPasswordChange() {
  if (lastChangeRequest != 0 && millis() - lastChangeRequest < CHANGE_COOLDOWN) {
    Serial.println(F("\nA change was requested recently. Try again later."));
    return;
  }
  lastChangeRequest = millis();
  changeStart = millis();
  state = CHANGE_PENDING;
  entryLen = 0;
  Serial.println(F("\nPassword change requested."));
  Serial.println(F("Type 'approve' in the Serial Monitor to allow it."));
}

// Owner approval via USB serial
void pollSerialApproval() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      serialLine.trim();
      serialLine.toLowerCase();
      if (serialLine == "approve") {
        if (state == LOCKED) {
          fails = 0;
          saveFails(0, false);
          digitalWrite(LED_PIN, LOW);
          Serial.println(F("Owner approved. Lock reset."));
          promptPassword();
        } else if (state == CHANGE_PENDING) {
          Serial.println(F("Owner approved. Make a NEW pattern, then press the button:"));
          entryLen = 0;
          state = SET_PW;
        } else {
          Serial.println(F("Nothing is waiting for approval."));
        }
      }
      serialLine = "";
    } else if (c != '\r' && serialLine.length() < 20) {
      serialLine += c;
    }
  }
}

// ---------- Arduino ----------
void setup() {
  Serial.begin(115200);
  while (!Serial && millis() < 3000) {}
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(JOY_SW, INPUT_PULLUP);
  SPI.begin();
  rfid.PCD_Init();

#if CLEAR_ALL
  for (int i = 0; i < 40; i++) EEPROM.write(i, 0);
  Serial.println(F("Everything cleared. Set CLEAR_ALL to 0 and re-upload."));
  while (true) {}
#endif

  if (EEPROM.read(ADDR_MAGIC) != MAGIC) {
    firstSetup = true;
    state = SET_PW;
    Serial.println(F("First-time setup. Make a pattern of 4-8 moves, then press the button:"));
    return;
  }

  loadCreds();
  fails = EEPROM.read(ADDR_FAILS);
  if (EEPROM.read(ADDR_LOCKED) == 1) {
    enterLockdown();
  } else {
    promptPassword();
  }
}

void loop() {
  pollSerialApproval();

  char text[MAX_PW + 1];
  byte uid[10];
  byte len;

  switch (state) {

    case SET_PW:
      if (getEntry(text)) {
        if (strlen(text) < MIN_PW) {
          Serial.println(F("\nToo short (min 4 moves). Try again:"));
        } else {
          strcpy(newPw, text);
          Serial.println(F("\nRepeat the pattern to confirm, then press the button:"));
          state = CONFIRM_PW;
        }
      }
      break;

    case CONFIRM_PW:
      if (getEntry(text)) {
        if (strcmp(text, newPw) == 0) {
          strcpy(savedPw, newPw);
          if (firstSetup) {
            Serial.println(F("\nPattern set. Now scan the card to enroll."));
            state = ENROLL_CARD;
          } else {
            saveCreds();
            Serial.println(F("\nPattern changed."));
            promptPassword();
          }
        } else {
          Serial.println(F("\nDidn't match. Make the pattern again, then press the button:"));
          state = SET_PW;
        }
      }
      break;

    case ENROLL_CARD:
      if (readCard(uid, len)) {
        savedUidLen = len;
        memcpy(savedUid, uid, len);
        saveCreds();
        firstSetup = false;
        Serial.println(F("Card enrolled. Setup complete!"));
        digitalWrite(LED_PIN, HIGH); delay(500); digitalWrite(LED_PIN, LOW);
        promptPassword();
      }
      break;

    case WAIT_PW:
      if (getEntry(text)) {
        if (strcmp(text, savedPw) == 0) {
          Serial.println(F("\nPattern OK. Scan your card (10 s)..."));
          cardWaitStart = millis();
          state = WAIT_CARD;
        } else {
          Serial.println(F("\nWrong pattern."));
          registerFailure();
        }
      } else if (wantChange) {
        wantChange = false;
        requestPasswordChange();
      }
      break;

    case WAIT_CARD:
      if (millis() - cardWaitStart > CARD_TIMEOUT) {
        Serial.println(F("Timed out."));
        promptPassword();
        break;
      }
      if (readCard(uid, len)) {
        if (uidMatches(uid, len)) {
          Serial.println(F("Access granted! LED stays on. Tap the card again to turn it off."));
          fails = 0;
          saveFails(0, false);
          digitalWrite(LED_PIN, HIGH);
          state = UNLOCKED;
        } else {
          Serial.println(F("Wrong card."));
          registerFailure();
        }
      }
      break;

    case UNLOCKED:
      readJoystick();                               // ignore the stick while unlocked
      if (readCard(uid, len)) {
        if (uidMatches(uid, len)) {
          digitalWrite(LED_PIN, LOW);
          Serial.println(F("Card tapped. LED off, locked again."));
          promptPassword();
        } else {
          Serial.println(F("Wrong card (ignored)."));
        }
      }
      break;

    case LOCKED:
      readJoystick();                               // ignore all input
      digitalWrite(LED_PIN, (millis() / 150) % 2);  // fast blink = locked
      break;

    case CHANGE_PENDING:
      readJoystick();                               // ignore input until approved
      if (millis() - changeStart > CHANGE_TIMEOUT) {
        Serial.println(F("\nChange request expired."));
        promptPassword();
      }
      break;
  }
}
