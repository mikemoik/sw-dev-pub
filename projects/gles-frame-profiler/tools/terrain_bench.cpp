// terrain_bench — hardware tessellation against geometry clipmaps for terrain, GLES 3.2 / EGL.
//
// Both methods render the same height field (procedural, DEM edge x 1 m, R16F texture with a
// full mip chain) along the same camera paths, with the same fragment shader, into an
// off-screen colour + depth target. Several terrains (--terrain), each stressing something
// else; see makeHeights. Each run sweeps one quality parameter per method:
//   tess  K: patches of 64 m, edge tessellation level = K * edge length / distance (1..64),
//            patches beyond the view distance dropped in the TCS; heights from the mip that
//            matches the triangle size (continuous in position, so shared edges agree).
//   clip  n: n x n cells per level, finest cell 1 m, levels doubling until they cover the view
//            distance; level 0 a full grid, the others rings around the finer level; vertices
//            morph to the coarser level towards the ring's outer edge (no cracks).
//   stream n: clip n, but each level reads its heights from a small texture of its own that
//            follows the camera (toroidal, GL_REPEAT): per frame only the texels that came into
//            a level's window are uploaded from the CPU copy of the mip chain, through a pixel
//            unpack buffer (PBO) or straight from client memory (--upload). Same picture as clip;
//            the difference is the streaming cost (CPU time and bytes per frame, GPU time).
// Frames are rendered one at a time (glFinish before each), timed on the CPU clock: submit time
// (until glFlush returns) and frame time (until glFinish returns); plus GPU time from
// GL_EXT_disjoint_timer_query if the driver has it. Triangles per frame from
// GL_PRIMITIVES_GENERATED. At 80x64 nearly only the geometry work is left.
// Error (full resolution, --error-frames, not timed): the distance to the surface per pixel
// against a reference of 1 m triangles everywhere (mip 0), within 95 % of the view distance;
// relative error mean / p95 over pixels where both see terrain, plus the share of pixels where
// only one of them does (silhouette).
//
// Exit codes: 0 ok, 1 usage error, 2 a run failed, 77 no usable GLES context (ctest: skipped).

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <time.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// GLES 3.2 / EXT values, spelled out so that older gl2ext.h headers in a target sysroot build too.
constexpr GLenum kPatches = 0x000E;
constexpr GLenum kPatchVertices = 0x8E72;
constexpr GLenum kTessControlShader = 0x8E88;
constexpr GLenum kTessEvaluationShader = 0x8E87;
constexpr GLenum kMaxTessGenLevel = 0x8E7E;
constexpr GLenum kPrimitivesGenerated = 0x8C87;
constexpr GLenum kTimeElapsed = 0x88BF;
constexpr GLenum kGpuDisjoint = 0x8FBB;
constexpr GLenum kDebugSourceApplication = 0x824A;

constexpr double kPi = 3.14159265358979323846;
constexpr float kPatchSize = 64.0f;  // tessellation patch edge, m

// --- helpers -------------------------------------------------------------------------------

std::int64_t nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

double toMs(std::int64_t ns) { return double(ns) / 1e6; }

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t i = std::min(v.size() - 1, std::size_t(p * double(v.size() - 1) + 0.5));
    return v[i];
}

std::set<std::string> splitWords(const char* s) {
    std::set<std::string> out;
    if (!s) return out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.insert(w);
    return out;
}

std::vector<int> parseList(const std::string& s) {
    std::vector<int> out;
    std::istringstream in(s);
    for (std::string item; std::getline(in, item, ',');)
        if (!item.empty()) out.push_back(std::atoi(item.c_str()));
    return out;
}

template <class F>
F proc(const char* name) {
    return reinterpret_cast<F>(eglGetProcAddress(name));
}

// --- options -------------------------------------------------------------------------------

struct Options {
    std::string platform = "auto";
    std::string methods = "tess,clip,stream";
    std::string upload = "pbo";  // stream: pbo, direct or both
    std::string scenarios = "drive,fly";
    std::string resolutions = "full";
    std::string terrains = "hills";
    std::vector<int> tessK = {4, 8, 16, 32, 64};
    std::vector<int> clipN = {32, 64, 128, 256};
    int dem = 8192;          // height field edge in samples (1 m each)
    float viewDist = 3000;   // m
    float speedKmh = 100;    // drive scenario
    int warmup = 30;
    int frames = 300;
    int errorFrames = 4;     // frames per run measured against the reference (full resolution)
    std::string csv;
    std::string dumpDir;
    double loopSeconds = 0;  // > 0: render the first method/param/scenario/resolution this long
};

void usage() {
    std::puts(
        "usage: terrain_bench [--methods tess,clip,stream] [--upload pbo|direct|pbo,direct]\n"
        "                     [--scenarios drive,fly] [--res full|full,tiny]\n"
        "                     [--terrain hills,flat,ridges,terraces,fins|all]\n"
        "                     [--tess-k 4,8,16,32,64] [--clip-n 32,64,128,256] [--dem 8192]\n"
        "                     [--view-dist 3000] [--speed-kmh 100] [--warmup 30] [--frames 300]\n"
        "                     [--error-frames 4] [--csv FILE] [--dump-dir DIR] [--loop SECONDS]\n"
        "                     [--platform auto|surfaceless|default]");
}

const char* const kTerrains[] = {"hills", "flat", "ridges", "terraces", "fins"};

// Radius of the camera paths around the centre: 1.5 km, smaller if the view would leave the
// height field (the path wobbles by 60 m, plus 40 m margin).
double pathRadius(const Options& o) { return std::min(1500.0, 0.5 * o.dem - o.viewDist - 100.0); }

bool listed(const std::string& list, const char* item);

bool parse(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return false;
        const std::string v = argv[++i];
        if (a == "--methods") o.methods = v;
        else if (a == "--upload") o.upload = v;
        else if (a == "--scenarios") o.scenarios = v;
        else if (a == "--res") o.resolutions = v;
        else if (a == "--terrain") o.terrains = v == "all" ? "hills,flat,ridges,terraces,fins" : v;
        else if (a == "--error-frames") o.errorFrames = std::atoi(v.c_str());
        else if (a == "--tess-k") o.tessK = parseList(v);
        else if (a == "--clip-n") o.clipN = parseList(v);
        else if (a == "--dem") o.dem = std::atoi(v.c_str());
        else if (a == "--view-dist") o.viewDist = float(std::atof(v.c_str()));
        else if (a == "--speed-kmh") o.speedKmh = float(std::atof(v.c_str()));
        else if (a == "--warmup") o.warmup = std::atoi(v.c_str());
        else if (a == "--frames") o.frames = std::atoi(v.c_str());
        else if (a == "--csv") o.csv = v;
        else if (a == "--dump-dir") o.dumpDir = v;
        else if (a == "--loop") o.loopSeconds = std::atof(v.c_str());
        else if (a == "--platform") o.platform = v;
        else return false;
    }
    for (int n : o.clipN)
        if (n < 32 || n % 4) return false;  // the morph band must stay clear of the finer level
    for (int k : o.tessK)
        if (k < 1) return false;
    std::istringstream up(o.upload);
    for (std::string w; std::getline(up, w, ',');)
        if (w != "pbo" && w != "direct") return false;
    std::istringstream in(o.terrains);
    for (std::string w; std::getline(in, w, ',');)
        if (std::find(std::begin(kTerrains), std::end(kTerrains), w) == std::end(kTerrains)) return false;
    const bool demOk = o.dem >= 256 && (o.dem & (o.dem - 1)) == 0;
    if (demOk && pathRadius(o) < 100) {
        std::printf("--view-dist %.0f needs --dem %d or more\n", o.viewDist, 2 * int(o.viewDist + 200));
        return false;
    }
    return demOk && o.viewDist > 10 && o.frames >= 1 && o.warmup >= 0 && o.errorFrames >= 0 &&
           o.errorFrames <= o.frames && !o.tessK.empty() && !o.clipN.empty();
}

bool listed(const std::string& list, const char* item) {
    std::istringstream in(list);
    for (std::string w; std::getline(in, w, ',');)
        if (w == item) return true;
    return false;
}

// --- EGL context (off-screen) --------------------------------------------------------------

struct Context {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
};

