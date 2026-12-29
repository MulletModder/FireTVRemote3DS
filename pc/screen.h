// The TV's own screen, sent back to this PC.
//
// Fire OS is Android, so with "ADB debugging" switched on a PC can start a small helper on it that
// films the screen. The helper is scrcpy's (github.com/Genymobile/scrcpy, Apache 2.0 license), which is
// made for very little delay. Where it won't run, this falls back to Android's own screen recorder, and
// then to photos. The debugging protocol is spoken directly, and Windows' H.264 decoder does the rest.
#pragma once
#include "common.h"
#include <codecapi.h>
#include <gdiplus.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

struct Picture {
    int w = 0, h = 0;
    Bytes nv12;             // video: brightness for every pixel, then colour for every 2x2
    std::vector<DWORD> px;  // photos: top row first, 0xFFRRGGBB
    bool bt601 = false;     // which of the two usual colour formulas the video uses

    void toRgb() {  // only for PCs whose graphics driver can't do it
        if (!px.empty() || nv12.empty()) return;
        px.resize(size_t(w) * h);
        const BYTE *y = nv12.data(), *uv = y + size_t(w) * h;
        auto cl = [](int v) { return DWORD(v < 0 ? 0 : v > 255 ? 255 : v); };
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                const BYTE* c = uv + size_t(w) * (j / 2) + (i & ~1);
                int l = 298 * (y[size_t(w) * j + i] - 16) + 128, u = c[0] - 128, v = c[1] - 128;
                px[size_t(w) * j + i] = bt601 ? 0xFF000000 | cl((l + 409 * v) >> 8) << 16 | cl((l - 100 * u - 208 * v) >> 8) << 8 | cl((l + 516 * u) >> 8)
                                              : 0xFF000000 | cl((l + 459 * v) >> 8) << 16 | cl((l - 55 * u - 136 * v) >> 8) << 8 | cl((l + 541 * u) >> 8);
            }
    }
};

// ---------------------------------------------------------------- this PC's key

// The TV asks "Allow USB debugging?" once per key, so the key is kept, encrypted.
class AdbKey {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;

    Bytes exportKey(const wchar_t* kind) {
        ULONG n = 0;
        BCryptExportKey(key, nullptr, kind, nullptr, 0, &n, 0);
        Bytes b(n);
        BCryptExportKey(key, nullptr, kind, b.data(), n, &n, 0);
        return b;
    }

public:
    bool load() {
        if (key) return true;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) < 0) return false;
        wstring path = dataFolder() + L"\\screen key.txt";
        string saved = unlockSecret(readFile(path));
        if (!saved.empty() && BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPRIVATE_BLOB, &key, (BYTE*)saved.data(), ULONG(saved.size()), 0) >= 0) return true;
        key = nullptr;
        if (BCryptGenerateKeyPair(alg, &key, 2048, 0) < 0 || BCryptFinalizeKeyPair(key, 0) < 0) return false;
        Bytes b = exportKey(BCRYPT_RSAPRIVATE_BLOB);
        writeFile(path, lockSecret(string((char*)b.data(), b.size())));
        return true;
    }

    Bytes sign(const Bytes& token) {
        BCRYPT_PKCS1_PADDING_INFO pad = {BCRYPT_SHA1_ALGORITHM};
        Bytes out(256);
        ULONG n = 0;
        if (BCryptSignHash(key, &pad, (BYTE*)token.data(), ULONG(token.size()), out.data(), 256, &n, BCRYPT_PAD_PKCS1) < 0) return {};
        return out;
    }

    // Android's own layout for a public key, as text.
    Bytes publicText() {
        Bytes b = exportKey(BCRYPT_RSAPUBLIC_BLOB);
        auto* head = (BCRYPT_RSAKEY_BLOB*)b.data();
        const BYTE* big = b.data() + sizeof *head + head->cbPublicExp;
        DWORD n[64], r[64] = {1};
        for (int i = 0; i < 64; i++) {
            const BYTE* p = big + 252 - i * 4;
            n[i] = DWORD(p[0]) << 24 | DWORD(p[1]) << 16 | DWORD(p[2]) << 8 | p[3];
        }
        for (int i = 0; i < 4096; i++) {  // r = 2^4096 mod n, one doubling at a time
            DWORD carry = 0;
            for (DWORD& d : r) { DWORD top = d >> 31; d = d << 1 | carry; carry = top; }
            bool more = carry != 0;
            if (!more) {
                int k = 63;
                while (k > 0 && r[k] == n[k]) k--;
                more = r[k] >= n[k];
            }
            if (more) {
                long long borrow = 0;
                for (int k = 0; k < 64; k++) {
                    long long d = (long long)r[k] - n[k] + borrow;
                    r[k] = DWORD(d);
                    borrow = d < 0 ? -1 : 0;
                }
            }
        }
        DWORD inv = 1;
        for (int i = 0; i < 5; i++) inv *= 2 - n[0] * inv;
        std::vector<DWORD> s = {64, 0 - inv};
        s.insert(s.end(), n, n + 64);
        s.insert(s.end(), r, r + 64);
        s.push_back(65537);
        const BYTE* p = (const BYTE*)s.data();
        static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        string t;
        size_t size = s.size() * 4;
        for (size_t i = 0; i < size; i += 3) {
            unsigned v = unsigned(p[i]) << 16 | unsigned(i + 1 < size ? p[i + 1] : 0) << 8 | (i + 2 < size ? p[i + 2] : 0);
            t += abc[v >> 18], t += abc[v >> 12 & 63], t += i + 1 < size ? abc[v >> 6 & 63] : '=', t += i + 2 < size ? abc[v & 63] : '=';
        }
        t += " FireTVRemote@PC";
        Bytes out(t.begin(), t.end());
        out.push_back(0);
        return out;
    }
};

