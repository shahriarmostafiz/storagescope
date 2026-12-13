// PhotoCrop core: photo detection, background jobs, export selection and the remembered-state text format.
// No window code in here, so tests.cpp can use it directly.
#pragma once
#define NOMINMAX
#include <algorithm>
#include <windows.h>
using std::min;  // gdiplus headers call unqualified min/max
using std::max;
#include <gdiplus.h>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.FaceAnalysis.h>
#include <winrt/Windows.Storage.Streams.h>
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "user32.lib")

using namespace Gdiplus;
namespace fs = std::filesystem;

// ---------------------------------------------------------------- data
// A selection is stored as fractions of the image (0..1) so it fits scans of different sizes. It is a rectangle
// (x0..y1), or a free four-corner shape when quad is set: the corners go top-left, top-right, bottom-right,
// bottom-left in qx/qy, and the rectangle then holds the shape's bounding box.
struct Sel { double x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool has = false; bool quad = false; double qx[4] = {0, 0, 0, 0}, qy[4] = {0, 0, 0, 0}; };

void QuadBounds(Sel& s) {  // the rectangle = bounding box of the four corners
    s.x0 = *std::min_element(s.qx, s.qx + 4); s.x1 = *std::max_element(s.qx, s.qx + 4);
    s.y0 = *std::min_element(s.qy, s.qy + 4); s.y1 = *std::max_element(s.qy, s.qy + 4);
}
void ToQuad(Sel& s) {  // turn the rectangle into a four-corner shape with the same corners
    s.quad = true;
    s.qx[0] = s.qx[3] = s.x0; s.qx[1] = s.qx[2] = s.x1;
    s.qy[0] = s.qy[1] = s.y0; s.qy[2] = s.qy[3] = s.y1;
}
void ToRect(Sel& s) { QuadBounds(s); s.quad = false; }  // back to the bounding rectangle (the tilt is dropped)
enum Src : char { S_NONE = 0, S_AUTO = 1, S_GUESS = 2, S_USER = 3 };  // where an image's box came from
// An image has two boxes: the photo and (when g_namesOn) the applicant's handwritten name. The n* fields are the
// name box. failed: the last export of that box failed.
struct Item {
    fs::path path;
    Sel sel; char src = S_NONE; bool saved = false; bool failed = false;
    Sel nsel; char nsrc = S_NONE; bool nsaved = false; bool nfailed = false;
};
bool g_namesOn = false;  // the name box is in use (the "Name" tab was opened once)
struct BoxRef { Sel& sel; char& src; bool& saved; bool& failed; };
struct CBoxRef { const Sel& sel; char src; bool saved; bool failed; };
BoxRef BoxOf(Item& i, bool name) { return name ? BoxRef{i.nsel, i.nsrc, i.nsaved, i.nfailed} : BoxRef{i.sel, i.src, i.saved, i.failed}; }
CBoxRef BoxOf(const Item& i, bool name) { return name ? CBoxRef{i.nsel, i.nsrc, i.nsaved, i.nfailed} : CBoxRef{i.sel, i.src, i.saved, i.failed}; }
bool NeedsCheck(const Item& i, bool name) { char s = BoxOf(i, name).src; return s == S_NONE || s == S_GUESS; }
bool NeedsCheck(const Item& i) { return NeedsCheck(i, false) || (g_namesOn && NeedsCheck(i, true)); }

// What the operator sees next to every file:
//   ST_DONE    exported with a confident or confirmed box
//   ST_REVIEW  only a guess (exported or not): it may need a better crop
//   ST_MISSING not completed: no photo box yet, or the last export failed
//   ST_WAITING has a box that is not exported yet (or changed since it was)
enum FileStatus { ST_DONE, ST_REVIEW, ST_MISSING, ST_WAITING };
FileStatus StatusOf(const Item& i, bool name) {
    auto b = BoxOf(i, name);
    if (!b.sel.has || b.failed) return ST_MISSING;
    if (b.src == S_GUESS) return ST_REVIEW;
    return b.saved ? ST_DONE : ST_WAITING;
}
FileStatus StatusOf(const Item& i) {  // with names on, the worse of the two boxes
    FileStatus a = StatusOf(i, false);
    if (!g_namesOn) return a;
    FileStatus b = StatusOf(i, true);
    auto rank = [](FileStatus s) { return s == ST_MISSING ? 3 : s == ST_REVIEW ? 2 : s == ST_WAITING ? 1 : 0; };
    return rank(b) > rank(a) ? b : a;
}
// List filter tabs: 0 = All, 1 = Done, 2 = Needs a better crop, 3 = Not completed. Waiting images show under All only.
bool InFilter(const Item& i, int filter) {
    FileStatus s = StatusOf(i);
    return filter == 0 || (filter == 1 && s == ST_DONE) || (filter == 2 && s == ST_REVIEW) || (filter == 3 && s == ST_MISSING);
}

std::wstring Lower(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }

bool IsImage(const fs::path& p) {
    auto e = Lower(p.extension().wstring());
    return e == L".jpg" || e == L".jpeg" || e == L".png" || e == L".bmp" || e == L".tif" || e == L".tiff" || e == L".gif";
}

bool GetEncoder(const wchar_t* mime, CLSID* clsid) {
    UINT n = 0, sz = 0;
    GetImageEncodersSize(&n, &sz);
    std::vector<char> buf(sz);
    auto* e = (ImageCodecInfo*)buf.data();
    GetImageEncoders(n, sz, e);
    for (UINT i = 0; i < n; i++)
        if (!wcscmp(e[i].MimeType, mime)) { *clsid = e[i].Clsid; return true; }
    return false;
}

// ---------------------------------------------------------------- free-shape (four-corner) crop
// Size that keeps the shape's real resolution: the average of opposite edge lengths, in source pixels.
void QuadSize(const Sel& s, int W, int H, int& ow, int& oh) {
    auto len = [&](int a, int b) { return hypot((s.qx[a] - s.qx[b]) * W, (s.qy[a] - s.qy[b]) * H); };
    ow = std::clamp((int)((len(0, 1) + len(3, 2)) / 2 + .5), 4, 8000);
    oh = std::clamp((int)((len(0, 3) + len(1, 2)) / 2 + .5), 4, 8000);
}

// Straightens a four-corner shape into an upright rectangle: a perspective warp (the unit square is mapped onto
// the corners) with bilinear sampling. outW x outH = 0 means the natural size. Null when the corners are unusable.
std::unique_ptr<Bitmap> WarpQuad(Bitmap& src, const Sel& s, int outW = 0, int outH = 0) {
    int W = src.GetWidth(), H = src.GetHeight();
    if (W < 2 || H < 2) return nullptr;
    int nw, nh;
    QuadSize(s, W, H, nw, nh);
    if (outW <= 0 || outH <= 0) { outW = nw; outH = nh; }
    double x[4], y[4];
    for (int i = 0; i < 4; i++) { x[i] = s.qx[i] * W; y[i] = s.qy[i] * H; }
    double dx1 = x[1] - x[2], dx2 = x[3] - x[2], dx3 = x[0] - x[1] + x[2] - x[3];
    double dy1 = y[1] - y[2], dy2 = y[3] - y[2], dy3 = y[0] - y[1] + y[2] - y[3];
    double g = 0, hh = 0, a, b, c = x[0], d, e, f = y[0];
    if (fabs(dx3) < 1e-9 && fabs(dy3) < 1e-9) { a = x[1] - x[0]; b = x[3] - x[0]; d = y[1] - y[0]; e = y[3] - y[0]; }  // a parallelogram
    else {
        double den = dx1 * dy2 - dx2 * dy1;
        if (fabs(den) < 1e-9) return nullptr;
        g = (dx3 * dy2 - dx2 * dy3) / den;
        hh = (dx1 * dy3 - dx3 * dy1) / den;
        a = x[1] - x[0] + g * x[1]; b = x[3] - x[0] + hh * x[3];
        d = y[1] - y[0] + g * y[1]; e = y[3] - y[0] + hh * y[3];
    }
    PixelFormat pf = src.GetPixelFormat();  // read in the bitmap's own 32-bit format when it has one (no copy)
    if (pf != PixelFormat32bppARGB && pf != PixelFormat32bppPARGB) pf = PixelFormat32bppARGB;
    BitmapData sd;
    Rect sr(0, 0, W, H);
    if (src.LockBits(&sr, ImageLockModeRead, pf, &sd) != Ok) return nullptr;
    auto out = std::make_unique<Bitmap>(outW, outH, PixelFormat32bppARGB);
    BitmapData od;
    Rect orc(0, 0, outW, outH);
    if (out->LockBits(&orc, ImageLockModeWrite, PixelFormat32bppARGB, &od) != Ok) { src.UnlockBits(&sd); return nullptr; }
    auto px = [&](int xx, int yy) { return (const uint8_t*)sd.Scan0 + (ptrdiff_t)std::clamp(yy, 0, H - 1) * sd.Stride + (ptrdiff_t)std::clamp(xx, 0, W - 1) * 4; };
    for (int j = 0; j < outH; j++) {
        uint8_t* row = (uint8_t*)od.Scan0 + (ptrdiff_t)j * od.Stride;
        double v = (j + .5) / outH;
        for (int i = 0; i < outW; i++) {
            double u = (i + .5) / outW, k = g * u + hh * v + 1;
            if (fabs(k) < 1e-9) k = 1e-9;
            double sx = (a * u + b * v + c) / k - .5, sy = (d * u + e * v + f) / k - .5;
            int xi = (int)floor(sx), yi = (int)floor(sy);
            double fx = sx - xi, fy = sy - yi;
            const uint8_t *p00 = px(xi, yi), *p10 = px(xi + 1, yi), *p01 = px(xi, yi + 1), *p11 = px(xi + 1, yi + 1);
            for (int ch = 0; ch < 3; ch++)
                row[i * 4 + ch] = (uint8_t)(p00[ch] * (1 - fx) * (1 - fy) + p10[ch] * fx * (1 - fy) + p01[ch] * (1 - fx) * fy + p11[ch] * fx * fy + .5);
            row[i * 4 + 3] = 255;
        }
    }
    out->UnlockBits(&od);
    src.UnlockBits(&sd);
    return out;
}

