"""Pre-script: register the project-owned SDK CMake injection without package edits."""
from pathlib import Path
import shlex
Import('env')

# Keep compiler-generated __FILE__ strings useful without embedding a builder's
# home directory in downloadable firmware.
for variable, label in (('PROJECT_PACKAGES_DIR', 'packages'), ('PROJECT_DIR', 'rf-scope')):
    directory = Path(env.subst('$' + variable)).resolve().as_posix()
    env.Append(BUILD_FLAGS=[f'"-ffile-prefix-map={directory}={label}"'])

hook = (Path(env['PROJECT_DIR']) / 'scripts/sdk_patch_hook.cmake').resolve().as_posix()
board = env.BoardConfig()
arguments = shlex.split(board.get('build.cmake_extra_args', ''))
setting = '-DCMAKE_PROJECT_INCLUDE=' + hook
if setting not in arguments:
    arguments.append(setting)
board.update('build.cmake_extra_args', shlex.join(arguments))
