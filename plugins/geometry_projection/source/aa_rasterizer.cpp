// ============================================================================
// aa_rasterizer.cpp -- implementation of the exact-area AA rasterizer.
//
// Algorithm (per scanline row [r, r+1)):
//
//   coverage(col c) = sum over edges of  dir_e * Area_e(c)
//
//   Area_e(c) = integral over the part of edge e inside the row of
//               clamp01(c + 1 - x_e(y)) dy
//
// which is the closed-form area of the portion of the edge lying to the
// right of column boundary c and left of c+1. Summed with winding signs,
// winding contributions cancel and the sum equals the integral of the
// winding number over the pixel column -- i.e. the exact covered area.
//
// Edges fully to the right of a column contribute their whole height; those
// "tails" are carried in a per-row accumulation array (m_fill) instead of
// being visited column by column, so complexity stays proportional to the
// number of edge/column overlaps, not width * edges.
//
// The math is the same accumulation-buffer technique as stb_truetype v2
// (stbtt__fill_active_edges_new) and FreeType's gray rasterizer; here it is
// written from scratch in a dependency-free, unit-testable form.
// ============================================================================

#include "aa_rasterizer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace aa {

namespace {

const double kEps = 1e-12;

inline double Clamp01(double v)
{
	if (v < 0.0) return 0.0;
	if (v > 1.0) return 1.0;
	return v;
}

inline int FloorToInt(double v)
{
	return (int)std::floor(v);
}

} // anonymous namespace

// Exact integral over [y0, y1] of clamp01(g(y)) where g is linear with
// values g0 at y0 and g1 at y1. The interval is split at the crossings of
// g = 0 and g = 1; between crossings g is either entirely inside [0,1]
// (trapezoid of the raw linear values) or entirely clamped (constant).
double IntegrateClamp01(double y0, double y1, double g0, double g1)
{
	if (y1 <= y0) return 0.0;

	if (std::fabs(g1 - g0) < kEps) // constant
	{
		return (y1 - y0) * Clamp01(g0);
	}

	double t0 = (0.0 - g0) / (g1 - g0); // parameter where g == 0
	double t1 = (1.0 - g0) / (g1 - g0); // parameter where g == 1

	// Collect valid interior breakpoints in parameter space [0, 1].
	double bp[4];
	int    nbp = 0;
	bp[nbp++] = 0.0;
	bp[nbp++] = 1.0;
	if (t0 > 0.0 && t0 < 1.0) bp[nbp++] = t0;
	if (t1 > 0.0 && t1 < 1.0) bp[nbp++] = t1;
	std::sort(bp, bp + nbp);

	double total = 0.0;
	for (int i = 0; i + 1 < nbp; i++)
	{
		double ta = bp[i], tb = bp[i + 1];
		if (tb - ta < kEps) continue;
		double ya = y0 + ta * (y1 - y0);
		double yb = y0 + tb * (y1 - y0);
		double ga = g0 + ta * (g1 - g0);
		double gb = g0 + tb * (g1 - g0);
		// no clamp transition inside this segment
		total += (yb - ya) * Clamp01((ga + gb) * 0.5);
	}
	return total;
}

// ---------------------------------------------------------------------------
// Point in polygon (crossing test). Used only for contour nesting decisions.
// ---------------------------------------------------------------------------
bool PointInPolygon(const std::vector<Vec2>& poly, double px, double py)
{
	bool inside = false;
	int n = (int)poly.size();
	for (int i = 0, j = n - 1; i < n; j = i++)
	{
		double xi = poly[i].x, yi = poly[i].y;
		double xj = poly[j].x, yj = poly[j].y;
		if (((yi > py) != (yj > py)) &&
			(px < (xj - xi) * (py - yi) / ((yj - yi) != 0.0 ? (yj - yi) : kEps) + xi))
			inside = !inside;
	}
	return inside;
}

static double SignedArea(const std::vector<Vec2>& pts)
{
	double a = 0.0;
	int n = (int)pts.size();
	for (int i = 0; i < n; i++)
	{
		const Vec2& p = pts[i];
		const Vec2& q = pts[(i + 1) % n];
		a += p.x * q.y - q.x * p.y;
	}
	return a * 0.5;
}

