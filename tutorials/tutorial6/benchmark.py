"""Benchmark Tutorial 6 with one thread per MPI rank. Run from the repo root:

    python3 tutorials/tutorial6/benchmark.py 1 2 4 --repeats 3
"""

import argparse
import csv
import os
from pathlib import Path
import shutil
import site
from statistics import median
import subprocess
import sys
from tempfile import mkdtemp


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ranks", nargs="+", type=int, help="MPI ranks (1 always included)")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--exe", default=os.getenv("OPENSD_EXEC", "opensd"))
    args = parser.parse_args()
    if min(args.ranks) < 1 or args.repeats < 1:
        parser.error("Ranks and repeats must be positive")
    exe = shutil.which(args.exe)
    if not exe or not shutil.which("mpiexec"):
        parser.error("Check mpiexec on PATH and specify the solver with --exe")

    source = Path(__file__).resolve().parent
    root = Path(mkdtemp(prefix="tutorial6-", dir=Path.cwd()))
    print(f"Results: {root}", flush=True)
    env = dict(os.environ, OPENSD_EXEC=os.path.abspath(exe), OMP_NUM_THREADS="1",
               OPENBLAS_NUM_THREADS="1", MKL_NUM_THREADS="1")
    # The solver embeds Python and doesn't automatically activate our venv.
    paths = [str(source.parents[1]), *site.getsitepackages()]
    if env.get("PYTHONPATH"):
        paths.append(env["PYTHONPATH"])
    env["PYTHONPATH"] = os.pathsep.join(paths)
    ranks = sorted(set(args.ranks) | {1})
    samples = {n: [] for n in ranks}
    phases = ("steady", "transient", "total")
    with (root / "benchmark.csv").open("w", newline="") as raw:
        writer = csv.writer(raw)
        writer.writerow(["ranks", "trial", "steady_s", "transient_s", "total_s"])
        for trial in range(1, args.repeats + 1):
            for n in ranks:
                # Only the two phases of a single trial share restart files.
                work = root / f"ranks-{n}-trial-{trial}"
                work.mkdir()
                shutil.copy(source / "scripts.py", work)
                log = work / "solver.log"
                env.update(OPENSD_MPI_RANKS=str(n), OPENSD_TIMINGS="times.csv")
                print(f"Trial {trial}, {n} ranks", flush=True)
                with log.open("w") as output:
                    result = subprocess.run(
                        [sys.executable, source / "tutorial.py"], cwd=work,
                        env=env, stdout=output, stderr=subprocess.STDOUT)
                if result.returncode:
                    sys.exit(f"Trial failed. See {log}")
                steady, transient = map(float, (work / "times.csv").read_text().split(","))
                times = (steady, transient, steady + transient)
                samples[n].append(times)
                writer.writerow([n, trial, *times])
                raw.flush()

    with (root / "summary.csv").open("w", newline="") as summary:
        writer = csv.writer(summary)
        writer.writerow(["ranks", "phase", "median_s", "speedup", "efficiency_pct"])
        for n in ranks:
            for phase, baseline, runs in zip(phases, zip(*samples[1]), zip(*samples[n])):
                elapsed = median(runs)
                speedup = median(baseline) / elapsed
                efficiency = 100 * speedup / n
                writer.writerow([n, phase, elapsed, speedup, efficiency])
                print(f"{n:3} {phase:10} {elapsed:9.3f} s  {speedup:6.2f}x  {efficiency:6.1f}%")


if __name__ == "__main__":
    main()
