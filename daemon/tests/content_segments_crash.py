"""Segment rollover, physical reclamation, crash barriers, and segment I/O errors."""
import errno
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

BIN, FAULT = sys.argv[1:3]


def run(*args, binary=BIN, env=None, check=True):
    p = subprocess.run([binary, *map(str, args)], capture_output=True, timeout=60, env=env)
    if check:
        assert p.returncode == 0, (args, p.stdout, p.stderr)
    return p


def rpc_raw(endpoint, *fields):
    payload = struct.pack('<I', len(fields))
    for f in fields:
        b = f if isinstance(f, bytes) else str(f).encode()
        payload += struct.pack('<I', len(b)) + b
    frame = b'FFRPC001' + struct.pack('<I', len(payload)) + payload
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(15)
        s.connect(str(endpoint))
        s.sendall(frame)
        def exact(n):
            buf = bytearray()
            while len(buf) < n:
                chunk = s.recv(n - len(buf))
                assert chunk, 'truncated RPC reply'
                buf.extend(chunk)
            return bytes(buf)
        hdr = exact(12)
        assert hdr[:8] == b'FFRSP001', hdr
        length = struct.unpack('<I', hdr[8:12])[0]
        body = exact(length)
        code = struct.unpack('<I', body[:4])[0]
        return code, body[4:]


def rpc(endpoint, *fields):
    code, data = rpc_raw(endpoint, *fields)
    assert code == 0, (fields, code, data)
    return data


def start_daemon(db, sock, binary=BIN, env=None):
    proc = subprocess.Popen(
        [binary, 'serve', str(db), '--socket', str(sock), '--rpc'],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env,
    )
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise AssertionError((proc.returncode, proc.stdout.read(), proc.stderr.read()))
        if sock.exists():
            try:
                rpc(sock, 'status')
                return proc
            except OSError:
                pass
        time.sleep(0.05)
    proc.terminate()
    raise AssertionError('daemon failed to start')


def stop_daemon(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=15)


def seg_files(db):
    return sorted((db / 'segments').glob('DATA-*.seg'))


def seg_total_bytes(db):
    return sum(p.stat().st_size for p in seg_files(db))


def test_rollover_and_physical_reclaim():
    with tempfile.TemporaryDirectory(prefix='ff-seg-roll-', dir='/tmp') as tmp:
        root = Path(tmp)
        db = root / 'db'
        runtime = root / 'run'
        runtime.mkdir(mode=0o700)
        sock = runtime / 'control.sock'
        env = {**os.environ, 'FORKFS_TEST_SEGMENT_LIMIT': '131072'}

        run('init', db, binary=FAULT, env=env)
        proc = start_daemon(db, sock, binary=FAULT, env=env)
        try:
            rpc(sock, 'fs-init')
            rpc(sock, 'fs-write', '/keep', b'pinned-forever')
            rpc(sock, 'fs-snapshot', 'base')
            # Write > 600 KiB of churn so multiple 128 KiB segments roll over.
            for i in range(12):
                rpc(sock, 'fs-write', '/churn', bytes([i + 1]) * 56000)
            rpc(sock, 'fs-unlink', '/churn')

            before_files = seg_files(db)
            before_bytes = seg_total_bytes(db)
            assert len(before_files) >= 5, before_files
            assert before_bytes >= 600000, before_bytes

            st = json.loads(rpc(sock, 'gc-run'))
            assert not st['active'] and st['collected_objects'] > 0
            assert st['segments_unlinked'] >= 4, st
            assert st['segment_bytes_reclaimed'] >= 500000, st

            after_bytes = seg_total_bytes(db)
            assert after_bytes < before_bytes // 5, (before_bytes, after_bytes)
            assert rpc(sock, 'fs-cat', '/keep', '--revision', 'base') == b'pinned-forever'
        finally:
            stop_daemon(proc)

        run('check', db)
        run('fs-check', db)
        run('fs-check', db, '--revision', 'base')


