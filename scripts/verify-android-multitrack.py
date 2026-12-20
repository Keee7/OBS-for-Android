#!/usr/bin/env python3
"""Regression and optional real-device E2E checks for Android Multitrack Video."""

import argparse
import hashlib
import json
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OBS = ROOT / "obs-studio"


def fail(msg: str) -> None:
    print(f"FAIL: {msg}", file=sys.stderr)
    sys.exit(1)


def read_text(rel: str) -> str:
    p = OBS / rel
    if not p.is_file():
        fail(f"missing required file: {p}")
    return p.read_text(encoding="utf-8", errors="replace")


# ---------------- Static invariant checks ----------------

def check_whitelist_coverage() -> None:
    mtv = read_text("frontend/utility/OBSAndroidMultitrack.cpp")
    whitelist = set(re.findall(r'\{"([^"]+)",\s*CodecFamily::(?:H264|HEVC|AV1)\}', mtv))
    if not whitelist:
        fail("could not parse kDesktopEncoderWhitelist in OBSAndroidMultitrack.cpp")

    required_desktop_encoders = {
        "obs_x264", "ffmpeg_openh264", "ffmpeg_x265", "ffmpeg_svt_av1", "ffmpeg_aom_av1",
        "ffmpeg_nvenc", "ffmpeg_hevc_nvenc", "jim_nvenc", "jim_hevc_nvenc", "jim_av1_nvenc",
        "obs_nvenc_h264_cuda", "obs_nvenc_hevc_cuda", "obs_nvenc_av1_cuda",
        "obs_nvenc_h264_tex", "obs_nvenc_hevc_tex", "obs_nvenc_av1_tex",
        "obs_nvenc_h264_soft", "obs_nvenc_hevc_soft", "obs_nvenc_av1_soft",
        "obs_qsv11", "obs_qsv11_soft", "obs_qsv11_v2", "obs_qsv11_soft_v2",
        "obs_qsv11_hevc", "obs_qsv11_hevc_soft", "obs_qsv11_av1", "obs_qsv11_av1_soft",
        "h264_texture_amf", "h264_fallback_amf",
        "h265_texture_amf", "h265_fallback_amf",
        "av1_texture_amf", "av1_fallback_amf",
        "ffmpeg_vaapi", "ffmpeg_vaapi_tex",
        "hevc_ffmpeg_vaapi", "hevc_ffmpeg_vaapi_tex",
        "av1_ffmpeg_vaapi", "av1_ffmpeg_vaapi_tex",
    }
    missing = sorted(required_desktop_encoders - whitelist)
    if missing:
        fail(f"kDesktopEncoderWhitelist missing OBS 33 desktop encoder IDs: {missing}")

    if "OBSAndroidEncoderBitrateRange" not in mtv:
        fail("OBSAndroidMultitrack.cpp must clamp bitrates via OBSAndroidEncoderBitrateRange")
    if "kConservativeDefaultTracks" not in mtv:
        fail("OBSAndroidMultitrack.cpp must define a conservative default track cap")
    if "usedSoftwareFallback" in mtv or 'plan.encoderId = "obs_x264"' in mtv:
        fail("OBSAndroidMultitrack.cpp must not auto-fallback hardware tracks to obs_x264")
    if "PopulateAndroidMultitrackSupportedCodecs" not in mtv:
        fail("OBSAndroidMultitrack.cpp must export PopulateAndroidMultitrackSupportedCodecs")
    if "OBSAndroidVideoColorSpace()" not in mtv:
        fail("PopulateAndroidMultitrackSupportedCodecs must gate HEVC Main10 reporting on active HDR color space")

    post = read_text("frontend/utility/GoLiveAPI_PostData.cpp")
    if "PopulateAndroidMultitrackSupportedCodecs" not in post:
        fail("GoLiveAPI_PostData.cpp must use PopulateAndroidMultitrackSupportedCodecs on Android")

    mtv_out = read_text("frontend/utility/MultitrackVideoOutput.cpp")
    if 'QTStr("FailedToStartStream.EncoderNotAvailable").arg(android_plan' in mtv_out:
        fail("MultitrackVideoOutput.cpp must not show desktop NVENC EncoderNotAvailable copy on Android")
    if 'QTStr("FailedToStartStream.AndroidHardwareEncoderNotAvailable")' not in mtv_out:
        fail("MultitrackVideoOutput.cpp must use localized FailedToStartStream.AndroidHardwareEncoderNotAvailable")
    if 'QTStr("FailedToStartStream.AndroidEncoderNotAvailable")' not in mtv_out:
        fail("MultitrackVideoOutput.cpp must use localized FailedToStartStream.AndroidEncoderNotAvailable")

    for loc in ("frontend/data/locale/en-US.ini", "frontend/data/locale/zh-CN.ini"):
        txt = read_text(loc)
        for key in (
            "FailedToStartStream.AndroidHardwareEncoderNotAvailable=",
            "FailedToStartStream.AndroidEncoderNotAvailable=",
        ):
            if key not in txt:
                fail(f"{loc} missing localization key {key}")