// Name crops only: the paper becomes pure white and what clearly is not the name is painted out: pieces of the
// neighbouring lines that the crop edge cuts through, and ruled lines from side to side. Everything else stays,
// dots and faint strokes included, because a lost dot changes a Bengali letter.
// shortcut: print that lies fully inside the crop stays, telling it apart from handwriting needs a trained model.
void CleanName(Bitmap& b) {
    const int w = b.GetWidth(), h = b.GetHeight();
    BitmapData d;
    Rect all(0, 0, w, h);
    if (w < 8 || h < 8 || b.LockBits(&all, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppARGB, &d) != Ok) return;
    auto px = [&](int i) { return (uint8_t*)d.Scan0 + (ptrdiff_t)(i / w) * d.Stride + (ptrdiff_t)(i % w) * 4; };
    std::vector<uint8_t> ink((size_t)w * h), out((size_t)w * h);  // ink: 1 = dark, 2 = visited; out: 1 = paint white
    std::vector<int> L((size_t)w * h);
    int cnt[256] = {0}, acc = 0, bg = 255;
    for (int i = 0; i < w * h; i++) { const uint8_t* c = px(i); L[i] = (c[2] * 30 + c[1] * 59 + c[0] * 11) / 100; cnt[L[i]]++; }
    for (int v = 0; v < 256; v++) { acc += cnt[v]; if (acc >= .9 * w * h) { bg = v; break; } }
    for (int i = 0; i < w * h; i++) ink[i] = L[i] < bg - 35;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w;) {
            int e = x;
            while (e < w && ink[(size_t)y * w + e]) e++;
            if (e - x > .97 * w) for (int k = x; k < e; k++) { out[(size_t)y * w + k] = 1; ink[(size_t)y * w + k] = 0; }
            x = e + 1;
        }
    std::vector<int> todo, comp;
    std::vector<std::vector<int>> cut;  // pieces that may belong to the line above or below
    for (int n = 0; n < w * h; n++) {
        if (ink[n] != 1) continue;
        int ay = h, zy = 0;
        comp.clear();
        ink[n] = 2; todo.push_back(n);
        while (!todo.empty()) {
            int q = todo.back(); todo.pop_back(); comp.push_back(q);
            int qx = q % w, qy = q / w;
            ay = std::min(ay, qy); zy = std::max(zy, qy);
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                int x = qx + dx, y = qy + dy;
                if (x >= 0 && x < w && y >= 0 && y < h && ink[(size_t)y * w + x] == 1) { ink[(size_t)y * w + x] = 2; todo.push_back(y * w + x); }
            }
        }
        if ((ay == 0 && zy < .35 * h) || (zy == h - 1 && ay > .65 * h)) cut.push_back(comp);
    }
    for (auto& c : cut) for (int q : c) ink[q] = 3;
    for (auto& c : cut) {
        bool touches = false;  // a vowel sign, dot or stroke tip sits right against its letter; the next line has clear paper between
        for (int q : c) {
            const int x = q % w, y = q / w, step = y < h / 2 ? 1 : -1;
            const int gap = std::max(3, (int)((step > 0 ? .2 : .1) * h));  // more at the top: letter hooks sit high, captions sit low
            for (int k = 0; k <= gap && !touches; k++)
                for (int xx = std::max(0, x - gap); xx <= std::min(w - 1, x + gap) && !touches; xx++) {
                    int yy = y + step * k;
                    touches = yy >= 0 && yy < h && ink[(size_t)yy * w + xx] == 2;
                }
            if (touches) break;
        }
        if (!touches) for (int q : c) out[q] = 1;
    }
    for (int i = 0; i < w * h; i++) if (out[i]) ink[i] = 0;
    const int white = std::max(1, bg - 25);
    for (int i = 0; i < w * h; i++) {
        bool gone = out[i];
        if (!gone && !ink[i])  // the soft rim of a removed piece, but never next to writing that stays
            for (int dy = -2; dy <= 2 && !gone; dy++) for (int dx = -2; dx <= 2 && !gone; dx++) {
                int x = i % w + dx, y = i / w + dy;
                gone = x >= 0 && x < w && y >= 0 && y < h && out[(size_t)y * w + x];
            }
        uint8_t* c = px(i);
        for (int ch = 0; ch < 3; ch++) c[ch] = gone ? 255 : (uint8_t)std::min(255, c[ch] * 255 / white);
    }
    b.UnlockBits(&d);
}

#include "labeltemplate.h"

struct Gray { int w = 0, h = 0; std::vector<float> v; };  // ink strength 0..1
inline float At(const Gray& g, int x, int y) { return x >= 0 && y >= 0 && x < g.w && y < g.h ? g.v[(size_t)y * g.w + x] : 0.0f; }

// The template scaled by s and turned by deg degrees; outside it is paper.
static Gray Turned(const unsigned char* t, int tw, int th, double s, double deg) {
    const double a = deg * 3.14159265358979 / 180, c = cos(a), sn = sin(a);
    Gray o;
    o.w = (int)(s * (tw * c + th * std::fabs(sn)) + .5); o.h = (int)(s * (th * c + tw * std::fabs(sn)) + .5);
    o.v.assign((size_t)o.w * o.h, 0);
    auto px = [&](int x, int y) { return x >= 0 && y >= 0 && x < tw && y < th ? t[y * tw + x] / 255.0 : 0.0; };
    for (int y = 0; y < o.h; y++)
        for (int x = 0; x < o.w; x++) {
            const double dx = x + .5 - o.w / 2.0, dy = y + .5 - o.h / 2.0;
            const double sx = (c * dx + sn * dy) / s + tw / 2.0 - .5, sy = (-sn * dx + c * dy) / s + th / 2.0 - .5;
            const int xi = (int)floor(sx), yi = (int)floor(sy);
            const double fx = sx - xi, fy = sy - yi;
            o.v[(size_t)y * o.w + x] = (float)(px(xi, yi) * (1 - fx) * (1 - fy) + px(xi + 1, yi) * fx * (1 - fy) + px(xi, yi + 1) * (1 - fx) * fy + px(xi + 1, yi + 1) * fx * fy);
        }
    return o;
}

static Gray Half(const Gray& g) {
    Gray o;
    o.w = g.w / 2; o.h = g.h / 2; o.v.assign((size_t)o.w * o.h, 0);
    for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) o.v[(size_t)y * o.w + x] = (At(g, 2 * x, 2 * y) + At(g, 2 * x + 1, 2 * y) + At(g, 2 * x, 2 * y + 1) + At(g, 2 * x + 1, 2 * y + 1)) / 4;
    return o;
}

struct Hit { double score = -1, s = 1, deg = 0; int t = 0, x = 0, y = 0; };

// Normalised cross-correlation of one template variant over the given positions; keeps the best in `best`.
static void Match(const Gray& win, const std::vector<double>& I, const std::vector<double>& I2, Gray t, Hit& best, double s, double deg, int k, int xa, int ya, int xb, int yb) {
    if (t.w < 4 || t.h < 4) return;
    double mean = 0, norm = 0;
    for (float v : t.v) mean += v;
    mean /= t.v.size();
    for (float& v : t.v) { v -= (float)mean; norm += (double)v * v; }
    if (norm <= 0) return;
    const int W = win.w + 1;
    auto box = [&](const std::vector<double>& T, int x, int y) { return T[(size_t)(y + t.h) * W + x + t.w] - T[(size_t)y * W + x + t.w] - T[(size_t)(y + t.h) * W + x] + T[(size_t)y * W + x]; };
    for (int y = std::max(0, ya); y <= std::min(win.h - t.h, yb); y++)
        for (int x = std::max(0, xa); x <= std::min(win.w - t.w, xb); x++) {
            const double sum = box(I, x, y), var = box(I2, x, y) - sum * sum / t.v.size();
            if (var < 1) continue;
            float num = 0;
            for (int j = 0; j < t.h; j++) {
                const float *a = &win.v[(size_t)(y + j) * win.w + x], *b = &t.v[(size_t)j * t.w];
                for (int i = 0; i < t.w; i++) num += a[i] * b[i];
            }
            const double score = num / sqrt(norm * var);
            if (score > best.score) best = {score, s, deg, k, x, y};
        }
}

static void Integrals(const Gray& g, std::vector<double>& I, std::vector<double>& I2) {
    const int W = g.w + 1;
    I.assign((size_t)W * (g.h + 1), 0); I2 = I;
    for (int y = 0; y < g.h; y++)
        for (int x = 0; x < g.w; x++) {
            const double v = At(g, x, y);
            const size_t n = (size_t)(y + 1) * W + x + 1;
            I[n] = v + I[n - 1] + I[n - W] - I[n - W - 1];
            I2[n] = v * v + I2[n - 1] + I2[n - W] - I2[n - W - 1];
        }
}

