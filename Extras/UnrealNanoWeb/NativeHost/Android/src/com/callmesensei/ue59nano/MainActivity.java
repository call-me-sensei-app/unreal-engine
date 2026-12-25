package com.callmesensei.ue59nano;

import android.app.Activity;
import android.content.res.AssetManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.opengl.GLSurfaceView;
import android.os.Bundle;
import android.os.Debug;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.MotionEvent;
import java.io.BufferedReader;
import java.io.FileReader;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * Pure-Native Android ARM64 Host for Tier 1 Tree-Grown UE 5.9 Nano Engine.
 * ZERO WebView, ZERO Chromium, ZERO libc++_shared.so, ZERO INTERNET permission when offline!
 * Streams real UE 5.9 meshes, MoCap animations, and all 12 PBR texture maps + emits live FPS & RAM telemetry.
 */
public class MainActivity extends Activity {
    private static final String TAG = "UE59_NANO_BENCH";
    private GLSurfaceView glView;
    private float lastX, lastY;
    private int activePointerId = MotionEvent.INVALID_POINTER_ID;
    private long lastNs;
    private boolean initialized = false;
    private volatile int sessionGen = 0;
    private volatile double lastWallFps = 0.0;
    private volatile double lastWallMs = 0.0;
    private final ExecutorService metricsExec = Executors.newSingleThreadExecutor();

    private float readContentScaleFactor() {
        try (InputStream is = getAssets().open("assets/content_scale.txt")) {
            byte[] buf = new byte[64];
            int n = is.read(buf);
            if (n > 0) {
                float s = Float.parseFloat(new String(buf, 0, n).trim());
                if (s >= 0.35f && s <= 1.0f) return s;
            }
        } catch (Throwable ignored) {}
        return 1.0f;
    }

