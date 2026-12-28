#!/usr/bin/env python3
"""Produce an isolated Qt 6.12 Android jar with OBS runtime fixes.

Both the input Qt installation and the qtbase source tree are read only.
Run after androiddeployqt has staged its jar and before Gradle builds the APK;
replace only that staged copy.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

PATCH_DIR = Path(__file__).resolve().parent
JAVA_REL_DIR = Path('src/android/jar/src/org/qtproject/qt/android')
JAVA_PATCHES = (
    ('QtAccessibilityDelegate.java', PATCH_DIR / 'qt-6.12.1-accessibility-delegate.patch'),
    ('QtActivityDelegate.java', PATCH_DIR / 'qt-6.12.1-activity-delegate.patch'),
    ('QtInputDelegate.java', PATCH_DIR / 'qt-6.12.1-ime.patch'),
    ('QtRootLayout.java', PATCH_DIR / 'qt-6.12.1-root-layout.patch'),
    ('QtWindow.java', PATCH_DIR / 'qt-6.12.1-window-lifecycle.patch'),
    ('QtWindowInsetsController.java', PATCH_DIR / 'qt-6.12.1-window-insets.patch'),
    ('QtDragManager.java', PATCH_DIR / 'qt-6.12.1-drag-null-mime.patch'),
)
QT_VERSION = '6.12.1'
ORIGINAL_CLASS_HASHES = {
    'org/qtproject/qt/android/QtAccessibilityDelegate.class': '339c32fa531a7b65e52ac0bbca41544819330d05a4b60fd0d9511dcaace72ebb',
    'org/qtproject/qt/android/QtActivityDelegate.class': '3d3e3932db6b8bab735c735f896cc4c9d62bf45377132414ec7f348c42d96c2d',
    'org/qtproject/qt/android/QtWindow.class': '6325b648e6364b524455adb1932ff995ba7471a03daf0097e7a774e0b0af5a23',
    'org/qtproject/qt/android/QtInputDelegate.class': '9927ee326c4065db977ed74e4e23ae38e16f45c9b83fd3fa303768c773f7f067',
    'org/qtproject/qt/android/QtRootLayout.class': '9d803c6f7c0f3b01d72ccac5061e6c6c06177b55d17ce14be40bcd2f9c737b25',
    'org/qtproject/qt/android/QtWindowInsetsController.class': 'f46c2fdb6b4049823359240b7676703d6e9a714f196b559deaaf7666ac7d7bfd',
    'org/qtproject/qt/android/QtDragManager.class': '0a0df4d712f832cb9073579a181c894afc56d4ad785def5d0203d4cb894018ad',
}
CLASS_PREFIXES = tuple(name.removesuffix('.class') for name in ORIGINAL_CLASS_HASHES)


def matches_patched_class(entry_name: str) -> bool:
    if not entry_name.endswith('.class'):
        return False
    return any(entry_name == f'{prefix}.class' or entry_name.startswith(f'{prefix}$')
               for prefix in CLASS_PREFIXES)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qt-version', required=True)
    parser.add_argument('--jar', required=True, type=Path)
    parser.add_argument('--qtbase-src', required=True, type=Path)
    parser.add_argument('--android-jar', required=True, type=Path)
    parser.add_argument('--javac', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if args.qt_version != QT_VERSION:
        parser.error(f'this patch is limited to Qt {QT_VERSION}')
    if args.jar.resolve() == args.output.resolve():
        parser.error('output must differ from the input jar')
    upstream_java_dir = args.qtbase_src / JAVA_REL_DIR
    for name, patch in JAVA_PATCHES:
        if not (upstream_java_dir / name).is_file():
            parser.error(f'missing upstream Qt Java source: {upstream_java_dir / name}')
        if not patch.is_file():
            parser.error(f'missing Qt Java patch: {patch}')
    with zipfile.ZipFile(args.jar) as jar:
        for name, expected in ORIGINAL_CLASS_HASHES.items():
            if hashlib.sha256(jar.read(name)).hexdigest() != expected:
                parser.error(f'{name} does not match the pinned Qt {QT_VERSION} binary')
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='obs-qt-ime-', dir=args.output.parent) as tmp:
            tmp = Path(tmp)
            src_root = tmp / 'qtbase'
            java_dir = src_root / JAVA_REL_DIR
            java_dir.mkdir(parents=True)
            for name, _ in JAVA_PATCHES:
                shutil.copyfile(upstream_java_dir / name, java_dir / name)
            subprocess.run(['git', 'init', '-q'], cwd=src_root, check=True)
            subprocess.run(
                ['git', '-c', 'core.autocrlf=false', '-c', 'core.longpaths=true', 'apply',
                 *(str(patch) for _, patch in JAVA_PATCHES)],
                cwd=src_root, check=True,
            )
            classes = tmp / 'classes'
            classes.mkdir()
            subprocess.run([str(args.javac), '-encoding', 'UTF-8', '-source', '17', '-target', '17',
                            '-classpath', os.pathsep.join((str(args.jar.resolve()), str(args.android_jar.resolve()))),
                            '-d', str(classes), *(str(java_dir / name) for name, _ in JAVA_PATCHES)], check=True)
            replacements = {p.relative_to(classes).as_posix(): p.read_bytes()
                            for p in classes.rglob('*.class')
                            if matches_patched_class(p.relative_to(classes).as_posix())}
            if not set(ORIGINAL_CLASS_HASHES).issubset(replacements):
                raise RuntimeError('javac did not produce all patched Qt classes')
            output = tmp / 'Qt6Android.jar'
            with zipfile.ZipFile(output, 'w') as patched:
                for entry in jar.infolist():
                    if matches_patched_class(entry.filename):
                        continue
                    patched.writestr(entry, jar.read(entry.filename))
                for name, data in sorted(replacements.items()):
                    patched.writestr(name, data, compress_type=zipfile.ZIP_DEFLATED)
            os.replace(output, args.output)
    print('Created patched Qt jar:', args.output)


if __name__ == '__main__':
    main()
