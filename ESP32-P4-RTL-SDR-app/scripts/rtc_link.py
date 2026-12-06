"""Link custom SDK peer components omitted by Arduino's fixed library list."""
from pathlib import Path
Import('env')

sdk = Path(env.PioPlatform().get_package_dir('framework-arduinoespressif32-libs'))
project = Path(env['PROJECT_DIR'])
chip = env.BoardConfig().get('build.mcu', 'esp32p4')
# The custom-IDF build installs component archives into the Arduino SDK. Its
# generated fixed LIBS list does not include newly added components, nor the
# peer component's transitive prebuilt core. Keep all three in the normal
# PlatformIO static-library group so circular peer/DTLS/SRTP references resolve.
archives = [
    sdk / chip / 'lib' / 'libespressif__esp_peer.a',
    project / 'managed_components' / 'espressif__esp_peer' / 'libs' / chip / 'libpeer_default.a',
    sdk / chip / 'lib' / 'libespressif__esp_libsrtp.a',
]
env.AppendUnique(LIBS=[env.File(str(path)) for path in archives])
env.AppendUnique(LINKFLAGS=[f'-Wl,--wrap={name}' for name in (
    'agent_send', 'agent_send_high_priority', 'agent_send_to_port',
    'dtls_srtp_encrypt_rtp_packet', 'lwip_sendto',
)])
