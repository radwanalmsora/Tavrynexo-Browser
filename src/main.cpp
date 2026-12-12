#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl.h>
#include <WebView2.h>
#include <sqlite3.h>
#include <nlohmann/json.hpp>
#include "sync.h"
#include <thread>
#include <algorithm>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using json = nlohmann::json;

static const std::wstring NT = L"https://home.tavrynexo.example/";
static std::wstring g_pages;
constexpr UINT WM_KEYCMD = WM_APP + 1, WM_CLOSETAB = WM_APP + 2, WM_SYNCDONE = WM_APP + 3, WM_SHOWMENU = WM_APP + 4, WM_WEBSUGGEST = WM_APP + 5, WM_TABMENU = WM_APP + 6;

struct Tab {
    int id = 0; bool closed = false, loading = false;
    ComPtr<ICoreWebView2Controller> c; ComPtr<ICoreWebView2> w;
    std::wstring title, url, icon;
    bool priv = false, pinned = false, started = false, asleep = false;
    int group = 0; ULONGLONG used = 0;
};

static HWND g_hwnd;
static ComPtr<ICoreWebView2Environment> g_env;
static ComPtr<ICoreWebView2Controller> g_uic;
static ComPtr<ICoreWebView2> g_ui;
static std::vector<std::shared_ptr<Tab>> g_tabs;
static int g_active = 0, g_next = 1;
static bool g_panel = false, g_full = false, g_bar = false, g_dark = true;
static int g_drop = 0, g_splitA = 0, g_splitB = 0, g_collapsed = 0;
static bool g_vert = false;
static std::vector<std::wstring> g_closed;
static std::wstring g_local;
static sqlite3* g_db;
static std::string g_lang = "ar";

static std::string U8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &r[0], n, nullptr, nullptr);
    return r;
}
static std::wstring W(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring r(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &r[0], n);
    return r;
}
template <class T> std::wstring Str(T* o, HRESULT (STDMETHODCALLTYPE T::*f)(LPWSTR*)) {
    LPWSTR p = nullptr; std::wstring s;
    if (SUCCEEDED((o->*f)(&p)) && p) s = p;
    CoTaskMemFree(p);
    return s;
}

// Parameterized SQL only, so page titles and URLs can never inject SQL.
static std::vector<std::vector<std::string>> Query(const char* sql, const std::vector<std::string>& args = {}) {
    std::vector<std::vector<std::string>> rows;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, nullptr) != SQLITE_OK) return rows;
    for (int i = 0; i < (int)args.size(); i++) sqlite3_bind_text(st, i + 1, args[i].c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
        std::vector<std::string> row;
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            auto t = (const char*)sqlite3_column_text(st, i);
            row.push_back(t ? t : "");
        }
        rows.push_back(row);
    }
    sqlite3_finalize(st);
    return rows;
}

