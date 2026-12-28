# littlefs

[littlefs](https://github.com/littlefs-project/littlefs) v2.11.3, BSD
licensed (`LICENSE.md`). `lfs.c` has two changes of ours, both checked against
a model of files with random seeks, writes, reads, truncations, syncs, reopens
and remounts:

- A write inside a file copies the original tail through a 512-byte buffer
  (`lfs_file_copyorig`) rather than a byte at a time, and a forward seek while
  writing, within what the file held, copies only up to the new position and
  goes on writing, so ascending writes copy the tail once, at the flush.
- `lfs_bd_cmp` and `lfs_bd_crc` read 512 bytes at a time rather than 8.

| File | SHA-256 |
| --- | --- |
| `lfs.c` | `dae645d4e06394650b5bf8722701406fcad9f6622dd9d17e31d053aa4ae4c544` |
| `lfs.c` upstream | `a36d6a095785ddea9571d541d68d3e4ef01d5b255a99d17d3f07fb6ea60ea132` |
| `lfs.h` | `b1befd7288d08815accc8f9af744c55686c0b9e3ac0061c32ceee38a1b3eb96d` |
| `lfs_util.h` | `548d46aa524dc7449e16739286c1a422a52f9de727ff0be0c2ffc5593f5ca981` |
