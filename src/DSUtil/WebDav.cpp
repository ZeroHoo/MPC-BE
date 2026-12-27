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
#include "WebDav.h"
#include "HTTPAsync.h"
#include "UrlParser.h"
#include "FileHandle.h"
#include "CryptoUtils.h"
#include "Profile.h"
#include "text.h"
#include "Log.h"

#include <wincrypt.h>
#include <xmllite.h>
#include <shlwapi.h>
#include <mutex>
#include <map>
#include <deque>
#include <chrono>

#pragma comment(lib, "xmllite.lib")
#pragma comment(lib, "Crypt32.lib")
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "WinInet.lib")

namespace {
	constexpr LPCWSTR kProfileSection = L"WebDAV";
	constexpr size_t  kMaxDirCacheEntries = 16;
	constexpr auto    kDirCacheTTL = std::chrono::seconds(60);
	constexpr DWORD   kMaxSubtitleDownloadSize = 64u * MEGABYTE;
	constexpr DWORD   kMaxHtmlDirSize = 4u * MEGABYTE;

	constexpr LPCSTR kPropFindBody =
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
		"<D:propfind xmlns:D=\"DAV:\">"
		"<D:prop>"
		"<D:resourcetype/>"
		"<D:getcontentlength/>"
		"<D:getlastmodified/>"
		"<D:displayname/>"
		"</D:prop>"
		"</D:propfind>";

	struct CredentialEntry {
		CStringW host;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		CStringW username;
		CStringW password;
	};

	struct DirCacheEntry {
		CStringW key;
		std::vector<WebDav::ItemInfo> items;
		std::chrono::steady_clock::time_point timestamp;
	};

	std::mutex g_credMutex;
	bool g_credsLoadedFromProfile = false;
	std::map<CStringW, CredentialEntry> g_profileCreds;
	std::map<CStringW, CredentialEntry> g_sessionCreds;
	std::vector<CStringW> g_knownHosts; // "host:port" lower-case
	WebDav::AuthPromptCallback g_authPromptCb = nullptr;
	thread_local bool g_suppressAuthPrompt = false;

	std::mutex g_cacheMutex;
	std::deque<DirCacheEntry> g_dirCache;

	std::mutex g_tempMutex;
	std::vector<CStringW> g_tempFiles;

	CStringW MakeHostPortKey(LPCWSTR host, INTERNET_PORT port)
	{
		CStringW key;
		key.Format(L"%s:%u", host ? host : L"", static_cast<unsigned>(port));
		key.MakeLower();
		return key;
	}

	CStringW CleanBase64(CStringW b64)
	{
		// BynaryToBase64W may include a trailing null inside CStringW length
		b64 = b64.GetString();
		b64.Trim(L"\r\n ");
		return b64;
	}

	CStringW EncryptPassword(const CStringW& plain)
	{
		if (plain.IsEmpty()) {
			return {};
		}

		const CStringA utf8 = WStrToUTF8(plain);
		DATA_BLOB inBlob = {};
		inBlob.cbData = static_cast<DWORD>(utf8.GetLength());
		inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(utf8.GetString()));

		DATA_BLOB outBlob = {};
		if (!::CryptProtectData(&inBlob, L"MPC-BE WebDAV", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
			return {};
		}

		CStringW encoded = CleanBase64(BynaryToBase64W(outBlob.pbData, outBlob.cbData));
		::LocalFree(outBlob.pbData);
		return encoded;
	}

	CStringW DecryptPassword(const CStringW& encoded)
	{
		if (encoded.IsEmpty()) {
			return {};
		}

		std::vector<BYTE> cipher;
		if (!Base64ToBynary(encoded, cipher) || cipher.empty()) {
			return {};
		}

		DATA_BLOB inBlob = {};
		inBlob.cbData = static_cast<DWORD>(cipher.size());
		inBlob.pbData = cipher.data();

		DATA_BLOB outBlob = {};
		if (!::CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
			return {};
		}

		CStringA utf8(reinterpret_cast<LPCSTR>(outBlob.pbData), static_cast<int>(outBlob.cbData));
		::LocalFree(outBlob.pbData);
		return UTF8ToWStr(utf8);
	}

	bool IsHexDigit(wchar_t ch)
	{
		return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
	}

