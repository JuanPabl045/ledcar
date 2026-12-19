#include <FastLED.h>
#include <NimBLEDevice.h>
#include <queue>
#include <math.h>

// CONFIGURACION LEDS
// WS2815 usa el mismo protocolo de datos de un hilo que WS2812, pero la tira
// se alimenta con 12 V. NUM_LEDS es el numero de pixeles direccionables
// (controladores), no el numero de diodos fisicos de la tira.
#define LED_PIN      48
#define NUM_LEDS     55
#define LED_TYPE     WS2815
#define COLOR_ORDER  GRB
#define MAX_MA       99999
#define ENABLE_POWER_LIMIT false
#define POWER_VOLTS  12

CRGB leds[NUM_LEDS];

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// Protocol control bytes (must match client)
static const uint8_t CTL_START = 0x7E;
static const uint8_t OP_HELLO = 0x01;
static const uint8_t OP_ACK = 0x02;
static const uint8_t OP_KEEPALIVE = 0x03;
static const uint8_t OP_FW_VERSION = 0x04;
static const uint8_t FLAG_ACK = 0x01;

// Firmware version
static const uint8_t FW_MAJ = 1;
static const uint8_t FW_MIN = 0;
static const uint8_t FW_PATCH = 0;

// COLA DE COMANDOS (sin fireAt — se ejecutan inmediatamente)
struct Cmd {
  uint8_t tipo, r, g, b, brillo, patron;
  uint8_t seq;    // optional (protocol v2)
  uint8_t flags;  // optional (protocol v2)
};

QueueHandle_t cmdQueue;

// BLE UUIDs
#define SVC_UUID  "12345678-1234-1234-1234-123456789abc"
#define CHAR_UUID "abcdefab-cdef-abcd-efab-cdefabcdefab"

// GATT characteristic pointer (global so we can notify)
NimBLECharacteristic* pCharacteristic = nullptr;

// ANIMACION ACTUAL
float currentColorRF = 0.0f, currentColorGF = 0.0f, currentColorBF = 0.0f;
CRGB currentColor = CRGB::Black;
CRGB targetColor  = CRGB::Black;
uint8_t targetBrillo  = 0;
float currentBrilloF = 0.0f;
uint8_t currentBrillo = 0;
uint8_t currentPatron = 0;
uint32_t lastShowMs = 0;
const uint32_t SHOW_INTERVAL_MS = 5; // ~200 FPS max

// Lerp rates: solo suavizan el jitter del bus BLE (~25 cmd/s → 200 FPS visual).
// Dart ya calcula envelope/attack/release, el ESP32 solo interpola visualmente.
const float COLOR_LERP  = 0.60f;   // más rápido: sigue mejor cambios
const float BRILLO_LERP = 0.70f;   // mucho más sensible al brillo
const float BRILLO_EXPAND = 0.82f; // expande diferencias medias sin perder picos

// Fade animation state
uint32_t fadeCycleStartMs = 0;
const uint16_t FADE_PERIOD_MS = 950;

float logEase01(float t) {
  if (t <= 0.0f) return 0.0f;
  if (t >= 1.0f) return 1.0f;
  const float k = 9.0f;
  return log1pf(k * t) / log1pf(k);
}

void sendNotifyControl(uint8_t opcode, uint8_t seq, uint8_t flags, uint8_t p0 = 0, uint8_t p1 = 0, uint8_t p2 = 0, uint8_t p3 = 0) {
  if (pCharacteristic == nullptr) return;
  uint8_t frame[8];
  frame[0] = CTL_START;
  frame[1] = opcode;
  frame[2] = seq;
  frame[3] = flags;
  frame[4] = p0;
  frame[5] = p1;
  frame[6] = p2;
  frame[7] = p3;
  // Use std::string to hold raw bytes
  std::string s((char*)frame, 8);
  pCharacteristic->setValue((uint8_t*)frame, 8);
  // notify (non-blocking in NimBLE) — prefer notify over indicate for speed
  pCharacteristic->notify(true);
}

void applyCmd(const Cmd& c) {
  targetColor = CRGB(c.r, c.g, c.b);
  targetBrillo = c.brillo;

  if (c.patron != currentPatron) {
    currentPatron = c.patron;
    if (currentPatron == 1) {
      fadeCycleStartMs = millis();
    }
  }
}

// Flag para debug desde loop
volatile bool newCmdReceived = false;
uint32_t lastDebugMs = 0;
const uint32_t DEBUG_INTERVAL_MS = 500;