def check_gpu_reporting() -> None:
    sysinfo = read_text("frontend/utility/system-info-android.cpp")
    if "gs_get_renderer()" not in sysinfo:
        fail("system-info-android.cpp must query real GPU renderer via gs_get_renderer()")
    if "gs_get_device_name()" in sysinfo:
        fail("system-info-android.cpp must not use gs_get_device_name() (returns literal 'OpenGL')")
    if "gpu.shared_system_memory = os_get_sys_total_size()" in sysinfo:
        fail("system-info-android.cpp must not report total system RAM as GPU shared_system_memory")


def check_android_guards() -> None:
    for rel in (
        "frontend/utility/MultitrackVideoOutput.hpp",
        "frontend/utility/MultitrackVideoOutput.cpp",
        "frontend/utility/SimpleOutput.cpp",
        "frontend/utility/AdvancedOutput.cpp",
    ):
        txt = read_text(rel)
        if "ResetFailedStart" not in txt:
            fail(f"{rel} missing ResetFailedStart")
        m = re.search(r"#ifdef __ANDROID__[\s\S]{0,200}ResetFailedStart", txt)
        if not m:
            fail(f"{rel}: ResetFailedStart must be guarded by #ifdef __ANDROID__")


def check_mediacodec_and_java() -> None:
    mc = read_text("plugins/android-mediacodec/android-mediacodec.c")
    shared_template = (
        "struct obs_encoder_info info = encoder_info;" in mc
        and "OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE" in mc
        and "OBS_ENCODER_CAP_PASS_TEXTURE_RGB16F" in mc
    )
    if not shared_template and mc.count("OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE") < 2:
        fail("android-mediacodec.c must declare OBS_ENCODER_CAP_MULTITRACK_DYN_BITRATE for Surface and P010 paths")

    java = read_text("frontend/cmake/android/java/com/obsproject/studio/ObsCodecCapabilities.java")
    if "public static int maxSupportedInstances(" not in java:
        fail("ObsCodecCapabilities.java missing maxSupportedInstances()")
    if "public static int[] bitrateRangeKbps(" not in java:
        fail("ObsCodecCapabilities.java missing bitrateRangeKbps()")
    if "(br.getLower() + 999) / 1000" not in java:
        fail("ObsCodecCapabilities.java bitrateRangeKbps() must round lower bound up to kbps")
    if "public static synchronized boolean hasHardwareDecoder(" not in java:
        fail("ObsCodecCapabilities.java missing hasHardwareDecoder()")
    if "public static synchronized boolean supportsHardwareEncoderSizeAndRate(" not in java:
        fail("ObsCodecCapabilities.java missing supportsHardwareEncoderSizeAndRate()")