// Finds the printed signature label in a 32bpp piece of a page (k = page pixels per 1/1280 of the page width) and
// paints it white. Pixels where a pen stroke runs straight through the print are left alone.
// shortcut: knows the two label prints of this office's form; another form needs its own template.
bool EraseLabel(Bitmap& part, double k) {
    const int pw = part.GetWidth(), ph = part.GetHeight();
    Gray win;
    std::vector<int> L;
    uint8_t paper = 255;
    win.w = (int)(pw / k + .5); win.h = (int)(ph / k + .5);
    if (win.w < 60 || win.h < 20 || win.w > 2000 || win.h > 1200) return false;
    {
        Bitmap shrunk(win.w, win.h, PixelFormat32bppARGB);
        {
            Graphics g(&shrunk);
            g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
            g.SetPixelOffsetMode(PixelOffsetModeHalf);
            g.DrawImage(&part, Rect(0, 0, win.w, win.h), 0, 0, pw, ph, UnitPixel);
        }
        BitmapData d;
        Rect all(0, 0, win.w, win.h);
        if (shrunk.LockBits(&all, ImageLockModeRead, PixelFormat32bppARGB, &d) != Ok) return false;
        L.assign((size_t)win.w * win.h, 0);
        int cnt[256] = {0}, acc = 0, bg = 255;
        for (int y = 0; y < win.h; y++) {
            const uint8_t* c = (const uint8_t*)d.Scan0 + (ptrdiff_t)y * d.Stride;
            for (int x = 0; x < win.w; x++, c += 4) { int v = (c[2] * 30 + c[1] * 59 + c[0] * 11) / 100; L[(size_t)y * win.w + x] = v; cnt[v]++; }
        }
        shrunk.UnlockBits(&d);
        for (int v = 0; v < 256; v++) { acc += cnt[v]; if (acc >= .9 * win.w * win.h) { bg = v; break; } }
        for (int v : L) win.v.push_back(std::clamp((bg - v - 25) / 60.0f, 0.0f, 1.0f));
        paper = (uint8_t)bg;
    }
    const unsigned char* T[2] = {kLabel0, kLabel1};
    const int TW[2] = {kLabel0W, kLabel1W}, TH[2] = {kLabel0H, kLabel1H};
    // coarse search at half size, then the best few again at full size
    Gray hw = Half(win);
    std::vector<double> I, I2;
    Integrals(hw, I, I2);
    std::vector<Hit> coarse;
    for (int t = 0; t < 2; t++)
        for (double s = .72; s < 1.35; s += .12)
            for (double deg = -6; deg <= 6; deg += 6) {
                Hit h;
                Match(hw, I, I2, Half(Turned(T[t], TW[t], TH[t], s, deg)), h, s, deg, t, 0, 0, hw.w, hw.h);
                if (h.score > .35) coarse.push_back(h);
            }
    std::sort(coarse.begin(), coarse.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    if (coarse.size() > 4) coarse.resize(4);
    Integrals(win, I, I2);
    Hit best;
    for (const Hit& c : coarse)
        for (double s = c.s - .06; s <= c.s + .061; s += .06)
            for (double deg = c.deg - 3; deg <= c.deg + 3; deg += 3)
                Match(win, I, I2, Turned(T[c.t], TW[c.t], TH[c.t], s, deg), best, s, deg, c.t, 2 * c.x - 4, 2 * c.y - 4, 2 * c.x + 4, 2 * c.y + 4);
    if (best.score < .645) return false;  // on the office's pages: wrong places reach .64, the label .65 and up

    const Gray t = Turned(T[best.t], TW[best.t], TH[best.t], best.s, best.deg);
    const int W = win.w, H = win.h;
    std::vector<uint8_t> mask((size_t)W * H, 0), keep = mask, print = mask;  // mask: the print and its soft rim
    for (int y = 0; y < t.h; y++)
        for (int x = 0; x < t.w; x++)
            if (At(t, x, y) > .25f && best.x + x >= 0 && best.y + y >= 0 && best.x + x < W && best.y + y < H) print[(size_t)(best.y + y) * W + best.x + x] = 1;
    for (int y = 0; y < t.h; y++)
        for (int x = 0; x < t.w; x++)
            if (At(t, x, y) > .25f)
                for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++) {
                    int X = best.x + x + dx, Y = best.y + y + dy;
                    if (X >= 0 && Y >= 0 && X < W && Y < H) mask[(size_t)Y * W + X] = 1;
                }
    auto ink = [&](int x, int y) { return At(win, x, y) > .35f; };
    auto through = [&](int x, int y, int dx, int dy) {  // unbroken ink from here to outside the label's print
        for (int n = 1; n <= 22; n++) {
            const int X = x + n * dx, Y = y + n * dy;
            if (X < 0 || Y < 0 || X >= W || Y >= H || !ink(X, Y)) return false;
            if (!mask[(size_t)Y * W + X]) return ink(X + 2 * dx, Y + 2 * dy);
        }
        return false;
    };
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            if (!mask[(size_t)y * W + x] || !ink(x, y)) continue;
            const int dirs[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
            for (auto& d : dirs)
                if (through(x, y, d[0], d[1]) && through(x, y, -d[0], -d[1])) {
                    for (int yy = std::max(0, y - 1); yy <= std::min(H - 1, y + 1); yy++)
                        for (int xx = std::max(0, x - 1); xx <= std::min(W - 1, x + 1); xx++) keep[(size_t)yy * W + xx] = 1;
                    break;
                }
        }
    // a pen tail that dips into the label and stops there: ink still joined to the writing outside, between the glyphs
    std::vector<int> todo;
    for (int n = 0; n < W * H; n++)
        if (!mask[n] && ink(n % W, n / W)) todo.push_back(n);
    while (!todo.empty()) {
        const int q = todo.back(); todo.pop_back();
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
            const int x = q % W + dx, y = q / W + dy;
            if (x < 0 || y < 0 || x >= W || y >= H) continue;
            const size_t n = (size_t)y * W + x;
            if (mask[n] && !print[n] && !keep[n] && ink(x, y)) { keep[n] = 1; todo.push_back((int)n); }
        }
    }
    BitmapData d;
    Rect all(0, 0, pw, ph);
    if (part.LockBits(&all, ImageLockModeRead | ImageLockModeWrite, PixelFormat32bppARGB, &d) != Ok) return false;
    for (int y = 0; y < ph; y++) {
        uint8_t* c = (uint8_t*)d.Scan0 + (ptrdiff_t)y * d.Stride;
        const int Y = std::min(H - 1, (int)(y / k));
        for (int x = 0; x < pw; x++, c += 4) {
            const size_t n = (size_t)Y * W + std::min(W - 1, (int)(x / k));
            if (mask[n] && !keep[n]) c[0] = c[1] = c[2] = paper;  // not pure white: CleanName judges the paper shade
        }
    }
    part.UnlockBits(&d);
    return true;
}

// The name crop as it is saved: printed label painted out, then straightened and given a white background.
// The label is looked for in the page around the shape, so a label cut by the shape's edge is still found.
std::unique_ptr<Bitmap> CutName(Bitmap& src, const Sel& sel) {
    const int W = src.GetWidth(), H = src.GetHeight();
    Sel s = sel;
    if (!s.quad) ToQuad(s);
    double ax = 1, ay = 1, zx = 0, zy = 0;
    for (int i = 0; i < 4; i++) { ax = std::min(ax, s.qx[i]); zx = std::max(zx, s.qx[i]); ay = std::min(ay, s.qy[i]); zy = std::max(zy, s.qy[i]); }
    const double k = W / 1280.0;
    const int x0 = std::max(0, (int)(ax * W - 170 * k)), x1 = std::min(W, (int)(zx * W + 170 * k));
    const int y0 = std::max(0, (int)(ay * H - 45 * k)), y1 = std::min(H, (int)(zy * H + 45 * k));
    if (x1 - x0 < 2 || y1 - y0 < 2) return nullptr;
    std::unique_ptr<Bitmap> part(src.Clone(x0, y0, x1 - x0, y1 - y0, PixelFormat32bppARGB)), c;
    if (!part) return nullptr;
    EraseLabel(*part, k);
    if (sel.quad) {
        for (int i = 0; i < 4; i++) { s.qx[i] = (s.qx[i] * W - x0) / (x1 - x0); s.qy[i] = (s.qy[i] * H - y0) / (y1 - y0); }
        c = WarpQuad(*part, s);
    } else {
        int l = std::clamp((int)(sel.x0 * W + .5), 0, W), r = std::clamp((int)(sel.x1 * W + .5), 0, W);
        int t = std::clamp((int)(sel.y0 * H + .5), 0, H), b = std::clamp((int)(sel.y1 * H + .5), 0, H);
        if (r - l < 1 || b - t < 1) return nullptr;
        c.reset(part->Clone(l - x0, t - y0, r - l, b - t, PixelFormat32bppARGB));
    }
    if (c) CleanName(*c);
    return c;
}

// Crops one file into dst under the same name and format. A free shape is straightened into a rectangle.
bool SaveCrop(const fs::path& p, const Sel& sel, const fs::path& dst, bool name = false) {
    Bitmap src(p.c_str());
    if (src.GetLastStatus() != Ok || !sel.has) return false;
    std::unique_ptr<Bitmap> c;
    if (name) c = CutName(src, sel);
    else if (sel.quad) c = WarpQuad(src, sel);
    else {
        int W = src.GetWidth(), H = src.GetHeight();
        int x0 = std::clamp((int)(sel.x0 * W + .5), 0, W), x1 = std::clamp((int)(sel.x1 * W + .5), 0, W);
        int y0 = std::clamp((int)(sel.y0 * H + .5), 0, H), y1 = std::clamp((int)(sel.y1 * H + .5), 0, H);
        if (x1 - x0 < 1 || y1 - y0 < 1) return false;
        c.reset(src.Clone(x0, y0, x1 - x0, y1 - y0, PixelFormatDontCare));
    }
    if (!c) return false;
    c->SetResolution(src.GetHorizontalResolution(), src.GetVerticalResolution());

    auto e = Lower(p.extension().wstring());
    const wchar_t* mime = L"image/png";
    if (e == L".jpg" || e == L".jpeg") mime = L"image/jpeg";
    else if (e == L".bmp") mime = L"image/bmp";
    else if (e == L".tif" || e == L".tiff") mime = L"image/tiff";
    else if (e == L".gif") mime = L"image/gif";
    CLSID clsid;
    if (!GetEncoder(mime, &clsid)) return false;

    ULONG q = 95;
    EncoderParameters ep{};
    ep.Count = 1;
    ep.Parameter[0].Guid = EncoderQuality;
    ep.Parameter[0].Type = EncoderParameterValueTypeLong;
    ep.Parameter[0].NumberOfValues = 1;
    ep.Parameter[0].Value = &q;
    bool jpg = !wcscmp(mime, L"image/jpeg");
    return c->Save((dst / p.filename()).c_str(), &clsid, jpg ? &ep : nullptr) == Ok;
}

// ---------------------------------------------------------------- photo detection
// The photo is a big block where most pixels differ from the paper, unlike sparse handwriting/lines.
// Tunables (shortcut: tuned on one office's scans, retune if forms change):
const int    kWork = 500;       // working size (longest side) in pixels
const int    kInkDelta = 40;    // darker than the local paper by this much counts as ink
const int    kPaperSat = 45;    // colour saturation above this counts as ink
const double kDense = 0.75;     // window fill needed to count as "photo-like"
const double kMinArea = 0.006, kMaxArea = 0.30;  // blob bbox as share of page
const double kMinAspect = 0.5, kMaxAspect = 1.3; // width / height
const double kSizeTol = 0.22;   // a box this far from the typical photo size is not trusted
const double kNearMin = 0.10;   // share of dense pixels the size-prior window must hold
const int    kEdge = 10;        // average grey step per pixel row/column that counts as a visible photo border
const double kNearColor = 0.10; // share of colourful pixels it must hold (rejects handwriting/tables)

struct Analysis {
    int w = 0, h = 0, half = 0;
    std::vector<uint8_t> L, ink, dense;  // L = greyscale thumbnail
    std::vector<int> I, D, C;  // integral images of ink, dense and colourful pixels
    int box(const std::vector<int>& T, int xa, int ya, int xb, int yb) const {  // [xa,xb) x [ya,yb)
        return T[(size_t)yb * (w + 1) + xb] - T[(size_t)ya * (w + 1) + xb] - T[(size_t)yb * (w + 1) + xa] + T[(size_t)ya * (w + 1) + xa];
    }
};

