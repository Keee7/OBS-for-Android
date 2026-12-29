#!/usr/bin/env python3
"""Unified Android APK gate: manifest, Qt runtime patches, bundled plugins, JNI contracts, and ELF symbols."""
import argparse
import hashlib
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from zipfile import BadZipFile, ZipFile

REQUIRED = {
    'libobs_arm64-v8a.so': set(),
    'liblibobs.so': {'obs_android_get_java_vm', 'obs_android_set_java_vm',
                     'obs_android_host_plugin_abi_version',
                     'obs_source_draw_async_frame', 'obs_android_screen_request_consent',
                     'obs_android_storage_open', 'obs_android_set_storage_open',
                     'gs_android_encoder_surface_create',
                     'gs_android_encoder_surface_submit', 'gs_android_external_texture_create',
                     'obs_android_get_app_context', 'obs_android_set_app_context'},
    'libobs-opengl.so': {'device_android_encoder_surface_create', 'device_android_encoder_surface_submit',
                         'device_android_external_texture_create', 'device_android_external_texture_render'},
    'android-mediacodec.so': {'obs_module_load'},
    'android-browser.so': {'obs_module_load'},
    'android-screen.so': {'obs_module_load'},
    'android-capture.so': {'obs_module_load'},
    'android-camera.so': {'obs_module_load'},
    'android-ndi.so': {'obs_module_load'},
    'obs-ffmpeg.so': {'obs_module_load'},
}
IMPORTED = {
    'android-capture.so': {'obs_source_output_video', 'obs_source_set_async_unbuffered'},
    'android-camera.so': {'obs_android_get_java_vm', 'obs_android_get_app_context',
                          'gs_android_external_texture_render_buffer_fenced'},
    'android-ndi.so': {'obs_android_get_java_vm', 'obs_android_get_app_context'},
    'obs-ffmpeg.so': {'obs_android_get_java_vm', 'obs_android_storage_open'},
    'libobs_arm64-v8a.so': {'obs_android_set_java_vm', 'obs_android_set_app_context',
                           'obs_android_set_storage_open'},
    'android-screen.so': {'obs_android_screen_request_consent', 'obs_android_screen_open_dev_settings',
                          'obs_source_draw_async_frame', 'obs_android_get_java_vm', 'obs_android_get_app_context',
                          'AImageReader_acquireNextImageAsync', 'gs_android_external_texture_render_buffer_fenced'},
    'android-mediacodec.so': {'gs_android_encoder_surface_create', 'gs_android_encoder_surface_submit'},
    'android-browser.so': {'obs_android_get_java_vm', 'obs_android_get_app_context',
                           'gs_android_external_texture_render_buffer_fenced'},
}
PERMISSIONS = {'android.permission.INTERNET', 'android.permission.RECORD_AUDIO', 'android.permission.CAMERA',
               'android.permission.SYSTEM_ALERT_WINDOW',
               'android.permission.FOREGROUND_SERVICE', 'android.permission.FOREGROUND_SERVICE_MEDIA_PROJECTION'}
CLASSES = (b'Lcom/obsproject/studio/ObsCodecCapabilities;', b'Lcom/obsproject/studio/ObsBrowserHost;',
           b'Lcom/obsproject/studio/ObsStorageHost;', b'Lcom/obsproject/studio/ObsProjectionHost;',
           b'Lcom/obsproject/studio/ObsProjectionConsentActivity;', b'Lcom/obsproject/studio/ObsProjectionAudio;',
           b'Lcom/obsproject/studio/ObsProjectionSession;',
           b'Lcom/obsproject/studio/ObsCameraHost;',
           b'Lcom/obsproject/studio/ObsForegroundService;', b'Lcom/obsproject/studio/ObsFloatingControlsHost;',
           b'Lcom/obsproject/studio/ObsBaseTileService;', b'Lcom/obsproject/studio/ObsRecordTileService;',
           b'Lcom/obsproject/studio/ObsStreamTileService;', b'Lcom/obsproject/studio/ObsReplayTileService;',
           b'Lcom/obsproject/studio/ObsFloatingTileService;', b'Lcom/obsproject/studio/ObsShortcutDispatchActivity;',
           b'Lcom/obsproject/studio/ObsNdiHost;', b'Lcom/obsproject/studio/ObsNdiRuntimeInstaller;',
           b'Lcom/obsproject/studio/ObsPluginInstaller;', b'Lcom/obsproject/studio/ObsUsbAudioMatcher;',
           b'Lcom/obsproject/studio/ObsUiVsyncDriver;')
