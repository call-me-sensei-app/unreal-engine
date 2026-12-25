# CHIDORI SHRINE — Sub-1 MB Modular UE 5.9 Nano-Web Showcase

A playable, stylized anime floating-island action shrine compiled into **~286 KB raw / ~105 KB Brotli-11** (**zero textures, zero MP3s, zero pthreads, zero COOP/COEP, 0 bytes networking by default!**) running at **60 FPS** in WebGL2 across desktop browsers and low-spec Android 11/12 System WebViews (`Adreno 610` / `Mali-G57` / `Adreno 619`).

## Architecture & Modular Wasm32 Side-Modules
- **`chidori_core.wasm` (~42 KB raw / ~18 KB Br):** Stylized 2-band anime cel-shading + warm/cool complementary shadow tint + clip-space clamped inverted-hull ink outlines + 1024×1024 PCF shadow map + single-pass sky dome & cloud sea + **2,400 GPU-instanced wind-wave grass blades (1 draw call)** with player & shockwave bending + reflective sky-mirror koi pond + 14-bone GPU-skinned swordfighter + plasma katana ribbon trail + 3-preset Time-of-Day morphing (`Golden Hour`, `Crimson Sunset`, `Moonlit Shrine`).
- **`nano_spring.wasm` (~2.3 KB raw / ~1.3 KB Br):** Standalone zero-import Verlet spring-bone flowing crimson scarf (0 bytes when omitted).
- **`chidori_physics.wasm` (~1.8 KB raw / ~1.0 KB Br):** Standalone zero-import Chaos-Lite shattering crystal monolith shards (0 bytes when omitted).
- **`chidori_particles.wasm` (~2.8 KB raw / ~1.5 KB Br):** Standalone zero-import Niagara-Lite drifting sakura petals + lightning sparks + moonlit shrine fireflies (0 bytes when omitted).
- **`chidori_audio.wasm` (~1.0 KB raw / ~0.7 KB Br):** Standalone zero-import procedural Japanese Yo-pentatonic koto chime + katana lightning slash + dash whoosh synth (0 audio files, 0 bytes when omitted).
- **`nano_net.wasm`:** **0 bytes** in the default offline build (add `--with-net` to opt in for +0.8 KB binary delta replication).

## Controls
- **Click / Tap / Space:** 3-Hit Lightning Katana Combo (shatters nearby spirit crystals, ripples the 2,400-blade grass meadow, sparks Niagara-Lite VFX & synthesizes procedural koto/slash SFX)
- **Shift / 💨 Dash:** Lightning dash across the courtyard
- **WASD / Arrows:** Take direct player control (overrides auto-cinematic showcase)
- **Drag:** Orbit camera
- **1 / 2 / 3 (or top-right pills):** Smoothly morph Golden Hour → Crimson Sunset → Moonlit Shrine
- **Bottom-left Module X-Ray Bar:** Hot-toggle individual Wasm32 side-modules live and inspect the exact real-time raw & Brotli byte budget.

## Build & Pack Signed Offline Android APK
```bash
WASM_EMSDK_ROOT=/Users/juminoz/UE/emsdk-6.0.10 \
  python3 Extras/UnrealNanoWeb/Showcase/ChidoriShrine/chidori_compile.py \
  --out LowSpecBench/Saved/NanoWeb/dist_chidori_shrine

Extras/UnrealNanoWeb/Showcase/ChidoriShrine/AndroidHost/build_apk.sh \
  LowSpecBench/Saved/NanoWeb/dist_chidori_shrine \
  LowSpecBench/Saved/NanoWeb/chidori_shrine_offline.apk
```
