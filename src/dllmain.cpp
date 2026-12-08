#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#include <stdlib.h>
#include <string.h>
#include "aiclock.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

extern "C" volatile DWORD gAiClock       = 0;
extern "C" volatile float gfTurnDeadzone = 1.0f;
extern "C" volatile float gfLightDivisor = 8.0f;

static AiClock        gClock;
static volatile DWORD gLastHookFrame = 0;

static RateGate       gAudioGate;
static LONGLONG       gAudioLastUs = 0;
static bool           gbAudioSeen  = false;

struct Settings
{
	int bSkipLauncher;
	int bFixWindowIcon;
};

static Settings gSettings;

#define AI_RATE (30.0f)

static LONGLONG RealTimeUs()
{
	static LARGE_INTEGER freq;
	if ( !freq.QuadPart )
		QueryPerformanceFrequency(&freq);
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return now.QuadPart / freq.QuadPart * 1000000 + now.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart;
}

static void (__fastcall *AiFrameCB)(void*, void*);
static void (__fastcall *SenseCounterCB)(void*, void*);
static void (__fastcall *RadarFadeCB)(void*, void*);
static int  (__fastcall *AimTrackCB)(void*, void*, float, float);
static void (__fastcall *AudioServiceCB)(void*, void*);

static void __fastcall patch_AiFrame(void *This, void *edx0)
{
	const DWORD step = *(volatile DWORD*)0x756280;
	gClock.OnAiFrame(*(volatile DWORD*)0x734284, step);
	gAiClock       = gClock.clock;
	gLastHookFrame = *(volatile DWORD*)0x75628C;

	const float span = FrameSpan(*(volatile float*)0x756284, AI_RATE);
	gfTurnDeadzone = span;
	gfLightDivisor = 1.0f / ScaleBlend(1.0f / 8.0f, span);

	if ( AiFrameCB )
		AiFrameCB(This, edx0);
}

static bool ClockTickedThisFrame()
{
	if ( (DWORD)(*(volatile DWORD*)0x75628C - gLastHookFrame) > 1 )
		return true;
	return gClock.advanced;
}

static void __fastcall patch_SenseCounter(void *This, void *edx0)
{
	if ( ClockTickedThisFrame() )
		SenseCounterCB(This, edx0);
}

static void __fastcall patch_RadarFade(void *This, void *edx0)
{
	if ( ClockTickedThisFrame() )
		RadarFadeCB(This, edx0);
}

static int __fastcall patch_AimTrack(void *This, void *edx0, float speed, float blend)
{
	return AimTrackCB(This, edx0, speed, ScaleBlend(blend, FrameSpan(*(volatile float*)0x756284, AI_RATE)));
}

static void __fastcall patch_AudioService(void *This, void *edx0)
{
	const LONGLONG now = RealTimeUs();
	if ( gbAudioSeen )
		gAudioGate.Advance(now - gAudioLastUs);
	gAudioLastUs = now;
	gbAudioSeen  = true;
	AudioServiceCB(This, edx0);
}

static bool __cdecl AudioGateOpen()
{
	if ( !gbAudioSeen || RealTimeUs() - gAudioLastUs > 250000 )
		return true;
	return gAudioGate.open;
}

static void (__fastcall *PedGravityCB)(void*, void*);
static void (__fastcall *PedIntegrateCB)(void*, void*);
static int  (__fastcall *PedContactCB)(void*, void*, void*, int);

static float *PhysVelocity(void *phys) { return (float*)((BYTE*)phys + 0x28); }

struct PedPush
{
	void *phys;
	DWORD frame;
	float v[3];
};
static PedPush gPedPush[64];

