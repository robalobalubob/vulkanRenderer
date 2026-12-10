"""White furnace test for image-based lighting.

`model_viewer --material-grid --env furnace` lights a grid of white spheres
with a uniform environment of radiance L = 0.5 and no lights. A sphere's
brightness, divided by L, is then the fraction of incoming light its material
reflects (its "directional albedo"). This script:

1. reads the capture and finds the 12 spheres (top row metallic, bottom row
   dielectric, roughness rising left to right);
2. undoes the display transform at each sphere's centre (8-bit sRGB -> linear
   -> inverse ACES), giving the radiance the shader wrote there;
3. computes what the split-sum shading should give there, with an integrator
   that shares no code with the shaders: plain quadrature of the GGX BRDF over
   the hemisphere, not importance sampling;
4. compares them, and fails if any sphere is off by more than the tolerance.

At a sphere's centre N = V, so N.V = 1 and the expected values are
    metal (F0 = 1):           L * (A + B)
    dielectric (F0 = 0.04):   L * ((1 - F0) + F0 * A + B)
where A and B are the split-sum terms for that roughness (Karis 2013).

Stdlib only. Usage:
    furnace_check.py capture.ppm                        check an existing capture
    furnace_check.py --viewer path/to/model_viewer.exe  run the viewer, then check
"""
import argparse
import math
import os
import re
import subprocess
import sys
import tempfile

RADIANCE = 0.5          # must match ModelViewerApp::setupEnvironment
EXPOSURE = 1.0
ROUGHNESS = [0.1 + 0.9 * c / 5 for c in range(6)]   # ModelViewerApp::addMaterialGrid
# Relative. The capture is 8-bit, and near L = 0.5 one level of ACES + sRGB is
# about 2% of radiance, so this test cannot see errors much smaller than that
# (the measured values on the bright spheres are three adjacent levels).
# 3% leaves room for a driver that rounds one level differently; the planted
# bugs it catches start at 4.9%.
TOLERANCE = 0.03


