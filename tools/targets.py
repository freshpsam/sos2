"""Release identities shared by the kernel build, device packagers, publisher and Updater."""
from dataclasses import dataclass
import json
from pathlib import Path
import sys

from native_sources import write_if_changed

MIB = 1 << 20
# The installed Android image limit shared by lk2nd and the tablet updater.
ANDROID_BOOT_LIMIT = 32 * MIB - MIB // 2
PAGES = 'https://freshpsam.github.io/sos2/'


@dataclass(frozen=True)
class Target:
    name: str
    arch: str
    board: str
    title: str
    noun: str
    wifi: bool
    boot_limit: int
    system_update: bool = True

    @property
    def catalog(self):
        return 'apps-' + self.arch

    @property
    def update_file(self):
        return f'sos2-{self.name}.update' if self.system_update else None


TARGETS = {target.name: target for target in (
    Target('redmi2', 'arm32', 'redmi2-wt88047', 'Redmi 2', 'phone', True, ANDROID_BOOT_LIMIT),
    Target('gta7lite', 'arm64', 'gta7litewifi', 'Galaxy Tab A7 Lite', 'tablet', True, ANDROID_BOOT_LIMIT),
    Target('nexus5', 'arm32', 'lge-hammerhead', 'Nexus 5', 'phone', True, 22 * MIB),
    Target('x64', 'x64', 'x64', 'PC', 'PC', False, 64 * MIB),
    Target('x86', 'x86', 'x86', 'v86 emulator', 'PC', False, 64 * MIB, system_update=False),
)}


def updater_header(directory, arch):
    """Each architecture's existing default device comes first, followed by its QEMU entry."""
    targets = [t for t in TARGETS.values() if t.arch == arch]
    rows = []
    for target in targets:
        url = json.dumps(f'{PAGES}{target.name}/{target.update_file}') if target.update_file else '0'
        rows.append(f'    {{{json.dumps(target.board)}, {url}, {json.dumps(target.noun)}, {int(target.wifi)}}},')
    rows.append(f'    {{"qemu", 0, "emulator", {int(targets[0].wifi)}}},')
    write_if_changed(directory/'update_targets.h',
                     f'#define APPS_URL "{PAGES}{targets[0].catalog}/"\n'
                     'static const struct device devices[] = {\n' + '\n'.join(rows) + '\n};\n')


if __name__ == '__main__':
    # Make selects the compiler and passes the same identity and bounds that provision the image.
    write_if_changed(Path(sys.argv[1]), ''.join(
        f'GOAL_ARCH_{t.name} := {t.arch}\n'
        f'TARGET_FLAGS_{t.name} := -DSOS2_UPDATE_BOARD_ID=\'"{t.board}"\' -DSYSTEM_BOOT_LIMIT={t.boot_limit}\n'
        for t in TARGETS.values()))
