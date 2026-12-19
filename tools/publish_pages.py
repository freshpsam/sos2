#!/usr/bin/env python3
"""Publish installed system images and updates to GitHub Pages.

Use --device to select releases. Build the commit in a temporary index,
preserving the checkout and published images for unselected devices.
"""
import argparse
import hashlib
import html
import json
import lzma
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from android_boot import PAGE_SIZE, align
from system_image import UPDATE_HEADER, update_header
from targets import PAGES, TARGETS

ROOT = Path(__file__).resolve().parents[1]
BRANCH = 'gh-pages'
DEVICES = [(t.name, t.title) for t in TARGETS.values()]


def git(*args, env=None, data=None):
    # No optional locks: nothing here may rewrite the checkout's index.
    result = subprocess.run(['git', '--no-optional-locks', *args], cwd=ROOT, env=env, input=data,
                            check=True, capture_output=True)
    return result.stdout.decode().strip()


def pages_url():
    """https://<owner>.github.io/<repository>/ for an origin on GitHub."""
    remote = git('remote', 'get-url', 'origin')
    match = re.fullmatch(r'(?:git@[^:/]+:|ssh://git@[^/]+/|https://github\.com/)'
                         r'([A-Za-z0-9-]+)/([A-Za-z0-9._-]+?)(?:\.git)?/?', remote)
    if not match:
        raise RuntimeError('origin is not a GitHub repository: ' + remote)
    owner, repository = match.groups()
    return f'https://{owner.lower()}.github.io/{repository}/'


def load(directory, device, url):
    """install.json and the files it lists, checked against their sizes and SHA-256s."""
    manifest_bytes = (directory/'install.json').read_bytes()
    manifest = json.loads(manifest_bytes)
    target = TARGETS[device]
    check_update_target(url, device, manifest)
    if manifest.get('wifi_profile') is not False:
        raise RuntimeError(f'{directory} carries a Wi-Fi profile, and Pages is public; '
                           'build it without REDMI2_WIFI_PROFILE, GTA7LITE_WIFI_PROFILE or NEXUS5_WIFI_PROFILE')
    if target.wifi and manifest.get('wifi_firmware') is not True:
        raise RuntimeError(f'{directory}/install.json does not list the Wi-Fi firmware, and a device without it '
                           'could not update again; build it again with REDMI2_WIFI_FIRMWARE, '
                           'GTA7LITE_WIFI_FIRMWARE or NEXUS5_WIFI_FIRMWARE')
    files = {}
    for name, entry in manifest['files'].items():
        content = (directory/name).read_bytes()
        if len(content) != entry['bytes'] or hashlib.sha256(content).hexdigest() != entry['sha256']:
            raise RuntimeError(f'{directory/name} does not match install.json; build it again')
        files[name] = content
    if target.system_update:
        update = files[target.update_file]
        image = memoryview(update)[UPDATE_HEADER:]
        if (not PAGE_SIZE < len(image) <= target.boot_limit or len(image) % PAGE_SIZE or
                update[:UPDATE_HEADER] != update_header(manifest['release'], image, target.board.encode())):
            raise RuntimeError(f'{directory}/{target.update_file} does not match the release')
        if 'flash-boot.img' in files:
            boot = files['flash-boot.img']
            if image != boot.ljust(align(len(boot), PAGE_SIZE), b'\0'):
                raise RuntimeError(f'{directory}/flash-boot.img does not match the update')
        if device == 'x64':
            from package_pc import LOADER, PARTITION
            if not files[LOADER].startswith(b'MZ'):
                raise RuntimeError(f'{directory}/{LOADER} is not an EFI executable')
            partition = lzma.decompress(files[PARTITION + '.xz'])
            if len(partition) < len(image) or memoryview(partition)[:len(image)] != image:
                raise RuntimeError(f'{directory}/{PARTITION}.xz does not match the update')
    files['install.json'] = manifest_bytes
    return manifest, files


def device_section(device, title, manifest):
    """The device's release, files and first-install commands."""
    rows = ''.join(f'<tr><td><a href="{device}/{html.escape(name)}">{html.escape(name)}</a></td>'
                   f'<td>{entry["bytes"]:,}</td><td><code>{html.escape(entry["sha256"])}</code></td></tr>\n'
                   for name, entry in manifest['files'].items())
    commands = '\n'.join(html.escape(command) for command in manifest['flash'])
    first_install = manifest['first_install']
    update = (f' Use Update to install <a href="{device}/sos2-{device}.update">sos2-{device}.update</a>.'
              if updates(device, manifest) else '')
    return f'''<h1>SOS2 for the {html.escape(title)}</h1>
<p>Release {html.escape(manifest['release'])}.{update}</p>
<p>{html.escape(first_install[:1].upper() + first_install[1:])}</p>
<pre>{commands}</pre>
<table>
<tr><th>File</th><th>Bytes</th><th>SHA-256</th></tr>
{rows}</table>
<p><a href="{device}/install.json">install.json</a> lists the same.</p>
'''