bool createContext(const std::string& platform, Context& c) {
    const std::set<std::string> client = splitWords(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS));
    if (platform != "default" && client.count("EGL_MESA_platform_surfaceless")) {
        if (auto get = proc<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT"))
            c.dpy = get(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    }
    if (c.dpy == EGL_NO_DISPLAY && platform != "surfaceless") c.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (c.dpy == EGL_NO_DISPLAY || !eglInitialize(c.dpy, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API))
        return false;
    const bool surfaceless = splitWords(eglQueryString(c.dpy, EGL_EXTENSIONS)).count("EGL_KHR_surfaceless_context") > 0;
    const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE,
                                    surfaceless ? 0 : EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (!eglChooseConfig(c.dpy, configAttribs, &config, 1, &count) || count < 1) return false;
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    c.ctx = eglCreateContext(c.dpy, config, EGL_NO_CONTEXT, contextAttribs);
    if (c.ctx == EGL_NO_CONTEXT) return false;
    if (!surfaceless) {
        const EGLint pbufferAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        c.surf = eglCreatePbufferSurface(c.dpy, config, pbufferAttribs);
        if (c.surf == EGL_NO_SURFACE) return false;
    }
    return eglMakeCurrent(c.dpy, c.surf, c.surf, c.ctx) == EGL_TRUE;
}

void destroyContext(Context& c) {
    if (c.dpy == EGL_NO_DISPLAY) return;
    eglMakeCurrent(c.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (c.surf != EGL_NO_SURFACE) eglDestroySurface(c.dpy, c.surf);
    if (c.ctx != EGL_NO_CONTEXT) eglDestroyContext(c.dpy, c.ctx);
    eglTerminate(c.dpy);
}

// --- height field --------------------------------------------------------------------------

float hash2(int x, int y) {
    std::uint32_t h = std::uint32_t(x) * 374761393u + std::uint32_t(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float(h ^ (h >> 16)) / 4294967295.0f;
}

float valueNoise(float x, float y) {
    const float fx = std::floor(x), fy = std::floor(y);
    const int ix = int(fx), iy = int(fy);
    float tx = x - fx, ty = y - fy;
    tx = tx * tx * (3 - 2 * tx);
    ty = ty * ty * (3 - 2 * ty);
    const float a = hash2(ix, iy), b = hash2(ix + 1, iy), c = hash2(ix, iy + 1), d = hash2(ix + 1, iy + 1);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty;
}

// Rolling hills: 11 octaves of value noise, 0..~400 m, features from 1.5 km down to ~1.5 m.
float hills(float x, float y) {
    float sum = 0, amp = 200, freq = 1.0f / 1500.0f;
    for (int o = 0; o < 11; ++o) {
        sum += amp * valueNoise(x * freq + 17.0f * float(o), y * freq);
        amp *= 0.5f;
        freq *= 2.0f;
    }
    return sum;
}

float smoothstep(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// The terrains. Both LOD rules look only at the distance, so the triangle count hardly depends
// on the terrain; the terrain decides the error and the overdraw.
//   hills     the default (above).
//   flat      0 m everywhere: no error possible, least overdraw; the lower bound.
//   ridges    ridged noise, 0..~500 m: sharp crests at every scale, which coarse levels and
//             low K flatten (silhouette error far away).
//   terraces  the hills cut into 25 m steps with cliffs a few metres wide: vertical detail that
//             a distance-based LOD drops first (clip: in the morph bands; tess: mip by distance).
//   fins      26 radial walls, 80 m high and ~30 m thick, across both camera paths, on flat
//             hills: high depth complexity. tess draws its patches in a fixed row order (partly
//             back to front), clip from fine to coarse (front to back).
float terrainAt(const std::string& terrain, int edge, float x, float y) {
    if (terrain == "flat") return 0.0f;
    if (terrain == "ridges") {
        float sum = 0, amp = 250, freq = 1.0f / 1500.0f;
        for (int o = 0; o < 10; ++o) {
            const float r = 1.0f - std::fabs(2.0f * valueNoise(x * freq + 17.0f * float(o), y * freq) - 1.0f);
            sum += amp * r * r;
            amp *= 0.5f;
            freq *= 2.0f;
        }
        return sum;
    }
    if (terrain == "terraces") {
        const float t = hills(x, y) / 25.0f, f = std::floor(t);
        return 25.0f * (f + smoothstep(0.9f, 1.0f, t - f));
    }
    if (terrain == "fins") {
        const float dx = x - 0.5f * float(edge), dy = y - 0.5f * float(edge);
        const float r = std::sqrt(dx * dx + dy * dy);
        const float w = 1.0f - std::fabs(std::sin(26.0f * std::atan2(dy, dx)));
        return 0.25f * hills(x, y) + 80.0f * w * w * w * w * std::min(1.0f, r / 400.0f);
    }
    return hills(x, y);
}

std::vector<float> makeHeights(int edge, const std::string& terrain) {
    std::vector<float> h(std::size_t(edge) * std::size_t(edge));
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
        pool.emplace_back([&, t] {
            for (int y = int(t); y < edge; y += int(threads))
                for (int x = 0; x < edge; ++x)
                    h[std::size_t(y) * std::size_t(edge) + std::size_t(x)] = terrainAt(terrain, edge, float(x), float(y));
        });
    for (std::thread& t : pool) t.join();
    return h;
}

// As the shaders read it: texel centres at +0.5 m.
float heightAt(const std::vector<float>& h, int edge, float x, float z) {
    x = std::clamp(x - 0.5f, 0.0f, float(edge - 1) - 0.001f);
    z = std::clamp(z - 0.5f, 0.0f, float(edge - 1) - 0.001f);
    const int ix = int(x), iz = int(z);
    const float tx = x - float(ix), tz = z - float(iz);
    auto at = [&](int a, int b) { return h[std::size_t(b) * std::size_t(edge) + std::size_t(a)]; };
    const float top = at(ix, iz) + (at(ix + 1, iz) - at(ix, iz)) * tx;
    const float bottom = at(ix, iz + 1) + (at(ix + 1, iz + 1) - at(ix, iz + 1)) * tx;
    return top + (bottom - top) * tz;
}

std::uint16_t toHalf(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int exponent = int((x >> 23) & 0xffu) - 127 + 15;
    const std::uint32_t mantissa = x & 0x7fffffu;
    if (exponent <= 0) return std::uint16_t(sign);
    if (exponent >= 31) return std::uint16_t(sign | 0x7c00u);
    return std::uint16_t(sign | (std::uint32_t(exponent) << 10) | ((mantissa + 0x1000u) >> 13));
}

// R16F texture with every mip level (box filter on the CPU: R16F mip generation by the driver
// needs a colour-renderable R16F, which GLES 3.0/3.1 does not promise).
// keep: if set, receives the R16F data of every mip level (the source for streaming).
GLuint heightTexture(const std::vector<float>& base, int edge, std::vector<std::vector<std::uint16_t>>* keep) {
    if (keep) keep->clear();
    int levels = 1;
    while ((edge >> (levels - 1)) > 1) ++levels;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, levels, GL_R16F, edge, edge);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    std::vector<float> level, next;  // mip 1 and up; mip 0 is read from `base` directly
    std::vector<std::uint16_t> half;
    for (int l = 0, e = edge; l < levels; ++l, e /= 2) {
        const std::vector<float>& cur = l == 0 ? base : level;
        half.resize(cur.size());
        std::transform(cur.begin(), cur.end(), half.begin(), toHalf);
        glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, e, e, GL_RED, GL_HALF_FLOAT, half.data());
        if (keep) keep->push_back(half);
        if (e == 1) break;
        const int n = e / 2;
        next.assign(std::size_t(n) * std::size_t(n), 0.0f);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const std::size_t i = std::size_t(2 * y) * std::size_t(e) + std::size_t(2 * x);
                next[std::size_t(y) * std::size_t(n) + std::size_t(x)] =
                    0.25f * (cur[i] + cur[i + 1] + cur[i + std::size_t(e)] + cur[i + std::size_t(e) + 1]);
            }
        level.swap(next);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

// --- camera --------------------------------------------------------------------------------

struct Mat4 {
    float m[16] = {};  // column-major
};

Mat4 multiply(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}

Mat4 perspective(float fovyRad, float aspect, float zNear, float zFar) {
    Mat4 p;
    const float f = 1.0f / std::tan(fovyRad / 2);
    p.m[0] = f / aspect;
    p.m[5] = f;
    p.m[10] = (zFar + zNear) / (zNear - zFar);
    p.m[11] = -1;
    p.m[14] = 2 * zFar * zNear / (zNear - zFar);
    return p;
}

Mat4 lookAt(const float eye[3], const float dir[3]) {
    auto normalize = [](float v[3]) {
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int i = 0; i < 3; ++i) v[i] /= l;
    };
    float f[3] = {dir[0], dir[1], dir[2]};
    normalize(f);
    float s[3] = {f[1] * 0 - f[2] * 1, f[2] * 0 - f[0] * 0, f[0] * 1 - f[1] * 0};  // f x up(0,1,0)
    normalize(s);
    const float u[3] = {s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0]};
    Mat4 v;
    v.m[0] = s[0], v.m[4] = s[1], v.m[8] = s[2];
    v.m[1] = u[0], v.m[5] = u[1], v.m[9] = u[2];
    v.m[2] = -f[0], v.m[6] = -f[1], v.m[10] = -f[2];
    v.m[12] = -(s[0] * eye[0] + s[1] * eye[1] + s[2] * eye[2]);
    v.m[13] = -(u[0] * eye[0] + u[1] * eye[1] + u[2] * eye[2]);
    v.m[14] = f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2];
    v.m[15] = 1;
    return v;
}