std::vector<int> Integral(const std::vector<uint8_t>& m, int w, int h) {
    std::vector<int> T((size_t)(w + 1) * (h + 1), 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            T[(size_t)(y + 1) * (w + 1) + x + 1] = m[(size_t)y * w + x] + T[(size_t)y * (w + 1) + x + 1] + T[(size_t)(y + 1) * (w + 1) + x] - T[(size_t)y * (w + 1) + x];
    return T;
}

bool Analyze(Bitmap& src, Analysis& a) {
    int W = src.GetWidth(), H = src.GetHeight();
    if (W < 20 || H < 20) return false;
    double sc = std::min(1.0, (double)kWork / std::max(W, H));
    int w = std::max(1, (int)(W * sc)), h = std::max(1, (int)(H * sc));
    Bitmap thumb(w, h, PixelFormat32bppARGB);
    {
        Graphics g(&thumb);
        g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        g.DrawImage(&src, Rect(0, 0, w, h), 0, 0, W, H, UnitPixel);
    }
    BitmapData d;
    Rect all(0, 0, w, h);
    if (thumb.LockBits(&all, ImageLockModeRead, PixelFormat32bppARGB, &d) != Ok) return false;
    std::vector<uint8_t> L((size_t)w * h), sat((size_t)w * h);
    for (int y = 0; y < h; y++) {
        const uint8_t* row = (const uint8_t*)d.Scan0 + (size_t)y * d.Stride;
        for (int x = 0; x < w; x++) {
            int b = row[x * 4], gg = row[x * 4 + 1], r = row[x * 4 + 2];
            L[(size_t)y * w + x] = (uint8_t)((r * 30 + gg * 59 + b * 11) / 100);
            sat[(size_t)y * w + x] = (uint8_t)(std::max({r, gg, b}) - std::min({r, gg, b}));
        }
    }
    thumb.UnlockBits(&d);

    // Local paper brightness: 80th percentile of each cell, then the max over nearby cells
    // (so a cell sitting fully inside the photo still sees the paper around it). Handles grey scans.
    int cell = std::max(4, w / 32), cw = (w + cell - 1) / cell, chh = (h + cell - 1) / cell;
    std::vector<int> pc((size_t)cw * chh), bg((size_t)cw * chh);
    for (int cy = 0; cy < chh; cy++)
        for (int cx = 0; cx < cw; cx++) {
            int hist[256] = {0}, n = 0;
            for (int y = cy * cell; y < std::min(h, (cy + 1) * cell); y++)
                for (int x = cx * cell; x < std::min(w, (cx + 1) * cell); x++) { hist[L[(size_t)y * w + x]]++; n++; }
            int acc = 0, v = 0;
            while (v < 255 && acc + hist[v] < n * 0.8) acc += hist[v++];
            pc[(size_t)cy * cw + cx] = v;
        }
    const int rr = 4;
    for (int cy = 0; cy < chh; cy++)
        for (int cx = 0; cx < cw; cx++) {
            int mx = 0;
            for (int y = std::max(0, cy - rr); y <= std::min(chh - 1, cy + rr); y++)
                for (int x = std::max(0, cx - rr); x <= std::min(cw - 1, cx + rr); x++) mx = std::max(mx, pc[(size_t)y * cw + x]);
            bg[(size_t)cy * cw + cx] = mx;
        }
    a.w = w; a.h = h;
    a.L = L;
    a.ink.assign((size_t)w * h, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            a.ink[i] = L[i] < bg[(size_t)(y / cell) * cw + x / cell] - kInkDelta || sat[i] > kPaperSat;
        }
    a.I = Integral(a.ink, w, h);

    a.half = std::max(3, (int)(w * 0.02));
    int mg = std::max(1, (int)(std::min(w, h) * 0.02));  // ignore scanner edges
    a.dense.assign((size_t)w * h, 0);
    for (int y = mg; y < h - mg; y++)
        for (int x = mg; x < w - mg; x++) {
            int xa = std::max(0, x - a.half), xb = std::min(w, x + a.half + 1), ya = std::max(0, y - a.half), yb = std::min(h, y + a.half + 1);
            a.dense[(size_t)y * w + x] = a.box(a.I, xa, ya, xb, yb) >= kDense * (xb - xa) * (yb - ya);
        }
    a.D = Integral(a.dense, w, h);
    std::vector<uint8_t> col((size_t)w * h);
    for (size_t i = 0; i < col.size(); i++) col[i] = sat[i] > kPaperSat;
    a.C = Integral(col, w, h);  // faces/clothes are colourful, handwriting is not
    return true;
}

// Strict: the biggest photo-shaped solid block on the page.
bool FindStrict(const Analysis& a, Sel& s) {
    int w = a.w, h = a.h, half = a.half;
    std::vector<uint8_t> seen((size_t)w * h, 0);
    std::vector<int> stack;
    int best = 0, bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    for (int sy = 0; sy < h; sy++)
        for (int sx = 0; sx < w; sx++) {
            size_t si = (size_t)sy * w + sx;
            if (!a.dense[si] || seen[si]) continue;
            int cnt = 0, x0 = sx, x1 = sx, y0 = sy, y1 = sy;
            stack.assign(1, (int)si); seen[si] = 1;
            while (!stack.empty()) {
                int i = stack.back(); stack.pop_back();
                int x = i % w, y = i / w;
                cnt++; x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
                const int nx[4] = {x - 1, x + 1, x, x}, ny[4] = {y, y, y - 1, y + 1};
                for (int k = 0; k < 4; k++) {
                    if (nx[k] < 0 || ny[k] < 0 || nx[k] >= w || ny[k] >= h) continue;
                    size_t ni = (size_t)ny[k] * w + nx[k];
                    if (a.dense[ni] && !seen[ni]) { seen[ni] = 1; stack.push_back((int)ni); }
                }
            }
            double bw = x1 - x0 + 1, bh = y1 - y0 + 1, area = bw * bh / ((double)w * h);
            if (area < kMinArea || area > kMaxArea || cnt < 0.6 * bw * bh) continue;
            if (bw / bh < kMinAspect || bw / bh > kMaxAspect) continue;
            if (cnt > best) { best = cnt; bx0 = x0; bx1 = x1; by0 = y0; by1 = y1; }
        }
    if (!best) return false;
    // dense map is eroded by the window; grow the box, then trim edges that are mostly paper
    bx0 = std::max(0, bx0 - half); by0 = std::max(0, by0 - half);
    bx1 = std::min(w - 1, bx1 + half); by1 = std::min(h - 1, by1 + half);
    auto rowFill = [&](int y) { return a.box(a.I, bx0, y, bx1 + 1, y + 1) / (double)(bx1 - bx0 + 1); };
    auto colFill = [&](int x) { return a.box(a.I, x, by0, x + 1, by1 + 1) / (double)(by1 - by0 + 1); };
    while (bx0 < bx1 && colFill(bx0) < 0.5) bx0++;
    while (bx1 > bx0 && colFill(bx1) < 0.5) bx1--;
    while (by0 < by1 && rowFill(by0) < 0.5) by0++;
    while (by1 > by0 && rowFill(by1) < 0.5) by1--;
    s = {(double)bx0 / w, (double)by0 / h, (double)(bx1 + 1) / w, (double)(by1 + 1) / h, true};
    return true;
}

// Fallback for photos with a light backdrop: slide a window of the typical photo size (pw x ph, as
// fractions of the page) to where the most solid pixels sit. A guess, so the caller marks it "check".
bool FindNear(const Analysis& a, double pw, double ph, Sel& s) {
    int w = a.w, h = a.h, ww = std::max(4, (int)(pw * w + .5)), wh = std::max(4, (int)(ph * h + .5));
    if (ww >= w || wh >= h) return false;
    int best = -1, bx = 0, by = 0;
    for (int y = 0; y + wh <= h; y += 2)
        for (int x = 0; x + ww <= w; x += 2) {
            if (a.box(a.C, x, y, x + ww, y + wh) < kNearColor * ww * wh) continue;
            int v = a.box(a.D, x, y, x + ww, y + wh);
            if (v > best) { best = v; bx = x; by = y; }
        }
    if (best < kNearMin * ww * wh) return false;
    // Photos are cut off at the chest, so the solid mass (suit/clothes) ends at the photo's bottom edge:
    // line the window's bottom up with it (the dense map is eroded a little, hence the margin).
    {
        int y0 = std::max(0, by - wh / 4), y1 = std::min(h, by + wh + wh / 4), bot = -1;
        for (int y = y0; y < y1; y++)
            if (a.box(a.D, bx, y, bx + ww, y + 1) >= 0.15 * ww) bot = y;
        if (bot >= by + wh * 0.55 && bot <= by + wh * 1.2) by = std::clamp(bot + 1 + (int)(a.half * 0.6) - wh, 0, h - wh);
        double sx = 0, n = 0;  // centre sideways on the mass
        for (int y = by; y < by + wh; y++)
            for (int x = bx; x < bx + ww; x++)
                if (a.dense[(size_t)y * w + x]) { sx += x; n++; }
        if (n > 0) bx = std::clamp((int)(sx / n - ww / 2.0 + .5), 0, w - ww);
    }
    // Snap each edge to a visible photo border (paper edge / shadow line) when there is one nearby.
    {
        int d = std::max(3, (int)(ww * 0.07)), x0 = bx, x1 = bx + ww, y0 = by, y1 = by + wh;
        auto vert = [&](int x, int ya, int yb) {  // grey step across column x
            if (x < 1 || x > w - 2) return 0.0;
            double t = 0;
            for (int y = ya; y < yb; y++) t += abs((int)a.L[(size_t)y * w + x + 1] - (int)a.L[(size_t)y * w + x - 1]);
            return t / std::max(1, yb - ya);
        };
        auto horz = [&](int y, int xa, int xb) {
            if (y < 1 || y > h - 2) return 0.0;
            double t = 0;
            for (int x = xa; x < xb; x++) t += abs((int)a.L[(size_t)(y + 1) * w + x] - (int)a.L[(size_t)(y - 1) * w + x]);
            return t / std::max(1, xb - xa);
        };
        int ya = by + wh / 6, yb = by + wh - wh / 6, xa = bx + ww / 6, xb = bx + ww - ww / 6;
        auto snapV = [&](int x) { int best = x; double bs = kEdge; for (int c = x - d; c <= x + d; c++) { double g = vert(c, ya, yb); if (g > bs) { bs = g; best = c; } } return best; };
        auto snapH = [&](int y) { int best = y; double bs = kEdge; for (int c = y - d; c <= y + d; c++) { double g = horz(c, xa, xb); if (g > bs) { bs = g; best = c; } } return best; };
        int nx0 = snapV(x0), nx1 = snapV(x1), ny0 = snapH(y0), ny1 = snapH(y1);
        if (nx1 - nx0 > 0.85 * ww && nx1 - nx0 < 1.15 * ww && ny1 - ny0 > 0.85 * wh && ny1 - ny0 < 1.15 * wh) { bx = nx0; ww = nx1 - nx0; by = ny0; wh = ny1 - ny0; }
        bx = std::clamp(bx, 0, w - ww); by = std::clamp(by, 0, h - wh);
    }
    s = {(double)bx / w, (double)by / h, (double)(bx + ww) / w, (double)(by + wh) / h, true};
    return true;
}

// ---------------------------------------------------------------- face-anchored detection
// The face says where the photo is; the photo's four borders are then fitted around it.
const int kFaceWork = 1600;  // longest side handed to the face detector (it finds more faces than at full size)

// Windows' built-in offline face detector. Boxes are fractions of the image, biggest first; empty when there
// is no face or the detector is unavailable. Call from a worker thread only (it blocks on a WinRT operation).
std::vector<RectF> FindFaces(Bitmap& src) {
    std::vector<RectF> out;
    int W = src.GetWidth(), H = src.GetHeight();
    double sc = std::min(1.0, (double)kFaceWork / std::max(W, H));
    int w = std::max(1, (int)(W * sc)), h = std::max(1, (int)(H * sc));
    try {
        using namespace winrt::Windows::Graphics::Imaging;
        winrt::init_apartment();
        Bitmap small_(w, h, PixelFormat32bppARGB);
        {
            Graphics g(&small_);
            g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
            g.DrawImage(&src, Rect(0, 0, w, h), 0, 0, W, H, UnitPixel);
        }
        winrt::Windows::Storage::Streams::Buffer buf((uint32_t)(w * h));
        buf.Length((uint32_t)(w * h));
        uint8_t* grey = buf.data();
        BitmapData d;
        Rect all(0, 0, w, h);
        if (small_.LockBits(&all, ImageLockModeRead, PixelFormat32bppARGB, &d) != Ok) return out;
        for (int y = 0; y < h; y++) {
            const uint8_t* row = (const uint8_t*)d.Scan0 + (ptrdiff_t)y * d.Stride;
            for (int x = 0; x < w; x++) grey[(size_t)y * w + x] = (uint8_t)((row[x * 4 + 2] * 30 + row[x * 4 + 1] * 59 + row[x * 4] * 11) / 100);
        }
        small_.UnlockBits(&d);
        auto detector = winrt::Windows::Media::FaceAnalysis::FaceDetector::CreateAsync().get();
        auto faces = detector.DetectFacesAsync(SoftwareBitmap::CreateCopyFromBuffer(buf, BitmapPixelFormat::Gray8, w, h)).get();
        for (auto const& f : faces) {
            auto b = f.FaceBox();
            out.push_back(RectF((REAL)b.X / w, (REAL)b.Y / h, (REAL)b.Width / w, (REAL)b.Height / h));
        }
    } catch (winrt::hresult_error const&) { out.clear(); }  // detection then falls back to the block search
    std::sort(out.begin(), out.end(), [](const RectF& a, const RectF& b) { return a.Width > b.Width; });
    return out;
}

// Fits the photo's borders around one face. Works on a patch where the face is 80 px wide, tries small tilts,
// and scores a rectangle by how much of each side lies on a visible edge, minus how unusual its shape is for
// a passport photo (and for this folder: pw = typical photo width as a share of the page, 0 = unknown).
// strong = at least three sides sit on a real edge. A tilted photo comes back as a four-corner shape.
bool FitPhoto(Bitmap& src, const RectF& face, double pw, Sel& s, double& score, bool& strong) {
    const int U = 80, R = 232, N = 2 * R, kStep = 30;  // kStep: colour step across a border
    const double kPrior = 0.08;
    // left, right, top, bottom: distance from the face centre in face widths (typical, spread, range)
    const double med[4] = {1.12, 1.15, 1.12, 1.8}, spr[4] = {.25, .25, .25, .4}, lo[4] = {.8, .8, .8, 1.2}, hi[4] = {1.7, 1.7, 1.8, 2.5};
    int W = src.GetWidth(), H = src.GetHeight();
    double fw = face.Width * W, cx = (face.X + face.Width / 2.0) * W, cy = (face.Y + face.Height / 2.0) * H;
    if (fw < 8) return false;
    double k = U / fw;
    Bitmap patch(N, N, PixelFormat32bppARGB);
    {
        Graphics g(&patch);
        g.Clear(Color(255, 0, 0, 0));
        g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        g.DrawImage(&src, RectF(0, 0, N, N), (REAL)(cx - R / k), (REAL)(cy - R / k), (REAL)(N / k), (REAL)(N / k), UnitPixel);
    }
    score = -1e18;
    double bestAng = 0, bd[4] = {0, 0, 0, 0}, bsup[4] = {0, 0, 0, 0};
    std::vector<uint8_t> ex((size_t)N * N), ey((size_t)N * N);
    std::vector<int> cX((size_t)(N + 1) * N), cY((size_t)(N + 1) * N);  // running edge counts down a column / along a row
    for (int ang = -4; ang <= 4; ang += 2) {
        Bitmap rot(N, N, PixelFormat32bppARGB);
        {
            Graphics g(&rot);
            g.Clear(Color(255, 0, 0, 0));
            g.SetInterpolationMode(InterpolationModeBilinear);
            g.TranslateTransform((REAL)R, (REAL)R);
            g.RotateTransform((REAL)-ang);
            g.TranslateTransform((REAL)-R, (REAL)-R);
            g.DrawImage(&patch, 0, 0, N, N);
        }
        BitmapData d;
        Rect all(0, 0, N, N);
        if (rot.LockBits(&all, ImageLockModeRead, PixelFormat32bppARGB, &d) != Ok) return false;
        std::fill(ex.begin(), ex.end(), (uint8_t)0);
        std::fill(ey.begin(), ey.end(), (uint8_t)0);
        auto px = [&](int x, int y) { return (const uint8_t*)d.Scan0 + (ptrdiff_t)y * d.Stride + (ptrdiff_t)x * 4; };
        auto step = [](const uint8_t* a, const uint8_t* b) { return std::max({abs(a[0] - b[0]), abs(a[1] - b[1]), abs(a[2] - b[2])}); };
        for (int y = 1; y < N - 1; y++)
            for (int x = 1; x < N - 1; x++) {  // each edge pixel is widened by one on both sides
                if (step(px(x + 1, y), px(x - 1, y)) > kStep) ex[(size_t)y * N + x - 1] = ex[(size_t)y * N + x] = ex[(size_t)y * N + x + 1] = 1;
                if (step(px(x, y + 1), px(x, y - 1)) > kStep) ey[(size_t)(y - 1) * N + x] = ey[(size_t)y * N + x] = ey[(size_t)(y + 1) * N + x] = 1;
            }
        rot.UnlockBits(&d);
        for (int x = 0; x < N; x++) {
            cX[x] = 0;
            for (int y = 0; y < N; y++) cX[(size_t)(y + 1) * N + x] = cX[(size_t)y * N + x] + ex[(size_t)y * N + x];
        }
        for (int y = 0; y < N; y++) {
            cY[(size_t)y * (N + 1)] = 0;
            for (int x = 0; x < N; x++) cY[(size_t)y * (N + 1) + x + 1] = cY[(size_t)y * (N + 1) + x] + ey[(size_t)y * N + x];
        }
        auto vsup = [&](int x, int y0, int y1) { return (cX[(size_t)y1 * N + x] - cX[(size_t)y0 * N + x]) / (double)(y1 - y0); };
        auto hsup = [&](int y, int x0, int x1) { return (cY[(size_t)y * (N + 1) + x1] - cY[(size_t)y * (N + 1) + x0]) / (double)(x1 - x0); };

        std::vector<int> cand[4];  // the few best positions of each side, plus the typical one
        for (int side = 0; side < 4; side++) {
            std::vector<std::pair<double, int>> v;
            for (int dist = (int)(lo[side] * U); dist < (int)(hi[side] * U); dist++) {
                int pos = (side == 0 || side == 2) ? R - dist : R + dist;
                double sup = side < 2 ? vsup(pos, R - (int)(.9 * U), R + (int)(1.3 * U)) : hsup(pos, R - (int)(.95 * U), R + (int)(.95 * U));
                double off = (dist / (double)U - med[side]) / spr[side];
                v.push_back({sup - kPrior * off * off, dist});
            }
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
            for (auto& c : v) {
                if (cand[side].size() == 6) break;
                if (std::all_of(cand[side].begin(), cand[side].end(), [&](int o) { return abs(o - c.second) > 4; })) cand[side].push_back(c.second);
            }
            cand[side].push_back((int)(med[side] * U));
        }
        for (int l : cand[0]) for (int r : cand[1]) for (int u : cand[2]) for (int dn : cand[3]) {
            int x0 = R - l, x1 = R + r, y0 = R - u, y1 = R + dn;
            double sup[4] = {vsup(x0, y0, y1), vsup(x1, y0, y1), hsup(y0, x0, x1), hsup(y1, x0, x1)};
            const int dist[4] = {l, r, u, dn};
            double pen = 0;
            for (int i = 0; i < 4; i++) { double off = (dist[i] / (double)U - med[i]) / spr[i]; pen += off * off; }
            double asp = ((l + r) / (double)(u + dn) - .79) / .07;
            pen += asp * asp;
            if (pw > 0) { double size = ((l + r) / k / W - pw) / (0.1 * pw); pen += size * size; }
            double sc = sup[0] + sup[1] + sup[2] + sup[3] - kPrior * pen;
            if (sc > score) { score = sc; bestAng = ang; for (int i = 0; i < 4; i++) { bd[i] = dist[i]; bsup[i] = sup[i]; } }
        }
    }
    std::sort(bsup, bsup + 4);
    strong = bsup[1] > 0.6;
    double th = bestAng * 3.14159265358979 / 180;
    const double qx[4] = {-bd[0], bd[1], bd[1], -bd[0]}, qy[4] = {-bd[2], -bd[2], bd[3], bd[3]};
    s = Sel();
    s.has = s.quad = true;
    for (int i = 0; i < 4; i++) {
        s.qx[i] = std::clamp((cx + (qx[i] * cos(th) - qy[i] * sin(th)) / k) / W, 0.0, 1.0);
        s.qy[i] = std::clamp((cy + (qx[i] * sin(th) + qy[i] * cos(th)) / k) / H, 0.0, 1.0);
    }
    QuadBounds(s);
    if (bestAng == 0) s.quad = false;
    return s.x1 > s.x0 && s.y1 > s.y0;
}

// ---------------------------------------------------------------- handwritten name (applicant's name / signature)
// The name cannot be read (no Bengali OCR here), so three small convolutional nets trained on 1057 finished crops
// (namemodel.h, see train_mac/) look at where the ink sits on the page and mark the most likely place. On pages they
// had not seen they were right (half overlap or better) on 44 of 49, so the caller always marks the result "check".
// The page is shrunk to 640 px wide, turned into an ink map and pooled 4x4, exactly as in training.
const int kNameW = 640;

bool GreyPage(Bitmap& src, int w, int h, std::vector<uint8_t>& L) {  // the page resized to w x h, one brightness per dot
    Bitmap thumb(w, h, PixelFormat32bppARGB);
    {
        Graphics g(&thumb);
        g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        g.DrawImage(&src, Rect(0, 0, w, h), 0, 0, src.GetWidth(), src.GetHeight(), UnitPixel);
    }
    BitmapData d;
    Rect all(0, 0, w, h);
    if (thumb.LockBits(&all, ImageLockModeRead, PixelFormat32bppARGB, &d) != Ok) return false;
    L.resize((size_t)w * h);
    for (int y = 0; y < h; y++) {
        const uint8_t* row = (const uint8_t*)d.Scan0 + (size_t)y * d.Stride;
        for (int x = 0; x < w; x++) L[(size_t)y * w + x] = (uint8_t)((row[x * 4 + 2] * 299 + row[x * 4 + 1] * 587 + row[x * 4] * 114) / 1000);
    }
    thumb.UnlockBits(&d);
    return true;
}

bool NameGrid(Bitmap& src, std::vector<float>& p, int& h4, int& w4) {
    int W = src.GetWidth(), H = src.GetHeight();
    if (W < 20 || H < 20) return false;
    int w = kNameW, h = std::max(8, (int)(H * (double)kNameW / W));
    std::vector<uint8_t> L, ink((size_t)w * h);
    if (!GreyPage(src, w, h, L)) return false;
    const int b = 24;  // paper brightness = 90th percentile of each 24 px block
    for (int by = 0; by < h; by += b)
        for (int bx = 0; bx < w; bx += b) {
            int x1 = std::min(w, bx + b), y1 = std::min(h, by + b), cnt[256] = {0}, n = 0;
            for (int y = by; y < y1; y++) for (int x = bx; x < x1; x++) { cnt[L[(size_t)y * w + x]]++; n++; }
            double pos = 0.9 * (n - 1);
            int lo = (int)pos, acc = 0, v0 = 0, v1 = 0;
            for (int v = 0; v < 256; v++) { if (acc <= lo && lo < acc + cnt[v]) v0 = v; if (acc <= lo + 1 && lo + 1 < acc + cnt[v]) v1 = v; acc += cnt[v]; }
            double bg = v0 + (pos - lo) * (v1 - v0);
            for (int y = by; y < y1; y++) for (int x = bx; x < x1; x++) ink[(size_t)y * w + x] = L[(size_t)y * w + x] < bg - 45;
        }
    for (int pass = 0; pass < 2; pass++) {  // scanner edges: mostly-dark columns / rows are not writing
        std::vector<int> cs(w, 0);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) cs[x] += ink[(size_t)y * w + x];
        std::vector<char> cf(w), dil(w, 0);
        for (int x = 0; x < w; x++) cf[x] = cs[x] > 0.5 * h;
        for (int x = 0; x < w; x++) if (cf[x]) for (int k = std::max(0, x - 4); k <= std::min(w - 1, x + 4); k++) dil[k] = 1;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) if (dil[x]) ink[(size_t)y * w + x] = 0;
        for (int y = 0; y < h; y++) {
            int s = 0;
            for (int x = 0; x < w; x++) s += ink[(size_t)y * w + x];
            if (s > 0.6 * w) std::fill(ink.begin() + (size_t)y * w, ink.begin() + (size_t)(y + 1) * w, (uint8_t)0);
        }
    }
    h4 = h / 4; w4 = w / 4;
    p.assign((size_t)h4 * w4, 0);
    for (int y = 0; y < h4; y++)
        for (int x = 0; x < w4; x++) {
            int s = 0;
            for (int dy = 0; dy < 4; dy++) for (int dx = 0; dx < 4; dx++) s += ink[(size_t)(y * 4 + dy) * w + x * 4 + dx];
            p[(size_t)y * w4 + x] = s / 16.0f;
        }
    return true;
}

