// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// CHIDORI SHRINE — Modular Loader + Live "Module X-Ray" Hot-Toggle Controller + UnrealEmbed Bridge.

(async function () {
  const manifest = await (await fetch("manifest.json")).json();
  const canvas = document.getElementById("canvas");

  // Module hot-toggle state (live proof that each subsystem is an independent Wasm32 side-module!)
  const enabled = {
    core: true,
    spring: manifest.modules.includes("spring"),
    physics: manifest.modules.includes("physics"),
    particles: manifest.modules.includes("particles"),
    audio: manifest.modules.includes("audio"),
    net: manifest.modules.includes("net"),
  };

  const sizeMap = {};
  for (const f of manifest.files || []) sizeMap[f.file] = f;

  async function loadSide(file) {
    const resp = await fetch(file);
    const bytes = await resp.arrayBuffer();
    const { instance } = await WebAssembly.instantiate(bytes, {});
    return instance.exports;
  }

  const [core, sceneBuf, spring, phys, vfx, audio] = await Promise.all([
    CreateChidoriShrine({ locateFile: (p) => p }),
    fetch("shrine.chds").then((r) => r.arrayBuffer()),
    enabled.spring ? loadSide("nano_spring.wasm") : Promise.resolve(null),
    enabled.physics ? loadSide("chidori_physics.wasm") : Promise.resolve(null),
    enabled.particles ? loadSide("chidori_particles.wasm") : Promise.resolve(null),
    enabled.audio ? loadSide("chidori_audio.wasm") : Promise.resolve(null),
  ]);

  let audioCtx = null;
  function playSynth(kind, combo) {
    if (!audio || !enabled.audio) return;
    try {
      if (!audioCtx) audioCtx = new (window.AudioContext || window.webkitAudioContext)();
      if (audioCtx.state === "suspended") audioCtx.resume();
      const ptr = audio.caudio_synth(kind, combo || 0, audioCtx.sampleRate);
      const n = audio.caudio_num_samples();
      const pcm = new Float32Array(audio.memory.buffer, ptr, n);
      const buf = audioCtx.createBuffer(1, n, audioCtx.sampleRate);
      buf.getChannelData(0).set(pcm);
      const src = audioCtx.createBufferSource();
      src.buffer = buf;
      src.connect(audioCtx.destination);
      src.start();
    } catch (_) {}
  }

  function emitHost(target, method, payload) {
    const msg = JSON.stringify({ target, method, payload });
    try {
      if (globalThis.ReactNativeWebView && globalThis.ReactNativeWebView.postMessage) {
        globalThis.ReactNativeWebView.postMessage(msg);
      }
      if (globalThis.AndroidUnrealEmbed && globalThis.AndroidUnrealEmbed.onMessage) {
        globalThis.AndroidUnrealEmbed.onMessage(target, method, payload);
      }
      window.dispatchEvent(new CustomEvent("ue-embed-message", { detail: { target, method, payload } }));
    } catch (_) {}
  }
  globalThis.__chidoriEmit = emitHost;

  globalThis.__chidoriOnSlash = function (x, y, z, dx, dy, combo, shattered) {
    if (spring && enabled.spring) spring.spring_impulse(1.4);
    if (vfx && enabled.particles) vfx.cvfx_slash_burst(x, y, z, dx, dy, 65);
    if (phys && enabled.physics) {
      phys.cphys_shatter(x + dx * 120, y + dy * 120, z + 35, dx, dy, shattered > 0 ? 16 : 9);
      phys.cphys_shockwave(x, y, 420, 480);
    }
    playSynth(0, combo);
    if (shattered > 0) setTimeout(() => playSynth(1, combo + 3), 55);
  };

  function fitCanvas() {
    const dpr = Math.min(window.devicePixelRatio || 1, 1.5);
    const w = Math.max(1, Math.round(window.innerWidth * dpr));
    const h = Math.max(1, Math.round(window.innerHeight * dpr));
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w; canvas.height = h;
      core._ch_resize(w, h);
    }
  }
  const dpr0 = Math.min(window.devicePixelRatio || 1, 1.5);
  canvas.width = Math.max(1, Math.round(window.innerWidth * dpr0));
  canvas.height = Math.max(1, Math.round(window.innerHeight * dpr0));

  const selPtr = core.stringToNewUTF8("#canvas");
  const rc = core._ch_init(selPtr, canvas.width, canvas.height);
  core._free(selPtr);
  if (rc !== 0) {
    emitHost("__embed", "error", JSON.stringify({ error: "webgl2_failed", rc }));
    return;
  }

  // Load compiled binary shrine.chds
  const u8 = new Uint8Array(sceneBuf);
  const sp = core._malloc(u8.byteLength);
  core.HEAPU8.set(u8, sp);
  core._ch_load_scene(sp, u8.byteLength);
  core._free(sp);

  // Scratch buffers for zero-copy side-module transfer
  const heroStatePtr = core._malloc(6 * 4);
  const scarfScratch = core._malloc(24 * 32);
  const shardScratch = core._malloc(64 * 32);
  const vfxScratch = core._malloc(640 * 32);

  if (spring) spring.spring_init(-14, 0, 164);
  if (phys) { phys.cphys_init(); phys.cphys_shatter(0, 0, 140, -1, 0.2, 12); }
  if (vfx) vfx.cvfx_init();

  function syncModMask() {
    const mask =
      1 |
      (enabled.spring ? 2 : 0) |
      (enabled.physics ? 4 : 0) |
      (enabled.particles ? 8 : 0) |
      (enabled.audio ? 16 : 0);
    core._ch_set_module_flags(mask);
    updateModulePills();
  }

  function activeBytes() {
    let raw = (sizeMap["chidori_core.wasm"]?.raw || 0) + (sizeMap["chidori_core.js"]?.raw || 0) +
              (sizeMap["chidori_loader.js"]?.raw || 0) + (sizeMap["shrine.chds"]?.raw || 0) +
              (sizeMap["index.html"]?.raw || 0);
    let br = (sizeMap["chidori_core.wasm"]?.br || 0) + (sizeMap["chidori_core.js"]?.br || 0) +
             (sizeMap["chidori_loader.js"]?.br || 0) + (sizeMap["shrine.chds"]?.br || 0) +
             (sizeMap["index.html"]?.br || 0);
    const add = (key, fname) => { if (enabled[key] && sizeMap[fname]) { raw += sizeMap[fname].raw; br += sizeMap[fname].br; } };
    add("spring", "nano_spring.wasm");
    add("physics", "chidori_physics.wasm");
    add("particles", "chidori_particles.wasm");
    add("audio", "chidori_audio.wasm");
    add("net", "nano_net.wasm");
    return { raw, br };
  }

  function updateModulePills() {
    const b = activeBytes();
    const budgetEl = document.getElementById("budget");
    if (budgetEl) {
      budgetEl.textContent = `${(b.raw / 1024).toFixed(1)} KB raw · ${(b.br / 1024).toFixed(1)} KB Brotli`;
    }
    document.querySelectorAll("[data-mod]").forEach((btn) => {
      const m = btn.getAttribute("data-mod");
      btn.classList.toggle("on", !!enabled[m]);
    });
  }

  // Wire live UI buttons & Module X-Ray hot toggles
  document.querySelectorAll("[data-mod]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const m = btn.getAttribute("data-mod");
      if (m === "core" || m === "net") return;
      enabled[m] = !enabled[m];
      syncModMask();
      if (m === "audio" && enabled.audio) playSynth(1, 4);
    });
  });

  document.querySelectorAll("[data-tod]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const tod = Number(btn.getAttribute("data-tod"));
      core._ch_set_tod(tod);
      document.querySelectorAll("[data-tod]").forEach((b) => b.classList.toggle("active", b === btn));
      playSynth(1, tod * 2);
    });
  });

  const btnSlash = document.getElementById("btnSlash");
  if (btnSlash) btnSlash.addEventListener("click", () => core._ch_trigger_slash());
  const btnDash = document.getElementById("btnDash");
  if (btnDash) btnDash.addEventListener("click", () => { core._ch_trigger_dash(); playSynth(2, 0); if (spring && enabled.spring) spring.spring_impulse(1.8); });

  // Keyboard controls (WASD / Arrows + Space Slash + Shift Dash + 1/2/3 Time of Day)
  const keys = new Set();
  function updateMove() {
    let mx = 0, my = 0;
    if (keys.has("KeyW") || keys.has("ArrowUp")) mx -= 1;
    if (keys.has("KeyS") || keys.has("ArrowDown")) mx += 1;
    if (keys.has("KeyA") || keys.has("ArrowLeft")) my -= 1;
    if (keys.has("KeyD") || keys.has("ArrowRight")) my += 1;
    core._ch_set_move_input(mx, my);
  }
  window.addEventListener("keydown", (e) => {
    if (e.code === "Space") { e.preventDefault(); core._ch_trigger_slash(); return; }
    if (e.code === "ShiftLeft" || e.code === "ShiftRight") { core._ch_trigger_dash(); playSynth(2, 0); return; }
    if (e.code === "Digit1") core._ch_set_tod(0);
    if (e.code === "Digit2") core._ch_set_tod(1);
    if (e.code === "Digit3") core._ch_set_tod(2);
    keys.add(e.code); updateMove();
  });
  window.addEventListener("keyup", (e) => { keys.delete(e.code); updateMove(); });

  // Pointer orbit + quick tap-to-slash!
  let drag = false, moved = 0, lx = 0, ly = 0;
  canvas.addEventListener("pointerdown", (e) => { drag = true; moved = 0; lx = e.clientX; ly = e.clientY; canvas.setPointerCapture(e.pointerId); });
  canvas.addEventListener("pointermove", (e) => {
    if (!drag) return;
    const dx = e.clientX - lx, dy = e.clientY - ly;
    moved += Math.abs(dx) + Math.abs(dy);
    core._ch_pointer_drag(dx, dy);
    lx = e.clientX; ly = e.clientY;
  });
  canvas.addEventListener("pointerup", () => { if (drag && moved < 10) core._ch_trigger_slash(); drag = false; });
  canvas.addEventListener("pointercancel", () => { drag = false; });
  window.addEventListener("resize", fitCanvas);

  // Full UnrealEmbed bridge parity
  function sendEmbed(target, method, payload) {
    const t = core.stringToNewUTF8(String(target || ""));
    const m = core.stringToNewUTF8(String(method || ""));
    const p = core.stringToNewUTF8(String(payload || ""));
    try { core._ch_dispatch_embed(t, m, p); } finally { core._free(t); core._free(m); core._free(p); }
  }
  globalThis.UnrealEmbed = {
    sendMessage: sendEmbed,
    ping: () => sendEmbed("__embed", "ping", ""),
    getMetrics: () => sendEmbed("__embed", "getMetrics", ""),
    trimMemory: () => sendEmbed("__embed", "trimMemory", ""),
    setTod: (t) => core._ch_set_tod(t | 0),
    slash: () => core._ch_trigger_slash(),
    dash: () => core._ch_trigger_dash(),
  };

  window.addEventListener("ue-embed-message", (ev) => {
    const d = ev.detail || {};
    if (d.target === "__embed" && d.method === "metrics") {
      try {
        const m = JSON.parse(d.payload);
        const el = document.getElementById("fpsStat");
        if (el) el.textContent = `${m.fps} FPS (${m.avgMs}ms) · ${m.drawCalls} draws · ${(m.triangles/1000).toFixed(1)}k tris · ${m.grassBlades.toLocaleString()} grass`;
      } catch (_) {}
    }
  });

  syncModMask();
  emitHost("__embed", "ready", JSON.stringify({
    runtime: "ChidoriShrine",
    totalRaw: manifest.totalRaw,
    totalBrotli: manifest.totalBrotli,
    offlineZeroNet: manifest.offlineZeroNet,
  }));
  window.dispatchEvent(new CustomEvent("ue-embed-ready"));

  let lastTs = performance.now();
  let lastStat = lastTs;
  function tick(now) {
    const dt = Math.min(0.05, Math.max(0.001, (now - lastTs) * 0.001));
    lastTs = now;

    core._ch_get_hero_state(heroStatePtr);
    const hs = new Float32Array(core.HEAPU8.buffer, heroStatePtr, 6);

    if (spring && enabled.spring) {
      const nv = spring.spring_step(dt, hs[0], hs[1], hs[2], hs[3], hs[4], 1.15);
      core.HEAPU8.set(new Uint8Array(spring.memory.buffer, spring.spring_get_verts(), nv * 32), scarfScratch);
      core._ch_set_scarf_verts(scarfScratch, nv);
    }
    if (phys && enabled.physics) {
      const ns = phys.cphys_step(dt);
      if (ns > 0) core.HEAPU8.set(new Uint8Array(phys.memory.buffer, phys.cphys_get_buffer(), ns * 32), shardScratch);
      core._ch_set_shards(shardScratch, ns);
    }
    if (vfx && enabled.particles) {
      const np = vfx.cvfx_step(dt, hs[5]);
      if (np > 0) core.HEAPU8.set(new Uint8Array(vfx.memory.buffer, vfx.cvfx_get_buffer(), np * 32), vfxScratch);
      core._ch_set_particles(vfxScratch, np);
    }

    core._ch_frame(dt);

    if (now - lastStat >= 600) {
      lastStat = now;
      sendEmbed("__embed", "getMetrics", "");
    }
    requestAnimationFrame(tick);
  }
  requestAnimationFrame(tick);
})();
