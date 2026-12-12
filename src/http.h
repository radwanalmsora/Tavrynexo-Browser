#pragma once
#include <windows.h>
#include <winhttp.h>
#include <string>

struct HttpResponse { DWORD status = 0, error = 0; std::string body; };

// Blocking HTTPS request: call from a worker thread, never from the UI thread.
inline HttpResponse HttpsRequest(const wchar_t* method, const std::wstring& url, const std::string& body = "", const std::wstring& token = L"") {
    HttpResponse r;
    URL_COMPONENTS u = {};
    u.dwStructSize = sizeof(u);
    u.dwHostNameLength = u.dwUrlPathLength = u.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) {
        r.error = ERROR_WINHTTP_INVALID_URL;
        return r;
    }
    std::wstring host(u.lpszHostName, u.dwHostNameLength);
    std::wstring path(u.lpszUrlPath, u.dwUrlPathLength + u.dwExtraInfoLength);
    HINTERNET s = WinHttpOpen(L"TavrynexoBrowser/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (s) WinHttpSetTimeouts(s, 10000, 10000, 15000, 15000);
    HINTERNET c = s ? WinHttpConnect(s, host.c_str(), u.nPort, 0) : nullptr;
    HINTERNET q = c ? WinHttpOpenRequest(c, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    std::wstring h = body.empty() ? L"" : L"Content-Type: application/json\r\n";
    if (!token.empty()) h += L"Authorization: Bearer " + token + L"\r\n";
    const wchar_t* headers = h.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : h.c_str();
    DWORD len = (DWORD)body.size();
    bool ok = q && WinHttpSendRequest(q, headers, (DWORD)-1L, body.empty() ? nullptr : (LPVOID)body.data(), len, len, 0)
                && WinHttpReceiveResponse(q, nullptr);
    if (ok) {
        DWORD size = sizeof(r.status);
        ok = WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &r.status, &size, WINHTTP_NO_HEADER_INDEX);
        char buf[8192];
        DWORD n = 0;
        while (ok && (ok = WinHttpReadData(q, buf, sizeof(buf), &n)) && n) {
            r.body.append(buf, n);
            if (r.body.size() > 5 * 1024 * 1024) { r.error = ERROR_NOT_ENOUGH_MEMORY; break; }
        }
    }
    if (!ok) r.error = GetLastError();
    if (q) WinHttpCloseHandle(q);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return r;
}
