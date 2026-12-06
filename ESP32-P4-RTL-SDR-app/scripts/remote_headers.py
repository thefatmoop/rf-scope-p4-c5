"""Use matching remote Wi-Fi headers without injecting Wi-Fi into the bootloader."""
from pathlib import Path
Import('env')

root = Path(env['PROJECT_DIR']) / 'managed_components'
includes = [str(root / path) for path in (
    'espressif__esp_wifi_remote/idf_v5.5/include/injected',
    'espressif__esp_wifi_remote/idf_v5.5/include',
    'espressif__esp_wifi_remote/include',
    'espressif__esp_hosted/host/api/include',
    'espressif__esp_hosted/host',
)]

def matching_headers(build_env, node):
    # Normal Arduino/project sources pass through this middleware. Hybrid IDF
    # components use CMake's own include paths and bypass it; in particular the
    # bootloader must not discover remote esp_mesh.h through __has_include().
    if build_env.get('ARDUINO_LIB_COMPILE_FLAG') == 'Build':
        return node
    return build_env.Object(node, CPPPATH=includes + list(build_env.get('CPPPATH', [])))[0]

env.AddBuildMiddleware(matching_headers)
