// Rasterizer implementation for Geometry Projector.
//
// This is a full rewrite of the previous integer scanline rasterizer.
// The old implementation quantized UV coordinates to integer pixels
// BEFORE rasterizing, computed span intersections with truncating integer
// math and smoothed the result with a 2x2 box downsample. That combination
// is what produced staircase edges, uneven holes (mispaired even-odd
// intersections), "picket fence" line width oscillation and checkerboard
// patterns on thin features.
//
// The new implementation keeps everything in floating point and renders
// with exact-area analytic coverage (aa::Rasterizer, the same accumulation
// technique as stb_truetype v2 / FreeType):
//   - fills: contours batched per (owner, color) under the nonzero rule,
//     so adjacent triangles and joined spline segments merge seamlessly;
//   - closed splines: even-odd semantics (letter holes) are reproduced
//     exactly by reorienting nested contours, then filled with the same
//     exact-area engine;
//   - thick lines: the stroke body is a quad built from the float segment,
//     end caps are analytic N-gons / squares -- constant visual width at
//     any angle, no per-step integer splats;
//   - clip masks: rasterized themselves into per-pixel coverage buffers
//     (union of mask polygons) and multiplied into the shape coverage,
//     replacing the old per-pixel binary point-in-mask test;
//   - UV-follow mode: the per-owner source is rendered into a
//     premultiplied RGBA temp buffer with the same analytic engine, then
//     sampled bilinearly through the UV->3D lookup table.

#include "rasterizer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>

// ==================== Emit callbacks ====================

namespace
{

const Int32 kCapSegments = 48; // polygon segments for round caps

struct FillEmitCtx
{
    Rasterizer*                self;
    const std::vector<uint8_t>* mask;
    Int32 r, g, b, alpha;
};

void FillEmitFn(void* vctx, int x, int y, int cov)
{
    FillEmitCtx* c = (FillEmitCtx*)vctx;
    c->self->BlendPixel(x, y, c->r, c->g, c->b, cov, c->alpha, c->mask);
}

struct TempEmitCtx
{
    std::vector<uint8_t>* temp;
    Int32 w, h, r, g, b, alpha;
};

void TempEmitFn(void* vctx, int x, int y, int cov)
{
    TempEmitCtx* c = (TempEmitCtx*)vctx;
    Rasterizer::BlendTempPixel(*c->temp, c->w, c->h, x, y,
                                c->r, c->g, c->b, cov, c->alpha);
}

struct MaskEmitCtx
{
    std::vector<uint8_t>* cov;
    Int32 w, h;
};

void MaskEmitFn(void* vctx, int x, int y, int cov)
{
    MaskEmitCtx* c = (MaskEmitCtx*)vctx;
    (*c->cov)[(size_t)y * c->w + x] = (uint8_t)cov;
}

} // anonymous namespace

// ==================== Entry point ====================

