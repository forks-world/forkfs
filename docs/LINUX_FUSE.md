# Linux FUSE frontend (`forkfs-fuse`)

`WFS_FUSE=ON` builds `linux/fuse/forkfs-fuse`, a revision-backed Linux frontend using
`libfuse3` low-level operations (`fuse_lowlevel_ops`). Like `macos/forkfs`, it links only
the RPC client and `libfuse3` — never LevelDB or OpenSSL directly — and talks to a resident
`forkfsd` over an `AF_UNIX` control socket using session-scoped `inode-*`, `fs-h*`, and
`fs-dir-*` RPCs.

## Build

Install `libfuse3` development headers and `fusermount3` (`fuse3-devel` on Fedora,
`libfuse3-dev fuse3` on Ubuntu/Debian), plus OpenSSL development headers for `forkfsd`:

```sh
git submodule update --init third_party/leveldb third_party/smallstring third_party/fmt
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release -DWFS_FUSE=ON
cmake --build build/Release --parallel 4
ctest --test-dir build/Release --output-on-failure --no-tests=error
```

## Mount and unmount

Use `scripts/mount-forkfs-linux.py` to launch `forkfsd` and `forkfs-fuse` together in the
foreground (no root required):

```sh
python3 scripts/mount-forkfs-linux.py \
  build/Release/daemon/forkfsd \
  build/Release/linux/fuse/forkfs-fuse \
  "$HOME/project.forkfs" "$HOME/Worlds/demo" \
  --runtime "$HOME/.forkfs/run/demo" --world main --initialize --buffered
```

- `--buffered` (optional, `--flush-ms 50` by default) enables buffered group-commit
  durability in `forkfsd`: normal file/directory writes batch segment and LevelDB WAL
  syncs, while `fsync(2)` (`inode-sync`), `fs-sync`, `fs-snapshot`, `fs-fork`,
  `fs-restore`, `fs-merge`, GC, and clean shutdown remain strict durability barriers.
- `--writeback` enables `FUSE_CAP_WRITEBACK_CACHE` for kernel page-cache coalescing on
  writable World mounts.
- `--revision NAME` mounts an immutable revision read-only (`-o ro`, rejecting mutations
  with `EROFS`).
- While mounted, you can run live `forkfsd request <runtime>/control.sock fs-snapshot ...`
  and `fs-fork ...` against the same resident daemon.
- Ctrl-C or `SIGTERM` unmounts via `fusermount3 -u`, closes the RPC session, flushes
  buffered commits, and stops `forkfsd`.