	bool IsSafePathChar(unsigned char c)
	{
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			return true;
		}
		switch (c) {
		case '/': case '-': case '.': case '_': case '~':
		case '!': case '$': case '&': case '\'': case '(': case ')':
		case '*': case '+': case ',': case ';': case '=': case ':': case '@':
			return true;
		default:
			return false;
		}
	}

	CStringW PercentEncodePath(const CStringW& path)
	{
		CStringA out;
		int i = 0;
		const int len = path.GetLength();
		while (i < len) {
			const wchar_t wc = path[i];
			if (wc == L'%' && i + 2 < len && IsHexDigit(path[i + 1]) && IsHexDigit(path[i + 2])) {
				out.AppendChar('%');
				out.AppendChar(static_cast<char>(path[i + 1]));
				out.AppendChar(static_cast<char>(path[i + 2]));
				i += 3;
				continue;
			}

			int chLen = 1;
			if (wc >= 0xD800 && wc <= 0xDBFF && i + 1 < len && path[i + 1] >= 0xDC00 && path[i + 1] <= 0xDFFF) {
				chLen = 2;
			}

			if (chLen == 1 && wc < 0x80 && IsSafePathChar(static_cast<unsigned char>(wc))) {
				out.AppendChar(static_cast<char>(wc));
			} else {
				const CStringA utf8 = WStrToUTF8(CStringW(path.GetString() + i, chLen));
				for (int j = 0; j < utf8.GetLength(); ++j) {
					const unsigned char b = static_cast<unsigned char>(utf8[j]);
					if (IsSafePathChar(b) && b != '%') {
						out.AppendChar(static_cast<char>(b));
					} else {
						out.AppendFormat("%%%02X", b);
					}
				}
			}
			i += chLen;
		}
		return CStringW(out);
	}

	CStringW PercentEncodeQueryNonAscii(const CStringW& query)
	{
		CStringA out;
		int i = 0;
		const int len = query.GetLength();
		while (i < len) {
			const wchar_t wc = query[i];
			int chLen = 1;
			if (wc >= 0xD800 && wc <= 0xDBFF && i + 1 < len && query[i + 1] >= 0xDC00 && query[i + 1] <= 0xDFFF) {
				chLen = 2;
			}

			if (chLen == 1 && wc < 0x80 && wc != L' ') {
				out.AppendChar(static_cast<char>(wc));
			} else {
				const CStringA utf8 = WStrToUTF8(CStringW(query.GetString() + i, chLen));
				for (int j = 0; j < utf8.GetLength(); ++j) {
					const unsigned char b = static_cast<unsigned char>(utf8[j]);
					out.AppendFormat("%%%02X", b);
				}
			}
			i += chLen;
		}
		return CStringW(out);
	}

	bool SplitUrlParts(const CStringW& normalizedNoAuth, CStringW& outScheme, CStringW& outHost, INTERNET_PORT& outPort, bool& outHttps, CStringW& outAuthority, CStringW& outPath, CStringW& outExtra)
	{
		const int schemeEnd = normalizedNoAuth.Find(L"://");
		if (schemeEnd <= 0) {
			return false;
		}

		outScheme = normalizedNoAuth.Left(schemeEnd);
		outScheme.MakeLower();
		outHttps = (outScheme == L"https");
		if (!outHttps && outScheme != L"http") {
			return false;
		}

		const int authStart = schemeEnd + 3;
		int pathStart = -1;
		for (int k = authStart; k < normalizedNoAuth.GetLength(); ++k) {
			const wchar_t ch = normalizedNoAuth[k];
			if (ch == L'/' || ch == L'?' || ch == L'#') {
				pathStart = k;
				break;
			}
		}

		outAuthority = (pathStart >= 0) ? normalizedNoAuth.Mid(authStart, pathStart - authStart) : normalizedNoAuth.Mid(authStart);
		if (outAuthority.IsEmpty()) {
			return false;
		}

		if (pathStart >= 0) {
			int extraStart = -1;
			for (int k = pathStart; k < normalizedNoAuth.GetLength(); ++k) {
				if (normalizedNoAuth[k] == L'?' || normalizedNoAuth[k] == L'#') {
					extraStart = k;
					break;
				}
			}
			if (extraStart >= 0) {
				outPath = normalizedNoAuth.Mid(pathStart, extraStart - pathStart);
				outExtra = normalizedNoAuth.Mid(extraStart);
			} else {
				outPath = normalizedNoAuth.Mid(pathStart);
				outExtra.Empty();
			}
		} else {
			outPath = L"/";
			outExtra.Empty();
		}

		if (outPath.IsEmpty()) {
			outPath = L"/";
		}

		// Parse host[:port] supporting IPv6 bracket notation
		outPort = outHttps ? 443 : 80;
		if (outAuthority[0] == L'[') {
			const int closeBracket = outAuthority.Find(L']');
			if (closeBracket < 0) {
				return false;
			}
			outHost = outAuthority.Left(closeBracket + 1);
			if (closeBracket + 1 < outAuthority.GetLength() && outAuthority[closeBracket + 1] == L':') {
				const int p = _wtoi(outAuthority.Mid(closeBracket + 2));
				if (p > 0 && p <= 65535) {
					outPort = static_cast<INTERNET_PORT>(p);
				}
			}
		} else {
			const int colon = outAuthority.ReverseFind(L':');
			if (colon >= 0) {
				outHost = outAuthority.Left(colon);
				const int p = _wtoi(outAuthority.Mid(colon + 1));
				if (p > 0 && p <= 65535) {
					outPort = static_cast<INTERNET_PORT>(p);
				}
			} else {
				outHost = outAuthority;
			}
		}

		return !outHost.IsEmpty();
	}

	CStringW GetDecodedPathKey(const CStringW& url)
	{
		CStringW scheme, host, authority, path, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(url, scheme, host, port, bHttps, authority, path, extra)) {
			return {};
		}

		Unescape(path);
		path.TrimRight(L'/');
		if (path.IsEmpty()) {
			path = L"/";
		}
		return path;
	}

	void AddKnownHostLocked(const CStringW& key)
	{
		if (std::find(g_knownHosts.begin(), g_knownHosts.end(), key) == g_knownHosts.end()) {
			g_knownHosts.push_back(key);
		}
	}

	void EnsureProfileCredsLoadedLocked()
	{
		if (g_credsLoadedFromProfile) {
			return;
		}
		g_credsLoadedFromProfile = true;

		if (!AfxGetApp()) {
			return;
		}

		CProfile& profile = AfxGetProfile();
		std::vector<CStringW> valueNames;
		profile.EnumValueNames(kProfileSection, valueNames);

		for (const auto& name : valueNames) {
			if (EndsWithNoCase(name, L"_Url")) {
				CStringW url;
				if (profile.ReadString(kProfileSection, name, url) && !url.IsEmpty()) {
					const CStringW prefix = name.Left(name.GetLength() - 4);
					CStringW user, encPass;
					profile.ReadString(kProfileSection, prefix + L"_User", user);
					profile.ReadString(kProfileSection, prefix + L"_Pass", encPass);

					const CStringW norm = WebDav::NormalizeUrl(url);
					CStringW scheme, host, authority, path, extra;
					INTERNET_PORT port = 0;
					bool bHttps = false;
					if (SplitUrlParts(norm, scheme, host, port, bHttps, authority, path, extra)) {
						const CStringW key = MakeHostPortKey(host, port);
						AddKnownHostLocked(key);
						if (!user.IsEmpty()) {
							CredentialEntry entry;
							entry.host = host;
							entry.port = port;
							entry.bHttps = bHttps;
							entry.username = user;
							entry.password = DecryptPassword(encPass);
							g_profileCreds[key] = entry;
						}
					}
				}
			} else if (StartsWithNoCase(name, L"Auth_") && EndsWithNoCase(name, L"_User")) {
				const CStringW prefix = name.Left(name.GetLength() - 5);
				const CStringW hostPort = prefix.Mid(5); // after "Auth_"
				const int sep = hostPort.ReverseFind(L'_');
				if (sep > 0) {
					const CStringW host = hostPort.Left(sep);
					const int portNum = _wtoi(hostPort.Mid(sep + 1));
					if (portNum > 0 && portNum <= 65535) {
						CStringW user, encPass;
						profile.ReadString(kProfileSection, name, user);
						profile.ReadString(kProfileSection, prefix + L"_Pass", encPass);
						const CStringW key = MakeHostPortKey(host, static_cast<INTERNET_PORT>(portNum));
						AddKnownHostLocked(key);
						if (!user.IsEmpty()) {
							CredentialEntry entry;
							entry.host = host;
							entry.port = static_cast<INTERNET_PORT>(portNum);
							entry.username = user;
							entry.password = DecryptPassword(encPass);
							g_profileCreds[key] = entry;
						}
					}
				}
			}
		}
	}

	void ReloadProfileCreds()
	{
		std::lock_guard<std::mutex> lock(g_credMutex);
		g_profileCreds.clear();
		g_knownHosts.clear();
		g_credsLoadedFromProfile = false;
		EnsureProfileCredsLoadedLocked();
		for (const auto& kv : g_sessionCreds) {
			AddKnownHostLocked(kv.first);
		}
	}

	CStringW ResolveHrefUrl(const CStringW& baseOrigin, const CStringW& href)
	{
		CStringW h = href;
		h.Trim();
		if (h.IsEmpty()) {
			return {};
		}

		if (StartsWithNoCase(h, L"http://") || StartsWithNoCase(h, L"https://")) {
			return WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(h));
		}

		if (h[0] != L'/') {
			h = L"/" + h;
		}
		return WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(baseOrigin + h));
	}

	bool ParseHttpStatusIs200(const CStringW& statusText)
	{
		// e.g. "HTTP/1.1 200 OK"
		const int sp1 = statusText.Find(L' ');
		if (sp1 < 0) {
			return false;
		}
		int sp2 = sp1 + 1;
		while (sp2 < statusText.GetLength() && statusText[sp2] == L' ') {
			++sp2;
		}
		return _wtoi(statusText.Mid(sp2)) == 200;
	}

	bool ParsePropFindXml(const std::vector<BYTE>& xmlBytes, const CStringW& requestUrl, std::vector<WebDav::ItemInfo>& outItems, WebDav::ItemInfo* pSelfItem)
	{
		outItems.clear();
		if (pSelfItem) {
			*pSelfItem = {};
		}
		if (xmlBytes.empty()) {
			return false;
		}

		CStringW scheme, host, authority, reqPath, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(requestUrl, scheme, host, port, bHttps, authority, reqPath, extra)) {
			return false;
		}
		const CStringW baseOrigin = scheme + L"://" + authority;
		const CStringW reqPathKey = GetDecodedPathKey(requestUrl);

		CComPtr<IStream> pStream;
		pStream.Attach(::SHCreateMemStream(xmlBytes.data(), static_cast<UINT>(xmlBytes.size())));
		if (!pStream) {
			return false;
		}

		CComPtr<IXmlReader> pReader;
		if (FAILED(::CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(&pReader), nullptr))) {
			return false;
		}
		if (FAILED(pReader->SetInput(pStream))) {
			return false;
		}

		struct ActiveResponse {
			bool inResponse = false;
			bool hasResponseStatus = false;
			bool responseOk = true;
			bool inPropstat = false;
			bool propstatOk = true;
			bool inProp = false;
			bool inResourcetype = false;
			bool inHref = false;
			bool inStatus = false;
			bool inContentLength = false;
			bool inLastModified = false;
			bool inDisplayName = false;
			CStringW href;
			CStringW displayName;
			CStringW statusBuf;
			CStringW lenBuf;
			CStringW modBuf;
			bool isDir = false;
			// Per-propstat staged values (committed on </propstat> only when status is 200 OK)
			CStringW psDisplayName;
			CStringW psLenBuf;
			CStringW psModBuf;
			bool psIsDir = false;
		} cur;

		auto CommitPropstat = [&]() {
			if (cur.propstatOk) {
				if (cur.psIsDir) {
					cur.isDir = true;
				}
				if (!cur.psLenBuf.IsEmpty()) {
					cur.lenBuf = cur.psLenBuf;
				}
				if (!cur.psModBuf.IsEmpty()) {
					cur.modBuf = cur.psModBuf;
				}
				if (!cur.psDisplayName.IsEmpty()) {
					cur.displayName = cur.psDisplayName;
				}
			}
			cur.psIsDir = false;
			cur.psLenBuf.Empty();
			cur.psModBuf.Empty();
			cur.psDisplayName.Empty();
		};

		auto FlushResponse = [&]() {
			if (!cur.inResponse || !cur.responseOk || cur.href.IsEmpty()) {
				return;
			}

			const CStringW itemUrl = ResolveHrefUrl(baseOrigin, cur.href);
			if (itemUrl.IsEmpty()) {
				return;
			}

			WebDav::ItemInfo item;
			item.hrefUrl = itemUrl;
			item.isDirectory = cur.isDir || EndsWith(cur.href, L"/");
			item.size = cur.lenBuf.IsEmpty() ? 0 : static_cast<UINT64>(_wtoi64(cur.lenBuf));

			if (!cur.modBuf.IsEmpty()) {
				SYSTEMTIME st = {};
				if (::InternetTimeToSystemTimeW(cur.modBuf, &st, 0)) {
					FILETIME ft = {};
					if (::SystemTimeToFileTime(&st, &ft)) {
						item.modifiedTime.LowPart = ft.dwLowDateTime;
						item.modifiedTime.HighPart = ft.dwHighDateTime;
					}
				}
			}

			item.displayName = WebDav::GetDisplayNameFromUrl(itemUrl);
			if (item.displayName.IsEmpty() && !cur.displayName.IsEmpty()) {
				item.displayName = cur.displayName;
			}

			const CStringW itemPathKey = GetDecodedPathKey(itemUrl);
			if (itemPathKey.CompareNoCase(reqPathKey) == 0) {
				if (pSelfItem) {
					*pSelfItem = item;
				}
			} else {
				outItems.push_back(std::move(item));
			}
		};

		std::vector<CStringW> stack;
		XmlNodeType nodeType = XmlNodeType_None;
		while (S_OK == pReader->Read(&nodeType)) {
			if (nodeType == XmlNodeType_Element) {
				LPCWSTR localName = nullptr;
				pReader->GetLocalName(&localName, nullptr);
				CStringW name(localName ? localName : L"");
				name.MakeLower();
				const bool isEmpty = !!pReader->IsEmptyElement();

				if (name == L"response") {
					cur = {};
					cur.inResponse = true;
				} else if (cur.inResponse) {
					if (name == L"propstat") {
						cur.inPropstat = true;
						cur.propstatOk = true;
						cur.psIsDir = false;
						cur.psLenBuf.Empty();
						cur.psModBuf.Empty();
						cur.psDisplayName.Empty();
					} else if (name == L"prop" && cur.inPropstat) {
						cur.inProp = true;
					} else if (name == L"resourcetype" && cur.inProp) {
						cur.inResourcetype = true;
					} else if (name == L"collection" && cur.inResourcetype) {
						cur.psIsDir = true;
					} else if (name == L"href" && !cur.inPropstat) {
						cur.inHref = true;
						cur.href.Empty();
					} else if (name == L"status") {
						cur.inStatus = true;
						cur.statusBuf.Empty();
					} else if (name == L"getcontentlength" && cur.inProp) {
						cur.inContentLength = true;
						cur.psLenBuf.Empty();
					} else if (name == L"getlastmodified" && cur.inProp) {
						cur.inLastModified = true;
						cur.psModBuf.Empty();
					} else if (name == L"displayname" && cur.inProp) {
						cur.inDisplayName = true;
						cur.psDisplayName.Empty();
					}
				}

				if (isEmpty) {
					if (name == L"resourcetype") {
						cur.inResourcetype = false;
					} else if (name == L"prop") {
						cur.inProp = false;
					} else if (name == L"propstat") {
						CommitPropstat();
						cur.inPropstat = false;
					} else if (name == L"href") {
						cur.inHref = false;
					} else if (name == L"status") {
						cur.inStatus = false;
					} else if (name == L"getcontentlength") {
						cur.inContentLength = false;
					} else if (name == L"getlastmodified") {
						cur.inLastModified = false;
					} else if (name == L"displayname") {
						cur.inDisplayName = false;
					} else if (name == L"response") {
						FlushResponse();
						cur = {};
					}
				} else {
					stack.push_back(name);
				}
			} else if (nodeType == XmlNodeType_Text || nodeType == XmlNodeType_CDATA || nodeType == XmlNodeType_Whitespace) {
				if (cur.inHref || cur.inStatus || cur.inContentLength || cur.inLastModified || cur.inDisplayName) {
					LPCWSTR text = nullptr;
					pReader->GetValue(&text, nullptr);
					if (text) {
						if (cur.inHref) {
							cur.href += text;
						} else if (cur.inStatus) {
							cur.statusBuf += text;
						} else if (cur.inContentLength) {
							cur.psLenBuf += text;
						} else if (cur.inLastModified) {
							cur.psModBuf += text;
						} else if (cur.inDisplayName) {
							cur.psDisplayName += text;
						}
					}
				}
			} else if (nodeType == XmlNodeType_EndElement) {
				LPCWSTR localName = nullptr;
				pReader->GetLocalName(&localName, nullptr);
				CStringW name(localName ? localName : L"");
				name.MakeLower();

				if (name == L"status" && cur.inStatus) {
					cur.inStatus = false;
					cur.statusBuf.Trim();
					const bool ok = ParseHttpStatusIs200(cur.statusBuf);
					if (cur.inPropstat) {
						cur.propstatOk = ok;
					} else if (cur.inResponse) {
						cur.hasResponseStatus = true;
						cur.responseOk = ok;
					}
				} else if (name == L"href") {
					cur.inHref = false;
					cur.href.Trim();
				} else if (name == L"getcontentlength") {
					cur.inContentLength = false;
					cur.psLenBuf.Trim();
				} else if (name == L"getlastmodified") {
					cur.inLastModified = false;
					cur.psModBuf.Trim();
				} else if (name == L"displayname") {
					cur.inDisplayName = false;
					cur.psDisplayName.Trim();
				} else if (name == L"resourcetype") {
					cur.inResourcetype = false;
				} else if (name == L"prop") {
					cur.inProp = false;
				} else if (name == L"propstat") {
					CommitPropstat();
					cur.inPropstat = false;
				} else if (name == L"response") {
					FlushResponse();
					cur = {};
				}

				if (!stack.empty()) {
					stack.pop_back();
				}
			}
		}

		return true;
	}

	bool LookupDirCache(const CStringW& key, std::vector<WebDav::ItemInfo>& outItems)
	{
		std::lock_guard<std::mutex> lock(g_cacheMutex);
		const auto now = std::chrono::steady_clock::now();
		for (auto it = g_dirCache.begin(); it != g_dirCache.end(); ) {
			if (now - it->timestamp > kDirCacheTTL) {
				it = g_dirCache.erase(it);
				continue;
			}
			if (it->key.CompareNoCase(key) == 0) {
				outItems = it->items;
				return true;
			}
			++it;
		}
		return false;
	}

	void StoreDirCache(const CStringW& key, const std::vector<WebDav::ItemInfo>& items)
	{
		std::lock_guard<std::mutex> lock(g_cacheMutex);
		for (auto it = g_dirCache.begin(); it != g_dirCache.end(); ++it) {
			if (it->key.CompareNoCase(key) == 0) {
				g_dirCache.erase(it);
				break;
			}
		}
		while (g_dirCache.size() >= kMaxDirCacheEntries) {
			g_dirCache.pop_front();
		}
		DirCacheEntry entry;
		entry.key = key;
		entry.items = items;
		entry.timestamp = std::chrono::steady_clock::now();
		g_dirCache.push_back(std::move(entry));
	}

	CStringW ReplaceUrlExt(const CStringW& url, const CStringW& newExt)
	{
		CStringW scheme, host, authority, path, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(url, scheme, host, port, bHttps, authority, path, extra)) {
			return {};
		}
		const int dot = path.ReverseFind(L'.');
		const int slash = path.ReverseFind(L'/');
		if (dot <= slash) {
			return {};
		}
		return scheme + L"://" + authority + path.Left(dot) + newExt + extra;
	}

	CStringW DecodeHtmlEntities(CStringW s)
	{
		s.Replace(L"&amp;",  L"&");
		s.Replace(L"&#38;",  L"&");
		s.Replace(L"&quot;", L"\"");
		s.Replace(L"&#39;",  L"'");
		s.Replace(L"&apos;", L"'");
		return s;
	}

	CStringW BytesToWide(const std::vector<BYTE>& body)
	{
		if (body.empty()) {
			return {};
		}
		const char* p = reinterpret_cast<const char*>(body.data());
		const int len = static_cast<int>(body.size());
		int wlen = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, len, nullptr, 0);
		UINT cp = CP_UTF8;
		if (wlen <= 0) {
			cp = CP_ACP;
			wlen = ::MultiByteToWideChar(cp, 0, p, len, nullptr, 0);
		}
		if (wlen <= 0) {
			return {};
		}
		CStringW out;
		::MultiByteToWideChar(cp, 0, p, len, out.GetBuffer(wlen), wlen);
		out.ReleaseBuffer(wlen);
		return out;
	}

	bool ParseHtmlAutoIndex(const std::vector<BYTE>& body, const CStringW& baseReqUrl, std::vector<WebDav::ItemInfo>& outItems)
	{
		outItems.clear();
		const CStringW html = BytesToWide(body);
		if (html.IsEmpty()) {
			return false;
		}

		CStringW baseSlash = WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(baseReqUrl)) + L"/";
		CStringW scheme, host, authority, reqPath, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(baseSlash, scheme, host, port, bHttps, authority, reqPath, extra)) {
			return false;
		}
		const CStringW baseOrigin = scheme + L"://" + authority;

		CStringW htmlLower = html;
		htmlLower.MakeLower();

		std::vector<CStringW> seenKeys;
		int pos = 0;
		for (;;) {
			const int tagStart = htmlLower.Find(L"<a", pos);
			if (tagStart < 0) {
				break;
			}
			const int nextChPos = tagStart + 2;
			if (nextChPos >= htmlLower.GetLength()) {
				break;
			}
			const wchar_t nextCh = htmlLower[nextChPos];
			if (nextCh != L' ' && nextCh != L'\t' && nextCh != L'\r' && nextCh != L'\n') {
				pos = nextChPos;
				continue;
			}
			const int tagEnd = htmlLower.Find(L'>', nextChPos);
			if (tagEnd < 0) {
				break;
			}
			pos = tagEnd + 1;

			const CStringW attrsLower = htmlLower.Mid(nextChPos, tagEnd - nextChPos);
			const int hrefIdx = attrsLower.Find(L"href");
			if (hrefIdx < 0) {
				continue;
			}
			int valStart = nextChPos + hrefIdx + 4;
			while (valStart < tagEnd && (html[valStart] == L' ' || html[valStart] == L'\t' || html[valStart] == L'\r' || html[valStart] == L'\n')) {
				++valStart;
			}
			if (valStart >= tagEnd || html[valStart] != L'=') {
				continue;
			}
			++valStart;
			while (valStart < tagEnd && (html[valStart] == L' ' || html[valStart] == L'\t' || html[valStart] == L'\r' || html[valStart] == L'\n')) {
				++valStart;
			}
			if (valStart >= tagEnd) {
				continue;
			}

			CStringW href;
			const wchar_t quote = html[valStart];
			if (quote == L'"' || quote == L'\'') {
				const int qEnd = html.Find(quote, valStart + 1);
				if (qEnd < 0 || qEnd > tagEnd) {
					continue;
				}
				href = html.Mid(valStart + 1, qEnd - valStart - 1);
			} else {
				int valEnd = valStart;
				while (valEnd < tagEnd && html[valEnd] != L' ' && html[valEnd] != L'\t' && html[valEnd] != L'\r' && html[valEnd] != L'\n') {
					++valEnd;
				}
				href = html.Mid(valStart, valEnd - valStart);
			}

			href = DecodeHtmlEntities(href);
			href.Trim();
			if (href.IsEmpty()) {
				continue;
			}
			if (href[0] == L'#' || href[0] == L'?') {
				continue;
			}
			if (StartsWithNoCase(href, L"javascript:") || StartsWithNoCase(href, L"mailto:")) {
				continue;
			}
			if (href == L"." || href == L"./" || href == L".." || href == L"../" || href == L"/") {
				continue;
			}

			const int fragPos = href.FindOneOf(L"?#");
			if (fragPos >= 0) {
				href.Truncate(fragPos);
			}
			if (href.IsEmpty()) {
				continue;
			}

			const bool isDir = EndsWith(href, L"/");
			CStringW resolved;
			if (StartsWithNoCase(href, L"http://") || StartsWithNoCase(href, L"https://")) {
				resolved = WebDav::NormalizeUrl(href);
			} else if (href[0] == L'/') {
				resolved = ResolveHrefUrl(baseOrigin, href);
			} else {
				resolved = WebDav::NormalizeUrl(baseSlash + href);
			}

			resolved = WebDav::TrimTrailingSlash(resolved);
			if (resolved.GetLength() <= baseSlash.GetLength()) {
				continue;
			}
			if (!StartsWithNoCase(resolved, baseSlash)) {
				continue;
			}

			const CStringW relPart = resolved.Mid(baseSlash.GetLength());
			if (relPart.IsEmpty() || relPart == L"." || relPart == L".." || relPart.Find(L'/') >= 0) {
				continue;
			}

			CStringW key = resolved;
			key.MakeLower();
			if (std::find(seenKeys.begin(), seenKeys.end(), key) != seenKeys.end()) {
				continue;
			}
			seenKeys.push_back(std::move(key));

			WebDav::ItemInfo item;
			item.isDirectory = isDir;
			item.hrefUrl = resolved;
			item.displayName = WebDav::GetDisplayNameFromUrl(resolved);
			if (!item.displayName.IsEmpty()) {
				outItems.push_back(std::move(item));
			}
		}

		return !outItems.empty()
			|| htmlLower.Find(L"index of") >= 0
			|| (htmlLower.Find(L"<hr>") >= 0 && htmlLower.Find(L"../") >= 0);
	}

	HRESULT FetchHtmlDirectory(LPCWSTR rawUrl, std::vector<WebDav::ItemInfo>& outItems, bool bBypassCache)
	{
		outItems.clear();
		if (!rawUrl || !*rawUrl) {
			return E_INVALIDARG;
		}

		const CStringW normNoSlash = WebDav::TrimTrailingSlash(WebDav::NormalizeUrl(rawUrl));
		if (!bBypassCache && LookupDirCache(normNoSlash, outItems)) {
			return S_OK;
		}

		const CStringW reqUrl = normNoSlash + L"/";
		CHTTPAsync http;
		HRESULT hr = http.Connect(reqUrl, http::connectTimeout);
		if (FAILED(hr)) {
			const DWORD status = http.GetStatusCode();
			return (status == HTTP_STATUS_DENIED) ? E_ACCESSDENIED : hr;
		}
		const DWORD status = http.GetStatusCode();
		if (status != HTTP_STATUS_OK) {
			return (status == HTTP_STATUS_DENIED) ? E_ACCESSDENIED : E_FAIL;
		}

		const CStringA& ct = http.GetContentType();
		if (!ct.IsEmpty() && ct.Find("text/html") < 0 && ct.Find("application/xhtml") < 0) {
			return E_FAIL;
		}

		std::vector<BYTE> body;
		std::vector<BYTE> chunk(32 * KILOBYTE);
		for (;;) {
			DWORD read = 0;
			hr = http.Read(chunk.data(), static_cast<DWORD>(chunk.size()), read, http::readTimeout);
			if (FAILED(hr)) {
				break;
			}
			if (read) {
				if (body.size() + read > kMaxHtmlDirSize) {
					return E_FAIL;
				}
				body.insert(body.end(), chunk.begin(), chunk.begin() + read);
			}
			if (hr == S_FALSE || read == 0) {
				break;
			}
		}

		if (http.IsCompressed()) {
			http.GetUncompressed(body);
		}

		if (!ParseHtmlAutoIndex(body, reqUrl, outItems)) {
			return E_FAIL;
		}

		StoreDirCache(normNoSlash, outItems);
		return S_OK;
	}
} // namespace