BaseBitmap* Rasterizer::Rasterize(const ProjectedGeometry& projected,
                                    const CollectedGeometry& collected,
                                    const ProjectionSettings& settings)
{
    (void)collected;

    // Analytic exact-area coverage renders directly at the output
    // resolution -- no supersampling buffer, no 2x2 box downsample.
    m_outW     = settings.previewResolution;
    m_outH     = settings.previewResolution;
    m_width    = m_outW;
    m_height   = m_outH;
    m_ssFactor = 1;
    m_settings = settings;

    m_bgR = ClampI((Int32)(settings.bgColor.x * 255.0), 0, 255);
    m_bgG = ClampI((Int32)(settings.bgColor.y * 255.0), 0, 255);
    m_bgB = ClampI((Int32)(settings.bgColor.z * 255.0), 0, 255);

    Int32 alpha = ClampI((Int32)(settings.opacity * 255.0), 0, 255);

    InitBuffers();
    m_maskCoverage.clear();

    if (projected.points2d.empty())
        return Flush();

    Int32 ptCount = (Int32)projected.points2d.size();

    // Helper: convert a Vector color to 0-255 RGB (same rounding as before)
    auto to255 = [](const Vector& c) -> std::tuple<Int32,Int32,Int32> {
        return std::make_tuple(
            ClampI((Int32)(c.x * 255.0), 0, 255),
            ClampI((Int32)(c.y * 255.0), 0, 255),
            ClampI((Int32)(c.z * 255.0), 0, 255)
        );
    };

    // An object can override the global Draw Fill setting via its
    // ProjectionSettingsTag (poly.fillOverride).
    auto shouldFill = [&](const CollectedPolygon& p) -> bool {
        if (p.fillOverride) return p.fill;
        return settings.drawFill;
    };

    aa::Rasterizer aaRast;

    // Rasterize one batch of contours (one owner + one color) in a single
    // exact-area pass. Batching is what makes adjacent triangles and joined
    // strokes seamless: shared edges cancel exactly in the winding sum.
    auto fillContours = [&](std::vector<std::vector<aa::Vec2>>& contours,
                             BaseObject* owner, Int32 r, Int32 g, Int32 b,
                             bool evenOdd)
    {
        if (contours.empty()) return;
        const std::vector<uint8_t>* mask = EnsureMaskCoverage(projected, owner);
        if (evenOdd)
            aa::NormalizeEvenOddToNonzero(contours);
        aaRast.Reset(m_width, m_height);
        for (auto& c : contours)
        {
            if (c.size() < 3) continue;
            // For fills/strokes (evenOdd == false) force positive winding so
            // overlapping contours form a union; for even-odd groups the
            // orientations were just normalized deliberately (holes kept).
            aaRast.AddContour(c, !evenOdd);
        }
        FillEmitCtx ctx;
        ctx.self  = this;
        ctx.mask  = mask;
        ctx.r = r; ctx.g = g; ctx.b = b; ctx.alpha = alpha;
        aaRast.Rasterize(&FillEmitFn, &ctx);
    };

    // ---- 1. Polygon fills, batched per (owner, color) ----
    struct FillGroup
    {
        std::vector<std::vector<aa::Vec2>> contours;
        Int32 r = 255, g = 255, b = 255;
    };
    std::map<std::pair<BaseObject*, Int32>, FillGroup> fillGroups;

    for (const auto& poly : projected.polygons)
    {
        if ((Int32)poly.indices.size() < 3) continue;
        if (!shouldFill(poly)) continue;
        auto [r, g, b] = to255(poly.color);

        std::vector<aa::Vec2> contour;
        contour.reserve(poly.indices.size());
        for (Int32 idx : poly.indices)
        {
            if (idx < 0 || idx >= ptCount) continue;
            Float u = projected.points2d[idx].first;
            Float v = projected.points2d[idx].second;
            contour.push_back({ UtoFX(u), VtoFY(v) });
        }
        if (contour.size() < 3) continue;

        Int32 colorKey = (r << 16) | (g << 8) | b;
        FillGroup& grp = fillGroups[std::make_pair(poly.ownerObj, colorKey)];
        if (grp.contours.empty()) { grp.r = r; grp.g = g; grp.b = b; }
        grp.contours.push_back(std::move(contour));
    }

    for (auto& kv : fillGroups)
        fillContours(kv.second.contours, kv.first.first,
                      kv.second.r, kv.second.g, kv.second.b, false);

    // ---- 2. Closed splines: even-odd fill across all contours of one
    //         owner (letter 'o' outer outline + inner hole). ----
    struct SplineGroup
    {
        std::vector<std::vector<aa::Vec2>> contours;
        Int32 r = 255, g = 255, b = 255;
    };
    std::map<BaseObject*, SplineGroup> splineGroups;

    for (const auto& sp : projected.closedSplines)
    {
        if ((Int32)sp.indices.size() < 3) continue;
        if (!shouldFill(sp)) continue;

        SplineGroup& grp = splineGroups[sp.ownerObj];
        if (grp.contours.empty())
        {
            auto [r, g, b] = to255(sp.color);
            grp.r = r; grp.g = g; grp.b = b;
        }
        std::vector<aa::Vec2> contour;
        contour.reserve(sp.indices.size());
        for (Int32 idx : sp.indices)
        {
            if (idx < 0 || idx >= ptCount) continue;
            Float u = projected.points2d[idx].first;
            Float v = projected.points2d[idx].second;
            contour.push_back({ UtoFX(u), VtoFY(v) });
        }
        if (contour.size() < 3) continue;
        grp.contours.push_back(std::move(contour));
    }

    for (auto& kv : splineGroups)
        fillContours(kv.second.contours, kv.first,
                      kv.second.r, kv.second.g, kv.second.b, true);

    // ---- 3. Edges / strokes ----
    // Two modes (unchanged from the old implementation):
    //   - drawOutline = false (silhouette): only BOUNDARY polygon edges
    //     (belonging to exactly 1 polygon) + spline segments;
    //   - drawOutline = true: all polygon edges + spline segments.
    {
        std::map<std::pair<Int32,Int32>, Int32> edgePolyCount;
        for (const auto& poly : projected.polygons)
        {
            Int32 n = (Int32)poly.indices.size();
            for (Int32 i = 0; i < n; i++)
            {
                Int32 a = poly.indices[i];
                Int32 b = poly.indices[(i + 1) % n];
                auto key = (a < b) ? std::make_pair(a, b) : std::make_pair(b, a);
                edgePolyCount[key]++;
            }
        }

        std::map<Int32, Int32> pointConnections;
        for (const auto& line : projected.lines)
        {
            pointConnections[line.v0]++;
            pointConnections[line.v1]++;
        }

        struct LineGroup
        {
            std::vector<std::vector<aa::Vec2>> contours;
            Int32 r = 255, g = 255, b = 255;
        };
        std::map<std::pair<BaseObject*, Int32>, LineGroup> lineGroups;

        for (const auto& line : projected.lines)
        {
            Int32 ia = line.v0;
            Int32 ib = line.v1;
            if (ia < 0 || ia >= ptCount || ib < 0 || ib >= ptCount) continue;

            bool drawThisLine = false;
            if (line.isSpline)
            {
                drawThisLine = settings.drawOutline || !settings.drawFill;
                auto fillIt = std::find_if(projected.closedSplines.begin(),
                    projected.closedSplines.end(),
                    [&](const CollectedPolygon& p) { return p.ownerObj == line.ownerObj; });
                if (fillIt != projected.closedSplines.end() && fillIt->fillOverride &&
                    fillIt->fill && !settings.drawOutline)
                    drawThisLine = false;
            }
            else if (line.isPolygonEdge)
            {
                auto key = (ia < ib) ? std::make_pair(ia, ib) : std::make_pair(ib, ia);
                Int32 cnt = edgePolyCount[key];
                if (settings.drawOutline)
                    drawThisLine = true;
                else
                    drawThisLine = (cnt <= 1);
            }
            else
            {
                drawThisLine = true;
            }

            if (!drawThisLine) continue;

            auto [r, g, b] = to255(line.color);
            Float thick = settings.ScaleLineWidth(line.thickness, m_outW);

            bool capA = (pointConnections[ia] == 1) || line.isSpline;
            bool capB = (pointConnections[ib] == 1) || line.isSpline;

            Float u0 = projected.points2d[ia].first;
            Float v0 = projected.points2d[ia].second;
            Float u1 = projected.points2d[ib].first;
            Float v1 = projected.points2d[ib].second;

            Int32 colorKey = (r << 16) | (g << 8) | b;
            LineGroup& grp = lineGroups[std::make_pair(line.ownerObj, colorKey)];
            if (grp.contours.empty()) { grp.r = r; grp.g = g; grp.b = b; }

            AppendThickSegmentContour(UtoFX(u0), VtoFY(v0),
                                       UtoFX(u1), VtoFY(v1),
                                       thick, settings.lineCapStyle,
                                       capA, capB, grp.contours);
        }

        for (auto& kv : lineGroups)
            fillContours(kv.second.contours, kv.first.first,
                          kv.second.r, kv.second.g, kv.second.b, false);
    }

    return Flush();
}

