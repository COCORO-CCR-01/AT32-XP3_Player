/* global Audio, Image, fetch, localStorage, document, window, setTimeout, clearTimeout, URLSearchParams */

const el = {
  app: document.getElementById("app"),
  bg: document.getElementById("bg"),
  bgTop: document.getElementById("bgTop"),
  gameSelect: document.getElementById("gameSelect"),
  sceneSelect: document.getElementById("sceneSelect"),
  brandMain: document.getElementById("brandMain"),
  displayTitle: document.getElementById("displayTitle"),
  displaySubtitle: document.getElementById("displaySubtitle"),
  langs: document.getElementById("langs"),
  autoToggle: document.getElementById("autoToggle"),
  motionToggle: document.getElementById("motionToggle"),
  speaker: document.getElementById("speaker"),
  progress: document.getElementById("progress"),
  text: document.getElementById("text"),
  prevBtn: document.getElementById("prevBtn"),
  nextBtn: document.getElementById("nextBtn"),
  start: document.getElementById("start"),
  startBtn: document.getElementById("startBtn"),
  toast: document.getElementById("toast"),
};

const bgmAudio = new Audio();
bgmAudio.preload = "auto";
bgmAudio.loop = true;
bgmAudio.volume = 0.36;

const state = {
  library: null,
  gameId: null,
  gameMeta: null,
  assetPrefix: "",
  scenesBase: "",
  story: null,
  scene: null,
  sceneIndex: 0,
  line: 0,
  lineToken: 0,
  lang: "zh",
  started: false,
  auto: false,
  autoTimer: null,
  bgApplied: undefined,
  activeBgLayer: 0,
  bgAnimation: null,
  motion: true,
  kenBurns: new WeakMap(),
  bgmWanted: undefined,
  voice: null,
  loadingScene: false,
  sceneRequestId: 0,
  ready: false,
  toastTimer: null,
};

const bgLayers = [el.bg, el.bgTop];

function assetUrl(relativePath) {
  if (!relativePath) return "";
  return state.assetPrefix + relativePath.split("/").map(encodeURIComponent).join("/");
}

function storageKey() {
  return `xp3.static-reader.v1:${state.gameId || "default"}`;
}

function readSaved() {
  try {
    const raw = localStorage.getItem(storageKey());
    if (!raw) return null;
    const obj = JSON.parse(raw);
    if (!obj || typeof obj.sceneId !== "string") return null;
    return obj;
  } catch (_) {
    return null;
  }
}

function writeSaved() {
  if (!state.story || !state.scene) return;
  try {
    localStorage.setItem(
      storageKey(),
      JSON.stringify({
        sceneId: state.scene.id,
        line: state.line,
        lang: state.lang,
        auto: state.auto,
        motion: state.motion,
      }),
    );
  } catch (_) {
    // localStorage may be disabled; progress is optional.
  }
}

function showToast(message, duration = 1800) {
  clearTimeout(state.toastTimer);
  el.toast.textContent = message;
  el.toast.classList.add("show");
  state.toastTimer = setTimeout(() => el.toast.classList.remove("show"), duration);
}

function pickLocalized(value, language) {
  if (!value) return "";
  if (typeof value === "string") return value;
  return value[language] || value.ja || value.zh || value.en || "";
}

function sceneByIndex(index) {
  return state.story.scenes[index] || null;
}

function cancelKenBurns(layer) {
  const animation = state.kenBurns.get(layer);
  if (animation) {
    try {
      animation.cancel();
    } catch (_) {
      // ignored
    }
    state.kenBurns.delete(layer);
  }
}

function startKenBurns(layer) {
  cancelKenBurns(layer);
  if (!state.motion || !layer || layer.style.display === "none") return;
  try {
    const animation = layer.animate(
      [{ transform: "scale(1.0)" }, { transform: "scale(1.032)" }],
      { duration: 12000, easing: "linear", fill: "forwards" },
    );
    state.kenBurns.set(layer, animation);
  } catch (_) {
    // Web Animations API is missing: static image still works.
  }
}

