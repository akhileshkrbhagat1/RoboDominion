/*
  ROBO DOMINION MASTER ESP32
  USB Serial + ESP-NOW Master
  - Website/PHP talks to ESP32 over USB serial
  - ESP32 sends status JSON every 500 ms
  - ESP32 accepts JSON/CSV commands over serial
  - ESP32 forwards match commands to all bots/towers using ESP-NOW
  - Tower enable/disable is auto-updated from bot health/state
*/

#include <WiFi.h>
#include <esp_now.h>
#include <cstring>

// =========================================================
// ESP-NOW PEERS
// =========================================================
uint8_t PEER_MACS[][6] = {
  {0x1C, 0xC3, 0xAB, 0xB3, 0x3A, 0xCC}, // red1
  {0xE0, 0x8C, 0xFE, 0x34, 0x6F, 0xC4}, // red2
  {0xE0, 0x8C, 0xFE, 0x34, 0x60, 0x3C}, // blue1
  {0xE0, 0x8C, 0xFE, 0x33, 0x30, 0xD0}, // blue2
  {0xE0, 0x8C, 0xFE, 0x32, 0xAB, 0x84}, // redTower
  {0xE0, 0x8C, 0xFE, 0x34, 0x2E, 0x90}  // blueTower
};
const size_t PEER_COUNT = sizeof(PEER_MACS) / sizeof(PEER_MACS[0]);

// =========================================================
// PACKETS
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
  char bot_id[8];
  char player[12];
  char state[12];
  uint8_t health;
  bool laser_on;
} LegacyBotTxPacket;