struct Camera {
    float eye[3];
    Mat4 viewProj;
};

// Both scenarios follow a wavy circle around the centre of the height field (pathRadius).
// drive: 1.5 m above the ground at --speed-kmh, looking 2 degrees down.
// fly:   300 m above the ground at 100 m/s, looking 20 degrees down.
Camera cameraAt(const std::string& scenario, double t, const std::vector<float>& h, int edge,
                const Options& o, float aspect) {
    const bool drive = scenario == "drive";
    const double speed = drive ? o.speedKmh / 3.6 : 100.0;
    const double radius = pathRadius(o);
    auto pos = [&](double tt, double& x, double& z) {
        const double a = speed * tt / radius;
        const double r = radius + 60.0 * std::sin(0.05 * tt);
        x = 0.5 * edge + r * std::cos(a);
        z = 0.5 * edge + r * std::sin(a);
    };
    double x0, z0, x1, z1;
    pos(t, x0, z0);
    pos(t + 0.2, x1, z1);
    Camera c;
    c.eye[0] = float(x0);
    c.eye[2] = float(z0);
    c.eye[1] = heightAt(h, edge, c.eye[0], c.eye[2]) + (drive ? 1.5f : 300.0f);
    const float pitch = float((drive ? -2.0 : -20.0) * kPi / 180.0);
    float dir[3] = {float(x1 - x0), 0, float(z1 - z0)};
    const float l = std::sqrt(dir[0] * dir[0] + dir[2] * dir[2]);
    dir[0] = dir[0] / l * std::cos(pitch);
    dir[2] = dir[2] / l * std::cos(pitch);
    dir[1] = std::sin(pitch);
    c.viewProj = multiply(perspective(float(50.0 * kPi / 180.0), aspect, drive ? 0.3f : 2.0f, o.viewDist * 1.5f),
                          lookAt(c.eye, dir));
    return c;
}

// --- shaders -------------------------------------------------------------------------------

const char* kFs = R"(
precision highp float;
uniform vec3 u_cam;
uniform float u_viewDist;
in vec3 v_world;
out vec4 o_color;
void main() {
#ifdef ERROR_PASS
    // distance in 1/1024 m as 24 bits in RGB; cleared to white = sky
    if (length(v_world.xz - u_cam.xz) > 0.95 * u_viewDist) discard;
    uint q = uint(min(length(v_world - u_cam) * 1024.0, 16777214.0));
    o_color = vec4(float(q & 255u), float((q >> 8u) & 255u), float(q >> 16u), 255.0) / 255.0;
    return;
#endif
    vec3 n = normalize(cross(dFdx(v_world), dFdy(v_world)));
    if (n.y < 0.0) n = -n;
    float light = clamp(dot(n, normalize(vec3(0.4, 0.8, 0.3))), 0.0, 1.0);
    vec3 base = mix(vec3(0.25, 0.45, 0.2), vec3(0.55, 0.5, 0.45), clamp(v_world.y / 300.0, 0.0, 1.0));
    float fog = clamp(length(v_world - u_cam) / u_viewDist, 0.0, 1.0);
    o_color = vec4(mix(base * (0.3 + 0.7 * light), vec3(0.7, 0.8, 0.9), fog * fog), 1.0);
}
)";

// Clipmap level: grid vertex (i, j) of (n+1)^2, cell size u_cell, mip u_lod. Towards the outer
// edge (Chebyshev distance from the camera) odd vertices slide onto their even neighbour and the
// height blends to the next mip, so the outer edge matches the coarser level exactly.
// STREAM: the same heights from layers u_lod and u_lod + 1 of the streamed texture array (level
// l's texel x at x mod u_tex), blended as trilinear filtering blends the two mips.
const char* kClipVs = R"(
precision highp float;
precision highp sampler2D;
uniform sampler2D u_height;
uniform mat4 u_viewProj;
uniform vec3 u_cam;
uniform vec2 u_origin;
uniform float u_cell;
uniform float u_lod;
uniform int u_n;
uniform float u_morphStart;
uniform float u_morphWidth;
uniform float u_worldSize;
#ifdef STREAM
uniform highp sampler2DArray u_levels;
uniform float u_tex;
float levelHeight(vec2 xz, float layer, float cell) {
    return textureLod(u_levels, vec3(xz / (cell * u_tex), layer), 0.0).r;
}
#endif
out vec3 v_world;
void main() {
    int n1 = u_n + 1;
    vec2 g = vec2(float(gl_VertexID % n1), float(gl_VertexID / n1));
    vec2 xz = u_origin + g * u_cell;
    vec2 d = abs(xz - u_cam.xz);
    float alpha = clamp((max(d.x, d.y) - u_morphStart) / u_morphWidth, 0.0, 1.0);
    xz -= fract(g * 0.5) * 2.0 * u_cell * alpha;
#ifdef STREAM
    float h = mix(levelHeight(xz, u_lod, u_cell), levelHeight(xz, u_lod + 1.0, 2.0 * u_cell), alpha);
#else
    float h = textureLod(u_height, xz / u_worldSize, u_lod + alpha).r;
#endif
    v_world = vec3(xz.x, h, xz.y);
    gl_Position = u_viewProj * vec4(v_world, 1.0);
}
)";

const char* kTessVs = R"(
precision highp float;
uniform vec2 u_patchOrigin;
uniform int u_patches;
uniform float u_patchSize;
out vec2 v_xz;
void main() {
    int p = gl_VertexID / 4;
    int c = gl_VertexID % 4;
    ivec2 cell = ivec2(p % u_patches, p / u_patches);
    ivec2 corner = ivec2(c & 1, c >> 1);
    v_xz = u_patchOrigin + vec2(cell + corner) * u_patchSize;
}
)";

// Edge level from the edge's own midpoint, so both patches of an edge pick the same level.
const char* kTessTcs = R"(
layout(vertices = 4) out;
precision highp float;
precision highp sampler2D;
uniform sampler2D u_height;
uniform vec3 u_cam;
uniform float u_k;
uniform float u_maxLevel;
uniform float u_viewDist;
uniform float u_patchSize;
uniform float u_worldSize;
in vec2 v_xz[];
out vec2 c_xz[];
float edgeLevel(vec2 a, vec2 b) {
    vec2 m = 0.5 * (a + b);
    float h = textureLod(u_height, m / u_worldSize, 6.0).r;
    float d = max(distance(vec3(m.x, h, m.y), u_cam), 1.0);
    return clamp(u_k * distance(a, b) / d, 1.0, u_maxLevel);
}
void main() {
    c_xz[gl_InvocationID] = v_xz[gl_InvocationID];
    if (gl_InvocationID == 0) {
        vec2 center = 0.25 * (v_xz[0] + v_xz[1] + v_xz[2] + v_xz[3]);
        vec2 outside = max(abs(center - u_cam.xz) - 0.5 * u_patchSize, 0.0);
        if (length(outside) > u_viewDist) {
            gl_TessLevelOuter[0] = 0.0;
            gl_TessLevelOuter[1] = 0.0;
            gl_TessLevelOuter[2] = 0.0;
            gl_TessLevelOuter[3] = 0.0;
            gl_TessLevelInner[0] = 0.0;
            gl_TessLevelInner[1] = 0.0;
        } else {
            gl_TessLevelOuter[0] = edgeLevel(v_xz[0], v_xz[2]);
            gl_TessLevelOuter[1] = edgeLevel(v_xz[0], v_xz[1]);
            gl_TessLevelOuter[2] = edgeLevel(v_xz[1], v_xz[3]);
            gl_TessLevelOuter[3] = edgeLevel(v_xz[2], v_xz[3]);
            gl_TessLevelInner[0] = max(gl_TessLevelOuter[1], gl_TessLevelOuter[3]);
            gl_TessLevelInner[1] = max(gl_TessLevelOuter[0], gl_TessLevelOuter[2]);
        }
    }
}
)";

// Mip from the triangle size at this distance (about distance / K metres), per vertex.
const char* kTessTes = R"(
layout(quads, equal_spacing, ccw) in;
precision highp float;
precision highp sampler2D;
uniform sampler2D u_height;
uniform mat4 u_viewProj;
uniform vec3 u_cam;
uniform float u_k;
uniform float u_worldSize;
in vec2 c_xz[];
out vec3 v_world;
void main() {
    vec2 xz = mix(mix(c_xz[0], c_xz[1], gl_TessCoord.x), mix(c_xz[2], c_xz[3], gl_TessCoord.x), gl_TessCoord.y);
    float d = max(distance(xz, u_cam.xz), 1.0);
    float lod = clamp(log2(max(d / u_k, 1.0)), 0.0, 14.0);
    float h = textureLod(u_height, xz / u_worldSize, lod).r;
    v_world = vec3(xz.x, h, xz.y);
    gl_Position = u_viewProj * vec4(v_world, 1.0);
}
)";

