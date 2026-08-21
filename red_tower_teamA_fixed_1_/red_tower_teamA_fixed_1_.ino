#include <WiFi.h>
#include <esp_now.h>
#include <Adafruit_NeoPixel.h>
#include <math.h>
#include <string.h>

// =========================================================
// CONFIG
// =========================================================
// Team A / Red Tower
const bool BOT1 = true;

const float FREQ_BOT1 = 1500.0f;
const float FREQ_BOT2 = 2000.0f;

const float SELF_FREQ  = BOT1 ? FREQ_BOT1 : FREQ_BOT2;
const float ENEMY_FREQ = BOT1 ? FREQ_BOT2 : FREQ_BOT1;

#define UNIT_ID "redTower"
#define TEAM_ID "red"
#define ROLE_ID "tower"

// Replace with your MASTER ESP32 MAC if different
uint8_t MASTER_MAC[6] = {0x88, 0x57, 0x21, 0x2F, 0x1F, 0xF8};

// =========================================================
// PINS
// =========================================================
#define SOLAR1_PIN 34
#define SOLAR2_PIN 35
#define SOLAR3_PIN 32   // third solar sensor
#define LED_RING_PIN 26  // ring data pin

#define NUM_LEDS 16

// =========================================================
// PACKETS (match master code)
// =========================================================
typedef struct __attribute__((packed)) {
  char unit_id[12];
  char team[8];
  char role[8];
  char state[12];
  uint16_t health;
  uint16_t max_health;
  bool laser_on;
  char hit_from[12];
  char hit_to[12];
  uint16_t hit_damage;
  uint16_t score_delta;
  uint32_t packet_seq;
} UnitTxPacket;

typedef struct __attribute__((packed)) {
  char command[16];       // MATCH_START / MATCH_STOP / MATCH_RESET / SET_SCORE / SET_TOWER / SET_UNIT / HIT / SET_TIME
  uint32_t duration_sec;
  char target_unit[12];
  uint16_t value;
  char state[12];
} MasterCmdPacket;

// =========================================================
// HARDWARE / STATE
// =========================================================
Adafruit_NeoPixel strip(NUM_LEDS, LED_RING_PIN, NEO_GRB + NEO_KHZ800);

const int HEALTH_MAX = 16;       // 16 LEDs = 16 HP
int health = HEALTH_MAX;

bool matchRunning = false;
bool towerEnabled = false;
bool isDestroyed = false;
bool isTargeted = false;
bool flickerToggle = false;

unsigned long lockOnStartTime = 0;
unsigned long lastDamageTime   = 0;
unsigned long lastFlickerTime   = 0;
unsigned long lastStatusSend    = 0;

uint32_t packetSeq = 0;

// =========================================================
// TIMING
// =========================================================
const unsigned long REQUIRED_LOCK_TIME = 400;   // ms
const unsigned long DAMAGE_TICK_RATE   = 1000;  // ms between 1 HP loss
const unsigned long FLICKER_SPEED      = 35;    // ms
const unsigned long STATUS_PERIOD_MS    = 500;   // periodic status to master

// =========================================================
// SAMPLING / FREQUENCY DETECTION
// =========================================================
#define SAMPLE_FREQ 6000.0f
#define SAMPLES 120

const int SENSOR_COUNT = 3;
const int sensorPins[SENSOR_COUNT] = { SOLAR1_PIN, SOLAR2_PIN, SOLAR3_PIN };

const float DETECT_FREQS[2] = { SELF_FREQ, ENEMY_FREQ };
float coeff[2];

const float ENEMY_THRESHOLD = 300000.0f;  // tune on your hardware

float s_prev[2][SENSOR_COUNT];
float s_prev2[2][SENSOR_COUNT];

// =========================================================
// FORWARD DECLARATIONS
// =========================================================
void updateHealthVisuals();
void sendTxPacket(const char* hitFrom = "", const char* hitTo = "", uint16_t hitDamage = 0);
void resetTargetState();

// =========================================================
// HELPERS
// =========================================================
void copySafe(char* dest, size_t size, const char* src) {
  memset(dest, 0, size);
  if (src && size > 0) {
    strncpy(dest, src, size - 1);
  }
}