void NormalizeEvenOddToNonzero(std::vector<std::vector<Vec2>>& contours)
{
	// Remove degenerate contours.
	std::vector<std::vector<Vec2>> kept;
	for (auto& c : contours)
		if (c.size() >= 3 && std::fabs(SignedArea(c)) > kEps)
			kept.push_back(std::move(c));
	contours.swap(kept);

	int n = (int)contours.size();
	if (n < 2) return;

	std::vector<double> areaAbs(n);
	for (int i = 0; i < n; i++) areaAbs[i] = std::fabs(SignedArea(contours[i]));

	// Sort indices by |area| descending: bigger contours are "outer".
	std::vector<int> order(n);
	for (int i = 0; i < n; i++) order[i] = i;
	std::sort(order.begin(), order.end(), [&](int a, int b) {
		return areaAbs[a] > areaAbs[b];
	});

	std::vector<int> depth(n, 0);
	for (int oi = 0; oi < n; oi++)
	{
		int i = order[oi];
		for (int oj = 0; oj < oi; oj++)
		{
			int j = order[oj]; // |area_j| >= |area_i| -> potential parent
			if (PointInPolygon(contours[j], contours[i][0].x, contours[i][0].y))
				depth[i]++;
		}
	}

	for (int i = 0; i < n; i++)
	{
		double sa = SignedArea(contours[i]);
		// Even nesting depth (outermost, hole-in-hole, ...) -> positive
		// winding; odd depth (holes) -> negative winding. Parent and child
		// then always carry opposite winding and cancel exactly under the
		// nonzero rule, reproducing even-odd semantics for any input.
		bool wantPositive = ((depth[i] & 1) == 0);
		if ((sa < 0.0) == wantPositive)
			std::reverse(contours[i].begin(), contours[i].end());
	}
}

// ---------------------------------------------------------------------------
// Rasterizer
// ---------------------------------------------------------------------------

Rasterizer::Rasterizer()
{
}

Rasterizer::~Rasterizer()
{
}

void Rasterizer::Reset(int width, int height)
{
	m_width    = width;
	m_height   = height;
	m_edges.clear();
	m_edgeRowStart.clear();
	m_rowBuckets.clear();
	m_hasEdges = false;
	m_minY = 0.0;
	m_maxY = 0.0;

	m_frac.assign(width > 0 ? (size_t)width : 0, 0.0);
	m_fill.assign((width > 0 ? (size_t)width : 0) + 1, 0.0);
}

void Rasterizer::AddContour(const std::vector<Vec2>& pts, bool normalizeOrientation)
{
	AddContour(pts.data(), (int)pts.size(), normalizeOrientation);
}

void Rasterizer::AddContour(const Vec2* pts, int count, bool normalizeOrientation)
{
	if (!pts || count < 3) return;

	if (normalizeOrientation && SignedArea(std::vector<Vec2>(pts, pts + count)) < 0.0)
	{
		// Rebuild reversed.
		std::vector<Vec2> rev(pts, pts + count);
		std::reverse(rev.begin(), rev.end());
		BuildEdges(rev.data(), count, false);
	}
	else
	{
		BuildEdges(pts, count, false);
	}
}

void Rasterizer::BuildEdges(const Vec2* pts, int count, bool)
{
	for (int i = 0; i < count; i++)
	{
		Vec2 p = pts[i];
		Vec2 q = pts[(i + 1) % count];

		if (std::fabs(p.y - q.y) < kEps)
			continue; // horizontal edges carry no area

		Edge e;
		e.dir = (q.y > p.y) ? 1 : -1;
		if (e.dir > 0)
		{
			e.x0 = p.x; e.y0 = p.y;
			e.x1 = q.x; e.y1 = q.y;
		}
		else
		{
			e.x0 = q.x; e.y0 = q.y;
			e.x1 = p.x; e.y1 = p.y;
		}
		e.slope = (e.x1 - e.x0) / (e.y1 - e.y0);

		if (!m_hasEdges)
		{
			m_minY = e.y0;
			m_maxY = e.y1;
			m_hasEdges = true;
		}
		else
		{
			m_minY = std::min(m_minY, e.y0);
			m_maxY = std::max(m_maxY, e.y1);
		}

		m_edges.push_back(e);
	}
}

