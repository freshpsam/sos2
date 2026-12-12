#!/usr/bin/env python3
"""Publish each device's installed system, its update and its apps on GitHub Pages.

Device targets write build/<device>-install. System releases preserve the
published app catalogs. --apps ARCH publishes packages from build/apps-<arch>
and refreshes their listings using the already-published device manifests.
The updater (programs/updater) downloads
https://<owner>.github.io/<repository>/<device>/sos2-<device>.update, where
the device has one (x86 has none), and the packages its architecture's apps
folder lists. Pages is public, so a
build with a bootstrap Wi-Fi profile is refused; and the updater downloads
over Wi-Fi, so a build without the Wi-Fi firmware is refused too: a device
that installed it could not update again. The commit is built in a
temporary index; the checkout's own index and files are untouched. --device
limits it to the devices named (redmi2, gta7lite, nexus5, x64, x86).
"""
import argparse
import hashlib
import html
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from app_package import index_bytes, parse_index
from targets import PAGES, TARGETS

ROOT = Path(__file__).resolve().parents[1]
BRANCH = 'gh-pages'
DEVICES = [(t.name, t.title, t.catalog) for t in TARGETS.values()]
WIRED = {t.name for t in TARGETS.values() if not t.wifi}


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


def load(directory, wired=False):
    """install.json and the files it lists, checked against their sizes and SHA-256s."""
    manifest_bytes = (directory/'install.json').read_bytes()
    manifest = json.loads(manifest_bytes)
    if manifest.get('wifi_profile') is not False:
        raise RuntimeError(f'{directory} carries a Wi-Fi profile, and Pages is public; '
                           'build it without REDMI2_WIFI_PROFILE, GTA7LITE_WIFI_PROFILE or NEXUS5_WIFI_PROFILE')
    if not wired and manifest.get('wifi_firmware') is not True:
        raise RuntimeError(f'{directory}/install.json does not list the Wi-Fi firmware, and a device without it '
                           'could not update again; build it again with REDMI2_WIFI_FIRMWARE, '
                           'GTA7LITE_WIFI_FIRMWARE or NEXUS5_WIFI_FIRMWARE')
    files = {}
    for name, entry in manifest['files'].items():
        content = (directory/name).read_bytes()
        if len(content) != entry['bytes'] or hashlib.sha256(content).hexdigest() != entry['sha256']:
            raise RuntimeError(f'{directory/name} does not match install.json; build it again')
        files[name] = content
    files['install.json'] = manifest_bytes
    return manifest, files


def load_apps(directory, app_id=None):
    """index.txt and the packages it lists, checked against their sizes and SHA-256s."""
    index = (directory/'index.txt').read_bytes()
    if app_id:
        catalog = parse_index(index)
        if app_id not in catalog:
            raise RuntimeError(f'{app_id} is absent from {directory}/index.txt')
        index = index_bytes({app_id: catalog[app_id]})
    return parse_apps(index, lambda name: (directory/name).read_bytes(), directory)


def parse_apps(index, read, where):
    """The apps an index.txt lists, read checked against their sizes and SHA-256s."""
    apps, files = parse_index(index), {'index.txt': index}
    for entry in apps.values():
        name = f'{entry.id}.sos2app'
        content = read(name)
        if content is None or len(content) != entry.size or hashlib.sha256(content).hexdigest() != entry.digest:
            raise RuntimeError(f'{where}/{name} does not match index.txt; build it again')
        files[name] = content
    return apps, files


def device_section(device, title, apps_folder, manifest, apps):
    """A device's part of index.html: its release, files, first-install
    commands and its architecture's apps."""
    rows = ''.join(f'<tr><td><a href="{device}/{html.escape(name)}">{html.escape(name)}</a></td>'
                   f'<td>{entry["bytes"]:,}</td><td><code>{entry["sha256"]}</code></td></tr>\n'
                   for name, entry in manifest['files'].items())
    commands = '\n'.join(html.escape(command) for command in manifest['flash'])
    first = (manifest['first_install'] if 'first_install' in manifest else
             'a first install flashes its boot image from fastboot, after checking its SHA-256:')
    update = (f'<a href="{device}/sos2-{device}.update">sos2-{device}.update</a>' if updates(device, manifest)
              else 'the apps below')
    return f'''<h1>SOS2 for the {title}</h1>
<p>Release {html.escape(manifest['release'])}. Its updater installs
{update}; {html.escape(first)}</p>
<pre>{commands}</pre>
<table>
<tr><th>File</th><th>Bytes</th><th>SHA-256</th></tr>
{rows}</table>
<p><a href="{device}/install.json">install.json</a> lists the same.</p>
{catalog_section(apps_folder, apps, 'Apps')}
'''


