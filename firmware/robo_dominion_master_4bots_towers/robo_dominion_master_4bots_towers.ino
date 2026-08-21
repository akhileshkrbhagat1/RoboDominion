/*
  ROBO DOMINION MASTER ESP32
  Features:
  - USB serial command bridge for the website admin page
  - ESP-NOW receive for 4 bots + 2 towers
  - ESP-NOW send MATCH_START / MATCH_STOP / MATCH_RESET to peers
  - Serial status JSON stream every 500 ms

  Unit IDs expected by the website:
  red1, red2, blue1, blue2, redTower, blueTower
*/

#include <WiFi.h>
#include <esp_now.h>
#include <cstring>

// =========================================================
// ESP-NOW PEERS
// Replace placeholders with your actual bot/tower receiver MACs.
// =========================================================
uint8_t PEER_MACS[][6] = {
  {0x1C, 0xC3, 0xAB, 0xB3, 0x3A, 0xCC}, // bot1 / red1
  {0xE0, 0x8C, 0xFE, 0x34, 0x6F, 0xC4}, // bot2 / red2
  {0xE0, 0x8C, 0xFE, 0x34, 0x60, 0x3C}, // bot3 / blue1
  {0xE0, 0x8C, 0xFE, 0x33, 0x30, 0xD0}, // bot4 / blue2
  {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, // redTower
  {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}  // blueTower
};
const size_t PEER_COUNT = sizeof(PEER_MACS) / sizeof(PEER_MACS[0]);

// =========================================================
// PACKETS
// =========================================================
typedef struct __attribute__((packed)) {
  char unit_id[12];       // red1, red2, blue1, blue2, redTower, blueTower
  char team[8];           // red / blue
  char role[8];           // bot / tower
  char state[12];         // active / reviving / destroyed / inactive
  uint16_t health;        // current health
  uint16_t max_health;    // bot can be 8 or 100, tower can be 1000
  bool laser_on;
  char hit_from[12];      // optional last hit attacker unit ID
  char hit_to[12];        // optional last hit target unit ID
  uint16_t hit_damage;    // optional last hit damage
  uint16_t score_delta;   // optional points to add for this packet
  uint32_t packet_seq;    // increase on sender when new hit/status packet is sent
} UnitTxPacket;

// Backward compatible packet from your old one-bot sketch.
typedef struct __attribute__((packed)) {
  char bot_id[8];
  char player[12];
  char state[12];
  uint8_t health;
  bool laser_on;
} LegacyBotTxPacket;

typedef struct __attribute__((packed)) {
  char command[16];       // MATCH_START / MATCH_STOP / MATCH_RESET
  uint32_t duration_sec;
  char target_unit[12];   // optional: red1 / blueTower etc.
  uint16_t value;         // optional: health / score / damage
  char state[12];         // optional: active / reviving / destroyed
} MasterCmdPacket;

typedef struct {
  char unit_id[12];
  char team[8];
  char role[8];
  char state[12];
  uint16_t health;
  uint16_t max_health;
  bool laser_on;
  uint32_t last_rx_ms;
  uint32_t packet_seq;
} UnitState;

UnitState units[] = {
  {"red1", "red", "bot", "active", 100, 100, false, 0, 0},
  {"red2", "red", "bot", "active", 100, 100, false, 0, 0},
  {"blue1", "blue", "bot", "active", 100, 100, false, 0, 0},
  {"blue2", "blue", "bot", "active", 100, 100, false, 0, 0},
  {"redTower", "red", "tower", "active", 1000, 1000, false, 0, 0},
  {"blueTower", "blue", "tower", "active", 1000, 1000, false, 0, 0}
};
const size_t UNIT_COUNT = sizeof(units) / sizeof(units[0]);

typedef struct {
  char from[12];
  char to[12];
  uint16_t damage;
  uint32_t seq;
} HitState;

HitState lastHit = {"", "", 0, 0};
uint16_t redScore = 0;
uint16_t blueScore = 0;

// =========================================================
// MATCH / TIMER STATE
// =========================================================
bool matchRunning = false;
uint32_t matchDurationSec = 300;
uint32_t matchRemainingSec = 300;
unsigned long lastSecondTick = 0;
unsigned long lastSerialStatusMs = 0;
String serialBuffer;

// =========================================================
// HELPERS
// =========================================================
String escJson(const char* s) {
  String out;
  if (!s) return out;
  for (size_t i = 0; i < strlen(s); i++) {
    char c = s[i];
    if (c == '\\' || c == '"') out += '\\';
    out += c;
  }
  return out;
}

void copySafe(char* dest, size_t size, const char* src) {
  memset(dest, 0, size);
  if (src) strncpy(dest, src, size - 1);
}

bool isBroadcastMac(const uint8_t mac[6]) {
  for (int i = 0; i < 6; i++) {
    if (mac[i] != 0xFF) return false;
  }
  return true;
}

UnitState* findUnit(const char* unitId) {
  for (size_t i = 0; i < UNIT_COUNT; i++) {
    if (strcmp(units[i].unit_id, unitId) == 0) return &units[i];
  }
  return nullptr;
}

const char* unitIdFromPeerMac(const uint8_t* mac) {
  if (!mac) return "";
  for (size_t i = 0; i < PEER_COUNT && i < UNIT_COUNT; i++) {
    if (memcmp(mac, PEER_MACS[i], 6) == 0) return units[i].unit_id;
  }
  return "";
}

const char* normalizeIncomingUnitId(const char* rawId, const uint8_t* mac) {
  if (!rawId || strlen(rawId) == 0) return unitIdFromPeerMac(mac);
  if (strcmp(rawId, "red1") == 0 || strcmp(rawId, "ID1") == 0 || strcmp(rawId, "bot1") == 0) return "red1";
  if (strcmp(rawId, "red2") == 0 || strcmp(rawId, "ID2") == 0 || strcmp(rawId, "bot2") == 0) return "red2";
  if (strcmp(rawId, "blue1") == 0 || strcmp(rawId, "ID3") == 0 || strcmp(rawId, "bot3") == 0) return "blue1";
  if (strcmp(rawId, "blue2") == 0 || strcmp(rawId, "ID4") == 0 || strcmp(rawId, "bot4") == 0) return "blue2";
  if (strcmp(rawId, "redTower") == 0) return "redTower";
  if (strcmp(rawId, "blueTower") == 0) return "blueTower";
  const char* byMac = unitIdFromPeerMac(mac);
  return strlen(byMac) > 0 ? byMac : rawId;
}

uint16_t normalizeHealthValue(uint16_t health, uint16_t maxHealth, uint16_t outputMax) {
  if (maxHealth > 0 && maxHealth != outputMax) {
    uint32_t scaled = ((uint32_t)health * (uint32_t)outputMax + ((uint32_t)maxHealth / 2)) / (uint32_t)maxHealth;
    return (uint16_t)constrain((int)scaled, 0, (int)outputMax);
  }
  return (uint16_t)constrain((int)health, 0, (int)outputMax);
}

void sendCommandToPeers(const char* cmd) {
  MasterCmdPacket p;
  memset(&p, 0, sizeof(p));
  strncpy(p.command, cmd, sizeof(p.command) - 1);
  p.duration_sec = matchDurationSec;

  for (size_t i = 0; i < PEER_COUNT; i++) {
    if (isBroadcastMac(PEER_MACS[i])) continue;
    esp_now_send(PEER_MACS[i], (uint8_t*)&p, sizeof(p));
  }
}

void sendControlToPeers(const char* cmd, const char* targetUnit, uint16_t value, const char* state) {
  MasterCmdPacket p;
  memset(&p, 0, sizeof(p));
  strncpy(p.command, cmd, sizeof(p.command) - 1);
  p.duration_sec = matchDurationSec;
  if (targetUnit) strncpy(p.target_unit, targetUnit, sizeof(p.target_unit) - 1);
  p.value = value;
  if (state) strncpy(p.state, state, sizeof(p.state) - 1);

  for (size_t i = 0; i < PEER_COUNT; i++) {
    if (isBroadcastMac(PEER_MACS[i])) continue;
    esp_now_send(PEER_MACS[i], (uint8_t*)&p, sizeof(p));
  }
}

void startMatch() {
  matchRunning = true;
  if (matchRemainingSec == 0) matchRemainingSec = matchDurationSec;
  lastSecondTick = millis();
  sendCommandToPeers("MATCH_START");
}

void stopMatch() {
  matchRunning = false;
  sendCommandToPeers("MATCH_STOP");
}

void resetMatch() {
  matchRunning = false;
  matchRemainingSec = matchDurationSec;
  redScore = 0;
  blueScore = 0;
  copySafe(lastHit.from, sizeof(lastHit.from), "");
  copySafe(lastHit.to, sizeof(lastHit.to), "");
  lastHit.damage = 0;
  lastHit.seq = 0;

  for (size_t i = 0; i < UNIT_COUNT; i++) {
    units[i].health = units[i].max_health;
    copySafe(units[i].state, sizeof(units[i].state), "active");
    units[i].laser_on = false;
  }

  sendCommandToPeers("MATCH_RESET");
}

void setMatchTime(uint32_t seconds) {
  if (seconds == 0) seconds = 1;
  matchDurationSec = seconds;
  matchRemainingSec = seconds;
  if (!matchRunning) lastSecondTick = millis();
}

// =========================================================
// ESP-NOW RECEIVE CALLBACK
// =========================================================
void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == (int)sizeof(UnitTxPacket)) {
    UnitTxPacket packet;
    memcpy(&packet, data, sizeof(packet));
    packet.unit_id[sizeof(packet.unit_id) - 1] = '\0';
    packet.team[sizeof(packet.team) - 1] = '\0';
    packet.role[sizeof(packet.role) - 1] = '\0';
    packet.state[sizeof(packet.state) - 1] = '\0';
    packet.hit_from[sizeof(packet.hit_from) - 1] = '\0';
    packet.hit_to[sizeof(packet.hit_to) - 1] = '\0';

    const char* normalizedId = normalizeIncomingUnitId(packet.unit_id, info ? info->src_addr : nullptr);
    UnitState* unit = findUnit(normalizedId);
    if (!unit) return;

    if (strlen(packet.team) > 0) copySafe(unit->team, sizeof(unit->team), packet.team);
    if (strlen(packet.role) > 0) copySafe(unit->role, sizeof(unit->role), packet.role);
    if (strlen(packet.state) > 0) copySafe(unit->state, sizeof(unit->state), packet.state);
    unit->health = normalizeHealthValue(packet.health, packet.max_health, unit->max_health);
    unit->laser_on = packet.laser_on;
    unit->last_rx_ms = millis();
    unit->packet_seq = packet.packet_seq;

    if (packet.score_delta > 0) {
      if (strcmp(packet.team, "red") == 0) redScore += packet.score_delta;
      if (strcmp(packet.team, "blue") == 0) blueScore += packet.score_delta;
    }

    if (packet.hit_damage > 0 && strlen(packet.hit_from) > 0 && strlen(packet.hit_to) > 0) {
      copySafe(lastHit.from, sizeof(lastHit.from), packet.hit_from);
      copySafe(lastHit.to, sizeof(lastHit.to), packet.hit_to);
      lastHit.damage = packet.hit_damage;
      lastHit.seq = packet.packet_seq;
    }
    return;
  }

  if (len == (int)sizeof(LegacyBotTxPacket)) {
    LegacyBotTxPacket legacy;
    memcpy(&legacy, data, sizeof(legacy));
    legacy.bot_id[sizeof(legacy.bot_id) - 1] = '\0';
    legacy.player[sizeof(legacy.player) - 1] = '\0';
    legacy.state[sizeof(legacy.state) - 1] = '\0';

    const char* normalizedId = normalizeIncomingUnitId(legacy.bot_id, info ? info->src_addr : nullptr);
    UnitState* unit = findUnit(normalizedId);
    if (!unit) return;
    copySafe(unit->state, sizeof(unit->state), legacy.state);
    unit->health = normalizeHealthValue(legacy.health, 8, unit->max_health);
    unit->laser_on = legacy.laser_on;
    unit->last_rx_ms = millis();
    unit->packet_seq++;
  }
}

