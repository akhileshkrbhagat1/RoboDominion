const STORAGE_KEY = "roboDominion.matchState.v2";
const REVIVE_SECONDS = 12;
const pageMode = document.body.dataset.page || "user";

const initialState = {
  round: 1,
  duration: 300,
  remaining: 300,
  running: false,
  finished: false,
  winner: null,
  showTransition: true,
  transitionMessage: "Match system ready",
  autoScoreMarks: {
    red: 0,
    blue: 0
  },
  feeds: [
    { label: "Arena Cam", source: "" },
    { label: "Driver Cam", source: "" }
  ],
  esp: {
    url: "http://192.168.4.1",
    connected: false
  },
  teams: {
    red: {
      name: "Crimson Circuit",
      score: 0,
      tower: { health: 1000, max: 1000 },
      bots: [
        { id: "red1", name: "Red Bot 1", health: 100, max: 100, status: "active", reviveLeft: 0 },
        { id: "red2", name: "Red Bot 2", health: 100, max: 100, status: "active", reviveLeft: 0 }
      ]
    },
    blue: {
      name: "Azure Alloy",
      score: 0,
      tower: { health: 1000, max: 1000 },
      bots: [
        { id: "blue1", name: "Blue Bot 1", health: 100, max: 100, status: "active", reviveLeft: 0 },
        { id: "blue2", name: "Blue Bot 2", health: 100, max: 100, status: "active", reviveLeft: 0 }
      ]
    }
  },
  hits: []
};

let state = normalizeState(readStoredState());
let timerId = null;
let espPollId = null;
let lastEspHitSeq = 0;
let serialPort = null;
let serialReader = null;
let serialWriter = null;
let latestEspStatus = null;

const $ = (selector) => document.querySelector(selector);
const $$ = (selector) => [...document.querySelectorAll(selector)];
const clamp = (value, min, max) => Math.min(Math.max(Number(value) || 0, min), max);
const setText = (selector, value) => {
  const el = $(selector);
  if (el) el.textContent = value;
};

function readStoredState() {
  try {
    return JSON.parse(localStorage.getItem(STORAGE_KEY)) || structuredClone(initialState);
  } catch {
    return structuredClone(initialState);
  }
}

function normalizeState(saved) {
  const next = structuredClone(initialState);
  Object.assign(next, saved || {});
  next.feeds = Array.isArray(saved?.feeds) ? saved.feeds : structuredClone(initialState.feeds);
  next.esp = { ...initialState.esp, ...(saved?.esp || {}) };
  next.autoScoreMarks = { ...initialState.autoScoreMarks, ...(saved?.autoScoreMarks || {}) };
  next.teams = {
    red: { ...next.teams.red, ...(saved?.teams?.red || {}) },
    blue: { ...next.teams.blue, ...(saved?.teams?.blue || {}) }
  };
  next.teams.red.tower = { ...initialState.teams.red.tower, ...(saved?.teams?.red?.tower || {}) };
  next.teams.blue.tower = { ...initialState.teams.blue.tower, ...(saved?.teams?.blue?.tower || {}) };
  next.teams.red.bots = mergeBots(initialState.teams.red.bots, saved?.teams?.red?.bots);
  next.teams.blue.bots = mergeBots(initialState.teams.blue.bots, saved?.teams?.blue?.bots);
  next.hits = Array.isArray(saved?.hits) ? saved.hits : [];
  return next;
}

function mergeBots(defaultBots, savedBots = []) {
  return defaultBots.map((bot) => ({ ...bot, ...(savedBots.find((item) => item.id === bot.id) || {}) }));
}

function commit() {
  state.updatedAt = Date.now();
  localStorage.setItem(STORAGE_KEY, JSON.stringify(state));
  render();
}

function formatTime(totalSeconds) {
  const minutes = Math.floor(totalSeconds / 60).toString().padStart(2, "0");
  const seconds = Math.floor(totalSeconds % 60).toString().padStart(2, "0");
  return `${minutes}:${seconds}`;
}

function teamAverage(team) {
  const botTotal = team.bots.reduce((sum, bot) => sum + bot.health / bot.max, 0);
  const towerRatio = team.tower.health / team.tower.max;
  return Math.round(((botTotal + towerRatio) / 3) * 100);
}

