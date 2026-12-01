"""Install one build of the AMD-render / NVIDIA-output display relay, or remove it.

Run from the build output directory of amd-relay/build.sh:
    sudo python3 install.py            install; a restart is required afterwards
    sudo python3 install.py --replace-local-service
                                       the same, on a machine that already runs an earlier local
                                       relay service; that service keeps running until the restart
    sudo python3 install.py --uninstall  (also installed as /Library/NullMoth/amd-relay/install.py)
    python3 install.py --check         read-only preflight, no root needed

Expects the upstream NullMoth 3.1 package already installed and the AMD integrated
GPU already working. Replaces NVAccel and NVRMFB, rebuilds the auxiliary kernel
collection, sets the Metal device policy and installs the boot service. EFI, boot
arguments, SIP and PAT are never touched. Everything replaced is backed up first and
restored if any step fails."""
from pathlib import Path
import argparse
import datetime
import hashlib
import json
import os
import plistlib
import re
import shutil
import stat
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
BASE = Path('/Library/NullMoth/amd-relay')
EXT = Path('/Library/Extensions')
KC = Path('/Library/KernelCollections/AuxiliaryKernelExtensions.kc')
POLICY = Path('/Library/GPUBundles/nvmtl-allow.txt')
CONFIG = Path('/Library/GPUBundles/nvmtl/nvrm610.conf')
LABEL = 'com.nullmoth.amd-display-relay'
PLIST = Path('/Library/LaunchDaemons') / (LABEL + '.plist')
BOOST = b'\n# AMD rendering / NVIDIA display transfer: one boost for the helper context lifetime.\nNVRM_610_BOOST=hold\n'
KEXTS = {'NVAccel': 'com.nullmoth.NVAccel', 'NVRMFB': 'com.nullmoth.NVRMFB'}
UNCHANGED = ['NVRM', 'NVRMAGDC']

def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()

def run(args):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True, timeout=300)
    if result.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + result.stdout + result.stderr)
    return result.stdout

def entries(path):
    out = run(['/usr/bin/kmutil', 'inspect', '-a', 'x86_64', '-A', path, '--show-kext-uuids'])
    result = {}
    for line in out.splitlines():
        cols = line.split('\t')
        if len(cols) == 4 and re.fullmatch(r'[A-Za-z0-9_-]+\.[A-Za-z0-9_.-]+', cols[0]):
            assert cols[0] not in result, 'Duplicate collection entry: ' + cols[0]
            result[cols[0]] = dict(version=cols[1], path=cols[2], uuid=cols[3].strip('()').upper())
    return result

def link(rows, output, replace=None):
    args = ['/usr/bin/kmutil', 'create', '--new', 'aux', '--arch', 'x86_64', '--explicit-only',
            '--boot-path', '/System/Library/KernelCollections/BootKernelExtensions.kc',
            '--system-path', '/System/Library/KernelCollections/SystemKernelExtensions.kc',
            '--auxiliary-path', output, '--allow-missing-kdk', '--no-authorization']
    for name, row in rows.items():
        args += ['--bundle-path', (replace or {}).get(name, row['path'])]
    run(args)

def atom(path, data, mode=None):
    path = Path(path)
    assert not path.is_symlink(), 'Symlink refused: ' + str(path)
    if mode is None:
        mode = stat.S_IMODE(path.stat().st_mode) if path.exists() else 0o644
    fd, name = tempfile.mkstemp(dir=path.parent, prefix='.' + path.name + '.amd-relay-')
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
            os.fchown(stream.fileno(), 0, 0)
            os.fchmod(stream.fileno(), mode)
        os.replace(name, path)
    finally:
        if os.path.exists(name):
            os.unlink(name)

def service_loaded():
    return subprocess.run(['/bin/launchctl', 'print', 'system/' + LABEL], capture_output=True).returncode == 0