QUICK_CONTROL_DEX_SYMBOLS = (
    b'nativeOnNotificationAction', b'setNativeActionReady', b'setQuickActionsEnabled',
    b'setAppForeground', b'needsRetry', b'postBackgroundAlert',
    b'canDrawOverlays', b'requestOverlayPermission', b'syncState', b'shutdown',
)
QT_PLATFORM_PATCH_MARKERS = (
    (b'Accessibility query timed out waiting for Qt', 'Qt platform plugin is missing the accessibility patch'),
    (b'IME call timed out waiting for Qt', 'Qt platform plugin is missing the IME/drag deadlock-protector patch'),
    (b'QAndroidRhiBackingStore: Failed to build graphics pipeline',
     'Qt platform plugin is missing the partial backingstore patch'),
    (b'OBS-rhi-bs',
     'Qt platform plugin is missing the zero-copy/scroll backingstore telemetry patch'),
    (b'QAndroidPlatformWindow::setVisible: platform window destroyed during event flush',
     'Qt platform plugin is missing the setVisible re-entrancy UAF patch'),
    (b'setDensity',
     'Qt platform plugin is missing the runtime screen density DPR sync patch'),
)
QT_DEX_PATCH_MARKERS = (
    b'm_lastShownFocusGeneration',
    b'dismissEditingHandles',
    b'reportReadySize',
    b'hideLandscapeStatusBar',
    b'setDecorSafeAreaAnimationListener',
    b'setPendingImeAnimationEndListener',
    b'm_decorRef',
    b'm_safeMarginsPreDrawListener',
    b'm_updatePosted',
    b'notifyFocusObjectChanged',
    b'safeMimePairCount',
    b'm_subscribedEventTypes',
    b'm_pendingRootInvalidation',
    b'm_pendingScrollViewIds',
    b'm_touchExplorationListener',
)


def load_plugin_bundle_module():
    path = Path(__file__).with_name('android-plugin-bundle.py')
    spec = importlib.util.spec_from_file_location('android_plugin_bundle', path)
    if not spec or not spec.loader:
        raise RuntimeError(f'Cannot load {path}')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run_tool(argv):
    completed = subprocess.run([str(x) for x in argv], capture_output=True, encoding='utf-8', errors='replace', check=True)
    return completed.stdout


def parse_int_expr(expr: str) -> int:
    expr = expr.strip()
    m = re.fullmatch(r'(\d+)\s*<<\s*(\d+)', expr)
    if m:
        return int(m.group(1)) << int(m.group(2))
    return int(expr, 0)


def check_quick_action_contract(repo_root: Path):
    """Verify C++ and Java quick-action codes and status flag bits stay in lockstep."""
    hpp = repo_root / 'obs-studio/frontend/widgets/OBSAndroidKeepAlive.hpp'
    java = repo_root / 'obs-studio/frontend/cmake/android/java/com/obsproject/studio/ObsForegroundService.java'
    if not hpp.is_file() or not java.is_file():
        return []
    hpp_text = hpp.read_text(encoding='utf-8')
    java_text = java.read_text(encoding='utf-8')
    cpp_flags = {m.group(1): parse_int_expr(m.group(2))
                 for m in re.finditer(r'\bOBS_ANDROID_NOTIF_FLAG_([A-Z0-9_]+)\s*=\s*([^,;\n]+)', hpp_text)}
    java_flags = {m.group(1): parse_int_expr(m.group(2))
                  for m in re.finditer(r'\bACTION_FLAG_([A-Z0-9_]+)\s*=\s*([^;]+);', java_text)}
    cpp_actions = {m.group(1): parse_int_expr(m.group(2))
                   for m in re.finditer(r'\bOBS_ANDROID_NOTIF_ACTION_([A-Z0-9_]+)\s*=\s*([^,;\n]+)', hpp_text)}
    java_actions = {m.group(1): parse_int_expr(m.group(2))
                    for m in re.finditer(r'\bACTION_(?!FLAG_)([A-Z0-9_]+)\s*=\s*([^;]+);', java_text)}
    problems = []
    if not cpp_flags or cpp_flags != java_flags:
        problems.append(f'quick-action flag bit mismatch between C++ ({cpp_flags}) and Java ({java_flags})')
    if not cpp_actions or cpp_actions != java_actions:
        problems.append(f'quick-action code mismatch between C++ ({cpp_actions}) and Java ({java_actions})')
    return problems


