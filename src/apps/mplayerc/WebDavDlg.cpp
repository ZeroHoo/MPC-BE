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
#include <shobjidl.h>
#include <shlwapi.h>

namespace {
	// Control IDs for dynamic dialogs (no .rc changes required)
	constexpr WORD IDC_WD_URL            = 4002;
	constexpr WORD IDC_WD_USER           = 4003;
	constexpr WORD IDC_WD_PASS           = 4004;
	constexpr WORD IDC_WD_REMEMBER       = 4006;

	constexpr WORD IDC_SD_TITLE          = 4101;
	constexpr WORD IDC_SD_KIND_PLAYLIST  = 4102;
	constexpr WORD IDC_SD_KIND_FOLDER    = 4103;
	constexpr WORD IDC_SD_KIND_WEBDAV    = 4104;
	constexpr WORD IDC_SD_FOLDER_PATH    = 4105;
	constexpr WORD IDC_SD_FOLDER_BROWSE  = 4106;
	constexpr WORD IDC_SD_WD_URL         = 4107;
	constexpr WORD IDC_SD_WD_USER        = 4108;
	constexpr WORD IDC_SD_WD_PASS        = 4109;
	constexpr WORD IDC_SD_WD_TEST        = 4110;

	constexpr LPCWSTR kDefaultTitlePlaylist = L"\u65B0\u5EFA\u5217\u8868";
	constexpr LPCWSTR kDefaultTitleFolder   = L"\u672C\u5730\u76EE\u5F55";
	constexpr LPCWSTR kDefaultTitleWebDav   = L"Alist";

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