#include "namemodel.h"

// One 3x3 convolution with zero padding, spread d cells apart (the same maths as the training code), then ReLU.
inline void NameConv(const std::vector<float>& in, std::vector<float>& out, int nin, int nout, int d, int h, int w, const float* W, const float* B) {
    out.assign((size_t)nout * h * w, 0);
    for (int o = 0; o < nout; o++) {
        float* dst = &out[(size_t)o * h * w];
        std::fill(dst, dst + (size_t)h * w, B[o]);
        for (int i = 0; i < nin; i++)
            for (int ky = 0; ky < 3; ky++)
                for (int kx = 0; kx < 3; kx++) {
                    const float k = W[((o * nin + i) * 3 + ky) * 3 + kx];
                    const int dy = (ky - 1) * d, dx = (kx - 1) * d, x0 = std::max(0, -dx), x1 = std::min(w, w - dx);
                    for (int y = std::max(0, -dy); y < std::min(h, h - dy); y++) {
                        const float* a = &in[((size_t)i * h + y + dy) * w + dx + x0];
                        float* q = dst + (size_t)y * w + x0;
                        for (int x = 0; x < x1 - x0; x++) q[x] += k * a[x];
                    }
                }
        for (size_t n = 0; n < (size_t)h * w; n++) dst[n] = std::max(0.0f, dst[n]);
    }
}