static Tab* Find(int id) {
    for (auto& t : g_tabs) if (t->id == id) return t.get();
    return nullptr;
}
static void Post(const json& j) {
    if (g_ui) g_ui->PostWebMessageAsJson(W(j.dump(-1, ' ', false, json::error_handler_t::replace)).c_str());
}
static std::string Host(const std::wstring& url) {
    std::string s = U8(url); auto a = s.find("://");
    if (a == std::string::npos) return "";
    s = s.substr(a + 3); s = s.substr(0, s.find_first_of("/?#"));
    s.erase(0, s.rfind('@') + 1);
    return s.substr(0, s.find(':'));
}
static bool IsAd(const std::string& h) {
    for (std::string d : {"doubleclick.net", "googlesyndication.com", "googleadservices.com", "google-analytics.com",
         "googletagservices.com", "googletagmanager.com", "adservice.google.com", "adnxs.com", "adsrvr.org",
         "amazon-adsystem.com", "criteo.com", "taboola.com", "outbrain.com", "scorecardresearch.com", "hotjar.com",
         "ads-twitter.com", "rubiconproject.com", "pubmatic.com", "moatads.com"})
        if (h == d || (h.size() > d.size() && h.compare(h.size() - d.size() - 1, std::string::npos, "." + d) == 0)) return true;
    return false;
}
static std::string Cfg(const std::string& k, const std::string& def = "") {
    auto r = Query("SELECT v FROM settings WHERE k=?", {k});
    return r.empty() ? def : r[0][0];
}
static void SetCfg(const std::string& k, const std::string& v) { Query("INSERT OR REPLACE INTO settings VALUES(?,?)", {k, v}); }
static bool IsNewTab(const std::wstring& u) { return u.rfind(NT, 0) == 0; }
static std::wstring NewTabUrl() { return NT + L"newtab.html#" + W(g_lang + "," + Cfg("engine", "google")); }
static std::wstring HomeUrl() { auto h = Cfg("home"); return h.empty() ? NewTabUrl() : W(h); }
static std::string Res(const wchar_t* name) {
    HRSRC r = FindResourceW(nullptr, name, RT_RCDATA);
    return std::string((const char*)LockResource(LoadResource(nullptr, r)), SizeofResource(nullptr, r));
}
static void SaveSession() {
    static std::string last;
    json urls = json::array(); int active = 0, pins = 0; json groups = json::array();
    for (auto& t : g_tabs) {
        if (t->url.empty() || t->priv) continue;
        pins += t->pinned;
        groups.push_back(t->group);
        if (t->id == g_active) active = (int)urls.size();
        urls.push_back(IsNewTab(t->url) ? std::string("tavrynexo:newtab") : U8(t->url));
    }
    std::string s = json{{"urls", urls}, {"active", active}, {"pins", pins}, {"groups", groups}}.dump(-1, ' ', false, json::error_handler_t::replace);
    if (s != last) SetCfg("session", last = s);
}
static bool InSplit(int id) { return id == g_splitA || id == g_splitB; }
template <class T> ComPtr<T> Cast(Tab* t) { ComPtr<T> v; if (t->w) t->w.As(&v); return v; }
static void Layout();
static void Push() {
    json j = {{"type", "state"}, {"lang", g_lang}, {"active", g_active}, {"tabs", json::array()},
              {"back", false}, {"forward", false}, {"starred", false}};
    for (auto& t : g_tabs)
        j["tabs"].push_back({{"id", t->id}, {"title", U8(t->title)}, {"url", IsNewTab(t->url) ? std::string() : U8(t->url)}, {"icon", U8(t->icon)}, {"loading", t->loading}, {"priv", t->priv}, {"pinned", t->pinned}});
    int seen = 0;
    for (size_t i = 0; i < g_tabs.size(); i++) {
        Tab* x = g_tabs[i].get(); json& o = j["tabs"][i];
        BOOL audio = FALSE, muted = FALSE;
        if (auto w8 = Cast<ICoreWebView2_8>(x)) { w8->get_IsDocumentPlayingAudio(&audio); w8->get_IsMuted(&muted); }
        o["group"] = x->group; o["asleep"] = x->asleep; o["audio"] = !!audio; o["muted"] = !!muted;
        o["split"] = g_splitB && InSplit(x->id);
        o["hidden"] = x->group && (g_collapsed >> x->group & 1) && (seen >> x->group & 1) && x->id != g_active;
        seen |= 1 << x->group;
    }
    j["vert"] = g_vert;
    if (Tab* t = Find(g_active)) {
        BOOL b = FALSE, f = FALSE;
        if (t->w) { t->w->get_CanGoBack(&b); t->w->get_CanGoForward(&f); }
        j["back"] = !!b; j["forward"] = !!f;
        j["starred"] = !Query("SELECT 1 FROM bookmarks WHERE url=?", {U8(t->url)}).empty();
    }
    auto marks = Query("SELECT url,title FROM bookmarks ORDER BY rowid LIMIT 30");
    bool bar = Cfg("bar", "1") == "1" && !marks.empty();
    for (auto& r : marks) j["marks"].push_back({{"url", r[0]}, {"title", r[1]}});
    double zoom = 1; Tab* cur = Find(g_active);
    if (cur && cur->c) cur->c->get_ZoomFactor(&zoom);
    j["bar"] = bar; j["zoom"] = (int)(zoom * 100 + 0.5);
    j["shield"] = cur && Cfg("allow:" + Host(cur->url)) != "1";
    if (bar != g_bar) { g_bar = bar; Layout(); }
    Post(j);
    SaveSession();
}
static int Edge() { return g_full || IsZoomed(g_hwnd) ? 0 : MulDiv(4, GetDpiForWindow(g_hwnd), 96); }
static void Layout() {
    RECT r; GetClientRect(g_hwnd, &r);
    UINT dpi = GetDpiForWindow(g_hwnd);
    auto px = [dpi](int v) { return MulDiv(v, dpi, 96); };
    int drop = g_drop && !g_full && !g_vert ? px(g_drop * 36 + 8) : 0;
    int bar = g_full ? 0 : px(g_bar ? 120 : 88) + Edge();
    RECT u = r, area = r;
    u.top = Edge();
    if (g_vert && !g_full) {
        int side = px(270);
        if (g_lang == "ar") { u.left = r.right - side; area.right = u.left; }
        else { u.right = side; area.left = side; }
        area.top = Edge();
    } else { u.bottom = bar + drop; area.top = bar + drop; area.bottom += drop; }
    if (g_uic) { g_uic->put_Bounds(g_panel ? RECT{0, Edge(), r.right, r.bottom} : u); g_uic->put_IsVisible(!g_full); }
    bool split = !g_full && g_splitB && InSplit(g_active);
    for (auto& t : g_tabs) {
        if (!t->c) continue;
        bool show = !g_panel && (t->id == g_active || (split && InSplit(t->id)));
        if (show) {
            RECT w = area;
            int mid = (area.left + area.right) / 2;
            if (split) { if (t->id == g_splitA) w.right = mid - 2; else w.left = mid + 2; }
            t->c->put_Bounds(w); t->asleep = false;
        }
        t->c->put_IsVisible(show);
    }
}
static void Wake();
static void Activate(int id) { g_active = id; Wake(); Layout(); Push(); }

static void SetFull(bool on) {
    static WINDOWPLACEMENT wp = {sizeof(wp)};
    if (on == g_full) return;
    g_full = on;
    DWORD style = GetWindowLongW(g_hwnd, GWL_STYLE);
    if (on) {
        MONITORINFO mi = {sizeof(mi)};
        GetWindowPlacement(g_hwnd, &wp);
        GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(g_hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(g_hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &wp);
        SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    Layout();
}

static void HookKeys(ICoreWebView2Controller* c) {
    EventRegistrationToken tk;
    c->add_AcceleratorKeyPressed(Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
        [](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* a) -> HRESULT {
            COREWEBVIEW2_KEY_EVENT_KIND kind; UINT key = 0;
            a->get_KeyEventKind(&kind); a->get_VirtualKey(&key);
            if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && GetKeyState(VK_CONTROL) < 0 &&
                (key == 'T' || key == 'W' || key == 'L' || key == 'D' || key == 'H' || (key == 'N' && GetKeyState(VK_SHIFT) < 0))) {
                a->put_Handled(TRUE);
                PostMessageW(g_hwnd, WM_KEYCMD, key, GetKeyState(VK_SHIFT) < 0);
            }
            return S_OK;
        }).Get(), &tk);
}

