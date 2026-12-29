#!/usr/bin/env python3
"""Regression test suite for Android OBSBasicSettings lazy-loading invariants.

Contains two parts:
  Part A (--static-only): Static source-contract checks on
    - obs-studio/frontend/settings/OBSBasicSettings.hpp
    - obs-studio/frontend/settings/OBSBasicSettings.cpp
    - obs-studio/frontend/settings/OBSBasicSettings_Stream.cpp

  Part B (--cpp-only): Standalone host C++17 (-Wall -Wextra -Werror) state-machine
    regression suite (12 focused tests) modeling all 9 lazy pages, advOutputLoaded,
    advFfmpegLoaded, detached QStackedWidget sub-pages, per-widget `changed`
    properties, SaveSettings, Apply, OK, Cancel, QueryChanges Discard, and
    PrepareForAndroidReuse.

By default, runs both Part A and Part B and exits non-zero on any failure.
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SETTINGS_DIR = ROOT / "obs-studio" / "frontend" / "settings"
HPP_PATH = SETTINGS_DIR / "OBSBasicSettings.hpp"
CPP_PATH = SETTINGS_DIR / "OBSBasicSettings.cpp"
STREAM_CPP_PATH = SETTINGS_DIR / "OBSBasicSettings_Stream.cpp"


def find_compiler() -> str | None:
    env_cxx = os.environ.get("CXX")
    if env_cxx:
        if Path(env_cxx).is_file():
            return env_cxx
        hit = shutil.which(env_cxx)
        if hit:
            return hit
    for name in ("clang++", "g++", "c++"):
        hit = shutil.which(name)
        if hit:
            return hit
    for directory in (Path("C:/msys64/clang64/bin"), Path("C:/msys64/ucrt64/bin")):
        for name in ("clang++.exe", "g++.exe"):
            for hit in sorted(glob.glob(str(directory / name))):
                return hit
    return None


# ---------------------------------------------------------------------------
# Part A: Static source-contract helpers & checks
# ---------------------------------------------------------------------------


def strip_cpp_comments(source: str) -> str:
    """Remove C/C++ comments while preserving string literals and newlines."""
    out: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        ch = source[i]
        if ch == '"' or ch == "'":
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = source[i]
                out.append(c)
                i += 1
                if c == "\\" and i < n:
                    out.append(source[i])
                    i += 1
                elif c == quote:
                    break
        elif ch == "/" and i + 1 < n and source[i + 1] == "/":
            i += 2
            while i < n and source[i] != "\n":
                i += 1
        elif ch == "/" and i + 1 < n and source[i + 1] == "*":
            i += 2
            while i + 1 < n and not (source[i] == "*" and source[i + 1] == "/"):
                if source[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def extract_function_body(source: str, sig_pattern: str) -> str | None:
    """Return the brace-delimited body of the first function matching sig_pattern.

    Tracks #ifdef/#ifndef __ANDROID__ / #else / #endif directives so that
    split-header `if (...) { #else if (...) { #endif }` blocks do not skew
    brace depth, while still returning the raw source slice (including
    preprocessor directives) for downstream checks.
    """
    for m in re.finditer(sig_pattern, source, re.MULTILINE):
        pos = m.end()
        n = len(source)
        # Skip whitespace / qualifiers / member initializers up to '{' or ';'.
        while pos < n and source[pos] not in "{;":
            pos += 1
        if pos >= n or source[pos] != "{":
            continue
        depth = 0
        start = pos
        i = pos
        pp_stack: list[str | None] = []
        at_line_start = False
        while i < n:
            ch = source[i]
            if at_line_start and ch in (" ", "\t"):
                i += 1
                continue
            if at_line_start and ch == "#":
                nl = source.find("\n", i)
                line_end = n if nl == -1 else nl
                directive = source[i:line_end].strip()
                if re.match(r"^#\s*ifndef\s+__ANDROID__\b", directive) or re.match(
                    r"^#\s*if\s+!\s*defined\s*\(\s*__ANDROID__\s*\)", directive
                ):
                    pp_stack.append("non_android")
                elif re.match(r"^#\s*ifdef\s+__ANDROID__\b", directive) or re.match(
                    r"^#\s*if\s+defined\s*\(\s*__ANDROID__\s*\)", directive
                ):
                    pp_stack.append("android_only")
                elif re.match(r"^#\s*if(def|ndef)?\b", directive):
                    pp_stack.append(None)
                elif re.match(r"^#\s*else\b", directive):
                    if pp_stack:
                        if pp_stack[-1] == "android_only":
                            pp_stack[-1] = "non_android"
                        elif pp_stack[-1] == "non_android":
                            pp_stack[-1] = "android_only"
                elif re.match(r"^#\s*elif\b", directive):
                    if pp_stack:
                        pp_stack[-1] = None
                elif re.match(r"^#\s*endif\b", directive):
                    if pp_stack:
                        pp_stack.pop()
                i = n if nl == -1 else nl + 1
                at_line_start = True
                continue
            at_line_start = ch == "\n"
            if ch == '"' or ch == "'":
                quote = ch
                i += 1
                while i < n:
                    if source[i] == "\\" and i + 1 < n:
                        i += 2
                        continue
                    if source[i] == quote:
                        i += 1
                        break
                    i += 1
                continue
            if ch == "/" and i + 1 < n and source[i + 1] == "/":
                nl = source.find("\n", i)
                i = n if nl == -1 else nl + 1
                at_line_start = True
                continue
            if ch == "/" and i + 1 < n and source[i + 1] == "*":
                end = source.find("*/", i + 2)
                i = n if end == -1 else end + 2
                continue
            if "non_android" not in pp_stack:
                if ch == "{":
                    depth += 1
                elif ch == "}":
                    depth -= 1
                    if depth == 0:
                        return source[start : i + 1]
            i += 1
    return None


def split_android_preprocessor_lines(code: str) -> list[tuple[str, bool]]:
    """Return (line, is_android_excluded) pairs tracking #ifndef __ANDROID__ blocks."""
    # Stack entries: None (unrelated #if), "android_only" (#ifdef __ANDROID__),
    # "non_android" (#ifndef __ANDROID__)
    stack: list[str | None] = []
    result: list[tuple[str, bool]] = []
    for line in code.splitlines():
        s = line.strip()
        if re.match(r"^#\s*ifndef\s+__ANDROID__\b", s) or re.match(
            r"^#\s*if\s+!\s*defined\s*\(\s*__ANDROID__\s*\)", s
        ):
            stack.append("non_android")
        elif re.match(r"^#\s*ifdef\s+__ANDROID__\b", s) or re.match(
            r"^#\s*if\s+defined\s*\(\s*__ANDROID__\s*\)", s
        ):
            stack.append("android_only")
        elif re.match(r"^#\s*if(def|ndef)?\b", s):
            stack.append(None)
        elif re.match(r"^#\s*else\b", s):
            if stack:
                if stack[-1] == "android_only":
                    stack[-1] = "non_android"
                elif stack[-1] == "non_android":
                    stack[-1] = "android_only"
        elif re.match(r"^#\s*elif\b", s):
            if stack:
                stack[-1] = None
        elif re.match(r"^#\s*endif\b", s):
            if stack:
                stack.pop()
        excluded = "non_android" in stack
        result.append((line, excluded))
    return result


