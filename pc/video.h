// Draws the TV's picture with the graphics card, and plays its sound.
#pragma once
#include "common.h"
#include "screen.h"
#include <GL/gl.h>
#include <mmsystem.h>

class Canvas {
    HWND wnd = nullptr;
    HDC dc = nullptr;
    HGLRC gl = nullptr;
    GLuint tex[2] = {}, prog = 0;
    int texW = 0, texH = 0;
    bool texRgb = false;
    typedef GLuint(APIENTRY* MakeShader)(GLenum);
    typedef void(APIENTRY* Source)(GLuint, GLsizei, const char**, const GLint*);
    typedef void(APIENTRY* One)(GLuint);
    typedef GLuint(APIENTRY* MakeProg)();
    typedef void(APIENTRY* Two)(GLuint, GLuint);
    typedef GLint(APIENTRY* Where)(GLuint, const char*);
    typedef void(APIENTRY* SetInt)(GLint, GLint);
    typedef void(APIENTRY* SetVec)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    typedef void(APIENTRY* GetInt)(GLuint, GLenum, GLint*);
    typedef void(APIENTRY* Active)(GLenum);
    Where where = nullptr;
    SetInt setInt = nullptr;
    SetVec setVec = nullptr;
    One useProg = nullptr;
    Active active = nullptr;

    template <class T> static bool load(T& f, const char* name) {
        f = (T)(void*)wglGetProcAddress(name);
        return f != nullptr;
    }

public:
    // False if this PC's graphics driver can't; the picture is then drawn the slow way.
    bool start(HWND h) {
        wnd = h;
        dc = GetDC(h);
        PIXELFORMATDESCRIPTOR p = {};
        p.nSize = sizeof p, p.nVersion = 1, p.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, p.cColorBits = 24;
        int f = ChoosePixelFormat(dc, &p);
        if (!f || !SetPixelFormat(dc, f, &p) || !(gl = wglCreateContext(dc)) || !wglMakeCurrent(dc, gl)) return stop(), false;
        MakeShader makeShader; Source source; One compile; MakeProg makeProg; Two attach; One link; GetInt linked;
        if (!load(makeShader, "glCreateShader") || !load(source, "glShaderSource") || !load(compile, "glCompileShader") || !load(makeProg, "glCreateProgram") ||
            !load(attach, "glAttachShader") || !load(link, "glLinkProgram") || !load(linked, "glGetProgramiv") || !load(useProg, "glUseProgram") ||
            !load(where, "glGetUniformLocation") || !load(setInt, "glUniform1i") || !load(setVec, "glUniform4f") || !load(active, "glActiveTexture"))
            return stop(), false;
        static const char* VS = "void main(){ gl_TexCoord[0]=gl_MultiTexCoord0; gl_Position=gl_Vertex; }";
        // Brightness is scaled up with a sharper curve than plain blending, so text stays crisp.
        static const char* FS = R"(#version 120
uniform sampler2D a,b; uniform int rgb,bt601; uniform vec4 size;
vec4 crisp(sampler2D t, vec2 uv){
  if(size.z<1.02) return texture2D(t,uv);
  vec2 p=uv*size.xy, c=floor(p-.5)+.5, f=p-c;
  vec2 w0=f*(-.5+f*(1.-.5*f)), w1=1.+f*f*(-2.5+1.5*f), w2=f*(.5+f*(2.-1.5*f)), w3=f*f*(-.5+.5*f), w12=w1+w2;
  vec2 t0=(c-1.)/size.xy, t3=(c+2.)/size.xy, t12=(c+w2/w12)/size.xy;
  vec4 s=texture2D(t,vec2(t12.x,t0.y))*w12.x*w0.y+texture2D(t,vec2(t0.x,t12.y))*w0.x*w12.y+texture2D(t,t12)*w12.x*w12.y
        +texture2D(t,vec2(t3.x,t12.y))*w3.x*w12.y+texture2D(t,vec2(t12.x,t3.y))*w12.x*w3.y;
  return s/(w12.x*w0.y+w0.x*w12.y+w12.x*w12.y+w3.x*w12.y+w12.x*w3.y); }
void main(){ vec2 uv=gl_TexCoord[0].xy; vec4 s=crisp(a,uv);
  if(rgb==1){ gl_FragColor=vec4(s.rgb,1.); return; }
  float y=1.1644*(s.r-.0627); vec2 c=texture2D(b,uv).ra-.502;
  gl_FragColor=vec4(bt601==1?vec3(y+1.596*c.y,y-.392*c.x-.813*c.y,y+2.017*c.x):vec3(y+1.793*c.y,y-.213*c.x-.533*c.y,y+2.112*c.x),1.); })";
        prog = makeProg();
        const char* src[] = {VS, FS};
        for (int i = 0; i < 2; i++) {
            GLuint s = makeShader(i ? 0x8B30 : 0x8B31);
            source(s, 1, &src[i], nullptr);
            compile(s);
            attach(prog, s);
        }
        link(prog);
        GLint ok = 0;
        linked(prog, 0x8B82, &ok);
        if (!ok) return stop(), false;
        BOOL(WINAPI * swapEvery)(int);
        if (load(swapEvery, "wglSwapIntervalEXT")) swapEvery(0);  // show each picture at once instead of waiting a refresh
        glGenTextures(2, tex);
        for (GLuint t : tex) {
            glBindTexture(GL_TEXTURE_2D, t);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        return true;
    }
    void stop() {
        if (gl) wglMakeCurrent(nullptr, nullptr), wglDeleteContext(gl);
        if (dc) ReleaseDC(wnd, dc);
        gl = nullptr, dc = nullptr, texW = texH = 0;
    }
    bool working() const { return gl != nullptr; }

