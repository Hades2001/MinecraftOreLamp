"""Compile feature branches against the existing ESP-IDF build commands.
Run idf.py build first. Does not replace the normal build artifacts.
"""
import json
import shlex
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
commands = json.loads((root / 'build/compile_commands.json').read_text())
variants = {
    'host': [],
    'softap': ['MAKERHUB_WIFI_MODE=1', 'MAKERHUB_SOFTAP_IDLE_MS=0'],
    'softap_idle': ['MAKERHUB_WIFI_MODE=1'],
    'wifi_disabled': ['MAKERHUB_WIFI_ENABLED=0'],
    'no_scan': ['MAKERHUB_WIFI_SCAN_ENABLED=0'],
    'no_ntp': ['MAKERHUB_NTP_ENABLED=0'],
    'disabled': ['MAKERHUB_WIFI_ENABLED=0', 'MAKERHUB_NTP_ENABLED=0'],
}
with tempfile.TemporaryDirectory(prefix='ore-variants-') as tmp:
    for name, defines in variants.items():
        for source in ('makerhub.c', 'minecraft_ore_lamp.c', 'ore_tap.c', 'ryzobee.c'):
            entry = next(item for item in commands if Path(item['file']).name == source)
            cmd = shlex.split(entry['command'])
            cmd[cmd.index('-o') + 1] = str(Path(tmp) / f'{name}-{source}.o')
            cmd[1:1] = ['-Werror'] + ['-D' + define for define in defines]
            subprocess.run(cmd, cwd=entry['directory'], check=True)
        print(f'{name}: PASS')