// ==================== UV Follow (Approach A) ====================

BaseBitmap* Rasterizer::RasterizeUVFollowApproachA(const CollectedGeometry& collected,
                                                     const ProjectionSettings& settings,
                                                     const std::vector<Vector>& uvFollowLookup,
                                                     Int32 lookupResolution,
                                                     const std::map<BaseObject*, BaseObject*>& dirSources)
{
    m_outW     = settings.previewResolution;
    m_outH     = settings.previewResolution;
    m_width    = m_outW;
    m_height   = m_outH;
    m_ssFactor = 1;
    m_settings = settings;
    InitBuffers();
    m_maskCoverage.clear();

    if (uvFollowLookup.empty() || lookupResolution <= 0) return Flush();

    Int32 ptCount = (Int32)collected.points.size();
    if (ptCount == 0) return Flush();

    // Group points and geometry by owner for per-object projection
    std::map<BaseObject*, std::vector<Int32>> ownerPoints;
    for (const auto& line : collected.lines)
    {
        ownerPoints[line.ownerObj].push_back(line.v0);
        ownerPoints[line.ownerObj].push_back(line.v1);
    }
    for (const auto& poly : collected.polygons)
        for (Int32 idx : poly.indices)
            ownerPoints[poly.ownerObj].push_back(idx);
    for (const auto& sp : collected.closed_splines)
        for (Int32 idx : sp.indices)
            ownerPoints[sp.ownerObj].push_back(idx);

    for (auto& [owner, pts] : ownerPoints)
    {
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    }

    // Per-owner projection basis
    auto computeBasis = [&](BaseObject* owner, Vector& center, Vector& fwd,
                             Vector& right, Vector& up) -> bool {
        auto it = ownerPoints.find(owner);
        if (it == ownerPoints.end() || it->second.empty()) return false;

        center = Vector(0);
        for (Int32 idx : it->second)
            center += collected.points[idx];
        center /= (Float)it->second.size();

        Vector dirOrigin = center;
        auto dsIt = dirSources.find(owner);
        if (dsIt != dirSources.end() && dsIt->second)
            dirOrigin = dsIt->second->GetMg().off;

        fwd = settings.targetBoundsCenter - dirOrigin;
        Float fwdLen = fwd.GetLength();
        if (fwdLen < 1e-7) fwd = Vector(0, 0, 1);
        else fwd = fwd / fwdLen;

        right = Cross(Vector(0, 1, 0), fwd);
        if (right.GetLength() < 1e-6)
            right = Cross(Vector(1, 0, 0), fwd);
        right.Normalize();
        up = Cross(fwd, right);
        up.Normalize();
        return true;
    };

    Int32 tw = m_width, th = m_height;
    Int32 alpha = ClampI((Int32)(settings.opacity * 255.0), 0, 255);
    auto to255v = [](const Vector& c) -> std::tuple<Int32,Int32,Int32> {
        return std::make_tuple(ClampI((Int32)(c.x * 255.0), 0, 255),
                                ClampI((Int32)(c.y * 255.0), 0, 255),
                                ClampI((Int32)(c.z * 255.0), 0, 255));
    };

    aa::Rasterizer aaRast;

    for (const auto& [owner, ptIndices] : ownerPoints)
    {
        Vector center, fwd, right, up;
        if (!computeBasis(owner, center, fwd, right, up)) continue;

        // Source bounds on the owner's projection plane (+5% padding)
        Float srcMinX =  std::numeric_limits<Float>::max();
        Float srcMinY =  std::numeric_limits<Float>::max();
        Float srcMaxX = -std::numeric_limits<Float>::max();
        Float srcMaxY = -std::numeric_limits<Float>::max();
        for (Int32 idx : ptIndices)
        {
            Vector d = collected.points[idx] - center;
            Float fx = Dot(d, right);
            Float fy = Dot(d, up);
            if (fx < srcMinX) srcMinX = fx;
            if (fx > srcMaxX) srcMaxX = fx;
            if (fy < srcMinY) srcMinY = fy;
            if (fy > srcMaxY) srcMaxY = fy;
        }
        Float padX = (srcMaxX - srcMinX) * 0.05;
        Float padY = (srcMaxY - srcMinY) * 0.05;
        srcMinX -= padX; srcMaxX += padX;
        srcMinY -= padY; srcMaxY += padY;
        Float rangeX = srcMaxX - srcMinX;
        Float rangeY = srcMaxY - srcMinY;
        if (rangeX < 1e-6) rangeX = 1.0;
        if (rangeY < 1e-6) rangeY = 1.0;

        // Plane coordinate -> temp buffer coordinate (continuous, pixel-area
        // convention: pixel i covers [i, i+1)).
        auto toTempFX = [&](Float px) -> Float {
            return (px - srcMinX) / rangeX * (Float)tw;
        };
        auto toTempFY = [&](Float py) -> Float {
            return (Float)th - (py - srcMinY) / rangeY * (Float)th;
        };

        // Premultiplied RGBA temp bitmap for this owner (analytic AA:
        // edge pixels carry partial alpha instead of binary filled flags).
        std::vector<uint8_t> tempRgba((size_t)tw * th * 4, 0);

        auto fillIntoTemp = [&](std::vector<std::vector<aa::Vec2>>& contours,
                                 Int32 r, Int32 g, Int32 b, bool evenOdd)
        {
            if (contours.empty()) return;
            if (evenOdd)
                aa::NormalizeEvenOddToNonzero(contours);
            aaRast.Reset(tw, th);
            for (auto& c : contours)
            {
                if (c.size() < 3) continue;
                aaRast.AddContour(c, !evenOdd);
            }
            TempEmitCtx ctx;
            ctx.temp = &tempRgba;
            ctx.w = tw; ctx.h = th;
            ctx.r = r; ctx.g = g; ctx.b = b; ctx.alpha = alpha;
            aaRast.Rasterize(&TempEmitFn, &ctx);
        };

        auto shouldFill = [&](const CollectedPolygon& p) -> bool {
            if (p.fillOverride) return p.fill;
            return settings.drawFill;
        };

        // Polygons, batched per color
        struct ColorGroup { std::vector<std::vector<aa::Vec2>> contours; Int32 r=255,g=255,b=255; };
        std::map<Int32, ColorGroup> polyGroups;
        for (const auto& poly : collected.polygons)
        {
            if (poly.ownerObj != owner) continue;
            if ((Int32)poly.indices.size() < 3 || !shouldFill(poly)) continue;
            auto [r, g, b] = to255v(poly.color);
            std::vector<aa::Vec2> contour;
            for (Int32 idx : poly.indices)
            {
                if (idx < 0 || idx >= ptCount) continue;
                Vector d = collected.points[idx] - center;
                contour.push_back({ toTempFX(Dot(d, right)), toTempFY(Dot(d, up)) });
            }
            if (contour.size() < 3) continue;
            Int32 key = (r << 16) | (g << 8) | b;
            ColorGroup& grp = polyGroups[key];
            if (grp.contours.empty()) { grp.r = r; grp.g = g; grp.b = b; }
            grp.contours.push_back(std::move(contour));
        }
        for (auto& kv : polyGroups)
            fillIntoTemp(kv.second.contours, kv.second.r, kv.second.g, kv.second.b, false);

        // Closed splines: even-odd per owner (holes)
        {
            std::map<Int32, ColorGroup> splineBatches;
            for (const auto& sp : collected.closed_splines)
            {
                if (sp.ownerObj != owner) continue;
                if ((Int32)sp.indices.size() < 3 || !shouldFill(sp)) continue;
                auto [r, g, b] = to255v(sp.color);
                std::vector<aa::Vec2> contour;
                for (Int32 idx : sp.indices)
                {
                    if (idx < 0 || idx >= ptCount) continue;
                    Vector d = collected.points[idx] - center;
                    contour.push_back({ toTempFX(Dot(d, right)), toTempFY(Dot(d, up)) });
                }
                if (contour.size() < 3) continue;
                Int32 key = (r << 16) | (g << 8) | b;
                ColorGroup& grp = splineBatches[key];
                if (grp.contours.empty()) { grp.r = r; grp.g = g; grp.b = b; }
                grp.contours.push_back(std::move(contour));
            }
            for (auto& kv : splineBatches)
                fillIntoTemp(kv.second.contours, kv.second.r, kv.second.g, kv.second.b, true);
        }

        // Strokes: body quads + analytic caps, batched per color
        std::map<std::pair<Int32,Int32>, Int32> edgePolyCount;
        for (const auto& poly : collected.polygons)
        {
            if (poly.ownerObj != owner) continue;
            Int32 n = (Int32)poly.indices.size();
            for (Int32 i = 0; i < n; i++)
            {
                Int32 a = poly.indices[i], b = poly.indices[(i + 1) % n];
                auto key = (a < b) ? std::make_pair(a, b) : std::make_pair(b, a);
                edgePolyCount[key]++;
            }
        }
        std::map<Int32, Int32> pointConnections;
        for (const auto& line : collected.lines)
        {
            pointConnections[line.v0]++;
            pointConnections[line.v1]++;
        }

        std::map<Int32, ColorGroup> lineBatches;
        for (const auto& line : collected.lines)
        {
            if (line.ownerObj != owner) continue;
            Int32 ia = line.v0, ib = line.v1;
            if (ia < 0 || ia >= ptCount || ib < 0 || ib >= ptCount) continue;
            bool drawIt = false;
            if (line.isSpline)
                drawIt = settings.drawOutline || !settings.drawFill;
            else if (line.isPolygonEdge)
            {
                auto key = (ia < ib) ? std::make_pair(ia, ib) : std::make_pair(ib, ia);
                Int32 cnt = edgePolyCount[key];
                drawIt = settings.drawOutline ? true : (cnt <= 1);
            }
            else drawIt = true;
            if (!drawIt) continue;

            auto [r, g, b] = to255v(line.color);
            // NOTE: scale to the OUTPUT resolution (the old code scaled to
            // the supersampled width, making UV-follow strokes half as thick
            // as the regular projection path).
            Float thick = settings.ScaleLineWidth(line.thickness, m_outW);
            bool capA = (pointConnections[ia] == 1) || line.isSpline;
            bool capB = (pointConnections[ib] == 1) || line.isSpline;

            Vector d0 = collected.points[ia] - center;
            Vector d1 = collected.points[ib] - center;
            Float x0 = toTempFX(Dot(d0, right)), y0 = toTempFY(Dot(d0, up));
            Float x1 = toTempFX(Dot(d1, right)), y1 = toTempFY(Dot(d1, up));

            Int32 key = (r << 16) | (g << 8) | b;
            ColorGroup& grp = lineBatches[key];
            if (grp.contours.empty()) { grp.r = r; grp.g = g; grp.b = b; }
            AppendThickSegmentContour(x0, y0, x1, y1, thick,
                                       settings.lineCapStyle, capA, capB,
                                       grp.contours);
        }
        for (auto& kv : lineBatches)
            fillIntoTemp(kv.second.contours, kv.second.r, kv.second.g, kv.second.b, false);

        // Stage 2: sample the UV lookup and composite the owner's temp
        // buffer onto the output with bilinear filtering.
        for (Int32 fy = 0; fy < m_height; fy++)
        {
            for (Int32 fx = 0; fx < m_width; fx++)
            {
                size_t fidx = (size_t)fy * m_width + fx;

                // Owner priority: fully-covered pixels of an earlier owner
                // win (same as before). The threshold-based test keeps edge
                // pixels (partial alpha) open for later owners so adjacent
                // objects do not leave background seams between them.
                if (m_alpha[fidx] >= 200) continue;

                Int32 lx = (Int32)(((Float)fx + 0.5) / (Float)m_width * (Float)lookupResolution);
                Int32 ly = (Int32)((1.0 - ((Float)fy + 0.5) / (Float)m_height) * (Float)lookupResolution);
                lx = ClampI(lx, 0, lookupResolution - 1);
                ly = ClampI(ly, 0, lookupResolution - 1);

                size_t lidx = (size_t)ly * lookupResolution + lx;
                if (lidx >= uvFollowLookup.size()) continue;

                Vector worldPos = uvFollowLookup[lidx];
                if (worldPos.x > 1e29) continue; // UV gap (pole etc.)

                // Backface culling: skip UV pixels that face away from the
                // direction source (prevents silhouettes on cylinder backs).
                Float facing = Dot(worldPos - settings.targetBoundsCenter, fwd);
                if (facing > 0.0) continue;

                // Project the world position onto this owner's source plane
                Vector d = worldPos - center;
                Float planeX = Dot(d, right);
                Float planeY = Dot(d, up);
                Float txf = toTempFX(planeX);
                Float tyf = toTempFY(planeY);

                // Bilinear sample of the premultiplied temp buffer.
                Int32 tx0 = (Int32)std::floor(txf);
                Int32 ty0 = (Int32)std::floor(tyf);
                Float fracX = txf - (Float)tx0;
                Float fracY = tyf - (Float)ty0;

                Float pr = 0, pg = 0, pb = 0, pa = 0;
                for (Int32 sy = 0; sy < 2; sy++)
                {
                    for (Int32 sx = 0; sx < 2; sx++)
                    {
                        Int32 tx = tx0 + sx;
                        Int32 ty = ty0 + sy;
                        if (tx < 0 || tx >= tw || ty < 0 || ty >= th) continue;
                        Float w = ((sx == 0) ? (1.0f - fracX) : fracX) *
                                  ((sy == 0) ? (1.0f - fracY) : fracY);
                        if (w <= 0.0f) continue;
                        size_t tidx = (size_t)ty * tw + tx;
                        pr += w * tempRgba[tidx * 4 + 0];
                        pg += w * tempRgba[tidx * 4 + 1];
                        pb += w * tempRgba[tidx * 4 + 2];
                        pa += w * tempRgba[tidx * 4 + 3];
                    }
                }

                Int32 srcA = (Int32)(pa + 0.5f);
                if (srcA <= 0) continue;
                srcA = ClampI(srcA, 0, 255);

                Int32 dstA = m_alpha[fidx];
                Int32 outA = srcA + (dstA * (255 - srcA) + 127) / 255;
                outA = ClampI(outA, 0, 255);

                if (m_settings.useAlpha)
                {
                    // Straight-alpha export: convert the premultiplied
                    // sample back to straight color while compositing.
                    if (dstA == 0)
                    {
                        m_rgb[fidx * 3 + 0] = (uint8_t)ClampI((Int32)(pr * 255.0f / (Float)srcA + 0.5f), 0, 255);
                        m_rgb[fidx * 3 + 1] = (uint8_t)ClampI((Int32)(pg * 255.0f / (Float)srcA + 0.5f), 0, 255);
                        m_rgb[fidx * 3 + 2] = (uint8_t)ClampI((Int32)(pb * 255.0f / (Float)srcA + 0.5f), 0, 255);
                    }
                    else
                    {
                        Int32 prD = (Int32)((Int32)m_rgb[fidx * 3 + 0] * dstA);
                        Int32 pgD = (Int32)((Int32)m_rgb[fidx * 3 + 1] * dstA);
                        Int32 pbD = (Int32)((Int32)m_rgb[fidx * 3 + 2] * dstA);
                        Int32 poR = (Int32)(pr + 0.5f) + (prD * (255 - srcA) + 127) / 255;
                        Int32 poG = (Int32)(pg + 0.5f) + (pgD * (255 - srcA) + 127) / 255;
                        Int32 poB = (Int32)(pb + 0.5f) + (pbD * (255 - srcA) + 127) / 255;
                        m_rgb[fidx * 3 + 0] = (uint8_t)ClampI((poR * 255 + outA / 2) / outA, 0, 255);
                        m_rgb[fidx * 3 + 1] = (uint8_t)ClampI((poG * 255 + outA / 2) / outA, 0, 255);
                        m_rgb[fidx * 3 + 2] = (uint8_t)ClampI((poB * 255 + outA / 2) / outA, 0, 255);
                    }
                }
                else
                {
                    // Composite over the opaque background color.
                    m_rgb[fidx * 3 + 0] = (uint8_t)ClampI((Int32)(pr + 0.5f) + ((Int32)m_rgb[fidx * 3 + 0] * (255 - srcA) + 127) / 255, 0, 255);
                    m_rgb[fidx * 3 + 1] = (uint8_t)ClampI((Int32)(pg + 0.5f) + ((Int32)m_rgb[fidx * 3 + 1] * (255 - srcA) + 127) / 255, 0, 255);
                    m_rgb[fidx * 3 + 2] = (uint8_t)ClampI((Int32)(pb + 0.5f) + ((Int32)m_rgb[fidx * 3 + 2] * (255 - srcA) + 127) / 255, 0, 255);
                }
                m_alpha[fidx] = (uint8_t)outA;
            }
        }
    }

    return Flush();
}

