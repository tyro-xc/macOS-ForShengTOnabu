#!/usr/bin/env python3
"""Install the pinned ipsw release (arm64 on Apple Silicon), independent of Homebrew casks."""
import hashlib
import os
from pathlib import Path
import platform
import tarfile
import urllib.request

assert platform.system() == 'Darwin' and platform.machine() in ('x86_64', 'arm64')
target = Path('.ci/bin').resolve()
target.mkdir(parents=True, exist_ok=True)
archive = target / 'ipsw.tar.gz'
if platform.machine() == 'arm64':
    url = 'https://github.com/blacktop/ipsw/releases/download/v3.1.749/ipsw_3.1.749_macOS_arm64.tar.gz'
    expected_sha256 = '59267f18a579caf435f764b6fa64652602f21aa07c8cb7c894fc334ad09ecae4'
else:
    url = 'https://github.com/blacktop/ipsw/releases/download/v3.1.749/ipsw_3.1.749_macOS_x86_64.tar.gz'
    expected_sha256 = 'b141b419870f740d2b527536c22e4af046360ec1e59dba47f002de002521cfea'
with urllib.request.urlopen(url, timeout=120) as stream:
    data = stream.read()
assert hashlib.sha256(data).hexdigest() == expected_sha256
archive.write_bytes(data)
with tarfile.open(archive) as bundle:
    member = next(m for m in bundle if m.name == 'ipsw' or m.name.endswith('/ipsw'))
    (target / 'ipsw').write_bytes(bundle.extractfile(member).read())
(target / 'ipsw').chmod(0o755)
if os.environ.get('GITHUB_PATH'):
    with Path(os.environ['GITHUB_PATH']).open('a') as stream:
        stream.write(str(target) + '\n')
print(f'ipsw3.1.749 {platform.machine()} release SHA256 verified')
print(f'Local shell: add {target} to PATH')