static PedPush *FindPush(void *phys, bool create)
{
	const DWORD frame = *(volatile DWORD*)0x75628C;
	PedPush *spare = NULL;
	for ( PedPush &s : gPedPush )
	{
		if ( s.phys == phys )
		{
			if ( s.frame != frame )
			{
				s.frame = frame;
				s.v[0] = s.v[1] = s.v[2] = 0.0f;
			}
			return &s;
		}
		if ( !spare && (!s.phys || s.frame != frame) )
			spare = &s;
	}
	if ( !create || !spare )
		return NULL;
	spare->phys  = phys;
	spare->frame = frame;
	spare->v[0] = spare->v[1] = spare->v[2] = 0.0f;
	return spare;
}

static void __fastcall patch_PedGravity(void *This, void *edx0)
{
	float *const v = PhysVelocity(This);
	const bool atRest = v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f;
	PedGravityCB(This, edx0);
	if ( !atRest )
		return;
	const float span = FrameSpan(*(volatile float*)0x756284, AI_RATE);
	if ( span < 1.0f && v[0] == 0.0f && v[2] == 0.0f && v[1] < 0.0f )
		v[1] /= span;
}

static int __fastcall patch_PedContact(void *This, void *edx0, void *contact, int count)
{
	float *const v = PhysVelocity(This);
	const float before[3] = { v[0], v[1], v[2] };
	const bool ground = contact && *(int*)((BYTE*)contact + 0x20) == 6;
	const int result = PedContactCB(This, edx0, contact, count);

	if ( FrameSpan(*(volatile float*)0x756284, AI_RATE) >= 1.0f )
		return result;
	const float d[3] = { v[0] - before[0], v[1] - before[1], v[2] - before[2] };
	const float d2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
	if ( d2 < 1e-12f )
		return result;

	const float along = before[0] * d[0] + before[1] * d[1] + before[2] * d[2];
	if ( !ground && along > -1e-3f && d2 > 0.81f && d2 < 1.21f )
	{
		if ( PedPush *s = FindPush(This, true) )
			for ( int i = 0; i < 3; ++i )
				s->v[i] += d[i];
	}
	else if ( PedPush *s = FindPush(This, false) )
	{
		const float into = (s->v[0] * d[0] + s->v[1] * d[1] + s->v[2] * d[2]) / d2;
		if ( into < 0.0f )
			for ( int i = 0; i < 3; ++i )
				s->v[i] -= d[i] * into;
	}
	return result;
}

static void __fastcall patch_PedIntegrate(void *This, void *edx0)
{
	PedIntegrateCB(This, edx0);

	const float step = *(volatile float*)0x756284;
	const float span = FrameSpan(step, AI_RATE);
	if ( span >= 1.0f )
		return;
	PedPush *const s = FindPush(This, false);
	if ( !s )
		return;
	const BYTE *const entity = *(BYTE**)((BYTE*)This + 4);
	if ( !entity || entity[0xB4] == 0 )
	{
		s->v[0] = s->v[1] = s->v[2] = 0.0f;
		return;
	}
	BYTE *const frame = *(BYTE**)((BYTE*)This + 8);
	if ( !frame || !*(DWORD*)((BYTE*)This + 0x34) )
		return;

	const float extra = step / span - step;
	float *const pos = (float*)(frame + 0x30);
	for ( int i = 0; i < 3; ++i )
	{
		float push = s->v[i];
		if ( push > 10.0f )  push = 10.0f;
		if ( push < -10.0f ) push = -10.0f;
		pos[i] += push * extra;
	}
	((void (__cdecl *)(void*))0x6190B0)(frame);
}

struct SavedVideo { DWORD device, mode, index; };