// ==================== Buffers ====================

void Rasterizer::InitBuffers()
{
    Int32 size = m_width * m_height;
    m_rgb.resize(size * 3);
    m_alpha.resize(size, 0);

    for (Int32 i = 0; i < size; i++)
    {
        m_rgb[i * 3 + 0] = (uint8_t)m_bgR;
        m_rgb[i * 3 + 1] = (uint8_t)m_bgG;
        m_rgb[i * 3 + 2] = (uint8_t)m_bgB;
    }
    // m_alpha starts at 0 (transparent background); foreground pixels
    // accumulate their (coverage-weighted) alpha on top.
}

// ==================== UV -> pixel contours ====================

void Rasterizer::UvPolyToPixelContour(const std::vector<std::pair<Float,Float>>& uvPoly,
                                        std::vector<aa::Vec2>& out) const
{
    out.clear();
    out.reserve(uvPoly.size());
    for (const auto& uv : uvPoly)
        out.push_back({ UtoFX(uv.first), VtoFY(uv.second) });
}

// ==================== Clip masks ====================

const std::vector<uint8_t>* Rasterizer::EnsureMaskCoverage(
    const ProjectedGeometry& projected, BaseObject* owner)
{
    auto it = projected.clipMasks.find(owner);
    if (it == projected.clipMasks.end()) return nullptr; // no mask = visible

    auto found = m_maskCoverage.find(owner);
    if (found != m_maskCoverage.end()) return &found->second;

    // Rasterize the union of the owner's mask polygons into a coverage
    // buffer with the same analytic engine (mask edges are anti-aliased
    // too, which removes the hard 1-pixel mask staircase of the old
    // per-pixel point-in-mask test).
    std::vector<std::vector<aa::Vec2>> contours;
    contours.reserve(it->second.size());
    for (const auto& poly : it->second)
    {
        if (poly.size() < 3) continue;
        std::vector<aa::Vec2> c;
        UvPolyToPixelContour(poly, c);
        if (c.size() >= 3) contours.push_back(std::move(c));
    }

    std::vector<uint8_t> cov((size_t)m_width * m_height, 0);
    if (!contours.empty())
    {
        aa::NormalizeEvenOddToNonzero(contours); // union semantics
        aa::Rasterizer rst;
        rst.Reset(m_width, m_height);
        for (auto& c : contours)
            rst.AddContour(c, false); // orientations are deliberate now
        MaskEmitCtx ctx;
        ctx.cov = &cov;
        ctx.w = m_width;
        ctx.h = m_height;
        rst.Rasterize(&MaskEmitFn, &ctx);
    }

    auto ins = m_maskCoverage.emplace(owner, std::move(cov));
    return &ins.first->second;
}