def index_page(sections):
    return f'''<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>SOS2</title>
{''.join(sections)}</html>
'''


def updates(device, manifest):
    """Whether the device has a system update (x86 has none)."""
    return f'sos2-{device}.update' in manifest['files']


def check_update_target(url, device, manifest):
    target = TARGETS[device]
    if (manifest['board'] != target.board or
            updates(device, manifest) != target.system_update):
        raise RuntimeError(f"the release manifest does not match the update target {device}")
    if device == 'x64':
        from package_pc import LOADER, PARTITION, RTWN_NOTICES
        expected = {LOADER, PARTITION + '.xz', RTWN_NOTICES, target.update_file}
    elif device == 'x86':
        from package_v86 import NAMES
        expected = {NAMES[0], NAMES[1], NAMES[2] + '.xz'}
    else:
        expected = {'flash-boot.img', 'userdata.img', target.update_file}
        if device == 'gta7lite':
            expected.add('vbmeta-disabled.img')
    # Publishing replaces this directory. A partial manifest would remove
    # working first-install files from the site.
    if set(manifest['files']) != expected:
        raise RuntimeError(f'expected a complete {device} release. Run make {device} before publishing')
    if url != PAGES:
        raise RuntimeError(f'Update does not use {url}')


def published(ref, path):
    """A file on the branch as it is, or None."""
    try:
        return subprocess.run(['git', '--no-optional-locks', 'show', f'{ref}:{path}'], cwd=ROOT,
                              check=True, capture_output=True).stdout
    except subprocess.CalledProcessError:
        return None


def publish(only=()):
    url = pages_url()
    unknown = set(only) - {device for device, *_ in DEVICES}
    if unknown:
        raise RuntimeError(f'no such device: {", ".join(sorted(unknown))}')
    built = [(device, title) for device, title in DEVICES if
             (not only or device in only) and (ROOT/'build'/(device+'-install')/'install.json').is_file()]
    missing = set(only) - {device for device, *_ in built}
    if missing:
        raise RuntimeError('missing system images: run ' + ' and '.join(f'make {d}' for d in sorted(missing)))
    if not built:
        raise RuntimeError('no system images built')
    entries, releases, current = {}, {}, {}
    for device, title in built:
        manifest, files = load(ROOT/'build'/(device+'-install'), device, url)
        entries.update({f'{device}/{name}': content for name, content in files.items()})
        releases[title] = manifest['release']
        current[device] = manifest
    remote = git('ls-remote', '--heads', 'origin', BRANCH)
    branch = f'refs/heads/{BRANCH}'
    ref = ''
    if remote:
        tracking = f'refs/remotes/origin/{BRANCH}'
        git('fetch', '--quiet', 'origin', f'+{branch}:{tracking}')
        ref = git('rev-parse', tracking)
    sections = []
    for device, title in DEVICES:
        manifest = current.get(device)
        if manifest is None:
            saved = published(ref, f'{device}/install.json') if ref else None
            if saved is None:
                continue
            manifest = json.loads(saved)
        sections.append(device_section(device, title, manifest))
    entries['index.html'] = index_page(sections).encode()
    entries['.nojekyll'] = b''  # Serve the files as they are, without Jekyll.
    summary = 'SOS2 for the ' + ' and the '.join(f'{title} {release}' for title, release in releases.items())
    with tempfile.TemporaryDirectory(prefix='sos2-pages-') as temp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(temp)/'index'))
        if remote:
            git('read-tree', ref, env=env)
            git('rm', '--cached', '-r', '--quiet', '--ignore-unmatch', '--', *current, env=env)
        else:
            git('read-tree', '--empty', env=env)
        for path, content in entries.items():
            blob = git('hash-object', '-w', '--stdin', data=content)
            git('update-index', '--add', '--cacheinfo', f'100644,{blob},{path}', env=env)
        tree = git('write-tree', env=env)
        commit = git('commit-tree', tree, '-m', f'Publish {summary}')
    subprocess.run(['git', 'push', f'--force-with-lease={branch}:{ref}', 'origin', f'{commit}:{branch}'], cwd=ROOT,
                   check=True)
    print(f'Published {summary} to the {BRANCH} branch:')
    print(f'  {url}')
    for device, _ in built:
        print(f'  {url}{device}/{TARGETS[device].update_file or "install.json"}')
    print('GitHub Pages serves it within minutes when it publishes that branch '
          '(Settings > Pages: deploy from a branch, gh-pages, root).')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', action='append', default=[],
                        help=f"publish only this device ({', '.join(device for device, *_ in DEVICES)})")
    args = parser.parse_args()
    try:
        publish(args.device)
    except (OSError, KeyError, ValueError, RuntimeError, lzma.LZMAError,
            subprocess.CalledProcessError) as error:
        detail = getattr(error, 'stderr', None)
        if detail:
            error = detail.decode(errors='replace').strip() or error
        sys.exit(f'Cannot publish: {error}')


if __name__ == '__main__':
    main()
