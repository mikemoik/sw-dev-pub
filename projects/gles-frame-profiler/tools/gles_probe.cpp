// gles_probe — what a GLES 3 / EGL driver on Linux offers for in-app GPU timing.
//
// Opens an off-screen GLES 3 context (EGL surfaceless platform, else the default display),
// prints the driver identity and extensions, and tries every way the profiler could time GPU
// work, on a calibrated fragment-shader load (one render pass = clear + one full-screen draw):
//   A  glFinish around a pass, CPU clock                 (always works; the reference)
//   B  GL_EXT_disjoint_timer_query: elapsed + timestamp  (exact, if the driver has it)
//   C  EGL fence + waiter thread, CPU clock at wake-up   (EGL_KHR_fence_sync)
//   D  native fence fd + kernel signal timestamp         (EGL_ANDROID_native_fence_sync + sync_file)
// and, as E, the cost of hardware tessellation against a ready-made mesh with the same triangles.
// Each method times one pass of n and one of 4n shader iterations alone, and C/D also the
// pass 4n right after pass n (difference of the two signal times). A method that works gives
// times close to A and a 4n/n ratio near 4.
//
// Exit codes: 0 report written, 1 usage error, 77 no GLES 3 context (ctest: skipped).

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <dirent.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// --- small helpers -------------------------------------------------------------------------

std::int64_t clockNs(clockid_t clock) {
    timespec ts{};
    clock_gettime(clock, &ts);
    return std::int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

std::int64_t nowNs() { return clockNs(CLOCK_MONOTONIC); }

double toMs(double ns) { return ns / 1e6; }

double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t m = v.size() / 2;
    return v.size() % 2 ? v[m] : 0.5 * (v[m - 1] + v[m]);
}

std::set<std::string> splitWords(const char* s) {
    std::set<std::string> out;
    if (!s) return out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.insert(w);
    return out;
}

const char* str(const char* s) { return s ? s : "(null)"; }

void printList(const char* title, const std::set<std::string>& words) {
    std::printf("%s (%zu):\n", title, words.size());
    for (const std::string& w : words) std::printf("    %s\n", w.c_str());
}

std::string readFile(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

template <class F>
F proc(const char* name) {
    return reinterpret_cast<F>(eglGetProcAddress(name));
}

// --- options -------------------------------------------------------------------------------

struct Options {
    std::string platform = "auto";  // auto | surfaceless | default
    bool lists = true;               // print full extension lists
    int size = 1024;                 // render target edge in pixels
    int reps = 5;                    // repetitions per measurement (median)
    double targetMs = 3.0;           // calibrate pass n to about this long
    bool tess = true;                // run E
    int tessMaxLevel = 64;           // highest tessellation level of E (powers of two up to it)
};

void usage() {
    std::puts(
        "usage: gles_probe [--platform auto|surfaceless|default] [--size N] [--reps N]\n"
        "                  [--target-ms T] [--no-lists] [--no-tess] [--tess-max-level L]");
}

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool hasValue = i + 1 < argc;
        if (a == "--platform" && hasValue) o.platform = argv[++i];
        else if (a == "--size" && hasValue) o.size = std::atoi(argv[++i]);
        else if (a == "--reps" && hasValue) o.reps = std::atoi(argv[++i]);
        else if (a == "--target-ms" && hasValue) o.targetMs = std::atof(argv[++i]);
        else if (a == "--no-lists") o.lists = false;
        else if (a == "--no-tess") o.tess = false;
        else if (a == "--tess-max-level" && hasValue) o.tessMaxLevel = std::atoi(argv[++i]);
        else return false;
    }
    return (o.platform == "auto" || o.platform == "surfaceless" || o.platform == "default") &&
           o.size >= 16 && o.reps >= 1 && o.targetMs > 0.0 && o.tessMaxLevel >= 1;
}

// --- EGL / GL context ----------------------------------------------------------------------

struct Context {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    std::string platform;
    std::set<std::string> eglExt;
};

