"""
Per-region image error of each GI mode against a reference mode (Lumen by default).

Input is the output of Tools/ssgi_benchmark.py: <dir>/<mode>/final.png, all
captured from the same locked camera (1920x1080, FOV 70). The regions below
are tied to that camera; change them if the camera changes.

Metrics per region (8-bit sRGB values, as the images are stored):
  mean  - mean R, G, B
  luma  - mean Rec.709 luma of the mode divided by the reference's (1.00 = same brightness)
  MAE   - mean absolute difference from the reference over R, G, B (0-255)
  PSNR  - from the RMS difference to the reference (dB, higher = closer)
  grain - RMS of luma minus a Gaussian-blurred luma (radius 3 px): high-frequency
          noise, measured on the image itself. Only meaningful on flat surfaces
          (ceiling, walls); on the statue it also counts real geometric detail.

Note: Lumen is used as the reference because it is the most complete GI in the
engine (hardware ray tracing, off-screen geometry), not because it is ground truth.

Requires only Pillow.

Usage:
  python Tools/compare_gi_images.py [--dir Saved/Screenshots/SSGIBench]
      [--ref lumen] [--modes nogi custom ssgi_q1 ssgi_q3]
      [--regions-image Docs/GI_Error_Regions.png]
"""

import argparse
import math
import os

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageStat

# (left, top, right, bottom) in 1920x1080 pixels, for the benchmark camera.
# "indirect" regions get no direct light, so they show the GI alone.
REGIONS = [
    ("ceiling",      (520, 15, 1480, 120),   "indirect"),
    ("floor_shadow", (1040, 985, 1190, 1035), "indirect"),
    ("statue_robe",  (910, 650, 975, 860),   "mostly indirect"),
    ("left_wall",    (60, 250, 420, 850),    "direct"),
    ("back_wall",    (560, 230, 760, 680),   "direct"),
    ("right_wall",   (1420, 500, 1820, 750), "direct"),
    ("full_frame",   None,                   "all"),
]

GRAIN_BLUR_RADIUS = 3


def luma(img):
    # Rec.709 weights on the stored (sRGB) values.
    return img.convert("L", (0.2126, 0.7152, 0.0722, 0))


def region_metrics(img, ref, box):
    a = img.crop(box) if box else img
    b = ref.crop(box) if box else ref

    mean = ImageStat.Stat(a).mean
    diff = ImageChops.difference(a, b)
    diff_stat = ImageStat.Stat(diff)
    mae = sum(diff_stat.mean) / 3.0
    rmse = math.sqrt(sum(r * r for r in diff_stat.rms) / 3.0)
    psnr = float("inf") if rmse == 0 else 20.0 * math.log10(255.0 / rmse)

    la, lb = luma(a), luma(b)
    luma_ratio = ImageStat.Stat(la).mean[0] / max(ImageStat.Stat(lb).mean[0], 1e-6)

    # Blur the whole image before cropping so region borders do not leak in.
    full_luma = luma(img)
    blurred = full_luma.filter(ImageFilter.GaussianBlur(GRAIN_BLUR_RADIUS))
    hf = ImageChops.difference(full_luma, blurred)
    if box:
        hf = hf.crop(box)
    grain = ImageStat.Stat(hf).rms[0]

    return {"mean": mean, "luma": luma_ratio, "mae": mae, "psnr": psnr, "grain": grain}


def draw_regions(img, path):
    out = img.copy()
    d = ImageDraw.Draw(out)
    for name, box, kind in REGIONS:
        if not box:
            continue
        colour = (255, 255, 0) if kind != "direct" else (0, 255, 255)
        d.rectangle(box, outline=colour, width=4)
        label = f"{name} ({kind})"
        d.rectangle((box[0] + 4, box[1] + 4, box[0] + 10 + 6 * len(label), box[1] + 20), fill=(0, 0, 0))
        d.text((box[0] + 8, box[1] + 6), label, fill=colour)
    out.resize((out.width // 2, out.height // 2), Image.LANCZOS).save(path, optimize=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--dir", default="Saved/Screenshots/SSGIBench")
    p.add_argument("--ref", default="lumen")
    p.add_argument("--modes", nargs="+", default=["nogi", "custom", "ssgi_q1", "ssgi_q3"])
    p.add_argument("--image", default="final.png")
    p.add_argument("--regions-image", help="save the reference image with the regions drawn on it")
    args = p.parse_args()

    load = lambda m: Image.open(os.path.join(args.dir, m, args.image)).convert("RGB")
    ref = load(args.ref)
    imgs = {m: load(m) for m in args.modes}
    for m, im in imgs.items():
        if im.size != ref.size:
            raise SystemExit(f"{m}: size {im.size} != reference {ref.size}")

    if args.regions_image:
        draw_regions(ref, args.regions_image)

    for name, box, kind in REGIONS:
        ref_m = region_metrics(ref, ref, box)
        print(f"\n### {name} ({kind})  reference {args.ref}: mean "
              f"({ref_m['mean'][0]:.0f}, {ref_m['mean'][1]:.0f}, {ref_m['mean'][2]:.0f}), grain {ref_m['grain']:.2f}\n")
        print("| Mode | Mean sRGB (R, G, B) | Luma vs ref | MAE | PSNR (dB) | Grain |")
        print("|---|---|---:|---:|---:|---:|")
        for m, im in imgs.items():
            r = region_metrics(im, ref, box)
            mean = ", ".join(f"{c:.0f}" for c in r["mean"])
            print(f"| {m} | {mean} | {r['luma']:.2f} | {r['mae']:.1f} | {r['psnr']:.1f} | {r['grain']:.2f} |")


if __name__ == "__main__":
    main()