static bool ReadSavedVideo(SavedVideo *out)
{
	HKEY key;
	if ( RegOpenKeyExA(HKEY_CURRENT_USER, "SOFTWARE\\Rockstar Games\\Manhunt\\Video", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS )
		return false;
	static const char *valueNames[3] = { "Device", "Mode", "Index" };
	DWORD values[3] = {};
	bool ok = true;
	for ( int i = 0; i < 3 && ok; ++i )
	{
		DWORD type = 0, size = sizeof(DWORD);
		ok = RegQueryValueExA(key, valueNames[i], NULL, &type, (BYTE*)&values[i], &size) == ERROR_SUCCESS &&
			 type == REG_DWORD && size == sizeof(DWORD);
	}
	RegCloseKey(key);
	if ( ok )
	{
		out->device = values[0];
		out->mode   = values[1];
		out->index  = values[2];
	}
	return ok;
}

static bool ShiftHeld()
{
	return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
}

static INT_PTR WINAPI patch_LauncherDialog(HINSTANCE inst, LPCSTR tmpl, HWND parent, DLGPROC proc, LPARAM param)
{
	SavedVideo saved = {};
	bool show = ShiftHeld() || !ReadSavedVideo(&saved) || saved.device >= *(DWORD*)0x735EAC;
	if ( !show )
	{
		const int modes = ((int (__cdecl *)())0x6126E0)();
		show = modes <= 0 || saved.mode >= (DWORD)modes;
	}
	if ( show )
		return DialogBoxParamA(inst, tmpl, parent, proc, param);
	*(DWORD*)0x735EB0 = saved.device;
	*(DWORD*)0x735EB4 = saved.mode;
	*(DWORD*)0x735EB8 = saved.index;
	return 1;
}

#define IDI_MAIN_ICON 111

static HICON gIconBig    = NULL;
static HICON gIconSmall  = NULL;
static HWND  gGameWindow = NULL;

static bool Readable(DWORD addr, size_t len);

static HWND WindowFromGame()
{
	if ( !Readable(0x736DB8, 4) )
		return NULL;
	const DWORD skeleton = *(DWORD*)0x736DB8;
	if ( !skeleton || !Readable(skeleton + 0xC, 4) )
		return NULL;
	const DWORD platform = *(DWORD*)(skeleton + 0xC);
	if ( !platform || !Readable(platform + 0x18, 4) )
		return NULL;
	const HWND window = *(HWND*)(platform + 0x18);
	return window && IsWindow(window) ? window : NULL;
}

static void ApplyWindowIcons(HWND window)
{
	if ( !window || !IsWindow(window) )
		return;
	const HMODULE module = GetModuleHandleA(NULL);
	if ( !gIconBig )
		gIconBig = (HICON)LoadImageA(module, MAKEINTRESOURCEA(IDI_MAIN_ICON), IMAGE_ICON,
									  GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
	if ( !gIconSmall )
		gIconSmall = (HICON)LoadImageA(module, MAKEINTRESOURCEA(IDI_MAIN_ICON), IMAGE_ICON,
										GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
	if ( !gIconBig )
		return;
	const HICON small = gIconSmall ? gIconSmall : gIconBig;
	SendMessageA(window, WM_SETICON, ICON_BIG, (LPARAM)gIconBig);
	SendMessageA(window, WM_SETICON, ICON_SMALL, (LPARAM)small);
	SetClassLongPtrA(window, GCLP_HICON, (LONG_PTR)gIconBig);
	SetClassLongPtrA(window, GCLP_HICONSM, (LONG_PTR)small);
}

static HWND WINAPI patch_CreateWindow(DWORD exStyle, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
										 HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
	const HWND window = CreateWindowExA(exStyle, cls, title, style, x, y, w, h, parent, menu, inst, param);
	gGameWindow = window;
	ApplyWindowIcons(window);
	return window;
}

static bool Readable(DWORD addr, size_t len);
static bool WriteMem(DWORD addr, const void *data, size_t len);
static DWORD CallTarget(DWORD addr);

static DLGPROC gOtherProc    = NULL;
static int     gOtherDialogs = 0;

static INT_PTR CALLBACK PressOkProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
	const INT_PTR result = gOtherProc(dlg, msg, wParam, lParam);
	if ( msg == WM_INITDIALOG )
		gOtherProc(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), (LPARAM)GetDlgItem(dlg, IDOK));
	return result;
}

static INT_PTR WINAPI patch_OtherLauncherDialog(HINSTANCE inst, LPCSTR tmpl, HWND parent, DLGPROC proc, LPARAM param)
{
	if ( ++gOtherDialogs > 1 || !proc )
		return DialogBoxParamA(inst, tmpl, parent, proc, param);
	if ( ShiftHeld() )
		return DialogBoxParamA(inst, tmpl, parent, proc, param);
	gOtherProc = proc;
	return DialogBoxParamA(inst, tmpl, parent, PressOkProc, param);
}

static DWORD *FindImportSlot(HMODULE module, DWORD function)
{
	const BYTE *const base = (const BYTE*)module;
	if ( !Readable((DWORD)base, sizeof(IMAGE_DOS_HEADER)) )
		return NULL;
	const IMAGE_DOS_HEADER *const dos = (const IMAGE_DOS_HEADER*)base;
	if ( dos->e_magic != IMAGE_DOS_SIGNATURE || !Readable((DWORD)(base + dos->e_lfanew), sizeof(IMAGE_NT_HEADERS32)) )
		return NULL;
	const IMAGE_NT_HEADERS32 *const nt = (const IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
	if ( nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC )
		return NULL;
	const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if ( !dir.VirtualAddress || !dir.Size )
		return NULL;
	const IMAGE_IMPORT_DESCRIPTOR *desc = (const IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress);
	for ( ; Readable((DWORD)desc, sizeof(*desc)) && desc->Name && desc->FirstThunk; ++desc )
		for ( DWORD *slot = (DWORD*)(base + desc->FirstThunk); Readable((DWORD)slot, 4) && *slot; ++slot )
			if ( *slot == function )
				return slot;
	return NULL;
}

static int __fastcall patch_SelectDevice(void *This, void *edx0)
{
	DWORD *slot = NULL;
	DWORD  original = 0;

	const DWORD target = *(BYTE*)0x4C3D80 == 0xE8 ? CallTarget(0x4C3D80) : 0;
	if ( gSettings.bSkipLauncher && target != 0x4C0910 )
	{
		MEMORY_BASIC_INFORMATION mbi = {};
		HMODULE other = NULL;
		if ( target && VirtualQuery((LPCVOID)target, &mbi, sizeof(mbi)) && mbi.Type == MEM_IMAGE )
			other = (HMODULE)mbi.AllocationBase;
		if ( other )
			slot = FindImportSlot(other, (DWORD)DialogBoxParamA);
		const DWORD hook = (DWORD)patch_OtherLauncherDialog;
		if ( slot )
		{
			original = *slot;
			gOtherDialogs = 0;
			if ( !WriteMem((DWORD)slot, &hook, 4) )
				slot = NULL;
		}
	}

	const int result = ((int (__fastcall *)(void*, void*))0x4C3D80)(This, edx0);

	if ( slot )
		WriteMem((DWORD)slot, &original, 4);

	if ( gSettings.bFixWindowIcon )
	{
		if ( !gGameWindow )
			gGameWindow = WindowFromGame();
		ApplyWindowIcons(gGameWindow);
	}
	return result;
}

static bool Readable(DWORD addr, size_t len)
{
	MEMORY_BASIC_INFORMATION mbi;
	if ( !VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) )
		return false;
	if ( mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) )
		return false;
	return addr + len <= (DWORD)mbi.BaseAddress + mbi.RegionSize;
}