GLuint compile(GLenum type, const std::string& source) {
    GLuint s = glCreateShader(type);
    const char* text = source.c_str();
    glShaderSource(s, 1, &text, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::printf("GL: shader compile failed:\n%s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link(const std::string& header, const std::vector<std::pair<GLenum, const char*>>& stages) {
    GLuint prog = glCreateProgram();
    for (const auto& st : stages) {
        const GLuint sh = compile(st.first, header + st.second);
        if (!sh) {
            glDeleteProgram(prog);
            return 0;
        }
        glAttachShader(prog, sh);
        glDeleteShader(sh);
    }
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetProgramInfoLog(prog, sizeof log, nullptr, log);
        std::printf("GL: program link failed:\n%s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

// --- render target -------------------------------------------------------------------------

struct Target {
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
    void destroy() {
        glDeleteFramebuffers(1, &fbo);
        glDeleteRenderbuffers(1, &depth);
        glDeleteTextures(1, &color);
    }
};

bool writePpm(const std::string& path, const Target& t) {
    std::vector<std::uint8_t> rgba(std::size_t(t.width) * std::size_t(t.height) * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, t.width, t.height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f << "P6\n" << t.width << " " << t.height << "\n255\n";
    for (int y = t.height - 1; y >= 0; --y)
        for (int x = 0; x < t.width; ++x)
            f.write(reinterpret_cast<const char*>(&rgba[(std::size_t(y) * std::size_t(t.width) + std::size_t(x)) * 4]), 3);
    return bool(f);
}

// --- the two methods -----------------------------------------------------------------------

struct Uniforms {  // locations, by name, of one program
    GLuint prog = 0;
    GLint get(const char* name) const { return glGetUniformLocation(prog, name); }
};

struct Scene {
    int dem = 0;
    float viewDist = 0;
    GLuint height = 0;
    GLuint tessProg = 0, clipProg = 0;
    GLuint streamProg = 0;
    GLuint tessErrProg = 0, clipErrProg = 0, streamErrProg = 0;  // with the distance output (ERROR_PASS)
    std::vector<std::vector<std::uint16_t>> mips;  // R16F mip chain on the CPU: the streaming source
    GLint maxTessLevel = 0;
    GLenum tessFrontFace = GL_CW;  // GL_CCW if the driver flips the tessellator's winding
    GLuint vao = 0;
    // clipmap index buffers, per n: [0] full grid, [1..4] ring with the hole at (n/4 + dx, n/4 + dy)
    struct ClipBuffers {
        int n = 0;
        GLuint ibo[5] = {};
        GLsizei count[5] = {};
    };
    std::vector<ClipBuffers> clip;
    ClipBuffers refTile;                 // reference: tiles of kRefTile x kRefTile cells of 1 m
    std::vector<float> tileMin, tileMax;  // height range per reference tile
};

constexpr int kRefTile = 256;

Scene::ClipBuffers makeClipBuffers(int n) {
    Scene::ClipBuffers b;
    b.n = n;
    glGenBuffers(5, b.ibo);
    const GLuint n1 = GLuint(n + 1);
    for (int variant = 0; variant < 5; ++variant) {
        const int hx = variant == 0 ? -1 : n / 4 + ((variant - 1) & 1);
        const int hy = variant == 0 ? -1 : n / 4 + ((variant - 1) >> 1);
        std::vector<GLuint> idx;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                if (variant && x >= hx && x < hx + n / 2 && y >= hy && y < hy + n / 2) continue;
                const GLuint a = GLuint(y) * n1 + GLuint(x), bb = a + 1, c = a + n1, d = c + 1;
                idx.insert(idx.end(), {a, bb, d, a, d, c});
            }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b.ibo[variant]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx.size() * sizeof(GLuint)), idx.data(), GL_STATIC_DRAW);
        b.count[variant] = GLsizei(idx.size());
    }
    return b;
}

void setCommon(GLuint prog, const Scene& s, const Camera& cam) {
    glUseProgram(prog);
    glUniformMatrix4fv(glGetUniformLocation(prog, "u_viewProj"), 1, GL_FALSE, cam.viewProj.m);
    glUniform3fv(glGetUniformLocation(prog, "u_cam"), 1, cam.eye);
    glUniform1f(glGetUniformLocation(prog, "u_viewDist"), s.viewDist);
    glUniform1f(glGetUniformLocation(prog, "u_worldSize"), float(s.dem));
    glUniform1i(glGetUniformLocation(prog, "u_height"), 0);
}

double snapDown(double v, double q) { return std::floor(v / q) * q; }

// Levels of an n x n clipmap: the coarsest level's half extent must reach the view distance.
int clipLevels(int n, float viewDist) {
    int levels = 1;
    while (0.5 * n * std::ldexp(1.0, levels - 1) < viewDist) ++levels;
    return levels;
}

// Grid origin (world, m) of level l: snapped to twice the cell, so that the finer level sits
// n/4 or n/4 + 1 cells in and a ring needs one of four index buffers.
void clipOrigin(const Camera& cam, int l, int n, double origin[2]) {
    const double cell = std::ldexp(1.0, l);
    for (int a = 0; a < 2; ++a) origin[a] = snapDown(cam.eye[a * 2], 2 * cell) - 0.5 * n * cell;
}

// --- streamed clipmap ----------------------------------------------------------------------

// Each level l keeps its heights in a layer of its own, T x T texels (T = n + 4) of 2^l m:
// texel x of level l (in units of its cell, from the world origin) lives at x mod T, so
// GL_REPEAT does the toroidal addressing. Layer `levels` serves the coarsest level's morph.
// The window of a layer starts 2 texels before its level's grid origin: the grid's n + 1
// vertices plus the bilinear neighbours fit, and so does the finer level's morph target.
// When the window moves, only the columns and rows that came in are uploaded (two strips,
// split where they wrap), from the CPU mip chain (Scene::mips, edge-clamped like the texture).
// A real app would read them from disk or decompress them; that cost is not modelled.
struct Stream {
    int n = 0, size = 0, layers = 0;
    bool pbo = true;                         // upload through a pixel unpack buffer, else from client memory
    GLuint tex = 0;
    GLuint pbos[3] = {};                     // ring, orphaned on map
    int ring = 0;
    std::vector<std::array<long, 2>> window;  // first texel per layer, x and z, in the level's texels
    bool resident = false;
    std::vector<std::uint16_t> staging;       // direct uploads
};

struct StreamFrame {  // one update
    std::size_t bytes = 0;
    int uploads = 0;  // glTexSubImage3D calls
    bool ok = true;
};

Stream makeStream(int n, float viewDist, bool pbo) {
    Stream st;
    st.n = n;
    st.size = n + 4;
    st.layers = clipLevels(n, viewDist) + 1;
    st.pbo = pbo;
    st.window.assign(std::size_t(st.layers), {0, 0});
    glGenTextures(1, &st.tex);
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.tex);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_R16F, st.size, st.size, st.layers);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    if (pbo) {
        const GLsizeiptr bytes = GLsizeiptr(st.size) * st.size * st.layers * 2;  // a full reload
        glGenBuffers(3, st.pbos);
        for (GLuint b : st.pbos) {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, b);
            glBufferData(GL_PIXEL_UNPACK_BUFFER, bytes, nullptr, GL_STREAM_DRAW);
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    return st;
}

void destroyStream(Stream& st) {
    if (st.pbo) glDeleteBuffers(3, st.pbos);
    glDeleteTextures(1, &st.tex);
    st = Stream{};
}

// Brings every layer's window to the camera: uploads what came in since the last call (all
// of it on the first call or after a jump of a window or more).
StreamFrame updateStream(Stream& st, const Scene& s, const Camera& cam) {
    struct Piece {
        int layer;
        long x, z;   // first texel, in the level's texels
        int w, h;
        int tx, tz;  // where it goes in the layer
        std::size_t offset;
    };
    const long T = st.size;
    std::vector<Piece> pieces;
    std::size_t bytes = 0;
    auto add = [&](int layer, long x, long z, long w, long h) {  // split where it wraps
        if (w <= 0 || h <= 0) return;
        const long x0 = ((x % T) + T) % T, z0 = ((z % T) + T) % T;
        for (long dz = 0; dz < h;) {
            const long ph = std::min(h - dz, T - (z0 + dz) % T);
            for (long dx = 0; dx < w;) {
                const long pw = std::min(w - dx, T - (x0 + dx) % T);
                pieces.push_back({layer, x + dx, z + dz, int(pw), int(ph), int((x0 + dx) % T), int((z0 + dz) % T), bytes});
                bytes += std::size_t(pw * ph) * 2;
                dx += pw;
            }
            dz += ph;
        }
    };
    for (int l = 0; l < st.layers; ++l) {
        double origin[2];
        clipOrigin(cam, l, st.n, origin);
        const double cell = std::ldexp(1.0, l);
        const long wx = std::lround(origin[0] / cell) - 2, wz = std::lround(origin[1] / cell) - 2;
        std::array<long, 2>& w = st.window[std::size_t(l)];
        if (!st.resident || std::labs(wx - w[0]) >= T || std::labs(wz - w[1]) >= T) {
            add(l, wx, wz, T, T);
        } else {
            if (wx != w[0])  // new columns, full height
                add(l, wx > w[0] ? w[0] + T : wx, wz, std::labs(wx - w[0]), T);
            if (wz != w[1])  // new rows, without the columns above
                add(l, std::max(wx, w[0]), wz > w[1] ? w[1] + T : wz, T - std::labs(wx - w[0]), std::labs(wz - w[1]));
        }
        w = {wx, wz};
    }
    st.resident = true;
    StreamFrame f;
    f.bytes = bytes;
    f.uploads = int(pieces.size());
    if (pieces.empty()) return f;

    std::uint16_t* dst = nullptr;
    if (st.pbo) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, st.pbos[st.ring]);
        st.ring = (st.ring + 1) % 3;
        dst = static_cast<std::uint16_t*>(
            glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, GLsizeiptr(bytes), GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT));
        if (!dst) {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            f.ok = false;
            return f;
        }
    } else {
        st.staging.resize(bytes / 2);
        dst = st.staging.data();
    }
    for (const Piece& p : pieces) {  // copy from the mip, clamped at the edge like the texture
        const std::vector<std::uint16_t>& mip = s.mips[std::min(std::size_t(p.layer), s.mips.size() - 1)];
        const long e = std::max(1, s.dem >> p.layer);
        std::uint16_t* out = dst + p.offset / 2;
        for (int r = 0; r < p.h; ++r) {
            const std::uint16_t* row = mip.data() + std::size_t(std::clamp(p.z + r, 0L, e - 1)) * std::size_t(e);
            if (p.x >= 0 && p.x + p.w <= e) {
                std::memcpy(out, row + p.x, std::size_t(p.w) * 2);
            } else {
                for (int c = 0; c < p.w; ++c) out[c] = row[std::clamp(p.x + c, 0L, e - 1)];
            }
            out += p.w;
        }
    }
    if (st.pbo && !glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER)) f.ok = false;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.tex);
    for (const Piece& p : pieces) {
        const void* src = st.pbo ? reinterpret_cast<const void*>(p.offset) : static_cast<const void*>(dst + p.offset / 2);
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, p.tx, p.tz, p.layer, p.w, p.h, 1, GL_RED, GL_HALF_FLOAT, src);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    if (st.pbo) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return f;
}