def check_raw_touch_jni_contract(repo_root: Path):
    """Verify per-View ObsDisplayHost raw touch JNI boundary has a single View-scoped C++ wrapper."""
    frontend = repo_root / 'obs-studio/frontend'
    java = frontend / 'cmake/android/java/com/obsproject/studio/ObsDisplayHost.java'
    if not frontend.is_dir() or not java.is_file():
        return []
    problems = []
    raw_callers = []
    for path in sorted(frontend.rglob('*.cpp')):
        txt = path.read_text(encoding='utf-8', errors='ignore')
        if 'getLastRawX' in txt or 'getLastRawY' in txt or 'attachRawTouchTracker' in txt:
            rel = path.relative_to(frontend).as_posix()
            raw_callers.append(rel)
            if re.search(r'"getLastRaw[XY]"\s*\)', txt):
                problems.append(f'{rel}: stale 0-arg ObsDisplayHost.getLastRawX/Y JNI call')
    if raw_callers != ['widgets/OBSAndroidDisplay.cpp']:
        problems.append(f"raw touch JNI callers must be ['widgets/OBSAndroidDisplay.cpp'], got {raw_callers}")
    java_text = java.read_text(encoding='utf-8')
    for sig in ('getLastRawX(final View view)', 'getLastRawY(final View view)'):
        if sig not in java_text:
            problems.append(f'ObsDisplayHost.java missing View-scoped JNI method: {sig}')
    return problems


def check_qt_runtime_patches(apk: ZipFile, dex: list[bytes]) -> list[str]:
    """Reject APKs that accidentally package the pristine Qt Android runtime."""
    problems = []
    platform_entry = 'lib/arm64-v8a/libplugins_platforms_qtforandroid_arm64-v8a.so'
    if platform_entry not in apk.namelist():
        problems.append(f'missing Qt Android platform plugin ({platform_entry})')
    else:
        platform = apk.read(platform_entry)
        for marker, message in QT_PLATFORM_PATCH_MARKERS:
            if marker not in platform:
                problems.append(message)
    for marker in QT_DEX_PATCH_MARKERS:
        if not any(marker in blob for blob in dex):
            problems.append('Android Qt runtime DEX patch missing: ' + marker.decode())
    return problems


def missing_notification_locales(aapt, apk, android_source):
    expected = {path.parent.name.removeprefix('values-')
                for path in (android_source / 'res').glob('values-*/strings.xml')}
    if not expected:
        return set()
    aapt2 = aapt.with_name('aapt2' + aapt.suffix)
    dump = run_tool([aapt2, 'dump', 'resources', apk])
    entry = re.search(r'^\s*resource 0x[0-9a-f]+ string/obs_keepalive_notification_text\n(.*?)(?=^\s*resource |\Z)',
                      dump, re.MULTILINE | re.DOTALL)
    packaged = set(re.findall(r'^\s*\(([^)]+)\)', entry[1], re.MULTILINE)) if entry else set()
    return expected - packaged


def dynamic_symbols(text):
    defined, undefined = set(), set()
    for line in text.splitlines():
        fields = line.split()
        if len(fields) < 8 or not fields[0].endswith(':') or not fields[0][:-1].isdigit():
            continue
        name = fields[7].split('@', 1)[0]
        (undefined if fields[6] == 'UND' else defined).add(name)
    return defined, undefined


def check_elf_header(data):
    # EI_CLASS=2 (64-bit), EI_DATA=1 (little endian), e_machine=183 (AArch64).
    return len(data) >= 20 and data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1 and struct.unpack_from('<H', data, 18)[0] == 183


def load_toolchain_versions():
    env_file = Path(__file__).with_name('toolchain-versions.env')
    versions = {}
    if env_file.is_file():
        for raw in env_file.read_text(encoding='utf-8').splitlines():
            line = raw.strip()
            if line and not line.startswith('#') and '=' in line:
                k, v = line.split('=', 1)
                versions[k.strip()] = v.strip()
    return versions