// =========================================================
// WEB JSON
// =========================================================
String unitJson(const UnitState& unit) {
  String json = "{";
  json += "\"id\":\"" + escJson(unit.unit_id) + "\",";
  json += "\"team\":\"" + escJson(unit.team) + "\",";
  json += "\"role\":\"" + escJson(unit.role) + "\",";
  json += "\"state\":\"" + escJson(unit.state) + "\",";
  json += "\"health\":" + String(unit.health) + ",";
  json += "\"maxHealth\":" + String(unit.max_health) + ",";
  json += "\"laser\":" + String(unit.laser_on ? "true" : "false") + ",";
  json += "\"lastRxMs\":" + String(unit.last_rx_ms) + ",";
  json += "\"packetSeq\":" + String(unit.packet_seq);
  json += "}";
  return json;
}

String teamJson(const char* team) {
  String json = "{";
  json += "\"score\":" + String(strcmp(team, "red") == 0 ? redScore : blueScore) + ",";
  json += "\"bots\":[";
  bool first = true;
  for (size_t i = 0; i < UNIT_COUNT; i++) {
    if (strcmp(units[i].team, team) == 0 && strcmp(units[i].role, "bot") == 0) {
      if (!first) json += ",";
      json += unitJson(units[i]);
      first = false;
    }
  }
  json += "],";
  json += "\"tower\":";
  for (size_t i = 0; i < UNIT_COUNT; i++) {
    if (strcmp(units[i].team, team) == 0 && strcmp(units[i].role, "tower") == 0) {
      json += unitJson(units[i]);
      break;
    }
  }
  json += "}";
  return json;
}

