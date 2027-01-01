"""Build the third-party libraries the Wasm targets link with the pinned emsdk.

Usage: python Engine/Platforms/Wasm/Build/BuildThirdParty.py [--emsdk <emsdk folder>] [lib ...]
Outputs: Engine/Platforms/Wasm/Build/ThirdParty/<lib>/wasm64/lib<lib>.a (RadAudio: the SDK's own Lib folder; zlib: libz.a). Every
library is compiled for wasm64 (-m64; the archives serve both 64-bit memory modes, as MEMORY64=2 lowers the pointers at link
time) with -pthread (shared memory: a library without it fails the link), at -O3 unless its step says
otherwise (emdawnwebgpu -O2, ICU -Os). Emscripten ports (zlib, ogg, vorbis) are prebuilt with embuilder so
their headers and archives are in the sysroot before UBT compiles.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[2]  # .../Engine
THIRD_PARTY = ENGINE / "Source" / "ThirdParty"
OUT = HERE / "ThirdParty"
ARCH = "wasm64"


def _tool(emsdk: Path, *parts: str) -> str:
    p = emsdk.joinpath(*parts)
    if p.exists():
        return str(p)
    win = p.with_suffix(".exe")
    if win.exists():
        return str(win)
    return str(p)


def emsdk_env(emsdk: Path, allow_downloads: bool = False) -> dict:
    env = dict(os.environ)
    node = next((emsdk / "node").iterdir())
    python = next((emsdk / "python").iterdir())
    node_bin = node / "bin" / "node"
    if not node_bin.exists():
        node_bin = node / "node.exe" if (node / "node.exe").exists() else node / "bin" / "node.exe"
    py_bin = python / "bin" / "python3"
    if not py_bin.exists():
        py_bin = python / "python.exe"
    env.update({
        "EMSDK": str(emsdk).replace("\\", "/"),
        "EM_CONFIG": str(emsdk / ".emscripten"),
        "EMSDK_NODE": str(node_bin),
        "EMSDK_PYTHON": str(py_bin),
    })
    env["PATH"] = os.pathsep.join([str(emsdk / "upstream" / "emscripten"), str(emsdk / "upstream" / "bin"), str(node), str(node / "bin"), str(python), str(python / "bin"), env["PATH"]])
    # UE 5.9: offline by default. A frozen cache never builds or fetches a port (emscripten downloads port sources from the
    # internet) and never writes the emsdk's cache; --allow-port-downloads lifts it for a deliberate first-time setup
    if allow_downloads:
        env.pop("EM_FROZEN_CACHE", None)
    else:
        env["EM_FROZEN_CACHE"] = "1"
    return env


def run(cmd: list[str], env: dict, cwd: Path | None = None) -> None:
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, env=env, cwd=cwd, check=True)


def prefix_maps(emsdk: Path) -> list[str]:
    """UE 5.9: no machine paths in an archive (__FILE__ in asserts and logs; the release scan): the engine folder becomes
    Engine and the emsdk /emsdk, in both slash forms (emcc and the sources may spell either). After a library's own maps."""
    maps = []
    for folder, to in ((ENGINE, "Engine"), (emsdk, "/emsdk")):
        native = str(folder).rstrip("\\/")
        for spelling in dict.fromkeys((native, native.replace("\\", "/"))):
            maps.append(f"-ffile-prefix-map={spelling}={to}")
    return maps


def build_c_library(name: str, sources: list[Path], includes: list[Path], defines: list[str], env: dict, emsdk: Path,
                    base_flags: list[str] | None = None, out_name: str | None = None, library: Path | None = None) -> Path:
    obj_dir = OUT / name / ARCH / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    emcc = _tool(emsdk, "upstream", "emscripten", "emcc")
    emar = _tool(emsdk, "upstream", "bin", "llvm-ar")
    default_flags = ["-O3", "-msimd128", "-fvisibility=hidden"] if ARCH == "wasm64-nothread" else ["-O3", "-pthread", "-msimd128", "-fvisibility=hidden"]
    if base_flags is None:
        flags = default_flags + ["-m64"]
    else:
        filtered = [f for f in base_flags if not (ARCH == "wasm64-nothread" and f == "-pthread")]
        flags = filtered + ["-m64"]
    objects = []
    for source in sources:
        obj = obj_dir / (source.stem + ".o")
        run([emcc, "-c", str(source), "-o", str(obj)] + flags + [f"-I{p}" for p in includes] + [d if d.startswith("-") else f"-D{d}" for d in defines]
            + prefix_maps(emsdk), env)
        objects.append(str(obj))
    library = library or OUT / name / ARCH / f"lib{out_name or name}.a"
    partial = library.with_name(library.name + ".tmp")
    if partial.exists():
        partial.unlink()
    run([emar, "rcs", str(partial)] + objects, env)
    os.replace(partial, library)
    return library