def run_static_checks() -> int:
    failures: list[str] = []

    def check(cond: bool, name: str, detail: str = "") -> None:
        if cond:
            print(f"  [PASS] {name}")
        else:
            msg = f"{name}" + (f": {detail}" if detail else "")
            print(f"  [FAIL] {msg}", file=sys.stderr)
            failures.append(msg)

    for path in (HPP_PATH, CPP_PATH, STREAM_CPP_PATH):
        if not path.is_file():
            print(f"ERROR: missing source file: {path}", file=sys.stderr)
            return 1

    hpp = HPP_PATH.read_text(encoding="utf-8", errors="replace")
    cpp = CPP_PATH.read_text(encoding="utf-8", errors="replace")
    stream_cpp = STREAM_CPP_PATH.read_text(encoding="utf-8", errors="replace")

    print("Part A: Static source-contract checks")

    # 1. LoadAdvancedSettings() guards advReplayBuf / advRBSecMax / advRBMegsMax under #ifndef __ANDROID__
    load_adv = extract_function_body(cpp, r"void\s+OBSBasicSettings::LoadAdvancedSettings\s*\(\s*\)")
    if load_adv is None:
        check(False, "A1 LoadAdvancedSettings found", "function body not found")
    else:
        clean = strip_cpp_comments(load_adv)
        lines = split_android_preprocessor_lines(clean)
        targets = (
            "ui->advReplayBuf->setChecked",
            "ui->advRBSecMax->setValue",
            "ui->advRBMegsMax->setValue",
        )
        all_found = True
        all_guarded = True
        unguarded_hits: list[str] = []
        for t in targets:
            hits = [excl for line, excl in lines if t in line]
            if not hits:
                all_found = False
                unguarded_hits.append(f"missing {t}")
            elif not all(hits):
                all_guarded = False
                unguarded_hits.append(f"unguarded {t}")
        check(
            all_found and all_guarded,
            "A1 LoadAdvancedSettings guards advReplayBuf/advRBSecMax/advRBMegsMax under #ifndef __ANDROID__",
            ", ".join(unguarded_hits),
        )

    # 2. EnsureAndroidAdvOutputLoaded() unconditionally loads advReplayBuf / advRBSecMax / advRBMegsMax
    ensure_adv_out = extract_function_body(cpp, r"void\s+OBSBasicSettings::EnsureAndroidAdvOutputLoaded\s*\(\s*\)")
    if ensure_adv_out is None:
        check(False, "A2 EnsureAndroidAdvOutputLoaded found", "function body not found")
    else:
        clean = strip_cpp_comments(ensure_adv_out)
        has_all = all(
            tok in clean
            for tok in (
                "ui->advReplayBuf->setChecked",
                "ui->advRBSecMax->setValue",
                "ui->advRBMegsMax->setValue",
            )
        )
        has_guard = bool(re.search(r"if\s*\(\s*!\s*advancedPageLoaded\s*\)", clean))
        check(
            has_all and not has_guard,
            "A2 EnsureAndroidAdvOutputLoaded unconditionally loads ReplayBuf widgets (no !advancedPageLoaded guard)",
            f"has_all={has_all}, has_guard={has_guard}",
        )

    # 3. FillAudioMonitoringDevices() called in EnsureAndroidAdvancedLoaded() before LoadAdvancedSettings(),
    #    and NOT inside EnsureAndroidAudioLoaded()
    ensure_adv = extract_function_body(cpp, r"void\s+OBSBasicSettings::EnsureAndroidAdvancedLoaded\s*\(\s*\)")
    ensure_audio = extract_function_body(cpp, r"void\s+OBSBasicSettings::EnsureAndroidAudioLoaded\s*\(\s*\)")
    if ensure_adv is None or ensure_audio is None:
        check(False, "A3 EnsureAndroidAdvancedLoaded/AudioLoaded found", "function body not found")
    else:
        adv_clean = strip_cpp_comments(ensure_adv)
        audio_clean = strip_cpp_comments(ensure_audio)
        pos_fill = adv_clean.find("FillAudioMonitoringDevices(")
        pos_load = adv_clean.find("LoadAdvancedSettings(")
        in_audio = "FillAudioMonitoringDevices" in audio_clean
        check(
            pos_fill != -1 and pos_load != -1 and pos_fill < pos_load and not in_audio,
            "A3 FillAudioMonitoringDevices in EnsureAndroidAdvancedLoaded (before LoadAdvancedSettings), not Audio",
            f"pos_fill={pos_fill}, pos_load={pos_load}, in_audio={in_audio}",
        )

    # 4. SaveSettings() guards all 8 lazy Save*Settings() calls with their respective *PageLoaded / hotkeysLoaded flags
    save_settings = extract_function_body(cpp, r"void\s+OBSBasicSettings::SaveSettings\s*\(\s*\)")
    if save_settings is None:
        check(False, "A4 SaveSettings found", "function body not found")
    else:
        clean = strip_cpp_comments(save_settings)
        pairs = [
            ("SaveStream1Settings", "stream1Changed", "streamPageLoaded"),
            ("SaveOutputSettings", "outputsChanged", "outputPageLoaded"),
            ("SaveAudioSettings", "audioChanged", "audioPageLoaded"),
            ("SaveVideoSettings", "videoChanged", "videoPageLoaded"),
            ("SaveHotkeySettings", "hotkeysChanged", "hotkeysLoaded"),
            ("SaveA11ySettings", "a11yChanged", "a11yPageLoaded"),
            ("SaveAdvancedSettings", "advancedChanged", "advancedPageLoaded"),
            ("SaveAppearanceSettings", "appearanceChanged", "appearancePageLoaded"),
        ]
        missing_guards: list[str] = []
        for fn_name, changed_flag, loaded_flag in pairs:
            # Match either inline condition `if (xChanged ... && xLoaded)` before `SaveX()`
            # or a local bool assigned from `xChanged` & `xLoaded` used before `SaveX()`.
            inline_re = re.compile(
                rf"if\s*\([^;{{}}]*\b{changed_flag}\b[^;{{}}]*\b{loaded_flag}\b[^;{{}}]*\)\s*\{{[^}}]*\b{fn_name}\s*\(",
                re.DOTALL,
            )
            inline_rev_re = re.compile(
                rf"if\s*\([^;{{}}]*\b{loaded_flag}\b[^;{{}}]*\b{changed_flag}\b[^;{{}}]*\)\s*\{{[^}}]*\b{fn_name}\s*\(",
                re.DOTALL,
            )
            nested_re = re.compile(
                rf"if\s*\([^;{{}}]*\b{changed_flag}\b[^;{{}}]*\)\s*\{{[^{{}}]*if\s*\([^;{{}}]*\b{loaded_flag}\b[^;{{}}]*\)[^{{}}]*\b{fn_name}\s*\(",
                re.DOTALL,
            )
            local_var_re = re.compile(
                rf"(\w+)\s*=\s*[^;]*\b{loaded_flag}\b[^;]*;.*?\bif\s*\([^;{{}}]*\b\1\b[^;{{}}]*\)\s*\{{[^}}]*\b{fn_name}\s*\(",
                re.DOTALL,
            )
            if not (
                inline_re.search(clean)
                or inline_rev_re.search(clean)
                or nested_re.search(clean)
                or local_var_re.search(clean)
            ):
                missing_guards.append(f"{fn_name}({loaded_flag})")
        check(
            not missing_guards,
            "A4 SaveSettings guards all 8 lazy Save*Settings() calls with *PageLoaded/hotkeysLoaded",
            ", ".join(missing_guards),
        )

    # 5. ResetDownscales() blocks advOutRescale / advOutRecRescale / advOutFFRescale signals when !advOutputLoaded / !advFfmpegLoaded
    reset_downscales = extract_function_body(
        cpp, r"void\s+OBSBasicSettings::ResetDownscales\s*\([^)]*\)"
    )
    if reset_downscales is None:
        check(False, "A5 ResetDownscales found", "function body not found")
    else:
        clean = strip_cpp_comments(reset_downscales)
        has_adv_flag = "advOutputLoaded" in clean
        has_ff_flag = "advFfmpegLoaded" in clean
        has_rescale_block = all(
            (f"{w}->blockSignals" in clean or re.search(rf"QSignalBlocker\b[^\n;]*{w}", clean))
            for w in ("advOutRescale", "advOutRecRescale", "advOutFFRescale")
        )
        check(
            has_adv_flag and has_ff_flag and has_rescale_block,
            "A5 ResetDownscales blocks advOutRescale/advOutRecRescale/advOutFFRescale signals when unloaded",
            f"advOutputLoaded={has_adv_flag}, advFfmpegLoaded={has_ff_flag}, blockSignals={has_rescale_block}",
        )

    # 6. SpeakerLayoutChanged() guards simpleOutputABitrate with outputPageLoaded and advOutTrack1..6 with advOutputLoaded;
    #    SimpleStreamAudioEncoderChanged() / AdvAudioEncodersChanged() use SelectedSettingsSpeakerLayout
    speaker_changed = extract_function_body(
        cpp, r"void\s+OBSBasicSettings::SpeakerLayoutChanged\s*\([^)]*\)"
    )
    simple_audio_enc = extract_function_body(
        cpp, r"void\s+OBSBasicSettings::SimpleStreamAudioEncoderChanged\s*\(\s*\)"
    )
    adv_audio_enc = extract_function_body(
        cpp, r"void\s+OBSBasicSettings::AdvAudioEncodersChanged\s*\(\s*\)"
    )
    if speaker_changed is None or simple_audio_enc is None or adv_audio_enc is None:
        check(False, "A6 SpeakerLayoutChanged/AudioEncoderChanged found", "function body not found")
    else:
        sp_clean = strip_cpp_comments(speaker_changed)
        sa_clean = strip_cpp_comments(simple_audio_enc)
        aa_clean = strip_cpp_comments(adv_audio_enc)
        sp_ok = (
            "outputPageLoaded" in sp_clean
            and "advOutputLoaded" in sp_clean
            and "simpleOutputABitrate" in sp_clean
            and "advOutTrack1Bitrate" in sp_clean
            and "advOutTrack6Bitrate" in sp_clean
        )
        sa_ok = "SelectedSettingsSpeakerLayout" in sa_clean
        aa_ok = "SelectedSettingsSpeakerLayout" in aa_clean
        check(
            sp_ok and sa_ok and aa_ok,
            "A6 SpeakerLayoutChanged guards simple/adv bitrates and AudioEncoderChanged uses SelectedSettingsSpeakerLayout",
            f"speaker_ok={sp_ok}, simple_enc_ok={sa_ok}, adv_enc_ok={aa_ok}",
        )

    # 7. PrepareForAndroidReuse() calls ResetAndroidDirtyWidgetProperties() and deletes simpleVodTrack/vodTrackCheckbox/vodTrackContainer;
    #    on_buttonBox_clicked() also calls ResetAndroidDirtyWidgetProperties()
    prep_reuse = extract_function_body(cpp, r"void\s+OBSBasicSettings::PrepareForAndroidReuse\s*\(\s*\)")
    btn_box = extract_function_body(cpp, r"void\s+OBSBasicSettings::on_buttonBox_clicked\s*\([^)]*\)")
    if prep_reuse is None or btn_box is None:
        check(False, "A7 PrepareForAndroidReuse/on_buttonBox_clicked found", "function body not found")
    else:
        pr_clean = strip_cpp_comments(prep_reuse)
        bb_clean = strip_cpp_comments(btn_box)
        decl_ok = "ResetAndroidDirtyWidgetProperties" in hpp or "ResetAndroidDirtyWidgetProperties" in cpp
        pr_reset = "ResetAndroidDirtyWidgetProperties(" in pr_clean
        pr_vod = all(
            bool(re.search(rf"(?:delete\s+{w}\b|{w}->deleteLater\s*\()", pr_clean))
            for w in ("simpleVodTrack", "vodTrackCheckbox", "vodTrackContainer")
        )
        bb_reset = "ResetAndroidDirtyWidgetProperties(" in bb_clean
        check(
            decl_ok and pr_reset and pr_vod and bb_reset,
            "A7 PrepareForAndroidReuse & on_buttonBox_clicked reset dirty widget props and clean VOD widgets",
            f"decl={decl_ok}, pr_reset={pr_reset}, pr_vod={pr_vod}, bb_reset={bb_reset}",
        )

    # 8. EnsureAndroidAdvancedLoaded() initializes protocol from main->GetService() when !streamPageLoaded && protocol.isEmpty()
    if ensure_adv is None:
        check(False, "A8 EnsureAndroidAdvancedLoaded protocol init", "function body not found")
    else:
        adv_clean = strip_cpp_comments(ensure_adv)
        has_cond = bool(
            re.search(r"!\s*streamPageLoaded\s*&&\s*protocol\.isEmpty\s*\(\s*\)", adv_clean)
            or re.search(r"protocol\.isEmpty\s*\(\s*\)\s*&&\s*!\s*streamPageLoaded", adv_clean)
        )
        has_service = "main->GetService()" in adv_clean and "obs_service_get_protocol" in adv_clean
        check(
            has_cond and has_service,
            "A8 EnsureAndroidAdvancedLoaded initializes protocol from main->GetService() when !streamPageLoaded && protocol.isEmpty()",
            f"has_cond={has_cond}, has_service={has_service}",
        )

    # 9. EnsureAndroidOutputLoaded() does not duplicate UpdateAndroidHevcMain10Options() / SimpleRecordingQualityChanged()
    #    after LoadOutputSettings(), and LoadOutputSettings() calls UpdateMultitrackVideo()
    ensure_out = extract_function_body(cpp, r"void\s+OBSBasicSettings::EnsureAndroidOutputLoaded\s*\(\s*\)")
    load_out = extract_function_body(cpp, r"void\s+OBSBasicSettings::LoadOutputSettings\s*\(\s*\)")
    if ensure_out is None or load_out is None:
        check(False, "A9 EnsureAndroidOutputLoaded/LoadOutputSettings found", "function body not found")
    else:
        eo_clean = strip_cpp_comments(ensure_out)
        lo_clean = strip_cpp_comments(load_out)
        idx_load = eo_clean.find("LoadOutputSettings(")
        tail = eo_clean[idx_load:] if idx_load != -1 else ""
        no_dup_hevc = "UpdateAndroidHevcMain10Options(" not in tail
        no_dup_rec_qual = "SimpleRecordingQualityChanged(" not in tail
        calls_mtv = "UpdateMultitrackVideo(" in lo_clean
        check(
            idx_load != -1 and no_dup_hevc and no_dup_rec_qual and calls_mtv,
            "A9 EnsureAndroidOutputLoaded avoids duplicate post-LoadOutputSettings calls & LoadOutputSettings calls UpdateMultitrackVideo",
            f"idx_load={idx_load}, no_dup_hevc={no_dup_hevc}, no_dup_rec_qual={no_dup_rec_qual}, calls_mtv={calls_mtv}",
        )

    # 10. OBSBasicSettings_Stream.cpp (ResetEncoders) guards lastAdvVideoEnc/lastAdvAudioEnc with advOutputLoaded
    #     and lastVideoEnc/lastAudioEnc with outputPageLoaded
    reset_enc = extract_function_body(
        stream_cpp, r"void\s+OBSBasicSettings::ResetEncoders\s*\([^)]*\)"
    )
    if reset_enc is None:
        check(False, "A10 ResetEncoders found", "function body not found")
    else:
        re_clean = strip_cpp_comments(reset_enc)

        def fallback_guarded(var_name: str, flag_name: str) -> bool:
            # Match `if (... flag ... !var.isEmpty())` or `if (!var.isEmpty() ... flag ...)`
            # or an enclosing `if (flag)` / `#ifdef __ANDROID__` guard around the `if (!var.isEmpty())` block.
            pat_same = re.compile(
                rf"if\s*\([^;{{}}]*\b{flag_name}\b[^;{{}}]*!\s*{var_name}\.isEmpty\s*\(\s*\)",
                re.DOTALL,
            )
            pat_same_rev = re.compile(
                rf"if\s*\([^;{{}}]*!\s*{var_name}\.isEmpty\s*\(\s*\)[^;{{}}]*\b{flag_name}\b",
                re.DOTALL,
            )
            pat_inner = re.compile(
                rf"if\s*\(\s*!\s*{var_name}\.isEmpty\s*\(\s*\)\s*\)\s*\{{[^}}]*\b{flag_name}\b",
                re.DOTALL,
            )
            return bool(pat_same.search(re_clean) or pat_same_rev.search(re_clean) or pat_inner.search(re_clean))

        g_adv_v = fallback_guarded("lastAdvVideoEnc", "advOutputLoaded")
        g_adv_a = fallback_guarded("lastAdvAudioEnc", "advOutputLoaded")
        g_sim_v = fallback_guarded("lastVideoEnc", "outputPageLoaded")
        g_sim_a = fallback_guarded("lastAudioEnc", "outputPageLoaded")
        check(
            g_adv_v and g_adv_a and g_sim_v and g_sim_a,
            "A10 ResetEncoders guards adv fallback dirty-marking with advOutputLoaded & simple with outputPageLoaded",
            f"advV={g_adv_v}, advA={g_adv_a}, simV={g_sim_v}, simA={g_sim_a}",
        )

    if failures:
        print(f"Part A FAILED ({len(failures)}/10 contract checks failed)", file=sys.stderr)
        return 1
    print("PASS: Part A static source-contract checks (10/10)")
    return 0