def check_desktop_equivalence() -> None:
    acc_hpp = read_text("frontend/utility/AndroidCodecCapabilities.hpp")
    acc_cpp = read_text("frontend/utility/AndroidCodecCapabilities.cpp")
    for sym in ("OBSAndroidDecoderAvailable", "OBSAndroidEncoderSizeAndRateSupported"):
        if sym not in acc_hpp or sym not in acc_cpp:
            fail(f"AndroidCodecCapabilities missing {sym}")

    mtv_hpp = read_text("frontend/utility/OBSAndroidMultitrack.hpp")
    mtv_cpp = read_text("frontend/utility/OBSAndroidMultitrack.cpp")
    for sym in (
        "OBSAndroidCodecCapabilityProfile",
        "OBSAndroidDesktopEquivalent",
        "QueryAndroidCodecCapabilityProfile",
        "SelectAndroidDesktopEquivalent",
        "NormalizeAndroidObsClientVersion",
        "ApplyAndroidDesktopEquivalence",
    ):
        if sym not in mtv_hpp or sym not in mtv_cpp:
            fail(f"OBSAndroidMultitrack missing {sym}")

    for gpu_name in (
        "NVIDIA GeForce RTX 4060",
        "NVIDIA GeForce RTX 3060",
        "NVIDIA GeForce RTX 2060",
        "NVIDIA GeForce GTX 1060 6GB",
    ):
        if gpu_name not in mtv_cpp:
            fail(f"OBSAndroidMultitrack.cpp missing desktop GPU equivalence tier '{gpu_name}'")

    for marker in ("0x10DE", "32.0.15.6636", 'sys.name = "Windows"', "gaming_features"):
        if marker not in mtv_cpp:
            fail(f"OBSAndroidMultitrack.cpp missing Windows/NVIDIA whitelist marker '{marker}'")

    post = read_text("frontend/utility/GoLiveAPI_PostData.cpp")
    m = re.search(r"#ifdef __ANDROID__[\s\S]*?if \(desktop_equivalence\)[\s\S]*?ApplyAndroidDesktopEquivalence\(", post)
    if not m:
        fail("GoLiveAPI_PostData.cpp must gate ApplyAndroidDesktopEquivalence() on desktop_equivalence under #ifdef __ANDROID__")

    ui = read_text("frontend/forms/OBSBasicSettings.ui")
    for w in ("multitrackVideoDesktopEquivalence", "multitrackVideoDesktopEquivalenceHelp"):
        if w not in ui:
            fail(f"OBSBasicSettings.ui missing widget/marker '{w}'")

    basic = read_text("frontend/widgets/OBSBasic.cpp")
    if 'config_set_default_bool(activeConfiguration, "Stream1", "MultitrackVideoDesktopEquivalence", false)' not in basic:
        fail("OBSBasic.cpp must default Stream1/MultitrackVideoDesktopEquivalence to false")

    stream_cpp = read_text("frontend/settings/OBSBasicSettings_Stream.cpp")
    if stream_cpp.count("MultitrackVideoDesktopEquivalence") < 2:
        fail("OBSBasicSettings_Stream.cpp must load and save Stream1/MultitrackVideoDesktopEquivalence")

    settings_cpp = read_text("frontend/settings/OBSBasicSettings.cpp")
    for marker in ("multitrackVideoDesktopEquivalence", "multitrackVideoDesktopEquivalenceHelp", "SetHelpButton("):
        if marker not in settings_cpp:
            fail(f"OBSBasicSettings.cpp missing '{marker}'")

    qt_wrappers_cpp = read_text("shared/qt/wrappers/qt-wrappers.cpp")
    props_view_cpp = read_text("shared/properties-view/properties-view.cpp")
    if "void SetHelpButton(" not in qt_wrappers_cpp:
        fail("qt-wrappers.cpp missing shared SetHelpButton() helper")
    if "SetHelpButton(" not in props_view_cpp:
        fail("properties-view.cpp must reuse shared SetHelpButton() helper")

    if "twitch" in mtv_hpp.lower() or "twitch" in mtv_cpp.lower():
        fail("OBSAndroidMultitrack.{hpp,cpp} must not mention Twitch")

    en = read_text("frontend/data/locale/en-US.ini")
    zh = read_text("frontend/data/locale/zh-CN.ini")
    for loc_name, txt, markers in (
        ("en-US.ini", en, ("Basic.Settings.Stream.MultitrackVideoDesktopEquivalence=", "Basic.Settings.Stream.MultitrackVideoDesktopEquivalence.Note=", "Experimental", "no responsibility")),
        ("zh-CN.ini", zh, ("Basic.Settings.Stream.MultitrackVideoDesktopEquivalence=", "Basic.Settings.Stream.MultitrackVideoDesktopEquivalence.Note=", "实验性", "不对此负责")),
    ):
        for mk in markers:
            if mk not in txt:
                fail(f"{loc_name} missing experimental/disclaimer marker '{mk}'")
        for line in txt.splitlines():
            if "MultitrackVideoDesktopEquivalence" in line and "twitch" in line.lower():
                fail(f"{loc_name} must not mention Twitch in {line}")