void Rasterizer::Rasterize(EmitFn emit, void* ctx)
{
	if (!emit || m_width <= 0 || m_height <= 0 || m_edges.empty()) return;

	const int W = m_width;
	const int H = m_height;

	// Bucket edges by the first row they can touch.
	int rowLo = std::max(0, FloorToInt(m_minY));
	int rowHi = std::min(H - 1, FloorToInt(m_maxY - kEps)); // last row possibly touched
	if (rowHi < rowLo) return;

	m_rowBuckets.assign((size_t)(rowHi - rowLo + 2), std::vector<int>());
	m_edgeRowStart.resize(m_edges.size());
	for (size_t i = 0; i < m_edges.size(); i++)
	{
		int r = std::max(rowLo, FloorToInt(m_edges[i].y0));
		r = std::min(r, rowHi);
		m_edgeRowStart[i] = r;
		m_rowBuckets[(size_t)(r - rowLo)].push_back((int)i);
	}

	std::fill(m_frac.begin(), m_frac.end(), 0.0);
	std::fill(m_fill.begin(), m_fill.end(), 0.0);

	std::vector<int> active;
	active.reserve(64);

	for (int row = rowLo; row <= rowHi; row++)
	{
		// Drop edges that ended above this row; add new ones.
		size_t keep = 0;
		for (size_t k = 0; k < active.size(); k++)
			if (m_edges[(size_t)active[k]].y1 > (double)row)
				active[keep++] = active[k];
		active.resize(keep);
		for (int ei : m_rowBuckets[(size_t)(row - rowLo)])
			active.push_back(ei);

		if (active.empty()) continue;

		const double yTop = (double)row;
		const double yBot = yTop + 1.0;

		std::fill(m_frac.begin(), m_frac.end(), 0.0);
		std::fill(m_fill.begin(), m_fill.end(), 0.0);
		double globalTail = 0.0; // winding tails starting left of column 0

		for (int ei : active)
		{
			const Edge& e = m_edges[(size_t)ei];

			// Clip the edge vertically to this row.
			double ya = std::max(e.y0, yTop);
			double yb = std::min(e.y1, yBot);
			double h  = yb - ya;
			if (h <= 0.0) continue;

			double xTop = e.x0 + e.slope * (ya - e.y0);
			double xBot = e.x0 + e.slope * (yb - e.y0);

			double mn = std::min(xTop, xBot);
			double mx = std::max(xTop, xBot);

			// Partial-area contributions for columns the edge straddles.
			int c0 = std::max(0, FloorToInt(mn));
			int c1 = std::min(W - 1, FloorToInt(mx));
			for (int c = c0; c <= c1; c++)
			{
				// g(y) = c + 1 - x_e(y); exact area of edge inside column c.
				double g0 = (double)(c + 1) - xTop;
				double g1 = (double)(c + 1) - xBot;
				double area = IntegrateClamp01(ya, yb, g0, g1);
				if (area != 0.0)
					m_frac[(size_t)c] += (double)e.dir * area;
			}

			// Winding tail: edge is fully inside every column right of mx.
			int cTail = FloorToInt(mx) + 1;
			if (cTail < 0)
			{
				globalTail += (double)e.dir * h;
			}
			else if (cTail <= W - 1)
			{
				m_fill[(size_t)cTail] += (double)e.dir * h;
			}
			// cTail >= W: tail lies outside the bitmap, nothing to carry.
		}

		// Sweep columns: carry winding tails, convert to 8-bit coverage.
		double running = globalTail;
		for (int x = 0; x < W; x++)
		{
			running += m_fill[(size_t)x];
			double v = m_frac[(size_t)x] + running;
			double covd = std::fabs(v);
			if (covd > 1.0) covd = 1.0;
			if (covd <= 0.0) continue;

			int cov = (int)(covd * 255.0 + 0.5);
			if (cov > 0)
				emit(ctx, x, row, cov);
		}
	}
}

} // namespace aa
