/*
 * LIFI ROBOSOCCER BOT (ID2)
 * Features:
 * - WiFi AP + Web Server + ESP-NOW (WIFI_AP_STA)
 * - ESP-NOW TX packet to master on meaningful events
 * - ESP-NOW RX commands: MATCH_START / MATCH_STOP
 * - TM1637 7-segment display on CLK=18, DIO=19
 * - Web UI with /status JSON: {health, state, match, laser}
 * - Existing Li-Fi hit detection, motor, servo, and laser control
 */

#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>
#include <ESP32Servo.h>
#include <TM1637Display.h>
#include <Adafruit_NeoPixel.h>
#include <string.h>
#include <math.h>

// =========================================================
// HARDWARE PINS
// =========================================================
#define PIN_34 34         // Solar 1
#define PIN_35 35         // Solar 2
#define LASER_PIN 25      // Laser Transmitter
#define LED_PIN 26        // WS2812 Health Ring
#define SERVO_PIN 4       // Weapon/Camera Servo
#define ARGB_PIN 12       // 4-LED ARGB strip
#define ARGB_NUM_LEDS 4

// MOTOR DRIVER PINS (L298N)
#define AIN1 33
#define AIN2 13
#define BIN1 14
#define BIN2 27

// TM1637 display
#define TM_CLK 18
#define TM_DIO 19

// =========================================================
// WIFI / WEB SERVER
// =========================================================
const char* ssid = "RoboBot_ID2";
WebServer server(80);

// =========================================================
// ESP-NOW
// =========================================================
uint8_t MASTER_MAC[] = {0x88, 0x57, 0x21, 0x2F, 0x1F, 0xF8};

typedef struct __attribute__((packed)) {
  char bot_id[8];     // "ID2"
  char player[12];    // "player2"
  char state[12];     // "active", "reviving", "inactive"
  uint8_t health;     // 0..8
  bool laser_on;
} TxPacket;

typedef struct __attribute__((packed)) {
  char command[16];   // "MATCH_START" or "MATCH_STOP"
} RxPacket;

TxPacket txPkt;

// =========================================================
// PERIPHERALS
// =========================================================
#define NUM_LEDS 8
Adafruit_NeoPixel strip(NUM_LEDS, LED_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel argbStrip(ARGB_NUM_LEDS, ARGB_PIN, NEO_GRB + NEO_KHZ800);
Servo myServo;
TM1637Display display(TM_CLK, TM_DIO);

// =========================================================
// GAME STATE
// =========================================================
int health = 8;
bool matchRunning = false;
bool matchEverStarted = false;
bool laserState = false;

bool isDestroyed = false;   // health == 0 and waiting for revive
bool isReviving = false;    // health 1..7 after death, until fully restored
bool isTargeted = false;
bool flickerToggle = false;

unsigned long lockOnStartTime = 0;
unsigned long lastDamageTime = 0;
unsigned long lastFlickerTime = 0;
unsigned long lastRegenTime = 0;

// =========================================================
// GAMEPLAY TIMERS & SETTINGS
// =========================================================
const unsigned long REQUIRED_LOCK_TIME = 400;   // Hold laser for 400 ms to start damage
const unsigned long DAMAGE_TICK_RATE   = 800;    // Time between damage points
const unsigned long FLICKER_SPEED      = 35;
const unsigned long PARTIAL_REGEN_TIME = 2000;   // Regen 1 HP while safe
const unsigned long FULL_REVIVE_TIME   = 3000;   // Regen 1 HP while destroyed

// =========================================================
// LIFI SETTINGS
// =========================================================
#define FREQUENCY 1500
#define RESOLUTION 8
#define SAMPLING_FREQ 6000.0
#define SAMPLES 120

const float TARGET_FREQS[2] = {1500.0, 2000.0};
float coeff[2];

const float THRESHOLD_ID1 = 500000.0;
const float THRESHOLD_ID2 = 300000.0;

unsigned long displaySwitchTimer = 0;
bool showPlayerID = false;

// =========================================================
// ARGB LED ANIMATION
// =========================================================
unsigned long argbLastUpdate = 0;
uint16_t argbAnimOffset = 0;

void setArgbAll(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < ARGB_NUM_LEDS; i++) {
    argbStrip.setPixelColor(i, argbStrip.Color(r, g, b));
  }
  argbStrip.show();
}

uint8_t scale8(uint8_t value, uint8_t scale) {
  return (uint16_t(value) * uint16_t(scale)) / 255;
}

void showArgbIdle() {
  uint8_t level = 16 + (uint8_t)((sin(millis() / 550.0) + 1.0) * 60.0);
  setArgbAll(0, scale8(level, 120), level);
}

void showArgbRunning() {
  argbStrip.clear();
  for (int i = 0; i < ARGB_NUM_LEDS; i++) {
    int pos = (i + (argbAnimOffset % ARGB_NUM_LEDS)) % ARGB_NUM_LEDS;
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;

    if (pos == 0) {
      g = 255; b = 40;
    } else if (pos == 1) {
      g = 180; b = 20;
    } else if (pos == 2) {
      g = 70; b = 10;
    } else {
      g = 10; b = 5;
    }

    argbStrip.setPixelColor(i, argbStrip.Color(r, g, b));
  }
  argbStrip.show();
  argbAnimOffset++;
}

void showArgbReviving() {
  uint8_t level = 40 + (uint8_t)((sin(millis() / 220.0) + 1.0) * 90.0);
  setArgbAll(level, scale8(level, 110), 0);
}

void showArgbDestroyed() {
  uint8_t level = 30 + (uint8_t)((sin(millis() / 150.0) + 1.0) * 110.0);
  setArgbAll(level, 0, 0);
}

