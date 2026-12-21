#!/usr/bin/env python3
"""raylib 5.5 web: keep GLFW's window size in step with the canvas on resize.

With FLAG_WINDOW_RESIZABLE, rcore_web.c's EmscriptenResizeCallback resizes
the canvas to the browser window but leaves Emscripten's GLFW at the size of
InitWindow(). GLFW scales mouse coordinates by its own window size over the
canvas's CSS size, so every click lands at the wrong place (seen in the MISRC
GUI: a click at 398,69 arrived at 354,55 with a 1425x720 InitWindow on a
1600x900 page). Telling GLFW the new size fixes the scaling. Idempotent.

    python3 raylib-web-resize.py <raylib-source-dir>
"""
import pathlib
import sys

MARK = '/* misrc-web: glfw size follows canvas */'
path = pathlib.Path(sys.argv[1]) / 'src' / 'platforms' / 'rcore_web.c'
text = path.read_text()
if MARK not in text:
    old = '''    emscripten_set_canvas_element_size("#canvas", width, height);

    SetupViewport(width, height); // Reset viewport and projection matrix for new size'''
    new = '''    emscripten_set_canvas_element_size("#canvas", width, height);
    glfwSetWindowSize(platform.handle, width, height); ''' + MARK + '''

    SetupViewport(width, height); // Reset viewport and projection matrix for new size'''
    if text.count(old) != 1:
        sys.exit(f'{path}: resize callback not found as expected')
    path.write_text(text.replace(old, new))
