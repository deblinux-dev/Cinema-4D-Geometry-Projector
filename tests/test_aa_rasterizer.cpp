// ============================================================================
// test_aa_rasterizer.cpp -- unit tests for the analytic AA rasterizer core.
//
// The suite validates the rasterizer against three independent references:
//   1. Closed-form exact coverage (rectangle / triangle-pixel intersection).
//   2. stb_truetype v2 rasterizer (the battle-tested public-domain
//      accumulator from https://github.com/nothings/stb), vendored in
//      vendor/stb_truetype.h and driven through its internal entry point
//      with the same polygons.
//   3. Invariants: mass conservation (total coverage == polygon area),
//      seam-free adjacent-triangle filling, hole semantics after
//      NormalizeEvenOddToNonzero, thin-line continuity ("no picket fence"),
//      border clipping, determinism.
//
// Build:  g++ -O2 -std=c++17 -Wall -Wextra test_aa_rasterizer.cpp -o test_aa
// Run:    ./test_aa   (exit code 0 = all tests passed)
// ============================================================================

#define STB_TRUETYPE_IMPLEMENTATION
#include "vendor/stb_truetype.h"

#include "aa_rasterizer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

// ---------------------------------------------------------------------------
// Tiny test framework
// ---------------------------------------------------------------------------

static int g_checksFailed = 0;
static int g_checksTotal  = 0;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        ++g_checksTotal;                                                        \
        if (!(cond)) {                                                          \
            ++g_checksFailed;                                                   \
            std::printf("  FAIL %s:%d  ", __FILE__, __LINE__);                  \
            std::printf(__VA_ARGS__);                                           \
            std::printf("\n");                                                  \
        }                                                                       \
    } while (0)

static void TestHeader(const char* name)
{
    std::printf("[ %s ]\n", name);
}