const char* currentStateString() {
  if (!matchRunning) return "inactive";
  if (isDestroyed) return "destroyed";
  if (!towerEnabled) return "disabled";
  return "active";
}

void setTowerEnabled(bool enabled, bool reportToMaster = true) {
  bool changed = (towerEnabled != enabled);
  towerEnabled = enabled;

  if (!towerEnabled) {
    resetTargetState();
    lastDamageTime = 0;
    flickerToggle = false;
  }

  if (changed) {
    updateHealthVisuals();
    if (reportToMaster) {
      sendTxPacket();
    }
  }
}

void showHealthRing() {
  strip.clear();

  if (health <= 0) {
    if (flickerToggle) {
      for (int i = 0; i < NUM_LEDS; i++) {
        strip.setPixelColor(i, strip.Color(255, 0, 0));
      }
    }
    strip.show();
    return;
  }

  int ledsToLight = health;
  if (ledsToLight > NUM_LEDS) ledsToLight = NUM_LEDS;

  uint32_t color;
  if (health >= 11)      color = strip.Color(0, 255, 0);
  else if (health >= 6)  color = strip.Color(255, 180, 0);
  else                   color = strip.Color(255, 0, 0);

  for (int i = 0; i < ledsToLight; i++) {
    strip.setPixelColor(i, color);
  }

  strip.show();
}

void updateHealthVisuals() {
  showHealthRing();
  Serial.print("[");
  Serial.print(UNIT_ID);
  Serial.print("] HP=");
  Serial.print(health);
  Serial.print("/");
  Serial.print(HEALTH_MAX);
  Serial.print(" State=");
  Serial.println(currentStateString());
}

void sendTxPacket(const char* hitFrom, const char* hitTo, uint16_t hitDamage) {
  UnitTxPacket pkt;
  memset(&pkt, 0, sizeof(pkt));

  strncpy(pkt.unit_id, UNIT_ID, sizeof(pkt.unit_id) - 1);
  strncpy(pkt.team, TEAM_ID, sizeof(pkt.team) - 1);
  strncpy(pkt.role, ROLE_ID, sizeof(pkt.role) - 1);
  strncpy(pkt.state, currentStateString(), sizeof(pkt.state) - 1);

  pkt.health = (uint16_t)health;
  pkt.max_health = (uint16_t)HEALTH_MAX;
  pkt.laser_on = false;

  if (hitFrom && hitFrom[0]) strncpy(pkt.hit_from, hitFrom, sizeof(pkt.hit_from) - 1);
  if (hitTo && hitTo[0]) strncpy(pkt.hit_to, hitTo, sizeof(pkt.hit_to) - 1);

  pkt.hit_damage = hitDamage;
  pkt.score_delta = 0;
  pkt.packet_seq = ++packetSeq;

  esp_now_send(MASTER_MAC, (uint8_t*)&pkt, sizeof(pkt));
  lastStatusSend = millis();
}

void resetTargetState() {
  isTargeted = false;
  lockOnStartTime = 0;
}

void setHealth(int newHealth, bool reportToMaster = true) {
  if (newHealth < 0) newHealth = 0;
  if (newHealth > HEALTH_MAX) newHealth = HEALTH_MAX;

  health = newHealth;
  isDestroyed = (health <= 0);

  if (isDestroyed) {
    resetTargetState();
    flickerToggle = false;
    towerEnabled = false;
  }

  updateHealthVisuals();
  if (reportToMaster) sendTxPacket("", "", 0);
}

void applyDamage(uint16_t damage, const char* hitFrom, bool reportHitToMaster) {
  if (!matchRunning) return;
  if (!towerEnabled) return;
  if (health <= 0) return;

  if (damage == 0) damage = 1;
  if (damage > (uint16_t)health) damage = (uint16_t)health;

  health -= damage;

  if (health <= 0) {
    health = 0;
    isDestroyed = true;
    resetTargetState();
    flickerToggle = false;
    towerEnabled = false;
  }

  updateHealthVisuals();

  if (reportHitToMaster) {
    sendTxPacket(hitFrom, UNIT_ID, damage);
  } else {
    sendTxPacket("", "", 0);
  }
}