def blake3(env: dict, emsdk: Path) -> Path:
    root = THIRD_PARTY / "BLAKE3" / "1.3.1" / "c"
    # UE 5.9: NDEBUG as the engine's other platforms build it (blake3.c's asserts carried __FILE__ into the wasm)
    return build_c_library("BLAKE3", [root / "blake3.c", root / "blake3_dispatch.c", root / "blake3_portable.c"], [root],
                           ["NDEBUG", "BLAKE3_NO_SSE2", "BLAKE3_NO_SSE41", "BLAKE3_NO_AVX2", "BLAKE3_NO_AVX512", "BLAKE3_USE_NEON=0"], env, emsdk)


def emdawnwebgpu(env: dict, emsdk: Path) -> Path:
    """UE 5.9: the emdawnwebgpu port's one source (webgpu/src/webgpu.cpp) as a kit archive, so a link neither compiles
    The port into the emsdk's cache (a frozen cache cannot, and a cache copy carries the absolute path of the machine that
    first built it) nor depends on -sASSERTIONS: the port's -O2 flags always, with NDEBUG, shared memory
    (-pthread) and prefix maps. emdawnwebgpu.port.py links this archive when it exists."""
    pkg = OUT / "emdawnwebgpu"
    return build_c_library("emdawnwebgpu", [pkg / "webgpu" / "src" / "webgpu.cpp"], [pkg / "webgpu" / "include"],
                           ["NDEBUG", "-std=c++20", "-fno-exceptions", "-Wall", "-Werror",
                            f"-ffile-prefix-map={pkg}=emdawnwebgpu", f"-ffile-prefix-map={str(pkg).replace(chr(92), '/')}=emdawnwebgpu"],
                           env, emsdk, base_flags=["-O2", "-pthread"])


def oodle_stub(env: dict, emsdk: Path) -> Path:
    include = ENGINE / "Source" / "Runtime" / "OodleDataCompression" / "Sdks" / "2.9.16" / "include"
    return build_c_library("OodleStub", [HERE / "ThirdPartySource" / "OodleStub" / "OodleStubWasm.cpp"], [include], [], env, emsdk)


