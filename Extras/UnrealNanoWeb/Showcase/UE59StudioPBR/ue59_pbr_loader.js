// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UE 5.9 AAA PBR Nano-Web Loader — Tiny (< 100 KB) Modular Wasm32 Engine + Real UE 5.9 Assets!

(async function () {
  const manifest = await (await fetch("manifest.json")).json();
  const canvas = document.getElementById("canvas");

  let lightMode = false;
  let motesEnabled = true;

  function emitHost(target, method, payload) {
    try {
      if (globalThis.ReactNativeWebView && globalThis.ReactNativeWebView.postMessage) {
        globalThis.ReactNativeWebView.postMessage(JSON.stringify({ target, method, payload }));
      }
      if (globalThis.AndroidUnrealEmbed && globalThis.AndroidUnrealEmbed.onMessage) {
        globalThis.AndroidUnrealEmbed.onMessage(target, method, payload);
      }
      window.dispatchEvent(new CustomEvent("ue-embed-message", { detail: { target, method, payload } }));
    } catch (_) {}
  }
  globalThis.__ue59Emit = emitHost;

  async function loadSideWasm(url) {
    const r = await fetch(url);
    const b = await r.arrayBuffer();
    const { instance } = await WebAssembly.instantiate(b, {});
    return instance.exports;
  }

  async function loadBin(url) {
    const r = await fetch(url);
    if (!r.ok) return null;
    return new Uint8Array(await r.arrayBuffer());
  }

  async function loadTextureRgba(url) {
    const r = await fetch(url);
    if (!r.ok) return null;
    const blob = await r.blob();
    const bmp = await createImageBitmap(blob, { colorSpaceConversion: "none" });
    const c = document.createElement("canvas");
    c.width = bmp.width;
    c.height = bmp.height;
    const ctx = c.getContext("2d");
    ctx.drawImage(bmp, 0, 0);
    const img = ctx.getImageData(0, 0, bmp.width, bmp.height);
    bmp.close();
    return { w: img.width, h: img.height, data: new Uint8Array(img.data.buffer) };
  }

  let contextLost = false;
  canvas.addEventListener("webglcontextlost", (e) => { e.preventDefault(); contextLost = true; });
  canvas.addEventListener("webglcontextrestored", () => { location.reload(); });

  // 1. Boot tiny (< 100 KB) Wasm32 UE 5.9 PBR Engine + optional Niagara-Lite particles
  const wantVfx = !Array.isArray(manifest.sideModules) || manifest.sideModules.includes("NIAGARA_VFX");
  const [core, vfx] = await Promise.all([
    CreateUE59PBR({ locateFile: (p) => p }),
    wantVfx ? loadSideWasm("nano_particles.wasm").catch(() => null) : Promise.resolve(null),
  ]);

  function fitCanvas() {
    const dpr = Math.min(window.devicePixelRatio || 1, 2.0);
    const w = Math.max(1, Math.round(window.innerWidth * dpr));
    const h = Math.max(1, Math.round(window.innerHeight * dpr));
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w;
      canvas.height = h;
      core._ue59_resize(w, h);
    }
  }
  const dpr0 = Math.min(window.devicePixelRatio || 1, 2.0);
  canvas.width = Math.max(1, Math.round(window.innerWidth * dpr0));
  canvas.height = Math.max(1, Math.round(window.innerHeight * dpr0));

  const selPtr = core.stringToNewUTF8("#canvas");
  const hdrStatus = core._ue59_init(selPtr, canvas.width, canvas.height);
  core._free(selPtr);
  if (hdrStatus < 0) {
    emitHost("__embed", "error", JSON.stringify({ error: "webgl2_init_failed" }));
    return;
  }

  const statEl = document.getElementById("fpsStat");
  if (statEl) statEl.textContent = "Streaming real UE 5.9 Quinn & Manny + 2K/1K PBR maps...";

  // 2. Stream REAL UE 5.9 Skeletal Meshes, Motion-Capture Animations & 12 PBR Texture Maps in parallel!
  const texNames = [
    "assets/quinn_01_d.webp", "assets/quinn_01_n.webp", "assets/quinn_01_mra.webp",
    "assets/quinn_02_d.webp", "assets/quinn_02_n.webp", "assets/quinn_02_mra.webp",
    "assets/manny_01_d.webp", "assets/manny_01_n.webp", "assets/manny_01_mra.webp",
    "assets/manny_02_d.webp", "assets/manny_02_n.webp", "assets/manny_02_mra.webp",
  ];

  const [quinnBin, mannyBin, idleBin, attackBin, jogBin, ...textures] = await Promise.all([
    loadBin("assets/quinn.ue59mesh"),
    loadBin("assets/manny.ue59mesh"),
    loadBin("assets/idle.ue59anim"),
    loadBin("assets/attack.ue59anim"),
    loadBin("assets/jog.ue59anim"),
    ...texNames.map(loadTextureRgba),
  ]);

  function uploadMesh(slot, bin) {
    if (!bin) return;
    const p = core._malloc(bin.byteLength);
    if (!p) { console.error("[UE59] Wasm OOM allocating mesh buffer:", bin.byteLength); return; }
    core.HEAPU8.set(bin, p);
    core._ue59_load_mesh(slot, p, bin.byteLength);
    core._free(p);
  }
  function uploadAnim(slot, bin) {
    if (!bin || typeof core._ue59_load_anim !== "function") return;
    const p = core._malloc(bin.byteLength);
    if (!p) { console.error("[UE59] Wasm OOM allocating anim buffer:", bin.byteLength); return; }
    core.HEAPU8.set(bin, p);
    core._ue59_load_anim(slot, p, bin.byteLength);
    core._free(p);
  }

  uploadMesh(0, quinnBin);
  uploadMesh(1, mannyBin);
  uploadAnim(0, idleBin);
  uploadAnim(1, attackBin);
  uploadAnim(2, jogBin);

  textures.forEach((t, idx) => {
    if (!t) return;
    const p = core._malloc(t.data.byteLength);
    if (!p) { console.error("[UE59] Wasm OOM allocating texture:", idx); return; }
    core.HEAPU8.set(t.data, p);
    core._ue59_upload_tex_rgba(idx, t.w, t.h, p);
    core._free(p);
  });

  // Update budget badge: Engine Code (< 100 KB!) vs Real UE 5.9 Assets
  const bEl = document.getElementById("budget");
  if (bEl && manifest.engineRaw != null) {
    const netText = manifest.offlineZeroNet === false ? "Enabled" : "0 B";
    bEl.innerHTML =
      `Engine Code: <b>${(manifest.engineRaw / 1024).toFixed(1)} KB</b> raw (` +
      `<b>${(manifest.engineBr / 1024).toFixed(1)} KB</b> Brotli) · Net: <b>${netText}</b> ` +
      `<span style="opacity:.65">| UE 5.9 Assets: ${(manifest.assetsRaw / 1048576).toFixed(2)} MB</span>`;
  }

  // Optional Niagara-Lite dust motes buffer (only when both side-module and core export are present!)
  const hasMotes = !!(vfx && typeof core._ue59_set_motes === "function");
  let moteScratch = 0;
  if (hasMotes) {
    vfx.vfx_init();
    moteScratch = core._malloc(384 * 32);
    if (!moteScratch) console.error("[UE59] Wasm OOM allocating mote buffer");
  }

  // Interactive Controls
  document.querySelectorAll("[data-env]").forEach((btn) => {
    btn.addEventListener("click", () => {
      const p = Number(btn.getAttribute("data-env"));
      core._ue59_set_preset(p);
      document.querySelectorAll("[data-env]").forEach((b) => b.classList.toggle("active", b === btn));
    });
  });

  const hasSkinning = typeof core._ue59_set_anims === "function";
  const poseBar = document.getElementById("poseBar");
  if (!hasSkinning && poseBar) poseBar.style.display = "none";
  document.querySelectorAll("[data-pose]").forEach((btn) => {
    btn.addEventListener("click", () => {
      if (!hasSkinning) return;
      const pair = btn.getAttribute("data-pose").split(",").map(Number);
      core._ue59_set_anims(pair[0], pair[1]);
      document.querySelectorAll("[data-pose]").forEach((b) => b.classList.toggle("active", b === btn));
    });
  });

  const btnLight = document.getElementById("btnLightMode");
  if (btnLight) {
    btnLight.addEventListener("click", () => {
      lightMode = !lightMode;
      btnLight.classList.toggle("active", lightMode);
      btnLight.textContent = lightMode ? "Drag: Rotate HDR Rig" : "Drag: Orbit Camera";
    });
  }

  const btnVfx = document.getElementById("btnVfx");
  if (btnVfx) {
    if (!hasMotes) {
      motesEnabled = false;
      btnVfx.style.display = "none";
    } else {
      btnVfx.addEventListener("click", () => {
        motesEnabled = !motesEnabled;
        btnVfx.classList.toggle("active", motesEnabled);
        if (!motesEnabled) core._ue59_set_motes(0, 0);
      });
    }
  }

  let drag = false, lx = 0, ly = 0;
  canvas.addEventListener("pointerdown", (e) => { drag = true; lx = e.clientX; ly = e.clientY; canvas.setPointerCapture(e.pointerId); });
  canvas.addEventListener("pointermove", (e) => {
    if (!drag) return;
    core._ue59_pointer_drag(e.clientX - lx, e.clientY - ly, (lightMode || e.shiftKey) ? 1 : 0);
    lx = e.clientX; ly = e.clientY;
  });
  const endDrag = () => { drag = false; };
  canvas.addEventListener("pointerup", endDrag);
  canvas.addEventListener("pointercancel", endDrag);
  canvas.addEventListener("wheel", (e) => { e.preventDefault(); core._ue59_set_zoom(e.deltaY * 0.25); }, { passive: false });
  window.addEventListener("resize", fitCanvas);

  globalThis.UnrealEmbed = {
    setPreset: (p) => core._ue59_set_preset(p | 0),
    setAnims: (q, m) => { if (hasSkinning) core._ue59_set_anims(q | 0, m | 0); },
    getMetrics: () => { if (typeof core._ue59_emit_metrics === "function") core._ue59_emit_metrics(); },
  };

  window.addEventListener("ue-embed-message", (ev) => {
    const d = ev.detail || {};
    if (d.target === "__embed" && d.method === "metrics" && statEl) {
      try {
        const m = JSON.parse(d.payload);
        const cd = manifest.coreDefines || {};
        const feats = [
          m.hdr16f ? "RGBA16F HDR" : "LDR Fallback",
          cd.UE59_FEAT_BLOOM !== 0 ? "Kawase Bloom" : null,
          cd.UE59_FEAT_PLANAR_REFL !== 0 ? "Planar Refl" : null,
          cd.UE59_FEAT_SHADOWS !== 0 ? "16-tap PCF" : null,
        ].filter(Boolean).join(" + ");
        statEl.textContent =
          `${m.fps} FPS (${m.avgMs}ms) · ${m.drawCalls} draws · ${(m.triangles / 1000).toFixed(1)}k tris · ${feats}`;
      } catch (_) {}
    }
  });

  // Optional URL parameters for preset / pose (?env=0|1|2&pose=0,1&wet=0.85)
  const qs = new URLSearchParams(location.search);
  if (qs.has("env")) {
    const p = Number(qs.get("env")) | 0;
    core._ue59_set_preset(p);
    document.querySelectorAll("[data-env]").forEach((b) => b.classList.toggle("active", Number(b.getAttribute("data-env")) === p));
  }
  if (qs.has("pose") && hasSkinning) {
    const pair = qs.get("pose").split(",").map(Number);
    if (pair.length === 2) {
      core._ue59_set_anims(pair[0] | 0, pair[1] | 0);
      document.querySelectorAll("[data-pose]").forEach((b) => b.classList.toggle("active", b.getAttribute("data-pose") === qs.get("pose")));
    }
  }
  if (qs.has("wet")) core._ue59_set_wetness(Number(qs.get("wet")));

  emitHost("__embed", "ready", JSON.stringify({ runtime: "UE59StudioPBR", hdr16f: hdrStatus === 1, manifest }));
  window.dispatchEvent(new CustomEvent("ue-embed-ready"));

  let lastTs = performance.now();
  let lastStat = lastTs;
  let frameNum = 0;
  function tick(now) {
    if (contextLost) return;
    const dt = Math.min(0.05, Math.max(0.001, (now - lastTs) * 0.001));
    lastTs = now;
    if (hasMotes && motesEnabled && moteScratch) {
      const n = Math.min(384, vfx.vfx_step(dt));
      if (n > 0) {
        const src = new Uint8Array(vfx.memory.buffer, vfx.vfx_get_buffer(), n * 32);
        core.HEAPU8.set(src, moteScratch);
      }
      core._ue59_set_motes(moteScratch, n);
    }
    core._ue59_frame(dt);
    frameNum++;
    if (typeof core._ue59_emit_metrics === "function" && (frameNum === 2 || now - lastStat >= 500)) {
      lastStat = now;
      core._ue59_emit_metrics();
    }
    requestAnimationFrame(tick);
  }
  requestAnimationFrame(tick);
})();
