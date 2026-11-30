#include <Arduino.h>
#include <Servo.h>
#include <Adafruit_NeoPixel.h>

struct Button;

// ==================================================
// CONFIGURAZIONE PIN (Waveshare RP2040 Zero)
// ==================================================

#define SERVO_DOOR_PIN    14
#define SERVO_CHAR_PIN    15
#define LED_PIN           13
#define VIBRO_PIN         12
#define LATCH_PIN         26
#define SWITCH_PIN        29
#define POWER_BUTTON_PIN   9

#define LED_COUNT          8

// Log seriale del latch: 1 = attivo, 0 = silenzioso
#define DEBUG_LATCH        0

// Spegnimento automatico dopo 1 minuto senza toccare lo switch
#define IDLE_TIMEOUT_MS    60000UL

// Attesa che i servo raggiungano la posizione Home prima di togliere tensione
#define SHUTDOWN_SETTLE_MS 2000UL

// Dopo questo numero di tentativi falliti, forza la sequenza canonica
#define MAX_RETRIES 3

// Probabilita' che un'attivazione generi un mashup casuale di azioni (0-100).
// Le personalita' classiche restano disponibili come camei.
#define MASHUP_CHANCE 50

// Quante azioni vengono mescolate in ogni mashup
#define MASHUP_MIN_ACTIONS 2
#define MASHUP_MAX_ACTIONS 4

// Frame riservati: margine abbondante per l'azione piu' lunga + i 6 frame
// di addFinalPress(). Cosi' la pressione finale non viene mai troncata.
#define RESERVED_FRAMES 20

// ==================================================
// CONFIGURAZIONE SERVO
// ==================================================

// SPORTELLO
#define DOOR_CLOSED   500
#define DOOR_SLIT     700
#define DOOR_AJAR     850
#define DOOR_OPEN    1400

// PERSONAGGIO
#define CHAR_HOME     500
#define CHAR_PEEK     900
#define CHAR_NEAR    1300
#define CHAR_ALMOST  1450  // sfiora l'interruttore senza premerlo
#define CHAR_PRESS   1550
#define CHAR_SLAM    1650

// ==================================================
// LIVELLO DI RABBIA
// ==================================================

#define MAX_ANGER_LEVEL 4

uint8_t angerLevel = 0;
uint8_t currentAngerLevel = 0;

// ==================================================
// LATCH DI ALIMENTAZIONE
// ==================================================

static bool latchShouldBeHigh = false;

void setLatch(bool state, const char* reason = nullptr) {

  // pinMode() forza il pin su SIO (GPIO digitale): necessario perche'
  // una lettura ADC puo' averlo riconfigurato.
  pinMode(LATCH_PIN, OUTPUT);
  digitalWrite(LATCH_PIN, state ? HIGH : LOW);

  latchShouldBeHigh = state;
  delayMicroseconds(10);

#if DEBUG_LATCH
  if (reason != nullptr) {
    Serial.print("[LATCH] ");
    Serial.print(reason);
    Serial.print(" | COMANDO: ");
    Serial.print(state ? "HIGH" : "LOW");
    Serial.print(" | LETTURA: ");
    Serial.println(digitalRead(LATCH_PIN) ? "HIGH" : "LOW");
  }
#endif
}

void monitorLatch() {

  static int lastReading = -1;
  static unsigned long lastCheck = 0;

  int reading = digitalRead(LATCH_PIN);

#if DEBUG_LATCH
  if (reading != lastReading) {
    Serial.print("[LATCH] VARIAZIONE RILEVATA: ");
    Serial.println(reading ? "HIGH" : "LOW");
  }
#endif
  lastReading = reading;

  // Rete di sicurezza: se il pin viene riconfigurato (ADC), la
  // lettura digitale torna LOW e ripristiniamo l'uscita.
  if (latchShouldBeHigh && reading == LOW && (millis() - lastCheck >= 200)) {
    lastCheck = millis();
    setLatch(HIGH, "RIPRISTINO AUTOMATICO");
  }
}

// ==================================================
// OGGETTI
// ==================================================

Servo servoDoor;
Servo servoCharacter;

Adafruit_NeoPixel leds(
  LED_COUNT,
  LED_PIN,
  NEO_GRB + NEO_KHZ800
);

// Posizioni correnti
int doorPosition = DOOR_CLOSED;
int charPosition = CHAR_HOME;

// ==================================================
// PULSANTI CON ANTIRIMBALZO
// ==================================================

struct Button {
  uint8_t pin;
  bool stableState;
  bool lastReading;
  unsigned long lastChange;
};

Button activationButton = {
  SWITCH_PIN, LOW, LOW, 0
};

Button shutdownButton = {
  POWER_BUTTON_PIN, LOW, LOW, 0
};

const unsigned long DEBOUNCE_TIME = 35;

void initButton(Button &b) {

  b.lastReading = digitalRead(b.pin);
  b.stableState = LOW;
  b.lastChange = millis();
}

bool buttonPressed(Button &b) {

  bool reading = digitalRead(b.pin);
  unsigned long now = millis();

  if (reading != b.lastReading) {
    b.lastReading = reading;
    b.lastChange = now;
  }

  if (now - b.lastChange >= DEBOUNCE_TIME) {

    if (reading != b.stableState) {

      b.stableState = reading;

      if (b.stableState == HIGH) {
        return true;
      }
    }
  }

  return false;
}

// ==================================================
// ILLUMINAZIONE
// ==================================================

void setLights(uint8_t r, uint8_t g, uint8_t b) {

  uint32_t color = leds.Color(r, g, b);

  leds.fill(color);
  leds.show();
}

unsigned long lastIdleUpdate = 0;
uint8_t idlePhase = 0;

// "Respiro" della macchina in attesa: il colore calda col livello di rabbia.
void updateIdleLights() {

  if (millis() - lastIdleUpdate < 90) return;
  lastIdleUpdate = millis();

  idlePhase = (idlePhase + 1) % 32;
  uint8_t level = (idlePhase < 16) ? idlePhase : (31 - idlePhase);
  uint8_t glow = 1 + level;

  switch (angerLevel) {
    case 0: setLights(0, 0, glow);       break;  // blu
    case 1: setLights(0, glow, glow);    break;  // ciano
    case 2: setLights(glow, glow / 3, 0); break;  // ambra
    case 3: setLights(glow, glow / 5, 0); break;  // arancio
    default: setLights(glow, 0, 0);      break;  // rosso
  }
}

void homeServos() {

  servoDoor.writeMicroseconds(DOOR_CLOSED);
  servoCharacter.writeMicroseconds(CHAR_HOME);

  doorPosition = DOOR_CLOSED;
  charPosition = CHAR_HOME;
}

// ==================================================
// STATI GENERALI
// ==================================================

bool machineActive = false;
bool waitingRetry = false;
bool shutdownRequested = false;
bool idleShutdown = false;

unsigned long retryTime = 0;
unsigned long lastActivityTime = 0;
uint8_t retryCount = 0;

// Attivazione arrivata mentre girava un'altra animazione:
// viene eseguita appena la macchina torna idle (se lo switch è ancora ON).
bool activationPending = false;

// Rete di sicurezza: switch ON + nessuna animazione per >1s => recupero.
bool switchOnWatch = false;
unsigned long switchOnSince = 0;

// Attestazione prima dello spegnimento: home comandata una sola volta per
// ogni richiesta di shutdown, poi si attende SHUTDOWN_SETTLE_MS.
bool shutdownHomeCommanded = false;
unsigned long shutdownHomeAt = 0;

// Scenette autonome mentre la macchina e' ferma e lo switch e' OFF.
// Usano lo stesso motore dei frame, ma non passano da finishSequence():
// non toccano lo switch, non resettano il timeout e non avviano i retry.
bool idleSceneActive = false;
unsigned long nextIdleSceneAt = 0;

// Ultima scenetta scelta, per non ripeterla due volte di fila.
int lastIdleScene = -1;

// ==================================================
// STRUTTURA ANIMAZIONI
// ==================================================

#define MAX_FRAMES 120

struct Frame {

  int door;
  int character;

  unsigned long duration;

  uint8_t red;
  uint8_t green;
  uint8_t blue;

  bool vibration;
};