def _version_sort_key(name: str):
    return tuple(int(part) if part.isdigit() else part.lower() for part in re.split(r'(\d+)', name))


def default_sdk_dir(tools_root: Path, build_tools: str = '') -> Path:
    aapt_name = 'aapt.exe' if os.name == 'nt' else 'aapt'
    for env_var in ('ANDROID_SDK_ROOT', 'ANDROID_HOME'):
        sdk_env = os.environ.get(env_var)
        if sdk_env:
            candidate = Path(sdk_env)
            if build_tools:
                if (candidate / 'build-tools' / build_tools / aapt_name).is_file():
                    return candidate
            elif (candidate / 'build-tools').is_dir() and (candidate / 'platforms').is_dir():
                return candidate
    return tools_root / 'android-sdk'


def _ndk_revision_matches(ndk_dir: Path, major: str) -> bool:
    props = ndk_dir / 'source.properties'
    if not props.is_file():
        return False
    if not major:
        return True
    for line in props.read_text(encoding='utf-8', errors='replace').splitlines():
        m = re.match(r'^Pkg\.Revision\s*=\s*(.+)$', line.strip())
        if m:
            return m.group(1).strip().startswith(f'{major}.')
    return False


def default_ndk_dir(tools_root: Path, ndk_version: str, build_tools: str = '') -> Path:
    m = re.match(r'^[rR]?(\d+)', ndk_version)
    major = m.group(1) if m else ''
    env_candidates = []
    for env_var in ('ANDROID_NDK_ROOT', 'ANDROID_NDK_HOME'):
        ndk_env = os.environ.get(env_var)
        if ndk_env:
            p = Path(ndk_env)
            if (p / 'source.properties').is_file():
                if _ndk_revision_matches(p, major):
                    return p
                env_candidates.append(p)
    sdk_ndk_root = default_sdk_dir(tools_root, build_tools) / 'ndk'
    sdk_candidates = []
    if sdk_ndk_root.is_dir():
        sdk_candidates = [p for p in sdk_ndk_root.iterdir() if p.is_dir() and (p / 'source.properties').is_file()]
        preferred = sorted([p for p in sdk_candidates if _ndk_revision_matches(p, major)],
                           key=lambda p: _version_sort_key(p.name), reverse=True)
        if preferred:
            return preferred[0]
    legacy = tools_root / 'ndk' / f'android-ndk-{ndk_version}'
    if (legacy / 'source.properties').is_file():
        return legacy
    if sdk_candidates:
        return sorted(sdk_candidates, key=lambda p: _version_sort_key(p.name), reverse=True)[0]
    if env_candidates:
        return env_candidates[0]
    return sdk_ndk_root / ndk_version


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('apk', type=Path, nargs='?', help='APK to verify (omit only with --source-only)')
    parser.add_argument('--source-only', action='store_true',
                        help='Run only cross-language C++/Java JNI contract checks without inspecting an APK')
    parser.add_argument('--tools-root', type=Path, default=Path(__file__).resolve().parents[2] / 'build-tools')
    parser.add_argument('--native-dir', type=Path, help='optional build tree: compare packaged libraries to built files')
    parser.add_argument('--expected-package', help='expected application ID; defaults to the source manifest package')
    parser.add_argument('--aapt', type=Path, help='path to the Android SDK aapt executable')
    parser.add_argument('--readelf', type=Path, help='path to the NDK llvm-readelf executable')
    parser.add_argument('--require-whip', action='store_true')
    parser.add_argument('--require-nondebuggable', action='store_true')
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parents[1]
    errors = []
    errors.extend(check_quick_action_contract(repo_root))
    errors.extend(check_raw_touch_jni_contract(repo_root))

    if args.source_only:
        for error in errors:
            print('FAIL:', error, file=sys.stderr)
        if not errors:
            print('PASS: Android C++/Java JNI contracts verified.')
        return 1 if errors else 0

    if not args.apk:
        parser.error('the following arguments are required: apk (unless --source-only is set)')

    versions = load_toolchain_versions()
    build_tools = versions.get('BUILD_TOOLS_VERSION', '36.0.0')
    ndk_version = versions.get('NDK_VERSION', 'r30')
    sdk = default_sdk_dir(args.tools_root, build_tools) / 'build-tools' / build_tools
    exe = '.exe' if os.name == 'nt' else ''
    host_tag = 'windows-x86_64' if os.name == 'nt' else 'linux-x86_64'
    aapt = args.aapt or sdk / f'aapt{exe}'
    readelf = args.readelf or default_ndk_dir(args.tools_root, ndk_version, build_tools) / 'toolchains' / 'llvm' / 'prebuilt' / host_tag / 'bin' / f'llvm-readelf{exe}'
    plugin_bundle = load_plugin_bundle_module()
    try:
        print('APK SHA-256:', hashlib.sha256(args.apk.read_bytes()).hexdigest())
        badging = run_tool([aapt, 'dump', 'badging', args.apk])
        if args.require_nondebuggable and re.search(r'^application-debuggable\b', badging, re.MULTILINE):
            errors.append('APK sets android:debuggable=true')
        package = re.search(r"package: name='([^']+)' versionCode='([^']+)' versionName='([^']*)'", badging)
        android_source = repo_root / 'obs-studio/frontend/cmake/android'
        manifest = ET.parse(android_source / 'AndroidManifest.xml').getroot()
        android = '{http://schemas.android.com/apk/res/android}'
        expected_package = (args.expected_package or manifest.get('package'), manifest.get(android + 'versionCode'),
                            manifest.get(android + 'versionName'))
        if not package or package.groups() != expected_package:
            errors.append(f'package name/version differs from source manifest: {expected_package}')
        for label, expected in [('sdkVersion', '29'), ('targetSdkVersion', '35')]:
            if not re.search(r"^" + label + r":'" + expected + r"'$", badging, re.MULTILINE):
                errors.append(f'{label} is not {expected}')
        if "application-icon-" not in badging:
            errors.append('missing application launcher icon')
        missing_locales = missing_notification_locales(aapt, args.apk, android_source)
        if missing_locales:
            errors.append('missing foreground notification translations: ' + ', '.join(sorted(missing_locales)))
        for permission in sorted(PERMISSIONS):
            if f"uses-permission: name='{permission}'" not in badging:
                errors.append('missing permission ' + permission)
        with ZipFile(args.apk) as apk, tempfile.TemporaryDirectory(prefix='obs-apk-check-') as tmp:
            names = apk.namelist()
            if args.require_whip and 'assets/obs-plugins/obs-webrtc.so' not in names:
                errors.append('missing bundled WHIP plugin (obs-webrtc.so)')
            if len(names) != len(set(names)):
                errors.append('APK contains duplicate ZIP entry names')
            try:
                bundled_count = plugin_bundle.verify_zip(apk)
                print(f'Verified {bundled_count} bundled Android plugins against assets/obs-plugins/MANIFEST')
            except (ValueError, KeyError) as exc:
                errors.append(f'bundled plugin manifest check failed: {exc}')
            dex = [apk.read(n) for n in names if re.fullmatch(r'classes\d*\.dex', n)]
            errors.extend(check_qt_runtime_patches(apk, dex))
            for name in CLASSES:
                if not any(name in item for item in dex):
                    errors.append('missing Java class ' + name.decode())
            for sym in QUICK_CONTROL_DEX_SYMBOLS:
                if not any(sym in item for item in dex):
                    errors.append('missing quick-control Java/JNI symbol ' + sym.decode())
            for marker in (b'onCapturedContentResize', b'rawTouchByView'):
                if not any(marker in item for item in dex):
                    errors.append('missing Java/DEX marker ' + marker.decode())
            libs = [n for n in names if (n.startswith('lib/arm64-v8a/') or n.startswith('assets/obs-plugins/')) and n.endswith('.so')]
            if not libs:
                errors.append('no arm64-v8a native libraries')
            for path in libs:
                payload = apk.read(path)
                short = path.rsplit('/', 1)[-1]
                if b'obsproject.com/logs/upload' in payload:
                    errors.append(path + ' includes the OBS log upload endpoint')
                # Prebuilt FFmpeg comes from an external dependency cache; verify required Android patches & codecs.
                if short == 'obs-ffmpeg.so':
                    if b'Output buffer width=%d height=%d stride=%d slice-height=%d' not in payload:
                        errors.append('FFmpeg MediaCodec crop and layout patch missing from APK')
                    if b'No hardware-accelerated MediaCodec video decoder found' not in payload:
                        errors.append('FFmpeg strict hardware decoder selection missing from APK')
                    if b'Display dimensions %dx%d exceed storage %dx%d' not in payload:
                        errors.append('FFmpeg libaom AV1 software decoder missing from APK')
                    if b'FFmpeg MediaCodec Java VM registered' not in payload:
                        errors.append('FFmpeg MediaCodec Java VM registration missing from APK')
                    if b'ffmpeg_x265' not in payload:
                        errors.append('OBS software HEVC encoder missing from APK')
                if short in ('liblibobs.so', 'obs-ffmpeg.so') and any(marker not in payload for marker in
                        (b'libx265 H.265 / HEVC', b'libaom AV1')):
                    errors.append(short + ' lacks compiled FFmpeg x265/AOM encoders')
                digest = hashlib.sha256(payload).hexdigest()
                print(f'{path} SHA-256 {digest}')
                if not check_elf_header(payload):
                    errors.append(path + ' is not little-endian AArch64 ELF64')
                if args.native_dir:
                    # Qt/runtime binaries and optional prebuilt libndi.so come from SDKs.
                    # Project binaries must match a fresh compiler output, never a packaging cache.
                    external = short.startswith(('libQt', 'libplugins_')) or short in ('libc++_shared.so', 'libndi.so')
                    if not external:
                        candidates = [p for p in args.native_dir.rglob(short) if p.is_file()
                                      and not any(part in ('android-build', 'android-package-source', 'rundir')
                                                  for part in p.relative_to(args.native_dir).parts)]
                        if not candidates:
                            errors.append(path + ' has no authoritative compiler output')
                        else:
                            strip = readelf.with_name('llvm-strip' + readelf.suffix)
                            matched = False
                            for index, candidate in enumerate(candidates):
                                if hashlib.sha256(candidate.read_bytes()).hexdigest() == digest:
                                    matched = True
                                    break
                                normalized = Path(tmp) / f'current-{index}-{short}'
                                run_tool([strip, '--strip-unneeded', '-o', normalized, candidate])
                                if hashlib.sha256(normalized.read_bytes()).hexdigest() == digest:
                                    matched = True
                                    break
                            if not matched:
                                errors.append(path + ' differs from authoritative compiler output (including fresh strip)')
                if path.startswith('assets/obs-plugins/'):
                    temp_plug = Path(tmp) / f'plug-{short}'
                    temp_plug.write_bytes(payload)
                    dyn_out = run_tool([readelf, '-d', temp_plug])
                    needed = re.findall(r'\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]', dyn_out)
                    ndk_system = {
                        'libc.so', 'libm.so', 'libdl.so', 'liblog.so', 'libz.so', 'libandroid.so',
                        'libEGL.so', 'libGLESv2.so', 'libGLESv3.so', 'libmediandk.so', 'libcamera2ndk.so',
                        'libaaudio.so', 'libOpenSLES.so', 'libjnigraphics.so', 'libnativewindow.so',
                    }
                    for dep in needed:
                        if dep not in ndk_system and f'lib/arm64-v8a/{dep}' not in names:
                            errors.append(f'{path} requires {dep}, which is missing from lib/arm64-v8a/')
                if short not in REQUIRED:
                    continue
                temp = Path(tmp) / short
                temp.write_bytes(payload)
                symbols, undefined = dynamic_symbols(run_tool([readelf, '--dyn-syms', '--wide', temp]))
                missing = REQUIRED[short] - symbols
                if missing:
                    errors.append(f'{short} missing exported symbols: {", ".join(sorted(missing))}')
                missing_imports = IMPORTED.get(short, set()) - undefined
                if missing_imports:
                    errors.append(f'{short} missing expected dynamic imports: {", ".join(sorted(missing_imports))}')
            for name in REQUIRED:
                if f'lib/arm64-v8a/{name}' not in names and f'assets/obs-plugins/{name}' not in names:
                    errors.append('missing arm64 library ' + name)
    except (OSError, ET.ParseError, BadZipFile, subprocess.CalledProcessError) as exc:
        print('FAIL: cannot inspect APK:', exc, file=sys.stderr)
        return 2
    for error in errors:
        print('FAIL:', error)
    if not errors:
        print('PASS: APK structure, Qt runtime patches, plugin manifest, JNI contracts, and ELF symbols checked.')
    print('This is not a runtime, hardware-encoding, streaming or security test.')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
