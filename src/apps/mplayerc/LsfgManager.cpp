/*
 * (C) 2026 see Authors.txt
 *
 * This file is part of MPC-BE.
 *
 * MPC-BE is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * MPC-BE is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "stdafx.h"
#include "LsfgManager.h"
#include "controls/DarkTheme.h"
#include "DSUtil/FileHandle.h"
#include "DSUtil/Profile.h"
#include "DSUtil/Log.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace {
	constexpr LPCWSTR kProfileSection = L"LSFG";

	// Verified Lossless.dll v3.3 native ABI
	using PFN_LsStatusCallback = void(__stdcall*)(
		int status,
		HWND hwnd,
		int inputWidth,
		int inputHeight,
		int outputWidth,
		int outputHeight,
		bool resized,
		float scaleFactor,
		int errorCode);

	using PFN_Init                  = bool(__stdcall*)(PFN_LsStatusCallback callback);
	using PFN_UnInit                = void(__stdcall*)();
	using PFN_Activate              = bool(__stdcall*)(HWND hwnd);
	using PFN_IsWindowsBuildAtLeast = bool(__stdcall*)(unsigned int build);
	using PFN_GetDwmRefreshRate     = float(__stdcall*)();
	using PFN_ApplySettings         = void(__stdcall*)(
		int   scalingMode,
		int   scalingFitMode,
		int   scalingType,
		int   scalingSubtype,
		float scaleFactor,
		bool  resizeBeforeScale,
		int   sharpness,
		bool  vrs,
		int   frameGenerationType,
		int   frameGenerationSize,
		int   frameGenerationMode,
		float frameGenerationMultiplier,
		float frameGenerationTarget,
		int   frameGenerationFlowScale,
		bool  clipCursor,
		bool  cursorSensitivity,
		bool  hideCursor,
		bool  scaleCursor,
		int   syncMode,
		int   maxFrameLatency,
		bool  gsyncSupport,
		bool  hdrSupport,
		int   captureApi,
		int   queueTarget,
		bool  drawFps,
		int   gpuId,
		int   displayId,
		int   captureOffsetLeft,
		int   captureOffsetTop,
		int   captureOffsetRight,
		int   captureOffsetBottom,
		bool  multiDisplayMode,
		int   setupPhase);

	struct LsfgConfig {
		bool  bEnabled        = false;
		bool  bFullscreenOnly = true;  // true=activate only in fullscreen (recommended)
		int   fgType          = 1;     // 0=Off, 1=LSFG4, 2=LSFG3
		int   fgMode          = 1;     // 0=FIXED (Multiplier), 1=ADAPTIVE (Target FPS)
		int   fgTargetPreset  = 60;    // 0 = follow monitor DWM refresh rate
		int   fgMultiplier    = 2;     // 2..20
		int   fgFlowScale     = 100;   // 25..100
		bool  fgPerformance   = false; // 0=Balanced, 1=Performance
		bool  hdrSupport      = false;
		bool  drawFps         = false;
		int   captureApi      = -1;    // -1=Auto, 0=WGC (26100+), 1=DXGI

		int   srType          = 0;     // 0=Off, 1=LS1, 2=FSR, 3=NIS, 4=SGSR, 5=BicubicCAS, 6=Anime4K
		int   srSharpness     = 5;     // 1..10
		bool  ls1Perf         = false;
		bool  fsrOptimized    = true;
		int   anime4kSize     = 1;     // 0=S, 1=M, 2=L, 3=VL, 4=UL
	};

	struct ActiveGeometry {
		HWND hWnd = nullptr;
		int cropLeft = 0;
		int cropTop = 0;
		int cropRight = 0;
		int cropBottom = 0;
		bool bFullScreen = false;
		int effectiveFgType = 0;
		HMONITOR hMon = nullptr;
		bool operator==(const ActiveGeometry& o) const {
			return hWnd == o.hWnd
				&& cropLeft == o.cropLeft && cropTop == o.cropTop
				&& cropRight == o.cropRight && cropBottom == o.cropBottom
				&& bFullScreen == o.bFullScreen && effectiveFgType == o.effectiveFgType
				&& hMon == o.hMon;
		}
	};

	struct DllState {
		HMODULE hModule = nullptr;
		bool initialized = false;
		PFN_Init                  pfnInit = nullptr;
		PFN_UnInit                pfnUnInit = nullptr;
		PFN_Activate              pfnActivate = nullptr;
		PFN_IsWindowsBuildAtLeast pfnIsWinBuildAtLeast = nullptr;
		PFN_GetDwmRefreshRate     pfnGetRefreshRate = nullptr;
		PFN_ApplySettings         pfnApplySettings = nullptr;
	};

	std::mutex g_mutex;
	LsfgConfig g_cfg;
	bool g_cfgLoaded = false;
	DllState g_dll;
	ActiveGeometry g_lastGeom;
	bool g_hasActiveGeom = false;
	std::atomic<int> g_liveStatus{ 0 }; // 0=Disabled, 1=TempDisabled, 2=Enabled, 3=Countdown
	std::atomic<int> g_lastError{ 0 };
	std::atomic<bool> g_modalSuspended{ false };
	double g_lastSourceFps = 0.0;
	std::atomic<bool> g_hasSourceFps{ false };
	std::atomic<bool> g_fgBypassedByFps{ false };

#ifdef _WIN64
	void __stdcall OnLsStatusCallback(
		int status,
		HWND /*hwnd*/,
		int /*inputWidth*/,
		int /*inputHeight*/,
		int /*outputWidth*/,
		int /*outputHeight*/,
		bool /*resized*/,
		float /*scaleFactor*/,
		int errorCode)
	{
		g_liveStatus.store(status);
		g_lastError.store(errorCode);
		DLog(L"LSFG status=%d, error=%d", status, errorCode);
	}
