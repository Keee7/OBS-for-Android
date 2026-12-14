#!/usr/bin/env python3
"""Verify Android touch-handling regression contracts in source (and optional APK DEX)."""
import argparse
from pathlib import Path
import re
import sys
from zipfile import ZipFile

REPO_ROOT = Path(__file__).resolve().parent.parent
FRONTEND = REPO_ROOT / "obs-studio" / "frontend"


def read_text(rel: str) -> str:
    return (FRONTEND / rel).read_text(encoding="utf-8")


def fail(errors: list[str], msg: str) -> None:
    errors.append(msg)


def check_source_contracts(errors: list[str]) -> None:
    # 1. Raw touch JNI must have a single C++ wrapper in OBSAndroidDisplay.cpp using View-scoped signatures.
    raw_callers = []
    for path in FRONTEND.rglob("*.cpp"):
        txt = path.read_text(encoding="utf-8", errors="ignore")
        if "getLastRawX" in txt or "getLastRawY" in txt or "attachRawTouchTracker" in txt:
            raw_callers.append(path.relative_to(FRONTEND).as_posix())
            if re.search(r'"getLastRaw[XY]"\s*\)', txt):
                fail(errors, f"{path.relative_to(FRONTEND)}: stale 0-arg ObsDisplayHost.getLastRawX/Y JNI call")
    if raw_callers != ["widgets/OBSAndroidDisplay.cpp"]:
        fail(errors, f"expected raw touch JNI callers == ['widgets/OBSAndroidDisplay.cpp'], got {raw_callers}")

    display_host_java = read_text("cmake/android/java/com/obsproject/studio/ObsDisplayHost.java")
    for sig in ("getLastRawX(final View view)", "getLastRawY(final View view)", "WeakHashMap<View, float[]>"):
        if sig not in display_host_java:
            fail(errors, f"ObsDisplayHost.java missing per-View raw touch isolation: {sig}")

    # 2. AndroidTouchScrollGuard must intercept TouchCancel releases even when source == MouseEventNotSynthesized.
    input_cpp = read_text("utility/OBSAndroidInput.cpp")
    if "case QEvent::TouchCancel:" not in input_cpp or "handleTouchCancel(app)" not in input_cpp:
        fail(errors, "OBSAndroidInput.cpp missing TouchCancel handling")
    release_block = re.search(r"bool handleRelease\b.*?\n\t\}", input_cpp, re.S)
    if not release_block:
        fail(errors, "OBSAndroidInput.cpp missing handleRelease()")
    else:
        body = release_block.group(0)
        if "if (suppressNextRelease && me->button() == Qt::LeftButton)" not in body:
            fail(errors, "OBSAndroidInput.cpp handleRelease() must not filter suppressNextRelease by me->source()")

    # 3. OBSProjector must defer both windowed and fullscreen Android Multiview taps to release and clear on cancel.
    proj_cpp = read_text("widgets/OBSProjector.cpp")
    for required in (
        "ClearAndroidTouchState()",
        "androidMultiviewTapPending = true;",
        "event->source() != Qt::MouseEventNotSynthesized",
        "rect().contains(event->position().toPoint())",
        "evType == QEvent::TouchCancel",
    ):
        if required not in proj_cpp:
            fail(errors, f"OBSProjector.cpp missing fullscreen/windowed touch-cancel guard: {required}")

    # 4. OBSBasicPreview must finalize group resize deferral and deduplicate undo via CommitTransformUndo.
    preview_cpp = read_text("widgets/OBSBasicPreview.cpp")
    for required in (
        "void OBSBasicPreview::FinishAndroidPointerEdit()",
        "obs_sceneitem_defer_group_resize_end(stretchGroup)",
        "void OBSBasicPreview::CommitTransformUndo()",
        "mapFromGlobal(pinch->centerPoint())",
    ):
        if required not in preview_cpp:
            fail(errors, f"OBSBasicPreview.cpp missing preview touch/pinch contract: {required}")
    if preview_cpp.count("CommitTransformUndo();") < 2:
        fail(errors, "OBSBasicPreview.cpp should reuse CommitTransformUndo() in both release and interrupt paths")

    # 5. OBSBasicInteraction must avoid Enter/Leave QMouseEvent cast UB, use floor/exclusive upper bound, and track pointer IDs.
    inter_cpp = read_text("dialogs/OBSBasicInteraction.cpp")
    if re.search(r"case QEvent::Leave:\s*return this->HandleMouseMoveEvent\(static_cast<QMouseEvent \*>", inter_cpp):
        fail(errors, "OBSBasicInteraction.cpp still casts Enter/Leave to QMouseEvent*")
    for required in (
        "std::floor(",
        "relX >= int(sourceCX)",
        "relY >= int(sourceCY)",
        "pinchId0",
        "pinchId1",
        "CancelActiveAndroidTouch()",
    ):
        if required not in inter_cpp:
            fail(errors, f"OBSBasicInteraction.cpp missing interaction touch contract: {required}")


def check_apk_dex(apk_path: Path, errors: list[str]) -> None:
    with ZipFile(apk_path) as apk:
        dex = [apk.read(n) for n in apk.namelist() if re.fullmatch(r"classes\d*\.dex", n)]
        for marker in (b"safeMimePairCount", b"rawTouchByView"):
            if not any(marker in blob for blob in dex):
                fail(errors, f"{apk_path.name}: missing DEX marker {marker.decode()}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apk", type=Path, help="Optional APK to verify packaged DEX touch fixes")
    args = parser.parse_args()

    errors: list[str] = []
    check_source_contracts(errors)
    if args.apk:
        check_apk_dex(args.apk, errors)

    if errors:
        for err in errors:
            print("FAIL:", err, file=sys.stderr)
        return 1
    print("PASS: Android touch safety and JNI contracts verified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
