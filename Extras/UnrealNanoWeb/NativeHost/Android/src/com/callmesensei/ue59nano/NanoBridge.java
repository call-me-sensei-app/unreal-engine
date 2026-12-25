package com.callmesensei.ue59nano;

import android.content.res.AssetManager;

/**
 * Public JNI bridge API for standalone APK and drop-in UnrealNano.aar host apps.
 */
public final class NanoBridge {
    static {
        // Load core + JNI bridge here so drop-in UnrealNano.aar consumers never hit UnsatisfiedLinkError!
        System.loadLibrary("ue59_core");
        System.loadLibrary("ue59_nano_jni");
    }

    public interface EmbedListener {
        void onEmbedMessage(String target, String method, String payload);
    }

    public static native int nativeInit(int w, int h, EmbedListener listener);
    public static native int nativeGetSessionGen();
    public static native void nativeContextLost();
    public static native void nativeShutdown();
    public static native void nativeShutdownForSession(int expectedGen);
    public static native void nativeResize(int w, int h);
    public static native void nativeFrame(float dt);
    public static native void nativeDrag(float dx, float dy, int lightMode);
    public static native void nativeSetZoom(float delta);
    public static native void nativeSetPreset(int preset);
    public static native void nativeSetWetness(float wetness);
    public static native void nativeSetAnims(int qAnim, int mAnim);
    public static native void nativeEmitMetrics();
    public static native void nativeUploadTexRgba(int slot, int w, int h, byte[] rgba);
    public static native int nativeLoadAssetMesh(AssetManager am, int slot, String path);
    public static native int nativeLoadAssetMeshLod(AssetManager am, int slot, int lod, String path);
    public static native void nativeSetLodBias(int bias);
    public static native int nativeLoadAssetAnim(AssetManager am, int slot, String path);
    public static native int nativeGetLoadedSideMask();
}