function hideBgLayer(layer) {
  if (!layer) return;
  cancelKenBurns(layer);
  for (const animation of layer.getAnimations()) {
    try {
      animation.cancel();
    } catch (_) {
      // ignored
    }
  }
  layer.style.display = "none";
  layer.style.opacity = "0";
  layer.style.clipPath = "none";
  layer.style.zIndex = "1";
  layer.style.transform = "none";
  layer.removeAttribute("src");
  delete layer.dataset.url;
}

function finishBackgroundTransition() {
  const transition = state.bgAnimation;
  if (!transition) return;
  state.bgAnimation = null;
  try {
    transition.animation.cancel();
  } catch (_) {
    // ignored
  }
  const { oldLayer, newLayer, newIndex, targetPath } = transition;
  hideBgLayer(oldLayer);
  cancelKenBurns(newLayer);
  for (const animation of newLayer.getAnimations()) {
    try {
      animation.cancel();
    } catch (_) {
      // ignored
    }
  }
  newLayer.style.zIndex = "1";
  newLayer.style.clipPath = "none";
  newLayer.style.transform = "none";
  if (targetPath) {
    newLayer.style.display = "block";
    newLayer.style.opacity = "1";
    startKenBurns(newLayer);
  } else {
    hideBgLayer(newLayer);
  }
  state.activeBgLayer = newIndex;
}

function wipeDirection(anim) {
  let hash = 0;
  const rule = String((anim && anim.rule) || "");
  for (let index = 0; index < rule.length; index += 1) {
    hash = (hash * 31 + rule.charCodeAt(index)) >>> 0;
  }
  const directions = [
    ["inset(0 0 0 100%)", "inset(0 0 0 0)"],
    ["inset(0 100% 0 0)", "inset(0 0 0 0)"],
    ["inset(100% 0 0 0)", "inset(0 0 0 0)"],
    ["inset(0 0 100% 0)", "inset(0 0 0 0)"],
  ];
  return directions[hash % directions.length];
}

function showCover() {
  if (state.bgAnimation) finishBackgroundTransition();
  hideBgLayer(bgLayers[0]);
  hideBgLayer(bgLayers[1]);
  state.activeBgLayer = 0;
  state.bgApplied = state.story.cover || null;
  if (state.story.cover) {
    const layer = bgLayers[0];
    const url = assetUrl(state.story.cover);
    layer.dataset.url = url;
    layer.src = url;
    layer.style.display = "block";
    layer.style.opacity = "1";
    layer.style.zIndex = "1";
    startKenBurns(layer);
  }
}

