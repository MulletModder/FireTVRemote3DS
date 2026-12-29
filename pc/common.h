// Small helpers shared by the parts of Fire TV Remote.
#pragma once
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <mmsystem.h>
#include <climits>
#include <ctime>
#include <iphlpapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using std::max;
using std::min;
using std::string;
using std::wstring;
typedef std::vector<BYTE> Bytes;

inline wstring wide(const string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    wstring w(size_t(n), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}

inline string narrow(const wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    string s(size_t(n), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

inline wstring baseFolder() {
    wchar_t p[MAX_PATH] = L"";
    SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, p);
    return p;
}

inline wstring dataFolder() {
    static const wstring f = [] {
        wstring d = baseFolder() + L"\\FireTVRemoteApp";
        CreateDirectoryW(d.c_str(), nullptr);
        return d;
    }();
    return f;
}

inline string readFile(const wstring& path) {
    string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    char buf[4096];
    DWORD n;
    while (ReadFile(f, buf, sizeof buf, &n, nullptr) && n && out.size() < 4000000) out.append(buf, n);
    CloseHandle(f);
    return out;
}

inline bool writeFile(const wstring& path, const string& s, bool append = false) {
    HANDLE f = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n;
    bool ok = WriteFile(f, s.data(), DWORD(s.size()), &n, nullptr) != 0;
    CloseHandle(f);
    return ok;
}

// The log sits next to the program. It never holds the PIN, the token or anything typed.
inline void logLine(const string& s) {
    static std::mutex m;
    std::lock_guard<std::mutex> l(m);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wstring p = exe;
    p = p.substr(0, p.rfind(L'\\') + 1) + L"remote log.txt";
    WIN32_FILE_ATTRIBUTE_DATA a;
    bool big = GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > 200000;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char d[40];
    snprintf(d, sizeof d, "%04d-%02d-%02d %02d:%02d:%02d  ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    writeFile(p, d + s + "\r\n", !big);
}

// Secrets are encrypted by Windows so only this Windows account can read them.
inline string lockSecret(const string& s) {
    DATA_BLOB in = {DWORD(s.size()), (BYTE*)s.data()}, out = {};
    if (s.empty() || !CryptProtectData(&in, L"Fire TV Remote", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return "";
    string hex;
    char b[3];
    for (DWORD i = 0; i < out.cbData; i++) snprintf(b, 3, "%02x", out.pbData[i]), hex += b;
    LocalFree(out.pbData);
    return hex;
}

inline string unlockSecret(const string& hex) {
    Bytes b;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) b.push_back(BYTE(strtol(hex.substr(i, 2).c_str(), nullptr, 16)));
    DATA_BLOB in = {DWORD(b.size()), b.data()}, out = {};
    if (b.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return "";
    string s((char*)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return s;
}

// Just enough JSON to read what a Fire TV sends.
struct Json {
    enum Kind { Null, Bool, Number, Text, List, Object } kind = Null;
    bool yes = false;
    double number = 0;
    string text;
    std::vector<Json> items;
    std::vector<std::pair<string, Json>> fields;

    const Json& operator[](const char* k) const {
        static const Json none;
        for (auto& f : fields)
            if (f.first == k) return f.second;
        return none;
    }
    static Json parse(const string& s) {
        const char *p = s.data(), *e = p + s.size();
        Json j;
        return read(p, e, j, 0) ? j : Json();
    }

private:
    static void skip(const char*& p, const char* e) { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++; }
    static void put(string& o, unsigned c) {
        if (c < 0x80) o += char(c);
        else if (c < 0x800) o += char(0xC0 | c >> 6), o += char(0x80 | (c & 63));
        else if (c < 0x10000) o += char(0xE0 | c >> 12), o += char(0x80 | (c >> 6 & 63)), o += char(0x80 | (c & 63));
        else o += char(0xF0 | c >> 18), o += char(0x80 | (c >> 12 & 63)), o += char(0x80 | (c >> 6 & 63)), o += char(0x80 | (c & 63));
    }
    static bool str(const char*& p, const char* e, string& o) {
        if (p >= e || *p++ != '"') return false;
        while (p < e && *p != '"') {
            if (*p != '\\') { o += *p++; continue; }
            if (++p >= e) return false;
            char c = *p++;
            if (c == 'u') {
                auto hex = [&] { unsigned v = e - p >= 4 ? unsigned(strtoul(string(p, 4).c_str(), nullptr, 16)) : 0; p = min(p + 4, e); return v; };
                unsigned v = hex();
                if (v >= 0xD800 && v < 0xDC00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') p += 2, v = 0x10000 + ((v - 0xD800) << 10) + ((hex() - 0xDC00) & 0x3FF);
                put(o, v);
            } else o += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' || c == 'f' ? ' ' : c;
        }
        return p < e && *p++ == '"';
    }
    static bool read(const char*& p, const char* e, Json& j, int depth) {
        skip(p, e);
        if (p >= e || depth > 40) return false;
        if (*p == '"') { j.kind = Text; return str(p, e, j.text); }
        if (*p == '{' || *p == '[') {
            bool obj = *p++ == '{';
            j.kind = obj ? Object : List;
            char end = obj ? '}' : ']';
            for (skip(p, e); p < e && *p != end;) {
                Json v;
                string k;
                if (obj) {
                    skip(p, e);
                    if (!str(p, e, k)) return false;
                    skip(p, e);
                    if (p >= e || *p++ != ':') return false;
                }
                if (!read(p, e, v, depth + 1)) return false;
                if (obj) j.fields.emplace_back(k, std::move(v));
                else j.items.push_back(std::move(v));
                skip(p, e);
                if (p < e && *p == ',') { p++; skip(p, e); }
                else if (p < e && *p != end) return false;
            }
            return p < e && p++;
        }
        const char* s = p;
        while (p < e && !strchr(",]} \t\r\n", *p)) p++;
        string w(s, p);
        if (w == "true" || w == "false") j.kind = Bool, j.yes = w == "true";
        else if (w != "null") j.kind = Number, j.number = atof(w.c_str());
        return !w.empty();
    }
};

inline string quote(const string& s) {
    string o = "\"";
    char b[8];
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += char(c);
        else if (c < 32) snprintf(b, 8, "\\u%04x", c), o += b;
        else o += char(c);
    }
    return o + "\"";
}

// Saved settings: one name=value per line.
class Settings {
    std::mutex m;
    std::map<string, string> v;
    wstring path() const { return dataFolder() + L"\\settings.txt"; }

    void save() {
        string s;
        for (auto& i : v) s += i.first + "=" + i.second + "\n";
        wstring p = path(), tmp = p + L".new";
        if (writeFile(tmp, s)) MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    void importOlder() {  // the earlier Python remotes kept their pairing as JSON
        for (const wchar_t* d : {L"\\FireTVPopout\\config.json", L"\\FireTVRemote\\config.json"}) {
            Json j = Json::parse(readFile(baseFolder() + d));
            if (j["token"].text.empty()) continue;
            for (const char* k : {"ip", "name", "model", "udn"}) v[k] = j[k].text;
            v["token"] = lockSecret(j["token"].text);
            save();
            logLine("copied the pairing of the older remote");
            return;
        }
    }

public:
    void load() {
        string s = readFile(path());
        if (s.empty()) return importOlder();
        for (size_t i = 0; i < s.size();) {
            size_t e = s.find('\n', i);
            if (e == string::npos) e = s.size();
            string line = s.substr(i, e - i);
            size_t q = line.find('=');
            if (q != string::npos) v[line.substr(0, q)] = line.substr(q + 1);
            i = e + 1;
        }
    }
    string get(const string& k, const string& other = "") {
        std::lock_guard<std::mutex> l(m);
        auto i = v.find(k);
        return i == v.end() ? other : i->second;
    }
    int num(const string& k, int other) {
        string s = get(k);
        return s.empty() ? other : atoi(s.c_str());
    }
    void set(std::initializer_list<std::pair<string, string>> changes) {
        std::lock_guard<std::mutex> l(m);
        for (auto& c : changes) {
            string t = c.second;
            std::replace(t.begin(), t.end(), '\n', ' ');
            std::replace(t.begin(), t.end(), '\r', ' ');
            v[c.first] = t;
        }
        save();
    }
};
extern Settings g_set;
