"""The devices' releases: their names, boards and limits, which the kernel build, the packagers,
the publisher and Update share."""
from dataclasses import dataclass

MIB = 1 << 20
# What lk2nd leaves of the Redmi 2's 32 MiB boot partition. The tablet's
# holds as much more as its kernel and Update never use.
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
    def update_file(self):
        return f'sos2-{self.name}.update' if self.system_update else None


TARGETS = {target.name: target for target in (
    Target('redmi2', 'arm32', 'redmi2-wt88047', 'Redmi 2', 'phone', True, ANDROID_BOOT_LIMIT),
    Target('gta7lite', 'arm64', 'gta7litewifi', 'Galaxy Tab A7 Lite', 'tablet', True, ANDROID_BOOT_LIMIT),
    Target('nexus5', 'arm32', 'lge-hammerhead', 'Nexus 5', 'phone', True, 22 * MIB),
    Target('x64', 'x64', 'x64', 'PC', 'PC', False, 64 * MIB),
    Target('x86', 'x86', 'x86', 'v86 emulator', 'PC', False, 64 * MIB, system_update=False),
)}

if __name__ == '__main__':
    # For make: each device's architecture, and its kernel's name and bounds.
    for target in TARGETS.values():
        print(f'GOAL_ARCH_{target.name} := {target.arch}')
        print(f'TARGET_FLAGS_{target.name} := -DSOS2_UPDATE_BOARD_ID=\'"{target.board}"\' '
              f'-DSYSTEM_BOOT_LIMIT={target.boot_limit}')
