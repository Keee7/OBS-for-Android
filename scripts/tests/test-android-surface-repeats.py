#!/usr/bin/env python3
"""Exercise Android preview pacing, GPU queue and MediaCodec repeat decisions on the host."""
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2] / "obs-studio"


def statement(source, prefix):
    start = source.index(prefix)
    return source[start:source.index(";", start) + 1]


def main():
    gpu = (ROOT / "libobs/obs-video-gpu-encode.c").read_text(encoding="utf8")
    codec = (ROOT / "plugins/android-mediacodec/android-mediacodec.c").read_text(encoding="utf8")
    decisions = "\n".join([
        statement(gpu, "const bool backlogged_repeat ="),
        statement(gpu, "const bool use_fenced ="),
        statement(gpu, "tex.android_backlogged_repeat ="),
        statement(codec, "const bool stale_repeat ="),
        statement(codec, "const bool shed ="),
    ])
    test = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include "android-preview.h"

static void check_preview(void)
{
    const uint64_t interval = 1000000000 / 120;
    struct android_preview_pacing p = {0};
    uint64_t now = 0;
    /* Neither lag without slow presents nor slow presents without lag
     * should reduce the preview rate. */
    for (unsigned i = 0; i < 48; i++, now += interval) {
        assert(!android_preview_skip(&p, true, interval, now, i < 24 ? i : 24));
        android_preview_presented(&p, interval, i < 24 ? 100 : interval);
    }
    for (unsigned i = 0; i < 4; i++, now += interval) {
        assert(!android_preview_skip(&p, true, interval, now, 24 + i));
        android_preview_presented(&p, interval, interval);
    }
    const uint64_t start = now;
    for (unsigned i = 0; i < 16; i++, now += interval) {
        bool skip = android_preview_skip(&p, true, interval, now, 28);
        assert(skip == (i % 2 == 0));
        if (!skip)
            android_preview_presented(&p, interval, 100);
    }
    struct android_preview_pacing throttled = p;
    for (unsigned i = 0; i < 8; i++)
        assert(!android_preview_skip(&p, true, interval, now + i * interval, 38 + i));
    p = throttled;
    assert(!android_preview_skip(&p, true, interval, start + 5000000000ULL, 28));
    assert(!p.retry_ns && !p.samples);
    p = throttled;
    assert(!android_preview_skip(&p, false, interval, now, 28));
    assert(!p.retry_ns);
    p = throttled;
    assert(!android_preview_skip(&p, true, 1000000000 / 60, now, 28));
    assert(!p.retry_ns);
}

struct sample {
    bool produced, consumed;
    size_t waiting;
    int readers, divisor;
    bool group, started;
    int pts;
    bool raw, overloaded;
};

static int decide(struct sample s)
{
    struct { bool android_produced_sync, android_consumed_sync; } tf = {s.produced, s.consumed};
    struct { struct { size_t size; } gpu_encoder_queue; } queue = {{s.waiting * sizeof(tf)}}, *video = &queue;
    struct { int num; } encoders = {s.readers};
    struct { int frame_rate_divisor; bool encoder_group, first_received; } enc = {s.divisor, s.group, s.started}, *encoder = &enc;
    struct { bool android_backlogged_repeat; } tex, *input = s.raw ? NULL : &tex;
    struct { int keyint_pts; } codec = {240}, *e = &codec;
    const int pts = s.pts;
    const bool overloaded = s.overloaded;
    DECISIONS
    return use_fenced | (stale_repeat << 1) | (shed << 2);
}

int main(void)
{
    check_preview();
    enum { FENCED = 1, STALE = 2, SHED = 4 };
    const struct sample repeat = {.consumed = true, .waiting = 3, .readers = 1,
                                  .divisor = 1, .started = true, .pts = 1};
    assert(decide(repeat) == (FENCED | STALE | SHED));

    struct sample fresh = repeat;
    fresh.consumed = false;
    assert(decide(fresh) == 0);
    fresh.produced = true;
    assert(decide(fresh) == FENCED);
    fresh.overloaded = true;
    assert(decide(fresh) == (FENCED | SHED));

#define CHECK(field, value, expected) do { \
    struct sample frame = repeat;          \
    frame.field = value;                   \
    assert(decide(frame) == (expected));   \
} while (0)
    CHECK(waiting, 2, FENCED);
    CHECK(readers, 2, 0);
    CHECK(divisor, 2, FENCED);
    CHECK(group, true, FENCED);
    CHECK(started, false, FENCED);
    CHECK(pts, 0, FENCED);
    CHECK(pts, 240, FENCED);
    CHECK(raw, true, FENCED);
    CHECK(overloaded, true, FENCED | SHED);
}
"""
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise SystemExit("A C compiler is required")
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "test.c"
        exe = src.with_suffix(".exe")
        src.write_text(test.replace("DECISIONS", decisions), encoding="utf8")
        subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "libobs"),
                        str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    print("Android preview pacing and Surface repeat decisions passed")


if __name__ == "__main__":
    main()