static int Summarize()
{
    std::printf("\n%d checks, %d failed\n", g_checksTotal, g_checksFailed);
    return g_checksFailed == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Reference implementations
// ---------------------------------------------------------------------------

struct Bitmap
{
    int w = 0, h = 0;
    std::vector<uint8_t> cov; // 0..255 per pixel
    uint8_t At(int x, int y) const { return cov[(size_t)y * w + x]; }
};

struct EmitSink
{
    Bitmap bm;
    static void Emit(void* ctx, int x, int y, int coverage)
    {
        EmitSink* s = (EmitSink*)ctx;
        s->bm.cov[(size_t)y * s->bm.w + x] = (uint8_t)coverage;
    }
};

enum Norm
{
    AS_IS = 0,          // use contour orientations exactly as given
    FORCE_POSITIVE = 1, // union semantics: every contour positive winding
    EVEN_ODD = 2        // nested contours become holes
};

static Bitmap RasterizeMine(const std::vector<std::vector<aa::Vec2>>& contours,
                            int w, int h, Norm mode = AS_IS)
{
    aa::Rasterizer r;
    r.Reset(w, h);
    std::vector<std::vector<aa::Vec2>> cs = contours;
    if (mode == EVEN_ODD)
        aa::NormalizeEvenOddToNonzero(cs);
    bool force = (mode == FORCE_POSITIVE);
    for (const auto& c : cs)
        r.AddContour(c, force);
    EmitSink sink;
    sink.bm.w = w; sink.bm.h = h;
    sink.bm.cov.assign((size_t)w * h, 0);
    r.Rasterize(&EmitSink::Emit, &sink);
    return sink.bm;
}

static Bitmap RasterizeStb(const std::vector<std::vector<aa::Vec2>>& contours,
                           int w, int h)
{
    std::vector<stbtt__point> pts;
    std::vector<int> wcount;
    for (const auto& c : contours)
    {
        for (const auto& p : c)
            pts.push_back({ (float)p.x, (float)p.y });
        wcount.push_back((int)c.size());
    }
    Bitmap bm;
    bm.w = w; bm.h = h;
    bm.cov.assign((size_t)w * h, 0);
    stbtt__bitmap sb;
    sb.w = w; sb.h = h; sb.stride = w;
    sb.pixels = bm.cov.data();
    stbtt__rasterize(&sb, pts.data(), wcount.data(), (int)wcount.size(),
                     1.0f, 1.0f, 0.0f, 0.0f, 0, 0, 0, nullptr);
    return bm;
}

// Exact area of a CONVEX polygon clipped to a pixel rectangle
// (Sutherland-Hodgman against the pixel box + shoelace).
static double ClipAreaConvex(const std::vector<aa::Vec2>& poly,
                             double px0, double py0, double px1, double py1)
{
    std::vector<aa::Vec2> out = poly;
    const double eps = 1e-12;
    for (int edge = 0; edge < 4 && !out.empty(); edge++)
    {
        auto inside = [&](const aa::Vec2& p) {
            switch (edge) {
                case 0: return p.x >= px0 - eps;
                case 1: return p.x <= px1 + eps;
                case 2: return p.y >= py0 - eps;
                default: return p.y <= py1 + eps;
            }
        };
        auto inter = [&](const aa::Vec2& a, const aa::Vec2& b) {
            aa::Vec2 r;
            if (edge <= 1) {
                double xb = (edge == 0) ? px0 : px1;
                double t = (xb - a.x) / ((b.x - a.x) != 0.0 ? (b.x - a.x) : eps);
                r = { xb, a.y + t * (b.y - a.y) };
            } else {
                double yb = (edge == 2) ? py0 : py1;
                double t = (yb - a.y) / ((b.y - a.y) != 0.0 ? (b.y - a.y) : eps);
                r = { a.x + t * (b.x - a.x), yb };
            }
            return r;
        };
        std::vector<aa::Vec2> res;
        for (size_t i = 0; i < out.size(); i++)
        {
            const aa::Vec2& cur = out[i];
            const aa::Vec2& prv = out[(i + out.size() - 1) % out.size()];
            bool curIn = inside(cur), prvIn = inside(prv);
            if (curIn) {
                if (!prvIn) res.push_back(inter(prv, cur));
                res.push_back(cur);
            } else if (prvIn) {
                res.push_back(inter(prv, cur));
            }
        }
        out = std::move(res);
    }
    double area = 0.0;
    for (size_t i = 0; i < out.size(); i++)
    {
        const aa::Vec2& p = out[i];
        const aa::Vec2& q = out[(i + 1) % out.size()];
        area += p.x * q.y - q.x * p.y;
    }
    return std::fabs(area) * 0.5;
}

static double PolygonArea(const std::vector<aa::Vec2>& pts)
{
    double a = 0.0;
    for (size_t i = 0; i < pts.size(); i++)
    {
        const aa::Vec2& p = pts[i];
        const aa::Vec2& q = pts[(i + 1) % pts.size()];
        a += p.x * q.y - q.x * p.y;
    }
    return std::fabs(a) * 0.5;
}

static double CoverageMass(const Bitmap& bm)
{
    double s = 0.0;
    for (uint8_t c : bm.cov) s += (double)c;
    return s / 255.0;
}

static void Compare(Bitmap& a, Bitmap& b, int maxDiff, double meanDiff,
                    const char* what)
{
    CHECK(a.w == b.w && a.h == b.h, "size mismatch");
    double sum = 0.0;
    int worst = 0;
    int worstX = 0, worstY = 0;
    for (int y = 0; y < a.h; y++)
        for (int x = 0; x < a.w; x++)
        {
            int d = std::abs((int)a.At(x, y) - (int)b.At(x, y));
            sum += d;
            if (d > worst) { worst = d; worstX = x; worstY = y; }
        }
    double mean = sum / (double)(a.w * a.h);
    CHECK(worst <= maxDiff, "%s: max diff %d at (%d,%d) > %d",
          what, worst, worstX, worstY, maxDiff);
    CHECK(mean <= meanDiff, "%s: mean diff %.4f > %.4f", what, mean, meanDiff);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void TestRectangleExactCoverage()
{
    TestHeader("Rectangle exact coverage (closed-form reference)");
    std::mt19937 rng(12345);
    std::uniform_real_distribution<double> ur(0.0, 1.0);

    const int W = 48, H = 48;
    double worst = 0.0;
    for (int trial = 0; trial < 300; trial++)
    {
        double x0 = 2.0 + ur(rng) * 30.0;
        double y0 = 2.0 + ur(rng) * 30.0;
        double x1 = x0 + 3.0 + ur(rng) * 12.0;
        double y1 = y0 + 3.0 + ur(rng) * 12.0;
        if (x1 > W - 2.0 || y1 > H - 2.0) continue;

        std::vector<aa::Vec2> rect = { {x0,y0}, {x1,y0}, {x1,y1}, {x0,y1} };
        Bitmap bm = RasterizeMine({ rect }, W, H, FORCE_POSITIVE);

        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                double exact = ClipAreaConvex(rect, x, y, x + 1.0, y + 1.0);
                int ref = (int)(exact * 255.0 + 0.5);
                int d = std::abs((int)bm.At(x, y) - ref);
                if (d > worst) worst = d;
            }
    }
    CHECK(worst <= 1.0, "rectangle coverage max rounding error %.0f > 1", worst);
}

static void TestTriangleExactCoverage()
{
    TestHeader("Triangle exact coverage (pixel-clip reference)");
    std::mt19937 rng(777);
    std::uniform_real_distribution<double> ur(0.0, 1.0);

    const int W = 64, H = 64;
    double sum = 0.0;
    int n = 0;
    int worstInt = 0;
    for (int trial = 0; trial < 120; trial++)
    {
        std::vector<aa::Vec2> tri(3);
        for (auto& p : tri)
        {
            p.x = 4.0 + ur(rng) * (W - 8);
            p.y = 4.0 + ur(rng) * (H - 8);
        }
        if (PolygonArea(tri) < 12.0) continue;

        Bitmap bm = RasterizeMine({ tri }, W, H, FORCE_POSITIVE);
        double worstLocal = 0.0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                double exact = ClipAreaConvex(tri, x, y, x + 1.0, y + 1.0);
                int ref = (int)(exact * 255.0 + 0.5);
                int d = std::abs((int)bm.At(x, y) - ref);
                sum += d; n++;
                if (d > worstLocal) worstLocal = d;
            }
        if (worstLocal > worstInt) worstInt = (int)worstLocal;
    }
    CHECK(worstInt <= 3, "triangle coverage max diff %d > 3", worstInt);
    CHECK(sum / n <= 0.6, "triangle coverage mean diff %.4f > 0.6", sum / n);
}