namespace WebDav {
	bool HasWebDavScheme(LPCWSTR url)
	{
		if (!url || !*url) {
			return false;
		}
		return StartsWithNoCase(url, L"webdav://")
			|| StartsWithNoCase(url, L"webdavs://")
			|| StartsWithNoCase(url, L"dav://")
			|| StartsWithNoCase(url, L"davs://");
	}

	bool IsHttpOrWebDavUrl(LPCWSTR url)
	{
		if (!url || !*url) {
			return false;
		}
		return HasWebDavScheme(url)
			|| StartsWithNoCase(url, L"http://")
			|| StartsWithNoCase(url, L"https://");
	}

	CStringW TrimTrailingSlash(CStringW url)
	{
		url.Trim();
		const int schemeEnd = url.Find(L"://");
		if (schemeEnd < 0) {
			url.TrimRight(L'/');
			return url;
		}
		const int pathStart = url.Find(L'/', schemeEnd + 3);
		if (pathStart < 0) {
			return url;
		}
		while (url.GetLength() > pathStart && url[url.GetLength() - 1] == L'/') {
			url.Truncate(url.GetLength() - 1);
		}
		return url;
	}

	CStringW NormalizeUrl(LPCWSTR rawUrl)
	{
		if (!rawUrl || !*rawUrl) {
			return {};
		}

		CStringW url(rawUrl);
		url.Trim();

		bool bFromDav = false;
		if (StartsWithNoCase(url, L"webdavs://")) {
			url = L"https://" + url.Mid(10);
			bFromDav = true;
		} else if (StartsWithNoCase(url, L"davs://")) {
			url = L"https://" + url.Mid(7);
			bFromDav = true;
		} else if (StartsWithNoCase(url, L"webdav://")) {
			url = L"http://" + url.Mid(9);
			bFromDav = true;
		} else if (StartsWithNoCase(url, L"dav://")) {
			url = L"http://" + url.Mid(6);
			bFromDav = true;
		} else if (!StartsWithNoCase(url, L"http://") && !StartsWithNoCase(url, L"https://")) {
			return url;
		}

		const int schemeEnd = url.Find(L"://");
		const int authStart = schemeEnd + 3;
		int pathStart = -1;
		for (int k = authStart; k < url.GetLength(); ++k) {
			const wchar_t ch = url[k];
			if (ch == L'/' || ch == L'?' || ch == L'#') {
				pathStart = k;
				break;
			}
		}

		CStringW authority = (pathStart >= 0) ? url.Mid(authStart, pathStart - authStart) : url.Mid(authStart);
		CStringW rest = (pathStart >= 0) ? url.Mid(pathStart) : CStringW();

		CStringW user, pass;
		const int atPos = authority.ReverseFind(L'@');
		if (atPos >= 0) {
			const CStringW userInfo = authority.Left(atPos);
			authority = authority.Mid(atPos + 1);
			const int colon = userInfo.Find(L':');
			if (colon >= 0) {
				user = userInfo.Left(colon);
				pass = userInfo.Mid(colon + 1);
			} else {
				user = userInfo;
			}
			Unescape(user);
			Unescape(pass);
		}

		CStringW rebuilt = url.Left(authStart) + authority;
		if (!rest.IsEmpty()) {
			int extraStart = -1;
			for (int k = 0; k < rest.GetLength(); ++k) {
				if (rest[k] == L'?' || rest[k] == L'#') {
					extraStart = k;
					break;
				}
			}
			if (extraStart >= 0) {
				rebuilt += PercentEncodePath(rest.Left(extraStart));
				rebuilt += PercentEncodeQueryNonAscii(rest.Mid(extraStart));
			} else {
				rebuilt += PercentEncodePath(rest);
			}
		}

		if (atPos >= 0 || bFromDav) {
			CStringW scheme, host, auth, path, extra;
			INTERNET_PORT port = 0;
			bool bHttps = false;
			if (SplitUrlParts(rebuilt, scheme, host, port, bHttps, auth, path, extra)) {
				if (atPos >= 0) {
					SetSessionCredentials(host, port, bHttps, user, pass);
				} else if (bFromDav) {
					std::lock_guard<std::mutex> lock(g_credMutex);
					AddKnownHostLocked(MakeHostPortKey(host, port));
				}
			}
		}

		return rebuilt;
	}

