#!/usr/bin/env python3
"""Sign converted APFS windows, pack SHNGROOT and emit the prelink evidence.

Requires actual successful volume-write, userland and independent cache
verification reports. This tool never fabricates complete=true for an original
unconverted ROOT. It writes host files only and does not flash a device.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import uuid
from nabu_root27 import WINDOWS, converted_text_fixups, pack_root, save, sha

ROOT = Path(__file__).resolve().parents[3]
ABI = 'zeta-ordinary-v1'
PIN = json.loads((Path(__file__).with_name('zeta_pac') / 'UPSTREAM.json').read_text())['commit']


def apfs_partition_offset(handle):
    """Locate the APFS partition inside a GPT-wrapped raw disk image."""
    handle.seek(512)
    header = handle.read(512)
    if header[:8] != b'EFI PART':
        return 0
    entries_lba = struct.unpack_from('<Q', header, 72)[0]
    entry_count = struct.unpack_from('<I', header, 80)[0]
    handle.seek(entries_lba * 512)
    table = handle.read(entry_count * 128)
    for index in range(entry_count):
        entry = table[index * 128:(index + 1) * 128]
        if not any(entry[:16]):
            continue
        first, last = struct.unpack_from('<QQ', entry, 32)
        if last < first:
            continue
        offset = first * 512
        handle.seek(offset + 32)
        if handle.read(4) == b'NXSB':
            return offset
    raise ValueError('no APFS partition found in GPT image')


def trust_bundle(original, entries):
    count = struct.unpack_from('<I', original)[0]
    if not 0 < count <= 128 or len(original) < 4 + 4 * count:
        raise ValueError('Invalid base trust bundle')
    starts = list(struct.unpack_from('<' + 'I' * count, original, 4)) + [len(original)]
    if starts[0] != 4 + 4 * count or any(a >= b for a, b in zip(starts, starts[1:])):
        raise ValueError('Invalid base trust offsets')
    modules = [original[a:b] for a, b in zip(starts, starts[1:])]
    for module in modules:
        if len(module) < 24 or struct.unpack_from('<I', module)[0] != 2:
            raise ValueError('Require version-2 trust modules')
        size = struct.unpack_from('<I', module, 20)[0]
        if len(module) != 24 + 24 * size:
            raise ValueError('Truncated trust module')
    records = {}
    for entry in entries:
        key = bytes.fromhex(entry['cdhash'])
        value = bytes((entry['hash_type'], entry['flags'], entry['constraint_category'], 0))
        if len(key) != 20 or key in records and records[key] != value:
            raise ValueError('Invalid/conflicting rewritten cdhash')
        records[key] = value
    if not records:
        raise ValueError('No rewritten executable trust entries')
    body = b''.join(key + records[key] for key in sorted(records))
    ident = uuid.uuid5(uuid.NAMESPACE_URL, 'org.unixnu.nabu.zeta:' + hashlib.sha256(body).hexdigest())
    modules.append(struct.pack('<I16sI', 2, ident.bytes, len(records)) + body)
    offsets, cursor = [], 4 + 4 * len(modules)
    for module in modules:
        offsets.append(cursor)
        cursor += len(module)
    return struct.pack('<I', len(modules)) + struct.pack('<' + 'I' * len(modules), *offsets) + b''.join(modules)


def conversion_evidence(windows, reports, cache_report, cache_verification):
    if not cache_verification.get('passed') or not cache_verification.get('all_code_pages_hashed'):
        raise ValueError('Independent cache signature/word verification is required')
    if cache_report.get('abi') != ABI or cache_report.get('upstream_commit') != PIN:
        raise ValueError('Cache rewrite ABI/source mismatch')
    entries, written, evidence = [], {}, {}
    for name in WINDOWS:
        tree = json.loads((reports / f'{name}-tree.json').read_text())
        write = json.loads((reports / f'{name}-write.json').read_text())
        # tree reports mark complete=false when whitelisted, unrelated files
        # (unused t6000/t6020 kernels, CocoaApplet template) fail rewrite.
        # Apply the same whitelist p63-onward uses; only unexpected failures
        # or inventory errors invalidate the conversion.
        allowed = (
            '/files/System/Library/Kernels/kernel.release.',
            '/files/System/Library/Templates/Data/Library/Application Support/Script Editor/Templates/Cocoa-AppleScript Applet.app/Contents/MacOS/CocoaApplet',
        )
        rewrite_fails = [r for r in tree.get('files', []) if 'error' in r]
        unexpected = [r for r in rewrite_fails
                      if not r.get('paths', [''])[0].startswith(allowed)]
        if (tree.get('abi') != ABI or tree.get('upstream_commit') != PIN
                or unexpected or tree.get('inventory_errors')):
            raise ValueError(f'{name}: incomplete userland conversion')
        # container_sha256 binds the report to the exact image content; the
        # report records the writer's converted.raw path while assemble reads
        # the copied volumes/NAME.raw, so comparing path strings is wrong.
        if (not write.get('complete') or not write.get('clean_unmount')
                or write.get('container_sha256') != sha(windows[name])):
            raise ValueError(f'{name}: volume readback/hash binding is incomplete')
        hashes = write.get('file_hashes', {})
        if len(hashes) != write.get('files') or len(hashes) != write.get('verified_hashes'):
            raise ValueError(f'{name}: incomplete APFS file readback inventory')
        for item in tree['files']:
            # tree reports may carry whitelisted rewrite failures (e.g. unused
            # t6000/t6020 kernels) with only an `error` and no sha256/trust
            # entry. They were never rewritten, so there is nothing to bind.
            if 'sha256' not in item or 'trust_cache_entry' not in item:
                continue
            # tree report paths carry a '/files/' export prefix while APFS
            # readback keys are volume-relative ('/usr/bin/...'); normalize both.
            def _volpath(p):
                return p[6:] if p.startswith('/files/') else p
            if any(hashes.get(_volpath(p)) != item['sha256'] for p in item['paths']):
                raise ValueError(f'{name}: rewritten program was not read back through APFS')
            entries.append(item['trust_cache_entry'])
        written[name] = hashes
        evidence[name] = dict(tree_report_sha256=sha(reports / f'{name}-tree.json'),
                              write_report_sha256=sha(reports / f'{name}-write.json'))
    for item in cache_report['files']:
        # Bind every rewritten subcache to the readback at its real pathname.
        source = Path(cache_report['output']) / item['name']
        if sha(source) != item['sha256']:
            raise ValueError('Rewritten cache file differs from its report')
        if not any(Path(path).name == item['name'] and digest == item['sha256']
                   for hashes in written.values() for path, digest in hashes.items()):
            raise ValueError('Rewritten cache missing from APFS readback')
        entries.append(item['trust_cache_entry'])
    if cache_verification.get('files') != len(cache_report['files']):
        raise ValueError('Independent cache verification inventory mismatch')
    return entries, evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--volumes', type=Path, required=True, help='OS.raw, SystemOS.raw, App.raw')
    parser.add_argument('--reports', type=Path, required=True, help='NAME-tree.json and NAME-write.json')
    parser.add_argument('--cache-report', type=Path, required=True)
    parser.add_argument('--cache-verification', type=Path, required=True)
    parser.add_argument('--base-trust-bundle', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True, help='New output directory; contains private owner key')
    parser.add_argument('--openssl-prefix', type=Path, default=Path('/usr'))
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--data-gib', type=int, default=8, help='Preserved Data seed size; keep tail space outside ROOT')
    args = parser.parse_args()
    out = args.output.resolve()
    # Resume-safe: an interrupted prior run may have already produced the
    # output dir, a valid owner key and some verified per-volume policies.
    out.mkdir(parents=True, mode=0o700, exist_ok=True)
    windows = {name: args.volumes.resolve() / (name + '.raw') for name in WINDOWS}
    # Older writer runs did not persist file_hashes. Backfill from a real APFS
    # readback of the converted image before conversion_evidence consumes them.
    for name in WINDOWS:
        wr = args.reports / f'{name}-write.json'
        data = json.loads(wr.read_text())
        if 'file_hashes' not in data or not data['file_hashes']:
            container = Path(data['container'])
            plan = container.parent / f'{name}-bsd.json'
            print(f'[{name}] backfilling file_hashes from APFS readback', flush=True)
            subprocess.run([sys.executable, str(Path(__file__).with_name('backfill-file-hashes.py')),
                            '--container', str(container), '--plan', str(plan), '--report', str(wr)],
                           check=True)
    cache = json.loads(args.cache_report.read_text())
    independent = json.loads(args.cache_verification.read_text())
    if independent.get('cache_report_sha256') != sha(args.cache_report):
        raise ValueError('Independent cache verification belongs to a different rewrite report')
    entries, evidence = conversion_evidence(windows, args.reports, cache,
                                           independent)
    import importlib.util
    sys.path.insert(0, str(ROOT / 'scripts'))
    from unixnu import cli
    from unixnu.config import Context
    ctx = Context(cli.parser().parse_args(['status', '-D', str(ROOT / 'devices/nabu'), '--os', 'macos-27']))
    kit = ROOT / 'kits/VerifiedRoot'
    if not (kit / 'tools/manifest.py').is_file():
        raise ValueError('Initialize the pinned kits/VerifiedRoot submodule')
    owner = out / 'owner.pem'
    public = out / 'owner-public.pem'
    def _key_ok(path, pub=False):
        if not path.is_file():
            return False
        cmd = ['openssl', 'rsa', '-pubin', '-in', str(path), '-noout'] if pub \
              else ['openssl', 'pkey', '-in', str(path), '-noout']
        return subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    if not _key_ok(owner) or not _key_ok(public, pub=True):
        # Only regenerate when a valid pair is absent; reusing the same key is
        # required because previously verified policies are anchored to it.
        fd = os.open(owner, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o600)
        os.close(fd)
        subprocess.run(['openssl', 'genpkey', '-algorithm', 'RSA', '-pkeyopt', 'rsa_keygen_bits:3072',
                        '-out', str(owner)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(['openssl', 'pkey', '-in', str(owner), '-pubout', '-out', str(public)],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    library = out / 'verified-root.dylib'
    if not library.is_file():
        subprocess.run([args.cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                        *(['-dynamiclib'] if platform.system() == 'Darwin' else ['-shared', '-fPIC']),
                        '-I', str(kit / 'include'), '-I', str(args.openssl_prefix / 'include'),
                        str(kit / 'src/verified_root.c'), str(kit / 'tests/openssl_provider.c'),
                        '-L', str(args.openssl_prefix / 'lib'), '-lcrypto', '-o', str(library)], check=True)
    policies, tables, pins, headers = out / 'policies', {}, {}, []
    for name in WINDOWS:
        identity = ctx.board['root'][name.lower() + '_volume_uuid']
        sys.path.insert(0, str(Path(__file__).with_name('zeta_pac')))
        from zeta_apfs_image import Container
        with windows[name].open('rb') as stream:
            volumes = list(Container(stream, offset=apfs_partition_offset(stream)).volumes())
            if len(volumes) != 1 or str(uuid.UUID(bytes=volumes[0].superblock[240:256])).upper() != identity:
                raise ValueError(f'{name}: actual APFS volume UUID differs from the selected profile')
        destination = policies / name
        verification = destination / 'verification.json'
        # Resume: reuse a policy only if its prior verification actually
        # passed AND its bound image hash still matches the current image.
        reusable = False
        if verification.is_file():
            prior = json.loads(verification.read_text())
            reusable = (bool(prior.get('real_c_signature_and_block_verification'))
                        and prior.get('original_image_modified') is False
                        and prior.get('volume_uuid') == identity
                        and prior.get('image_sha256') == sha(windows[name])
                        and all((destination / f).is_file() for f in
                                ('manifest.bin', 'trusted-key.bin', 'hashes.bin',
                                 'manifest.header.bin')))
        if not reusable:
            print(f'[{name}] signing + verifying policy', flush=True)
            subprocess.run([sys.executable, str(kit / 'tools/manifest.py'), '--image', str(windows[name]),
                            '--private-key', str(owner), '--public-key', str(public), '--volume-uuid', identity,
                            '--generation', '1', '--output', str(destination)], check=True)
            subprocess.run([sys.executable, str(kit / 'tools/verify_image.py'), '--library', str(library),
                            '--manifest', str(destination / 'manifest.bin'), '--trusted-key', str(destination / 'trusted-key.bin'),
                            '--image', str(windows[name]), '--volume-uuid', identity,
                            '--minimum-generation', '1', '--output', str(destination / 'verification.json')], check=True)
            manifest = (destination / 'manifest.bin').read_bytes()
            (destination / 'manifest.header.bin').write_bytes(manifest[:544])
        else:
            print(f'[{name}] reusing verified policy from prior run', flush=True)
        tables[name] = destination / 'hashes.bin'
        headers.append((destination / 'manifest.header.bin').read_bytes()[:544])
        pins[name.lower() + '_volume_uuid'] = identity
        pins[name.lower() + '_image_sha256'] = sha(windows[name])
    # Reuse the storage driver's exact handoff layout.
    offset = 32 + 16 * len(headers)
    body = b''.join(struct.pack('<QQ', offset + i * 544, 544) for i in range(len(headers))) + b''.join(headers)
    (out / 'root-policies.bin').write_bytes(struct.pack('<8sQQQ', b'VROOTB01', 1, len(headers), 32 + len(body)) + body)
    (out / 'owner-zeta.trustcache').write_bytes(trust_bundle(args.base_trust_bundle.read_bytes(), entries))
    image = out / 'macosroot-27.3-26C5035r-zeta-pac.img'
    packed = pack_root(image, windows, tables)
    capacity = ctx.board['userdata']
    partition_bytes = (capacity['last_lba'] - capacity['first_lba'] + 1) * capacity['lba_bytes']
    # NativeUfs places the persistent overlay below the default 1GiB log
    # reserve, and requires a 4MiB guard above the SHNGROOT image.
    if args.data_gib <= 0 or packed['image_bytes'] + (args.data_gib + 1) * (1 << 30) + (4 << 20) > partition_bytes:
        raise ValueError('ROOT leaves insufficient partition space for Data, log reserve and guard')
    local = '[root]\n' + ''.join(f'{key} = "{value}"\n' for key, value in pins.items())
    fixups = converted_text_fixups(ctx.board['payload'].get('text_fixups', []), cache)
    local += '\n[payload]\ntext_fixups = ' + json.dumps(fixups) + '\n'
    (out / 'root.local.toml').write_text(local)
    report = dict(schema='nabu-zeta-runtime-v1', abi=ABI, upstream_commit=PIN, complete=True,
                  root_image=str(image), root_image_sha256=packed['image_sha256'],
                  policies=str(policies), trust_bundle=str(out / 'owner-zeta.trustcache'),
                  conversion=evidence, cache_report_sha256=sha(args.cache_report),
                  cache_verification_sha256=sha(args.cache_verification), packed=packed,
                  hardware_tested=False, host_only=True, fresh_system_reproduction_verified=False,
                  scope='PAC conversion/input assembly; ACL/xattr and complete system boot are separate acceptance checks')
    save(out / 'runtime-manifest.json', report)
    print('ROOT, matching owner policies/trust and prelink report written; hardware not tested')


if __name__ == '__main__':
    main()