bool createContext(const Options& o, Context& c) {
    const std::set<std::string> client = splitWords(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS));
    if (o.lists) printList("EGL client extensions", client);

    const bool canSurfaceless = client.count("EGL_MESA_platform_surfaceless") &&
                                (client.count("EGL_EXT_platform_base") || client.count("EGL_KHR_platform_base"));
    if (o.platform != "default" && canSurfaceless) {
        auto getPlatformDisplay = proc<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT");
        if (getPlatformDisplay) {
            c.dpy = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
            c.platform = "surfaceless (EGL_MESA_platform_surfaceless)";
        }
    } else if (o.platform == "surfaceless") {
        std::puts("EGL: surfaceless platform requested but not offered");
        return false;
    }
    if (c.dpy == EGL_NO_DISPLAY && o.platform != "surfaceless") {
        c.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        c.platform = "default display";
    }
    EGLint major = 0, minor = 0;
    if (c.dpy == EGL_NO_DISPLAY || !eglInitialize(c.dpy, &major, &minor)) {
        std::printf("EGL: no display (%s), error 0x%x\n", c.platform.c_str(), unsigned(eglGetError()));
        return false;
    }
    c.eglExt = splitWords(eglQueryString(c.dpy, EGL_EXTENSIONS));
    std::printf("EGL platform:  %s\n", c.platform.c_str());
    std::printf("EGL version:   %d.%d  \"%s\"\n", major, minor, str(eglQueryString(c.dpy, EGL_VERSION)));
    std::printf("EGL vendor:    %s\n", str(eglQueryString(c.dpy, EGL_VENDOR)));
    std::printf("EGL APIs:      %s\n", str(eglQueryString(c.dpy, EGL_CLIENT_APIS)));
    if (o.lists) printList("EGL display extensions", c.eglExt);

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        std::printf("EGL: eglBindAPI(GLES) failed, error 0x%x\n", unsigned(eglGetError()));
        return false;
    }
    const bool surfaceless = c.eglExt.count("EGL_KHR_surfaceless_context") > 0;
    const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
                                    EGL_SURFACE_TYPE, surfaceless ? 0 : EGL_PBUFFER_BIT,
                                    EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (!eglChooseConfig(c.dpy, configAttribs, &config, 1, &count) || count < 1) {
        std::printf("EGL: no GLES 3 config, error 0x%x\n", unsigned(eglGetError()));
        return false;
    }
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    c.ctx = eglCreateContext(c.dpy, config, EGL_NO_CONTEXT, contextAttribs);
    if (c.ctx == EGL_NO_CONTEXT) {
        std::printf("EGL: no GLES 3 context, error 0x%x\n", unsigned(eglGetError()));
        return false;
    }
    if (!surfaceless) {
        const EGLint pbufferAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        c.surf = eglCreatePbufferSurface(c.dpy, config, pbufferAttribs);
        if (c.surf == EGL_NO_SURFACE) {
            std::printf("EGL: no pbuffer surface, error 0x%x\n", unsigned(eglGetError()));
            return false;
        }
    }
    if (!eglMakeCurrent(c.dpy, c.surf, c.surf, c.ctx)) {
        std::printf("EGL: eglMakeCurrent failed, error 0x%x\n", unsigned(eglGetError()));
        return false;
    }
    std::printf("EGL context:   GLES 3, %s\n", surfaceless ? "surfaceless" : "16x16 pbuffer");
    return true;
}

void destroyContext(Context& c) {
    if (c.dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(c.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (c.surf != EGL_NO_SURFACE) eglDestroySurface(c.dpy, c.surf);
    if (c.ctx != EGL_NO_CONTEXT) eglDestroyContext(c.dpy, c.ctx);
    eglTerminate(c.dpy);
}

// --- workload: one render pass = clear + full-screen triangle with a looping shader --------

const char* kVertexShader = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

const char* kFragmentShader = R"(#version 300 es
precision highp float;
uniform int u_iterations;
out vec4 o_color;
void main() {
    vec2 p = gl_FragCoord.xy * 0.001;
    float a = 0.0;
    for (int i = 0; i < u_iterations; ++i) a = sin(a + p.x) * cos(a - p.y) + 0.5;
    o_color = vec4(a, p, 1.0);
}
)";

GLuint compile(GLenum type, const char* source) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &source, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::printf("GL: shader compile failed:\n%s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

struct Workload {
    GLuint fbo = 0, tex = 0, prog = 0;
    GLint uIterations = -1;
    int size = 0;

    bool init(int edge) {
        size = edge;
        const GLuint vs = compile(GL_VERTEX_SHADER, kVertexShader);
        const GLuint fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
        if (!vs || !fs) return false;
        prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            std::puts("GL: program link failed");
            return false;
        }
        uIterations = glGetUniformLocation(prog, "u_iterations");

        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, size, size);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::puts("GL: framebuffer incomplete");
            return false;
        }
        return glGetError() == GL_NO_ERROR;
    }

    void pass(int iterations) const {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, size, size);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(prog);
        glUniform1i(uIterations, iterations);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    void destroy() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        glDeleteProgram(prog);
    }
};

// A: glFinish before and after one pass, CPU clock (includes submission and wake-up).
double finishMs(const Workload& w, int iterations) {
    glFinish();
    const std::int64_t t0 = nowNs();
    w.pass(iterations);
    glFinish();
    return toMs(double(nowNs() - t0));
}

double finishMedianMs(const Workload& w, int iterations, int reps) {
    std::vector<double> v;
    for (int r = 0; r < reps; ++r) v.push_back(finishMs(w, iterations));
    return median(v);
}

// --- results -------------------------------------------------------------------------------

struct MethodResult {
    std::string state = "not run";  // ok | missing | failed: ... | not run
    double nMs = 0, n4Ms = 0, chainedMs = 0;
    std::string note;
};

