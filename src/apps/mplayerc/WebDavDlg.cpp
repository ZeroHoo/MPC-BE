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

	constexpr LPCWSTR kDefaultTitlePlaylist = L"新建列表";
	constexpr LPCWSTR kDefaultTitleFolder   = L"本地目录";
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
					okMsg.Format(L"连接成功！\n目录地址: %s", url.GetString());
					::MessageBoxW(hDlg, okMsg, L"数据源连接测试", MB_OK | MB_ICONINFORMATION);
				} else {
					::MessageBoxW(hDlg, errMsg, L"数据源连接测试", MB_OK | MB_ICONERROR);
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
						if (::MessageBoxW(hDlg, L"指定路径当前无法访问，是否仍然保存？", L"文件夹导航", MB_YESNO | MB_ICONWARNING) != IDYES) {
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
					::MessageBoxW(hDlg, L"请输入 WebDAV 或 HTTP 目录地址。", L"数据源设置", MB_OK | MB_ICONWARNING);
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
					askMsg.Format(L"连接测试未通过：\n%s\n\n是否仍然保存该数据源？", errMsg.GetString());
					if (::MessageBoxW(hDlg, askMsg, L"数据源设置", MB_YESNO | MB_ICONWARNING) != IDYES) {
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
		b.Begin(300, 196, inoutCfg.bEditExisting ? L"编辑播放数据源 (专辑)" : L"新建播放数据源 (专辑)");

		b.AddLabel(10, 13, 46, 10, L"专辑名称:");
		b.AddEdit(IDC_SD_TITLE, 58, 10, 232, 14);

		b.AddRadioButton(IDC_SD_KIND_PLAYLIST, 12, 34, 270, 12, L"普通播放列表 (可拖入本地文件或网络链接)", WS_GROUP);

		b.AddRadioButton(IDC_SD_KIND_FOLDER, 12, 54, 270, 12, L"文件夹导航 (本地磁盘 / 局域网 SMB 共享)");
		b.AddLabel(26, 72, 26, 10, L"路径:");
		b.AddEdit(IDC_SD_FOLDER_PATH, 54, 69, 184, 14);
		b.AddButton(IDC_SD_FOLDER_BROWSE, 242, 68, 48, 15, L"浏览...");
		b.AddLabel(54, 86, 236, 10, L"留空显示此电脑全部磁盘；支持 \\\\192.168.1.1\\share");

		b.AddRadioButton(IDC_SD_KIND_WEBDAV, 12, 104, 270, 12, L"WebDAV / HTTP 目录 (Alist / OpenList / NAS)");
		b.AddLabel(26, 122, 26, 10, L"地址:");
		b.AddEdit(IDC_SD_WD_URL, 54, 119, 236, 14);
		b.AddLabel(54, 136, 236, 10, L"Alist/OpenList 自动识别 /dav；兼容 HTTP 公开目录");
		b.AddLabel(26, 153, 26, 10, L"账号:");
		b.AddEdit(IDC_SD_WD_USER, 54, 150, 96, 14);
		b.AddLabel(162, 153, 26, 10, L"密码:");
		b.AddEdit(IDC_SD_WD_PASS, 190, 150, 100, 14, ES_PASSWORD);

		b.AddButton(IDC_SD_WD_TEST, 10, 174, 62, 15, L"测试连接");
		b.AddButton(IDOK, 182, 174, 52, 15, L"确定", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 238, 174, 52, 15, L"取消");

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
		b.Begin(230, 108, L"WebDAV 身份验证");

		b.AddItem(0x0082, IDC_WD_URL, SS_LEFT | SS_PATHELLIPSIS, 10, 10, 210, 12, L"");

		b.AddLabel(10, 30, 48, 10, L"用户名:");
		b.AddEdit(IDC_WD_USER, 62, 27, 158, 14);

		b.AddLabel(10, 50, 48, 10, L"密码:");
		b.AddEdit(IDC_WD_PASS, 62, 47, 158, 14, ES_PASSWORD);

		b.AddCheckBox(IDC_WD_REMEMBER, 62, 66, 158, 12, L"记住密码");

		b.AddButton(IDOK, 112, 86, 52, 15, L"确定", BS_DEFPUSHBUTTON);
		b.AddButton(IDCANCEL, 168, 86, 52, 15, L"取消");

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

	LPCWSTR GetToolbarPlaylistTooltip()  { return L"播放列表 / 数据源（左键展开收起 | 右键近期播放与添加）"; }
	LPCWSTR GetMenuToggleSidebarText()   { return L"显示播放列表 / 数据源侧边栏"; }
	LPCWSTR GetMenuAddSourceText()       { return L"添加播放数据源 (WebDAV / HTTP / 本地)..."; }
	LPCWSTR GetMenuEditSourceText()      { return L"编辑当前数据源 (专辑) 设置..."; }
	LPCWSTR GetMenuRefreshDirText()      { return L"刷新当前目录"; }
	LPCWSTR GetMenuHistoryWindowText()   { return L"打开近期播放历史窗口..."; }
	LPCWSTR GetMenuEmptyHistoryText()    { return L"（暂无近期播放记录）"; }
}