// ---------------------------------------------------------------- decoding video

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T* operator->() const { return p; }
    T** put() { if (p) p->Release(); p = nullptr; return &p; }
    explicit operator bool() const { return p != nullptr; }
};

class Decoder {
    Com<IMFTransform> mft;
    int w = 0, h = 0, stride = 0, rows = 0;
    bool bt601 = false;
    LONGLONG clock = 0;
    HMODULE lib = nullptr;
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    HRESULT(WINAPI* newType)(IMFMediaType**) = nullptr;
    HRESULT(WINAPI* newSample)(IMFSample**) = nullptr;
    HRESULT(WINAPI* newBuffer)(DWORD, IMFMediaBuffer**) = nullptr;

    bool pickOutput() {
        for (DWORD i = 0;; i++) {
            Com<IMFMediaType> t;
            if (FAILED(mft->GetOutputAvailableType(0, i, t.put()))) return false;
            GUID sub;
            if (FAILED(t->GetGUID(MF_MT_SUBTYPE, &sub)) || sub != MFVideoFormat_NV12) continue;
            if (FAILED(mft->SetOutputType(0, t.p, 0))) return false;
            UINT64 size = 0;
            t->GetUINT64(MF_MT_FRAME_SIZE, &size);
            w = stride = int(size >> 32), h = rows = int(size & 0xFFFFFFFF);
            UINT32 s = 0;
            if (SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) && int(s) >= w) stride = int(s);
            MFVideoArea area = {};
            if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof area, nullptr)) && area.Area.cx > 0 && area.Area.cx <= w && area.Area.cy <= h && area.Area.cy > 0)
                w = area.Area.cx, h = area.Area.cy;
            w &= ~1, h &= ~1;
            UINT32 matrix = 0;
            bt601 = SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &matrix)) && matrix == MFVideoTransferMatrix_BT601;
            return true;
        }
    }

    void convert(const BYTE* y, DWORD size, Picture& out) {
        if (!w || !h || size < DWORD(stride) * rows * 3 / 2) return;
        out.w = w, out.h = h, out.bt601 = bt601;
        out.px.clear();
        out.nv12.resize(size_t(w) * h * 3 / 2);
        BYTE* to = out.nv12.data();
        for (int j = 0; j < h; j++, to += w) memcpy(to, y + size_t(stride) * j, size_t(w));
        const BYTE* uv = y + size_t(stride) * rows;
        for (int j = 0; j < h / 2; j++, to += w) memcpy(to, uv + size_t(stride) * j, size_t(w));
    }

