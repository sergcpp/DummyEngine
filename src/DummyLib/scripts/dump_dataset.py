"""Dataset dump driver for the UNet trainer (see unet_training_plan.md, AGENTS.md).

Dump levels are nested snapshots of ONE accumulation run: --dump-spp 1,4,4096 renders
4096 spp once and writes a plane set every time the count crosses a level. The LARGEST
level is the training target; smaller ones are noisy inputs the fit samples.
Scenes need a camera path in their JSON (camera.paths) for --dump-frames > 1; scenes
with paths today: staircase, sponza, bistro, coffee_maker, ai043_01, ai043_06.
Run from the repo root (DummyAppVK.exe and assets_pc/ resolve from there). After
editing scene JSONs refresh assets_pc first:
    DummyAppVK.exe --prepare-assets pc --no-run   (deletes stale assets - commit/move first)

Examples:
    # full training set (the dataset_t6 recipe):
    python src/DummyLib/scripts/dump_dataset.py --dataset dataset_t6
    # exposure / reference-noise probe of one frame (full ladder):
    python src/DummyLib/scripts/dump_dataset.py --dataset dataset_probe/refnoise \
        --scenes staircase --frames 1 --levels 1,4,16,64,256,1024,4096
    # speed probe (rate = spp delta / timestamp delta of the two level lines):
    python src/DummyLib/scripts/dump_dataset.py --dataset dataset_probe/speed \
        --scenes bistro --frames 1 --levels 1024,4096
"""

import argparse
import collections
import os
import subprocess
import sys

# Per-scene exposure EV. Rule: pick EV so the TARGET plane keeps p99 below ~1.2 radiance
# and under ~3% of pixels on the pu clamp (>1.003 goes flat, the loss goes blind there).
# Probe at EV 0 first and set EV ~= log2(0.2 / mean). Measured EV-0 target means @ 960x540:
# staircase 0.084, coffee_maker 0.185, bistro 0.258 (at -13 EV: 0.258), sponza (-12 EV: ~0.1).
SCENE_EV = {
    # All EVs chosen so the WORST camera-path frame keeps clamped <3% (path_scan every
    # _ref.hdr.exr channel-max, don't probe frame 0 only - paths brighten mid-route):
    "staircase": -0.5,    # EV 0 left f0029 at 15.5% clamped
    "sponza": -12.5,      # f0007 at 4.1% at -12
    "bistro": -13.5,      # f0001 at 3.5% at -13
    "coffee_maker": 0,    # worst frame 2.1% - clean
    # Frame-0 EV-0 means 1.04 / 0.93, but BOTH paths brighten mid-route - EV must be set so the
    # WORST frame clears the clamp (<3%), not frame 0 (path-scan every frame's target):
    # ai043_01 reaches 23% clamped at -3.5, -5 clears all 32 frames; ai043_06 hits 12% at -3, -4 is clean.
    "ai043_01": -5,
    "ai043_06": -4,
}

# Measured accumulation rates @ 960x540 (VK HWRT, GPU 66-84% busy, frontend-bound on light
# scenes): staircase ~141 spp/s, bistro ~70 spp/s, ai043_01 ~100 spp/s, ai043_06 ~89 spp/s.
# Time budget ~= frames * max_level / rate.


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--dataset", default="dataset_t6", help="output dataset root (one subdir per scene)")
    ap.add_argument("--scenes", nargs="+", default=list(SCENE_EV), help="scenes to dump (default: the t6 table)")
    ap.add_argument("--frames", type=int, default=16, help="camera-path frames per scene")
    ap.add_argument("--levels", default="1,4,16,64,256,1024,4096", help="dump-spp ladder, largest = target")
    ap.add_argument("-w", type=int, default=960, dest="w")
    ap.add_argument("--height", type=int, default=540, dest="h")  # not -h: argparse reserves it for help
    ap.add_argument("--exe", default="DummyAppVK.exe", help="path to DummyAppVK (build script copies it to the root)")
    args = ap.parse_args()

    for scene in args.scenes:
        if scene not in SCENE_EV:
            sys.exit(f"no exposure entry for scene '{scene}' - add it to SCENE_EV (probe at EV 0 first)")

    log_dir = os.path.join(args.dataset, "logs")
    os.makedirs(log_dir, exist_ok=True)

    for scene in args.scenes:
        ev = SCENE_EV[scene]
        log = os.path.join(log_dir, scene + ".dump.log")
        print(f"dumping {scene} ({args.frames} frame(s), levels {args.levels}, EV {ev}) -> {args.dataset}/{scene}")
        cmd = [args.exe, "--scene", f"scenes/{scene}.json", "--dump-dataset", args.dataset,
               "--dump-spp", args.levels, "--dump-frames", str(args.frames), "--cam-path", "0",
               "--exposure", str(ev), "-w", str(args.w), "-h", str(args.h)]
        with open(log, "wb") as log_file:
            rc = subprocess.call(cmd, stdout=log_file, stderr=subprocess.STDOUT)
        if rc != 0:
            sys.exit(f"{scene} FAILED exit={rc}, see {log} - stopping: a partial scene dir is "
                     "picked up by ScanDataset as training data")
        print(collections.deque(open(log, "r", errors="replace"), maxlen=1)[0])
    print(f"dump chain finished: {args.dataset} ({', '.join(args.scenes)})")


if __name__ == "__main__":
    main()