static void TestCrossCheckStb()
{
    TestHeader("Cross-check vs stb_truetype v2 rasterizer");
    std::mt19937 rng(2024);
    std::uniform_real_distribution<double> ur(0.0, 1.0);

    const int W = 80, H = 80;

    // a) random star-shaped (simple) polygons, kept inside the bitmap
    double worstAll = 0.0, sumAll = 0.0;
    int nAll = 0;
    for (int trial = 0; trial < 60; trial++)
    {
        int nvert = 3 + (int)(ur(rng) * 9);
        double cx = 8.0 + ur(rng) * (W - 16);
        double cy = 8.0 + ur(rng) * (H - 16);
        double maxRad = std::min(std::min(cx, (double)W - cx),
                                 std::min(cy, (double)H - cy)) - 2.0;
        std::vector<double> ang(nvert), rad(nvert);
        for (int i = 0; i < nvert; i++)
        {
            ang[i] = 2.0 * 3.14159265358979323 * (double)i / nvert + ur(rng) * 0.3;
            rad[i] = 4.0 + ur(rng) * (maxRad - 4.0);
        }
        std::vector<aa::Vec2> poly;
        for (int i = 0; i < nvert; i++)
            poly.push_back({ cx + rad[i] * std::cos(ang[i]),
                             cy + rad[i] * std::sin(ang[i]) });

        Bitmap mine = RasterizeMine({ poly }, W, H);
        Bitmap stb  = RasterizeStb({ poly }, W, H);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                int d = std::abs((int)mine.At(x, y) - (int)stb.At(x, y));
                sumAll += d; nAll++;
                if (d > worstAll) worstAll = d;
            }
    }
    CHECK(worstAll <= 6, "stb crosscheck max diff %.0f > 6", worstAll);
    CHECK(sumAll / nAll <= 0.5, "stb crosscheck mean diff %.4f > 0.5", sumAll / nAll);

    // b) self-intersecting pentagram (nonzero winding matters)
    {
        std::vector<aa::Vec2> star;
        const double cx = 40, cy = 40, R = 30;
        for (int i = 0; i < 5; i++)
        {
            double a1 = -1.5707963 + i * (4.0 * 3.14159265358979323 / 5.0);
            double a2 = -1.5707963 + (i + 1) * (4.0 * 3.14159265358979323 / 5.0);
            (void)a2;
            star.push_back({ cx + R * std::cos(a1), cy + R * std::sin(a1) });
        }
        Bitmap mine = RasterizeMine({ star }, 80, 80);
        Bitmap stb  = RasterizeStb({ star }, 80, 80);
        Compare(mine, stb, 6, 0.5, "pentagram vs stb");
    }

    // c) nested contours with opposite orientations (hole, nonzero semantics)
    {
        std::vector<aa::Vec2> outer = { {10,10}, {70,10}, {70,70}, {10,70} };
        std::vector<aa::Vec2> inner = { {30,30}, {30,50}, {50,50}, {50,30} }; // reversed
        Bitmap mine = RasterizeMine({ outer, inner }, 80, 80);
        Bitmap stb  = RasterizeStb({ outer, inner }, 80, 80);
        Compare(mine, stb, 6, 0.5, "nested hole vs stb");
        CHECK(mine.At(40, 40) == 0, "hole center must be empty (got %d)",
              (int)mine.At(40, 40));
        CHECK(mine.At(15, 15) == 255, "ring must be solid (got %d)",
              (int)mine.At(15, 15));
    }
}