def oodle_data(env: dict, emsdk: Path) -> Path:
    """Oodle Data 2.9.16, encoder and decoder, from the
    engine's own source zip (the version the OodleDataCompression module uses), so Oodle-compressed IoStore containers, shader
    code and ControlRig hierarchies decode on the web. Generic paths only (no *_sse4/_ssse3/_avx2 kernels, no CPU probes), the
    official build's defines. The wasm overlay in ThirdPartySource/OodleData/2.9.16 replaces whole files of the zip (wasm.diff
    there is the change against it): SIMD128 big-endian loads, the parse's last offsets in a SIMD register, 16-byte literal and
    long-match copies, the Huffman table built directly. Every change is under __RADWASM_SIMD128__ and decodes the official
    encoder's output byte-exact; A large game measured Oodle decode +15-21 % in Chrome (1,529 MB/s per thread, wasm64). The sources
    are extracted afresh into obj/ each build, so a kit never keeps stale overlaid files."""
    import shutil
    import zipfile
    sdk = ENGINE / "Source" / "Runtime" / "OodleDataCompression" / "Sdks" / "2.9.16"
    src = OUT / "OodleData" / "obj" / "src"
    if src.exists():
        shutil.rmtree(src)
    with zipfile.ZipFile(next((sdk / "src").glob("oodle2_src_for_unreal_data_*.zip"))) as archive:
        archive.extractall(src)
    overlay = HERE / "ThirdPartySource" / "OodleData" / "2.9.16"
    for path in sorted(p for p in overlay.rglob("*") if p.is_file() and p.suffix != ".diff"):
        shutil.copyfile(path, src / path.relative_to(overlay))
    root = src / "oodle2"
    skip = ("_avx2", "_sse4", "_ssse3")
    sources = [p for p in sorted((root / "core").glob("*.cpp")) + sorted((root / "base").glob("*.cpp"))
               if not p.stem.endswith(skip) and p.stem not in ("cpuarm", "cpux86")]
    # RAD's kde_profile.cpp is not in the zip; OODLE_CUSTOM_REDUCED_PROFILE needs its one function (an empty stand-in)
    sources.append(HERE / "ThirdPartySource" / "OodleData" / "kde_profile_stub.cpp")
    return build_c_library("OodleData", sources, [root / "core", root / "core" / "public", root / "base", root / "base" / "public"],
                           # CDEP, as the official build: without it rrlog.h compiles in verbose level 2 and every decoded block
                           # prints DBLOCK/CHUNK lines through UE's Oodle log
                           ["NDEBUG", "CDEP", "OODLE_BUILDING_LIB", "OODLE_BUILDING_DATA", "OODLE_CUSTOM_REDUCED_PROFILE",
                            "__RADINSTATICLIB__", "__RADNOARMDP__", "-std=c++17", "-fno-exceptions", "-fno-rtti",
                            # no machine paths in the archive (the release scan)
                            f"-ffile-prefix-map={src}=oodle2_src", f"-ffile-prefix-map={ENGINE}=Engine"], env, emsdk)


def binka(env: dict, emsdk: Path) -> Path:
    """The Bink Audio decoder from the engine's SDK source (HowToBuild.txt's decoder list; the Mac script's flags). wasm takes
    the SDK's scalar FFT (its SSE kernels need __RADX86__): 0.31 ms per channel-second in Node"""
    root = ENGINE / "Source" / "Runtime" / "BinkAudioDecoder" / "SDK" / "BinkAudio"
    return build_c_library("BinkAudio", [root / "Src" / n for n in ("binkacd.cpp", "binka_ue_decode.cpp", "radfft.cpp")],
                           [root / "Include", root / "Src"],
                           ["__RADINSTATICLIB__", "WRAP_PUBLICS=BACDUE", "NDEBUG", "-ffp-contract=off", "-fno-exceptions",
                            "-fno-rtti", "-fno-strict-aliasing", "-Wno-register"]
                           # egttypes.h takes every __EMSCRIPTEN__ target as 32-bit (found in a wasm64 build)
                           + ["__RAD64__", "__RAD64REGS__"], env, emsdk)


def radaudio(env: dict, emsdk: Path) -> Path:
    """The RAD Audio decoder and its RADA container from the engine's SDK source (BuildAppleLibs.command's decoder list and
    defines). wasm takes the SDK's scalar paths (its SSE and NEON kernels need __RADX86__ or __RADNEON__, and DO_BUILD_* is
    left unset). The SDK's source has no radaudio_interleave.c; radaudio_interleave_scalar.c provides RadAudioInterleave,
    which rada_decode.cpp calls. The archive goes to SDK/Lib beside the other platforms' libraries, as
    libradaudio_decoder_wasm64.a, the name RadAudioDecoder_Wasm.Build.cs links"""
    root = ENGINE / "Source" / "Runtime" / "RadAudioCodec" / "SDK"
    sources = [root / "Src" / "RadAudio" / n for n in ("radaudio_decoder.c", "radaudio_mdct.cpp", "radaudio_interleave_scalar.c")]
    sources.append(root / "Src" / "RadA" / "rada_decode.cpp")
    return build_c_library("RadAudio", sources, [root / "Include", root / "Src" / "RadAudio"],
                           ["NDEBUG", "USING_EGT", "__RADINSTATICLIB__", "RADAUDIO_WRAP=UERA", "RADA_WRAP=UERA", "-ffp-contract=off",
                            "-fno-exceptions", "-fno-rtti", "-fno-strict-aliasing"]
                           # egttypes.h takes every __EMSCRIPTEN__ target as 32-bit (as BinkAudio)
                           + ["__RAD64__", "__RAD64REGS__"], env, emsdk,
                           library=root / "Lib" / "libradaudio_decoder_wasm64.a")


