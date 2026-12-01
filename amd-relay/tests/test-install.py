"""Installer and manager checks in a temporary tree. No real system file is read for writing or changed."""
from pathlib import Path
import copy
import hashlib
import json
import plistlib
import tempfile
import types

SERVICE = Path(__file__).resolve().parent.parent / 'service'
digest = lambda data: hashlib.sha256(data).hexdigest()

def module(name):
    m = types.ModuleType('fixture')
    m.__file__ = str(SERVICE / name)
    exec(compile((SERVICE / name).read_text(), m.__file__, 'exec'), m.__dict__)
    return m

def fixture(root):
    m = module('install.py')
    lib = root / 'Library'
    m.HERE = root / 'out'
    m.BASE = lib / 'NullMoth/amd-relay'
    m.EXT = lib / 'Extensions'
    m.KC = lib / 'KernelCollections/AuxiliaryKernelExtensions.kc'
    m.POLICY = lib / 'GPUBundles/nvmtl-allow.txt'
    m.CONFIG = lib / 'GPUBundles/nvmtl/nvrm610.conf'
    m.PLIST = lib / 'LaunchDaemons/com.nullmoth.amd-display-relay.plist'
    plugin = lib / 'GPUBundles/NVMTLDriver'
    nvk = lib / 'GPUBundles/nvmtl/libvulkan_nouveau.dylib'
    live = {}
    for name in ['NVAccel', 'NVRMFB', 'NVRM', 'NVRMAGDC']:
        live[m.EXT / (name + '.kext') / 'Contents/MacOS' / name] = ('stock-' + name).encode()
        live[m.EXT / (name + '.kext') / 'Contents/Info.plist'] = ('stock-info-' + name).encode()
    live.update({m.KC: b'stock-collection', m.CONFIG: b'A=1\nB=2\n', plugin: b'plugin', nvk: b'nvk'})
    for path, data in live.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    m.PLIST.parent.mkdir(parents=True)
    (lib / 'NullMoth').mkdir(parents=True)
    built = {}
    for name in ['NVAccel', 'NVRMFB']:
        folder = m.HERE / 'kexts' / (name + '.kext') / 'Contents'
        (folder / 'MacOS').mkdir(parents=True)
        (folder / 'MacOS' / name).write_bytes(('new-' + name).encode())
        (folder / 'Info.plist').write_bytes(('new-info-' + name).encode())
        built[name] = dict(version='9.' + name, uuid='NEW-' + name.upper(), sha256=digest(('new-' + name).encode()),
                           infoSha256=digest(('new-info-' + name).encode()))
    (m.HERE / 'helper').mkdir()
    payload = {'helper/nvmtltest': b'helper', 'helper/libnvwait_probe.dylib': b'probe',
               'manage-display-relay.py': (SERVICE / 'manage-display-relay.py').read_bytes(), 'nvmtl-allow.txt': b'# no grants\n',
               'recover.sh': (SERVICE / 'recover.sh').read_bytes()}
    for name, data in payload.items():
        (m.HERE / name).write_bytes(data)
    built.update(helper=dict(sha256=digest(b'helper')), probe=dict(sha256=digest(b'probe')),
                 manager=dict(sha256=digest(payload['manage-display-relay.py'])), policy=dict(sha256=digest(b'# no grants\n')),
                 recovery=dict(sha256=digest(payload['recover.sh'])))
    manifest = dict(schema=1, revision='test-revision', built=built,
                    requiredUpstream={str(plugin): digest(b'plugin'), str(nvk): digest(b'nvk')})
    (m.HERE / 'manifest.json').write_text(json.dumps(manifest))
    stock = {'com.nullmoth.NVAccel': dict(version='3.1', uuid='OLD-ACCEL', path=str(m.EXT / 'NVAccel.kext')),
             'com.nullmoth.NVRMFB': dict(version='3.1', uuid='OLD-FB', path=str(m.EXT / 'NVRMFB.kext')),
             'com.nullmoth.NVRM': dict(version='3.1', uuid='RM', path=str(m.EXT / 'NVRM.kext'))}
    state = dict(linked={}, fault=None, loaded=False, enabled=0)
    def identity(bundle_path):
        binary = Path(bundle_path) / 'Contents/MacOS' / Path(bundle_path).stem
        data = binary.read_bytes().decode()
        return (('9.' + data[4:]), 'NEW-' + data[4:].upper()) if data.startswith('new-') else None
    def link(rows, output, replace=None):
        offline = replace is not None
        if state['fault'] == ('offline-link' if offline else 'formal-link'):
            raise RuntimeError('injected linker failure')
        result = copy.deepcopy(rows)
        for name, row in result.items():
            path = (replace or {}).get(name, row['path'])
            row['path'] = str(path)
            new = identity(path) if name != 'com.nullmoth.NVRM' else None
            if new:
                row['version'], row['uuid'] = new
        if state['fault'] == 'offline-wrong-uuid' and offline:
            result['com.nullmoth.NVRM']['uuid'] = 'WRONG'
        if state['fault'] == 'formal-lost-driver' and not offline:
            del result['com.nullmoth.NVRM']
        Path(output).write_bytes(b'collection:' + json.dumps(result, sort_keys=True).encode())
        state['linked'][str(output)] = result
    def entries(path):
        data = Path(path).read_bytes()
        return json.loads(data[11:]) if data.startswith(b'collection:') else copy.deepcopy(stock)
    def run(args):
        args = list(map(str, args))
        if args[0] == '/usr/bin/uname':
            return 'x86_64\n'
        if args[:2] == ['/bin/launchctl', 'enable']:
            state['enabled'] += 1
        return ''
    real_atom = m.atom
    def atom(path, data, mode=None):
        for fault, target in (('write-collection', m.KC), ('write-plist', m.PLIST)):
            if state['fault'] == fault and Path(path) == target:
                state['fault'] = None   # one failure; the restore that follows must succeed
                raise OSError('injected write failure')
        Path(path).write_bytes(data)
        Path(path).chmod(mode or 0o644)
    m.link, m.entries, m.run, m.atom = link, entries, run, atom
    m.service_loaded = lambda: state['loaded']
    m.os = types.SimpleNamespace(geteuid=lambda: 0, chown=lambda *a: None, chmod=__import__('os').chmod,
                                 rename=__import__('os').rename, path=__import__('os').path, unlink=__import__('os').unlink)
    return m, state, live, manifest

