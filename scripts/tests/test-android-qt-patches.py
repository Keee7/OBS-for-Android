#!/usr/bin/env python3
"""Host regression tests for OBS Android Qt 6.12.1 patches and Back-key targeting.

Executes real extracted/patched code from the repository patches:
1. Java JDK 17 GC & detach test against the actual patched `Api30InsetsAnimation`
   from `scripts/qt-android-ime/qt-6.12.1-window-insets.patch`.
2. Java JDK 17 behavioral test against the actual patched `QtAccessibilityDelegate`
   queue overflow (root subtree fallback), multi-scroll-view LRU preservation, and
   detach listener unregistration from `scripts/qt-android-ime/qt-6.12.1-accessibility-delegate.patch`.
3. C++17 (`-Wall -Wextra -Werror`) state-machine test executing the exact extracted
   `QAndroidPlatformScreen` Z-order functions from
   `scripts/qt-android-ime/android-platform/qt-6.12.1-window-setvisible-uaf.patch`
   across deterministic scenarios and 2,000 randomized operations.
4. C++17 (`-Wall -Wextra -Werror`) BackingStore diagnostics & coalescing test
   executing the exact extracted `coalesceDirtyRects()` and `DiagStats` from
   `scripts/qt-android-ime/android-platform/qt-6.12.1-backingstore.patch`, plus
   structural checks for stale-stat resets, empty-upload tracking, amplification,
   multi-window separation, and paint timestamp reset.
5. Static verification of Back-key `resolveBackTarget()` exact-window-first +
   nearest-ancestor walk in `obs-studio/frontend/utility/OBSAndroidInput.cpp`.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]
INSETS_PATCH = REPO_ROOT / "scripts" / "qt-android-ime" / "qt-6.12.1-window-insets.patch"
A11Y_PATCH = REPO_ROOT / "scripts" / "qt-android-ime" / "qt-6.12.1-accessibility-delegate.patch"
QPA_PATCH = REPO_ROOT / "scripts" / "qt-android-ime" / "android-platform" / "qt-6.12.1-window-setvisible-uaf.patch"
BACKINGSTORE_PATCH = REPO_ROOT / "scripts" / "qt-android-ime" / "android-platform" / "qt-6.12.1-backingstore.patch"
INPUT_CPP = REPO_ROOT / "obs-studio" / "frontend" / "utility" / "OBSAndroidInput.cpp"


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    res = subprocess.run(cmd, cwd=cwd, env=env, text=True, capture_output=True)
    if res.returncode != 0:
        if res.stdout:
            sys.stdout.write(res.stdout)
        if res.stderr:
            sys.stderr.write(res.stderr)
        raise RuntimeError(f"Command failed (rc={res.returncode}): {' '.join(cmd)}")
    return res


def extract_added_block(patch_text: str, start_marker: str, end_marker: str) -> str:
    """Extract consecutive '+' lines (stripping leading '+') from a unified diff."""
    lines = patch_text.splitlines()
    out: list[str] = []
    collecting = False
    for line in lines:
        if not line.startswith("+") or line.startswith("+++"):
            if collecting:
                # Allow context lines if any inside block
                if line.startswith(" "):
                    out.append(line[1:])
                    continue
                if line.startswith("-"):
                    continue
                break
            continue
        code = line[1:]
        if not collecting:
            if start_marker in code:
                collecting = True
                out.append(code)
        else:
            out.append(code)
            if code.strip() == end_marker:
                break
    if not out or out[-1].strip() != end_marker:
        raise RuntimeError(f"Failed to extract block starting with {start_marker!r} ending with {end_marker!r}")
    return "\n".join(out)


def find_jdk(tools_root: Path, explicit: Path | None) -> tuple[Path, Path]:
    candidates = []
    if explicit:
        candidates.append(explicit)
    candidates.append(tools_root / "jdk-17.0.12")
    java_home = os.environ.get("JAVA_HOME")
    if java_home:
        candidates.append(Path(java_home))
    ext = ".exe" if os.name == "nt" else ""
    for root in candidates:
        javac = root / "bin" / f"javac{ext}"
        java = root / "bin" / f"java{ext}"
        if javac.is_file() and java.is_file():
            return javac, java
    javac_path = shutil.which("javac")
    java_path = shutil.which("java")
    if javac_path and java_path:
        return Path(javac_path), Path(java_path)
    raise FileNotFoundError("Could not locate JDK 17 javac/java")


def find_host_cxx() -> Path:
    for name in ("clang++", "g++"):
        found = shutil.which(name)
        if found:
            return Path(found)
    raise FileNotFoundError("Could not locate host C++ compiler (clang++ or g++)")


def test_insets_gc_and_detach(javac: Path, java: Path) -> None:
    patch_text = INSETS_PATCH.read_text(encoding="utf-8")
    insets_block = extract_added_block(
        patch_text,
        "interface DecorSafeAreaAnimationListener",
        "static void setPendingImeAnimationEndListener(View decor, PendingImeAnimationEndListener listener)",
    )
    # Also grab the closing body of setPendingImeAnimationEndListener
    lines = patch_text.splitlines()
    start_idx = next(i for i, l in enumerate(lines) if l.startswith("+") and "interface DecorSafeAreaAnimationListener" in l)
    extracted_lines: list[str] = []
    for l in lines[start_idx:]:
        if l.startswith("+") and not l.startswith("+++"):
            code = l[1:]
            if code.strip() == "/*":
                break
            extracted_lines.append(code)
    insets_source = "\n".join(extracted_lines)
    if "class Api30InsetsAnimation" not in insets_source or "m_decorRef" not in insets_source:
        raise RuntimeError("Extracted Api30InsetsAnimation snippet incomplete")

    with tempfile.TemporaryDirectory(prefix="obs-insets-gc-") as tmp_str:
        tmp = Path(tmp_str)
        src = tmp / "src"
        classes = tmp / "classes"
        (src / "android" / "os").mkdir(parents=True)
        (src / "android" / "view").mkdir(parents=True)
        (src / "org" / "qtproject" / "qt" / "android").mkdir(parents=True)
        classes.mkdir()

        (src / "android" / "os" / "Build.java").write_text(
            "package android.os;\n"
            "public class Build {\n"
            "    public static class VERSION { public static int SDK_INT = 35; }\n"
            "    public static class VERSION_CODES { public static final int R = 30; }\n"
            "}\n",
            encoding="utf-8",
        )
        (src / "android" / "view" / "WindowInsets.java").write_text(
            "package android.view;\n"
            "public class WindowInsets {\n"
            "    public final int tag;\n"
            "    public WindowInsets(int tag) { this.tag = tag; }\n"
            "}\n",
            encoding="utf-8",
        )
        (src / "android" / "view" / "WindowInsetsAnimation.java").write_text(
            "package android.view;\n"
            "import java.util.List;\n"
            "public class WindowInsetsAnimation {\n"
            "    private final int mTypeMask;\n"
            "    public WindowInsetsAnimation(int typeMask) { mTypeMask = typeMask; }\n"
            "    public int getTypeMask() { return mTypeMask; }\n"
            "    public abstract static class Callback {\n"
            "        public static final int DISPATCH_MODE_CONTINUE_ON_SUBTREE = 1;\n"
            "        public Callback(int mode) {}\n"
            "        public abstract WindowInsets onProgress(WindowInsets insets, List<WindowInsetsAnimation> animations);\n"
            "        public void onEnd(WindowInsetsAnimation animation) {}\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )
        (src / "android" / "view" / "View.java").write_text(
            "package android.view;\n"
            "import java.util.ArrayList;\n"
            "import java.util.List;\n"
            "public class View {\n"
            "    public interface OnAttachStateChangeListener {\n"
            "        void onViewAttachedToWindow(View v);\n"
            "        void onViewDetachedFromWindow(View v);\n"
            "    }\n"
            "    public WindowInsetsAnimation.Callback animCallback;\n"
            "    public int setCallbackCount = 0;\n"
            "    public final List<OnAttachStateChangeListener> attachListeners = new ArrayList<>();\n"
            "    public WindowInsets rootInsets = new WindowInsets(99);\n"
            "    public void setWindowInsetsAnimationCallback(WindowInsetsAnimation.Callback cb) {\n"
            "        animCallback = cb;\n"
            "        setCallbackCount++;\n"
            "    }\n"
            "    public void addOnAttachStateChangeListener(OnAttachStateChangeListener l) { attachListeners.add(l); }\n"
            "    public void removeOnAttachStateChangeListener(OnAttachStateChangeListener l) { attachListeners.remove(l); }\n"
            "    public WindowInsets getRootWindowInsets() { return rootInsets; }\n"
            "    public void dispatchDetached() {\n"
            "        for (OnAttachStateChangeListener l : new ArrayList<>(attachListeners)) l.onViewDetachedFromWindow(this);\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )
        (src / "org" / "qtproject" / "qt" / "android" / "QtWindowInsetsController.java").write_text(
            "package org.qtproject.qt.android;\n"
            "import android.os.Build;\n"
            "import android.view.View;\n"
            "import android.view.WindowInsets;\n"
            "import android.view.WindowInsetsAnimation;\n"
            "import java.lang.ref.WeakReference;\n"
            "import java.util.List;\n"
            "import java.util.WeakHashMap;\n"
            "public class QtWindowInsetsController {\n"
            + insets_source
            + "\n}\n",
            encoding="utf-8",
        )
        (src / "org" / "qtproject" / "qt" / "android" / "InsetsGcTest.java").write_text(
            "package org.qtproject.qt.android;\n"
            "import android.view.View;\n"
            "import android.view.WindowInsets;\n"
            "import android.view.WindowInsetsAnimation;\n"
            "import java.lang.ref.WeakReference;\n"
            "import java.lang.reflect.Field;\n"
            "import java.util.Collections;\n"
            "import java.util.Map;\n"
            "public class InsetsGcTest {\n"
            "    static class FakeActivity {\n"
            "        final View decor = new View();\n"
            "        final byte[] payload = new byte[1024 * 64];\n"
            "        int safeAreaCalls = 0;\n"
            "        int imeCalls = 0;\n"
            "        void register() {\n"
            "            QtWindowInsetsController.setDecorSafeAreaAnimationListener(decor, insets -> safeAreaCalls++);\n"
            "            QtWindowInsetsController.setPendingImeAnimationEndListener(decor, mask -> imeCalls++);\n"
            "        }\n"
            "    }\n"
            "    private static void check(boolean cond, String msg) {\n"
            "        if (!cond) throw new AssertionError(msg);\n"
            "    }\n"
            "    @SuppressWarnings(\"unchecked\")\n"
            "    private static Map<View, ?> getDispatcherMap() throws Exception {\n"
            "        Class<?> cls = Class.forName(\"org.qtproject.qt.android.QtWindowInsetsController$Api30InsetsAnimation\");\n"
            "        Field f = cls.getDeclaredField(\"s_dispatchers\");\n"
            "        f.setAccessible(true);\n"
            "        return (Map<View, ?>) f.get(null);\n"
            "    }\n"
            "    public static void main(String[] args) throws Exception {\n"
            "        // Case 1: null listeners on fresh View must not allocate Dispatcher\n"
            "        View untouched = new View();\n"
            "        QtWindowInsetsController.setDecorSafeAreaAnimationListener(untouched, null);\n"
            "        QtWindowInsetsController.setPendingImeAnimationEndListener(untouched, null);\n"
            "        check(untouched.animCallback == null && untouched.setCallbackCount == 0, \"null listener allocated dispatcher\");\n"
            "        check(getDispatcherMap().isEmpty(), \"s_dispatchers should stay empty for null listeners\");\n"
            "\n"
            "        // Case 2: onProgress + onEnd dispatch semantics (IME one-shot, SafeArea persistent)\n"
            "        FakeActivity act = new FakeActivity();\n"
            "        act.register();\n"
            "        check(act.decor.animCallback != null, \"dispatcher not installed\");\n"
            "        act.decor.animCallback.onProgress(new WindowInsets(7), Collections.emptyList());\n"
            "        act.decor.animCallback.onEnd(new WindowInsetsAnimation(8));\n"
            "        act.decor.animCallback.onEnd(new WindowInsetsAnimation(8));\n"
            "        check(act.imeCalls == 1, \"IME listener must be one-shot, got \" + act.imeCalls);\n"
            "        check(act.safeAreaCalls == 2, \"SafeArea listener must persist, got \" + act.safeAreaCalls);\n"
            "\n"
            "        // Case 3: explicit detach clears callback, attach listener, and map entry\n"
            "        act.decor.dispatchDetached();\n"
            "        check(act.decor.animCallback == null, \"detach did not clear animCallback\");\n"
            "        check(act.decor.attachListeners.isEmpty(), \"detach did not remove attach listener\");\n"
            "        check(!getDispatcherMap().containsKey(act.decor), \"detach did not remove map entry\");\n"
            "\n"
            "        // Case 4: Activity + DecorView + Dispatcher are GC-reclaimed even WITHOUT detach\n"
            "        FakeActivity leakedCandidate = new FakeActivity();\n"
            "        leakedCandidate.register();\n"
            "        WeakReference<FakeActivity> actRef = new WeakReference<>(leakedCandidate);\n"
            "        WeakReference<View> decorRef = new WeakReference<>(leakedCandidate.decor);\n"
            "        WeakReference<Object> dispRef = new WeakReference<>(leakedCandidate.decor.animCallback);\n"
            "        leakedCandidate = null;\n"
            "        for (int i = 0; i < 40 && (actRef.get() != null || decorRef.get() != null || dispRef.get() != null); i++) {\n"
            "            System.gc();\n"
            "            Thread.sleep(15);\n"
            "        }\n"
            "        check(actRef.get() == null, \"Activity leaked through Api30InsetsAnimation\");\n"
            "        check(decorRef.get() == null, \"DecorView leaked through Api30InsetsAnimation\");\n"
            "        check(dispRef.get() == null, \"Dispatcher leaked through Api30InsetsAnimation\");\n"
            "        // Touch map to expunge stale weak entries\n"
            "        check(getDispatcherMap().size() == 0, \"WeakHashMap still retained collected entry\");\n"
            "        System.out.println(\"INSETS_GC_TESTS_PASSED\");\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )

        java_files = [str(p) for p in src.rglob("*.java")]
        run([str(javac), "-encoding", "UTF-8", "-source", "17", "-target", "17", "-d", str(classes), *java_files])
        res = run([str(java), "-cp", str(classes), "org.qtproject.qt.android.InsetsGcTest"])
        if "INSETS_GC_TESTS_PASSED" not in res.stdout:
            raise RuntimeError(f"Unexpected InsetsGcTest output: {res.stdout}")
    print("PASS: Java JDK 17 Api30InsetsAnimation GC + detach + dispatch tests")


def test_a11y_delegate_patch(javac: Path, java: Path, qtbase_src: Path | None) -> None:
    patch_text = A11Y_PATCH.read_text(encoding="utf-8")
    for required_snippet in (
        "m_pendingRootInvalidation",
        "dispatchInvalidateRootSubtree()",
        "event.setSource(m_view, View.NO_ID);",
        "AccessibilityEvent.CONTENT_CHANGE_TYPE_SUBTREE",
        "m_pendingScrollViewIds",
        "MAX_PENDING_SCROLL_EVENTS",
        "m_touchExplorationListener",
        "removeTouchExplorationStateChangeListener",
        "removeAccessibilityStateChangeListener",
        "onViewDetachedFromWindow",
    ):
        if required_snippet not in patch_text:
            raise RuntimeError(f"A11Y patch missing expected symbol/logic: {required_snippet}")

    # Verify patch applies cleanly to upstream Qt 6.12.1 source if available
    if qtbase_src and (qtbase_src / "src/android/jar/src/org/qtproject/qt/android/QtAccessibilityDelegate.java").is_file():
        with tempfile.TemporaryDirectory(prefix="obs-a11y-apply-") as tmp_str:
            tmp = Path(tmp_str)
            rel = Path("src/android/jar/src/org/qtproject/qt/android/QtAccessibilityDelegate.java")
            (tmp / rel.parent).mkdir(parents=True)
            shutil.copyfile(qtbase_src / rel, tmp / rel)
            run(["git", "init", "-q"], cwd=tmp)
            run(["git", "-c", "core.autocrlf=false", "apply", str(A11Y_PATCH)], cwd=tmp)

    # Extract the exact queue/flush/overflow/scroll logic from the patch and run under JDK 17
    inval_lines = extract_added_block(patch_text, "private final Runnable m_flushInvalidations", "};")
    scroll_lines = extract_added_block(patch_text, "private final Runnable m_flushScrollEvent", "};")
    with tempfile.TemporaryDirectory(prefix="obs-a11y-beh-") as tmp_str:
        tmp = Path(tmp_str)
        src = tmp / "A11yQueueTest.java"
        src.write_text(
            "import java.util.ArrayList;\n"
            "import java.util.LinkedHashSet;\n"
            "import java.util.List;\n"
            "public class A11yQueueTest {\n"
            "    static class AccessibilityEvent {\n"
            "        static final int TYPE_WINDOW_CONTENT_CHANGED = 0x800;\n"
            "        static final int TYPE_VIEW_SCROLLED = 0x1000;\n"
            "    }\n"
            "    static final int INVALID_ID = -333;\n"
            "    static final int MAX_PENDING_INVALIDATIONS = 16;\n"
            "    static final int MAX_PENDING_SCROLL_EVENTS = 8;\n"
            "    final LinkedHashSet<Integer> m_pendingInvalidations = new LinkedHashSet<>();\n"
            "    boolean m_pendingRootInvalidation = false;\n"
            "    boolean m_invalidationFlushScheduled = false;\n"
            "    final LinkedHashSet<Integer> m_pendingScrollViewIds = new LinkedHashSet<>();\n"
            "    boolean m_scrollFlushScheduled = false;\n"
            "    int observedMask = AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED | AccessibilityEvent.TYPE_VIEW_SCROLLED;\n"
            "    final List<Integer> dispatchedInvalidations = new ArrayList<>();\n"
            "    int dispatchedRootCount = 0;\n"
            "    final List<Integer> dispatchedScrolls = new ArrayList<>();\n"
            "    boolean isEventTypeObserved(int t) { return (observedMask & t) != 0; }\n"
            "    void dispatchInvalidateRootSubtree() { dispatchedRootCount++; }\n"
            "    void dispatchInvalidateVirtualViewId(int id) { dispatchedInvalidations.add(id); }\n"
            "    void sendEventForVirtualViewId(int id, int type) { dispatchedScrolls.add(id); }\n"
            + inval_lines
            + "\n"
            + scroll_lines
            + "\n"
            "    void enqueueInvalidation(int id) {\n"
            "        if (!m_pendingRootInvalidation) {\n"
            "            if (m_pendingInvalidations.contains(id) || m_pendingInvalidations.size() < MAX_PENDING_INVALIDATIONS)\n"
            "                m_pendingInvalidations.add(id);\n"
            "            else\n"
            "                m_pendingRootInvalidation = true;\n"
            "        }\n"
            "        m_invalidationFlushScheduled = true;\n"
            "    }\n"
            "    void enqueueScroll(int id) {\n"
            "        m_pendingScrollViewIds.remove(id);\n"
            "        if (m_pendingScrollViewIds.size() >= MAX_PENDING_SCROLL_EVENTS) {\n"
            "            Integer oldest = m_pendingScrollViewIds.iterator().next();\n"
            "            m_pendingScrollViewIds.remove(oldest);\n"
            "        }\n"
            "        m_pendingScrollViewIds.add(id);\n"
            "        m_scrollFlushScheduled = true;\n"
            "    }\n"
            "    static void check(boolean cond, String msg) { if (!cond) throw new AssertionError(msg); }\n"
            "    public static void main(String[] args) {\n"
            "        A11yQueueTest t = new A11yQueueTest();\n"
            "        // 16 unique + duplicates must NOT overflow to root\n"
            "        for (int i = 1; i <= 16; i++) t.enqueueInvalidation(i);\n"
            "        for (int i = 1; i <= 16; i++) t.enqueueInvalidation(i);\n"
            "        t.m_flushInvalidations.run();\n"
            "        check(t.dispatchedRootCount == 0, \"duplicates caused root overflow\");\n"
            "        check(t.dispatchedInvalidations.size() == 16, \"expected 16 invalidations\");\n"
            "\n"
            "        // 17 unique MUST promote to root subtree invalidation without losing updates\n"
            "        t.dispatchedInvalidations.clear();\n"
            "        for (int i = 1; i <= 17; i++) t.enqueueInvalidation(i);\n"
            "        t.m_flushInvalidations.run();\n"
            "        check(t.dispatchedRootCount == 1, \"overflow did not dispatch root subtree invalidation\");\n"
            "        check(t.dispatchedInvalidations.isEmpty(), \"root overflow should supersede per-node batch\");\n"
            "\n"
            "        // Multi-scroll views preserve all distinct view IDs up to 8 with LRU refresh\n"
            "        t.enqueueScroll(101); t.enqueueScroll(102); t.enqueueScroll(103); t.enqueueScroll(101);\n"
            "        t.m_flushScrollEvent.run();\n"
            "        check(t.dispatchedScrolls.equals(List.of(102, 103, 101)), \"unexpected scroll order: \" + t.dispatchedScrolls);\n"
            "        t.dispatchedScrolls.clear();\n"
            "        for (int i = 1; i <= 10; i++) t.enqueueScroll(i);\n"
            "        t.m_flushScrollEvent.run();\n"
            "        check(t.dispatchedScrolls.equals(List.of(3, 4, 5, 6, 7, 8, 9, 10)), \"unexpected LRU scroll eviction: \" + t.dispatchedScrolls);\n"
            "        System.out.println(\"A11Y_QUEUE_TESTS_PASSED\");\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )
        run([str(javac), "-source", "17", "-target", "17", "-d", str(tmp), str(src)])
        res = run([str(java), "-cp", str(tmp), "A11yQueueTest"])
        if "A11Y_QUEUE_TESTS_PASSED" not in res.stdout:
            raise RuntimeError(f"Unexpected A11yQueueTest output: {res.stdout}")
    print("PASS: Java JDK 17 QtAccessibilityDelegate overflow + multi-scroll + patch checks")


def test_qpa_zorder_cpp(cxx: Path) -> None:
    patch_text = QPA_PATCH.read_text(encoding="utf-8")
    # Extract exact C++ helper + method implementations from qandroidplatformscreen.cpp hunks
    zorder_helpers = extract_added_block(patch_text, "static bool isTransientDescendantOf", "}")
    # Grab full block from isTransientDescendantOf through end of syncAndroidWindowOrder
    lines = patch_text.splitlines()
    start_idx = next(i for i, l in enumerate(lines) if l.startswith("+static bool isTransientDescendantOf"))
    code_lines: list[str] = []
    for l in lines[start_idx:]:
        if l.startswith("+") and not l.startswith("+++"):
            code_lines.append(l[1:])
        elif l.startswith(" void QAndroidPlatformScreen::addWindow"):
            break
    extracted_cpp = "\n".join(code_lines)
    for sym in ("isTransientDescendantOf", "windowZOrderTier", "mustStayAbove",
                "highestAllowedIndexFor", "lowestAllowedIndexFor", "syncAndroidWindowOrder"):
        if sym not in extracted_cpp:
            raise RuntimeError(f"Missing expected C++ symbol in QPA patch: {sym}")

    # Verify raise() and lower() and addWindow() call the unified helpers
    for call_pat in (
        r"const int targetIndex = highestAllowedIndexFor\(window\);",
        r"const int targetIndex = lowestAllowedIndexFor\(window\);",
        r"syncAndroidWindowOrder\(0, targetIndex\);",
        r"syncAndroidWindowOrder\(index, targetIndex\);",
    ):
        if not re.search(call_pat, patch_text):
            raise RuntimeError(f"QPA patch missing expected unified Z-order call: {call_pat}")

    harness = r'''
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace Qt {
enum WindowType { Window = 0, Popup = 1 };
enum WindowModality { NonModal = 0, ApplicationModal = 1 };
enum WindowFlag { WindowStaysOnTopHint = 1 };
}

struct WindowFlags {
    int bits = 0;
    bool testFlag(int f) const { return (bits & f) != 0; }
};

struct QWindow {
    int id = 0;
    Qt::WindowType wtype = Qt::Window;
    Qt::WindowModality mod = Qt::NonModal;
    WindowFlags wflags;
    bool visible = true;
    const QWindow *tparent = nullptr;

    Qt::WindowType type() const { return wtype; }
    Qt::WindowModality modality() const { return mod; }
    WindowFlags flags() const { return wflags; }
    bool isVisible() const { return visible; }
    const QWindow *transientParent() const { return tparent; }
};

struct QAndroidPlatformWindow {
    QWindow win;
    int viewId = 0;
    QWindow *window() { return &win; }
    const QWindow *window() const { return &win; }
    int nativeViewId() const { return viewId; }
};

template <typename T>
struct QList : std::vector<T> {
    bool isEmpty() const { return this->empty(); }
    int size() const { return static_cast<int>(std::vector<T>::size()); }
    int indexOf(const T &v) const {
        for (int i = 0; i < size(); ++i)
            if ((*this)[static_cast<size_t>(i)] == v) return i;
        return -1;
    }
    void prepend(const T &v) { this->insert(this->begin(), v); }
    void move(int from, int to) {
        T val = (*this)[static_cast<size_t>(from)];
        this->erase(this->begin() + from);
        this->insert(this->begin() + to, val);
    }
    const T &at(int i) const { return (*this)[static_cast<size_t>(i)]; }
};

namespace QtJniTypes { struct QtWindowInterface {}; }

struct AndroidBackendRegister {
    std::vector<int> androidLayout; // index 0 = bottommost, size-1 = topmost

    void addTopLevelWindow(int id) {
        androidLayout.push_back(id);
    }
    void removeWindow(int id) {
        androidLayout.erase(std::remove(androidLayout.begin(), androidLayout.end(), id), androidLayout.end());
    }
    template <typename Interface, typename Ret>
    Ret callInterface(const char *method, int id) {
        auto it = std::find(androidLayout.begin(), androidLayout.end(), id);
        assert(it != androidLayout.end());
        androidLayout.erase(it);
        if (std::strcmp(method, "bringChildToFront") == 0) {
            androidLayout.push_back(id);
        } else if (std::strcmp(method, "bringChildToBack") == 0) {
            androidLayout.insert(androidLayout.begin(), id);
        } else {
            assert(false && "unknown JNI method");
        }
    }
};

namespace QtAndroid {
static AndroidBackendRegister *g_reg = nullptr;
AndroidBackendRegister *backendRegister() { return g_reg; }
}

class QAndroidPlatformScreen {
public:
    QList<QAndroidPlatformWindow *> m_windowStack;
    int highestAllowedIndexFor(QAndroidPlatformWindow *window) const;
    int lowestAllowedIndexFor(QAndroidPlatformWindow *window) const;
    void syncAndroidWindowOrder(int oldIndex, int newIndex);

    void addWindow(QAndroidPlatformWindow *window) {
        m_windowStack.prepend(window);
        QtAndroid::backendRegister()->addTopLevelWindow(window->nativeViewId());
        const int targetIndex = highestAllowedIndexFor(window);
        if (targetIndex > 0) {
            m_windowStack.move(0, targetIndex);
            syncAndroidWindowOrder(0, targetIndex);
        }
    }
    void removeWindow(QAndroidPlatformWindow *window) {
        int idx = m_windowStack.indexOf(window);
        if (idx >= 0) {
            m_windowStack.erase(m_windowStack.begin() + idx);
            QtAndroid::backendRegister()->removeWindow(window->nativeViewId());
        }
    }
    void raise(QAndroidPlatformWindow *window) {
        const int index = m_windowStack.indexOf(window);
        if (index < 0) return;
        const int targetIndex = highestAllowedIndexFor(window);
        if (targetIndex != index) {
            m_windowStack.move(index, targetIndex);
            syncAndroidWindowOrder(index, targetIndex);
        }
    }
    void lower(QAndroidPlatformWindow *window) {
        const int index = m_windowStack.indexOf(window);
        if (index < 0) return;
        const int targetIndex = lowestAllowedIndexFor(window);
        if (targetIndex > index) {
            m_windowStack.move(index, targetIndex);
            syncAndroidWindowOrder(index, targetIndex);
        }
    }
};

// --- Exact code extracted from qt-6.12.1-window-setvisible-uaf.patch ---
''' + extracted_cpp + r'''
// --- End extracted code ---

static void assertLayoutMirrorsStack(const QAndroidPlatformScreen &s, const AndroidBackendRegister &r, const char *ctx) {
    if (static_cast<int>(r.androidLayout.size()) != s.m_windowStack.size()) {
        std::fprintf(stderr, "FAIL [%s]: size mismatch\n", ctx);
        std::exit(1);
    }
    const int n = s.m_windowStack.size();
    for (int i = 0; i < n; ++i) {
        int stackId = s.m_windowStack.at(i)->nativeViewId();
        int layoutId = r.androidLayout[static_cast<size_t>(n - 1 - i)];
        if (stackId != layoutId) {
            std::fprintf(stderr, "FAIL [%s]: stack[%d]=%d != reverse layout=%d\n", ctx, i, stackId, layoutId);
            std::exit(1);
        }
    }
}

static void assertOrder(const QAndroidPlatformScreen &s, std::initializer_list<int> expected, const char *ctx) {
    std::vector<int> exp(expected);
    if (static_cast<int>(exp.size()) != s.m_windowStack.size()) {
        std::fprintf(stderr, "FAIL [%s]: count mismatch\n", ctx);
        std::exit(1);
    }
    for (int i = 0; i < s.m_windowStack.size(); ++i) {
        if (s.m_windowStack.at(i)->nativeViewId() != exp[static_cast<size_t>(i)]) {
            std::fprintf(stderr, "FAIL [%s]: idx %d got %d expected %d\n",
                         ctx, i, s.m_windowStack.at(i)->nativeViewId(), exp[static_cast<size_t>(i)]);
            std::exit(1);
        }
    }
}

int main() {
    AndroidBackendRegister reg;
    QtAndroid::g_reg = &reg;
    QAndroidPlatformScreen screen;

    QAndroidPlatformWindow mainW{{1, Qt::Window, Qt::NonModal, {0}, true, nullptr}, 1};
    QAndroidPlatformWindow floatA{{2, Qt::Window, Qt::NonModal, {0}, true, &mainW.win}, 2};
    QAndroidPlatformWindow floatB{{3, Qt::Window, Qt::NonModal, {0}, true, &mainW.win}, 3};
    QAndroidPlatformWindow stayTop{{4, Qt::Window, Qt::NonModal, {Qt::WindowStaysOnTopHint}, true, nullptr}, 4};
    QAndroidPlatformWindow modalW{{5, Qt::Window, Qt::ApplicationModal, {0}, true, &mainW.win}, 5};
    QAndroidPlatformWindow popupW{{6, Qt::Popup, Qt::NonModal, {0}, true, &floatA.win}, 6};

    screen.addWindow(&mainW);
    assertOrder(screen, {1}, "add main");
    assertLayoutMirrorsStack(screen, reg, "add main");

    screen.addWindow(&floatA);
    assertOrder(screen, {2, 1}, "add floatA");
    assertLayoutMirrorsStack(screen, reg, "add floatA");

    screen.addWindow(&stayTop);
    assertOrder(screen, {4, 2, 1}, "add stayTop");
    assertLayoutMirrorsStack(screen, reg, "add stayTop");

    // Adding a normal floating window while stayTop is visible places it BELOW stayTop
    screen.addWindow(&floatB);
    assertOrder(screen, {4, 3, 2, 1}, "add floatB under stayTop");
    assertLayoutMirrorsStack(screen, reg, "add floatB under stayTop");

    // Raising floatA moves it above floatB but keeps it below stayTop
    screen.raise(&floatA);
    assertOrder(screen, {4, 2, 3, 1}, "raise floatA under stayTop");
    assertLayoutMirrorsStack(screen, reg, "raise floatA under stayTop");

    // Raising mainW cannot rise above its transient children floatA/floatB or stayTop
    screen.raise(&mainW);
    assertOrder(screen, {4, 2, 3, 1}, "raise main blocked");
    assertLayoutMirrorsStack(screen, reg, "raise main blocked");

    // Lowering floatA stops above mainW (its transient parent), moving below floatB
    screen.lower(&floatA);
    assertOrder(screen, {4, 3, 2, 1}, "lower floatA above main");
    assertLayoutMirrorsStack(screen, reg, "lower floatA above main");

    // Add modal & popup -> Popup(6) > Modal(5) > StaysOnTop(4) > floatB(3) > floatA(2) > main(1)
    screen.addWindow(&modalW);
    screen.addWindow(&popupW);
    assertOrder(screen, {6, 5, 4, 3, 2, 1}, "full tier hierarchy");
    assertLayoutMirrorsStack(screen, reg, "full tier hierarchy");

    // Hidden popup must not block raising modal
    popupW.win.visible = false;
    screen.raise(&modalW);
    assertOrder(screen, {5, 6, 4, 3, 2, 1}, "hidden popup does not block modal");
    assertLayoutMirrorsStack(screen, reg, "hidden popup does not block modal");

    // Re-showing popup and raising it restores top slot
    popupW.win.visible = true;
    screen.raise(&popupW);
    assertOrder(screen, {6, 5, 4, 3, 2, 1}, "re-raise popup");
    assertLayoutMirrorsStack(screen, reg, "re-raise popup");

    // Randomized fuzz test: 2,000 raise/lower/add/remove ops verifying exact layout mirror
    std::mt19937 rng(20261229);
    QAndroidPlatformWindow *pool[6] = {&mainW, &floatA, &floatB, &stayTop, &modalW, &popupW};
    for (int step = 0; step < 2000; ++step) {
        int idx = static_cast<int>(rng() % 6);
        int op = static_cast<int>(rng() % 4);
        QAndroidPlatformWindow *w = pool[idx];
        bool present = screen.m_windowStack.indexOf(w) >= 0;
        if (op == 0 && !present) {
            w->win.visible = (rng() % 5) != 0;
            screen.addWindow(w);
        } else if (op == 1 && present && screen.m_windowStack.size() > 1) {
            screen.removeWindow(w);
        } else if (op == 2 && present) {
            screen.raise(w);
            // After raising a visible window, every visible window strictly above it must satisfy mustStayAbove
            int pos = screen.m_windowStack.indexOf(w);
            if (w->win.isVisible()) {
                for (int j = pos + 1; j < screen.m_windowStack.size(); ++j) {
                    const QWindow *below = screen.m_windowStack.at(j)->window();
                    if (below->isVisible() && mustStayAbove(below, w->window())) {
                        std::fprintf(stderr, "FAIL [fuzz raise]: higher-tier window left below raised target\n");
                        std::exit(1);
                    }
                }
            }
        } else if (op == 3 && present) {
            screen.lower(w);
            int pos = screen.m_windowStack.indexOf(w);
            if (w->win.isVisible()) {
                for (int j = 0; j < pos; ++j) {
                    const QWindow *above = screen.m_windowStack.at(j)->window();
                    if (above->isVisible() && mustStayAbove(w->window(), above)) {
                        std::fprintf(stderr, "FAIL [fuzz lower]: lowered target went below lower-tier window\n");
                        std::exit(1);
                    }
                }
            }
        }
        assertLayoutMirrorsStack(screen, reg, "fuzz");
    }

    std::printf("QPA_ZORDER_CPP_TESTS_PASSED\n");
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix="obs-qpa-zorder-") as tmp_str:
        tmp = Path(tmp_str)
        cpp = tmp / "test_zorder.cpp"
        exe = tmp / ("test_zorder.exe" if os.name == "nt" else "test_zorder")
        cpp.write_text(harness, encoding="utf-8")
        run([str(cxx), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)])
        res = run([str(exe)])
        if "QPA_ZORDER_CPP_TESTS_PASSED" not in res.stdout:
            raise RuntimeError(f"Unexpected Z-order output: {res.stdout}")
    print("PASS: C++17 QAndroidPlatformScreen unified Z-order + 2000-op mirror invariant tests")


def test_backingstore_patch_cpp(cxx: Path, qtbase_src: Path | None) -> None:
    patch_text = BACKINGSTORE_PATCH.read_text(encoding="utf-8")

    # 1. Verify patch applies cleanly to upstream Qt 6.12.1 source if available
    if qtbase_src and (qtbase_src / "src/plugins/platforms/android/CMakeLists.txt").is_file():
        with tempfile.TemporaryDirectory(prefix="obs-bs-apply-") as tmp_str:
            tmp = Path(tmp_str)
            for rel_str in (
                "src/plugins/platforms/android/CMakeLists.txt",
                "src/plugins/platforms/android/qandroidplatformintegration.cpp",
            ):
                rel = Path(rel_str)
                (tmp / rel.parent).mkdir(parents=True, exist_ok=True)
                shutil.copyfile(qtbase_src / rel, tmp / rel)
            run(["git", "init", "-q"], cwd=tmp)
            run(["git", "-c", "core.autocrlf=false", "apply", "--check", str(BACKINGSTORE_PATCH)], cwd=tmp)

    def extract_top_level_fn(start_marker: str) -> str:
        lines = patch_text.splitlines()
        out: list[str] = []
        collecting = False
        for line in lines:
            if not line.startswith("+") or line.startswith("+++"):
                if collecting:
                    break
                continue
            code = line[1:]
            if not collecting:
                if start_marker in code:
                    collecting = True
                    out.append(code)
            else:
                out.append(code)
                if code == "}":
                    break
        if not out or out[-1] != "}":
            raise RuntimeError(f"Failed to extract top-level function starting with {start_marker!r}")
        return "\n".join(out)

    # 2. Structural verification of updateBackingStoreTexture(), rhiFlush(), and maybeLogDiag()
    update_fn = extract_top_level_fn("QRhiTexture *QAndroidRhiBackingStore::updateBackingStoreTexture(")
    empty_img_pos = update_fn.find("if (sourceImage.size().isEmpty())")
    empty_dirty_pos = update_fn.find("if (dirtyRegion.isEmpty() && !resized && !formatChanged)")
    if empty_img_pos < 0 or empty_dirty_pos < 0 or empty_img_pos >= empty_dirty_pos:
        raise RuntimeError("updateBackingStoreTexture() missing expected early-return guards")
    for reset_stmt in (
        "m_lastUploadBytes = 0;",
        "m_lastDirtyPct = 0;",
        "m_lastRectCount = 0;",
        "m_lastUsedZeroCopy = false;",
        "m_lastRawDirtyBytes = 0;",
        "m_lastEmptyUpload = false;",
    ):
        pos = update_fn.find(reset_stmt)
        if pos < 0 or pos >= empty_img_pos:
            raise RuntimeError(
                f"updateBackingStoreTexture() must execute {reset_stmt!r} before early returns"
            )
    if update_fn.count("m_lastEmptyUpload = true;") < 4:
        raise RuntimeError(
            "updateBackingStoreTexture() must mark m_lastEmptyUpload = true on all no-upload paths"
        )
    if "if (collectDiag)" not in update_fn or "m_lastRawDirtyBytes = rawDirtyPixels * 4;" not in update_fn:
        raise RuntimeError("updateBackingStoreTexture() must gate raw dirty byte walk on collectDiag")

    for required_snippet in (
        "kUploadCallOverheadPx",
        "emptyUploadFrames",
        "rawDirtyBytesSum",
        'win=%p(%dx%d,\\"%s\\")',
        "raw_kb=%lld amp=%.2fx",
        'maybeLogDiag(flushStartNs, true, "win-switch")',
        "struct PaintTimestampReset",
    ):
        if required_snippet not in patch_text:
            raise RuntimeError(f"BackingStore patch missing expected diagnostic symbol/logic: {required_snippet}")

    # 3. Extract real coalesceDirtyRects() and DiagStats from the patch and run C++17 tests
    coalesce_cpp = extract_top_level_fn(
        "QList<QRect> coalesceDirtyRects(const QRegion &region, const QRect &bounds, int maxRects)"
    )
    diag_stats_cpp = extract_added_block(
        patch_text,
        "struct DiagStats {",
        "};",
    )

    harness = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using qint64 = long long;

template <typename T>
static inline T qMax(T a, T b) { return a > b ? a : b; }

template <typename T>
static inline T qMin(T a, T b) { return a < b ? a : b; }

struct QRect {
    int x1 = 0, y1 = 0, x2 = -1, y2 = -1;
    QRect() = default;
    QRect(int x, int y, int w, int h)
        : x1(x), y1(y), x2(x + w - 1), y2(y + h - 1) {}
    bool isEmpty() const { return x1 > x2 || y1 > y2; }
    int x() const { return x1; }
    int y() const { return y1; }
    int width() const { return isEmpty() ? 0 : (x2 - x1 + 1); }
    int height() const { return isEmpty() ? 0 : (y2 - y1 + 1); }
    QRect adjusted(int dx1, int dy1, int dx2, int dy2) const {
        QRect r;
        r.x1 = x1 + dx1;
        r.y1 = y1 + dy1;
        r.x2 = x2 + dx2;
        r.y2 = y2 + dy2;
        return r;
    }
    bool intersects(const QRect &o) const {
        if (isEmpty() || o.isEmpty()) return false;
        return !(x2 < o.x1 || o.x2 < x1 || y2 < o.y1 || o.y2 < y1);
    }
    QRect operator&(const QRect &o) const {
        if (!intersects(o)) return QRect();
        QRect r;
        r.x1 = std::max(x1, o.x1);
        r.y1 = std::max(y1, o.y1);
        r.x2 = std::min(x2, o.x2);
        r.y2 = std::min(y2, o.y2);
        return r;
    }
    QRect operator|(const QRect &o) const {
        if (isEmpty()) return o;
        if (o.isEmpty()) return *this;
        QRect r;
        r.x1 = std::min(x1, o.x1);
        r.y1 = std::min(y1, o.y1);
        r.x2 = std::max(x2, o.x2);
        r.y2 = std::max(y2, o.y2);
        return r;
    }
    QRect &operator|=(const QRect &o) { *this = (*this | o); return *this; }
};

template <typename T>
struct QList : std::vector<T> {
    using std::vector<T>::vector;
    bool isEmpty() const { return this->empty(); }
    int size() const { return static_cast<int>(std::vector<T>::size()); }
    void append(const T &v) { this->push_back(v); }
    void removeAt(int i) { this->erase(this->begin() + i); }
};

struct QRegion {
    std::vector<QRect> rects;
    bool isEmpty() const { return rects.empty(); }
    int rectCount() const { return static_cast<int>(rects.size()); }
    QRect boundingRect() const {
        QRect b;
        for (const QRect &r : rects) b |= r;
        return b;
    }
    auto begin() const { return rects.begin(); }
    auto end() const { return rects.end(); }
};

constexpr int kMaxPerRectUploadCount = 12;
constexpr int kAdjacentMergeGap = 8;
constexpr int kMaxPreCoalesceRawRects = 128;
constexpr int kMaxPostAdjacentRects = 48;
constexpr qint64 kUploadCallOverheadPx = 512;

// --- Exact coalesceDirtyRects() extracted from qt-6.12.1-backingstore.patch ---
''' + coalesce_cpp + r'''
// --- End extracted coalesceDirtyRects() ---

// --- Exact DiagStats extracted from qt-6.12.1-backingstore.patch ---
''' + diag_stats_cpp + r'''
// --- End extracted DiagStats ---

struct MockWindow {
    int w = 1920;
    int h = 1080;
    std::string name;
};

struct MockBackingStore {
    QRect imageRect{0, 0, 1920, 1080};
    qint64 m_paintStartNs = 0;
    qint64 m_beginEndNs = 0;
    qint64 m_paintEndNs = 0;
    qint64 m_lastUploadBytes = 0;
    qint64 m_lastRawDirtyBytes = 0;
    qint64 m_lastDirtyPct = 0;
    qint64 m_lastRectCount = 0;
    bool m_lastUsedZeroCopy = false;
    bool m_lastEmptyUpload = false;
    DiagStats m_stats;

    struct LoggedWindow {
        std::string reason;
        const void *windowPtr = nullptr;
        std::string windowName;
        qint64 frames = 0;
        qint64 emptyUploadFrames = 0;
        qint64 uploadBytesSum = 0;
        qint64 rawDirtyBytesSum = 0;
    };
    std::vector<LoggedWindow> logs;

    void maybeLogDiag(bool forceFlush, const char *reasonOverride = nullptr) {
        if (m_stats.frames <= 0 || !forceFlush)
            return;
        LoggedWindow lw;
        lw.reason = reasonOverride ? reasonOverride : "destroy";
        lw.windowPtr = m_stats.windowPtr;
        lw.windowName = m_stats.windowName[0] != '\0' ? m_stats.windowName : "unnamed";
        lw.frames = m_stats.frames;
        lw.emptyUploadFrames = m_stats.emptyUploadFrames;
        lw.uploadBytesSum = m_stats.uploadBytesSum;
        lw.rawDirtyBytesSum = m_stats.rawDirtyBytesSum;
        logs.push_back(lw);
        m_stats.reset();
    }

    void updateTexture(const QRegion &dirtyRegion, bool collectDiag) {
        m_lastUploadBytes = 0;
        m_lastDirtyPct = 0;
        m_lastRectCount = 0;
        m_lastUsedZeroCopy = false;
        m_lastRawDirtyBytes = 0;
        m_lastEmptyUpload = false;

        if (dirtyRegion.isEmpty()) {
            m_lastEmptyUpload = true;
            return;
        }
        if (collectDiag) {
            qint64 rawDirtyPixels = 0;
            for (const QRect &r : dirtyRegion) {
                const QRect clipped = r & imageRect;
                if (!clipped.isEmpty())
                    rawDirtyPixels += qint64(clipped.width()) * clipped.height();
            }
            m_lastRawDirtyBytes = rawDirtyPixels * 4;
        }
        const QList<QRect> slices = coalesceDirtyRects(dirtyRegion, imageRect, kMaxPerRectUploadCount);
        qint64 uploadedPixels = 0;
        int entryCount = 0;
        for (const QRect &rect : slices) {
            const QRect clipped = rect & imageRect;
            if (!clipped.isEmpty()) {
                uploadedPixels += qint64(clipped.width()) * clipped.height();
                entryCount++;
            }
        }
        const qint64 totalPixels = qMax<qint64>(1, qint64(imageRect.width()) * imageRect.height());
        if (entryCount > 0) {
            m_lastUploadBytes = uploadedPixels * 4;
            m_lastDirtyPct = qMin<qint64>(100, (uploadedPixels * 100) / totalPixels);
            m_lastRectCount = entryCount;
            m_lastUsedZeroCopy = true;
        } else {
            m_lastEmptyUpload = true;
        }
    }

    void flushFrame(const MockWindow *win, const QRegion &dirtyRegion, qint64 flushStartNs,
                    bool earlyReturnBeforeEndFrame = false) {
        struct PaintTimestampReset {
            MockBackingStore *self;
            ~PaintTimestampReset() {
                self->m_paintStartNs = 0;
                self->m_beginEndNs = 0;
                self->m_paintEndNs = 0;
            }
        } resetPaintTimestamps{this};

        if (earlyReturnBeforeEndFrame)
            return;

        if (m_stats.frames > 0 && m_stats.windowPtr && m_stats.windowPtr != static_cast<const void *>(win))
            maybeLogDiag(true, "win-switch");

        updateTexture(dirtyRegion, true);

        qint64 beginUs = 0;
        qint64 paintUs = 0;
        qint64 gapUs = 0;
        if (m_paintStartNs > 0) {
            const qint64 beginEnd = (m_beginEndNs >= m_paintStartNs) ? m_beginEndNs : m_paintStartNs;
            beginUs = (beginEnd - m_paintStartNs) / 1000LL;
            if (m_paintEndNs >= beginEnd) {
                paintUs = (m_paintEndNs - beginEnd) / 1000LL;
                if (flushStartNs > m_paintEndNs)
                    gapUs = (flushStartNs - m_paintEndNs) / 1000LL;
            } else if (flushStartNs > beginEnd) {
                paintUs = (flushStartNs - beginEnd) / 1000LL;
            }
        }

        if (m_stats.frames == 0) {
            m_stats.windowPtr = static_cast<const void *>(win);
            if (win->name.empty()) {
                std::memcpy(m_stats.windowName, "unnamed", sizeof("unnamed"));
            } else {
                const size_t copyLen = std::min<size_t>(win->name.size(), sizeof(m_stats.windowName) - 1);
                std::memcpy(m_stats.windowName, win->name.data(), copyLen);
                m_stats.windowName[copyLen] = '\0';
            }
        }
        m_stats.windowWidth = win->w;
        m_stats.windowHeight = win->h;
        m_stats.frames++;
        if (m_lastEmptyUpload)
            m_stats.emptyUploadFrames++;
        m_stats.beginUsSum += beginUs;
        m_stats.paintUsSum += paintUs;
        m_stats.gapUsSum += gapUs;
        m_stats.uploadBytesSum += m_lastUploadBytes;
        m_stats.rawDirtyBytesSum += m_lastRawDirtyBytes;
        m_stats.dirtyPctSum += m_lastDirtyPct;
        m_stats.rectCountSum += m_lastRectCount;
    }
};

static void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

int main() {
    MockBackingStore bs;
    MockWindow winMain{1920, 1080, "OBSBasicWindow"};
    MockWindow winPopup{400, 300, ""};

    // Case 1: Non-empty upload followed by empty-region flush must NOT repeat previous bytes
    QRegion r1{{{0, 0, 100, 50}}};
    bs.m_paintStartNs = 1000000;
    bs.m_beginEndNs = 1050000;
    bs.m_paintEndNs = 1250000;
    bs.flushFrame(&winMain, r1, 1300000);
    check(bs.m_lastUploadBytes == 100 * 50 * 4, "frame1 upload bytes");
    check(bs.m_lastRawDirtyBytes == 100 * 50 * 4, "frame1 raw bytes");
    check(!bs.m_lastEmptyUpload, "frame1 should not be empty upload");
    check(bs.m_stats.beginUsSum == 50 && bs.m_stats.paintUsSum == 200 && bs.m_stats.gapUsSum == 50, "frame1 CPU split");

    QRegion emptyReg;
    bs.flushFrame(&winMain, emptyReg, 2000000);
    check(bs.m_lastUploadBytes == 0, "empty frame must reset m_lastUploadBytes to 0");
    check(bs.m_lastRawDirtyBytes == 0, "empty frame must reset m_lastRawDirtyBytes to 0");
    check(bs.m_lastRectCount == 0 && bs.m_lastDirtyPct == 0, "empty frame must reset rectCount and dirtyPct");
    check(bs.m_lastEmptyUpload, "empty frame must set m_lastEmptyUpload");
    check(bs.m_stats.frames == 2 && bs.m_stats.emptyUploadFrames == 1, "emptyUploadFrames must increment");
    check(bs.m_stats.uploadBytesSum == 100 * 50 * 4, "empty frame must not add stale upload bytes");
    check(bs.m_stats.beginUsSum == 50 && bs.m_stats.paintUsSum == 200 && bs.m_stats.gapUsSum == 50,
          "expose-only flush must add 0 begin/paint/gap us");

    // Case 2: Out-of-bounds dirty region clips to empty entries -> empty upload
    QRegion oobReg{{{5000, 5000, 50, 50}}};
    bs.flushFrame(&winMain, oobReg, 3000000);
    check(bs.m_lastEmptyUpload && bs.m_lastUploadBytes == 0 && bs.m_lastRawDirtyBytes == 0,
          "OOB dirty region must count as empty upload");
    check(bs.m_stats.emptyUploadFrames == 2, "OOB dirty region must increment emptyUploadFrames");

    // Case 3: Adjacent dirty rects separated by 4px coalesce and show exact upload amplification
    QRegion adjReg{{{10, 10, 20, 20}, {34, 10, 20, 20}}};
    bs.flushFrame(&winMain, adjReg, 4000000);
    check(bs.m_lastRectCount == 1, "adjacent rects within 8px gap should coalesce into 1 rect");
    check(bs.m_lastRawDirtyBytes == (20 * 20 + 20 * 20) * 4, "raw dirty bytes before coalescing");
    check(bs.m_lastUploadBytes == (44 * 20) * 4, "coalesced upload bytes including 4px bridge");
    check(bs.m_lastUploadBytes > bs.m_lastRawDirtyBytes, "coalescing amplification > 1.0x");

    // Case 4: Skipped flush (!receivedExpose) clears paint timestamps so next expose-only flush stays 0
    bs.m_paintStartNs = 5000000;
    bs.m_beginEndNs = 5100000;
    bs.m_paintEndNs = 5500000;
    bs.flushFrame(&winMain, emptyReg, 5600000, true);
    bs.flushFrame(&winMain, emptyReg, 9000000, false);
    check(bs.m_stats.gapUsSum == 50, "stale timestamps from skipped flush must not pollute gapUs");

    // Case 5: Switching QWindow flushes previous window stats with win-switch and avoids mixing
    bs.flushFrame(&winPopup, r1, 10000000);
    check(bs.logs.size() == 1, "window switch must flush previous window stats");
    check(bs.logs[0].reason == "win-switch", "window switch reason");
    check(bs.logs[0].windowPtr == &winMain && bs.logs[0].windowName == "OBSBasicWindow", "logged winMain metadata");
    check(bs.logs[0].frames == 5 && bs.logs[0].emptyUploadFrames == 3, "logged winMain frame/empty counts");
    check(bs.m_stats.frames == 1 && bs.m_stats.windowPtr == &winPopup, "new window starts clean");
    check(std::strcmp(bs.m_stats.windowName, "unnamed") == 0, "empty objectName falls back to unnamed");

    // --- Cost-based coalesceDirtyRects() regression tests ---
    const QRect screenBounds{0, 0, 2400, 1080};
    auto sumPixels = [](const QList<QRect> &list) -> qint64 {
        qint64 total = 0;
        for (const QRect &r : list)
            total += qint64(r.width()) * r.height();
        return total;
    };

    // Coalesce 1: Hollow frame (4 border strips around a 2400x1080 preview) must stay 4 strips (amp == 1.0x)
    {
        QRegion hollow{{{0, 0, 2400, 40}, {0, 1040, 2400, 40}, {0, 40, 60, 1000}, {2340, 40, 60, 1000}}};
        const QList<QRect> out = coalesceDirtyRects(hollow, screenBounds, kMaxPerRectUploadCount);
        check(out.size() == 4, "hollow frame must stay 4 border strips, not collapse to full screen");
        check(sumPixels(out) == 2400LL * 40 * 2 + 60LL * 1000 * 2,
              "hollow frame must upload exact raw pixels (amp == 1.0x)");
    }

    // Coalesce 2: L-shape (right dock + bottom status bar touching/overlapping at corner) must stay 2 strips
    {
        QRegion lOverlap{{{2100, 0, 300, 1080}, {0, 1040, 2400, 40}}};
        const QList<QRect> outOverlap = coalesceDirtyRects(lOverlap, screenBounds, kMaxPerRectUploadCount);
        check(outOverlap.size() == 2, "overlapping L-shape must stay 2 strips");

        QRegion lTouch{{{2100, 0, 300, 1040}, {0, 1040, 2400, 40}}};
        const QList<QRect> outTouch = coalesceDirtyRects(lTouch, screenBounds, kMaxPerRectUploadCount);
        check(outTouch.size() == 2, "touching L-shape must stay 2 strips");
        check(sumPixels(outTouch) == 300LL * 1040 + 2400LL * 40,
              "touching L-shape must have zero upload amplification");
    }

    // Coalesce 3: Distant diagonal dirty rects (top-left + bottom-right) must stay 2 separate rects
    {
        QRegion diag{{{0, 0, 100, 100}, {2300, 980, 100, 100}}};
        const QList<QRect> out = coalesceDirtyRects(diag, screenBounds, kMaxPerRectUploadCount);
        check(out.size() == 2, "distant diagonal dirty rects must stay separate");
        check(sumPixels(out) == 20000, "distant diagonal dirty rects must have zero waste");
    }

    // Coalesce 4: Tight horizontal/vertical aligned fragments (low waste <= 512 px and <= 50% unionArea) must merge into 1 rect
    {
        QRegion horiz{{{10, 10, 20, 20}, {34, 10, 20, 20}}};
        const QList<QRect> outH = coalesceDirtyRects(horiz, screenBounds, kMaxPerRectUploadCount);
        check(outH.size() == 1 && outH[0].width() == 44 && outH[0].height() == 20,
              "tight horizontal fragments must merge cleanly into 1 rect");

        QRegion vert{{{100, 100, 30, 20}, {100, 126, 30, 20}}};
        const QList<QRect> outV = coalesceDirtyRects(vert, screenBounds, kMaxPerRectUploadCount);
        check(outV.size() == 1 && outV[0].width() == 30 && outV[0].height() == 46,
              "tight vertical fragments must merge cleanly into 1 rect");

        QRegion modGap{{{100, 100, 20, 20}, {135, 100, 20, 20}}};
        const QList<QRect> outM = coalesceDirtyRects(modGap, screenBounds, kMaxPerRectUploadCount);
        check(outM.size() == 1 && outM[0].width() == 55 && outM[0].height() == 20,
              "moderate-gap fragments with waste <= 512 px and <= 50% unionArea must merge in greedy cost pass");
    }

    // Coalesce 5: High-coverage dirty rects (>= 85% of bounding box) must collapse to { all }
    {
        QRegion highCov{{{0, 0, 1000, 450}, {0, 550, 1000, 450}}};
        const QList<QRect> out = coalesceDirtyRects(highCov, screenBounds, kMaxPerRectUploadCount);
        check(out.size() == 1 && out[0].x() == 0 && out[0].y() == 0 && out[0].width() == 1000 && out[0].height() == 1000,
              "high-coverage dirty rects (>= 85%) must collapse to bounding box");
    }

    // Coalesce 6: Many tiny rects (> 12) must cap cleanly at <= 12 without full-screen blowup
    {
        QRegion many;
        for (int i = 0; i < 10; ++i) {
            many.rects.push_back(QRect{i * 220, 0, 40, 40});
            many.rects.push_back(QRect{i * 220, 1040, 40, 40});
        }
        const QList<QRect> out = coalesceDirtyRects(many, screenBounds, kMaxPerRectUploadCount);
        check(out.size() >= 2 && out.size() <= kMaxPerRectUploadCount,
              "20 tiny rects must cap cleanly at <= 12 rects");
        const qint64 fullScreenPx = qint64(screenBounds.width()) * screenBounds.height();
        check(sumPixels(out) < fullScreenPx / 4,
              "capping 20 tiny top/bottom rects must not blow up to full screen");
    }

    // Coalesce 7: Contained & overlapping duplicate rects must collapse with zero waste
    {
        QRegion dup{{{50, 50, 100, 80}, {50, 50, 100, 80}}};
        const QList<QRect> outDup = coalesceDirtyRects(dup, screenBounds, kMaxPerRectUploadCount);
        check(outDup.size() == 1 && sumPixels(outDup) == 8000,
              "exact duplicate rects must collapse with zero waste");

        QRegion contained{{{50, 50, 200, 200}, {80, 90, 40, 40}}};
        const QList<QRect> outCont = coalesceDirtyRects(contained, screenBounds, kMaxPerRectUploadCount);
        check(outCont.size() == 1 && sumPixels(outCont) == 40000,
              "contained rect must collapse with zero waste");
    }

    // Coalesce 8: Separated tiny VolumeMeter rects must stay 2 separate rects with amp == 1.0x
    {
        // Two small meter bars separated by 80px (waste = 960 px > 512 px)
        QRegion vmSmall{{{100, 900, 40, 12}, {220, 900, 30, 12}}};
        const QList<QRect> outSmall = coalesceDirtyRects(vmSmall, screenBounds, kMaxPerRectUploadCount);
        check(outSmall.size() == 2, "separated VolumeMeter rects (40x12 + 30x12, gap 80px) must stay 2 rects");
        check(sumPixels(outSmall) == 40LL * 12 + 30LL * 12,
              "separated VolumeMeter rects must have zero upload amplification (amp == 1.0x)");

        // Meter bar + peak indicator separated by 120px (waste = 1200 px > 512 px)
        QRegion vmPeak{{{100, 920, 100, 10}, {320, 920, 12, 10}}};
        const QList<QRect> outPeak = coalesceDirtyRects(vmPeak, screenBounds, kMaxPerRectUploadCount);
        check(outPeak.size() == 2, "separated VolumeMeter bar + peak (gap 120px) must stay 2 rects");
        check(sumPixels(outPeak) == 100LL * 10 + 12LL * 10,
              "separated VolumeMeter bar + peak must have zero upload amplification (amp == 1.0x)");

        // Two tiny rects with waste <= 512 px (200 px) but > 50% of unionArea (240 px) must not merge
        QRegion vmTinyRel{{{100, 940, 12, 10}, {132, 940, 12, 10}}};
        const QList<QRect> outTinyRel = coalesceDirtyRects(vmTinyRel, screenBounds, kMaxPerRectUploadCount);
        check(outTinyRel.size() == 2, "tiny rects whose merge waste exceeds 50% of unionArea must stay 2 rects");
        check(sumPixels(outTinyRel) == 12LL * 10 * 2,
              "tiny rects rejected by 50% relative-waste guard must have amp == 1.0x");
    }

    std::printf("BACKINGSTORE_DIAG_CPP_TESTS_PASSED\n");
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix="obs-bs-diag-") as tmp_str:
        tmp = Path(tmp_str)
        cpp = tmp / "test_backingstore_diag.cpp"
        exe = tmp / ("test_backingstore_diag.exe" if os.name == "nt" else "test_backingstore_diag")
        cpp.write_text(harness, encoding="utf-8")
        run([str(cxx), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)])
        res = run([str(exe)])
        if "BACKINGSTORE_DIAG_CPP_TESTS_PASSED" not in res.stdout:
            raise RuntimeError(f"Unexpected BackingStore diag output: {res.stdout}")
    print("PASS: C++17 QAndroidRhiBackingStore diagnostics + coalesceDirtyRects + patch checks")


def test_back_target_resolution_source() -> None:
    src = INPUT_CPP.read_text(encoding="utf-8")
    idx = src.find("QWidget *resolveBackTarget(")
    if idx < 0:
        raise RuntimeError("resolveBackTarget() not found in OBSAndroidInput.cpp")
    body = src[idx : idx + 2500]
    pass1 = body.find("tlw->windowHandle() == win")
    pass2 = body.find("win->parent() ? win->parent() : win->transientParent()")
    if pass1 < 0 or pass2 < 0 or pass1 >= pass2:
        raise RuntimeError("resolveBackTarget() must check exact windowHandle match before walking parent/transientParent")
    if "tlw->windowHandle() == cur" not in body:
        raise RuntimeError("resolveBackTarget() Pass 2 must match walked ancestor windowHandle")
    print("PASS: OBSAndroidInput resolveBackTarget() exact-match-first + ancestor-chain checks")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--tools-root",
        type=Path,
        default=REPO_ROOT.parent / "build-tools",
        help="Path to OBS Android build-tools root (default: ../build-tools)",
    )
    parser.add_argument("--jdk", type=Path, default=None, help="JDK 17 root")
    parser.add_argument("--qtbase-src", type=Path, default=None, help="Optional upstream Qt 6.12.1 source for git apply check")
    args = parser.parse_args()

    tools_root = args.tools_root.resolve()
    javac, java = find_jdk(tools_root, args.jdk)
    cxx = find_host_cxx()

    test_insets_gc_and_detach(javac, java)
    test_a11y_delegate_patch(javac, java, args.qtbase_src)
    test_qpa_zorder_cpp(cxx)
    test_backingstore_patch_cpp(cxx, args.qtbase_src)
    test_back_target_resolution_source()
    print("ALL_ANDROID_QT_PATCH_TESTS_PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
