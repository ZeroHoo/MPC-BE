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
#include "WebDavDlg.h"
#include "controls/DarkTheme.h"

namespace {
	// Control IDs for dynamic dialogs (no .rc changes required)
	constexpr WORD IDC_WD_TITLE    = 4001;
	constexpr WORD IDC_WD_URL      = 4002;
	constexpr WORD IDC_WD_USER     = 4003;
	constexpr WORD IDC_WD_PASS     = 4004;
	constexpr WORD IDC_WD_TEST     = 4005;
	constexpr WORD IDC_WD_REMEMBER = 4006;

	// Lightweight helper to build DWORD-aligned in-memory Win32 DLGTEMPLATE buffers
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
		void Begin(short cx, short cy, LPCWSTR title, LPCWSTR fontName = L"Segoe UI", WORD fontSize = 9)
		{
			m_buf.clear();
			m_itemCount = 0;

			DLGTEMPLATE dt = {};
			dt.style = DS_SETFONT | DS_MODALFRAME | DS_FIXEDSYS | WS_POPUP | WS_CAPTION | WS_SYSMENU;
			dt.cdit = 0;
			dt.x = 0;
			dt.y = 0;
			dt.cx = cx;
			dt.cy = cy;
			AppendBytes(&dt, sizeof(dt));

			AppendWord(0);      // menu
			AppendWord(0);      // class
			AppendString(title);
			AppendWord(fontSize);
			AppendString(fontName);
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
			AppendWord(classAtom); // 0x0080=Button, 0x0081=Edit, 0x0082=Static
			AppendString(text);
			AppendWord(0); // extra data bytes
			++m_itemCount;
		}

		void AddLabel(short x, short y, short cx, short cy, LPCWSTR text, DWORD extraStyle = 0)
		{
			AddItem(0x0082, static_cast<WORD>(0xFFFF), SS_LEFT | extraStyle, x, y, cx, cy, text);
		}

		void AddEdit(WORD id, short x, short y, short cx, short cy, DWORD extraStyle = 0)
		{
			AddItem(0x0081, id, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle, x, y, cx, cy, L"");
		}

		void AddButton(WORD id, short x, short y, short cx, short cy, LPCWSTR text, DWORD extraStyle = 0)
		{
			AddItem(0x0080, id, WS_TABSTOP | BS_PUSHBUTTON | extraStyle, x, y, cx, cy, text);
		}

		void AddCheckBox(WORD id, short x, short y, short cx, short cy, LPCWSTR text)
		{
			AddItem(0x0080, id, WS_TABSTOP | BS_AUTOCHECKBOX, x, y, cx, cy, text);
		}