Frame frames[MAX_FRAMES];

int frameCount = 0;
int frameIndex = 0;

bool frameActive = false;

int startDoor;
int startCharacter;

unsigned long frameStart;
unsigned long lastServoUpdate;

int targetDoor;
int targetCharacter;

// 0 = normale, 1 = porta prima (apertura), 2 = braccio prima (chiusura)
uint8_t leadMode = 0;
unsigned long phase1Ms = 0;
unsigned long phase2Ms = 0;

// ==================================================
// COSTRUZIONE SEQUENZE
// ==================================================

void clearFrames() {

  frameCount = 0;
  frameIndex = 0;
  frameActive = false;

  leadMode = 0;
  phase1Ms = 0;
  phase2Ms = 0;
}

void addPose(
  int door,
  int character,
  unsigned long duration,
  uint8_t r,
  uint8_t g,
  uint8_t b,
  bool vibration = false
) {

  if (frameCount >= MAX_FRAMES) return;

  if (duration == 0) duration = 1;

  Frame &f = frames[frameCount++];

  f.door = door;
  f.character = character;
  f.duration = duration;

  f.red = r;
  f.green = g;
  f.blue = b;

  f.vibration = vibration;
}

// Lampi di luce ripetuti sulla stessa posa
void addBlink(
  int door,
  int character,
  uint8_t r,
  uint8_t g,
  uint8_t b,
  int times,
  unsigned long onMs,
  unsigned long offMs,
  bool vibration = false
) {

  for (int i = 0; i < times; i++) {
    addPose(door, character, onMs, r, g, b, vibration);
    addPose(door, character, offMs, 0, 0, 0, false);
  }
}

void addStare(unsigned long duration, uint8_t r, uint8_t g, uint8_t b) {
  addPose(DOOR_OPEN, CHAR_NEAR, duration, r, g, b, false);
}

void addSlam() {
  addPose(DOOR_CLOSED, CHAR_HOME, 120, 60, 0, 0, true);
  addPose(DOOR_OPEN, CHAR_HOME, 120, 20, 0, 0, true);
}

// Si avvicina, sfiora l'interruttore e scappa via
void addFakePress() {
  addPose(DOOR_OPEN, CHAR_ALMOST, 220, 0, 20, 30, true);
  addPose(DOOR_OPEN, CHAR_HOME, 180, 0, 5, 10);
}

// Avvicinamento lentissimo, a piccoli passi
void addCreep(
  int door,
  int from,
  int to,
  unsigned long totalMs,
  uint8_t r,
  uint8_t g,
  uint8_t b
) {

  const int steps = 5;
  unsigned long stepMs = totalMs / steps;
  if (stepMs == 0) stepMs = 1;

  for (int i = 1; i <= steps; i++) {
    int pos = from + ((to - from) * i) / steps;
    addPose(door, pos, stepMs, r, g, b, false);
  }
}

// Pausa esplicita in posizione
void addWait(
  int door,
  int character,
  unsigned long ms,
  uint8_t r = 0,
  uint8_t g = 0,
  uint8_t b = 0
) {
  addPose(door, character, ms, r, g, b, false);
}

// Scatto secco
void addSnap(
  int door,
  int character,
  uint8_t r,
  uint8_t g,
  uint8_t b,
  bool vibration = true
) {
  addPose(door, character, 70, r, g, b, vibration);
}

void addSnapBurst(int times) {
  for (int i = 0; i < times; i++) {
    addSnap(
      DOOR_OPEN,
      (i % 2 == 0) ? CHAR_NEAR : CHAR_HOME,
      45, 0, 0
    );
  }
}

// Finta lenta: striscia, sfiora, indugia, scappa
void addSlowFake() {
  addCreep(DOOR_SLIT, CHAR_HOME, CHAR_PEEK, 1300, 0, 8, 14);
  addCreep(DOOR_OPEN, CHAR_PEEK, CHAR_ALMOST, 1200, 0, 14, 22);
  addWait(DOOR_OPEN, CHAR_ALMOST, 700, 0, 18, 26);
  addPose(DOOR_OPEN, CHAR_HOME, 400, 0, 4, 8);
}

// ==================================================
// SEQUENZA BASE: SPEGNIMENTO INTERRUTTORE
// ==================================================

void addFinalPress() {

  addPose(DOOR_OPEN, CHAR_HOME, 350, 0, 8, 20);
  addPose(DOOR_OPEN, CHAR_NEAR, 400, 0, 16, 32);

  addPose(DOOR_OPEN, CHAR_PRESS, 260, 35, 0, 0, true);
  addPose(DOOR_OPEN, CHAR_PRESS, 220, 45, 0, 0, true);

  addPose(DOOR_OPEN, CHAR_HOME, 320, 10, 20, 10);
  addPose(DOOR_CLOSED, CHAR_HOME, 420, 2, 1, 0);
}

// ==================================================
// PERSONALITA' 1: OBBEDIENTE
// ==================================================

void personalityObedient() {

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1200, 0, 10, 20);
  addWait(DOOR_OPEN, CHAR_NEAR, 500, 0, 14, 26);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 2: INDECISA
// ==================================================

void personalityIndecisive() {

  addPose(DOOR_OPEN, CHAR_HOME, 350, 0, 10, 20);
  addSlowFake();
  addWait(DOOR_OPEN, CHAR_HOME, 700, 0, 6, 12);
  addSnap(DOOR_OPEN, CHAR_ALMOST, 0, 18, 30);
  addWait(DOOR_OPEN, CHAR_ALMOST, 400, 0, 18, 30);
  addPose(DOOR_OPEN, CHAR_NEAR, 600, 0, 15, 30);

  addPose(DOOR_CLOSED, CHAR_HOME, 450, 2, 1, 0);
  addWait(DOOR_CLOSED, CHAR_HOME, random(700, 1200), 2, 1, 0);

  addFinalPress();
}

// ==================================================
// PERSONALITA' 3: PROVOCATRICE
// ==================================================

void personalityProvocateur() {

  addPose(DOOR_OPEN, CHAR_HOME, 500, 12, 0, 14);
  addSlowFake();
  addStare(1200, 22, 0, 10);
  addSnap(DOOR_OPEN, CHAR_ALMOST, 30, 0, 20);
  addWait(DOOR_OPEN, CHAR_ALMOST, 450, 10, 0, 10);
  addFakePress();
  addPose(DOOR_OPEN, CHAR_HOME, 300, 0, 0, 12);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 4: CODARDA
// ==================================================

void personalityCoward() {

  addPose(DOOR_OPEN, CHAR_HOME, 250, 0, 8, 16);

  for (int i = 0; i < 2; i++) {
    addCreep(DOOR_SLIT, CHAR_HOME, CHAR_ALMOST, 900, 0, 18, 22);
    addWait(DOOR_CLOSED, CHAR_HOME, random(800, 1200), 0, 0, 0);
  }

  addWait(DOOR_CLOSED, CHAR_HOME, random(1200, 2000), 2, 1, 0);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 5: SBORONA
// ==================================================

void personalityShowoff() {

  addPose(DOOR_OPEN, CHAR_HOME, 300, 0, 0, 24);
  addBlink(DOOR_OPEN, CHAR_NEAR, 30, 30, 30, 3, 120, 100);
  addSnapBurst(4);
  addWait(DOOR_OPEN, CHAR_HOME, 800, 0, 10, 30);
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 900, 0, 25, 40);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 6: RIBELLE
// ==================================================

void personalityRebel() {

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 900, 0, 10, 20);
  addStare(1500, 28, 0, 0);
  addSnap(DOOR_CLOSED, CHAR_HOME, 60, 0, 0);
  addWait(DOOR_CLOSED, CHAR_HOME, 500, 2, 1, 0);
  addSnap(DOOR_OPEN, CHAR_NEAR, 25, 0, 0);
  addSlam();
  addFinalPress();
}

// ==================================================
// PERSONALITA' 7: VENDETTA
// ==================================================

void personalityRevenge() {

  addSnap(DOOR_OPEN, CHAR_NEAR, 35, 0, 0);
  addSnap(DOOR_OPEN, CHAR_ALMOST, 50, 0, 0);
  addWait(DOOR_OPEN, CHAR_ALMOST, 250, 60, 0, 0);
  addSnap(DOOR_OPEN, CHAR_PRESS, 60, 0, 0);
  addPose(DOOR_OPEN, CHAR_PRESS, 200, 70, 0, 0, true);
  addSnap(DOOR_OPEN, CHAR_HOME, 12, 0, 0, false);
  addPose(DOOR_CLOSED, CHAR_HOME, 220, 2, 1, 0);
}

// ==================================================
// PERSONALITA' 8: PIGRA
// ==================================================

void personalityLazy() {

  addWait(DOOR_CLOSED, CHAR_HOME, 3000, 2, 1, 0);
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 2400, 0, 5, 12);
  addWait(DOOR_OPEN, CHAR_NEAR, 1800, 0, 8, 14);
  addWait(DOOR_OPEN, CHAR_HOME, 1200, 0, 4, 8);
  addPose(DOOR_OPEN, CHAR_PRESS, 900, 5, 5, 5, true);
  addWait(DOOR_OPEN, CHAR_HOME, 900, 0, 3, 6);
  addPose(DOOR_CLOSED, CHAR_HOME, 900, 2, 1, 0);
}

