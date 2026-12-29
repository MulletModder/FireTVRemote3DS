// Fire TV Remote: a small remote that floats above other windows, with global hotkeys
// and a window that shows the TV's own screen.
#ifndef UNICODE
#define UNICODE
#endif
#include "common.h"
#include "firetv.h"
#include "screen.h"
#include "video.h"
#include "relay3ds.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <cmath>
using namespace Gdiplus;

Settings g_set;
static HINSTANCE g_inst;
static HWND g_wnd, g_view, g_edit;
static HICON g_icon;
static UINT g_showMsg, g_taskbarMsg;
static float g_dpi = 1;
static const UINT WM_TRAY = WM_APP + 1, WM_CALL = WM_APP + 2, WM_FRAME = WM_APP + 3;
static const float NOTE_H = 78;  // room for a message, in unscaled pixels
static const float BW = 240, BH = 452;  // the remote is drawn at this size, then scaled to the window

// ---------------------------------------------------------------- work off the window's thread

static void onUi(std::function<void()> f) {
    auto* p = new std::function<void()>(std::move(f));
    if (!PostMessageW(g_wnd, WM_CALL, 0, (LPARAM)p)) delete p;
}

static class Worker {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void(FireTv&)>> jobs;

public:
    void start() {
        std::thread([this] {
            FireTv tv;
            for (;;) {
                std::unique_lock<std::mutex> l(m);
                cv.wait(l, [&] { return !jobs.empty(); });
                auto job = std::move(jobs.front());
                jobs.pop_front();
                l.unlock();
                job(tv);
            }
        }).detach();
    }
    // Presses are dropped while two wait, so a slow TV never replays a pile of old ones.
    void add(std::function<void(FireTv&)> job, bool press = false) {
        std::lock_guard<std::mutex> l(m);
        if (press && jobs.size() >= 2) return;
        jobs.push_back(std::move(job));
        cv.notify_one();
    }
} g_worker;

// ---------------------------------------------------------------- state

enum Mode { SETUP, PIN, REMOTE };
static Mode g_mode = SETUP;
static bool g_busy, g_typing;
static wstring g_note;  // what the setup page says, or what went wrong on the remote
static bool g_noteBad;
static std::vector<FoundTv> g_found;
static std::vector<App> g_apps;
static int g_hot = -1, g_down = -1;

static ScreenStream* g_stream;  // the TV's screen, while it's open

static void redraw() { InvalidateRect(g_wnd, nullptr, FALSE); }
static void layoutEdit();
static void setMode(Mode m);
static void showViewer();
static void listApps();

static void note(const string& s, bool bad) {
    g_note = wide(s);
    g_noteBad = bad;
    redraw();
}

// Runs something on the TV, then `after` here. Problems end up on the remote.
static void ask(std::function<void(FireTv&)> job, std::function<void()> after = nullptr, bool press = false) {
    g_worker.add([=](FireTv& tv) {
        try {
            job(tv);
            onUi([=] {
                if (g_mode == REMOTE && g_noteBad) note("", false);
                if (after) after();
            });
        } catch (const TvError& e) {
            logLine(e.text);
            onUi([=] {
                g_busy = false;
                note(e.text, true);
                if (e.unpaired && g_mode == REMOTE) {
                    g_set.set({{"token", ""}});
                    setMode(SETUP);
                }
            });
        }
    }, press);
}

static void press(const char* what) {
    if (g_set.get("token").empty()) return;
    string b = what;
    if (g_stream) {  // the open screen connection is quicker for these
        static const std::pair<const char*, int> codes[] = {{"dpad_up", 19}, {"dpad_down", 20}, {"dpad_left", 21}, {"dpad_right", 22}, {"select", 23}, {"back", 4},
                                                            {"home", 3}, {"menu", 82}, {"play_pause", 85}, {"rewind", 89}, {"fast_forward", 90}};
        for (auto& c : codes)
            if (b == c.first && g_stream->press(c.second)) return;
    }
    ask([b](FireTv& tv) { tv.press(b); }, nullptr, true);
}

static void find() {
    if (g_busy) return;
    g_busy = true;
    g_found.clear();
    note("Looking for your Fire TV...", false);
    g_worker.add([](FireTv& tv) {
        auto list = tv.find();
        onUi([list] {
            g_busy = false;
            g_found = list;
            note(list.empty() ? "No Fire TV found. Turn it on, or type its address below. It's in Settings > My Fire TV > About > Network."
                              : "Choose yours:", false);
            layoutEdit();
        });
    });
}

static void choose(FoundTv t) {
    if (g_busy) return;
    if (!validAddress(t.ip)) return note("An address looks like 192.168.1.50.", true);
    g_busy = true;
    note("Asking the TV for a PIN...", false);
    ask([t](FireTv& tv) { tv.choose(t); }, [] {
        g_busy = false;
        setMode(PIN);
        note("Type the PIN that's on your TV:", false);
    });
}

static wstring editText() {
    wchar_t b[600] = L"";
    GetWindowTextW(g_edit, b, 599);
    return b;
}

static void submit() {  // Enter in the text box
    string t = narrow(editText());
    if (g_mode == SETUP) return choose({t, "Fire TV", "", ""});
    if (t.empty()) return;
    if (g_mode == PIN) {
        if (g_busy) return;
        g_busy = true;
        ask([t](FireTv& tv) { tv.pin(t); }, [] {
            g_busy = false;
            setMode(REMOTE);
            listApps();
        });
    } else {
        SetWindowTextW(g_edit, L"");
        ask([t](FireTv& tv) { tv.type(t); });
    }
}

// ---------------------------------------------------------------- hotkeys, start-up entry

struct Key {
    const char* what;
    UINT vk;
    const wchar_t* name;
    const wchar_t* shown;
};
static const Key KEYS[] = {
    {"dpad_up", VK_UP, L"Up", L"Up"}, {"dpad_down", VK_DOWN, L"Down", L"Down"}, {"dpad_left", VK_LEFT, L"Left", L"Left"},
    {"dpad_right", VK_RIGHT, L"Right", L"Right"}, {"select", VK_RETURN, L"Enter", L"OK"}, {"back", VK_BACK, L"Backspace", L"Back"},
    {"home", VK_HOME, L"Home", L"Home"}, {"menu", VK_INSERT, L"Insert", L"Menu"}, {"play_pause", 'P', L"P", L"Play or pause"},
    {"rewind", VK_OEM_COMMA, L",", L"Rewind"}, {"fast_forward", VK_OEM_PERIOD, L".", L"Fast forward"},
    {"volume_up", VK_PRIOR, L"Page Up", L"Volume up"}, {"volume_down", VK_NEXT, L"Page Down", L"Volume down"}, {"mute", VK_END, L"End", L"Mute"}};
static bool g_keyOk[14];