String statusJson() {
  String json = "{";
  json += "\"type\":\"status\",";
  json += "\"matchRunning\":" + String(matchRunning ? "true" : "false") + ",";
  json += "\"timeSet\":" + String(matchDurationSec) + ",";
  json += "\"timeLeft\":" + String(matchRemainingSec) + ",";
  json += "\"teams\":{";
  json += "\"red\":" + teamJson("red") + ",";
  json += "\"blue\":" + teamJson("blue");
  json += "},";
  json += "\"units\":[";
  for (size_t i = 0; i < UNIT_COUNT; i++) {
    if (i > 0) json += ",";
    json += unitJson(units[i]);
  }
  json += "],";
  json += "\"lastHit\":{";
  json += "\"from\":\"" + escJson(lastHit.from) + "\",";
  json += "\"to\":\"" + escJson(lastHit.to) + "\",";
  json += "\"damage\":" + String(lastHit.damage) + ",";
  json += "\"seq\":" + String(lastHit.seq);
  json += "}";
  json += "}";
  return json;
}

// =========================================================
// USB SERIAL COMMANDS
// =========================================================
String jsonStringValue(const String& line, const char* key) {
  String pattern = "\"" + String(key) + "\"";
  int keyIndex = line.indexOf(pattern);
  if (keyIndex < 0) return "";
  int colon = line.indexOf(':', keyIndex + pattern.length());
  if (colon < 0) return "";
  int firstQuote = line.indexOf('"', colon + 1);
  if (firstQuote < 0) return "";
  int secondQuote = line.indexOf('"', firstQuote + 1);
  if (secondQuote < 0) return "";
  return line.substring(firstQuote + 1, secondQuote);
}

