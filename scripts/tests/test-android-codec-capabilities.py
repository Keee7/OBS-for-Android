#!/usr/bin/env python3
"""Isolated regression tests for Android Main10 capability probing.

Extracts the real Java full-range probe decision code and the real C++ simple
recording planner from the checkout, compiles them against minimal stubs, and
checks the resulting decisions:

* Java: declared Surface priority, undeclared P010 fallback, P010-only,
  Surface-only, rejected, transient (never cached as false) and CQ/8-bit
  format handling.
* C++: simple-recording planner keeps selecting CQ for P010-only devices with
  and without Core Surface support.
"""
from __future__ import annotations

import glob
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
JAVA_SRC = ROOT / "obs-studio/frontend/cmake/android/java/com/obsproject/studio/ObsCodecCapabilities.java"
CPP_SRC = ROOT / "obs-studio/frontend/utility/AndroidCodecCapabilities.cpp"
HPP_SRC = ROOT / "obs-studio/frontend/utility/AndroidCodecCapabilities.hpp"


def cut(text: str, start: str, end: str) -> str:
    i = text.index(start)
    j = text.index(end, i)
    return text[i:j]


def find_tool(names: list[str], env_names: list[str], extra_dirs: list[Path]) -> str | None:
    for env_name in env_names:
        value = os.environ.get(env_name)
        if value:
            candidate = Path(value) / "bin" if env_name.endswith("_HOME") else Path(value)
            for name in names:
                if candidate.is_dir() and (candidate / name).is_file():
                    return str(candidate / name)
                if candidate.is_file() and candidate.name in names:
                    return str(candidate)
    for directory in extra_dirs:
        for name in names:
            for hit in sorted(glob.glob(str(directory / "**" / name), recursive=True)):
                return hit
    for name in names:
        hit = shutil.which(name)
        if hit:
            return hit
    return None


def find_jdk_tool(name: str) -> str | None:
    candidates: list[Path] = []
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        candidates.append(Path(java_home) / "bin")
    tools_root = ROOT.parent / "build-tools"
    for pattern in ("jdk-17*", "jdk-21*"):
        candidates.extend(sorted(tools_root.glob(pattern)))
    candidates.append(ROOT / ".jdk")
    exe = name + (".exe" if os.name == "nt" else "")
    for base in candidates:
        path = base / "bin" / exe if base.name != "bin" else base / exe
        if path.is_file():
            return str(path)
    return shutil.which(name)