void printTimes(const MethodResult& m, double refN, double ref4n) {
    std::printf("    pass n   %8.3f ms   (A: %.3f)\n", m.nMs, refN);
    std::printf("    pass 4n  %8.3f ms   (A: %.3f)   ratio 4n/n %.2f\n", m.n4Ms, ref4n,
                m.nMs > 0 ? m.n4Ms / m.nMs : 0.0);
    if (m.chainedMs > 0) std::printf("    pass 4n after pass n, signal difference  %8.3f ms\n", m.chainedMs);
}

// --- B: GL_EXT_disjoint_timer_query --------------------------------------------------------

MethodResult timerQuery(const std::set<std::string>& glExt, const Workload& w, int n, int reps) {
    MethodResult m;
    if (!glExt.count("GL_EXT_disjoint_timer_query")) {
        m.state = "missing";
        return m;
    }
    auto genQueries = proc<PFNGLGENQUERIESEXTPROC>("glGenQueriesEXT");
    auto deleteQueries = proc<PFNGLDELETEQUERIESEXTPROC>("glDeleteQueriesEXT");
    auto beginQuery = proc<PFNGLBEGINQUERYEXTPROC>("glBeginQueryEXT");
    auto endQuery = proc<PFNGLENDQUERYEXTPROC>("glEndQueryEXT");
    auto queryCounter = proc<PFNGLQUERYCOUNTEREXTPROC>("glQueryCounterEXT");
    auto getQueryiv = proc<PFNGLGETQUERYIVEXTPROC>("glGetQueryivEXT");
    auto getObjectuiv = proc<PFNGLGETQUERYOBJECTUIVEXTPROC>("glGetQueryObjectuivEXT");
    auto getObjectui64v = proc<PFNGLGETQUERYOBJECTUI64VEXTPROC>("glGetQueryObjectui64vEXT");
    if (!genQueries || !deleteQueries || !beginQuery || !endQuery || !getQueryiv || !getObjectuiv ||
        !getObjectui64v) {
        m.state = "failed: extension advertised, entry points missing";
        return m;
    }

    GLint bitsElapsed = 0, bitsTimestamp = 0;
    getQueryiv(GL_TIME_ELAPSED_EXT, GL_QUERY_COUNTER_BITS_EXT, &bitsElapsed);
    if (queryCounter) getQueryiv(GL_TIMESTAMP_EXT, GL_QUERY_COUNTER_BITS_EXT, &bitsTimestamp);
    std::printf("    counter bits: elapsed %d, timestamp %d\n", bitsElapsed, bitsTimestamp);

    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);  // reading clears the flag

    GLuint q[3] = {};  // q[0] elapsed, q[1..2] timestamps: a query object keeps its first target
    genQueries(3, q);
    auto result = [&](GLuint id) {
        GLuint available = 0;
        for (int spin = 0; !available && spin < 100000; ++spin) getObjectuiv(id, GL_QUERY_RESULT_AVAILABLE_EXT, &available);
        GLuint64 value = 0;
        getObjectui64v(id, GL_QUERY_RESULT_EXT, &value);
        return double(value);
    };
    auto elapsed = [&](int iterations) {
        std::vector<double> v;
        for (int r = 0; r < reps; ++r) {
            glFinish();
            beginQuery(GL_TIME_ELAPSED_EXT, q[0]);
            w.pass(iterations);
            endQuery(GL_TIME_ELAPSED_EXT);
            glFinish();
            v.push_back(toMs(result(q[0])));
        }
        return median(v);
    };
    m.nMs = elapsed(n);
    m.n4Ms = elapsed(4 * n);

    if (bitsTimestamp > 0) {
        std::vector<double> v;
        for (int r = 0; r < reps; ++r) {
            glFinish();
            queryCounter(q[1], GL_TIMESTAMP_EXT);
            w.pass(4 * n);
            queryCounter(q[2], GL_TIMESTAMP_EXT);
            glFinish();
            v.push_back(toMs(result(q[2]) - result(q[1])));
        }
        std::printf("    timestamp difference around pass 4n: %.3f ms\n", median(v));

        // Which CPU clock is the GPU timestamp on: offset ~0 to one of them, or a fixed offset?
        for (const clockid_t clock : {CLOCK_MONOTONIC, CLOCK_REALTIME}) {
            std::vector<double> offsets;
            for (int r = 0; r < reps; ++r) {
                GLint64 gpu = 0;
                const std::int64_t c0 = clockNs(clock);
                glGetInteger64v(GL_TIMESTAMP_EXT, &gpu);
                const std::int64_t c1 = clockNs(clock);
                offsets.push_back(double(gpu) - 0.5 * double(c0 + c1));
            }
            const auto mm = std::minmax_element(offsets.begin(), offsets.end());
            std::printf("    GPU timestamp - %-16s %14.3f ms (spread %.3f ms over %d reads)\n",
                        clock == CLOCK_MONOTONIC ? "CLOCK_MONOTONIC:" : "CLOCK_REALTIME:",
                        toMs(median(offsets)), toMs(*mm.second - *mm.first), reps);
        }
    }
    deleteQueries(3, q);

    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    if (disjoint) m.note = "GPU_DISJOINT was set during the run";
    const GLenum error = glGetError();
    char text[64];
    std::snprintf(text, sizeof text, "failed: GL error 0x%04x", error);
    m.state = error == GL_NO_ERROR ? "ok" : text;
    return m;
}