	CStringW GetParentUrl(LPCWSTR url)
	{
		CStringW norm = TrimTrailingSlash(NormalizeUrl(url));
		const int schemeEnd = norm.Find(L"://");
		if (schemeEnd < 0) {
			return norm;
		}
		const int authEnd = norm.Find(L'/', schemeEnd + 3);
		if (authEnd < 0) {
			return norm;
		}
		const int lastSlash = norm.ReverseFind(L'/');
		if (lastSlash <= authEnd) {
			return norm.Left(authEnd);
		}
		return norm.Left(lastSlash);
	}

	CStringW GetDisplayNameFromUrl(LPCWSTR url)
	{
		CStringW norm = TrimTrailingSlash(url);
		const int q = norm.FindOneOf(L"?#");
		if (q >= 0) {
			norm.Truncate(q);
		}
		const int schemeEnd = norm.Find(L"://");
		const int authEnd = (schemeEnd >= 0) ? norm.Find(L'/', schemeEnd + 3) : -1;
		if (authEnd < 0) {
			return norm;
		}
		const int lastSlash = norm.ReverseFind(L'/');
		CStringW name = norm.Mid(lastSlash + 1);
		Unescape(name);
		return name;
	}

	void SetAuthPromptCallback(AuthPromptCallback cb)
	{
		std::lock_guard<std::mutex> lock(g_credMutex);
		g_authPromptCb = cb;
	}

