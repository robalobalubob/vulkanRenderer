"""Differential test for loading environments from equirectangular .hdr files.

The procedural test sky (`model_viewer --env sky`) is computed on the GPU
straight into the cube map. This script writes the same sky into a Radiance
.hdr file, with this file's own copy of the sky function and of the
equirectangular convention, loads it with `--env <file>`, and compares the
two renders. They differ only by the file's resampling, so any disagreement
about orientation (a mirrored longitude, a sky upside down, a quarter turn)
shows up as a large difference. Planted bugs, all caught: see CLAUDE.md.

Steps:
1. render with --env sky, and read the sun direction it logs;
2. write the sky with that sun to an RGBE .hdr file;
3. render with --env <that file>;
4. compare: fail if more than MAX_BAD_FRACTION of pixels differ by more
   than BAD_DIFFERENCE in some channel.

Stdlib only. Usage:
    equirect_check.py --viewer path/to/model_viewer.exe --out-dir dir [--scene cube.obj]
    equirect_check.py --write-hdr out.hdr --sun x y z      just write a sky file
"""
import argparse
import math
import os
import re
import subprocess
import sys

WIDTH, HEIGHT = 2048, 1024          # 0.18 degrees per pixel, about the cube's 512-texel faces
VIEW = ["--view", "60", "15"]       # from the side, looking down: sky, ground and reflections
BAD_DIFFERENCE = 12                 # 8-bit levels
MAX_BAD_FRACTION = 0.001            # measured 0.016% on the Windows GPU (2026-12-10)


# ---------------------------------------------------------------------------
# The sky: a copy of proceduralSky in shaders/ibl_source.comp. Keep in step.
# ---------------------------------------------------------------------------

def mix(a, b, t):
    return a + (b - a) * t