public:
    bool start() {
        lib = LoadLibraryW(L"mfplat.dll");  // some editions of Windows leave it out
        if (!lib) return false;
        startup = (decltype(startup))(void*)GetProcAddress(lib, "MFStartup");
        newType = (decltype(newType))(void*)GetProcAddress(lib, "MFCreateMediaType");
        newSample = (decltype(newSample))(void*)GetProcAddress(lib, "MFCreateSample");
        newBuffer = (decltype(newBuffer))(void*)GetProcAddress(lib, "MFCreateMemoryBuffer");
        if (!startup || !newType || !newSample || !newBuffer || FAILED(startup(MF_VERSION, 1))) return false;
        return begin();
    }

    bool begin() {  // a fresh decoder, for a recording that starts over
        if (FAILED(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_IMFTransform, (void**)mft.put()))) return false;
        Com<IMFAttributes> a;
        if (SUCCEEDED(mft->GetAttributes(a.put()))) a->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        Com<IMFMediaType> t;
        newType(t.put());
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        if (FAILED(mft->SetInputType(0, t.p, 0))) {
            t->SetUINT64(MF_MT_FRAME_SIZE, UINT64(1280) << 32 | 720);
            if (FAILED(mft->SetInputType(0, t.p, 0))) return false;
        }
        if (!pickOutput()) return false;
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    // One coded picture in, and the newest finished picture out if there is one.
    // Without `want` it only keeps up, which is quicker when newer pictures are already waiting.
    bool feed(const Bytes& data, Picture& out, bool want = true) {
        Com<IMFMediaBuffer> b;
        Com<IMFSample> s;
        if (FAILED(newBuffer(DWORD(data.size()), b.put())) || FAILED(newSample(s.put()))) return false;
        BYTE* p;
        b->Lock(&p, nullptr, nullptr);
        memcpy(p, data.data(), data.size());
        b->Unlock();
        b->SetCurrentLength(DWORD(data.size()));
        s->AddBuffer(b.p);
        s->SetSampleTime(clock);
        s->SetSampleDuration(166667);
        clock += 166667;
        bool got = false;
        if (mft->ProcessInput(0, s.p, 0) == MF_E_NOTACCEPTING) {
            got = drain(out, want);
            mft->ProcessInput(0, s.p, 0);
        }
        return drain(out, want) || got;
    }

private:
    bool drain(Picture& out, bool want) {
        bool got = false;
        for (int guard = 0; guard < 60; guard++) {
            MFT_OUTPUT_STREAM_INFO info = {};
            mft->GetOutputStreamInfo(0, &info);
            MFT_OUTPUT_DATA_BUFFER o = {};
            Com<IMFSample> s;
            Com<IMFMediaBuffer> b;
            if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
                newSample(s.put());
                newBuffer(max(info.cbSize, DWORD(stride * rows * 3 / 2)), b.put());
                s->AddBuffer(b.p);
                o.pSample = s.p;
            }
            DWORD status = 0;
            HRESULT r = mft->ProcessOutput(0, 1, &o, &status);
            if (o.pEvents) o.pEvents->Release();
            if (r == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!pickOutput()) return got;
                continue;
            }
            if (FAILED(r) || !o.pSample) return got;
            Com<IMFMediaBuffer> flat;
            if (want && SUCCEEDED(o.pSample->ConvertToContiguousBuffer(flat.put()))) {
                BYTE* p;
                DWORD n = 0;
                if (SUCCEEDED(flat->Lock(&p, nullptr, &n))) {
                    convert(p, n, out);
                    flat->Unlock();
                    got = out.w > 0;
                }
            }
            if (!s) o.pSample->Release();
        }
        return got;
    }
};

// Cuts the stream into whole coded pictures, which is how the decoder wants it.
class Cutter {
    Bytes buf;
    size_t seen = 0;       // searched this far
    bool picture = false;  // what's waiting holds picture data
public:
    template <class F> void add(const BYTE* p, size_t n, F each) {
        buf.insert(buf.end(), p, p + n);
        size_t i = seen;
        while (i + 5 <= buf.size()) {
            if (buf[i] || buf[i + 1] || buf[i + 2] != 1) { i++; continue; }
            int kind = buf[i + 3] & 31;
            bool slice = kind == 1 || kind == 5;
            size_t at = i && !buf[i - 1] ? i - 1 : i;
            if (picture && ((slice && buf[i + 4] & 0x80) || (kind >= 6 && kind <= 9))) {  // the next picture starts here
                each(Bytes(buf.begin(), buf.begin() + at));
                buf.erase(buf.begin(), buf.begin() + at);
                i -= at;
                picture = false;
            }
            picture |= slice;
            i += 4;
        }
        seen = i;
    }
    bool waiting() const { return picture; }
    template <class F> void flush(F each) {
        if (picture) each(buf);
        buf.clear();
        seen = 0;
        picture = false;
    }
};

// ---------------------------------------------------------------- the connection

class ScreenStream {
public:
    struct Want {
        string ip;
        int port = 5555;
        int quality = 0;     // 0 picks by itself, otherwise 1080 or 720
        bool sound = false;  // the TV goes quiet while its sound plays here
        Bytes helper;        // scrcpy's helper program for the TV
    };
    std::function<void(Picture&&)> onPicture;
    std::function<void(const string&)> onStatus;  // empty once pictures arrive
    std::function<void(const Bytes&)> onSound;

