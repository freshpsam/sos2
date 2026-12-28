"""Publish the devices' releases on GitHub Pages: all that are built (build/DEVICE-install), or
those named. The commit to gh-pages is made in an index of its own, so that the checkout stays
as it is; other devices keep their published files."""
import argparse
import hashlib
import html
import json
from pathlib import Path
import re
import subprocess
import tempfile

from tools.host import ROOT
from tools.package.release import git
from tools.targets import PAGES, TARGETS

BRANCH = 'gh-pages'


def check_origin():
    """Update takes its releases from PAGES: publish only there."""
    remote = git('remote', 'get-url', 'origin')
    match = re.fullmatch(r'(?:git@[^:/]+:|ssh://git@[^/]+/|https://github\.com/)([\w-]+)/([\w.-]+?)(?:\.git)?/?',
                         remote)
    if not match or f'https://{match[1].lower()}.github.io/{match[2]}/' != PAGES:
        raise RuntimeError(f'Update takes its releases from {PAGES}, which origin ({remote}) does not serve')


def load(device):
    """A device's manifest and its release's files, which Pages may show everybody."""
    folder = ROOT/f'build/{device}-install'
    data = (folder/'install.json').read_bytes()
    manifest = json.loads(data)
    if manifest['wifi_profile']:
        raise RuntimeError(f"{folder} holds a Wi-Fi network's key; build it without {device.upper()}_WIFI_PROFILE")
    if TARGETS[device].wifi and not manifest['wifi_firmware']:
        raise RuntimeError(f'{folder} has no Wi-Fi firmware, without which the device could not update again; build it '
                           f'with {device.upper()}_WIFI_FIRMWARE')
    files = {name: (folder/name).read_bytes() for name in manifest['files']}
    for name, content in files.items():
        if hashlib.sha256(content).hexdigest() != manifest['files'][name]['sha256']:
            raise RuntimeError(f'{folder/name} does not match install.json; build it again')
    return manifest, files | {'install.json': data}


def section(device, manifest):
    """The page's part about a device: its release, files and first installation."""
    rows = ''.join(f'<tr><td><a href="{device}/{html.escape(name)}">{html.escape(name)}</a></td>'
                   f'<td>{entry["bytes"]:,}</td><td><code>{html.escape(entry["sha256"])}</code></td></tr>\n'
                   for name, entry in manifest['files'].items())
    file, first = TARGETS[device].update_file, html.escape(manifest['first_install'])
    update = f' Use Update to install <a href="{device}/{file}">{file}</a>.' if file else ''
    commands = '\n'.join(map(html.escape, manifest['flash']))
    return f'''<h1>SOS2 for the {html.escape(TARGETS[device].title)}</h1>
<p>Release {html.escape(manifest['release'])}.{update}</p>
<p>{first[:1].upper()}{first[1:]}</p>
<pre>{commands}</pre>
<table>
<tr><th>File</th><th>Bytes</th><th>SHA-256</th></tr>
{rows}</table>
<p><a href="{device}/install.json">install.json</a> lists the same.</p>
'''


def index_page(manifests):
    sections = ''.join(section(device, manifests[device]) for device in TARGETS if device in manifests)
    return f'''<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>SOS2</title>
{sections}</html>
'''


def publish(devices):
    check_origin()
    releases = {device: load(device) for device in devices}
    branch, tracking = f'refs/heads/{BRANCH}', f'refs/remotes/origin/{BRANCH}'
    published, manifests = '', {}
    if git('ls-remote', '--heads', 'origin', BRANCH):
        git('fetch', '--quiet', 'origin', f'+{branch}:{tracking}')
        published = git('rev-parse', tracking)
        listed = git('ls-tree', '-r', '--name-only', published).splitlines()
        manifests = {device: json.loads(git('show', f'{published}:{device}/install.json'))
                     for device in TARGETS if f'{device}/install.json' in listed}
    manifests |= {device: manifest for device, (manifest, _) in releases.items()}
    files = {f'{device}/{name}': content for device, (_, contents) in releases.items()
             for name, content in contents.items()}
    files['index.html'] = index_page(manifests).encode()
    files['.nojekyll'] = b''  # the files as they are, without Jekyll
    summary = 'SOS2 for the ' + ' and the '.join(
        f"{TARGETS[device].title} {manifest['release']}" for device, (manifest, _) in releases.items())
    with tempfile.TemporaryDirectory(prefix='sos2-pages-') as folder:
        index = {'GIT_INDEX_FILE': str(Path(folder)/'index')}
        git('read-tree', published or '--empty', **index)
        git('rm', '--cached', '-r', '--quiet', '--ignore-unmatch', '--', *devices, **index)
        for path, content in files.items():
            blob = git('hash-object', '-w', '--stdin', data=content)
            git('update-index', '--add', '--cacheinfo', f'100644,{blob},{path}', **index)
        commit = git('commit-tree', git('write-tree', **index), '-m', f'Publish {summary}')
    subprocess.run(['git', 'push', f'--force-with-lease={branch}:{published}', 'origin', f'{commit}:{branch}'],
                   cwd=ROOT, check=True)
    print(f'Published {summary} on {BRANCH}:\n  {PAGES}')
    for device in devices:
        print(f"  {PAGES}{device}/{TARGETS[device].update_file or 'install.json'}")
    print('GitHub Pages serves it within minutes (its settings: deploy from the branch gh-pages, root).')


def main():
    built = [device for device in TARGETS if (ROOT/f'build/{device}-install/install.json').is_file()]
    parser = argparse.ArgumentParser(prog='python3 -m tools.package.publish', description=__doc__)
    parser.add_argument('device', nargs='*', help=f"{', '.join(TARGETS)} (default: all that are built)")
    wanted = parser.parse_args().device
    if missing := [device for device in wanted if device not in built]:
        parser.error('not built: ' + ' '.join(f'make {device}' for device in missing))
    if not built:
        parser.error('no release is built')
    try:
        publish([device for device in built if not wanted or device in wanted])
    except subprocess.CalledProcessError as error:
        parser.exit(1, f"Cannot publish: {error}\n{(error.stderr or b'').decode(errors='replace')}\n")
    except (OSError, RuntimeError) as error:
        parser.exit(1, f'Cannot publish: {error}\n')


if __name__ == '__main__':
    main()