// ==================================================
// PERSONALITA' 9: SCHERZETTO
// ==================================================

void personalityPrank() {

  addPose(DOOR_OPEN, CHAR_HOME, 400, 0, 10, 20);
  addSlowFake();
  addStare(900, 20, 0, 0);

  addPose(DOOR_CLOSED, CHAR_HOME, 500, 2, 1, 0);
  addWait(DOOR_CLOSED, CHAR_HOME, random(1200, 1800), 2, 1, 0);

  addSnapBurst(3);
  addBlink(DOOR_OPEN, CHAR_HOME, 40, 0, 40, 2, 120, 120);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 10: PANICO
// ==================================================

void personalityPanic() {

  addPose(DOOR_OPEN, CHAR_HOME, 220, 12, 0, 22);

  int loops = random(3, 5);
  for (int i = 0; i < loops; i++) {
    addSnap(DOOR_OPEN, CHAR_NEAR, 30 + i * 5, 0, 25);
    addWait(DOOR_OPEN, CHAR_NEAR, 180, 20, 0, 20);
    addSnap(DOOR_OPEN, CHAR_HOME, 10, 0, 25);
    addWait(DOOR_OPEN, CHAR_HOME, 200, 5, 0, 15);
  }

  addFinalPress();
}

// ==================================================
// PERSONALITA' 11: ISTERICA
// ==================================================

void personalityHysterical() {

  addSnapBurst(5);
  addWait(DOOR_OPEN, CHAR_HOME, 300, 25, 0, 0);

  int bursts = random(3, 6);
  for (int i = 0; i < bursts; i++) {
    addSnap(DOOR_OPEN, CHAR_NEAR, 35, 0, 0);
    addWait(DOOR_OPEN, CHAR_NEAR, random(150, 260), 20, 0, 0);
    addSnap(DOOR_OPEN, CHAR_HOME, 15, 0, 0);
    addWait(DOOR_OPEN, CHAR_HOME, random(120, 220), 8, 0, 0);

    if (random(100) < 40) {
      addSnap(DOOR_OPEN, CHAR_ALMOST, 50, 0, 0);
      addWait(DOOR_OPEN, CHAR_ALMOST, 160, 30, 0, 0);
    }
  }

  // Sembra calma per un bel po'...
  addWait(DOOR_OPEN, CHAR_HOME, random(900, 1500), 3, 0, 0);
  addStare(random(600, 1000), 5, 0, 0);

  // ...e riparte con uno scatto
  addSnap(DOOR_OPEN, CHAR_PRESS, 50, 0, 0);
  addPose(DOOR_OPEN, CHAR_PRESS, 220, 45, 0, 0, true);
  addSnap(DOOR_OPEN, CHAR_HOME, 20, 0, 0);
  addPose(DOOR_CLOSED, CHAR_HOME, 300, 2, 1, 0);
}

// ==================================================
// PERSONALITA' 12: STRATEGA
// ==================================================

void personalityStrategist() {

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1400, 15, 0, 0);
  addStare(1200, 20, 0, 0);

  // Finta ritirata: lascia credere che sia finita
  addSlowFake();
  addWait(DOOR_CLOSED, CHAR_HOME, random(900, 1800), 2, 1, 0);

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1200, 25, 0, 0);

  if (random(100) < 50) {
    addSnap(DOOR_OPEN, CHAR_HOME, 15, 0, 0, false);
    // Sfiora l'interruttore: il press vero e' solo addFinalPress().
    addPose(DOOR_OPEN, CHAR_ALMOST, 220, 45, 0, 0, true);
    addWait(DOOR_OPEN, CHAR_HOME, 400, 15, 0, 0);
  } else {
    addStare(random(700, 1200), 30, 0, 0);
    addSnap(DOOR_OPEN, CHAR_HOME, 15, 0, 0, false);
  }

  addFinalPress();
}

// ==================================================
// PERSONALITA' 13: OSSESSIVA
// ==================================================

void personalityObsessive() {

  addSnapBurst(3);

  int attempts = random(3, 5);
  for (int i = 0; i < attempts; i++) {
    addCreep(DOOR_OPEN, CHAR_HOME, CHAR_ALMOST, 900, 35, 0, 0);
    addWait(DOOR_OPEN, CHAR_ALMOST, random(200, 350), 45, 0, 0);
    addSnap(DOOR_OPEN, CHAR_NEAR, 30, 0, 0);

    if (random(100) < 45) {
      addWait(DOOR_OPEN, CHAR_HOME, random(300, 500), 10, 0, 0);
      addSnap(DOOR_OPEN, CHAR_ALMOST, 40, 0, 0);
    }
  }

  addWait(DOOR_OPEN, CHAR_HOME, 500, 15, 0, 0);
  addFinalPress();
}

// ==================================================
// PERSONALITA' 14: CONFUSA E AGGRESSIVA
// ==================================================

void personalityConfused() {

  int changes = random(3, 5);

  for (int i = 0; i < changes; i++) {

    if (random(100) < 50) {
      addSnap(DOOR_OPEN, CHAR_NEAR, 30, 0, 0);
      addWait(DOOR_OPEN, CHAR_NEAR, random(250, 450), 18, 0, 0);
      addSnap(DOOR_OPEN, CHAR_HOME, 10, 0, 0);
    } else {
      addWait(DOOR_CLOSED, CHAR_HOME, random(350, 650), 2, 1, 0);
      addCreep(DOOR_OPEN, CHAR_HOME, CHAR_ALMOST, 800, 40, 0, 0);
    }
  }

  addWait(DOOR_OPEN, CHAR_NEAR, random(800, 1200), 35, 0, 0);
  addSnap(DOOR_OPEN, CHAR_HOME, 15, 0, 0, false);

  addFinalPress();
}

// ==================================================
// PERSONALITA' 15: ESAURITA
// ==================================================

void personalityExhausted() {

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1500, 8, 0, 0);
  addWait(DOOR_OPEN, CHAR_NEAR, 1400, 12, 0, 0);
  addCreep(DOOR_OPEN, CHAR_NEAR, CHAR_HOME, 1200, 5, 0, 0);

  // Si addormenta davvero
  addWait(DOOR_CLOSED, CHAR_HOME, random(1800, 3000), 2, 1, 0);

  // Scatto improvviso: ci prova ma sfiora soltanto (non deve esserci
  // una seconda pressione vera, altrimenti lo switch torna HIGH).
  addPose(DOOR_OPEN, CHAR_ALMOST, 180, 50, 0, 0, true);
  addPose(DOOR_OPEN, CHAR_HOME, 220, 20, 0, 0, true);

  if (random(100) < 60) {
    addPose(DOOR_CLOSED, CHAR_HOME, random(300, 600), 2, 1, 0);
  }

  addFinalPress();
}

// ==================================================
// PERSONALITA' 16: FUORI CONTROLLO
// ==================================================