def catalog_section(apps_folder, apps, title):
    if apps is None:
        return f'<h2>{html.escape(title)}</h2>\n<p>No apps published yet.</p>\n'
    app_rows = ''.join(f'<tr><td><a href="{apps_folder}/{app.id}.sos2app">{html.escape(app.name)}</a></td>'
                       f'<td>{app.size:,}</td><td><code>{app.digest}</code></td></tr>\n'
                       for app in sorted(apps.values(), key=lambda a: a.id))
    return f'''<h2>{html.escape(title)}</h2>
<p>The updater installs these one by one, as <a href="{apps_folder}/index.txt">{apps_folder}/index.txt</a> lists them.</p>
<table>
<tr><th>App</th><th>Bytes</th><th>SHA-256</th></tr>
{app_rows}</table>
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


def check_updater(url, device, apps_folder, manifest):
    target = TARGETS[device]
    if (manifest['board'] != target.board or apps_folder != target.catalog or
            updates(device, manifest) != target.system_update):
        raise RuntimeError(f"the release manifest does not match the updater target {device}")
    if device == 'x64':
        from package_pc import LOADER, PARTITION, RTWN_NOTICES
        if set(manifest['files']) != {LOADER, PARTITION + '.xz', RTWN_NOTICES, target.update_file}:
            raise RuntimeError('expected the x64 SATA release. Run make x64 before publishing')
    check_apps_url(url, apps_folder)


def check_apps_url(url, apps_folder):
    if url != PAGES or apps_folder not in {t.catalog for t in TARGETS.values()}:
        raise RuntimeError(f'the updater does not use {url}{apps_folder}/')


def published(ref, path):
    """A file on the branch as it is, or None."""
    try:
        return subprocess.run(['git', '--no-optional-locks', 'show', f'{ref}:{path}'], cwd=ROOT,
                              check=True, capture_output=True).stdout
    except subprocess.CalledProcessError:
        return None


def publish(only=(), apps_arch=None, app_id=None):
    url = pages_url()
    unknown = set(only) - {device for device, *_ in DEVICES}
    if unknown:
        raise RuntimeError(f'no such device: {", ".join(sorted(unknown))}')
    built = [(device, title, folder) for device, title, folder in DEVICES if not apps_arch and
             (not only or device in only) and (ROOT/'build'/(device+'-install')/'install.json').is_file()]
    missing = set(only) - {device for device, *_ in built}
    if missing:
        raise RuntimeError('missing system images: run ' + ' and '.join(f'make {d}' for d in sorted(missing)))
    if not built and not apps_arch:
        raise RuntimeError('no system images built; use make publish-apps ARCH=<arch> for apps alone')
    entries, releases, current, new_apps = {}, {}, {}, {}
    if apps_arch:
        folder = 'apps-'+apps_arch
        directory = ROOT/'build'/folder
        if not (directory/'index.txt').is_file():
            raise RuntimeError(f'missing app catalog: run make apps ARCH={apps_arch}')
        check_apps_url(url, folder)
        new_apps[folder], files = load_apps(directory, app_id)
        entries.update({f'{folder}/{name}': data for name, data in files.items()})
    for device, title, folder in built:
        manifest, files = load(ROOT/'build'/(device+'-install'), device in WIRED)
        check_updater(url, device, folder, manifest)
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
    if app_id:
        folder = 'apps-'+apps_arch
        path = f'{folder}/index.txt'
        existing = published(ref, path) if ref else None
        if ref and existing is None and folder == 'apps-arm32':
            existing = published(ref, 'apps/index.txt')
            if existing:
                _, legacy = parse_apps(existing, lambda name: published(ref, 'apps/'+name), 'apps')
                for name, data in legacy.items():
                    entries.setdefault(f'{folder}/{name}', data)
        merged = parse_index(existing) if existing else {}
        merged.update(new_apps[folder])
        entries[path] = index_bytes(merged)
        new_apps[folder] = merged
    # A publish of another architecture can be the first after the ARM32 rename.
    # Carry the existing catalog and its checked packages to their new location.
    if not apps_arch and ref and published(ref, 'apps-arm32/index.txt') is None:
        old_index = published(ref, 'apps/index.txt')
        if old_index is not None:
            apps, files = parse_apps(old_index, lambda name: published(ref, f'apps/{name}') or b'', 'apps')
            new_apps['apps-arm32'] = apps
            entries.update({f'apps-arm32/{name}': content for name, content in files.items()})
    sections = []
    used = set()
    saved_apps = dict(new_apps)
    for device, title, folder in DEVICES:
        manifest = current.get(device)
        if manifest is None:
            saved = published(ref, f'{device}/install.json') if ref else None
            if saved is None:
                continue
            manifest = json.loads(saved)
        if folder not in saved_apps:
            index = published(ref, f'{folder}/index.txt') if ref else None
            if index is None and apps_arch and folder == 'apps-arm32' and ref:
                old = published(ref, 'apps/index.txt')
                if old is not None:
                    folder, index = 'apps', old
            saved_apps[folder] = parse_index(index) if index is not None else None
        if saved_apps[folder] is None and device in current:
            entries[f'{folder}/index.txt'] = index_bytes({})
            saved_apps[folder] = {}
        sections.append(device_section(device, title, folder, manifest, saved_apps[folder]))
        used.add(folder)
    # A catalog can be released before the first system image for its architecture.
    for folder in sorted({row[-1] for row in DEVICES} - used):
        apps = saved_apps.get(folder)
        if apps is None and ref:
            index = published(ref, f'{folder}/index.txt')
            if index is not None:
                apps = parse_index(index)
        if apps is not None:
            sections.append(catalog_section(folder, apps, 'SOS2 apps for '+folder.removeprefix('apps-')))
    entries['index.html'] = index_page(sections).encode()
    entries['.nojekyll'] = b''  # Serve the files as they are, without Jekyll.
    summary = (f'SOS2 apps for {apps_arch}' if apps_arch else
               'SOS2 for the ' + ' and the '.join(f'{title} {release}' for title, release in releases.items()))
    with tempfile.TemporaryDirectory(prefix='sos2-pages-') as temp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(temp)/'index'))
        if remote:
            git('read-tree', ref, env=env)
            if not app_id:
                folders = [*current, *new_apps]
                if not apps_arch:
                    folders.append('apps')
                git('rm', '--cached', '-r', '--quiet', '--ignore-unmatch', '--', *folders, env=env)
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
    for device, _, folder in built:
        update = f'{url}{device}/sos2-{device}.update and ' if updates(device, current[device]) else ''
        print(f'  {update}{url}{folder}/index.txt')
    print('GitHub Pages serves it within minutes when it publishes that branch '
          '(Settings > Pages: deploy from a branch, gh-pages, root).')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument('--apps', choices=('arm32', 'arm64', 'x64', 'x86'), help='publish just this app catalog')
    selection.add_argument('--device', action='append', default=[],
                        help=f"publish only this device ({', '.join(device for device, *_ in DEVICES)})")
    parser.add_argument('--app', help='with --apps, publish only this id and keep the other published packages')
    args = parser.parse_args()
    if args.app and not args.apps:
        parser.error('--app requires --apps ARCH')
    try:
        publish(args.device, args.apps, args.app or (os.environ.get('APP') if args.apps else None))
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        detail = getattr(error, 'stderr', None)
        if detail:
            error = detail.decode(errors='replace').strip() or error
        sys.exit(f'Cannot publish: {error}')


if __name__ == '__main__':
    main()
