"""Measure Tutorial 6 transient runtime after a one-rank steady solve.

    python3 tutorials/tutorial6/benchmark.py --exe ./build/opensd \
        --meshes 100 250 500 --ranks 1 --threads 1 2 --dt 0.1 --end-time 50
"""

import argparse
import csv
from itertools import product
import math
import os
from pathlib import Path
import re
import shutil
import site
from statistics import median
import subprocess
import sys
from tempfile import mkdtemp


def solver_times(log):
    # Both phases print one rank-zero MPI_Wtime and one max-rank total.
    text = log.read_text(errors="replace")
    if "No restart state found" in text or "Loaded HSlab state" not in text:
        sys.exit(f"Transient restart not confirmed. See {log}")
    execution = re.findall(r"Execution time\s*=\s*([\d.eE+-]+)", text)
    totals = re.findall(r"Total time elapsed\s*=\s*([\d.eE+-]+)", text)
    if len(execution) != 2 or len(totals) != 2 or float(execution[1]) <= 0:
        sys.exit(f"Missing or invalid solver timings. See {log}")
    return float(execution[0]), float(execution[1]), float(totals[1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("counts", nargs="*", type=int, help="Positional alternative to --ranks")
    parser.add_argument("--ranks", nargs="+", type=int)
    parser.add_argument("--meshes", nargs="+", type=int, default=[100, 250, 500])
    parser.add_argument("--threads", nargs="+", type=int, default=[1, 2])
    parser.add_argument("--dt", type=float, default=0.1)
    parser.add_argument("--end-time", type=float, default=50.0)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--exe", default=os.getenv("OPENSD_EXEC", "opensd"))
    args = parser.parse_args()
    if args.counts and args.ranks:
        parser.error("Use either positional ranks or --ranks")
    ranks = args.ranks or args.counts or [1]
    if any(n > 1 for n in ranks):
        print("Tutorial 6 contains an HSLAB. Only rank 0 computes.", file=sys.stderr)
    if min(*ranks, *args.meshes, *args.threads, args.repeats) < 1:
        parser.error("Meshes, ranks, threads and repeats must be positive")
    if not 0 < args.dt <= args.end_time < math.inf:
        parser.error("Require 0 < dt <= end-time")
    steps = args.end_time / args.dt
    if not math.isfinite(steps) or not math.isclose(steps, round(steps)):
        parser.error("end-time must be a multiple of dt")
    exe = shutil.which(args.exe)
    if not exe or not shutil.which("mpiexec"):
        parser.error("Check mpiexec on PATH and specify the solver with --exe")

    source = Path(__file__).resolve().parent
    root = Path(mkdtemp(prefix="tutorial6-", dir=Path.cwd()))
    print(f"Results: {root}", flush=True)
    env = dict(os.environ, OPENSD_EXEC=os.path.abspath(exe), OPENSD_VERBOSITY="0",
               OPENSD_TRANSIENT_OUTPUT="0",
               OPENSD_DT=str(args.dt), OPENSD_END_TIME=str(args.end_time),
               OPENBLAS_NUM_THREADS="1", MKL_NUM_THREADS="1")
    # The solver embeds Python and doesn't automatically activate our venv.
    paths = [str(source.parents[1]), *site.getsitepackages()]
    if env.get("PYTHONPATH"):
        paths.append(env["PYTHONPATH"])
    env["PYTHONPATH"] = os.pathsep.join(paths)

    # Include the serial reference for every mesh, even for hybrid-only requests.
    cases = sorted(set(product(ranks, args.threads)) | {(1, 1)})
    columns = ["mesh", "dt", "end_time", "transient_ranks", "threads_per_rank"]
    with (root / "benchmark.csv").open("w", newline="") as raw, \
            (root / "summary.csv").open("w", newline="") as summary:
        writer = csv.writer(raw)
        report = csv.writer(summary)
        writer.writerow(columns + ["trial", "steady_s", "transient_s", "transient_total_elapsed_s"])
        report.writerow(columns + ["trials", "median_transient_s", "speedup", "efficiency_pct"])
        for mesh in sorted(set(args.meshes)):
            samples = {case: [] for case in cases}
            for trial, (n, threads) in product(range(1, args.repeats + 1), cases):
                work = root / f"mesh-{mesh}-ranks-{n}-threads-{threads}-trial-{trial}"
                work.mkdir()
                shutil.copy(source / "scripts.py", work)
                log = work / "solver.log"
                env.update(OPENSD_MESH=str(mesh), OPENSD_MPI_RANKS=str(n),
                           OPENSD_THREADS=str(threads), OMP_NUM_THREADS=str(threads))
                print(work.name, flush=True)
                with log.open("w") as output:
                    result = subprocess.run(
                        [sys.executable, source / "tutorial.py"], cwd=work,
                        env=env, stdout=output, stderr=subprocess.STDOUT)
                if result.returncode:
                    sys.exit(f"Trial failed. See {log}")
                times = solver_times(log)
                samples[n, threads].append(times[1])
                writer.writerow([mesh, args.dt, args.end_time, n, threads, trial, *times])
                raw.flush()

            baseline = median(samples[1, 1])
            print("Mesh  Ranks  Threads  Median transient  Speedup  Efficiency")
            for (n, threads), runs in samples.items():
                elapsed = median(runs)
                speedup = baseline / elapsed
                efficiency = 100 * speedup / (n * threads)
                report.writerow([mesh, args.dt, args.end_time, n, threads, len(runs),
                                 elapsed, speedup, efficiency])
                print(f"{mesh:4} {n:6} {threads:8} {elapsed:14.4f} s  {speedup:6.2f}x  {efficiency:8.1f}%")
            summary.flush()


if __name__ == "__main__":
    main()