		void AddRadioButton(WORD id, short x, short y, short cx, short cy, LPCWSTR text, DWORD extraStyle = 0)
		{
			AddItem(0x0080, id, WS_TABSTOP | BS_AUTORADIOBUTTON | extraStyle, x, y, cx, cy, text);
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

	CStringW GetLeafFolderName(CStringW path)
	{
		path.Trim();
		path.TrimRight(L"\\/");
		if (path.IsEmpty()) {
			return kDefaultTitleFolder;
		}
		const int slash = path.ReverseFind(L'\\');
		if (slash >= 0 && slash + 1 < path.GetLength()) {
			return path.Mid(slash + 1);
		}
		return path;
	}

	LPCWSTR DefaultTitleForKind(WebDavUi::SourceKind kind)
	{
		switch (kind) {
		case WebDavUi::SourceKind::BasicPlaylist: return kDefaultTitlePlaylist;
		case WebDavUi::SourceKind::LocalFolder:   return kDefaultTitleFolder;
		case WebDavUi::SourceKind::WebDavHttp:    return kDefaultTitleWebDav;
		}
		return kDefaultTitleWebDav;
	}

	bool IsAutoDefaultTitle(const CStringW& title)
	{
		return title.IsEmpty()
			|| title == kDefaultTitlePlaylist
			|| title == kDefaultTitleFolder
			|| title == kDefaultTitleWebDav;
	}

	void UpdateSourceControls(HWND hDlg, WebDavUi::SourceKind kind, bool bEditExisting)
	{
		::CheckDlgButton(hDlg, IDC_SD_KIND_PLAYLIST, kind == WebDavUi::SourceKind::BasicPlaylist ? BST_CHECKED : BST_UNCHECKED);
		::CheckDlgButton(hDlg, IDC_SD_KIND_FOLDER,   kind == WebDavUi::SourceKind::LocalFolder   ? BST_CHECKED : BST_UNCHECKED);
		::CheckDlgButton(hDlg, IDC_SD_KIND_WEBDAV,   kind == WebDavUi::SourceKind::WebDavHttp    ? BST_CHECKED : BST_UNCHECKED);

		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_KIND_PLAYLIST), !bEditExisting);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_KIND_FOLDER),   !bEditExisting);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_KIND_WEBDAV),   !bEditExisting);

		const BOOL bFolder = (kind == WebDavUi::SourceKind::LocalFolder) ? TRUE : FALSE;
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_FOLDER_PATH),   bFolder);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_FOLDER_BROWSE), bFolder);

		const BOOL bWebDav = (kind == WebDavUi::SourceKind::WebDavHttp) ? TRUE : FALSE;
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_WD_URL),  bWebDav);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_WD_USER), bWebDav);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_WD_PASS), bWebDav);
		::EnableWindow(::GetDlgItem(hDlg, IDC_SD_WD_TEST), bWebDav);
	}

	WebDavUi::SourceKind GetSelectedKind(HWND hDlg)
	{
		if (::IsDlgButtonChecked(hDlg, IDC_SD_KIND_PLAYLIST) == BST_CHECKED) {
			return WebDavUi::SourceKind::BasicPlaylist;
		}
		if (::IsDlgButtonChecked(hDlg, IDC_SD_KIND_FOLDER) == BST_CHECKED) {
			return WebDavUi::SourceKind::LocalFolder;
		}
		return WebDavUi::SourceKind::WebDavHttp;
	}

	struct SourceDlgState {
		WebDavUi::SourceDialogConfig* cfg = nullptr;
	};

	INT_PTR CALLBACK SourceDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		switch (msg) {
		case WM_INITDIALOG: {
			auto* state = reinterpret_cast<SourceDlgState*>(lParam);
			::SetWindowLongPtrW(hDlg, DWLP_USER, reinterpret_cast<LONG_PTR>(state));

			if (state && state->cfg) {
				const auto& c = *state->cfg;
				::SetDlgItemTextW(hDlg, IDC_SD_TITLE, c.title);
				::SetDlgItemTextW(hDlg, IDC_SD_FOLDER_PATH, c.localFolderPath);
				::SetDlgItemTextW(hDlg, IDC_SD_WD_URL, c.webdav.rootUrl);
				::SetDlgItemTextW(hDlg, IDC_SD_WD_USER, c.webdav.username);
				::SetDlgItemTextW(hDlg, IDC_SD_WD_PASS, c.webdav.password);

				UpdateSourceControls(hDlg, c.kind, c.bEditExisting);
			}

			DarkTheme::ThemeDialog(hDlg);
			CenterWindowOnParent(hDlg, ::GetParent(hDlg));

			if (state && state->cfg) {
				WORD focusId = IDC_SD_TITLE;
				if (state->cfg->kind == WebDavUi::SourceKind::WebDavHttp) {
					focusId = IDC_SD_WD_URL;
				} else if (state->cfg->kind == WebDavUi::SourceKind::LocalFolder) {
					focusId = IDC_SD_FOLDER_PATH;
				}
				::SetFocus(::GetDlgItem(hDlg, focusId));
			}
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
			auto* state = reinterpret_cast<SourceDlgState*>(::GetWindowLongPtrW(hDlg, DWLP_USER));
			const WORD id = LOWORD(wParam);
			const WORD code = HIWORD(wParam);

			if ((id == IDC_SD_KIND_PLAYLIST || id == IDC_SD_KIND_FOLDER || id == IDC_SD_KIND_WEBDAV) && code == BN_CLICKED && state && state->cfg) {
				const auto newKind = GetSelectedKind(hDlg);
				UpdateSourceControls(hDlg, newKind, state->cfg->bEditExisting);
				if (!state->cfg->bEditExisting) {
					CStringW curTitle = GetDlgText(hDlg, IDC_SD_TITLE);
					curTitle.Trim();
					if (IsAutoDefaultTitle(curTitle)) {
						::SetDlgItemTextW(hDlg, IDC_SD_TITLE, DefaultTitleForKind(newKind));
					}
				}
				return TRUE;
			}

			if (id == IDC_SD_FOLDER_BROWSE) {
				CComPtr<IFileOpenDialog> pDlg;
				if (SUCCEEDED(pDlg.CoCreateInstance(CLSID_FileOpenDialog))) {
					pDlg->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
					CStringW curPath = GetDlgText(hDlg, IDC_SD_FOLDER_PATH);
					curPath.Trim();
					if (!curPath.IsEmpty()) {
						CComPtr<IShellItem> psiFolder;
						if (SUCCEEDED(::SHCreateItemFromParsingName(curPath, nullptr, IID_PPV_ARGS(&psiFolder)))) {
							pDlg->SetFolder(psiFolder);
						}
					}
					if (SUCCEEDED(pDlg->Show(hDlg))) {
						CComPtr<IShellItem> psiResult;
						if (SUCCEEDED(pDlg->GetResult(&psiResult))) {
							LPWSTR pszPath = nullptr;
							if (SUCCEEDED(psiResult->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
								::SetDlgItemTextW(hDlg, IDC_SD_FOLDER_PATH, pszPath);
								CStringW curTitle = GetDlgText(hDlg, IDC_SD_TITLE);
								curTitle.Trim();
								if (IsAutoDefaultTitle(curTitle)) {
									::SetDlgItemTextW(hDlg, IDC_SD_TITLE, GetLeafFolderName(pszPath));
								}
								::CoTaskMemFree(pszPath);
							}
						}
					}
				}
				return TRUE;
			}

			if (id == IDC_SD_WD_TEST) {
				CStringW url = GetDlgText(hDlg, IDC_SD_WD_URL);
				const CStringW user = GetDlgText(hDlg, IDC_SD_WD_USER);
				const CStringW pass = GetDlgText(hDlg, IDC_SD_WD_PASS);
				CStringW errMsg;
				HRESULT hr = E_FAIL;
				{
					CWaitCursor wait;
					hr = WebDav::TestAndNormalizeServerUrl(url, user, pass, errMsg);
				}
				DarkTheme::CDarkMessageBoxHook darkMsg;
				if (SUCCEEDED(hr)) {
					::SetDlgItemTextW(hDlg, IDC_SD_WD_URL, url);
					CStringW okMsg;
					okMsg.Format(L"\u8FDE\u63A5\u6210\u529F\uFF01\n\u76EE\u5F55\u5730\u5740: %s", url.GetString());
					::MessageBoxW(hDlg, okMsg, L"\u6570\u636E\u6E90\u8FDE\u63A5\u6D4B\u8BD5", MB_OK | MB_ICONINFORMATION);
				} else {
					::MessageBoxW(hDlg, errMsg, L"\u6570\u636E\u6E90\u8FDE\u63A5\u6D4B\u8BD5", MB_OK | MB_ICONERROR);
				}
				return TRUE;
			}

			if (id == IDOK && state && state->cfg) {
				const auto kind = state->cfg->bEditExisting ? state->cfg->kind : GetSelectedKind(hDlg);
				CStringW title = GetDlgText(hDlg, IDC_SD_TITLE);
				title.Trim();

				if (kind == WebDavUi::SourceKind::BasicPlaylist) {
					if (title.IsEmpty()) {
						title = kDefaultTitlePlaylist;
					}
					state->cfg->kind = kind;
					state->cfg->title = title;
					::EndDialog(hDlg, IDOK);
					return TRUE;
				}

				if (kind == WebDavUi::SourceKind::LocalFolder) {
					CStringW folderPath = GetDlgText(hDlg, IDC_SD_FOLDER_PATH);
					folderPath.Trim();
					if (folderPath == L".\\") {
						folderPath.Empty();
					}
					if (!folderPath.IsEmpty() && !::PathFileExistsW(folderPath)) {
						DarkTheme::CDarkMessageBoxHook darkMsg;
						if (::MessageBoxW(hDlg, L"\u6307\u5B9A\u8DEF\u5F84\u5F53\u524D\u65E0\u6CD5\u8BBF\u95EE\uFF0C\u662F\u5426\u4ECD\u7136\u4FDD\u5B58\uFF1F", L"\u6587\u4EF6\u5939\u5BFC\u822A", MB_YESNO | MB_ICONWARNING) != IDYES) {
							::SetFocus(::GetDlgItem(hDlg, IDC_SD_FOLDER_PATH));
							return TRUE;
						}
					}
					if (title.IsEmpty()) {
						title = folderPath.IsEmpty() ? CStringW(kDefaultTitleFolder) : GetLeafFolderName(folderPath);
					}
					state->cfg->kind = kind;
					state->cfg->title = title;
					state->cfg->localFolderPath = folderPath;
					::EndDialog(hDlg, IDOK);
					return TRUE;
				}

				// WebDAV / HTTP directory
				CStringW url = GetDlgText(hDlg, IDC_SD_WD_URL);
				const CStringW user = GetDlgText(hDlg, IDC_SD_WD_USER);
				const CStringW pass = GetDlgText(hDlg, IDC_SD_WD_PASS);
				url.Trim();

				if (url.IsEmpty()) {
					DarkTheme::CDarkMessageBoxHook darkMsg;
					::MessageBoxW(hDlg, L"\u8BF7\u8F93\u5165 WebDAV \u6216 HTTP \u76EE\u5F55\u5730\u5740\u3002", L"\u6570\u636E\u6E90\u8BBE\u7F6E", MB_OK | MB_ICONWARNING);
					::SetFocus(::GetDlgItem(hDlg, IDC_SD_WD_URL));
					return TRUE;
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
					askMsg.Format(L"\u8FDE\u63A5\u6D4B\u8BD5\u672A\u901A\u8FC7\uFF1A\n%s\n\n\u662F\u5426\u4ECD\u7136\u4FDD\u5B58\u8BE5\u6570\u636E\u6E90\uFF1F", errMsg.GetString());
					if (::MessageBoxW(hDlg, askMsg, L"\u6570\u636E\u6E90\u8BBE\u7F6E", MB_YESNO | MB_ICONWARNING) != IDYES) {
						return TRUE;
					}
					if (url.Find(L"://") < 0) {
						url = L"http://" + url;
					}
					url = WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(url));
				}

				if (title.IsEmpty()) {
					title = L"WebDAV";
				}
				state->cfg->kind = kind;
				state->cfg->title = title;
				state->cfg->webdav.title = title;
				state->cfg->webdav.rootUrl = url;
				state->cfg->webdav.username = user;
				state->cfg->webdav.password = pass;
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
	bool ShowSourceDialog(CWnd* pParent, SourceDialogConfig& inoutCfg)
	{
		if (inoutCfg.title.IsEmpty()) {
			inoutCfg.title = DefaultTitleForKind(inoutCfg.kind);
		}
		if (inoutCfg.webdav.rootUrl.IsEmpty()) {
			inoutCfg.webdav.rootUrl = L"http://192.168.1.1:5244";
		}

		DlgTemplateBuilder b;
		b.Begin(300, 196, inoutCfg.bEditExisting ? L"\u7F16\u8F91\u64AD\u653E\u6570\u636E\u6E90 (\u4E13\u8F91)" : L"\u65B0\u5EFA\u64AD\u653E\u6570\u636E\u6E90 (\u4E13\u8F91)");

		b.AddLabel(10, 13, 46, 10, L"\u4E13\u8F91\u540D\u79F0:");
		b.AddEdit(IDC_SD_TITLE, 58, 10, 232, 14);

		b.AddRadioButton(IDC_SD_KIND_PLAYLIST, 12, 34, 270, 12, L"\u666E\u901A\u64AD\u653E\u5217\u8868 (\u53EF\u62D6\u5165\u672C\u5730\u6587\u4EF6\u6216\u7F51\u7EDC\u94FE\u63A5)", WS_GROUP);

		b.AddRadioButton(IDC_SD_KIND_FOLDER, 12, 54, 270, 12, L"\u6587\u4EF6\u5939\u5BFC\u822A (\u672C\u5730\u78C1\u76D8 / \u5C40\u57DF\u7F51 SMB \u5171\u4EAB)");
		b.AddLabel(26, 72, 26, 10, L"\u8DEF\u5F84:");
		b.AddEdit(IDC_SD_FOLDER_PATH, 54, 69, 184, 14);
		b.AddButton(IDC_SD_FOLDER_BROWSE, 242, 68, 48, 15, L"\u6D4F\u89C8...");
		b.AddLabel(54, 86, 236, 10, L"\u7559\u7A7A\u663E\u793A\u6B64\u7535\u8111\u5168\u90E8\u78C1\u76D8\uFF1B\u652F\u6301 \\\\192.168.1.1\\share");

		b.AddRadioButton(IDC_SD_KIND_WEBDAV, 12, 104, 270, 12, L"WebDAV / HTTP \u76EE\u5F55 (Alist / OpenList / NAS)");
		b.AddLabel(26, 122, 26, 10, L"\u5730\u5740:");
		b.AddEdit(IDC_SD_WD_URL, 54, 119, 236, 14);
		b.AddLabel(54, 136, 236, 10, L"Alist/OpenList \u81EA\u52A8\u8BC6\u522B /dav\uFF1B\u517C\u5BB9 HTTP \u516C\u5F00\u76EE\u5F55");
		b.AddLabel(26, 153, 26, 10, L"\u8D26\u53F7:");
		b.AddEdit(IDC_SD_WD_USER, 54, 150, 96, 14);
		b.AddLabel(162, 153, 26, 10, L"\u5BC6\u7801:");
		b.AddEdit(IDC_SD_WD_PASS, 190, 150, 100, 14, ES_PASSWORD);

		b.AddButton(IDC_SD_WD_TEST, 10, 174, 62, 15, L"\u6D4B\u8BD5\u8FDE\u63A5");
		b.AddButton(IDOK, 182, 174, 52, 15, L"\u786E\u5B9A", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 238, 174, 52, 15, L"\u53D6\u6D88");

		SourceDlgState state;
		state.cfg = &inoutCfg;

		const HWND hParent = pParent ? pParent->GetSafeHwnd() : (AfxGetMainWnd() ? AfxGetMainWnd()->GetSafeHwnd() : nullptr);
		const INT_PTR ret = ::DialogBoxIndirectParamW(
			AfxGetInstanceHandle(),
			b.Finalize(),
			hParent,
			SourceDlgProc,
			reinterpret_cast<LPARAM>(&state));

		return ret == IDOK;
	}

	bool ShowConfigDialog(CWnd* pParent, WebDav::AccountConfig& inoutCfg)
	{
		SourceDialogConfig src;
		src.bEditExisting = true;
		src.kind = SourceKind::WebDavHttp;
		src.title = inoutCfg.title.IsEmpty() ? CStringW(kDefaultTitleWebDav) : inoutCfg.title;
		src.webdav = inoutCfg;
		if (!ShowSourceDialog(pParent, src)) {
			return false;
		}
		inoutCfg = src.webdav;
		inoutCfg.title = src.title;
		return true;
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
		b.Begin(230, 108, L"WebDAV \u8EAB\u4EFD\u9A8C\u8BC1");

		b.AddItem(0x0082, IDC_WD_URL, SS_LEFT | SS_PATHELLIPSIS, 10, 10, 210, 12, L"");

		b.AddLabel(10, 30, 48, 10, L"\u7528\u6237\u540D:");
		b.AddEdit(IDC_WD_USER, 62, 27, 158, 14);

		b.AddLabel(10, 50, 48, 10, L"\u5BC6\u7801:");
		b.AddEdit(IDC_WD_PASS, 62, 47, 158, 14, ES_PASSWORD);

		b.AddCheckBox(IDC_WD_REMEMBER, 62, 66, 158, 12, L"\u8BB0\u4F4F\u5BC6\u7801");

		b.AddButton(IDOK, 112, 86, 52, 15, L"\u786E\u5B9A", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 168, 86, 52, 15, L"\u53D6\u6D88");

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

	LPCWSTR GetToolbarPlaylistTooltip()  { return L"\u64AD\u653E\u5217\u8868 / \u6570\u636E\u6E90\uFF08\u5DE6\u952E\u5C55\u5F00\u6536\u8D77 | \u53F3\u952E\u8FD1\u671F\u64AD\u653E\u4E0E\u6DFB\u52A0\uFF09"; }
	LPCWSTR GetMenuToggleSidebarText()   { return L"\u663E\u793A\u64AD\u653E\u5217\u8868 / \u6570\u636E\u6E90\u4FA7\u8FB9\u680F"; }
	LPCWSTR GetMenuAddSourceText()       { return L"\u6DFB\u52A0\u64AD\u653E\u6570\u636E\u6E90 (WebDAV / HTTP / \u672C\u5730)..."; }
	LPCWSTR GetMenuEditSourceText()      { return L"\u7F16\u8F91\u5F53\u524D\u6570\u636E\u6E90 (\u4E13\u8F91) \u8BBE\u7F6E..."; }
	LPCWSTR GetMenuRefreshDirText()      { return L"\u5237\u65B0\u5F53\u524D\u76EE\u5F55"; }
	LPCWSTR GetMenuHistoryWindowText()   { return L"\u6253\u5F00\u8FD1\u671F\u64AD\u653E\u5386\u53F2\u7A97\u53E3..."; }
	LPCWSTR GetMenuEmptyHistoryText()    { return L"\uFF08\u6682\u65E0\u8FD1\u671F\u64AD\u653E\u8BB0\u5F55\uFF09"; }
}