def read_ppm(path):
    data = open(path, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while data[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while not data[j:j + 1].isspace():
            j += 1
        parts.append(data[i:j])
        i = j
    i += 1
    if parts[0] != b"P6" or parts[3] != b"255":
        raise ValueError(f"{path}: not an 8-bit binary PPM")
    w, h = int(parts[1]), int(parts[2])
    return w, h, data[i:i + w * h * 3]


# ---------------------------------------------------------------------------
# Display transform, inverted
# ---------------------------------------------------------------------------

def srgb_to_linear(c):
    c /= 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def inverse_aces(y):
    # composite.frag: y = x(ax + b) / (x(cx + d) + e), solved for x >= 0.
    a, b, c, d, e = 2.51, 0.03, 2.43, 0.59, 0.14
    y = min(max(y, 0.0), 0.999)
    qa, qb, qc = y * c - a, y * d - b, y * e
    return (-qb - math.sqrt(qb * qb - 4 * qa * qc)) / (2 * qa) / EXPOSURE


# ---------------------------------------------------------------------------
# Reference: the split-sum terms at N.V = 1 by quadrature
# ---------------------------------------------------------------------------

def split_sum_at_normal(roughness, steps=20000):
    """A and B for N.V = 1, integrating over the light direction's polar angle.

    With V = N, the half vector sits at half the light's angle, so N.H =
    V.H = cos(theta / 2), and nothing depends on the azimuth: the hemisphere
    integral is 2 pi times an integral over theta. theta = (pi/2) t^2 packs
    the points near theta = 0, where a smooth surface's lobe is a narrow spike.
    """
    alpha = roughness * roughness
    a2 = alpha * alpha
    k = alpha / 2.0                         # Karis's IBL remapping, as in ibl_brdf_lut.comp
    g_v = 1.0 / (1.0 * (1 - k) + k)         # Schlick-GGX at N.V = 1
    A = B = 0.0
    for i in range(steps):
        t = (i + 0.5) / steps
        theta = 0.5 * math.pi * t * t
        dtheta = math.pi * t / steps        # d(theta)/dt * dt
        n_dot_l = math.cos(theta)
        cos_h = math.cos(theta / 2.0)       # N.H = V.H
        denom = cos_h * cos_h * (a2 - 1.0) + 1.0
        D = a2 / (math.pi * denom * denom)
        G = g_v * n_dot_l / (n_dot_l * (1 - k) + k)
        # BRDF * N.L = D G F / (4 N.L N.V) * N.L = D G F / 4 at N.V = 1
        common = D * G / 4.0 * math.sin(theta) * dtheta * 2.0 * math.pi
        fc = (1.0 - cos_h) ** 5
        A += common * (1.0 - fc)
        B += common * fc
    return A, B


def expected(metallic, roughness):
    A, B = split_sum_at_normal(max(roughness, 0.045))
    if metallic:
        return RADIANCE * (A + B)
    f0 = 0.04
    # kD = 1 - F with fresnelSchlickRoughness at N.V = 1, which is F0.
    return RADIANCE * ((1.0 - f0) + f0 * A + B)


# ---------------------------------------------------------------------------
# Finding the spheres
# ---------------------------------------------------------------------------

def find_spheres(w, h, px, threshold=40):
    """Centroids of the bright blobs, by flood fill on every 2nd pixel."""
    step = 2
    gw, gh = w // step, h // step
    bright = [[False] * gw for _ in range(gh)]
    for gy in range(gh):
        for gx in range(gw):
            k = ((gy * step) * w + gx * step) * 3
            bright[gy][gx] = px[k] + px[k + 1] + px[k + 2] > threshold * 3
    seen = [[False] * gw for _ in range(gh)]
    blobs = []
    for sy in range(gh):
        for sx in range(gw):
            if not bright[sy][sx] or seen[sy][sx]:
                continue
            stack, xs, ys = [(sx, sy)], 0, 0
            seen[sy][sx] = True
            count = 0
            while stack:
                x, y = stack.pop()
                xs += x
                ys += y
                count += 1
                for nx, ny in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
                    if 0 <= nx < gw and 0 <= ny < gh and bright[ny][nx] and not seen[ny][nx]:
                        seen[ny][nx] = True
                        stack.append((nx, ny))
            if count > 200:
                blobs.append((xs / count * step, ys / count * step, count))
    return blobs


def radiance_at(w, px, cx, cy, half=2):
    total = 0.0
    n = 0
    for y in range(int(cy) - half, int(cy) + half + 1):
        for x in range(int(cx) - half, int(cx) + half + 1):
            k = (y * w + x) * 3
            # The spheres are white, so the three channels agree; use green.
            total += inverse_aces(srgb_to_linear(px[k + 1]))
            n += 1
    return total / n


def run_viewer(viewer, out_dir, scene):
    capture = os.path.join(out_dir, "furnace.ppm")
    command = [viewer] + ([scene] if scene else []) + [
        # No skybox: the spheres are found against a black background.
        "--material-grid", "--env", "furnace", "--no-skybox", "--capture", capture]
    result = subprocess.run(command, cwd=out_dir, capture_output=True, text=True)
    log = result.stdout + result.stderr
    if result.returncode != 0:
        sys.exit(f"viewer failed ({result.returncode}):\n{log}")
    if re.search(r"Validation:|\[ERROR|\[CRIT", log):
        sys.exit(f"viewer logged validation messages or errors:\n{log}")
    return capture


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("capture", nargs="?", help="existing capture (PPM)")
    parser.add_argument("--viewer", help="model_viewer executable to run first")
    parser.add_argument("--out-dir", help="where the viewer writes its capture")
    parser.add_argument("--scene", help="model path to pass the viewer (hidden by the grid anyway)")
    args = parser.parse_args()
    if args.viewer:
        out_dir = args.out_dir or tempfile.mkdtemp(prefix="furnace_")
        os.makedirs(out_dir, exist_ok=True)
        capture = run_viewer(args.viewer, out_dir, args.scene)
    elif args.capture:
        capture = args.capture
    else:
        parser.error("give a capture or --viewer")

    w, h, px = read_ppm(capture)
    blobs = find_spheres(w, h, px)
    if len(blobs) != 12:
        sys.exit(f"expected 12 spheres, found {len(blobs)}")
    blobs.sort(key=lambda b: b[1])
    rows = [sorted(blobs[:6]), sorted(blobs[6:])]   # top row first; each sorted by x

    print(f"White furnace, L = {RADIANCE}: measured / expected radiance at each sphere's centre")
    print(f"{'row':<11}{'rough':>6}{'measured':>10}{'expected':>10}{'error':>8}")
    worst = 0.0
    for row_index, row in enumerate(rows):
        metallic = row_index == 0
        for column, (cx, cy, _) in enumerate(row):
            measured = radiance_at(w, px, cx, cy)
            want = expected(metallic, ROUGHNESS[column])
            error = measured / want - 1.0
            worst = max(worst, abs(error))
            print(f"{'metal' if metallic else 'dielectric':<11}{ROUGHNESS[column]:>6.2f}"
                  f"{measured:>10.4f}{want:>10.4f}{error:>+8.2%}")
    print(f"worst error {worst:.2%} (tolerance {TOLERANCE:.0%})")
    if worst > TOLERANCE:
        sys.exit(1)


if __name__ == "__main__":
    main()