    private static long readVmRssKb() {
        try (BufferedReader br = new BufferedReader(new FileReader("/proc/self/status"))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (line.startsWith("VmRSS:")) {
                    String[] parts = line.trim().split("\\s+");
                    if (parts.length >= 2) return Long.parseLong(parts[1]);
                }
            }
        } catch (Throwable e) {
            Log.w(TAG, "Failed reading /proc/self/status: " + e.getMessage());
        }
        return 0L;
    }

    private static void uploadAssetTex(AssetManager am, int slot, String path) {
        try (InputStream is = am.open(path)) {
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
            opts.inPremultiplied = false;
            Bitmap bmp = BitmapFactory.decodeStream(is, null, opts);
            if (bmp == null) {
                Log.w(TAG, "Bitmap decode returned null for texture asset: " + path);
                return;
            }
            int w = bmp.getWidth(), h = bmp.getHeight();
            ByteBuffer bb = ByteBuffer.allocate(w * h * 4);
            bmp.copyPixelsToBuffer(bb);
            bmp.recycle();
            NanoBridge.nativeUploadTexRgba(slot, w, h, bb.array());
        } catch (Throwable e) {
            Log.w(TAG, "Optional texture asset unavailable (" + path + "): " + e.getMessage());
        }
    }

    private void loadSceneAssets() {
        AssetManager am = getAssets();
        int q0 = NanoBridge.nativeLoadAssetMeshLod(am, 0, 0, "assets/quinn.ue59mesh");
        int q1 = NanoBridge.nativeLoadAssetMeshLod(am, 0, 1, "assets/quinn_lod1.ue59mesh");
        int q2 = NanoBridge.nativeLoadAssetMeshLod(am, 0, 2, "assets/quinn_lod2.ue59mesh");
        int m0 = NanoBridge.nativeLoadAssetMeshLod(am, 1, 0, "assets/manny.ue59mesh");
        int m1 = NanoBridge.nativeLoadAssetMeshLod(am, 1, 1, "assets/manny_lod1.ue59mesh");
        int m2 = NanoBridge.nativeLoadAssetMeshLod(am, 1, 2, "assets/manny_lod2.ue59mesh");
        int a0 = NanoBridge.nativeLoadAssetAnim(am, 0, "assets/idle.ue59anim");
        int a1 = NanoBridge.nativeLoadAssetAnim(am, 1, "assets/attack.ue59anim");
        int a2 = NanoBridge.nativeLoadAssetAnim(am, 2, "assets/jog.ue59anim");
        String[] texNames = new String[] {
            "assets/quinn_01_d.webp", "assets/quinn_01_n.webp", "assets/quinn_01_mra.webp",
            "assets/quinn_02_d.webp", "assets/quinn_02_n.webp", "assets/quinn_02_mra.webp",
            "assets/manny_01_d.webp", "assets/manny_01_n.webp", "assets/manny_01_mra.webp",
            "assets/manny_02_d.webp", "assets/manny_02_n.webp", "assets/manny_02_mra.webp",
        };
        for (int i = 0; i < texNames.length; ++i) {
            uploadAssetTex(am, i, texNames[i]);
        }
        Log.i(TAG, "SceneLoaded quinnLods=" + q0 + "/" + q1 + "/" + q2
            + " mannyLods=" + m0 + "/" + m1 + "/" + m2 + " anims=" + a0 + "," + a1 + "," + a2);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        glView = new GLSurfaceView(this);
        glView.setEGLContextClientVersion(3);
        glView.setEGLConfigChooser(8, 8, 8, 0, 0, 0);
        glView.setPreserveEGLContextOnPause(true);
        float csf = readContentScaleFactor();
        if (csf < 0.99f) {
            DisplayMetrics dm = getResources().getDisplayMetrics();
            int longEdge = Math.max(dm.widthPixels, dm.heightPixels);
            int shortEdge = Math.min(dm.widthPixels, dm.heightPixels);
            int scaledW = Math.max(320, (Math.round(longEdge * csf) & ~1));
            int scaledH = Math.max(240, (Math.round(shortEdge * csf) & ~1));
            glView.getHolder().setFixedSize(scaledW, scaledH);
            Log.i(TAG, "Applied MobileContentScaleFactor=" + csf + " -> " + scaledW + "x" + scaledH);
        }
        glView.setRenderer(new GLSurfaceView.Renderer() {
            private int frameCount = 0;
            private long lastReportNs = 0;

            @Override
            public void onSurfaceCreated(GL10 gl, EGLConfig config) {
                if (initialized) {
                    NanoBridge.nativeContextLost();
                    initialized = false;
                }
                lastNs = System.nanoTime();
                lastReportNs = lastNs;
            }

            @Override
            public void onSurfaceChanged(GL10 gl, int w, int h) {
                if (w <= 0 || h <= 0) return;
                if (!initialized) {
                    int rc = NanoBridge.nativeInit(w, h, (target, method, payload) -> {
                        final double snapFps = lastWallFps;
                        final double snapMs = lastWallMs;
                        if (!metricsExec.isShutdown()) {
                            metricsExec.execute(() -> {
                                Debug.MemoryInfo mi = new Debug.MemoryInfo();
                                Debug.getMemoryInfo(mi);
                                long rssKb = readVmRssKb();
                                Log.i(TAG, "METRICS target=" + target + " method=" + method
                                    + " wallFps=" + String.format("%.1f", snapFps)
                                    + " wallMs=" + String.format("%.2f", snapMs)
                                    + " pssMB=" + String.format("%.1f", mi.getTotalPss() / 1024.0)
                                    + " rssMB=" + String.format("%.1f", rssKb / 1024.0)
                                    + " nativeHeapMB=" + String.format("%.1f", Debug.getNativeHeapAllocatedSize() / (1024.0 * 1024.0))
                                    + " payload=" + payload);
                            });
                        }
                    });
                    if (rc < 0) {
                        Log.e(TAG, "nativeInit failed rc=" + rc);
                        return;
                    }
                    sessionGen = NanoBridge.nativeGetSessionGen();
                    initialized = true;
                    loadSceneAssets();
                } else {
                    NanoBridge.nativeResize(w, h);
                }
            }

            @Override
            public void onDrawFrame(GL10 gl) {
                if (!initialized) return;
                long now = System.nanoTime();
                float dt = Math.min(0.05f, Math.max(0.001f, (now - lastNs) * 1e-9f));
                lastNs = now;
                NanoBridge.nativeFrame(dt);
                frameCount++;
                long elapsedNs = now - lastReportNs;
                if (elapsedNs >= 2_000_000_000L) {
                    lastWallMs = (elapsedNs * 1e-6) / Math.max(1, frameCount);
                    lastWallFps = (lastWallMs > 0.0) ? (1000.0 / lastWallMs) : 0.0;
                    frameCount = 0;
                    lastReportNs = now;
                    NanoBridge.nativeEmitMetrics();
                }
            }
        });
        glView.setOnTouchListener((v, ev) -> {
            switch (ev.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    activePointerId = ev.getPointerId(0);
                    lastX = ev.getX(0);
                    lastY = ev.getY(0);
                    break;
                case MotionEvent.ACTION_MOVE: {
                    int idx = ev.findPointerIndex(activePointerId);
                    if (idx >= 0) {
                        final float dx = ev.getX(idx) - lastX, dy = ev.getY(idx) - lastY;
                        lastX = ev.getX(idx);
                        lastY = ev.getY(idx);
                        glView.queueEvent(() -> NanoBridge.nativeDrag(dx, dy, 0));
                    }
                    break;
                }
                case MotionEvent.ACTION_POINTER_UP: {
                    int upIdx = ev.getActionIndex();
                    if (ev.getPointerId(upIdx) == activePointerId) {
                        int newIdx = (upIdx == 0) ? 1 : 0;
                        if (newIdx < ev.getPointerCount()) {
                            activePointerId = ev.getPointerId(newIdx);
                            lastX = ev.getX(newIdx);
                            lastY = ev.getY(newIdx);
                        } else {
                            activePointerId = MotionEvent.INVALID_POINTER_ID;
                        }
                    }
                    break;
                }
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    activePointerId = MotionEvent.INVALID_POINTER_ID;
                    break;
            }
            return true;
        });
        setContentView(glView);
    }

    @Override protected void onPause() { super.onPause(); if (glView != null) glView.onPause(); }
    @Override protected void onResume() { super.onResume(); if (glView != null) glView.onResume(); }
    @Override protected void onDestroy() {
        metricsExec.shutdownNow();
        final int gen = sessionGen;
        if (glView != null && gen > 0) {
            final CountDownLatch latch = new CountDownLatch(1);
            glView.queueEvent(() -> {
                try {
                    NanoBridge.nativeShutdownForSession(gen);
                } finally {
                    latch.countDown();
                }
            });
            try {
                latch.await(500, TimeUnit.MILLISECONDS);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
        super.onDestroy();
    }
}
