"""Run and control the AMD-render / NVIDIA-output display relay.

Installed by install.py as /Library/NullMoth/amd-relay/manage-display-relay.py.
Every pin comes from installed.json, written once by the installer from one build;
nothing here is tied to an earlier local revision."""
from pathlib import Path
import hashlib
import json
import os
import plistlib
import re
import subprocess
import sys
import time

BASE = Path('/Library/NullMoth/amd-relay')
LABEL = 'com.nullmoth.amd-display-relay'
PLIST = Path('/Library/LaunchDaemons') / (LABEL + '.plist')
CONFIG = Path('/Library/GPUBundles/nvmtl/nvrm610.conf')
REPORT = Path('/Library/NullMoth/display-relay-last-run.json')
ENVIRONMENT = dict(NYXT_RELAY_REALTIME='1', NYXT_RELAY_DEFER_LATCH='1', NVWAIT_SHORT_SLEEP='1')

def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def run(args, check=False):
    return subprocess.run([str(a) for a in args], capture_output=True, text=True, check=check, timeout=30)

def trusted(path, digest):
    path = Path(path)
    for node in (path, *path.parents):
        assert not node.is_symlink(), 'Symlink refused: ' + str(node)
        st = node.stat()
        assert st.st_uid == 0 and not st.st_mode & 0o022, 'Not root-owned or writable by others: ' + str(node)
    assert sha(path) == digest, 'Hash mismatch: ' + str(path)

def installed():
    path = BASE / 'installed.json'
    for node in (path, *path.parents):
        assert not node.is_symlink(), 'Symlink refused: ' + str(node)
        st = node.stat()
        assert st.st_uid == 0 and not st.st_mode & 0o022, 'Not root-owned or writable by others: ' + str(node)
    return json.loads(path.read_text())

def loaded_extensions():
    return run(['/usr/bin/kmutil', 'showloaded', '--list-only'], check=True).stdout

def check(state):
    for name, digest in state['files'].items():
        trusted(name, digest)
    text = loaded_extensions()
    for bundle, row in state['loaded'].items():
        wanted = re.escape(bundle) + r' \(' + re.escape(row['version']) + r'\) ' + re.escape(row['uuid'])
        assert re.search(wanted, text), 'Loaded ' + bundle + ' is not the installed build; restart after installing'
    profile = plistlib.loads(PLIST.read_bytes())
    assert profile['Label'] == LABEL
    assert profile['ProgramArguments'] == ['/usr/bin/python3', str(BASE / 'manage-display-relay.py'), 'run']
    assert profile['EnvironmentVariables'] == ENVIRONMENT
    assert profile['RunAtLoad'] is True and profile['KeepAlive'] == {'SuccessfulExit': False}
    assert 'Program' not in profile

def service_loaded():
    return run(['/bin/launchctl', 'print', 'system/' + LABEL]).returncode == 0

def kernel_mode():
    result = run(['/usr/sbin/sysctl', '-n', 'debug.nvaccel_relay_mode'])
    return int(result.stdout.strip()) if result.returncode == 0 else None

def atom(path, data, mode=0o644):
    pending = path.with_name('.' + path.name + '.relay-pending')
    assert not pending.exists() and not pending.is_symlink(), str(pending)
    fd = os.open(pending, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.chown(pending, 0, 0)
        os.chmod(pending, mode)
        os.replace(pending, path)
    finally:
        if pending.exists():
            pending.unlink()

def set_config(state, name):
    """name: 'active' (performance state held while the helper runs) or 'original'."""
    current = sha(CONFIG)
    if current == state['config'][name]:
        return
    other = 'original' if name == 'active' else 'active'
    assert current == state['config'][other], 'nvrm610.conf was changed independently; left untouched'
    source = BASE / (name + '-nvrm610.conf')
    trusted(source, state['config'][name])
    atom(CONFIG, source.read_bytes())

def start(state):
    check(state)
    run(['/bin/launchctl', 'enable', 'system/' + LABEL], check=True)
    if not service_loaded():
        set_config(state, 'active')
        run(['/bin/launchctl', 'bootstrap', 'system', PLIST], check=True)

def stop(state):
    run(['/bin/launchctl', 'disable', 'system/' + LABEL], check=True)
    if service_loaded():
        # bootout may answer "in progress" while the helper drains and writes its report.
        run(['/bin/launchctl', 'bootout', 'system/' + LABEL])
    deadline = time.monotonic() + 20
    while (service_loaded() or kernel_mode() not in (None, 0)) and time.monotonic() < deadline:
        time.sleep(.1)
    assert not service_loaded(), 'Service did not unload; inspect before changing anything else'
    assert kernel_mode() in (None, 0), 'Bridge did not stop; inspect before changing anything else'
    if run(['/usr/sbin/sysctl', '-n', 'debug.nvrmfb_flip_latch']).returncode == 0:
        run(['/usr/sbin/sysctl', '-w', 'debug.nvrmfb_flip_latch=1'], check=True)
    set_config(state, 'original')

def main():
    assert os.geteuid() == 0, 'Run with sudo'
    action = sys.argv[1] if len(sys.argv) == 2 else 'status'
    state = installed()
    if action == 'run':
        # launchd runs this at every boot and restart. exec keeps the nvmtltest
        # basename the NVIDIA plugin selects on, the PID and signal delivery.
        check(state)
        assert sha(CONFIG) == state['config']['active'], 'nvrm610.conf is not the active configuration'
        helper = str(BASE / 'nvmtltest')
        os.execv(helper, [helper, '0', str(REPORT)])
    elif action == 'start':
        start(state)
        print('Display relay enabled.')
    elif action == 'stop':
        stop(state)
        print('Display relay stopped; CPU copy path and original power configuration restored.')
    elif action == 'status':
        print(json.dumps(dict(service_loaded=service_loaded(), relay_mode=kernel_mode(), revision=state.get('revision'))))
    else:
        raise SystemExit('Expected run/start/stop/status')

if __name__ == '__main__':
    main()