static void setHotkeys() {
    bool on = g_set.num("hotkeys", 1) != 0;
    int bad = 0;
    for (int i = 0; i < 14; i++) {
        UnregisterHotKey(g_wnd, i + 1);
        g_keyOk[i] = on && RegisterHotKey(g_wnd, i + 1, MOD_CONTROL | MOD_ALT, KEYS[i].vk);
        bad += on && !g_keyOk[i];
    }
    if (bad) logLine(std::to_string(bad) + " hotkeys are used by another program");
}

static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static wstring runCommand() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return L"\"" + wstring(p) + L"\" --signin";
}

static bool startsWithWindows() {
    wchar_t v[600] = L"";
    DWORD n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"FireTVRemoteApp", RRF_RT_REG_SZ, nullptr, v, &n) == ERROR_SUCCESS && runCommand() == v;
}

static void setStart(bool on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)) return;
    wstring c = runCommand();
    if (on) {
        RegSetValueExW(k, L"FireTVRemoteApp", 0, REG_SZ, (BYTE*)c.c_str(), DWORD(c.size() * 2 + 2));
        for (const wchar_t* old : {L"FireTVPopout", L"FireTVRemote"}) RegDeleteValueW(k, old);  // the Python versions of this program
    } else RegDeleteValueW(k, L"FireTVRemoteApp");
    RegCloseKey(k);
}

// The Python versions hold the same hotkeys, so they're asked to stop the way their own Stop button does it.
static void retireOlder() {
    std::thread([] {
        Http http;
        bool any = false;
        for (int port : {47814, 47813}) {
            string who = http.send(L"GET", "127.0.0.1", port, false, "/api/ping", L"", "", 1500, 1500).body;
            if (who.find("firetv-popout-remote") == string::npos && who.find("firetv-remote-pc") == string::npos) continue;
            http.send(L"POST", "127.0.0.1", port, false, "/api/quit", L"X-Fire-TV-Remote: 1", "{}", 1500, 3000);
            any = true;
        }
        if (!any) return;
        logLine("closed the older Python remote");
        Sleep(1500);
        onUi(setHotkeys);
    }).detach();
}

// ---------------------------------------------------------------- the remote's buttons

enum Icon { I_POWER, I_SCREEN, I_KEYS, I_MORE, I_UP, I_DOWN, I_LEFT, I_RIGHT, I_OK, I_BACK, I_HOME, I_MENU, I_REW, I_PLAY, I_FF, I_VDOWN, I_MUTE, I_VUP, I_CLOSE };
struct Button {
    Icon icon;
    float x, y, r;
    const char* what;  // null for the ones that act on this PC
    bool repeats;
    const wchar_t* tip;
};
static const Button BUTTONS[] = {
    {I_POWER, 36, 58, 21, "power", false, L"Power"},
    {I_SCREEN, 92, 58, 21, nullptr, false, L"Show the TV's screen"},
    {I_KEYS, 148, 58, 21, nullptr, false, L"Type on the TV"},
    {I_MORE, 204, 58, 21, nullptr, false, L"Apps and settings"},
    {I_UP, 120, 122, 0, "dpad_up", true, L""},
    {I_DOWN, 120, 262, 0, "dpad_down", true, L""},
    {I_LEFT, 50, 192, 0, "dpad_left", true, L""},
    {I_RIGHT, 190, 192, 0, "dpad_right", true, L""},
    {I_OK, 120, 192, 42, "select", false, L""},
    {I_BACK, 46, 318, 24, "back", false, L"Back"},
    {I_HOME, 120, 318, 24, "home", false, L"Home"},
    {I_MENU, 194, 318, 24, "menu", false, L"Menu"},
    {I_REW, 46, 370, 24, "rewind", true, L"Rewind"},
    {I_PLAY, 120, 370, 24, "play_pause", false, L"Play or pause"},
    {I_FF, 194, 370, 24, "fast_forward", true, L"Fast forward"},
    {I_VDOWN, 46, 422, 24, "volume_down", true, L"Volume down"},
    {I_MUTE, 120, 422, 24, "mute", false, L"Mute"},
    {I_VUP, 194, 422, 24, "volume_up", true, L"Volume up"},
};
static const int NBUTTONS = 18, HIT_CLOSE = 100, HIT_FIND = 101, HIT_GO = 102, HIT_BACK = 103, HIT_TV = 110;

static SIZE clientSize() {
    RECT r;
    GetClientRect(g_wnd, &r);
    return {r.right, r.bottom};
}

struct Fit { float k, x, y; };
static Fit fit() {
    SIZE s = clientSize();
    float k = min(s.cx / BW, s.cy / BH);
    return {k, (s.cx - BW * k) / 2, (s.cy - BH * k) / 2};
}

// The setup pages use normal text sizes, so they lay out in real pixels.
static int shownTvs() { return min(3, int(g_found.size())); }
static float setupY(int row) {
    int top = g_mode == SETUP && shownTvs() > 1 ? (shownTvs() == 2 ? 134 : 100) : 174;  // more TVs need more room
    return (top + row * 42) * g_dpi;
}
static RectF setupRow(int row) { return RectF(12 * g_dpi, setupY(row), clientSize().cx - 24 * g_dpi, 34 * g_dpi); }
static int editRow() { return g_mode == PIN ? 0 : 1 + shownTvs(); }

static int hitTest(int x, int y) {
    SIZE s = clientSize();
    float strip = 28 * (g_mode == REMOTE ? fit().k : g_dpi);
    if (x > s.cx - strip * 1.2f && y < strip) return HIT_CLOSE;
    if (g_mode != REMOTE) {
        auto in = [&](RectF r) { return r.Contains(float(x), float(y)) != 0; };
        if (g_mode == SETUP) {
            if (in(setupRow(0))) return HIT_FIND;
            for (int i = 0; i < shownTvs(); i++)
                if (in(setupRow(1 + i))) return HIT_TV + i;
        }
        if (in(setupRow(editRow() + 1))) return HIT_GO;
        if (g_mode == PIN && in(setupRow(2))) return HIT_BACK;
        return -1;
    }
    if (g_note.size() && y > s.cy - NOTE_H * g_dpi) return -1;
    Fit f = fit();
    float px = (x - f.x) / f.k, py = (y - f.y) / f.k;
    float dx = px - 120, dy = py - 192, d = hypotf(dx, dy);
    if (d < 98) return d < 43 ? I_OK : fabsf(dx) > fabsf(dy) ? (dx < 0 ? I_LEFT : I_RIGHT) : (dy < 0 ? I_UP : I_DOWN);
    for (int i = 0; i < NBUTTONS; i++)
        if (BUTTONS[i].r && hypotf(px - BUTTONS[i].x, py - BUTTONS[i].y) < BUTTONS[i].r + 3) return i;
    return -1;
}

