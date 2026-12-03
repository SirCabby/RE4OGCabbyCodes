// Private vtables for the D3D9 device bio4.exe makes for its window and for its
// swap chains.
//
// Putting the mod's functions into D3D9's class vtables (the device's Present,
// CreateAdditionalSwapChain, EndScene and Reset, the swap chain's Present) is
// what Wine keeps. On Windows the Steam overlay hooks those classes by writing a
// jump into the function a slot points to at that moment, keeping ONE saved
// original per hook: the device's Release, CreateAdditionalSwapChain,
// GetSwapChain, Reset, Present and more as each device is made, and a swap
// chain's Present in its GetSwapChain and CreateAdditionalSwapChain hooks - on
// EVERY call, whatever that swap chain's vtable holds then. With the mod's
// Present in a class vtable the overlay would take it for its original while
// the mod's own way on is D3D9's Present, by then the overlay's hook, and the
// two would call each other until the stack ran out at the first frame (found
// from gameoverlayrenderer.dll's code, 2026-09-27, with Fear3CabbyCodes' crash
// of the same kind; fixed this way in RE1-1996CabbyCodes and
// RE3-1999CabbyCodes, whose code this is).
//
// So on Windows the device and its swap chains get copies of their vtables
// with the mod's functions in them, and their own vtable pointers move to the
// copies. The overlay reads a device's vtable only as it is made, before the
// mod sees it; a swap chain's it reads in GetSwapChain every time, so the
// adopted device answers GetSwapChain itself (overlay_dx9.cpp): it only ever
// finds the classes' own functions. The hooks call on through the vtable the
// object had, as it is at the time (original()), so a tool that hooks that
// vtable later (re4_tweaks wraps the device in an object of its own) still gets
// the game's frames.
//
// A hook another tool put in that vtable can read the object's vtable to find
// its own original. ReShade's IDirect3D9::CreateDevice does: its vtable hooks
// keep the address of the slot they wrote, and in the call it looks that up
// again from the object, at `vtable_from_instance(pD3D) + 16`
// (reshade::hooks::call). From the copy it found nothing and called address 0 -
// two RE6CabbyCodes players' crash at the game's start with ReShade 6.8.0 as
// d3d9.dll (2026-12-03, this same code there; seen in ReShade32.dll itself:
// `mov edx,[ebx]; add edx,0x40; call hooks::call`, then `call [ebp-0xC]` with 0
// in it). So the hook's call on goes with the object back on the vtable it came
// with (AsGiven), and its copy put back after. Only the IDirect3D9's: the
// device's and the swap chains' calls on stay on their copies, as the overlay
// needs (ReShade wraps those two in objects of its own, whose functions read no
// vtable).

#include "adopt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "log.h"
#include "mem.h"