# ---------------- Embedded Enhanced RTMP E2E receiver ----------------

def _amf0_decode_val(buf: bytes, off: int):
    t = buf[off]
    off += 1
    if t == 0x00:
        return struct.unpack(">d", buf[off:off + 8])[0], off + 8
    if t == 0x01:
        return bool(buf[off]), off + 1
    if t == 0x02:
        n = struct.unpack(">H", buf[off:off + 2])[0]
        return buf[off + 2:off + 2 + n].decode("utf-8", errors="replace"), off + 2 + n
    if t in (0x03, 0x08):
        if t == 0x08:
            off += 4
        obj = {}
        while off + 2 < len(buf):
            n = struct.unpack(">H", buf[off:off + 2])[0]
            off += 2
            if n == 0 and buf[off] == 0x09:
                off += 1
                break
            k = buf[off:off + n].decode("utf-8", errors="replace")
            off += n
            v, off = _amf0_decode_val(buf, off)
            obj[k] = v
        return obj, off
    if t in (0x05, 0x06):
        return None, off
    if t == 0x0A:
        cnt = struct.unpack(">I", buf[off:off + 4])[0]
        off += 4
        arr = []
        for _ in range(cnt):
            v, off = _amf0_decode_val(buf, off)
            arr.append(v)
        return arr, off
    raise ValueError(f"Unsupported AMF0 0x{t:02x}")


def _amf0_enc(v) -> bytes:
    if v is None:
        return b"\x05"
    if isinstance(v, bool):
        return b"\x01" + (b"\x01" if v else b"\x00")
    if isinstance(v, (int, float)):
        return b"\x00" + struct.pack(">d", float(v))
    if isinstance(v, str):
        b = v.encode("utf-8")
        return b"\x02" + struct.pack(">H", len(b)) + b
    if isinstance(v, list):
        return b"\x0A" + struct.pack(">I", len(v)) + b"".join(_amf0_enc(x) for x in v)
    if isinstance(v, dict):
        out = b"\x03"
        for k, val in v.items():
            kb = k.encode("utf-8")
            out += struct.pack(">H", len(kb)) + kb + _amf0_enc(val)
        return out + b"\x00\x00\x09"
    raise TypeError(type(v))


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    out = bytearray()
    while len(out) < n:
        d = sock.recv(n - len(out))
        if not d:
            raise EOFError("closed")
        out.extend(d)
    return bytes(out)


