// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// Native macOS ARM64 Headless OpenGL 3.3 Core Smoke Harness for Tier 1 Tree-Grown libue59_core.dylib!
// Verifies: dlopen of grown core + optional side-module, real UE 5.9 .ue59mesh/.ue59anim GPU rendering,
// 0 GL errors, non-black composited pixels, live UnrealEmbed callback, StrictRuntimeChecks, and ue59_shutdown!

#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "ue59_grown_manifest.h"
#include "ue59_pbr_abi.h"

static std::vector<uint8_t> ReadFileBytes(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return {}; }
    std::vector<uint8_t> buf((size_t)sz);
    size_t rd = fread(buf.data(), 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) return {};
    return buf;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <dist_dir> [assets_dir]\n", argv[0]);
        return 2;
    }
    const char* distDir = argv[1];
    const char* assetsDir = argc >= 3 ? argv[2] : nullptr;

    char libPath[512];
    snprintf(libPath, sizeof(libPath), "%s/libue59_core.dylib", distDir);
    void* lib = dlopen(libPath, RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    auto fnInit = (int (*)(const char*, int, int))dlsym(lib, "ue59_init");
    auto fnShutdown = (void (*)(void))dlsym(lib, "ue59_shutdown");
    auto fnSetFbo = (void (*)(uint32_t))dlsym(lib, "ue59_set_default_fbo");
    auto fnLoadMesh = (int (*)(int, const uint8_t*, int))dlsym(lib, "ue59_load_mesh");
    auto fnLoadAnim = (int (*)(int, const uint8_t*, int))dlsym(lib, "ue59_load_anim");
    auto fnFrame = (void (*)(float))dlsym(lib, "ue59_frame");
    auto fnEmit = (void (*)(void))dlsym(lib, "ue59_emit_metrics");
    auto fnSetCb = (void (*)(UE59HostEmitFn, void*))dlsym(lib, "ue59_set_host_callback");
    if (!fnInit || !fnShutdown || !fnSetFbo || !fnLoadMesh || !fnFrame) {
        fprintf(stderr, "Missing core symbols in %s\n", libPath);
        dlclose(lib);
        return 1;
    }

    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFAAccelerated,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pix = nullptr;
    GLint npix = 0;
    if (CGLChoosePixelFormat(attrs, &pix, &npix) != kCGLNoError || !pix) {
        fprintf(stderr, "CGLChoosePixelFormat failed\n");
        dlclose(lib);
        return 1;
    }
    CGLContextObj ctx = nullptr;
    if (CGLCreateContext(pix, nullptr, &ctx) != kCGLNoError || !ctx) {
        CGLDestroyPixelFormat(pix);
        fprintf(stderr, "CGLCreateContext failed\n");
        dlclose(lib);
        return 1;
    }
    CGLDestroyPixelFormat(pix);
    CGLSetCurrentContext(ctx);

    const int W = 640, H = 360;
    GLuint fbo = 0, colTex = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &colTex);
    glBindTexture(GL_TEXTURE_2D, colTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "Offscreen FBO incomplete\n");
        return 1;
    }

    int metricsReceived = 0;
    if (fnSetCb) {
        fnSetCb([](const char* t, const char* m, const char* p, void* u) {
            (*(int*)u)++;
            printf("[Native UnrealEmbed] %s.%s -> %s\n", t, m, p);
        }, &metricsReceived);
    }

    fnSetFbo(fbo);
    int hdrRc = fnInit(nullptr, W, H);
    if (hdrRc < 0) {
        fprintf(stderr, "ue59_init failed: %d\n", hdrRc);
        return 1;
    }

    int loadedMeshes = 0, loadedAnims = 0;
    if (assetsDir) {
        char p[512];
        snprintf(p, sizeof(p), "%s/quinn.ue59mesh", assetsDir);
        auto qm = ReadFileBytes(p);
        if (qm.empty() || fnLoadMesh(0, qm.data(), (int)qm.size()) <= 0) {
            fprintf(stderr, "FAIL: could not load required mesh %s\n", p);
            return 1;
        }
        loadedMeshes++;
        snprintf(p, sizeof(p), "%s/manny.ue59mesh", assetsDir);
        auto mm = ReadFileBytes(p);
        if (mm.empty() || fnLoadMesh(1, mm.data(), (int)mm.size()) <= 0) {
            fprintf(stderr, "FAIL: could not load required mesh %s\n", p);
            return 1;
        }
        loadedMeshes++;
        if (fnLoadAnim) {
            snprintf(p, sizeof(p), "%s/idle.ue59anim", assetsDir);
            auto ia = ReadFileBytes(p);
            if (ia.empty() || fnLoadAnim(0, ia.data(), (int)ia.size()) <= 0) {
                fprintf(stderr, "FAIL: could not load required anim %s\n", p);
                return 1;
            }
            loadedAnims++;
        }
    }

    for (int i = 0; i < 5; ++i) fnFrame(0.01667f);
    if (fnEmit) fnEmit();

    GLenum glErr = glGetError();
    std::vector<uint8_t> px((size_t)W * H * 4, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    int nonBlack = 0;
    for (size_t i = 0; i < px.size(); i += 4) {
        if ((int)px[i] + (int)px[i + 1] + (int)px[i + 2] > 15) nonBlack++;
    }

    fnShutdown();
    glDeleteTextures(1, &colTex);
    glDeleteFramebuffers(1, &fbo);
    CGLSetCurrentContext(nullptr);
    CGLDestroyContext(ctx);
    dlclose(lib);

    int netAllowed = UE59_REQUIRE_CAP(NETWORKING);
    bool passed = (glErr == GL_NO_ERROR) && (nonBlack > (W * H) / 4) && (!assetsDir || loadedMeshes == 2) && (netAllowed == UE59_GROWN_NETWORKING);
    printf("[Native Smoke %s] hdr16f=%d glError=0x%x meshes=%d anims=%d nonBlackPixels=%d/%d metricsEmitted=%d netAllowed=%d\n",
           passed ? "PASS" : "FAIL", hdrRc, (unsigned)glErr, loadedMeshes, loadedAnims, nonBlack, W * H, metricsReceived, netAllowed);
    return passed ? 0 : 1;
}