function setBackground(relativePath, options = {}) {
  const { force = false, animate = true, anim = null } = options;
  if (!force && relativePath === state.bgApplied) return;
  if (state.bgAnimation) finishBackgroundTransition();

  const oldIndex = state.activeBgLayer;
  const oldLayer = bgLayers[oldIndex];
  const newIndex = 1 - oldIndex;
  const newLayer = bgLayers[newIndex];
  state.bgApplied = relativePath;

  cancelKenBurns(newLayer);
  for (const animation of newLayer.getAnimations()) {
    try {
      animation.cancel();
    } catch (_) {
      // ignored
    }
  }
  newLayer.style.transform = "none";
  newLayer.style.clipPath = "none";
  newLayer.style.opacity = "1";
  newLayer.style.zIndex = "1";
  if (relativePath) {
    newLayer.style.display = "block";
    const url = assetUrl(relativePath);
    if (newLayer.dataset.url !== url) {
      newLayer.dataset.url = url;
      newLayer.src = url;
    }
  } else {
    newLayer.style.display = "none";
    newLayer.removeAttribute("src");
    delete newLayer.dataset.url;
  }

  const oldVisible = oldLayer && oldLayer.style.display !== "none";
  const canAnimate = state.motion && animate && oldLayer !== newLayer && (relativePath || oldVisible);
  if (!canAnimate) {
    if (oldLayer !== newLayer) hideBgLayer(oldLayer);
    state.activeBgLayer = newIndex;
    if (relativePath) {
      newLayer.style.display = "block";
      newLayer.style.opacity = "1";
      startKenBurns(newLayer);
    }
    return;
  }

  const duration = Math.max(30, Math.min(4000, Number(anim && anim.ms) || 320));
  const targetPath = relativePath || null;
  let animation;
  if (!relativePath) {
    oldLayer.style.zIndex = "1";
    newLayer.style.zIndex = "0";
    animation = oldLayer.animate(
      [{ opacity: 1 }, { opacity: 0 }],
      { duration, easing: "ease-out", fill: "forwards" },
    );
  } else if (anim && anim.kind === "wipe") {
    newLayer.style.zIndex = "2";
    oldLayer.style.zIndex = "1";
    const [from, to] = wipeDirection(anim);
    newLayer.style.clipPath = from;
    animation = newLayer.animate(
      [{ clipPath: from }, { clipPath: to }],
      { duration, easing: "ease-out", fill: "forwards" },
    );
  } else {
    newLayer.style.zIndex = "2";
    oldLayer.style.zIndex = "1";
    newLayer.style.opacity = "0";
    animation = newLayer.animate(
      [{ opacity: 0 }, { opacity: 1 }],
      { duration, easing: "ease-out", fill: "forwards" },
    );
  }
  const transition = { oldLayer, newLayer, newIndex, animation, targetPath };
  state.bgAnimation = transition;
  animation.finished
    .then(() => {
      if (state.bgAnimation === transition) finishBackgroundTransition();
    })
    .catch(() => {});
}

function animateTextEntrance() {
  if (!state.motion) return;
  for (const node of [el.text, el.speaker]) {
    for (const animation of node.getAnimations()) {
      try {
        animation.cancel();
      } catch (_) {
        // ignored
      }
    }
  }
  try {
    el.text.animate(
      [{ opacity: 0, transform: "translateY(6px)" }, { opacity: 1, transform: "translateY(0)" }],
      { duration: 180, easing: "ease-out" },
    );
    el.speaker.animate(
      [{ opacity: 0, transform: "translateY(3px)" }, { opacity: 1, transform: "translateY(0)" }],
      { duration: 150, easing: "ease-out" },
    );
  } catch (_) {
    // ignored
  }
}

function setMotion(enabled) {
  if (state.motion === enabled) return;
  state.motion = enabled;
  el.motionToggle.checked = enabled;
  if (!enabled) {
    for (const layer of bgLayers) {
      cancelKenBurns(layer);
      for (const animation of layer.getAnimations()) {
        try {
          animation.cancel();
        } catch (_) {
          // ignored
        }
      }
      layer.style.transform = "none";
      layer.style.clipPath = "none";
    }
    for (const node of [el.text, el.speaker]) {
      for (const animation of node.getAnimations()) {
        try {
          animation.cancel();
        } catch (_) {
          // ignored
        }
      }
    }
    if (state.bgAnimation) finishBackgroundTransition();
  } else {
    const layer = bgLayers[state.activeBgLayer];
    if (state.bgApplied && layer && layer.style.display !== "none") startKenBurns(layer);
  }
  writeSaved();
}

function tryPlayBgm() {
  if (!state.started || !state.bgmWanted) return;
  bgmAudio.play().catch(() => {
    // Browsers may reject playback until the first user gesture. The start
    // button is a gesture, so this is normally only relevant in odd cases.
  });
}