		const DLGTEMPLATE* Finalize()
		{
			auto* dt = reinterpret_cast<DLGTEMPLATE*>(m_buf.data());
			dt->cdit = m_itemCount;
			return dt;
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
		const int x = rcOwner.left + ((rcOwner.right - rcOwner.left) - w) / 2;
		const int y = rcOwner.top + ((rcOwner.bottom - rcOwner.top) - h) / 2;
		::SetWindowPos(hDlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	}

	CStringW GetDlgText(HWND hDlg, WORD id)
	{
		HWND hCtrl = ::GetDlgItem(hDlg, id);
		if (!hCtrl) {
			return {};
		}
		const int len = ::GetWindowTextLengthW(hCtrl);
		CStringW str;
		if (len > 0) {
			::GetWindowTextW(hCtrl, str.GetBuffer(len + 1), len + 1);
			str.ReleaseBuffer();
		}
		return str;
	}

	struct ConfigDlgState {
		WebDav::AccountConfig* cfg = nullptr;
	};

	INT_PTR CALLBACK ConfigDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg) {
		case WM_INITDIALOG: {
			auto* state = reinterpret_cast<ConfigDlgState*>(lParam);
			::SetWindowLongPtrW(hDlg, DWLP_USER, reinterpret_cast<LONG_PTR>(state));

			if (state && state->cfg) {
				::SetDlgItemTextW(hDlg, IDC_WD_TITLE, state->cfg->title);
				::SetDlgItemTextW(hDlg, IDC_WD_URL, state->cfg->rootUrl);
				::SetDlgItemTextW(hDlg, IDC_WD_USER, state->cfg->username);
				::SetDlgItemTextW(hDlg, IDC_WD_PASS, state->cfg->password);
			}

			DarkTheme::ThemeDialog(hDlg);
			CenterWindowOnParent(hDlg, ::GetParent(hDlg));
			::SetFocus(::GetDlgItem(hDlg, IDC_WD_URL));
			return FALSE;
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
			auto* state = reinterpret_cast<ConfigDlgState*>(::GetWindowLongPtrW(hDlg, DWLP_USER));
			const WORD id = LOWORD(wParam);
			if (id == IDC_WD_TEST) {
				CStringW url = GetDlgText(hDlg, IDC_WD_URL);
				const CStringW user = GetDlgText(hDlg, IDC_WD_USER);
				const CStringW pass = GetDlgText(hDlg, IDC_WD_PASS);
				CStringW errMsg;
				HRESULT hr = E_FAIL;
				{
					CWaitCursor wait;
					hr = WebDav::TestAndNormalizeServerUrl(url, user, pass, errMsg);
				}
				DarkTheme::CDarkMessageBoxHook darkMsg;
				if (SUCCEEDED(hr)) {
					::SetDlgItemTextW(hDlg, IDC_WD_URL, url);
					CStringW okMsg;
					okMsg.Format(L"Connected successfully!\nWebDAV root: %s", url.GetString());
					::MessageBoxW(hDlg, okMsg, L"WebDAV", MB_OK | MB_ICONINFORMATION);
				} else {
					::MessageBoxW(hDlg, errMsg, L"WebDAV", MB_OK | MB_ICONERROR);
				}
				return TRUE;
			}
			if (id == IDOK && state && state->cfg) {
				CStringW title = GetDlgText(hDlg, IDC_WD_TITLE);
				CStringW url = GetDlgText(hDlg, IDC_WD_URL);
				const CStringW user = GetDlgText(hDlg, IDC_WD_USER);
				const CStringW pass = GetDlgText(hDlg, IDC_WD_PASS);
				title.Trim();
				url.Trim();

				if (url.IsEmpty()) {
					DarkTheme::CDarkMessageBoxHook darkMsg;
					::MessageBoxW(hDlg, L"Please enter a WebDAV server URL.", L"WebDAV", MB_OK | MB_ICONWARNING);
					::SetFocus(::GetDlgItem(hDlg, IDC_WD_URL));
					return TRUE;
				}
				if (title.IsEmpty()) {
					title = L"WebDAV";
				}

				CStringW errMsg;
				HRESULT hr = E_FAIL;
				{
					CWaitCursor wait;
					hr = WebDav::TestAndNormalizeServerUrl(url, user, pass, errMsg);
				}
				if (FAILED(hr)) {
					DarkTheme::CDarkMessageBoxHook darkMsg;
					CStringW askMsg;
					askMsg.Format(L"%s\n\nSave configuration anyway?", errMsg.GetString());
					if (::MessageBoxW(hDlg, askMsg, L"WebDAV", MB_YESNO | MB_ICONWARNING) != IDYES) {
						return TRUE;
					}
					if (url.Find(L"://") < 0) {
						url = L"http://" + url;
					}
					url = WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(url));
				}

				state->cfg->title = title;
				state->cfg->rootUrl = url;
				state->cfg->username = user;
				state->cfg->password = pass;
				::EndDialog(hDlg, IDOK);
				return TRUE;
			}
			if (id == IDCANCEL) {
				::EndDialog(hDlg, IDCANCEL);
				return TRUE;
			}
			break;
		}
		}
		return FALSE;
	}

	struct AuthDlgState {
		CStringW serverLabel;
		CStringW user;
		CStringW pass;
		bool remember = true;
	};

	INT_PTR CALLBACK AuthDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg) {
		case WM_INITDIALOG: {
			auto* state = reinterpret_cast<AuthDlgState*>(lParam);
			::SetWindowLongPtrW(hDlg, DWLP_USER, reinterpret_cast<LONG_PTR>(state));

			if (state) {
				::SetDlgItemTextW(hDlg, IDC_WD_URL, state->serverLabel);
				::SetDlgItemTextW(hDlg, IDC_WD_USER, state->user);
				::CheckDlgButton(hDlg, IDC_WD_REMEMBER, state->remember ? BST_CHECKED : BST_UNCHECKED);
			}

			DarkTheme::ThemeDialog(hDlg);
			CenterWindowOnParent(hDlg, ::GetParent(hDlg));
			::SetFocus(::GetDlgItem(hDlg, state && !state->user.IsEmpty() ? IDC_WD_PASS : IDC_WD_USER));
			return FALSE;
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
			auto* state = reinterpret_cast<AuthDlgState*>(::GetWindowLongPtrW(hDlg, DWLP_USER));
			const WORD id = LOWORD(wParam);
			if (id == IDOK && state) {
				state->user = GetDlgText(hDlg, IDC_WD_USER);
				state->pass = GetDlgText(hDlg, IDC_WD_PASS);
				state->remember = (::IsDlgButtonChecked(hDlg, IDC_WD_REMEMBER) == BST_CHECKED);
				::EndDialog(hDlg, IDOK);
				return TRUE;
			}
			if (id == IDCANCEL) {
				::EndDialog(hDlg, IDCANCEL);
				return TRUE;
			}
			break;
		}
		}
		return FALSE;
	}
} // namespace