function isTowerVulnerable(teamKey) {
  const team = state.teams[teamKey];
  return team.bots.every((bot) => bot.health <= 0 && ["destroyed", "inactive"].includes(bot.status));
}

function findBot(id) {
  id = normalizeUnitId(id);
  return [...state.teams.red.bots, ...state.teams.blue.bots].find((bot) => bot.id === id);
}

function targetLabel(id) {
  id = normalizeUnitId(id);
  if (id === "redTower") return `${state.teams.red.name} Tower`;
  if (id === "blueTower") return `${state.teams.blue.name} Tower`;
  const bot = findBot(id);
  return bot ? bot.name : id;
}

function teamOfTarget(id) {
  id = normalizeUnitId(id);
  if (id.startsWith("red")) return "red";
  if (id.startsWith("blue")) return "blue";
  return null;
}

function normalizeUnitId(id) {
  const raw = String(id || "").trim();
  const aliases = {
    ID1: "red1",
    bot1: "red1",
    ID2: "red2",
    bot2: "red2",
    ID3: "blue1",
    bot3: "blue1",
    ID4: "blue2",
    bot4: "blue2"
  };
  return aliases[raw] || raw;
}

function render() {
  setText("#redNameDisplay", state.teams.red.name);
  setText("#blueNameDisplay", state.teams.blue.name);
  setText("#redScore", state.teams.red.score);
  setText("#blueScore", state.teams.blue.score);
  setText("#timerText", formatTime(state.remaining));
  setText("#roundNumber", state.round);
  setText("#matchState", state.finished ? "Final" : state.running ? "Live" : "Ready");
  setText("#redAvgHealth", `${teamAverage(state.teams.red)}%`);
  setText("#blueAvgHealth", `${teamAverage(state.teams.blue)}%`);
  setText("#redTowerState", isTowerVulnerable("red") ? "Tower vulnerable" : "Tower guarded");
  setText("#blueTowerState", isTowerVulnerable("blue") ? "Tower vulnerable" : "Tower guarded");

  const winnerBanner = $("#winnerBanner");
  if (winnerBanner) {
    winnerBanner.textContent = state.winner || (state.running ? "Match live" : "Awaiting start");
    winnerBanner.classList.toggle("is-final", Boolean(state.winner));
  }

  renderMiniTeam("red");
  renderMiniTeam("blue");
  renderFeed();
  renderVideoFeeds();
  renderAdminLiveStatus();
  renderTransition();

  if (pageMode === "admin") {
    renderAdminForms();
    const startPauseBtn = $("#startPauseBtn");
    if (startPauseBtn) startPauseBtn.textContent = state.running ? "Pause Match" : state.finished ? "Restart Match" : "Start Match";
  }
}

function renderMiniTeam(teamKey) {
  const team = state.teams[teamKey];
  const miniBots = $(`#${teamKey}MiniBots`);
  if (miniBots) miniBots.innerHTML = team.bots.map((bot) => miniBotHtml(bot)).join("");

  const tower = $(`#${teamKey}MiniTower`);
  if (tower) {
    const percent = Math.round((team.tower.health / team.tower.max) * 100);
    tower.innerHTML = `
      <span>${teamKey.toUpperCase()} Tower</span>
      <strong>${percent}%</strong>
      <div class="tiny-bar"><i style="width:${percent}%"></i></div>
    `;
  }
}

function miniBotHtml(bot) {
  const percent = Math.round((bot.health / bot.max) * 100);
  const status = bot.status === "reviving" ? `${bot.reviveLeft}s` : bot.status;
  return `
    <article class="mini-bot ${bot.status}">
      <span>${bot.name}</span>
      <strong>${percent}%</strong>
      <div class="tiny-bar"><i style="width:${percent}%"></i></div>
      <em>${status}</em>
    </article>
  `;
}

