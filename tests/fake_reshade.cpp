// A stand-in for ReShade's d3d9.dll (6.8.0), for tests/test_adopt.cpp's "reshade" runs: what ReShade does to the
// IDirect3D9 it hands out (its source/d3d9/d3d9.cpp and source/hook_manager.cpp), over the Direct3D 9 the test gives it.
//
//   i686-w64-mingw32-g++ -std=c++20 -O2 -Wall -DWIN32_LEAN_AND_MEAN -shared -static -Wl,--kill-at tests/fake_reshade.cpp
//       -o tests/build/fake_reshade.dll         (beside test_adopt.exe, which loads it from its own folder)
//
// Its Direct3DCreate9 calls on to the one the test names (FakeReShadeNext: d3d9's, or the Steam overlay's stand-in in
// front of it, as the real overlay detours d3d9's) and hooks CreateDevice (slot 16) in the vtable of the object it got
// back, as ReShade's hooks::install does: once per slot, keeping the slot's ADDRESS (&vtable[16]) and what it held.
// Its CreateDevice finds that again by the object it is called on - hooks::call(IDirect3D9_CreateDevice,
// vtable_from_instance(pD3D) + 16) - and calls it with a copy of the present parameters, as ReShade does. An object on
// another vtable than the one hooked (a private copy of it, as the proxy's Windows path gives the game's) finds
// nothing: ReShade logs "Unable to resolve hook" and calls address 0 - a crash at the game's start (two players' logs
// from RE6CabbyCodes, the same code as this mod's, 2026-12-03). The stand-in returns D3DERR_INVALIDCALL there
// instead, or, built with -DFAKE_RESHADE_CALL_NULL, calls 0 as ReShade does.
//
// It exports ReShadeVersion as ReShade does (a pointer to the version's text), and its counts for the test:
// FakeReShadeCreates (its CreateDevice called) and FakeReShadeFound (its original found and called).
#include <windows.h>
#include <d3d9.h>

extern "C" {
__declspec(dllexport) const char* ReShadeVersion = "6.8.0 (a stand-in)";  // the real one: "6.8.0"
__declspec(dllexport) volatile LONG FakeReShadeCreates = 0;
__declspec(dllexport) volatile LONG FakeReShadeFound = 0;
}

namespace {

using Create9Fn = IDirect3D9*(WINAPI*)(UINT);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                   IDirect3DDevice9**);

Create9Fn g_next = nullptr;

// hooks::install's record: the slot written (its address), what it held, what was written there.
struct Hook {
  void** target;
  void* trampoline;
  void* replacement;
};
Hook g_hooks[8];
int g_nhooks = 0;  // (the test's render thread only)

void install(void** vtable, int index, void* replacement) {
  void** const target = &vtable[index];
  for (int i = 0; i < g_nhooks; ++i)
    if (g_hooks[i].target == target) return;  // that slot hooked already
  DWORD old = 0;
  if (g_nhooks == 8 || !VirtualProtect(target, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
  g_hooks[g_nhooks++] = {target, *target, replacement};
  *target = replacement;
  VirtualProtect(target, sizeof(void*), old, &old);
}

// hooks::call: the original of the hook with this replacement in this slot - or nothing.
void* call(void* replacement, void** target) {
  for (int i = 0; i < g_nhooks; ++i)
    if (g_hooks[i].replacement == replacement && g_hooks[i].target == target) return g_hooks[i].trampoline;
  return nullptr;
}

HRESULT STDMETHODCALLTYPE reshade_create_device(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focus,
                                                DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
  InterlockedIncrement(&FakeReShadeCreates);
  const auto orig = reinterpret_cast<CreateDeviceFn>(
      call(reinterpret_cast<void*>(&reshade_create_device), *reinterpret_cast<void***>(d3d) + 16));
#ifndef FAKE_RESHADE_CALL_NULL
  if (!orig) return D3DERR_INVALIDCALL;
#endif
  InterlockedIncrement(&FakeReShadeFound);
  D3DPRESENT_PARAMETERS copy = *pp;
  const HRESULT hr = orig(d3d, adapter, type, focus, flags, &copy, out);
  // What CreateDevice writes back into the caller's (the back buffer's size, format and count).
  pp->BackBufferWidth = copy.BackBufferWidth;
  pp->BackBufferHeight = copy.BackBufferHeight;
  pp->BackBufferFormat = copy.BackBufferFormat;
  pp->BackBufferCount = copy.BackBufferCount;
  return hr;
}

}  // namespace

extern "C" __declspec(dllexport) void WINAPI FakeReShadeNext(void* next) { g_next = reinterpret_cast<Create9Fn>(next); }

extern "C" __declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT sdk) {
  Create9Fn next = g_next;
  if (!next) next = reinterpret_cast<Create9Fn>(GetProcAddress(GetModuleHandleA("d3d9.dll"), "Direct3DCreate9"));
  IDirect3D9* d3d = next ? next(sdk) : nullptr;
  if (d3d) install(*reinterpret_cast<void***>(d3d), 16, reinterpret_cast<void*>(&reshade_create_device));
  return d3d;
}