static void TestEvenOddNormalization()
{
    TestHeader("NormalizeEvenOddToNonzero (letter-hole semantics)");
    // Letter 'o': outer + inner contours, SAME orientation (as collected
    // splines may arrive), even-odd expected result.
    std::vector<aa::Vec2> outer = { {5,5}, {35,5}, {35,35}, {5,35} };
    std::vector<aa::Vec2> inner = { {12,12}, {28,12}, {28,28}, {12,28} };
    Bitmap bm = RasterizeMine({ outer, inner }, 40, 40, EVEN_ODD);
    CHECK(bm.At(20, 20) == 0,   "hole center must be empty (got %d)",  (int)bm.At(20, 20));
    CHECK(bm.At(8, 8)   == 255, "ring must be solid (got %d)",         (int)bm.At(8, 8));
    CHECK(bm.At(20, 6)  == 255, "top ring band solid (got %d)",        (int)bm.At(20, 6));
    CHECK(bm.At(20, 34) == 255, "bottom ring band solid (got %d)",     (int)bm.At(20, 34));

    // Even-odd must survive arbitrary orientation of both contours.
    std::vector<aa::Vec2> outer2 = { {5,5}, {5,35}, {35,35}, {35,5} };
    Bitmap bm2 = RasterizeMine({ outer2, inner }, 40, 40, EVEN_ODD);
    CHECK(bm2.At(20, 20) == 0, "hole empty regardless of orientation");
    CHECK(bm2.At(8, 8) == 255, "ring solid regardless of orientation");
}