	void SetSessionCredentials(LPCWSTR host, INTERNET_PORT port, bool bHttps, const CStringW& user, const CStringW& pass)
	{
		if (!host || !*host) {
			return;
		}
		const CStringW key = MakeHostPortKey(host, port);
		std::lock_guard<std::mutex> lock(g_credMutex);
		AddKnownHostLocked(key);
		CredentialEntry entry;
		entry.host = host;
		entry.port = port;
		entry.bHttps = bHttps;
		entry.username = user;
		entry.password = pass;
		g_sessionCreds[key] = entry;
	}

	bool GetCredentials(LPCWSTR host, INTERNET_PORT port, CStringW& outUser, CStringW& outPass)
	{
		if (!host || !*host) {
			return false;
		}
		const CStringW key = MakeHostPortKey(host, port);
		std::lock_guard<std::mutex> lock(g_credMutex);
		EnsureProfileCredsLoadedLocked();

		if (auto it = g_sessionCreds.find(key); it != g_sessionCreds.end()) {
			outUser = it->second.username;
			outPass = it->second.password;
			return !outUser.IsEmpty();
		}
		if (auto it = g_profileCreds.find(key); it != g_profileCreds.end()) {
			outUser = it->second.username;
			outPass = it->second.password;
			return !outUser.IsEmpty();
		}
		return false;
	}