def _send_msg(sock: socket.socket, csid: int, mtype: int, msid: int, payload: bytes, csz: int = 4096) -> None:
    hdr = bytes([csid & 0x3F]) + b"\x00\x00\x00" + struct.pack(">I", len(payload))[1:] + bytes([mtype]) + struct.pack("<I", msid)
    off = 0
    first = True
    while off < len(payload) or first:
        part = payload[off:off + csz]
        sock.sendall((hdr if first else bytes([0xC0 | (csid & 0x3F)])) + part)
        first = False
        off += len(part)


def _run_ertmp_capture(port: int, duration_s: float, result: dict) -> None:
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.settimeout(35.0)
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    try:
        conn, _ = srv.accept()
        conn.settimeout(15.0)
        try:
            _recv_exact(conn, 1)
            c1 = _recv_exact(conn, 1536)
            conn.sendall(b"\x03" + b"\x00" * 1536 + c1)
            _recv_exact(conn, 1536)
            in_csz = 128
            streams = {}
            vtracks = defaultdict(lambda: {"fourcc": "", "frames": 0, "kf": []})
            atracks = defaultdict(lambda: {"frames": 0})
            t0 = None
            while True:
                if t0 is not None and (time.monotonic() - t0) >= duration_s:
                    break
                b = _recv_exact(conn, 1)[0]
                fmt, csid = (b >> 6) & 3, b & 0x3F
                if csid == 0:
                    csid = _recv_exact(conn, 1)[0] + 64
                elif csid == 1:
                    b1, b2 = _recv_exact(conn, 2)
                    csid = (b2 << 8) + b1 + 64
                st = streams.setdefault(csid, {"ts": 0, "td": 0, "len": 0, "type": 0, "buf": bytearray(), "ext": False})
                if fmt == 0:
                    h = _recv_exact(conn, 11)
                    ts = (h[0] << 16) | (h[1] << 8) | h[2]
                    st["len"] = (h[3] << 16) | (h[4] << 8) | h[5]
                    st["type"] = h[6]
                    st["ext"] = (ts == 0xFFFFFF)
                    if st["ext"]:
                        ts = struct.unpack(">I", _recv_exact(conn, 4))[0]
                    st["ts"], st["td"], st["buf"] = ts, 0, bytearray()
                elif fmt == 1:
                    h = _recv_exact(conn, 7)
                    td = (h[0] << 16) | (h[1] << 8) | h[2]
                    st["len"] = (h[3] << 16) | (h[4] << 8) | h[5]
                    st["type"] = h[6]
                    st["ext"] = (td == 0xFFFFFF)
                    if st["ext"]:
                        td = struct.unpack(">I", _recv_exact(conn, 4))[0]
                    st["td"] = td
                    st["ts"] += td
                    st["buf"] = bytearray()
                elif fmt == 2:
                    h = _recv_exact(conn, 3)
                    td = (h[0] << 16) | (h[1] << 8) | h[2]
                    st["ext"] = (td == 0xFFFFFF)
                    if st["ext"]:
                        td = struct.unpack(">I", _recv_exact(conn, 4))[0]
                    st["td"] = td
                    st["ts"] += td
                    st["buf"] = bytearray()
                elif fmt == 3 and len(st["buf"]) == 0:
                    st["ts"] += struct.unpack(">I", _recv_exact(conn, 4))[0] if st["ext"] else st["td"]

                take = min(st["len"] - len(st["buf"]), in_csz)
                if take > 0:
                    st["buf"].extend(_recv_exact(conn, take))
                if len(st["buf"]) < st["len"]:
                    continue
                mtype, mts, payload = st["type"], st["ts"], bytes(st["buf"])
                st["buf"] = bytearray()
                if mtype == 1:
                    in_csz = struct.unpack(">I", payload[:4])[0] & 0x7FFFFFFF
                elif mtype == 20:
                    vals, off = [], 0
                    while off < len(payload):
                        v, off = _amf0_decode_val(payload, off)
                        vals.append(v)
                    cmd = vals[0] if vals else ""
                    txid = vals[1] if len(vals) > 1 else 0
                    if cmd == "connect":
                        _send_msg(conn, 2, 5, 0, struct.pack(">I", 2500000))
                        _send_msg(conn, 2, 6, 0, struct.pack(">IB", 2500000, 2))
                        _send_msg(conn, 2, 1, 0, struct.pack(">I", 4096))
                        resp = (
                            _amf0_enc("_result") + _amf0_enc(txid)
                            + _amf0_enc({"fmsVer": "FMS/3,0,1,123", "capabilities": 31})
                            + _amf0_enc({"level": "status", "code": "NetConnection.Connect.Success", "fourCcList": ["avc1", "hvc1", "av01"]})
                        )
                        _send_msg(conn, 3, 20, 0, resp)
                    elif cmd == "createStream":
                        _send_msg(conn, 3, 20, 0, _amf0_enc("_result") + _amf0_enc(txid) + _amf0_enc(None) + _amf0_enc(1))
                    elif cmd == "publish":
                        t0 = time.monotonic()
                        _send_msg(conn, 5, 20, 1, _amf0_enc("onStatus") + _amf0_enc(0) + _amf0_enc(None) + _amf0_enc({"level": "status", "code": "NetStream.Publish.Start"}))
                    elif cmd in ("releaseStream", "FCPublish", "FCUnpublish", "deleteStream"):
                        if txid:
                            _send_msg(conn, 3, 20, 0, _amf0_enc("_result") + _amf0_enc(txid) + _amf0_enc(None) + _amf0_enc(None))
                        if cmd == "deleteStream":
                            break
                elif mtype == 9 and payload:
                    b0 = payload[0]
                    if b0 & 0x80:
                        ft, pt = (b0 >> 4) & 7, b0 & 0x0F
                        if pt == 6 and len(payload) >= 7:
                            inner, fourcc, tid = payload[1] & 0x0F, payload[2:6].decode("ascii", "replace"), payload[6]
                        elif len(payload) >= 5:
                            inner, fourcc, tid = pt, payload[1:5].decode("ascii", "replace"), 0
                        else:
                            continue
                        if inner in (1, 3):
                            vt = vtracks[tid]
                            vt["fourcc"] = vt["fourcc"] or fourcc
                            vt["frames"] += 1
                            if ft == 1:
                                vt["kf"].append(mts)
                    elif len(payload) >= 2 and (b0 & 0x0F) == 7 and payload[1] == 1:
                        ft = (b0 >> 4) & 0x0F
                        vt = vtracks[0]
                        vt["fourcc"] = vt["fourcc"] or "avc1"
                        vt["frames"] += 1
                        if ft == 1:
                            vt["kf"].append(mts)
                elif mtype == 8 and payload:
                    atracks[0]["frames"] += 1
            result["video"] = dict(vtracks)
            result["audio"] = dict(atracks)
        finally:
            conn.close()
    except Exception as exc:
        result["error"] = str(exc)
    finally:
        srv.close()