static void drawIcon(Graphics& g, Icon i, float x, float y, Color c) {
    Pen p(c, 2.3f);
    p.SetStartCap(LineCapRound), p.SetEndCap(LineCapRound), p.SetLineJoin(LineJoinRound);
    SolidBrush b(c);
    auto line = [&](std::initializer_list<PointF> l) {
        std::vector<PointF> v;
        for (PointF q : l) v.push_back(PointF(q.X + x, q.Y + y));
        g.DrawLines(&p, v.data(), INT(v.size()));
    };
    auto shape = [&](std::initializer_list<PointF> l) {
        std::vector<PointF> v;
        for (PointF q : l) v.push_back(PointF(q.X + x, q.Y + y));
        g.FillPolygon(&b, v.data(), INT(v.size()));
    };
    auto speaker = [&](float o) { shape({{o - 9, -3}, {o - 5, -3}, {o, -8}, {o, 8}, {o - 5, 3}, {o - 9, 3}}); };
    switch (i) {
    case I_POWER: g.DrawArc(&p, x - 8, y - 7, 16.f, 16.f, -55, 290); line({{0, -10}, {0, -1}}); break;
    case I_SCREEN: line({{-10, -8}, {10, -8}, {10, 5}, {-10, 5}, {-10, -8}}); line({{-5, 10}, {5, 10}}); shape({{-3, -5}, {4, -1.5f}, {-3, 2}}); break;
    case I_KEYS:
        line({{-11, -7}, {11, -7}, {11, 7}, {-11, 7}, {-11, -7}});
        for (float q : {-6.f, -2.f, 2.f, 6.f}) g.FillEllipse(&b, x + q - 1.2f, y - 3.6f, 2.4f, 2.4f);
        line({{-5, 3}, {5, 3}});
        break;
    case I_MORE: for (float q : {-7.f, 0.f, 7.f}) g.FillEllipse(&b, x + q - 2.2f, y - 2.2f, 4.4f, 4.4f); break;
    case I_UP: line({{-7, 3}, {0, -4}, {7, 3}}); break;
    case I_DOWN: line({{-7, -3}, {0, 4}, {7, -3}}); break;
    case I_LEFT: line({{3, -7}, {-4, 0}, {3, 7}}); break;
    case I_RIGHT: line({{-3, -7}, {4, 0}, {-3, 7}}); break;
    case I_BACK: line({{-4, -8}, {-10, -2}, {-4, 4}}); g.DrawArc(&p, x - 3, y - 2, 12.f, 10.f, -90, 180); line({{-10, -2}, {3, -2}}); line({{3, 8}, {-3, 8}}); break;
    case I_HOME: line({{-10, 0}, {0, -9}, {10, 0}}); line({{-7, -1}, {-7, 9}, {7, 9}, {7, -1}}); break;
    case I_MENU: for (float q : {-6.f, 0.f, 6.f}) line({{-9, q}, {9, q}}); break;
    case I_REW: shape({{0, -7}, {-10, 0}, {0, 7}}); shape({{10, -7}, {0, 0}, {10, 7}}); break;
    case I_FF: shape({{0, -7}, {10, 0}, {0, 7}}); shape({{-10, -7}, {0, 0}, {-10, 7}}); break;
    case I_PLAY: shape({{-10, -8}, {1, 0}, {-10, 8}}); shape({{4, -7}, {6.5f, -7}, {6.5f, 7}, {4, 7}}); shape({{9, -7}, {11.5f, -7}, {11.5f, 7}, {9, 7}}); break;
    case I_VDOWN: speaker(-1); line({{5, 0}, {12, 0}}); break;
    case I_VUP: speaker(-1); line({{5, 0}, {12, 0}}); line({{8.5f, -3.5f}, {8.5f, 3.5f}}); break;
    case I_MUTE: speaker(-1); line({{5, -3.5f}, {12, 3.5f}}); line({{12, -3.5f}, {5, 3.5f}}); break;
    case I_CLOSE: line({{-5, -5}, {5, 5}}); line({{5, -5}, {-5, 5}}); break;
    case I_OK: break;
    }
}