void computeGoertzelCoefficients() {
  for (int f = 0; f < 2; f++) {
    int k = (int)(0.5f + (SAMPLES * DETECT_FREQS[f]) / SAMPLE_FREQ);
    float w = (2.0f * PI * k) / SAMPLES;
    coeff[f] = 2.0f * cosf(w);
  }
}

void sampleFrequencies(float &enemyMagAvg, float &selfMagAvg) {
  memset(s_prev, 0, sizeof(s_prev));
  memset(s_prev2, 0, sizeof(s_prev2));

  const unsigned long sampling_period_us = (unsigned long)(1000000.0f / SAMPLE_FREQ);

  for (int i = 0; i < SAMPLES; i++) {
    unsigned long start_time = micros();

    float adc[SENSOR_COUNT];
    for (int s = 0; s < SENSOR_COUNT; s++) {
      adc[s] = (float)analogRead(sensorPins[s]);
    }

    for (int f = 0; f < 2; f++) {
      for (int s = 0; s < SENSOR_COUNT; s++) {
        float val = adc[s] + coeff[f] * s_prev[f][s] - s_prev2[f][s];
        s_prev2[f][s] = s_prev[f][s];
        s_prev[f][s] = val;
      }
    }

    while ((micros() - start_time) < sampling_period_us) {
      // timing hold
    }
  }

  selfMagAvg = 0.0f;
  enemyMagAvg = 0.0f;

  for (int s = 0; s < SENSOR_COUNT; s++) {
    float selfMag =
      s_prev2[0][s] * s_prev2[0][s] +
      s_prev[0][s]  * s_prev[0][s]  -
      coeff[0] * s_prev[0][s] * s_prev2[0][s];

    float enemyMag =
      s_prev2[1][s] * s_prev2[1][s] +
      s_prev[1][s]  * s_prev[1][s]  -
      coeff[1] * s_prev[1][s] * s_prev2[1][s];

    selfMagAvg += selfMag;
    enemyMagAvg += enemyMag;
  }

  selfMagAvg /= SENSOR_COUNT;
  enemyMagAvg /= SENSOR_COUNT;
}

void handleMasterCommand(const MasterCmdPacket& cmd) {
  if (strcmp(cmd.command, "MATCH_START") == 0) {
    matchRunning = true;
    resetTargetState();
    sendTxPacket("", "", 0);
    return;
  }

  if (strcmp(cmd.command, "MATCH_STOP") == 0) {
    matchRunning = false;
    setTowerEnabled(false, false);
    resetTargetState();
    showHealthRing();
    sendTxPacket("", "", 0);
    return;
  }

  if (strcmp(cmd.command, "MATCH_RESET") == 0) {
    matchRunning = false;
    setHealth(HEALTH_MAX, false);
    setTowerEnabled(false, false);
    resetTargetState();
    sendTxPacket("", "", 0);
    return;
  }

  if (strcmp(cmd.command, "SET_TIME") == 0) {
    return;
  }

  if (strcmp(cmd.target_unit, UNIT_ID) == 0 &&
      (strcmp(cmd.command, "SET_UNIT") == 0 || strcmp(cmd.command, "SET_TOWER") == 0)) {

    if (strlen(cmd.state) > 0) {
      if (strcmp(cmd.state, "enabled") == 0 ||
          strcmp(cmd.state, "active") == 0 ||
          strcmp(cmd.state, "on") == 0) {
        setTowerEnabled(true, false);
      } else if (strcmp(cmd.state, "disabled") == 0 ||
                 strcmp(cmd.state, "inactive") == 0 ||
                 strcmp(cmd.state, "off") == 0) {
        setTowerEnabled(false, false);
      }
    } else {
      if (cmd.value == 1) setTowerEnabled(true, false);
      if (cmd.value == 0) setTowerEnabled(false, false);
    }

    if (strcmp(cmd.command, "SET_TOWER") == 0) {
      setHealth((int)cmd.value, false);
    }

    sendTxPacket("", "", 0);
    return;
  }

  if (strcmp(cmd.command, "HIT") == 0) {
    if (strncmp(cmd.target_unit, UNIT_ID, sizeof(cmd.target_unit)) == 0) {
      const char* fromUnit = (strlen(cmd.state) > 0) ? cmd.state : "blueTeam";
      applyDamage(cmd.value > 0 ? cmd.value : 1, fromUnit, false);
    }
    return;
  }
}