def run_device_e2e(device: str, duration_s: float) -> None:
    obs_cfg = "/data/data/com.obsproject.studio/files/.config/obs-studio"
    user_ini = f"{obs_cfg}/user.ini"
    user_bak = "/data/local/tmp/obs_user.ini.mtv_verify_bak"
    prof_name = "MTV_AutoVerify_Tmp"
    prof_dir = f"{obs_cfg}/basic/profiles/{prof_name}"

    def adb(*args: str) -> str:
        return subprocess.check_output(["adb", "-s", device, *args], text=True, errors="replace")

    def su(cmd: str) -> str:
        return adb("shell", f"su -c '{cmd}'")

    uid_gid = su(f"stat -c \"%u:%g\" {user_ini}").strip()
    orig_ini_bytes = subprocess.check_output(["adb", "-s", device, "shell", f"su -c 'cat {user_ini}'"])
    orig_sha = hashlib.sha256(orig_ini_bytes).hexdigest()

    cfg = {
        "meta": {"service": "IVS", "schema_version": "2025-01-25", "config_id": "auto-verify-e2e"},
        "status": {"result": "success"},
        "ingest_endpoints": [{"protocol": "RTMP", "url_template": "rtmp://127.0.0.1:1935/live/{stream_key}"}],
        "encoder_configurations": [
            {
                "type": "obs_nvenc_h264_soft",
                "width": 1920, "height": 1080,
                "framerate": {"numerator": 30, "denominator": 1},
                "canvas_index": 0,
                "settings": {"rate_control": "CBR", "bitrate": 250000, "keyint_sec": 2},
            },
            {
                "type": "obs_qsv11_hevc_soft",
                "width": 1280, "height": 720,
                "framerate": {"numerator": 30, "denominator": 1},
                "canvas_index": 0,
                "settings": {"rate_control": "CQP", "bitrate": 3000, "keyint_sec": 2},
            },
        ],
        "audio_configurations": {
            "live": [{"codec": "aac", "track_id": 0, "channels": 2, "settings": {"bitrate": 128}}]
        },
    }
    override_wrapped = json.dumps({"text": json.dumps(cfg, separators=(",", ":"))}, separators=(",", ":"))
    basic_ini = f"""[General]
Name={prof_name}

[Video]
BaseCX=1920
BaseCY=1080
OutputCX=1920
OutputCY=1080
FPSType=0
FPSCommon=30

[Audio]
SampleRate=48000
ChannelSetup=Stereo

[Output]
Mode=Simple
DynamicBitrate=true

[SimpleOutput]
StreamEncoder=android_mediacodec_h264
StreamAudioEncoder=aac
VBitrate=6000
ABitrate=128
RecFormat2=hybrid_mp4

[Stream1]
EnableMultitrackVideo=true
MultitrackVideoConfigOverrideEnabled=true
MultitrackVideoConfigOverride={override_wrapped}
MultitrackVideoStreamDumpEnabled=false
"""
    service_json = json.dumps({
        "type": "rtmp_custom",
        "settings": {"server": "rtmp://127.0.0.1:1935/live", "key": "mtv_auto_verify", "use_auth": False},
    }, indent=2)

    try:
        adb("shell", "am", "force-stop", "com.obsproject.studio")
        su(f"cp {user_ini} {user_bak}")
        with tempfile.TemporaryDirectory() as td:
            p_b, p_s = Path(td) / "basic.ini", Path(td) / "service.json"
            p_b.write_text(basic_ini, encoding="utf-8")
            p_s.write_text(service_json, encoding="utf-8")
            adb("push", str(p_b), "/data/local/tmp/mtv_basic.ini")
            adb("push", str(p_s), "/data/local/tmp/mtv_service.json")
        su(
            f"mkdir -p {prof_dir} && cp /data/local/tmp/mtv_basic.ini {prof_dir}/basic.ini && "
            f"cp /data/local/tmp/mtv_service.json {prof_dir}/service.json && "
            f"chown -R {uid_gid} {prof_dir} && chmod 700 {prof_dir} && chmod 600 {prof_dir}/basic.ini {prof_dir}/service.json && "
            f"sed -i \"s/^Profile=.*/Profile={prof_name}/; s/^ProfileDir=.*/ProfileDir={prof_name}/\" {user_ini} && "
            f"chown {uid_gid} {user_ini} && chmod 600 {user_ini}"
        )
        adb("reverse", "tcp:1935", "tcp:1935")
        adb("logcat", "-c")

        capture = {}
        t = threading.Thread(target=_run_ertmp_capture, args=(1935, duration_s, capture), daemon=True)
        t.start()

        adb("shell", "input", "keyevent", "KEYCODE_WAKEUP")
        adb("shell", "monkey", "-p", "com.obsproject.studio", "-c", "android.intent.category.LAUNCHER", "1")
        time.sleep(6.0)
        # Dismiss optional MediaProjection dialog if present, then tap Start Streaming
        adb("shell", "input", "tap", "1040", "855")
        time.sleep(1.5)
        adb("shell", "input", "tap", "1850", "775")
        t.join(timeout=duration_s + 25.0)
        if t.is_alive():
            fail("E2E Enhanced RTMP receiver timed out waiting for OBS stream")
        if "error" in capture:
            fail(f"E2E receiver error: {capture['error']}")

        vtracks = capture.get("video", {})
        if set(vtracks.keys()) != {0, 1}:
            fail(f"expected 2 video tracks {{0, 1}}, got {vtracks}")
        if vtracks[0]["fourcc"] != "avc1" or vtracks[1]["fourcc"] != "hvc1":
            fail(f"expected avc1 + hvc1 tracks, got {vtracks}")
        if vtracks[0]["frames"] < 60 or vtracks[1]["frames"] < 60:
            fail(f"too few frames received: {vtracks}")
        n_kf = min(len(vtracks[0]["kf"]), len(vtracks[1]["kf"]))
        if n_kf < 2:
            fail(f"too few keyframes to check alignment: {vtracks}")
        max_skew = max(abs(vtracks[0]["kf"][i] - vtracks[1]["kf"][i]) for i in range(n_kf))
        if max_skew > 2:
            fail(f"keyframe alignment skew too large: {max_skew} ms")

        latest_log = su(f"ls -t {obs_cfg}/logs/").splitlines()[0].strip()
        log_txt = su(f"cat {obs_cfg}/logs/{latest_log.replace(' ', chr(92) + ' ')}")
        for needle in (
            "Mapped 'obs_nvenc_h264_soft' -> 'android_mediacodec_h264'",
            "Mapped 'obs_qsv11_hevc_soft' -> 'android_mediacodec_hevc'",
            "clamped bitrate for 'android_mediacodec_h264' from 250000 to",
            "unsupported desktop rate_control 'cqp'",
            "Dynamic bitrate enabled",
        ):
            if needle not in log_txt:
                fail(f"OBS log missing expected E2E marker: {needle}")

        print(
            f"PASS: Device E2E verified ({device}): "
            f"track0={vtracks[0]['fourcc']}({vtracks[0]['frames']}f), "
            f"track1={vtracks[1]['fourcc']}({vtracks[1]['frames']}f), "
            f"kf_max_skew={max_skew}ms."
        )
    finally:
        subprocess.run(["adb", "-s", device, "shell", "am", "force-stop", "com.obsproject.studio"], check=False)
        subprocess.run(["adb", "-s", device, "reverse", "--remove", "tcp:1935"], check=False)
        su(
            f"if [ -f {user_bak} ]; then cp {user_bak} {user_ini} && chown {uid_gid} {user_ini} && "
            f"chmod 600 {user_ini} && rm -f {user_bak}; fi && "
            f"rm -rf {prof_dir} /data/local/tmp/mtv_basic.ini /data/local/tmp/mtv_service.json"
        )
        restored_bytes = subprocess.check_output(["adb", "-s", device, "shell", f"su -c 'cat {user_ini}'"])
        if hashlib.sha256(restored_bytes).hexdigest() != orig_sha:
            fail("user.ini SHA-256 mismatch after restore!")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", default="", help="Optional ADB serial to run automated real-device E2E verification")
    ap.add_argument("--duration", type=float, default=8.0, help="Device E2E stream capture duration in seconds")
    args = ap.parse_args()

    check_whitelist_coverage()
    check_gpu_reporting()
    check_android_guards()
    check_mediacodec_and_java()
    check_desktop_equivalence()
    print("PASS: Android Multitrack Video static invariants verified.")

    if args.device:
        run_device_e2e(args.device, args.duration)


if __name__ == "__main__":
    main()