def freetype(env: dict, emsdk: Path) -> Path:
    """FreeType 2.14.1 (the engine's copy) with CMake's source list, no bzip2/PNG/HarfBuzz/Brotli; zlib from the port"""
    root = THIRD_PARTY / "FreeType2" / "FreeType2-2.14.1"
    names = ["autofit/autofit.c", "base/ftbase.c", "base/ftbbox.c", "base/ftbdf.c", "base/ftbitmap.c", "base/ftcid.c",
             "base/ftfstype.c", "base/ftgasp.c", "base/ftglyph.c", "base/ftgxval.c", "base/ftinit.c", "base/ftmm.c",
             "base/ftotval.c", "base/ftpatent.c", "base/ftpfr.c", "base/ftstroke.c", "base/ftsynth.c", "base/fttype1.c",
             "base/ftwinfnt.c", "base/ftsystem.c", "base/ftdebug.c", "bdf/bdf.c", "cache/ftcache.c", "cff/cff.c",
             "cid/type1cid.c", "gzip/ftgzip.c", "lzw/ftlzw.c", "pcf/pcf.c", "pfr/pfr.c", "psaux/psaux.c",
             "pshinter/pshinter.c", "psnames/psnames.c", "raster/raster.c", "sdf/sdf.c", "sfnt/sfnt.c", "smooth/smooth.c",
             "svg/svg.c", "truetype/truetype.c", "type1/type1.c", "type42/type42.c", "winfonts/winfnt.c"]
    # The two stems "ftsystem"/"ftdebug" are unique, so the object names do not collide
    return build_c_library("FreeType2", [root / "src" / n for n in names], [root / "include"],
                           ["FT2_BUILD_LIBRARY", "FT_CONFIG_OPTION_SYSTEM_ZLIB", "-sUSE_ZLIB=1"], env, emsdk)


def libpng(env: dict, emsdk: Path) -> Path:
    """libPNG 1.6.44 (the engine's copy, its prebuilt pnglibconf.h), portable C only; zlib from the port"""
    root = THIRD_PARTY / "libPNG" / "libPNG-1.6.44"
    names = ["png.c", "pngerror.c", "pngget.c", "pngmem.c", "pngpread.c", "pngread.c", "pngrio.c", "pngrtran.c", "pngrutil.c",
             "pngset.c", "pngtrans.c", "pngwio.c", "pngwrite.c", "pngwtran.c", "pngwutil.c"]
    return build_c_library("libPNG", [root / n for n in names], [root],
                           ["PNG_ARM_NEON_OPT=0", "PNG_INTEL_SSE_OPT=0", "PNG_MIPS_MSA_OPT=0", "PNG_POWERPC_VSX_OPT=0", "-sUSE_ZLIB=1"],
                           env, emsdk)


def zlib(env: dict, emsdk: Path) -> Path:
    """zlib 1.3 (the engine's copy) with the minizip sources the engine's CMake patch adds (zip, unzip, ioapi), as the other
    platforms' zlibstatic. Prebuilt rather than the emscripten port: the port builds itself during the first link, which
    fails inside UBA (it refuses the port's half-unpacked sources) and needs a download. No SIMD: zlib 1.3 has none"""
    root = THIRD_PARTY / "zlib" / "1.3"
    names = ["adler32.c", "compress.c", "crc32.c", "deflate.c", "gzclose.c", "gzlib.c", "gzread.c", "gzwrite.c", "infback.c",
             "inffast.c", "inflate.c", "inftrees.c", "trees.c", "uncompr.c", "zutil.c"]
    minizip = root / "contrib" / "minizip"
    sources = [root / n for n in names] + [minizip / n for n in ("zip.c", "ioapi.c", "unzip.c")]
    # MINIZIP_FOPEN_NO_64: minizip's file callbacks use fopen/ftello/fseeko, which take emscripten's 64-bit off_t (not
    # USE_FILE32API's ftell/fseek)
    return build_c_library("zlib", sources, [root, minizip], ["NDEBUG", "HAVE_UNISTD_H", "HAVE_STDARG_H", "MINIZIP_FOPEN_NO_64", "NOCRYPT"],
                           env, emsdk, base_flags=["-O3", "-pthread", "-fvisibility=hidden"], out_name="z")