static bool WriteMem(DWORD addr, const void *data, size_t len)
{
	DWORD old;
	if ( !VirtualProtect((LPVOID)addr, len, PAGE_EXECUTE_READWRITE, &old) )
		return false;
	memcpy((void*)addr, data, len);
	VirtualProtect((LPVOID)addr, len, old, &old);
	FlushInstructionCache(GetCurrentProcess(), (LPCVOID)addr, len);
	return true;
}

struct OperandPatch
{
	DWORD addr;
	BYTE  len;
	BYTE  opOff;
	BYTE  bytes[6];
	const volatile void *target;
};

#define TICK   0x84, 0x42, 0x73, 0x00
#define CLOCK  &gAiClock
#define TURN   &gfTurnDeadzone
#define LIGHT  &gfLightDivisor
static const OperandPatch operandPatches[] =
{
	{ 0x40C1E0, 5, 1, { 0xA1, TICK },             CLOCK },
	{ 0x40C1F9, 6, 2, { 0x39, 0x0D, TICK },       CLOCK },
	{ 0x40D196, 6, 2, { 0x8B, 0x15, TICK },       CLOCK },
	{ 0x40D1E1, 6, 2, { 0x3B, 0x05, TICK },       CLOCK },
	{ 0x51C379, 6, 2, { 0x8B, 0x15, TICK },       CLOCK },
	{ 0x51C409, 6, 2, { 0x8B, 0x15, TICK },       CLOCK },
	{ 0x40D207, 6, 2, { 0x3B, 0x05, TICK },       CLOCK },
	{ 0x500D9B, 5, 1, { 0xA1, TICK },             CLOCK },
	{ 0x5015B7, 6, 2, { 0x8B, 0x15, TICK },       CLOCK },
	{ 0x59F8FB, 5, 1, { 0xA1, TICK },             CLOCK },
	{ 0x40D229, 6, 2, { 0x3B, 0x05, TICK },       CLOCK },
	{ 0x503351, 5, 1, { 0xA1, TICK },             CLOCK },
	{ 0x5033B3, 6, 2, { 0x3B, 0x0D, TICK },       CLOCK },
	{ 0x40F126, 6, 2, { 0x8B, 0x2D, TICK },       CLOCK },
	{ 0x40F169, 6, 2, { 0x03, 0x0D, TICK },       CLOCK },
	{ 0x50AF9D, 6, 2, { 0x8B, 0x1D, TICK },       CLOCK },
	{ 0x50B0F9, 6, 2, { 0x8B, 0x15, TICK },       CLOCK },
	{ 0x53DEBB, 6, 2, { 0x8B, 0x0D, TICK },       CLOCK },
	{ 0x53DF5C, 6, 2, { 0x03, 0x15, TICK },       CLOCK },

	{ 0x4EA78A, 6, 2, { 0xD8, 0x1D, 0xFC, 0x11, 0x79, 0x00 }, TURN },
	{ 0x4EA852, 6, 2, { 0xD8, 0x1D, 0xFC, 0x11, 0x79, 0x00 }, TURN },

	{ 0x49AA6B, 6, 2, { 0xD8, 0x35, 0x5C, 0x7F, 0x72, 0x00 }, LIGHT },
	{ 0x49AAA6, 6, 2, { 0xD8, 0x35, 0x5C, 0x7F, 0x72, 0x00 }, LIGHT },
	{ 0x49AAE1, 6, 2, { 0xD8, 0x35, 0x5C, 0x7F, 0x72, 0x00 }, LIGHT },
};
#undef TICK
#undef CLOCK
#undef TURN
#undef LIGHT

