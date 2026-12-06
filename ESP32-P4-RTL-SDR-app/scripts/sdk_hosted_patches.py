#!/usr/bin/env python3
"""Restore version-checked AP lifecycle and SDIO fairness fixes in SDK builds.

Default invocation only checks applicability. --apply is intentionally explicit.
No framework archives, packages or PlatformIO configuration are modified here.
"""
from pathlib import Path
import argparse
import re

PROJECT = Path(__file__).resolve().parents[1]
SDIO_PATCH = PROJECT / 'scripts/patches/esp_hosted-2.12.13-sdio-bus-handoff.patch'
SDIO_RX_RETRY_PATCH = PROJECT / 'scripts/patches/esp_hosted-2.12.13-sdio-rx-retry.patch'
RPC_PATH = Path('host/drivers/rpc/wrap/rpc_wrap.c')
SDIO_PATH = Path('host/drivers/transport/sdio/sdio_drv.c')


def replace_once(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f'{label}: expected exactly one original context; review dependency')
    return text.replace(old, new, 1)


def patch_rpc(text):
    """Original Oct18 scripts/patch_hosted.cmake behavior, with strict contexts."""
    if 'rf_hosted_lifecycle_fix_version' in text:
        if (text.count('int rf_hosted_lifecycle_fix_version(void) { return 1; }') != 1 or
                'static volatile bool softap_started = false;' not in text or
                '\tstatic bool softap_started = false;' in text or
                not re.search(r'softap_started = false;\s*return rpc_slaveif_start', text)):
            raise ValueError('RPC lifecycle marker exists without its complete correction')
        return text
    text = replace_once(text, 'static volatile bool netif_connected = false;',
        'static volatile bool netif_connected = false;\n'
        'static volatile bool softap_started = false;\n'
        'int rf_hosted_lifecycle_fix_version(void);\n'
        'int rf_hosted_lifecycle_fix_version(void) { return 1; }', 'RPC global state')
    text = replace_once(text, '\tstatic bool softap_started = false;\n', '', 'RPC local state')
    return replace_once(text, '\tnetif_connected = false;\n\treturn rpc_slaveif_start();',
        '\tnetif_connected = false;\n'
        '\t/* AP STOP may be discarded with the old transport. */\n'
        '\tsoftap_started = false;\n\treturn rpc_slaveif_start();', 'RPC transport restart')


def apply_context_patch(text, patch):
    """Apply every unified hunk using unique exact context; never fuzzy matching."""
    chunks = re.split(r'^@@[^\n]*\n', patch, flags=re.MULTILINE)[1:]
    if not chunks:
        raise ValueError('SDIO patch contains no hunks')
    for number, chunk in enumerate(chunks, 1):
        lines = chunk.splitlines(keepends=True)
        old = ''.join(line[1:] for line in lines if line.startswith((' ', '-')))
        new = ''.join(line[1:] for line in lines if line.startswith((' ', '+')))
        text = replace_once(text, old, new, f'SDIO hunk {number}')
    return text


def validate_sdio(text):
    required = ('static void sdio_bus_take(int side)',
                '#define SDIO_DRV_LOCK()    sdio_bus_take(SDIO_SIDE_RX);',
                '#define SDIO_DRV_LOCK_TX() sdio_bus_take(SDIO_SIDE_TX);',
                'sdio_bus_turn[side] = xSemaphoreCreateBinary();',
                'vSemaphoreDelete(sdio_bus_turn[side]);',
                'int rf_sdio_handoff_fix_version(void) { return 1; }')
    if any(text.count(token) != 1 for token in required):
        raise ValueError('Incomplete or unexpected SDIO handoff implementation')
    if text.count('\t\tSDIO_DRV_LOCK_TX();') != 1:
        raise ValueError('Only the SDIO write task may use the TX lock')
    if '#define SDIO_DRV_LOCK()   g_h.funcs->_h_lock_mutex' in text:
        raise ValueError('Old SDIO lock definition remains')


def patch_sdio(text):
    if 'sdio_bus_take' not in text:
        text = apply_context_patch(text, SDIO_PATCH.read_text(encoding='utf-8'))
    validate_sdio(text)
    if 'rx_alloc_pending' not in text:
        text = apply_context_patch(text, SDIO_RX_RETRY_PATCH.read_text(encoding='utf-8'))
    required = ('bool rx_alloc_pending = false;',
                'if (!(BIT(SDIO_INT_NEW_PACKET) & interrupts) && !rx_alloc_pending)',
                '\t\t\trx_alloc_pending = true;\n\t\t\tpending = true;',
                '\t\trx_alloc_pending = false;\n\t\tdata_left = len_from_slave;')
    if any(text.count(token) != 1 for token in required):
        raise ValueError('Incomplete or unexpected SDIO allocation retry correction')
    return text


def prepare(hosted):
    manifest = (hosted / 'idf_component.yml').read_text(encoding='utf-8')
    if not re.search(r'^version:\s*[\'"]?2\.12\.13[\'"]?\s*$', manifest, re.MULTILINE):
        raise ValueError('Expected esp_hosted 2.12.13; do not apply to another version blindly')
    updates = []
    # Compute and validate BOTH results before allowing either file to change.
    for relative, operation in ((RPC_PATH, patch_rpc), (SDIO_PATH, patch_sdio)):
        path = hosted / relative
        original = path.read_text(encoding='utf-8')
        patched = operation(original)
        if operation(patched) != patched:
            raise ValueError(f'{relative}: correction is not idempotent')
        updates.append((path, original, patched))
    return updates


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--hosted-root', type=Path,
                        default=PROJECT / 'managed_components/espressif__esp_hosted')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--apply', action='store_true')
    mode.add_argument('--verify', action='store_true', help='fail if a correction is absent')
    args = parser.parse_args()
    updates = prepare(args.hosted_root.resolve())
    missing = 0
    for path, original, patched in updates:
        changed = original != patched
        missing += changed
        if changed and args.apply:
            # Preserve the source's line ending convention on Windows as well.
            newline = '\r\n' if b'\r\n' in path.read_bytes() else '\n'
            with path.open('w', encoding='utf-8', newline=newline) as output:
                output.write(patched)
        state = 'applied' if changed and args.apply else 'needs patch' if changed else 'verified'
        print(f'Hosted {path.name}: {state}')
    return 2 if args.verify and missing else 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as error:
        raise SystemExit(f'Hosted SDK patch error: {error}')