function setBgm(relativePath) {
  if (state.bgmWanted === relativePath) {
    if (relativePath && bgmAudio.paused) tryPlayBgm();
    return;
  }
  state.bgmWanted = relativePath;
  if (!relativePath) {
    bgmAudio.pause();
    bgmAudio.removeAttribute("src");
    bgmAudio.load();
    delete bgmAudio.dataset.url;
    return;
  }
  const url = assetUrl(relativePath);
  if (bgmAudio.dataset.url !== url) {
    bgmAudio.dataset.url = url;
    bgmAudio.src = url;
    bgmAudio.currentTime = 0;
  }
  if (state.started) tryPlayBgm();
}

function stopBgm() {
  state.bgmWanted = undefined;
  bgmAudio.pause();
  bgmAudio.removeAttribute("src");
  bgmAudio.load();
  delete bgmAudio.dataset.url;
}

function clearAutoTimer() {
  if (state.autoTimer !== null) {
    clearTimeout(state.autoTimer);
    state.autoTimer = null;
  }
}

function stopVoice() {
  if (!state.voice) return;
  const old = state.voice;
  state.voice = null;
  old.onended = null;
  old.onerror = null;
  old.pause();
  old.removeAttribute("src");
  try {
    old.load();
  } catch (_) {
    // ignored
  }
}

function visibleTextForCurrentLine() {
  if (!state.scene || !state.scene.lines[state.line]) return "";
  return pickLocalized(state.scene.lines[state.line].text, state.lang);
}

function scheduleAuto(delayMs) {
  clearAutoTimer();
  if (!state.auto || !state.started) return;
  if (state.line >= state.scene.lines.length - 1 && state.sceneIndex >= state.story.scenes.length - 1) {
    return;
  }
  const token = state.lineToken;
  const text = visibleTextForCurrentLine();
  const baseDelay = Math.max(1500, Math.min(6800, 1100 + text.length * 72));
  const delay = typeof delayMs === "number" ? delayMs : baseDelay;
  state.autoTimer = setTimeout(() => {
    state.autoTimer = null;
    if (!state.auto || token !== state.lineToken || !state.started) return;
    goNext();
  }, delay);
}

function playVoice(relativePath) {
  stopVoice();
  clearAutoTimer();
  if (!relativePath) {
    if (state.auto) scheduleAuto();
    return;
  }

  const audio = new Audio();
  state.voice = audio;
  audio.preload = "auto";
  audio.src = assetUrl(relativePath);
  audio.onended = () => {
    if (state.voice !== audio) return;
    state.voice = null;
    if (state.auto) scheduleAuto(700);
  };
  audio.onerror = () => {
    if (state.voice !== audio) return;
    state.voice = null;
    if (state.auto) scheduleAuto();
  };
  audio.play().catch(() => {
    if (state.voice !== audio) return;
    // If playback is blocked for any reason, don't let auto mode stall.
    if (state.auto) scheduleAuto();
  });
}

function updateTextOnly() {
  if (!state.scene) return;
  const line = state.scene.lines[state.line];
  const speaker = pickLocalized(line.speaker, state.lang).trim();
  const text = pickLocalized(line.text, state.lang).trim();

  el.speaker.textContent = speaker || "旁白";
  el.speaker.classList.toggle("narrator", !speaker);

  el.text.classList.toggle("long", text.length > 68 && text.length <= 132);
  el.text.classList.toggle("very-long", text.length > 132);
  el.text.textContent = text;

  const sceneMeta = state.story.scenes[state.sceneIndex];
  const lineNumber = String(state.line + 1).padStart(3, "0");
  const lineTotal = String(state.scene.lines.length).padStart(3, "0");
  el.progress.textContent = `${sceneMeta.id.toUpperCase()}  ·  ${lineNumber} / ${lineTotal}`;
  el.prevBtn.disabled = state.sceneIndex === 0 && state.line === 0;
  const atEnd =
    state.line === state.scene.lines.length - 1 &&
    state.sceneIndex === state.story.scenes.length - 1;
  el.nextBtn.disabled = atEnd;

  document.title = `${pickLocalized(sceneMeta.title, state.lang) || sceneMeta.id} · ${state.story.brand || "XP3"} 阅读器`;
}

