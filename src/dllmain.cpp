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

extern "C" volatile BYTE  gbTick            = 1;
extern "C" volatile DWORD gTickNumber       = 0;
extern "C" volatile DWORD gTickPulse        = 0;
extern "C" volatile float gfBloodPoolStep   = 0.01f;
extern "C" volatile float gfBodyTurnStep[2] = { 2.0f, 2.0f };
extern "C" volatile float gfCloudDrift      = 0.001f;
extern "C" volatile float gfCloudSpin       = 0.3f;
extern "C" volatile float gfFlareTurn       = 1.5f;
extern "C" volatile float gfDropSlide       = 0.0f;
extern "C" volatile float gfMouseLookScale  = 1.0f;
extern "C" volatile float gfSpan            = 1.0f;
extern "C" volatile float gfLookAheadStep   = 0.1f;
extern "C" volatile float gfLookBlend       = 0.2f;
extern "C" volatile float gfBoomIn          = 0.24f;
extern "C" volatile float gfBoomOut         = 0.24f;
extern "C" volatile float gfCamNearStep     = 0.05f;
extern "C" volatile float gfCamFarStep      = 0.05f;
extern "C" volatile float gfCamPullKeep     = 0.8f;

static AiClock        gClock;
static volatile DWORD gLastHookFrame = 0;

static StepSmoother   gSmoother;
static LONGLONG       gLastSampleUs = 0;
static double         gTickDebt     = 1.0 / 30.0;
static double         gSpan         = 1.0;
static DWORD          gShare        = 0xFFFFFFFF;
static DWORD          gRandom       = 0x2545F491;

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

static int  (__cdecl *TimerUpdateCB)();
static int  (__fastcall *RestCheckCB)(void*, void*);
extern "C" void *RandomCB    = NULL;
extern "C" void *AirScaleCB  = NULL;
extern "C" void *MouseLookCB = NULL;
extern "C" void *ViewTurnCB  = NULL;
extern "C" void *ViewMoveCB  = NULL;

static void AdvanceTick(double seconds)
{
	gTickDebt += seconds;
	if ( gTickDebt >= 1.0 / AI_RATE )
	{
		gTickDebt -= 1.0 / AI_RATE;
		if ( gTickDebt > 1.0 / AI_RATE )
			gTickDebt = 1.0 / AI_RATE;
		gTickNumber = gTickNumber + 1;
		gTickPulse  = gTickNumber;
		gbTick      = 1;
	}
	else
	{
		gTickPulse = 0xFFFFFFFF;
		gbTick     = 0;
	}

	double span = seconds * AI_RATE;
	if ( !(span > 0.0) || span >= 1.0 )
	{
		span   = 1.0;
		gShare = 0xFFFFFFFF;
	}
	else
	{
		gShare = (DWORD)(span * 4294967296.0);
	}
	gSpan = span;

	const float narrow = (float)span;
	gfBloodPoolStep   = *(volatile float*)0x7281B8 * narrow;
	gfBodyTurnStep[0] = *(volatile float*)0x728080 * narrow;
	gfBodyTurnStep[1] = *(volatile float*)0x728084 * narrow;
	gfCloudDrift      = *(volatile float*)0x7C590C * narrow;
	gfCloudSpin       = *(volatile float*)0x7C5914 * narrow;
	gfFlareTurn       = *(volatile float*)0x7A7B64 * narrow;
	gfDropSlide       = *(volatile float*)0x7A2358 * narrow;
	gfMouseLookScale  = seconds > 0.0 && seconds < 1.0 / AI_RATE ? (float)(1.0 / AI_RATE / seconds) : 1.0f;
	gfSpan            = narrow;
	gfLookAheadStep   = *(volatile float*)0x7A1424 * narrow;
	gfLookBlend       = (float)PartForFrame(*(volatile float*)0x7A142C, span);
	gfBoomIn          = (float)PartForFrame(*(volatile float*)0x7A1064, span);
	gfBoomOut         = (float)(pow(1.0 + *(volatile float*)0x7A1064, span) - 1.0);
	gfCamNearStep     = *(volatile float*)0x7A1258 * narrow;
	gfCamFarStep      = *(volatile float*)0x7A125C * narrow;
	gfCamPullKeep     = (float)KeepForFrame(*(volatile float*)0x7A13CC, span);
}