static void TestAdjacentTrianglesSeamFree()
{
    TestHeader("Adjacent triangles share edge without seams");
    // Two triangles touching along x = 20 (full pixel column inside the
    // union interior). Rasterized in ONE nonzero pass they must cover the
    // shared column completely -- the classic mesh-fill seam test.
    std::vector<aa::Vec2> left  = { {4,8}, {20,4}, {20,32} };
    std::vector<aa::Vec2> right = { {4,8}, {36,12}, {36,28} }; // shares vertex, simplified
    // Use a cleaner pair: quad split into two triangles along diagonal.
    std::vector<aa::Vec2> quadA = { {8,8}, {32,8}, {32,28} };
    std::vector<aa::Vec2> quadB = { {8,8}, {32,28}, {8,28} };
    Bitmap bm = RasterizeMine({ quadA, quadB }, 40, 40, FORCE_POSITIVE);
    // Interior of the quad, including the diagonal: all 255.
    for (int y = 12; y <= 24; y++)
        for (int x = 14; x <= 26; x++)
            CHECK(bm.At(x, y) == 255,
                  "interior pixel (%d,%d) = %d, expected 255 (holes/seams)",
                  x, y, (int)bm.At(x, y));
    // Background outside stays empty.
    CHECK(bm.At(2, 2) == 0, "outside pixel must stay empty");
    (void)left; (void)right;
}

static void TestOverlappingUnion()
{
    TestHeader("Overlapping same-color shapes form a union (no XOR holes)");
    std::vector<aa::Vec2> a = { {4,4}, {20,4}, {20,20}, {4,20} };
    std::vector<aa::Vec2> b = { {12,12}, {28,12}, {28,28}, {12,28} };
    Bitmap bm = RasterizeMine({ a, b }, 36, 36, FORCE_POSITIVE);
    CHECK(bm.At(16, 16) == 255, "overlap region must be solid (got %d)",
          (int)bm.At(16, 16));
    CHECK(bm.At(8, 8) == 255, "shape A solid");
    CHECK(bm.At(24, 24) == 255, "shape B solid");
}

static void TestMassConservation()
{
    TestHeader("Mass conservation: total coverage == polygon area");
    std::mt19937 rng(99);
    std::uniform_real_distribution<double> ur(0.0, 1.0);
    const int W = 96, H = 96;
    for (int trial = 0; trial < 40; trial++)
    {
        // random star-shaped polygon fully inside the bitmap
        int nvert = 3 + (int)(ur(rng) * 8);
        double cx = 12.0 + ur(rng) * (W - 24);
        double cy = 12.0 + ur(rng) * (H - 24);
        std::vector<aa::Vec2> poly;
        double maxRad = std::min(std::min(cx, W - cx), std::min(cy, H - cy)) - 2.0;
        for (int i = 0; i < nvert; i++)
        {
            double a = 2.0 * 3.14159265358979323 * i / nvert + ur(rng) * 0.4;
            double r = 4.0 + ur(rng) * (maxRad - 4.0);
            poly.push_back({ cx + r * std::cos(a), cy + r * std::sin(a) });
        }
        if (PolygonArea(poly) < 16.0) continue;

        Bitmap bm = RasterizeMine({ poly }, W, H, FORCE_POSITIVE);
        double mass = CoverageMass(bm);
        double area = PolygonArea(poly);
        CHECK(std::fabs(mass - area) <= 0.02 * area,
              "trial %d: mass %.2f vs area %.2f (>2%% off)", trial, mass, area);
    }
}