checks = []
with tempfile.TemporaryDirectory(prefix='amd-relay-tests-', dir='/private/tmp') as temp:
    root = Path(temp)
    for case in ['success', 'build-output-changed', 'wrong-upstream-plugin', 'missing-upstream-kext', 'existing-service',
                 'already-installed', 'offline-link', 'offline-wrong-uuid', 'formal-link', 'formal-lost-driver',
                 'write-collection', 'write-plist']:
        m, state, live, manifest = fixture(root / case)
        if case == 'build-output-changed':
            (m.HERE / 'helper/nvmtltest').write_bytes(b'tampered')
        elif case == 'wrong-upstream-plugin':
            next(iter(map(Path, manifest['requiredUpstream']))).write_bytes(b'other-plugin')
        elif case == 'missing-upstream-kext':
            (m.EXT / 'NVRMAGDC.kext/Contents/MacOS/NVRMAGDC').unlink()
            live.pop(m.EXT / 'NVRMAGDC.kext/Contents/MacOS/NVRMAGDC')
        elif case == 'existing-service':
            m.PLIST.write_bytes(b'earlier-local-service')
            live[m.PLIST] = b'earlier-local-service'
        elif case == 'already-installed':
            m.BASE.mkdir(parents=True)
        elif case != 'success':
            state['fault'] = case
        if case == 'wrong-upstream-plugin':
            live = {p: p.read_bytes() for p in live}
        try:
            m.install()
            assert case == 'success', case
        except (AssertionError, RuntimeError, OSError):
            assert case != 'success', case
        if case != 'success':
            assert all(p.read_bytes() == d for p, d in live.items()), case + ': an installed file was left changed'
            assert not m.POLICY.exists() and not m.BASE.exists() or case == 'already-installed', case
            if case != 'existing-service':
                assert not m.PLIST.exists(), case
            checks.append(case)
            continue
        assert (m.EXT / 'NVAccel.kext/Contents/MacOS/NVAccel').read_bytes() == b'new-NVAccel'
        assert (m.EXT / 'NVRMFB.kext/Contents/Info.plist').read_bytes() == b'new-info-NVRMFB'
        assert (m.EXT / 'NVRM.kext/Contents/MacOS/NVRM').read_bytes() == b'stock-NVRM'
        assert m.POLICY.read_bytes() == b'# no grants\n' and m.CONFIG.read_bytes().endswith(b'NVRM_610_BOOST=hold\n')
        installed = json.loads((m.BASE / 'installed.json').read_text())
        assert installed['loaded'] == {'com.nullmoth.NVAccel': dict(version='9.NVAccel', uuid='NEW-NVACCEL'),
                                       'com.nullmoth.NVRMFB': dict(version='9.NVRMFB', uuid='NEW-NVRMFB')}
        assert installed['files'][str(m.KC)] == digest(m.KC.read_bytes()) and state['enabled'] == 1
        assert installed['config']['original'] == digest(b'A=1\nB=2\n')
        profile = plistlib.loads(m.PLIST.read_bytes())
        assert profile['ProgramArguments'][1] == str(m.BASE / 'manage-display-relay.py')
        checks.append('success')
        # The installed manager accepts exactly this installation and refuses a stale kernel.
        manager = module('manage-display-relay.py')
        manager.BASE, manager.PLIST, manager.CONFIG = m.BASE, m.PLIST, m.CONFIG
        seen = []
        def trusted(path, pin):
            seen.append(str(path))
            assert digest(Path(path).read_bytes()) == pin, path
        manager.trusted = trusted
        manager.installed = lambda: installed
        loaded = 'com.nullmoth.NVAccel (9.NVAccel) NEW-NVACCEL\ncom.nullmoth.NVRMFB (9.NVRMFB) NEW-NVRMFB\n'
        manager.loaded_extensions = lambda: loaded
        manager.check(installed)
        assert sorted(seen) == sorted(installed['files']) and len(seen) == 8
        checks.append('manager-accepts-installation-and-checks-every-pin')
        manager.loaded_extensions = lambda: loaded.replace('NEW-NVACCEL', 'OLD-ACCEL')
        try:
            manager.check(installed)
            raise RuntimeError('accepted a kernel that was not restarted')
        except AssertionError:
            checks.append('manager-refuses-stale-loaded-kernel')
        manager.loaded_extensions = lambda: loaded
        (m.BASE / 'nvmtltest').write_bytes(b'replaced')
        try:
            manager.check(installed)
            raise RuntimeError('accepted a replaced helper')
        except AssertionError:
            checks.append('manager-refuses-replaced-helper')
        (m.BASE / 'nvmtltest').write_bytes(b'helper')
        executed = []
        manager.os = types.SimpleNamespace(geteuid=lambda: 0, execv=lambda f, a: executed.append((f, a)))
        manager.sys = types.SimpleNamespace(argv=['manage', 'run'])
        manager.main()
        assert executed == [(str(m.BASE / 'nvmtltest'), [str(m.BASE / 'nvmtltest'), '0', '/Library/NullMoth/display-relay-last-run.json'])]
        checks.append('manager-run-execs-helper-with-its-basename')
        # Uninstall: damaged backup refused before anything stops; then full restore.
        stops = []
        m.subprocess = types.SimpleNamespace(run=lambda args, check=False, **kw: stops.append(args[-1]))
        saved = (m.BASE / 'backup/collection').read_bytes()
        (m.BASE / 'backup/collection').write_bytes(b'damaged')
        try:
            m.uninstall()
            raise RuntimeError('accepted damaged backup')
        except AssertionError:
            assert not stops
        (m.BASE / 'backup/collection').write_bytes(saved)
        m.uninstall()
        assert stops == ['stop'] and all(p.read_bytes() == d for p, d in live.items())
        assert not m.POLICY.exists() and not m.PLIST.exists() and not m.BASE.exists()
        checks += ['uninstall-refuses-damaged-backup', 'uninstall-restores-everything']
    # Replacing an earlier local service: its files are backed up, its boost lines are not doubled,
    # and the real offline shell script puts every byte back on a temporary volume.
    import subprocess
    for case in ['replace-refused-without-flag-target', 'replace-local-service', 'offline-check', 'offline-restore', 'offline-damaged-backup']:
        m, state, live, manifest = fixture(root / case)
        old_plist = plistlib.dumps(dict(Label='com.nullmoth.amd-display-relay', ProgramArguments=['/old/manager', 'run']))
        if case != 'replace-refused-without-flag-target':
            m.PLIST.write_bytes(old_plist)
            live[m.PLIST] = old_plist
            state['loaded'] = True
        m.CONFIG.write_bytes(b'A=1\nB=2' + m.BOOST)
        live[m.CONFIG] = b'A=1\nB=2' + m.BOOST
        m.POLICY.write_bytes(b'# earlier policy\n')
        live[m.POLICY] = b'# earlier policy\n'
        try:
            m.install(replace_local=True)
            assert case != 'replace-refused-without-flag-target'
        except AssertionError:
            assert case == 'replace-refused-without-flag-target' and all(p.read_bytes() == d for p, d in live.items())
            checks.append(case)
            continue
        installed = json.loads((m.BASE / 'installed.json').read_text())
        assert m.CONFIG.read_bytes() == b'A=1\nB=2' + m.BOOST and installed['config']['original'] == digest(b'A=1\nB=2\n')
        assert (m.BASE / 'original-nvrm610.conf').read_bytes() == b'A=1\nB=2\n'
        assert plistlib.loads(m.PLIST.read_bytes())['ProgramArguments'][1] == str(m.BASE / 'manage-display-relay.py')
        assert (m.BASE / 'backup/service').read_bytes() == old_plist
        if case == 'replace-local-service':
            checks.append(case)
            continue
        volume = root / case
        # The script addresses files as <volume>/Library/...; the fixture recorded absolute temp paths, as a real
        # installation records /Library/... . Rewrite the list the way a real one reads.
        listing = (m.BASE / 'backup/restore.list').read_text().replace(str(volume), '')
        (m.BASE / 'backup/restore.list').write_text(listing)
        if case == 'offline-damaged-backup':
            (m.BASE / 'backup/collection').write_bytes(b'damaged')
        changed = {p: p.read_bytes() for p in live}
        args = ['/bin/sh', str(m.BASE / 'recover.sh'), '--volume', str(volume)] + (['--check'] if case == 'offline-check' else [])
        result = subprocess.run(args, capture_output=True, text=True)
        assert (result.returncode == 0) == (case != 'offline-damaged-backup'), (case, result.stdout, result.stderr)
        wanted = live if case == 'offline-restore' else changed
        assert all(p.read_bytes() == d for p, d in wanted.items()), case
        assert m.BASE.exists() == (case != 'offline-restore')
        checks.append(case)
print('PASS', len(checks), 'install/manager checks:', ', '.join(checks))