static int __cdecl patch_TimerUpdate()
{
	const LONGLONG now = RealTimeUs();
	const int result = TimerUpdateCB();

	volatile float *const stepSeconds = (volatile float*)0x756284;
	const DWORD stepMs = *(volatile DWORD*)0x756280;
	double frameSeconds = 0.0;
	bool measured = false;
	if ( gLastSampleUs )
	{
		frameSeconds = (double)(now - gLastSampleUs) / 1000000.0;
		const double difference = frameSeconds * 1000.0 - (double)stepMs;
		measured = *(volatile DWORD*)0x756298 == 0 && stepMs < 200 && difference > -1.0 && difference < 1.0 &&
				   frameSeconds > 0.0;
	}
	gLastSampleUs = now;
	if ( !measured )
		gSmoother.Reset();
	else
		*stepSeconds = (float)gSmoother.Next(frameSeconds);

	AdvanceTick(*stepSeconds);
	return result;
}

static bool __cdecl CountGate()
{
	DWORD x = gRandom;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	gRandom = x;
	return x <= gShare;
}

static bool __cdecl TickGate()
{
	return gbTick != 0;
}

static float __cdecl KeptPart(float keep)
{
	return (float)KeepForFrame(keep, gSpan);
}

static float __cdecl TakenPart(float part)
{
	return (float)PartForFrame(part, gSpan);
}

static int __fastcall patch_RestCheck(void *This, void *edx0)
{
	if ( !CountGate() )
		return 0;
	return RestCheckCB(This, edx0);
}

static void __declspec(naked) patch_LooseRest()
{
	__asm
	{
		pushad
		call CountGate
		test al, al
		popad
		jz skip
		fld dword ptr [ebp + 0x38]
		fadd dword ptr [esp]
		push 0x48C518
		ret
	skip:
		push 0x48C577
		ret
	}
}

static void __declspec(naked) patch_AirKeep()
{
	__asm
	{
		pushad
		push dword ptr [esp + 44]
		call KeptPart
		add esp, 4
		fstp dword ptr [esp + 44]
		popad
		jmp dword ptr [AirScaleCB]
	}
}

static void __declspec(naked) patch_SpinKeep()
{
	__asm
	{
		fld1
		fsub st(0), st(1)
		pushad
		sub esp, 4
		fstp dword ptr [esp]
		call KeptPart
		add esp, 4
		popad
		lea edx, [ebx + 0x5C]
		ret
	}
}

static void __declspec(naked) patch_MouseLook()
{
	__asm
	{
		cmp dword ptr [ecx + 0x87C], 0
		je turn
		fld dword ptr [esp + 4]
		fmul dword ptr [gfMouseLookScale]
		fstp dword ptr [esp + 4]
		fld dword ptr [esp + 8]
		fmul dword ptr [gfMouseLookScale]
		fstp dword ptr [esp + 8]
	turn:
		jmp dword ptr [MouseLookCB]
	}
}

static void __declspec(naked) patch_ViewTurnPart()
{
	__asm
	{
		pushad
		push dword ptr [esp + 44]
		call TakenPart
		add esp, 4
		fstp dword ptr [esp + 44]
		popad
		jmp dword ptr [ViewTurnCB]
	}
}

static void __declspec(naked) patch_ViewMovePart()
{
	__asm
	{
		pushad
		push dword ptr [esp + 44]
		call TakenPart
		add esp, 4
		fstp dword ptr [esp + 44]
		popad
		jmp dword ptr [ViewMoveCB]
	}
}

static void __declspec(naked) patch_ViewChangeStep()
{
	__asm
	{
		fld dword ptr [edi + 0x10]
		fld dword ptr [edi + 0x14]
		fmul dword ptr [gfSpan]
		faddp st(1), st(0)
		ret
	}
}

static void __declspec(naked) patch_LookAtStep()
{
	__asm
	{
		mov dword ptr [ebx + 0x7CC], ecx
		fld dword ptr [ebx + 0x7CC]
		fmul dword ptr [gfSpan]
		fstp dword ptr [ebx + 0x7CC]
		ret
	}
}

static void __declspec(naked) patch_FacingCount()
{
	__asm
	{
		pushad
		call CountGate
		test al, al
		popad
		jz done
		add dword ptr [ebx + 0x78], 1
	done:
		push 0x56C81D
		ret
	}
}

static void __declspec(naked) patch_RandomOnTicks()
{
	__asm
	{
		cmp byte ptr [gbTick], 0
		jne tick
		or eax, 0xFFFFFFFF
		ret
	tick:
		jmp dword ptr [RandomCB]
	}
}

static void __declspec(naked) patch_FlickerRoll()
{
	__asm
	{
		call CountGate
		test al, al
		jz keep
		jmp dword ptr [RandomCB]
	keep:
		lea eax, [ebp - 1]
		ret
	}
}

