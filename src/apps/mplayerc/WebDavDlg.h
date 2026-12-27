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

#include "DSUtil/WebDav.h"

namespace WebDavUi {
	enum class SourceKind : int {
		BasicPlaylist = 0,
		LocalFolder   = 1,
		WebDavHttp    = 2,
	};

	struct SourceDialogConfig {
		bool                  bEditExisting = false;
		SourceKind            kind          = SourceKind::WebDavHttp;
		CStringW              title;
		CStringW              localFolderPath;
		WebDav::AccountConfig webdav;
	};

	bool ShowSourceDialog(CWnd* pParent, SourceDialogConfig& inoutCfg);
	bool ShowConfigDialog(CWnd* pParent, WebDav::AccountConfig& inoutCfg);

	WebDav::AuthPromptResult AuthPromptCallback(
		LPCWSTR url,
		LPCWSTR host,
		INTERNET_PORT port,
		bool bHttps,
		CStringW& inoutUser,
		CStringW& outPass,
		bool& outRemember);

	// Pure-ASCII-callable Chinese UI labels for PlayerToolBar & PlayerPlaylistBar
	LPCWSTR GetToolbarPlaylistTooltip();
	LPCWSTR GetMenuToggleSidebarText();
	LPCWSTR GetMenuAddSourceText();
	LPCWSTR GetMenuEditSourceText();
	LPCWSTR GetMenuRefreshDirText();
	LPCWSTR GetMenuHistoryWindowText();
	LPCWSTR GetMenuEmptyHistoryText();
}