function updateSceneSelectValue() {
  if (state.scene) el.sceneSelect.value = state.scene.id;
}

function renderLine(options = {}) {
  const { media = state.started, forceBg = false, forceBgm = false } = options;
  if (!state.scene) return;
  const line = state.scene.lines[state.line];
  if (!line) return;

  state.lineToken += 1;
  updateTextOnly();
  updateSceneSelectValue();

  if (media) {
    if (forceBg || line.bg !== state.bgApplied) {
      setBackground(line.bg, {
        force: forceBg,
        animate: !forceBg,
        anim: line.anim || null,
      });
    }
    if (forceBgm || line.bgm !== state.bgmWanted) setBgm(line.bgm);
    playVoice(line.voice);
    animateTextEntrance();

    const next = state.scene.lines[state.line + 1];
    if (next && next.bg && next.bg !== line.bg) {
      const preload = new Image();
      preload.src = assetUrl(next.bg);
    }
  }
  writeSaved();
}

async function loadScene(sceneIndex, startLine = 0, options = {}) {
  const { silent = false } = options;
  if (!state.story) return;
  if (sceneIndex < 0 || sceneIndex >= state.story.scenes.length) return;
  const meta = state.story.scenes[sceneIndex];
  const requestId = ++state.sceneRequestId;
  state.loadingScene = true;
  try {
    const response = await fetch(`${state.scenesBase}${meta.id}.json`, { cache: "no-store" });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const data = await response.json();
    if (requestId !== state.sceneRequestId) return;

    clearAutoTimer();
    stopVoice();
    state.lineToken += 1;
    state.sceneIndex = sceneIndex;
    state.scene = data;
    state.line = Math.max(0, Math.min(startLine, data.lines.length - 1));
    if (state.bgAnimation) finishBackgroundTransition();
    state.bgApplied = undefined;
    state.bgmWanted = undefined;
    updateSceneSelectValue();

    if (state.started) {
      // A different scene is a fresh static timeline: stop the old audio and
      // force the first line to re-apply its BGM and background.
      bgmAudio.pause();
      bgmAudio.removeAttribute("src");
      bgmAudio.load();
      delete bgmAudio.dataset.url;
      renderLine({ media: true, forceBg: true, forceBgm: true });
    } else {
      // Keep the cover on top of the unopened reader.
      renderLine({ media: false });
    }
    if (!silent && state.started) {
      showToast(`${state.story.chapters.find((c) => c.id === meta.chapter)?.label || ""} · ${pickLocalized(meta.title, state.lang)}`);
    }
  } catch (error) {
    console.error(error);
    showToast("这一幕加载失败，请确认本地资源完整。");
  } finally {
    if (requestId === state.sceneRequestId) state.loadingScene = false;
  }
}

function goNext() {
  if (!state.started || !state.scene || state.loadingScene) return;
  clearAutoTimer();
  if (state.line < state.scene.lines.length - 1) {
    state.line += 1;
    renderLine({ media: true });
    return;
  }
  if (state.sceneIndex < state.story.scenes.length - 1) {
    loadScene(state.sceneIndex + 1, 0);
    return;
  }
  state.auto = false;
  el.autoToggle.checked = false;
  clearAutoTimer();
  stopVoice();
  showToast("已读完 52 幕。刷新页面可重新开始。", 3200);
  updateTextOnly();
}

function goPrev() {
  if (!state.started || !state.scene || state.loadingScene) return;
  clearAutoTimer();
  if (state.line > 0) {
    state.line -= 1;
    renderLine({ media: true });
    return;
  }
  if (state.sceneIndex > 0) {
    const previous = sceneByIndex(state.sceneIndex - 1);
    loadScene(state.sceneIndex - 1, previous.lines - 1);
  }
}