# ---------------------------------------------------------------------------
# Part B: C++17 executable state-machine regression suite
# ---------------------------------------------------------------------------

TEST_CPP = r"""
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

static int g_failures = 0;

#define CHECK(cond, msg)                                                                       \
	do {                                                                                   \
		if (!(cond)) {                                                                 \
			std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
			g_failures++;                                                          \
		}                                                                              \
	} while (0)

namespace settings_lazy_model {

enum Pages {
	GENERAL = 0,
	APPEARANCE,
	STREAM,
	OUTPUT,
	AUDIO,
	VIDEO,
	HOTKEYS,
	ACCESSIBILITY,
	ADVANCED,
	NUM_PAGES
};

struct ConfigStore {
	std::map<std::pair<std::string, std::string>, std::string> strings;
	std::map<std::pair<std::string, std::string>, int> ints;
	std::map<std::pair<std::string, std::string>, bool> bools;

	void setString(const std::string &sec, const std::string &key, const std::string &val)
	{
		strings[{sec, key}] = val;
	}
	void setInt(const std::string &sec, const std::string &key, int val) { ints[{sec, key}] = val; }
	void setBool(const std::string &sec, const std::string &key, bool val) { bools[{sec, key}] = val; }

	std::string getString(const std::string &sec, const std::string &key, const std::string &def = "") const
	{
		auto it = strings.find({sec, key});
		return it != strings.end() ? it->second : def;
	}
	int getInt(const std::string &sec, const std::string &key, int def = 0) const
	{
		auto it = ints.find({sec, key});
		return it != ints.end() ? it->second : def;
	}
	bool getBool(const std::string &sec, const std::string &key, bool def = false) const
	{
		auto it = bools.find({sec, key});
		return it != bools.end() ? it->second : def;
	}
};

struct ServiceState {
	std::string type = "rtmp_common";
	std::string name = "Twitch";
	std::string protocol = "RTMP";
	bool multitrackAvailable = true;
	bool vodTrackAvailable = true;
};

struct WidgetBase {
	bool changed = false;
	bool signalsBlocked = false;
	bool enabled = true;
	bool visible = true;
	std::function<void()> onChange;

	virtual ~WidgetBase() = default;

	void emitChanged()
	{
		if (!signalsBlocked && onChange) {
			onChange();
		}
	}
};

struct CheckBox : WidgetBase {
	bool checked = false;

	void setChecked(bool v)
	{
		if (checked == v)
			return;
		checked = v;
		emitChanged();
	}
};

struct SpinBox : WidgetBase {
	int value = 0;

	void setValue(int v)
	{
		if (value == v)
			return;
		value = v;
		emitChanged();
	}
};

struct LineEdit : WidgetBase {
	std::string text;

	void setText(const std::string &t)
	{
		if (text == t)
			return;
		text = t;
		emitChanged();
	}
};

struct ComboBox : WidgetBase {
	std::vector<std::pair<std::string, std::string>> items;
	int currentIdx = -1;
	bool hasInvalidItem = false;

	void clear()
	{
		items.clear();
		hasInvalidItem = false;
		const bool changedIdx = (currentIdx != -1);
		currentIdx = -1;
		if (changedIdx)
			emitChanged();
	}

	void addItem(const std::string &text, const std::string &data = "")
	{
		const bool wasEmpty = items.empty();
		items.push_back({text, data.empty() ? text : data});
		if (wasEmpty) {
			currentIdx = 0;
			emitChanged();
		}
	}

	int findData(const std::string &data) const
	{
		for (size_t i = 0; i < items.size(); ++i) {
			if (items[i].second == data)
				return static_cast<int>(i);
		}
		return -1;
	}

	int findText(const std::string &text) const
	{
		for (size_t i = 0; i < items.size(); ++i) {
			if (items[i].first == text)
				return static_cast<int>(i);
		}
		return -1;
	}

	void setCurrentIndex(int idx)
	{
		if (idx < -1 || idx >= static_cast<int>(items.size()))
			idx = -1;
		if (currentIdx == idx)
			return;
		currentIdx = idx;
		emitChanged();
	}

	bool setByData(const std::string &data)
	{
		int idx = findData(data);
		if (idx == -1)
			return false;
		setCurrentIndex(idx);
		return true;
	}

	void setInvalidValue(const std::string &name, const std::string &data)
	{
		items.insert(items.begin(), {name + " (invalid)", data});
		hasInvalidItem = true;
		currentIdx = 0;
		emitChanged();
	}

	std::string currentText() const
	{
		if (currentIdx < 0 || currentIdx >= static_cast<int>(items.size()))
			return "";
		return items[static_cast<size_t>(currentIdx)].first;
	}

	std::string currentData() const
	{
		if (currentIdx < 0 || currentIdx >= static_cast<int>(items.size()))
			return "";
		return items[static_cast<size_t>(currentIdx)].second;
	}
};

struct StackedSubPages {
	std::vector<std::string> attached;
	int currentIndex = 0;

	int indexOf(const std::string &name) const
	{
		for (size_t i = 0; i < attached.size(); ++i) {
			if (attached[i] == name)
				return static_cast<int>(i);
		}
		return -1;
	}

	void insertAt(size_t idx, const std::string &name)
	{
		if (indexOf(name) != -1)
			return;
		if (idx >= attached.size())
			attached.push_back(name);
		else
			attached.insert(attached.begin() + static_cast<ptrdiff_t>(idx), name);
	}

	void remove(const std::string &name)
	{
		int idx = indexOf(name);
		if (idx != -1) {
			attached.erase(attached.begin() + idx);
			if (currentIndex >= static_cast<int>(attached.size()))
				currentIndex = attached.empty() ? 0 : static_cast<int>(attached.size()) - 1;
		}
	}
};

struct VodTrackContainer {
	int selectedTrack = 2; // 1-based track index (default track 2)
};

static bool IsSurround(const std::string &layout)
{
	return layout == "2.1" || layout == "4.0" || layout == "4.1" || layout == "5.1" || layout == "7.1";
}

// Faithful Android OBSBasicSettings lazy-loading state machine.
class MockAndroidSettings {
public:
	ConfigStore &cfg;
	ServiceState &service;

	// Page change flags
	bool generalChanged = false;
	bool appearanceChanged = false;
	bool stream1Changed = false;
	bool outputsChanged = false;
	bool audioChanged = false;
	bool videoChanged = false;
	bool hotkeysChanged = false;
	bool a11yChanged = false;
	bool advancedChanged = false;

	// Android lazy-load flags
	bool appearancePageLoaded = false;
	bool streamPageLoaded = false;
	bool outputPageLoaded = false;
	bool advOutputLoaded = false;
	bool advFfmpegLoaded = false;
	bool audioPageLoaded = false;
	bool audioMonitoringFilled = false;
	bool videoPageLoaded = false;
	bool hotkeysLoaded = false;
	bool a11yPageLoaded = false;
	bool advancedPageLoaded = false;

	bool loading = true;
	bool dialogOpen = true;
	int pageIndex = GENERAL;
	std::string protocol;

	// Detached QStackedWidget sub-pages
	StackedSubPages outputModePages; // 0: simpleOutputsPage, 1: advOutputsPage (detached)
	StackedSubPages advRecStack;     // 0: advOutRecStandardPage, 1: advOutRecFFmpegPage (detached)

	// Counters for verifying exact load/save behavior
	int saveGeneralCount = 0;
	int saveAppearanceCount = 0;
	int saveStreamCount = 0;
	int saveOutputCount = 0;
	int saveAudioCount = 0;
	int saveVideoCount = 0;
	int saveHotkeysCount = 0;
	int saveA11yCount = 0;
	int saveAdvancedCount = 0;

	int loadGeneralCount = 0;
	int loadStreamCount = 0;
	int loadOutputCount = 0;
	int loadAdvOutputCount = 0;
	int loadAdvFfmpegCount = 0;
	int loadAudioCount = 0;
	int loadVideoCount = 0;
	int loadAdvancedCount = 0;

	// Widgets across pages
	// General
	ComboBox language;
	CheckBox confirmOnExit;

	// Stream
	ComboBox serviceCombo;
	CheckBox enableMultitrackVideo;

	// Output (Simple)
	ComboBox outputMode; // 0=Simple, 1=Advanced
	SpinBox simpleOutputVBitrate;
	ComboBox simpleOutStrEncoder;
	ComboBox simpleOutStrAEncoder;
	ComboBox simpleOutputABitrate;

	// Output (Advanced)
	ComboBox advOutEncoder;
	ComboBox advOutAEncoder;
	ComboBox advOutRecAEncoder;
	ComboBox advOutRecType; // 0=Standard, 1=FFmpeg
	SpinBox advOutRecTracks;
	ComboBox advOutTrackBitrate[6];
	ComboBox advOutRescale;
	ComboBox advOutRecRescale;
	ComboBox advOutFFRescale;
	LineEdit advOutFFUrl;
	CheckBox advReplayBuf;
	SpinBox advRBSecMax;
	SpinBox advRBMegsMax;
	int advReplayBufEstimatedMB = 0;

	// Dynamic VOD track widgets
	std::unique_ptr<CheckBox> simpleVodTrack;
	std::unique_ptr<CheckBox> vodTrackCheckbox;
	std::unique_ptr<VodTrackContainer> vodTrackContainer;

	// Audio
	ComboBox channelSetup;
	ComboBox sampleRate;

	// Video
	LineEdit baseResolution;
	LineEdit outputResolution;

	// Advanced
	ComboBox monitoringDevice;
	CheckBox dynBitrate;
	bool advNetworkGroupEnabled = false;
	CheckBox streamDelayEnable;
	SpinBox streamDelaySec;
	int streamDelayEstimatedMB = 0;

	std::vector<WidgetBase *> allStaticWidgets;

	MockAndroidSettings(ConfigStore &c, ServiceState &s) : cfg(c), service(s)
	{
		outputModePages.attached = {"simpleOutputsPage"};
		advRecStack.attached = {"advOutRecStandardPage"};

		initStaticWidgetLists();
		hookAllWidgets();
		LoadGeneralSettings();
		ClearChanged();
		loading = false;
	}

	bool Changed() const
	{
		return generalChanged || appearanceChanged || stream1Changed || outputsChanged || audioChanged ||
		       videoChanged || hotkeysChanged || a11yChanged || advancedChanged;
	}

	void ClearChanged()
	{
		generalChanged = false;
		appearanceChanged = false;
		stream1Changed = false;
		outputsChanged = false;
		audioChanged = false;
		videoChanged = false;
		hotkeysChanged = false;
		a11yChanged = false;
		advancedChanged = false;
	}

	void ResetAndroidDirtyWidgetProperties()
	{
		for (WidgetBase *w : allStaticWidgets) {
			w->changed = false;
		}
		if (simpleVodTrack)
			simpleVodTrack->changed = false;
		if (vodTrackCheckbox)
			vodTrackCheckbox->changed = false;
	}

	std::string SelectedSettingsSpeakerLayout() const
	{
		if (audioPageLoaded && channelSetup.currentIdx >= 0) {
			return channelSetup.currentText();
		}
		return cfg.getString("Audio", "ChannelSetup", "Stereo");
	}

	void SelectTab(int row)
	{
		if (loading || row == pageIndex)
			return;
		EnsureAndroidPageLoaded(row);
		pageIndex = row;
	}

	void EnsureAndroidPageLoaded(int row)
	{
		switch (row) {
		case APPEARANCE:
			appearancePageLoaded = true;
			break;
		case STREAM:
			EnsureAndroidStreamLoaded();
			break;
		case OUTPUT:
			EnsureAndroidOutputLoaded();
			break;
		case AUDIO:
			EnsureAndroidAudioLoaded();
			break;
		case VIDEO:
			EnsureAndroidVideoLoaded();
			break;
		case HOTKEYS:
			hotkeysLoaded = true;
			break;
		case ACCESSIBILITY:
			a11yPageLoaded = true;
			break;
		case ADVANCED:
			EnsureAndroidAdvancedLoaded();
			break;
		default:
			break;
		}
	}

	void EnsureAndroidVideoLoaded()
	{
		if (videoPageLoaded)
			return;
		const bool prev = loading;
		loading = true;
		videoPageLoaded = true;
		LoadVideoSettings();
		loading = prev;
	}

	void EnsureAndroidStreamLoaded()
	{
		if (streamPageLoaded)
			return;
		const bool prev = loading;
		loading = true;
		EnsureAndroidVideoLoaded();
		loading = true;
		streamPageLoaded = true;
		LoadStream1Settings();
		loading = prev;
	}

	void EnsureAndroidOutputLoaded()
	{
		if (outputPageLoaded)
			return;
		const bool prev = loading;
		loading = true;
		EnsureAndroidStreamLoaded();
		loading = true;
		outputPageLoaded = true;
		LoadOutputSettings();
		loading = prev;
	}

	void EnsureAndroidAdvOutputLoaded()
	{
		if (advOutputLoaded)
			return;
		outputModePages.insertAt(1, "advOutputsPage");
		if (outputMode.currentIdx == 1)
			outputModePages.currentIndex = 1;

		const bool prev = loading;
		loading = true;
		advOutputLoaded = true;
		loadAdvOutputCount++;

		// Populate adv encoders & tracks
		advOutEncoder.clear();
		advOutEncoder.addItem("MediaCodec H.264", "android_mediacodec_h264");
		advOutEncoder.addItem("x264", "obs_x264");
		advOutEncoder.setByData(cfg.getString("AdvOut", "Encoder", "android_mediacodec_h264"));

		advOutAEncoder.clear();
		advOutAEncoder.addItem("AAC", "ffmpeg_aac");
		advOutAEncoder.addItem("Opus", "ffmpeg_opus");
		advOutAEncoder.setByData(cfg.getString("AdvOut", "AudioEncoder", "ffmpeg_aac"));

		advOutRecAEncoder.clear();
		advOutRecAEncoder.addItem("Use Stream Encoder", "none");
		advOutRecAEncoder.addItem("AAC", "ffmpeg_aac");
		advOutRecAEncoder.setByData(cfg.getString("AdvOut", "RecAudioEncoder", "none"));

		advOutRecType.clear();
		advOutRecType.addItem("Standard", "Standard");
		advOutRecType.addItem("Custom Output (FFmpeg)", "FFmpeg");
		advOutRecType.setByData(cfg.getString("AdvOut", "RecType", "Standard"));

		advOutRecTracks.setValue(cfg.getInt("AdvOut", "RecTracks", 1));

		AdvAudioEncodersChanged();
		for (int i = 0; i < 6; ++i) {
			std::string key = "Track" + std::to_string(i + 1) + "Bitrate";
			advOutTrackBitrate[i].setByData(cfg.getString("AdvOut", key, "160"));
		}

		// Fix 1 & 2: Unconditionally load ReplayBuf from config (never gated on !advancedPageLoaded).
		advReplayBuf.setChecked(cfg.getBool("AdvOut", "RecRB", false));
		advRBSecMax.setValue(cfg.getInt("AdvOut", "RecRBTime", 20));
		advRBMegsMax.setValue(cfg.getInt("AdvOut", "RecRBSize", 512));

		// Dynamic Twitch VOD track controls for Advanced mode
		UpdateVodTrackSetting();

		if (advOutRecType.currentIdx == 1) {
			EnsureAndroidAdvFfmpegLoaded();
		}

		loading = prev;
		UpdateMultitrackVideo();
		UpdateStreamDelayEstimate();
		AdvReplayBufferChanged();
	}

	void EnsureAndroidAdvFfmpegLoaded()
	{
		if (advFfmpegLoaded)
			return;
		advRecStack.insertAt(1, "advOutRecFFmpegPage");
		if (advOutRecType.currentIdx == 1)
			advRecStack.currentIndex = 1;

		const bool prev = loading;
		loading = true;
		advFfmpegLoaded = true;
		loadAdvFfmpegCount++;
		advOutFFUrl.setText(cfg.getString("AdvOut", "FFURL", ""));
		loading = prev;
	}

	void EnsureAndroidAudioLoaded()
	{
		if (audioPageLoaded)
			return;
		const bool prev = loading;
		loading = true;
		// Fix 3: Do NOT call FillAudioMonitoringDevices() here.
		audioPageLoaded = true;
		LoadAudioSettings();
		loading = prev;
	}

	void EnsureAndroidAdvancedLoaded()
	{
		if (advancedPageLoaded)
			return;
		const bool prev = loading;
		loading = true;
		// Fix 3: Populate monitoring devices BEFORE LoadAdvancedSettings().
		if (!audioMonitoringFilled) {
			audioMonitoringFilled = true;
			FillAudioMonitoringDevices();
		}
		// Fix 8: Initialize protocol from main->GetService() if Stream hasn't loaded yet.
		if (!streamPageLoaded && protocol.empty()) {
			protocol = service.protocol;
		}
		advancedPageLoaded = true;
		LoadAdvancedSettings();
		loading = true;
		UpdateAdvNetworkGroup();
		loading = prev;
	}

	void LoadGeneralSettings()
	{
		const bool prev = loading;
		loading = true;
		loadGeneralCount++;
		if (language.items.empty()) {
			language.addItem("English", "en-US");
			language.addItem("Chinese", "zh-CN");
		}
		language.setByData(cfg.getString("General", "Language", "en-US"));
		confirmOnExit.setChecked(cfg.getBool("General", "ConfirmOnExit", false));
		loading = prev;
	}

	void LoadStream1Settings()
	{
		const bool prev = loading;
		loading = true;
		loadStreamCount++;
		protocol = service.protocol;
		if (serviceCombo.items.empty()) {
			serviceCombo.addItem("Custom...", "Custom");
			serviceCombo.addItem("Twitch", "Twitch");
			serviceCombo.addItem("YouTube", "YouTube");
		}
		serviceCombo.setByData(service.name);
		enableMultitrackVideo.setChecked(cfg.getBool("Stream1", "EnableMultitrackVideo", false));
		UpdateVodTrackSetting();
		UpdateMultitrackVideo();
		loading = prev;
	}

	void LoadOutputSettings()
	{
		const bool prev = loading;
		loading = true;
		loadOutputCount++;

		ResetEncoders(false);

		if (outputMode.items.empty()) {
			outputMode.addItem("Simple", "Simple");
			outputMode.addItem("Advanced", "Advanced");
		}
		const int modeIdx = (cfg.getString("Output", "Mode", "Simple") == "Advanced") ? 1 : 0;
		outputMode.setCurrentIndex(modeIdx);

		// Simple output settings
		simpleOutputVBitrate.setValue(cfg.getInt("SimpleOutput", "VBitrate", 2500));
		simpleOutStrAEncoder.setByData(cfg.getString("SimpleOutput", "StreamAudioEncoder", "aac"));
		SimpleStreamAudioEncoderChanged();
		simpleOutputABitrate.setByData(cfg.getString("SimpleOutput", "ABitrate", "160"));
		UpdateVodTrackSetting();

		advOutputLoaded = false;
		advFfmpegLoaded = false;
		if (modeIdx == 1) {
			EnsureAndroidAdvOutputLoaded();
			loading = true;
		} else {
			outputModePages.remove("advOutputsPage");
			advRecStack.remove("advOutRecFFmpegPage");
		}

		loading = prev;
		// Fix 9: LoadOutputSettings() syncs MultitrackVideo disable state on first load.
		UpdateMultitrackVideo();
		UpdateStreamDelayEstimate();
		if (advOutputLoaded) {
			AdvReplayBufferChanged();
		}
	}

	void LoadAudioSettings()
	{
		const bool prev = loading;
		loading = true;
		loadAudioCount++;
		if (channelSetup.items.empty()) {
			channelSetup.addItem("Mono", "Mono");
			channelSetup.addItem("Stereo", "Stereo");
			channelSetup.addItem("5.1", "5.1");
		}
		channelSetup.setByData(cfg.getString("Audio", "ChannelSetup", "Stereo"));
		if (sampleRate.items.empty()) {
			sampleRate.addItem("44.1 kHz", "44100");
			sampleRate.addItem("48 kHz", "48000");
		}
		sampleRate.setByData(std::to_string(cfg.getInt("Audio", "SampleRate", 48000)));
		loading = prev;
	}

	void LoadVideoSettings()
	{
		const bool prev = loading;
		loading = true;
		loadVideoCount++;
		const int bcx = cfg.getInt("Video", "BaseCX", 1920);
		const int bcy = cfg.getInt("Video", "BaseCY", 1080);
		const int ocx = cfg.getInt("Video", "OutputCX", 1280);
		const int ocy = cfg.getInt("Video", "OutputCY", 720);
		baseResolution.setText(std::to_string(bcx) + "x" + std::to_string(bcy));
		outputResolution.setText(std::to_string(ocx) + "x" + std::to_string(ocy));
		ResetDownscales(bcx, bcy, true);
		loading = prev;
	}

	void LoadAdvancedSettings()
	{
		const bool prev = loading;
		loading = true;
		loadAdvancedCount++;

		const std::string monId = cfg.getString("Audio", "MonitoringDeviceId", "default");
		const std::string monName = cfg.getString("Audio", "MonitoringDeviceName", "Default");
		if (!monitoringDevice.setByData(monId)) {
			monitoringDevice.setInvalidValue(monName, monId);
		}

		dynBitrate.setChecked(cfg.getBool("Output", "DynamicBitrate", false));
		streamDelayEnable.setChecked(cfg.getBool("Output", "DelayEnable", false));
		streamDelaySec.setValue(cfg.getInt("Output", "DelaySec", 20));

		// Fix 1: On Android, LoadAdvancedSettings() NEVER overwrites advReplayBuf/advRBSecMax/advRBMegsMax!

		loading = prev;
		UpdateStreamDelayEstimate();
	}

	void LoadSettings(bool changedOnly)
	{
		if (!changedOnly || generalChanged) {
			LoadGeneralSettings();
		}
		if ((!changedOnly || stream1Changed) && streamPageLoaded) {
			LoadStream1Settings();
		}
		if ((!changedOnly || outputsChanged) && outputPageLoaded) {
			LoadOutputSettings();
		}
		if ((!changedOnly || audioChanged) && audioPageLoaded) {
			LoadAudioSettings();
		}
		if ((!changedOnly || videoChanged) && videoPageLoaded) {
			LoadVideoSettings();
		}
		if ((!changedOnly || advancedChanged) && advancedPageLoaded) {
			LoadAdvancedSettings();
		}
	}

	void FillAudioMonitoringDevices()
	{
		monitoringDevice.clear();
		monitoringDevice.addItem("Default", "default");
		monitoringDevice.addItem("Android Speaker", "android_speaker");
	}

	void UpdateAdvNetworkGroup()
	{
		advNetworkGroupEnabled = (protocol == "RTMP" || protocol == "RTMPS");
	}

	void UpdateMultitrackVideo()
	{
		const bool mtv = service.multitrackAvailable && enableMultitrackVideo.checked;
		simpleOutStrEncoder.enabled = !mtv;
		simpleOutputVBitrate.enabled = !mtv;
		advOutEncoder.enabled = !mtv;
	}

	void UpdateVodTrackSetting()
	{
		if (!service.vodTrackAvailable) {
			simpleVodTrack.reset();
			vodTrackCheckbox.reset();
			vodTrackContainer.reset();
			return;
		}
		if (outputPageLoaded && !simpleVodTrack) {
			simpleVodTrack = std::make_unique<CheckBox>();
			simpleVodTrack->checked = cfg.getBool("SimpleOutput", "VodTrackEnabled", false);
			simpleVodTrack->changed = false;
			simpleVodTrack->onChange = [this]() {
				if (!loading) {
					simpleVodTrack->changed = true;
					outputsChanged = true;
				}
			};
		}
		if (advOutputLoaded && !vodTrackCheckbox) {
			vodTrackCheckbox = std::make_unique<CheckBox>();
			vodTrackCheckbox->checked = cfg.getBool("AdvOut", "VodTrackEnabled", false);
			vodTrackCheckbox->changed = false;
			vodTrackCheckbox->onChange = [this]() {
				if (!loading) {
					vodTrackCheckbox->changed = true;
					outputsChanged = true;
				}
			};
			vodTrackContainer = std::make_unique<VodTrackContainer>();
			vodTrackContainer->selectedTrack = cfg.getInt("AdvOut", "VodTrackIndex", 2);
		}
	}

	void AdvReplayBufferChanged()
	{
		// Simplified deterministic memory estimate proportional to seconds & max MB.
		const int sec = advRBSecMax.value;
		const int maxMb = advRBMegsMax.value;
		const int est = std::min(maxMb, std::max(1, sec * 4));
		advReplayBufEstimatedMB = advReplayBuf.checked ? est : 0;
	}

	void UpdateStreamDelayEstimate()
	{
		const int delaySec = advancedPageLoaded ? streamDelaySec.value : cfg.getInt("Output", "DelaySec", 20);
		const int vBitrate = outputPageLoaded ? simpleOutputVBitrate.value : cfg.getInt("SimpleOutput", "VBitrate", 2500);
		// Estimate in MB: (kbps * sec) / 8000, clamped >= 1 if delaySec > 0.
		streamDelayEstimatedMB = (delaySec > 0) ? std::max(1, (vBitrate * delaySec) / 8000) : 0;
	}

	void PopulateBitrateCombo(ComboBox &combo, bool surround)
	{
		const std::string prev = combo.currentData();
		const bool wasBlocked = combo.signalsBlocked;
		combo.signalsBlocked = true;
		combo.clear();
		combo.addItem("128", "128");
		combo.addItem("160", "160");
		combo.addItem("320", "320");
		if (surround) {
			combo.addItem("512", "512");
			combo.addItem("1024", "1024");
		}
		if (!prev.empty() && combo.setByData(prev)) {
			// preserved
		} else {
			combo.setByData("160");
		}
		combo.signalsBlocked = wasBlocked;
	}

	void SimpleStreamAudioEncoderChanged()
	{
		const bool surround = IsSurround(SelectedSettingsSpeakerLayout());
		PopulateBitrateCombo(simpleOutputABitrate, surround);
	}

	void AdvAudioEncodersChanged()
	{
		const bool surround = IsSurround(SelectedSettingsSpeakerLayout());
		for (int i = 0; i < 6; ++i) {
			PopulateBitrateCombo(advOutTrackBitrate[i], surround);
		}
	}

	void SpeakerLayoutChanged()
	{
		const bool surround = IsSurround(channelSetup.currentText());
		// Fix 6: Guard simpleOutputABitrate with outputPageLoaded, advOutTrack1..6 with advOutputLoaded.
		if (outputPageLoaded) {
			PopulateBitrateCombo(simpleOutputABitrate, surround);
		}
		if (advOutputLoaded) {
			for (int i = 0; i < 6; ++i) {
				PopulateBitrateCombo(advOutTrackBitrate[i], surround);
			}
		}
	}

	void ResetDownscales(int cx, int cy, bool ignoreAllSignals = false)
	{
		// Fix 5: Block rescale signals when !advOutputLoaded / !advFfmpegLoaded.
		const bool blockAdv = ignoreAllSignals || !advOutputLoaded;
		const bool blockFf = ignoreAllSignals || !advFfmpegLoaded;
		const bool prevAdv1 = advOutRescale.signalsBlocked;
		const bool prevAdv2 = advOutRecRescale.signalsBlocked;
		const bool prevFf = advOutFFRescale.signalsBlocked;
		if (blockAdv) {
			advOutRescale.signalsBlocked = true;
			advOutRecRescale.signalsBlocked = true;
		}
		if (blockFf) {
			advOutFFRescale.signalsBlocked = true;
		}

		const std::string res = std::to_string(cx) + "x" + std::to_string(cy);
		advOutRescale.clear();
		advOutRescale.addItem(res, res);
		advOutRecRescale.clear();
		advOutRecRescale.addItem(res, res);
		advOutFFRescale.clear();
		advOutFFRescale.addItem(res, res);

		advOutRescale.signalsBlocked = prevAdv1;
		advOutRecRescale.signalsBlocked = prevAdv2;
		advOutFFRescale.signalsBlocked = prevFf;
	}

	void ResetEncoders(bool streamOnly)
	{
		const std::string lastAdvV = advOutEncoder.currentData();
		const std::string lastSimV = simpleOutStrEncoder.currentData();
		const std::string lastAdvA = advOutAEncoder.currentData();
		const std::string lastSimA = simpleOutStrAEncoder.currentData();

		simpleOutStrEncoder.signalsBlocked = true;
		simpleOutStrAEncoder.signalsBlocked = true;
		advOutEncoder.signalsBlocked = true;
		advOutAEncoder.signalsBlocked = true;

		simpleOutStrEncoder.clear();
		simpleOutStrEncoder.addItem("MediaCodec H.264", "android_mediacodec_h264");
		simpleOutStrEncoder.addItem("x264", "x264");

		simpleOutStrAEncoder.clear();
		simpleOutStrAEncoder.addItem("AAC", "aac");
		simpleOutStrAEncoder.addItem("Opus", "opus");

		advOutEncoder.clear();
		advOutEncoder.addItem("MediaCodec H.264", "android_mediacodec_h264");
		advOutEncoder.addItem("x264", "obs_x264");

		advOutAEncoder.clear();
		advOutAEncoder.addItem("AAC", "ffmpeg_aac");
		advOutAEncoder.addItem("Opus", "ffmpeg_opus");

		(void)streamOnly;

		// Fix 10: Guard fallback dirty-marking with advOutputLoaded / outputPageLoaded.
		if (advOutputLoaded && !lastAdvV.empty()) {
			if (advOutEncoder.findData(lastAdvV) == -1) {
				advOutEncoder.changed = true;
				outputsChanged = true;
			}
			advOutEncoder.setByData(lastAdvV);
		}
		if (advOutputLoaded && !lastAdvA.empty()) {
			if (advOutAEncoder.findData(lastAdvA) == -1) {
				advOutAEncoder.changed = true;
				outputsChanged = true;
			}
			advOutAEncoder.setByData(lastAdvA);
		}
		if (outputPageLoaded && !lastSimV.empty()) {
			if (simpleOutStrEncoder.findData(lastSimV) == -1) {
				simpleOutStrEncoder.changed = true;
				outputsChanged = true;
			}
			simpleOutStrEncoder.setByData(lastSimV);
		}
		if (outputPageLoaded && !lastSimA.empty()) {
			if (simpleOutStrAEncoder.findData(lastSimA) == -1) {
				simpleOutStrAEncoder.changed = true;
				outputsChanged = true;
			}
			simpleOutStrAEncoder.setByData(lastSimA);
		}

		simpleOutStrEncoder.signalsBlocked = false;
		simpleOutStrAEncoder.signalsBlocked = false;
		advOutEncoder.signalsBlocked = false;
		advOutAEncoder.signalsBlocked = false;
	}

	void SaveSettings()
	{
		if (generalChanged) {
			saveGeneralCount++;
			if (language.changed)
				cfg.setString("General", "Language", language.currentData());
			if (confirmOnExit.changed)
				cfg.setBool("General", "ConfirmOnExit", confirmOnExit.checked);
		}
		// Fix 4: Guard all 8 lazy Save*Settings() calls with their *PageLoaded / hotkeysLoaded flags.
		if (stream1Changed && streamPageLoaded) {
			saveStreamCount++;
			if (enableMultitrackVideo.changed)
				cfg.setBool("Stream1", "EnableMultitrackVideo", enableMultitrackVideo.checked);
		}
		if (outputsChanged && outputPageLoaded) {
			saveOutputCount++;
			if (outputMode.changed)
				cfg.setString("Output", "Mode", outputMode.currentData());
			if (simpleOutputVBitrate.changed)
				cfg.setInt("SimpleOutput", "VBitrate", simpleOutputVBitrate.value);
			if (simpleOutputABitrate.changed)
				cfg.setString("SimpleOutput", "ABitrate", simpleOutputABitrate.currentData());
			if (simpleVodTrack && simpleVodTrack->changed)
				cfg.setBool("SimpleOutput", "VodTrackEnabled", simpleVodTrack->checked);

			if (advOutputLoaded) {
				if (advOutRecTracks.changed)
					cfg.setInt("AdvOut", "RecTracks", advOutRecTracks.value);
				if (advReplayBuf.changed)
					cfg.setBool("AdvOut", "RecRB", advReplayBuf.checked);
				if (advRBSecMax.changed)
					cfg.setInt("AdvOut", "RecRBTime", advRBSecMax.value);
				if (advRBMegsMax.changed)
					cfg.setInt("AdvOut", "RecRBSize", advRBMegsMax.value);
				if (vodTrackCheckbox && vodTrackCheckbox->changed)
					cfg.setBool("AdvOut", "VodTrackEnabled", vodTrackCheckbox->checked);
				for (int i = 0; i < 6; ++i) {
					if (advOutTrackBitrate[i].changed) {
						cfg.setString("AdvOut", "Track" + std::to_string(i + 1) + "Bitrate",
							      advOutTrackBitrate[i].currentData());
					}
				}
				if (advFfmpegLoaded && advOutFFUrl.changed) {
					cfg.setString("AdvOut", "FFURL", advOutFFUrl.text);
				}
			}
		}
		if (audioChanged && audioPageLoaded) {
			saveAudioCount++;
			if (channelSetup.changed)
				cfg.setString("Audio", "ChannelSetup", channelSetup.currentData());
			if (sampleRate.changed)
				cfg.setInt("Audio", "SampleRate", std::stoi(sampleRate.currentData()));
		}
		if (videoChanged && videoPageLoaded) {
			saveVideoCount++;
			if (baseResolution.changed) {
				const size_t x = baseResolution.text.find('x');
				if (x != std::string::npos) {
					cfg.setInt("Video", "BaseCX", std::stoi(baseResolution.text.substr(0, x)));
					cfg.setInt("Video", "BaseCY", std::stoi(baseResolution.text.substr(x + 1)));
				}
			}
		}
		if (hotkeysChanged && hotkeysLoaded) {
			saveHotkeysCount++;
		}
		if (a11yChanged && a11yPageLoaded) {
			saveA11yCount++;
		}
		if (advancedChanged && advancedPageLoaded) {
			saveAdvancedCount++;
			if (dynBitrate.changed)
				cfg.setBool("Output", "DynamicBitrate", dynBitrate.checked);
			if (streamDelayEnable.changed)
				cfg.setBool("Output", "DelayEnable", streamDelayEnable.checked);
			if (streamDelaySec.changed)
				cfg.setInt("Output", "DelaySec", streamDelaySec.value);
		}
		if (appearanceChanged && appearancePageLoaded) {
			saveAppearanceCount++;
		}
	}

	void ClickApply()
	{
		SaveSettings();
		ClearChanged();
		// Fix 7: Reset per-widget changed flags after Apply.
		ResetAndroidDirtyWidgetProperties();
	}

	void ClickOK()
	{
		SaveSettings();
		ClearChanged();
		ResetAndroidDirtyWidgetProperties();
		dialogOpen = false;
	}

	void ClickCancel()
	{
		ClearChanged();
		ResetAndroidDirtyWidgetProperties();
		dialogOpen = false;
	}

	void QueryChangesDiscard()
	{
		LoadSettings(true);
		ClearChanged();
		ResetAndroidDirtyWidgetProperties();
	}

	void PrepareForAndroidReuse()
	{
		dialogOpen = true;
		loading = true;
		pageIndex = GENERAL;

		appearancePageLoaded = false;
		streamPageLoaded = false;
		outputPageLoaded = false;
		advOutputLoaded = false;
		advFfmpegLoaded = false;
		audioPageLoaded = false;
		videoPageLoaded = false;
		hotkeysLoaded = false;
		a11yPageLoaded = false;
		advancedPageLoaded = false;
		protocol.clear();

		// Detach sub-pages
		outputModePages.remove("advOutputsPage");
		outputModePages.currentIndex = 0;
		advRecStack.remove("advOutRecFFmpegPage");
		advRecStack.currentIndex = 0;

		// Fix 7: Delete dynamic VOD track widgets and reset all dirty widget properties.
		simpleVodTrack.reset();
		vodTrackCheckbox.reset();
		vodTrackContainer.reset();
		ResetAndroidDirtyWidgetProperties();

		LoadGeneralSettings();
		ClearChanged();
		loading = false;
	}

private:
	void initStaticWidgetLists()
	{
		allStaticWidgets = {
			&language,       &confirmOnExit,         &serviceCombo,       &enableMultitrackVideo,
			&outputMode,     &simpleOutputVBitrate,  &simpleOutStrEncoder, &simpleOutStrAEncoder,
			&simpleOutputABitrate, &advOutEncoder,   &advOutAEncoder,     &advOutRecAEncoder,
			&advOutRecType,  &advOutRecTracks,       &advOutRescale,      &advOutRecRescale,
			&advOutFFRescale, &advOutFFUrl,          &advReplayBuf,       &advRBSecMax,
			&advRBMegsMax,   &channelSetup,          &sampleRate,         &baseResolution,
			&outputResolution, &monitoringDevice,    &dynBitrate,         &streamDelayEnable,
			&streamDelaySec,
		};
		for (int i = 0; i < 6; ++i)
			allStaticWidgets.push_back(&advOutTrackBitrate[i]);
	}

	void hook(WidgetBase &w, bool &pageFlag, std::function<void()> extra = nullptr)
	{
		w.onChange = [this, &w, &pageFlag, extra]() {
			if (!loading) {
				w.changed = true;
				pageFlag = true;
			}
			if (extra)
				extra();
		};
	}

	void hookAllWidgets()
	{
		hook(language, generalChanged);
		hook(confirmOnExit, generalChanged);

		hook(serviceCombo, stream1Changed);
		hook(enableMultitrackVideo, stream1Changed, [this]() { UpdateMultitrackVideo(); });

		hook(outputMode, outputsChanged, [this]() {
			if (!loading && outputMode.currentIdx == 1 && outputPageLoaded) {
				EnsureAndroidAdvOutputLoaded();
			}
			if (outputMode.currentIdx >= 0 &&
			    outputMode.currentIdx < static_cast<int>(outputModePages.attached.size())) {
				outputModePages.currentIndex = outputMode.currentIdx;
			}
		});
		hook(simpleOutputVBitrate, outputsChanged, [this]() { UpdateStreamDelayEstimate(); });
		hook(simpleOutStrEncoder, outputsChanged);
		hook(simpleOutStrAEncoder, outputsChanged, [this]() {
			if (!loading)
				SimpleStreamAudioEncoderChanged();
		});
		hook(simpleOutputABitrate, outputsChanged);

		hook(advOutEncoder, outputsChanged);
		hook(advOutAEncoder, outputsChanged, [this]() {
			if (!loading)
				AdvAudioEncodersChanged();
		});
		hook(advOutRecAEncoder, outputsChanged, [this]() {
			if (!loading)
				AdvAudioEncodersChanged();
		});
		hook(advOutRecType, outputsChanged, [this]() {
			if (!loading && advOutRecType.currentIdx == 1 && advOutputLoaded) {
				EnsureAndroidAdvFfmpegLoaded();
			}
			if (advOutRecType.currentIdx >= 0 &&
			    advOutRecType.currentIdx < static_cast<int>(advRecStack.attached.size())) {
				advRecStack.currentIndex = advOutRecType.currentIdx;
			}
		});
		hook(advOutRecTracks, outputsChanged);
		for (int i = 0; i < 6; ++i)
			hook(advOutTrackBitrate[i], outputsChanged);
		hook(advOutRescale, outputsChanged);
		hook(advOutRecRescale, outputsChanged);
		hook(advOutFFRescale, outputsChanged);
		hook(advOutFFUrl, outputsChanged);
		hook(advReplayBuf, outputsChanged, [this]() { AdvReplayBufferChanged(); });
		hook(advRBSecMax, outputsChanged, [this]() { AdvReplayBufferChanged(); });
		hook(advRBMegsMax, outputsChanged, [this]() { AdvReplayBufferChanged(); });

		hook(channelSetup, audioChanged, [this]() {
			if (!loading)
				SpeakerLayoutChanged();
		});
		hook(sampleRate, audioChanged);

		hook(baseResolution, videoChanged, [this]() {
			if (!loading) {
				const size_t x = baseResolution.text.find('x');
				if (x != std::string::npos) {
					ResetDownscales(std::stoi(baseResolution.text.substr(0, x)),
							std::stoi(baseResolution.text.substr(x + 1)), false);
				}
			}
		});
		hook(outputResolution, videoChanged);

		hook(monitoringDevice, advancedChanged);
		hook(dynBitrate, advancedChanged);
		hook(streamDelayEnable, advancedChanged);
		hook(streamDelaySec, advancedChanged, [this]() { UpdateStreamDelayEstimate(); });
	}
};

static ConfigStore makeDefaultConfig()
{
	ConfigStore cfg;
	cfg.setString("General", "Language", "en-US");
	cfg.setBool("General", "ConfirmOnExit", false);
	cfg.setString("Output", "Mode", "Simple");
	cfg.setBool("Output", "DynamicBitrate", false);
	cfg.setBool("Output", "DelayEnable", true);
	cfg.setInt("Output", "DelaySec", 20);
	cfg.setInt("SimpleOutput", "VBitrate", 4000);
	cfg.setString("SimpleOutput", "ABitrate", "160");
	cfg.setString("SimpleOutput", "StreamAudioEncoder", "aac");
	cfg.setBool("SimpleOutput", "VodTrackEnabled", false);
	cfg.setString("AdvOut", "Encoder", "android_mediacodec_h264");
	cfg.setString("AdvOut", "AudioEncoder", "ffmpeg_aac");
	cfg.setString("AdvOut", "RecAudioEncoder", "none");
	cfg.setString("AdvOut", "RecType", "Standard");
	cfg.setInt("AdvOut", "RecTracks", 3);
	cfg.setBool("AdvOut", "RecRB", false);
	cfg.setInt("AdvOut", "RecRBTime", 20);
	cfg.setInt("AdvOut", "RecRBSize", 512);
	cfg.setBool("AdvOut", "VodTrackEnabled", false);
	cfg.setInt("AdvOut", "VodTrackIndex", 2);
	for (int i = 1; i <= 6; ++i)
		cfg.setString("AdvOut", "Track" + std::to_string(i) + "Bitrate", "160");
	cfg.setString("Audio", "ChannelSetup", "Stereo");
	cfg.setInt("Audio", "SampleRate", 48000);
	cfg.setString("Audio", "MonitoringDeviceId", "default");
	cfg.setString("Audio", "MonitoringDeviceName", "Default");
	cfg.setInt("Video", "BaseCX", 1920);
	cfg.setInt("Video", "BaseCY", 1080);
	cfg.setInt("Video", "OutputCX", 1280);
	cfg.setInt("Video", "OutputCY", 720);
	cfg.setBool("Stream1", "EnableMultitrackVideo", false);
	return cfg;
}

// 1. Exact reviewer repro: Output -> Adv -> edit ReplayBuf (enabled=true, sec=21) -> visit Advanced -> return Output
static void test01_ReplayBufPreservedAcrossAdvancedVisit()
{
	ConfigStore cfg = makeDefaultConfig();
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(OUTPUT);
	dlg.outputMode.setCurrentIndex(1); // Switch Simple -> Advanced
	CHECK(dlg.advOutputLoaded, "T1: advOutputLoaded after switching to Advanced");
	CHECK(!dlg.advReplayBuf.checked && dlg.advRBSecMax.value == 20, "T1: initial persisted ReplayBuf values");

	dlg.advReplayBuf.setChecked(true);
	dlg.advRBSecMax.setValue(21);
	const int estBefore = dlg.advReplayBufEstimatedMB;
	CHECK(estBefore == 84, "T1: memory estimate reflects 21s");

	dlg.SelectTab(ADVANCED);
	CHECK(dlg.advancedPageLoaded, "T1: Advanced page loaded");

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.advReplayBuf.checked, "T1: advReplayBuf stays enabled=true after visiting Advanced");
	CHECK(dlg.advRBSecMax.value == 21, "T1: advRBSecMax stays 21 after visiting Advanced");
	CHECK(dlg.advReplayBufEstimatedMB == estBefore, "T1: memory estimate remains consistent");
}

// 2. Reverse order: Advanced -> Output -> Adv loads persisted ReplayBuf once and leaves Advanced edits intact
static void test02_ReverseOrderAdvancedThenOutput()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setBool("AdvOut", "RecRB", true);
	cfg.setInt("AdvOut", "RecRBTime", 35);
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(ADVANCED);
	dlg.dynBitrate.setChecked(true);
	CHECK(dlg.advancedChanged && dlg.dynBitrate.changed, "T2: Advanced edit marked dirty");

	dlg.SelectTab(OUTPUT);
	dlg.outputMode.setCurrentIndex(1);
	CHECK(dlg.advOutputLoaded, "T2: advOutputLoaded after switching to Adv");
	CHECK(dlg.advReplayBuf.checked && dlg.advRBSecMax.value == 35,
	      "T2: persisted ReplayBuf loaded even when Advanced was visited first");
	CHECK(dlg.dynBitrate.checked && dlg.dynBitrate.changed && dlg.advancedChanged,
	      "T2: Advanced edits remain intact");
}

// 3. Cross-tab Output(Adv) edit ReplayBuf -> Apply -> visit Advanced -> Cancel -> Reopen
static void test03_ApplyThenVisitAdvancedCancelReopen()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setString("Output", "Mode", "Advanced");
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(OUTPUT);
	dlg.advReplayBuf.setChecked(true);
	dlg.advRBSecMax.setValue(21);
	dlg.ClickApply();

	CHECK(cfg.getBool("AdvOut", "RecRB") && cfg.getInt("AdvOut", "RecRBTime") == 21,
	      "T3: Apply persisted ReplayBuf=true, sec=21");
	CHECK(!dlg.Changed() && !dlg.advRBSecMax.changed && !dlg.advReplayBuf.changed,
	      "T3: Apply cleared page & widget dirty flags");

	dlg.SelectTab(ADVANCED);
	dlg.ClickCancel();
	dlg.PrepareForAndroidReuse();

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.advReplayBuf.checked && dlg.advRBSecMax.value == 21,
	      "T3: Reopen preserves applied ReplayBuf=true, sec=21");
	CHECK(!dlg.Changed() && !dlg.advRBSecMax.changed, "T3: Reopen has clean dirty flags");
}

// 4. Output(Adv) edit ReplayBuf (21->25) -> Cancel -> Reopen -> edit other Output field -> OK
static void test04_CancelledSessionNeverLeaksWidgetChangedProperty()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setString("Output", "Mode", "Advanced");
	cfg.setBool("AdvOut", "RecRB", true);
	cfg.setInt("AdvOut", "RecRBTime", 21);
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(OUTPUT);
	dlg.advRBSecMax.setValue(25);
	CHECK(dlg.advRBSecMax.changed && dlg.outputsChanged, "T4: edited ReplayBuf sec=25");

	dlg.ClickCancel();
	dlg.PrepareForAndroidReuse();
	CHECK(!dlg.advRBSecMax.changed, "T4: PrepareForAndroidReuse cleared stale changed property");

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.advRBSecMax.value == 21 && !dlg.advRBSecMax.changed, "T4: reverted to 21 cleanly");

	// Edit an unrelated Output field and click OK
	dlg.advOutRecTracks.setValue(5);
	dlg.ClickOK();

	CHECK(cfg.getInt("AdvOut", "RecTracks") == 5, "T4: unrelated Output edit saved");
	CHECK(cfg.getInt("AdvOut", "RecRBTime") == 21, "T4: cancelled 25 did NOT leak into config");
}

// 5. General edit -> OK without visiting Output/Stream/Audio/Video/Advanced preserves all persisted values
static void test05_GeneralEditPreservesUnloadedPages()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setString("Output", "Mode", "Advanced");
	cfg.setInt("AdvOut", "RecTracks", 7);
	cfg.setInt("Video", "BaseCX", 2560);
	cfg.setString("Audio", "ChannelSetup", "5.1");
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.confirmOnExit.setChecked(true);
	dlg.ClickOK();

	CHECK(cfg.getBool("General", "ConfirmOnExit"), "T5: General edit saved");
	CHECK(dlg.saveGeneralCount == 1, "T5: SaveGeneralSettings ran once");
	CHECK(dlg.saveStreamCount == 0 && dlg.saveOutputCount == 0 && dlg.saveAudioCount == 0 &&
		      dlg.saveVideoCount == 0 && dlg.saveAdvancedCount == 0 && dlg.saveHotkeysCount == 0 &&
		      dlg.saveA11yCount == 0 && dlg.saveAppearanceCount == 0,
	      "T5: zero unloaded Save*Settings() invoked");
	CHECK(cfg.getString("Output", "Mode") == "Advanced" && cfg.getInt("AdvOut", "RecTracks") == 7 &&
		      cfg.getInt("Video", "BaseCX") == 2560 && cfg.getString("Audio", "ChannelSetup") == "5.1",
	      "T5: all persisted values preserved");
}

// 6. Video edit BaseResolution -> OK without visiting Output does NOT mark outputsChanged or overwrite Mode/RecTracks
static void test06_VideoBaseResEditDoesNotCorruptUnloadedOutput()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setString("Output", "Mode", "Advanced");
	cfg.setInt("AdvOut", "RecTracks", 6);
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(VIDEO);
	dlg.baseResolution.setText("2560x1440");

	CHECK(dlg.videoChanged, "T6: videoChanged set");
	CHECK(!dlg.outputsChanged, "T6: outputsChanged NOT set when Output is unloaded");
	CHECK(!dlg.advOutRescale.changed && !dlg.advOutRecRescale.changed && !dlg.advOutFFRescale.changed,
	      "T6: unloaded rescale combos not marked changed");

	dlg.ClickOK();
	CHECK(cfg.getInt("Video", "BaseCX") == 2560 && cfg.getInt("Video", "BaseCY") == 1440,
	      "T6: BaseResolution saved");
	CHECK(dlg.saveOutputCount == 0, "T6: SaveOutputSettings not called");
	CHECK(cfg.getString("Output", "Mode") == "Advanced", "T6: Output/Mode preserved");
	CHECK(cfg.getInt("AdvOut", "RecTracks") == 6, "T6: AdvOut/RecTracks preserved");
}

// 7. Audio change Stereo<->5.1 before Output vs Output encoder change before Audio
static void test07_AudioSpeakerLayoutAndOutputBitrateSync()
{
	// Part 7A: Audio Stereo -> 5.1 before Output
	{
		ConfigStore cfg = makeDefaultConfig();
		cfg.setString("Audio", "ChannelSetup", "Stereo");
		ServiceState svc;
		MockAndroidSettings dlg(cfg, svc);

		dlg.SelectTab(AUDIO);
		dlg.channelSetup.setByData("5.1");
		CHECK(dlg.audioChanged && !dlg.outputsChanged,
		      "T7A: changing ChannelSetup before Output does not mark outputsChanged");
		CHECK(dlg.simpleOutputABitrate.items.empty() && dlg.advOutTrackBitrate[0].items.empty(),
		      "T7A: unloaded Output bitrate combos were NOT mutated");

		dlg.SelectTab(OUTPUT);
		CHECK(dlg.simpleOutputABitrate.findData("1024") != -1,
		      "T7A: subsequent Output load picks up live 5.1 surround bitrates");
		dlg.outputMode.setCurrentIndex(1);
		CHECK(dlg.advOutTrackBitrate[0].findData("1024") != -1,
		      "T7A: subsequent AdvOutput load picks up live 5.1 surround bitrates");
	}

	// Part 7B: Reverse — Output encoder change before Audio reads persisted ChannelSetup="5.1"
	{
		ConfigStore cfg = makeDefaultConfig();
		cfg.setString("Audio", "ChannelSetup", "5.1");
		ServiceState svc;
		MockAndroidSettings dlg(cfg, svc);

		dlg.SelectTab(OUTPUT);
		CHECK(!dlg.audioPageLoaded, "T7B: Audio page still unloaded");
		dlg.simpleOutStrAEncoder.setByData("opus");
		CHECK(dlg.simpleOutputABitrate.findData("1024") != -1,
		      "T7B: SimpleStreamAudioEncoderChanged reads persisted 5.1 layout");

		dlg.outputMode.setCurrentIndex(1);
		dlg.advOutAEncoder.setByData("ffmpeg_opus");
		CHECK(dlg.advOutTrackBitrate[0].findData("1024") != -1,
		      "T7B: AdvAudioEncodersChanged reads persisted 5.1 layout");
	}
}

// 8. Direct Advanced open before Stream & Audio
static void test08_DirectAdvancedOpenInitializesMonitoringProtocolAndDelay()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setInt("Output", "DelaySec", 30);
	cfg.setInt("SimpleOutput", "VBitrate", 4000);
	ServiceState svc;
	svc.protocol = "RTMP";
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(ADVANCED);
	CHECK(!dlg.streamPageLoaded && !dlg.audioPageLoaded && !dlg.outputPageLoaded,
	      "T8: Stream/Audio/Output remain unloaded");
	CHECK(dlg.audioMonitoringFilled, "T8: monitoring devices filled in EnsureAndroidAdvancedLoaded");
	CHECK(!dlg.monitoringDevice.hasInvalidItem && dlg.monitoringDevice.currentData() == "default",
	      "T8: monitoringDevice matched valid item (no invalid item)");
	CHECK(dlg.protocol == "RTMP" && dlg.advNetworkGroupEnabled,
	      "T8: protocol initialized from service and network group enabled for RTMP");
	CHECK(dlg.streamDelayEstimatedMB == 15, "T8: streamDelayInfo computed from persisted config (4000*30/8000=15)");
}

// 9. Stream toggle MultitrackVideo -> Output(Simple) syncs Simple Output disabled state on first load
static void test09_StreamMultitrackVideoSyncsOutputOnFirstLoad()
{
	ConfigStore cfg = makeDefaultConfig();
	ServiceState svc;
	svc.multitrackAvailable = true;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(STREAM);
	dlg.enableMultitrackVideo.setChecked(true);
	CHECK(!dlg.outputPageLoaded, "T9: Output not loaded yet");

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.outputPageLoaded, "T9: Output loaded");
	CHECK(!dlg.simpleOutStrEncoder.enabled && !dlg.simpleOutputVBitrate.enabled,
	      "T9: Simple Output controls disabled immediately on first load when MultitrackVideo is enabled");
}

// 10. Stream edit Twitch VOD track -> Cancel -> Reopen -> Output resets dynamic VOD track widget from persisted config
static void test10_VodTrackWidgetResetOnCancelAndReopen()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setBool("SimpleOutput", "VodTrackEnabled", false);
	ServiceState svc;
	svc.name = "Twitch";
	svc.vodTrackAvailable = true;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.simpleVodTrack != nullptr && !dlg.simpleVodTrack->checked,
	      "T10: initial simpleVodTrack created with persisted false");
	dlg.simpleVodTrack->setChecked(true);
	CHECK(dlg.simpleVodTrack->checked && dlg.simpleVodTrack->changed && dlg.outputsChanged,
	      "T10: simpleVodTrack edited to true");

	dlg.ClickCancel();
	dlg.PrepareForAndroidReuse();
	CHECK(dlg.simpleVodTrack == nullptr && dlg.vodTrackCheckbox == nullptr && dlg.vodTrackContainer == nullptr,
	      "T10: PrepareForAndroidReuse deleted dynamic VOD track widgets");

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.simpleVodTrack != nullptr && !dlg.simpleVodTrack->checked && !dlg.simpleVodTrack->changed,
	      "T10: Reopen recreated simpleVodTrack from persisted false with clean changed flag");
}

// 11. QueryChanges Discard (LoadSettings(true)) reloads ONLY loaded & changed pages without touching unloaded combos
static void test11_QueryChangesDiscardReloadsOnlyLoadedChangedPages()
{
	ConfigStore cfg = makeDefaultConfig();
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	// Load Video and Audio; edit General and Video; leave Audio unchanged; leave Output/Advanced unloaded.
	dlg.SelectTab(VIDEO);
	dlg.SelectTab(AUDIO);
	dlg.confirmOnExit.setChecked(true);
	dlg.baseResolution.setText("1280x720");

	const int prevGeneralLoads = dlg.loadGeneralCount;
	const int prevVideoLoads = dlg.loadVideoCount;
	const int prevAudioLoads = dlg.loadAudioCount;
	const int prevOutputLoads = dlg.loadOutputCount;
	const int prevAdvLoads = dlg.loadAdvancedCount;

	dlg.QueryChangesDiscard();

	CHECK(dlg.loadGeneralCount == prevGeneralLoads + 1, "T11: General (changed) reloaded");
	CHECK(dlg.loadVideoCount == prevVideoLoads + 1, "T11: Video (loaded & changed) reloaded");
	CHECK(dlg.loadAudioCount == prevAudioLoads, "T11: Audio (loaded & unchanged) NOT reloaded");
	CHECK(dlg.loadOutputCount == prevOutputLoads && !dlg.outputPageLoaded,
	      "T11: Output (unloaded) NOT reloaded or marked loaded");
	CHECK(dlg.loadAdvancedCount == prevAdvLoads && !dlg.advancedPageLoaded,
	      "T11: Advanced (unloaded) NOT reloaded or marked loaded");
	CHECK(!dlg.confirmOnExit.checked && dlg.baseResolution.text == "1920x1080",
	      "T11: discarded edits reverted to persisted config");
	CHECK(!dlg.Changed() && !dlg.confirmOnExit.changed && !dlg.baseResolution.changed,
	      "T11: dirty flags cleared after Discard");
}

// 12. Output(Simple) -> Adv -> FFmpeg -> Cancel -> Reopen cleanly resets detached sub-pages and flags across reuse
static void test12_DetachedSubPagesResetAcrossReuse()
{
	ConfigStore cfg = makeDefaultConfig();
	cfg.setString("Output", "Mode", "Simple");
	ServiceState svc;
	MockAndroidSettings dlg(cfg, svc);

	dlg.SelectTab(OUTPUT);
	CHECK(dlg.outputModePages.indexOf("advOutputsPage") == -1, "T12: advOutputsPage initially detached in Simple");

	dlg.outputMode.setCurrentIndex(1); // Simple -> Advanced
	CHECK(dlg.advOutputLoaded && dlg.outputModePages.indexOf("advOutputsPage") == 1,
	      "T12: advOutputsPage attached on switch to Advanced");
	CHECK(dlg.advRecStack.indexOf("advOutRecFFmpegPage") == -1,
	      "T12: advOutRecFFmpegPage initially detached in Standard");

	dlg.advOutRecType.setCurrentIndex(1); // Standard -> FFmpeg
	CHECK(dlg.advFfmpegLoaded && dlg.advRecStack.indexOf("advOutRecFFmpegPage") == 1,
	      "T12: advOutRecFFmpegPage attached on switch to FFmpeg");
	dlg.advOutFFUrl.setText("udp://127.0.0.1:9999");

	dlg.ClickCancel();
	dlg.PrepareForAndroidReuse();

	CHECK(!dlg.outputPageLoaded && !dlg.advOutputLoaded && !dlg.advFfmpegLoaded,
	      "T12: all output lazy flags reset on reuse");
	CHECK(dlg.outputModePages.indexOf("advOutputsPage") == -1,
	      "T12: advOutputsPage detached on reuse");
	CHECK(dlg.advRecStack.indexOf("advOutRecFFmpegPage") == -1,
	      "T12: advOutRecFFmpegPage detached on reuse");
	CHECK(!dlg.advOutFFUrl.changed, "T12: FFmpeg widget dirty flag cleared on reuse");

	// Reopen in Simple mode: neither Adv nor FFmpeg should load until switched
	dlg.SelectTab(OUTPUT);
	CHECK(dlg.outputPageLoaded && !dlg.advOutputLoaded && !dlg.advFfmpegLoaded,
	      "T12: Reopen in Simple keeps Adv & FFmpeg unloaded");
	dlg.outputMode.setCurrentIndex(1);
	dlg.advOutRecType.setCurrentIndex(1);
	CHECK(dlg.advOutFFUrl.text.empty() && !dlg.advOutFFUrl.changed,
	      "T12: Re-attached FFmpeg page loaded cleanly from persisted config without stale URL");
}

} // namespace settings_lazy_model

int main()
{
	using namespace settings_lazy_model;

	test01_ReplayBufPreservedAcrossAdvancedVisit();
	test02_ReverseOrderAdvancedThenOutput();
	test03_ApplyThenVisitAdvancedCancelReopen();
	test04_CancelledSessionNeverLeaksWidgetChangedProperty();
	test05_GeneralEditPreservesUnloadedPages();
	test06_VideoBaseResEditDoesNotCorruptUnloadedOutput();
	test07_AudioSpeakerLayoutAndOutputBitrateSync();
	test08_DirectAdvancedOpenInitializesMonitoringProtocolAndDelay();
	test09_StreamMultitrackVideoSyncsOutputOnFirstLoad();
	test10_VodTrackWidgetResetOnCancelAndReopen();
	test11_QueryChangesDiscardReloadsOnlyLoadedChangedPages();
	test12_DetachedSubPagesResetAcrossReuse();

	if (g_failures != 0) {
		std::fprintf(stderr, "Part B FAILED (%d assertion failure(s))\n", g_failures);
		return 1;
	}
	std::printf("PASS: Part B Android OBSBasicSettings lazy-loading state-machine suite (12/12 tests)\n");
	return 0;
}
"""


