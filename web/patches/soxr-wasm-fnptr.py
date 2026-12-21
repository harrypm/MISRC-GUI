#!/usr/bin/env python3
"""Make soxr 0.1.3's callback tables call-compatible for WebAssembly.

soxr keeps its FFT and resampler entry points in `fn_t` tables and calls them
through casts to other function types. Native ABIs tolerate a callee with
fewer parameters or an unused return value; WebAssembly checks the exact type
of every indirect call and traps ("function signature mismatch"). This gives
each table slot a function of exactly the type it is called with (see
src/rdft_t.h and the resampler_* macros in src/soxr.c). Idempotent.

    python3 soxr-wasm-fnptr.py <soxr-source-dir>
"""
import pathlib
import sys

MARK = '/* misrc-web: wasm call types */'


def patch(path, edits):
    text = path.read_text()
    if MARK in text:
        return
    for old, new in edits:
        if text.count(old) != 1:
            sys.exit(f'{path}: expected one match for {old!r}, found {text.count(old)}')
        text = text.replace(old, new)
    path.write_text(MARK + '\n' + text)


def fft4g_edits(rdft, real='double'):
    return [
        ('static void * null(void) {return 0;}',
         'static void * null(int n) {(void)n; return 0;}'),
        ('static void nothing(void) {}',
         'static void nothing(void * p) {(void)p;}\n'
         'static void nothing4(int n, void * a, void * b, void * c) {(void)n; (void)a; (void)b; (void)c;}'),
        (f'static void forward (int length, void * setup, {real} * H) {{{rdft}(length,  1, H); (void)setup;}}',
         f'static void forward (int length, void * setup, void * H, void * scratch) {{{rdft}(length,  1, H); (void)setup; (void)scratch;}}'),
        (f'static void backward(int length, void * setup, {real} * H) {{{rdft}(length, -1, H); (void)setup;}}',
         f'static void backward(int length, void * setup, void * H, void * scratch) {{{rdft}(length, -1, H); (void)setup; (void)scratch;}}'),
        ('  (fn_t)multiplier,\n  (fn_t)nothing,', '  (fn_t)multiplier,\n  (fn_t)nothing4,'),
    ]


def main():
    src = pathlib.Path(sys.argv[1]) / 'src'
    patch(src / 'fft4g32.c', fft4g_edits('lsx_safe_rdft_f'))  # spelled double * there too
    patch(src / 'fft4g64.c', fft4g_edits('lsx_safe_rdft'))
    patch(src / 'vr32.c', [
        ('typedef void (* fn_t)(void);\nfn_t _soxr_vr32_cb[] = {',
         'static void vr_process_v(rate_t * p, size_t olen) {(void)vr_process(p, (int)olen);}\n'
         'typedef void (* fn_t)(void);\nfn_t _soxr_vr32_cb[] = {'),
        ('  (fn_t)vr_process,', '  (fn_t)vr_process_v,'),
    ])


if __name__ == '__main__':
    main()