void personalityUncontrolled() {

  int style = random(4);

  addSnapBurst(4);

  int actionCount = random(2, 4);
  for (int i = 0; i < actionCount; i++) {

    switch (random(5)) {

      case 0:  // finta ritirata lenta
        addCreep(DOOR_OPEN, CHAR_HOME, CHAR_ALMOST, 1000, 35, 0, 0);
        addSnap(DOOR_OPEN, CHAR_HOME, 20, 0, 0);
        break;

      case 1:  // attacco diretto (sfiora, il press vero e' finale)
        addSnap(DOOR_OPEN, CHAR_ALMOST, 50, 0, 0);
        addWait(DOOR_OPEN, CHAR_ALMOST, 250, 30, 0, 0);
        addSnap(DOOR_OPEN, CHAR_HOME, 25, 0, 0, false);
        break;

      case 2:  // finta calma, lunga
        addWait(DOOR_CLOSED, CHAR_HOME, random(600, 1200), 2, 1, 0);
        addSnap(DOOR_OPEN, CHAR_NEAR, 40, 0, 0);
        break;

      case 3:  // scatti ripetuti
        addSnapBurst(5);
        break;

      default:  // fissare immobile
        addStare(random(500, 900), 35, 0, 0);
        break;
    }
  }

  if (style == 0 || random(100) < 45) {
    addFinalPress();
  } else {
    addPose(DOOR_OPEN, CHAR_SLAM, 150, 55, 0, 0, true);
    addPose(DOOR_OPEN, CHAR_HOME, 150, 20, 0, 0, true);
    addPose(DOOR_CLOSED, CHAR_HOME, 250, 2, 1, 0);
  }
}

// 17 - TIMIDA
void personalityTimid() {

  addWait(DOOR_OPEN, CHAR_HOME, 800, 0, 6, 12);

  for (int i = 0; i < 2; i++) {
    addCreep(DOOR_SLIT, CHAR_HOME, CHAR_PEEK, 1400, 0, 14, 24);
    addWait(DOOR_OPEN, CHAR_PEEK, 600, 0, 10, 18);
    addSnap(DOOR_OPEN, CHAR_HOME, 4, 8, 0, false);
    addWait(DOOR_OPEN, CHAR_HOME, random(600, 900), 0, 4, 8);
  }

  addFinalPress();
}

// 18 - TEATRALE
void personalityTheatrical() {

  addWait(DOOR_CLOSED, CHAR_HOME, 700, 0, 0, 0);
  addPose(DOOR_OPEN, CHAR_HOME, 900, 40, 30, 0);   // riflettore
  addWait(DOOR_OPEN, CHAR_HOME, 900, 40, 30, 0);
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1200, 20, 15, 0);  // inchino
  addWait(DOOR_OPEN, CHAR_NEAR, 700, 20, 15, 0);
  addWait(DOOR_OPEN, CHAR_HOME, 900, 5, 5, 0);     // pausa a effetto
  addFinalPress();
}

// 19 - GELOSA
void personalityJealous() {

  addPose(DOOR_OPEN, CHAR_HOME, 300, 20, 0, 20);

  for (int i = 0; i < 3; i++) {
    addSnap(DOOR_OPEN, CHAR_ALMOST, 30, 0, 25);
    addWait(DOOR_OPEN, CHAR_ALMOST, 320, 20, 0, 15);
    addSnap(DOOR_OPEN, CHAR_HOME, 10, 0, 15, false);
  }

  addWait(DOOR_OPEN, CHAR_HOME, 600, 20, 0, 15);
  addStare(1000, 35, 0, 20);
  addPose(DOOR_OPEN, CHAR_PRESS, 180, 50, 0, 30, true);
  addPose(DOOR_OPEN, CHAR_HOME, 200, 15, 0, 10);
  addPose(DOOR_CLOSED, CHAR_HOME, 300, 2, 1, 0);
}

// 20 - PARANOICA
void personalityParanoid() {

  for (int i = 0; i < 4; i++) {
    addSnap(DOOR_OPEN, CHAR_NEAR, 25, 0, 25);
    addWait(DOOR_OPEN, CHAR_NEAR, 200, 15, 0, 18);
    addSnap(DOOR_OPEN, CHAR_HOME, 5, 0, 15);

    if (random(100) < 50) {
      addWait(DOOR_CLOSED, CHAR_HOME, 300, 2, 1, 0);
    } else {
      addWait(DOOR_OPEN, CHAR_HOME, 350, 8, 0, 12);
    }
  }

  addStare(random(800, 1400), 30, 0, 20);
  addFinalPress();
}

// 21 - METRONOMA
void personalityMetronome() {

  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1200, 0, 15, 25);

  for (int i = 0; i < 6; i++) {
    addPose(
      DOOR_OPEN,
      (i % 2 == 0) ? CHAR_NEAR : CHAR_HOME,
      350, 5, 12, 20,
      (i % 2 == 0)
    );
  }

  addWait(DOOR_OPEN, CHAR_ALMOST, 600, 10, 20, 30);
  addPose(DOOR_OPEN, CHAR_PRESS, 300, 40, 0, 0, true);
  addPose(DOOR_OPEN, CHAR_HOME, 300, 0, 8, 15);
  addPose(DOOR_CLOSED, CHAR_HOME, 400, 2, 1, 0);
}

// 22 - RIMPROVERATRICE
void personalityNagging() {

  addWait(DOOR_OPEN, CHAR_HOME, 500, 0, 10, 20);

  for (int i = 0; i < 3; i++) {
    addCreep(DOOR_OPEN, CHAR_HOME, CHAR_ALMOST, 800, 15, 8, 0);
    addWait(DOOR_OPEN, CHAR_ALMOST, 350, 20, 10, 0);
    addSnap(DOOR_OPEN, CHAR_HOME, 5, 4, 0, false);
  }

  addWait(DOOR_OPEN, CHAR_HOME, 700, 10, 6, 0);
  addStare(900, 30, 10, 0);
  addFinalPress();
}

// 23 - EUFORICA
void personalityEuphoric() {

  addSnapBurst(4);

  for (int i = 0; i < 3; i++) {
    addSnap(DOOR_OPEN, CHAR_NEAR, 0, 30, 30);
    addWait(DOOR_OPEN, CHAR_NEAR, 220, 0, 20, 20);
    addSnap(DOOR_OPEN, CHAR_HOME, 30, 0, 30);
    addWait(DOOR_OPEN, CHAR_HOME, 200, 20, 0, 20);
  }

  addFinalPress();
}

// 24 - FANTASMA
void personalityGhost() {

  addWait(DOOR_OPEN, CHAR_HOME, 1600, 0, 2, 6);
  addCreep(DOOR_AJAR, CHAR_HOME, CHAR_PEEK, 2200, 0, 3, 8);
  addWait(DOOR_AJAR, CHAR_PEEK, 1800, 0, 4, 10);
  addCreep(DOOR_OPEN, CHAR_PEEK, CHAR_PRESS, 1800, 2, 2, 4);
  addWait(DOOR_OPEN, CHAR_PRESS, 900, 2, 2, 4);   // pressione silenziosa
  addPose(DOOR_CLOSED, CHAR_HOME, 1200, 0, 1, 2);
}

// 25 - SABOTATRICE
void personalitySaboteur() {

  addSnapBurst(3);

  for (int i = 0; i < 3; i++) addSlam();

  addWait(DOOR_OPEN, CHAR_ALMOST, 400, 50, 0, 0);
  addPose(DOOR_OPEN, CHAR_PRESS, 150, 55, 0, 0, true);
  addPose(DOOR_OPEN, CHAR_HOME, 150, 20, 0, 0);
  addPose(DOOR_CLOSED, CHAR_HOME, 250, 2, 1, 0);
}

// 26 - MIMETICA
void personalityMimic() {

  addWait(DOOR_CLOSED, CHAR_HOME, random(1200, 2000), 2, 1, 0);
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_PEEK, random(900, 1500), 0, 8, 16);
  addWait(DOOR_OPEN, CHAR_ALMOST, random(400, 700), 0, 12, 20);
  addSnap(DOOR_OPEN, CHAR_HOME, 0, 5, 10, false);
  addWait(DOOR_OPEN, CHAR_HOME, random(500, 800), 0, 5, 10);
  addFinalPress();
}

