// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Offline Android WebView Host for UnrealNanoWeb (< 1 MB Modular Wasm32 + WebGL2 + UnrealEmbed Bridge).
// Zero network permissions required for offline presets.

package com.callmesensei.nanoweb;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.webkit.ConsoleMessage;
import android.webkit.JavascriptInterface;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.TextView;

import org.json.JSONObject;

import java.io.InputStream;
import java.util.HashMap;
import java.util.Map;

public class MainActivity extends Activity {
    private static final String TAG = "UnrealNanoWeb";
    private WebView webView;
    private TextView telemetryText;
    private TextView bridgeLogText;
    private boolean shadowsOn = true;
    private boolean paused = false;
    private long pingSentNs = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.parseColor("#0B1220"));

        // 1. Hardware-accelerated WebGL2 WebView serving local assets/nanoweb/ completely offline
        webView = new WebView(this);
        webView.setLayerType(View.LAYER_TYPE_HARDWARE, null);
        webView.setBackgroundColor(Color.parseColor("#0B1220"));
        WebSettings ws = webView.getSettings();
        ws.setJavaScriptEnabled(true);
        ws.setDomStorageEnabled(true);
        ws.setAllowFileAccess(false);
        ws.setAllowContentAccess(false);
        ws.setMediaPlaybackRequiresUserGesture(false);

        webView.addJavascriptInterface(new AndroidUnrealEmbedBridge(), "AndroidUnrealEmbed");

        webView.setWebChromeClient(new WebChromeClient() {
            @Override
            public boolean onConsoleMessage(ConsoleMessage cm) {
                Log.i(TAG, "[WebView] " + cm.messageLevel() + ": " + cm.message());
                return true;
            }
        });

        webView.setWebViewClient(new WebViewClient() {
            @Override
            public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest req) {
                Uri uri = req.getUrl();
                if (uri != null && "nanoweb.local".equals(uri.getHost())) {
                    String path = uri.getPath();
                    if (path == null || path.equals("/") || path.isEmpty()) {
                        path = "/index.html";
                    }
                    String assetPath = "nanoweb" + path;
                    try {
                        InputStream is = getAssets().open(assetPath);
                        String mime = guessMime(path);
                        Map<String, String> headers = new HashMap<>();
                        headers.put("Cache-Control", "no-store");
                        headers.put("Access-Control-Allow-Origin", "*");
                        return new WebResourceResponse(mime, "UTF-8", 200, "OK", headers, is);
                    } catch (Exception e) {
                        Log.w(TAG, "Missing asset: " + assetPath + " -> " + e.getMessage());
                    }
                }
                return super.shouldInterceptRequest(view, req);
            }
        });

        root.addView(webView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        // 2. Native Android translucent top telemetry card (updated via UnrealEmbed bridge!)
        LinearLayout topOverlay = new LinearLayout(this);
        topOverlay.setOrientation(LinearLayout.VERTICAL);
        topOverlay.setPadding(dp(12), dp(10), dp(12), dp(10));
        GradientDrawable cardBg = new GradientDrawable();
        cardBg.setColor(Color.argb(185, 11, 18, 34));
        cardBg.setCornerRadius(dp(12));
        cardBg.setStroke(dp(1), Color.argb(90, 100, 210, 255));
        topOverlay.setBackground(cardBg);

        TextView title = new TextView(this);
        title.setText("UE 5.9 Nano-Web (< 1 MB Modular Wasm32 + Android WebView)");
        title.setTextColor(Color.parseColor("#64F0C8"));
        title.setTextSize(13f);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        topOverlay.addView(title);

        telemetryText = new TextView(this);
        telemetryText.setText("Booting modular Wasm32 runtime...");
        telemetryText.setTextColor(Color.parseColor("#E6F1FF"));
        telemetryText.setTextSize(11.5f);
        topOverlay.addView(telemetryText);

        bridgeLogText = new TextView(this);
        bridgeLogText.setText("Bridge: waiting for ue-embed-ready...");
        bridgeLogText.setTextColor(Color.parseColor("#9CC2E8"));
        bridgeLogText.setTextSize(10.5f);
        topOverlay.addView(bridgeLogText);

        FrameLayout.LayoutParams topLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP);
        topLp.setMargins(dp(10), dp(12), dp(10), 0);
        root.addView(topOverlay, topLp);

        // 3. Native Android bottom command bar driving UnrealEmbed JS <-> Wasm32 bridge
        HorizontalScrollView scroll = new HorizontalScrollView(this);
        scroll.setHorizontalScrollBarEnabled(false);
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setPadding(dp(8), dp(8), dp(8), dp(12));

        bar.addView(makeBtn("Attack", "#2563EB", v -> sendEmbed("LowSpecBench", "setAnimation", "attack")));
        bar.addView(makeBtn("Jog", "#2563EB", v -> sendEmbed("LowSpecBench", "setAnimation", "jog")));
        bar.addView(makeBtn("Idle", "#2563EB", v -> sendEmbed("LowSpecBench", "setAnimation", "idle")));
        bar.addView(makeBtn("Cam Close", "#0E7490", v -> sendEmbed("LowSpecBench", "setCameraZoom", "close")));
        bar.addView(makeBtn("Cam Wide", "#0E7490", v -> sendEmbed("LowSpecBench", "setCameraZoom", "far")));
        bar.addView(makeBtn("Chaos+", "#D97706", v -> sendEmbed("LowSpecBench", "spawnPhysicsBurst", "10")));
        bar.addView(makeBtn("Niagara+", "#7C3AED", v -> sendEmbed("LowSpecBench", "spawnParticleBurst", "80")));
        bar.addView(makeBtn("Shadows", "#374151", v -> {
            shadowsOn = !shadowsOn;
            sendEmbed("LowSpecBench", "setShadows", shadowsOn ? "true" : "false");
        }));
        bar.addView(makeBtn("Pause", "#374151", v -> {
            paused = !paused;
            sendEmbed("__embed", "setPause", paused ? "true" : "false");
        }));
        bar.addView(makeBtn("Trim", "#374151", v -> sendEmbed("__embed", "trimMemory", "")));
        bar.addView(makeBtn("Ping", "#059669", v -> {
            pingSentNs = System.nanoTime();
            sendEmbed("__embed", "ping", "");
        }));

        scroll.addView(bar);
        FrameLayout.LayoutParams botLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM);
        root.addView(scroll, botLp);

        setContentView(root);
        webView.loadUrl("https://nanoweb.local/index.html");
    }

    private void sendEmbed(String target, String method, String payload) {
        String js = "window.UnrealEmbed && window.UnrealEmbed.sendMessage(" +
                JSONObject.quote(target) + "," +
                JSONObject.quote(method) + "," +
                JSONObject.quote(payload) + ");";
        webView.evaluateJavascript(js, null);
    }

    private Button makeBtn(String label, String hexColor, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(11.5f);
        b.setPadding(dp(12), dp(6), dp(12), dp(6));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor(hexColor));
        bg.setCornerRadius(dp(16));
        b.setBackground(bg);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, dp(36));
        lp.setMargins(dp(4), 0, dp(4), 0);
        b.setLayoutParams(lp);
        b.setOnClickListener(listener);
        return b;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private static String guessMime(String path) {
        if (path.endsWith(".html")) return "text/html";
        if (path.endsWith(".js")) return "application/javascript";
        if (path.endsWith(".wasm")) return "application/wasm";
        if (path.endsWith(".json")) return "application/json";
        return "application/octet-stream";
    }

    private class AndroidUnrealEmbedBridge {
        @JavascriptInterface
        public void onMessage(final String target, final String method, final String payload) {
            Log.i(TAG, "UE->Host [" + target + "." + method + "] " + payload);
            runOnUiThread(() -> {
                try {
                    if ("__embed".equals(target) && "metrics".equals(method)) {
                        JSONObject m = new JSONObject(payload);
                        String line = String.format(
                                "%.1f FPS (%.2f ms) | %dx%d | %d draws / %d tris\nGPU: %s | Mods: [%s] | Dyn: %d bodies, %d vfx",
                                m.optDouble("fps", 0),
                                m.optDouble("avgMs", 0),
                                m.optInt("resX", 0),
                                m.optInt("resY", 0),
                                m.optInt("drawCalls", 0),
                                m.optInt("triangles", 0),
                                m.optString("gpu", "WebGL2"),
                                m.optString("modules", "core"),
                                m.optInt("dynBodies", 0),
                                m.optInt("particles", 0));
                        telemetryText.setText(line);
                    } else if ("__embed".equals(target) && "ready".equals(method)) {
                        JSONObject r = new JSONObject(payload);
                        JSONObject bb = r.optJSONObject("bundleBytes");
                        String sz = bb != null
                                ? String.format("%.1f KB raw / %.1f KB Br", bb.optDouble("raw") / 1024.0, bb.optDouble("brotli") / 1024.0)
                                : "<1 MB";
                        bridgeLogText.setText("READY (" + sz + ") | Offline WebView zero-pthread Wasm32");
                    } else if ("__embed".equals(target) && "pong".equals(method)) {
                        double rttMs = pingSentNs > 0 ? (System.nanoTime() - pingSentNs) / 1e6 : 0.0;
                        bridgeLogText.setText(String.format("UnrealEmbed Pong RTT: %.2f ms (%s)", rttMs, payload));
                    } else {
                        bridgeLogText.setText(target + "." + method + " -> " + payload);
                    }
                } catch (Exception e) {
                    bridgeLogText.setText(target + "." + method + ": " + payload);
                }
            });
        }
    }
}
