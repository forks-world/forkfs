"""Test FFRPC002 persistent keep-alive connections and compound single-RPC inode operations."""
import errno
import json
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile

BIN = sys.argv[1]


def run(*args):
    p = subprocess.run([BIN, *map(str, args)], capture_output=True, timeout=30)
    assert p.returncode == 0, (args, p.stdout, p.stderr)
    return p.stdout


def encode_frame(magic, *fields):
    raw_fields = [f if isinstance(f, bytes) else str(f).encode() for f in fields]
    payload = struct.pack('<I', len(raw_fields)) + b''.join(struct.pack('<I', len(f)) + f for f in raw_fields)
    return magic + struct.pack('<I', len(payload)) + payload


def recv_exact(sock, count):
    buf = bytearray()
    while len(buf) < count:
        chunk = sock.recv(count - len(buf))
        assert chunk, 'truncated RPC reply'
        buf.extend(chunk)
    return bytes(buf)


def exchange(sock, *fields, magic=b'FFRPC002', expected_code=0):
    sock.sendall(encode_frame(magic, *fields))
    hdr = recv_exact(sock, 12)
    assert hdr[:8] == b'FFRSP001', hdr
    length = struct.unpack('<I', hdr[8:12])[0]
    body = recv_exact(sock, length)
    code = struct.unpack('<I', body[:4])[0]
    assert code == expected_code, (fields[:3], code, expected_code, body[4:])
    return body[4:]