// Free-shape fit of the name: find the line of writing that the box points at, follow its tilt and put four corners
// tightly around it, leaving out the lines above and below. L is the page in grey, W x H. Keeps s when unsure.
bool FitName(const std::vector<uint8_t>& L, int W, int H, Sel& s) {
    const double bx0 = s.x0 * W, bx1 = s.x1 * W, by0 = s.y0 * H, by1 = s.y1 * H, bw = bx1 - bx0, bh = by1 - by0;
    const int rx0 = std::max(0, (int)(bx0 - .35 * bw)), rx1 = std::min(W, (int)(bx1 + .35 * bw));
    const int ry0 = std::max(0, (int)(by0 - .8 * bh)), ry1 = std::min(H, (int)(by1 + .8 * bh));
    const int w = rx1 - rx0, h = ry1 - ry0;
    if (w < 20 || h < 8) return false;
    int cnt[256] = {0}, acc = 0, bg = 255;
    for (int y = ry0; y < ry1; y++) for (int x = rx0; x < rx1; x++) cnt[L[(size_t)y * W + x]]++;
    for (int v = 0; v < 256; v++) { acc += cnt[v]; if (acc >= .9 * w * h) { bg = v; break; } }
    std::vector<uint8_t> ink((size_t)w * h);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) ink[(size_t)y * w + x] = L[(size_t)(y + ry0) * W + x + rx0] < bg - 45;
    const double longest = std::max(1.1 * bw, .2 * W);
    for (int y = 0; y < h; y++)  // ruled lines: unbroken runs longer than any word
        for (int x = 0; x < w;) {
            int e = x;
            while (e < w && ink[(size_t)y * w + e]) e++;
            if (e - x > longest) std::fill(ink.begin() + (size_t)y * w + x, ink.begin() + (size_t)y * w + e, (uint8_t)0);
            x = e + 1;
        }
    // connected strokes (8 neighbours); specks and flat pieces of broken rules dropped
    std::vector<std::vector<int>> comps;
    std::vector<int> todo;
    for (int n = 0; n < w * h; n++) {
        if (ink[n] != 1) continue;
        std::vector<int> c;
        int ax = w, zx = 0, ay = h, zy = 0;
        ink[n] = 2; todo.push_back(n);
        while (!todo.empty()) {
            int q = todo.back(); todo.pop_back(); c.push_back(q);
            int qx = q % w, qy = q / w;
            ax = std::min(ax, qx); zx = std::max(zx, qx); ay = std::min(ay, qy); zy = std::max(zy, qy);
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                int x = qx + dx, y = qy + dy;
                if (x >= 0 && x < w && y >= 0 && y < h && ink[(size_t)y * w + x] == 1) { ink[(size_t)y * w + x] = 2; todo.push_back(y * w + x); }
            }
        }
        const bool rule = zy - ay < 4 && zx - ax > 8 * (zy - ay + 1);
        const bool side = (zy - ay > 1.2 * bh && zy - ay > 6 * (zx - ax + 1)) || ((ax == 0 || zx == w - 1) && zy - ay > bh);  // page edge or table side
        if (c.size() >= 8 && !rule && !side) comps.push_back(std::move(c));
    }
    if (comps.empty()) return false;
    // tilt: the angle whose row profile is sharpest, judged on the ink in and near the box only
    const double mid = (bx0 + bx1) / 2 - rx0, left = bx0 - rx0, right = bx1 - rx0, top = by0 - ry0, bottom = by1 - ry0;
    const int off = w / 2 + 4, rows = h + 2 * off;
    std::vector<int> core;
    for (auto& c : comps) for (int q : c) { int x = q % w, y = q / w; if (x >= left && x < right && y >= top - .25 * bh && y < bottom + .25 * bh) core.push_back(q); }
    if (core.size() < 20) return false;
    double best = -1, t = 0;
    for (double deg = -20; deg <= 20; deg += .5) {
        double k = tan(deg * 3.14159265358979 / 180), score = 0;
        std::vector<int> p(rows, 0);
        for (int q : core) p[std::clamp((int)floor(q / w - (q % w - mid) * k + .5) + off, 0, rows - 1)]++;
        for (int v : p) score += (double)v * v;
        score *= 1 - std::fabs(deg) / 100;  // near-ties go to the flatter angle
        if (score > best) { best = score; t = k; }
    }
    auto row = [&](int q) { return q / w - (q % w - mid) * t + off; };
    std::vector<double> p(rows, 0);
    for (auto& c : comps) for (int q : c) if (q % w >= left && q % w < right) p[std::clamp((int)floor(row(q) + .5), 0, rows - 1)]++;
    std::vector<double> m(rows, 0);
    for (int y = 1; y < rows - 1; y++) m[y] = (p[y - 1] + p[y] + p[y + 1]) / 3;
    // each line of writing in the box (a dense row, then outwards until the paper is empty or another line begins);
    // the one with the most ink that also sits inside the box wins
    const int first = std::max(2, (int)top + off), end = std::min(rows - 2, (int)bottom + off);
    std::vector<char> seen(rows, 0);
    int l0 = 0, l1 = 0;
    double most = 0;
    for (;;) {
        int peak = -1;
        for (int y = first; y < end; y++) if (!seen[y] && (peak < 0 || m[y] > m[peak])) peak = y;
        if (peak < 0 || m[peak] < 2) break;
        auto edge = [&](int step) {
            int last = peak, low = peak, empty = 0;
            for (int y = peak + step; y >= 0 && y < rows; y += step) {
                if (m[y] < .08 * m[peak]) { if (++empty >= 3) break; continue; }
                empty = 0;
                if (m[y] < m[low] || low == peak) low = y;
                else if (m[low] < .3 * m[peak] && m[y] > std::max(1.7 * m[low], .3 * m[peak])) return low;
                last = y;
            }
            return last;
        };
        const int a = edge(-1), z = edge(1) + 1;
        double sum = 0;
        for (int y = a; y < z; y++) sum += p[y];
        const double inside = std::max(0.0, std::min<double>(z, bottom + off) - std::max<double>(a, top + off)) / (z - a);
        if (sum * inside * inside > most) { most = sum * inside * inside; l0 = a; l1 = z; }
        seen[peak] = 1;
        for (int y = std::max(0, a - 1); y < std::min(rows, z + 1); y++) seen[y] = 1;
    }
    const double lh = l1 - l0;
    if (lh < 6) return false;
    // strokes that mostly lie in that line (marks just above or below count), cut off where they leave it
    struct Run { double x0, x1, y0, y1; };
    std::vector<Run> runs, under;  // under: words that only start low in the line, such as a printed caption; ones ending high belong to the line above
    for (auto& c : comps) {
        Run whole = {1e9, -1e9, 1e9, -1e9};
        for (int q : c) { double x = q % w, y = row(q); whole.x0 = std::min(whole.x0, x); whole.x1 = std::max(whole.x1, x + 1); whole.y0 = std::min(whole.y0, y); whole.y1 = std::max(whole.y1, y + 1); }
        if (whole.y0 > l0 + .65 * lh && whole.x1 - whole.x0 > .8 * lh) { under.push_back(whole); continue; }
        if (whole.y1 < l0 + .35 * lh && whole.x1 - whole.x0 > 1.5 * lh) continue;
        int in = 0;
        for (int q : c) { double y = row(q); in += y >= l0 - .2 * lh && y <= l1 + .2 * lh; }
        if (in < .6 * c.size()) continue;
        Run r = {1e9, -1e9, 1e9, -1e9};
        for (int q : c) {
            double x = q % w, y = row(q);
            if (y < l0 - .35 * lh || y > l1 + .2 * lh) continue;
            r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x + 1); r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y + 1);
        }
        if (r.x1 > r.x0) runs.push_back(r);
    }
    // a touching stroke that is mostly outside still gives the part that is inside the line
    for (auto& c : comps) {
        int in = 0;
        for (int q : c) { double y = row(q); in += y >= l0 && y <= l1; }
        if (in < .2 * c.size() || in >= .6 * c.size() || in < 30) continue;
        Run r = {1e9, -1e9, 1e9, -1e9};
        for (int q : c) {
            double x = q % w, y = row(q);
            if (y < l0 || y > l1 || x < left - .1 * bw || x > right + .1 * bw) continue;
            r.x0 = std::min(r.x0, x); r.x1 = std::max(r.x1, x + 1); r.y0 = std::min(r.y0, y); r.y1 = std::max(r.y1, y + 1);
        }
        if (r.x1 > r.x0) runs.push_back(r);
    }
    std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) { return a.x0 < b.x0; });
    // a ":" left over from the form's "name :" row: small dots (and specks) at the very start, clear of the writing
    {
        size_t n = 0;
        double end = 0;
        while (n < runs.size() && runs[n].x1 - runs[n].x0 < .6 * lh && runs[n].y1 - runs[n].y0 < .5 * lh) end = std::max(end, runs[n++].x1);
        bool colon = false;  // two dots, one above the other: without this a first letter could be taken for dots
        for (size_t i = 0; i < n; i++) for (size_t j = 0; j < n; j++) {
            const Run &a = runs[i], &c = runs[j];
            colon |= a.x1 - a.x0 > .2 * lh && c.x1 - c.x0 > .2 * lh && a.y1 <= c.y0 && std::min(a.x1, c.x1) > std::max(a.x0, c.x0);
        }
        if (colon && n < runs.size() && runs[n].x0 - end >= .25 * lh && end - runs[0].x0 < 1.5 * lh) runs.erase(runs.begin(), runs.begin() + n);
    }
    std::vector<Run> words;
    for (auto& r : runs) {
        if (!words.empty() && r.x0 - words.back().x1 <= 1.1 * lh) {
            Run& g = words.back();
            g.x1 = std::max(g.x1, r.x1); g.y0 = std::min(g.y0, r.y0); g.y1 = std::max(g.y1, r.y1);
        } else words.push_back(r);
    }
    Run all = {1e9, -1e9, 1e9, -1e9};
    for (auto& r : words)
        if (std::min(r.x1, right) - std::max(r.x0, left) > std::min(.3 * (r.x1 - r.x0), .1 * bw)) {
            all.x0 = std::min(all.x0, r.x0); all.x1 = std::max(all.x1, r.x1); all.y0 = std::min(all.y0, r.y0); all.y1 = std::max(all.y1, r.y1);
        }
    if (all.x1 - all.x0 < .25 * bw) return false;
    const double u0 = all.x0 - .25 * lh, u1 = all.x1 + .25 * lh, v0 = all.y0 - .12 * lh - off;
    double low = all.y1 + .12 * lh;
    for (auto& r : under) if (std::min(r.x1, all.x1) > std::max(r.x0, all.x0)) low = std::min(low, std::max(r.y0 - 1, l0 + .75 * lh));  // stop above the caption
    const double v1 = low - off;
    const double us[4] = {u0, u1, u1, u0}, vs[4] = {v0, v0, v1, v1};
    for (int k = 0; k < 4; k++) {
        s.qx[k] = std::clamp((us[k] + rx0) / W, 0.0, 1.0);
        s.qy[k] = std::clamp((vs[k] + (us[k] - mid) * t + ry0) / H, 0.0, 1.0);
    }
    s.quad = true;
    QuadBounds(s);
    return true;
}