def run_cpp_suite() -> int:
    print("Part B: C++17 state-machine regression suite")
    compiler = find_compiler()
    if not compiler:
        print("ERROR: no C++17 host compiler (clang++/g++) found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="obs-settings-lazy-test-") as tmpdir:
        tmp = Path(tmpdir)
        src = tmp / "test_android_settings_lazy.cpp"
        exe = tmp / ("test_android_settings_lazy.exe" if os.name == "nt" else "test_android_settings_lazy")
        src.write_text(TEST_CPP, encoding="utf-8")

        cmd = [
            compiler,
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            str(src),
            "-o",
            str(exe),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print("Compile failed:", " ".join(cmd), file=sys.stderr)
            if res.stdout:
                print(res.stdout, file=sys.stderr)
            if res.stderr:
                print(res.stderr, file=sys.stderr)
            return res.returncode

        run_res = subprocess.run([str(exe)], capture_output=True, text=True)
        if run_res.stdout:
            print(run_res.stdout, end="")
        if run_res.stderr:
            print(run_res.stderr, end="", file=sys.stderr)
        return run_res.returncode


def main() -> int:
    parser = argparse.ArgumentParser(description="Android OBSBasicSettings lazy-loading regression tests")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--static-only", action="store_true", help="Run only Part A static source-contract checks")
    group.add_argument("--cpp-only", action="store_true", help="Run only Part B C++17 state-machine suite")
    args = parser.parse_args()

    rc = 0
    if not args.cpp_only:
        if run_static_checks() != 0:
            rc = 1
    if not args.static_only:
        if run_cpp_suite() != 0:
            rc = 1
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