// ==================================================
// LIBRERIA DI AZIONI RIUTILIZZABILI
// ==================================================
//
// Ogni azione e' autonoma e lascia SEMPRE il personaggio in CHAR_HOME.
// Nessuna usa CHAR_PRESS o CHAR_SLAM: l'unica pressione vera della sequenza
// resta addFinalPress(), chiamata dal compositore in fondo al mashup.

void actSlowCreep() {
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_ALMOST, 1400, 0, 12, 22);
  addWait(DOOR_OPEN, CHAR_ALMOST, 350, 0, 16, 26);
  addSnap(DOOR_OPEN, CHAR_HOME, 6, 0, 0, false);
}

void actFastSnap() {
  addSnapBurst(4);
  addWait(DOOR_OPEN, CHAR_HOME, 350, 25, 0, 0);
}

void actSlowFake() {
  addSlowFake();
}

void actQuickFake() {
  addFakePress();
  addWait(DOOR_OPEN, CHAR_HOME, 300, 0, 8, 14);
}

void actStare() {
  addStare(random(600, 1200), 20, 0, 18);
  addSnap(DOOR_OPEN, CHAR_HOME, 8, 0, 8, false);
}

void actHide() {
  addWait(DOOR_CLOSED, CHAR_HOME, random(900, 1800), 2, 1, 0);
  addSnap(DOOR_OPEN, CHAR_HOME, 6, 0, 12, false);
}

void actPeek() {
  addCreep(DOOR_SLIT, CHAR_HOME, CHAR_PEEK, 1200, 0, 10, 18);
  addWait(DOOR_OPEN, CHAR_PEEK, 550, 0, 14, 24);
  addSnap(DOOR_OPEN, CHAR_HOME, 4, 6, 0, false);
}

void actFreeze() {
  addWait(DOOR_OPEN, CHAR_HOME, random(900, 1600), 2, 2, 6);
  addSnap(DOOR_OPEN, CHAR_NEAR, 30, 0, 30);
  addSnap(DOOR_OPEN, CHAR_HOME, 8, 0, 8, false);
}

void actJitter() {
  for (int i = 0; i < 3; i++) {
    addSnap(DOOR_OPEN, CHAR_NEAR, 35, 0, 25);
    addSnap(DOOR_OPEN, CHAR_HOME, 12, 0, 10, false);
  }
  addWait(DOOR_OPEN, CHAR_HOME, 250, 10, 0, 10);
}

void actObserve() {
  addCreep(DOOR_AJAR, CHAR_HOME, CHAR_PEEK, 1500, 0, 8, 14);
  addWait(DOOR_AJAR, CHAR_PEEK, 700, 0, 12, 20);
  addSnap(DOOR_OPEN, CHAR_HOME, 4, 4, 0, false);
}

void actTaunt() {
  addFakePress();
  addBlink(DOOR_OPEN, CHAR_HOME, 40, 0, 30, 2, 120, 110);
  addSnap(DOOR_OPEN, CHAR_HOME, 12, 0, 12, false);
}

void actBow() {
  addCreep(DOOR_OPEN, CHAR_HOME, CHAR_NEAR, 1100, 18, 12, 0);
  addWait(DOOR_OPEN, CHAR_NEAR, 600, 20, 14, 0);
  addSnap(DOOR_OPEN, CHAR_HOME, 6, 4, 0, false);
}

void actBlink() {
  addBlink(DOOR_OPEN, CHAR_NEAR, 35, 35, 35, 3, 120, 100);
  addSnap(DOOR_OPEN, CHAR_HOME, 5, 5, 5, false);
}

void actSlamDoor() {
  addSlam();
  addWait(DOOR_OPEN, CHAR_HOME, 300, 8, 0, 0);
}

// Il coperchio va su e giu' come se avesse perso la testa.
// Il braccio resta sempre in Home: nessun rischio per lo switch.
void actDoorFlap() {

  addPose(DOOR_OPEN, CHAR_HOME, 140, 50, 0, 0, true);

  for (int i = 0; i < 3; i++) {
    addPose(DOOR_AJAR, CHAR_HOME, 90, 30, 0, 0, true);
    addPose(DOOR_CLOSED, CHAR_HOME, 90, 10, 0, 0, true);
  }

  addWait(DOOR_CLOSED, CHAR_HOME, 220, 2, 1, 0);
}

// Tremolio nervoso: il coperchio oscilla appena, senza aprirsi del tutto.
void actDoorTremble() {

  for (int i = 0; i < 5; i++) {
    addPose(DOOR_AJAR, CHAR_HOME, 70, 18, 0, 0);
    addPose(DOOR_SLIT, CHAR_HOME, 60, 6, 0, 0);
  }

  addPose(DOOR_CLOSED, CHAR_HOME, 220, 2, 1, 0);
}

// Controllo veloce: socchiude, chiude, poi si affaccia davvero.
void actDoubleCheck() {

  addPose(DOOR_AJAR, CHAR_HOME, 160, 22, 0, 0);
  addPose(DOOR_CLOSED, CHAR_HOME, 140, 4, 0, 0);

  addPose(DOOR_OPEN, CHAR_PEEK, 220, 0, 10, 18);
  addWait(DOOR_OPEN, CHAR_PEEK, 220, 0, 12, 22);

  addPose(DOOR_CLOSED, CHAR_HOME, 300, 2, 1, 0);
}

// Sbirciata lampo: apre, guarda un istante e richiude.
void actQuickPeek() {

  addPose(DOOR_SLIT, CHAR_HOME, 140, 0, 3, 8);
  addPose(DOOR_OPEN, CHAR_PEEK, 240, 0, 10, 18);
  addWait(DOOR_OPEN, CHAR_PEEK, 220, 0, 12, 22);
  addPose(DOOR_CLOSED, CHAR_HOME, 320, 2, 1, 0);
}

#define MAX_ACTIONS 18

struct ActionDef {
  const char* name;
  void (*build)();
  uint8_t preferred;  // livello di rabbia "naturale"
  uint8_t weight;     // peso massimo
  uint8_t minLevel;
  uint8_t maxLevel;
};

const ActionDef actions[] = {

  {"CREEP LENTO",   actSlowCreep, 1, 26, 0, 4},
  {"SNAP VELOCI",   actFastSnap,  3, 26, 1, 4},
  {"FINTA LENTA",   actSlowFake,  1, 24, 0, 4},
  {"FINTA RAPIDA",  actQuickFake, 0, 24, 0, 3},
  {"GUARDO FISSO",  actStare,     1, 22, 0, 4},
  {"MI NASCONDO",   actHide,      0, 22, 0, 3},
  {"SBIRCIO",       actPeek,      1, 24, 0, 4},
  {"CONGELATO",     actFreeze,    2, 20, 0, 4},
  {"JITTER",        actJitter,    3, 24, 2, 4},
  {"OSSERVO",       actObserve,   1, 22, 0, 4},
  {"PRESA IN GIRO", actTaunt,     2, 24, 0, 4},
  {"INCHINO",       actBow,       0, 22, 0, 3},
  {"LAMPEGGIO",     actBlink,     1, 22, 0, 4},
  {"SBATTI PORTA",  actSlamDoor,  4, 24, 2, 4},
  {"SPORTELLO PAZZO", actDoorFlap,   3, 28, 1, 4},
  {"TREMOLIO",      actDoorTremble, 2, 24, 2, 4},
  {"RICONTROLLO",   actDoubleCheck, 1, 24, 0, 4},
  {"SBIRCIATA LAMPO", actQuickPeek,  1, 26, 0, 4}
};

const int actionCount = sizeof(actions) / sizeof(actions[0]);

// Se la tabella cresce oltre i buffer, lo segnala in compilazione.
static_assert(
  actionCount <= MAX_ACTIONS,
  "actions[] supera MAX_ACTIONS: aggiorna MAX_ACTIONS"
);

int actionWeights[MAX_ACTIONS];
int lastAction = -1;

// Estrazione pesata tra le azioni i cui pesi sono gia' stati calcolati.
int pickWeightedAction() {

  int total = 0;
  for (int i = 0; i < actionCount; i++) total += actionWeights[i];

  if (total <= 0) return -1;

  int pick = random(total);

  for (int i = 0; i < actionCount; i++) {
    pick -= actionWeights[i];
    if (pick < 0) return i;
  }

  return -1;
}