JAVA_HARNESS = r"""
import java.util.*;

class Harness {
    static final int INPUT_ANY = 0, INPUT_SURFACE = 1, INPUT_BYTEBUFFER = 2;
    static final int COLOR_FORMAT_YUV_P010 = 54;
    static final int PROBE_REJECTED = 0, PROBE_ACCEPTED = 1, PROBE_TRANSIENT = 2;
    static final int S = 0x7f000789, P = 54;
    static final int SEMI = 21, PLANAR = 19, FLEXIBLE = 23;

    static class MediaFormat {
        static final int COLOR_STANDARD_BT709 = 1, COLOR_STANDARD_BT2020 = 9;
        static final int COLOR_TRANSFER_SDR_VIDEO = 3, COLOR_TRANSFER_ST2084 = 16;
    }
    static class Build { static class VERSION { static final int SDK_INT = 36; } }
    static class Log {
        static void i(String tag, String msg) {}
        static void w(String tag, String msg) {}
        static void w(String tag, String msg, Exception e) {}
    }
    static class MediaCodecInfo {
        static class CodecProfileLevel { int profile = 2; }
        static class EncoderCapabilities {
            static final int BITRATE_MODE_CBR = 2;
            boolean isBitrateModeSupported(int mode) { return true; }
        }
        static class CodecCapabilities {
            static final int COLOR_FormatSurface = S;
            static final int COLOR_FormatYUV420SemiPlanar = SEMI;
            static final int COLOR_FormatYUV420Planar = PLANAR;
            static final int COLOR_FormatYUV420Flexible = FLEXIBLE;
            int[] colorFormats = advertised;
            CodecProfileLevel[] profileLevels = { new CodecProfileLevel() };
            Object getVideoCapabilities() { return this; }
            EncoderCapabilities getEncoderCapabilities() { return new EncoderCapabilities(); }
        }
        boolean isEncoder() { return true; }
        boolean isHardwareAccelerated() { return true; }
        boolean isSoftwareOnly() { return false; }
        boolean isAlias() { return false; }
        String[] getSupportedTypes() { return new String[] { "video/hevc" }; }
        String getName() { return "testCodec"; }
        CodecCapabilities getCapabilitiesForType(String type) { return new CodecCapabilities(); }
    }
    static class MediaCodecList {
        static final int REGULAR_CODECS = 0;
        MediaCodecList(int kind) {}
        MediaCodecInfo[] getCodecInfos() { return new MediaCodecInfo[] { new MediaCodecInfo() }; }
    }

    static String TAG = "test";
    static MediaCodecInfo[] codecs;
    static LinkedHashMap<String, Boolean> fullRangeCache = new LinkedHashMap<>();
    static int[] advertised = {};
    static int surfaceResult = PROBE_REJECTED;
    static int p010Result = PROBE_REJECTED;
    static int otherResult = PROBE_REJECTED;
    static final ArrayList<String> calls = new ArrayList<>();

    static int encoderProfile(String mime) { return 2; }
    static int probeCodecFullRangeFormat(String name, String mime,
            MediaCodecInfo.CodecCapabilities caps, int profile, boolean p010,
            int colorFormat, int colorStandard, int colorTransfer, boolean requireCbr) {
        calls.add(Integer.toHexString(colorFormat));
        if (colorFormat == S) return surfaceResult;
        if (colorFormat == P) return p010Result;
        return otherResult;
    }

"""


