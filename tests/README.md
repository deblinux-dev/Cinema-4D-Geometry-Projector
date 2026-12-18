# AA rasterizer tests

Unit tests for the analytic exact-area rasterizer core
(`plugins/geometry_projection/source/aa_rasterizer.{h,cpp}`).

The core is pure C++ (no Cinema 4D SDK), so the tests compile and run on any
machine with a C++17 compiler -- no plugin build required.

## What is verified

1. **Exact coverage** -- pixel coverage matches the closed-form area of the
   shape/pixel intersection (Sutherland-Hodgman clipping reference) for
   rectangles and random triangles (max deviation <= 3/255).
2. **Reference implementation cross-check** -- same polygons rasterized by
   the vendored `stb_truetype` v2 accumulator
   (`vendor/stb_truetype.h`, public domain, https://github.com/nothings/stb)
   must match within float-precision noise.
3. **Mass conservation** -- total coverage equals the polygon area (<= 2%
   error), which rules out systematic over/under-blanking.
4. **Seam-free mesh fill** -- adjacent triangles sharing an edge, batched in
   one nonzero pass, leave no background seams on the shared edge.
5. **Union semantics** -- overlapping same-color contours never XOR into
   holes.
6. **Hole semantics** -- `NormalizeEvenOddToNonzero` reproduces even-odd
   letter holes (letter 'o') for arbitrary input orientations.
7. **Thin-line continuity** -- 1px lines have no "picket fence" gaps and no
   width oscillation.
8. **Border clipping** -- shapes crossing the bitmap edge are clipped
   exactly, no artifacts outside, no crashes.
9. **Determinism** and subpixel monotonicity.

## Run locally

The easiest way (fetches the pinned stb reference automatically):

```bash
./run_tests.sh
```

Manual:

```bash
g++ -O2 -std=c++17 -Wall -Wextra \
  ../plugins/geometry_projection/source/aa_rasterizer.cpp \
  test_aa_rasterizer.cpp \
  -I ../plugins/geometry_projection/source \
  -o test_aa
./test_aa
```

Sanitizers (must stay clean):

```bash
g++ -O1 -g -std=c++17 -fsanitize=address,undefined -fno-sanitize-recover=all \
  ../plugins/geometry_projection/source/aa_rasterizer.cpp \
  test_aa_rasterizer.cpp \
  -I ../plugins/geometry_projection/source \
  -o test_aa_san
./test_aa_san
```

The GitHub Actions workflow runs both variants before every plugin build
(job `tests` -> job `build`).
