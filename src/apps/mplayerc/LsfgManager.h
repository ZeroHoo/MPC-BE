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

#pragma once

namespace Lsfg {
	// Unused menu/command IDs (avoiding resource.h / .rc edits)
	constexpr UINT ID_SUBMENU_LSFG          = 1920;

	constexpr UINT ID_LSFG_CMD_FIRST        = 4750;
	constexpr UINT ID_LSFG_TOGGLE_ENABLE    = 4750;
	constexpr UINT ID_LSFG_TOGGLE_DRAWFPS   = 4751;
	constexpr UINT ID_LSFG_TOGGLE_FSONLY    = 4752;

	// Frame Generation submenu
	constexpr UINT ID_LSFG_FG_TARGET_60     = 4755;
	constexpr UINT ID_LSFG_FG_TARGET_120    = 4756;
	constexpr UINT ID_LSFG_FG_TARGET_MON    = 4757;
	constexpr UINT ID_LSFG_FG_MULT_2X       = 4758;
	constexpr UINT ID_LSFG_FG_MULT_3X       = 4759;
	constexpr UINT ID_LSFG_FG_MULT_4X       = 4760;
	constexpr UINT ID_LSFG_FG_OFF           = 4761;
	constexpr UINT ID_LSFG_FG_ALGO_LSFG4    = 4762;
	constexpr UINT ID_LSFG_FG_ALGO_LSFG3    = 4763;
	constexpr UINT ID_LSFG_FG_PERF          = 4764;
	constexpr UINT ID_LSFG_FG_HDR           = 4765;
	constexpr UINT ID_LSFG_FG_MORE_DLG      = 4766;

	// Upscaling (Super Resolution) submenu
	constexpr UINT ID_LSFG_SR_OFF           = 4770;
	constexpr UINT ID_LSFG_SR_LS1           = 4771;
	constexpr UINT ID_LSFG_SR_FSR           = 4772;
	constexpr UINT ID_LSFG_SR_ANIME4K       = 4773;
	constexpr UINT ID_LSFG_SR_NIS           = 4774;
	constexpr UINT ID_LSFG_SR_SGSR          = 4775;
	constexpr UINT ID_LSFG_SR_CAS           = 4776;
	constexpr UINT ID_LSFG_SR_MORE_DLG      = 4779;

	constexpr UINT ID_LSFG_CMD_LAST         = 4795;

	void LoadConfig();
	void Shutdown();

	CStringW GetDllPath();
	bool IsEnabled();
	bool IsLiveActive();
	bool HasKnownSourceFps();

	// Returns e.g. L"LSFG4 60fps" or L"LSFG4 x2 | Anime4K" (empty when disabled)
	CStringW GetActiveBadgeText();
	// Returns root menu caption e.g. L"LSFG [LSFG4 60fps]"
	CStringW GetMenuRootTitle();
	// Returns multi-line status description for toolbar GPU tooltip
	CStringW GetDetailedTooltipText();

	// Builds the popup menu tree:
	//   - Enable LSFG / Fullscreen only / Draw FPS
	//   - Frame Generation submenu
	//   - Upscaling submenu
	void BuildPopupMenu(CMenu& menu);

	// Handles ID_LSFG_CMD_FIRST..ID_LSFG_CMD_LAST; returns OSD message if non-empty
	bool HandleCommand(UINT nID, CWnd* pParent, CStringW& outOsdMsg, bool& outNeedResync);
	void UpdateCommandUI(CCmdUI* pCmdUI);

	// Playback / window lifecycle synchronization
	void SuspendTemporary();
	void SyncPlaybackState(HWND hMainWnd, HWND hVideoViewWnd, const RECT* pVideoScreenRect, bool bPlayingVideo, bool bFullScreen, double sourceFps = 0.0, bool bForceRestart = false);
}