struct CallPatch
{
	DWORD addr;
	DWORD expected;
	void *hook;
	void **orig;
};

static CallPatch callPatches[] =
{
	{ 0x4BB272, 0x491D80, (void*)patch_AiFrame,      (void**)&AiFrameCB },
	{ 0x515A5C, 0x516E10, (void*)patch_SenseCounter, (void**)&SenseCounterCB },
	{ 0x4E9985, 0x4EA1B0, (void*)patch_RadarFade,    (void**)&RadarFadeCB },
	{ 0x5685B0, 0x568060, (void*)patch_AimTrack,     (void**)&AimTrackCB },
	{ 0x4560D8, 0x452750, (void*)patch_AudioService, (void**)&AudioServiceCB },
};

struct PointerPatch
{
	DWORD addr;
	DWORD expected;
	BYTE  code[8];
	void *hook;
	void **orig;
};

static const PointerPatch pedPhysicsPatches[] =
{
	{ 0x724B18, 0x48F550, { 0xD9, 0xEE, 0xD8, 0x99, 0x88, 0x00, 0x00, 0x00 },
	  (void*)patch_PedGravity,   (void**)&PedGravityCB },
	{ 0x724B2C, 0x48F6F0, { 0x53, 0x89, 0xCB, 0x83, 0xEC, 0x20, 0x83, 0x7B },
	  (void*)patch_PedIntegrate, (void**)&PedIntegrateCB },
	{ 0x724B3C, 0x48F5C0, { 0x53, 0x55, 0x8B, 0x5C, 0x24, 0x0C, 0x83, 0xEC },
	  (void*)patch_PedContact,   (void**)&PedContactCB },
};