static void drawWords(Graphics& g, const wstring& s, RectF r, float px, Color c, bool bold = false, StringAlignment across = StringAlignmentNear,
                      StringAlignment down = StringAlignmentNear, bool oneLine = false) {
    FontFamily fam(L"Segoe UI");
    Font f(fam.IsAvailable() ? &fam : FontFamily::GenericSansSerif(), px, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(across), sf.SetLineAlignment(down), sf.SetTrimming(StringTrimmingEllipsisCharacter);
    if (oneLine) sf.SetFormatFlags(StringFormatFlagsNoWrap);
    SolidBrush b(c);
    g.DrawString(s.c_str(), INT(s.size()), &f, r, &sf, &b);
}

static void roundRect(GraphicsPath& p, RectF r, float d) {
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
}

static const Color INK(255, 236, 241, 239), SOFT(255, 160, 173, 178), AMBER(255, 255, 181, 74), KEYTOP(255, 50, 59, 65), BAD(255, 255, 138, 122);

static void drawRemote(Graphics& g) {
    Fit f = fit();
    g.TranslateTransform(f.x, f.y);
    g.ScaleTransform(f.k, f.k);
    SolidBrush lamp(g_noteBad ? BAD : AMBER);
    g.FillEllipse(&lamp, 13.f, 11.f, 7.f, 7.f);
    drawWords(g, wide(g_set.get("name", "Fire TV")), RectF(26, 5, 180, 20), 13, SOFT, false, StringAlignmentNear, StringAlignmentCenter, true);
    drawIcon(g, I_CLOSE, 224, 15, g_hot == HIT_CLOSE ? INK : SOFT);
    auto top = [&](int i) { return g_down == i ? Color(255, 28, 34, 38) : g_hot == i ? Color(255, 68, 80, 87) : KEYTOP; };
    // the ring: four quarters, each lights up by itself
    SolidBrush dark(Color(255, 20, 25, 28));
    g.FillEllipse(&dark, 21.f, 93.f, 198.f, 198.f);
    const float start[] = {225, 45, 135, -45};
    for (int i = I_UP; i <= I_RIGHT; i++) {
        SolidBrush b(top(i));
        g.FillPie(&b, 24.f, 96.f, 192.f, 192.f, start[i - I_UP], 90);
    }
    g.FillEllipse(&dark, 74.f, 146.f, 92.f, 92.f);
    for (int i = 0; i < NBUTTONS; i++) {
        const Button& b = BUTTONS[i];
        if (b.r) {
            bool lit = (i == I_SCREEN && g_view) || (i == I_KEYS && g_typing);
            SolidBrush br(lit ? AMBER : top(i));
            g.FillEllipse(&br, b.x - b.r, b.y - b.r, 2 * b.r, 2 * b.r);
            drawIcon(g, b.icon, b.x, b.y, lit ? Color(255, 28, 20, 8) : i == I_POWER ? BAD : INK);
        } else drawIcon(g, b.icon, b.x, b.y, INK);
    }
    drawWords(g, L"OK", RectF(78, 150, 84, 84), 19, INK, true, StringAlignmentCenter, StringAlignmentCenter);
    g.ResetTransform();
    SIZE s = clientSize();
    if (g_typing || g_note.size()) {
        float h = (g_typing && g_note.empty() ? 62 : NOTE_H) * g_dpi;
        SolidBrush b(Color(255, 16, 20, 22)), edge(g_note.size() ? BAD : AMBER);
        g.FillRectangle(&b, 0.f, s.cy - h, float(s.cx), h);
        g.FillRectangle(&edge, 0.f, s.cy - h, float(s.cx), 2 * g_dpi);
        if (g_note.size()) drawWords(g, g_note, RectF(8 * g_dpi, s.cy - h + 6 * g_dpi, s.cx - 16 * g_dpi, h - 8 * g_dpi), 11.5f * g_dpi, INK);
        else drawWords(g, L"Type, then press Enter", RectF(8 * g_dpi, s.cy - h + 6 * g_dpi, s.cx - 16 * g_dpi, 18 * g_dpi), 11.5f * g_dpi, SOFT);
    }
}

static void drawSetup(Graphics& g) {
    SIZE s = clientSize();
    drawIcon(g, I_CLOSE, s.cx - 16 * g_dpi, 15 * g_dpi, g_hot == HIT_CLOSE ? INK : SOFT);
    drawWords(g, g_mode == PIN ? L"Enter the PIN" : L"Connect your Fire TV", RectF(12 * g_dpi, 30 * g_dpi, s.cx - 20 * g_dpi, 44 * g_dpi), 16 * g_dpi, INK, true);
    wstring t = g_note.empty() ? L"Turn the TV on first. It needs to be on the same network as this PC." : g_note;
    drawWords(g, t, RectF(12 * g_dpi, 78 * g_dpi, s.cx - 20 * g_dpi, 94 * g_dpi), 12.5f * g_dpi, g_noteBad ? BAD : SOFT);
    auto row = [&](int n, int id, const wstring& text, bool main) {
        GraphicsPath p;
        roundRect(p, setupRow(n), 12 * g_dpi);
        bool hot = g_hot == id && !g_busy;
        SolidBrush b(main ? (hot ? Color(255, 255, 200, 120) : AMBER) : hot ? Color(255, 68, 80, 87) : KEYTOP);
        g.FillPath(&b, &p);
        RectF r = setupRow(n);
        r.Inflate(-8 * g_dpi, 0);
        drawWords(g, text, r, 13 * g_dpi, main ? Color(255, 28, 20, 8) : INK, main, StringAlignmentCenter, StringAlignmentCenter, true);
    };
    if (g_mode == SETUP) {
        row(0, HIT_FIND, g_busy ? L"Working..." : L"Find my Fire TV", g_found.empty());
        for (int i = 0; i < shownTvs(); i++) row(1 + i, HIT_TV + i, wide(g_found[size_t(i)].name), true);
        row(editRow() + 1, HIT_GO, L"Use this address", false);
    } else {
        row(1, HIT_GO, g_busy ? L"Working..." : L"Connect", true);
        row(2, HIT_BACK, L"Start over", false);
    }
}

static void paint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    SIZE s = clientSize();
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, s.cx, s.cy);
    HGDIOBJ old = SelectObject(mem, bmp);
    {
        Graphics g(mem);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        LinearGradientBrush back(PointF(0, 0), PointF(float(s.cx), float(s.cy)), Color(255, 41, 49, 54), Color(255, 24, 29, 32));
        g.FillRectangle(&back, 0, 0, INT(s.cx), INT(s.cy));
        if (g_mode == REMOTE) drawRemote(g);
        else drawSetup(g);
    }
    BitBlt(dc, 0, 0, s.cx, s.cy, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
}

// ---------------------------------------------------------------- the text box

static WNDPROC g_editWas;

static LRESULT CALLBACK editProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CHAR && (w == 13 || w == 27)) return 0;
    if (m == WM_KEYDOWN && w == VK_RETURN) { submit(); return 0; }
    if (m == WM_KEYDOWN && w == VK_ESCAPE && g_mode == REMOTE) { g_typing = false; layoutEdit(); redraw(); return 0; }
    return CallWindowProcW(g_editWas, h, m, w, l);
}

// Clicks on the remote don't take the keyboard from a game, except while there's something to type.
static void takeKeyboard(bool on) {
    LONG_PTR ex = GetWindowLongPtrW(g_wnd, GWL_EXSTYLE);
    SetWindowLongPtrW(g_wnd, GWL_EXSTYLE, on ? ex & ~WS_EX_NOACTIVATE : ex | WS_EX_NOACTIVATE);
}