def preflight(manifest, replace_local=False):
    """Read-only. Returns the current collection entries."""
    built = manifest['built']
    assert manifest['schema'] == 1
    assert run(['/usr/bin/uname', '-m']).strip() == 'x86_64', 'x86_64 only'
    binaries = {'kexts/NVAccel.kext/Contents/MacOS/NVAccel': built['NVAccel']['sha256'],
                'kexts/NVAccel.kext/Contents/Info.plist': built['NVAccel']['infoSha256'],
                'kexts/NVRMFB.kext/Contents/MacOS/NVRMFB': built['NVRMFB']['sha256'],
                'kexts/NVRMFB.kext/Contents/Info.plist': built['NVRMFB']['infoSha256'],
                'helper/nvmtltest': built['helper']['sha256'], 'helper/libnvwait_probe.dylib': built['probe']['sha256'],
                'manage-display-relay.py': built['manager']['sha256'], 'nvmtl-allow.txt': built['policy']['sha256'],
                'recover.sh': built['recovery']['sha256']}
    for name, digest in binaries.items():
        assert sha(HERE / name) == digest, 'Build output changed since it was built: ' + name
    for name, digest in manifest['requiredUpstream'].items():
        assert Path(name).is_file(), 'Upstream NullMoth 3.1 file missing: ' + name
        assert sha(name) == digest, 'Not the upstream 3.1 build this helper is pinned to: ' + name
    for name in [*KEXTS, *UNCHANGED]:
        assert (EXT / (name + '.kext') / 'Contents/MacOS' / name).is_file(), 'Upstream NullMoth kext missing: ' + name
    assert CONFIG.is_file() and KC.is_file(), 'Upstream NullMoth installation incomplete'
    assert not BASE.exists(), 'Already installed at ' + str(BASE) + '; run install.py --uninstall first'
    if replace_local:
        assert PLIST.is_file() and not PLIST.is_symlink() and plistlib.loads(PLIST.read_bytes()).get('Label') == LABEL, \
            'No earlier local relay service to replace'
    else:
        assert not PLIST.exists() and not service_loaded(), \
            'A display relay service from an earlier local installation exists; use --replace-local-service'
    current = entries(KC)
    for bundle in KEXTS.values():
        assert bundle in current, bundle + ' is not in the auxiliary kernel collection'
    return current

def install(replace_local=False):
    manifest = json.loads((HERE / 'manifest.json').read_text())
    built = manifest['built']
    before = preflight(manifest, replace_local)
    expected = {name: dict(row) for name, row in before.items()}
    for name, bundle in KEXTS.items():
        expected[bundle].update(version=built[name]['version'], uuid=built[name]['uuid'])
    # Offline link in a root-owned scratch directory before any installed file changes.
    with tempfile.TemporaryDirectory(dir='/private/tmp', prefix='amd-relay-link-') as temp:
        temp = Path(temp)
        temp.chmod(0o755)
        replace = {}
        for name, bundle in KEXTS.items():
            shutil.copytree(HERE / 'kexts' / (name + '.kext'), temp / (name + '.kext'))
            replace[bundle] = temp / (name + '.kext')
        for path in temp.rglob('*'):
            os.chown(path, 0, 0)
            os.chmod(path, 0o755 if path.is_dir() or path.name in KEXTS else 0o644)
        link(before, temp / 'test.kc', replace)
        offline = {name: dict(row) for name, row in expected.items()}
        for bundle, path in replace.items():
            offline[bundle]['path'] = str(path)
        assert entries(temp / 'test.kc') == offline, 'Offline link selected different drivers or UUIDs'
    BASE.mkdir(mode=0o755)
    backup = BASE / 'backup'
    backup.mkdir(mode=0o700)
    targets = {}
    for name in KEXTS:
        targets[name + '-binary'] = EXT / (name + '.kext') / 'Contents/MacOS' / name
        targets[name + '-info'] = EXT / (name + '.kext') / 'Contents/Info.plist'
    targets.update(collection=KC, config=CONFIG, policy=POLICY, service=PLIST)
    record = dict(targets={}, absent=[])
    for key, path in targets.items():
        if path.exists():
            assert path.is_file() and not path.is_symlink(), 'Unexpected target: ' + str(path)
            shutil.copyfile(path, backup / key)
            record['targets'][key] = dict(path=str(path), sha256=sha(backup / key), mode=stat.S_IMODE(path.stat().st_mode))
            assert record['targets'][key]['sha256'] == sha(path)
        else:
            record['absent'].append(dict(key=key, path=str(path)))
    (backup / 'record.json').write_text(json.dumps(record, indent=2))
    # A second copy and a plain list, so the offline script can check and restore with cp and cmp alone.
    mirror = BASE / 'backup-mirror'
    mirror.mkdir(mode=0o700)
    for key in record['targets']:
        shutil.copyfile(backup / key, mirror / key)
    (backup / 'restore.list').write_text(''.join(key + '\t' + row['path'] + '\n' for key, row in record['targets'].items()))
    (backup / 'remove.list').write_text(''.join(row['path'] + '\n' for row in record['absent']))
    atom(BASE / 'recover.sh', (HERE / 'recover.sh').read_bytes(), 0o755)
    changed = []
    def write(key, data, mode=None):
        changed.append(key)
        atom(targets[key], data, mode)
    try:
        for name in KEXTS:
            write(name + '-binary', (HERE / 'kexts' / (name + '.kext') / 'Contents/MacOS' / name).read_bytes())
            write(name + '-info', (HERE / 'kexts' / (name + '.kext') / 'Contents/Info.plist').read_bytes())
        link(before, BASE / 'new.kc')
        assert entries(BASE / 'new.kc') == expected, 'New collection changed another driver or lost one'
        write('collection', (BASE / 'new.kc').read_bytes())
        (BASE / 'new.kc').unlink()
        write('policy', (HERE / 'nvmtl-allow.txt').read_bytes(), 0o644)
        original = (backup / 'config').read_bytes()
        # An earlier local installation left its own boost lines in place while its service runs.
        if original.endswith(BOOST):
            original = original[:-len(BOOST)] + b'\n'
        active = original if b'NVRM_610_BOOST=hold' in original else original.rstrip() + BOOST
        atom(BASE / 'original-nvrm610.conf', original, 0o644)
        atom(BASE / 'active-nvrm610.conf', active, 0o644)
        write('config', active)
        atom(BASE / 'nvmtltest', (HERE / 'helper/nvmtltest').read_bytes(), 0o755)
        atom(BASE / 'libnvwait_probe.dylib', (HERE / 'helper/libnvwait_probe.dylib').read_bytes(), 0o644)
        atom(BASE / 'manage-display-relay.py', (HERE / 'manage-display-relay.py').read_bytes(), 0o644)
        atom(BASE / 'install.py', Path(__file__).read_bytes(), 0o644)
        files = {str(targets[n + '-binary']): built[n]['sha256'] for n in KEXTS}
        files.update(manifest['requiredUpstream'])
        files.update({str(KC): sha(KC), str(POLICY): sha(POLICY), str(BASE / 'nvmtltest'): built['helper']['sha256'],
                      str(BASE / 'libnvwait_probe.dylib'): built['probe']['sha256']})
        state = dict(schema=1, revision=manifest['revision'], installedAt=datetime.datetime.now().astimezone().isoformat(),
                     files=files, loaded={bundle: dict(version=built[n]['version'], uuid=built[n]['uuid']) for n, bundle in KEXTS.items()},
                     config=dict(original=hashlib.sha256(original).hexdigest(), active=hashlib.sha256(active).hexdigest()),
                     backup=str(backup), collectionEntries=expected)
        atom(BASE / 'installed.json', (json.dumps(state, indent=2) + '\n').encode(), 0o644)
        profile = dict(Label=LABEL, ProgramArguments=['/usr/bin/python3', str(BASE / 'manage-display-relay.py'), 'run'],
                       EnvironmentVariables=dict(NYXT_RELAY_REALTIME='1', NYXT_RELAY_DEFER_LATCH='1', NVWAIT_SHORT_SLEEP='1'),
                       RunAtLoad=True, KeepAlive=dict(SuccessfulExit=False), ThrottleInterval=5, ExitTimeOut=15,
                       ProcessType='Interactive', StandardOutPath='/Library/NullMoth/display-relay.stdout.log',
                       StandardErrorPath='/Library/NullMoth/display-relay.stderr.log')
        write('service', plistlib.dumps(profile), 0o644)
        # Not started now: the running kernel still has the previous drivers. launchd
        # loads it at the next boot, and the manager checks the loaded UUIDs first.
        run(['/bin/launchctl', 'enable', 'system/' + LABEL])
    except BaseException:
        restore(record, backup, changed)
        os.rename(BASE, BASE.with_name(BASE.name + '-failed-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S')))
        raise
    print(json.dumps(dict(installed=True, restartRequired=True, revision=manifest['revision'], backup=str(backup),
                          loadedAfterRestart=state['loaded']), indent=2))
    print('Restart now. After the restart: sudo python3 ' + str(BASE / 'manage-display-relay.py') + ' status')

