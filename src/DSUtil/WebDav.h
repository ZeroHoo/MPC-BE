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

#include <wininet.h>
#include <vector>

namespace WebDav {
	struct AccountConfig {
		CStringW id;       // e.g. L"WebDAV1" (matches tab mpcpl_fn without .mpcpl)
		CStringW title;    // e.g. L"Alist"
		CStringW rootUrl;  // normalized HTTP(S) root URL without trailing slash
		CStringW username; // e.g. L"admin"
		CStringW password; // decrypted in memory, DPAPI+Base64 on disk
	};

	struct ItemInfo {
		CStringW hrefUrl;      // Full HTTP(S) URL with UTF-8 percent-encoded path (NO trailing slash)
		CStringW displayName;  // Decoded filename/folder name
		bool     isDirectory = false;
		UINT64   size        = 0;
		ULARGE_INTEGER modifiedTime = {};
	};

	enum class AuthPromptResult {
		NotHandled,
		Retry,
		Cancel,
	};

	using AuthPromptCallback = AuthPromptResult(*)(
		LPCWSTR url,
		LPCWSTR host,
		INTERNET_PORT port,
		bool bHttps,
		CStringW& inoutUser,
		CStringW& outPass,
		bool& outRemember);

	// URL helpers
	bool HasWebDavScheme(LPCWSTR url);
	bool IsHttpOrWebDavUrl(LPCWSTR url);
	CStringW NormalizeUrl(LPCWSTR url);
	CStringW TrimTrailingSlash(CStringW url);
	CStringW GetParentUrl(LPCWSTR url);
	CStringW GetDisplayNameFromUrl(LPCWSTR url);

	// Credentials & auth hook
	void SetAuthPromptCallback(AuthPromptCallback cb);
	void SetSessionCredentials(LPCWSTR host, INTERNET_PORT port, bool bHttps, const CStringW& user, const CStringW& pass);
	bool GetCredentials(LPCWSTR host, INTERNET_PORT port, CStringW& outUser, CStringW& outPass);
	CStringW GetBasicAuthHeader(LPCWSTR host, INTERNET_PORT port);
	AuthPromptResult HandleUnauthorized(LPCWSTR url, LPCWSTR host, INTERNET_PORT port, bool bHttps);
	bool IsKnownWebDavUrl(LPCWSTR url);

	// Tab & profile persistence (stored under [WebDAV] section in AfxGetProfile())
	bool IsWebDavTab(const CStringW& mpcpl_fn);
	CStringW TabIdFromFilename(const CStringW& mpcpl_fn);
	bool LoadTabAccount(const CStringW& mpcpl_fn, AccountConfig& outCfg);
	void SaveTabAccount(const AccountConfig& cfg);
	bool LoadTabFolderRoot(const CStringW& mpcpl_fn, CStringW& outFolderPath);
	void SaveTabFolderRoot(const CStringW& mpcpl_fn, const CStringW& folderPath);
	void DeleteTabAccount(const CStringW& mpcpl_fn);
	CStringW GetTabRootOrDefault(const CStringW& mpcpl_fn);
	bool NavigateParentUrl(const CStringW& tabMpcplFn, CStringW& inoutUrl);

	// WebDAV protocol operations
	HRESULT PropFind(LPCWSTR rawUrl, int depth, std::vector<ItemInfo>& outItems, ItemInfo* pSelfItem = nullptr, bool bBypassCache = false);
	HRESULT TestAndNormalizeServerUrl(CStringW& inoutUrl, const CStringW& user, const CStringW& pass, CStringW& outErrMsg);
	bool IsDirectoryUrl(LPCWSTR url);
	bool ListDirectory(LPCWSTR folderUrl, std::vector<ItemInfo>& outDirs, std::vector<ItemInfo>& outFiles, bool bForceRefresh = false);
	void InvalidateDirCache(LPCWSTR folderUrl = nullptr);

	// Temporary download for non-streamable external subtitles (e.g., .sup, .idx/.sub)
	bool DownloadToTempFile(LPCWSTR url, LPCWSTR ext, CStringW& outTempPath);
	void CleanupTempFiles();
}
