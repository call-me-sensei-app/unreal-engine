// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Modular Loader — loads ONLY the modules selected in manifest.json.
// Zero pthreads, zero COOP/COEP, zero networking code when "net" is not enabled.

(async function () {
  const cfg = window.__NANO_MANIFEST__ || (await (await fetch("manifest.json")).json());
  const modules = new Set(cfg.modules || ["core"]);
  const canvas = document.getElementById("canvas");

  // Forward Unreal -> Host messages to ReactNativeWebView, Android JavascriptInterface, and DOM events
  globalThis.__nanoEmitToHost = function (target, method, payload) {
    const jsonMsg = JSON.stringify({ target, method, payload });
    try {
      if (globalThis.ReactNativeWebView && typeof globalThis.ReactNativeWebView.postMessage === "function") {
        globalThis.ReactNativeWebView.postMessage(jsonMsg);
      }
      if (globalThis.AndroidUnrealEmbed && typeof globalThis.AndroidUnrealEmbed.onMessage === "function") {
        globalThis.AndroidUnrealEmbed.onMessage(target, method, payload);
      }
      window.dispatchEvent(new CustomEvent("ue-embed-message", { detail: { target, method, payload } }));
    } catch (e) {
      console.error("UnrealEmbed emit failed:", e);
    }
  };

  async function loadStandaloneWasm(url) {
    const resp = await fetch(url);
    const bytes = await resp.arrayBuffer();
    const { instance } = await WebAssembly.instantiate(bytes, {});
    return instance.exports;
  }

  // Parallel fetch: core runtime + binary scene + ONLY the opt-in side-modules listed in manifest!
  const tasks = [
    CreateUnrealNanoWeb({ locateFile: (p) => p }),
    fetch(cfg.scene || "scene.nscene").then((r) => r.arrayBuffer()),
    modules.has("physics") ? loadStandaloneWasm("nano_physics.wasm") : Promise.resolve(null),
    modules.has("particles") ? loadStandaloneWasm("nano_particles.wasm") : Promise.resolve(null),
    modules.has("net") ? loadStandaloneWasm("nano_net.wasm") : Promise.resolve(null),
    modules.has("audio") ? loadStandaloneWasm("nano_audio.wasm") : Promise.resolve(null),
  ];

  const [core, sceneBuf, phys, vfx, net, audio] = await Promise.all(tasks);

  // Resize canvas with capped DPR for mobile low-spec fill-rate budget (Adreno 610 / Mali-G57)
  function fitCanvas() {
    const dpr = Math.min(window.devicePixelRatio || 1, cfg.maxDpr || 1.5);
    const w = Math.max(1, Math.round(window.innerWidth * dpr));
    const h = Math.max(1, Math.round(window.innerHeight * dpr));
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w;
      canvas.height = h;
      core._nano_resize(w, h);
    }
  }
  const initW = Math.max(1, Math.round(window.innerWidth * Math.min(window.devicePixelRatio || 1, cfg.maxDpr || 1.5)));
  const initH = Math.max(1, Math.round(window.innerHeight * Math.min(window.devicePixelRatio || 1, cfg.maxDpr || 1.5)));
  canvas.width = initW;
  canvas.height = initH;

  const selPtr = core.stringToNewUTF8("#canvas");
  const modPtr = core.stringToNewUTF8(Array.from(modules).join(","));
  const rc = core._nano_init(selPtr, initW, initH, modPtr);
  core._free(selPtr);
  core._free(modPtr);
  if (rc !== 0) {
    globalThis.__nanoEmitToHost("__embed", "error", JSON.stringify({ error: "webgl2_init_failed", code: rc }));
    return;
  }

  // Upload binary .nscene into Wasm32 heap and initialize GPU meshes
  const sceneU8 = new Uint8Array(sceneBuf);
  const scenePtr = core._malloc(sceneU8.byteLength);
  core.HEAPU8.set(sceneU8, scenePtr);
  const instCount = core._nano_load_scene(scenePtr, sceneU8.byteLength);
  core._free(scenePtr);

  // Initialize optional side-modules ONLY if present in this game's bundle
  let physScratchPtr = 0;
  if (phys) {
    phys.phys_init();
    for (let i = 0; i < 12; i++) {
      const a = (2 * Math.PI * i) / 12;
      phys.phys_add_pillar(Math.cos(a) * 780, Math.sin(a) * 780, 46, 390);
    }
    phys.phys_spawn_burst(0, 0, 140, 14);
    physScratchPtr = core._malloc(48 * 32);
  }

  let vfxScratchPtr = 0;
  if (vfx) {
    vfx.vfx_init();
    vfx.vfx_spawn_burst(0, 0, 110, 64);
    vfxScratchPtr = core._malloc(512 * 32);
  }

  let netPosePtr = 0;
  if (net) {
    net.net_init();
    netPosePtr = core._malloc(5 * 4);
  }

  let audioCtx = null;
  function playAudioPing(freq) {
    if (!audio) return;
    try {
      if (!audioCtx) audioCtx = new (window.AudioContext || window.webkitAudioContext)();
      audio.audio_trigger(freq || 520, 0, 0.45);
      const frames = audio.audio_block_frames();
      const buf = audioCtx.createBuffer(2, frames * 8, audioCtx.sampleRate);
      const chL = buf.getChannelData(0), chR = buf.getChannelData(1);
      for (let b = 0; b < 8; b++) {
        const ptr = audio.audio_render_block(audioCtx.sampleRate);
        const pcm = new Float32Array(audio.memory.buffer, ptr, frames * 2);
        for (let i = 0; i < frames; i++) {
          chL[b * frames + i] = pcm[i * 2];
          chR[b * frames + i] = pcm[i * 2 + 1];
        }
      }
      const src = audioCtx.createBufferSource();
      src.buffer = buf;
      src.connect(audioCtx.destination);
      src.start();
    } catch (_) {}
  }

  // Install window.UnrealEmbed JS <-> Wasm32 bridge (100% parity with full UE 5.9 UnrealEmbed!)
  function sendToCore(target, method, payload) {
    if (target === "LowSpecBench" && method === "spawnPhysicsBurst") {
      if (phys) {
        phys.phys_spawn_burst(0, 0, 160, Number(payload) || 10);
        playAudioPing(380);
        globalThis.__nanoEmitToHost("LowSpecBench", "physicsBurst", JSON.stringify({ active: phys.phys_get_count() }));
      } else {
        globalThis.__nanoEmitToHost("LowSpecBench", "moduleDisabled", JSON.stringify({ module: "physics" }));
      }
      return;
    }
    if (target === "LowSpecBench" && method === "spawnParticleBurst") {
      if (vfx) {
        vfx.vfx_spawn_burst(0, 0, 120, Number(payload) || 80);
        playAudioPing(660);
        globalThis.__nanoEmitToHost("LowSpecBench", "particleBurst", JSON.stringify({ active: vfx.vfx_get_count() }));
      } else {
        globalThis.__nanoEmitToHost("LowSpecBench", "moduleDisabled", JSON.stringify({ module: "particles" }));
      }
      return;
    }
    const t = core.stringToNewUTF8(String(target || ""));
    const m = core.stringToNewUTF8(String(method || ""));
    const p = core.stringToNewUTF8(String(payload || ""));
    try {
      core._nano_dispatch_embed(t, m, p);
    } finally {
      core._free(t);
      core._free(m);
      core._free(p);
    }
  }

  globalThis.UnrealEmbed = {
    sendMessage: sendToCore,
    ping: () => sendToCore("__embed", "ping", ""),
    getMetrics: () => sendToCore("__embed", "getMetrics", ""),
    trimMemory: () => sendToCore("__embed", "trimMemory", ""),
    setPause: (paused) => sendToCore("__embed", "setPause", paused ? "true" : "false"),
    manifest: cfg,
  };

  // Touch & mouse orbit controls
  let dragging = false, lastX = 0, lastY = 0;
  canvas.addEventListener("pointerdown", (e) => {
    dragging = true;
    lastX = e.clientX;
    lastY = e.clientY;
    canvas.setPointerCapture(e.pointerId);
  });
  canvas.addEventListener("pointermove", (e) => {
    if (!dragging) return;
    core._nano_pointer_drag(e.clientX - lastX, e.clientY - lastY);
    lastX = e.clientX;
    lastY = e.clientY;
  });
  const endDrag = () => { dragging = false; };
  canvas.addEventListener("pointerup", endDrag);
  canvas.addEventListener("pointercancel", endDrag);
  window.addEventListener("resize", fitCanvas);

  // Ready signal
  globalThis.__nanoEmitToHost("__embed", "ready", JSON.stringify({
    runtime: "UnrealNanoWeb",
    modules: Array.from(modules),
    instances: instCount,
    bundleBytes: cfg.bundleBytes || null,
  }));
  window.dispatchEvent(new CustomEvent("ue-embed-ready"));

  let lastTs = performance.now();
  let lastTelemetryTs = lastTs;
  let lastNetTs = lastTs;

  function tick(now) {
    const dt = Math.min(0.05, Math.max(0.001, (now - lastTs) * 0.001));
    lastTs = now;

    if (phys) {
      const n = phys.phys_step(dt);
      if (n > 0) {
        const src = new Uint8Array(phys.memory.buffer, phys.phys_get_buffer(), n * 32);
        core.HEAPU8.set(src, physScratchPtr);
      }
      core._nano_set_physics_instances(physScratchPtr, n);
    }

    if (vfx) {
      const n = vfx.vfx_step(dt);
      if (n > 0) {
        const src = new Uint8Array(vfx.memory.buffer, vfx.vfx_get_buffer(), n * 32);
        core.HEAPU8.set(src, vfxScratchPtr);
      }
      core._nano_set_particle_buffer(vfxScratchPtr, n);
    }

    // Optional binary replication snapshot (only runs when "net" module is bundled!)
    if (net && now - lastNetTs >= 100) {
      lastNetTs = now;
      let off = net.net_begin_snapshot(now >>> 0);
      for (let i = 0; i < instCount; i++) {
        if (core._nano_get_actor_pose(i, netPosePtr)) {
          const f = new Float32Array(core.HEAPU8.buffer, netPosePtr, 5);
          off = net.net_append_actor(off, i, f[0], f[1], f[2], f[3], f[4] | 0);
        }
      }
      const pktLen = net.net_commit_snapshot(off);
      if (globalThis.__nanoNetSend && pktLen > 0) {
        globalThis.__nanoNetSend(new Uint8Array(net.memory.buffer, net.net_get_tx_buffer(), pktLen));
      }
    }

    core._nano_frame(dt);

    // 1 Hz live telemetry emission matching LowSpecBenchHUD.cpp
    if (now - lastTelemetryTs >= 1000) {
      lastTelemetryTs = now;
      sendToCore("__embed", "getMetrics", "");
    }

    requestAnimationFrame(tick);
  }
  requestAnimationFrame(tick);
})();