    void start(const Want& w) {
        stop();
        want = w;
        stopping = false;
        worker = std::thread([=] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            timeBeginPeriod(1);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // so a game can't hold it up
            run();
            timeEndPeriod(1);
            CoUninitialize();
        });
    }
    void stop() {
        stopping = true;
        SOCKET s = sock.load();
        if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
        if (worker.joinable()) worker.join();
    }
    ~ScreenStream() { stop(); }

    // Presses an Android key through the open connection, which skips a whole web request.
    // False if that isn't possible right now.
    bool press(int code) {
        std::lock_guard<std::mutex> l(sending);
        if (!control.other || control.closed) return false;
        for (BYTE up = 0; up < 2; up++) {
            BYTE m[14] = {0, up, 0, 0, 0, BYTE(code)};
            control.waiting.insert(control.waiting.end(), m, m + 14);
        }
        flushControl();
        return true;
    }

private:
    struct Message {
        DWORD kind = 0, a = 0, b = 0;
        Bytes data;
    };
    struct Channel {  // one conversation inside the connection
        DWORD id = 0, other = 0;
        bool closed = false, busy = false;
        Bytes waiting;
    };
    struct Unit {
        Bytes data;
        bool restart = false;
    };
    enum : DWORD { CNXN = 0x4e584e43, AUTH = 0x48545541, OPEN = 0x4e45504f, OKAY = 0x59414b4f, CLSE = 0x45534c43, WRTE = 0x45545257, STLS = 0x534c5453 };
    Want want;
    std::thread worker;
    std::atomic<bool> stopping{false};
    std::atomic<SOCKET> sock{INVALID_SOCKET};
    std::mutex sending;
    Channel control;
    AdbKey key;
    Decoder decoder;
    DWORD nextId = 1, most = 4096;

    // Pictures are decoded on a thread of their own, so the TV is never kept waiting for an answer.
    std::mutex unitLock;
    std::condition_variable unitReady;
    std::deque<Unit> units;
    bool unitsEnd = false;
    std::atomic<int> shown{0}, decoded{0};

    void decodeLoop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        for (;;) {
            Unit u;
            bool newest;
            {
                std::unique_lock<std::mutex> l(unitLock);
                unitReady.wait(l, [&] { return unitsEnd || !units.empty(); });
                if (unitsEnd) break;
                u = std::move(units.front());
                units.pop_front();
                newest = units.size() < 2;
            }
            if (u.restart) { decoder.begin(); continue; }
            Picture p;
            decoded++;
            if (!decoder.feed(u.data, p, newest) || !p.w) continue;
            if (!shown++) onStatus("");
            onPicture(std::move(p));
        }
        CoUninitialize();
    }
    void decode(Bytes d, bool restart = false) {
        std::lock_guard<std::mutex> l(unitLock);
        units.push_back({std::move(d), restart});
        unitReady.notify_one();
    }

    bool ready(int ms) {
        fd_set s;
        FD_ZERO(&s);
        FD_SET(sock.load(), &s);
        timeval t = {ms / 1000, (ms % 1000) * 1000};
        return select(0, &s, nullptr, nullptr, &t) > 0;
    }
    bool all(void* to, size_t n, int ms) {
        char* p = (char*)to;
        while (n) {
            if (stopping || !ready(ms)) return false;
            int got = recv(sock, p, int(min(n, size_t(1 << 20))), 0);
            if (got <= 0) return false;
            p += got, n -= size_t(got);
        }
        return true;
    }
    bool read(Message& m, int ms) {
        DWORD h[6];
        if (!all(h, 24, ms) || h[5] != (h[0] ^ 0xFFFFFFFF) || h[3] > (1u << 21)) return false;
        m.kind = h[0], m.a = h[1], m.b = h[2];
        m.data.resize(h[3]);
        return all(m.data.data(), h[3], 8000);
    }
    bool write(DWORD kind, DWORD a, DWORD b, const Bytes& d = {}) {
        std::lock_guard<std::mutex> l(sending);
        return writeNow(kind, a, b, d);
    }
    bool writeNow(DWORD kind, DWORD a, DWORD b, const Bytes& d) {
        DWORD sum = 0;
        for (BYTE c : d) sum += c;
        DWORD h[6] = {kind, a, b, DWORD(d.size()), sum, kind ^ 0xFFFFFFFF};
        Bytes out((BYTE*)h, (BYTE*)h + 24);
        out.insert(out.end(), d.begin(), d.end());
        size_t at = 0;
        while (at < out.size()) {
            int n = send(sock, (char*)out.data() + at, int(out.size() - at), 0);
            if (n <= 0) return false;
            at += size_t(n);
        }
        return true;
    }
    void flushControl() {  // with `sending` held
        if (control.busy || control.waiting.empty() || !control.other) return;
        control.busy = true;
        Bytes d;
        d.swap(control.waiting);
        writeNow(WRTE, control.id, control.other, d);
    }
    static Bytes text(const string& s) {
        Bytes b(s.begin(), s.end());
        b.push_back(0);
        return b;
    }
    bool connectTo(const string& ip, int port) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        sock = s;
        u_long on = 1;
        ioctlsocket(s, FIONBIO, &on);
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = htons(u_short(port));
        to.sin_addr.s_addr = inet_addr(ip.c_str());
        connect(s, (sockaddr*)&to, sizeof to);
        bool ok = false;
        for (int i = 0; i < 40 && !stopping; i++) {
            fd_set w, bad;
            FD_ZERO(&w);
            FD_ZERO(&bad);
            FD_SET(s, &w);
            FD_SET(s, &bad);
            timeval t = {0, 100000};
            if (select(0, nullptr, &w, &bad, &t) <= 0) continue;
            ok = FD_ISSET(s, &w) != 0;
            break;
        }
        on = 0;
        ioctlsocket(s, FIONBIO, &on);
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof one);
        return ok;
    }

    bool greet() {
        if (!key.load()) return onStatus("Windows couldn't make a key for the TV."), false;
        write(CNXN, 0x01000000, 256 * 1024, text("host::"));
        bool signedOnce = false, offered = false;
        for (;;) {
            Message m;
            if (!read(m, offered ? 90000 : 8000)) {
                if (!stopping) onStatus(offered ? "The TV didn't get an answer. Click to try again, then choose Allow on the TV." : "The TV hung up. Click to try again.");
                return false;
            }
            if (m.kind == CNXN) {
                most = max(DWORD(4096), min(m.b, DWORD(256 * 1024)));
                return true;
            }
            if (m.kind == STLS) return onStatus("This TV only allows debugging apps that were paired another way, so its screen can't be shown."), false;
            if (m.kind != AUTH || m.a != 1) continue;
            if (!signedOnce) {
                signedOnce = true;
                write(AUTH, 2, 0, key.sign(m.data));
            } else {
                offered = true;
                write(AUTH, 3, 0, key.publicText());
                onStatus("Look at your TV.\nTick \"Always allow from this computer\",\nthen choose OK.");
            }
        }
    }


    // ------------------------------------------------ the fast way: scrcpy's helper

    static DWORD big(const BYTE* p) { return DWORD(p[0]) << 24 | DWORD(p[1]) << 16 | DWORD(p[2]) << 8 | p[3]; }

    // Opens a channel. False if the TV said there's nothing there, or the connection broke.
    bool openChannel(Channel& c, const string& what) {
        DWORD id = nextId++;
        if (!write(OPEN, id, 0, text(what))) return false;
        for (;;) {
            Message m;
            if (!read(m, 8000)) return false;
            if (m.b != id) { strays.push_back(std::move(m)); continue; }
            if (m.kind == CLSE) return false;
            if (m.kind != OKAY) continue;
            std::lock_guard<std::mutex> l(sending);
            c = Channel();
            c.id = id;
            c.other = m.a;
            return true;
        }
    }
    std::vector<Message> strays;  // meant for another channel while one was being opened

    bool say(Channel& c, const Bytes& d) {  // sends, and waits until the TV has taken it
        for (size_t at = 0; at < d.size(); at += most) {
            if (!write(WRTE, c.id, c.other, Bytes(d.begin() + at, d.begin() + min(d.size(), at + most)))) return false;
            for (;;) {
                Message m;
                if (!read(m, 10000)) return false;
                if (m.b != c.id) continue;
                if (m.kind == OKAY) break;
                if (m.kind == WRTE) heard.insert(heard.end(), m.data.begin(), m.data.end()), write(OKAY, c.id, c.other);
                if (m.kind == CLSE) return false;
            }
        }
        return true;
    }
    Bytes heard;
    bool hear(Channel& c, size_t n) {
        while (heard.size() < n) {
            Message m;
            if (!read(m, 10000)) return false;
            if (m.b != c.id) continue;
            if (m.kind == CLSE) return false;
            if (m.kind == WRTE) heard.insert(heard.end(), m.data.begin(), m.data.end()), write(OKAY, c.id, c.other);
        }
        return true;
    }
    static void part(Bytes& to, const char* name, DWORD n) {
        to.insert(to.end(), name, name + 4);
        to.insert(to.end(), (BYTE*)&n, (BYTE*)&n + 4);
    }

    // Copies the helper to the TV's temporary folder, unless it's already there.
    bool putHelper(const string& path) {
        Channel c;
        heard.clear();
        if (!openChannel(c, "sync:")) return false;
        Bytes d;
        part(d, "STAT", DWORD(path.size()));
        d.insert(d.end(), path.begin(), path.end());
        if (!say(c, d) || !hear(c, 16)) return false;
        DWORD size = *(DWORD*)(heard.data() + 8);
        heard.clear();
        bool ok = true;
        if (size != want.helper.size()) {
            onStatus("Getting the TV ready. This happens once...");
            string to = path + ",33188";
            d.clear();
            part(d, "SEND", DWORD(to.size()));
            d.insert(d.end(), to.begin(), to.end());
            for (size_t at = 0; at < want.helper.size(); at += 65536) {
                size_t n = min(size_t(65536), want.helper.size() - at);
                part(d, "DATA", DWORD(n));
                d.insert(d.end(), want.helper.begin() + at, want.helper.begin() + at + n);
            }
            part(d, "DONE", DWORD(time(nullptr)));
            ok = say(c, d) && hear(c, 8) && !memcmp(heard.data(), "OKAY", 4);
            logLine(ok ? "put the streaming helper on the TV" : "the TV wouldn't take the streaming helper");
        }
        heard.clear();
        write(CLSE, c.id, c.other);
        return ok;
    }

    enum Result { ENDED, SLOW, FAILED };

    Result helper(int height, bool mayDrop) {
        const string path = "/data/local/tmp/fire-tv-remote-5.2.jar";
        strays.clear();
        if (!putHelper(path)) return FAILED;
        unsigned scid = (GetTickCount() * 2654435761u ^ GetCurrentProcessId()) & 0x7FFFFFFF;
        char name[40], cmd[700];
        snprintf(name, sizeof name, "localabstract:scrcpy_%08x", scid);
        snprintf(cmd, sizeof cmd,
                 "exec:CLASSPATH=%s app_process / com.genymobile.scrcpy.Server 5.2 scid=%x log_level=info tunnel_forward=true send_dummy_byte=false "
                 "send_device_meta=false cleanup=false clipboard_autosync=false video_codec=h264 max_size=%d max_fps=60 video_bit_rate=%d audio=%s audio_codec=raw 2>&1",
                 path.c_str(), scid, height * 16 / 9, height > 720 ? 12000000 : height > 540 ? 6000000 : 2500000, want.sound ? "true" : "false");
        Channel server, video, audio;
        if (!openChannel(server, cmd)) return FAILED;
        string said;
        auto overhear = [&] {  // what the helper printed while it was starting
            bool over = false;
            for (auto& m : strays) {
                if (m.b != server.id) continue;
                if (m.kind == WRTE) said.append(m.data.begin(), m.data.end()), write(OKAY, server.id, server.other);
                if (m.kind == CLSE) over = true;
            }
            strays.clear();
            return over;
        };
        bool up = false;
        for (int i = 0; i < 100 && !up && !stopping; i++) {  // it takes a moment to start listening
            up = openChannel(video, name);
            if (!up && overhear()) break;
            if (!up) Sleep(60);
        }
        if (!up || (want.sound && !openChannel(audio, name)) || !openChannel(control, name)) {
            overhear();
            complain(said);
            return FAILED;
        }

        Bytes vb, ab, config;
        bool vHead = false, aHead = false, aOff = false;
        LONGLONG base = LLONG_MAX;
        ULONGLONG began = GetTickCount64(), slowSince = 0, lastLog = began;
        double lagSum = 0, lagMost = 0;
        int count = 0, counted = 0;
        size_t bytes = 0;
        auto onVideo = [&](LONGLONG at) {  // cuts the bytes into the packets the helper sent
            size_t p = 0;
            if (!vHead) {
                if (vb.size() < 4) return;
                vHead = true, p = 4;
            }
            while (vb.size() - p >= 12) {
                const BYTE* h = &vb[p];
                if (h[0] & 0x80) {
                    logLine("version 2: the TV is sending " + std::to_string(big(h + 4)) + "x" + std::to_string(big(h + 8)));
                    p += 12;
                    continue;
                }
                DWORD n = big(h + 8);
                if (vb.size() - p - 12 < n) break;
                Bytes d(vb.begin() + p + 12, vb.begin() + p + 12 + n);
                p += 12 + n;
                if (h[0] & 0x40) { config = std::move(d); continue; }  // goes in front of the next picture
                if (!config.empty()) d.insert(d.begin(), config.begin(), config.end()), config.clear();
                LONGLONG pts = (LONGLONG(big(h) & 0x1FFFFFFF) << 32) | big(h + 4), off = at - pts;
                base = min(base, off);
                double lag = double(off - base) / 1000;  // how much longer than the quickest one it took
                lagSum += lag, lagMost = max(lagMost, lag), count++;
                if (lag < 150) slowSince = 0;
                else if (!slowSince) slowSince = GetTickCount64();
                decode(std::move(d));
            }
            vb.erase(vb.begin(), vb.begin() + p);
        };
        auto onAudio = [&] {
            size_t p = 0;
            if (!aHead) {
                if (ab.size() < 4) return;
                aHead = true, p = 4;
                aOff = big(ab.data()) < 2;
                if (aOff) logLine("this TV can't send its sound (it needs Fire OS 8 or later)");
            }
            while (!aOff && ab.size() - p >= 12) {
                DWORD n = big(&ab[p + 8]);
                if (ab.size() - p - 12 < n) break;
                if (!(ab[p] & 0x40)) onSound(Bytes(ab.begin() + p + 12, ab.begin() + p + 12 + n));
                p += 12 + n;
            }
            ab.erase(ab.begin(), ab.begin() + p);
        };
        LARGE_INTEGER hz, t;
        QueryPerformanceFrequency(&hz);
        std::deque<Message> early(std::make_move_iterator(strays.begin()), std::make_move_iterator(strays.end()));
        strays.clear();
        Result result = ENDED;
        while (!stopping) {
            Message m;
            if (!early.empty()) m = std::move(early.front()), early.pop_front();
            else if (!ready(200)) m.kind = 0;
            else if (!read(m, 8000)) break;
            if (m.kind == WRTE) {
                write(OKAY, m.b, m.a);  // first of all, because the TV sends nothing more until it hears this
                if (m.b == video.id) {
                    QueryPerformanceCounter(&t);
                    bytes += m.data.size();
                    vb.insert(vb.end(), m.data.begin(), m.data.end());
                    onVideo(LONGLONG(double(t.QuadPart) * 1e6 / double(hz.QuadPart)));
                } else if (want.sound && m.b == audio.id) {
                    ab.insert(ab.end(), m.data.begin(), m.data.end());
                    onAudio();
                } else if (m.b == server.id && said.size() < 1500) said.append(m.data.begin(), m.data.end());
            }
            if (m.kind == OKAY && m.b == control.id) {
                std::lock_guard<std::mutex> l(sending);
                control.busy = false;
                flushControl();
            }
            if (m.kind == CLSE && (m.b == video.id || m.b == server.id)) break;
            ULONGLONG n = GetTickCount64();
            if (n - lastLog > (n - began < 60000 ? 10000 : 300000)) {
                double s = double(n - lastLog) / 1000;
                char b[200];
                snprintf(b, sizeof b, "%.0f pictures a second, %.1f megabits, extra delay %.0f ms on average and %.0f at most", (decoded - counted) / s, double(bytes) * 8 / s / 1e6,
                         count ? lagSum / count : 0, lagMost);
                logLine(b);
                lastLog = n, lagSum = lagMost = 0, count = 0, counted = decoded, bytes = 0;
            }
            if (mayDrop && slowSince && n - slowSince > 1500 && n - began > 4000) { result = SLOW; break; }
        }
        {
            std::lock_guard<std::mutex> l(sending);
            control = Channel();
        }
        if (!shown) {
            complain(said);
            return FAILED;
        }
        return result;
    }

    static void complain(string said) {
        for (char& c : said)
            if (c < 32 || c > 126) c = ' ';
        logLine("the streaming helper didn't work: " + said.substr(0, 700));
    }

    // ------------------------------------------------ the older ways

    // Runs a command on the TV and hands over what it prints. False if the connection broke.
    template <class F, class G> bool command(const string& cmd, F data, G idle) {
        DWORD id = nextId++, other = 0;
        write(OPEN, id, 0, text(cmd));
        while (!stopping) {
            if (!ready(80)) { idle(); continue; }
            Message m;
            if (!read(m, 8000)) return false;
            if (m.b != id) continue;  // left over from the one before
            if (m.kind == OKAY) other = m.a;
            if (m.kind == WRTE) {
                write(OKAY, id, m.a);
                data(m.data);
            }
            if (m.kind == CLSE) {
                write(CLSE, id, other);
                return true;
            }
        }
        return false;
    }

    void recorder() {
        for (int empty = 0; !stopping && empty < 2;) {
            Cutter cut;
            string said;
            int before = shown;
            auto show = [&](const Bytes& unit) { decode(unit); };
            // Android stops each recording after three minutes, so another one follows on.
            bool alive = command("exec:screenrecord --output-format=h264 --size 1280x720 --bit-rate 6000000 --time-limit 180 -",
                                 [&](const Bytes& d) {
                                     if (said.size() < 200) said.append(d.begin(), d.begin() + min(d.size(), size_t(200)));
                                     cut.add(d.data(), d.size(), show);
                                 },
                                 [&] { cut.flush(show); });
            if (stopping) return;
            cut.flush(show);
            if (!alive) return;
            Sleep(100);
            if (shown == before) {
                empty++;
                for (char& c : said) if (c < 32 || c > 126) c = ' ';
                logLine("the TV's recorder sent no video: " + said);
            } else empty = 0;
            decode({}, true);
        }
    }

    bool photos() {  // slower, but works where the recorder doesn't
        bool got = false;
        while (!stopping) {
            Bytes png;
            if (!command("exec:screencap -p", [&](const Bytes& d) { png.insert(png.end(), d.begin(), d.end()); }, [] {})) return got;
            HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, png.size() + 1);
            memcpy(GlobalLock(g), png.data(), png.size());
            GlobalUnlock(g);
            IStream* s = nullptr;
            CreateStreamOnHGlobal(g, TRUE, &s);
            {
                Gdiplus::Bitmap b(s);
                Picture p;
                p.w = int(b.GetWidth()), p.h = int(b.GetHeight());
                if (b.GetLastStatus() != Gdiplus::Ok || !p.w) { s->Release(); return got; }
                p.px.resize(size_t(p.w) * p.h);
                Gdiplus::BitmapData d = {};
                d.Width = UINT(p.w), d.Height = UINT(p.h), d.Stride = p.w * 4, d.PixelFormat = PixelFormat32bppRGB, d.Scan0 = p.px.data();
                Gdiplus::Rect r(0, 0, p.w, p.h);
                b.LockBits(&r, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeUserInputBuf, PixelFormat32bppRGB, &d);
                b.UnlockBits(&d);
                if (!got) onStatus("");
                got = true;
                onPicture(std::move(p));
            }
            s->Release();
        }
        return got;
    }

    bool reach() {
        if (!connectTo(want.ip, want.port)) {
            if (!stopping)
                onStatus("The TV isn't sharing its screen yet.\n\nOn the TV, open Settings > My Fire TV > About and\nclick the name of the stick 7 times.\n"
                         "Go back, open Developer options and turn on ADB debugging.\n\nThen click here to try again.");
            return false;
        }
        return greet();
    }
    void hangUp() {
        SOCKET s = sock.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) closesocket(s);
    }

    void run() {
        onStatus("Connecting to the TV's screen...");
        shown = decoded = 0;
        unitsEnd = false;
        units.clear();
        if (!reach()) return hangUp();
        logLine("connected to the TV's screen");
        onStatus("Waiting for a picture...");
        bool any = false;
        if (decoder.start()) {
            std::thread d([this] { decodeLoop(); });
            int height = want.quality ? want.quality : 720;  // a stick turns out smaller pictures sooner
            Result r = ENDED;
            for (int drops = 0; !stopping;) {
                ULONGLONG began = GetTickCount64();
                r = helper(height, !want.quality && height > 540);
                if (r == FAILED && !shown) break;
                if (r == SLOW) {
                    height = height > 720 ? 720 : 540;
                    logLine("the network or the TV can't keep up, so switching to " + std::to_string(height) + "p");
                } else {  // it was working and then stopped, so pick it up again
                    if (GetTickCount64() - began > 20000) drops = 0;
                    if (++drops > 4 || stopping) break;
                    logLine("the picture stopped, so connecting again");
                    Sleep(400u * DWORD(drops));
                }
                hangUp();
                if (stopping || !reach()) break;
                decode({}, true);
            }
            if (r == FAILED && !shown && !stopping) {
                hangUp();
                if (reach()) recorder();
            }
            any = shown > 0;
            {
                std::lock_guard<std::mutex> l(unitLock);
                unitsEnd = true;
                unitReady.notify_one();
            }
            d.join();
        } else logLine("Windows has no H.264 decoder here, so using photos");
        if (!any && !stopping) {
            logLine("showing photos instead of video");
            any = photos();
        }
        if (!stopping) onStatus(any ? "The TV's screen stopped. Click to try again." : "The TV wouldn't send its screen. Click to try again.");
        hangUp();
    }
};