// The k best places for the name, best first, no two overlapping much (so each is a different place on the page).
// Rectangles in fractions of the page; score is the averaged probability of the first one.
bool FindNames(Bitmap& src, std::vector<Sel>& out, double& score, int k) {
    std::vector<float> p;
    int h, w;
    if (!NameGrid(src, p, h, w)) return false;
    const int HH = 248, WW = 160;  // the net's fixed input size: ink, x position, y position
    if (w != WW) return false;
    std::vector<float> in((size_t)3 * HH * WW, 0), a, b;
    for (int y = 0; y < HH; y++)
        for (int x = 0; x < WW; x++) {
            size_t n = (size_t)y * WW + x;
            if (y < h) in[n] = p[(size_t)y * w + x];
            in[(size_t)HH * WW + n] = (float)((double)x / w);
            in[(size_t)2 * HH * WW + n] = (float)((double)y / h);
        }
    std::vector<int> order;  // cells that may hold the name: below the top fifth of the page
    for (int y = (int)(h * .2); y < std::min(h, HH); y++)
        for (int x = 0; x < WW; x++) order.push_back(y * WW + x);
    // Three models, trained the same way from different starts; their probability maps and widths are averaged.
    std::vector<float> heat((size_t)HH * WW, 0), width((size_t)HH * WW, 0);
    for (int m = 0; m < 3; m++) {
        NameConv(in, b, 3, 12, 1, HH, WW, kConv0W[m], kConv0B[m]);
        NameConv(b, a, 12, 16, 2, HH, WW, kConv1W[m], kConv1B[m]);
        NameConv(a, b, 16, 24, 4, HH, WW, kConv2W[m], kConv2B[m]);
        NameConv(b, a, 24, 24, 8, HH, WW, kConv3W[m], kConv3B[m]);
        NameConv(a, b, 24, 24, 16, HH, WW, kConv4W[m], kConv4B[m]);
        std::vector<float> z((size_t)HH * WW, kHeadB[m][0]), wd((size_t)HH * WW, kHeadB[m][1]);
        for (int c = 0; c < 24; c++)
            for (size_t n = 0; n < (size_t)HH * WW; n++) {
                z[n] += kHeadW[m][c] * b[(size_t)c * HH * WW + n];
                wd[n] += kHeadW[m][24 + c] * b[(size_t)c * HH * WW + n];
            }
        float top = -1e30f;
        for (int n : order) top = std::max(top, z[n]);
        double total = 0;
        for (int n : order) total += std::exp((double)z[n] - top);
        for (int n : order) heat[n] += (float)(std::exp((double)z[n] - top) / total / 3);
        for (size_t n = 0; n < (size_t)HH * WW; n++) width[n] += wd[n] / 3;
    }
    std::sort(order.begin(), order.end(), [&](int i, int j) { return heat[i] > heat[j]; });
    const double asp = (double)src.GetWidth() / src.GetHeight();
    // The box is made a little larger than the net says, so the whole name fits.
    const double grow = 1.2;
    out.clear();
    for (int n : order) {
        int cy = n / WW, cx = n % WW;
        double sum = 0;
        int cnt = 0;
        for (int y = std::max(0, cy - 1); y <= std::min(HH - 1, cy + 1); y++)
            for (int x = std::max(0, cx - 1); x <= std::min(WW - 1, cx + 1); x++) { sum += width[(size_t)y * WW + x]; cnt++; }
        double ww = std::clamp(sum / cnt, 0.2, 0.34), bh = ww / 5 * asp;
        double mx = (cx + .5) / w, my = (cy + .5) / h, hw = ww * grow / 2, hh = bh * grow / 2;
        Sel s = {std::max(0.0, mx - hw), std::max(0.0, my - hh), std::min(1.0, mx + hw), std::min(1.0, my + hh), true};
        bool apart = true;  // overlap below 10% of the union with every place already taken
        for (const Sel& o : out) {
            double iw = std::max(0.0, std::min(s.x1, o.x1) - std::max(s.x0, o.x0)), ih = std::max(0.0, std::min(s.y1, o.y1) - std::max(s.y0, o.y0));
            double inter = iw * ih;
            if (inter / ((s.x1 - s.x0) * (s.y1 - s.y0) + (o.x1 - o.x0) * (o.y1 - o.y0) - inter) >= 0.1) { apart = false; break; }
        }
        if (!apart) continue;
        if (out.empty()) score = heat[n];
        out.push_back(s);
        if ((int)out.size() == k) break;
    }
    // then each place is fitted to its writing on a sharper grey copy of the page
    const int gw = 1280, gh = std::max(8, (int)(src.GetHeight() * (double)gw / src.GetWidth()));
    std::vector<uint8_t> grey;
    if (GreyPage(src, gw, gh, grey))
        for (Sel& s : out) FitName(grey, gw, gh, s);
    return !out.empty();
}

bool FindName(Bitmap& src, Sel& s, double& score) {
    std::vector<Sel> v;
    if (!FindNames(src, v, score, 1)) return false;
    s = v[0];
    return true;
}

// ---------------------------------------------------------------- background jobs (no UI here)
std::atomic<bool> g_cancel{false};
std::atomic<int> g_doneN{0}, g_totalN{0}, g_phase{0};

template <class F> void ParallelFor(int n, F f) {
    std::atomic<int> next{0};
    int nt = std::max(1, std::min(4, (int)std::thread::hardware_concurrency()));
    std::vector<std::thread> t;
    for (int k = 0; k < nt; k++)
        t.emplace_back([&] {
            for (;;) {
                int i = next++;
                if (i >= n || g_cancel) break;
                f(i);
            }
        });
    for (auto& x : t) x.join();
}

struct Job {
    std::vector<fs::path> paths;
    std::vector<char> todo;
    std::vector<Sel> sel;    // detect: result; save: input
    std::vector<char> src;   // detect: result source
    std::vector<char> done;  // detect: processed; save: saved ok
    // the same four for the name box; ntodo is empty (= none) when names are off
    std::vector<char> ntodo, nsrc, ndone;
    std::vector<Sel> nsel;
    fs::path dst, ndst;      // where photos / names are written
    bool N(size_t i) const { return i < ntodo.size() && ntodo[i]; }
};