// stream: if set, the heights come from its texture array (program built with STREAM).
void drawClip(const Scene& s, GLuint prog, const Scene::ClipBuffers& b, const Camera& cam,
              const Stream* stream = nullptr) {
    const int n = b.n;
    const int levels = clipLevels(n, s.viewDist);
    setCommon(prog, s, cam);
    const Uniforms u{prog};
    glUniform1i(u.get("u_n"), n);
    if (stream) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D_ARRAY, stream->tex);
        glActiveTexture(GL_TEXTURE0);
        glUniform1i(u.get("u_levels"), 1);
        glUniform1f(u.get("u_tex"), float(stream->size));
    }
    double finerOrigin[2] = {};
    for (int l = 0; l < levels; ++l) {
        const double cell = std::ldexp(1.0, l);
        double origin[2];
        clipOrigin(cam, l, n, origin);
        int variant = 0;
        if (l > 0) {
            const int dx = int(std::lround((finerOrigin[0] - origin[0]) / cell)) - n / 4;
            const int dy = int(std::lround((finerOrigin[1] - origin[1]) / cell)) - n / 4;
            variant = 1 + (dx & 1) + 2 * (dy & 1);
        }
        const float half = 0.5f * float(n) * float(cell);
        const float width = std::max(0.2f * half, 2.0f * float(cell));
        glUniform2f(u.get("u_origin"), float(origin[0]), float(origin[1]));
        glUniform1f(u.get("u_cell"), float(cell));
        glUniform1f(u.get("u_lod"), float(l));
        glUniform1f(u.get("u_morphStart"), half - 2.5f * float(cell) - width);
        glUniform1f(u.get("u_morphWidth"), width);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b.ibo[variant]);
        glDrawElements(GL_TRIANGLES, b.count[variant], GL_UNSIGNED_INT, nullptr);
        finerOrigin[0] = origin[0];
        finerOrigin[1] = origin[1];
    }
}

void drawTess(const Scene& s, GLuint prog, int k, const Camera& cam) {
    const int patches = 2 * int(std::ceil((s.viewDist + kPatchSize) / kPatchSize));
    setCommon(prog, s, cam);
    const Uniforms u{prog};
    glUniform1f(u.get("u_k"), float(k));
    glUniform1f(u.get("u_maxLevel"), float(s.maxTessLevel));
    glUniform1f(u.get("u_patchSize"), kPatchSize);
    glUniform1i(u.get("u_patches"), patches);
    glUniform2f(u.get("u_patchOrigin"), float(snapDown(cam.eye[0], kPatchSize) - 0.5 * patches * kPatchSize),
                float(snapDown(cam.eye[2], kPatchSize) - 0.5 * patches * kPatchSize));
    glFrontFace(s.tessFrontFace);
    glDrawArrays(kPatches, 0, 4 * patches * patches);
    glFrontFace(GL_CW);
}

void tileRanges(Scene& s, const std::vector<float>& h) {
    const int tiles = s.dem / kRefTile;
    s.tileMin.assign(std::size_t(tiles * tiles), 1e30f);
    s.tileMax.assign(std::size_t(tiles * tiles), -1e30f);
    for (int y = 0; y < s.dem; ++y)
        for (int x = 0; x < s.dem; ++x) {
            const float v = h[std::size_t(y) * std::size_t(s.dem) + std::size_t(x)];
            // a sample also bounds the tiles whose shared edge it lies next to
            for (int ty = std::max(0, (y - 1) / kRefTile); ty <= std::min(tiles - 1, (y + 1) / kRefTile); ++ty)
                for (int tx = std::max(0, (x - 1) / kRefTile); tx <= std::min(tiles - 1, (x + 1) / kRefTile); ++tx) {
                    const std::size_t i = std::size_t(ty * tiles + tx);
                    s.tileMin[i] = std::min(s.tileMin[i], v);
                    s.tileMax[i] = std::max(s.tileMax[i], v);
                }
        }
}

// Reference: 1 m triangles from mip 0 everywhere within the view distance, tiles outside the
// view frustum skipped.
void drawReference(const Scene& s, const Camera& cam) {
    setCommon(s.clipErrProg, s, cam);
    const Uniforms u{s.clipErrProg};
    glUniform1i(u.get("u_n"), kRefTile);
    glUniform1f(u.get("u_cell"), 1.0f);
    glUniform1f(u.get("u_lod"), 0.0f);
    glUniform1f(u.get("u_morphStart"), 1e9f);
    glUniform1f(u.get("u_morphWidth"), 1.0f);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s.refTile.ibo[0]);
    const int tiles = s.dem / kRefTile;
    const float* m = cam.viewProj.m;
    for (int ty = 0; ty < tiles; ++ty)
        for (int tx = 0; tx < tiles; ++tx) {
            const float x0 = float(tx * kRefTile), z0 = float(ty * kRefTile), e = float(kRefTile);
            const float ox = std::max({x0 - cam.eye[0], cam.eye[0] - x0 - e, 0.0f});
            const float oz = std::max({z0 - cam.eye[2], cam.eye[2] - z0 - e, 0.0f});
            if (ox * ox + oz * oz > s.viewDist * s.viewDist) continue;
            const std::size_t i = std::size_t(ty * tiles + tx);
            int outside[6] = {};  // corners beyond each clip plane
            for (int c = 0; c < 8; ++c) {
                const float p[3] = {x0 + e * float(c & 1), (c & 2) ? s.tileMax[i] : s.tileMin[i], z0 + e * float(c >> 2)};
                float q[4];
                for (int r = 0; r < 4; ++r) q[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
                for (int a = 0; a < 3; ++a) {
                    outside[2 * a] += q[a] < -q[3];
                    outside[2 * a + 1] += q[a] > q[3];
                }
            }
            if (std::count(std::begin(outside), std::end(outside), 8)) continue;
            glUniform2f(u.get("u_origin"), x0, z0);
            glDrawElements(GL_TRIANGLES, s.refTile.count[0], GL_UNSIGNED_INT, nullptr);
        }
}

// --- one run -------------------------------------------------------------------------------

struct RunResult {
    std::vector<double> frameMs, cpuMs, gpuMs, triangles;
    std::vector<double> updMs, updKb;  // stream: CPU time of the update, kB uploaded
    bool ok = true;
};