static void __declspec(naked) patch_RainOnTicks()
{
	__asm
	{
		cmp byte ptr [gbTick], 0
		jne tick
		or edi, 0xFFFFFFFF
		ret
	tick:
		mov edi, dword ptr [gTickNumber]
		test edi, ebp
		ret
	}
}

static void __declspec(naked) patch_RainMake()
{
	__asm
	{
		mov dword ptr [esp + 0x68], 0
		cmp byte ptr [gbTick], 0
		je done
		mov dword ptr [esp + 0x68], 1
	done:
		ret
	}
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
	BYTE  bytes[7];
	const volatile void *target;
};

#define TICK   0x84, 0x42, 0x73, 0x00
#define CLOCK  &gAiClock
#define TURN   &gfTurnDeadzone
#define LIGHT  &gfLightDivisor
#define FRAME  0x8C, 0x62, 0x75, 0x00
#define PULSE  &gTickPulse
#define TICKS  &gTickNumber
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

	{ 0x4B3342, 6, 2, { 0xD8, 0x05, 0xB8, 0x81, 0x72, 0x00 }, &gfBloodPoolStep },
	{ 0x4A34C6, 6, 2, { 0xD9, 0x05, 0x80, 0x80, 0x72, 0x00 }, &gfBodyTurnStep[0] },
	{ 0x4A3574, 6, 2, { 0xD9, 0x05, 0x84, 0x80, 0x72, 0x00 }, &gfBodyTurnStep[1] },
	{ 0x5CB379, 6, 2, { 0xD8, 0x0D, 0x0C, 0x59, 0x7C, 0x00 }, &gfCloudDrift },
	{ 0x5CB3A3, 6, 2, { 0xD8, 0x05, 0x14, 0x59, 0x7C, 0x00 }, &gfCloudSpin },
	{ 0x59C3A6, 6, 2, { 0xD8, 0x05, 0x64, 0x7B, 0x7A, 0x00 }, &gfFlareTurn },
	{ 0x58F511, 6, 2, { 0xD8, 0x0D, 0x24, 0x14, 0x7A, 0x00 }, &gfLookAheadStep },
	{ 0x58F529, 6, 2, { 0xD8, 0x0D, 0x24, 0x14, 0x7A, 0x00 }, &gfLookAheadStep },
	{ 0x58BE53, 6, 2, { 0xD8, 0x0D, 0x2C, 0x14, 0x7A, 0x00 }, &gfLookBlend },
	{ 0x58FA03, 6, 2, { 0xD8, 0x25, 0x00, 0x14, 0x7A, 0x00 }, &gfSpan },
	{ 0x5901D8, 6, 2, { 0xD8, 0x05, 0x00, 0x14, 0x7A, 0x00 }, &gfSpan },

	{ 0x5AFB08, 5, 1, { 0xA1, FRAME },             PULSE },
	{ 0x5C8407, 6, 2, { 0x8B, 0x15, FRAME },       PULSE },
	{ 0x5CDD2D, 6, 2, { 0x8B, 0x0D, FRAME },       PULSE },
	{ 0x5CDE69, 6, 2, { 0x8B, 0x0D, FRAME },       PULSE },
	{ 0x5CFAE4, 7, 3, { 0x0F, 0xB6, 0x0D, FRAME }, PULSE },
	{ 0x5D0146, 6, 2, { 0x8B, 0x15, FRAME },       PULSE },
	{ 0x5AFD6E, 6, 2, { 0x8B, 0x0D, FRAME },       TICKS },
	{ 0x5AFE0C, 6, 2, { 0x8B, 0x0D, FRAME },       TICKS },
	{ 0x5CE2F0, 6, 2, { 0x8B, 0x1D, FRAME },       TICKS },
	{ 0x5D0514, 6, 2, { 0x8B, 0x3D, FRAME },       TICKS },
};
#undef FRAME
#undef PULSE
#undef TICKS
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
	{ 0x474C23, 0x4D87D0, (void*)patch_TimerUpdate,  (void**)&TimerUpdateCB },
	{ 0x48B76F, 0x42BB60, (void*)patch_AirKeep,      (void**)&AirScaleCB },
	{ 0x46058F, 0x592010, (void*)patch_MouseLook,    (void**)&MouseLookCB },
	{ 0x4605D5, 0x592010, (void*)patch_MouseLook,    (void**)&MouseLookCB },
	{ 0x4CD5B5, 0x614D50, (void*)patch_FlickerRoll,  (void**)&RandomCB },
	{ 0x5AFD5A, 0x614D50, (void*)patch_RandomOnTicks, (void**)&RandomCB },
	{ 0x5AFDF6, 0x614D50, (void*)patch_RandomOnTicks, (void**)&RandomCB },
	{ 0x5CE305, 0x614D50, (void*)patch_RandomOnTicks, (void**)&RandomCB },
	{ 0x5CE68A, 0x614D50, (void*)patch_RandomOnTicks, (void**)&RandomCB },
	{ 0x5D0540, 0x614D50, (void*)patch_RandomOnTicks, (void**)&RandomCB },
	{ 0x5916BF, 0x58D440, (void*)patch_ViewTurnPart, (void**)&ViewTurnCB },
	{ 0x5916D1, 0x42BB60, (void*)patch_ViewMovePart, (void**)&ViewMoveCB },
};