def libopus(env: dict, emsdk: Path) -> Path:
    """UE 5.9: libOpus 1.1 (the engine's copy) with BuildForUE/opus/CMakeLists.txt's float source list and
    defines; Voice (OnlineSubsystemUtils, a default plugin) links it. No speex resampler: nothing on Wasm uses it"""
    root = THIRD_PARTY / "libOpus" / "opus-1.1"
    cmake = (root / "BuildForUE" / "opus" / "CMakeLists.txt").read_text()

    def source_list(name: str) -> list[Path]:
        block = cmake.split(f"set({name}\n", 1)[1].split("\n)", 1)[0]
        return [root / line.strip().replace("../../", "") for line in block.splitlines() if line.strip()]

    sources = [s for name in ("CELT_SOURCES", "SILK_SOURCES", "SILK_SOURCES_FLOAT", "OPUS_SOURCES", "OPUS_SOURCES_FLOAT")
               for s in source_list(name)]
    # build_c_library names objects by stem
    assert len({s.stem for s in sources}) == len(sources), "libOpus: two sources share an object name"
    return build_c_library("libOpus", sources, [root / d for d in ("include", "celt", "silk", "src", "silk/float")],
                           ["OPUS_BUILD", "USE_ALLOCA", 'PACKAGE_VERSION="1.1"', "HAVE_LRINTF"], env, emsdk)


def ports(env: dict, emsdk: Path) -> None:
    if env.get("EM_FROZEN_CACHE") == "1":
        print("ports: skipped (frozen cache: offline; pass --allow-port-downloads to build or fetch zlib, ogg, vorbis)")
        return
    embuilder = str(emsdk / "upstream" / "emscripten" / "embuilder.exe")
    if not Path(embuilder).exists():
        embuilder = str(emsdk / "upstream" / "emscripten" / "embuilder.py")
    extra = ["--pic"] if False else []
    run([embuilder, "build", "zlib", "ogg", "vorbis"] + ["--wasm64"] + extra, env)


def libcxx_eh(env: dict, emsdk: Path) -> None:
    """The emsdk's exception-catching libc++ and libc++abi (release and debug), which a link with
    -sDISABLE_EXCEPTION_CATCHING=0 uses: PROJ (GeoReferencing) throws and catches internally. embuilder builds them from the
    emsdk's own sources, so this runs offline; the frozen cache is lifted for this call only."""
    embuilder = str(emsdk / "upstream" / "emscripten" / "embuilder.exe")
    if not Path(embuilder).exists():
        embuilder = str(emsdk / "upstream" / "emscripten" / "embuilder.py")
    build_env = dict(env)
    build_env.pop("EM_FROZEN_CACHE", None)
    run([embuilder, "build", "libc++-mt", "libc++abi-mt", "libc++-debug-mt", "libc++abi-debug-mt"]
        + ["--wasm64"], build_env)