void composeMashup() {

  bool used[MAX_ACTIONS];
  for (int i = 0; i < MAX_ACTIONS; i++) used[i] = false;

  int slots = random(MASHUP_MIN_ACTIONS, MASHUP_MAX_ACTIONS + 1);

  Serial.print("MASHUP: ");
  Serial.print(slots);
  Serial.println(" azioni casuali");

  for (int slot = 0; slot < slots; slot++) {

    // Non sovrascrivere mai la pressione finale.
    if (frameCount >= MAX_FRAMES - RESERVED_FRAMES) break;

    for (int i = 0; i < actionCount; i++) {

      actionWeights[i] = 0;

      if (used[i]) continue;

      const ActionDef &def = actions[i];

      if (currentAngerLevel < def.minLevel ||
          currentAngerLevel > def.maxLevel) {
        continue;
      }

      int distance = abs((int)currentAngerLevel - (int)def.preferred);
      int w = max(1, (int)def.weight - distance * 6);

      // Evita di ripetere l'ultima azione usata nella sequenza precedente.
      if (i == lastAction) w = max(1, w / 3);

      actionWeights[i] = w;
    }

    int idx = pickWeightedAction();
    if (idx < 0) break;

    used[idx] = true;
    lastAction = idx;

    Serial.print("  AZIONE: ");
    Serial.println(actions[idx].name);

    actions[idx].build();
  }

  addFinalPress();
}

// ==================================================
// SELEZIONE PESATA DELLE PERSONALITA'
// ==================================================

#define MAX_PERSONALITIES 32

struct PersonalityDef {
  const char* name;
  void (*build)();
  uint8_t preferred;  // livello di rabbia "naturale"
  uint8_t weight;     // peso massimo
  uint8_t minLevel;
  uint8_t maxLevel;
};

const PersonalityDef personalities[] = {

  {"OBBEDIENTE",      personalityObedient,      0, 40, 0, 2},
  {"INDECISA",        personalityIndecisive,    0, 30, 0, 3},
  {"TIMIDA",          personalityTimid,         0, 24, 0, 2},
  {"EUFORICA",        personalityEuphoric,      0, 22, 0, 2},
  {"MIMETICA",        personalityMimic,         1, 22, 0, 3},
  {"PIGRA",           personalityLazy,          1, 24, 0, 3},
  {"PROVOCATRICE",    personalityProvocateur,   1, 30, 0, 3},
  {"SBORRONA",        personalityShowoff,       1, 26, 0, 3},
  {"METRONOMA",       personalityMetronome,     1, 24, 0, 3},
  {"TEATRALE",        personalityTheatrical,    1, 22, 0, 3},
  {"CODARDA",         personalityCoward,        1, 24, 0, 3},
  {"SCHERZETTO",      personalityPrank,         2, 28, 0, 4},
  {"RIMPROVERATRICE", personalityNagging,       2, 26, 1, 4},
  {"PARANOICA",       personalityParanoid,      2, 26, 1, 4},
  {"RIBELLE",         personalityRebel,         2, 30, 1, 4},
  {"PANICO",          personalityPanic,         2, 24, 1, 4},
  {"GELOSA",          personalityJealous,       3, 28, 2, 4},
  {"VENDETTA",        personalityRevenge,       3, 30, 2, 4},
  {"ISTERICA",        personalityHysterical,    3, 28, 2, 4},
  {"STRATEGA",        personalityStrategist,    3, 26, 2, 4},
  {"OSSESSIVA",       personalityObsessive,     3, 26, 2, 4},
  {"CONFUSA",         personalityConfused,      3, 24, 2, 4},
  {"FANTASMA",        personalityGhost,         2, 18, 0, 4},
  {"SABOTATRICE",     personalitySaboteur,      4, 30, 3, 4},
  {"ESAURITA",        personalityExhausted,     4, 24, 3, 4},
  {"FUORI CONTROLLO", personalityUncontrolled,  4, 28, 3, 4}
};

const int personalityCount =
  sizeof(personalities) / sizeof(personalities[0]);

static_assert(
  personalityCount <= MAX_PERSONALITIES,
  "personalities[] supera MAX_PERSONALITIES: aggiorna MAX_PERSONALITIES"
);

int personalityWeights[MAX_PERSONALITIES];

void choosePersonality() {

  clearFrames();

  // Condizione normale: ogni attivazione e' una combinazione diversa.
  // Le 26 personalita' restano come camei rari, per non perdere il carattere.
  if (random(100) < MASHUP_CHANCE) {

    Serial.println("ANIMAZIONE: MASHUP CASUALE");
    composeMashup();
    return;
  }

  int total = 0;

  for (int i = 0; i < personalityCount; i++) {

    personalityWeights[i] = 0;

    const PersonalityDef &def = personalities[i];

    if (currentAngerLevel < def.minLevel ||
        currentAngerLevel > def.maxLevel) {
      continue;
    }

    int distance = abs((int)currentAngerLevel - (int)def.preferred);
    personalityWeights[i] = max(1, (int)def.weight - distance * 7);
    total += personalityWeights[i];
  }

  int pick = (total > 0) ? random(total) : 0;
  int chosen = -1;

  for (int i = 0; i < personalityCount; i++) {
    pick -= personalityWeights[i];
    if (pick < 0) {
      chosen = i;
      break;
    }
  }

  if (chosen < 0) chosen = 0;

  Serial.print("PERSONALITA': ");
  Serial.println(personalities[chosen].name);

  personalities[chosen].build();
}

// ==================================================
// AVVIO ANIMAZIONE
// ==================================================

void startMachine() {

  Serial.println("\nATTIVAZIONE RILEVATA");

  currentAngerLevel = angerLevel;

  if (angerLevel < MAX_ANGER_LEVEL) {
    angerLevel++;
  }

  Serial.print("LIVELLO RABBIA: ");
  Serial.println(currentAngerLevel);

  machineActive = true;
  waitingRetry = false;
  idleShutdown = false;
  idleSceneActive = false;
  nextIdleSceneAt = 0;
  lastActivityTime = millis();
  retryCount = 0;
  activationPending = false;

  homeServos();

  choosePersonality();
}

// ==================================================
// AVVIO FRAME
// ==================================================

void startFrame() {

  Frame &f = frames[frameIndex];

  startDoor = doorPosition;
  startCharacter = charPosition;

  targetDoor = f.door;
  targetCharacter = f.character;

  // Il braccio puo' iniziare (o continuare) a muoversi solo con la porta
  // completamente aperta.
  if (targetCharacter != CHAR_HOME && targetDoor < DOOR_OPEN) {
    targetDoor = DOOR_OPEN;
  }

  leadMode = 0;
  phase1Ms = 0;
  phase2Ms = 0;

  bool doorMoves = (targetDoor != startDoor);

  unsigned long doorTravelMs = 0;

  if (doorMoves) {

    unsigned long delta = (targetDoor > startDoor)
      ? (unsigned long)(targetDoor - startDoor)
      : (unsigned long)(startDoor - targetDoor);

    doorTravelMs = 300 + delta;
  }

  if (doorMoves && targetCharacter != startCharacter) {

    if (targetDoor > startDoor) {
      leadMode = 1;              // porta prima
      phase1Ms = doorTravelMs;
      phase2Ms = f.duration;     // poi il braccio col suo tempo
    } else {
      leadMode = 2;              // braccio prima, porta ultima a chiudersi
      phase1Ms = f.duration;
      phase2Ms = doorTravelMs;
    }

    f.duration = phase1Ms + phase2Ms;
  }

  // Anche quando si muove SOLO la porta, la durata scritta a mano puo'
  // essere troppo corta per la corsa reale (es. 350 ms per 500->1400):
  // il frame successivo farebbe partire il braccio con la porta ancora
  // in movimento. Le diamo sempre il tempo della corsa.
  else if (doorMoves && f.duration < doorTravelMs) {
    f.duration = doorTravelMs;
  }

  frameStart = millis();
  lastServoUpdate = 0;

  setLights(f.red, f.green, f.blue);

  digitalWrite(VIBRO_PIN, f.vibration ? HIGH : LOW);

  frameActive = true;
}

// ==================================================
// AGGIORNAMENTO FRAME
// ==================================================