long jsonIntValue(const String& line, const char* key, long fallback = 0) {
  String pattern = "\"" + String(key) + "\"";
  int keyIndex = line.indexOf(pattern);
  if (keyIndex < 0) return fallback;
  int colon = line.indexOf(':', keyIndex + pattern.length());
  if (colon < 0) return fallback;
  int start = colon + 1;
  while (start < (int)line.length() && (line[start] == ' ' || line[start] == '"')) start++;
  int end = start;
  while (end < (int)line.length() && (isDigit(line[end]) || line[end] == '-')) end++;
  return line.substring(start, end).toInt();
}

void setScore(const String& team, uint16_t value) {
  if (team == "red") redScore = value;
  if (team == "blue") blueScore = value;
  sendControlToPeers("SET_SCORE", team.c_str(), value, "");
}

void setTowerHealth(const String& team, uint16_t health) {
  UnitState* tower = findUnit(team == "red" ? "redTower" : "blueTower");
  if (!tower) return;
  tower->health = health;
  sendControlToPeers("SET_TOWER", tower->unit_id, health, tower->state);
}

void setUnitState(const String& unitId, int health, const String& stateText) {
  UnitState* unit = findUnit(unitId.c_str());
  if (!unit) return;
  if (health >= 0) unit->health = (uint16_t)health;
  if (stateText.length() > 0) copySafe(unit->state, sizeof(unit->state), stateText.c_str());
  sendControlToPeers("SET_UNIT", unit->unit_id, unit->health, unit->state);
}

void setLastHit(const String& from, const String& to, uint16_t damage) {
  copySafe(lastHit.from, sizeof(lastHit.from), from.c_str());
  copySafe(lastHit.to, sizeof(lastHit.to), to.c_str());
  lastHit.damage = damage;
  lastHit.seq++;
  sendControlToPeers("HIT", to.c_str(), damage, from.c_str());
}