class CmdCallback : public NimBLECharacteristicCallbacks {
public:
  void onWrite(NimBLECharacteristic* c) override {
    std::string v = c->getValue();
    if (v.length() == 0) return;

    // Control frame?
    if ((uint8_t)v[0] == CTL_START && v.length() >= 4) {
      uint8_t opcode = (uint8_t)v[1];
      uint8_t seq = (uint8_t)v[2];
      uint8_t flags = (uint8_t)v[3];
      // HELLO: respond with FW version
      if (opcode == OP_HELLO) {
        Serial.printf("BLE RX: HELLO seq=%u flags=%u\n", seq, flags);
        sendNotifyControl(OP_FW_VERSION, seq, 0, FW_MAJ, FW_MIN, FW_PATCH, 0);
        return;
      }
      // KEEPALIVE: optionally ACK if requested
      if (opcode == OP_KEEPALIVE) {
        Serial.printf("BLE RX: KEEPALIVE seq=%u flags=%u\n", seq, flags);
        if (flags & FLAG_ACK) {
          sendNotifyControl(OP_ACK, seq, 0, 0,0,0,0);
        }
        return;
      }
      // Other control frames: ignore for now
      return;
    }

    // Otherwise treat as LED command (legacy 6-byte or extended 8-byte)
    if (v.length() < 6) return;
    Cmd cmd;
    cmd.tipo   = (uint8_t)v[0];
    cmd.r      = (uint8_t)v[1];
    cmd.g      = (uint8_t)v[2];
    cmd.b      = (uint8_t)v[3];
    cmd.brillo = (uint8_t)v[4];
    cmd.patron = (uint8_t)v[5];
    cmd.seq = 0;
    cmd.flags = 0;
    if (v.length() >= 8) {
      cmd.seq = (uint8_t)v[6];
      cmd.flags = (uint8_t)v[7];
    }

    if (cmdQueue != NULL) {
      xQueueSend(cmdQueue, &cmd, 0);
    }

    newCmdReceived = true;

    // If ack requested, respond with ACK via notify
    if ((cmd.flags & FLAG_ACK) && pCharacteristic != nullptr) {
      sendNotifyControl(OP_ACK, cmd.seq, 0, 0,0,0,0);
    }
  }
};

class ServerCallbacks : public NimBLEServerCallbacks {
public:
  void onConnect(NimBLEServer* pServer) override {
    Serial.println("BLE: cliente conectado");
  }

  void onDisconnect(NimBLEServer* pServer) override {
    Serial.println("BLE: cliente desconectado");
    NimBLEDevice::startAdvertising();
    Serial.println("BLE: advertising reiniciado");
  }
};

void setup() {
  Serial.begin(115200);
  unsigned long t0 = millis();
  while (!Serial && (millis() - t0 < 2000)) delay(10);
  delay(500);
  Serial.println("LedCar firmware iniciando...");

  cmdQueue = xQueueCreate(20, sizeof(Cmd));

  FastLED.addLeds<LED_TYPE, LED_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  if (ENABLE_POWER_LIMIT) {
    FastLED.setMaxPowerInVoltsAndMilliamps(POWER_VOLTS, MAX_MA);
    Serial.printf("Power limit: ON (%dmA)\n", MAX_MA);
  } else {
    Serial.println("Power limit: OFF");
  }
  FastLED.setBrightness(0);
  fill_solid(leds, NUM_LEDS, CRGB::Black);
  FastLED.show();
  Serial.println("LEDs inicializados");

  NimBLEDevice::init("LedCar");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  NimBLEService* svc = server->createService(SVC_UUID);
  // Expose characteristic with WRITE, WRITE_NR and NOTIFY so central can receive ACKs
  pCharacteristic = svc->createCharacteristic(
      CHAR_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY);
  pCharacteristic->setCallbacks(new CmdCallback());
  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SVC_UUID);
  adv->start();

  Serial.println("BLE listo - esperando conexion...");

  // Parpadeo verde para confirmar arranque
  fill_solid(leds, NUM_LEDS, CRGB::Green);
  FastLED.setBrightness(30);
  FastLED.show();
  delay(300);
  fill_solid(leds, NUM_LEDS, CRGB::Black);
  FastLED.show();
}