void updateFrame() {

  unsigned long now = millis();

  Frame &f = frames[frameIndex];

  unsigned long elapsed = now - frameStart;

  if (elapsed > f.duration) {
    elapsed = f.duration;
  }

  if (now - lastServoUpdate >= 20 || elapsed >= f.duration) {

    lastServoUpdate = now;

    int newDoor = startDoor;
    int newCharacter = startCharacter;

    if (leadMode == 0) {

      newDoor =
        startDoor +
        ((long)(targetDoor - startDoor) * elapsed) / f.duration;

      newCharacter =
        startCharacter +
        ((long)(targetCharacter - startCharacter) * elapsed) / f.duration;
    }

    else if (elapsed < phase1Ms) {

      // Fase 1: si muove un solo servo, l'altro resta fermo.
      if (leadMode == 1) {

        newDoor =
          startDoor +
          ((long)(targetDoor - startDoor) * elapsed) / phase1Ms;
      } else {

        newCharacter =
          startCharacter +
          ((long)(targetCharacter - startCharacter) * elapsed) / phase1Ms;
      }
    }

    else {

      unsigned long t = elapsed - phase1Ms;
      if (t > phase2Ms) t = phase2Ms;

      // Fase 2: entra in azione il servo che era rimasto fermo.
      if (leadMode == 1) {

        newDoor = targetDoor;

        newCharacter =
          startCharacter +
          ((long)(targetCharacter - startCharacter) * t) / phase2Ms;
      } else {

        newCharacter = targetCharacter;

        newDoor =
          startDoor +
          ((long)(targetDoor - startDoor) * t) / phase2Ms;
      }
    }

    servoDoor.writeMicroseconds(newDoor);
    servoCharacter.writeMicroseconds(newCharacter);

    doorPosition = newDoor;
    charPosition = newCharacter;
  }

  if (now - frameStart >= f.duration) {

    doorPosition = targetDoor;
    charPosition = targetCharacter;

    frameActive = false;
    frameIndex++;
  }
}

// ==================================================
// FINE SEQUENZA
// ==================================================

void finishSequence() {

  digitalWrite(VIBRO_PIN, LOW);

  // Arresto richiesto (pulsante o timeout)
  if (shutdownRequested) {

    // Fase di attestazione: comanda esplicitamente la posizione di riposo
    // di ENTRAMBI i servo e attendi che la raggiungano prima di togliere
    // alimentazione. Non blocca il loop: monitorLatch resta attivo.
    // I flag sono globali e vengono azzerati all'inizio di ogni shutdown.
    if (!shutdownHomeCommanded) {

      homeServos();

      shutdownHomeCommanded = true;
      shutdownHomeAt = millis();

      Serial.println("MI PORTO IN HOME - ATTESA ASSESTAMENTO...");
      return;
    }

    if (millis() - shutdownHomeAt < SHUTDOWN_SETTLE_MS) {
      return;
    }

    Serial.println(
      idleShutdown ? "SPEGNIMENTO PER INATTIVITA'" : "SPEGNIMENTO MCU"
    );

    setLights(0, 0, 0);
    setLatch(LOW, idleShutdown ? "TIMEOUT INATTIVITA'" : "SPEGNIMENTO RICHIESTO");

    while (true) {
      delay(1000);
    }
  }

  // Interruttore spento correttamente
  if (digitalRead(SWITCH_PIN) == LOW) {

    Serial.println("MISSIONE COMPIUTA!");

    homeServos();

    machineActive = false;
    waitingRetry = false;
    retryCount = 0;
    lastActivityTime = millis();

    setLights(2, 1, 0);
  }

  // Interruttore ancora attivo: ritenta
  else {

    Serial.print("NON HA FUNZIONATO... RIPROVO! (");
    Serial.print(retryCount + 1);
    Serial.print("/");
    Serial.print(MAX_RETRIES);
    Serial.println(")");

    homeServos();

    waitingRetry = true;
    retryTime = millis() + random(700, 1600);

    retryCount++;

    // Anticiclo: se una personalità non riesce a spegnere lo switch,
    // dopo MAX_RETRIES si usa sempre la sequenza canonica.
    if (retryCount >= MAX_RETRIES) {

      Serial.println("TROPPI TENTATIVI: SEQUENZA CANONICA");

      retryCount = 0;
      waitingRetry = false;
      clearFrames();
      addFinalPress();
    }
  }
}

// ==================================================
// AGGIORNAMENTO ANIMAZIONE
// ==================================================

void updateMachine() {

  if (waitingRetry) {

    // L'utente potrebbe aver spento manualmente
    if (digitalRead(SWITCH_PIN) == LOW) {

      waitingRetry = false;
      machineActive = false;
      retryCount = 0;
      lastActivityTime = millis();

      // Se l'utente chiude durante un retry, il braccio potrebbe essere
      // ancora premuto: lo riportiamo a casa per evitare lo stall.
      homeServos();

      Serial.println("L'UTENTE HA FATTO DA SOLO...");

      setLights(2, 1, 0);
      return;
    }

    if (millis() >= retryTime) {

      waitingRetry = false;

      Serial.println("NUOVO TENTATIVO...");
      choosePersonality();
    }

    return;
  }

  if (!frameActive) {

    if (frameIndex < frameCount) {
      startFrame();
    } else {
      finishSequence();
    }
  } else {
    updateFrame();
  }
}

// ==================================================
// SCENETTE AUTONOME (SWITCH OFF, MACCHINA FERMA)
// ==================================================
//
// La macchina non deve restare immobile come un soprammobile: ogni tanto
// apre il coperchio, sbircia, lo richiude o lo sbatacchia. Sono scene brevi,
// senza pressione dello switch: il braccio non arriva mai a CHAR_PRESS.
// Non passano da finishSequence(), quindi non resettano il timeout e non
// fanno partire i retry.

void idleScenePeek() {

  addPose(DOOR_SLIT, CHAR_HOME, 220, 0, 3, 8);
  addPose(DOOR_OPEN, CHAR_PEEK, 300, 0, 8, 16);
  addWait(DOOR_OPEN, CHAR_PEEK, 360, 0, 10, 20);
  addPose(DOOR_OPEN, CHAR_HOME, 200, 0, 4, 8);
  addPose(DOOR_CLOSED, CHAR_HOME, 340, 1, 1, 2);
}

void idleSceneCheck() {

  addPose(DOOR_OPEN, CHAR_HOME, 180, 0, 6, 14);
  addPose(DOOR_OPEN, CHAR_NEAR, 240, 0, 12, 24);
  addWait(DOOR_OPEN, CHAR_NEAR, 280, 0, 14, 26);
  addPose(DOOR_OPEN, CHAR_HOME, 160, 0, 4, 8);
  addPose(DOOR_CLOSED, CHAR_HOME, 300, 1, 1, 1);
}

void idleSceneCrack() {

  addPose(DOOR_SLIT, CHAR_HOME, 140, 0, 2, 6);
  addWait(DOOR_SLIT, CHAR_HOME, 160, 0, 2, 6);
  addPose(DOOR_CLOSED, CHAR_HOME, 220, 1, 1, 2);
}

void idleSceneFlap() {

  addPose(DOOR_OPEN, CHAR_HOME, 140, 45, 0, 0, true);

  for (int i = 0; i < 3; i++) {
    addPose(DOOR_AJAR, CHAR_HOME, 80, 28, 0, 0, true);
    addPose(DOOR_CLOSED, CHAR_HOME, 80, 8, 0, 0, true);
  }

  addWait(DOOR_CLOSED, CHAR_HOME, 200, 1, 1, 1);
}

void startIdleScene() {

  // Pesi: sbirciare e controllare sono piu' frequenti del coperchio pazzo.
  int roll = random(100);
  int scene = (roll < 34) ? 0 : (roll < 60) ? 1 : (roll < 82) ? 2 : 3;

  // Mai due volte di fila la stessa scenetta.
  if (scene == lastIdleScene) {
    scene = (scene + 1 + random(3)) % 4;
  }

  lastIdleScene = scene;

  clearFrames();

  const char* name = "";

  switch (scene) {

    case 0: name = "SBIRCIO";        idleScenePeek();  break;
    case 1: name = "CONTROLLO";      idleSceneCheck(); break;
    case 2: name = "SPIROGOLIO";     idleSceneCrack(); break;
    default: name = "COPERCHIO PAZZO"; idleSceneFlap(); break;
  }

  if (frameCount == 0) {
    idleSceneActive = false;
    nextIdleSceneAt = millis() + random(8000, 15000);
    return;
  }

  frameIndex = 0;
  frameActive = false;
  idleSceneActive = true;

  Serial.print("[UM] SCENETTA AUTONOMA: ");
  Serial.println(name);
}