static void ApplyPasswords() {
    BOOL on = Cfg("passwords", "1") == "1";
    for (auto& t : g_tabs) {
        ComPtr<ICoreWebView2Settings> s; ComPtr<ICoreWebView2Settings4> s4;
        if (t->w && SUCCEEDED(t->w->get_Settings(&s)) && SUCCEEDED(s.As(&s4))) s4->put_IsPasswordAutosaveEnabled(on);
    }
}
using Ready = std::function<void(ICoreWebView2*)>;
static void NewTab(const std::wstring& url, Ready ready = nullptr, bool priv = false);

static void Wire(Tab* t) {
    EventRegistrationToken tk;
    auto w = t->w.Get();
    w->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
        [t](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs*) -> HRESULT {
            t->loading = true; t->icon.clear(); Push(); return S_OK;
        }).Get(), &tk);
    w->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
        [t](ICoreWebView2* s, ICoreWebView2NavigationCompletedEventArgs* a) -> HRESULT {
            BOOL ok = FALSE; a->get_IsSuccess(&ok);
            t->loading = false;
            std::wstring u = Str(s, &ICoreWebView2::get_Source);
            if (ok && u.rfind(L"http", 0) == 0 && !IsNewTab(u) && !t->priv)
                Query("INSERT INTO history(url,title) VALUES(?,?)", {U8(u), U8(Str(s, &ICoreWebView2::get_DocumentTitle))});
            Push(); return S_OK;
        }).Get(), &tk);
    w->add_SourceChanged(Callback<ICoreWebView2SourceChangedEventHandler>(
        [t](ICoreWebView2* s, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
            t->url = Str(s, &ICoreWebView2::get_Source); Push(); return S_OK;
        }).Get(), &tk);
    w->add_HistoryChanged(Callback<ICoreWebView2HistoryChangedEventHandler>(
        [](ICoreWebView2*, IUnknown*) -> HRESULT { Push(); return S_OK; }).Get(), &tk);
    w->add_DocumentTitleChanged(Callback<ICoreWebView2DocumentTitleChangedEventHandler>(
        [t](ICoreWebView2* s, IUnknown*) -> HRESULT {
            t->title = Str(s, &ICoreWebView2::get_DocumentTitle);
            if (!t->priv) Query("UPDATE history SET title=? WHERE id=(SELECT max(id) FROM history WHERE url=?)",
                  {U8(t->title), U8(Str(s, &ICoreWebView2::get_Source))});
            Push(); return S_OK;
        }).Get(), &tk);
    w->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
        [t](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* a) -> HRESULT {
            ComPtr<ICoreWebView2NewWindowRequestedEventArgs> args = a;
            ComPtr<ICoreWebView2Deferral> d;
            a->GetDeferral(&d);
            NewTab(L"", [args, d](ICoreWebView2* nw) {
                if (nw) args->put_NewWindow(nw);
                args->put_Handled(TRUE);
                d->Complete();
            }, t->priv);
            return S_OK;
        }).Get(), &tk);
    w->add_WindowCloseRequested(Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
        [t](ICoreWebView2*, IUnknown*) -> HRESULT { PostMessageW(g_hwnd, WM_CLOSETAB, t->id, 0); return S_OK; }).Get(), &tk);
    w->add_ContainsFullScreenElementChanged(Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
        [](ICoreWebView2* s, IUnknown*) -> HRESULT {
            BOOL f = FALSE; s->get_ContainsFullScreenElement(&f); SetFull(!!f); return S_OK;
        }).Get(), &tk);
    t->c->add_ZoomFactorChanged(Callback<ICoreWebView2ZoomFactorChangedEventHandler>(
        [](ICoreWebView2Controller*, IUnknown*) -> HRESULT { Push(); return S_OK; }).Get(), &tk);
    w->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    w->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
        [](ICoreWebView2* s, ICoreWebView2WebResourceRequestedEventArgs* a) -> HRESULT {
            ComPtr<ICoreWebView2WebResourceRequest> q; a->get_Request(&q);
            if (q && IsAd(Host(Str(q.Get(), &ICoreWebView2WebResourceRequest::get_Uri))) &&
                Cfg("allow:" + Host(Str(s, &ICoreWebView2::get_Source))) != "1") {
                ComPtr<ICoreWebView2WebResourceResponse> r;
                g_env->CreateWebResourceResponse(nullptr, 403, L"Blocked", L"", &r);
                a->put_Response(r.Get());
            }
            return S_OK;
        }).Get(), &tk);
    t->c->add_GotFocus(Callback<ICoreWebView2FocusChangedEventHandler>(
        [t](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
            if (g_splitB && InSplit(t->id) && InSplit(g_active) && g_active != t->id) { g_active = t->id; Push(); }
            return S_OK;
        }).Get(), &tk);
    if (auto w8 = Cast<ICoreWebView2_8>(t))
        w8->add_IsDocumentPlayingAudioChanged(Callback<ICoreWebView2IsDocumentPlayingAudioChangedEventHandler>(
            [](ICoreWebView2*, IUnknown*) -> HRESULT { Push(); return S_OK; }).Get(), &tk);
    ComPtr<ICoreWebView2_15> w15;
    if (SUCCEEDED(t->w.As(&w15)))
        w15->add_FaviconChanged(Callback<ICoreWebView2FaviconChangedEventHandler>(
            [t](ICoreWebView2* s, IUnknown*) -> HRESULT {
                ComPtr<ICoreWebView2_15> v;
                if (SUCCEEDED(s->QueryInterface(IID_PPV_ARGS(&v)))) t->icon = Str(v.Get(), &ICoreWebView2_15::get_FaviconUri);
                Push(); return S_OK;
            }).Get(), &tk);
}