// ==================== Compositing ====================

void Rasterizer::BlendPixel(Int32 x, Int32 y, Int32 r, Int32 g, Int32 b,
                             Int32 coverage, Int32 alpha255,
                             const std::vector<uint8_t>* maskCov)
{
    if (x < 0 || x >= m_width || y < 0 || y >= m_height) return;
    if (coverage <= 0) return;

    Int32 cov = coverage;
    if (maskCov)
    {
        Int32 m = (*maskCov)[(size_t)y * m_width + x];
        if (m <= 0) return;
        cov = (cov * m + 127) / 255;
        if (cov <= 0) return;
    }

    Int32 alpha = (cov * alpha255 + 127) / 255;
    if (alpha <= 0) return;
    alpha = ClampI(alpha, 0, 255);

    Int32 idx = y * m_width + x;
    Int32 dstA = m_alpha[idx];
    Int32 outA = alpha + (dstA * (255 - alpha) + 127) / 255;
    outA = ClampI(outA, 0, 255);

    if (m_settings.useAlpha)
    {
        // Straight-alpha compositing: edge pixels keep the pure shape color
        // (no background fringing), partial coverage goes into the alpha.
        if (dstA == 0)
        {
            m_rgb[idx * 3 + 0] = (uint8_t)r;
            m_rgb[idx * 3 + 1] = (uint8_t)g;
            m_rgb[idx * 3 + 2] = (uint8_t)b;
        }
        else
        {
            Int32 dr = m_rgb[idx * 3 + 0];
            Int32 dg = m_rgb[idx * 3 + 1];
            Int32 db = m_rgb[idx * 3 + 2];
            Int32 poR = r * alpha + (dr * dstA * (255 - alpha) + 127) / 255;
            Int32 poG = g * alpha + (dg * dstA * (255 - alpha) + 127) / 255;
            Int32 poB = b * alpha + (db * dstA * (255 - alpha) + 127) / 255;
            m_rgb[idx * 3 + 0] = (uint8_t)ClampI((poR * 255 + outA / 2) / outA, 0, 255);
            m_rgb[idx * 3 + 1] = (uint8_t)ClampI((poG * 255 + outA / 2) / outA, 0, 255);
            m_rgb[idx * 3 + 2] = (uint8_t)ClampI((poB * 255 + outA / 2) / outA, 0, 255);
        }
    }
    else
    {
        // Composite over the opaque background color.
        Int32 dr = m_rgb[idx * 3 + 0];
        Int32 dg = m_rgb[idx * 3 + 1];
        Int32 db = m_rgb[idx * 3 + 2];
        m_rgb[idx * 3 + 0] = (uint8_t)ClampI((r * alpha + dr * (255 - alpha) + 127) / 255, 0, 255);
        m_rgb[idx * 3 + 1] = (uint8_t)ClampI((g * alpha + dg * (255 - alpha) + 127) / 255, 0, 255);
        m_rgb[idx * 3 + 2] = (uint8_t)ClampI((b * alpha + db * (255 - alpha) + 127) / 255, 0, 255);
    }

    m_alpha[idx] = (uint8_t)outA;
}