typedef struct __attribute__((packed)) {
  char command[16];       // MATCH_START / MATCH_STOP / MATCH_RESET / SET_SCORE / SET_TOWER / SET_UNIT / HIT / SET_TIME
  uint32_t duration_sec;
  char target_unit[12];
  uint16_t value;
  char state[12];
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
  {"red1",      "red",  "bot",   "active",   100,  100,  false, 0, 0},
  {"red2",      "red",  "bot",   "active",   100,  100,  false, 0, 0},
  {"blue1",     "blue", "bot",   "active",   100,  100,  false, 0, 0},
  {"blue2",     "blue", "bot",   "active",   100,  100,  false, 0, 0},
  {"redTower",  "red",  "tower", "disabled", 1000, 1000, false, 0, 0},
  {"blueTower", "blue", "tower", "disabled", 1000, 1000, false, 0, 0}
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

bool matchRunning = false;
uint32_t matchDurationSec = 300;
uint32_t matchRemainingSec = 300;
unsigned long lastSecondTick = 0;
unsigned long lastSerialStatusMs = 0;
String serialBuffer;

// =========================================================
// HELPERS
// =========================================================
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

void setMatchTime(uint32_t seconds) {
  if (seconds == 0) seconds = 1;
  matchDurationSec = seconds;
  matchRemainingSec = seconds;
  if (!matchRunning) lastSecondTick = millis();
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

    if (strcmp(units[i].role, "tower") == 0) {
      copySafe(units[i].state, sizeof(units[i].state), "disabled");
    } else {
      copySafe(units[i].state, sizeof(units[i].state), "active");
    }

    units[i].laser_on = false;
  }

  sendCommandToPeers("MATCH_RESET");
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

// =========================================================
// TOWER AUTO-ACTIVATION LOGIC
// BLUE TOWER RULES:
// Blue1 Active + Blue2 Active         -> Disabled
// Blue1 Dead / Reviving + Blue2 Active -> Enabled
// Blue1 Dead + Blue2 Dead             -> Enabled
// Blue1 Active + Blue2 Reviving       -> Enabled
// Blue1 Active again + Blue2 Active   -> Disabled
// Same logic is applied symmetrically for Red Tower.
// =========================================================
void updateTowerFromBotStates(const char* botTeam) {
  const char* towerId = (strcmp(botTeam, "red") == 0) ? "redTower" : "blueTower";
  UnitState* tower = findUnit(towerId);
  if (!tower) return;

  bool anyDeadOrReviving = false;
  bool allActive = true;

  for (size_t i = 0; i < UNIT_COUNT; i++) {
    if (strcmp(units[i].team, botTeam) == 0 && strcmp(units[i].role, "bot") == 0) {
      bool isDead = (units[i].health == 0) ||
                    (strcmp(units[i].state, "destroyed") == 0) ||
                    (strcmp(units[i].state, "dead") == 0) ||
                    (strcmp(units[i].state, "inactive") == 0);

      bool isReviving = (strcmp(units[i].state, "reviving") == 0);

      bool isActive = (strcmp(units[i].state, "active") == 0) && (units[i].health > 0);

      if (isDead || isReviving) {
        anyDeadOrReviving = true;
      }

      if (!isActive) {
        allActive = false;
      }
    }
  }

  if (anyDeadOrReviving) {
    if (strcmp(tower->state, "enabled") != 0) {
      copySafe(tower->state, sizeof(tower->state), "enabled");
      sendControlToPeers("SET_UNIT", tower->unit_id, tower->health, tower->state);
    }
  } else if (allActive) {
    if (strcmp(tower->state, "disabled") != 0) {
      copySafe(tower->state, sizeof(tower->state), "disabled");
      sendControlToPeers("SET_UNIT", tower->unit_id, tower->health, tower->state);
    }
  }
}

// =========================================================
// JSON STATUS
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
// SIMPLE JSON PARSING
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

// =========================================================
// COMMAND HANDLERS
// =========================================================
void handleJsonCommand(const String& line) {
  String type = jsonStringValue(line, "type");

  if (type == "command") {
    String command = jsonStringValue(line, "command");
    if (command == "MATCH_START") startMatch();
    else if (command == "MATCH_STOP") stopMatch();
    else if (command == "MATCH_RESET") resetMatch();
  }
  else if (type == "settime") {
    setMatchTime((uint32_t)jsonIntValue(line, "sec", matchDurationSec));
    sendControlToPeers("SET_TIME", "", matchDurationSec, "");
  }
  else if (type == "score") {
    setScore(jsonStringValue(line, "team"), (uint16_t)jsonIntValue(line, "value", 0));
  }
  else if (type == "tower") {
    setTowerHealth(jsonStringValue(line, "team"), (uint16_t)jsonIntValue(line, "health", 0));
  }
  else if (type == "unit") {
    setUnitState(
      jsonStringValue(line, "unit"),
      (int)jsonIntValue(line, "health", -1),
      jsonStringValue(line, "state")
    );
  }
  else if (type == "hit") {
    setLastHit(
      jsonStringValue(line, "from"),
      jsonStringValue(line, "to"),
      (uint16_t)jsonIntValue(line, "damage", 0)
    );
  }
  else if (type == "status_request") {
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
  else if (command == "SETTIME" && p1 >= 0) {
    setMatchTime((uint32_t)line.substring(p1 + 1).toInt());
  }
  else if (command == "SCORE" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    if (p2 > 0) setScore(line.substring(p1 + 1, p2), (uint16_t)line.substring(p2 + 1).toInt());
  }
  else if (command == "TOWER" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    if (p2 > 0) setTowerHealth(line.substring(p1 + 1, p2), (uint16_t)line.substring(p2 + 1).toInt());
  }
  else if (command == "UNIT" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    int p3 = line.indexOf(',', p2 + 1);
    if (p2 > 0 && p3 > 0) setUnitState(
      line.substring(p1 + 1, p2),
      line.substring(p2 + 1, p3).toInt(),
      line.substring(p3 + 1)
    );
  }
  else if (command == "HIT" && p1 >= 0) {
    int p2 = line.indexOf(',', p1 + 1);
    int p3 = line.indexOf(',', p2 + 1);
    if (p2 > 0 && p3 > 0) setLastHit(
      line.substring(p1 + 1, p2),
      line.substring(p2 + 1, p3),
      (uint16_t)line.substring(p3 + 1).toInt()
    );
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
// ESP-NOW RECEIVE CALLBACK
// =========================================================
void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  // New UnitTxPacket
  if (len == (int)sizeof(UnitTxPacket)) {
    UnitTxPacket packet;
    memcpy(&packet, data, sizeof(packet));

    packet.unit_id[sizeof(packet.unit_id) - 1] = '\0';
    packet.team[sizeof(packet.team) - 1] = '\0';
    packet.role[sizeof(packet.role) - 1] = '\0';
    packet.state[sizeof(packet.state) - 1] = '\0';
    packet.hit_from[sizeof(packet.hit_from) - 1] = '\0';
    packet.hit_to[sizeof(packet.hit_to) - 1] = '\0';

    UnitState* unit = findUnit(packet.unit_id);
    if (!unit) return;

    copySafe(unit->team,  sizeof(unit->team),  packet.team);
    copySafe(unit->role,  sizeof(unit->role),  packet.role);
    copySafe(unit->state, sizeof(unit->state), packet.state);

    unit->health = packet.health;
    if (packet.max_health > 0) unit->max_health = packet.max_health;
    unit->laser_on = packet.laser_on;
    unit->last_rx_ms = millis();
    unit->packet_seq = packet.packet_seq;

    if (packet.score_delta > 0) {
      if (strcmp(packet.team, "red") == 0)  redScore  += packet.score_delta;
      if (strcmp(packet.team, "blue") == 0) blueScore += packet.score_delta;
    }

    if (packet.hit_damage > 0 && strlen(packet.hit_from) > 0 && strlen(packet.hit_to) > 0) {
      copySafe(lastHit.from, sizeof(lastHit.from), packet.hit_from);
      copySafe(lastHit.to, sizeof(lastHit.to), packet.hit_to);
      lastHit.damage = packet.hit_damage;
      lastHit.seq = packet.packet_seq;
    }

    updateTowerFromBotStates(unit->team);
    return;
  }

  // Legacy LegacyBotTxPacket
  if (len == (int)sizeof(LegacyBotTxPacket)) {
    LegacyBotTxPacket legacy;
    memcpy(&legacy, data, sizeof(legacy));

    legacy.bot_id[sizeof(legacy.bot_id) - 1] = '\0';
    legacy.player[sizeof(legacy.player) - 1] = '\0';
    legacy.state[sizeof(legacy.state) - 1] = '\0';

    UnitState* unit = nullptr;
    if      (strcmp(legacy.bot_id, "ID1") == 0) unit = findUnit("red1");
    else if (strcmp(legacy.bot_id, "ID2") == 0) unit = findUnit("red2");
    else if (strcmp(legacy.bot_id, "ID3") == 0) unit = findUnit("blue1");
    else if (strcmp(legacy.bot_id, "ID4") == 0) unit = findUnit("blue2");

    if (!unit) return;

    copySafe(unit->state, sizeof(unit->state), legacy.state);
    unit->health = legacy.health;
    unit->max_health = 8;
    unit->laser_on = legacy.laser_on;
    unit->last_rx_ms = millis();
    unit->packet_seq++;

    updateTowerFromBotStates(unit->team);
  }
}

// =========================================================
// SETUP / LOOP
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