function renderAdminLiveStatus() {
  if (pageMode !== "admin") return;
  setText("#redAdminAverage", `${teamAverage(state.teams.red)}%`);
  setText("#blueAdminAverage", `${teamAverage(state.teams.blue)}%`);

  const liveUnits = $("#adminLiveUnits");
  if (liveUnits) {
    liveUnits.innerHTML = [
      ...state.teams.red.bots.map((bot) => liveUnitHtml(bot, "bot")),
      liveUnitHtml({ id: "redTower", name: "Red Tower", ...state.teams.red.tower, status: isTowerVulnerable("red") ? "vulnerable" : "guarded" }, "tower"),
      ...state.teams.blue.bots.map((bot) => liveUnitHtml(bot, "bot")),
      liveUnitHtml({ id: "blueTower", name: "Blue Tower", ...state.teams.blue.tower, status: isTowerVulnerable("blue") ? "vulnerable" : "guarded" }, "tower")
    ].join("");
  }

  const raw = $("#rawStatusJson");
  if (raw) raw.textContent = JSON.stringify(latestEspStatus || state, null, 2);
}

function liveUnitHtml(unit, role) {
  const percent = Math.round((unit.health / unit.max) * 100);
  return `
    <article class="live-unit ${unit.status}">
      <div>
        <span>${role}</span>
        <h4>${unit.name || unit.id}</h4>
      </div>
      <strong>${percent}%</strong>
      <div class="tiny-bar"><i style="width:${percent}%"></i></div>
      <em>${unit.status || "active"}</em>
    </article>
  `;
}

function renderFeed() {
  const lastHit = $("#lastHit");
  const hitFeed = $("#hitFeed");
  if (!lastHit || !hitFeed) return;
  const feedContainer = lastHit.closest(".impact-overlay, .admin-feed");

  if (!state.hits.length) {
    lastHit.textContent = "";
    hitFeed.innerHTML = "";
    feedContainer?.classList.add("is-empty");
    return;
  }

  feedContainer?.classList.remove("is-empty");
  const latest = state.hits[0];
  const note = latest.note === "blocked" ? "blocked by guard" : `-${latest.damage}`;
  lastHit.textContent = `${targetLabel(latest.from)} hit ${targetLabel(latest.to)} ${note}`;
  hitFeed.innerHTML = state.hits.slice(0, 10).map((hit) => {
    const hitNote = hit.note === "blocked" ? "blocked" : `-${hit.damage}`;
    return `<li><b>${targetLabel(hit.from)} -> ${targetLabel(hit.to)}</b><span>${hitNote}</span></li>`;
  }).join("");
}

function renderVideoFeeds() {
  state.feeds.forEach((feed, index) => {
    const frame = $(`#feedFrame${index + 1}`);
    const placeholder = $(`#feedPlaceholder${index + 1}`);
    if (!frame || !placeholder) return;

    const url = buildVdoUrl(feed.source);
    frame.title = feed.label || `VDO.Ninja Feed ${index + 1}`;
    if (url) {
      if (frame.src !== url) frame.src = url;
      placeholder.hidden = true;
    } else {
      frame.removeAttribute("src");
      placeholder.hidden = false;
      placeholder.querySelector("span").textContent = feed.label || `Feed ${index + 1}`;
    }
  });
}

function buildVdoUrl(source) {
  let raw = (source || "").trim();
  if (!raw) return "";

  if (/^(www\.)?vdo\.ninja\//i.test(raw) || /^(www\.)?vdo\.ninja\?/i.test(raw)) {
    raw = `https://${raw}`;
  }

  if (/^https?:\/\//i.test(raw)) {
    try {
      const url = new URL(raw);
      const pushedId = url.searchParams.get("push");
      if (pushedId && !url.searchParams.has("view")) {
        url.searchParams.set("view", pushedId);
        url.searchParams.delete("push");
      }
      url.searchParams.set("cleanoutput", "");
      url.searchParams.set("autostart", "");
      url.searchParams.set("transparent", "");
      return url.toString()
        .replace("cleanoutput=", "cleanoutput")
        .replace("autostart=", "autostart")
        .replace("transparent=", "transparent");
    } catch {
      return raw;
    }
  }

  return `https://vdo.ninja/?view=${encodeURIComponent(raw)}&cleanoutput&autostart&transparent`;
}

function renderTransition() {
  const screen = $("#transitionScreen");
  const message = $("#transitionMessage");
  const video = $("#transitionVideo");
  if (!screen) return;
  if (message) message.textContent = state.transitionMessage || "Robo Dominion";
  const shouldShow = pageMode === "user" && Boolean(state.showTransition);
  screen.classList.toggle("is-visible", shouldShow);
  if (state.showTransition && video) video.play().catch(() => {});
}