    void upload(const Picture& p) {
        wglMakeCurrent(dc, gl);
        bool rgb = !p.px.empty(), fresh = p.w != texW || p.h != texH || rgb != texRgb;
        auto put = [&](int unit, int w, int h, GLenum inside, GLenum format, const void* d) {
            active(0x84C0 + unit);
            glBindTexture(GL_TEXTURE_2D, tex[unit]);
            if (fresh) glTexImage2D(GL_TEXTURE_2D, 0, inside, w, h, 0, format, GL_UNSIGNED_BYTE, d);
            else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, GL_UNSIGNED_BYTE, d);
        };
        if (rgb) put(0, p.w, p.h, GL_RGBA, 0x80E1, p.px.data());
        else {
            put(0, p.w, p.h, GL_LUMINANCE8, GL_LUMINANCE, p.nv12.data());
            put(1, p.w / 2, p.h / 2, GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, p.nv12.data() + size_t(p.w) * p.h);
        }
        texW = p.w, texH = p.h, texRgb = rgb;
    }
    void draw(bool bt601) {
        RECT r;
        GetClientRect(wnd, &r);
        if (!texW || r.right < 1 || r.bottom < 1) return;
        wglMakeCurrent(dc, gl);
        float k = min(r.right / float(texW), r.bottom / float(texH)), x = texW * k / r.right, y = texH * k / r.bottom;
        glViewport(0, 0, r.right, r.bottom);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        useProg(prog);
        setInt(where(prog, "a"), 0);
        setInt(where(prog, "b"), 1);
        setInt(where(prog, "rgb"), texRgb);
        setInt(where(prog, "bt601"), bt601);
        setVec(where(prog, "size"), float(texW), float(texH), k, 0);
        glBegin(GL_TRIANGLE_STRIP);
        glTexCoord2f(0, 1), glVertex2f(-x, -y);
        glTexCoord2f(1, 1), glVertex2f(x, -y);
        glTexCoord2f(0, 0), glVertex2f(-x, y);
        glTexCoord2f(1, 0), glVertex2f(x, y);
        glEnd();
        SwapBuffers(dc);
    }
};

// Plain 48 kHz stereo sound, kept close to the picture by never letting much of it pile up.
class Speaker {
    struct Block {
        WAVEHDR h = {};
        Bytes d;
    };
    HWAVEOUT out = nullptr;
    std::deque<std::unique_ptr<Block>> blocks;

    void clean() {
        while (!blocks.empty() && blocks.front()->h.dwFlags & WHDR_DONE) {
            waveOutUnprepareHeader(out, &blocks.front()->h, sizeof(WAVEHDR));
            blocks.pop_front();
        }
    }
    void push(const Bytes& d) {
        auto b = std::make_unique<Block>();
        b->d = d;
        b->h.lpData = (char*)b->d.data();
        b->h.dwBufferLength = DWORD(b->d.size());
        waveOutPrepareHeader(out, &b->h, sizeof(WAVEHDR));
        waveOutWrite(out, &b->h, sizeof(WAVEHDR));
        blocks.push_back(std::move(b));
    }

public:
    void play(const Bytes& d) {
        if (!out) {
            WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
            if (waveOutOpen(&out, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL)) { out = nullptr; return; }
        }
        clean();
        size_t waiting = 0;
        for (auto& b : blocks) waiting += b->d.size();
        if (waiting > 192 * 140) return;                      // more than 140 ms behind: skip ahead
        if (blocks.empty()) push(Bytes(192 * 45));            // a short cushion against Wi-Fi hiccups
        push(d);
    }
    void stop() {
        if (!out) return;
        waveOutReset(out);
        clean();
        waveOutClose(out);
        out = nullptr;
    }
    ~Speaker() { stop(); }
};