struct GatedPatch
{
	DWORD addr;
	BYTE  gatedLen;
	BYTE  totalLen;
	BYTE  bytes[8];
};

static const GatedPatch gatedPatches[] =
{
	{ 0x451394, 7, 7, { 0x83, 0x83, 0x80, 0xCB, 0x00, 0x00, 0x01 } },
	{ 0x4514B9, 7, 7, { 0x83, 0x83, 0x88, 0xCB, 0x00, 0x00, 0x01 } },
	{ 0x44BECE, 7, 7, { 0x83, 0x83, 0x24, 0x06, 0x00, 0x00, 0x01 } },
	{ 0x44BF3F, 7, 7, { 0x83, 0x83, 0x24, 0x06, 0x00, 0x00, 0x01 } },
	{ 0x5A8FA3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E } },
	{ 0x5B2CB3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E } },
	{ 0x5B52B3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E } },
};

struct ImmPatch
{
	DWORD addr;
	BYTE  len;
	BYTE  immOff;
	BYTE  bytes[10];
	BYTE  value;
};

static const ImmPatch frameLimitPatches[] =
{
	{ 0x4D7724, 3, 2,  { 0x83, 0xF8, 0x05 },                                           1 },
	{ 0x4D8894, 7, 6,  { 0x83, 0x3D, 0x80, 0x62, 0x75, 0x00, 0x05 },                   1 },
	{ 0x4D889D, 10, 6, { 0xC7, 0x05, 0x80, 0x62, 0x75, 0x00, 0x05, 0x00, 0x00, 0x00 }, 1 },
};

static const BYTE frameLimiterCode[] = { 0x74, 0x1E, 0xE8, 0x11, 0x0D, 0x00, 0x00, 0xE8, 0x3C, 0x0E, 0x00, 0x00 };

static void __declspec(naked) patch_FrameLimiter()
{
	__asm
	{
		cmp byte ptr ds:[0x756230], 0
		push ebx
		push 0x4D76B8
		ret
	}
}

static const BYTE launcherCallCode[]  = { 0xFF, 0x15, 0xBC, 0xB4, 0x81, 0x00 };
static const BYTE numVideoModesCode[] = { 0x51, 0x8B, 0x0D, 0x9C, 0x27, 0x82, 0x00, 0x6A, 0x00 };

#define THUNK_SIZE (32)
static BYTE *gThunks = NULL;

static DWORD CallTarget(DWORD addr)
{
	return addr + 5 + *(LONG*)(addr + 1);
}