static void Create(std::shared_ptr<Tab> t, Ready ready) {
    std::wstring url = t->url; bool priv = t->priv; t->started = true;
    auto done = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [t, url, ready](HRESULT res, ICoreWebView2Controller* c) -> HRESULT {
            if (FAILED(res) || !c || t->closed) {
                if (c) c->Close();
                if (ready) ready(nullptr);
                return S_OK;
            }
            t->c = c; c->get_CoreWebView2(&t->w);
            ComPtr<ICoreWebView2_3> w3;
            if (SUCCEEDED(t->w.As(&w3)))
                w3->SetVirtualHostNameToFolderMapping(L"home.tavrynexo.example", g_pages.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
            Wire(t.get()); HookKeys(c); ApplyPasswords();
            if (ready) ready(t->w.Get());
            else t->w->Navigate(url.c_str());
            Layout(); Push();
            return S_OK;
        });
    HRESULT hr = E_NOINTERFACE;
    ComPtr<ICoreWebView2Environment10> e10; ComPtr<ICoreWebView2ControllerOptions> opt;
    if (!priv) hr = g_env->CreateCoreWebView2Controller(g_hwnd, done.Get());
    else if (SUCCEEDED(g_env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opt))) {
        opt->put_IsInPrivateModeEnabled(TRUE);
        hr = e10->CreateCoreWebView2ControllerWithOptions(g_hwnd, opt.Get(), done.Get());
    }
    if (FAILED(hr) && ready) ready(nullptr);
    Layout(); Push();
}

static void NewTab(const std::wstring& url, Ready ready, bool priv) {
    auto t = std::make_shared<Tab>();
    t->id = g_next++; t->url = url; t->priv = priv;
    g_tabs.push_back(t);
    g_active = t->id; g_panel = false;
    Post({{"type", "closePanel"}});
    Create(t, ready);
}
// Restored background tabs load only when first opened.
static void Wake() {
    for (auto& t : g_tabs) if ((t->id == g_active || (InSplit(g_active) && InSplit(t->id))) && !t->started) Create(t, nullptr);
}
static void CloseTab(int id) {
    for (size_t i = 0; i < g_tabs.size(); i++) {
        if (g_tabs[i]->id != id) continue;
        auto t = g_tabs[i];
        if (!t->priv && !t->url.empty()) g_closed.push_back(t->url);
        t->closed = true;
        if (InSplit(id)) g_splitA = g_splitB = 0;
        if (t->c) t->c->Close();
        g_tabs.erase(g_tabs.begin() + i);
        if (g_tabs.empty()) { SetCfg("session", "{}"); DestroyWindow(g_hwnd); return; }
        SetFull(false);
        Activate(g_active == id ? g_tabs[std::min(i, g_tabs.size() - 1)]->id : g_active);
        return;
    }
}

static void ApplyTheme() {
    ComPtr<ICoreWebView2_13> w13; ComPtr<ICoreWebView2Profile> p;
    std::string v = Cfg("theme", "2");
    if (g_ui && SUCCEEDED(g_ui.As(&w13)) && SUCCEEDED(w13->get_Profile(&p)))
        p->put_PreferredColorScheme(v == "2" ? COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK
            : v == "1" ? COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT : COREWEBVIEW2_PREFERRED_COLOR_SCHEME_AUTO);
}
static void RefreshNewTabs() {
    for (auto& t : g_tabs) if (t->w && IsNewTab(t->url)) t->w->Navigate(NewTabUrl().c_str());
}
static void Startup() {
    if (Cfg("restore", "1") == "1") try {
        json s = json::parse(Cfg("session", "{}"));
        auto urls = s.value("urls", std::vector<std::string>{});
        int active = s.value("active", 0);
        for (int i = 0; i < (int)urls.size() && i < 30; i++) {
            auto t = std::make_shared<Tab>();
            t->id = g_next++; t->pinned = i < s.value("pins", 0);
            auto gr = s.value("groups", std::vector<int>{});
            if (i < (int)gr.size()) t->group = gr[i];
            bool nt = urls[i] == "tavrynexo:newtab";
            t->url = nt ? NewTabUrl() : W(urls[i]);
            t->title = nt ? L"Tavrynexo" : t->url;
            g_tabs.push_back(t);
        }
        if (!g_tabs.empty()) Activate(g_tabs[std::max(0, std::min(active, (int)g_tabs.size() - 1))]->id);
    } catch (const json::exception&) {}
    if (g_tabs.empty()) NewTab(HomeUrl());
}

static std::wstring Resolve(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(0, 1);
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (s.find(L"://") != std::wstring::npos || s.rfind(L"about:", 0) == 0) return s;
    if (s.find(L' ') == std::wstring::npos && (s.find(L'.') != std::wstring::npos || s.rfind(L"localhost", 0) == 0))
        return L"https://" + s;
    std::string e = Cfg("engine", "google");
    std::wstring q = e == "bing" ? L"https://www.bing.com/search?q=" : e == "ddg" ? L"https://duckduckgo.com/?q=" : L"https://www.google.com/search?q=";
    for (unsigned char ch : U8(s)) {
        if (isalnum(ch)) q += (wchar_t)ch;
        else { wchar_t b[4]; swprintf_s(b, L"%%%02X", ch); q += b; }
    }
    return q;
}

static void SendList(const std::string& kind) {
    if (kind == "settings") {
        Post({{"type", "settings"}, {"home", Cfg("home")}, {"engine", Cfg("engine", "google")},
              {"theme", Cfg("theme", "2")}, {"restore", Cfg("restore", "1") == "1"}, {"bar", Cfg("bar", "1") == "1"},
              {"passwords", Cfg("passwords", "1") == "1"}});
        return;
    }
    auto rows = Query(kind == "history" ? "SELECT url,title FROM history ORDER BY id DESC LIMIT 300"
                                        : "SELECT url,title FROM bookmarks ORDER BY rowid DESC");
    json items = json::array();
    for (auto& r : rows) items.push_back({{"url", r[0]}, {"title", r[1]}});
    Post({{"type", "list"}, {"kind", kind}, {"items", items}});
}
static void ToggleStar() {
    Tab* t = Find(g_active);
    if (!t || t->url.empty() || IsNewTab(t->url)) return;
    if (Query("SELECT 1 FROM bookmarks WHERE url=?", {U8(t->url)}).empty())
        Query("INSERT INTO bookmarks VALUES(?,?)", {U8(t->url), U8(t->title)});
    else Query("DELETE FROM bookmarks WHERE url=?", {U8(t->url)});
    Push();
}