function renderAdminForms() {
  if (document.activeElement?.matches("input, select, textarea")) return;
  setInputValue("#roundInput", state.round);
  setInputValue("#durationInput", state.duration);
  setInputValue("#redNameInput", state.teams.red.name);
  setInputValue("#blueNameInput", state.teams.blue.name);
  setInputValue("#redScoreInput", state.teams.red.score);
  setInputValue("#blueScoreInput", state.teams.blue.score);
  setInputValue("#redTowerInput", state.teams.red.tower.health);
  setInputValue("#blueTowerInput", state.teams.blue.tower.health);
  setInputValue("#feedOneLabelInput", state.feeds[0]?.label || "");
  setInputValue("#feedTwoLabelInput", state.feeds[1]?.label || "");
  setInputValue("#feedOneInput", state.feeds[0]?.source || "");
  setInputValue("#feedTwoInput", state.feeds[1]?.source || "");

  const botAdminGrid = $("#botAdminGrid");
  if (!botAdminGrid) return;
  botAdminGrid.innerHTML = [...state.teams.red.bots, ...state.teams.blue.bots].map((bot) => `
    <label><span>${bot.name} health</span>
      <input data-bot-health="${bot.id}" type="number" min="0" max="${bot.max}" value="${bot.health}">
    </label>
    <label><span>${bot.name} status</span>
      <select data-bot-status="${bot.id}">
        <option value="active" ${bot.status === "active" ? "selected" : ""}>Active</option>
        <option value="reviving" ${bot.status === "reviving" ? "selected" : ""}>Reviving</option>
        <option value="inactive" ${bot.status === "inactive" || bot.status === "destroyed" ? "selected" : ""}>Disabled</option>
      </select>
    </label>
  `).join("");
}

function setInputValue(selector, value) {
  const input = $(selector);
  if (input) input.value = value;
}

function startPauseMatch() {
  if (state.finished) resetMatch(false);
  state.running = !state.running;
  state.showTransition = !state.running;
  state.transitionMessage = state.running ? "Match live" : "Match paused";
  ensureTimer();
  sendEspGet(state.running ? "/start" : "/stop");
  commit();
}

function ensureTimer() {
  if (state.esp.connected || serialWriter) return;
  if (pageMode !== "admin" || timerId || !state.running) return;
  timerId = window.setInterval(tick, 1000);
}

function tick() {
  if (!state.running || state.finished) return;
  state.remaining = Math.max(0, state.remaining - 1);

  for (const team of Object.values(state.teams)) {
    for (const bot of team.bots) {
      if (bot.status === "reviving") {
        bot.reviveLeft = Math.max(0, bot.reviveLeft - 1);
        if (bot.reviveLeft === 0 && team.tower.health > 0) {
          bot.health = Math.max(bot.health, Math.round(bot.max * 0.4));
          bot.status = "active";
        } else if (bot.reviveLeft === 0) {
          bot.status = "destroyed";
        }
      }
    }
  }

  if (state.remaining === 0) finishByTime();
  commit();
}

function resetMatch(shouldCommit = true) {
  const preservedFeeds = structuredClone(state.feeds);
  const preservedEsp = structuredClone(state.esp);
  state = structuredClone(initialState);
  state.feeds = preservedFeeds;
  state.esp = preservedEsp;
  state.showTransition = true;
  state.transitionMessage = "Match system ready";
  state.autoScoreMarks = { red: 0, blue: 0 };
  clearInterval(timerId);
  timerId = null;
  sendEspGet("/reset");
  if (shouldCommit) commit();
}

function finishByTower(losingTeamKey) {
  const winningTeamKey = losingTeamKey === "red" ? "blue" : "red";
  finishMatch(`${state.teams[winningTeamKey].name} wins by tower destruction`);
}

function finishByTime() {
  const redAverage = teamAverage(state.teams.red);
  const blueAverage = teamAverage(state.teams.blue);

  if (redAverage === blueAverage) {
    finishMatch("Time over: match tied on average health");
  } else if (redAverage < blueAverage) {
    finishMatch(`Time over: ${state.teams.blue.name} wins on average health`);
  } else {
    finishMatch(`Time over: ${state.teams.red.name} wins on average health`);
  }
}