static void TestThinLineContinuity()
{
    TestHeader("Thin 1px line continuity (no picket-fence gaps)");
    const int W = 96, H = 96;
    // 45-degree line, width 1.0, drawn as a quad (as the rasterizer does).
    double x0 = 8.2,  y0 = 10.7;
    double x1 = 86.5, y1 = 84.3;
    double dx = x1 - x0, dy = y1 - y0;
    double len = std::sqrt(dx * dx + dy * dy);
    double nx = -dy / len, ny = dx / len; // unit normal
    double half = 0.5;
    std::vector<aa::Vec2> quad = {
        {x0 + nx * half, y0 + ny * half},
        {x1 + nx * half, y1 + ny * half},
        {x1 - nx * half, y1 - ny * half},
        {x0 - nx * half, y0 - ny * half},
    };
    Bitmap bm = RasterizeMine({ quad }, W, H, FORCE_POSITIVE);

    // Mass conservation for the strip.
    double mass = CoverageMass(bm);
    double area = len * 1.0;
    CHECK(std::fabs(mass - area) <= 0.02 * area,
          "strip mass %.2f vs expected %.2f", mass, area);

    // Walk the centerline; every sample pixel must have meaningful coverage.
    // For a 45-degree strip of width 1.0 the exact coverage of a pixel whose
    // center lies on the strip ranges in [0.25, 0.75]; a picket-fence alias
    // (Bresenham + box downsample) produces 0-coverage gaps instead.
    int steps = (int)(len * 4);
    for (int i = 0; i <= steps; i++)
    {
        double t = (double)i / steps;
        double px = x0 + dx * t;
        double py = y0 + dy * t;
        int ix = (int)px, iy = (int)py;
        if (ix < 1 || iy < 1 || ix >= W - 1 || iy >= H - 1) continue;
        CHECK(bm.At(ix, iy) >= 60,
              "picket-fence gap at t=%.3f pixel (%d,%d) cov=%d",
              t, ix, iy, (int)bm.At(ix, iy));
    }

    // Axis-aligned lines of width 1.0 centered exactly on a pixel boundary:
    // each of the two rows/columns must carry exactly half coverage and the
    // pair must sum to full opacity (a broken "dashed" line would not).
    std::vector<aa::Vec2> hline = { {6,47.5}, {90,47.5}, {90,48.5}, {6,48.5} };
    std::vector<aa::Vec2> vline = { {47.5,6}, {47.5,90}, {48.5,90}, {48.5,6} };
    Bitmap bh = RasterizeMine({ hline }, W, H, FORCE_POSITIVE);
    Bitmap bv = RasterizeMine({ vline }, W, H, FORCE_POSITIVE);
    for (int x = 8; x < 88; x++)
    {
        CHECK(bh.At(x, 47) + bh.At(x, 48) >= 250,
              "horizontal line broken at x=%d (%d+%d)",
              x, (int)bh.At(x, 47), (int)bh.At(x, 48));
        CHECK(bv.At(47, x) + bv.At(48, x) >= 250,
              "vertical line broken at y=%d (%d+%d)",
              x, (int)bv.At(47, x), (int)bv.At(48, x));
    }
}

static void TestCircleVsSupersample()
{
    TestHeader("Circle coverage vs 8x8 supersample ground truth");
    const int W = 64, H = 64;
    const double cx = 32.4, cy = 31.7, r = 20.3;

    // Rasterizer-side polygonization: 64 segments (same as plugin caps).
    std::vector<aa::Vec2> circ;
    const int N = 64;
    for (int i = 0; i < N; i++)
    {
        double a = 2.0 * 3.14159265358979323 * i / N;
        circ.push_back({ cx + r * std::cos(a), cy + r * std::sin(a) });
    }
    Bitmap bm = RasterizeMine({ circ }, W, H, FORCE_POSITIVE);

    // a) exactness vs the polygon itself: pixel-clip reference (convex).
    double worstPoly = 0.0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
        {
            double exact = ClipAreaConvex(circ, x, y, x + 1.0, y + 1.0);
            int ref = (int)(exact * 255.0 + 0.5);
            int d = std::abs((int)bm.At(x, y) - ref);
            if (d > worstPoly) worstPoly = d;
        }
    CHECK(worstPoly <= 2, "circle vs exact polygon clip: max diff %d > 2",
          (int)worstPoly);

    // b) sanity vs 64-sample ground truth of the TRUE circle.
    const int SS = 8;
    double worst = 0.0, sum = 0.0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
        {
            int hits = 0;
            for (int sy = 0; sy < SS; sy++)
                for (int sx = 0; sx < SS; sx++)
                {
                    double px = x + (sx + 0.5) / SS;
                    double py = y + (sy + 0.5) / SS;
                    double d = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy));
                    if (d <= r) hits++;
                }
            int ref = (int)((double)hits / (SS * SS) * 255.0 + 0.5);
            int d = std::abs((int)bm.At(x, y) - ref);
            sum += d;
            if (d > worst) worst = d;
        }
    double mean = sum / (double)(W * H);
    CHECK(worst <= 20.0, "circle vs supersample: max diff %d (chord + sampling)",
          (int)worst);
    CHECK(mean <= 1.2, "circle mean diff %.3f > 1.2", mean);
}

