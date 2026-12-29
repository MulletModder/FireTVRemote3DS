// Finding a Fire TV on the home network and pressing its buttons.
// It uses the same local service as Amazon's phone app, which Amazon doesn't document.
#pragma once
#include "common.h"

struct TvError {
    string text;
    bool unpaired = false;
};

struct FoundTv {
    string ip, name, model, udn;
};

struct App {
    string id, name;
};

// Models Amazon lists as running Vega OS. They aren't Android, so their screen can't be read this way.
inline bool isVega(const string& model) { return model == "AFTCA002" || model == "AFTCL001" || model == "AFTCR001"; }

class Http {
    HINTERNET session = nullptr;

public:
    struct Answer {
        int status = 0;     // 0 means there was no answer
        DWORD error = 0;
        bool sent = false;  // the request may have reached the other side
        string body;
    };
    Http() {
        session = WinHttpOpen(L"FireTVRemote", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls);
    }
    ~Http() { WinHttpCloseHandle(session); }
    Http(const Http&) = delete;

    Answer send(const wchar_t* method, const string& host, int port, bool secure, const string& path, const wstring& headers, const string& body,
                int connectMs, int answerMs) {
        Answer a;
        WinHttpSetTimeouts(session, connectMs, connectMs, answerMs, answerMs);
        HINTERNET c = WinHttpConnect(session, wide(host).c_str(), INTERNET_PORT(port), 0);
        HINTERNET r = c ? WinHttpOpenRequest(c, method, wide(path).c_str(), nullptr, nullptr, nullptr, secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
        if (r) {
            WinHttpSetTimeouts(r, connectMs, connectMs, answerMs, answerMs);
            if (secure) {  // a Fire TV signs its own certificate, so there is nothing to check it against
                DWORD any = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                            SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
                WinHttpSetOption(r, WINHTTP_OPTION_SECURITY_FLAGS, &any, sizeof any);
                WinHttpSetOption(r, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, WINHTTP_NO_CLIENT_CERT_CONTEXT, 0);
            }
            DWORD off = WINHTTP_DISABLE_REDIRECTS;
            WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
            if (WinHttpSendRequest(r, headers.empty() ? nullptr : headers.c_str(), DWORD(-1), body.empty() ? nullptr : (void*)body.data(), DWORD(body.size()),
                                   DWORD(body.size()), 0)) {
                a.sent = true;
                if (WinHttpReceiveResponse(r, nullptr)) {
                    DWORD code = 0, n = sizeof code;
                    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &n, nullptr);
                    a.status = int(code);
                    char buf[4096];
                    while (WinHttpReadData(r, buf, sizeof buf, &n) && n && a.body.size() < 2000000) a.body.append(buf, n);
                } else a.error = GetLastError();
            } else a.error = GetLastError();
        } else a.error = GetLastError();
        if (r) WinHttpCloseHandle(r);
        if (c) WinHttpCloseHandle(c);
        return a;
    }
};

inline std::vector<string> myAddresses() {  // this PC's own home-network addresses, one per adapter in use
    std::vector<string> out;
    ULONG size = 60000;
    Bytes buf(size);
    auto* list = (IP_ADAPTER_ADDRESSES*)buf.data();
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        list = (IP_ADAPTER_ADDRESSES*)buf.data();
        if (GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size)) return out;
    }
    for (auto* a = list; a && size; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            in_addr n = ((sockaddr_in*)u->Address.lpSockaddr)->sin_addr;
            unsigned ip = ntohl(n.s_addr);
            bool home = ip >> 24 == 10 || ip >> 20 == 0xAC1 || ip >> 16 == 0xC0A8;
            if (home && out.size() < 6) out.push_back(inet_ntoa(n));
        }
    }
    return out;
}