// Pass 1 finds strict boxes; the typical photo size is the median of those. Pass 2 looks for a face and fits
// the photo's borders around it; without a usable face it keeps a normal-sized strict box, else slides a
// window of the typical size over the page.
void RunDetect(Job& j) {
    int n = (int)j.paths.size();
    j.sel.assign(n, Sel()); j.src.assign(n, S_NONE); j.done.assign(n, 0);
    std::vector<int> idx;
    for (int i = 0; i < n; i++) if (j.todo[i]) idx.push_back(i);
    std::vector<char> found(n, 0);
    std::vector<Sel> s1(n);
    g_phase = 1; g_doneN = 0; g_totalN = (int)idx.size();
    ParallelFor((int)idx.size(), [&](int k) {
        int i = idx[k];
        Bitmap b(j.paths[i].c_str());
        Analysis a;
        if (b.GetLastStatus() == Ok && Analyze(b, a)) found[i] = FindStrict(a, s1[i]);
        g_doneN++;
    });
    if (g_cancel) return;
    std::vector<double> ws, hs;
    for (int i : idx) if (found[i]) { ws.push_back(s1[i].x1 - s1[i].x0); hs.push_back(s1[i].y1 - s1[i].y0); }
    bool prior = ws.size() >= 5;
    double pw = 0, ph = 0;
    if (prior) {
        std::nth_element(ws.begin(), ws.begin() + ws.size() / 2, ws.end());
        std::nth_element(hs.begin(), hs.begin() + hs.size() / 2, hs.end());
        pw = ws[ws.size() / 2]; ph = hs[hs.size() / 2];
    }
    g_phase = 2; g_doneN = 0; g_totalN = (int)idx.size();
    ParallelFor((int)idx.size(), [&](int k) {
        int i = idx[k];
        bool good = found[i];
        if (good && prior) {
            double w = s1[i].x1 - s1[i].x0, h = s1[i].y1 - s1[i].y0;
            good = fabs(w - pw) <= kSizeTol * pw && fabs(h - ph) <= kSizeTol * ph;
        }
        Bitmap b(j.paths[i].c_str());
        Sel fit, s;
        double best = -1e18;
        bool fitted = false, strong = false;
        if (b.GetLastStatus() == Ok) {
            auto faces = FindFaces(b);
            // some forms carry two copies of the photo: the one whose borders fit best wins
            for (size_t f = 0; f < faces.size() && f < 3; f++) {
                double sc; bool st;
                if (FitPhoto(b, faces[f], prior ? pw : 0, s, sc, st) && sc > best) { best = sc; fit = s; strong = st; fitted = true; }
            }
        }
        Analysis a;
        if (fitted && (strong || !good)) { j.sel[i] = fit; j.src[i] = strong ? S_AUTO : S_GUESS; }
        else if (good) { j.sel[i] = s1[i]; j.src[i] = S_AUTO; }
        else if (prior && b.GetLastStatus() == Ok && Analyze(b, a) && FindNear(a, pw, ph, s)) { j.sel[i] = s; j.src[i] = S_GUESS; }
        else if (found[i]) { j.sel[i] = s1[i]; j.src[i] = S_GUESS; }  // odd-sized strict box: show it, but ask for a check
        j.done[i] = 1;
        g_doneN++;
    });
}

// Names: always a guess (the nets are right on about 7 in 10 pages), so every one waits for a look.
void RunDetectNames(Job& j) {
    int n = (int)j.paths.size();
    j.nsel.assign(n, Sel()); j.nsrc.assign(n, S_NONE); j.ndone.assign(n, 0);
    std::vector<int> idx;
    for (int i = 0; i < n; i++) if (j.N(i)) idx.push_back(i);
    g_phase = 4; g_doneN = 0; g_totalN = (int)idx.size();
    ParallelFor((int)idx.size(), [&](int k) {
        int i = idx[k];
        Bitmap b(j.paths[i].c_str());
        Sel s; double z;
        if (b.GetLastStatus() == Ok && FindName(b, s, z)) { j.nsel[i] = s; j.nsrc[i] = S_GUESS; }
        j.ndone[i] = 1;
        g_doneN++;
    });
}

void RunSave(Job& j) {
    std::vector<int> idx;
    for (int i = 0; i < (int)j.paths.size(); i++) if (j.todo[i]) idx.push_back(i);
    j.done.assign(j.paths.size(), 0);
    std::vector<int> nidx;
    for (int i = 0; i < (int)j.paths.size(); i++) if (j.N(i)) nidx.push_back(i);
    j.ndone.assign(j.paths.size(), 0);
    g_phase = 3; g_doneN = 0; g_totalN = (int)(idx.size() + nidx.size());
    ParallelFor((int)(idx.size() + nidx.size()), [&](int k) {
        if (k < (int)idx.size()) j.done[idx[k]] = SaveCrop(j.paths[idx[k]], j.sel[idx[k]], j.dst);
        else { int i = nidx[k - idx.size()]; j.ndone[i] = SaveCrop(j.paths[i], j.nsel[i], j.ndst, true); }
        g_doneN++;
    });
}

// ---------------------------------------------------------------- export selection and remembered state
// Which images "Done & Export" writes: all = every image that has a box; otherwise only new or changed
// ones, and unconfirmed guesses only when withGuess.
std::vector<char> ExportSet(const std::vector<Item>& items, bool withGuess, bool all, bool name = false) {
    std::vector<char> r;
    for (auto& i : items) {
        auto b = BoxOf(i, name);
        bool ok = b.sel.has && (all || b.src == S_AUTO || b.src == S_USER || (withGuess && b.src == S_GUESS));
        if (ok && !all && b.saved) ok = false;  // already exported and unchanged: leave that file alone
        r.push_back(ok);
    }
    return r;
}

// Writes text so a crash or a full disk never leaves a half-written file: temp file first, then replace.
bool WriteTextAtomic(const fs::path& target, const std::wstring& text) {
    fs::path tmp = target;
    tmp += L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"w, ccs=UTF-8");
    if (!f) return false;
    bool ok = fputws(text.c_str(), f) >= 0;
    ok = fclose(f) == 0 && ok;
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::wstring ReadText(const fs::path& p) {
    std::wstring t;
    FILE* f = _wfopen(p.c_str(), L"r, ccs=UTF-8");
    if (!f) return t;
    wchar_t buf[2048];
    while (fgetws(buf, 2048, f)) t += buf;
    fclose(f);
    return t;
}

// The remembered state is one text line per image: name|source|saved|x0|y0|x1|y1, followed for a free shape by
// |1|x|y|x|y|x|y|x|y (its four corners). The name box, when there is one, follows as |N and the same fields again
// (older files simply end before it). A bar separates the fields because file names cannot contain one. Line 1 is the source folder,
// line 2 is "dst=" plus the folder the images were exported to.
std::wstring SerializeState(const fs::path& src, const fs::path& dst, const std::vector<Item>& items) {
    const wchar_t NL = 10;  // line break written as a number so no escape sequence is needed
    std::wstring t = src.wstring() + NL + L"dst=" + dst.wstring() + NL;
    wchar_t buf[256];
    auto box = [&](int srcKind, bool saved, const Sel& s) {
        swprintf_s(buf, L"|%d|%d|%.6f|%.6f|%.6f|%.6f", srcKind, (int)saved, s.x0, s.y0, s.x1, s.y1);
        t += buf;
        if (s.quad) {
            swprintf_s(buf, L"|1|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f|%.6f", s.qx[0], s.qy[0], s.qx[1], s.qy[1], s.qx[2], s.qy[2], s.qx[3], s.qy[3]);
            t += buf;
        }
    };
    for (auto& i : items)
        if (i.src != S_NONE || i.sel.has || i.saved || i.nsrc != S_NONE || i.nsel.has || i.nsaved) {
            t += i.path.filename().wstring();
            box(i.src, i.saved, i.sel);
            if (i.nsrc != S_NONE || i.nsel.has || i.nsaved) { t += L"|N"; box(i.nsrc, i.nsaved, i.nsel); }
            t += NL;
        }
    return t;
}

// Puts saved boxes back on the items; returns how many images got a box. An image counts as exported only
// if it went to the current destination and exists(file name) says the exported file is still there.
// One box starting at field p (source, saved, x0, y0, x1, y1, optionally |1| and eight corners). Returns the next field.
inline int ParseBox(const std::wstring* fld, int k, int p, char& src, bool& saved, Sel& sel) {
    if (k < p + 6) return p + 6;
    src = (char)std::clamp(_wtoi(fld[p].c_str()), 0, 3);
    saved = _wtoi(fld[p + 1].c_str()) != 0;
    sel = {_wtof(fld[p + 2].c_str()), _wtof(fld[p + 3].c_str()), _wtof(fld[p + 4].c_str()), _wtof(fld[p + 5].c_str()), false};
    sel.has = sel.x1 > sel.x0 && sel.y1 > sel.y0;
    p += 6;
    if (sel.has && k >= p + 9 && fld[p] == L"1") {  // a free shape
        sel.quad = true;
        for (int c = 0; c < 4; c++) { sel.qx[c] = _wtof(fld[p + 1 + 2 * c].c_str()); sel.qy[c] = _wtof(fld[p + 2 + 2 * c].c_str()); }
        p += 9;
    }
    return p;
}

// exists(file name, isName) says whether the exported photo / name file is still there.
template <class F> int ParseState(const std::wstring& text, const fs::path& dstNow, std::vector<Item>& items, F exists) {
    std::unordered_map<std::wstring, size_t> byName;
    for (size_t i = 0; i < items.size(); i++) byName[Lower(items[i].path.filename().wstring())] = i;
    std::wstring savedDst;
    int n = 0, lineNo = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find(wchar_t(10), pos);
        std::wstring t = text.substr(pos, e == std::wstring::npos ? std::wstring::npos : e - pos);
        pos = e == std::wstring::npos ? text.size() : e + 1;
        while (!t.empty() && t.back() == 13) t.pop_back();
        if (lineNo++ == 0) continue;  // line 1: the source folder
        if (lineNo == 2 && t.rfind(L"dst=", 0) == 0) { savedDst = t.substr(4); continue; }
        std::wstring fld[32];
        size_t p = 0;
        int k = 0;
        for (; k < 32; k++) {
            size_t b = t.find(L'|', p);
            fld[k] = t.substr(p, b == std::wstring::npos ? std::wstring::npos : b - p);
            if (b == std::wstring::npos) { k++; break; }
            p = b + 1;
        }
        if (k < 7) continue;
        auto it = byName.find(Lower(fld[0]));
        if (it == byName.end()) continue;
        Item& m = items[it->second];
        int q = ParseBox(fld, k, 1, m.src, m.saved, m.sel);
        if (q < k && fld[q] == L"N") ParseBox(fld, k, q + 1, m.nsrc, m.nsaved, m.nsel);
        n += m.sel.has;
    }
    bool sameDst = !dstNow.empty() && Lower(savedDst) == Lower(dstNow.wstring());
    for (auto& m : items) { m.saved = m.saved && sameDst && exists(m.path.filename(), false); m.nsaved = m.nsaved && sameDst && exists(m.path.filename(), true); }
    return n;
}