void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == (int)sizeof(MasterCmdPacket)) {
    MasterCmdPacket cmd;
    memcpy(&cmd, data, sizeof(cmd));
    cmd.command[sizeof(cmd.command) - 1] = '\0';
    cmd.target_unit[sizeof(cmd.target_unit) - 1] = '\0';
    cmd.state[sizeof(cmd.state) - 1] = '\0';
    handleMasterCommand(cmd);
  }
}

void setupEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
    return;
  }

  esp_now_register_recv_cb(onEspNowRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, MASTER_MAC, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;
  peerInfo.ifidx = WIFI_IF_STA;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("Failed to add master peer");
  }
}

// =========================================================
// SETUP
// =========================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(SOLAR1_PIN, INPUT);
  pinMode(SOLAR2_PIN, INPUT);
  pinMode(SOLAR3_PIN, INPUT);
  analogSetAttenuation(ADC_11db);

  strip.begin();
  strip.setBrightness(40);
  strip.show();

  computeGoertzelCoefficients();
  updateHealthVisuals();

  setupEspNow();

  Serial.println();
  Serial.println("TEAM A / RED TOWER READY");
  Serial.print("UNIT_ID = ");
  Serial.println(UNIT_ID);
  Serial.print("SELF_FREQ = ");
  Serial.println(SELF_FREQ);
  Serial.print("ENEMY_FREQ = ");
  Serial.println(ENEMY_FREQ);
  Serial.println("Solar pins: 34, 35, 26");
  Serial.println("LED ring pin: 32");
  sendTxPacket("", "", 0);
}

// =========================================================
// LOOP
// =========================================================
void loop() {
  unsigned long now = millis();

  if (now - lastStatusSend >= STATUS_PERIOD_MS) {
    sendTxPacket("", "", 0);
  }

  if (!matchRunning) {
    delay(10);
    return;
  }

  if (isDestroyed) {
    if (now - lastFlickerTime >= 250) {
      lastFlickerTime = now;
      flickerToggle = !flickerToggle;
      showHealthRing();
    }
    delay(5);
    return;
  }

  if (!towerEnabled) {
    if (isTargeted) {
      resetTargetState();
      updateHealthVisuals();
    }
    delay(5);
    return;
  }

  float selfMagAvg = 0.0f;
  float enemyMagAvg = 0.0f;

  sampleFrequencies(enemyMagAvg, selfMagAvg);

  bool enemyDetected = (enemyMagAvg > ENEMY_THRESHOLD) &&
                       (enemyMagAvg > (selfMagAvg * 1.8f));

  if (enemyDetected) {
    if (!isTargeted) {
      isTargeted = true;
      lockOnStartTime = now;
      lastFlickerTime = now;
      flickerToggle = true;
    }

    if (now - lastFlickerTime >= FLICKER_SPEED) {
      lastFlickerTime = now;
      flickerToggle = !flickerToggle;
      showHealthRing();
    }

    if ((now - lockOnStartTime) >= REQUIRED_LOCK_TIME) {
      if ((now - lastDamageTime) >= DAMAGE_TICK_RATE) {
        applyDamage(1, "blueTeam", true);
        lastDamageTime = now;
      }
    }
  } else {
    if (isTargeted) {
      resetTargetState();
      updateHealthVisuals();
    }
  }

  static unsigned long lastPrint = 0;
  if (now - lastPrint >= 300) {
    lastPrint = now;
    Serial.print("Self=");
    Serial.print(selfMagAvg, 0);
    Serial.print(" Enemy=");
    Serial.print(enemyMagAvg, 0);
    Serial.print(" Det=");
    Serial.print(enemyDetected ? "1" : "0");
    Serial.print(" HP=");
    Serial.println(health);
    Serial.print(" TowerEnabled=");
    Serial.println(towerEnabled ? "1" : "0");
  }

  delay(5);
}