void updateArgbAnimation() {
  setArgbAll(255, 0, 0);   // Constant Red
}

// =========================================================
// WEB UI
// =========================================================
const char webpage[] PROGMEM = R"rawliteral(


<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no, viewport-fit=cover">
  <meta name="format-detection" content="telephone=no">
  <style>
    html, body {
      width: 100%;
      height: 100%;
      margin: 0;
      overflow: hidden;
      overscroll-behavior: none;
      -webkit-text-size-adjust: 100%;
      text-size-adjust: 100%;
      -webkit-user-select: none;
      user-select: none;
      -webkit-touch-callout: none;
      touch-action: none;
    }

    button, input, textarea, select, a {
      -webkit-tap-highlight-color: transparent;
      touch-action: manipulation;
    }

    .login-field input {
      font-size: 16px;
    }

  :root {
    --bg: #080812;
    --panel: rgba(255,255,255,0.06);
    --panel-border: rgba(255,255,255,0.10);
    --text: #eaf2ff;
    --muted: #9aa3b2;
    --green: #00ff88;
    --amber: #ffcc33;
    --red: #ff3b3b;
    --cyan: #00d9ff;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  .rb-root {
    background: radial-gradient(circle at top, #12122a 0%, #080812 60%);
    color: var(--text);
    font-family: "Segoe UI", Tahoma, Arial, sans-serif;
    border-radius: 18px;
    min-height: 520px;
    position: relative;
    overflow: hidden;
    width: 100%;
    user-select: none;
  }

  /* ── LOGIN ── */
  #loginScreen {
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    min-height: 520px;
    padding: 32px 20px;
  }
  .login-logo {
    font-size: clamp(28px, 6vw, 38px);
    font-weight: 900;
    letter-spacing: 3px;
    color: var(--cyan);
    text-shadow: 0 0 20px rgba(0,217,255,0.6);
    margin-bottom: 6px;
  }
  .login-sub {
    font-size: 11px;
    letter-spacing: 2px;
    color: var(--muted);
    text-transform: uppercase;
    margin-bottom: 36px;
  }
  .login-card {
    background: rgba(255,255,255,0.05);
    border: 1px solid rgba(255,255,255,0.10);
    border-radius: 18px;
    padding: 28px 28px 24px;
    width: 100%;
    max-width: 340px;
  }
  .login-field {
    margin-bottom: 16px;
  }
  .login-field label {
    display: block;
    font-size: 10px;
    letter-spacing: 1.4px;
    color: var(--muted);
    text-transform: uppercase;
    margin-bottom: 7px;
  }
  .login-field input {
    width: 100%;
    background: rgba(255,255,255,0.07);
    border: 1px solid rgba(255,255,255,0.12);
    border-radius: 10px;
    color: var(--text);
    font-size: 15px;
    padding: 11px 14px;
    outline: none;
    font-family: inherit;
    transition: border-color 0.2s;
  }
  .login-field input:focus {
    border-color: rgba(0,217,255,0.55);
    box-shadow: 0 0 0 3px rgba(0,217,255,0.1);
  }
  .login-field input::placeholder { color: rgba(255,255,255,0.2); }
  .login-btn {
    width: 100%;
    padding: 13px 0;
    border-radius: 12px;
    border: none;
    background: linear-gradient(135deg, #0a8fc7, #005f99);
    color: #fff;
    font-size: 15px;
    font-weight: 800;
    letter-spacing: 1.5px;
    cursor: pointer;
    margin-top: 4px;
    transition: opacity 0.15s, transform 0.1s;
    -webkit-tap-highlight-color: transparent;
  }
  .login-btn:active { transform: scale(0.97); opacity: 0.88; }
  .login-error {
    color: var(--red);
    font-size: 12px;
    text-align: center;
    margin-top: 12px;
    min-height: 16px;
    letter-spacing: 0.5px;
  }
  .login-shake { animation: shake 0.35s ease; }
  @keyframes shake {
    0%,100%{transform:translateX(0)}
    20%{transform:translateX(-8px)}
    40%{transform:translateX(8px)}
    60%{transform:translateX(-6px)}
    80%{transform:translateX(6px)}
  }
  .lock-icon {
    font-size: 36px;
    margin-bottom: 20px;
    filter: drop-shadow(0 0 10px rgba(0,217,255,0.4));
  }

  /* ── CONTROLLER ── */
  #controlScreen { display: none; padding: 12px 14px 16px; }
  .rb-header {
    display: flex;
    align-items: center;
    justify-content: center;
    position: relative;
    margin-bottom: 10px;
  }
  .rb-title {
    font-size: clamp(18px, 4vw, 26px);
    font-weight: 800;
    letter-spacing: 2px;
    color: var(--cyan);
    text-shadow: 0 0 14px rgba(0,217,255,0.6);
  }
  .logout-btn {
    position: absolute;
    right: 0;
    background: rgba(255,255,255,0.06);
    border: 1px solid rgba(255,255,255,0.12);
    border-radius: 8px;
    color: var(--muted);
    font-size: 11px;
    font-weight: 700;
    padding: 5px 10px;
    cursor: pointer;
    letter-spacing: 0.8px;
    -webkit-tap-highlight-color: transparent;
    transition: color 0.15s, border-color 0.15s;
  }
  .logout-btn:hover { color: var(--red); border-color: rgba(255,59,59,0.4); }

  .rb-wrap.destroyed::before {
    content: "";
    position: absolute;
    inset: 0;
    background: rgba(255,0,0,0.15);
    pointer-events: none;
    animation: rbpulse 0.9s infinite ease-in-out;
    z-index: 5;
    border-radius: 18px;
  }
  @keyframes rbpulse { 0%,100%{opacity:.25} 50%{opacity:.8} }

  .rb-body {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: 12px;
    align-items: start;
  }
  @media (max-width: 540px) { .rb-body { grid-template-columns: 1fr; } }
  .rb-card {
    background: var(--panel);
    border: 1px solid var(--panel-border);
    border-radius: 14px;
    padding: 10px 12px;
  }
  .rb-section-label {
    font-size: 9px;
    letter-spacing: 1.6px;
    color: var(--muted);
    text-transform: uppercase;
    margin-bottom: 8px;
  }
  .stat-row { display: grid; grid-template-columns: 1fr 1fr 1fr; gap: 6px; margin-bottom: 10px; }
  .stat-cell { background: rgba(255,255,255,0.05); border: 1px solid rgba(255,255,255,0.07); border-radius: 10px; padding: 7px 4px; text-align: center; }
  .stat-cell .lbl { font-size: 8px; letter-spacing:1px; color:var(--muted); text-transform:uppercase; margin-bottom:2px; }
  .stat-cell .val { font-size: clamp(12px, 3vw, 16px); font-weight: 800; }
  .health-bar-wrap { margin-bottom: 10px; }
  .health-top { display:flex; justify-content:space-between; align-items:center; margin-bottom:4px; }
  .health-top .lbl { font-size:9px; letter-spacing:1.4px; color:var(--muted); text-transform:uppercase; }
  .health-top .hnum { font-size: clamp(16px, 4vw, 22px); font-weight: 900; }
  .bar { width:100%; height:11px; background:rgba(255,255,255,0.10); border-radius:999px; overflow:hidden; border:1px solid rgba(255,255,255,0.07); }
  .bar-fill { height:100%; border-radius:999px; transition:width 180ms linear; background:linear-gradient(90deg,#00ff88,#00d9ff); }
  .d-pad { display: grid; grid-template-areas: ". up ." "left center right" ". down ."; gap: clamp(6px,2vw,12px); justify-content: center; margin-top: 4px; }
  #rb-fwd  { grid-area: up; }
  #rb-bwd  { grid-area: down; }
  #rb-left { grid-area: left; }
  #rb-right{ grid-area: right; }
  #rb-stop { grid-area: center; background: rgba(30,30,50,0.9) !important; }
  .dpad-btn {
    width: clamp(60px,14vw,82px); height: clamp(60px,14vw,82px);
    border: 2px solid rgba(0,217,255,0.3); border-radius: 13px;
    color: #fff; font-size: clamp(16px,4vw,22px); font-weight: 800;
    background: linear-gradient(145deg, #1b1b2e, #111122);
    cursor: pointer; display: flex; align-items: center; justify-content: center;
    transition: transform 0.08s, border-color 0.08s;
    -webkit-tap-highlight-color: transparent;
  }
  .dpad-btn:active, .dpad-btn.pressed { transform: scale(0.93); border-color: rgba(0,217,255,0.9); box-shadow: 0 0 14px rgba(0,217,255,0.4); }
  .servo-angle-display { font-size: clamp(26px,6vw,36px); font-weight: 900; color: var(--cyan); text-shadow: 0 0 12px rgba(0,217,255,0.5); text-align: center; margin-bottom: 2px; }
  .servo-btns { display: grid; grid-template-columns: 1fr auto 1fr; gap: 8px; align-items: center; margin-top: 10px; }
  .servo-btn {
    padding: clamp(10px,3vw,16px) 0;
    border: 2px solid rgba(0,217,255,0.35); border-radius: 12px;
    color: #fff; font-size: clamp(14px,3.5vw,20px); font-weight: 900;
    background: linear-gradient(145deg, #1b1b2e, #111122);
    cursor: pointer; transition: transform 0.08s, border-color 0.08s; text-align: center;
    -webkit-tap-highlight-color: transparent;
  }
  .servo-btn:active, .servo-btn.pressed { transform: scale(0.95); border-color: var(--cyan); box-shadow: 0 0 12px rgba(0,217,255,0.35); }
  .center-btn { background: rgba(0,217,255,0.1); border: 1px solid rgba(0,217,255,0.3); color: var(--cyan); border-radius: 8px; padding: 5px 10px; font-size: 10px; font-weight: 700; cursor: pointer; letter-spacing: 0.5px; -webkit-tap-highlight-color: transparent; }
  .servo-track-wrap { display: flex; justify-content: space-between; align-items: center; margin-top: 10px; font-size: 10px; color: var(--muted); gap: 6px; }
  .servo-track { flex: 1; height: 4px; background: rgba(255,255,255,0.10); border-radius: 999px; position: relative; }
  .servo-track-fill { position: absolute; left: 0; top: 0; height: 100%; background: var(--cyan); border-radius: 999px; transition: width 0.15s; width: 62.5%; }
  .laser-btn { width: 100%; padding: clamp(14px,4vw,22px) 0; border-radius: 999px; border: 2px solid rgba(255,59,59,0.9); color: white; font-size: clamp(16px,4vw,22px); font-weight: 900; background: linear-gradient(145deg, #8a0303, #4f0000); cursor: pointer; transition: transform 0.08s, box-shadow 0.12s; letter-spacing: 1.5px; -webkit-tap-highlight-color: transparent; }
  .laser-btn:active, .laser-btn.firing { transform: scale(0.97); box-shadow: 0 0 28px rgba(255,0,0,0.6); border-color: #ff6666; }
  .quick-tip { font-size: 9px; color: var(--muted); text-align: center; margin-top: 5px; letter-spacing: 0.8px; }
  .state-active   { color: var(--green); }
  .state-reviving { color: var(--amber); }
  .state-inactive { color: #b0b7c4; }
  .match-running  { color: var(--green); }
  .match-stopped  { color: var(--red); }
  .laser-on  { color: var(--red); }
  .laser-off { color: var(--muted); }
</style>
</head>
<body>

<div class="rb-root" id="rbRoot">

  <!-- LOGIN SCREEN -->
  <div id="loginScreen">
    <div class="lock-icon"></div>
    <div class="login-logo">ROBOT ID2</div>
    <div class="login-sub">Secure Access Required</div>
    <div class="login-card" id="loginCard">
      <div class="login-field">
        <label>Username</label>
        <input type="text" id="loginUser" placeholder="Enter username" autocomplete="off" autocapitalize="off" />
      </div>
      <div class="login-field">
        <label>Password</label>
        <input type="password" id="loginPass" placeholder="Enter password" autocomplete="off" />
      </div>
      <button class="login-btn" onclick="doLogin()">AUTHENTICATE</button>
      <div class="login-error" id="loginError"></div>
    </div>
  </div>

  <!-- CONTROLLER SCREEN -->
  <div id="controlScreen">
    <div class="rb-header">
      <div class="rb-title">ROBOT ID2</div>
      <button class="logout-btn" onclick="doLogout()">LOGOUT</button>
    </div>
    <div class="rb-body">
      <div>
        <div class="rb-card" style="margin-bottom:10px;">
          <div class="rb-section-label">Status</div>
          <div class="health-bar-wrap">
            <div class="health-top">
              <span class="lbl">Health</span>
              <span class="hnum"><span id="healthValue">8</span>/8</span>
            </div>
            <div class="bar"><div id="healthBar" class="bar-fill" style="width:100%"></div></div>
          </div>
          <div class="stat-row">
            <div class="stat-cell"><div class="lbl">State</div><div class="val state-active" id="stateVal">active</div></div>
            <div class="stat-cell"><div class="lbl">Match</div><div class="val match-stopped" id="matchVal">stopped</div></div>
            <div class="stat-cell"><div class="lbl">Laser</div><div class="val laser-off" id="laserVal">OFF</div></div>
          </div>
        </div>
        <div class="rb-card">
          <div class="rb-section-label">Movement</div>
          <div class="d-pad">
            <button class="dpad-btn" id="rb-fwd"
              onmousedown="rb_cmd('F');this.classList.add('pressed')" onmouseup="rb_cmd('S');this.classList.remove('pressed')"
              ontouchstart="rb_cmd('F');this.classList.add('pressed')" ontouchend="rb_cmd('S');this.classList.remove('pressed')">UP</button>
            <button class="dpad-btn" id="rb-left"
              onmousedown="rb_cmd('L');this.classList.add('pressed')" onmouseup="rb_cmd('S');this.classList.remove('pressed')"
              ontouchstart="rb_cmd('L');this.classList.add('pressed')" ontouchend="rb_cmd('S');this.classList.remove('pressed')">LEFT</button>
            <button class="dpad-btn" id="rb-stop"
              onmousedown="rb_cmd('S')" ontouchstart="rb_cmd('S')">STOP</button>
            <button class="dpad-btn" id="rb-right"
              onmousedown="rb_cmd('R');this.classList.add('pressed')" onmouseup="rb_cmd('S');this.classList.remove('pressed')"
              ontouchstart="rb_cmd('R');this.classList.add('pressed')" ontouchend="rb_cmd('S');this.classList.remove('pressed')">RIGHT</button>
            <button class="dpad-btn" id="rb-bwd"
              onmousedown="rb_cmd('B');this.classList.add('pressed')" onmouseup="rb_cmd('S');this.classList.remove('pressed')"
              ontouchstart="rb_cmd('B');this.classList.add('pressed')" ontouchend="rb_cmd('S');this.classList.remove('pressed')">BACK</button>
          </div>
          <div class="quick-tip">Hold to move Release to stop</div>
        </div>
      </div>
      <div>
        <div class="rb-card" style="margin-bottom:10px;">
          <div class="rb-section-label">Turet</div>
          <div class="servo-angle-display" id="servoDisplay">90</div>
          <div style="text-align:center;font-size:9px;color:var(--muted);letter-spacing:1px;">CURRENT ANGLE</div>
          <div class="servo-btns">
            <button class="servo-btn" id="servoLeft"
              onmousedown="startServo(-1);this.classList.add('pressed')" onmouseup="stopServo();this.classList.remove('pressed')" onmouseleave="stopServo();this.classList.remove('pressed')"
              ontouchstart="startServo(-1);this.classList.add('pressed')" ontouchend="stopServo();this.classList.remove('pressed')">UP</button>
            <div style="text-align:center;">
              <div style="color:var(--muted);font-size:9px;margin-bottom:4px;">40 to 20</div>
              <button class="center-btn" onclick="resetServo()">CENTER</button>
            </div>
            <button class="servo-btn" id="servoRight"
              onmousedown="startServo(1);this.classList.add('pressed')" onmouseup="stopServo();this.classList.remove('pressed')" onmouseleave="stopServo();this.classList.remove('pressed')"
              ontouchstart="startServo(1);this.classList.add('pressed')" ontouchend="stopServo();this.classList.remove('pressed')">DOWN</button>
          </div>
          <div class="servo-track-wrap">
            <span>40</span>
            <div class="servo-track"><div class="servo-track-fill" id="servoTrack"></div></div>
            <span>120</span>
          </div>
        </div>
        <div class="rb-card">
          <div class="rb-section-label">Weapon</div>
          <button class="laser-btn" id="laserBtn"
            onmousedown="rb_cmd('LASER_ON');this.classList.add('firing')" onmouseup="rb_cmd('LASER_OFF');this.classList.remove('firing')"
            ontouchstart="rb_cmd('LASER_ON');this.classList.add('firing')" ontouchend="rb_cmd('LASER_OFF');this.classList.remove('firing')">
            FIRE LASER
          </button>
          <div class="quick-tip">Hold to fire Release to stop</div>
        </div>
      </div>
    </div>
  </div>

</div>

<script>
  var CREDENTIALS = { username: "admin", password: "robo12" };
  var statusTimer = null;
  var servoVal = 90;
  var servoInterval = null;

  // Block pinch zoom, double-tap zoom, and gesture zoom on mobile browsers
  (function blockMobileZoom() {
    const stop = function(e) { e.preventDefault(); };

    document.addEventListener('gesturestart', stop, { passive: false });
    document.addEventListener('gesturechange', stop, { passive: false });
    document.addEventListener('gestureend', stop, { passive: false });
    document.addEventListener('dblclick', stop, { passive: false });

    document.addEventListener('touchmove', function(e) {
      if (e.touches && e.touches.length > 1) e.preventDefault();
    }, { passive: false });
  })();

  function fireLaser(on) {
    var btn = document.getElementById('laserBtn');
    if (btn) btn.classList.toggle('firing', on);
    rb_cmd(on ? 'LASER_ON' : 'LASER_OFF');
  }

  document.addEventListener('keydown', function(e) {
    var tag = document.activeElement && document.activeElement.tagName
      ? document.activeElement.tagName.toLowerCase()
      : '';

    if (tag === 'input' || tag === 'textarea' || tag === 'select') return;
    if (e.repeat) return;

    switch (e.key.toLowerCase()) {
      case 'w':
        e.preventDefault();
        rb_cmd('F');
        break;
      case 'a':
        e.preventDefault();
        rb_cmd('L');
        break;
      case 's':
        e.preventDefault();
        rb_cmd('B');
        break;
      case 'd':
        e.preventDefault();
        rb_cmd('R');
        break;
      case ' ':
        e.preventDefault();
        fireLaser(true);
        break;
      case 'arrowup':
        e.preventDefault();
        startServo(-1);
        break;
      case 'arrowdown':
        e.preventDefault();
        startServo(1);
        break;
    }
  });

  document.addEventListener('keyup', function(e) {
    var tag = document.activeElement && document.activeElement.tagName
      ? document.activeElement.tagName.toLowerCase()
      : '';

    if (tag === 'input' || tag === 'textarea' || tag === 'select') return;

    switch (e.key.toLowerCase()) {
      case 'w':
      case 'a':
      case 's':
      case 'd':
        e.preventDefault();
        rb_cmd('S');
        break;
      case ' ':
        e.preventDefault();
        fireLaser(false);
        break;
      case 'arrowup':
      case 'arrowdown':
        e.preventDefault();
        stopServo();
        break;
    }
  });

  window.addEventListener('blur', function() {
    rb_cmd('S');
    fireLaser(false);
    stopServo();
  });


  function doLogin() {
    var u = document.getElementById('loginUser').value.trim();
    var p = document.getElementById('loginPass').value;
    var err = document.getElementById('loginError');
    var card = document.getElementById('loginCard');

    if (u === CREDENTIALS.username && p === CREDENTIALS.password) {
      err.textContent = '';
      document.getElementById('loginScreen').style.display = 'none';
      document.getElementById('controlScreen').style.display = 'block';
      statusTimer = setInterval(refreshStatus, 400);
      refreshStatus();
    } else {
      err.textContent = u === '' ? 'Please enter your username.' :
                        p === '' ? 'Please enter your password.' :
                        'Incorrect username or password.';
      card.classList.remove('login-shake');
      void card.offsetWidth;
      card.classList.add('login-shake');
      document.getElementById('loginPass').value = '';
    }
  }

  function doLogout() {
    clearInterval(statusTimer);
    statusTimer = null;
    document.getElementById('controlScreen').style.display = 'none';
    document.getElementById('loginScreen').style.display = 'flex';
    document.getElementById('loginUser').value = '';
    document.getElementById('loginPass').value = '';
    document.getElementById('loginError').textContent = '';
  }

  document.getElementById('loginPass').addEventListener('keydown', function(e) {
    if (e.key === 'Enter') doLogin();
  });
  document.getElementById('loginUser').addEventListener('keydown', function(e) {
    if (e.key === 'Enter') document.getElementById('loginPass').focus();
  });

  function rb_cmd(a) {
    fetch('/action?a=' + encodeURIComponent(a), { cache: 'no-store' });
  }

  function updateServoDisplay() {
    document.getElementById('servoDisplay').textContent = servoVal + '°';
    document.getElementById('servoTrack').style.width = ((servoVal - 40) / 80 * 100) + '%';
    fetch('/servo?v=' + encodeURIComponent(servoVal), { cache: 'no-store' });
  }

  function startServo(dir) {
    stopServo();
    servoVal = Math.max(40, Math.min(120, servoVal + dir));
    updateServoDisplay();
    servoInterval = setInterval(function() {
      servoVal = Math.max(40, Math.min(120, servoVal + dir));
      updateServoDisplay();
    }, 150);
  }

  function stopServo() {
    clearInterval(servoInterval);
    servoInterval = null;
  }

  function resetServo() {
    servoVal = 90;
    updateServoDisplay();
  }

  function healthColor(h) {
    if (h <= 0) return '#ff3b3b';
    if (h <= 2) return '#ff6b6b';
    if (h <= 5) return '#ffcc33';
    return '#00ff88';
  }

  function setC(el, all, cls) {
    all.forEach(c => el.classList.remove(c));
    el.classList.add(cls);
  }

  async function refreshStatus() {
    try {
      var r = await fetch('/status', { cache: 'no-store' });
      var s = await r.json();
      var health = Number(s.health || 0);
      var state = String(s.state || 'inactive');
      var match = String(s.match || 'stopped');
      var laser = !!s.laser;

      document.getElementById('healthValue').textContent = health;
      var bar = document.getElementById('healthBar');
      bar.style.width = (health * 12.5) + '%';
      bar.style.background = 'linear-gradient(90deg,' + healthColor(health) + ',#00d9ff)';

      var sv = document.getElementById('stateVal');
      sv.textContent = state;
      setC(sv, ['state-active','state-reviving','state-inactive'],
        state==='active'?'state-active':state==='reviving'?'state-reviving':'state-inactive');

      var mv = document.getElementById('matchVal');
      mv.textContent = match;
      setC(mv, ['match-running','match-stopped'], match==='running'?'match-running':'match-stopped');

      var lv = document.getElementById('laserVal');
      lv.textContent = laser ? 'ON' : 'OFF';
      setC(lv, ['laser-on','laser-off'], laser?'laser-on':'laser-off');

      document.getElementById('rbRoot').classList.toggle('destroyed', health === 0);
    } catch(e) {}
  }
</script>



</body>
</html>
)rawliteral";



// =========================================================
// DISPLAY HELPERS
// =========================================================
uint8_t charToSeg(char c) {
  switch (c) {
    case '0': return 0x3F;
    case '1': return 0x06;
    case '2': return 0x5B;
    case '3': return 0x4F;
    case '4': return 0x66;
    case '5': return 0x6D;
    case '6': return 0x7D;
    case '7': return 0x07;
    case '8': return 0x7F;
    case '9': return 0x6F;
    case 'A': case 'a': return 0x77;
    case 'B': case 'b': return 0x7C;
    case 'C': case 'c': return 0x39;
    case 'D': case 'd': return 0x5E;
    case 'E': case 'e': return 0x79;
    case 'F': case 'f': return 0x71;
    case 'G': case 'g': return 0x3D;
    case 'H': case 'h': return 0x76;
    case 'I': case 'i': return 0x06;
    case 'L': case 'l': return 0x38;
    case 'M': case 'm': return 0x54;
    case 'N': case 'n': return 0x54;
    case 'O': case 'o': return 0x3F;
    case 'P': case 'p': return 0x73;
    case 'R': case 'r': return 0x50;
    case 'S': case 's': return 0x6D;
    case 'T': case 't': return 0x78;
    case 'U': case 'u': return 0x3E;
    case 'V': case 'v': return 0x1C;
    case 'Y': case 'y': return 0x6E;
    case ' ': return 0x00;
    default:  return 0x00;
  }
}

void showText4(const char *txt) {
  uint8_t segs[4] = {0, 0, 0, 0};
  for (int i = 0; i < 4; i++) {
    char c = (i < (int)strlen(txt)) ? txt[i] : ' ';
    segs[i] = charToSeg(c);
  }
  display.setSegments(segs);
}

void showBlank() {
  uint8_t segs[4] = {0, 0, 0, 0};
  display.setSegments(segs);
}

void updateDisplay() {

  if (!matchRunning && !matchEverStarted) {
    showText4("LIVE");
    return;
  }

  if (!matchRunning) {
    showText4("STOP");
    return;
  }

  if (isDestroyed) {
    showText4("dEAd");
    return;
  }

  if (isReviving) {
    showText4("rEU ");
    return;
  }

  if (millis() - displaySwitchTimer > 2000) {
    displaySwitchTimer = millis();
    showPlayerID = !showPlayerID;
  }

  if (showPlayerID) {

    // ID2
    uint8_t segs[4];
    segs[0] = charToSeg('B');
    segs[1] = charToSeg('O');
    segs[2] = charToSeg('T');
    segs[3] = charToSeg('2');
    display.setSegments(segs);

  } else {

    int healthPercent = (health * 100) / 8;

    display.showNumberDec(healthPercent, false);

  }
}

// =========================================================
// STATUS / ESP-NOW PACKETS
// =========================================================
String currentStateString() {
  if (!matchRunning) return "inactive";
  if (isDestroyed) return "inactive";
  if (isReviving) return "reviving";
  return "active";
}

void sendTxPacket() {
  static int lastHealth = -1;
  static String lastState = "";
  static bool lastMatch = false;
  static bool lastLaser = false;

  String st = currentStateString();

  if (lastHealth == health &&
      lastState == st &&
      lastMatch == matchRunning &&
      lastLaser == laserState) {
    return;
  }

  memset(&txPkt, 0, sizeof(txPkt));
  strncpy(txPkt.bot_id, "ID2", sizeof(txPkt.bot_id) - 1);
  strncpy(txPkt.player, "player2", sizeof(txPkt.player) - 1);
  strncpy(txPkt.state, st.c_str(), sizeof(txPkt.state) - 1);
  txPkt.health = (uint8_t)health;
  txPkt.laser_on = laserState;

  esp_now_send(MASTER_MAC, (uint8_t*)&txPkt, sizeof(txPkt));

  lastHealth = health;
  lastState = st;
  lastMatch = matchRunning;
  lastLaser = laserState;
}

// =========================================================
// MOTOR / LASER HELPERS
// =========================================================
void stopMotors() {
  digitalWrite(AIN1, LOW); digitalWrite(AIN2, LOW);
  digitalWrite(BIN1, LOW); digitalWrite(BIN2, LOW);
}

void forceLaserOff() {
  ledcWrite(LASER_PIN, 0);
  laserState = false;
}

void processCommand(String cmd) {
  if (!matchRunning || isDestroyed) {
    stopMotors();
    forceLaserOff();
    return;
  }

  if (cmd == "F") {
    digitalWrite(AIN1, LOW); digitalWrite(AIN2, HIGH);
    digitalWrite(BIN1, LOW); digitalWrite(BIN2, HIGH);
  } else if (cmd == "B") {
    digitalWrite(AIN1, HIGH); digitalWrite(AIN2, LOW);
    digitalWrite(BIN1, HIGH); digitalWrite(BIN2, LOW);
  } else if (cmd == "L") {
    digitalWrite(AIN1, LOW); digitalWrite(AIN2, HIGH);
    digitalWrite(BIN1, HIGH); digitalWrite(BIN2, LOW);
  } else if (cmd == "R") {
    digitalWrite(AIN1, HIGH); digitalWrite(AIN2, LOW);
    digitalWrite(BIN1, LOW); digitalWrite(BIN2, HIGH);
  } else if (cmd == "S") {
    stopMotors();
  } else if (cmd == "LASER_ON") {
    ledcWrite(LASER_PIN, 127);
    laserState = true;
    sendTxPacket();
  } else if (cmd == "LASER_OFF") {
    ledcWrite(LASER_PIN, 0);
    laserState = false;
    sendTxPacket();
  }
}

// =========================================================
// WEB HANDLERS
// =========================================================
void handleRoot() {
  server.send(200, "text/html", webpage);
}

void handleAction() {
  if (server.hasArg("a")) {
    processCommand(server.arg("a"));
  }
  server.send(200, "text/plain", "OK");
}

void handleHealth() {
  server.send(200, "text/plain", String(health));
}

void handleStatus() {
  String json = "{";
  json += "\"health\":" + String(health) + ",";
  json += "\"state\":\"" + currentStateString() + "\",";
  json += "\"match\":\"" + String(matchRunning ? "running" : "stopped") + "\",";
  json += "\"laser\":" + String(laserState ? "true" : "false");
  json += "}";
  server.send(200, "application/json", json);
}

void handleServo() {
  if (server.hasArg("v")) {
    if (matchRunning && !isDestroyed) {
      int pos = server.arg("v").toInt();
      pos = constrain(pos, 40, 120);
      myServo.write(pos);
    }
  }
  server.send(200, "text/plain", "OK");
}

// =========================================================
// HEALTH LEDS
// =========================================================
void updateHealthLEDs(bool forceGreen = false) {
  strip.clear();

  if (health > 0) {
    uint32_t activeColor;
    if (forceGreen) activeColor = strip.Color(0, 255, 0);
    else if (health >= 7) activeColor = strip.Color(0, 255, 0);
    else if (health >= 5) activeColor = strip.Color(255, 255, 0);
    else if (health >= 3) activeColor = strip.Color(255, 128, 0);
    else activeColor = strip.Color(255, 0, 0);

    for (int i = 0; i < health && i < NUM_LEDS; i++) {
      strip.setPixelColor(i, activeColor);
    }
  }

  strip.show();
}

// =========================================================
// ESP-NOW RECEIVE CALLBACK
// =========================================================
void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len < (int)sizeof(RxPacket)) return;

  RxPacket rx;
  memcpy(&rx, data, sizeof(rx));
  rx.command[sizeof(rx.command) - 1] = '\0';

  if (strcmp(rx.command, "MATCH_START") == 0) {
    matchRunning = true;
    matchEverStarted = true;
    updateDisplay();
    sendTxPacket();
  } else if (strcmp(rx.command, "MATCH_STOP") == 0) {
    matchRunning = false;
    stopMotors();
    forceLaserOff();
    isTargeted = false;
    updateDisplay();
    sendTxPacket();
  }
}

// =========================================================
// DISPLAY / ESP-NOW / WIFI SETUP
// =========================================================
void setup() {
  Serial.begin(115200);

  pinMode(AIN1, OUTPUT); pinMode(AIN2, OUTPUT);
  pinMode(BIN1, OUTPUT); pinMode(BIN2, OUTPUT);
  stopMotors();

  // Servo
  myServo.setPeriodHertz(50);
  myServo.attach(SERVO_PIN, 500, 2400);
  myServo.write(90);

  // LEDs
  strip.begin();
  strip.setBrightness(50);
  updateHealthLEDs();

  // ARGB strip on pin 12
  argbStrip.begin();
  argbStrip.setBrightness(50);
  argbStrip.clear();
  argbStrip.show();

  // Laser PWM
  if (!ledcAttach(LASER_PIN, FREQUENCY, RESOLUTION)) {
    Serial.println("PWM attach error");
  }
  ledcWrite(LASER_PIN, 0);

  // Display
  display.setBrightness(7, true);
  updateDisplay();

  // Li-Fi coefficients
  for (int f = 0; f < 2; f++) {
    int k = (int)(0.5 + (SAMPLES * TARGET_FREQS[f]) / SAMPLING_FREQ);
    float w = (2.0 * PI * k) / SAMPLES;
    coeff[f] = 2.0 * cos(w);
  }

  // WiFi AP + STA
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(ssid);

  Serial.print("AP Started! Connect to WiFi: ");
  Serial.println(ssid);

  // ESP-NOW init
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
  } else {
    esp_now_register_recv_cb(onEspNowRecv);

    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, MASTER_MAC, 6);
    peerInfo.channel = 0;
    peerInfo.encrypt = false;
    peerInfo.ifidx = WIFI_IF_STA;

    if (esp_now_add_peer(&peerInfo) != ESP_OK) {
      Serial.println("Failed to add ESP-NOW peer");
    }
  }

  // Web routes
  server.on("/", handleRoot);
  server.on("/action", handleAction);
  server.on("/health", handleHealth);
  server.on("/status", handleStatus);
  server.on("/servo", handleServo);
  server.begin();

  Serial.println("Bot ID2 Ready.");
  sendTxPacket();
}

// =========================================================
// MAIN LOOP
// =========================================================
void loop() {
  server.handleClient();
  updateArgbAnimation();

  // Keep outputs safe when match is stopped
  if (!matchRunning) {
    stopMotors();
    forceLaserOff();
    isTargeted = false;
    delay(5);
    return;
  }

  // -----------------------------------------------------
  // Li-Fi SAMPLING PHASE
  // -----------------------------------------------------
  float s_prev[2][2] = {{0.0, 0.0}, {0.0, 0.0}};
  float s_prev2[2][2] = {{0.0, 0.0}, {0.0, 0.0}};
  unsigned long sampling_period_us = 1000000 / SAMPLING_FREQ;

  for (int i = 0; i < SAMPLES; i++) {
    unsigned long start_time = micros();
    float adc[2] = {(float)analogRead(PIN_34), (float)analogRead(PIN_35)};

    for (int f = 0; f < 2; f++) {
      for (int p = 0; p < 2; p++) {
        float s = adc[p] + coeff[f] * s_prev[f][p] - s_prev2[f][p];
        s_prev2[f][p] = s_prev[f][p];
        s_prev[f][p] = s;
      }
    }

    while (micros() - start_time < sampling_period_us) {
      // wait
    }
  }

  // -----------------------------------------------------
  // SIGNAL ANALYSIS
  // -----------------------------------------------------
  bool id2_detected = false;

  for (int p = 0; p < 2; p++) {
    float mag_1500 = s_prev2[0][p] * s_prev2[0][p] +
                     s_prev[0][p] * s_prev[0][p] -
                     coeff[0] * s_prev[0][p] * s_prev2[0][p];

    float mag_2000 = s_prev2[1][p] * s_prev2[1][p] +
                     s_prev[1][p] * s_prev[1][p] -
                     coeff[1] * s_prev[1][p] * s_prev2[1][p];

    if (mag_2000 > THRESHOLD_ID2 && mag_2000 > (mag_1500 * 1.5)) {
      id2_detected = true;
    }
  }

  // -----------------------------------------------------
  // GAME LOGIC
  // -----------------------------------------------------

  // Fully destroyed state
  if (isDestroyed) {
    stopMotors();
    forceLaserOff();
    updateArgbAnimation();

    if (millis() - lastRegenTime >= FULL_REVIVE_TIME) {
      health++;
      lastRegenTime = millis();

      if (health >= 8) {
        health = 8;
        isDestroyed = false;
        isReviving = false;

        for (int blink = 0; blink < 3; blink++) {
          for (int i = 0; i < NUM_LEDS; i++) strip.setPixelColor(i, strip.Color(0, 255, 0));
          strip.show(); delay(200);
          strip.clear(); strip.show(); delay(200);
        }

        updateHealthLEDs();
        updateDisplay();
        sendTxPacket();
      } else {
        isReviving = true;
        updateDisplay();
        updateHealthLEDs(true);
        sendTxPacket();
      }
    }

    delay(5);
    return;
  }

  // Enemy laser detected
  if (id2_detected) {
    lastRegenTime = millis();

    if (!isTargeted) {
      isTargeted = true;
      lockOnStartTime = millis();
    }

    // Continuous lock-on required
    if (millis() - lockOnStartTime >= REQUIRED_LOCK_TIME) {
      if (millis() - lastDamageTime >= DAMAGE_TICK_RATE) {
        if (health > 0) {
          health--;
          lastDamageTime = millis();

          if (health == 0) {
            isDestroyed = true;
            isReviving = false;
            lastRegenTime = millis();
            stopMotors();
            forceLaserOff();
            isTargeted = false;

            updateDisplay();
            updateHealthLEDs();

            for (int blink = 0; blink < 5; blink++) {
              strip.clear(); strip.show(); delay(150);
              for (int i = 0; i < NUM_LEDS; i++) strip.setPixelColor(i, strip.Color(255, 0, 0));
              strip.show(); delay(150);
            }

            sendTxPacket();
            delay(5);
            return;
          }

          updateHealthLEDs();
          updateDisplay();
          sendTxPacket();
        }
      }
    }

    // Target warning flicker
    if (millis() - lastFlickerTime > FLICKER_SPEED) {
      lastFlickerTime = millis();
      flickerToggle = !flickerToggle;
      if (flickerToggle) updateHealthLEDs();
      else { strip.clear(); strip.show(); }
    }
  } else {
    // Laser dropped or missed
    if (isTargeted) {
      isTargeted = false;
      updateHealthLEDs();
      lastDamageTime = 0;
      lastRegenTime = millis();
    }

    // Safe partial regen
    if (health < 8 && health > 0) { 
      if (millis() - lastRegenTime >= PARTIAL_REGEN_TIME) {
        health++;
        lastRegenTime = millis();

        if (health < 8) {
          isReviving = false;
        } else {
          isReviving = false;
        }

        updateHealthLEDs();
        updateDisplay();
        sendTxPacket();
      }
    } else {
      isReviving = false;
    }
  }

  updateArgbAnimation();
  delay(5);
}