JAVA_TESTS = r"""
    static void reset(int[] formats, int surface, int p010, int other) {
        advertised = formats;
        surfaceResult = surface;
        p010Result = p010;
        otherResult = other;
        calls.clear();
        fullRangeCache.clear();
        codecs = null;
    }

    static boolean query(boolean p010) {
        return hasHardwareFullRangeSupport("video/hevc", 2, p010,
                p010 ? MediaFormat.COLOR_STANDARD_BT2020 : MediaFormat.COLOR_STANDARD_BT709,
                p010 ? MediaFormat.COLOR_TRANSFER_ST2084 : MediaFormat.COLOR_TRANSFER_SDR_VIDEO, false);
    }

    static void require(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    static void expect(String name, int[] formats, int surface, int p010, int other, boolean p010Mode,
            boolean first, boolean second, String firstCalls, String secondCalls,
            int cacheSize, Boolean cacheValue) {
        reset(formats, surface, p010, other);
        boolean a = query(p010Mode);
        String aCalls = calls.toString();
        calls.clear();
        boolean b = query(p010Mode);
        String bCalls = calls.toString();
        require(a == first && b == second, name + " returned " + a + "," + b);
        require(aCalls.equals(firstCalls), name + " first attempts " + aCalls + " != " + firstCalls);
        require(bCalls.equals(secondCalls), name + " second attempts " + bCalls + " != " + secondCalls);
        require(fullRangeCache.size() == cacheSize, name + " cache size " + fullRangeCache.size());
        if (cacheValue != null) {
            require(fullRangeCache.containsValue(cacheValue), name + " cache " + fullRangeCache);
        }
        System.out.println("PASS " + name);
    }

    public static void main(String[] args) {
        // Main10 / P010 paths.
        expect("p010_surface_only_accept", new int[] { S }, 1, 0, 0, true,
                true, true, "[7f000789]", "[]", 1, Boolean.TRUE);
        expect("p010_surface_rejects_undeclared_p010_accepts", new int[] { S }, 0, 1, 0, true,
                true, true, "[7f000789, 36]", "[]", 1, Boolean.TRUE);
        expect("p010_only_accept", new int[] { P }, 0, 1, 0, true,
                true, true, "[36]", "[]", 1, Boolean.TRUE);
        expect("p010_both_declared_p010_accepts", new int[] { S, P }, 0, 1, 0, true,
                true, true, "[7f000789, 36]", "[]", 1, Boolean.TRUE);
        expect("p010_both_rejected", new int[] { S, P }, 0, 0, 0, true,
                false, false, "[7f000789, 36]", "[]", 1, Boolean.FALSE);
        expect("p010_transient_not_cached_false", new int[] { S, P }, 2, 0, 0, true,
                false, false, "[7f000789, 36]", "[7f000789, 36]", 0, null);
        expect("p010_omitted_only_flexible", new int[] { FLEXIBLE }, 0, 1, 0, true,
                true, true, "[36]", "[]", 1, Boolean.TRUE);
        expect("p010_omitted_only_flexible_rejected", new int[] { FLEXIBLE }, 0, 0, 0, true,
                false, false, "[36]", "[]", 1, Boolean.FALSE);
        expect("p010_undeclared_transient_not_cached_false", new int[] { FLEXIBLE }, 0, 2, 0, true,
                false, false, "[36]", "[36]", 0, null);

        // Transient failure that clears on retry must not be masked by a cached false.
        reset(new int[] { S, P }, 0, 2, 0);
        require(!query(true), "transient first result");
        p010Result = 1;
        calls.clear();
        require(query(true), "transient retry result");
        require(calls.toString().equals("[7f000789, 36]"), "transient retry attempts " + calls);
        require(Boolean.TRUE.equals(fullRangeCache.values().iterator().next()), "transient retry cache");
        System.out.println("PASS p010_transient_retry_accepts");

        // 8-bit paths keep their existing declared-format behavior.
        expect("sdr8_surface_accept", new int[] { S }, 1, 0, 0, false,
                true, true, "[7f000789]", "[]", 1, Boolean.TRUE);
        expect("sdr8_undeclared_raw_not_probed", new int[] { S }, 0, 0, 1, false,
                false, false, "[7f000789]", "[]", 1, Boolean.FALSE);
        expect("sdr8_declared_semipolar_accept", new int[] { S, SEMI }, 0, 0, 1, false,
                true, true, "[7f000789, 15]", "[]", 1, Boolean.TRUE);
        expect("sdr8_flexible_only_unchanged", new int[] { FLEXIBLE }, 0, 0, 1, false,
                false, false, "[]", "[]", 1, Boolean.FALSE);
    }
}
"""