// --- C and D: fences -----------------------------------------------------------------------

struct EglSync {
    PFNEGLCREATESYNCKHRPROC create = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC clientWait = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupFd = nullptr;
};

// The fences behind a sync_file fd. The kernel keeps the signal time (CLOCK_MONOTONIC) in
// timestamp_ns; driver and timeline names are only meaningful before the fence signals.
bool syncFileFences(int fd, std::vector<sync_fence_info>& fences) {
    sync_file_info info{};
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0 || info.num_fences == 0) return false;
    fences.assign(info.num_fences, sync_fence_info{});
    sync_file_info full{};
    full.num_fences = info.num_fences;
    full.sync_fence_info = std::uint64_t(reinterpret_cast<std::uintptr_t>(fences.data()));
    return ioctl(fd, SYNC_IOC_FILE_INFO, &full) >= 0;
}

std::string fenceNames(int fd) {
    std::vector<sync_fence_info> fences;
    if (!syncFileFences(fd, fences)) return "?";
    std::string names;
    for (const sync_fence_info& f : fences)
        names += std::string(names.empty() ? "" : ", ") + f.driver_name + "/" + f.obj_name +
                 (f.status == 1 ? " (already signalled)" : "");
    return names;
}

bool syncFileSignal(int fd, std::int64_t& signalNs) {
    std::vector<sync_fence_info> fences;
    if (!syncFileFences(fd, fences)) return false;
    signalNs = 0;
    for (const sync_fence_info& f : fences) {
        if (f.status != 1) return false;
        signalNs = std::max<std::int64_t>(signalNs, std::int64_t(f.timestamp_ns));
    }
    return true;
}

struct Signal {
    std::int64_t submitNs = 0;  // CPU clock right after glFlush
    std::int64_t signalNs = 0;  // GPU work done: waiter wake-up (C) or kernel timestamp (D)
};

// Submits the passes back to back, one fence after each, and returns when each one signalled.
bool runFenced(const Context& c, const EglSync& s, const Workload& w, bool native,
               const std::vector<int>& passes, std::vector<Signal>& out, std::string& names) {
    const std::size_t count = passes.size();
    out.assign(count, Signal{});
    std::vector<EGLSyncKHR> syncs(count, EGL_NO_SYNC_KHR);
    std::unique_ptr<std::atomic<int>[]> ready(new std::atomic<int>[count]);  // 0 wait, 1 fence, 2 none
    for (std::size_t i = 0; i < count; ++i) ready[i] = 0;
    std::vector<int> fds(count, -1);
    std::atomic<bool> waitOk{true};

    // C: a thread that is already waiting when the fences arrive stamps their completion.
    std::thread waiter;
    if (!native) {
        waiter = std::thread([&] {
            for (std::size_t i = 0; i < count; ++i) {
                int state;
                while ((state = ready[i].load()) == 0) std::this_thread::yield();
                if (state != 1 || s.clientWait(c.dpy, syncs[i], 0, EGL_FOREVER_KHR) != EGL_CONDITION_SATISFIED_KHR) {
                    waitOk = false;
                    return;
                }
                out[i].signalNs = nowNs();
            }
        });
    }

    glFinish();
    bool ok = true;
    for (std::size_t i = 0; i < count; ++i) {
        w.pass(passes[i]);
        EGLSyncKHR sync = EGL_NO_SYNC_KHR;
        if (native) {
            const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
            sync = s.create(c.dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
        } else {
            sync = s.create(c.dpy, EGL_SYNC_FENCE_KHR, nullptr);
        }
        glFlush();
        out[i].submitNs = nowNs();
        if (sync == EGL_NO_SYNC_KHR) ok = false;
        if (native && sync != EGL_NO_SYNC_KHR) {
            fds[i] = s.dupFd(c.dpy, sync);
            if (fds[i] >= 0 && i == 0) names = fenceNames(fds[i]);
        }
        syncs[i] = sync;
        ready[i] = sync == EGL_NO_SYNC_KHR ? 2 : 1;  // publishes syncs[i] to the waiter
    }
    if (waiter.joinable()) waiter.join();
    ok = ok && waitOk;

    for (std::size_t i = 0; i < count; ++i) {
        if (native) {
            pollfd p{fds[i], POLLIN, 0};
            if (fds[i] < 0 || poll(&p, 1, 5000) != 1 || !syncFileSignal(fds[i], out[i].signalNs)) ok = false;
            if (fds[i] >= 0) close(fds[i]);
        }
        if (syncs[i] != EGL_NO_SYNC_KHR) s.destroy(c.dpy, syncs[i]);
    }
    return ok;
}

MethodResult fenced(const Context& c, const EglSync& s, const Workload& w, bool native, int n, int reps,
                    std::string& names) {
    MethodResult m;
    std::vector<double> single[2], chained;
    std::vector<Signal> sig;
    for (int r = 0; r < reps; ++r) {
        for (int k = 0; k < 2; ++k) {
            if (!runFenced(c, s, w, native, {k ? 4 * n : n}, sig, names)) {
                m.state = native ? "failed: no fd, no signal or no sync_file timestamp" : "failed: fence wait";
                return m;
            }
            // Signalled long before it was submitted: not a GPU completion time (a stub fence).
            if (sig[0].signalNs < sig[0].submitNs - 1000000) {
                m.state = "failed: signal time precedes submission (stub fence, not GPU completion)";
                return m;
            }
            single[k].push_back(toMs(double(sig[0].signalNs - sig[0].submitNs)));
        }
        if (!runFenced(c, s, w, native, {n, 4 * n}, sig, names)) {
            m.state = "failed: two fences in a row";
            return m;
        }
        chained.push_back(toMs(double(sig[1].signalNs - sig[0].signalNs)));
    }
    m.nMs = median(single[0]);
    m.n4Ms = median(single[1]);
    m.chainedMs = median(chained);
    m.state = "ok";
    return m;
}

// --- E: tessellation against a ready-made mesh with the same triangles ----------------------
//
// A grid of G x G quad patches, tessellated at level L (inner = outer = L, equal spacing),
// against an indexed grid of (G*L) x (G*L) cells: both give 2 (G L)^2 triangles over the same
// area, displaced by the same height texture (vertex texture fetch in the TES or the VS),
// with depth test and a trivial fragment shader. Timed with glFinish at full size (1920x1080)
// and at a tiny size (64x36), where almost only the geometry work is left.

// Values of GLES 3.2 / GL_EXT_tessellation_shader / GL_EXT_geometry_shader (same in all three),
// spelled out so that older gl2ext.h headers in a target sysroot build too.
constexpr GLenum kPatches = 0x000E;
constexpr GLenum kPatchVertices = 0x8E72;
constexpr GLenum kTessControlShader = 0x8E88;
constexpr GLenum kTessEvaluationShader = 0x8E87;
constexpr GLenum kMaxTessGenLevel = 0x8E7E;
constexpr GLenum kMaxPatchVertices = 0x8E7D;
constexpr GLenum kPrimitivesGenerated = 0x8C87;

constexpr int kPatchGrid = 16;  // G

const char* kPatchVs = R"(
uniform int u_grid;
out vec2 v_pos;
void main() {
    int p = gl_VertexID / 4;
    int c = gl_VertexID % 4;
    ivec2 cell = ivec2(p % u_grid, p / u_grid);
    ivec2 corner = ivec2(c & 1, c >> 1);
    v_pos = vec2(cell + corner) / float(u_grid);
}
)";