def test_segment_write_and_relocate_crashes():
    with tempfile.TemporaryDirectory(prefix='ff-seg-crash-', dir='/tmp') as tmp:
        root = Path(tmp)
        baseline = root / 'baseline'
        inp = root / 'in'
        env_small = {**os.environ, 'FORKFS_TEST_SEGMENT_LIMIT': '131072'}
        run('init', baseline, binary=FAULT, env=env_small)
        run('fs-init', baseline, binary=FAULT, env=env_small)
        inp.write_bytes(b'old-keep')
        run('fs-write', baseline, '/keep', inp, binary=FAULT, env=env_small)
        run('fs-snapshot', baseline, 'base', binary=FAULT, env=env_small)

        # 1. Crash during segment write (before LevelDB metadata publication).
        for stage in ('segment_after_header_tmp', 'segment_before_append', 'segment_after_append', 'segment_after_sync'):
            db = root / f'db-{stage}'
            shutil.copytree(baseline, db)
            inp.write_bytes(b'new-uncommitted' * 2000)
            p = run('fs-write', db, '/keep', inp, binary=FAULT,
                    env={**env_small, 'FORKFS_TEST_CRASH': stage}, check=False)
            assert p.returncode == 86, (stage, p.returncode, p.stderr)
            # Old state must be 100% intact and verifiable (including offline GC)!
            run('check', db)
            run('fs-check', db)
            run('gc', db)
            assert run('fs-cat', db, '/keep').stdout == b'old-keep'
            # Writing after crash recovers cleanly onto a fresh/valid tail.
            inp.write_bytes(b'after-recovery')
            run('fs-write', db, '/keep', inp)
            assert run('fs-cat', db, '/keep').stdout == b'after-recovery'
            run('check', db)

        # 2. Crash during segment relocation / compaction: write both live /keep
        # and dead /churn in one resident process so they share a single segment
        # that becomes >40% dead and forces Phase B relocation.
        churn_base = root / 'churn-base'
        churn_run = root / 'churn-run'
        churn_run.mkdir(mode=0o700)
        churn_sock = churn_run / 'control.sock'
        run('init', churn_base, binary=FAULT)
        p_setup = start_daemon(churn_base, churn_sock, binary=FAULT)
        try:
            rpc(churn_sock, 'fs-init')
            rpc(churn_sock, 'fs-write', '/keep', b'old-keep')
            rpc(churn_sock, 'fs-snapshot', 'base')
            for i in range(6):
                rpc(churn_sock, 'fs-write', '/churn', bytes([i + 1]) * 30000)
            rpc(churn_sock, 'fs-unlink', '/churn')
        finally:
            stop_daemon(p_setup)
        assert len(seg_files(churn_base)) == 1, seg_files(churn_base)

        for stage in ('segment_relocate_after_sync', 'segment_relocate_before_write', 'segment_relocate_after_write'):
            db = root / f'db-{stage}'
            shutil.copytree(churn_base, db)
            p = run('gc', db, binary=FAULT,
                    env={**os.environ, 'FORKFS_TEST_CRASH': stage}, check=False)
            assert p.returncode == 86, (stage, p.returncode, p.stderr)
            # Repository must pass full check immediately after relocation crash!
            run('check', db)
            run('fs-check', db)
            run('fs-check', db, '--revision', 'base')
            assert run('fs-cat', db, '/keep', '--revision', 'base').stdout == b'old-keep'
            # Re-running GC finishes reclaiming any remaining orphaned segments cleanly.
            run('gc', db)
            run('check', db)


def test_segment_io_errors_fail_closed():
    with tempfile.TemporaryDirectory(prefix='ff-seg-io-', dir='/tmp') as tmp:
        root = Path(tmp)
        baseline = root / 'baseline'
        inp = root / 'in'
        run('init', baseline)
        run('fs-init', baseline)
        inp.write_bytes(b'stable-content')
        run('fs-write', baseline, '/file', inp)
        run('fs-snapshot', baseline, 'base')

        for op, code in (('segment-header', errno.ENOSPC), ('segment-append', errno.ENOSPC), ('segment-sync', errno.EIO)):
            db = root / f'db-{op}'
            shutil.copytree(baseline, db)
            runtime = root / f'run-{op}'
            runtime.mkdir(mode=0o700)
            sock = runtime / 'control.sock'
            armed = root / f'armed-{op}'
            armed.unlink(missing_ok=True)
            env = {
                **os.environ,
                'FORKFS_TEST_IO_ERROR': f'{op}:{code}',
                'FORKFS_TEST_IO_ERROR_FILE': str(armed),
            }
            proc = start_daemon(db, sock, binary=FAULT, env=env)
            try:
                assert rpc(sock, 'fs-cat', '/file') == b'stable-content'
                assert json.loads(rpc(sock, 'status'))['storage_metrics']['segment_files'] > 0
                armed.touch()
                rc, msg = rpc_raw(sock, 'fs-write', '/file', b'fail-payload' * 1000)
                assert rc == code + 1, (op, code, rc, msg)
                st = json.loads(rpc(sock, 'status'))
                assert st['requires_reopen'] is True, st
                segments = list((db / 'segments').glob('DATA-*.seg'))
                assert st['storage_metrics']['segment_files'] == len(segments), st
                assert st['storage_metrics']['segment_bytes'] == sum(p.stat().st_size for p in segments), st
            finally:
                stop_daemon(proc)
            # After reopen, old state is completely preserved and verifiable (including offline GC).
            run('check', db)
            run('fs-check', db)
            run('gc', db)
            assert run('fs-cat', db, '/file').stdout == b'stable-content'
            assert run('fs-cat', db, '/file', '--revision', 'base').stdout == b'stable-content'


test_rollover_and_physical_reclaim()
test_segment_write_and_relocate_crashes()
test_segment_io_errors_fail_closed()
print('content segments rollover, physical reclaim, crash barriers, and IO errors passed')
