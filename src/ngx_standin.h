#pragma once
#include <windows.h>
namespace fgvk {
// Stand-in NGX core for PCs without NVIDIA's driver (AMD/Intel). RDR2 looks for nvngx.dll beside
// RDR2.exe before the driver's copy; the stand-in answers that lookup with this ASI, reports DLSS
// as available, and the game's DLSS evaluate records the FidelityFX SDK upscaler instead.
// INI NgxStandin: Auto (default: only without an NVIDIA GPU), On, Off, Test (On + the driver's
// NGX registry key hidden from RDR2.exe, to reproduce an AMD PC on an NVIDIA one).
bool InstallNgxStandin(HMODULE self);
bool NgxStandinActive();
HMODULE NgxStandinModule();
// The stand-in's export for name, or nullptr. Every request is logged once.
FARPROC NgxStandinProc(const char* name);
}