void handleJsonCommand(const String& line) {
  String type = jsonStringValue(line, "type");

  if (type == "command") {
    String command = jsonStringValue(line, "command");
    if (command == "MATCH_START") startMatch();
    else if (command == "MATCH_STOP") stopMatch();
    else if (command == "MATCH_RESET") resetMatch();
  } else if (type == "settime") {
    setMatchTime((uint32_t)jsonIntValue(line, "sec", matchDurationSec));
    sendControlToPeers("SET_TIME", "", matchDurationSec, "");
  } else if (type == "score") {
    setScore(jsonStringValue(line, "team"), (uint16_t)jsonIntValue(line, "value", 0));
  } else if (type == "tower") {
    setTowerHealth(jsonStringValue(line, "team"), (uint16_t)jsonIntValue(line, "health", 0));
  } else if (type == "unit") {
    setUnitState(jsonStringValue(line, "unit"), (int)jsonIntValue(line, "health", -1), jsonStringValue(line, "state"));
  } else if (type == "hit") {
    setLastHit(jsonStringValue(line, "from"), jsonStringValue(line, "to"), (uint16_t)jsonIntValue(line, "damage", 0));
  } else if (type == "status_request") {
    Serial.println(statusJson());
    return;
  }

  Serial.println(statusJson());
}

void handleCsvCommand(const String& line) {
  int p1 = line.indexOf(',');
  String command = p1 < 0 ? line : line.substring(0, p1);
  command.toUpperCase();

  if (command == "START") startMatch();
  else if (command == "STOP") stopMatch();
  else if (command == "RESET") resetMatch();
  else if (command == "SETTIME" && p1 >= 0) setMatchTime((uint32_t)line.substring(p1 + 1).toInt());
  else if (command == "SCORE" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    if (p2 > 0) setScore(line.substring(p1 + 1, p2), (uint16_t)line.substring(p2 + 1).toInt());
  } else if (command == "TOWER" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    if (p2 > 0) setTowerHealth(line.substring(p1 + 1, p2), (uint16_t)line.substring(p2 + 1).toInt());
  } else if (command == "UNIT" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    int p3 = line.indexOf(',', p2 + 1);
    if (p2 > 0 && p3 > 0) setUnitState(line.substring(p1 + 1, p2), line.substring(p2 + 1, p3).toInt(), line.substring(p3 + 1));
  } else if (command == "HIT" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    int p3 = line.indexOf(',', p2 + 1);
    if (p2 > 0 && p3 > 0) setLastHit(line.substring(p1 + 1, p2), line.substring(p2 + 1, p3), (uint16_t)line.substring(p3 + 1).toInt());
  }

  Serial.println(statusJson());
}

void handleSerialLine(String line) {
  line.trim();
  if (!line.length()) return;
  if (line.startsWith("{")) handleJsonCommand(line);
  else handleCsvCommand(line);
}

void handleSerialInput() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      handleSerialLine(serialBuffer);
      serialBuffer = "";
    } else if (c != '\r') {
      serialBuffer += c;
      if (serialBuffer.length() > 512) serialBuffer = "";
    }
  }
}

// =========================================================
// SETUP
// =========================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
  } else {
    esp_now_register_recv_cb(onEspNowRecv);

    for (size_t i = 0; i < PEER_COUNT; i++) {
      if (isBroadcastMac(PEER_MACS[i])) continue;
      esp_now_peer_info_t peerInfo = {};
      memcpy(peerInfo.peer_addr, PEER_MACS[i], 6);
      peerInfo.channel = 0;
      peerInfo.encrypt = false;
      peerInfo.ifidx = WIFI_IF_STA;

      if (esp_now_add_peer(&peerInfo) != ESP_OK) {
        Serial.print("Failed to add peer ");
        Serial.println(i);
      }
    }
  }

  setMatchTime(matchDurationSec);
  Serial.println("Robo Dominion master ready.");
  Serial.println(statusJson());
}

// =========================================================
// LOOP
// =========================================================
void loop() {
  handleSerialInput();

  if (matchRunning) {
    unsigned long now = millis();
    if (now - lastSecondTick >= 1000) {
      lastSecondTick += 1000;
      if (matchRemainingSec > 0) {
        matchRemainingSec--;
        if (matchRemainingSec == 0) stopMatch();
      }
    }
  }

  unsigned long now = millis();
  if (now - lastSerialStatusMs >= 500) {
    lastSerialStatusMs = now;
    Serial.println(statusJson());
  }
}