#endif

	CStringW GetSrName(int srType)
	{
		switch (srType) {
		case 1:  return L"LS1";
		case 2:  return L"FSR";
		case 3:  return L"NIS";
		case 4:  return L"SGSR";
		case 5:  return L"CAS";
		case 6:  return L"Anime4K";
		default: return L"\u5173";
		}
	}

	void SaveConfigLocked()
	{
		if (!AfxGetApp()) {
			return;
		}
		CProfile& p = AfxGetProfile();
		p.WriteBool(kProfileSection, L"Enabled",        g_cfg.bEnabled);
		p.WriteBool(kProfileSection, L"FullscreenOnly", g_cfg.bFullscreenOnly);
		p.WriteInt (kProfileSection, L"FgType",         g_cfg.fgType);
		p.WriteInt (kProfileSection, L"FgMode",        g_cfg.fgMode);
		p.WriteInt (kProfileSection, L"FgTarget",      g_cfg.fgTargetPreset);
		p.WriteInt (kProfileSection, L"FgMultiplier",  g_cfg.fgMultiplier);
		p.WriteInt (kProfileSection, L"FgFlowScale",   g_cfg.fgFlowScale);
		p.WriteBool(kProfileSection, L"FgPerformance", g_cfg.fgPerformance);
		p.WriteBool(kProfileSection, L"HdrSupport",    g_cfg.hdrSupport);
		p.WriteBool(kProfileSection, L"DrawFps",       g_cfg.drawFps);
		p.WriteInt (kProfileSection, L"CaptureApi",    g_cfg.captureApi);

		p.WriteInt (kProfileSection, L"SrType",        g_cfg.srType);
		p.WriteInt (kProfileSection, L"SrSharpness",   g_cfg.srSharpness);
		p.WriteBool(kProfileSection, L"Ls1Perf",       g_cfg.ls1Perf);
		p.WriteBool(kProfileSection, L"FsrOptimized",  g_cfg.fsrOptimized);
		p.WriteInt (kProfileSection, L"Anime4kSize",   g_cfg.anime4kSize);
		p.Flush(true);
	}

	void UnloadDllLocked()
	{
		if (g_dll.hModule) {
			if (g_dll.initialized) {
				if (g_dll.pfnActivate && (g_liveStatus.load() == 2 || g_liveStatus.load() == 3)) {
					g_dll.pfnActivate(nullptr);
				}
				if (g_dll.pfnUnInit) {
					g_dll.pfnUnInit();
				}
				g_dll.initialized = false;
			}
			::FreeLibrary(g_dll.hModule);
			g_dll = {};
		}
		g_liveStatus.store(0);
		g_hasActiveGeom = false;
		g_lastGeom = {};
	}

	bool EnsureDllLoadedLocked(CStringW& outFailReason)
	{
		outFailReason.Empty();
#ifndef _WIN64
		outFailReason = L"\u5C0F\u9EC4\u9E2D\u4EC5\u652F\u6301 64 \u4F4D (x64) \u7248\u672C";
		return false;
#else
		if (g_dll.hModule && g_dll.initialized) {
			return true;
		}

		const CStringW dllPath = Lsfg::GetDllPath();
		if (!::PathFileExistsW(dllPath)) {
			outFailReason = L"\u672A\u68C0\u6D4B\u5230 LSFG\\Lossless.dll";
			return false;
		}

		HMODULE hMod = ::LoadLibraryExW(dllPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!hMod) {
			outFailReason.Format(L"\u52A0\u8F7D LSFG\\Lossless.dll \u5931\u8D25 (\u9519\u8BEF\u7801 %lu)", ::GetLastError());
			return false;
		}

		auto pfnInit      = reinterpret_cast<PFN_Init>(::GetProcAddress(hMod, "Init"));
		auto pfnUnInit    = reinterpret_cast<PFN_UnInit>(::GetProcAddress(hMod, "UnInit"));
		auto pfnActivate  = reinterpret_cast<PFN_Activate>(::GetProcAddress(hMod, "Activate"));
		auto pfnApply     = reinterpret_cast<PFN_ApplySettings>(::GetProcAddress(hMod, "ApplySettings"));
		auto pfnWinBuild  = reinterpret_cast<PFN_IsWindowsBuildAtLeast>(::GetProcAddress(hMod, "IsWindowsBuildAtLeast"));
		auto pfnRefresh   = reinterpret_cast<PFN_GetDwmRefreshRate>(::GetProcAddress(hMod, "GetDwmRefreshRate"));

		if (!pfnInit || !pfnUnInit || !pfnActivate || !pfnApply || !pfnWinBuild) {
			::FreeLibrary(hMod);
			outFailReason = L"Lossless.dll \u7248\u672C\u4E0D\u517C\u5BB9\uFF08\u7F3A\u5C11\u5BFC\u51FA\u51FD\u6570\uFF09";
			return false;
		}

		if (!pfnWinBuild(19041)) {
			::FreeLibrary(hMod);
			outFailReason = L"\u7CFB\u7EDF\u7248\u672C\u8FC7\u4F4E\uFF08\u9700\u8981 Windows 10 2004 / Build 19041+\uFF09";
			return false;
		}

		if (!pfnInit(&OnLsStatusCallback)) {
			::FreeLibrary(hMod);
			outFailReason = L"Lossless.dll \u521D\u59CB\u5316\u5931\u8D25";
			return false;
		}

		g_dll.hModule = hMod;
		g_dll.initialized = true;
		g_dll.pfnInit = pfnInit;
		g_dll.pfnUnInit = pfnUnInit;
		g_dll.pfnActivate = pfnActivate;
		g_dll.pfnApplySettings = pfnApply;
		g_dll.pfnIsWinBuildAtLeast = pfnWinBuild;
		g_dll.pfnGetRefreshRate = pfnRefresh;
		return true;
#endif
	}

	float GetMonitorRefreshRateLocked(HWND hMainWnd)
	{
		if (::IsWindow(hMainWnd)) {
			HMONITOR hMon = ::MonitorFromWindow(hMainWnd, MONITOR_DEFAULTTONEAREST);
			MONITORINFOEXW mi = { sizeof(mi) };
			if (hMon && ::GetMonitorInfoW(hMon, &mi)) {
				DEVMODEW dm = { sizeof(dm) };
				if (::EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
					if (dm.dmDisplayFrequency >= 10 && dm.dmDisplayFrequency <= 1000) {
						return static_cast<float>(dm.dmDisplayFrequency);
					}
				}
			}
		}
		if (g_dll.initialized && g_dll.pfnGetRefreshRate) {
			const float hz = g_dll.pfnGetRefreshRate();
			if (hz >= 10.0f && hz <= 1000.0f) {
				return hz;
			}
		}
		return 60.0f;
	}

	void ApplySettingsToDllLocked(const ActiveGeometry& geom)
	{
		if (!g_dll.initialized || !g_dll.pfnApplySettings) {
			return;
		}

		// Lossless.dll always renders into a fullscreen monitor overlay;
		// always use Auto + AspectRatio so output fills the screen cleanly.
		const int scalingMode = 0;    // 0=Auto
		const int scalingFitMode = 0; // 0=AspectRatio
		const float scaleFactor = 1.0f;

		int scalingSubtype = 0;
		if (g_cfg.srType == 1) {
			scalingSubtype = g_cfg.ls1Perf ? 1 : 0;
		} else if (g_cfg.srType == 2) {
			scalingSubtype = g_cfg.fsrOptimized ? 1 : 0;
		} else if (g_cfg.srType == 6) {
			scalingSubtype = std::clamp(g_cfg.anime4kSize, 0, 4);
		}

		float targetFps = (g_cfg.fgTargetPreset > 0)
			? static_cast<float>(g_cfg.fgTargetPreset)
			: GetMonitorRefreshRateLocked(geom.hWnd);
		targetFps = std::clamp(targetFps, 10.0f, 1000.0f);
		const float mult = static_cast<float>(std::clamp(g_cfg.fgMultiplier, 1, 20));
		const int flow = std::clamp(g_cfg.fgFlowScale, 25, 100);
		const int sharpness = std::clamp(g_cfg.srSharpness, 1, 10);

		int captureApi = g_cfg.captureApi;
		if (captureApi < 0) {
			captureApi = (g_dll.pfnIsWinBuildAtLeast && g_dll.pfnIsWinBuildAtLeast(26100)) ? 0 : 1;
		}

		g_dll.pfnApplySettings(
			scalingMode,
			scalingFitMode,
			g_cfg.srType,
			scalingSubtype,
			scaleFactor,
			false, // resizeBeforeScale
			sharpness,
			false, // VRS
			geom.effectiveFgType,
			g_cfg.fgPerformance ? 1 : 0,
			g_cfg.fgMode,
			mult,
			targetFps,
			flow,
			false, // clipCursor
			false, // cursorSensitivity
			false, // hideCursor
			true,  // scaleCursor
			1,     // syncMode = DEFAULT
			3,     // maxFrameLatency
			true,  // gsyncSupport
			g_cfg.hdrSupport,
			captureApi,
			1,     // queueTarget
			g_cfg.drawFps,
			0,     // gpuId = Auto
			0,     // displayId = Auto
			geom.cropLeft,
			geom.cropTop,
			geom.cropRight,
			geom.cropBottom,
			true,  // multiDisplayMode
			0      // setupPhase
		);
	}

	void DeactivateLocked()
	{
		if (g_dll.initialized && g_dll.pfnActivate) {
			const int st = g_liveStatus.load();
			if (st == 2 || st == 3) {
				g_dll.pfnActivate(nullptr);
			}
		}
		g_hasActiveGeom = false;
	}

	// Compact in-memory Win32 dialog builder (zero .rc edits)
	class DlgTemplateBuilder {
		std::vector<BYTE> m_buf;
		WORD m_itemCount = 0;

		void Align(size_t alignment)
		{
			const size_t rem = m_buf.size() % alignment;
			if (rem) {
				m_buf.insert(m_buf.end(), alignment - rem, 0);
			}
		}

		void AppendBytes(const void* data, size_t size)
		{
			const auto* p = static_cast<const BYTE*>(data);
			m_buf.insert(m_buf.end(), p, p + size);
		}

		void AppendWord(WORD w) { AppendBytes(&w, sizeof(w)); }

		void AppendString(LPCWSTR str)
		{
			if (!str) {
				AppendWord(0);
				return;
			}
			AppendBytes(str, (wcslen(str) + 1) * sizeof(wchar_t));
		}

	public:
		void Begin(short cx, short cy, LPCWSTR title)
		{
			m_buf.clear();
			m_itemCount = 0;

			DLGTEMPLATE dt = {};
			dt.style = DS_SETFONT | DS_MODALFRAME | DS_FIXEDSYS | WS_POPUP | WS_CAPTION | WS_SYSMENU;
			dt.cx = cx;
			dt.cy = cy;
			AppendBytes(&dt, sizeof(dt));
			AppendWord(0);
			AppendWord(0);
			AppendString(title);
			AppendWord(9);
			AppendString(L"Segoe UI");
		}

		void AddItem(WORD classAtom, WORD id, DWORD style, short x, short y, short cx, short cy, LPCWSTR text)
		{
			Align(sizeof(DWORD));
			DLGITEMTEMPLATE item = {};
			item.style = WS_CHILD | WS_VISIBLE | style;
			item.x = x;
			item.y = y;
			item.cx = cx;
			item.cy = cy;
			item.id = id;
			AppendBytes(&item, sizeof(item));
			AppendWord(0xFFFF);
			AppendWord(classAtom); // 0x0080=Button, 0x0081=Edit, 0x0082=Static, 0x0085=ComboBox
			AppendString(text);
			AppendWord(0);
			++m_itemCount;
		}

		void AddLabel(short x, short y, short cx, short cy, LPCWSTR text)
		{
			AddItem(0x0082, static_cast<WORD>(0xFFFF), SS_LEFT, x, y, cx, cy, text);
		}

		void AddEdit(WORD id, short x, short y, short cx, short cy, DWORD extra = 0)
		{
			AddItem(0x0081, id, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL | extra, x, y, cx, cy, L"");
		}

		void AddCombo(WORD id, short x, short y, short cx, short dropCy)
		{
			AddItem(0x0085, id, WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, x, y, cx, dropCy, L"");
		}

		void AddCheck(WORD id, short x, short y, short cx, short cy, LPCWSTR text)
		{
			AddItem(0x0080, id, WS_TABSTOP | BS_AUTOCHECKBOX, x, y, cx, cy, text);
		}

		void AddButton(WORD id, short x, short y, short cx, short cy, LPCWSTR text, DWORD extra = 0)
		{
			AddItem(0x0080, id, WS_TABSTOP | BS_PUSHBUTTON | extra, x, y, cx, cy, text);
		}

		const DLGTEMPLATE* Finalize()
		{
			reinterpret_cast<DLGTEMPLATE*>(m_buf.data())->cdit = m_itemCount;
			return reinterpret_cast<DLGTEMPLATE*>(m_buf.data());
		}
	};

	void CenterWindowOnParent(HWND hDlg, HWND hParent)
	{
		RECT rcDlg = {};
		::GetWindowRect(hDlg, &rcDlg);
		const int w = rcDlg.right - rcDlg.left;
		const int h = rcDlg.bottom - rcDlg.top;

		RECT rcOwner = {};
		if (!hParent || !::IsWindow(hParent) || !::GetWindowRect(hParent, &rcOwner)) {
			::SystemParametersInfoW(SPI_GETWORKAREA, 0, &rcOwner, 0);
		}
		::SetWindowPos(hDlg, nullptr,
			rcOwner.left + ((rcOwner.right - rcOwner.left) - w) / 2,
			rcOwner.top + ((rcOwner.bottom - rcOwner.top) - h) / 2,
			0, 0, SWP_NOSIZE | SWP_NOZORDER);
	}

	int GetDlgIntText(HWND hDlg, WORD id, int defVal)
	{
		WCHAR buf[64] = {};
		if (::GetDlgItemTextW(hDlg, id, buf, static_cast<int>(std::size(buf))) > 0) {
			return _wtoi(buf);
		}
		return defVal;
	}

	// Control IDs for dynamic dialogs
	constexpr WORD IDC_LF_ALGO      = 5001;
	constexpr WORD IDC_LF_MODE      = 5002;
	constexpr WORD IDC_LF_TARGET    = 5003;
	constexpr WORD IDC_LF_MULT      = 5004;
	constexpr WORD IDC_LF_FLOW      = 5005;
	constexpr WORD IDC_LF_CAPAPI    = 5006;
	constexpr WORD IDC_LF_PERF      = 5007;
	constexpr WORD IDC_LF_HDR       = 5008;
	constexpr WORD IDC_LF_DRAWFPS   = 5009;

	constexpr WORD IDC_LS_TYPE      = 5101;
	constexpr WORD IDC_LS_SHARP     = 5103;
	constexpr WORD IDC_LS_A4K       = 5104;
	constexpr WORD IDC_LS_LS1PERF   = 5105;
	constexpr WORD IDC_LS_FSROPT    = 5106;

	INT_PTR CALLBACK FgDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg) {
		case WM_INITDIALOG: {
			auto* cfg = reinterpret_cast<LsfgConfig*>(lParam);
			::SetWindowLongPtrW(hDlg, DWLP_USER, reinterpret_cast<LONG_PTR>(cfg));

			HWND hAlgo = ::GetDlgItem(hDlg, IDC_LF_ALGO);
			::SendMessageW(hAlgo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"LSFG4 (\u63A8\u8350)"));
			::SendMessageW(hAlgo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"LSFG3"));
			::SendMessageW(hAlgo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5173\u95ED\u8865\u5E27"));
			const int algoIdx = (cfg->fgType == 1) ? 0 : (cfg->fgType == 2 ? 1 : 2);
			::SendMessageW(hAlgo, CB_SETCURSEL, algoIdx, 0);

			HWND hMode = ::GetDlgItem(hDlg, IDC_LF_MODE);
			::SendMessageW(hMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u56FA\u5B9A\u76EE\u6807\u5E27\u7387 (Adaptive)"));
			::SendMessageW(hMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u56FA\u5B9A\u500D\u6570 (Fixed xN)"));
			::SendMessageW(hMode, CB_SETCURSEL, (cfg->fgMode == 1) ? 0 : 1, 0);

			::SetDlgItemInt(hDlg, IDC_LF_TARGET, static_cast<UINT>(std::max(0, cfg->fgTargetPreset)), FALSE);
			::SetDlgItemInt(hDlg, IDC_LF_MULT,   static_cast<UINT>(std::clamp(cfg->fgMultiplier, 2, 20)), FALSE);
			::SetDlgItemInt(hDlg, IDC_LF_FLOW,   static_cast<UINT>(std::clamp(cfg->fgFlowScale, 25, 100)), FALSE);

			HWND hApi = ::GetDlgItem(hDlg, IDC_LF_CAPAPI);
			::SendMessageW(hApi, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u81EA\u52A8 (Win11 24H2 WGC / \u5176\u4F59 DXGI)"));
			::SendMessageW(hApi, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"WGC (Windows Graphics Capture)"));
			::SendMessageW(hApi, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"DXGI Desktop Duplication"));
			::SendMessageW(hApi, CB_SETCURSEL, (cfg->captureApi == 0) ? 1 : (cfg->captureApi == 1 ? 2 : 0), 0);

			::CheckDlgButton(hDlg, IDC_LF_PERF,    cfg->fgPerformance ? BST_CHECKED : BST_UNCHECKED);
			::CheckDlgButton(hDlg, IDC_LF_HDR,     cfg->hdrSupport    ? BST_CHECKED : BST_UNCHECKED);
			::CheckDlgButton(hDlg, IDC_LF_DRAWFPS, cfg->drawFps       ? BST_CHECKED : BST_UNCHECKED);

			DarkTheme::ThemeDialog(hDlg);
			CenterWindowOnParent(hDlg, ::GetParent(hDlg));
			return TRUE;
		}
		case WM_CTLCOLORDLG:
		case WM_CTLCOLORSTATIC:
		case WM_CTLCOLOREDIT:
		case WM_CTLCOLORBTN: {
			UINT ctlType = CTLCOLOR_DLG;
			if (msg == WM_CTLCOLORSTATIC) ctlType = CTLCOLOR_STATIC;
			else if (msg == WM_CTLCOLOREDIT) ctlType = CTLCOLOR_EDIT;
			else if (msg == WM_CTLCOLORBTN) ctlType = CTLCOLOR_BTN;
			if (HBRUSH hbr = DarkTheme::OnCtlColor(CDC::FromHandle(reinterpret_cast<HDC>(wParam)), ctlType)) {
				return reinterpret_cast<INT_PTR>(hbr);
			}
			break;
		}
		case WM_COMMAND: {
			auto* cfg = reinterpret_cast<LsfgConfig*>(::GetWindowLongPtrW(hDlg, DWLP_USER));
			if (LOWORD(wParam) == IDOK && cfg) {
				const int algoIdx = static_cast<int>(::SendDlgItemMessageW(hDlg, IDC_LF_ALGO, CB_GETCURSEL, 0, 0));
				cfg->fgType = (algoIdx == 0) ? 1 : (algoIdx == 1 ? 2 : 0);

				const int modeIdx = static_cast<int>(::SendDlgItemMessageW(hDlg, IDC_LF_MODE, CB_GETCURSEL, 0, 0));
				cfg->fgMode = (modeIdx == 0) ? 1 : 0;

				const int target = GetDlgIntText(hDlg, IDC_LF_TARGET, cfg->fgTargetPreset);
				cfg->fgTargetPreset = (target <= 0) ? 0 : std::clamp(target, 10, 1000);
				cfg->fgMultiplier   = std::clamp(GetDlgIntText(hDlg, IDC_LF_MULT, cfg->fgMultiplier), 2, 20);
				cfg->fgFlowScale    = std::clamp(GetDlgIntText(hDlg, IDC_LF_FLOW, cfg->fgFlowScale), 25, 100);

				const int apiIdx = static_cast<int>(::SendDlgItemMessageW(hDlg, IDC_LF_CAPAPI, CB_GETCURSEL, 0, 0));
				cfg->captureApi = (apiIdx == 1) ? 0 : (apiIdx == 2 ? 1 : -1);

				cfg->fgPerformance = (::IsDlgButtonChecked(hDlg, IDC_LF_PERF) == BST_CHECKED);
				cfg->hdrSupport    = (::IsDlgButtonChecked(hDlg, IDC_LF_HDR) == BST_CHECKED);
				cfg->drawFps       = (::IsDlgButtonChecked(hDlg, IDC_LF_DRAWFPS) == BST_CHECKED);
				::EndDialog(hDlg, IDOK);
				return TRUE;
			}
			if (LOWORD(wParam) == IDCANCEL) {
				::EndDialog(hDlg, IDCANCEL);
				return TRUE;
			}
			break;
		}
		}
		return FALSE;
	}

	INT_PTR CALLBACK SrDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg) {
		case WM_INITDIALOG: {
			auto* cfg = reinterpret_cast<LsfgConfig*>(lParam);
			::SetWindowLongPtrW(hDlg, DWLP_USER, reinterpret_cast<LONG_PTR>(cfg));

			HWND hType = ::GetDlgItem(hDlg, IDC_LS_TYPE);
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5173\u95ED (\u7531 MPC-BE \u6E32\u67D3\u5668\u7F29\u653E)"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"LS1"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AMD FSR"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"NVIDIA NIS"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Snapdragon SGSR"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Bicubic CAS"));
			::SendMessageW(hType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Anime4K"));
			::SendMessageW(hType, CB_SETCURSEL, std::clamp(cfg->srType, 0, 6), 0);

			::SetDlgItemInt(hDlg, IDC_LS_SHARP, static_cast<UINT>(std::clamp(cfg->srSharpness, 1, 10)), FALSE);

			HWND hA4k = ::GetDlgItem(hDlg, IDC_LS_A4K);
			const LPCWSTR a4kNames[] = { L"S", L"M", L"L", L"VL", L"UL" };
			for (auto nm : a4kNames) {
				::SendMessageW(hA4k, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(nm));
			}
			::SendMessageW(hA4k, CB_SETCURSEL, std::clamp(cfg->anime4kSize, 0, 4), 0);

			::CheckDlgButton(hDlg, IDC_LS_LS1PERF, cfg->ls1Perf      ? BST_CHECKED : BST_UNCHECKED);
			::CheckDlgButton(hDlg, IDC_LS_FSROPT,  cfg->fsrOptimized ? BST_CHECKED : BST_UNCHECKED);

			DarkTheme::ThemeDialog(hDlg);
			CenterWindowOnParent(hDlg, ::GetParent(hDlg));
			return TRUE;
		}
		case WM_CTLCOLORDLG:
		case WM_CTLCOLORSTATIC:
		case WM_CTLCOLOREDIT:
		case WM_CTLCOLORBTN: {
			UINT ctlType = CTLCOLOR_DLG;
			if (msg == WM_CTLCOLORSTATIC) ctlType = CTLCOLOR_STATIC;
			else if (msg == WM_CTLCOLOREDIT) ctlType = CTLCOLOR_EDIT;
			else if (msg == WM_CTLCOLORBTN) ctlType = CTLCOLOR_BTN;
			if (HBRUSH hbr = DarkTheme::OnCtlColor(CDC::FromHandle(reinterpret_cast<HDC>(wParam)), ctlType)) {
				return reinterpret_cast<INT_PTR>(hbr);
			}
			break;
		}
		case WM_COMMAND: {
			auto* cfg = reinterpret_cast<LsfgConfig*>(::GetWindowLongPtrW(hDlg, DWLP_USER));
			if (LOWORD(wParam) == IDOK && cfg) {
				cfg->srType       = std::clamp(static_cast<int>(::SendDlgItemMessageW(hDlg, IDC_LS_TYPE, CB_GETCURSEL, 0, 0)), 0, 6);
				cfg->srSharpness  = std::clamp(GetDlgIntText(hDlg, IDC_LS_SHARP, cfg->srSharpness), 1, 10);
				cfg->anime4kSize  = std::clamp(static_cast<int>(::SendDlgItemMessageW(hDlg, IDC_LS_A4K, CB_GETCURSEL, 0, 0)), 0, 4);
				cfg->ls1Perf      = (::IsDlgButtonChecked(hDlg, IDC_LS_LS1PERF) == BST_CHECKED);
				cfg->fsrOptimized = (::IsDlgButtonChecked(hDlg, IDC_LS_FSROPT) == BST_CHECKED);
				::EndDialog(hDlg, IDOK);
				return TRUE;
			}
			if (LOWORD(wParam) == IDCANCEL) {
				::EndDialog(hDlg, IDCANCEL);
				return TRUE;
			}
			break;
		}
		}
		return FALSE;
	}

	bool ShowFrameGenDialog(CWnd* pParent, LsfgConfig& cfg)
	{
		DlgTemplateBuilder b;
		b.Begin(265, 168, L"\u5C0F\u9EC4\u9E2D - \u8865\u5E27\u8BBE\u7F6E (LSFG)");

		b.AddLabel(10, 14, 72, 10, L"\u8865\u5E27\u7B97\u6CD5:");
		b.AddCombo(IDC_LF_ALGO, 86, 11, 168, 80);

		b.AddLabel(10, 34, 72, 10, L"\u8865\u5E27\u6A21\u5F0F:");
		b.AddCombo(IDC_LF_MODE, 86, 31, 168, 60);

		b.AddLabel(10, 54, 72, 10, L"\u76EE\u6807\u5E27\u7387 (0=\u5C4F\u5E55):");
		b.AddEdit(IDC_LF_TARGET, 86, 51, 56, 14, ES_NUMBER);

		b.AddLabel(154, 54, 46, 10, L"\u500D\u6570 (2-20):");
		b.AddEdit(IDC_LF_MULT, 204, 51, 50, 14, ES_NUMBER);

		b.AddLabel(10, 74, 72, 10, L"\u5149\u6D41\u6BD4\u4F8B (25-100%):");
		b.AddEdit(IDC_LF_FLOW, 86, 71, 56, 14, ES_NUMBER);

		b.AddLabel(10, 94, 72, 10, L"\u6355\u83B7 API:");
		b.AddCombo(IDC_LF_CAPAPI, 86, 91, 168, 70);

		b.AddCheck(IDC_LF_PERF,    12, 114, 115, 12, L"\u6027\u80FD\u6A21\u5F0F (Performance)");
		b.AddCheck(IDC_LF_HDR,     138, 114, 115, 12, L"HDR \u652F\u6301");
		b.AddCheck(IDC_LF_DRAWFPS, 12, 130, 160, 12, L"\u5DE6\u4E0A\u89D2\u663E\u793A\u5B9E\u65F6\u5E27\u7387 (Draw FPS)");

		b.AddButton(IDOK, 146, 146, 52, 15, L"\u786E\u5B9A", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 202, 146, 52, 15, L"\u53D6\u6D88");

		const HWND hParent = pParent ? pParent->GetSafeHwnd() : (AfxGetMainWnd() ? AfxGetMainWnd()->GetSafeHwnd() : nullptr);
		return ::DialogBoxIndirectParamW(AfxGetInstanceHandle(), b.Finalize(), hParent, FgDlgProc, reinterpret_cast<LPARAM>(&cfg)) == IDOK;
	}

	bool ShowUpscaleDialog(CWnd* pParent, LsfgConfig& cfg)
	{
		DlgTemplateBuilder b;
		b.Begin(265, 118, L"\u5C0F\u9EC4\u9E2D - \u8D85\u5206\u8BBE\u7F6E");

		b.AddLabel(10, 14, 72, 10, L"\u8D85\u5206\u7B97\u6CD5:");
		b.AddCombo(IDC_LS_TYPE, 86, 11, 168, 110);

		b.AddLabel(10, 34, 72, 10, L"\u9510\u5EA6 (1-10):");
		b.AddEdit(IDC_LS_SHARP, 86, 31, 56, 14, ES_NUMBER);

		b.AddLabel(152, 34, 48, 10, L"Anime4K \u6863\u4F4D:");
		b.AddCombo(IDC_LS_A4K, 204, 31, 50, 80);

		b.AddCheck(IDC_LS_LS1PERF, 12, 56, 110, 12, L"LS1 \u6027\u80FD\u6A21\u5F0F");
		b.AddCheck(IDC_LS_FSROPT,  132, 56, 120, 12, L"FSR \u4F18\u5316\u7248 (Optimized)");

		b.AddLabel(10, 76, 244, 12, L"\u9ED8\u8BA4\u5173\u95ED\u8D85\u5206\uFF0C\u753B\u9762\u7F29\u653E\u7531 MPC-BE \u6E32\u67D3\u5668\u8D1F\u8D23\u3002");

		b.AddButton(IDOK, 146, 96, 52, 15, L"\u786E\u5B9A", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 202, 96, 52, 15, L"\u53D6\u6D88");

		const HWND hParent = pParent ? pParent->GetSafeHwnd() : (AfxGetMainWnd() ? AfxGetMainWnd()->GetSafeHwnd() : nullptr);
		return ::DialogBoxIndirectParamW(AfxGetInstanceHandle(), b.Finalize(), hParent, SrDlgProc, reinterpret_cast<LPARAM>(&cfg)) == IDOK;
	}

	CStringW FormatBadgeLocked(bool bIncludeDisabled)
	{
		if (!g_cfg.bEnabled) {
			return bIncludeDisabled ? L"\u5DF2\u5173\u95ED" : L"";
		}

		CStringW fgPart;
		if (g_cfg.fgType != 0) {
			const LPCWSTR algo = (g_cfg.fgType == 1) ? L"LSFG4" : L"LSFG3";
			if (g_cfg.fgMode == 1) {
				if (g_cfg.fgTargetPreset <= 0) {
					fgPart.Format(L"%s \u5C4F\u5E55Hz", algo);
				} else {
					fgPart.Format(L"%s %dfps", algo, g_cfg.fgTargetPreset);
				}
			} else {
				fgPart.Format(L"%s x%d", algo, g_cfg.fgMultiplier);
			}
		}

		CStringW srPart;
		if (g_cfg.srType != 0) {
			srPart = GetSrName(g_cfg.srType);
		}

		if (!fgPart.IsEmpty() && !srPart.IsEmpty()) {
			return fgPart + L" | " + srPart;
		}
		if (!fgPart.IsEmpty()) {
			return fgPart;
		}
		if (!srPart.IsEmpty()) {
			return srPart;
		}
		return L"\u5DF2\u5173\u95ED";
	}
} // namespace

