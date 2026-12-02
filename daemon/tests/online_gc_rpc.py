"""Online incremental GC, online revision forget, and multi-batch crash atomicity."""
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


def run(*args, binary=BIN, check=True):
    p = subprocess.run([binary, *map(str, args)], capture_output=True, timeout=60)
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


def test_online_gc_and_retention():
    with tempfile.TemporaryDirectory(prefix='ff-ogc-', dir='/tmp') as tmp:
        root = Path(tmp)
        db = root / 'db'
        runtime = root / 'run'
        runtime.mkdir(mode=0o700)
        sock = runtime / 'control.sock'

        run('init', db)
        proc = start_daemon(db, sock)
        try:
            rpc(sock, 'fs-init')
            rpc(sock, 'fs-write', '/keep', b'retained-bytes')
            rpc(sock, 'fs-snapshot', 'base')
            rpc(sock, 'fs-fork', 'base', 'temp-branch')
            rpc(sock, 'fs-write', '/branch-only', b'branch-data' * 1000, '--world', 'temp-branch')
            rpc(sock, 'fs-snapshot', 'temp-snap', '--world', 'temp-branch')

            # Acquire an active mutable mount lease on main and a read-only mount lease on temp-snap.
            s_main = json.loads(rpc(sock, 'session-open', '60000'))['session']
            rpc(sock, 'inode-root', '--world', 'main', '--session', s_main)
            s_rev = json.loads(rpc(sock, 'session-open', '60000'))['session']
            rpc(sock, 'inode-root', '--revision', 'temp-snap', '--session', s_rev)

            # Generate dead objects on main via mount-owner session while mounted.
            for i in range(15):
                rpc(sock, 'fs-write', '/churn', bytes([i + 1]) * 16384, '--world', 'main', '--session', s_main)

            # Forget-revision must reject while temp-snap is mounted (EBUSY).
            plan = json.loads(rpc(sock, 'fs-forget-revision-plan', 'temp-snap'))
            code, msg = rpc_raw(sock, 'fs-forget-revision', 'temp-snap', plan['token'])
            assert code != 0 and b'mount' in msg, (code, msg)

            # Close read-only mount session -> forget-revision succeeds online!
            rpc(sock, 'session-close', s_rev)
            plan = json.loads(rpc(sock, 'fs-forget-revision-plan', 'temp-snap'))
            forgot = json.loads(rpc(sock, 'fs-forget-revision', 'temp-snap', plan['token']))
            assert forgot['revision'] == 'temp-snap' and forgot['collected_objects'] == 0

            # Stale token rejected after another mutation.
            dplan = json.loads(rpc(sock, 'fs-discard-plan', 'temp-branch'))
            discarded = json.loads(rpc(sock, 'fs-discard', 'temp-branch', dplan['token']))
            assert discarded['world'] == 'temp-branch'
            code, msg = rpc_raw(sock, 'fs-forget-revision', 'temp-snap', plan['token'])
            assert code != 0, (code, msg)

            # Pin a directory cursor on main, then mutate main so pinned manifest is superseded.
            rpc(sock, 'fs-mkdir', '/dir', '--world', 'main', '--session', s_main)
            for i in range(6):
                rpc(sock, 'fs-write', f'/dir/f{i}', f'v0-{i}'.encode(), '--world', 'main', '--session', s_main)
            cur = json.loads(rpc(sock, 'fs-dir-open', '/dir', '--world', 'main', '--session', s_main))['cursor']
            p1 = json.loads(rpc(sock, 'fs-dir-page', cur, '2', '--world', 'main', '--session', s_main))
            assert len(p1['names']) == 2 and not p1['eof']
            for i in range(6):
                rpc(sock, 'fs-unlink', f'/dir/f{i}', '--world', 'main', '--session', s_main)

            before_objs = json.loads(rpc(sock, 'status'))['indexed_objects']

            # Run async background GC via gc-start while main is mounted & cursor is open!
            started = json.loads(rpc(sock, 'gc-start', '16', '32', '8', '1', '2'))
            assert started['active']
            deadline = time.monotonic() + 20
            while True:
                st = json.loads(rpc(sock, 'gc-status'))
                if not st['active']:
                    break
                assert time.monotonic() < deadline, st
                time.sleep(0.02)
            assert st['rounds_completed'] == 1
            assert st['rounds_failed'] == 0
            assert st['collected_objects'] > 0
            assert st['reclaimed_bytes'] > 0

            after_objs = json.loads(rpc(sock, 'status'))['indexed_objects']
            assert after_objs < before_objs, (before_objs, after_objs)

            # Directory cursor opened before GC must still finish reading original 6 entries!
            p2 = json.loads(rpc(sock, 'fs-dir-entries', cur, '10', '--world', 'main', '--session', s_main))
            assert len(p2['entries']) == 4 and p2['eof']
            rpc(sock, 'fs-dir-close', cur, '--world', 'main', '--session', s_main)

            # Manual stepped GC via gc-begin / gc-step collects the newly unpinned cursor manifest!
            st = json.loads(rpc(sock, 'gc-begin', '8', '16', '4', '0', '67108864'))
            assert st['active']
            # Second concurrent gc-begin must fail with EBUSY.
            code, _ = rpc_raw(sock, 'gc-begin')
            assert code != 0
            while st['active']:
                st = json.loads(rpc(sock, 'gc-step'))
            assert st['rounds_completed'] == 2
            assert st['collected_objects'] > 0

            # Synchronous gc-run is idempotent when clean.
            idle = json.loads(rpc(sock, 'gc-run'))
            assert not idle['active'] and idle['collected_objects'] == 0

            assert rpc(sock, 'fs-cat', '/keep', '--revision', 'base') == b'retained-bytes'
            rpc(sock, 'session-close', s_main)
        finally:
            stop_daemon(proc)

        run('check', db)
        run('fs-check', db)
        run('fs-check', db, '--revision', 'base')
        assert run('fs-cat', db, '/keep', '--revision', 'base').stdout == b'retained-bytes'


