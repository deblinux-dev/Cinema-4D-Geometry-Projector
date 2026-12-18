#pragma once
// ============================================================================
// aa_rasterizer.h -- Analytic anti-aliased polygon rasterizer (exact area)
//
// Pure C++ core with no external dependencies (in particular no Cinema 4D
// headers), so it can be unit-tested standalone.
//
// Technique: exact-area accumulation scanline rasterization -- the same
// family of algorithm used by stb_truetype (Sean Barrett, public domain,
// https://github.com/nothings/stb) and FreeType's smooth rasterizer.
// For every pixel we compute the EXACT area fraction covered by the polygon
// (not a point sample, not a fixed supersample grid). This is what removes
// the "staircase", "picket fence", "checkerboard" and uneven-hole artifacts
// on mathematically straight edges: coverage of a pixel crossed by an edge
// is proportional to the real intersection area, so it is smooth and
// deterministic for any edge angle.
//
// Coordinates: x right, y down. Pixel (i, j) covers [i, i+1) x [j, j+1);
// the pixel center is at (i+0.5, j+0.5).
//
// Fill rule: nonzero winding number. Even-odd semantics for shapes with
// holes are obtained by reorienting nested contours first
// (see NormalizeEvenOddToNonzero), which keeps the rasterizer exact and
// seam-free for adjacent triangles (batched contours of one mesh share
// edges; their anti-aliased coverages merge without double-blend seams).
// ============================================================================

#include <cstdint>
#include <vector>

namespace aa {

struct Vec2
{
	double x, y;
	Vec2() : x(0), y(0) {}
	Vec2(double px, double py) : x(px), y(py) {}
};

class Rasterizer
{
public:
	Rasterizer();
	~Rasterizer();

	// Set the output bitmap size (in pixels). Clears accumulated contours.
	void Reset(int width, int height);

	// Add a closed contour (an implicit closing edge from the last point
	// back to the first is assumed). Degenerate contours (< 3 points) are
	// ignored. If normalizeOrientation is true, the contour is reversed
	// when needed so that its signed area is positive in y-down screen
	// coordinates; this makes overlapping/adjacent contours of the same
	// shape batch cleanly under the nonzero rule.
	void AddContour(const Vec2* pts, int count, bool normalizeOrientation = false);
	void AddContour(const std::vector<Vec2>& pts, bool normalizeOrientation = false);

	// Emit callback: called as emit(ctx, x, y, coverage) for every pixel
	// whose coverage (0..255) is non-zero, in scanline order (row by row,
	// left to right within a row). Rasterize() can be called repeatedly
	// after adding contours; Reset() clears everything.
	typedef void (*EmitFn)(void* ctx, int x, int y, int coverage);

	void Rasterize(EmitFn emit, void* ctx);

	int Width()  const { return m_width; }
	int Height() const { return m_height; }

private:
	struct Edge
	{
		double x0, y0;   // top point (smaller y)
		double x1, y1;   // bottom point (larger y)
		double slope;    // dx/dy
		int    dir;      // winding direction: +1 downward, -1 upward
	};

	void BuildEdges(const Vec2* pts, int count, bool normalizeOrientation);

	int    m_width  = 0;
	int    m_height = 0;
	double m_minY = 0.0;
	double m_maxY = 0.0;
	bool   m_hasEdges = false;

	std::vector<Edge>      m_edges;
	std::vector<int>       m_edgeRowStart;        // first row touched by edge
	std::vector<std::vector<int>> m_rowBuckets;  // edges starting at row r

	// Per-row working buffers (reused across rows).
	std::vector<double> m_frac;   // exact partial-area accumulation per column
	std::vector<double> m_fill;   // winding steps at column boundaries
};

// Exact integral of clamp01(c + 1 - x_e(y)) for a linear edge -- exposed for
// unit tests.
double IntegrateClamp01(double y0, double y1, double g0, double g1);

// Reorient contour lists so that a NONZERO fill reproduces EVEN-ODD
// semantics (holes in letters, etc.): contours are oriented by nesting
// depth -- even depth positive winding, odd depth (holes) negative. Parent
// and child then always cancel exactly under the nonzero rule. Contours
// must not overlap themselves for the classic even-odd meaning; overlapping
// contours end up as a union, which is the desired behavior for batched
// same-color shapes.
void NormalizeEvenOddToNonzero(std::vector<std::vector<Vec2>>& contours);

// Point-in-polygon (crossing test), used by NormalizeEvenOddToNonzero.
bool PointInPolygon(const std::vector<Vec2>& poly, double x, double y);

} // namespace aa
