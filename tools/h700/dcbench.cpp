// dcbench: headless libretro runner for repeatable Flycast measurements.
// dcbench core.so game.gdi [-n frames] [-w warmup] [-o key=value]... [-i frame:buttons]... [-s frame:file.ppm]
//         [-L state] [-S frame:state] [-H every] [-c frame_csv]
#include "libretro.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

static std::map<std::string, std::string> opts;
static retro_hw_render_callback hw{};
static GLuint fbo, tex, rb;
static unsigned fw = 640, fh = 480;
static uint64_t dupes, frames_real, audio_frames, audio_hash = 1469598103934665603ull;
static uint32_t pad;
static std::string dir = "/tmp/dcbench";
static bool verbose;

static double now(clockid_t c) { timespec t; clock_gettime(c, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    auto b = (const uint8_t*)p;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
static void logcb(retro_log_level l, const char* f, ...) {
    if (!verbose && l < RETRO_LOG_WARN) return;
    va_list a; va_start(a, f); vfprintf(stderr, f, a); va_end(a);
}
static std::map<std::string, bool> asked;
static uintptr_t get_fbo() { return fbo; }
static int shutdowns = 0;
static bool env(unsigned cmd, void* d) {
    switch (cmd) {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((retro_log_callback*)d)->log = logcb; return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char**)d = dir.c_str(); return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: *(unsigned*)d = 0; return true;
    case RETRO_ENVIRONMENT_SET_VARIABLES:
        for (auto v = (const retro_variable*)d; v->key; v++) {
            std::string s = v->value ? v->value : "";
            auto p = s.find("; "); if (p == s.npos) continue;
            s = s.substr(p + 2); opts.emplace(v->key, s.substr(0, s.find('|')));
        }
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        auto v = (retro_variable*)d; auto i = opts.find(v->key); asked[v->key] = true;
        v->value = i == opts.end() ? nullptr : i->second.c_str();
        return v->value != nullptr; }
    case RETRO_ENVIRONMENT_GET_FASTFORWARDING: *(bool*)d = false; return true;
    case RETRO_ENVIRONMENT_SHUTDOWN: shutdowns++; return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool*)d = false; return true;
    case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: *(unsigned*)d = RETRO_HW_CONTEXT_OPENGLES3; return true;
    case RETRO_ENVIRONMENT_SET_HW_RENDER: {
        auto h = (retro_hw_render_callback*)d;
        if (h->context_type != RETRO_HW_CONTEXT_OPENGLES3 && h->context_type != RETRO_HW_CONTEXT_OPENGLES_VERSION
            && h->context_type != RETRO_HW_CONTEXT_OPENGLES2) return false;
        h->get_current_framebuffer = get_fbo;
        h->get_proc_address = (retro_hw_get_proc_address_t)eglGetProcAddress;
        hw = *h; return true; }
    default: return false;
    }
}
static void video(const void* d, unsigned w, unsigned h, size_t) {
    if (!d) { dupes++; return; }
    frames_real++; fw = w; fh = h;
}
static size_t audio(const int16_t* d, size_t n) { audio_frames += n; audio_hash = fnv(d, n * 4, audio_hash); return n; }
static void audio1(int16_t l, int16_t r) { int16_t b[2] = {l, r}; audio(b, 1); }
static void poll() {}
static int16_t input(unsigned port, unsigned dev, unsigned, unsigned id) {
    if (port || dev != RETRO_DEVICE_JOYPAD) return 0;
    return id == RETRO_DEVICE_ID_JOYPAD_MASK ? (int16_t)pad : (pad >> id) & 1;
}
static bool egl_init() {
    auto gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (!eglInitialize(dpy, nullptr, nullptr)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLConfig cfg; EGLint n = 0; eglChooseConfig(dpy, ca, &cfg, 1, &n);
    EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    EGLContext c = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (!c || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) return false;
    fprintf(stderr, "gl: %s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}
static void mkfbo(unsigned w, unsigned h) {
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h); glBindTexture(GL_TEXTURE_2D, 0);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "fbo incomplete\n"); exit(1); }
}
static std::vector<uint8_t> grab() {
    std::vector<uint8_t> p(fw * fh * 4);
    GLint old; glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo); glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
    glBindFramebuffer(GL_FRAMEBUFFER, old);
    return p;
}
static void shot(const char* f) {
    auto p = grab(); FILE* o = fopen(f, "wb"); if (!o) return;
    fprintf(o, "P6\n%u %u\n255\n", fw, fh);
    for (unsigned y = fh; y--;) for (unsigned x = 0; x < fw; x++) fwrite(&p[(y * fw + x) * 4], 1, 3, o);
    fclose(o);
}
static void threads(const char* title) {
    DIR* d = opendir("/proc/self/task"); long hz = sysconf(_SC_CLK_TCK); printf("%s", title);
    while (auto e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::ifstream s(std::string("/proc/self/task/") + e->d_name + "/stat"); std::string l; getline(s, l);
        auto a = l.find('('), b = l.rfind(')'); if (b == l.npos) continue;
        unsigned long u = 0, k = 0;
        sscanf(l.c_str() + b + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &u, &k);
        if (u + k > 5) printf(" %s=%.2f+%.2f", l.substr(a + 1, b - a - 1).c_str(), (double)u / hz, (double)k / hz);
    }
    printf("\n"); closedir(d);
}
int main(int c, char** v) {
    if (c < 3) return 2;
    int resume = 0, stress = 0, gpuwait = 0, frames = 1200, warm = 0, every = 0; std::string load, csv; std::vector<std::string> mine;
    std::map<int, uint32_t> in; std::map<int, std::string> shots, saves;
    for (int i = 3; i + 1 < c; i += 2) {
        std::string a = v[i], b = v[i + 1];
        auto split = [&](char ch) { auto p = b.find(ch); return std::make_pair(b.substr(0, p), b.substr(p + 1)); };
        if (a == "-n") frames = atoi(b.c_str()); else if (a == "-w") warm = atoi(b.c_str());
        else if (a == "-X") stress = atoi(b.c_str()); else if (a == "-Y") resume = atoi(b.c_str()); else if (a == "-F") gpuwait = atoi(b.c_str()); else if (a == "-H") every = atoi(b.c_str()); else if (a == "-L") load = b; else if (a == "-c") csv = b;
        else if (a == "-d") dir = b; else if (a == "-v") verbose = atoi(b.c_str());
        else if (a == "-o") { auto p = split('='); opts[p.first] = p.second; mine.push_back(p.first); }
        else if (a == "-i") { auto p = split(':'); in[atoi(p.first.c_str())] = strtoul(p.second.c_str(), 0, 0); }
        else if (a == "-s") { auto p = split(':'); shots[atoi(p.first.c_str())] = p.second; }
        else if (a == "-S") { auto p = split(':'); saves[atoi(p.first.c_str())] = p.second; }
        else { fprintf(stderr, "bad option %s\n", a.c_str()); return 2; }
    }
    mkdir(dir.c_str(), 0755);
    void* so = dlopen(v[1], RTLD_NOW); if (!so) { fprintf(stderr, "%s\n", dlerror()); return 1; }
#define F(n) auto n = (decltype(&::n))dlsym(so, #n)
    F(retro_set_environment); F(retro_set_video_refresh); F(retro_set_audio_sample); F(retro_set_audio_sample_batch);
    F(retro_set_input_poll); F(retro_set_input_state); F(retro_init); F(retro_load_game); F(retro_run);
    F(retro_get_system_av_info); F(retro_set_controller_port_device); F(retro_serialize_size); F(retro_serialize); F(retro_unserialize);
    if (!egl_init()) { fprintf(stderr, "egl failed %x\n", eglGetError()); return 1; }
    retro_set_environment(env); retro_set_video_refresh(video); retro_set_audio_sample(audio1);
    retro_set_audio_sample_batch(audio); retro_set_input_poll(poll); retro_set_input_state(input);
    retro_init();
    retro_game_info g{v[2], nullptr, 0, nullptr};
    if (!retro_load_game(&g)) { fprintf(stderr, "load failed\n"); return 1; }
    retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
    for (int i = 1; i < 4; i++) retro_set_controller_port_device(i, RETRO_DEVICE_NONE);
    retro_system_av_info av{}; retro_get_system_av_info(&av);
    mkfbo(std::max(av.geometry.max_width, 640u), std::max(av.geometry.max_height, 480u));
    if (hw.context_reset) hw.context_reset();
    if (!load.empty()) {
        std::ifstream f(load, std::ios::binary);
        std::vector<char> s((std::istreambuf_iterator<char>(f)), {});
        if (resume) {
            // Start the game and load the state at once, as a frontend that resumes does. Counts the crashes of the guest.
            F(retro_unload_game); F(retro_deinit); int bad = 0;
            for (int i = 0; i < resume; i++) {
                for (int k = 0; k < 1 + i % 3; k++) retro_run();
                usleep((i * 7919 % 60) * 1000); // reading the state takes time, and the emulation goes on
                if (!retro_unserialize(s.data(), s.size())) { puts("RESUME load failed"); return 3; }
                int b = shutdowns; for (int k = 0; k < 12 && b == shutdowns; k++) { retro_run(); glFlush(); }
                bad += b != shutdowns;
                if (hw.context_destroy) hw.context_destroy();
                retro_unload_game(); if (!retro_load_game(&g)) { puts("RESUME reload failed"); return 3; }
                retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD); if (hw.context_reset) hw.context_reset();
            }
            if (hw.context_destroy) hw.context_destroy(); retro_unload_game(); retro_deinit();
            printf("RESUME %d of %d failed\n", bad, resume); fflush(stdout); _exit(bad ? 4 : 0);
        }
        for (int i = 0; i < 3; i++) retro_run();
        if (!retro_unserialize(s.data(), s.size())) { fprintf(stderr, "state load failed\n"); return 1; }
    }
    for (auto& m : mine) if (!asked.count(m)) { fprintf(stderr, "option %s is unknown to the core\n", m.c_str()); return 2; }
    std::vector<float> ms; double fin = 0, t0 = 0, c0 = 0; uint64_t r0 = 0, a0 = 0; FILE* cf = csv.empty() ? nullptr : fopen(csv.c_str(), "w");
    for (int i = 0; i < frames; i++) {
        if (i == warm) { glFinish(); t0 = now(CLOCK_MONOTONIC); c0 = now(CLOCK_PROCESS_CPUTIME_ID); r0 = frames_real; a0 = audio_frames; threads("threads@warm"); }
        auto k = in.find(i); if (k != in.end()) pad = k->second;
        double a = now(CLOCK_MONOTONIC); retro_run(); glFlush(); double b = now(CLOCK_MONOTONIC);
        if (gpuwait) { glFinish(); double e = now(CLOCK_MONOTONIC); if (i >= warm) fin += e - b; b = e; }
        if (i >= warm) ms.push_back((b - a) * 1e3);
        if (cf) fprintf(cf, "%d,%.3f,%llu\n", i, (b - a) * 1e3, (unsigned long long)audio_frames);
        if (every && i % every == 0) { auto p = grab(); printf("hash %d %016llx audio %016llx\n", i, (unsigned long long)fnv(p.data(), p.size()), (unsigned long long)audio_hash); }
        auto s = shots.find(i); if (s != shots.end()) shot(s->second.c_str());
        auto z = saves.find(i); if (z != saves.end()) { std::vector<char> b(retro_serialize_size()); if (retro_serialize(b.data(), b.size())) std::ofstream(z->second, std::ios::binary).write(b.data(), b.size()); else fprintf(stderr, "save failed\n"); }
    }
    if (cf) fclose(cf);
    if (stress) {
        // Random save states, loads, resets and reloads of the game, then a clean exit
        F(retro_reset); F(retro_unload_game); F(retro_deinit);
        srand(stress); std::vector<char> st; double end = now(CLOCK_MONOTONIC) + 45; int n[4] = {};
        while (now(CLOCK_MONOTONIC) < end) {
            for (int k = rand() % 40; k >= 0; k--) { pad = rand() % 8 ? 0 : (rand() % 2 ? 0x8 : 0x1); retro_run(); glFlush(); }
            int op = rand() % 20;
            if (op < 9) { st.resize(retro_serialize_size()); if (!retro_serialize(st.data(), st.size())) { puts("STRESS save failed"); return 3; } n[0]++; }
            else if (op < 18) { if (!st.empty()) { if (!retro_unserialize(st.data(), st.size())) { puts("STRESS load failed"); return 3; } n[1]++; } }
            else if (op < 19) { retro_reset(); n[2]++; }
            else { if (hw.context_destroy) hw.context_destroy(); retro_unload_game(); if (!retro_load_game(&g)) { puts("STRESS reload failed"); return 3; } retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD); if (hw.context_reset) hw.context_reset(); n[3]++; }
        }
        if (hw.context_destroy) hw.context_destroy(); retro_unload_game(); retro_deinit(); printf("STRESS ok saves %d loads %d resets %d reloads %d\n", n[0], n[1], n[2], n[3]); fflush(stdout); _exit(0);
    }
    glFinish();
    double wall = now(CLOCK_MONOTONIC) - t0, cpu = now(CLOCK_PROCESS_CPUTIME_ID) - c0; threads("threads@end");
    std::sort(ms.begin(), ms.end()); auto q = [&](double x) { return ms[std::min(ms.size() - 1, size_t(x * ms.size()))]; };
    double emu = (audio_frames - a0) / 44100.0;
    if (gpuwait) printf("GPU wait after each frame: %.2f ms\n", fin * 1e3 / ms.size());
    rusage ru; getrusage(RUSAGE_SELF, &ru);
    printf("RESULT runs=%zu frames=%llu wall=%.3fs cpu=%.3fs emulated=%.3fs speed=%.1f%% fps=%.2f p50=%.2fms p95=%.2fms p99=%.2fms rss=%ldMB\n",
        ms.size(), (unsigned long long)(frames_real - r0), wall, cpu, emu, 100 * emu / wall, (frames_real - r0) / wall, q(.5), q(.95), q(.99), ru.ru_maxrss / 1024);
    fflush(stdout); _exit(0);
}
