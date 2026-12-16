#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the packaged artifacts, not just the build-script text."""
import os
import pathlib
import plistlib
import subprocess
import sys
import tarfile

app = pathlib.Path(sys.argv[1]).resolve()
contents = app / 'Contents'
exe = contents / 'MacOS/MISRC'
client = contents / 'MacOS/libcxadc-client.dylib'
info = plistlib.loads((contents / 'Info.plist').read_bytes())
assert info['CFBundleExecutable'] == exe.name
assert info['NSMicrophoneUsageDescription']
entitlements = plistlib.loads(subprocess.check_output(
    ['codesign', '--display', '--entitlements', ':-', str(app)], stderr=subprocess.DEVNULL))
# The DriverKit entitlement is opt-in (MISRC_CXADC_ENTITLEMENT=1): an
# unprovisioned signature claiming it is killed at launch under SIP.
if os.environ.get('MISRC_CXADC_ENTITLEMENT') == '1':
    assert entitlements['com.apple.developer.driverkit.userclient-access'] == ['com.example.CXADC.Driver']
else:
    assert 'com.apple.developer.driverkit.userclient-access' not in entitlements, \
        'default build must not claim the restricted DriverKit entitlement'
assert entitlements['com.apple.security.device.audio-input'] is True
subprocess.run(['codesign', '--verify', '--deep', '--strict', str(app)], check=True)
archs = lambda p: set(subprocess.check_output(['lipo', '-archs', str(p)], text=True).split())
assert archs(exe) == archs(client), 'GUI/client architecture mismatch'
for binary in [p for p in (contents / 'MacOS').iterdir() if p.is_file()] + list((contents / 'Frameworks').glob('*.dylib')):
    # A universal binary lists its dependencies once per architecture, each
    # block under a "<path> (architecture <arch>):" header line; skip every header.
    dependencies = subprocess.check_output(['otool', '-L', str(binary)], text=True).splitlines()
    for line in dependencies:
        if line.rstrip().endswith(':'):
            continue
        dep = line.strip().split(' (', 1)[0]
        if dep.startswith(('/System/', '/usr/lib/')):
            continue
        assert dep.startswith('@rpath/'), (binary, dep)
        name = dep[len('@rpath/'):]
        # dylib's own install name is included by otool -L as well.
        assert (contents / 'Frameworks' / name).is_file() or name == binary.name, (binary, dep)
    commands = subprocess.check_output(['otool', '-l', str(binary)], text=True).splitlines()
    for i, line in enumerate(commands):
        if line.strip() == 'cmd LC_RPATH':
            value = commands[i + 2].strip().split()[1]
            assert value.startswith(('@', '/System/', '/usr/lib/')), (binary, value)
resources = contents / 'Resources'
assert (resources / 'cxadc-client-LICENSE.txt').stat().st_size > 10000
provenance = (resources / 'cxadc-client-provenance.txt').read_text()
assert 'commit=464cf587c8399df95368ec097032fbd4810e944e' in provenance
with tarfile.open(resources / 'cxadc-client-source.tar.gz') as archive:
    names = set(archive.getnames())
    assert {'client/cxadc_client.cpp', 'client/clockgen_audio.cpp', 'common/Control.hpp', 'LICENSE'} <= names
print('macOS app: signatures, entitlements, architectures, bundled dependencies and client source verified')