namespace Lsfg {
	CStringW GetDllPath()
	{
		return GetProgramDir() + L"LSFG\\Lossless.dll";
	}

	void LoadConfig()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_cfgLoaded) {
			return;
		}
		g_cfgLoaded = true;

		if (!AfxGetApp()) {
			return;
		}
		CProfile& p = AfxGetProfile();
		p.ReadBool(kProfileSection, L"Enabled",        g_cfg.bEnabled);
		p.ReadBool(kProfileSection, L"FullscreenOnly", g_cfg.bFullscreenOnly);
		p.ReadInt (kProfileSection, L"FgType",         g_cfg.fgType, 0, 2);
		p.ReadInt (kProfileSection, L"FgMode",        g_cfg.fgMode, 0, 1);
		p.ReadInt (kProfileSection, L"FgTarget",      g_cfg.fgTargetPreset, 0, 1000);
		p.ReadInt (kProfileSection, L"FgMultiplier",  g_cfg.fgMultiplier, 2, 20);
		p.ReadInt (kProfileSection, L"FgFlowScale",   g_cfg.fgFlowScale, 25, 100);
		p.ReadBool(kProfileSection, L"FgPerformance", g_cfg.fgPerformance);
		p.ReadBool(kProfileSection, L"HdrSupport",    g_cfg.hdrSupport);
		p.ReadBool(kProfileSection, L"DrawFps",       g_cfg.drawFps);
		p.ReadInt (kProfileSection, L"CaptureApi",    g_cfg.captureApi, -1, 1);

		p.ReadInt (kProfileSection, L"SrType",        g_cfg.srType, 0, 6);
		p.ReadInt (kProfileSection, L"SrSharpness",   g_cfg.srSharpness, 1, 10);
		p.ReadBool(kProfileSection, L"Ls1Perf",       g_cfg.ls1Perf);
		p.ReadBool(kProfileSection, L"FsrOptimized",  g_cfg.fsrOptimized);
		p.ReadInt (kProfileSection, L"Anime4kSize",   g_cfg.anime4kSize, 0, 4);

		// Never stay enabled if Lossless.dll is missing on startup
		if (g_cfg.bEnabled) {
			CStringW reason;
			if (!EnsureDllLoadedLocked(reason)) {
				g_cfg.bEnabled = false;
			}
		}
	}

	void Shutdown()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		UnloadDllLocked();
	}

	bool IsEnabled()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return g_cfg.bEnabled;
	}

	bool IsLiveActive()
	{
		const int st = g_liveStatus.load();
		return st == 2 || st == 3;
	}

	bool HasKnownSourceFps()
	{
		return g_hasSourceFps.load();
	}

	CStringW GetActiveBadgeText()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_cfg.bEnabled) {
			return {};
		}
		if (g_fgBypassedByFps.load()) {
			if (g_cfg.srType == 0) {
				const CStringW badge = FormatBadgeLocked(false);
				return badge.IsEmpty() ? CStringW() : (badge + L" \u5DF2\u8FBE\u6807");
			}
			return GetSrName(g_cfg.srType) + L" (\u8865\u5E27\u5DF2\u8FBE\u6807)";
		}
		const CStringW badge = FormatBadgeLocked(false);
		if (badge.IsEmpty()) {
			return {};
		}
		if (g_cfg.bFullscreenOnly && !IsLiveActive()) {
			return badge + L" \u5F85\u547D";
		}
		return badge;
	}

	CStringW GetMenuRootTitle()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		return L"\u5C0F\u9EC4\u9E2D (LSFG) [" + FormatBadgeLocked(true) + L"]";
	}

	CStringW GetDetailedTooltipText()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_cfg.bEnabled) {
			return L"Lossless Scaling: \u5DF2\u5173\u95ED";
		}

		LPCWSTR stateLabel = L"\u5F85\u547D";
		if (IsLiveActive()) {
			stateLabel = g_fgBypassedByFps.load()
				? L"\u4EC5\u8D85\u5206-\u8865\u5E27\u5DF2\u8FBE\u6807"
				: L"\u8FD0\u884C\u4E2D";
		} else if (g_fgBypassedByFps.load()) {
			stateLabel = L"\u5DF2\u8FBE\u6807\u514D\u8865\u5E27";
		}

		CStringW text;
		text.Format(L"Lossless Scaling (%s): %s | \u8D85\u5206: %s | \u5149\u6D41 %d%%",
			stateLabel,
			g_cfg.fgType == 0 ? L"\u8865\u5E27\u5173" : FormatBadgeLocked(true).GetString(),
			GetSrName(g_cfg.srType).GetString(),
			g_cfg.fgFlowScale);
		if (g_lastSourceFps > 0.1) {
			text.AppendFormat(L" | \u6E90 %.2ffps", g_lastSourceFps);
		}
		return text;
	}

	void BuildPopupMenu(CMenu& menu)
	{
		if (menu.GetSafeHmenu()) {
			menu.DestroyMenu();
		}

		menu.CreatePopupMenu();

		CMenu fgSubMenu;
		CMenu srSubMenu;
		fgSubMenu.CreatePopupMenu();
		srSubMenu.CreatePopupMenu();

		std::lock_guard<std::mutex> lock(g_mutex);

		menu.AppendMenuW(MF_STRING | (g_cfg.bEnabled ? MF_CHECKED : MF_UNCHECKED), ID_LSFG_TOGGLE_ENABLE, L"\u542F\u7528\u5C0F\u9EC4\u9E2D");
		menu.AppendMenuW(MF_STRING | (g_cfg.bFullscreenOnly ? MF_CHECKED : MF_UNCHECKED), ID_LSFG_TOGGLE_FSONLY, L"\u4EC5\u5168\u5C4F\u64AD\u653E\u65F6\u6FC0\u6D3B (\u63A8\u8350)");
		menu.AppendMenuW(MF_STRING | (g_cfg.drawFps ? MF_CHECKED : MF_UNCHECKED), ID_LSFG_TOGGLE_DRAWFPS, L"\u663E\u793A\u5B9E\u65F6\u5E27\u7387 (Draw FPS)");
		menu.AppendMenuW(MF_SEPARATOR);

		// Frame Generation submenu
		const bool bFgOn = (g_cfg.fgType != 0);
		const bool bAdaptive = (g_cfg.fgMode == 1);
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && bAdaptive && g_cfg.fgTargetPreset == 60  ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_TARGET_60,  L"\u56FA\u5B9A 60 FPS");
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && bAdaptive && g_cfg.fgTargetPreset == 120 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_TARGET_120, L"\u56FA\u5B9A 120 FPS");
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && bAdaptive && g_cfg.fgTargetPreset == 0   ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_TARGET_MON, L"\u56FA\u5B9A \u663E\u793A\u5668\u5237\u65B0\u7387");
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && !bAdaptive && g_cfg.fgMultiplier == 2 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_MULT_2X, L"\u500D\u6570 x2");
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && !bAdaptive && g_cfg.fgMultiplier == 3 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_MULT_3X, L"\u500D\u6570 x3");
		fgSubMenu.AppendMenuW(MF_STRING | (bFgOn && !bAdaptive && g_cfg.fgMultiplier == 4 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_MULT_4X, L"\u500D\u6570 x4");
		fgSubMenu.AppendMenuW(MF_STRING | (!bFgOn ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_OFF, L"\u5173\u95ED\u8865\u5E27 (\u4EC5\u8D85\u5206)");
		fgSubMenu.AppendMenuW(MF_SEPARATOR);
		fgSubMenu.AppendMenuW(MF_STRING | (g_cfg.fgType == 1 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_ALGO_LSFG4, L"\u7B97\u6CD5: LSFG4");
		fgSubMenu.AppendMenuW(MF_STRING | (g_cfg.fgType == 2 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_FG_ALGO_LSFG3, L"\u7B97\u6CD5: LSFG3");
		fgSubMenu.AppendMenuW(MF_SEPARATOR);
		fgSubMenu.AppendMenuW(MF_STRING | (g_cfg.fgPerformance ? MF_CHECKED : MF_UNCHECKED), ID_LSFG_FG_PERF, L"\u6027\u80FD\u6A21\u5F0F (Performance)");
		fgSubMenu.AppendMenuW(MF_STRING | (g_cfg.hdrSupport ? MF_CHECKED : MF_UNCHECKED), ID_LSFG_FG_HDR, L"HDR \u652F\u6301");
		fgSubMenu.AppendMenuW(MF_SEPARATOR);
		fgSubMenu.AppendMenuW(MF_STRING, ID_LSFG_FG_MORE_DLG, L"\u66F4\u591A\u8865\u5E27\u53C2\u6570...");

		// Upscaling submenu
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 0 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_OFF,     L"\u5173\u95ED (\u7531 MPC-BE \u6E32\u67D3\u5668\u7F29\u653E)");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 1 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_LS1,     L"LS1");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 2 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_FSR,     L"AMD FSR");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 6 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_ANIME4K, L"Anime4K");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 3 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_NIS,     L"NVIDIA NIS");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 4 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_SGSR,    L"Snapdragon SGSR");
		srSubMenu.AppendMenuW(MF_STRING | (g_cfg.srType == 5 ? (MFT_RADIOCHECK | MF_CHECKED) : 0), ID_LSFG_SR_CAS,     L"Bicubic CAS");
		srSubMenu.AppendMenuW(MF_SEPARATOR);
		srSubMenu.AppendMenuW(MF_STRING, ID_LSFG_SR_MORE_DLG, L"\u66F4\u591A\u8D85\u5206\u53C2\u6570...");

		menu.AppendMenuW(MF_POPUP, reinterpret_cast<UINT_PTR>(fgSubMenu.Detach()), L"\u8865\u5E27\u8BBE\u7F6E");
		menu.AppendMenuW(MF_POPUP, reinterpret_cast<UINT_PTR>(srSubMenu.Detach()), L"\u8D85\u5206\u8BBE\u7F6E");
	}

	bool HandleCommand(UINT nID, CWnd* pParent, CStringW& outOsdMsg, bool& outNeedResync)
	{
		outOsdMsg.Empty();
		outNeedResync = false;

		if (nID < ID_LSFG_CMD_FIRST || nID > ID_LSFG_CMD_LAST) {
			return false;
		}

		if (nID == ID_LSFG_FG_MORE_DLG || nID == ID_LSFG_SR_MORE_DLG) {
			LsfgConfig tmp;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				tmp = g_cfg;
				g_modalSuspended.store(true);
				DeactivateLocked();
			}

			const bool ok = (nID == ID_LSFG_FG_MORE_DLG)
				? ShowFrameGenDialog(pParent, tmp)
				: ShowUpscaleDialog(pParent, tmp);

			{
				std::lock_guard<std::mutex> lock(g_mutex);
				g_modalSuspended.store(false);
				if (ok) {
					g_cfg = tmp;
					SaveConfigLocked();
					outOsdMsg = L"\u5C0F\u9EC4\u9E2D: " + FormatBadgeLocked(true);
					outNeedResync = true;
				} else if (g_cfg.bEnabled) {
					outNeedResync = true;
				}
			}
			return true;
		}

		std::lock_guard<std::mutex> lock(g_mutex);
		switch (nID) {
		case ID_LSFG_TOGGLE_ENABLE:
			if (!g_cfg.bEnabled) {
				CStringW reason;
				if (!EnsureDllLoadedLocked(reason)) {
					g_cfg.bEnabled = false;
					SaveConfigLocked();
					outOsdMsg = L"\u5C0F\u9EC4\u9E2D\u542F\u52A8\u5931\u8D25: " + reason;
					return true;
				}
				g_cfg.bEnabled = true;
				SaveConfigLocked();
				outOsdMsg = L"\u5C0F\u9EC4\u9E2D\u5DF2\u5F00\u542F: " + FormatBadgeLocked(true);
			} else {
				g_cfg.bEnabled = false;
				DeactivateLocked();
				SaveConfigLocked();
				outOsdMsg = L"\u5C0F\u9EC4\u9E2D\u5DF2\u5173\u95ED";
			}
			outNeedResync = true;
			return true;

		case ID_LSFG_TOGGLE_FSONLY:
			g_cfg.bFullscreenOnly = !g_cfg.bFullscreenOnly;
			SaveConfigLocked();
			outOsdMsg = g_cfg.bFullscreenOnly
				? L"\u5C0F\u9EC4\u9E2D: \u4EC5\u5168\u5C4F\u64AD\u653E\u65F6\u6FC0\u6D3B"
				: L"\u5C0F\u9EC4\u9E2D: \u7A97\u53E3\u4E0E\u5168\u5C4F\u5747\u6FC0\u6D3B (\u81EA\u52A8\u94FA\u6EE1\u5C4F\u5E55)";
			outNeedResync = true;
			return true;

		case ID_LSFG_TOGGLE_DRAWFPS:
			g_cfg.drawFps = !g_cfg.drawFps;
			SaveConfigLocked();
			outOsdMsg = g_cfg.drawFps ? L"\u5C0F\u9EC4\u9E2D: \u5DF2\u663E\u793A\u5B9E\u65F6\u5E27\u7387" : L"\u5C0F\u9EC4\u9E2D: \u5DF2\u9690\u85CF\u5B9E\u65F6\u5E27\u7387";
			outNeedResync = true;
			return true;

		case ID_LSFG_FG_TARGET_60:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 1;
			g_cfg.fgTargetPreset = 60;
			break;
		case ID_LSFG_FG_TARGET_120:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 1;
			g_cfg.fgTargetPreset = 120;
			break;
		case ID_LSFG_FG_TARGET_MON:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 1;
			g_cfg.fgTargetPreset = 0;
			break;
		case ID_LSFG_FG_MULT_2X:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 0;
			g_cfg.fgMultiplier = 2;
			break;
		case ID_LSFG_FG_MULT_3X:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 0;
			g_cfg.fgMultiplier = 3;
			break;
		case ID_LSFG_FG_MULT_4X:
			if (g_cfg.fgType == 0) g_cfg.fgType = 1;
			g_cfg.fgMode = 0;
			g_cfg.fgMultiplier = 4;
			break;
		case ID_LSFG_FG_OFF:
			g_cfg.fgType = 0;
			break;
		case ID_LSFG_FG_ALGO_LSFG4:
			g_cfg.fgType = 1;
			break;
		case ID_LSFG_FG_ALGO_LSFG3:
			g_cfg.fgType = 2;
			break;
		case ID_LSFG_FG_PERF:
			g_cfg.fgPerformance = !g_cfg.fgPerformance;
			break;
		case ID_LSFG_FG_HDR:
			g_cfg.hdrSupport = !g_cfg.hdrSupport;
			break;

		case ID_LSFG_SR_OFF:     g_cfg.srType = 0; break;
		case ID_LSFG_SR_LS1:     g_cfg.srType = 1; break;
		case ID_LSFG_SR_FSR:     g_cfg.srType = 2; break;
		case ID_LSFG_SR_NIS:     g_cfg.srType = 3; break;
		case ID_LSFG_SR_SGSR:    g_cfg.srType = 4; break;
		case ID_LSFG_SR_CAS:     g_cfg.srType = 5; break;
		case ID_LSFG_SR_ANIME4K: g_cfg.srType = 6; break;
		default:
			return false;
		}

		SaveConfigLocked();
		outOsdMsg = L"\u5C0F\u9EC4\u9E2D: " + FormatBadgeLocked(true);
		outNeedResync = true;
		return true;
	}

	void UpdateCommandUI(CCmdUI* pCmdUI)
	{
		if (!pCmdUI) {
			return;
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		const UINT id = pCmdUI->m_nID;
		const bool bFgOn = (g_cfg.fgType != 0);
		const bool bAdaptive = (g_cfg.fgMode == 1);

		pCmdUI->Enable(TRUE);
		switch (id) {
		case ID_LSFG_TOGGLE_ENABLE:  pCmdUI->SetCheck(g_cfg.bEnabled); break;
		case ID_LSFG_TOGGLE_FSONLY:  pCmdUI->SetCheck(g_cfg.bFullscreenOnly); break;
		case ID_LSFG_TOGGLE_DRAWFPS: pCmdUI->SetCheck(g_cfg.drawFps); break;
		case ID_LSFG_FG_TARGET_60:   pCmdUI->SetRadio(bFgOn && bAdaptive && g_cfg.fgTargetPreset == 60); break;
		case ID_LSFG_FG_TARGET_120:  pCmdUI->SetRadio(bFgOn && bAdaptive && g_cfg.fgTargetPreset == 120); break;
		case ID_LSFG_FG_TARGET_MON:  pCmdUI->SetRadio(bFgOn && bAdaptive && g_cfg.fgTargetPreset == 0); break;
		case ID_LSFG_FG_MULT_2X:     pCmdUI->SetRadio(bFgOn && !bAdaptive && g_cfg.fgMultiplier == 2); break;
		case ID_LSFG_FG_MULT_3X:     pCmdUI->SetRadio(bFgOn && !bAdaptive && g_cfg.fgMultiplier == 3); break;
		case ID_LSFG_FG_MULT_4X:     pCmdUI->SetRadio(bFgOn && !bAdaptive && g_cfg.fgMultiplier == 4); break;
		case ID_LSFG_FG_OFF:         pCmdUI->SetRadio(!bFgOn); break;
		case ID_LSFG_FG_ALGO_LSFG4:  pCmdUI->SetRadio(g_cfg.fgType == 1); break;
		case ID_LSFG_FG_ALGO_LSFG3:  pCmdUI->SetRadio(g_cfg.fgType == 2); break;
		case ID_LSFG_FG_PERF:        pCmdUI->SetCheck(g_cfg.fgPerformance); break;
		case ID_LSFG_FG_HDR:         pCmdUI->SetCheck(g_cfg.hdrSupport); break;
		case ID_LSFG_SR_OFF:         pCmdUI->SetRadio(g_cfg.srType == 0); break;
		case ID_LSFG_SR_LS1:         pCmdUI->SetRadio(g_cfg.srType == 1); break;
		case ID_LSFG_SR_FSR:         pCmdUI->SetRadio(g_cfg.srType == 2); break;
		case ID_LSFG_SR_NIS:         pCmdUI->SetRadio(g_cfg.srType == 3); break;
		case ID_LSFG_SR_SGSR:        pCmdUI->SetRadio(g_cfg.srType == 4); break;
		case ID_LSFG_SR_CAS:         pCmdUI->SetRadio(g_cfg.srType == 5); break;
		case ID_LSFG_SR_ANIME4K:     pCmdUI->SetRadio(g_cfg.srType == 6); break;
		default: break;
		}
	}

	void SuspendTemporary()
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_lastSourceFps = 0.0;
		g_hasSourceFps.store(false);
		g_fgBypassedByFps.store(false);
		DeactivateLocked();
	}

	void SyncPlaybackState(HWND hMainWnd, HWND hVideoViewWnd, const RECT* pVideoScreenRect, bool bPlayingVideo, bool bFullScreen, double sourceFps, bool bForceRestart)
	{
		std::lock_guard<std::mutex> lock(g_mutex);

		if (!bPlayingVideo || !g_cfg.bEnabled) {
			g_lastSourceFps = 0.0;
			g_hasSourceFps.store(false);
			g_fgBypassedByFps.store(false);
		} else {
			g_lastSourceFps = (sourceFps > 0.1) ? sourceFps : 0.0;
			g_hasSourceFps.store(g_lastSourceFps > 0.1);
		}

		bool bFgBypassed = false;
		if (g_cfg.bEnabled && bPlayingVideo && g_cfg.fgType != 0 && g_cfg.fgMode == 1 && g_lastSourceFps > 0.1) {
			const float targetFps = (g_cfg.fgTargetPreset > 0)
				? static_cast<float>(g_cfg.fgTargetPreset)
				: GetMonitorRefreshRateLocked(hMainWnd);
			if (g_lastSourceFps >= static_cast<double>(targetFps) * 0.96) {
				bFgBypassed = true;
			}
		}
		g_fgBypassedByFps.store(bFgBypassed);

		const int effectiveFgType = bFgBypassed ? 0 : g_cfg.fgType;

		const bool bWantActive =
			g_cfg.bEnabled
			&& (effectiveFgType != 0 || g_cfg.srType != 0)
			&& (!g_cfg.bFullscreenOnly || bFullScreen)
			&& bPlayingVideo
			&& !g_modalSuspended.load()
			&& ::IsWindow(hMainWnd)
			&& ::IsWindowVisible(hMainWnd)
			&& !::IsIconic(hMainWnd)
			&& (::GetForegroundWindow() == hMainWnd);

		if (!bWantActive) {
			DeactivateLocked();
			return;
		}

		CStringW reason;
		if (!EnsureDllLoadedLocked(reason)) {
			g_cfg.bEnabled = false;
			DeactivateLocked();
			SaveConfigLocked();
			return;
		}

		ActiveGeometry geom;
		geom.hWnd = hMainWnd;
		geom.bFullScreen = bFullScreen;
		geom.effectiveFgType = effectiveFgType;
		geom.hMon = ::MonitorFromWindow(hMainWnd, MONITOR_DEFAULTTONEAREST);

		if (bFullScreen) {
			// Fullscreen mode: capture full monitor frame 1:1 so seekbar, OSD, and black-bar subtitles stay visible
			geom.cropLeft = geom.cropTop = geom.cropRight = geom.cropBottom = 0;
		} else {
			RECT rcClient = {};
			::GetClientRect(hMainWnd, &rcClient);
			POINT ptTL = { rcClient.left, rcClient.top };
			POINT ptBR = { rcClient.right, rcClient.bottom };
			::ClientToScreen(hMainWnd, &ptTL);
			::ClientToScreen(hMainWnd, &ptBR);

			RECT rcTarget = {};
			bool hasTarget = false;
			if (pVideoScreenRect && pVideoScreenRect->right > pVideoScreenRect->left && pVideoScreenRect->bottom > pVideoScreenRect->top) {
				rcTarget = *pVideoScreenRect;
				hasTarget = true;
			} else if (::IsWindow(hVideoViewWnd)) {
				::GetWindowRect(hVideoViewWnd, &rcTarget);
				hasTarget = true;
			}

			if (hasTarget) {
				geom.cropLeft   = std::max(0L, rcTarget.left - ptTL.x);
				geom.cropTop    = std::max(0L, rcTarget.top - ptTL.y);
				geom.cropRight  = std::max(0L, ptBR.x - rcTarget.right);
				geom.cropBottom = std::max(0L, ptBR.y - rcTarget.bottom);

				const LONG remW = (ptBR.x - ptTL.x) - geom.cropLeft - geom.cropRight;
				const LONG remH = (ptBR.y - ptTL.y) - geom.cropTop - geom.cropBottom;
				if (remW < 64 || remH < 64) {
					DeactivateLocked();
					return;
				}
			}
		}

		ApplySettingsToDllLocked(geom);

		const bool bLive = (g_liveStatus.load() == 2 || g_liveStatus.load() == 3);
		if (bLive && (bForceRestart || !g_hasActiveGeom || !(geom == g_lastGeom))) {
			g_dll.pfnActivate(nullptr);
			g_hasActiveGeom = false;
		}

		if (g_liveStatus.load() != 2 && g_liveStatus.load() != 3) {
			g_lastError.store(0);
			if (g_dll.pfnActivate(hMainWnd)) {
				g_lastGeom = geom;
				g_hasActiveGeom = true;
			}
		}
	}
}