inline bool validAddress(const string& s) {
    unsigned a, b, c, d;
    char x;
    if (sscanf(s.c_str(), "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &x) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return false;
    return a == 10 || a == 127 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b < 32);
}

class FireTv {
    std::shared_ptr<Http> keptOpen = std::make_shared<Http>();
    Http http;  // for quick questions to the network

    // A request with a hard deadline. If one gets stuck it is left behind and a new connection is made,
    // so a TV that stops talking can't freeze the remote.
    Http::Answer timed(const wchar_t* method, const string& path, const wstring& headers, const string& body, int ms) {
        struct Shared {
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
            Http::Answer a;
        };
        auto s = std::make_shared<Shared>();
        auto h = keptOpen;
        string ip = g_set.get("ip");
        int port = g_set.num("tv_port", 8080);
        std::thread([=] {
            Http::Answer a = h->send(method, ip, port, true, path, headers, body, 2500, ms);
            std::lock_guard<std::mutex> l(s->m);
            s->a = a;
            s->done = true;
            s->cv.notify_one();
        }).detach();
        std::unique_lock<std::mutex> l(s->m);
        if (s->cv.wait_for(l, std::chrono::milliseconds(ms + 1000), [&] { return s->done; })) return s->a;
        keptOpen = std::make_shared<Http>();
        Http::Answer late;
        late.sent = true;
        late.error = ERROR_WINHTTP_TIMEOUT;
        return late;
    }

    static string tag(const string& xml, const string& name) {
        size_t a = xml.find("<" + name + ">"), b = xml.find("</" + name + ">");
        if (a == string::npos || b == string::npos || b < a) return "";
        string t = xml.substr(a + name.size() + 2, min(size_t(120), b - a - name.size() - 2));
        for (auto& r : {std::make_pair("&quot;", "\""), std::make_pair("&apos;", "'"), std::make_pair("&#39;", "'"), std::make_pair("&lt;", "<"),
                        std::make_pair("&gt;", ">"), std::make_pair("&amp;", "&")})
            for (size_t i; (i = t.find(r.first)) != string::npos;) t.replace(i, strlen(r.first), string(r.second) == "&" ? "\x01" : r.second);
        std::replace(t.begin(), t.end(), '\x01', '&');
        return t;
    }

    bool describe(const string& ip, const string& url, FoundTv& tv) {
        string start = "http://" + ip;
        if (url.compare(0, start.size(), start)) return false;
        int port = 80;
        size_t at = start.size();
        if (at < url.size() && url[at] == ':') {
            port = atoi(url.c_str() + at + 1);
            at = url.find('/', at);
        }
        string path = at < url.size() ? url.substr(at) : "/";
        string xml = http.send(L"GET", ip, port, false, path, L"", "", 2000, 2000).body;
        string maker = tag(xml, "manufacturer"), model = tag(xml, "modelName");
        if (maker.find("mazon") == string::npos && model.compare(0, 3, "AFT")) return false;
        tv = {ip, tag(xml, "friendlyName"), model, tag(xml, "UDN")};
        if (tv.name.empty()) tv.name = "Fire TV";
        return true;
    }

    std::vector<FoundTv> askNetwork() {
        std::map<string, string> places;
        static const char ask[] = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                                  "ST: urn:dial-multiscreen-org:service:dial:1\r\n\r\n";
        std::vector<SOCKET> socks;
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = htons(1900);
        to.sin_addr.s_addr = inet_addr("239.255.255.250");
        for (auto& me : myAddresses()) {
            SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in from = {};
            from.sin_family = AF_INET;
            from.sin_addr.s_addr = inet_addr(me.c_str());
            bind(s, (sockaddr*)&from, sizeof from);
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (char*)&from.sin_addr, sizeof from.sin_addr);
            for (int i = 0; i < 2; i++) sendto(s, ask, sizeof ask - 1, 0, (sockaddr*)&to, sizeof to);
            socks.push_back(s);
        }
        ULONGLONG end = GetTickCount64() + 2000;
        while (!socks.empty() && GetTickCount64() < end) {
            fd_set set;
            FD_ZERO(&set);
            for (SOCKET s : socks) FD_SET(s, &set);
            DWORD left = DWORD(end - min(end, GetTickCount64()));
            timeval t = {long(left / 1000), long(left % 1000) * 1000};
            if (select(0, &set, nullptr, nullptr, &t) <= 0) break;
            for (SOCKET s : socks) {
                if (!FD_ISSET(s, &set)) continue;
                char b[4096];
                sockaddr_in who = {};
                int n = sizeof who, got = recvfrom(s, b, sizeof b, 0, (sockaddr*)&who, &n);
                if (got <= 0) continue;
                string text(b, size_t(got)), low = text;
                for (char& c : low) c = char(tolower(c));
                size_t l = low.find("\nlocation:");
                if (l == string::npos) continue;
                l += 10;
                while (l < text.size() && text[l] == ' ') l++;
                places[inet_ntoa(who.sin_addr)] = text.substr(l, text.find_first_of("\r\n", l) - l);
            }
        }
        for (SOCKET s : socks) closesocket(s);
        std::vector<FoundTv> out;
        for (auto& p : places) {
            FoundTv tv;
            if (describe(p.first, p.second, tv)) out.push_back(tv);
        }
        return out;
    }

    bool wake() {  // the TV's remote service stops when idle; this asks for it by name
        int s = http.send(L"POST", g_set.get("ip"), g_set.num("dial_port", 8009), false, "/apps/FireTVRemote", L"Content-Type: text/plain; charset=utf-8", "", 3000, 3000).status;
        return s == 200 || s == 201 || s == 204;
    }

    bool moved() {  // routers hand out new addresses, so look for the same TV at another one
        string udn = g_set.get("udn");
        if (udn.empty()) return false;
        for (auto& tv : askNetwork())
            if (tv.udn == udn && tv.ip != g_set.get("ip")) {
                g_set.set({{"ip", tv.ip}});
                logLine("the TV moved to a new address");
                return true;
            }
        return false;
    }

    int call(const wchar_t* method, const string& path, const string& body, string* answer, bool auth = true, int ms = 6000) {
        string ip = g_set.get("ip"), token = unlockSecret(g_set.get("token"));
        if (ip.empty() || (auth && token.empty())) throw TvError{"Connect to the Fire TV first.", true};
        wstring headers = L"X-Api-Key: 0987654321\r\nContent-Type: application/json; charset=utf-8";
        if (auth) headers += L"\r\nX-Client-Token: " + wide(token);
        Http::Answer a;
        bool woken = false;
        int stale = 0;
        for (int tries = 0;;) {
            a = timed(method, path, headers, body, ms);
            if (a.status) break;
            if (!a.sent && (a.error == ERROR_WINHTTP_CANNOT_CONNECT || a.error == ERROR_WINHTTP_TIMEOUT || a.error == ERROR_WINHTTP_CONNECTION_ERROR)) {
                if (!woken) {
                    woken = true;
                    bool up = wake() || (moved() && wake());
                    tries = up ? 0 : 9;
                }
                if (++tries > 10) throw TvError{"Can't reach the Fire TV. Check that it's on and on the same network as this PC, with no VPN running."};
                Sleep(400);
                continue;
            }
            if (a.error == ERROR_WINHTTP_CONNECTION_ERROR && stale++ == 0) continue;  // it had hung up on the idle connection
            // It may already have acted, so this never sends again: power would flip twice.
            if (a.error == ERROR_WINHTTP_TIMEOUT) throw TvError{"The Fire TV didn't answer in time."};
            logLine("connection problem " + std::to_string(a.error));
            throw TvError{"The connection to the Fire TV failed (" + std::to_string(a.error) + ")."};
        }
        if (auth && (a.status == 401 || a.status == 403)) throw TvError{"The Fire TV no longer knows this PC. Connect again.", true};
        if (answer) *answer = a.body;
        return a.status;
    }

    void act(const string& path, const string& body, const char* what) {
        int s = call(L"POST", path, body, nullptr);
        // Some older Fire TVs answer 500 even though the press worked.
        if (s != 200 && s != 201 && s != 202 && s != 204 && s != 500) throw TvError{string("The Fire TV refused ") + what + " (" + std::to_string(s) + ")."};
    }

public:
    std::vector<FoundTv> find() {
        std::vector<FoundTv> tvs = askNetwork();
        if (!tvs.empty()) return tvs;
        // Some routers drop that question, so knock on each home address.
        std::vector<string> all;
        for (auto& me : myAddresses())
            for (int i = 1; i < 255; i++) {
                string ip = me.substr(0, me.rfind('.') + 1) + std::to_string(i);
                if (ip != me) all.push_back(ip);
            }
        int port = g_set.num("dial_port", 8009);
        for (size_t at = 0; at < all.size(); at += 60) {
            std::vector<std::pair<SOCKET, string>> open;
            for (size_t i = at; i < min(at + 60, all.size()); i++) {
                SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
                u_long on = 1;
                ioctlsocket(s, FIONBIO, &on);
                sockaddr_in to = {};
                to.sin_family = AF_INET;
                to.sin_port = htons(u_short(port));
                to.sin_addr.s_addr = inet_addr(all[i].c_str());
                connect(s, (sockaddr*)&to, sizeof to);
                open.emplace_back(s, all[i]);
            }
            Sleep(500);
            fd_set set;
            FD_ZERO(&set);
            for (auto& o : open) FD_SET(o.first, &set);
            timeval t = {0, 0};
            select(0, nullptr, &set, nullptr, &t);
            for (auto& o : open) {
                bool there = FD_ISSET(o.first, &set) != 0;
                closesocket(o.first);
                if (there && http.send(L"GET", o.second, port, false, "/apps/FireTVRemote", L"", "", 1500, 2000).status == 200) tvs.push_back({o.second, "Fire TV", "", ""});
            }
        }
        return tvs;
    }

    void choose(const FoundTv& tv) {
        g_set.set({{"ip", tv.ip}, {"token", ""}, {"name", tv.name}, {"model", tv.model}, {"udn", tv.udn}});
        int s = call(L"POST", "/v1/FireTV/pin/display", "{\"friendlyName\": \"PC Remote\"}", nullptr, false, 10000);
        if (s != 200) throw TvError{"The Fire TV wouldn't show a PIN (" + std::to_string(s) + ")."};
    }

    void pin(const string& digits) {
        string a;
        int s = call(L"POST", "/v1/FireTV/pin/verify", "{\"pin\": " + quote(digits) + "}", &a, false, 10000);
        string token = Json::parse(a)["description"].text;
        if (s != 200 || token.empty() || token == "OK" || token == "FAILED") throw TvError{"That PIN didn't match. Check the TV and try again."};
        g_set.set({{"token", lockSecret(token)}});
        logLine("paired");
    }

    void press(const string& b) {
        if (b == "play_pause") return act("/v1/media?action=play", "", "that button");
        if (b == "rewind" || b == "fast_forward")
            return act("/v1/media?action=scan", string("{\"direction\": \"") + (b == "rewind" ? "back" : "forward") + "\", \"keyAction\": {\"keyActionType\": \"keyDownUp\"}}", "that button");
        act("/v1/FireTV?action=" + b, "", "that button");
    }

    void type(const string& text) { act("/v1/FireTV/keyboard", "{\"text\": " + quote(text) + "}", "that text"); }

    std::vector<App> apps() {
        string a;
        int s = call(L"GET", "/v1/FireTV/appsV2", "", &a, true, 12000);
        if (s != 200) throw TvError{"The Fire TV wouldn't list its apps (" + std::to_string(s) + ")."};
        Json j = Json::parse(a);
        const Json* list = &j;
        for (auto& f : j.fields)
            if (f.second.kind == Json::List) { list = &f.second; break; }
        std::vector<App> out;
        for (auto& i : list->items) {
            if (i["isInstalled"].kind == Json::Bool && !i["isInstalled"].yes) continue;
            string id = i["appId"].text.empty() ? i["packageName"].text : i["appId"].text;
            bool plain = !id.empty() && id.size() < 150;
            for (unsigned char c : id) plain &= isalnum(c) || c == '.' || c == '_' || c == '-';
            if (plain) out.push_back({id, i["name"].text.empty() ? id : i["name"].text});
        }
        std::sort(out.begin(), out.end(), [](const App& x, const App& y) { return _stricmp(x.name.c_str(), y.name.c_str()) < 0; });
        return out;
    }

    void open(const string& id) { act("/v1/FireTV/app/" + id, "", "to open that app"); }
};