struct Gpu {
    bool timer = false, prims = false;
    PFNGLGETQUERYOBJECTUI64VEXTPROC getQueryUi64 = nullptr;
    void (*pushGroup)(GLenum, GLuint, GLsizei, const GLchar*) = nullptr;
    void (*popGroup)() = nullptr;
    GLuint qTime = 0, qPrims = 0;
};

// stream: set for the stream method (its state carries over between frames).
RunResult run(const Scene& s, const Gpu& g, const Options& o, const std::string& method, int param,
              const std::string& scenario, const Target& t, const std::vector<float>& heights,
              const std::string& dumpPath, Stream* stream) {
    RunResult r;
    const bool tess = method == "tess";
    const Scene::ClipBuffers* clip = nullptr;
    for (const auto& b : s.clip)
        if (b.n == param) clip = &b;
    const std::string label = method + (stream ? stream->pbo ? " pbo " : " direct " : " ") + std::to_string(param) + " " + scenario;
    const float aspect = float(t.width) / float(t.height);
    const double dt = 1.0 / 30.0;
    const bool loop = o.loopSeconds > 0;
    const std::int64_t loopEnd = nowNs() + std::int64_t(o.loopSeconds * 1e9);
    std::int64_t lastReport = nowNs();
    const int total = o.warmup + o.frames;
    glActiveTexture(GL_TEXTURE0);  // creating a render target rebinds unit 0
    glBindTexture(GL_TEXTURE_2D, s.height);
    for (int f = 0; loop ? nowNs() < loopEnd : f < total; ++f) {
        const Camera cam = cameraAt(scenario, f * dt, heights, s.dem, o, aspect);
        glFinish();
        const std::int64_t t0 = nowNs();
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glViewport(0, 0, t.width, t.height);
        glClearColor(0.7f, 0.8f, 0.9f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (g.pushGroup) g.pushGroup(kDebugSourceApplication, 1, -1, label.c_str());
        if (g.timer) glBeginQuery(kTimeElapsed, g.qTime);
        StreamFrame upd;
        std::int64_t updNs = 0;
        if (stream) {
            const std::int64_t u0 = nowNs();
            upd = updateStream(*stream, s, cam);
            updNs = nowNs() - u0;
            if (!upd.ok) r.ok = false;
        }
        if (g.prims) glBeginQuery(kPrimitivesGenerated, g.qPrims);
        if (tess) drawTess(s, s.tessProg, param, cam);
        else if (stream) drawClip(s, s.streamProg, *clip, cam, stream);
        else drawClip(s, s.clipProg, *clip, cam);
        if (g.prims) glEndQuery(kPrimitivesGenerated);
        if (g.timer) glEndQuery(kTimeElapsed);
        if (g.popGroup) g.popGroup();
        glFlush();
        const std::int64_t t1 = nowNs();
        glFinish();
        const std::int64_t t2 = nowNs();
        if (f < o.warmup && !loop) continue;
        r.cpuMs.push_back(toMs(t1 - t0));
        r.frameMs.push_back(toMs(t2 - t0));
        if (stream) {
            r.updMs.push_back(toMs(updNs));
            r.updKb.push_back(double(upd.bytes) / 1024.0);
        }
        if (g.timer) {
            GLuint64 ns = 0;
            g.getQueryUi64(g.qTime, GL_QUERY_RESULT, &ns);
            GLint disjoint = 0;
            glGetIntegerv(kGpuDisjoint, &disjoint);
            if (!disjoint) r.gpuMs.push_back(double(ns) / 1e6);
        }
        if (g.prims) {
            GLuint n = 0;
            glGetQueryObjectuiv(g.qPrims, GL_QUERY_RESULT, &n);
            r.triangles.push_back(double(n));
        }
        if (!dumpPath.empty() && f == o.warmup + o.frames / 3) writePpm(dumpPath, t);
        if (loop && nowNs() - lastReport > 1000000000) {
            std::printf("    %s: %zu frames, last %.2f ms\n", label.c_str(), r.frameMs.size(), r.frameMs.back());
            std::fflush(stdout);
            lastReport = nowNs();
        }
    }
    const GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        std::printf("GL error 0x%04x in %s\n", unsigned(error), label.c_str());
        r.ok = false;
    }
    return r;
}

// --- self-check: does a method show any terrain? -------------------------------------------

// One fly frame (300 m up, looking 20 degrees down: terrain in most of the picture), drawn
// three times: culling back faces as in the runs, culling the other side, no culling. Counts
// the pixels that are not the black clear colour. Clearly more terrain with the other side
// culled means the driver flips the winding: tess then draws with glFrontFace(GL_CCW).
void checkMethod(Scene& s, const Gpu& g, const Options& o, bool tess, const std::vector<float>& heights) {
    Target t;
    if (!t.init(640, 512)) return;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s.height);
    const Camera cam = cameraAt("fly", 0.0, heights, s.dem, o, 640.0f / 512.0f);
    const int param = tess ? o.tessK.front() : o.clipN.front();
    double pct[3] = {};  // as in the runs, other side culled, no culling
    GLuint tris = 0;
    std::vector<std::uint8_t> rgba(std::size_t(t.width) * std::size_t(t.height) * 4);
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 2) glDisable(GL_CULL_FACE);
        if (tess) s.tessFrontFace = pass == 1 ? GL_CCW : GL_CW;
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glViewport(0, 0, t.width, t.height);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (g.prims && pass == 0) glBeginQuery(kPrimitivesGenerated, g.qPrims);
        if (!tess && pass == 1) glFrontFace(GL_CCW);
        if (tess) drawTess(s, s.tessProg, param, cam);
        else drawClip(s, s.clipProg, s.clip.front(), cam);
        glFrontFace(GL_CW);
        if (g.prims && pass == 0) glEndQuery(kPrimitivesGenerated);
        glReadPixels(0, 0, t.width, t.height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        if (g.prims && pass == 0) glGetQueryObjectuiv(g.qPrims, GL_QUERY_RESULT, &tris);
        long n = 0;
        for (std::size_t i = 0; i < rgba.size(); i += 4) n += (rgba[i] | rgba[i + 1] | rgba[i + 2]) != 0;
        pct[pass] = 100.0 * double(n) / (double(t.width) * double(t.height));
    }
    glEnable(GL_CULL_FACE);
    if (tess) s.tessFrontFace = GL_CW;
    t.destroy();
    std::printf("check %s %d: terrain on %.1f %% of the pixels (other side culled %.1f %%, no culling %.1f %%), "
                "%u triangles, GL error 0x%04x\n",
                tess ? "tess" : "clip", param, pct[0], pct[1], pct[2], tris, unsigned(glGetError()));
    if (pct[2] == 0) {
        std::printf("  -> no terrain at all: %s runs are invalid (%s)\n", tess ? "tess" : "clip",
                    !g.prims   ? "triangle count unknown"
                    : tris == 0 ? "nothing generated: patches dropped or tessellation levels 0"
                                : "triangles generated but none on screen: positions or heights wrong");
    } else if (pct[1] > 2 * pct[0]) {
        if (tess) {
            s.tessFrontFace = GL_CCW;
            std::puts("  -> the driver flips the winding of tessellated triangles: tess draws with glFrontFace(GL_CCW)");
        } else {
            std::puts("  -> clip triangles come out with the opposite winding: driver problem, clip runs are invalid");
        }
    }
}

// --- error against the reference -----------------------------------------------------------

int errorFrame(const Options& o, int i) { return o.warmup + (2 * i + 1) * o.frames / (2 * o.errorFrames); }