static void Reopen() {
    if (g_closed.empty()) return;
    auto u = g_closed.back(); g_closed.pop_back(); NewTab(u);
}
static void ClearData() {
    ComPtr<ICoreWebView2_13> w13; ComPtr<ICoreWebView2Profile> p; ComPtr<ICoreWebView2Profile2> p2;
    Query("DELETE FROM history"); g_closed.clear();
    if (SUCCEEDED(g_ui.As(&w13)) && SUCCEEDED(w13->get_Profile(&p)) && SUCCEEDED(p.As(&p2)))
        p2->ClearBrowsingData(static_cast<COREWEBVIEW2_BROWSING_DATA_KINDS>(COREWEBVIEW2_BROWSING_DATA_KINDS_COOKIES |
            COREWEBVIEW2_BROWSING_DATA_KINDS_DISK_CACHE | COREWEBVIEW2_BROWSING_DATA_KINDS_BROWSING_HISTORY),
            Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([](HRESULT hr) -> HRESULT {
                MessageBoxW(g_hwnd, SUCCEEDED(hr) ? L"✓" : L"✗", L"Tavrynexo Browser", MB_OK); return S_OK;
            }).Get());
}
static void Walk(const json& n, int& count) {
    if (n.is_object() && n.contains("url")) {
        std::string u = n.value("url", "");
        if (u.rfind("http", 0) != 0) return;
        Query("INSERT OR IGNORE INTO bookmarks VALUES(?,?)", {u, n.value("name", "")});
        count += sqlite3_changes(g_db);
    } else if (n.is_structured()) for (auto& c : n) Walk(c, count);
}
static void Import(const std::string& from) {
    std::ifstream f(g_local + (from == "edge" ? L"\\Microsoft\\Edge" : L"\\Google\\Chrome") + L"\\User Data\\Default\\Bookmarks");
    int n = 0;
    try { if (f) Walk(json::parse(f).at("roots"), n); } catch (const json::exception&) {}
    MessageBoxW(g_hwnd, (L"+" + std::to_wstring(n)).c_str(), L"Tavrynexo Browser", MB_OK);
}
static void Screenshot() {
    Tab* t = Find(g_active); PWSTR p = nullptr;
    if (!t || !t->w || g_panel || FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p))) return;
    SYSTEMTIME s; GetLocalTime(&s); wchar_t name[64];
    swprintf_s(name, L"\\Tavrynexo_%04d%02d%02d_%02d%02d%02d.png", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond);
    std::wstring path = std::wstring(p) + name; CoTaskMemFree(p);
    ComPtr<IStream> st;
    if (FAILED(SHCreateStreamOnFileEx(path.c_str(), STGM_READWRITE | STGM_CREATE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &st))) return;
    t->w->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, st.Get(),
        Callback<ICoreWebView2CapturePreviewCompletedHandler>([st, path](HRESULT hr) -> HRESULT {
            if (SUCCEEDED(hr)) { st->Commit(STGC_DEFAULT); MessageBoxW(g_hwnd, path.c_str(), L"Tavrynexo Browser", MB_OK); }
            return S_OK;
        }).Get());
}
static bool Extra(const std::string& cmd, const std::string& v, int id, const json& m) {
    Tab* t = Find(g_active);
    auto pins = [] { std::stable_partition(g_tabs.begin(), g_tabs.end(), [](const std::shared_ptr<Tab>& x) { return x->pinned; }); Push(); };
    if (cmd == "private") NewTab(NewTabUrl(), nullptr, true);
    else if (cmd == "pin") { if (Tab* x = Find(id)) { x->pinned = !x->pinned; pins(); } }
    else if (cmd == "move") {
        int a = -1, b = -1, to = m.value("to", 0);
        for (int i = 0; i < (int)g_tabs.size(); i++) { if (g_tabs[i]->id == id) a = i; if (g_tabs[i]->id == to) b = i; }
        if (a >= 0 && b >= 0) { auto x = g_tabs[a]; g_tabs.erase(g_tabs.begin() + a); g_tabs.insert(g_tabs.begin() + b, x); pins(); }
    }
    else if (cmd == "shield") {
        if (t && t->w) { auto k = "allow:" + Host(t->url); SetCfg(k, Cfg(k) == "1" ? "0" : "1"); t->w->Reload(); Push(); }
    }
    else if (cmd == "zoom") { if (t && t->c) t->c->put_ZoomFactor(1.0); Push(); }
    else if (cmd == "shot") Screenshot();
    else if (cmd == "sync") {
        json local = json::array();
        for (auto& r : Query("SELECT url,title FROM bookmarks")) local.push_back({{"url", r[0]}, {"title", r[1]}});
        std::thread([hwnd = g_hwnd, v, email = m.value("email", ""), pass = m.value("password", ""),
                     data = local.dump(-1, ' ', false, json::error_handler_t::replace)] {
            auto r = std::make_unique<SyncResult>(RunSync(v, email, pass, data));
            if (PostMessageW(hwnd, WM_SYNCDONE, 0, (LPARAM)r.get())) r.release();
        }).detach();
    }
    else if (cmd == "clearall") ClearData();
    else if (cmd == "import") { Import(v); Push(); }
    else if (cmd == "drop") { g_drop = std::max(0, std::min(id, 8)); Layout(); }
    else if (cmd == "vert") { g_vert = !g_vert; SetCfg("vert", g_vert ? "1" : "0"); Layout(); Push(); }
    else if (cmd == "tabmenu") PostMessageW(g_hwnd, WM_TABMENU, id, 0);
    else if (cmd == "min") ShowWindow(g_hwnd, SW_MINIMIZE);
    else if (cmd == "max") ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    else if (cmd == "winclose") PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    else if (cmd == "menu") PostMessageW(g_hwnd, WM_SHOWMENU, 0, 0);
    else if (cmd == "dark") { g_dark = !v.empty(); InvalidateRect(g_hwnd, nullptr, TRUE); }
    else return false;
    return true;
}
static void WebSuggest(const std::string& q) {
    std::string e = Cfg("engine", "google");
    std::wstring url = e == "bing" ? L"https://api.bing.com/osjson.aspx?query="
        : e == "ddg" ? L"https://duckduckgo.com/ac/?type=list&q="
        : L"https://suggestqueries.google.com/complete/search?client=firefox&ie=utf-8&oe=utf-8&q=";
    for (unsigned char ch : q) {
        if (isalnum(ch)) url += (wchar_t)ch;
        else { wchar_t b[4]; swprintf_s(b, L"%%%02X", ch); url += b; }
    }
    std::thread([hwnd = g_hwnd, url, q] {
        auto r = HttpsRequest(L"GET", url);
        json a = json::parse(r.body, nullptr, false);
        if (r.status != 200 || !a.is_array() || a.size() < 2 || !a[1].is_array()) return;
        json items = json::array();
        for (auto& x : a[1]) if (x.is_string() && items.size() < 6) items.push_back(x);
        auto j = std::make_unique<json>(json{{"type", "websuggest"}, {"q", q}, {"items", items}});
        if (PostMessageW(hwnd, WM_WEBSUGGEST, 0, (LPARAM)j.get())) j.release();
    }).detach();
}
static void OnMessage(const json& m) {
    std::string cmd = m.value("cmd", ""), v = m.value("value", "");
    int id = m.value("id", 0);
    Tab* t = Find(g_active);
    ICoreWebView2* w = t ? t->w.Get() : nullptr;
    if (Extra(cmd, v, id, m)) return;
    if (cmd == "ready") Push();
    else if (cmd == "new") NewTab(NewTabUrl());
    else if (cmd == "save") {
        std::string home = m.value("home", "");
        SetCfg("home", home.empty() ? "" : U8(Resolve(W(home))));
        SetCfg("engine", m.value("engine", "google"));
        SetCfg("theme", m.value("theme", "0"));
        SetCfg("restore", m.value("restore", true) ? "1" : "0");
        SetCfg("bar", m.value("bar", true) ? "1" : "0");
        SetCfg("passwords", m.value("passwords", true) ? "1" : "0");
        ApplyTheme(); ApplyPasswords(); RefreshNewTabs(); Push();
    } else if (cmd == "suggest") {
        json items = json::array();
        for (auto& r : Query("SELECT url,max(title) FROM (SELECT url,title FROM bookmarks UNION ALL SELECT url,title FROM history) "
                             "WHERE instr(lower(url),lower(?1)) OR instr(lower(title),lower(?1)) GROUP BY url ORDER BY count(*) DESC LIMIT 8", {v}))
            items.push_back({{"url", r[0]}, {"title", r[1]}});
        Post({{"type", "suggest"}, {"q", v}, {"items", items}});
        if (t && !t->priv && v.find('/') == std::string::npos) WebSuggest(v);
    }
    else if (cmd == "switch") Activate(id);
    else if (cmd == "close") CloseTab(id);
    else if (cmd == "star") ToggleStar();
    else if (cmd == "panel") { g_panel = !v.empty(); Layout(); if (g_panel) SendList(v); }
    else if (cmd == "clear") { Query("DELETE FROM history"); SendList("history"); }
    else if (cmd == "lang") {
        g_lang = g_lang == "ar" ? "en" : "ar";
        SetCfg("lang", g_lang);
        Layout();
        RefreshNewTabs();
        Push();
    } else if (w) {
        if (cmd == "go") { w->Navigate(Resolve(W(v)).c_str()); t->c->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC); }
        else if (cmd == "back") w->GoBack();
        else if (cmd == "forward") w->GoForward();
        else if (cmd == "reload") { if (t->loading) w->Stop(); else w->Reload(); }
        else if (cmd == "home") w->Navigate(HomeUrl().c_str());
        else if (cmd == "downloads") {
            ComPtr<ICoreWebView2_9> w9;
            if (SUCCEEDED(t->w.As(&w9))) w9->OpenDefaultDownloadDialog();
        }
    }
}