def run_java_tests() -> None:
    javac = find_jdk_tool("javac")
    java = find_jdk_tool("java")
    if not javac or not java:
        raise SystemExit("Java full-range probe tests require javac and java. Set JAVA_HOME.")
    java_text = JAVA_SRC.read_text(encoding="utf8")
    extracted = cut(java_text, "private static boolean hasColorFormat", "private static int hdrEditingPriority")
    extracted += "\n" + cut(
        java_text,
        "public static synchronized boolean hasHardwareFullRangeSupport(String mime, int requestedProfile, boolean p010,\n            int colorStandard",
        "/** Returns mode support and the advertised",
    )
    # Drop methods that are not needed by the full-range decision.
    source = JAVA_HARNESS + extracted + "\n" + JAVA_TESTS
    with tempfile.TemporaryDirectory(prefix="obs-cap-test-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "Harness.java"
        src.write_text(source, encoding="utf8")
        subprocess.run([javac, "-d", str(tmp_path), str(src)], check=True)
        result = subprocess.run([java, "-cp", str(tmp_path), "Harness"],
                                text=True, capture_output=True)
        if result.stdout:
            print(result.stdout.rstrip())
        if result.stderr:
            print(result.stderr.rstrip(), file=sys.stderr)
        if result.returncode != 0:
            raise SystemExit(f"Java full-range probe tests failed ({result.returncode})")


def run_cpp_cq_tests() -> None:
    compiler = find_tool(
        ["g++", "clang++", "c++"],
        ["CXX"],
        [Path("C:/msys64/ucrt64/bin"), Path("C:/msys64/clang64/bin")],
    )
    if not compiler:
        raise SystemExit("CQ planner tests require a C++ compiler. Set CXX.")
    hpp = HPP_SRC.read_text(encoding="utf8")
    cpp = CPP_SRC.read_text(encoding="utf8")
    source = r"""
#include <cstdio>
#include <cstdint>
#include <string>
#include <initializer_list>
using jint=int; using video_colorspace=int; using QByteArray=std::string;
struct Name {const char *constData(){return "p010only";}};
struct CodecCandidateEntry {std::string tier="strict";Name name;};
bool surface=false, vbr=false;
bool findCodecCandidate(const char*,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t idx,uint32_t,int mode,int,bool,bool raw,CodecCandidateEntry&,int&,QByteArray&){
 return idx==0 && (raw || surface) && (mode==0 || (vbr && mode==1));}
bool queryCodecControls(const char*,const char*,int,int&,int&,int &lo,int &hi){lo=1;hi=100;return true;}
bool hasHardwareEncoder(const char*,int mode,int,bool){return mode==0 || (vbr && mode==1);}
bool resolveAndroidMimeProfile(const char*,int,const char*& mime,int& profile,bool& p){mime="video/hevc";profile=2;p=true;return true;}
int calcSimpleRecordingBitrateKbps(const char*,uint32_t,uint32_t,uint32_t,uint32_t,bool){return 5000;}
""" + cut(hpp, "struct OBSAndroidSimpleRecordingPlan", "// Returns false") \
       + cut(cpp, "static bool hasCandidateForMode", "static int calcSimpleRecordingBitrateKbps") \
       + cut(cpp, "OBSAndroidSimpleRecordingPlan OBSAndroidPlanSimpleRecording", "void OBSAndroidConfigureSimpleRecording") + r"""
int main(){
 int failures = 0;
 for (bool b : {false, true}) for (bool s : {true, false}) {
  surface = s; vbr = b;
  auto p = OBSAndroidPlanSimpleRecording("android_mediacodec_hevc_main10",1920,1080,30,1,0,true);
  const bool ok = p.valid && p.rateMode == 0 && p.hardwareQuality == 3;
  printf("%s P010 CQ device surface=%d vbr=%d valid=%d mode=%d quality=%d\n",
         ok ? "PASS" : "FAIL", (int)s, (int)b, p.valid, p.rateMode, p.hardwareQuality);
  if (!ok) failures++;
 }
 return failures ? 1 : 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="obs-cq-test-") as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / "cq_test.cpp"
        exe = tmp_path / ("cq_test.exe" if os.name == "nt" else "cq_test")
        src.write_text(source, encoding="utf8")
        build = subprocess.run([compiler, "-std=c++11", "-O0", str(src), "-o", str(exe)],
                               text=True, capture_output=True)
        if build.returncode != 0:
            print(build.stdout)
            print(build.stderr, file=sys.stderr)
            raise SystemExit(f"CQ planner test compile failed ({build.returncode})")
        result = subprocess.run([str(exe)], text=True, capture_output=True)
        if result.stdout:
            print(result.stdout.rstrip())
        if result.stderr:
            print(result.stderr.rstrip(), file=sys.stderr)
        if result.returncode != 0:
            raise SystemExit(f"CQ planner tests failed ({result.returncode})")


def main() -> int:
    run_java_tests()
    run_cpp_cq_tests()
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