static bool VerifyAll()
{
	bool ok = true;

	static const BYTE aiUpdateCode[] = { 0x83, 0x05, 0x84, 0x42, 0x73, 0x00, 0x01 };
	if ( !Readable(0x4BB266, sizeof(aiUpdateCode)) || memcmp((void*)0x4BB266, aiUpdateCode, sizeof(aiUpdateCode)) != 0 )
		ok = false;

	for ( const OperandPatch &p : operandPatches )
	{
		if ( !Readable(p.addr, p.len) || memcmp((void*)p.addr, p.bytes, p.len) != 0 )
			ok = false;
	}

	for ( const CallPatch &p : callPatches )
	{
		if ( !Readable(p.addr, 5) || *(BYTE*)p.addr != 0xE8 )
			ok = false;
		else if ( CallTarget(p.addr) != p.expected && p.orig != (void**)&AiFrameCB )
			ok = false;
	}

	for ( const ImmPatch &p : frameLimitPatches )
		if ( !Readable(p.addr, p.len) || memcmp((void*)p.addr, p.bytes, p.len) != 0 )
			ok = false;

	if ( !Readable(0x4D76B8, sizeof(frameLimiterCode)) ||
		memcmp((void*)0x4D76B8, frameLimiterCode, sizeof(frameLimiterCode)) != 0 )
		ok = false;

	if ( gSettings.bFixWindowIcon )
	{
		static const BYTE createWindowCode[] = { 0xFF, 0x15, 0x78, 0xB4, 0x81, 0x00 };
		if ( !Readable(0x4C135D, sizeof(createWindowCode)) ||
			memcmp((void*)0x4C135D, createWindowCode, sizeof(createWindowCode)) != 0 )
			ok = false;
	}

	if ( gSettings.bSkipLauncher || gSettings.bFixWindowIcon )
	{
		if ( !Readable(0x737184, 4) || *(DWORD*)0x737184 != 0x4C3D80 ||
			!Readable(0x4C3D80, 6) || *(BYTE*)0x4C3D80 != 0xE8 || *(BYTE*)(0x4C3D80 + 5) != 0xC3 )
			ok = false;
	}

	if ( gSettings.bSkipLauncher )
	{
		if ( !Readable(0x4C09D3, sizeof(launcherCallCode)) ||
			memcmp((void*)0x4C09D3, launcherCallCode, sizeof(launcherCallCode)) != 0 ||
			!Readable(0x6126E0, sizeof(numVideoModesCode)) ||
			memcmp((void*)0x6126E0, numVideoModesCode, sizeof(numVideoModesCode)) != 0 )
			ok = false;
	}

	for ( const PointerPatch &p : pedPhysicsPatches )
	{
		if ( !Readable(p.addr, 4) || *(DWORD*)p.addr != p.expected ||
			!Readable(p.expected, sizeof(p.code)) || memcmp((void*)p.expected, p.code, sizeof(p.code)) != 0 )
			ok = false;
	}
	static const BYTE frameMovedCode[] = { 0x8B, 0x44, 0x24, 0x04, 0x81, 0x60, 0x0C, 0xFC, 0xFF, 0xFD, 0xFF, 0xC3 };
	if ( !Readable(0x6190B0, sizeof(frameMovedCode)) ||
		memcmp((void*)0x6190B0, frameMovedCode, sizeof(frameMovedCode)) != 0 )
		ok = false;

	for ( const GatedPatch &p : gatedPatches )
	{
		if ( !Readable(p.addr, p.totalLen) || memcmp((void*)p.addr, p.bytes, p.totalLen) != 0 )
			ok = false;
	}
	if ( ok )
	{
		gThunks = (BYTE*)VirtualAlloc(NULL, THUNK_SIZE * _countof(gatedPatches),
									   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if ( !gThunks )
			ok = false;
	}
	return ok;
}

static void ApplyAll()
{
	for ( CallPatch &p : callPatches )
	{
		*p.orig = (void*)CallTarget(p.addr);
		const LONG rel = (LONG)((DWORD)p.hook - (p.addr + 5));
		WriteMem(p.addr + 1, &rel, 4);
	}

	for ( const OperandPatch &p : operandPatches )
	{
		const DWORD target = (DWORD)p.target;
		WriteMem(p.addr + p.opOff, &target, 4);
	}

	for ( const ImmPatch &p : frameLimitPatches )
		WriteMem(p.addr + p.immOff, &p.value, 1);
	if ( Readable(0x4BDD49, 5) && *(BYTE*)0x4BDD49 == 0xE8 && CallTarget(0x4BDD49) == 0x4D76B0 )
	{
		const LONG rel = (LONG)((DWORD)patch_FrameLimiter - (0x4BDD49 + 5));
		WriteMem(0x4BDD49 + 1, &rel, 4);
	}
	timeBeginPeriod(1);

	if ( gSettings.bSkipLauncher )
	{
		BYTE site[6];
		site[0] = 0xE8;
		const LONG rel = (LONG)((DWORD)patch_LauncherDialog - (0x4C09D3 + 5));
		memcpy(site + 1, &rel, 4);
		site[5] = 0x90;
		WriteMem(0x4C09D3, site, sizeof(site));
	}

	if ( gSettings.bFixWindowIcon )
	{
		BYTE site[6];
		site[0] = 0xE8;
		const LONG rel = (LONG)((DWORD)patch_CreateWindow - (0x4C135D + 5));
		memcpy(site + 1, &rel, 4);
		site[5] = 0x90;
		WriteMem(0x4C135D, site, sizeof(site));
	}

	if ( gSettings.bSkipLauncher || gSettings.bFixWindowIcon )
	{
		const DWORD select = (DWORD)patch_SelectDevice;
		WriteMem(0x737184, &select, 4);
	}

	for ( const PointerPatch &p : pedPhysicsPatches )
	{
		*p.orig = (void*)p.expected;
		const DWORD hook = (DWORD)p.hook;
		WriteMem(p.addr, &hook, 4);
	}

	for ( size_t i = 0; i < _countof(gatedPatches); ++i )
	{
		const GatedPatch &p = gatedPatches[i];

		BYTE *const thunk = gThunks + i * THUNK_SIZE;
		BYTE *t = thunk;
		*t++ = 0x60;
		*t++ = 0xE8;
		const LONG relGate = (LONG)((DWORD)AudioGateOpen - ((DWORD)t + 4));
		memcpy(t, &relGate, 4); t += 4;
		*t++ = 0x84; *t++ = 0xC0;
		*t++ = 0x61;
		*t++ = 0x74; *t++ = p.gatedLen;
		memcpy(t, p.bytes, p.totalLen); t += p.totalLen;
		*t++ = 0xC3;

		BYTE site[8];
		site[0] = 0xE8;
		const LONG rel = (LONG)((DWORD)thunk - (p.addr + 5));
		memcpy(site + 1, &rel, 4);
		memset(site + 5, 0x90, sizeof(site) - 5);
		WriteMem(p.addr, site, p.totalLen);
	}
	FlushInstructionCache(GetCurrentProcess(), gThunks, THUNK_SIZE * _countof(gatedPatches));
}

#define INI_SECTION "Main"

static void Init(HMODULE hModule)
{
	char path[MAX_PATH];
	if ( !GetModuleFileNameA(hModule, path, MAX_PATH) )
		return;
	char *dot = strrchr(path, '.');
	if ( !dot )
		return;

	strcpy_s(dot, MAX_PATH - (dot - path), ".ini");

	gSettings.bSkipLauncher  = GetPrivateProfileIntA(INI_SECTION, "bSkipLauncher", 0, path);
	gSettings.bFixWindowIcon = GetPrivateProfileIntA(INI_SECTION, "bFixWindowIcon", 1, path);

	gClock.Init(AI_RATE);
	gAudioGate.Init(AI_RATE);

	if ( VerifyAll() )
		ApplyAll();
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
	if ( reason == DLL_PROCESS_ATTACH )
	{
		DisableThreadLibraryCalls(hModule);
		Init(hModule);
	}
	return TRUE;
}