def smoothstep(e0, e1, x):
    t = min(max((x - e0) / (e1 - e0), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


TEXEL_ANGLE = 0.0031


def filtered_checker(px, py, w):
    def tri(x):
        f = x * 0.5 - math.floor(x * 0.5)   # GLSL fract
        return abs(f - 0.5)
    ix = 2.0 * (tri(px - 0.5 * w) - tri(px + 0.5 * w)) / w
    iy = 2.0 * (tri(py - 0.5 * w) - tri(py + 0.5 * w)) / w
    return 0.5 - 0.5 * ix * iy


def procedural_sky(d, sun):
    dx, dy, dz = d
    if dy >= 0.0:
        up = dy
        t = up ** 0.45
        zenith = (0.10, 0.22, 0.60)
        horizon = (0.55, 0.62, 0.70)
        tint = (0.6, 0.15, -0.45)
        tint_z = (-0.3, 0.35, -0.2)
        haze = (0.35, 0.33, 0.30)
        glow = (1.0, 0.85, 0.6)
        cs = max(dx * sun[0] + dy * sun[1] + dz * sun[2], 0.0)
        sun_term = 0.6 * cs ** 16 + 2.0 * cs ** 400
        disk = smoothstep(0.99991, 0.99995, cs)
        out = []
        for c in range(3):
            col = mix(horizon[c], zenith[c], t)
            col *= 1.0 + 0.35 * dx * tint[c] + 0.25 * dz * tint_z[c]
            col += haze[c] * math.exp(-up * 18.0)
            col += glow[c] * sun_term
            col += (20.0, 18.0, 15.0)[c] * disk
            out.append(col)
        return out
    down = -dy
    qx, qy = dx / down * 2.0, dz / down * 2.0
    check = filtered_checker(qx, qy, TEXEL_ANGLE * 2.0 / (down * down))
    fade = smoothstep(0.0, 0.25, down)
    out = []
    for c in range(3):
        ground = mix((0.07, 0.06, 0.05)[c], (0.20, 0.17, 0.13)[c], check) * (1.0 + 0.4 * dz)
        out.append(mix((0.30, 0.31, 0.32)[c], ground, fade))
    return out


def direction(u, v):
    """Inverse of equirectUv in ibl_source.comp: u = 0.5 looks along -Z, u
    grows toward +X, v = 0 is straight up."""
    phi = (u - 0.5) * 2.0 * math.pi      # atan(d.x, -d.z)
    theta = v * math.pi                  # acos(d.y)
    s = math.sin(theta)
    return (s * math.sin(phi), math.cos(theta), -s * math.cos(phi))


# ---------------------------------------------------------------------------
# Radiance .hdr (RGBE): a shared 8-bit exponent and three 8-bit mantissas
# ---------------------------------------------------------------------------

def rgbe(color):
    m = max(color)
    if m < 1e-32:
        return b"\0\0\0\0"
    mantissa, exponent = math.frexp(m)   # m = mantissa * 2^exponent, mantissa in [0.5, 1)
    scale = mantissa * 256.0 / m
    return bytes([int(color[0] * scale), int(color[1] * scale), int(color[2] * scale), exponent + 128])


def write_hdr(path, sun, width=WIDTH, height=HEIGHT):
    length = math.sqrt(sum(c * c for c in sun))
    sun = tuple(c / length for c in sun)
    rows = []
    for y in range(height):
        v = (y + 0.5) / height           # pixel centres, as the sampler sees them
        row = bytearray()
        for x in range(width):
            row += rgbe(procedural_sky(direction((x + 0.5) / width, v), sun))
        rows.append(bytes(row))
    # Flat (not run-length encoded) scanlines: every reader accepts them.
    header = f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode("ascii")
    with open(path, "wb") as f:
        f.write(header)
        f.writelines(rows)


# ---------------------------------------------------------------------------
# Rendering and comparing
# ---------------------------------------------------------------------------

def read_ppm(path):
    data = open(path, "rb").read()
    parts, i = [], 0
    while len(parts) < 4:
        while data[i:i + 1].isspace():
            i += 1
        j = i
        while not data[j:j + 1].isspace():
            j += 1
        parts.append(data[i:j])
        i = j
    i += 1
    w, h = int(parts[1]), int(parts[2])
    return w, h, data[i:i + w * h * 3]


def render(viewer, scene, out_dir, name, env):
    capture = os.path.join(out_dir, name + ".ppm")
    command = [viewer] + ([scene] if scene else []) + ["--material-grid", "--env", env] + VIEW + ["--capture", capture]
    result = subprocess.run(command, cwd=out_dir, capture_output=True, text=True)
    log = result.stdout + result.stderr
    if result.returncode != 0:
        sys.exit(f"viewer failed ({result.returncode}) with --env {env}:\n{log}")
    if re.search(r"Validation:|\[ERROR|\[CRIT", log):
        sys.exit(f"viewer logged validation messages or errors with --env {env}:\n{log}")
    return capture, log


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--viewer", help="model_viewer executable")
    parser.add_argument("--scene", help="model path to pass the viewer (hidden by the grid anyway)")
    parser.add_argument("--out-dir", default=".", help="where captures and the .hdr go")
    parser.add_argument("--write-hdr", help="only write a sky .hdr to this path (needs --sun)")
    parser.add_argument("--sun", nargs=3, type=float, help="direction toward the sun")
    args = parser.parse_args()

    if args.write_hdr:
        if not args.sun:
            parser.error("--write-hdr needs --sun")
        write_hdr(args.write_hdr, args.sun)
        return
    if not args.viewer:
        parser.error("give --viewer, or --write-hdr")

    os.makedirs(args.out_dir, exist_ok=True)
    sky_capture, log = render(args.viewer, args.scene, args.out_dir, "equirect_sky", "sky")
    number = r"([-+]?[0-9.]+(?:[eE][-+]?[0-9]+)?)"   # the log line ends in a colour code
    match = re.search(rf"Sky sun direction: {number} {number} {number}", log)
    if not match:
        sys.exit("the viewer did not log the sky's sun direction")
    sun = tuple(float(g) for g in match.groups())

    hdr_path = os.path.join(args.out_dir, "equirect_sky.hdr")
    write_hdr(hdr_path, sun)
    file_capture, _ = render(args.viewer, args.scene, args.out_dir, "equirect_file", hdr_path)

    w1, h1, a = read_ppm(sky_capture)
    w2, h2, b = read_ppm(file_capture)
    if (w1, h1) != (w2, h2):
        sys.exit(f"capture sizes differ: {w1}x{h1} and {w2}x{h2}")
    bad = 0
    total = 0
    largest = 0
    for p in range(w1 * h1):
        k = p * 3
        diff = max(abs(a[k] - b[k]), abs(a[k + 1] - b[k + 1]), abs(a[k + 2] - b[k + 2]))
        total += diff
        largest = max(largest, diff)
        if diff > BAD_DIFFERENCE:
            bad += 1
    pixels = w1 * h1
    print(f"sun ({sun[0]:.4f}, {sun[1]:.4f}, {sun[2]:.4f}); {WIDTH}x{HEIGHT} .hdr vs procedural sky:")
    print(f"mean difference {total / pixels:.3f} levels, largest {largest}, "
          f"{bad} pixels ({bad / pixels:.3%}) over {BAD_DIFFERENCE} (limit {MAX_BAD_FRACTION:.1%})")
    if bad / pixels > MAX_BAD_FRACTION:
        sys.exit(1)


if __name__ == "__main__":
    main()
