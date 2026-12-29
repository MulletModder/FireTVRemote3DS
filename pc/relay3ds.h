// Sends the TV's picture on to a Nintendo 3DS running "Fire TV Remote" for 3DS.
//
// The 3DS finds this PC by calling out on UDP port 8096 ("FTV3DS?"), then connects on TCP port 8095
// and asks for "GET /3ds/stream". The picture is shrunk to fit the 3DS's top screen (400 wide) and sent
// as small JPEG pictures, each one after a 4-byte length (most significant byte first).
// The first time a 3DS asks, this PC asks you whether to allow it; the answer is remembered.
#pragma once
#include "common.h"
#include "screen.h"

namespace relay3ds {

static const int TCP_PORT = 8095, UDP_PORT = 8096, OUT_W = 400, OUT_H = 225, EVERY_MS = 66;

static std::function<void()> g_start, g_stopIfUnused;  // set by the remote: they run on the window's thread
static std::atomic<int> g_watching{0};
static std::mutex g_lock;
static std::condition_variable g_fresh;
static Bytes g_jpeg;
static unsigned g_seq;
static DWORD g_last;
static CLSID g_jpegId;
static bool g_haveId;

inline bool watching() { return g_watching.load() > 0; }

static bool findJpegEncoder() {
    UINT n = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&n, &size);
    if (!size) return false;
    std::vector<BYTE> buf(size);
    auto* list = (Gdiplus::ImageCodecInfo*)buf.data();
    Gdiplus::GetImageEncoders(n, size, list);
    for (UINT i = 0; i < n; i++)
        if (wcscmp(list[i].MimeType, L"image/jpeg") == 0) { g_jpegId = list[i].Clsid; return true; }
    return false;
}

// Called for every picture the TV sends, on the decoding thread. Cheap when no 3DS is watching.
inline void feed(const Picture& p) {
    if (!watching() || !p.w || !p.h) return;
    DWORD now = timeGetTime();
    if (now - g_last < (DWORD)EVERY_MS) return;
    g_last = now;
    if (!g_haveId) { if (!findJpegEncoder()) return; g_haveId = true; }

    // shrink, averaging 2x2 samples so small writing on the TV doesn't shimmer
    std::vector<BYTE> rgb(size_t(OUT_W) * OUT_H * 3);
    auto cl = [](int v) { return BYTE(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (int j = 0; j < OUT_H; j++) {
        int sy0 = int((j + 0.25f) * p.h / OUT_H), sy1 = min(p.h - 1, int((j + 0.75f) * p.h / OUT_H));
        BYTE* o = &rgb[size_t(j) * OUT_W * 3];
        for (int i = 0; i < OUT_W; i++, o += 3) {
            int sx0 = int((i + 0.25f) * p.w / OUT_W), sx1 = min(p.w - 1, int((i + 0.75f) * p.w / OUT_W));
            int r = 0, g = 0, b = 0;
            if (!p.nv12.empty()) {
                const BYTE *Y = p.nv12.data(), *UV = Y + size_t(p.w) * p.h;
                int y = (Y[size_t(p.w) * sy0 + sx0] + Y[size_t(p.w) * sy0 + sx1] + Y[size_t(p.w) * sy1 + sx0] + Y[size_t(p.w) * sy1 + sx1]) / 4;
                const BYTE* c = UV + size_t(p.w) * (sy0 / 2) + (sx0 & ~1);
                int l = 298 * (y - 16) + 128, u = c[0] - 128, v = c[1] - 128;
                if (p.bt601) r = (l + 409 * v) >> 8, g = (l - 100 * u - 208 * v) >> 8, b = (l + 516 * u) >> 8;
                else r = (l + 459 * v) >> 8, g = (l - 55 * u - 136 * v) >> 8, b = (l + 541 * u) >> 8;
            } else if (!p.px.empty()) {
                for (DWORD c : {p.px[size_t(p.w) * sy0 + sx0], p.px[size_t(p.w) * sy0 + sx1], p.px[size_t(p.w) * sy1 + sx0], p.px[size_t(p.w) * sy1 + sx1]})
                    r += (c >> 16) & 255, g += (c >> 8) & 255, b += c & 255;
                r /= 4, g /= 4, b /= 4;
            } else return;
            o[0] = cl(b), o[1] = cl(g), o[2] = cl(r);  // GDI+ wants blue first
        }
    }
    Gdiplus::Bitmap bmp(OUT_W, OUT_H, OUT_W * 3, PixelFormat24bppRGB, rgb.data());
    IStream* s = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &s) != S_OK) return;
    Gdiplus::EncoderParameters ep;
    ULONG quality = 62;
    ep.Count = 1;
    ep.Parameter[0].Guid = Gdiplus::EncoderQuality;
    ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    ep.Parameter[0].NumberOfValues = 1;
    ep.Parameter[0].Value = &quality;
    if (bmp.Save(s, &g_jpegId, &ep) == Gdiplus::Ok) {
        HGLOBAL h = nullptr;
        GetHGlobalFromStream(s, &h);
        STATSTG st = {};
        s->Stat(&st, STATFLAG_NONAME);
        const BYTE* d = (const BYTE*)GlobalLock(h);
        {
            std::lock_guard<std::mutex> l(g_lock);
            g_jpeg.assign(d, d + st.cbSize.LowPart);
            g_seq++;
        }
        GlobalUnlock(h);
        g_fresh.notify_all();
    }
    s->Release();
}