namespace re4cc::adopt {
namespace {

constexpr int kMaxHooks = 8;
constexpr int kMaxObjects = 64;
// The class bio4.exe registers for its window (GXInit, src\\Hap\\XBOX360\\gx.cpp).
constexpr char kGameWindowClass[] = "RE4HDWnd";

struct Entry {
  void* obj = nullptr;       // stale once the game frees it
  void** orig = nullptr;     // the vtable the object had: what the hooks call on through
  void** copy = nullptr;     // its own (never freed: the object may outlive what the mod knows)
  bool orig_static = false;  // orig is a class's vtable in a module (not another tool's copy, which it may free)
  int least = 0;             // slots the object is known to have
  int copied = 0;
  int lent = 0;              // AsGivens under way: the object is on orig for a call on, not freed
  int nhooks = 0;
  int slot[kMaxHooks] = {};
  void* real[kMaxHooks] = {};  // what orig held in those slots at adoption
};

Entry g_entries[kMaxObjects];
int g_count = 0;
CRITICAL_SECTION g_cs;
bool g_ready = false;
bool g_enabled = false;
mem::Range g_self{};
thread_local int t_calls = 0;

struct Lock {
  Lock() { EnterCriticalSection(&g_cs); }
  ~Lock() { LeaveCriticalSection(&g_cs); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

HMODULE module_of(const void* p) {
  HMODULE m = nullptr;
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     static_cast<LPCSTR>(p), &m);
  return m;
}

Entry* find(const void* obj) {  // under g_cs
  for (int i = 0; i < g_count; ++i)
    if (g_entries[i].obj == obj) return &g_entries[i];
  return nullptr;
}

// A free entry: a new one, or one whose object no longer has its copy (freed) -
// not one lent back to its own vtable for a call on.
Entry* free_entry() {  // under g_cs
  if (g_count < kMaxObjects) return &g_entries[g_count];
  for (Entry& e : g_entries) {
    if (e.lent) continue;
    void* vt = nullptr;
    if (!mem::read_safe(reinterpret_cast<uintptr_t>(e.obj), &vt) || vt != e.copy) return &e;
  }
  return nullptr;
}

}  // namespace

void init() {
  if (g_ready) return;
  InitializeCriticalSection(&g_cs);
  HMODULE self = module_of(reinterpret_cast<const void*>(&init));
  g_self = mem::module_range(self);
  const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
  const bool wine = ntdll && GetProcAddress(ntdll, "wine_get_version");
  const bool forced = GetEnvironmentVariableA("RE4CC_ADOPT", nullptr, 0) != 0;
  g_enabled = !wine || forced;
  g_ready = true;
  if (g_enabled) {
    // The adopted objects point into this image for as long as they live.
    HMODULE pinned = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCSTR>(&init), &pinned);
    logf("overlay: %s - the game's D3D9 device and its swap chains get vtables of their own as they are made; the "
         "classes' vtables are left alone (the Steam overlay hooks what those point to)",
         wine ? "Wine, RE4CC_ADOPT set" : "Windows");
  } else {
    logf("overlay: Wine - the device and swap chain class vtables are hooked, as before");
  }
}

bool enabled() { return g_enabled; }

// bio4.exe makes its window on its render thread (GXInit, run there as a queued
// render command), not on the thread that loaded the mod, so the window is known
// by the class the game registers for it.
bool game_window(HWND w) {
  DWORD pid = 0;
  if (!w || !GetWindowThreadProcessId(w, &pid) || pid != GetCurrentProcessId()) return false;
  char cls[32] = {};
  GetClassNameA(w, cls, sizeof(cls));
  return std::strcmp(cls, kGameWindowClass) == 0;
}

void describe_window(HWND w, char* out, size_t n) {
  char cls[64] = "?";
  DWORD pid = 0, tid = 0;
  if (w) {
    GetClassNameA(w, cls, sizeof(cls));
    tid = GetWindowThreadProcessId(w, &pid);
  }
  std::snprintf(out, n, "window %p (class '%s', thread %lu%s)", static_cast<void*>(w), cls, tid,
                w && pid != GetCurrentProcessId() ? ", another program's" : "");
}

void leave_alone(const char* what, const char* how, HWND w) {
  static volatile LONG logged = 0;
  const LONG n = InterlockedIncrement(&logged);
  if (n > 8) return;
  char win[128];
  describe_window(w, win, sizeof(win));
  logf("overlay: %s made by %s for %s is not the game's (its window class is '%s') - it keeps its class's vtable%s",
       what, how, win, kGameWindowClass, n == 8 ? " (no more of these logged)" : "");
}

int take(void* obj, int least, int want, const Hook* hooks, int nhooks) {
  if (!g_ready || !obj || nhooks > kMaxHooks) return 0;
  void** vt = nullptr;
  if (!mem::read_safe(reinterpret_cast<uintptr_t>(obj), &vt) || !vt) return 0;
  for (int i = 0; i < nhooks; ++i)
    if (hooks[i].slot >= least) return 0;
  Lock lock;
  Entry* e = find(obj);
  if (e && (e->copy == vt || (e->lent && e->orig == vt))) return e->copied;  // ours already (or lent for a call on)
  if (!e) e = free_entry();
  if (!e) return 0;

  // As many slots as the read allows, the interface's at least: a class may
  // have virtual functions of its own after the interface's (a wrapper's
  // destructor - OptiScaler's, in RE2CabbyCodes), called through the object's
  // vtable pointer, so the copy must have them too. And the two entries before
  // the first, where MSVC (-1) and the Itanium ABI of a mingw-built DXVK (-2,
  // -1) keep the class's type information, which dynamic_cast reads.
  int n = want > least ? want : least;
  while (!mem::readable(vt, static_cast<size_t>(n) * sizeof(void*))) {
    if (n <= least) return 0;
    n = n - 16 > least ? n - 16 : least;
  }
  auto** block = static_cast<void**>(std::calloc(static_cast<size_t>(n) + 2, sizeof(void*)));
  if (!block) return 0;
  void** copy = block + 2;
  std::memcpy(copy, vt, static_cast<size_t>(n) * sizeof(void*));
  if (mem::readable(vt - 2, 2 * sizeof(void*))) std::memcpy(block, vt - 2, 2 * sizeof(void*));

  Entry fresh;
  fresh.obj = obj;
  fresh.orig = vt;
  fresh.copy = copy;
  fresh.orig_static = module_of(vt) != nullptr;
  fresh.least = least;
  fresh.copied = n;
  fresh.nhooks = nhooks;
  for (int i = 0; i < nhooks; ++i) {
    void* was = vt[hooks[i].slot];
    fresh.slot[i] = hooks[i].slot;
    fresh.real[i] = g_self.contains(reinterpret_cast<uintptr_t>(was)) ? nullptr : was;  // never the mod's own
    copy[hooks[i].slot] = hooks[i].fn;
  }
  const bool added = e == &g_entries[g_count];
  *e = fresh;
  if (added) ++g_count;
  // Registered before the object moves: a call through the copy on another
  // thread finds its entry at once.
  InterlockedExchangePointer(static_cast<void* volatile*>(obj), copy);
  return n;
}

void* original(const void* obj, int slot, void* fallback) {
  if (!g_ready) return fallback;
  Lock lock;
  const Entry* e = find(obj);
  if (!e) return fallback;
  int i = 0;
  while (i < e->nhooks && e->slot[i] != slot) ++i;
  if (i == e->nhooks) return fallback;
  // The class's function as its vtable has it now - unless that is a function
  // of the mod's own, or a call on is under way on this thread (a hook in
  // that vtable that calls the object's again must not come back into itself).
  if (t_calls == 0 && e->orig_static) {
    void* volatile* live = e->orig;
    void* now = live[slot];
    if (now && !g_self.contains(reinterpret_cast<uintptr_t>(now))) return now;
  }
  return e->real[i] ? e->real[i] : fallback;
}

bool calling_on() { return t_calls > 0; }

CallingOn::CallingOn() { ++t_calls; }
CallingOn::~CallingOn() { --t_calls; }

// The object moves only from its copy to orig, and back only from orig: a
// vtable another tool gave it, before the call or in it, is left as it is.
AsGiven::AsGiven(void* o) : obj(o) {
  if (!g_ready || !o) return;
  Lock lock;
  Entry* e = find(o);
  if (!e || !e->orig || !e->copy) return;
  if (InterlockedCompareExchangePointer(static_cast<void* volatile*>(o), e->orig, e->copy) != e->copy) return;
  ++e->lent;
  copy = e->copy;
  orig = e->orig;
}

AsGiven::~AsGiven() {
  if (!copy) return;
  void* now = nullptr;
  {
    Lock lock;
    now = InterlockedCompareExchangePointer(static_cast<void* volatile*>(obj), copy, orig);
    Entry* e = find(obj);
    if (e && e->copy == copy && e->lent > 0) --e->lent;
  }
  static volatile LONG logged = 0;
  if (now != orig && InterlockedIncrement(&logged) <= 4)
    logf("overlay: %p was given another vtable (%p) in a call on - left on it, without the mod's hooks", obj, now);
}

}  // namespace re4cc::adopt
