# Mobile touch: panel focus, panel-only pinch, tap-to-hide OSD

## Request (harrypm, 2026-12-03)

> lets fix pinch and zoom in pannels for mobile if you dubble tap on a pannel
> pinch controls are disabled for all but the pannel, if a pannel is full
> screen this is automatic until tapped out this also allows tap to hide OSD
> features to work properly this should apply to both android and IOS versions

Decisions (asked, answered):

- Pinch on a focused panel: **Both**. Panels whose scroll wheel zooms them
  (Scope, FFT, Spectro, Hi-Fi) get that zoom; the others (Video, WFM,
  Vectorscope, Histogram, Demod) are magnified.
- Leaving focus in the split view: **tap outside the panel**.
- iOS: **main + port to the IOS-Support branch**.

## The problem it fixes

The touch viewport (`core/gui_android_viewport.h`) held every tap for
0.30 s and used a double tap to reset the whole-screen zoom. A panel's own
double-click (Video panel OSD / controls hide, WFM / Vectorscope chrome
hide: 350 ms, 6 px) therefore never saw two clicks, so tap-to-hide OSD
could not work on a phone, and a pinch anywhere always zoomed the whole UI.

## Behaviour

Unfocused (as before):
- two fingers pinch / pan the whole screen; one finger pans it when zoomed;
- Android: a single tap is delivered after 0.30 s (a second tap can still
  make a double tap); iOS: delivered at once (no 300 ms wait, 2026-11-08);
- **double tap on a panel: focuses that panel** (the second tap is not a
  click); double tap elsewhere: resets the whole-screen zoom.

Focused (double-tapped panel, or the full-screen panel automatically):
- whole-screen pinch / pan is off;
- pinch inside the panel: own-zoom panels get one scroll step per x1.10 of
  pinch at the pinch midpoint (pinch out = zoom in); other panels are
  magnified (up to x6, one finger pans the magnified picture);
- taps inside the panel are delivered at once; a second tap within 350 ms
  and 42 px is snapped onto the first, so the panel's 6 px double-click
  sees one spot - **double tap hides / shows the OSD**;
- a tap outside the panel ends focus (that tap is not a click);
- the full-screen panel stays focused until full screen is left (exit
  button / Back); its exit button and the grid's full-screen button are
  drawn unmagnified and registered as overlays, so taps on them still hit
  while the panel is magnified.
- Log: `[TOUCH] panel focus: CHA left` / `[TOUCH] panel focus: off`
  (logcat; iOS also writes FOCUS / UNFOCUS / TAP to `misrc_input.log`).

## Code

- `core/gui_touch_focus_logic.h` - the gesture decisions, pure C (no
  raylib); shared verbatim with the IOS-Support branch.
- `test/gui_touch_focus_test.c` (`gui_touch_focus` meson test) - focus by
  double tap, panel-only pinch (magnify + own zoom), immediate taps and the
  double-tap snap, tap-out, full screen, overlays, iOS immediate taps,
  touch_scale thresholds. Mutation-checked: removing the snap, the focus,
  the tap-out, the own-zoom path or the "whole-screen pinch off while
  focused" rule each fails it.
- `core/gui_android_viewport.h` - feeds raylib touch input to the logic,
  maps the pointer (magnify inverse for taps on the focused panel), keeps
  the drawn-panel lists, and draws the magnified panel through its own
  render texture at native resolution (pop-out style: sharp, clipped;
  phosphor passes return into it via `phosphor_rt_set_outer_target`).
- `visualization/gui_panel.c` - grid panels register (slot = channel x 2 +
  side, canvas rect, own zoom) and draw inside the magnify;
  `panel_touch_dispatch()` sends own-zoom pinch steps to `handle_scroll`.
- `visualization/gui_popout.c` - the full-screen panel registers as the
  automatic focus, draws inside the magnify, registers its buttons as
  overlays.
- `ui/clay_renderer_raylib.c` - `clay_raylib_scissor_active`, so the
  magnify pass can suspend / restore Clay's clip around its texture pass.
- `core/misrc_gui.c` - `panel_touch_dispatch()` after the gesture update;
  the viewport implementation is compiled for `__ANDROID__ || MISRC_IOS`.

## Verification so far

- `gui_touch_focus_test`: all checks pass (main and IOS-Support).
- Desktop build (touch code compiled out) builds and draws normally.
- Touch code compiled with `-DMISRC_IOS -fsyntax-only` using the real build
  flags: misrc_gui.c, gui_panel.c, gui_popout.c, clay_renderer_raylib.c,
  gui_ui.c clean (main); misrc_gui.c, gui_panel.c, gui_phosphor_rt.c,
  clay_renderer_raylib.c, gui_ui.c clean (IOS-Support).
- **Not yet run on a device** (Android APK from CI, iOS build on macOS).