const char* kPatchTcs = R"(
layout(vertices = 4) out;
in vec2 v_pos[];
out vec2 c_pos[];
uniform float u_level;
void main() {
    c_pos[gl_InvocationID] = v_pos[gl_InvocationID];
    if (gl_InvocationID == 0) {
        gl_TessLevelInner[0] = u_level;
        gl_TessLevelInner[1] = u_level;
        gl_TessLevelOuter[0] = u_level;
        gl_TessLevelOuter[1] = u_level;
        gl_TessLevelOuter[2] = u_level;
        gl_TessLevelOuter[3] = u_level;
    }
}
)";

const char* kPatchTes = R"(
layout(quads, equal_spacing, ccw) in;
precision highp float;
precision highp sampler2D;
in vec2 c_pos[];
uniform sampler2D u_height;
out float e_h;
void main() {
    vec2 a = mix(c_pos[0], c_pos[1], gl_TessCoord.x);
    vec2 b = mix(c_pos[2], c_pos[3], gl_TessCoord.x);
    vec2 p = mix(a, b, gl_TessCoord.y);
    float h = textureLod(u_height, p, 0.0).r;
    e_h = h;
    gl_Position = vec4(p * 2.0 - 1.0, h * 0.5, 1.0);
}
)";

const char* kMeshVs = R"(
precision highp float;
precision highp sampler2D;
uniform int u_cells;
uniform sampler2D u_height;
out float e_h;
void main() {
    int n = u_cells + 1;
    vec2 p = vec2(float(gl_VertexID % n), float(gl_VertexID / n)) / float(u_cells);
    float h = textureLod(u_height, p, 0.0).r;
    e_h = h;
    gl_Position = vec4(p * 2.0 - 1.0, h * 0.5, 1.0);
}
)";

const char* kTerrainFs = R"(
precision mediump float;
in float e_h;
out vec4 o_color;
void main() { o_color = vec4(e_h, e_h, e_h, 1.0); }
)";

