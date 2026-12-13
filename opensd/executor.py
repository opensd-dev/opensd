from numbers import Integral
import os
from pathlib import Path
import shutil
import subprocess
import sys

def _process_CLI_arguments(opensd_exec='opensd', mpi_args=None, petsc_args = None, threads = None):
    """Converts user-readable flags in to command-line arguments to be run with
    the OpenSD executable via subprocess.

    Parameters
    ----------
    opensd_exec : str, optional
        Path to OpenMC executable. Defaults to 'opensd'.
    mpi_args : list of str, optional
        MPI execute command and any additional MPI arguments to pass,
        e.g., ['mpiexec', '-n', '8'].
    threads : int, optional
        Number of OpenMP threads. If OpenSD is compiled with OpenMP threading
        enabled, the default is implementation-dependent but is usually equal
        to the number of hardware threads available (or a value set by the
        :envvar:`OMP_NUM_THREADS` environment variable).

    Returns
    -------
    args : Iterable of str
        The runtime flags converted to CLI arguments of the OpenSD executable

    """

    args = [opensd_exec]

    if mpi_args is not None:
        args = mpi_args + args

    if petsc_args is not None:
        args += petsc_args

    if isinstance(threads, Integral) and threads > 0:
        args += ['-s', str(threads)]

    return args

def _run(args, output, cwd, opensd_exec='opensd'):
    env = os.environ.copy()
    python_paths = [os.path.abspath(cwd)]
    # CMake builds bindings beside the solver and installs them under its prefix.
    exec_dir = Path(shutil.which(opensd_exec) or opensd_exec).resolve().parent
    python_paths.append(str(exec_dir))
    if exec_dir.name == "bin":
        version = f"python{sys.version_info.major}.{sys.version_info.minor}"
        site_dir = exec_dir.parent / "lib" / version / "site-packages"
        if (site_dir / "bindings.so").is_file():
            python_paths.append(str(site_dir))
    existing_pythonpath = env.get('PYTHONPATH')
    if existing_pythonpath:
        python_paths.append(existing_pythonpath)
    env['PYTHONPATH'] = os.pathsep.join(python_paths)

    # Launch a subprocess
    p = subprocess.Popen(args, cwd=cwd, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, universal_newlines=True,
                         env=env)

    # Capture and re-print OpenSD output in real-time
    lines = []
    while True:
        # If OpenSD is finished, break loop
        line = p.stdout.readline()
        if not line and p.poll() is not None:
            break

        lines.append(line)
        if output:
            # If user requested output, print to screen
            print(line, end='')

    if p.returncode != 0:
        output_text = ''.join(lines)
        if 'ERROR: ' in output_text:
            _, _, error_msg = output_text.partition('ERROR: ')
        elif 'what()' in output_text:
            _, _, error_msg = output_text.partition('what(): ')
        else:
            error_msg = 'OpenSD aborted unexpectedly.'
        error_msg = ' '.join(error_msg.split())

        raise RuntimeError(error_msg)

def run(output=True, cwd='.', opensd_exec='opensd', mpi_args=None, petsc_args=None, threads=None):
    """Run an OpenSD simulation.

    Parameters
    ----------
    output : bool
        Capture OpenMC output from standard out
    cwd : str, optional
        Path to working directory to run in. Defaults to the current working
        directory.
    opensd_exec : str, optional
        Path to OpenSD executable. Defaults to 'opensd'.
    mpi_args : list of str, optional
        MPI execute command and any additional MPI arguments to pass, e.g.,
        ['mpiexec', '-n', '8'].
    threads : int, optional
        Number of OpenMP threads. If OpenSD is compiled with OpenMP threading
        enabled, the default is implementation-dependent but is usually equal to
        the number of hardware threads available (or a value set by the
        :envvar:`OMP_NUM_THREADS` environment variable).

    Raises
    ------
    RuntimeError
        If the `opensd` executable returns a non-zero status

    """
    args = _process_CLI_arguments(opensd_exec=opensd_exec, mpi_args=mpi_args, petsc_args=petsc_args, threads=threads)

    _run(args, output, cwd, opensd_exec=opensd_exec)