void Rasterizer::BlendTempPixel(std::vector<uint8_t>& tempRgba, Int32 width,
                                 Int32 height, Int32 x, Int32 y,
                                 Int32 r, Int32 g, Int32 b,
                                 Int32 coverage, Int32 alpha255)
{
    if (x < 0 || x >= width || y < 0 || y >= height) return;
    if (coverage <= 0) return;

    Int32 alpha = (coverage * alpha255 + 127) / 255;
    if (alpha <= 0) return;
    alpha = ClampI(alpha, 0, 255);

    size_t idx = ((size_t)y * width + x) * 4;
    Int32 dstA = tempRgba[idx + 3];
    Int32 outA = alpha + (dstA * (255 - alpha) + 127) / 255;
    outA = ClampI(outA, 0, 255);

    // Premultiplied src-over.
    tempRgba[idx + 0] = (uint8_t)ClampI((r * alpha * 255 + tempRgba[idx + 0] * (255 - alpha) + 127) / 255, 0, 255);
    tempRgba[idx + 1] = (uint8_t)ClampI((g * alpha * 255 + tempRgba[idx + 1] * (255 - alpha) + 127) / 255, 0, 255);
    tempRgba[idx + 2] = (uint8_t)ClampI((b * alpha * 255 + tempRgba[idx + 2] * (255 - alpha) + 127) / 255, 0, 255);
    tempRgba[idx + 3] = (uint8_t)outA;
}