function buildLanguageButtons() {
  el.langs.textContent = "";
  for (const [code, label] of state.story.languages) {
    const button = document.createElement("button");
    button.type = "button";
    button.className = "lang-btn" + (code === state.lang ? " active" : "");
    button.dataset.lang = code;
    button.textContent = label;
    button.setAttribute("aria-pressed", code === state.lang ? "true" : "false");
    button.addEventListener("click", () => setLanguage(code));
    el.langs.appendChild(button);
  }
}

function refreshLanguageButtons() {
  for (const button of el.langs.querySelectorAll(".lang-btn")) {
    const active = button.dataset.lang === state.lang;
    button.classList.toggle("active", active);
    button.setAttribute("aria-pressed", active ? "true" : "false");
  }
}

function buildSceneSelect() {
  const previous = state.scene ? state.scene.id : null;
  el.sceneSelect.textContent = "";
  const groups = new Map();
  for (const scene of state.story.scenes) {
    if (!groups.has(scene.chapter)) {
      const optgroup = document.createElement("optgroup");
      const chapter = state.story.chapters.find((c) => c.id === scene.chapter);
      optgroup.label = chapter?.label || `第 ${scene.chapter} 章`;
      groups.set(scene.chapter, optgroup);
    }
    const option = document.createElement("option");
    option.value = scene.id;
    option.textContent = `${scene.id} · ${pickLocalized(scene.title, state.lang)}`;
    groups.get(scene.chapter).appendChild(option);
  }
  for (const group of groups.values()) el.sceneSelect.appendChild(group);
  if (previous) el.sceneSelect.value = previous;
}

function buildGameSelect() {
  el.gameSelect.textContent = "";
  for (const game of state.library) {
    const option = document.createElement("option");
    option.value = game.id;
    option.textContent = game.title;
    el.gameSelect.appendChild(option);
  }
  el.gameSelect.value = state.gameId;
}

function setLanguage(code) {
  if (!state.story || state.lang === code) return;
  state.lang = code;
  refreshLanguageButtons();
  buildSceneSelect();
  updateSceneSelectValue();
  if (state.scene) {
    updateTextOnly();
    if (state.auto && !state.voice && state.started) scheduleAuto();
  }
  writeSaved();
}

function setAuto(enabled) {
  state.auto = enabled;
  el.autoToggle.checked = enabled;
  writeSaved();
  if (!state.started) return;
  clearAutoTimer();
  if (!enabled) return;
  if (state.voice && !state.voice.ended) {
    // Wait for the voice's ended handler to schedule the next line.
  } else {
    scheduleAuto();
  }
}

function startReading() {
  if (!state.story || !state.scene || state.started) return;
  state.started = true;
  document.body.classList.add("started");
  renderLine({ media: true, forceBg: true, forceBgm: true });
}

