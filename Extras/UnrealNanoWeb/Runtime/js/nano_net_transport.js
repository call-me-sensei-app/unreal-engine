// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Optional Network Transport — ONLY bundled when "net" is in manifest.modules!
// Offline games ship 0 bytes of this file and 0 bytes of nano_net.wasm.

(function () {
  let ws = null;
  let rxHandler = null;
  globalThis.NanoNetTransport = {
    connect: function (url, onPacket) {
      if (ws) { try { ws.close(); } catch (_) {} ws = null; }
      rxHandler = typeof onPacket === "function" ? onPacket : null;
      try {
        ws = new WebSocket(url);
        ws.binaryType = "arraybuffer";
        ws.onmessage = function (ev) {
          if (ev.data instanceof ArrayBuffer && rxHandler) rxHandler(new Uint8Array(ev.data));
        };
        ws.onerror = function (err) { console.error("[NanoNetTransport] socket error:", err); };
        ws.onclose = function () { ws = null; };
      } catch (err) {
        ws = null;
        console.error("[NanoNetTransport] connect failed:", err);
      }
      return ws;
    },
    disconnect: function () {
      if (ws) { try { ws.close(); } catch (_) {} ws = null; }
      rxHandler = null;
    },
  };
  globalThis.__nanoNetSend = function (packetBytes) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(packetBytes);
    }
  };
})();
