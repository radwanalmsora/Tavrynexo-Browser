#pragma once
#include <nlohmann/json.hpp>
#include <vector>
#include "http.h"

// The Firebase Web API key identifies the project; database rules protect the data.
static const wchar_t* FB_KEY = L"AIzaSyAMB5H9fRUZtrbfvw4AxgNI7mZr13I0gZI";
static const wchar_t* FB_USERS = L"https://tavrynexo-browser-default-rtdb.firebaseio.com/users/";

struct SyncResult { std::string action, error; std::vector<std::vector<std::string>> items; };

// Runs on a worker thread. The password and token are never written to disk.
inline SyncResult RunSync(const std::string& action, const std::string& email, const std::string& password, const std::string& local) {
    using json = nlohmann::json;
    SyncResult out;
    out.action = action;
    auto check = [](const HttpResponse& r) {
        if (r.error) throw std::runtime_error("NETWORK " + std::to_string(r.error));
        if (r.status == 200) return json::parse(r.body);
        json e = json::parse(r.body, nullptr, false);
        if (e.is_object() && e.contains("error")) {
            auto& x = e["error"];
            throw std::runtime_error(x.is_string() ? x.get<std::string>() : x.value("message", "ERROR"));
        }
        throw std::runtime_error("HTTP " + std::to_string(r.status));
    };
    try {
        std::wstring api = action == "signup" ? L"signUp" : L"signInWithPassword";
        json auth = check(HttpsRequest(L"POST", L"https://identitytoolkit.googleapis.com/v1/accounts:" + api + L"?key=" + FB_KEY,
            json{{"email", email}, {"password", password}, {"returnSecureToken", true}}.dump()));
        std::string id = auth.at("localId"), tk = auth.at("idToken");
        std::wstring url = FB_USERS + std::wstring(id.begin(), id.end()) + L"/bookmarks.json?auth=" + std::wstring(tk.begin(), tk.end());
        if (action == "down") {
            json data = check(HttpsRequest(L"GET", url));
            for (auto& b : data)
                if (b.is_object()) out.items.push_back({b.value("url", ""), b.value("title", "")});
        } else check(HttpsRequest(L"PUT", url, local));
    } catch (const std::exception& e) { out.error = e.what(); }
    return out;
}
