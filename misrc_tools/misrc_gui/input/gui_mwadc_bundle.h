/*
 * MISRC GUI - mwadc_ffi.dll bundled inside MISRC.exe (Windows).
 *
 * The Windows release is a single MISRC.exe (the in-app updater installs the
 * first file of the release zip, older installed updaters included), so the
 * Magewell driver DLL travels inside it as an RCDATA resource (meson
 * -Dmwadc_dll=<path>, built by CI from the MISRC-ci-cache prebuilt).
 *
 * gui_mwadc_bundle_preload() extracts it once per DLL build to
 * %LOCALAPPDATA%\MISRC-GUI\mwadc\<content hash>\mwadc_ffi.dll and loads it
 * from there. gui_mwadc.c (mirrored from JonasCz/mwadc, unmodified) then
 * calls LoadLibraryW(L"mwadc_ffi.dll"), which returns the module already
 * loaded under that name. A mwadc_ffi.dll next to the exe (developer builds,
 * where meson builds it with cargo) wins: nothing is extracted then.
 */

#ifndef GUI_MWADC_BUNDLE_H
#define GUI_MWADC_BUNDLE_H

// 1 = the bundled DLL is loaded, 0 = nothing to do (no bundle, or a DLL next
// to the exe), -1 = the bundled DLL could not be extracted or loaded (logged).
// Call before the first device enumeration. Idempotent.
int gui_mwadc_bundle_preload(void);

// --smoke-test: preload and check the DLL's API version. Returns 0 when it
// loads with the expected API, or when nothing is bundled unless the
// environment sets MISRC_SMOKE_REQUIRE_MWADC=1 (CI); else 1.
int gui_mwadc_bundle_smoke_test(void);

#endif /* GUI_MWADC_BUNDLE_H */
