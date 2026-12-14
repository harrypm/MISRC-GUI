/*
 * MISRC GUI - builds the Magewell backend (gui_mwadc.c) on Linux and macOS.
 *
 * gui_mwadc.c is mirrored unmodified from https://github.com/JonasCz/mwadc
 * (misrc-gui/) and is Windows code: it declares the few Win32 calls it makes
 * (LoadLibraryW, GetProcAddress, SRW locks) itself, with __declspec and
 * __stdcall. Defined away here, those declarations become plain externs that
 * gui_device_sim.c implements: LoadLibraryW("mwadc_ffi.dll") returns the
 * device simulator, and returns nothing at all unless --simulate-device asked
 * for a Magewell card, so without the flag no Magewell device is listed.
 *
 * This file is MISRC-owned; do not edit gui_mwadc.c here (see
 * third_party/mwadc/CLAUDE.md).
 */

#if defined(_WIN32)
#error "Windows builds compile gui_mwadc.c directly"
#endif

#ifndef __declspec
#define __declspec(x)
#endif
#ifndef __stdcall
#define __stdcall
#endif

#include "gui_mwadc.c"