static void TestBorderClipping()
{
    TestHeader("Border clipping (shapes extending past the bitmap)");
    const int W = 40, H = 40;
    // Rectangle hanging off the left edge; right edge lands mid-pixel at 9.5.
    std::vector<aa::Vec2> quad = { {-12,5}, {9.5,5}, {9.5,21.3}, {-12,21.3} };
    Bitmap bm = RasterizeMine({ quad }, W, H, FORCE_POSITIVE);
    for (int y = 6; y <= 20; y++)
    {
        CHECK(bm.At(0, y) == 255, "clipped column 0 at y=%d = %d",
              y, (int)bm.At(0, y));
        for (int x = 1; x <= 8; x++)
            CHECK(bm.At(x, y) == 255, "column %d solid at y=%d", x, y);
        CHECK(std::abs((int)bm.At(9, y) - 128) <= 2,
              "column 9 (half-covered by edge at 9.5) at y=%d = %d",
              y, (int)bm.At(9, y));
    }
    CHECK(bm.At(10, 10) == 0, "right of quad must be empty");
    // Fully outside -> nothing drawn, no crash.
    std::vector<aa::Vec2> off = { {100,100}, {120,100}, {120,120}, {100,120} };
    Bitmap bm2 = RasterizeMine({ off }, W, H);
    for (uint8_t c : bm2.cov)
        CHECK(c == 0, "fully-offscreen shape drew pixels");
    // Fully above.
    std::vector<aa::Vec2> off2 = { {-50,-50}, {60,-50}, {60,-10}, {-50,-10} };
    Bitmap bm3 = RasterizeMine({ off2 }, W, H);
    for (uint8_t c : bm3.cov)
        CHECK(c == 0, "fully-offscreen (above) shape drew pixels");
}

static void TestDeterminism()
{
    TestHeader("Determinism");
    std::mt19937 rng(555);
    std::uniform_real_distribution<double> ur(0.0, 1.0);
    std::vector<aa::Vec2> poly;
    for (int i = 0; i < 9; i++)
        poly.push_back({ 4 + ur(rng) * 56, 4 + ur(rng) * 56 });
    Bitmap a = RasterizeMine({ poly }, 64, 64, FORCE_POSITIVE);
    Bitmap b = RasterizeMine({ poly }, 64, 64, FORCE_POSITIVE);
    CHECK(a.cov == b.cov, "two runs produced different coverage");
}

static void TestSubpixelSweep()
{
    TestHeader("Subpixel sweep: coverage is smooth, not steppy");
    // Move a 10x10 rect through subpixel offsets; per-pixel coverage of the
    // top-left corner region must change continuously (no 0/255 flip-flop).
    const int W = 32, H = 32;
    std::vector<int> col0;
    for (int k = 0; k <= 8; k++)
    {
        double off = k * 0.125;
        std::vector<aa::Vec2> rect = { {5 + off,5}, {15 + off,5}, {15 + off,15}, {5 + off,15} };
        Bitmap bm = RasterizeMine({ rect }, W, H, FORCE_POSITIVE);
        col0.push_back(bm.At(15, 10)); // rightmost column: partial -> full
    }
    // With exact coverage the last step reaches 255 and values are monotonic.
    CHECK(col0.back() == 255, "final position must fully cover column (got %d)",
          col0.back());
    for (size_t k = 1; k < col0.size(); k++)
        CHECK(col0[k] >= col0[k - 1],
              "coverage not monotonic at step %d: %d -> %d",
              (int)k, col0[k - 1], col0[k]);
}

int main()
{
    std::printf("=== aa_rasterizer test suite ===\n\n");

    TestRectangleExactCoverage();
    TestTriangleExactCoverage();
    TestCrossCheckStb();
    TestEvenOddNormalization();
    TestAdjacentTrianglesSeamFree();
    TestOverlappingUnion();
    TestMassConservation();
    TestThinLineContinuity();
    TestCircleVsSupersample();
    TestBorderClipping();
    TestDeterminism();
    TestSubpixelSweep();

    return Summarize();
}