struct PointerPatch
{
	DWORD addr;
	DWORD expected;
	BYTE  code[8];
	void *hook;
	void **orig;
};

static const PointerPatch physicsPatches[] =
{
	{ 0x724AA0, 0x490E20, { 0x53, 0x8B, 0x51, 0x20, 0x83, 0x7A, 0x5C, 0x00 },
	  (void*)patch_RestCheck,    (void**)&RestCheckCB },
	{ 0x724AF0, 0x490E20, { 0x53, 0x8B, 0x51, 0x20, 0x83, 0x7A, 0x5C, 0x00 },
	  (void*)patch_RestCheck,    (void**)&RestCheckCB },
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
	BYTE  bytes[10];
	bool (__cdecl *gate)();
};

static const GatedPatch gatedPatches[] =
{
	{ 0x451394, 7, 7, { 0x83, 0x83, 0x80, 0xCB, 0x00, 0x00, 0x01 },                   AudioGateOpen },
	{ 0x4514B9, 7, 7, { 0x83, 0x83, 0x88, 0xCB, 0x00, 0x00, 0x01 },                   AudioGateOpen },
	{ 0x44BECE, 7, 7, { 0x83, 0x83, 0x24, 0x06, 0x00, 0x00, 0x01 },                   AudioGateOpen },
	{ 0x44BF3F, 7, 7, { 0x83, 0x83, 0x24, 0x06, 0x00, 0x00, 0x01 },                   AudioGateOpen },
	{ 0x5A8FA3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E },             AudioGateOpen },
	{ 0x5B2CB3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E },             AudioGateOpen },
	{ 0x5B52B3, 4, 8, { 0x83, 0x46, 0x0C, 0x01, 0x83, 0x7E, 0x0C, 0x1E },             AudioGateOpen },
	{ 0x560619, 7, 7, { 0x83, 0x83, 0x84, 0x05, 0x00, 0x00, 0x01 },                   CountGate },
	{ 0x560622, 7, 7, { 0x83, 0x83, 0x84, 0x05, 0x00, 0x00, 0x01 },                   CountGate },
	{ 0x59297B, 5, 5, { 0x66, 0x83, 0x46, 0x0C, 0x01 },                               TickGate },
	{ 0x5C7AA9, 3, 5, { 0x83, 0xC6, 0xFB, 0x85, 0xF6 },                               TickGate },
	{ 0x5C7AC6, 3, 9, { 0x83, 0xC3, 0x05, 0x81, 0xFB, 0xFF, 0x00, 0x00, 0x00 },       TickGate },
	{ 0x58FA2A, 7, 7, { 0x83, 0xAF, 0x70, 0x02, 0x00, 0x00, 0x01 },                   TickGate },
};

struct DetourPatch
{
	DWORD addr;
	BYTE  len;
	BYTE  opcode;
	BYTE  bytes[8];
	void *hook;
};

static const DetourPatch detourPatches[] =
{
	{ 0x48C512, 6, 0xE9, { 0xD9, 0x45, 0x38, 0xD8, 0x04, 0x24 },             (void*)patch_LooseRest },
	{ 0x48C77B, 7, 0xE8, { 0xD9, 0xE8, 0xD8, 0xE1, 0x8D, 0x53, 0x5C },       (void*)patch_SpinKeep },
	{ 0x5C7B11, 8, 0xE8, { 0xC7, 0x44, 0x24, 0x64, 0x01, 0x00, 0x00, 0x00 }, (void*)patch_RainMake },
	{ 0x5C8482, 8, 0xE8, { 0x8B, 0x3D, 0x8C, 0x62, 0x75, 0x00, 0x85, 0xEF }, (void*)patch_RainOnTicks },
	{ 0x58BD24, 6, 0xE8, { 0x89, 0x8B, 0xCC, 0x07, 0x00, 0x00 },             (void*)patch_LookAtStep },
	{ 0x591727, 6, 0xE8, { 0xD9, 0x47, 0x10, 0xD8, 0x47, 0x14 },             (void*)patch_ViewChangeStep },
	{ 0x56C810, 6, 0xE9, { 0x83, 0x43, 0x78, 0x01, 0xEB, 0x07 },             (void*)patch_FacingCount },
};

