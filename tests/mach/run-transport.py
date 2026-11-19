"""Run an assertion-enabled kernel regression against a completed Ninja build."""
from pathlib import Path
import shlex
import subprocess
import sys

build = Path(sys.argv[1]).resolve()
output = Path(sys.argv[2]).resolve()
output.mkdir(parents=True, exist_ok=True)
repo = Path(__file__).resolve().parents[2]
commands = subprocess.check_output(
    ['ninja', '-t', 'commands', 'ilemu'], cwd=build, text=True).splitlines()
source = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else repo / 'tests/mach/receive_transport.cpp'
name = source.stem
compile_args = shlex.split(next(line for line in commands
    if ' -c ' in line and '/src/kernel/clock.cpp' in line))
for flag, path in [('-o', output / (name + '.o')),
                   ('-c', source),
                   ('-MF', output / (name + '.d')),
                   ('-MT', output / (name + '.o'))]:
    compile_args[compile_args.index(flag) + 1] = str(path)
compile_args.extend(['-I' + str(repo / 'src/kernel'), '-UNDEBUG', '-fno-access-control'])
subprocess.run(compile_args, cwd=build, check=True)
link_args = shlex.split(commands[-1])[2:-2]
link_args = [arg for arg in link_args
             if not arg.endswith('.cpp.o') and not arg.startswith('-Wl,--dependency-file')]
link_args[link_args.index('-o') + 1] = str(output / name)
link_args.insert(1, str(output / (name + '.o')))
subprocess.run(link_args, cwd=build, check=True)
subprocess.run([str(output / name)], cwd=repo, check=True)