GLuint link(const std::string& header, std::initializer_list<std::pair<GLenum, const char*>> stages) {
    GLuint prog = glCreateProgram();
    bool ok = true;
    for (const auto& st : stages) {
        const std::string source = header + st.second;
        const GLuint sh = compile(st.first, source.c_str());
        if (!sh) ok = false;
        else {
            glAttachShader(prog, sh);
            glDeleteShader(sh);
        }
    }
    if (ok) {
        glLinkProgram(prog);
        GLint linked = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[2048] = {};
            glGetProgramInfoLog(prog, sizeof log, nullptr, log);
            std::printf("GL: program link failed:\n%s\n", log);
            ok = false;
        }
    }
    if (!ok) {
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

struct Target {  // colour texture + depth renderbuffer
    GLuint fbo = 0, color = 0, depth = 0;
    int width = 0, height = 0;
    bool init(int w, int h) {
        width = w;
        height = h;
        glGenTextures(1, &color);
        glBindTexture(GL_TEXTURE_2D, color);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    void begin() const {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, width, height);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    void destroy() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteRenderbuffers(1, &depth);
        glDeleteTextures(1, &color);
    }
};

GLuint heightTexture(int edge) {
    std::vector<std::uint8_t> h(std::size_t(edge) * std::size_t(edge));
    for (int y = 0; y < edge; ++y)
        for (int x = 0; x < edge; ++x) {
            const double u = double(x) / edge, v = double(y) / edge;
            const double z = 0.5 + 0.25 * std::sin(6.0 * u + 1.0) * std::cos(5.0 * v) +
                             0.15 * std::sin(41.0 * u) * std::sin(37.0 * v) + 0.08 * std::sin(173.0 * (u + v));
            h[std::size_t(y) * std::size_t(edge) + std::size_t(x)] =
                std::uint8_t(std::clamp(z, 0.0, 1.0) * 255.0);
        }
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, edge, edge);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, edge, edge, GL_RED, GL_UNSIGNED_BYTE, h.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

template <class Draw>
double drawMs(const Target& t, int reps, Draw draw) {
    std::vector<double> v;
    for (int r = 0; r < reps; ++r) {
        glFinish();
        const std::int64_t t0 = nowNs();
        t.begin();
        draw();
        glFinish();
        v.push_back(toMs(double(nowNs() - t0)));
    }
    return median(v);
}

struct TessResult {
    std::string state = "not run";
    double ratioAtMax = 0;  // tess / mesh at full size, highest level
    int maxLevel = 0;
};

TessResult tessellation(const std::set<std::string>& glExt, int reps, int levelCap) {
    TessResult res;
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    const bool es32 = major > 3 || (major == 3 && minor >= 2);
    const bool ext = glExt.count("GL_EXT_tessellation_shader") > 0;
    const bool oes = glExt.count("GL_OES_tessellation_shader") > 0;
    std::printf("    source: %s\n", es32 ? "GLES 3.2 core" : ext ? "GL_EXT_tessellation_shader"
                                         : oes ? "GL_OES_tessellation_shader" : "none");
    if (!es32 && !((ext || oes) && major == 3 && minor >= 1)) {
        res.state = "missing";
        return res;
    }
    std::string header = "#version 320 es\n";
    if (!es32) header = std::string("#version 310 es\n#extension ") +
                        (ext ? "GL_EXT_tessellation_shader" : "GL_OES_tessellation_shader") + " : require\n";

    using PatchParameteri = void (*)(GLenum, GLint);
    auto patchParameteri = proc<PatchParameteri>("glPatchParameteri");
    if (!patchParameteri) patchParameteri = proc<PatchParameteri>("glPatchParameteriEXT");
    if (!patchParameteri) patchParameteri = proc<PatchParameteri>("glPatchParameteriOES");
    if (!patchParameteri) {
        res.state = "failed: no glPatchParameteri entry point";
        return res;
    }
    GLint maxLevel = 0, maxPatch = 0;
    glGetIntegerv(kMaxTessGenLevel, &maxLevel);
    glGetIntegerv(kMaxPatchVertices, &maxPatch);
    std::printf("    max tess gen level %d, max patch vertices %d\n", maxLevel, maxPatch);
    const bool countPrims = es32 || glExt.count("GL_EXT_geometry_shader") || glExt.count("GL_OES_geometry_shader");

    const GLuint tessProg = link(header, {{GL_VERTEX_SHADER, kPatchVs}, {kTessControlShader, kPatchTcs},
                                          {kTessEvaluationShader, kPatchTes}, {GL_FRAGMENT_SHADER, kTerrainFs}});
    const GLuint meshProg = link(header, {{GL_VERTEX_SHADER, kMeshVs}, {GL_FRAGMENT_SHADER, kTerrainFs}});
    Target full, tiny;
    if (!tessProg || !meshProg || !full.init(1920, 1080) || !tiny.init(64, 36)) {
        res.state = "failed: shaders or render targets (log above)";
        glDeleteProgram(tessProg);
        glDeleteProgram(meshProg);
        full.destroy();
        tiny.destroy();
        return res;
    }
    const GLuint height = heightTexture(1024);
    GLuint vao = 0, ibo = 0, query = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &ibo);
    glGenQueries(1, &query);
    glBindVertexArray(vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, height);
    glEnable(GL_DEPTH_TEST);
    glUseProgram(tessProg);
    glUniform1i(glGetUniformLocation(tessProg, "u_grid"), kPatchGrid);
    glUniform1i(glGetUniformLocation(tessProg, "u_height"), 0);
    const GLint uLevel = glGetUniformLocation(tessProg, "u_level");
    glUseProgram(meshProg);
    glUniform1i(glGetUniformLocation(meshProg, "u_height"), 0);
    const GLint uCells = glGetUniformLocation(meshProg, "u_cells");
    patchParameteri(kPatchVertices, 4);

    std::printf("    %dx%d quad patches vs. indexed grid, same triangles; height texture 1024x1024 R8;\n"
                "    glFinish, CPU clock, median of %d; full = 1920x1080, tiny = 64x36\n",
                kPatchGrid, kPatchGrid, reps);
    std::printf("    %5s %10s %10s %10s %9s %10s %10s %9s %10s\n", "level", "triangles", "tess full", "mesh full",
                "tess/mesh", "tess tiny", "mesh tiny", "tess/mesh", "generated");
    const int top = std::min(maxLevel, levelCap);
    for (int level = 1; level <= top; level *= 2) {
        const int cells = kPatchGrid * level;
        const long long triangles = 2LL * cells * cells;
        std::vector<GLuint> idx;
        idx.reserve(std::size_t(triangles) * 3);
        const GLuint n = GLuint(cells + 1);
        for (GLuint y = 0; y < GLuint(cells); ++y)
            for (GLuint x = 0; x < GLuint(cells); ++x) {
                const GLuint a = y * n + x, b = a + 1, c = a + n, d = c + 1;
                idx.insert(idx.end(), {a, b, d, a, d, c});
            }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(GLuint)), idx.data(), GL_STATIC_DRAW);

        auto drawTess = [&] {
            glUseProgram(tessProg);
            glUniform1f(uLevel, float(level));
            glDrawArrays(kPatches, 0, 4 * kPatchGrid * kPatchGrid);
        };
        auto drawMesh = [&] {
            glUseProgram(meshProg);
            glUniform1i(uCells, cells);
            glDrawElements(GL_TRIANGLES, GLsizei(idx.size()), GL_UNSIGNED_INT, nullptr);
        };
        drawMs(full, 1, drawTess);  // warm-up
        drawMs(full, 1, drawMesh);
        const double tf = drawMs(full, reps, drawTess), mf = drawMs(full, reps, drawMesh);
        const double tt = drawMs(tiny, reps, drawTess), mt = drawMs(tiny, reps, drawMesh);

        GLuint generated = 0;
        if (countPrims) {
            tiny.begin();
            glBeginQuery(kPrimitivesGenerated, query);
            drawTess();
            glEndQuery(kPrimitivesGenerated);
            glGetQueryObjectuiv(query, GL_QUERY_RESULT, &generated);
        }
        char gen[24] = "n/a";
        if (countPrims) std::snprintf(gen, sizeof gen, "%u", generated);
        std::printf("    %5d %10lld %8.3fms %8.3fms %9.2f %8.3fms %8.3fms %9.2f %10s\n", level, triangles, tf, mf,
                    mf > 0 ? tf / mf : 0.0, tt, mt, mt > 0 ? tt / mt : 0.0, gen);
        res.ratioAtMax = mf > 0 ? tf / mf : 0.0;
        res.maxLevel = level;
    }
    glDisable(GL_DEPTH_TEST);
    glDeleteQueries(1, &query);
    glDeleteBuffers(1, &ibo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &height);
    glDeleteProgram(tessProg);
    glDeleteProgram(meshProg);
    full.destroy();
    tiny.destroy();
    const GLenum error = glGetError();
    char text[64];
    std::snprintf(text, sizeof text, "failed: GL error 0x%04x", error);
    res.state = error == GL_NO_ERROR ? "ok" : text;
    return res;
}