// ==================== Thick segments ====================

static void AppendRoundCapContour(Float cx, Float cy, Float radius,
                                   std::vector<std::vector<aa::Vec2>>& out)
{
    if (radius <= 1e-6) return;
    std::vector<aa::Vec2> circ;
    circ.reserve(kCapSegments);
    for (Int32 i = 0; i < kCapSegments; i++)
    {
        Float a = (Float)(2.0 * 3.14159265358979323 * i / kCapSegments);
        circ.push_back({ cx + radius * std::cos(a), cy + radius * std::sin(a) });
    }
    out.push_back(std::move(circ));
}

static void AppendSquareCapContour(Float cx, Float cy, Float half,
                                    std::vector<std::vector<aa::Vec2>>& out)
{
    if (half <= 1e-6) return;
    std::vector<aa::Vec2> sq = {
        { cx - half, cy - half }, { cx + half, cy - half },
        { cx + half, cy + half }, { cx - half, cy + half }
    };
    out.push_back(std::move(sq));
}

void Rasterizer::AppendThickSegmentContour(Float x0, Float y0, Float x1, Float y1,
                                            Float thickness, Int32 capStyle,
                                            bool capStart, bool capEnd,
                                            std::vector<std::vector<aa::Vec2>>& out) const
{
    Float half = thickness * 0.5;
    Float dx = x1 - x0;
    Float dy = y1 - y0;
    Float len = Sqrt(dx * dx + dy * dy);

    if (len < 1e-9)
    {
        // Degenerate (zero-length) segment: draw the cap only.
        if (capStart)
        {
            if (capStyle == 1) AppendSquareCapContour(x0, y0, half, out);
            else               AppendRoundCapContour(x0, y0, half, out);
        }
        return;
    }

    if (half > 1e-6)
    {
        // Stroke body: the exact quad around the float segment. Constant
        // visual width at any angle -- no integer splats, no Bresenham.
        Float nx = -dy / len;
        Float ny =  dx / len;
        std::vector<aa::Vec2> quad = {
            { x0 + nx * half, y0 + ny * half },
            { x1 + nx * half, y1 + ny * half },
            { x1 - nx * half, y1 - ny * half },
            { x0 - nx * half, y0 - ny * half }
        };
        out.push_back(std::move(quad));
    }

    if (capStart)
    {
        if (capStyle == 1) AppendSquareCapContour(x0, y0, half, out);
        else               AppendRoundCapContour(x0, y0, half, out);
    }
    if (capEnd)
    {
        if (capStyle == 1) AppendSquareCapContour(x1, y1, half, out);
        else               AppendRoundCapContour(x1, y1, half, out);
    }
}