static void CreateUI() {
    g_env->CreateCoreWebView2Controller(g_hwnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [](HRESULT res, ICoreWebView2Controller* c) -> HRESULT {
            if (FAILED(res) || !c) return S_OK;
            g_uic = c; c->get_CoreWebView2(&g_ui);
            ComPtr<ICoreWebView2Settings> s; g_ui->get_Settings(&s);
            s->put_AreDefaultContextMenusEnabled(FALSE);
            s->put_AreDevToolsEnabled(FALSE);
            s->put_IsZoomControlEnabled(FALSE);
            ComPtr<ICoreWebView2Settings9> s9;
            if (SUCCEEDED(s.As(&s9))) s9->put_IsNonClientRegionSupportEnabled(TRUE);
            ComPtr<ICoreWebView2Controller2> c2;
            if (SUCCEEDED(g_uic.As(&c2))) c2->put_DefaultBackgroundColor({255, 40, 40, 40});
            HookKeys(c);
            EventRegistrationToken tk;
            // Only the browser's own UI can send commands; web pages have no handler.
            g_ui->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                    try { OnMessage(json::parse(U8(Str(a, &ICoreWebView2WebMessageReceivedEventArgs::get_WebMessageAsJson)))); }
                    catch (const json::exception&) {}
                    return S_OK;
                }).Get(), &tk);
            g_ui->NavigateToString(W(Res(L"UI")).c_str());
            ApplyTheme();
            Startup();
            return S_OK;
        }).Get());
}