def main():
    with tempfile.TemporaryDirectory(prefix='ff-ka-', dir='/tmp') as tmp:
        root = Path(tmp)
        db = root / 'db'
        sock = root / 'control.sock'
        run('init', db)
        run('fs-init', db)
        proc = subprocess.Popen(
            [BIN, 'serve', str(db), '--socket', str(sock), '--rpc', '--buffered', '--flush-ms', '0'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            assert select.select([proc.stdout], [], [], 10)[0], 'daemon failed to become ready'
            assert json.loads(proc.stdout.readline())['state'] == 'leveldb'

            # Verify FFRPC001 still closes immediately after one reply (backward compatibility).
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s1:
                s1.settimeout(5)
                s1.connect(str(sock))
                exchange(s1, 'status', magic=b'FFRPC001')
                assert s1.recv(1) == b''

            # Verify maximum-sized (256 KiB) binary RPC reads/writes and sparse chunk gaps.
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sb:
                sb.settimeout(15)
                sb.connect(str(sock))
                bsession = json.loads(exchange(sb, 'session-open', '60000'))['session']
                bsel = ('--world', 'main', '--session', bsession)
                broot = json.loads(exchange(sb, 'inode-root', *bsel))['inode']['inode_id']
                chunk_size = 64 * 1024
                block = bytes(range(256)) * (chunk_size // 256)
                entry = json.loads(exchange(sb, 'inode-create-file', broot, 'read-binary', str(0o644), *bsel))
                handle = json.loads(exchange(sb, 'inode-open', entry['inode']['inode_id'], 'rw', *bsel))['handle']
                exchange(sb, 'fs-hwrite', handle, 0, block, *bsel)
                exchange(sb, 'fs-hwrite', handle, 4 * chunk_size, b'tail', *bsel)
                assert exchange(sb, 'fs-hread', handle, 0, 4 * chunk_size, *bsel) == block + bytes(3 * chunk_size)
                assert exchange(sb, 'fs-hread', handle, 4 * chunk_size, 8, *bsel) == b'tail'
                exchange(sb, 'fs-hwrite', handle, 0, block * 4, *bsel)
                assert exchange(sb, 'fs-hread', handle, 0, 4 * chunk_size, *bsel) == block * 4
                exchange(sb, 'fs-close', handle, *bsel)
                exchange(sb, 'session-close', bsession)

            # Verify FFRPC002 keeps the connection open across 100+ mixed ops + app errors.
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(15)
                s.connect(str(sock))
                st0 = json.loads(exchange(s, 'status'))
                m0 = st0['storage_metrics']

                # Application error must not tear down the persistent keep-alive socket.
                exchange(s, 'fs-cat', '/does-not-exist', expected_code=errno.ENOENT + 1)

                session = json.loads(exchange(s, 'session-open', '60000'))['session']
                sel = ('--world', 'main', '--session', session)
                root_id = json.loads(exchange(s, 'inode-root', *sel))['inode']['inode_id']

                for i in range(25):
                    cr = json.loads(exchange(s, 'inode-create-file', root_id, f'f{i}', str(0o644), *sel))
                    assert cr['inode']['mode'] == 0o644 and cr['parent']['inode_id'] == root_id
                    h = json.loads(exchange(s, 'inode-open', cr['inode']['inode_id'], 'rw', *sel))['handle']
                    wb = json.loads(exchange(s, 'inode-hwriteback-stat', h, '0', b'A' * 4096, *sel))
                    assert wb['size'] == 4096
                    xa = json.loads(exchange(s, 'fs-hxattr-set-attrs', h, 'user.k', 'create', b'v', *sel))
                    assert xa['inode_id'] == cr['inode']['inode_id']
                    exchange(s, 'fs-close', h, *sel)

                st_dirty = json.loads(exchange(s, 'status'))
                md = st_dirty['storage_metrics']
                assert md['buffered_commits'] >= 75, md
                assert md['wal_sync_calls'] == m0['wal_sync_calls'], (m0, md)

                # Explicit inode-sync barrier flushes without advancing last_committed_seq.
                seq_before = st_dirty['last_committed_seq']
                st_synced = json.loads(exchange(s, 'inode-sync', *sel))
                assert st_synced['last_committed_seq'] == seq_before
                assert st_synced['storage_metrics']['wal_sync_calls'] == m0['wal_sync_calls'] + 1

                cr = json.loads(exchange(s, 'inode-create-file', root_id, 'created', str(0o600), *sel))
                assert cr['inode'] == json.loads(exchange(s, 'fs-lstat', '/created', *sel))
                assert cr['parent'] == json.loads(exchange(s, 'fs-lstat', '/', *sel))
                create_seq = json.loads(exchange(s, 'status'))['last_committed_seq']
                exchange(s, 'inode-create-file', root_id, 'created', str(0o644), *sel,
                         expected_code=errno.EEXIST + 1)
                assert json.loads(exchange(s, 'status'))['last_committed_seq'] == create_seq

                # Compound symlink, readlink-attrs, hardlink-attrs, mkdir-attrs, rename-attrs, remove-attrs.
                parent_before = json.loads(exchange(s, 'fs-lstat', '/', *sel))
                dr = json.loads(exchange(s, 'inode-mkdir-attrs', root_id, 'sub', str(0o755), *sel))
                assert dr['inode']['directory'] and dr['inode']['links'] == 2
                assert dr['inode'] == json.loads(exchange(s, 'fs-lstat', '/sub', *sel))
                assert dr['parent'] == json.loads(exchange(s, 'fs-lstat', '/', *sel))
                assert dr['parent']['links'] == parent_before['links'] + 1
                mkdir_seq = json.loads(exchange(s, 'status'))['last_committed_seq']
                exchange(s, 'inode-mkdir-attrs', root_id, 'sub', str(0o700), *sel,
                         expected_code=errno.EEXIST + 1)
                assert json.loads(exchange(s, 'status'))['last_committed_seq'] == mkdir_seq
                f0 = json.loads(exchange(s, 'inode-lookup', root_id, 'f0', *sel))
                ln = json.loads(exchange(s, 'inode-link-attrs', f0['inode_id'], dr['inode']['inode_id'], 'hard', *sel))
                assert ln['inode']['links'] == 2 and ln['parent']['inode_id'] == dr['inode']['inode_id']
                target = './不存在/'
                sl = json.loads(exchange(s, 'inode-symlink-attrs', root_id, 'sym', target, *sel))
                link_id = sl['inode']['inode_id']
                rl = json.loads(exchange(s, 'inode-readlink-attrs', link_id, *sel))
                assert bytes.fromhex(rl['target_hex']) == target.encode()
                assert rl['inode'] == json.loads(exchange(s, 'fs-lstat', '/sym', *sel))
                assert exchange(s, 'inode-readlink', link_id, *sel) == target.encode()
                exchange(s, 'inode-readlink-attrs', f0['inode_id'], *sel, expected_code=errno.EINVAL + 1)
                rn = json.loads(exchange(s, 'inode-rename-attrs', root_id, 'sym', root_id, 'sym2',
                                         sl['inode']['inode_id'], '-', '-', *sel))
                assert rn['item']['inode_id'] == sl['inode']['inode_id'] and rn['over'] is None
                assert json.loads(exchange(s, 'inode-readlink-attrs', link_id, *sel)) == {
                    'target_hex': target.encode().hex(), 'inode': rn['item'],
                }
                # Mismatched handle/inode pairing must be rejected before mutating.
                h_other = json.loads(exchange(s, 'inode-open', f0['inode_id'], 'r', *sel))['handle']
                exchange(s, 'inode-remove-attrs', root_id, 'sym2', sl['inode']['inode_id'], 'file', h_other, *sel,
                         expected_code=errno.EINVAL + 1)
                exchange(s, 'inode-rename-attrs', root_id, 'sym2', root_id, 'f1', sl['inode']['inode_id'],
                         json.loads(exchange(s, 'inode-lookup', root_id, 'f1', *sel))['inode_id'], h_other, *sel,
                         expected_code=errno.EINVAL + 1)
                exchange(s, 'fs-close', h_other, *sel)
                rm = json.loads(exchange(s, 'inode-remove-attrs', root_id, 'sym2',
                                         sl['inode']['inode_id'], 'file', '-', *sel))
                assert rm['item']['links'] == 0 and rm['parent']['inode_id'] == root_id
                exchange(s, 'inode-readlink-attrs', link_id, *sel, expected_code=errno.ESTALE + 1)

                exchange(s, 'session-close', session)
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait(timeout=15)
                assert proc.returncode == 0

        run('check', db)
        run('fs-check', db)
        assert run('fs-cat', db, '/f0') == b'A' * 4096
        assert run('fs-cat', db, '/sub/hard') == b'A' * 4096
        print('FFRPC002 keep-alive, compound single-RPC inode ops, and buffered sync integration passed')


if __name__ == '__main__':
    main()