def icu4c(env: dict, emsdk: Path) -> Path:
    """ICU 78.1 (the engine's copy) as one static library, for targets with WasmTargetRules.bICU: the source lists and defines
    of its BuildForUE/CMakeLists.txt (the minimal subset the engine uses: the stub data library, common, i18n; no file I/O,
    since the engine reads the data through its own file system; no transliteration). Built for size (-Os), in parallel."""
    root = THIRD_PARTY / "ICU" / "icu4c-78_1"
    cmake = (root / "BuildForUE" / "CMakeLists.txt").read_text()

    def source_list(name: str, folder: str) -> list[Path]:
        block = cmake.split(f"set({name} \n", 1)[1].split("\n\t)", 1)[0]
        return [root / "source" / folder / n for line in block.splitlines() for n in line.split() if n.endswith(".cpp")]

    sources = source_list("ICU_DT_SOURCES", "stubdata") + source_list("ICU_UC_SOURCES", "common") + source_list("ICU_IN_SOURCES", "i18n")
    # objects are named by stem
    assert len({s.stem for s in sources}) == len(sources), "ICU: two sources share an object name"
    obj_dir = OUT / "ICU" / ARCH / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    emcc = str(emsdk / "upstream" / "emscripten" / "em++.exe")
    emar = str(emsdk / "upstream" / "bin" / "llvm-ar.exe")
    flags = ["-Os", "-pthread", "-std=c++20", "-fvisibility=hidden", "-m64"]
    defines = ["U_STATIC_IMPLEMENTATION", "UCONFIG_NO_FILE_IO", "UCONFIG_NO_TRANSLITERATION=1", "U_ATTRIBUTE_DEPRECATED=",
               "U_COMMON_IMPLEMENTATION", "U_I18N_IMPLEMENTATION", "U_IO_IMPLEMENTATION", "U_USING_ICU_NAMESPACE=0"]
    includes = [root / "source" / "common", root / "source" / "i18n"]

    def compile_one(source: Path) -> str:
        obj = obj_dir / (source.stem + ".o")
        cmd = [emcc, "-c", str(source), "-o", str(obj)] + flags + [f"-I{p}" for p in includes] + [f"-D{d}" for d in defines] + prefix_maps(emsdk)
        result = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(f"ICU: {source.name} failed\n{result.stdout}{result.stderr}")
        return str(obj)

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        objects = list(pool.map(compile_one, sources))
    print(f"ICU: {len(objects)} objects", flush=True)
    library = OUT / "ICU" / ARCH / "libicu.a"
    partial = library.with_name(library.name + ".tmp")
    if partial.exists():
        partial.unlink()
    # one quoted path per line, UTF-8: llvm-ar's response-file form, for paths with spaces or non-ASCII characters
    response = obj_dir / "objects.rsp"
    response.write_text("\n".join('"' + o.replace("\\", "/") + '"' for o in objects), encoding="utf-8")
    run([emar, "rcs", str(partial), f"@{response}"], env)
    os.replace(partial, library)
    return library


def oodle_net_stub(env: dict, emsdk: Path) -> Path:
    # Link stubs for the default-on OodleNetwork plugin (no Oodle Network SDK for WebAssembly)
    include = ENGINE / "Plugins" / "Compression" / "OodleNetwork" / "Sdks" / "2.9.16" / "include"
    return build_c_library("OodleNetStub", [HERE / "ThirdPartySource" / "OodleNetStub" / "OodleNetStubWasm.cpp"], [include], [], env, emsdk)


LIBRARIES = {"ports": ports, "BLAKE3": blake3, "emdawnwebgpu": emdawnwebgpu,"OodleStub": oodle_stub, "OodleData": oodle_data, "OodleNetStub": oodle_net_stub, "BinkAudio": binka, "RadAudio": radaudio, "FreeType2": freetype, "libPNG": libpng, "libOpus": libopus, "zlib": zlib, "libcxx-eh": libcxx_eh, "ICU": icu4c}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    # No machine path; the emsdk comes from --emsdk, WASM_EMSDK_ROOT or EMSDK
    parser.add_argument("--emsdk", default=os.environ.get("WASM_EMSDK_ROOT") or os.environ.get("EMSDK"))
    parser.add_argument("--allow-port-downloads", action="store_true", help="unfreeze the emscripten cache (ports may be downloaded)")
    parser.add_argument("--no-pthread", action="store_true", help="build single-threaded wasm64-nothread archives (for WasmPlatform.bNoPthread targets)")
    parser.add_argument("libraries", nargs="*", default=list(LIBRARIES))
    args = parser.parse_args(argv)
    if args.no_pthread:
        global ARCH
        ARCH = "wasm64-nothread"
    if not args.emsdk or not (Path(args.emsdk) / ".emscripten").is_file():
        parser.error("no emsdk: pass --emsdk <folder> or set WASM_EMSDK_ROOT (version: Engine/Platforms/Wasm/Config/Wasm_SDK.json)")
    emsdk = Path(args.emsdk)
    env = emsdk_env(emsdk, args.allow_port_downloads)
    for name in args.libraries:
        result = LIBRARIES[name](env, emsdk)
        if result:
            print(f"built {result}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