def test_multi_batch_crash_atomicity():
    with tempfile.TemporaryDirectory(prefix='ff-ogc-crash-', dir='/tmp') as tmp:
        root = Path(tmp)
        baseline = root / 'baseline'
        run('init', baseline)
        run('fs-init', baseline)
        inp = root / 'in'
        inp.write_bytes(b'baseline-keep')
        run('fs-write', baseline, '/keep', inp)
        run('fs-snapshot', baseline, 'base')
        for i in range(16):
            inp.write_bytes(bytes([i + 1]) * 8192)
            run('fs-write', baseline, '/churn', inp)

        for stage in ('gc_batch_before_write', 'gc_batch_after_write'):
            db = root / f'db-{stage}'
            shutil.copytree(baseline, db)
            runtime = root / f'run-{stage}'
            runtime.mkdir(mode=0o700)
            sock = runtime / 'control.sock'
            env = {**os.environ, 'FORKFS_TEST_CRASH': stage}
            proc = start_daemon(db, sock, binary=FAULT, env=env)
            try:
                try:
                    rpc_raw(sock, 'gc-run', '16', '16', '2', '0')
                except (OSError, AssertionError):
                    pass
                rc = proc.wait(timeout=15)
                assert rc == 86, (stage, rc)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=15)

            # Repository must be 100% consistent immediately after mid-sweep crash!
            run('check', db)
            run('fs-check', db)
            run('fs-check', db, '--revision', 'base')
            assert run('fs-cat', db, '/keep', '--revision', 'base').stdout == b'baseline-keep'
            # Subsequent collection cleanly reclaims all remaining dead objects.
            collected = json.loads(run('gc', db).stdout)['collected_objects']
            assert collected > 0, (stage, collected)
            run('check', db)
            assert json.loads(run('gc', db).stdout)['collected_objects'] == 0


test_online_gc_and_retention()
test_multi_batch_crash_atomicity()
print('online GC RPC, online revision forget, and multi-batch crash atomicity passed')