static void ShowMenu() {
    static const wchar_t* items[][3] = {
        {L"تبويب جديد\tCtrl+T", L"New tab\tCtrl+T", L"new"}, {L"تبويب خفي\tCtrl+Shift+N", L"Private tab\tCtrl+Shift+N", L"private"},
        {L"إعادة فتح تبويب مغلق\tCtrl+Shift+T", L"Reopen closed tab\tCtrl+Shift+T", L"reopen"},
        {L"المفضلة", L"Bookmarks", L"p:bookmarks"}, {L"السجل\tCtrl+H", L"History\tCtrl+H", L"p:history"},
        {L"التنزيلات", L"Downloads", L"downloads"}, {L"الصفحة الرئيسية", L"Home", L"home"},
        {L"لقطة شاشة", L"Screenshot", L"shot"}, {L"English", L"العربية", L"lang"}, {L"الإعدادات", L"Settings", L"p:settings"},
        {L"تبويبات عمودية / أفقية", L"Vertical / horizontal tabs", L"vert"}};
    bool ar = g_lang == "ar";
    HMENU menu = CreatePopupMenu();
    for (int i = 0; i < (int)std::size(items); i++) AppendMenuW(menu, MF_STRING, i + 1, items[i][ar ? 0 : 1]);
    POINT p; GetCursorPos(&p); SetForegroundWindow(g_hwnd);
    int id = TrackPopupMenu(menu, TPM_RETURNCMD | (ar ? TPM_LAYOUTRTL : 0), p.x, p.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    if (!id) return;
    std::string c = U8(items[id - 1][2]);
    if (c == "reopen") Reopen();
    else if (c.rfind("p:", 0) == 0) {
        if (g_uic) g_uic->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        Post({{"type", "openPanel"}, {"kind", c.substr(2)}});
    } else OnMessage(json{{"cmd", c}});
}
static void SleepTab(Tab* t) {
    auto w3 = Cast<ICoreWebView2_3>(t);
    BOOL audio = FALSE;
    if (auto w8 = Cast<ICoreWebView2_8>(t)) w8->get_IsDocumentPlayingAudio(&audio);
    if (!w3 || audio || t->loading || t->id == g_active || (InSplit(g_active) && InSplit(t->id))) return;
    int id = t->id;
    w3->TrySuspend(Callback<ICoreWebView2TrySuspendCompletedHandler>([id](HRESULT, BOOL ok) -> HRESULT {
        if (Tab* x = Find(id)) if (ok && id != g_active) { x->asleep = true; Push(); }
        return S_OK;
    }).Get());
}
static void TabMenu(int id) {
    Tab* t = Find(id);
    if (!t) return;
    bool ar = g_lang == "ar";
    HMENU m = CreatePopupMenu(), colors = CreatePopupMenu();
    auto add = [ar](HMENU h, UINT n, const wchar_t* a, const wchar_t* e) { AppendMenuW(h, MF_STRING, n, ar ? a : e); };
    BOOL muted = FALSE;
    auto w8 = Cast<ICoreWebView2_8>(t);
    if (w8) w8->get_IsMuted(&muted);
    add(m, 1, t->pinned ? L"إلغاء التثبيت" : L"تثبيت", t->pinned ? L"Unpin" : L"Pin");
    add(m, 2, L"تكرار التبويب", L"Duplicate");
    add(m, 3, muted ? L"تشغيل الصوت" : L"كتم الصوت", muted ? L"Unmute" : L"Mute");
    if (id != g_active) { add(m, 4, L"تقسيم الشاشة مع التبويب الحالي", L"Split with current tab"); add(m, 5, L"نوم الآن", L"Sleep now"); }
    if (g_splitB) add(m, 6, L"إنهاء تقسيم الشاشة", L"End split screen");
    const wchar_t* names[][2] = {{L"بدون", L"None"}, {L"أزرق", L"Blue"}, {L"أحمر", L"Red"}, {L"أخضر", L"Green"}, {L"أصفر", L"Yellow"}, {L"بنفسجي", L"Purple"}};
    for (int i = 0; i < 6; i++) add(colors, 100 + i, names[i][0], names[i][1]);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)colors, ar ? L"المجموعة" : L"Group");
    if (t->group) { add(m, 7, L"طي / فتح المجموعة", L"Collapse / expand group"); add(m, 8, L"إغلاق المجموعة", L"Close group"); }
    add(m, 9, L"إغلاق", L"Close");
    add(m, 10, L"إغلاق التبويبات الأخرى", L"Close other tabs");
    POINT p; GetCursorPos(&p); SetForegroundWindow(g_hwnd);
    int n = TrackPopupMenu(m, TPM_RETURNCMD | (ar ? TPM_LAYOUTRTL : 0), p.x, p.y, 0, g_hwnd, nullptr);
    DestroyMenu(m);
    t = Find(id);
    if (!n || !t) return;
    auto arrange = [] {
        auto key = [](const std::shared_ptr<Tab>& x) { return x->pinned ? 0 : x->group ? x->group : 9; };
        std::stable_sort(g_tabs.begin(), g_tabs.end(), [&](const std::shared_ptr<Tab>& a, const std::shared_ptr<Tab>& b) { return key(a) < key(b); });
    };
    if (n == 1) { t->pinned = !t->pinned; arrange(); }
    else if (n == 2) NewTab(t->url, nullptr, t->priv);
    else if (n == 3 && w8) w8->put_IsMuted(!muted);
    else if (n == 4) { g_splitA = g_active; g_splitB = id; Activate(g_active); }
    else if (n == 5) SleepTab(t);
    else if (n == 6) { g_splitA = g_splitB = 0; Layout(); }
    else if (n == 7) g_collapsed ^= 1 << t->group;
    else if (n == 9) CloseTab(id);
    else if (n == 8 || n == 10) {
        std::vector<int> ids;
        int group = t->group;
        for (auto& x : g_tabs) if (n == 8 ? x->group == group : x->id != id) ids.push_back(x->id);
        for (int x : ids) CloseTab(x);
    }
    else if (n >= 100) { t->group = n - 100; arrange(); }
    if (!g_tabs.empty()) Push();
}
static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE: if (wp != SIZE_MINIMIZED) Layout(); return 0;
    case WM_MOVE:
        if (g_uic) g_uic->NotifyParentWindowPositionChanged();
        for (auto& t : g_tabs) if (t->c) t->c->NotifyParentWindowPositionChanged();
        return 0;
    case WM_SETFOCUS:
        if (Tab* t = Find(g_active)) if (t->c) t->c->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_DPICHANGED: {
        RECT* r = (RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout(); return 0;
    }
    case WM_SYNCDONE: {
        std::unique_ptr<SyncResult> r((SyncResult*)lp);
        int added = 0;
        for (auto& b : r->items) {
            if (b[0].rfind("http", 0) != 0) continue;
            Query("INSERT OR IGNORE INTO bookmarks VALUES(?,?)", b);
            added += sqlite3_changes(g_db);
        }
        Push();
        Post({{"type", "synced"}, {"action", r->action}, {"error", r->error}, {"added", added}});
        return 0;
    }
    case WM_NCCALCSIZE:
        if (wp && !g_full) {
            auto p = (NCCALCSIZE_PARAMS*)lp;
            LONG top = p->rgrc[0].top;
            DefWindowProcW(h, msg, wp, lp);
            UINT dpi = GetDpiForWindow(h);
            p->rgrc[0].top = top + (IsZoomed(h) ? GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi) : 0);
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        LRESULT hit = DefWindowProcW(h, msg, wp, lp);
        POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)}; ScreenToClient(h, &p);
        return hit == HTCLIENT && p.y < Edge() ? HTTOP : hit;
    }
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(g_dark ? RGB(40, 40, 40) : RGB(222, 225, 230));
        FillRect((HDC)wp, &r, b); DeleteObject(b);
        return 1;
    }
    case WM_SHOWMENU: ShowMenu(); return 0;
    case WM_WEBSUGGEST: {
        std::unique_ptr<json> j((json*)lp);
        Post(*j);
        return 0;
    }
    case WM_TABMENU: TabMenu((int)wp); return 0;
    case WM_TIMER: {
        ULONGLONG now = GetTickCount64();
        for (auto& t : g_tabs) {
            if (t->id == g_active || InSplit(t->id) || !t->used) t->used = now;
            else if (!t->asleep && now - t->used > 300000) SleepTab(t.get());
        }
        return 0;
    }
    case WM_CLOSETAB: CloseTab((int)wp); return 0;
    case WM_KEYCMD:
        if (wp == 'T' && lp) Reopen();
        else if (wp == 'N') NewTab(NewTabUrl(), nullptr, true);
        else if (wp == 'T') NewTab(NewTabUrl());
        else if (wp == 'W') CloseTab(g_active);
        else if (wp == 'D') ToggleStar();
        else if (wp == 'H') Post({{"type", "openPanel"}, {"kind", "history"}});
        if ((wp == 'L' || wp == 'H') && g_uic) g_uic->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        if (wp == 'L') Post({{"type", "focus"}});
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

    PWSTR base = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) return 1;
    g_local = base;
    std::wstring dir = g_local + L"\\Tavrynexo Browser";
    CoTaskMemFree(base);
    CreateDirectoryW(dir.c_str(), nullptr);
    if (sqlite3_open(U8(dir + L"\\browser.db").c_str(), &g_db) != SQLITE_OK) return 1;
    Query("CREATE TABLE IF NOT EXISTS history(id INTEGER PRIMARY KEY,url TEXT,title TEXT,at DATETIME DEFAULT CURRENT_TIMESTAMP)");
    Query("CREATE TABLE IF NOT EXISTS bookmarks(url TEXT PRIMARY KEY,title TEXT)");
    Query("CREATE TABLE IF NOT EXISTS settings(k TEXT PRIMARY KEY,v TEXT)");
    auto lang = Query("SELECT v FROM settings WHERE k='lang'");
    if (!lang.empty()) g_lang = lang[0][0];

    g_pages = dir + L"\\pages";
    CreateDirectoryW(g_pages.c_str(), nullptr);
    std::ofstream(g_pages + L"\\newtab.html", std::ios::binary) << Res(L"NEWTAB");

    g_vert = Cfg("vert") == "1";
    WNDCLASSW wc = {};
    wc.lpfnWndProc = Proc; wc.hInstance = hi; wc.lpszClassName = L"TavrynexoWindow";
    wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Tavrynexo Browser", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, nullptr, nullptr, hi, nullptr);
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    ShowWindow(g_hwnd, show);
    SetTimer(g_hwnd, 1, 60000, nullptr);

    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, (dir + L"\\Profile").c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (SUCCEEDED(res) && env) { g_env = env; CreateUI(); }
                return S_OK;
            }).Get());
    if (FAILED(hr)) {
        MessageBoxW(g_hwnd, L"يرجى تثبيت Microsoft Edge WebView2 Runtime ثم إعادة التشغيل.\nPlease install Microsoft Edge WebView2 Runtime and restart.",
                    L"Tavrynexo Browser", MB_ICONERROR);
        return 1;
    }
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    sqlite3_close(g_db);
    CoUninitialize();
    return 0;
}