static bool allowed(const string& ip) {
    string ok = "," + g_set.get("3ds_allowed") + ",";
    if (ok.find("," + ip + ",") != string::npos) return true;
    static std::mutex asking;  // one question at a time
    std::lock_guard<std::mutex> l(asking);
    ok = "," + g_set.get("3ds_allowed") + ",";
    if (ok.find("," + ip + ",") != string::npos) return true;
    wstring q = L"A Nintendo 3DS at " + wide(ip) + L" wants to show your TV's screen.\n\nAllow it? Only say yes if it's your 3DS.";
    if (MessageBoxW(nullptr, q.c_str(), L"Fire TV Remote", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) != IDYES) {
        logLine("a 3DS at " + ip + " was refused the TV's screen");
        return false;
    }
    string now = g_set.get("3ds_allowed");
    g_set.set({{"3ds_allowed", now.empty() ? ip : now + "," + ip}});
    logLine("a 3DS at " + ip + " may now see the TV's screen");
    return true;
}

static bool sendAll(SOCKET s, const void* d, int n) {
    const char* p = (const char*)d;
    while (n > 0) {
        int k = send(s, p, n, 0);
        if (k <= 0) return false;
        p += k, n -= k;
    }
    return true;
}

static void client(SOCKET s, string ip) {
    char req[512] = {};
    int got = 0;
    DWORD to = 4000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof to);
    while (got < (int)sizeof req - 1 && !strstr(req, "\r\n\r\n")) {
        int k = recv(s, req + got, sizeof req - 1 - got, 0);
        if (k <= 0) break;
        got += k;
    }
    if (strncmp(req, "GET /3ds/stream", 15) != 0) {
        static const char no[] = "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        sendAll(s, no, sizeof no - 1);
        closesocket(s);
        return;
    }
    if (!allowed(ip)) {
        static const char no[] = "HTTP/1.0 403 Forbidden\r\nContent-Length: 0\r\n\r\n";
        sendAll(s, no, sizeof no - 1);
        closesocket(s);
        return;
    }
    string name = g_set.get("name", "Fire TV");
    string head = "HTTP/1.0 200 OK\r\nContent-Type: application/x-ftv3ds\r\nX-TV-Name: " + name + "\r\n\r\n";
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof nd);
    if (!sendAll(s, head.data(), (int)head.size())) { closesocket(s); return; }
    if (g_watching++ == 0) logLine("a 3DS started watching the TV's screen");
    if (g_start) g_start();
    unsigned seen = 0;
    for (;;) {
        Bytes frame;
        {
            std::unique_lock<std::mutex> l(g_lock);
            if (!g_fresh.wait_for(l, std::chrono::seconds(3), [&] { return g_seq != seen; })) {
                l.unlock();
                // nothing new for a while (the TV's picture hasn't changed, or it's still starting): keep the line open
                BYTE zero[4] = {};
                if (!sendAll(s, zero, 4)) break;
                continue;
            }
            seen = g_seq;
            frame = g_jpeg;
        }
        BYTE len[4] = {BYTE(frame.size() >> 24), BYTE(frame.size() >> 16), BYTE(frame.size() >> 8), BYTE(frame.size())};
        if (!sendAll(s, len, 4) || !sendAll(s, frame.data(), (int)frame.size())) break;
    }
    closesocket(s);
    if (--g_watching == 0) {
        logLine("the 3DS stopped watching the TV's screen");
        if (g_stopIfUnused) g_stopIfUnused();
    }
}

// The 3DS's "where are you?" call, answered with this TV's name.
static void answerer() {
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u == INVALID_SOCKET) return;
    BOOL yes = TRUE;
    setsockopt(u, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    sockaddr_in a = {};
    a.sin_family = AF_INET, a.sin_port = htons(UDP_PORT), a.sin_addr.s_addr = INADDR_ANY;
    if (bind(u, (sockaddr*)&a, sizeof a) != 0) { closesocket(u); return; }
    for (;;) {
        char b[64];
        sockaddr_in from = {};
        int fl = sizeof from;
        int n = recvfrom(u, b, sizeof b - 1, 0, (sockaddr*)&from, &fl);
        if (n < 0) { Sleep(200); continue; }
        b[n] = 0;
        if (strncmp(b, "FTV3DS?", 7) != 0) continue;
        string r = "FTV3DS! " + g_set.get("name", "Fire TV") + "\nip=" + g_set.get("ip") + "\n";
        sendto(u, r.data(), (int)r.size(), 0, (sockaddr*)&from, fl);
    }
}

static void listener() {
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET) return;
    sockaddr_in a = {};
    a.sin_family = AF_INET, a.sin_port = htons(TCP_PORT), a.sin_addr.s_addr = INADDR_ANY;
    if (bind(l, (sockaddr*)&a, sizeof a) != 0 || listen(l, 4) != 0) {
        logLine("couldn't open the 3DS picture port " + std::to_string(TCP_PORT));
        closesocket(l);
        return;
    }
    for (;;) {
        sockaddr_in from = {};
        int fl = sizeof from;
        SOCKET s = accept(l, (sockaddr*)&from, &fl);
        if (s == INVALID_SOCKET) { Sleep(200); continue; }
        char ip[32] = {};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        std::thread(client, s, string(ip)).detach();
    }
}

inline void start() {
    std::thread(listener).detach();
    std::thread(answerer).detach();
}

}  // namespace relay3ds
