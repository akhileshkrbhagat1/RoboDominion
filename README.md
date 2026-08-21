# Robo Dominion Dashboard

Static two-page match dashboard for Robo Dominion with a public live broadcast page, a separate admin control room, VDO.Ninja feed embeds, live scoring, bot health, tower state, fullscreen display, transition video, and USB serial control for an ESP-NOW master.

## Run

Open `index.html` directly, or serve the folder locally:

```sh
python3 -m http.server 8080
```

Then open:

- User page: `http://localhost:8080/`
- Admin page: `http://localhost:8080/admin.html`

Web Serial needs Chrome or Edge on `localhost` or HTTPS. Connect the master ESP32 to the laptop by USB, then use `Connect ESP USB` in the admin page.

## Admin

The admin page can start/pause the match, show/hide transition on the user page, connect to the ESP master over USB, reset the match, change VDO.Ninja feed URLs, change team names, change round/duration, edit score, edit tower health, edit bot health/status, and send test hits.

Changes are synced to the user page through browser `localStorage`, so keep both pages open in the same browser profile for live updates.

## VDO.Ninja Feeds

In the admin page, enter either a full VDO.Ninja URL or a simple stream ID. Simple stream IDs are converted into clean viewer URLs:

```text
https://vdo.ninja/?view=YOUR_STREAM_ID&cleanoutput&autostart
```

The embedded iframes use VDO.Ninja's clean output mode for broadcast-friendly feeds.

## ESP32 Master Firmware

Firmware file:

```text
firmware/robo_dominion_master_4bots_towers/robo_dominion_master_4bots_towers.ino
```

Flash it to the master ESP32 and update `PEER_MACS` with your six bot/tower receiver MAC addresses. The website talks to the ESP over USB serial at `115200` baud.

In the admin page, click `Connect ESP USB`, choose the ESP32 serial port, and all admin controls will send data to the ESP master. The ESP master then forwards match commands to bots over ESP-NOW.

The firmware accepts one JSON command per line over USB:

```json
{"type":"command","command":"MATCH_START"}
{"type":"command","command":"MATCH_STOP"}
{"type":"command","command":"MATCH_RESET"}
{"type":"settime","sec":300}
{"type":"score","team":"red","value":5}
{"type":"tower","team":"blue","health":850}
{"type":"unit","unit":"blue1","health":70,"state":"active"}
{"type":"hit","from":"red1","to":"blue2","damage":25}
{"type":"status_request"}
```

The ESP streams full dashboard status JSON back every `500 ms`, so the user page updates automatically while the admin page is connected.

Automatic scoring is handled in the website: each team average is calculated from its two bots plus tower, all normalized to percent. Whenever a team loses another `1/8` of average health, the opponent receives `+1` score. Manual score edits still work from the admin panel.

Expected ESP-NOW unit IDs:

```text
red1, red2, blue1, blue2, redTower, blueTower
```

The new `UnitTxPacket` in the firmware supports health, max health, state, laser, score delta, and last-hit data.

## Serial Input

Recommended baud rate: `115200`

Send one command per line to the ESP.

```json
{"type":"hit","from":"red1","to":"blue2","damage":25}
{"type":"score","team":"red","value":5}
{"type":"unit","unit":"blue1","health":70,"state":"active"}
{"type":"tower","team":"blue","health":850}
{"type":"command","command":"MATCH_RESET"}
```

CSV shortcuts are also supported:

```text
HIT,blue2,redTower,80
SCORE,red,10
UNIT,blue1,50,reviving
TOWER,blue,800
RESET
```

Valid unit IDs: `red1`, `red2`, `blue1`, `blue2`, `redTower`, `blueTower`.
# RoboDominion