function finishMatch(message) {
  state.running = false;
  state.finished = true;
  state.winner = message;
  state.showTransition = true;
  state.transitionMessage = message;
  clearInterval(timerId);
  timerId = null;
}

function applyDamage(from, to, damage) {
  const amount = clamp(damage, 0, 1000);
  const targetTeam = teamOfTarget(to);
  if (!targetTeam || amount <= 0 || state.finished) return;

  if (to.endsWith("Tower")) {
    if (!isTowerVulnerable(targetTeam)) {
      addHit(from, to, 0, "blocked");
      applyAutoScoreFromHealth();
      commit();
      return;
    }
    const tower = state.teams[targetTeam].tower;
    tower.health = Math.max(0, tower.health - amount);
    addHit(from, to, amount);
    applyAutoScoreFromHealth();
    if (tower.health === 0) finishByTower(targetTeam);
    commit();
    return;
  }

  const bot = findBot(to);
  if (!bot) return;
  bot.health = Math.max(0, bot.health - amount);
  if (bot.health === 0 && bot.status === "active") {
    bot.status = "reviving";
    bot.reviveLeft = REVIVE_SECONDS;
  }
  addHit(from, to, amount);
  applyAutoScoreFromHealth();
  commit();
}

function setBotHealth(id, value) {
  const bot = findBot(id);
  if (!bot) return;
  bot.health = clamp(value, 0, bot.max);
  if (bot.health > 0) {
    bot.status = "active";
    bot.reviveLeft = 0;
  } else if (bot.status !== "reviving") {
    bot.status = "destroyed";
    bot.reviveLeft = 0;
  }
}

function setBotStatus(id, status, reviveLeft = REVIVE_SECONDS) {
  const bot = findBot(id);
  if (!bot) return;
  const nextStatus = ["active", "reviving", "destroyed", "inactive"].includes(status) ? status : bot.status;
  bot.status = nextStatus;

  if (nextStatus === "active") {
    bot.health = Math.max(bot.health, Math.round(bot.max * 0.4));
    bot.reviveLeft = 0;
  } else if (nextStatus === "reviving") {
    bot.health = 0;
    bot.reviveLeft = clamp(reviveLeft, 1, 120);
  } else {
    bot.health = 0;
    bot.reviveLeft = 0;
  }
}

function addHit(from, to, damage, note = "") {
  state.hits.unshift({
    from,
    to,
    damage,
    note,
    at: new Date().toLocaleTimeString()
  });
  state.hits = state.hits.slice(0, 30);
}

function applyAdminSettings() {
  state.round = clamp($("#roundInput").value, 1, 9);
  const newDuration = clamp($("#durationInput").value, 30, 3600);
  const wasFullTime = state.remaining === state.duration;
  state.duration = newDuration;
  if (wasFullTime || state.remaining > newDuration) state.remaining = newDuration;
  state.teams.red.name = $("#redNameInput").value.trim() || "Red Team";
  state.teams.blue.name = $("#blueNameInput").value.trim() || "Blue Team";
  sendEspGet(`/settime?sec=${encodeURIComponent(state.duration)}`);
  commit();
}

function applyFeeds() {
  state.feeds = [
    { label: $("#feedOneLabelInput").value.trim() || "Feed 1", source: $("#feedOneInput").value.trim() },
    { label: $("#feedTwoLabelInput").value.trim() || "Feed 2", source: $("#feedTwoInput").value.trim() }
  ];
  commit();
}

function clearFeeds() {
  state.feeds = [
    { label: "Arena Cam", source: "" },
    { label: "Driver Cam", source: "" }
  ];
  commit();
}

function applyScoreboard() {
  state.teams.red.score = clamp($("#redScoreInput").value, 0, 999);
  state.teams.blue.score = clamp($("#blueScoreInput").value, 0, 999);
  state.teams.red.tower.health = clamp($("#redTowerInput").value, 0, state.teams.red.tower.max);
  state.teams.blue.tower.health = clamp($("#blueTowerInput").value, 0, state.teams.blue.tower.max);

  $$("[data-bot-health]").forEach((input) => setBotHealth(input.dataset.botHealth, input.value));
  $$("[data-bot-status]").forEach((select) => setBotStatus(select.dataset.botStatus, select.value));

  if (state.teams.red.tower.health === 0) finishByTower("red");
  if (state.teams.blue.tower.health === 0) finishByTower("blue");
  applyAutoScoreFromHealth();
  pushScoreboardToEsp();
  commit();
}