static const BYTE looseRestNextCode[] = { 0xD9, 0x5D, 0x38, 0x80, 0x45, 0x3C, 0x01 };
static const BYTE looseRestSkipCode[] = { 0xDD, 0xD8, 0xEB, 0xE8 };
static const BYTE facingNextCode[]    = { 0x83, 0x7B, 0x78, 0x5A };

struct FieldPatch
{
	DWORD addr;
	BYTE  bytes[6];
	const volatile void *target;
};

static const FieldPatch fieldPatches[] =
{
	{ 0x59281D, { 0xD8, 0x8B, 0xFC, 0x0C, 0x00, 0x00 }, &gfDropSlide },
	{ 0x592843, { 0xD8, 0x8B, 0xFC, 0x0C, 0x00, 0x00 }, &gfDropSlide },
	{ 0x58C39A, { 0xD8, 0xA6, 0xB8, 0x00, 0x00, 0x00 }, &gfBoomIn },
	{ 0x58C3D8, { 0xD9, 0x86, 0xB8, 0x00, 0x00, 0x00 }, &gfBoomOut },
	{ 0x58C60E, { 0xD8, 0x9E, 0xAC, 0x02, 0x00, 0x00 }, &gfCamNearStep },
	{ 0x58C665, { 0xD8, 0xA6, 0xAC, 0x02, 0x00, 0x00 }, &gfCamNearStep },
	{ 0x58C6A2, { 0xD8, 0x86, 0xB0, 0x02, 0x00, 0x00 }, &gfCamFarStep },
	{ 0x591264, { 0xD9, 0x87, 0x20, 0x04, 0x00, 0x00 }, &gfCamPullKeep },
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

	for ( const PointerPatch &p : physicsPatches )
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

	for ( const DetourPatch &p : detourPatches )
	{
		if ( !Readable(p.addr, p.len) || memcmp((void*)p.addr, p.bytes, p.len) != 0 )
			ok = false;
	}
	if ( !Readable(0x48C518, sizeof(looseRestNextCode)) ||
		memcmp((void*)0x48C518, looseRestNextCode, sizeof(looseRestNextCode)) != 0 ||
		!Readable(0x48C577, sizeof(looseRestSkipCode)) ||
		memcmp((void*)0x48C577, looseRestSkipCode, sizeof(looseRestSkipCode)) != 0 )
		ok = false;

	if ( !Readable(0x56C81D, sizeof(facingNextCode)) ||
		memcmp((void*)0x56C81D, facingNextCode, sizeof(facingNextCode)) != 0 )
		ok = false;

	for ( const FieldPatch &p : fieldPatches )
	{
		if ( !Readable(p.addr, sizeof(p.bytes)) || memcmp((void*)p.addr, p.bytes, sizeof(p.bytes)) != 0 )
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

	for ( const PointerPatch &p : physicsPatches )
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
		const LONG relGate = (LONG)((DWORD)p.gate - ((DWORD)t + 4));
		memcpy(t, &relGate, 4); t += 4;
		*t++ = 0x84; *t++ = 0xC0;
		*t++ = 0x61;
		*t++ = 0x74; *t++ = p.gatedLen;
		memcpy(t, p.bytes, p.totalLen); t += p.totalLen;
		*t++ = 0xC3;

		BYTE site[10];
		site[0] = 0xE8;
		const LONG rel = (LONG)((DWORD)thunk - (p.addr + 5));
		memcpy(site + 1, &rel, 4);
		memset(site + 5, 0x90, sizeof(site) - 5);
		WriteMem(p.addr, site, p.totalLen);
	}
	FlushInstructionCache(GetCurrentProcess(), gThunks, THUNK_SIZE * _countof(gatedPatches));

	for ( const DetourPatch &p : detourPatches )
	{
		BYTE site[8];
		site[0] = p.opcode;
		const LONG rel = (LONG)((DWORD)p.hook - (p.addr + 5));
		memcpy(site + 1, &rel, 4);
		memset(site + 5, 0x90, sizeof(site) - 5);
		WriteMem(p.addr, site, p.len);
	}

	for ( const FieldPatch &p : fieldPatches )
	{
		BYTE site[6] = { p.bytes[0], (BYTE)((p.bytes[1] & 0x38) | 0x05) };
		const DWORD target = (DWORD)p.target;
		memcpy(site + 2, &target, 4);
		WriteMem(p.addr, site, sizeof(site));
	}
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
