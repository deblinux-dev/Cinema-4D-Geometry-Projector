#pragma once
// Rasterizer: converts ProjectedGeometry into a BaseBitmap.
//
// Anti-aliasing approach (this replaces the old integer scanline fill +
// 2x supersampling, which produced staircase edges, "picket fence" lines,
// uneven holes and checkerboard patterns):
//
// Every shape is rasterized with ANALYTIC exact-area coverage
// (see aa_rasterizer.h -- the same accumulation technique as stb_truetype v2
// and FreeType). Geometry stays in floating point from UV space all the way
// to the pixel grid: no pre-quantization of vertices, no integer span
// rounding. Each pixel receives the exact area fraction covered by the
// shape, so mathematically straight edges always produce smooth, regular
// transitions regardless of their angle.

#include "c4d.h"
#include "aa_rasterizer.h"
#include "geometry_projector.h"
#include "geometry_collector.h"
#include <vector>
#include <map>

// Forward declarations for UV-follow ray casting
class GeRayCollider;
class UVWTag;

class Rasterizer
{
public:
    // Rasterize projected geometry and return a new BaseBitmap (caller takes ownership).
    // Returns nullptr on allocation failure.
    BaseBitmap* Rasterize(const ProjectedGeometry& projected,
                           const CollectedGeometry& collected,
                           const ProjectionSettings& settings);

    // UV-follow Approach A: UV->3D lookup + orthographic source bitmap.
    // uvFollowLookup is a precomputed table (resolution x resolution) mapping
    // each UV pixel to the 3D world position on the target surface.
    // dirSources maps each source object to an optional per-object direction
    // source (if set, that object is projected from dirSource->target instead
    // of sourceCenter->target).
    BaseBitmap* RasterizeUVFollowApproachA(const CollectedGeometry& collected,
                                            const ProjectionSettings& settings,
                                            const std::vector<Vector>& uvFollowLookup,
                                            Int32 lookupResolution,
                                            const std::map<BaseObject*, BaseObject*>& dirSources);

    // Rasterize UV-follow approach (public: called from emit callbacks)

    // Composite one pixel: coverage-weighted src-over blend of a shape color
    // onto the output buffers. maskCov (0..255, or nullptr) multiplies the
    // shape coverage (clip masks). Honors m_settings.useAlpha:
    //  - useAlpha: straight-alpha compositing (edge pixels keep pure shape
    //    color, alpha carries the coverage) -- no background fringing.
    //  - !useAlpha: composite over the opaque background color.
    // Public because the aa::Rasterizer emit callbacks are free functions.
    void BlendPixel(Int32 x, Int32 y, Int32 r, Int32 g, Int32 b,
                     Int32 coverage, Int32 alpha255,
                     const std::vector<uint8_t>* maskCov);

    // Composite one pixel into a premultiplied RGBA temp buffer (used by the
    // UV-follow path before the final UV-lookup sampling). Static: no state.
    static void BlendTempPixel(std::vector<uint8_t>& tempRgba, Int32 width,
                                Int32 height, Int32 x, Int32 y,
                                Int32 r, Int32 g, Int32 b,
                                Int32 coverage, Int32 alpha255);

private:
    // Output dimensions (analytic AA renders directly at output resolution;
    // m_ssFactor is kept at 1 for the generic Flush() downsample path).
    Int32 m_width  = 0;
    Int32 m_height = 0;
    Int32 m_outW   = 0;
    Int32 m_outH   = 0;
    Int32 m_ssFactor = 1; // analytic coverage replaces supersampling
    ProjectionSettings m_settings;

    // Foreground / background colors, 0-255 each channel
    Int32 m_fgR = 255, m_fgG = 255, m_fgB = 255;
    Int32 m_bgR = 0,   m_bgG = 0,   m_bgB = 0;

    // Pixel buffers (row-major). RGB holds the composited color (background
    // where nothing was drawn); alpha holds the accumulated straight alpha.
    std::vector<uint8_t> m_rgb;    // width * height * 3
    std::vector<uint8_t> m_alpha;  // width * height

    // Clip-mask coverage cache: per owner, per-pixel coverage 0..255 of the
    // union of its mask polygons (anti-aliased, like everything else).
    std::map<BaseObject*, std::vector<uint8_t>> m_maskCoverage;

    // Fill buffers with background color
    void InitBuffers();

    // UV -> pixel coordinate conversion (FLOAT, pixel-area convention:
    // u=0 maps to x=0, u=1 maps to x=width; pixel (i,j) covers [i,i+1)x[j,j+1)).
    inline Float UtoFX(Float u) const { return u * (Float)m_width; }
    inline Float VtoFY(Float v) const { return (1.0 - v) * (Float)m_height; }

    // Convert a UV polygon to pixel-space float contours.
    void UvPolyToPixelContour(const std::vector<std::pair<Float,Float>>& uvPoly,
                               std::vector<aa::Vec2>& out) const;

    // Build (or fetch cached) mask coverage for an owner object.
    // Returns nullptr when the owner has no clip mask.
    const std::vector<uint8_t>* EnsureMaskCoverage(
        const ProjectedGeometry& projected, BaseObject* owner);

    // Draw a thick line segment (body quad + end caps) as analytic contours.
    void AppendThickSegmentContour(Float x0, Float y0, Float x1, Float y1,
                                     Float thickness, Int32 capStyle,
                                     bool capStart, bool capEnd,
                                     std::vector<std::vector<aa::Vec2>>& out) const;

    // Build the final BaseBitmap from pixel buffers
    BaseBitmap* Flush();

    inline static Int32 ClampI(Int32 v, Int32 lo, Int32 hi)
    {
        return v < lo ? lo : (v > hi ? hi : v);
    }
};
