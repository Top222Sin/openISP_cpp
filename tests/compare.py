#!/usr/bin/env python3
"""Build independent ISP profiles, check 17 outputs and time native execution."""
import argparse
import contextlib
import json
import os
import platform
import runpy
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

SRC = Path(__file__).resolve().parents[1]
REF = SRC / "openISP"
STAGES = {
    "1": "BASELINE", "2": "COLOR_FUSION", "3": "BAYER_WINDOW",
    "4": "NEON", "5": "THREAD_POOL", "6": "HALIDE", "7": "AUTOSCHEDULE",
}
OUTPUTS = dict(zip(
    "dpc blc aaf awb cnf cfa ccm gc csc nlm bnf ee edge fcs hsc bcc out".split(),
    ("rawimg_dpc rawimg_blc rawimg_aaf rawimg_awb rawimg_cnf rgbimg_cfa rgbimg_ccm "
     "rgbimg_gc yuvimg_csc yuvimg_nlm yuvimg_bnf yuvimg_ee yuvimg_edgemap "
     "yuvimg_fcs yuvimg_hsc yuvimg_bcc yuvimg_out").split(),
))


def build(directory, profile, target, scheduler):
    flags = [f"-DISP_STAGE{i}_{name}=ON" for i, name in STAGES.items() if i in profile]
    if target == "arm64":
        flags.append(f"-DCMAKE_TOOLCHAIN_FILE={SRC}/cmake/aarch64-linux-gnu.cmake")
    if "7" in profile:
        flags.append(f"-DISP_AUTOSCHEDULER={scheduler}")
    if os.getenv("HALIDE_BUILD_DIR"):
        flags.append(f"-DHALIDE_BUILD_DIR={Path(os.environ['HALIDE_BUILD_DIR']).resolve()}")
    with directory.with_suffix(".log").open("w") as log:
        for command in (["cmake", "-S", SRC, "-B", directory, "-DCMAKE_BUILD_TYPE=Release", *flags],
                        ["cmake", "--build", directory, "--parallel", "4"]):
            subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
    return directory / "isp_cli"


def inputs(work, pattern, mode, pixels):
    folder = work / pattern
    (folder / "config").mkdir(parents=True)
    (folder / "raw").mkdir()
    h, w = pixels.shape
    csv = (REF / "config/config.csv").read_text()
    csv = csv.replace("raw_w,1920,", f"raw_w,{w},").replace("raw_h,1080,", f"raw_h,{h},")
    csv = csv.replace("bayer_pattern,rggb,", f"bayer_pattern,{pattern},")
    csv = csv.replace("dpc_mode,gradient,", f"dpc_mode,{mode},")
    (folder / "config/config.csv").write_text(csv)
    pixels.astype("<u2").tofile(folder / "raw/test.RAW")
    return folder


def reference(folder):
    # Use the real Python entry point; only the working directory and fixtures change.
    prev = Path.cwd()
    sys.path.insert(0, str(REF))
    try:
        os.chdir(folder)
        with open(os.devnull, "w") as quiet, contextlib.redirect_stdout(quiet):
            data = runpy.run_path(str(REF / "isp_pipeline.py"))
    finally:
        sys.path.pop(0)
        os.chdir(prev)
    if "nlm" not in data:
        raise RuntimeError("Python NLM is disabled")
    return {name: data[var] for name, var in OUTPUTS.items()}


def args_for(folder, w, h):
    return ["--config", folder / "config/config.csv", "--raw", folder / "raw/test.RAW",
            "--width", str(w), "--height", str(h)]