	CStringW GetBasicAuthHeader(LPCWSTR host, INTERNET_PORT port)
	{
		CStringW user, pass;
		if (!GetCredentials(host, port, user, pass)) {
			return {};
		}

		const CStringA userPassUtf8 = WStrToUTF8(user + L":" + pass);
		const CStringW b64 = CleanBase64(BynaryToBase64W(
			reinterpret_cast<const BYTE*>(userPassUtf8.GetString()),
			static_cast<DWORD>(userPassUtf8.GetLength())));
		if (b64.IsEmpty()) {
			return {};
		}

		return L"Authorization: Basic " + b64 + L"\r\n";
	}

	AuthPromptResult HandleUnauthorized(LPCWSTR url, LPCWSTR host, INTERNET_PORT port, bool bHttps)
	{
		if (g_suppressAuthPrompt) {
			return AuthPromptResult::Cancel;
		}

		AuthPromptCallback cb = nullptr;
		CStringW user, pass;
		{
			std::lock_guard<std::mutex> lock(g_credMutex);
			cb = g_authPromptCb;
		}
		if (!cb) {
			return AuthPromptResult::NotHandled;
		}

		GetCredentials(host, port, user, pass);
		pass.Empty();
		bool bRemember = true;

		const AuthPromptResult res = cb(url, host, port, bHttps, user, pass, bRemember);
		if (res == AuthPromptResult::Retry) {
			SetSessionCredentials(host, port, bHttps, user, pass);
			if (bRemember && AfxGetApp()) {
				CStringW hostLower(host);
				hostLower.MakeLower();
				CStringW prefix;
				prefix.Format(L"Auth_%s_%u", hostLower.GetString(), static_cast<unsigned>(port));
				CProfile& profile = AfxGetProfile();
				profile.WriteString(kProfileSection, prefix + L"_User", user);
				profile.WriteString(kProfileSection, prefix + L"_Pass", EncryptPassword(pass));
				profile.Flush(true);
				ReloadProfileCreds();
			}
		}
		return res;
	}

	bool IsKnownWebDavUrl(LPCWSTR rawUrl)
	{
		if (!rawUrl || !*rawUrl) {
			return false;
		}
		if (HasWebDavScheme(rawUrl)) {
			return true;
		}
		if (!StartsWithNoCase(rawUrl, L"http://") && !StartsWithNoCase(rawUrl, L"https://")) {
			return false;
		}

		const CStringW norm = NormalizeUrl(rawUrl);
		CStringW scheme, host, authority, path, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(norm, scheme, host, port, bHttps, authority, path, extra)) {
			return false;
		}