// ==================== Flush ====================

BaseBitmap* Rasterizer::Flush()
{
    // The generic downsample path is kept for future supersampling modes;
    // with m_ssFactor == 1 it is a direct copy of the (already
    // anti-aliased) buffers.
    Int32 outW = (m_outW > 0) ? m_outW : m_width;
    Int32 outH = (m_outH > 0) ? m_outH : m_height;

    BaseBitmap* bm = BaseBitmap::Alloc();
    if (!bm) return nullptr;

    IMAGERESULT ir = bm->Init(outW, outH, 24);
    if (ir != IMAGERESULT::OK)
    {
        BaseBitmap::Free(bm);
        return nullptr;
    }

    std::vector<uint8_t> rowBuf(outW * 3);
    for (Int32 y = 0; y < outH; y++)
    {
        for (Int32 x = 0; x < outW; x++)
        {
            if (m_ssFactor > 1)
            {
                Int32 rSum = 0, gSum = 0, bSum = 0, cnt = 0;
                for (Int32 sy = 0; sy < m_ssFactor; sy++)
                {
                    for (Int32 sx = 0; sx < m_ssFactor; sx++)
                    {
                        Int32 px = x * m_ssFactor + sx;
                        Int32 py = y * m_ssFactor + sy;
                        if (px >= m_width || py >= m_height) continue;
                        Int32 idx = py * m_width + px;
                        rSum += m_rgb[idx * 3 + 0];
                        gSum += m_rgb[idx * 3 + 1];
                        bSum += m_rgb[idx * 3 + 2];
                        cnt++;
                    }
                }
                if (cnt > 0)
                {
                    rowBuf[x * 3 + 0] = (uint8_t)(rSum / cnt);
                    rowBuf[x * 3 + 1] = (uint8_t)(gSum / cnt);
                    rowBuf[x * 3 + 2] = (uint8_t)(bSum / cnt);
                }
            }
            else
            {
                Int32 idx = y * m_width + x;
                rowBuf[x * 3 + 0] = m_rgb[idx * 3 + 0];
                rowBuf[x * 3 + 1] = m_rgb[idx * 3 + 1];
                rowBuf[x * 3 + 2] = m_rgb[idx * 3 + 2];
            }
        }
        bm->SetPixelCnt(0, y, outW, rowBuf.data(), 3, COLORMODE::RGB, PIXELCNT::NONE);
    }

    // Alpha channel (straight alpha; coverage-derived, so edges fade
    // smoothly instead of binary on/off).
    if (m_settings.useAlpha)
    {
        BaseBitmap* alphaBm = bm->AddChannel(true, true);
        if (alphaBm)
        {
            std::vector<uint8_t> alphaRow(outW);
            for (Int32 y = 0; y < outH; y++)
            {
                for (Int32 x = 0; x < outW; x++)
                {
                    if (m_ssFactor > 1)
                    {
                        Int32 aSum = 0, cnt = 0;
                        for (Int32 sy = 0; sy < m_ssFactor; sy++)
                        {
                            for (Int32 sx = 0; sx < m_ssFactor; sx++)
                            {
                                Int32 px = x * m_ssFactor + sx;
                                Int32 py = y * m_ssFactor + sy;
                                if (px >= m_width || py >= m_height) continue;
                                aSum += m_alpha[py * m_width + px];
                                cnt++;
                            }
                        }
                        alphaRow[x] = (cnt > 0) ? (uint8_t)(aSum / cnt) : 0;
                    }
                    else
                    {
                        alphaRow[x] = m_alpha[y * m_width + x];
                    }
                }
                alphaBm->SetPixelCnt(0, y, outW, alphaRow.data(), 1, COLORMODE::GRAY, PIXELCNT::NONE);
            }
        }
    }

    return bm;
}