def verify(cli, folder, expected, tag):
    h, w = expected["out"].shape[:2]
    params = [*cli, "process", *args_for(folder, w, h)]
    dump = folder / tag
    subprocess.run([*params, "--dump-dir", dump], check=True)
    for name, array in expected.items():
        suffix, dtype = {"out": ("u8", "u1"), "bcc": ("f64", "<f8")}.get(name, ("i32", "<i4"))
        actual = np.fromfile(dump / f"{name}.{suffix}", dtype=dtype).reshape(array.shape)
        np.testing.assert_array_equal(actual, array, err_msg=f"{tag}/{folder.name}/{name}")
    # The color fusion path need not materialize GC and CCM without a callback.
    output = dump / "no-trace.yuv"
    subprocess.run([*params, "--output", output], check=True)
    if output.read_bytes() != expected["out"].tobytes():
        raise RuntimeError(f"{tag}/{folder.name}: output differs without tracing")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profiles", nargs="+", help="0 for reference, otherwise combine stage numbers")
    parser.add_argument("--target", choices=["native", "arm64"], default="native",
                        help="arm64 cross-builds and checks under QEMU, without timing")
    parser.add_argument("--scheduler", choices=["Adams2019", "Mullapudi2016"], default="Adams2019")
    parser.add_argument("--iterations", type=int, default=0, help="native 1080p benchmark iterations")
    opt = parser.parse_args()
    if opt.iterations < 0 or (opt.target != "native" and opt.iterations):
        parser.error("Timing requires native execution and a non-negative iteration count")
    for profile in opt.profiles:
        if profile != "0" and (not profile or not set(profile) <= STAGES.keys()
                               or len(profile) != len(set(profile))):
            parser.error("Use 0 or distinct digits 1..7")
    root = Path(os.environ.get("OPENISP_TMPDIR") or (SRC / "tmp"))
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="isp-compare-", dir=root))
    print(f"Outputs: {work}", flush=True)
    os.environ.update(TMPDIR=str(work), MPLCONFIGDIR=str(work / "mpl"),
                      XDG_CACHE_HOME=str(work / "cache"), PYTHONDONTWRITEBYTECODE="1")
    os.environ.setdefault("OMP_NUM_THREADS", "4")
    os.environ.setdefault("HL_NUM_THREADS", "4")
    os.environ.setdefault("ISP_TASKS_PER_THREAD", "4")
    raw = np.memmap(REF / "raw/test.RAW", mode="r", dtype="<u2", shape=(1080,1920))
    rng = np.random.default_rng(2019)
    cases = [
        inputs(work, "rggb", "gradient", raw[:34, :130]),
        inputs(work, "bggr", "mean", rng.integers(0, 1024, size=(18, 22))),
        inputs(work, "gbrg", "gradient", raw[:2, :2]),
        inputs(work, "grbg", "gradient", raw[20:36, 64:84]),
    ]
    expected = [(case, reference(case)) for case in cases]
    runner = [] if opt.target == "native" else ["qemu-aarch64", "-L", "/usr/aarch64-linux-gnu"]
    rows = []
    for profile in dict.fromkeys(opt.profiles):
        tag = f"{opt.target}-{profile}"
        print("Building", tag, flush=True)
        cli = [*runner, build(work / tag, profile, opt.target, opt.scheduler)]
        for case, truth in expected:
            verify(cli, case, truth, tag)
        print(f"{tag}: {len(cases)} cases x {len(OUTPUTS)} outputs + untraced YUV passed", flush=True)
        if opt.iterations:
            cmd = [*cli, "benchmark", *args_for(REF, 1920, 1080),
                   "--warmup", "1", "--iterations", str(opt.iterations)]
            stats = json.loads(subprocess.check_output(cmd))
            stats.update(profile=profile, machine=platform.machine(), scheduler=opt.scheduler if "7" in profile else None,
                         omp_threads=os.environ["OMP_NUM_THREADS"], hl_threads=os.environ["HL_NUM_THREADS"],
                         tasks_per_thread=os.environ["ISP_TASKS_PER_THREAD"])
            rows.append(stats)
            (work / "results.json").write_text(json.dumps(rows, indent=2))
            print(json.dumps(stats), flush=True)
    if len({s["yuv_fnv1a64"] for s in rows if "yuv_fnv1a64" in s}) > 1:
        raise RuntimeError("Full-frame output fingerprints differ")


if __name__ == "__main__":
    main()