async function boot() {
  const urlParams = new URLSearchParams(window.location.search);
  const libraryResponse = await fetch("games.json", { cache: "no-store" });
  if (!libraryResponse.ok) throw new Error(`games.json HTTP ${libraryResponse.status}`);
  const library = await libraryResponse.json();
  state.library = library.games;
  if (!state.library || !state.library.length) throw new Error("games.json has no games");
  const requested = urlParams.get("game");
  state.gameMeta = state.library.find((game) => game.id === requested) || state.library[0];
  state.gameId = state.gameMeta.id;
  state.assetPrefix = `assets/${state.gameId}/`;
  state.scenesBase = `games/${state.gameId}/scenes/`;

  const storyResponse = await fetch(state.gameMeta.story, { cache: "no-store" });
  if (!storyResponse.ok) throw new Error(`story.json HTTP ${storyResponse.status}`);
  state.story = await storyResponse.json();

  el.brandMain.textContent = state.story.brand || state.gameMeta.brand || "XP3 READER";
  el.displayTitle.textContent = state.story.displayTitle || state.gameMeta.displayTitle || state.story.game;
  el.displaySubtitle.textContent = state.story.displaySubtitle || state.gameMeta.displaySubtitle || "";

  const saved = readSaved();
  const validLangs = new Set(state.story.languages.map(([code]) => code));
  if (saved && validLangs.has(saved.lang)) state.lang = saved.lang;
  else if (state.story.defaultLanguage) state.lang = state.story.defaultLanguage;
  state.auto = saved ? Boolean(saved.auto) : false;
  el.autoToggle.checked = state.auto;
  state.motion = saved && typeof saved.motion === "boolean" ? saved.motion : true;
  el.motionToggle.checked = state.motion;
  buildGameSelect();
  buildLanguageButtons();
  buildSceneSelect();

  let sceneIndex = 0;
  let startLine = 0;
  if (saved) {
    const idx = state.story.scenes.findIndex((s) => s.id === saved.sceneId);
    if (idx >= 0) {
      sceneIndex = idx;
      startLine = Math.max(0, Number(saved.line) || 0);
    }
  }
  // Optional deep-link for a demo/test line:
  // ?game=kinsenka&scene=scn01_01&line=57&autostart=1
  const linkedScene = urlParams.get("scene");
  if (linkedScene) {
    const linkedIndex = state.story.scenes.findIndex((s) => s.id === linkedScene);
    if (linkedIndex >= 0) {
      sceneIndex = linkedIndex;
      startLine = Math.max(0, Number(urlParams.get("line")) || 0);
    }
  }

  showCover();
  await loadScene(sceneIndex, startLine, { silent: true });
  state.ready = true;

  el.startBtn.addEventListener("click", (event) => {
    event.stopPropagation();
    startReading();
  });
  el.nextBtn.addEventListener("click", (event) => {
    event.stopPropagation();
    goNext();
  });
  el.prevBtn.addEventListener("click", (event) => {
    event.stopPropagation();
    goPrev();
  });
  el.sceneSelect.addEventListener("change", () => {
    const index = state.story.scenes.findIndex((s) => s.id === el.sceneSelect.value);
    if (index >= 0) loadScene(index, 0, { silent: false });
  });
  el.gameSelect.addEventListener("change", () => {
    const params = new URLSearchParams(window.location.search);
    params.set("game", el.gameSelect.value);
    params.delete("autostart");
    window.location.search = params.toString();
  });
  el.autoToggle.addEventListener("change", () => setAuto(el.autoToggle.checked));
  el.motionToggle.addEventListener("change", () => setMotion(el.motionToggle.checked));

  el.app.addEventListener("click", (event) => {
    if (!state.started) return;
    if (event.target.closest("button, select, input, label, a, #toast")) return;
    goNext();
  });

  window.addEventListener("keydown", (event) => {
    const target = event.target;
    const isControl =
      target instanceof HTMLElement &&
      (target.closest("select, input, textarea") !== null);
    if (!state.started) {
      if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        startReading();
      }
      return;
    }
    if (isControl) return;
    if (target instanceof HTMLElement && target.closest("button")) {
      if (event.key !== "a" && event.key !== "A") return;
    }
    if (event.key === " " || event.key === "Enter" || event.key === "ArrowRight" || event.key === "PageDown") {
      event.preventDefault();
      goNext();
    } else if (event.key === "ArrowLeft" || event.key === "PageUp") {
      event.preventDefault();
      goPrev();
    } else if (event.key === "a" || event.key === "A") {
      setAuto(!state.auto);
    } else if (event.key === "m" || event.key === "M") {
      setMotion(!state.motion);
    }
  });

  // Make the start view useful even if the cover image is slow to decode.
  if (state.story.cover) {
    const preload = new Image();
    preload.src = assetUrl(state.story.cover);
  }

  // Small headless-test / quick-demo hook. Normal usage still goes through
  // the start button so that the browser permits audio playback.
  if (urlParams.get("autostart") === "1") startReading();
}

boot().catch((error) => {
  console.error(error);
  showToast("本地阅读器数据加载失败，请先运行 build_library.py。", 5000);
});