namespace WebDavUi {
	bool ShowConfigDialog(CWnd* pParent, WebDav::AccountConfig& inoutCfg)
	{
		if (inoutCfg.title.IsEmpty()) {
			inoutCfg.title = L"Alist";
		}
		if (inoutCfg.rootUrl.IsEmpty()) {
			inoutCfg.rootUrl = L"http://192.168.1.1:5244";
		}

		DlgTemplateBuilder b;
		b.Begin(280, 126, L"WebDAV");

		b.AddLabel(10, 14, 48, 10, L"Name:");
		b.AddEdit(IDC_WD_TITLE, 62, 11, 208, 14);

		b.AddLabel(10, 34, 48, 10, L"URL:");
		b.AddEdit(IDC_WD_URL, 62, 31, 208, 14);

		b.AddLabel(62, 47, 208, 10, L"Alist/OpenList: http://host:5244 (auto-detects /dav)");

		b.AddLabel(10, 64, 48, 10, L"Username:");
		b.AddEdit(IDC_WD_USER, 62, 61, 208, 14);

		b.AddLabel(10, 84, 48, 10, L"Password:");
		b.AddEdit(IDC_WD_PASS, 62, 81, 208, 14, ES_PASSWORD);

		b.AddButton(IDC_WD_TEST, 10, 104, 62, 15, L"Test");
		b.AddButton(IDOK, 162, 104, 52, 15, L"OK", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 218, 104, 52, 15, L"Cancel");

		ConfigDlgState state;
		state.cfg = &inoutCfg;

		const HWND hParent = pParent ? pParent->GetSafeHwnd() : (AfxGetMainWnd() ? AfxGetMainWnd()->GetSafeHwnd() : nullptr);
		const INT_PTR ret = ::DialogBoxIndirectParamW(
			AfxGetInstanceHandle(),
			b.Finalize(),
			hParent,
			ConfigDlgProc,
			reinterpret_cast<LPARAM>(&state));

		return ret == IDOK;
	}

	WebDav::AuthPromptResult AuthPromptCallback(
		LPCWSTR /*url*/,
		LPCWSTR host,
		INTERNET_PORT port,
		bool bHttps,
		CStringW& inoutUser,
		CStringW& outPass,
		bool& outRemember)
	{
		AuthDlgState state;
		state.serverLabel.Format(L"%s://%s:%u", bHttps ? L"https" : L"http", host ? host : L"", static_cast<unsigned>(port));
		state.user = inoutUser;
		state.remember = outRemember;

		DlgTemplateBuilder b;
		b.Begin(230, 108, L"WebDAV Authentication");

		b.AddItem(0x0082, IDC_WD_URL, SS_LEFT | SS_PATHELLIPSIS, 10, 10, 210, 12, L"");

		b.AddLabel(10, 30, 48, 10, L"Username:");
		b.AddEdit(IDC_WD_USER, 62, 27, 158, 14);

		b.AddLabel(10, 50, 48, 10, L"Password:");
		b.AddEdit(IDC_WD_PASS, 62, 47, 158, 14, ES_PASSWORD);

		b.AddCheckBox(IDC_WD_REMEMBER, 62, 66, 158, 12, L"Remember password");

		b.AddButton(IDOK, 112, 86, 52, 15, L"OK", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 168, 86, 52, 15, L"Cancel");

		HWND hParent = ::GetActiveWindow();
		if (!hParent && AfxGetMainWnd()) {
			hParent = AfxGetMainWnd()->GetSafeHwnd();
		}

		const INT_PTR ret = ::DialogBoxIndirectParamW(
			AfxGetInstanceHandle(),
			b.Finalize(),
			hParent,
			AuthDlgProc,
			reinterpret_cast<LPARAM>(&state));

		if (ret == IDOK) {
			inoutUser = state.user;
			outPass = state.pass;
			outRemember = state.remember;
			return WebDav::AuthPromptResult::Retry;
		}
		return WebDav::AuthPromptResult::Cancel;
	}
}