		const CStringW key = MakeHostPortKey(host, port);
		std::lock_guard<std::mutex> lock(g_credMutex);
		EnsureProfileCredsLoadedLocked();
		return std::find(g_knownHosts.begin(), g_knownHosts.end(), key) != g_knownHosts.end();
	}

	bool IsWebDavTab(const CStringW& mpcpl_fn)
	{
		return StartsWithNoCase(mpcpl_fn, L"WebDAV");
	}

	CStringW TabIdFromFilename(const CStringW& mpcpl_fn)
	{
		return GetRemoveFileExt(mpcpl_fn);
	}

	bool LoadTabAccount(const CStringW& mpcpl_fn, AccountConfig& outCfg)
	{
		outCfg = {};
		if (!IsWebDavTab(mpcpl_fn) || !AfxGetApp()) {
			return false;
		}

		const CStringW id = TabIdFromFilename(mpcpl_fn);
		CProfile& profile = AfxGetProfile();

		CStringW url;
		if (!profile.ReadString(kProfileSection, id + L"_Url", url) || url.IsEmpty()) {
			return false;
		}

		CStringW title, user, encPass;
		profile.ReadString(kProfileSection, id + L"_Title", title);
		profile.ReadString(kProfileSection, id + L"_User", user);
		profile.ReadString(kProfileSection, id + L"_Pass", encPass);

		outCfg.id = id;
		outCfg.title = title.IsEmpty() ? id : title;
		outCfg.rootUrl = TrimTrailingSlash(NormalizeUrl(url));
		outCfg.username = user;
		outCfg.password = DecryptPassword(encPass);
		return true;
	}

	void SaveTabAccount(const AccountConfig& cfg)
	{
		if (cfg.id.IsEmpty() || !AfxGetApp()) {
			return;
		}

		const CStringW normUrl = TrimTrailingSlash(NormalizeUrl(cfg.rootUrl));
		CProfile& profile = AfxGetProfile();
		profile.WriteString(kProfileSection, cfg.id + L"_Title", cfg.title);
		profile.WriteString(kProfileSection, cfg.id + L"_Url", normUrl);
		profile.WriteString(kProfileSection, cfg.id + L"_User", cfg.username);
		profile.WriteString(kProfileSection, cfg.id + L"_Pass", EncryptPassword(cfg.password));
		profile.Flush(true);

		CStringW scheme, host, authority, path, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (SplitUrlParts(normUrl, scheme, host, port, bHttps, authority, path, extra)) {
			SetSessionCredentials(host, port, bHttps, cfg.username, cfg.password);
		}
		ReloadProfileCreds();
		InvalidateDirCache();
	}

	bool LoadTabFolderRoot(const CStringW& mpcpl_fn, CStringW& outFolderPath)
	{
		outFolderPath.Empty();
		if (mpcpl_fn.IsEmpty() || !AfxGetApp()) {
			return false;
		}
		const CStringW id = TabIdFromFilename(mpcpl_fn);
		CProfile& profile = AfxGetProfile();
		if (!profile.ReadString(kProfileSection, id + L"_FolderPath", outFolderPath)) {
			return false;
		}
		outFolderPath.Trim();
		if (outFolderPath == L".\\") {
			outFolderPath.Empty();
			return false;
		}
		return !outFolderPath.IsEmpty();
	}

	void SaveTabFolderRoot(const CStringW& mpcpl_fn, const CStringW& folderPath)
	{
		if (mpcpl_fn.IsEmpty() || !AfxGetApp()) {
			return;
		}
		const CStringW id = TabIdFromFilename(mpcpl_fn);
		CProfile& profile = AfxGetProfile();
		CStringW trimmed = folderPath;
		trimmed.Trim();
		if (trimmed.IsEmpty() || trimmed == L".\\") {
			profile.DeleteValue(kProfileSection, id + L"_FolderPath");
		} else {
			profile.WriteString(kProfileSection, id + L"_FolderPath", trimmed);
		}
		profile.Flush(true);
	}

	void DeleteTabAccount(const CStringW& mpcpl_fn)
	{
		if (!AfxGetApp()) {
			return;
		}

		const CStringW id = TabIdFromFilename(mpcpl_fn);
		CProfile& profile = AfxGetProfile();
		profile.DeleteValue(kProfileSection, id + L"_FolderPath");
		if (IsWebDavTab(mpcpl_fn)) {
			profile.DeleteValue(kProfileSection, id + L"_Title");
			profile.DeleteValue(kProfileSection, id + L"_Url");
			profile.DeleteValue(kProfileSection, id + L"_User");
			profile.DeleteValue(kProfileSection, id + L"_Pass");
			profile.Flush(true);

			ReloadProfileCreds();
			InvalidateDirCache();
		} else {
			profile.Flush(true);
		}
	}

	CStringW GetTabRootOrDefault(const CStringW& mpcpl_fn)
	{
		AccountConfig cfg;
		if (LoadTabAccount(mpcpl_fn, cfg) && !cfg.rootUrl.IsEmpty()) {
			return cfg.rootUrl;
		}
		CStringW folderPath;
		if (LoadTabFolderRoot(mpcpl_fn, folderPath) && !folderPath.IsEmpty()) {
			return folderPath;
		}
		return L".\\";
	}

	bool NavigateParentUrl(const CStringW& tabMpcplFn, CStringW& inoutUrl)
	{
		const CStringW curNorm = TrimTrailingSlash(NormalizeUrl(inoutUrl));
		AccountConfig cfg;
		CStringW rootLimit;
		if (LoadTabAccount(tabMpcplFn, cfg)) {
			rootLimit = TrimTrailingSlash(NormalizeUrl(cfg.rootUrl));
		}

		if (!rootLimit.IsEmpty() && curNorm.CompareNoCase(rootLimit) == 0) {
			inoutUrl = rootLimit;
			return false;
		}

		CStringW parent = GetParentUrl(curNorm);
		if (!rootLimit.IsEmpty() && parent.GetLength() < rootLimit.GetLength()) {
			parent = rootLimit;
		}
		inoutUrl = parent;
		return (parent.CompareNoCase(curNorm) != 0);
	}

	HRESULT PropFind(LPCWSTR rawUrl, int depth, std::vector<ItemInfo>& outItems, ItemInfo* pSelfItem, bool bBypassCache)
	{
		outItems.clear();
		if (pSelfItem) {
			*pSelfItem = {};
		}

		if (!rawUrl || !*rawUrl) {
			return E_INVALIDARG;
		}

		const CStringW normNoSlash = TrimTrailingSlash(NormalizeUrl(rawUrl));
		if (depth == 1 && !bBypassCache && !pSelfItem) {
			if (LookupDirCache(normNoSlash, outItems)) {
				return S_OK;
			}
		}

		CStringW reqUrl = normNoSlash;
		if (depth == 1) {
			reqUrl += L"/";
		}

		CStringW customHeader;
		customHeader.Format(L"Depth: %d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n", depth);

		CHTTPAsync http;
		std::vector<BYTE> response;
		const HRESULT hr = http.RequestEx(
			reqUrl,
			L"PROPFIND",
			customHeader,
			kPropFindBody,
			static_cast<DWORD>(strlen(kPropFindBody)),
			response,
			http::connectTimeout);

		if (FAILED(hr)) {
			const DWORD status = http.GetStatusCode();
			DLog(L"WebDav::PropFind() failed for '%s', hr=0x%08x, status=%u", reqUrl.GetString(), hr, status);
			return (status == HTTP_STATUS_DENIED) ? E_ACCESSDENIED : hr;
		}

		const DWORD status = http.GetStatusCode();
		if (status != 207) {
			DLog(L"WebDav::PropFind() unexpected status %u for '%s'", status, reqUrl.GetString());
			return (status == HTTP_STATUS_DENIED) ? E_ACCESSDENIED : E_FAIL;
		}

		if (!ParsePropFindXml(response, reqUrl, outItems, pSelfItem)) {
			return E_FAIL;
		}

		if (depth == 1) {
			StoreDirCache(normNoSlash, outItems);
		}
		return S_OK;
	}

	HRESULT TestAndNormalizeServerUrl(CStringW& inoutUrl, const CStringW& user, const CStringW& pass, CStringW& outErrMsg)
	{
		outErrMsg.Empty();
		CStringW url = inoutUrl;
		url.Trim();
		if (url.IsEmpty()) {
			outErrMsg = L"URL cannot be empty.";
			return E_INVALIDARG;
		}
		if (url.Find(L"://") < 0) {
			url = L"http://" + url;
		}
		url = TrimTrailingSlash(NormalizeUrl(url));

		CStringW scheme, host, authority, path, extra;
		INTERNET_PORT port = 0;
		bool bHttps = false;
		if (!SplitUrlParts(url, scheme, host, port, bHttps, authority, path, extra)) {
			outErrMsg = L"Invalid URL format.";
			return E_INVALIDARG;
		}

		// Temporarily apply test credentials and restore on failure
		const CStringW key = MakeHostPortKey(host, port);
		bool hadPrev = false;
		CredentialEntry prevEntry;
		{
			std::lock_guard<std::mutex> lock(g_credMutex);
			if (auto it = g_sessionCreds.find(key); it != g_sessionCreds.end()) {
				hadPrev = true;
				prevEntry = it->second;
			}
		}

		SetSessionCredentials(host, port, bHttps, user, pass);

		struct PromptSuppressGuard {
			bool prev;
			PromptSuppressGuard() : prev(g_suppressAuthPrompt) { g_suppressAuthPrompt = true; }
			~PromptSuppressGuard() { g_suppressAuthPrompt = prev; }
		} guard;

		std::vector<ItemInfo> items;
		ItemInfo self;
		HRESULT hr = PropFind(url, 0, items, &self, true);

		// Alist / OpenList auto-discovery: root path serves web UI, WebDAV is at /dav
		if ((FAILED(hr) || !self.isDirectory) && (path.IsEmpty() || path == L"/")) {
			const CStringW davUrl = url + L"/dav";
			ItemInfo davSelf;
			const HRESULT hrDav = PropFind(davUrl, 0, items, &davSelf, true);
			if (SUCCEEDED(hrDav) && davSelf.isDirectory) {
				url = davUrl;
				hr = S_OK;
				self = davSelf;
			}
		}

		if (SUCCEEDED(hr) && self.isDirectory) {
			inoutUrl = url;
			return S_OK;
		}

		if (hr != E_ACCESSDENIED) {
			std::vector<ItemInfo> htmlItems;
			if (SUCCEEDED(FetchHtmlDirectory(url, htmlItems, true))) {
				inoutUrl = url;
				return S_OK;
			}
		}

		// Restore previous session credentials if test failed
		{
			std::lock_guard<std::mutex> lock(g_credMutex);
			if (hadPrev) {
				g_sessionCreds[key] = prevEntry;
			} else {
				g_sessionCreds.erase(key);
			}
		}

		if (hr == E_ACCESSDENIED) {
			outErrMsg = L"Authentication failed (HTTP 401). Please check username and password.";
		} else if (SUCCEEDED(hr) && !self.isDirectory) {
			outErrMsg = L"The URL points to a file rather than a WebDAV directory.";
			return E_FAIL;
		} else {
			outErrMsg.Format(L"Failed to connect to WebDAV server (hr = 0x%08X).\nFor Alist/OpenList, try appending /dav to the URL.", hr);
		}
		return FAILED(hr) ? hr : E_FAIL;
	}

	bool IsDirectoryUrl(LPCWSTR rawUrl)
	{
		if (!rawUrl || !*rawUrl) {
			return false;
		}
		if (!IsKnownWebDavUrl(rawUrl)) {
			return false;
		}

		const CStringW norm = NormalizeUrl(rawUrl);
		const CStringW noSlash = TrimTrailingSlash(norm);

		// Fast path: check cached directory listing
		{
			std::vector<ItemInfo> dummy;
			if (LookupDirCache(noSlash, dummy)) {
				return true;
			}
		}

		// If URL ends with '/', probe via PROPFIND Depth: 0
		// Otherwise skip PROPFIND for URLs that clearly look like media files unless dav(s)://
		const CStringW ext = GetFileExt(noSlash).MakeLower();
		if (EndsWith(norm, L"/") || ext.IsEmpty() || HasWebDavScheme(rawUrl)) {
			std::vector<ItemInfo> items;
			ItemInfo self;
			if (SUCCEEDED(PropFind(noSlash, 0, items, &self, true))) {
				return self.isDirectory;
			}
		}
		return false;
	}

	bool ListDirectory(LPCWSTR folderUrl, std::vector<ItemInfo>& outDirs, std::vector<ItemInfo>& outFiles, bool bForceRefresh)
	{
		outDirs.clear();
		outFiles.clear();

		std::vector<ItemInfo> items;
		if (FAILED(PropFind(folderUrl, 1, items, nullptr, bForceRefresh))) {
			if (FAILED(FetchHtmlDirectory(folderUrl, items, bForceRefresh))) {
				return false;
			}
		}

		for (auto& item : items) {
			if (item.isDirectory) {
				outDirs.push_back(std::move(item));
			} else {
				outFiles.push_back(std::move(item));
			}
		}
		return true;
	}

	void InvalidateDirCache(LPCWSTR folderUrl)
	{
		std::lock_guard<std::mutex> lock(g_cacheMutex);
		if (!folderUrl || !*folderUrl) {
			g_dirCache.clear();
			return;
		}
		const CStringW key = TrimTrailingSlash(NormalizeUrl(folderUrl));
		for (auto it = g_dirCache.begin(); it != g_dirCache.end(); ++it) {
			if (it->key.CompareNoCase(key) == 0) {
				g_dirCache.erase(it);
				break;
			}
		}
	}

	static bool DownloadSingleFile(LPCWSTR url, const CStringW& dstPath)
	{
		CHTTPAsync http;
		if (FAILED(http.Connect(url, http::connectTimeout))) {
			return false;
		}

		const UINT64 contentLen = http.GetLenght();
		if (contentLen > kMaxSubtitleDownloadSize) {
			return false;
		}

		CFile temp;
		if (!temp.Open(dstPath, CFile::modeCreate | CFile::modeWrite | CFile::typeBinary | CFile::shareDenyWrite)) {
			return false;
		}

		std::vector<BYTE> buf(64 * KILOBYTE);
		DWORD total = 0;
		for (;;) {
			DWORD read = 0;
			const HRESULT hr = http.Read(buf.data(), static_cast<DWORD>(buf.size()), read, http::readTimeout);
			if (FAILED(hr) || read == 0) {
				break;
			}
			temp.Write(buf.data(), read);
			total += read;
			if (total > kMaxSubtitleDownloadSize) {
				temp.Close();
				::DeleteFileW(dstPath);
				return false;
			}
			if (hr == S_FALSE) {
				break;
			}
		}
		temp.Close();

		if (total == 0) {
			::DeleteFileW(dstPath);
			return false;
		}

		std::lock_guard<std::mutex> lock(g_tempMutex);
		g_tempFiles.push_back(dstPath);
		return true;
	}

	bool DownloadToTempFile(LPCWSTR url, LPCWSTR ext, CStringW& outTempPath)
	{
		outTempPath.Empty();
		if (!url || !*url || !ext || !*ext) {
			return false;
		}

		CStringW tempPath;
		if (!GetTemporaryFilePath(ext, tempPath)) {
			return false;
		}

		const CStringW normUrl = NormalizeUrl(url);
		if (!DownloadSingleFile(normUrl, tempPath)) {
			return false;
		}

		// For VobSub .idx subtitles, also fetch the matching .sub file next to it
		if (_wcsicmp(ext, L".idx") == 0) {
			const CStringW subUrl = ReplaceUrlExt(normUrl, L".sub");
			if (!subUrl.IsEmpty()) {
				const CStringW subTempPath = GetRenameFileExt(tempPath, L".sub");
				DownloadSingleFile(subUrl, subTempPath);
			}
		}

		outTempPath = tempPath;
		return true;
	}

	void CleanupTempFiles()
	{
		std::vector<CStringW> files;
		{
			std::lock_guard<std::mutex> lock(g_tempMutex);
			files.swap(g_tempFiles);
		}
		for (const auto& f : files) {
			::DeleteFileW(f);
		}
	}
}