void endIdleScene() {

  digitalWrite(VIBRO_PIN, LOW);

  // Rete di sicurezza: qualunque sia l'ultima posa, si rientra in Home.
  homeServos();

  idleSceneActive = false;
  nextIdleSceneAt = millis() + random(8000, 15000);
}

void updateIdleScene() {

  if (!frameActive) {

    if (frameIndex < frameCount) {
      startFrame();
    } else {
      endIdleScene();
    }
  } else {
    updateFrame();
  }
}

void maybeStartIdleScene() {

  // Solo con switch OFF: con lo switch ON deve partire l'animazione vera.
  if (digitalRead(SWITCH_PIN) != LOW) return;

  unsigned long now = millis();

  if (nextIdleSceneAt == 0) {
    nextIdleSceneAt = now + random(7000, 17000);
    return;
  }

  if (now < nextIdleSceneAt) return;

  // Non iniziare una scena che verrebbe tagliata dallo spegnimento per
  // inattivita': la scena piu' lunga dura meno di 8 secondi.
  if (now - lastActivityTime + 8000UL >= IDLE_TIMEOUT_MS) return;

  startIdleScene();
}

// ==================================================
// SPEGNIMENTO RICHIESTO
// ==================================================

void startShutdown() {

  Serial.println("\nRICHIESTA SPEGNIMENTO");

  shutdownRequested = true;
  machineActive = true;
  waitingRetry = false;
  idleShutdown = false;
  idleSceneActive = false;
  nextIdleSceneAt = 0;
  retryCount = 0;
  activationPending = false;
  shutdownHomeCommanded = false;
  shutdownHomeAt = 0;
  lastActivityTime = millis();

  clearFrames();

  addPose(
    DOOR_CLOSED,
    CHAR_HOME,
    700,
    0, 0, 0,
    false
  );
}

// ==================================================
// SPEGNIMENTO DOPO INATTIVITA'
// ==================================================

void startIdleShutdown() {

  Serial.println("\nINATTIVITA' 1 MIN: ULTIMA SBIRCIATINA...");

  shutdownRequested = true;
  machineActive = true;
  waitingRetry = false;
  idleShutdown = true;
  idleSceneActive = false;
  nextIdleSceneAt = 0;
  retryCount = 0;
  activationPending = false;
  shutdownHomeCommanded = false;
  shutdownHomeAt = 0;
  lastActivityTime = millis();

  clearFrames();

  // Si affaccia, guarda a sinistra e a destra, poi rientra.
  addPose(DOOR_AJAR, CHAR_HOME, 450, 0, 3, 8);
  addPose(DOOR_OPEN, CHAR_NEAR, 500, 0, 10, 18);
  addPose(DOOR_OPEN, CHAR_HOME, 220, 0, 5, 10);
  addPose(DOOR_OPEN, CHAR_NEAR, 220, 0, 12, 20);
  addPose(DOOR_OPEN, CHAR_HOME, 180, 0, 6, 12);
  addPose(DOOR_CLOSED, CHAR_HOME, 600, 1, 1, 1);
  addPose(DOOR_CLOSED, CHAR_HOME, 700, 1, 1, 1);  // attesa supplementare

  // A fine sequenza finishSequence() comanda Home, attende e abbassa il latch.
}

// ==================================================
// SEED RANDOM SENZA TOCCARE IL LATCH
// ==================================================

void seedRandom() {

  // Usiamo A1/A2 (GP27/GP28, liberi) + jitter temporale.
  uint32_t seed = micros() ^ (uint32_t)(uintptr_t)&seed;

#if defined(A1) && defined(A2)
  seed ^= ((uint32_t)analogRead(A1) << 16) ^ analogRead(A2);
#endif

  seed ^= micros();
  randomSeed(seed);
}

// ==================================================
// SETUP
// ==================================================

void setup() {

  Serial.begin(115200);

  // Mantenimento alimentazione
  pinMode(LATCH_PIN, OUTPUT);
  setLatch(HIGH, "AVVIO - MANTENIMENTO ALIMENTAZIONE");

  pinMode(VIBRO_PIN, OUTPUT);
  digitalWrite(VIBRO_PIN, LOW);

  pinMode(SWITCH_PIN, INPUT_PULLDOWN);
  pinMode(POWER_BUTTON_PIN, INPUT_PULLDOWN);

  initButton(activationButton);
  initButton(shutdownButton);

  // Inizializzazione LED
  leds.begin();
  leds.setBrightness(35);
  setLights(2, 1, 0);

  // Inizializzazione servo
  servoDoor.attach(SERVO_DOOR_PIN, 500, 1500);
  servoCharacter.attach(SERVO_CHAR_PIN, 500, 1800);

  servoDoor.writeMicroseconds(DOOR_CLOSED);
  servoCharacter.writeMicroseconds(CHAR_HOME);

  delay(600);

  seedRandom();

  // Ridondanza dopo le letture ADC: il latch deve restare HIGH.
  setLatch(HIGH, "POST-SEED - LATCH RIPRISTINATO");

  // Da qui parte il conto del minuto di inattività.
  lastActivityTime = millis();

  Serial.println("\n==============================");
  Serial.println("   USELESS MACHINE v0.2");
  Serial.println("==============================");
  Serial.println("In attesa di una vittima...");
}

// ==================================================
// LOOP PRINCIPALE
// ==================================================

void loop() {

  monitorLatch();

  // IMPORTANTE: campiona lo switch ad OGNI loop, anche durante un'animazione.
  bool activationEdge = buttonPressed(activationButton);

  // Priorità assoluta allo spegnimento
  if (buttonPressed(shutdownButton)) {

    if (!shutdownRequested) {
      startShutdown();
    }
  }

  // Non iniziare nuove animazioni durante lo spegnimento
  if (shutdownRequested) {

    updateMachine();
    return;
  }

  if (activationEdge) {

    if (!machineActive) {
      startMachine();
    } else {
      // Nuovo "SWITCH ON" arrivato mentre in azione: lo eseguiamo alla fine.
      activationPending = true;
      Serial.println("ATTIVAZIONE DURANTE ANIMAZIONE - IN CODA");
    }
  }

  // Attivazione differita: solo se la macchina è tornata idle e lo switch
  // è ancora effettivamente ON (scarta i toggle troppo brevi).
  if (activationPending && !machineActive && !shutdownRequested) {

    activationPending = false;

    if (digitalRead(SWITCH_PIN) == HIGH) {
      startMachine();
    } else {
      Serial.println("ATTIVAZIONE IN CODA SCARTATA: SWITCH LOW");
    }
  }

  // Rete di sicurezza: se lo switch è ON e non gira nulla da oltre 1 secondo,
  // forziamo l'avvio. Copre eventuali fronti persi.
  if (!machineActive && !shutdownRequested &&
      digitalRead(SWITCH_PIN) == HIGH) {

    if (!switchOnWatch) {
      switchOnWatch = true;
      switchOnSince = millis();
    } else if (millis() - switchOnSince >= 1000) {
      switchOnWatch = false;
      Serial.println("SWITCH ON SENZA ANIMAZIONE - RECUPERO");
      startMachine();
    }
  } else {
    switchOnWatch = false;
  }

  // Nessuno ha toccato lo switch per 1 minuto: sbirciatina e poi OFF.
  if (!machineActive && !shutdownRequested &&
      digitalRead(SWITCH_PIN) == LOW &&
      (millis() - lastActivityTime >= IDLE_TIMEOUT_MS)) {
    startIdleShutdown();
  }

  // Gestione animazioni
  if (machineActive) {
    updateMachine();
  } else if (idleSceneActive) {
    updateIdleScene();
  } else {
    maybeStartIdleScene();

    if (idleSceneActive) {
      updateIdleScene();
    } else {
      updateIdleLights();
    }
  }
}