// Renders with draw() into t and returns the distance per pixel, -1 for sky.
template <class Draw>
std::vector<float> distances(const Target& t, Draw draw) {
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glViewport(0, 0, t.width, t.height);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    draw();
    std::vector<std::uint8_t> rgba(std::size_t(t.width) * std::size_t(t.height) * 4);
    glReadPixels(0, 0, t.width, t.height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    std::vector<float> d(rgba.size() / 4);
    for (std::size_t i = 0; i < d.size(); ++i) {
        const std::uint32_t q = rgba[4 * i] | std::uint32_t(rgba[4 * i + 1]) << 8 | std::uint32_t(rgba[4 * i + 2]) << 16;
        d[i] = q == 0xffffffu ? -1.0f : float(q) / 1024.0f;
    }
    return d;
}

struct ErrorStats {
    bool measured = false;
    double meanPct = 0, p95Pct = 0, silPct = 0;
};

ErrorStats measureError(const Scene& s, const Options& o, bool tess, int param, const Scene::ClipBuffers* clip,
                        const std::string& scenario, const Target& t, const std::vector<float>& heights,
                        const std::vector<std::vector<float>>& refs, Stream* stream) {
    ErrorStats e;
    if (refs.empty()) return e;
    std::vector<double> rel;
    std::size_t sil = 0, pixels = 0;
    const float aspect = float(t.width) / float(t.height);
    for (int i = 0; i < o.errorFrames; ++i) {
        const Camera cam = cameraAt(scenario, errorFrame(o, i) / 30.0, heights, s.dem, o, aspect);
        if (stream) updateStream(*stream, s, cam);
        const std::vector<float> d = distances(t, [&] {
            if (tess) drawTess(s, s.tessErrProg, param, cam);
            else if (stream) drawClip(s, s.streamErrProg, *clip, cam, stream);
            else drawClip(s, s.clipErrProg, *clip, cam);
        });
        const std::vector<float>& ref = refs[std::size_t(i)];
        for (std::size_t p = 0; p < d.size(); ++p) {
            if ((d[p] < 0) != (ref[p] < 0)) ++sil;
            else if (ref[p] > 0) rel.push_back(std::fabs(double(d[p]) - ref[p]) / ref[p]);
        }
        pixels += d.size();
    }
    e.measured = true;
    double sum = 0;
    for (double v : rel) sum += v;
    e.meanPct = rel.empty() ? 0 : 100.0 * sum / double(rel.size());
    e.p95Pct = 100.0 * percentile(rel, 0.95);
    e.silPct = 100.0 * double(sil) / double(pixels);
    return e;
}

// --- self-check: does streaming give the clip picture? ------------------------------------

// Streams along each --scenarios path for 3 s (frame by frame, so the partial updates run), then draws the
// last frame with stream and with clip and compares the distance per pixel. They agree up to
// filtering precision (exactly on Mesa llvmpipe; about 1 % of the pixels by > 0.5 % on NVIDIA,
// where clip's trilinear blend is quantized and grazing views magnify it). A texel off in a
// window shows on about half the pixels: 5 % or more marks the stream runs invalid.
bool checkStream(const Scene& s, const Options& o, bool pbo, const std::vector<float>& heights) {
    Target t;
    if (!t.init(640, 512)) return false;
    const Scene::ClipBuffers& clip = s.clip.front();
    Stream st = makeStream(clip.n, s.viewDist, pbo);
    bool ok = true;
    for (const char* scenario : {"drive", "fly"}) {
        if (!listed(o.scenarios, scenario)) continue;
        Camera cam;
        std::size_t bytes = 0;
        for (int f = 0; f <= 90; ++f) {
            cam = cameraAt(scenario, f / 30.0, heights, s.dem, o, 640.0f / 512.0f);
            const StreamFrame u = updateStream(st, s, cam);
            if (f > 0) bytes += u.bytes;
            ok = ok && u.ok;
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s.height);
        const std::vector<float> a = distances(t, [&] { drawClip(s, s.clipErrProg, clip, cam); });
        const std::vector<float> b = distances(t, [&] { drawClip(s, s.streamErrProg, clip, cam, &st); });
        std::size_t differ = 0, sil = 0;
        double worst = 0;
        for (std::size_t p = 0; p < a.size(); ++p) {
            if ((a[p] < 0) != (b[p] < 0)) {
                ++sil;
            } else if (a[p] > 0) {
                const double rel = std::fabs(double(b[p]) - a[p]) / a[p];
                differ += rel > 0.005;
                worst = std::max(worst, rel);
            }
        }
        const double pct = 100.0 * double(differ) / double(a.size()), silPct = 100.0 * double(sil) / double(a.size());
        std::printf("check stream %s %d %s: %.1f kB/frame over 3 s; distance differs from clip by > 0.5 %% on %.2f %% "
                    "of the pixels (max %.2f %%), sky/terrain on %.2f %%, GL error 0x%04x\n",
                    pbo ? "pbo" : "direct", clip.n, scenario, double(bytes) / 1024.0 / 90.0, pct, 100.0 * worst, silPct,
                    unsigned(glGetError()));
        ok = ok && pct < 5.0 && silPct < 5.0;
    }
    if (!ok) std::printf("  -> stream %s runs are invalid: the streamed heights don't match\n", pbo ? "pbo" : "direct");
    destroyStream(st);
    t.destroy();
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse(argc, argv, o)) {
        usage();
        return 1;
    }
    Context c;
    if (!createContext(o.platform, c)) {
        std::puts("EGL: no GLES 3 context");
        destroyContext(c);
        return 77;
    }
    const std::set<std::string> glExt = splitWords(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)));
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    const bool es32 = major > 3 || (major == 3 && minor >= 2);
    const bool es31 = major > 3 || (major == 3 && minor >= 1);
    std::printf("GL renderer: %s | %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                reinterpret_cast<const char*>(glGetString(GL_VERSION)));

    // Tessellation: GLES 3.2 core, or the EXT/OES extension on GLES 3.1.
    std::string tessHeader;
    if (es32) tessHeader = "#version 320 es\n";
    else if (es31 && glExt.count("GL_EXT_tessellation_shader"))
        tessHeader = "#version 310 es\n#extension GL_EXT_tessellation_shader : require\n";
    else if (es31 && glExt.count("GL_OES_tessellation_shader"))
        tessHeader = "#version 310 es\n#extension GL_OES_tessellation_shader : require\n";
    const std::string clipHeader = es32 ? "#version 320 es\n" : "#version 300 es\n";

    Gpu g;
    g.timer = glExt.count("GL_EXT_disjoint_timer_query") > 0;
    g.getQueryUi64 = proc<PFNGLGETQUERYOBJECTUI64VEXTPROC>("glGetQueryObjectui64vEXT");
    g.timer = g.timer && g.getQueryUi64;
    g.prims = es32 || glExt.count("GL_EXT_geometry_shader") || glExt.count("GL_OES_geometry_shader");
    using Push = void (*)(GLenum, GLuint, GLsizei, const GLchar*);
    using Pop = void (*)();
    if (es32) {
        g.pushGroup = proc<Push>("glPushDebugGroup");
        g.popGroup = proc<Pop>("glPopDebugGroup");
    } else if (glExt.count("GL_KHR_debug")) {
        g.pushGroup = proc<Push>("glPushDebugGroupKHR");
        g.popGroup = proc<Pop>("glPopDebugGroupKHR");
    }
    if (!g.pushGroup || !g.popGroup) g.pushGroup = nullptr, g.popGroup = nullptr;
    std::printf("tessellation: %s | GPU timer: %s | triangle count: %s | debug groups: %s\n",
                tessHeader.empty() ? "missing" : es32 ? "GLES 3.2" : "extension", g.timer ? "yes" : "no",
                g.prims ? "yes" : "no", g.pushGroup ? "yes" : "no");

    Scene s;
    s.dem = o.dem;
    s.viewDist = o.viewDist;
    const bool wantTess = listed(o.methods, "tess");
    const bool wantClip = listed(o.methods, "clip");
    const bool wantStream = listed(o.methods, "stream");
    const bool wantError = o.errorFrames > 0 && listed(o.resolutions, "full") && o.loopSeconds <= 0;
    if (wantTess && !tessHeader.empty()) {
        s.tessProg = link(tessHeader, {{GL_VERTEX_SHADER, kTessVs}, {kTessControlShader, kTessTcs},
                                       {kTessEvaluationShader, kTessTes}, {GL_FRAGMENT_SHADER, kFs}});
        if (wantError)
            s.tessErrProg = link(tessHeader + "#define ERROR_PASS\n",
                                 {{GL_VERTEX_SHADER, kTessVs}, {kTessControlShader, kTessTcs},
                                  {kTessEvaluationShader, kTessTes}, {GL_FRAGMENT_SHADER, kFs}});
        glGetIntegerv(kMaxTessGenLevel, &s.maxTessLevel);
        s.maxTessLevel = std::min(s.maxTessLevel, 64);
        using PatchParameteri = void (*)(GLenum, GLint);
        auto patchParameteri = proc<PatchParameteri>("glPatchParameteri");
        if (!patchParameteri) patchParameteri = proc<PatchParameteri>("glPatchParameteriEXT");
        if (!patchParameteri) patchParameteri = proc<PatchParameteri>("glPatchParameteriOES");
        if (patchParameteri) patchParameteri(kPatchVertices, 4);
        else s.tessProg = 0;
        if (!s.tessProg) std::puts("tessellation program failed: tess runs skipped");
    }
    if (wantClip) {
        s.clipProg = link(clipHeader, {{GL_VERTEX_SHADER, kClipVs}, {GL_FRAGMENT_SHADER, kFs}});
        if (!s.clipProg) std::puts("clipmap program failed: clip runs skipped");
    }
    if (wantClip || wantStream)
        for (int n : o.clipN) s.clip.push_back(makeClipBuffers(n));
    if (wantError || wantStream) {  // the reference and the stream check draw with the clipmap program
        s.clipErrProg = link(clipHeader + "#define ERROR_PASS\n", {{GL_VERTEX_SHADER, kClipVs}, {GL_FRAGMENT_SHADER, kFs}});
        if (!s.clipErrProg) std::puts("error program failed: no error measured");
    }
    if (wantError) s.refTile = makeClipBuffers(kRefTile);
    if (wantStream) {
        const std::string h = clipHeader + "#define STREAM\n";
        s.streamProg = link(h, {{GL_VERTEX_SHADER, kClipVs}, {GL_FRAGMENT_SHADER, kFs}});
        s.streamErrProg = link(h + "#define ERROR_PASS\n", {{GL_VERTEX_SHADER, kClipVs}, {GL_FRAGMENT_SHADER, kFs}});
        if (!s.streamProg || !s.streamErrProg || !s.clipErrProg) {
            std::puts("stream program failed: stream runs skipped");
            s.streamProg = 0;
        }
    }
    glGenVertexArrays(1, &s.vao);
    glBindVertexArray(s.vao);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);  // terrain seen from above: counter-clockwise from +y
    glFrontFace(GL_CW);
    glGenQueries(1, &g.qTime);
    glGenQueries(1, &g.qPrims);

    struct Res {
        const char* name;
        int w, h;
    };
    std::vector<Res> resolutions;
    if (listed(o.resolutions, "full")) resolutions.push_back({"full", 640, 512});
    if (listed(o.resolutions, "tiny")) resolutions.push_back({"tiny", 80, 64});
    std::vector<std::string> scenarios;
    for (const char* sc : {"drive", "fly"})
        if (listed(o.scenarios, sc)) scenarios.push_back(sc);
    std::vector<std::string> terrains;
    for (const char* tr : kTerrains)
        if (listed(o.terrains, tr)) terrains.push_back(tr);

    std::FILE* csv = o.csv.empty() ? nullptr : std::fopen(o.csv.c_str(), "w");
    if (!o.csv.empty() && !csv) {
        std::printf("cannot write %s\n", o.csv.c_str());
        return 1;
    }
    if (csv)
        std::fprintf(csv, "terrain,method,param,scenario,width,height,frames,triangles_median,frame_ms_median,"
                          "frame_ms_p95,frame_ms_max,cpu_ms_median,gpu_ms_median,err_mean_pct,err_p95_pct,"
                          "silhouette_pct,upload,upload_kb_mean,upload_ms_median,upload_ms_max\n");
    std::printf("view distance %.0f m, camera path radius %.0f m\n", o.viewDist, pathRadius(o));

    bool allOk = true, stop = false, streamChecked = false;
    for (const std::string& terrain : terrains) {
        std::printf("\nterrain %s: height field %dx%d at 1 m ... ", terrain.c_str(), o.dem, o.dem);
        std::fflush(stdout);
        const std::int64_t tGen = nowNs();
        const std::vector<float> heights = makeHeights(o.dem, terrain);
        if (s.height) glDeleteTextures(1, &s.height);
        s.height = heightTexture(heights, o.dem, s.streamProg ? &s.mips : nullptr);
        if (wantError && s.clipErrProg) tileRanges(s, heights);
        std::printf("%.1f s\n", toMs(nowNs() - tGen) / 1000.0);
        if (&terrain == &terrains.front()) {
            if (s.tessProg) checkMethod(s, g, o, true, heights);
            if (s.clipProg) checkMethod(s, g, o, false, heights);
        }
        if (s.streamProg && !streamChecked && terrain != "flat") {  // on flat ground any heights match
            for (const char* mode : {"pbo", "direct"})
                if (listed(o.upload, mode)) checkStream(s, o, std::string(mode) == "pbo", heights);
            streamChecked = true;
        }
        std::printf("%-13s %5s %-6s %-5s %11s %10s %10s %10s %9s %9s %8s %8s %6s %8s %8s %8s\n", "method", "param",
                    "scen", "res", "triangles", "frame med", "frame p95", "frame max", "cpu med", "gpu med", "err avg%",
                    "err p95%", "sil%", "upd med", "upd max", "kB/frame");
        for (const Res& res : resolutions) {
            Target t;
            if (!t.init(res.w, res.h)) {
                std::printf("render target %dx%d incomplete\n", res.w, res.h);
                return 2;
            }
            const bool full = std::string(res.name) == "full";
            for (const std::string& sc : scenarios) {
                glActiveTexture(GL_TEXTURE0);  // creating a render target rebinds unit 0
                glBindTexture(GL_TEXTURE_2D, s.height);
                std::vector<std::vector<float>> refs;  // reference distances per error frame
                if (full && wantError && s.clipErrProg)
                    for (int i = 0; i < o.errorFrames; ++i) {
                        const Camera cam = cameraAt(sc, errorFrame(o, i) / 30.0, heights, s.dem, o,
                                                    float(t.width) / float(t.height));
                        refs.push_back(distances(t, [&] { drawReference(s, cam); }));
                    }
                const std::pair<const char*, const char*> kinds[] = {
                    {"tess", ""}, {"clip", ""}, {"stream", "pbo"}, {"stream", "direct"}};
                for (const auto& [method, upload] : kinds) {
                    const bool tess = std::string(method) == "tess";
                    const bool streamed = std::string(method) == "stream";
                    const GLuint prog = tess ? s.tessProg : streamed ? s.streamProg : s.clipProg;
                    if (!listed(o.methods, method) || !prog || (streamed && !listed(o.upload, upload))) continue;
                    const std::string name = streamed ? std::string(method) + " " + upload : method;
                    for (int param : tess ? o.tessK : o.clipN) {
                        std::string dump;
                        if (!o.dumpDir.empty() && full)
                            dump = o.dumpDir + "/" + terrain + "_" + method + (streamed ? std::string("-") + upload : "") +
                                   "_" + std::to_string(param) + "_" + sc + ".ppm";
                        Stream stream;
                        if (streamed) stream = makeStream(param, s.viewDist, std::string(upload) == "pbo");
                        const RunResult r = run(s, g, o, method, param, sc, t, heights, dump, streamed ? &stream : nullptr);
                        allOk = allOk && r.ok;
                        const Scene::ClipBuffers* clip = nullptr;
                        for (const auto& b : s.clip)
                            if (b.n == param) clip = &b;
                        const ErrorStats e = (tess ? s.tessErrProg : streamed ? s.streamErrProg : s.clipErrProg)
                                                 ? measureError(s, o, tess, param, clip, sc, t, heights, refs,
                                                                streamed ? &stream : nullptr)
                                                 : ErrorStats{};
                        if (streamed) destroyStream(stream);
                        const double tri = percentile(r.triangles, 0.5);
                        char gpu[32] = "-", err[3][32] = {"-", "-", "-"}, upd[3][32] = {"-", "-", "-"};
                        if (streamed) {
                            double kb = 0;
                            for (double v : r.updKb) kb += v;
                            std::snprintf(upd[0], sizeof upd[0], "%.3f", percentile(r.updMs, 0.5));
                            std::snprintf(upd[1], sizeof upd[1], "%.3f", percentile(r.updMs, 1.0));
                            std::snprintf(upd[2], sizeof upd[2], "%.1f", r.updKb.empty() ? 0.0 : kb / double(r.updKb.size()));
                        }
                        if (!r.gpuMs.empty()) std::snprintf(gpu, sizeof gpu, "%.3f", percentile(r.gpuMs, 0.5));
                        if (e.measured) {
                            std::snprintf(err[0], sizeof err[0], "%.3f", e.meanPct);
                            std::snprintf(err[1], sizeof err[1], "%.3f", e.p95Pct);
                            std::snprintf(err[2], sizeof err[2], "%.3f", e.silPct);
                        }
                        std::printf("%-13s %5d %-6s %-5s %11.0f %10.3f %10.3f %10.3f %9.3f %9s %8s %8s %6s %8s %8s %8s\n",
                                    name.c_str(), param, sc.c_str(), res.name, tri, percentile(r.frameMs, 0.5),
                                    percentile(r.frameMs, 0.95), percentile(r.frameMs, 1.0), percentile(r.cpuMs, 0.5),
                                    gpu, err[0], err[1], err[2], upd[0], upd[1], upd[2]);
                        std::fflush(stdout);
                        if (csv)
                            std::fprintf(csv, "%s,%s,%d,%s,%d,%d,%zu,%.0f,%.4f,%.4f,%.4f,%.4f,%s,%s,%s,%s,%s,%s,%s,%s\n",
                                         terrain.c_str(), method, param, sc.c_str(), res.w, res.h, r.frameMs.size(), tri,
                                         percentile(r.frameMs, 0.5), percentile(r.frameMs, 0.95),
                                         percentile(r.frameMs, 1.0), percentile(r.cpuMs, 0.5),
                                         r.gpuMs.empty() ? "" : gpu, e.measured ? err[0] : "", e.measured ? err[1] : "",
                                         e.measured ? err[2] : "", upload, streamed ? upd[2] : "",
                                         streamed ? upd[0] : "", streamed ? upd[1] : "");
                        if (o.loopSeconds > 0) stop = true;  // --loop: only the first combination
                        if (stop) break;
                    }
                    if (stop) break;
                }
                if (stop) break;
            }
            t.destroy();
            if (stop) break;
        }
        if (stop) break;
    }
    if (csv) std::fclose(csv);
    destroyContext(c);
    return allOk ? 0 : 2;
}
