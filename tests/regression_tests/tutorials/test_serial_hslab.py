"""Exercise the MPI execution policy with and without Tutorial 6's wall."""

import os
from pathlib import Path
import shutil
import site
import subprocess
import sys

import pytest


@pytest.mark.skipif(not os.getenv("OPENSD_EXEC"), reason="Set OPENSD_EXEC for MPI tests")
def test_serial_hslab(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[3]
    tutorial = root / "tutorials" / "tutorial6"
    exe = shutil.which(os.environ["OPENSD_EXEC"])
    assert exe
    monkeypatch.setenv("OPENSD_EXEC", str(Path(exe).resolve()))
    monkeypatch.setenv("PYTHONPATH", os.pathsep.join(
        [str(root), str(tutorial), *site.getsitepackages(), os.getenv("PYTHONPATH", "")]))
    for name, value in dict(OPENSD_MESH=20, OPENSD_DT=1, OPENSD_END_TIME=2,
                            OPENSD_THREADS=1, OPENSD_TRANSIENT_OUTPUT=1,
                            OPENSD_VERBOSITY=0, OPENBLAS_NUM_THREADS=1).items():
        monkeypatch.setenv(name, str(value))

    def run(name, ranks):
        work = tmp_path / name
        work.mkdir()
        shutil.copy(tutorial / "scripts.py", work)
        monkeypatch.setenv("OPENSD_MPI_RANKS", str(ranks))
        script = tutorial / "tutorial.py"
        if name == "fluid":
            # Omit the wall before generating both geometry and initial guesses.
            source = script.read_text()
            script = work / "fluid.py"
            script.write_text(source.replace("[circuit1,circuit2,hslab1]", "[circuit1,circuit2]"))
        subprocess.run([sys.executable, script], cwd=work, check=True, timeout=90)
        return work

    reference = run("serial", 1)
    coupled = run("coupled", 4)
    assert (coupled / "output.res").read_bytes() == (reference / "output.res").read_bytes()
    assert not list(coupled.glob("partition_c*_rank_1.txt"))

    fluid = run("fluid", 4)
    assert list(fluid.glob("partition_c*_rank_1.txt"))
