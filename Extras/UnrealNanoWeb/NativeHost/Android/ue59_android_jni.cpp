// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Pure-Native Android ARM64 JNI Bridge for Tier 1 Tree-Grown UE 5.9 Nano Engine (ZERO WebView!).
// Features: full PBR texture upload, EGL context-loss & shutdown hooks, optional grown libnano_*.so
// side-module loading via dlopen, thread/null/exception-safe JNI, and live RAM/FPS benchmark telemetry!

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>

extern "C" {
int  ue59_init(const char* sel, int w, int h);
void ue59_on_context_lost();
void ue59_shutdown();
int  ue59_load_mesh(int slot, const uint8_t* data, int len);
void ue59_upload_tex_rgba(int slot, int w, int h, const uint8_t* rgba);
void ue59_resize(int w, int h);
void ue59_pointer_drag(float dx, float dy, int lightMode);
void ue59_set_zoom(float delta);
void ue59_set_preset(int p);
void ue59_set_wetness(float w);
void ue59_frame(float dt);
}

namespace {
using FnLoadAnim = int (*)(int, const uint8_t*, int);
using FnLoadMeshLod = int (*)(int, int, const uint8_t*, int);
using FnSetLodBias = void (*)(int);
using FnSetAnims = void (*)(int, int);
using FnSetMotes = void (*)(const void*, int);
using FnEmitMetrics = void (*)(void);
using FnSetHostCb = void (*)(void (*)(const char*, const char*, const char*, void*), void*);
using FnVfxInit = void (*)(void);
using FnVfxStep = int (*)(float);
using FnVfxGetBuf = const void* (*)(void);
using FnVoidInit = void (*)(void);
using FnStepInt = int (*)(float);

FnLoadAnim gLoadAnim = nullptr;
FnLoadMeshLod gLoadMeshLod = nullptr;
FnSetLodBias gSetLodBias = nullptr;
FnSetAnims gSetAnims = nullptr;
FnSetMotes gSetMotes = nullptr;
FnEmitMetrics gEmitMetrics = nullptr;
FnSetHostCb gSetHostCb = nullptr;
FnVfxStep gVfxStep = nullptr;
FnVfxGetBuf gVfxGetBuf = nullptr;
FnStepInt gPhysStep = nullptr;
void* gVfxLib = nullptr;
void* gPhysLib = nullptr;
void* gNetLib = nullptr;
void* gAudioLib = nullptr;
void* gSpringLib = nullptr;
int gLoadedSideMask = 0; // bit0=particles, bit1=physics, bit2=net, bit3=audio, bit4=spring
int gSessionGen = 0;     // Monotonic session token preventing stale Activity.onDestroy() from freeing a relaunched session!
JavaVM* gVm = nullptr;
jobject gListener = nullptr;
jmethodID gOnMsgMethod = nullptr;

void ResolveOptionalSymbols() {
    void* coreHandle = dlopen("libue59_core.so", RTLD_NOLOAD);
    void* lookup = coreHandle ? coreHandle : RTLD_DEFAULT;
    gLoadAnim = (FnLoadAnim)dlsym(lookup, "ue59_load_anim");
    gLoadMeshLod = (FnLoadMeshLod)dlsym(lookup, "ue59_load_mesh_lod");
    gSetLodBias = (FnSetLodBias)dlsym(lookup, "ue59_set_lod_bias");
    gSetAnims = (FnSetAnims)dlsym(lookup, "ue59_set_anims");
    gSetMotes = (FnSetMotes)dlsym(lookup, "ue59_set_motes");
    gEmitMetrics = (FnEmitMetrics)dlsym(lookup, "ue59_emit_metrics");
    gSetHostCb = (FnSetHostCb)dlsym(lookup, "ue59_set_host_callback");
    if (coreHandle) dlclose(coreHandle);
    if (gSetHostCb) {
        gSetHostCb([](const char* t, const char* m, const char* p, void*) {
            if (!gVm || !gListener || !gOnMsgMethod) return;
            JNIEnv* env = nullptr;
            if (gVm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK || !env) return;
            jstring jt = env->NewStringUTF(t ? t : "");
            jstring jm = env->NewStringUTF(m ? m : "");
            jstring jp = env->NewStringUTF(p ? p : "");
            if (jt && jm && jp) {
                env->CallVoidMethod(gListener, gOnMsgMethod, jt, jm, jp);
                if (env->ExceptionCheck()) env->ExceptionClear();
            }
            if (jt) env->DeleteLocalRef(jt);
            if (jm) env->DeleteLocalRef(jm);
            if (jp) env->DeleteLocalRef(jp);
        }, nullptr);
    }
    // Dynamically attach ANY optional grown Nano-Lite side-modules present in APK/AAR (0 B / skipped when omitted!)
    gLoadedSideMask = 0;
    if (!gVfxLib && gSetMotes) {
        gVfxLib = dlopen("libnano_particles.so", RTLD_NOW);
        if (gVfxLib) {
            auto vfxInit = (FnVfxInit)dlsym(gVfxLib, "vfx_init");
            gVfxStep = (FnVfxStep)dlsym(gVfxLib, "vfx_step");
            gVfxGetBuf = (FnVfxGetBuf)dlsym(gVfxLib, "vfx_get_buffer");
            if (vfxInit) vfxInit();
        }
    }
    if (gVfxLib) gLoadedSideMask |= 1;
    if (!gPhysLib) {
        gPhysLib = dlopen("libnano_physics.so", RTLD_NOW);
        if (gPhysLib) {
            auto physInit = (FnVoidInit)dlsym(gPhysLib, "phys_init");
            gPhysStep = (FnStepInt)dlsym(gPhysLib, "phys_step");
            if (physInit) physInit();
        }
    }
    if (gPhysLib) gLoadedSideMask |= 2;
    if (!gNetLib) {
        gNetLib = dlopen("libnano_net.so", RTLD_NOW);
        if (gNetLib) {
            auto netInit = (FnVoidInit)dlsym(gNetLib, "net_init");
            if (netInit) netInit();
        }
    }
    if (gNetLib) gLoadedSideMask |= 4;
    if (!gAudioLib) gAudioLib = dlopen("libnano_audio.so", RTLD_NOW);
    if (gAudioLib) gLoadedSideMask |= 8;
    if (!gSpringLib) gSpringLib = dlopen("libnano_spring.so", RTLD_NOW);
    if (gSpringLib) gLoadedSideMask |= 16;
    __android_log_print(ANDROID_LOG_INFO, "UE59_NANO_BENCH", "LoadedSideModulesMask=0x%x (vfx=%d phys=%d net=%d audio=%d spring=%d)",
        gLoadedSideMask, (gLoadedSideMask&1)!=0, (gLoadedSideMask&2)!=0, (gLoadedSideMask&4)!=0, (gLoadedSideMask&8)!=0, (gLoadedSideMask&16)!=0);
}

uint8_t* ReadAsset(AAssetManager* mgr, const char* path, int* outLen) {
    if (!mgr || !path) return nullptr;
    AAsset* a = AAssetManager_open(mgr, path, AASSET_MODE_BUFFER);
    if (!a) return nullptr;
    off_t sz = AAsset_getLength(a);
    if (sz <= 0 || sz > 64 * 1024 * 1024) { AAsset_close(a); return nullptr; }
    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { AAsset_close(a); return nullptr; }
    int rd = AAsset_read(a, buf, (size_t)sz);
    AAsset_close(a);
    if (rd != sz) { free(buf); return nullptr; }
    *outLen = (int)sz;
    return buf;
}
} // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeInit(
    JNIEnv* env, jclass, jint w, jint h, jobject listener) {
    env->GetJavaVM(&gVm);
    if (gListener) { env->DeleteGlobalRef(gListener); gListener = nullptr; gOnMsgMethod = nullptr; }
    if (listener) {
        jclass cls = env->GetObjectClass(listener);
        if (cls) {
            jmethodID mid = env->GetMethodID(cls, "onEmbedMessage", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
            env->DeleteLocalRef(cls);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            } else if (mid) {
                gListener = env->NewGlobalRef(listener);
                gOnMsgMethod = mid;
            }
        }
    }
    __atomic_add_fetch(&gSessionGen, 1, __ATOMIC_ACQ_REL);
    ResolveOptionalSymbols();
    return ue59_init(nullptr, w, h);
}

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeGetSessionGen(JNIEnv*, jclass) {
    return __atomic_load_n(&gSessionGen, __ATOMIC_ACQUIRE);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeContextLost(JNIEnv*, jclass) {
    ue59_on_context_lost();
}

static void DoShutdown(JNIEnv* env) {
    if (gSetHostCb) gSetHostCb(nullptr, nullptr);
    ue59_shutdown();
    if (gListener) { env->DeleteGlobalRef(gListener); gListener = nullptr; gOnMsgMethod = nullptr; }
    if (gVfxLib) { dlclose(gVfxLib); gVfxLib = nullptr; gVfxStep = nullptr; gVfxGetBuf = nullptr; }
    if (gPhysLib) { dlclose(gPhysLib); gPhysLib = nullptr; gPhysStep = nullptr; }
    if (gNetLib) { dlclose(gNetLib); gNetLib = nullptr; }
    if (gAudioLib) { dlclose(gAudioLib); gAudioLib = nullptr; }
    if (gSpringLib) { dlclose(gSpringLib); gSpringLib = nullptr; }
    gLoadAnim = nullptr;
    gLoadMeshLod = nullptr;
    gSetLodBias = nullptr;
    gSetAnims = nullptr;
    gSetMotes = nullptr;
    gEmitMetrics = nullptr;
    gSetHostCb = nullptr;
    gLoadedSideMask = 0;
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeShutdown(JNIEnv* env, jclass) {
    DoShutdown(env);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeShutdownForSession(JNIEnv* env, jclass, jint expectedGen) {
    int cur = __atomic_load_n(&gSessionGen, __ATOMIC_ACQUIRE);
    if (expectedGen > 0 && cur != expectedGen) return; // Stale Activity.onDestroy() after relaunch — ignore safely!
    DoShutdown(env);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeResize(JNIEnv*, jclass, jint w, jint h) {
    ue59_resize(w, h);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeFrame(JNIEnv*, jclass, jfloat dt) {
    if (gPhysStep) gPhysStep(dt);
    if (gVfxStep && gVfxGetBuf && gSetMotes) {
        int n = gVfxStep(dt);
        if (n > 0) gSetMotes(gVfxGetBuf(), n);
    }
    ue59_frame(dt);
}

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeGetLoadedSideMask(JNIEnv*, jclass) {
    return gLoadedSideMask;
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeDrag(JNIEnv*, jclass, jfloat dx, jfloat dy, jint lightMode) {
    ue59_pointer_drag(dx, dy, lightMode);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeSetZoom(JNIEnv*, jclass, jfloat delta) {
    ue59_set_zoom(delta);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeSetPreset(JNIEnv*, jclass, jint preset) {
    ue59_set_preset(preset);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeSetWetness(JNIEnv*, jclass, jfloat w) {
    ue59_set_wetness(w);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeSetAnims(JNIEnv*, jclass, jint q, jint m) {
    if (gSetAnims) gSetAnims(q, m);
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeEmitMetrics(JNIEnv*, jclass) {
    if (gEmitMetrics) gEmitMetrics();
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeUploadTexRgba(
    JNIEnv* env, jclass, jint slot, jint w, jint h, jbyteArray jRgba) {
    if (!jRgba || w <= 0 || h <= 0) return;
    jsize len = env->GetArrayLength(jRgba);
    if ((int64_t)len < (int64_t)w * (int64_t)h * 4LL) return;
    jbyte* ptr = env->GetByteArrayElements(jRgba, nullptr);
    if (!ptr) return;
    ue59_upload_tex_rgba(slot, w, h, (const uint8_t*)ptr);
    env->ReleaseByteArrayElements(jRgba, ptr, JNI_ABORT);
}

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeLoadAssetMesh(
    JNIEnv* env, jclass, jobject jAssetMgr, jint slot, jstring jPath) {
    if (!jAssetMgr || !jPath) return -1;
    AAssetManager* mgr = AAssetManager_fromJava(env, jAssetMgr);
    if (!mgr) return -1;
    const char* path = env->GetStringUTFChars(jPath, nullptr);
    if (!path) return -1;
    int len = 0;
    uint8_t* buf = ReadAsset(mgr, path, &len);
    env->ReleaseStringUTFChars(jPath, path);
    if (!buf) return -1;
    int rc = ue59_load_mesh(slot, buf, len);
    free(buf);
    return rc;
}

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeLoadAssetMeshLod(
    JNIEnv* env, jclass, jobject jAssetMgr, jint slot, jint lod, jstring jPath) {
    if (!jAssetMgr || !jPath) return -1;
    AAssetManager* mgr = AAssetManager_fromJava(env, jAssetMgr);
    if (!mgr) return -1;
    const char* path = env->GetStringUTFChars(jPath, nullptr);
    if (!path) return -1;
    int len = 0;
    uint8_t* buf = ReadAsset(mgr, path, &len);
    env->ReleaseStringUTFChars(jPath, path);
    if (!buf) return -1;
    int rc = gLoadMeshLod ? gLoadMeshLod(slot, lod, buf, len) : (lod == 0 ? ue59_load_mesh(slot, buf, len) : -99);
    free(buf);
    return rc;
}

JNIEXPORT void JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeSetLodBias(JNIEnv*, jclass, jint bias) {
    if (gSetLodBias) gSetLodBias(bias);
}

JNIEXPORT jint JNICALL Java_com_callmesensei_ue59nano_NanoBridge_nativeLoadAssetAnim(
    JNIEnv* env, jclass, jobject jAssetMgr, jint slot, jstring jPath) {
    if (!gLoadAnim) return -99;
    if (!jAssetMgr || !jPath) return -1;
    AAssetManager* mgr = AAssetManager_fromJava(env, jAssetMgr);
    if (!mgr) return -1;
    const char* path = env->GetStringUTFChars(jPath, nullptr);
    if (!path) return -1;
    int len = 0;
    uint8_t* buf = ReadAsset(mgr, path, &len);
    env->ReleaseStringUTFChars(jPath, path);
    if (!buf) return -1;
    int rc = gLoadAnim(slot, buf, len);
    free(buf);
    return rc;
}

} // extern "C"