def restore(record, backup, keys=None):
    failures = []
    for key, row in record['targets'].items():
        if keys is not None and key not in keys:
            continue
        try:
            assert sha(backup / key) == row['sha256'], 'Backup damaged: ' + key
            atom(Path(row['path']), (backup / key).read_bytes(), row['mode'])
        except BaseException as error:
            failures.append((key, str(error)))
    for row in record['absent']:
        if (keys is None or row['key'] in keys) and Path(row['path']).exists():
            Path(row['path']).unlink()
    if failures:
        raise RuntimeError('Restore incomplete: ' + str(failures))

def uninstall():
    backup = BASE / 'backup'
    record = json.loads((backup / 'record.json').read_text())
    for key, row in record['targets'].items():   # validate every backup before stopping anything
        assert sha(backup / key) == row['sha256'], 'Backup damaged: ' + key
    subprocess.run(['/usr/bin/python3', str(BASE / 'manage-display-relay.py'), 'stop'], check=True)
    restore(record, backup)
    os.rename(BASE, BASE.with_name(BASE.name + '-removed-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S')))
    print('Previous drivers, kernel collection and configuration restored. Restart now.')

def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--uninstall', action='store_true')
    group.add_argument('--check', action='store_true')
    parser.add_argument('--replace-local-service', action='store_true')
    args = parser.parse_args()
    if args.check:
        preflight(json.loads((HERE / 'manifest.json').read_text()), args.replace_local_service)
        print('Preflight passed: this system is ready for installation.')
        return
    assert os.geteuid() == 0, 'Run with sudo from a local Terminal'
    uninstall() if args.uninstall else install(args.replace_local_service)

if __name__ == '__main__':
    main()