// --- GPU clock (devfreq) -------------------------------------------------------------------

void printDevfreq() {
    std::puts("\n== devfreq (/sys/class/devfreq)");
    DIR* d = opendir("/sys/class/devfreq");
    if (!d) {
        std::puts("    none");
        return;
    }
    int found = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string base = std::string("/sys/class/devfreq/") + e->d_name + "/";
        char link[512] = {};
        const ssize_t len = readlink((base + "device").c_str(), link, sizeof link - 1);
        const std::string device = len > 0 ? std::string(link, std::size_t(len)) : "?";
        std::printf("    %s -> %s\n", e->d_name, device.c_str());
        for (const char* f : {"governor", "cur_freq", "min_freq", "max_freq", "available_frequencies"})
            std::printf("        %-22s %s\n", f, readFile(base + f).c_str());
        ++found;
    }
    closedir(d);
    if (!found) std::puts("    none");
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) {
        usage();
        return 1;
    }

    std::puts("== EGL");
    Context c;
    if (!createContext(o, c)) {
        destroyContext(c);
        return 77;
    }

    std::puts("\n== GLES");
    const std::set<std::string> glExt = splitWords(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)));
    std::printf("GL vendor:     %s\n", str(reinterpret_cast<const char*>(glGetString(GL_VENDOR))));
    std::printf("GL renderer:   %s\n", str(reinterpret_cast<const char*>(glGetString(GL_RENDERER))));
    std::printf("GL version:    %s\n", str(reinterpret_cast<const char*>(glGetString(GL_VERSION))));
    std::printf("GLSL version:  %s\n", str(reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION))));
    if (o.lists) printList("GL extensions", glExt);

    std::puts("\n== Extensions that matter for profiling");
    const char* wanted[] = {"GL_EXT_disjoint_timer_query", "GL_KHR_debug", "GL_EXT_debug_marker",
                            "GL_EXT_debug_label", "EGL_KHR_fence_sync", "EGL_KHR_wait_sync",
                            "EGL_ANDROID_native_fence_sync", "EGL_KHR_surfaceless_context",
                            "EGL_ANDROID_get_frame_timestamps", "EGL_EXT_buffer_age"};
    for (const char* name : wanted)
        std::printf("    %-34s %s\n", name, (glExt.count(name) || c.eglExt.count(name)) ? "yes" : "no");

    printDevfreq();

    Workload w;
    if (!w.init(o.size)) {
        destroyContext(c);
        return 77;
    }

    std::printf("\n== Load: %dx%d RGBA8, clear + full-screen fragment loop, median of %d\n", o.size, o.size, o.reps);
    finishMs(w, 1);  // warm-up: first use compiles and allocates
    int n = 16;
    while (finishMedianMs(w, n, 3) < o.targetMs && n < (1 << 22)) n *= 2;
    const double refN = finishMedianMs(w, n, o.reps);
    const double ref4n = finishMedianMs(w, 4 * n, o.reps);
    std::printf("A  glFinish, CPU clock: n = %d iterations\n", n);
    std::printf("    pass n   %8.3f ms\n    pass 4n  %8.3f ms   ratio 4n/n %.2f\n", refN, ref4n, refN > 0 ? ref4n / refN : 0.0);

    std::puts("B  GL_EXT_disjoint_timer_query");
    const MethodResult b = timerQuery(glExt, w, n, o.reps);
    if (b.state == "ok") printTimes(b, refN, ref4n);
    std::printf("    -> %s%s%s\n", b.state.c_str(), b.note.empty() ? "" : "; ", b.note.c_str());

    EglSync s;
    s.create = proc<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR");
    s.destroy = proc<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR");
    s.clientWait = proc<PFNEGLCLIENTWAITSYNCKHRPROC>("eglClientWaitSyncKHR");
    s.dupFd = proc<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>("eglDupNativeFenceFDANDROID");
    const bool haveSync = c.eglExt.count("EGL_KHR_fence_sync") && s.create && s.destroy && s.clientWait;

    std::puts("C  EGL fence + waiter thread, CPU clock at wake-up");
    MethodResult cr;
    std::string names;
    if (!haveSync) cr.state = "missing";
    else cr = fenced(c, s, w, false, n, o.reps, names);
    if (cr.state == "ok") printTimes(cr, refN, ref4n);
    std::printf("    -> %s%s%s\n", cr.state.c_str(), cr.note.empty() ? "" : "; ", cr.note.c_str());

    std::puts("D  native fence fd + kernel signal timestamp (sync_file)");
    MethodResult dr;
    if (!haveSync || !c.eglExt.count("EGL_ANDROID_native_fence_sync") || !s.dupFd) dr.state = "missing";
    else dr = fenced(c, s, w, true, n, o.reps, names);
    if (dr.state == "ok") {
        printTimes(dr, refN, ref4n);
        std::printf("    fence timeline: %s\n", names.c_str());
    }
    std::printf("    -> %s%s%s\n", dr.state.c_str(), dr.note.empty() ? "" : "; ", dr.note.c_str());

    std::puts("E  tessellation vs. ready-made mesh with the same triangles");
    TessResult e;
    if (o.tess) e = tessellation(glExt, o.reps, o.tessMaxLevel);
    std::printf("    -> %s\n", e.state.c_str());

    std::puts("\n== Summary");
    std::printf("    B timer query          %s\n", b.state.c_str());
    std::printf("    C EGL fence + thread   %s\n", cr.state.c_str());
    std::printf("    D native fence + ts    %s\n", dr.state.c_str());
    std::printf("    debug groups (PVRTune) %s\n", glExt.count("GL_KHR_debug") ? "GL_KHR_debug" : "no");
    if (e.state == "ok")
        std::printf("    E tessellation         ok, tess/mesh at level %d, full size: %.2f\n", e.maxLevel, e.ratioAtMax);
    else
        std::printf("    E tessellation         %s\n", e.state.c_str());
    const char* best = b.state == "ok" ? "B" : dr.state == "ok" ? "D" : cr.state == "ok" ? "C" : "A";
    std::printf("    best GPU timing method on this driver: %s\n", best);

    w.destroy();
    destroyContext(c);
    return 0;
}