static void layoutEdit() {
    bool show = g_mode != REMOTE || (g_typing && g_note.empty());
    SIZE s = clientSize();
    static HFONT font;
    static float fontDpi;
    if (!font || fontDpi != g_dpi) {
        if (font) DeleteObject(font);
        font = CreateFontW(-int(15 * g_dpi), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        fontDpi = g_dpi;
        SendMessageW(g_edit, WM_SETFONT, (WPARAM)font, TRUE);
    }
    int h = int(24 * g_dpi);
    if (g_mode == REMOTE) MoveWindow(g_edit, int(8 * g_dpi), int(s.cy - 34 * g_dpi), int(s.cx - 16 * g_dpi), h, TRUE);
    else {
        RectF r = setupRow(editRow());
        MoveWindow(g_edit, int(r.X), int(r.Y + 5 * g_dpi), int(r.Width), h, TRUE);
    }
    ShowWindow(g_edit, show ? SW_SHOWNA : SW_HIDE);
}

static void setMode(Mode m) {
    g_mode = m;
    g_typing = false;
    g_hot = g_down = -1;
    if (m == REMOTE) g_note.clear(), g_noteBad = false;
    if (m == SETUP) g_found.clear();
    SetWindowTextW(g_edit, L"");
    SendMessageW(g_edit, EM_LIMITTEXT, m == PIN ? 8 : m == SETUP ? 15 : 500, 0);
    SendMessageW(g_edit, EM_SETCUEBANNER, TRUE, (LPARAM)(m == PIN ? L"PIN" : m == SETUP ? L"192.168.1.50" : L""));
    takeKeyboard(m != REMOTE);
    layoutEdit();
    if (m != REMOTE && GetForegroundWindow() == g_wnd) SetFocus(g_edit);
    redraw();
}

static void startTyping(bool on) {
    g_typing = on;
    if (on) g_note.clear(), g_noteBad = false;
    takeKeyboard(on);
    layoutEdit();
    if (on) SetForegroundWindow(g_wnd), SetFocus(g_edit);
    redraw();
}

// ---------------------------------------------------------------- staying on top

static bool onTop() { return g_set.num("on_top", 1) != 0; }

static bool screenOnTop() { return g_set.num("screen_top", 1) != 0; }

// Puts a window back above the rest if something has covered it.
static void raise(HWND me_) {
    if (IsIconic(me_)) return;
    RECT me, r, x;
    GetWindowRect(me_, &me);
    bool covered = !(GetWindowLongPtrW(me_, GWL_EXSTYLE) & WS_EX_TOPMOST);
    int guard = 0;
    for (HWND h = GetWindow(me_, GW_HWNDPREV); h && !covered && guard++ < 300; h = GetWindow(h, GW_HWNDPREV)) {
        if (h == g_wnd) continue;  // the remote may sit over the TV's screen
        wchar_t t[4] = L"";
        InternalGetWindowText(h, t, 4);  // menus and tooltips have no title, and those may cover it
        if (!t[0] || !IsWindowVisible(h) || IsIconic(h) || !GetWindowRect(h, &r) || !IntersectRect(&x, &r, &me)) continue;
        DWORD hidden = 0;
        DwmGetWindowAttribute(h, 14, &hidden, sizeof hidden);
        covered = !hidden;
    }
    if (covered) SetWindowPos(me_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void keepOnTop() {
    if (g_view && screenOnTop()) raise(g_view);
    if (onTop() && IsWindowVisible(g_wnd)) raise(g_wnd);
}

static void savePlace() {
    RECT r;
    GetWindowRect(g_wnd, &r);
    g_set.set({{"x", std::to_string(r.left)}, {"y", std::to_string(r.top)}, {"w", std::to_string(r.right - r.left)}});
}

static void sizeTo(int x, int y, int w) {
    w = max(int(130 * g_dpi), min(w, int(620 * g_dpi)));
    if (g_mode != REMOTE) w = max(w, int(170 * g_dpi));
    SetWindowPos(g_wnd, nullptr, x, y, w, int(w * BH / BW), SWP_NOZORDER | SWP_NOACTIVATE);
}

static void showRemote() {
    ShowWindow(g_wnd, SW_SHOWNA);
    SetWindowPos(g_wnd, onTop() ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (g_mode != REMOTE) SetForegroundWindow(g_wnd), SetFocus(g_edit);
}

// ---------------------------------------------------------------- menus

static void tray(DWORD what, const wchar_t* tip = nullptr) {
    NOTIFYICONDATAW n = {};
    n.cbSize = sizeof n;
    n.hWnd = g_wnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | (tip ? NIF_INFO : 0);
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = g_icon;
    lstrcpynW(n.szTip, L"Fire TV Remote", 60);
    if (tip) lstrcpynW(n.szInfo, tip, 250), lstrcpynW(n.szInfoTitle, L"Fire TV Remote", 60);
    Shell_NotifyIconW(what, &n);
}

static void hideRemote() {
    ShowWindow(g_wnd, SW_HIDE);
    if (g_set.num("told", 0)) return;
    g_set.set({{"told", "1"}});
    tray(NIM_MODIFY, L"Still running here, so the hotkeys work. Click this icon to bring the remote back, or right-click it to quit.");
}

static void listApps() {
    if (g_set.get("token").empty()) return;
    ask([](FireTv& tv) {
        auto a = tv.apps();
        onUi([a] { g_apps = a; });
    });
}

static void menu() {
    enum { SHOW = 1, SCREEN, TYPE, SLEEP, TOP, HOT, START, OTHER, QUIT, REFRESH, KEYSTART = 50, APPSTART = 100 };
    HMENU m = CreatePopupMenu(), apps = CreatePopupMenu(), keys = CreatePopupMenu();
    bool paired = g_mode == REMOTE;
    if (!IsWindowVisible(g_wnd)) AppendMenuW(m, MF_STRING, SHOW, L"Show the remote");
    if (paired) {
        for (size_t i = 0; i < g_apps.size() && i < 300; i++) {
            wstring n;
            for (wchar_t c : wide(g_apps[i].name)) n += c == L'&' ? wstring(L"&&") : wstring(1, c);
            AppendMenuW(apps, MF_STRING | (i && i % 28 == 0 ? MF_MENUBARBREAK : 0), APPSTART + i, n.c_str());
        }
        AppendMenuW(apps, MF_STRING, REFRESH, g_apps.empty() ? L"Get the list from the TV" : L"Refresh this list");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)apps, L"Open an app on the TV");
        AppendMenuW(m, MF_STRING | (g_view ? MF_CHECKED : 0), SCREEN, L"TV's screen on this PC");
        AppendMenuW(m, MF_STRING, TYPE, L"Type on the TV...");
        AppendMenuW(m, MF_STRING, SLEEP, L"Put the TV to sleep");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    bool hot = g_set.num("hotkeys", 1) != 0;
    AppendMenuW(keys, MF_STRING | (hot ? MF_CHECKED : 0), HOT, L"Hotkeys on");
    AppendMenuW(keys, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < 14; i++)
        AppendMenuW(keys, MF_STRING | (g_keyOk[i] && paired ? 0 : MF_GRAYED), KEYSTART + i,
                    (wstring(KEYS[i].shown) + L"\tCtrl+Alt+" + KEYS[i].name + (hot && !g_keyOk[i] ? L" (used by another app)" : L"")).c_str());
    AppendMenuW(m, MF_POPUP, (UINT_PTR)keys, L"Hotkeys");
    AppendMenuW(m, MF_STRING | (onTop() ? MF_CHECKED : 0), TOP, L"Always on top");
    AppendMenuW(m, MF_STRING | (startsWithWindows() ? MF_CHECKED : 0), START, L"Start with Windows");
    if (paired) AppendMenuW(m, MF_STRING, OTHER, L"Use a different TV...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, QUIT, L"Quit");
    POINT c;
    GetCursorPos(&c);
    takeKeyboard(true);
    SetForegroundWindow(g_wnd);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, c.x, c.y, 0, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    takeKeyboard(g_typing || g_mode != REMOTE);
    if (id == SHOW) showRemote();
    if (id == SCREEN) { if (g_view) DestroyWindow(g_view); else showViewer(); }
    if (id == TYPE) showRemote(), startTyping(true);
    if (id == SLEEP) press("sleep");
    if (id == TOP) { g_set.set({{"on_top", onTop() ? "0" : "1"}}); if (IsWindowVisible(g_wnd)) showRemote(); }
    if (id == HOT) g_set.set({{"hotkeys", hot ? "0" : "1"}}), setHotkeys();
    if (id == START) setStart(!startsWithWindows());
    if (id == REFRESH) listApps();
    if (id == OTHER) {
        if (g_view) DestroyWindow(g_view);
        g_apps.clear();
        g_set.set({{"token", ""}, {"ip", ""}, {"name", ""}, {"model", ""}, {"udn", ""}});
        note("", false);
        setMode(SETUP);
        sizeTo(0, 0, clientSize().cx), SetWindowPos(g_wnd, nullptr, g_set.num("x", 60), g_set.num("y", 60), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        layoutEdit();
        showRemote();
    }
    if (id == QUIT) DestroyWindow(g_wnd);
    if (id >= KEYSTART && id < KEYSTART + 14) press(KEYS[id - KEYSTART].what);
    if (id >= APPSTART && size_t(id - APPSTART) < g_apps.size()) {
        string a = g_apps[size_t(id - APPSTART)].id;
        ask([a](FireTv& tv) { tv.open(a); });
    }
}

// ---------------------------------------------------------------- the TV's screen

static HWND g_video;  // the part of that window with the picture in it
static Canvas g_canvas;
static Speaker g_speaker;
static std::mutex g_picLock;
static Picture g_next;      // the newest one, not shown yet
static bool g_nextReady;
static Picture g_shown;
static wstring g_viewNote;
static WINDOWPLACEMENT g_viewPlace;
static bool g_viewFull;

static void startStream() {
    if (isVega(g_set.get("model"))) {
        g_viewNote = L"This Fire TV runs Vega OS, which has no way to send its screen to a PC.\nThe remote still works.";
        return;
    }
    if (g_stream) return;
    g_stream = new ScreenStream;
    g_stream->onStatus = [](const string& s) {
        onUi([s] {
            g_viewNote = wide(s);
            if (g_video) ShowWindow(g_video, s.empty() ? SW_SHOWNA : SW_HIDE);
            if (g_view) InvalidateRect(g_view, nullptr, FALSE);
        });
    };
    g_stream->onPicture = [](Picture&& p) {
        relay3ds::feed(p);  // a 3DS may be watching too
        if (!g_view) return;
        std::lock_guard<std::mutex> l(g_picLock);
        g_next = std::move(p);
        if (!g_nextReady && g_view) PostMessageW(g_view, WM_FRAME, 0, 0);
        g_nextReady = true;
    };
    g_stream->onSound = [](const Bytes& d) { g_speaker.play(d); };
    ScreenStream::Want w;
    w.ip = g_set.get("ip");
    w.port = g_set.num("adb_port", 5555);
    w.quality = g_set.num("quality", 0);
    w.sound = g_set.num("sound", 0) != 0;
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(2), (LPCWSTR)RT_RCDATA);
    const BYTE* p = (const BYTE*)LockResource(LoadResource(nullptr, r));
    w.helper.assign(p, p + SizeofResource(nullptr, r));
    g_stream->start(w);
}

static void stopStream() {
    if (!g_stream) return;
    delete g_stream;
    g_stream = nullptr;
    g_speaker.stop();
}

static void viewFull(bool on) {
    if (on == g_viewFull) return;
    g_viewFull = on;
    LONG_PTR s = GetWindowLongPtrW(g_view, GWL_STYLE);
    if (on) {
        g_viewPlace.length = sizeof g_viewPlace;
        GetWindowPlacement(g_view, &g_viewPlace);
        MONITORINFO mi = {};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(g_view, MONITOR_DEFAULTTONEAREST), &mi);
        RECT r = mi.rcMonitor;
        SetWindowLongPtrW(g_view, GWL_STYLE, s & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_view, screenOnTop() ? HWND_TOPMOST : HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(g_view, GWL_STYLE, s | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_view, &g_viewPlace);
        SetWindowPos(g_view, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
}

// Draws the newest picture.
static void drawPicture(HDC dc, const RECT& r) {
    if (g_canvas.working()) return g_canvas.draw(g_shown.bt601);
    if (!g_shown.w) return;
    g_shown.toRgb();
    float k = min(r.right / float(g_shown.w), r.bottom / float(g_shown.h));
    int pw = int(g_shown.w * k + .5f), ph = int(g_shown.h * k + .5f), x = (r.right - pw) / 2, y = (r.bottom - ph) / 2;
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), g_shown.w, -g_shown.h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, x, y, pw, ph, 0, 0, g_shown.w, g_shown.h, g_shown.px.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
    RECT bars[] = {{0, 0, r.right, y}, {0, y + ph, r.right, r.bottom}, {0, y, x, y + ph}, {x + pw, y, r.right, y + ph}};
    for (RECT& b : bars) FillRect(dc, &b, (HBRUSH)GetStockObject(BLACK_BRUSH));
}

static LRESULT CALLBACK videoProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;  // the window around it takes the clicks
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        drawPicture(dc, r);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void viewMenu(HWND h) {
    enum { FULL = 1, SOUND, TOP, AUTO, SHARP, SMOOTH };
    int q = g_set.num("quality", 0);
    bool sound = g_set.num("sound", 0) != 0;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (q == 0 ? MF_CHECKED : 0), AUTO, L"Least delay");
    AppendMenuW(m, MF_STRING | (q == 1080 ? MF_CHECKED : 0), SHARP, L"Sharpest, 1080p");
    AppendMenuW(m, MF_STRING | (q == 720 ? MF_CHECKED : 0), SMOOTH, L"Always 720p");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (sound ? MF_CHECKED : 0), SOUND, L"Play the sound here instead of on the TV");
    AppendMenuW(m, MF_STRING | (screenOnTop() ? MF_CHECKED : 0), TOP, L"Always on top");
    AppendMenuW(m, MF_STRING | (g_viewFull ? MF_CHECKED : 0), FULL, L"Full screen\tF11");
    POINT c;
    GetCursorPos(&c);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, c.x, c.y, 0, h, nullptr);
    DestroyMenu(m);
    if (id == FULL) return viewFull(!g_viewFull);
    if (id == TOP) {
        g_set.set({{"screen_top", screenOnTop() ? "0" : "1"}});
        SetWindowPos(h, screenOnTop() ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }
    if (id == SOUND) g_set.set({{"sound", sound ? "0" : "1"}});
    if (id >= AUTO) g_set.set({{"quality", id == AUTO ? "0" : id == SHARP ? "1080" : "720"}});
    if (id) stopStream(), startStream();
}

static LRESULT CALLBACK viewProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_FRAME: {
        {
            std::lock_guard<std::mutex> lock(g_picLock);
            std::swap(g_shown, g_next);
            g_nextReady = false;
        }
        if (!g_video || !g_shown.w) return 0;
        if (g_canvas.working()) g_canvas.upload(g_shown), g_canvas.draw(g_shown.bt601);
        else InvalidateRect(g_video, nullptr, FALSE);
        return 0;
    }
    case WM_SIZE:
        if (g_video) MoveWindow(g_video, 0, 0, LOWORD(l), HIWORD(l), FALSE), InvalidateRect(g_video, nullptr, FALSE);
        return 0;
    case WM_RBUTTONUP: viewMenu(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        Graphics g(dc);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        drawWords(g, g_viewNote, RectF(16, 16, r.right - 32.f, r.bottom - 32.f), 16 * g_dpi, INK, false, StringAlignmentCenter, StringAlignmentCenter);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (!g_viewNote.empty() && g_viewNote.find(L"lick") != wstring::npos) {  // "Click to try again"
            stopStream();
            startStream();
        }
        return 0;
    case WM_LBUTTONDBLCLK: viewFull(!g_viewFull); return 0;
    case WM_KEYDOWN: {  // with this window in front, the keyboard is the remote
        if (w == VK_F11) return viewFull(!g_viewFull), 0;
        if (w == VK_ESCAPE && g_viewFull) return viewFull(false), 0;
        if (w == VK_ESCAPE) return press("back"), 0;
        if (w == VK_SPACE) return press("play_pause"), 0;
        for (const Key& k : KEYS)
            if (k.vk == w && ((l & (1 << 30)) == 0 || w == VK_UP || w == VK_DOWN || w == VK_LEFT || w == VK_RIGHT || w == VK_PRIOR || w == VK_NEXT)) press(k.what);
        return 0;
    }
    case WM_MOUSEWHEEL: press(GET_WHEEL_DELTA_WPARAM(w) > 0 ? "volume_up" : "volume_down"); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO*)l)->ptMinTrackSize = {320, 220}; return 0;
    case WM_DESTROY: {
        if (!g_viewFull) {
            WINDOWPLACEMENT p = {};
            p.length = sizeof p;
            GetWindowPlacement(h, &p);
            RECT r = p.rcNormalPosition;
            char b[80];
            snprintf(b, 80, "%ld %ld %ld %ld", r.left, r.top, r.right, r.bottom);
            g_set.set({{"screen", b}});
        }
        g_view = nullptr;
        g_viewFull = false;
        if (!relay3ds::watching()) stopStream();  // keep it going while a 3DS is watching
        g_canvas.stop();
        g_video = nullptr;
        g_shown = Picture();
        g_nextReady = false;
        redraw();
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

static void showViewer() {
    if (g_view) { SetForegroundWindow(g_view); return; }
    RECT r = {0, 0, int(960 * g_dpi), int(540 * g_dpi)}, was;
    AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, 0);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = r.right - r.left, h = r.bottom - r.top;
    if (sscanf(g_set.get("screen").c_str(), "%ld %ld %ld %ld", &was.left, &was.top, &was.right, &was.bottom) == 4 && MonitorFromRect(&was, MONITOR_DEFAULTTONULL))
        x = was.left, y = was.top, w = was.right - was.left, h = was.bottom - was.top;
    g_view = CreateWindowExW(screenOnTop() ? WS_EX_TOPMOST : 0, L"FireTvScreen", L"TV screen", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE, x, y, w, h, nullptr, nullptr, g_inst, nullptr);
    RECT c;
    GetClientRect(g_view, &c);
    g_video = CreateWindowExW(0, L"FireTvPicture", L"", WS_CHILD, 0, 0, c.right, c.bottom, g_view, nullptr, g_inst, nullptr);
    if (!g_canvas.start(g_video)) logLine("the graphics driver can't draw the picture, so using the slower way");
    startStream();
    redraw();
}

// ---------------------------------------------------------------- the remote's window

static POINT g_grab;
static RECT g_grabRect;
static int g_moveKind;  // 0 nothing, 1 moving, 2 resizing
static bool g_sizeLeft;

static bool atCorner(int x, int y) {
    SIZE s = clientSize();
    int e = int(16 * g_dpi);
    return y > s.cy - e && (x > s.cx - e || x < e);
}

static void act(int hit) {
    if (hit == HIT_CLOSE) hideRemote();
    else if (hit == HIT_FIND) find();
    else if (hit == HIT_GO) submit();
    else if (hit == HIT_BACK) g_busy = false, note("", false), setMode(SETUP);
    else if (hit >= HIT_TV) choose(g_found[size_t(hit - HIT_TV)]);
    else if (hit == I_SCREEN) { if (g_view) DestroyWindow(g_view); else showViewer(); }
    else if (hit == I_KEYS) startTyping(!g_typing);
    else if (hit == I_MORE) menu();
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
    if (m == g_showMsg && m) { showRemote(); return 0; }
    if (m == g_taskbarMsg && m) { tray(NIM_ADD); return 0; }
    switch (m) {
    case WM_CALL: {
        std::unique_ptr<std::function<void()>> f((std::function<void()>*)l);
        (*f)();
        return 0;
    }
    case WM_PAINT: paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: layoutEdit(); redraw(); return 0;
    case WM_CTLCOLOREDIT: {
        static HBRUSH b = CreateSolidBrush(RGB(236, 241, 239));
        SetBkColor((HDC)w, RGB(236, 241, 239));
        SetTextColor((HDC)w, RGB(20, 25, 28));
        return (LRESULT)b;
    }
    case WM_MOUSEACTIVATE: return g_mode == REMOTE && !g_typing ? MA_NOACTIVATE : MA_ACTIVATE;
    case WM_ACTIVATE:
        if (LOWORD(w) && (g_mode != REMOTE || g_typing)) SetFocus(g_edit);
        return 0;
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONDOWN: {
        SetCapture(h);
        if (atCorner(x, y)) g_moveKind = 2, g_sizeLeft = x < clientSize().cx / 2;
        else {
            g_down = hitTest(x, y);
            if (g_down < 0) {
                g_moveKind = 1;
                if (g_mode == REMOTE && g_note.size() && y > clientSize().cy - NOTE_H * g_dpi) g_note.clear(), g_noteBad = false, layoutEdit();
            } else if (g_mode == REMOTE && g_down < NBUTTONS && BUTTONS[g_down].what) {
                press(BUTTONS[g_down].what);
                if (BUTTONS[g_down].repeats) SetTimer(h, 2, 380, nullptr);
            }
        }
        GetCursorPos(&g_grab);
        GetWindowRect(h, &g_grabRect);
        redraw();
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_moveKind) {
            POINT c;
            GetCursorPos(&c);
            int dx = c.x - g_grab.x, dy = c.y - g_grab.y, wide_ = g_grabRect.right - g_grabRect.left;
            if (g_moveKind == 1) SetWindowPos(h, nullptr, g_grabRect.left + dx, g_grabRect.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            else {
                int grow = max(g_sizeLeft ? -dx : dx, int(dy * BW / BH));
                sizeTo(g_grabRect.left, g_grabRect.top, wide_ + grow);
                if (g_sizeLeft) {
                    RECT r;
                    GetWindowRect(h, &r);
                    SetWindowPos(h, nullptr, g_grabRect.right - (r.right - r.left), r.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
            return 0;
        }
        TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        int hot = hitTest(x, y);
        if (hot != g_hot) g_hot = hot, redraw();
        return 0;
    }
    case WM_MOUSELEAVE: g_hot = -1; redraw(); return 0;
    case WM_LBUTTONUP: {
        KillTimer(h, 2);
        int was = g_down;
        g_down = -1;
        if (g_moveKind) savePlace();
        g_moveKind = 0;
        ReleaseCapture();
        redraw();
        if (was >= 0 && hitTest(x, y) == was && (was >= NBUTTONS || !BUTTONS[was].what)) act(was);
        return 0;
    }
    case WM_CAPTURECHANGED: KillTimer(h, 2); g_moveKind = 0; g_down = -1; redraw(); return 0;
    case WM_RBUTTONUP: menu(); return 0;
    case WM_MOUSEWHEEL: {
        int d = GET_WHEEL_DELTA_WPARAM(w);
        if (LOWORD(w) & MK_CONTROL) {
            RECT r;
            GetWindowRect(h, &r);
            sizeTo(r.left, r.top, int((r.right - r.left) * (d > 0 ? 1.08f : .926f)));
            savePlace();
        } else if (g_mode == REMOTE) press(d > 0 ? "volume_up" : "volume_down");
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && (HWND)w == h) {
            POINT c;
            GetCursorPos(&c);
            ScreenToClient(h, &c);
            bool left = c.x < clientSize().cx / 2;
            SetCursor(LoadCursorW(nullptr, atCorner(c.x, c.y) ? (left ? IDC_SIZENESW : IDC_SIZENWSE) : hitTest(c.x, c.y) >= 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_TIMER:
        if (w == 1) keepOnTop();
        if (w == 2 && g_down >= 0 && g_down < NBUTTONS && BUTTONS[g_down].what) press(BUTTONS[g_down].what), SetTimer(h, 2, 120, nullptr);
        return 0;
    case WM_HOTKEY:
        if (w >= 1 && w <= 14) press(KEYS[w - 1].what);
        return 0;
    case WM_TRAY:
        if (l == WM_LBUTTONUP) { if (IsWindowVisible(h)) hideRemote(); else showRemote(); }
        if (l == WM_RBUTTONUP) menu();
        return 0;
    case WM_DPICHANGED: {
        g_dpi = LOWORD(w) / 96.f;
        RECT* r = (RECT*)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layoutEdit();
        return 0;
    }
    case WM_CLOSE: hideRemote(); return 0;
    case WM_ENDSESSION: if (w) tray(NIM_DELETE); return 0;
    case WM_DESTROY:
        if (g_view) DestroyWindow(g_view);
        tray(NIM_DELETE);
        logLine("closed");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Another copy of the remote is running from a different file: an older version that hasn't been closed.
// Opening this one means it should take over. True if it did.
static bool replaceOther() {
    HWND h = FindWindowW(L"FireTvRemote", nullptr);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    HANDLE p = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid) : nullptr;
    if (!p) return false;
    wchar_t mine[MAX_PATH] = L"", theirs[MAX_PATH] = L"";
    DWORD n = MAX_PATH;
    GetModuleFileNameW(nullptr, mine, MAX_PATH);
    QueryFullProcessImageNameW(p, 0, theirs, &n);
    const wchar_t* name = wcsrchr(theirs, L'\\');
    bool other = name && !wcsncmp(name + 1, L"Fire TV Remote", 14) && _wcsicmp(mine, theirs);
    if (other) {
        DWORD_PTR r;
        SendMessageTimeoutW(h, WM_ENDSESSION, TRUE, 0, SMTO_ABORTIFHUNG, 1000, &r);  // takes its icon away from the clock
        TerminateProcess(p, 0);
        WaitForSingleObject(p, 3000);
        logLine("replaced the older version that was still running");
    }
    CloseHandle(p);
    return other;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR args, int) {
    g_inst = inst;
    g_showMsg = RegisterWindowMessageW(L"FireTVRemoteApp.Show");
    g_taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
    HANDLE one = CreateMutexW(nullptr, FALSE, L"FireTVRemoteApp");
    bool signin = wcsstr(args, L"--signin") != nullptr;
    if (GetLastError() == ERROR_ALREADY_EXISTS && !replaceOther()) {  // already running, so just bring its remote up
        if (HWND h = FindWindowW(L"FireTvRemote", nullptr)) PostMessageW(h, g_showMsg, 0, 0);
        return 0;
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    GdiplusStartupInput gi;
    ULONG_PTR token;
    GdiplusStartup(&token, &gi, nullptr);
    g_set.load();
    HDC dc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY) / 96.f;
    ReleaseDC(nullptr, dc);
    g_icon = LoadIconW(inst, MAKEINTRESOURCEW(1));

    WNDCLASSW wc = {};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = g_icon;
    wc.lpszClassName = L"FireTvRemote";
    RegisterClassW(&wc);
    wc.lpfnWndProc = viewProc;
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FireTvScreen";
    RegisterClassW(&wc);
    wc.lpfnWndProc = videoProc;
    wc.style = CS_OWNDC;
    wc.lpszClassName = L"FireTvPicture";
    RegisterClassW(&wc);

    int w = g_set.num("w", int(184 * g_dpi)), h = int(w * BH / BW);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    RECT r = {g_set.num("x", -99999), g_set.num("y", 0), 0, 0};
    r.right = r.left + w, r.bottom = r.top + h;
    if (r.left == -99999 || !MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) r.left = work.right - w - int(28 * g_dpi), r.top = work.top + int(60 * g_dpi);
    g_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"FireTvRemote", L"Fire TV Remote", WS_POPUP | WS_CLIPCHILDREN, r.left, r.top, w, h, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    DWORD round = 2;  // rounded corners, on Windows 11
    DwmSetWindowAttribute(g_wnd, 33, &round, sizeof round);
    g_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, g_wnd, nullptr, inst, nullptr);
    SendMessageW(g_edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(6, 6));
    g_editWas = (WNDPROC)SetWindowLongPtrW(g_edit, GWLP_WNDPROC, (LONG_PTR)editProc);
    g_worker.start();
    relay3ds::g_start = [] { onUi([] { startStream(); }); };
    relay3ds::g_stopIfUnused = [] { onUi([] { if (!g_view && !relay3ds::watching()) stopStream(); }); };
    relay3ds::start();
    tray(NIM_ADD);
    setHotkeys();
    retireOlder();
    setMode(g_set.get("token").empty() ? SETUP : REMOTE);
    if (g_mode == REMOTE || !signin) showRemote();
    if (g_mode == REMOTE) listApps();
    SetTimer(g_wnd, 1, 1000, nullptr);
    logLine(g_mode == REMOTE ? "started" : "started, not connected yet");

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ReleaseMutex(one);
    ExitProcess(0);  // without waiting for a TV that may be taking its time to answer
}