function normalizeEspUrl(url) {
  const raw = (url || "").trim().replace(/\/+$/, "");
  if (!raw) return initialState.esp.url;
  if (/^https?:\/\//i.test(raw)) return raw;
  return `http://${raw}`;
}

function espUrl(path = "") {
  return `${normalizeEspUrl(state.esp.url)}${path}`;
}

async function sendEspGet(path) {
  await sendSerialCommand(pathToSerialCommand(path));
}

function connectEspMaster() {
  connectSerial();
}

async function pollEspStatus() {
  if (!state.esp.connected) return;
  try {
    const response = await fetch(espUrl("/status"), { cache: "no-store", mode: "cors" });
    const status = await response.json();
    applyEspStatus(status);
    setText("#serialState", "ESP connected");
  } catch {
    setText("#serialState", "ESP offline");
  }
}

function applyEspStatus(status) {
  if (!status || typeof status !== "object") return;
  latestEspStatus = status;
  clearInterval(timerId);
  timerId = null;
  state.running = Boolean(status.matchRunning);
  state.duration = clamp(status.timeSet ?? state.duration, 1, 3600);
  state.remaining = clamp(status.timeLeft ?? state.remaining, 0, state.duration);
  if (!state.finished) {
    state.showTransition = !state.running;
    state.transitionMessage = state.running ? "Match live" : "Match paused";
  }

  for (const teamKey of ["red", "blue"]) {
    const incomingTeam = status.teams?.[teamKey];
    if (!incomingTeam) continue;
    if (Number.isFinite(Number(incomingTeam.score))) {
      state.teams[teamKey].score = clamp(incomingTeam.score, 0, 999);
    }
    if (incomingTeam.tower) applyEspUnit(incomingTeam.tower);
    if (Array.isArray(incomingTeam.bots)) incomingTeam.bots.forEach(applyEspUnit);
  }

  if (Array.isArray(status.units)) status.units.forEach(applyEspUnit);

  if (status.lastHit?.seq && status.lastHit.seq !== lastEspHitSeq && status.lastHit.damage > 0) {
    lastEspHitSeq = status.lastHit.seq;
    addHit(normalizeUnitId(status.lastHit.from), normalizeUnitId(status.lastHit.to), status.lastHit.damage);
  }

  applyAutoScoreFromHealth();

  if (state.teams.red.tower.health === 0 && !state.finished) finishByTower("red");
  if (state.teams.blue.tower.health === 0 && !state.finished) finishByTower("blue");
  commit();
}

function applyEspUnit(unit) {
  const id = normalizeUnitId(unit.id || unit.unit_id);
  if (!id) return;
  const role = unit.role || (id.includes("Tower") ? "tower" : "bot");
  const teamKey = unit.team || teamOfTarget(id);
  const incomingMax = Number(unit.maxHealth || unit.max_health || 0);
  const incomingHealth = Number(unit.health || 0);

  if (role === "tower" || id.endsWith("Tower")) {
    const team = state.teams[teamKey];
    if (!team) return;
    team.tower.health = scaleHealth(incomingHealth, incomingMax || team.tower.max, team.tower.max);
    return;
  }

  const bot = findBot(id);
  if (!bot) return;
  const assumedMax = incomingMax || (incomingHealth <= 8 ? 8 : bot.max);
  bot.health = scaleHealth(incomingHealth, assumedMax, bot.max);
  bot.status = normalizeUnitStatus(unit.state || unit.status, bot.health);
  bot.reviveLeft = bot.status === "reviving" ? Math.max(bot.reviveLeft, REVIVE_SECONDS) : 0;
}

function scaleHealth(value, inputMax, outputMax) {
  if (!inputMax || inputMax === outputMax) return clamp(value, 0, outputMax);
  return clamp(Math.round((value / inputMax) * outputMax), 0, outputMax);
}

function normalizeUnitStatus(status, health) {
  const value = String(status || "").toLowerCase();
  if (value === "reviving") return "reviving";
  if (value === "inactive") return "inactive";
  if (value === "destroyed" || health <= 0) return "destroyed";
  return "active";
}

function applyAutoScoreFromHealth() {
  const redDamageSteps = damageStepsForTeam("red");
  const blueDamageSteps = damageStepsForTeam("blue");

  if (redDamageSteps > state.autoScoreMarks.red) {
    const delta = redDamageSteps - state.autoScoreMarks.red;
    state.teams.blue.score = clamp(state.teams.blue.score + delta, 0, 999);
    state.autoScoreMarks.red = redDamageSteps;
    if (serialWriter) sendSerialCommand({ type: "score", team: "blue", value: state.teams.blue.score });
  }

  if (blueDamageSteps > state.autoScoreMarks.blue) {
    const delta = blueDamageSteps - state.autoScoreMarks.blue;
    state.teams.red.score = clamp(state.teams.red.score + delta, 0, 999);
    state.autoScoreMarks.blue = blueDamageSteps;
    if (serialWriter) sendSerialCommand({ type: "score", team: "red", value: state.teams.red.score });
  }
}

function damageStepsForTeam(teamKey) {
  const average = teamAverage(state.teams[teamKey]);
  return clamp(Math.floor((100 - average) / 12.5), 0, 8);
}

function pushScoreboardToEsp() {
  sendEspGet(`/score?team=red&value=${encodeURIComponent(state.teams.red.score)}`);
  sendEspGet(`/score?team=blue&value=${encodeURIComponent(state.teams.blue.score)}`);
  sendEspGet(`/tower?team=red&health=${encodeURIComponent(state.teams.red.tower.health)}`);
  sendEspGet(`/tower?team=blue&health=${encodeURIComponent(state.teams.blue.tower.health)}`);

  for (const team of Object.values(state.teams)) {
    for (const bot of team.bots) {
      sendEspGet(`/unit?unit=${encodeURIComponent(bot.id)}&health=${encodeURIComponent(bot.health)}&state=${encodeURIComponent(bot.status)}`);
    }
  }
}

async function connectSerial() {
  if (!("serial" in navigator)) {
    setText("#serialState", "Serial unsupported");
    window.alert("Web Serial is available in Chrome or Edge over localhost/HTTPS.");
    return;
  }

  try {
    serialPort = await navigator.serial.requestPort();
    const baudRate = clamp($("#espBaudInput")?.value || 115200, 9600, 921600);
    await serialPort.open({ baudRate });
    serialWriter = serialPort.writable.getWriter();
    state.esp.connected = true;
    setText("#serialState", "USB connected");
    readSerialLoop();
    await sendSerialCommand({ type: "status_request" });
    pushScoreboardToEsp();
    commit();
  } catch {
    setText("#serialState", "Serial cancelled");
  }
}

async function sendSerialCommand(command) {
  if (!command) return;
  if (!serialWriter) {
    setText("#serialState", "Connect ESP USB first");
    return;
  }

  try {
    const line = `${JSON.stringify(command)}\n`;
    await serialWriter.write(new TextEncoder().encode(line));
  } catch {
    setText("#serialState", "USB write failed");
  }
}

function pathToSerialCommand(path) {
  if (!path) return null;
  const url = new URL(path, "http://esp.local");
  const endpoint = url.pathname;
  const params = url.searchParams;

  if (endpoint === "/start") return { type: "command", command: "MATCH_START" };
  if (endpoint === "/stop") return { type: "command", command: "MATCH_STOP" };
  if (endpoint === "/reset") return { type: "command", command: "MATCH_RESET" };
  if (endpoint === "/status") return { type: "status_request" };
  if (endpoint === "/settime") return { type: "settime", sec: Number(params.get("sec") || state.duration) };
  if (endpoint === "/score") return { type: "score", team: params.get("team"), value: Number(params.get("value") || 0) };
  if (endpoint === "/tower") return { type: "tower", team: params.get("team"), health: Number(params.get("health") || 0) };
  if (endpoint === "/unit") {
    return {
      type: "unit",
      unit: params.get("unit"),
      health: Number(params.get("health") || 0),
      state: params.get("state") || "active"
    };
  }
  return null;
}

async function readSerialLoop() {
  const decoder = new TextDecoderStream();
  serialPort.readable.pipeTo(decoder.writable).catch(() => {});
  serialReader = decoder.readable.getReader();
  let buffer = "";

  try {
    while (true) {
      const { value, done } = await serialReader.read();
      if (done) break;
      buffer += value;
      const lines = buffer.split(/\r?\n/);
      buffer = lines.pop() || "";
      lines.map((line) => line.trim()).filter(Boolean).forEach(handleSerialLine);
    }
  } catch {
    setText("#serialState", "Serial disconnected");
  }
}

function handleSerialLine(line) {
  try {
    if (line.startsWith("{")) {
      handleSerialJson(JSON.parse(line));
      return;
    }
    handleSerialCsv(line);
  } catch {
    setText("#serialState", "Serial parse error");
  }
}

function handleSerialJson(message) {
  if (message.type === "status" || message.matchRunning !== undefined || message.teams) {
    applyEspStatus(message);
    setText("#serialState", "USB receiving");
    return;
  }
  if (message.type === "hit") {
    applyDamage(message.from, message.to, message.damage);
    return;
  }
  if (message.type === "score") state.teams[message.team].score = clamp(message.value, 0, 999);
  if (message.type === "health") setBotHealth(message.target, message.value);
  if (message.type === "status") setBotStatus(message.target, message.status, message.reviveLeft);
  if (message.type === "tower") state.teams[message.team].tower.health = clamp(message.value, 0, state.teams[message.team].tower.max);
  if (message.type === "reset") resetMatch(false);
  commit();
}

function handleSerialCsv(line) {
  const [command, a, b, c] = line.split(",").map((part) => part.trim());
  const code = (command || "").toUpperCase();

  if (code === "HIT") {
    applyDamage(a, b, c);
    return;
  }
  if (code === "SCORE") state.teams[a].score = clamp(b, 0, 999);
  if (code === "HEALTH") setBotHealth(a, b);
  if (code === "STATUS") setBotStatus(a, b, c);
  if (code === "TOWER") state.teams[a].tower.health = clamp(b, 0, state.teams[a].tower.max);
  if (code === "RESET") resetMatch(false);
  commit();
}

function wireAdminEvents() {
  $("#transitionScreen")?.addEventListener("click", () => {
    if (!state.showTransition) return;
    state.showTransition = false;
    state.transitionMessage = state.winner || "Control room ready";
    commit();
  });
  $("#startPauseBtn")?.addEventListener("click", startPauseMatch);
  $("#transitionBtn")?.addEventListener("click", () => {
    state.showTransition = !state.showTransition;
    state.transitionMessage = state.winner || (state.showTransition ? "Match transition" : "Match live");
    commit();
  });
  $("#fullscreenBtn")?.addEventListener("click", () => {
    if (!document.fullscreenElement) document.documentElement.requestFullscreen().catch(() => {});
    else document.exitFullscreen().catch(() => {});
  });
  $("#espConnectBtn")?.addEventListener("click", connectEspMaster);
  $("#syncEspBtn")?.addEventListener("click", () => {
    sendEspGet(`/settime?sec=${encodeURIComponent(state.duration)}`);
    pushScoreboardToEsp();
  });
  $("#applyNamesBtn")?.addEventListener("click", applyAdminSettings);
  $("#applyFeedsBtn")?.addEventListener("click", applyFeeds);
  $("#clearFeedsBtn")?.addEventListener("click", clearFeeds);
  $("#applyScoreBtn")?.addEventListener("click", applyScoreboard);
  $("#applyScoreBtn2")?.addEventListener("click", applyScoreboard);
  $("#resetBtn")?.addEventListener("click", () => resetMatch());
  $("#endBtn")?.addEventListener("click", () => {
    finishByTime();
    commit();
  });
  $("#applyHitBtn")?.addEventListener("click", () => {
    applyDamage($("#attackerInput").value, $("#targetInput").value, $("#damageInput").value);
  });
}

window.addEventListener("storage", (event) => {
  if (event.key !== STORAGE_KEY || !event.newValue) return;
  try {
    state = normalizeState(JSON.parse(event.newValue));
    render();
  } catch {
    // Ignore malformed external state.
  }
});

if (pageMode === "admin") wireAdminEvents();
ensureTimer();
commit();