void loop() {
  uint32_t now = millis();

  // Drain queue: skip to the LATEST command
  Cmd tempCmd;
  Cmd latestCmd;
  bool hasNew = false;
  
  if (cmdQueue != NULL) {
    while (xQueueReceive(cmdQueue, &tempCmd, 0) == pdTRUE) {
      latestCmd = tempCmd;
      hasNew = true;
    }
  }

  if (hasNew) {
    applyCmd(latestCmd);
    Serial.printf("RX  t=%d R=%3d G=%3d B=%3d br=%3d p=%d seq=%u flags=%u\n",
                  latestCmd.tipo, latestCmd.r, latestCmd.g, latestCmd.b,
                  latestCmd.brillo, latestCmd.patron, latestCmd.seq, latestCmd.flags);
  }

  // ── Lerp color + brillo: acumular en float, convertir a uint8_t solo al final ──
  // Esto evita discretización brusca y mantiene precisión interna
  currentColorRF += ((float)targetColor.r - currentColorRF) * COLOR_LERP;
  currentColorGF += ((float)targetColor.g - currentColorGF) * COLOR_LERP;
  currentColorBF += ((float)targetColor.b - currentColorBF) * COLOR_LERP;

  currentBrilloF += ((float)targetBrillo - currentBrilloF) * BRILLO_LERP;

  // Convertir a uint8_t SOLO para display (rounding con +0.5f)
  currentColor.r = (uint8_t)(currentColorRF + 0.5f);
  currentColor.g = (uint8_t)(currentColorGF + 0.5f);
  currentColor.b = (uint8_t)(currentColorBF + 0.5f);
  currentBrillo = (uint8_t)(currentBrilloF + 0.5f);

  uint8_t displayBrillo = currentBrillo;
  if (currentBrillo > 0) {
    float norm = (float)currentBrillo / 255.0f;
    norm = powf(norm, BRILLO_EXPAND);
    displayBrillo = (uint8_t)(norm * 255.0f + 0.5f);
  }

  // ── Aplicar patrones de representación espacial al strip WS2815 ──
  if (currentPatron == 2) {
    // ── PATRON 2: VU Meter / Centro-afuera (Spatial Center-Out) ──
    // Expande la luz desde los LEDs centrales (NUM_LEDS/2) hacia los bordes según la intensidad del brillo.
    int center = NUM_LEDS / 2;
    float normBri = (float)displayBrillo / 255.0f;
    int spread = (int)(normBri * (float)center + 0.5f);
    fill_solid(leds, NUM_LEDS, CRGB::Black);
    for (int i = 0; i <= spread; i++) {
      int left = center - i;
      int right = center + i;
      if (left >= 0 && left < NUM_LEDS) leds[left] = currentColor;
      if (right >= 0 && right < NUM_LEDS) leds[right] = currentColor;
    }
    FastLED.setBrightness(displayBrillo);
  } else if (currentPatron == 3) {
    // ── PATRON 3: Partículas / Spark Percusivo ──
    // Color base en la tira + chispas brillantes en los extremos en impactos de bombo/caja
    fill_solid(leds, NUM_LEDS, currentColor);
    if (displayBrillo > 100) {
      int idx1 = random(0, 4);
      int idx2 = random(NUM_LEDS - 4, NUM_LEDS);
      leds[idx1] = CRGB::White;
      leds[idx2] = CRGB::White;
    }
    FastLED.setBrightness(displayBrillo);
  } else if (currentPatron == 4) {
    // ── PATRON 4: Dual-Zone / Espectral (Medios centro, Graves/Agudos extremos) ──
    int center = NUM_LEDS / 2;
    for (int i = 0; i < NUM_LEDS; i++) {
      float distFromCenter = fabsf((float)i - (float)center) / (float)center;
      if (distFromCenter < 0.45f) {
        leds[i] = currentColor; // Centro: Vocales / Medios
      } else {
        // Extremos: Tono más cálido/intenso
        leds[i] = CRGB(currentColor.r, currentColor.g / 2, currentColor.b / 2);
      }
    }
    FastLED.setBrightness(displayBrillo);
  } else if (currentPatron == 1) {
    // Fade pulse: modula brillo con onda triangular suavizada
    fill_solid(leds, NUM_LEDS, currentColor);
    uint16_t cyclePos = (uint16_t)((now - fadeCycleStartMs) % FADE_PERIOD_MS);
    float phase = (float)cyclePos / (float)FADE_PERIOD_MS;
    float tri = (phase < 0.5f) ? (phase * 2.0f) : ((1.0f - phase) * 2.0f);
    float eased = logEase01(tri);

    uint8_t minBri = currentBrillo / 8;
    if (minBri < 1 && currentBrillo > 0) minBri = 1;

    if (displayBrillo <= 18) {
      FastLED.setBrightness(displayBrillo);
    } else {
      uint8_t dynBri = minBri + (uint8_t)(((int)displayBrillo - (int)minBri) * (0.20f + 0.80f * eased));
      FastLED.setBrightness(dynBri);
    }
  } else {
    // Patron 0 (solido): brillo directo del lerp
    fill_solid(leds, NUM_LEDS, currentColor);
    FastLED.setBrightness(displayBrillo);
  }

  // Debug periodico: estado actual del lerp
  if (now - lastDebugMs >= DEBUG_INTERVAL_MS) {
    lastDebugMs = now;
    Serial.printf("LED  cR=%3d cG=%3d cB=%3d cBri=%3d | tR=%3d tG=%3d tB=%3d tBri=%3d p=%d\n",
                  currentColor.r, currentColor.g, currentColor.b, currentBrillo,
                  targetColor.r, targetColor.g, targetColor.b, targetBrillo, currentPatron);
  }

  // Rate-limit FastLED.show()
  if (now - lastShowMs >= SHOW_INTERVAL_MS) {
    lastShowMs = now;
    FastLED.show();
  }

  yield();
}
