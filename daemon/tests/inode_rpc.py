"""Inode RPC mount leases, identity after rename, orphan I/O and atomic attributes."""
import errno
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
BIN=sys.argv[1]
with tempfile.TemporaryDirectory(prefix='ff-inode-',dir='/tmp') as tmp:
    root=Path(tmp);db=root/'db';endpoint=root/'control.sock'
    def cli(*args):
        p=subprocess.run([BIN,*map(str,args)],capture_output=True,timeout=15)
        assert p.returncode==0,(args,p.stderr)
        return p.stdout
    cli('init',db);cli('fs-init',db);cli('fs-snapshot',db,'base')
    proc=subprocess.Popen([BIN,'serve',str(db),'--socket',str(endpoint),'--rpc'],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    def raw(fields):
        fields=[x if isinstance(x,bytes) else str(x).encode() for x in fields]
        body=struct.pack('<I',len(fields))+b''.join(struct.pack('<I',len(x))+x for x in fields)
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(15);sock.connect(str(endpoint));sock.sendall(b'FFRPC001'+struct.pack('<I',len(body))+body)
            def read(n):
                result=b''
                while len(result)<n:
                    data=sock.recv(n-len(result));assert data,'truncated reply';result+=data
                return result
            header=read(12);assert header[:8]==b'FFRSP001';payload=read(struct.unpack('<I',header[8:])[0])
            return struct.unpack('<I',payload[:4])[0],payload[4:]
    def rpc(*fields,error=None):
        code,value=raw(fields)
        assert code==(0 if error is None else error+1),(fields,code,value,error)
        return value
    def obj(*fields,**kw):
        data=rpc(*fields,**kw);return json.loads(data) if data else None
    try:
        end=time.monotonic()+10
        while True:
            assert proc.poll() is None,proc.communicate()
            try:
                if raw(['status'])[0]==0:break
            except (OSError,AssertionError):pass
            assert time.monotonic()<end;time.sleep(.01)
        session=obj('session-open','60000')['session'];sel=['--session',session]
        info=obj('inode-root',*sel);rid=info['inode']['inode_id'];assert info['repository']
        assert obj('inode-space',*sel)['block_size']>0
        assert obj('fs-volume-name',*sel)['name']=='ForkFS'
        obj('fs-set-volume-name','RPC卷',*sel)
        assert obj('fs-volume-name',*sel)['name']=='RPC卷'
        label_seq=obj('status')['last_committed_seq']
        for invalid_label in ['', '.', '..', 'a/b', 'a\nb', b'a\x00b', b'\xff']:
            rpc('fs-set-volume-name',invalid_label,*sel,error=errno.EINVAL)
        rpc('fs-set-volume-name','x'*256,*sel,error=errno.ENAMETOOLONG)
        assert obj('status')['last_committed_seq']==label_seq
        obj('fs-set-volume-name','ForkFS',*sel)

        other=obj('session-open','60000')['session']
        rpc('inode-root','--session',other,error=errno.EBUSY)
        rpc('fs-mkdir','/foreign',error=errno.EBUSY)
        directory=obj('inode-mkdir',rid,'dir',str(0o700),*sel);did=directory['inode_id'];assert directory['mode']==0o700
        sticky_dir=obj('inode-mkdir',rid,'sticky-dir',str(0o1777),*sel);assert sticky_dir['mode']==0o1777
        sticky_fifo=obj('inode-mkfifo',rid,'sticky-fifo',str(0o1000),*sel);assert sticky_fifo['mode']==0o1000
        sticky_file=obj('inode-create',rid,'sticky-file',str(0o1000),*sel)['handle']
        sticky_info=obj('fs-hstat',sticky_file,*sel);sticky_id=sticky_info['inode_id'];assert sticky_info['mode']==0o1000
        rpc('fs-hchmod',sticky_file,'1777',*sel);assert obj('fs-hstat',sticky_file,*sel)['mode']==0o1777
        rpc('fs-close',sticky_file,*sel)
        sticky_seq=obj('status')['last_committed_seq']
        for invalid in (0o2000,0o4000,0o10000,0x80000000):
            rpc('inode-setattr',sticky_id,str(invalid),'-','-','-',*sel,error=errno.ENOTSUP)
            assert obj('status')['last_committed_seq']==sticky_seq
            assert obj('inode-stat',sticky_id,*sel)['mode']==0o1777
        for opcode,fields in [
            ('inode-setattr',lambda size,mixed:(str(0o711) if mixed else '-',str(size),'99' if mixed else '-','-')),
            ('inode-setattr-times',lambda size,mixed:(str(0o711) if mixed else '-',str(size),'99' if mixed else '-', '88' if mixed else '-', '77' if mixed else '-', '-')),
            ('inode-setattr-flags',lambda size,mixed:(str(0o711) if mixed else '-',str(size),'99' if mixed else '-', '88' if mixed else '-', '77' if mixed else '-', '1' if mixed else '-', '-')),
        ]:
            for size in (0,1):
                for mixed in (False,True):
                    before=obj('status')['last_committed_seq'];old=obj('inode-stat',did,*sel)
                    rpc(opcode,did,*fields(size,mixed),*sel,error=errno.EISDIR)
                    assert obj('status')['last_committed_seq']==before
                    now=obj('inode-stat',did,*sel);assert now==old,(opcode,size,mixed,old,now)
                    assert obj('inode-lookup',rid,'dir',*sel)['inode_id']==did
        handle=obj('inode-create',rid,'file',str(0o600),*sel)['handle']
        st=obj('fs-hstat',handle,*sel);fid=st['inode_id'];assert st['mode']==0o600
        rpc('fs-hwrite',handle,'0',b'abc\x00def',*sel)
        readonly=obj('inode-open',fid,'r',*sel)['handle']
        writeonly=obj('inode-open',fid,'w',*sel)['handle']
        readonly_dup=obj('fs-dup',readonly,*sel)['handle']
        rpc('inode-setattr',fid,'-','1','-',readonly,*sel,error=errno.EBADF)
        assert rpc('fs-hread-next',readonly,'2',*sel)==b'ab'
        before=obj('fs-hstat',readonly,*sel);seq=obj('status')['last_committed_seq']
        cursor=obj('fs-hseek',readonly,'0','cur',*sel)['offset']
        for denied in [('fs-hwrite',readonly,0,b'X'),('fs-hwrite-next',readonly,b'X'),
                       ('fs-hwriteback',readonly,0,b'X'),
                       ('fs-happend',readonly,b'X'),('fs-htruncate',readonly,0),
                       ('inode-setattr',fid,'-','1','-',readonly)]:
            rpc(*denied,*sel,error=errno.EBADF)
        rpc('fs-hread',writeonly,'0','1',*sel,error=errno.EBADF)
        rpc('fs-hread-next',writeonly,'1',*sel,error=errno.EBADF)
        assert obj('fs-hseek',readonly,'0','cur',*sel)['offset']==cursor
        assert obj('fs-hlock',readonly,'exclusive',*sel)['granted']
        assert not obj('fs-hrange-lock',writeonly,'shared','0:1',*sel)['granted']
        after=obj('fs-hstat',readonly,*sel)
        assert before==after and obj('status')['last_committed_seq']==seq
        assert rpc('fs-hread-next',readonly_dup,'1',*sel)==b'c'
        rpc('fs-hlock',readonly,'unlock',*sel)
        rpc('inode-setattr',fid,'-','1','-','invalid-token',*sel,error=errno.EBADF)
        assert rpc('fs-hread',handle,'0','99',*sel)==b'abc\x00def'
        rpc('fs-hstat',handle,'--session',other,error=errno.EBADF)
        rpc('fs-hread',handle,'0','1','--revision','base',*sel,error=errno.EBADF)
        closed_handle=obj('fs-dup',handle,*sel)['handle'];rpc('fs-close',closed_handle,*sel)
        for token in ('missing-handle',closed_handle):
            for operation in [('fs-hstat',token),('fs-dup',token),('fs-close',token),
                              ('fs-hseek',token,'0','cur'),('fs-hlock',token,'shared'),
                              ('fs-hrange-lock',token,'shared','0:1')]:
                rpc(*operation,*sel,error=errno.EBADF)
        rpc('fs-close',readonly,*sel);rpc('fs-hread',readonly,'0','1',*sel,error=errno.EBADF)
        rpc('fs-close',readonly_dup,*sel)
        rpc('fs-close',writeonly,*sel)
        assert rpc('fs-hread',handle,'0','99',*sel)==b'abc\x00def'
        assert obj('inode-seek-region',fid,'2','data',handle,*sel)['offset']==2
        assert obj('inode-seek-region',fid,'0','hole','-',*sel)['offset']==7
        rpc('inode-seek-region',fid,'7','data',handle,*sel,error=errno.ENXIO)
        rpc('inode-seek-region',fid,'0','bad',handle,*sel,error=errno.EINVAL)
        assert obj('fs-hseek-region',handle,'0','hole',*sel)['offset']==7
        assert obj('fs-seek-region','/file','0','data',*sel)['offset']==0
        rpc('inode-seek-region',rid,'0','data',handle,*sel,error=errno.EINVAL)
        rpc('inode-seek-region',fid,'0','data','foreign',*sel,error=errno.EBADF)
        rpc('inode-lookup',rid,'absent',*sel,error=errno.ENOENT)
        rpc('inode-lookup',fid,'child',*sel,error=errno.ENOTDIR)
        rpc('inode-lookup',rid,b'\xff',*sel,error=errno.EINVAL)
        link=obj('inode-symlink',rid,'lookup-link','/file',*sel)
        assert obj('inode-lookup',rid,'lookup-link',*sel)==link
        assert obj('inode-stat',link['inode_id'],*sel)==link
        rpc('inode-dir-open',link['inode_id'],*sel,error=errno.ENOTDIR)
        rpc('inode-remove',rid,'lookup-link',link['inode_id'],'file',*sel)
        rpc('inode-rename',rid,'file',did,'moved',fid,'-',*sel)
        assert obj('inode-stat',fid,*sel)['inode_id']==fid
        assert obj('inode-lookup',did,'moved',*sel)['inode_id']==fid
        dir_link=obj('inode-symlink',rid,'lookup-dir','/dir',*sel)
        cursor=obj('inode-dir-open',dir_link['inode_id'],*sel)['cursor']
        rpc('inode-remove',rid,'lookup-dir',dir_link['inode_id'],'file',*sel)
        assert obj('fs-dir-page',cursor,10,*sel)=={'names':['moved'],'eof':True}
        rpc('fs-dir-close',cursor,*sel)
        obj('inode-link',fid,rid,'alias',*sel)
        assert obj('inode-stat',fid,*sel)['links']==2
        top=obj('inode-mkdir',rid,'x',str(0o700),*sel);topid=top['inode_id'];deep_parent=topid
        component='d'*240;depth=16
        for _ in range(depth):
            deep_parent=obj('inode-mkdir',deep_parent,component,str(0o700),*sel)['inode_id']
        old_path_length=2+depth*(1+len(component))
        new_path_length=1+250+depth*(1+len(component))
        assert old_path_length<=4096<new_path_length,(old_path_length,new_path_length)
        # A long ancestor-symlink alias must not displace a short directory path
        # used by inode child operations (the appended name would exceed 4096).
        sub=obj('inode-mkdir',did,'sub',str(0o700),*sel)['inode_id']
        deep_symlink=obj('inode-symlink',deep_parent,'s','/dir',*sel)['inode_id']
        long_alias='/x/'+'/'.join([component]*depth)+'/s/sub'
        assert len(long_alias)<=4096<len(long_alias)+1+250
        assert obj('fs-lstat',long_alias,*sel)['inode_id']==sub
        child_name='c'*250
        child_file=obj('inode-create',sub,child_name,str(0o600),*sel)
        child_id=obj('fs-hstat',child_file['handle'],*sel)['inode_id']
        rpc('fs-close',child_file['handle'],*sel)
        # Validate the physical hint, then replace it with an alias in the same manifest.
        assert obj('fs-lstat','/dir/sub',*sel)['inode_id']==sub
        assert obj('inode-lookup',sub,child_name,*sel)['inode_id']==child_id
        assert obj('fs-lstat',long_alias,*sel)['inode_id']==sub
        assert obj('inode-lookup',sub,child_name,*sel)['inode_id']==child_id
        deep_file=obj('inode-create',deep_parent,'leaf',str(0o600),*sel);deep_id=obj('fs-hstat',deep_file['handle'],*sel)['inode_id']
        rpc('fs-close',deep_file['handle'],*sel)
        at_limit='a'*(4096-old_path_length-1)
        limit_dir=obj('inode-mkdir',deep_parent,at_limit,str(0o700),*sel)
        assert obj('inode-lookup',deep_parent,at_limit,*sel)==limit_dir
        rpc('inode-lookup',deep_parent,at_limit+'a',*sel,error=errno.ENAMETOOLONG)
        rpc('inode-lookup',limit_dir['inode_id'],'child',*sel,error=errno.ENAMETOOLONG)
        rpc('inode-create-file',limit_dir['inode_id'],'child',str(0o600),*sel,error=errno.ENAMETOOLONG)
        rpc('inode-mkdir-attrs',limit_dir['inode_id'],'child',str(0o700),*sel,error=errno.ENAMETOOLONG)
        obj('inode-link',deep_id,rid,'deep-alias',*sel)
        rpc('inode-rename',rid,'x',rid,'z'*250,topid,'-',*sel)
        rpc('inode-stat',deep_parent,*sel,error=errno.ENAMETOOLONG)
        rpc('inode-open',deep_parent,'r',*sel,error=errno.ENAMETOOLONG)
        rpc('inode-readlink',deep_symlink,*sel,error=errno.ENAMETOOLONG)
        rpc('inode-readlink-attrs',deep_symlink,*sel,error=errno.ENAMETOOLONG)
        alias_read=obj('inode-open',deep_id,'r',*sel)['handle']
        assert obj('fs-hstat',alias_read,*sel)['inode_id']==deep_id
        rpc('fs-close',alias_read,*sel)
        assert obj('inode-stat',deep_id,*sel)['inode_id']==deep_id
        assert obj('inode-stat',fid,*sel)['inode_id']==fid
        short_read=obj('inode-open',fid,'r',*sel)['handle'];rpc('fs-close',short_read,*sel)
        obj('inode-setattr-flags',fid,'-','-','-','-','-','2',handle,*sel)
        immutable_seq=obj('status')['last_committed_seq']
        rpc('inode-open',fid,'w',*sel,error=errno.EPERM)
        rpc('inode-setattr',fid,str(0o700),'-','-',handle,*sel,error=errno.EPERM)
        rpc('inode-link',fid,rid,'immutable-link',*sel,error=errno.EPERM)
        rpc('inode-rename',did,'moved',rid,'immutable-moved',fid,'-',*sel,error=errno.EPERM)
        assert obj('status')['last_committed_seq']==immutable_seq
        rpc('fs-hwrite',handle,'0',b'abc\x00def',*sel) # previously admitted writer
        obj('inode-setattr-flags',fid,'-','-','-','-','-','0',handle,*sel)
        obj('inode-setattr-flags',fid,'-','-','-','-','-','4',handle,*sel)
        append_seq=obj('status')['last_committed_seq']
        rpc('inode-open',fid,'rw',*sel,error=errno.EPERM)
        rpc('fs-hwrite',handle,'0',b'X',*sel,error=errno.EPERM)
        rpc('fs-htruncate',handle,'0',*sel,error=errno.EPERM)
        rpc('inode-setattr',fid,str(0o700),'-','-',handle,*sel,error=errno.EPERM)
        assert obj('status')['last_committed_seq']==append_seq
        appender=obj('inode-open',fid,'rw,positioned-append',*sel)['handle']
        rpc('fs-hwriteback',appender,'0',b'Xbc\x00defA',*sel,error=errno.EPERM)
        rpc('fs-hwriteback',appender,'0',b'abc\x00defA',*sel)
        rpc('fs-hwrite',appender,'0',b'X',*sel,error=errno.EPERM)
        assert rpc('fs-hread',appender,'0','99',*sel)==b'abc\x00defA'
        # CLI request must load binary file contents, never send its filename.
        writeback_input=root/'writeback-input.bin';writeback_input.write_bytes(b'abc\x00defAB')
        selected=['--world','main',*sel]
        cli('request',endpoint,'fs-hwriteback',appender,'0',writeback_input,*selected)
        assert rpc('fs-hread',appender,'0','99',*sel)==b'abc\x00defAB'
        empty_input=root/'writeback-empty.bin';empty_input.write_bytes(b'')
        before_cli=obj('status')['last_committed_seq']
        cli('request',endpoint,'fs-hwriteback',appender,'9',empty_input,*sel)
        assert obj('status')['last_committed_seq']==before_cli
        bad_input=root/'writeback-bad.bin';bad_input.write_bytes(b'Xbc\x00defABC')
        failed=subprocess.run([BIN,'request',str(endpoint),'fs-hwriteback',appender,'0',str(bad_input),*sel],capture_output=True,timeout=15)
        assert failed.returncode!=0 and obj('status')['last_committed_seq']==before_cli
        missing=subprocess.run([BIN,'request',str(endpoint),'fs-hwriteback',appender,'9',str(root/'missing-input'),*sel],capture_output=True,timeout=15)
        assert missing.returncode!=0 and b'cannot open file input' in missing.stderr and obj('status')['last_committed_seq']==before_cli
        oversized_input=root/'writeback-oversized.bin';oversized_input.write_bytes(b'X'*(256*1024+1))
        oversized=subprocess.run([BIN,'request',str(endpoint),'fs-hwriteback',appender,'9',str(oversized_input),*sel],capture_output=True,timeout=15)
        assert oversized.returncode!=0 and b'oversized file input' in oversized.stderr and obj('status')['last_committed_seq']==before_cli
        assert rpc('fs-hread',appender,'0','99',*sel)==b'abc\x00defAB'

        rpc('fs-close',appender,*sel)
        obj('inode-setattr-flags',fid,'-','-','-','-','-','0',handle,*sel)
        rpc('fs-htruncate',handle,'7',*sel)
        st=obj('inode-setattr-flags',fid,'-','-','-','-','-','32769',handle,*sel)
        assert st['flags']==32769
        # All public flag setters report unsupported masks consistently.
        rpc('fs-write','/flags-probe',b'flag-data',*sel)
        probe_handle=obj('fs-open','/flags-probe','rw',*sel)['handle']
        rpc('fs-symlink','/missing-flags-target','/flags-dangling',*sel)
        rpc('fs-setflags','/flags-probe','32769',*sel)
        rpc('fs-lsetflags','/flags-dangling','32769',*sel)
        assert obj('fs-hstat',probe_handle,*sel)['flags']==32769
        assert obj('fs-lstat','/flags-dangling',*sel)['flags']==32769
        flag_before=obj('fs-hstat',probe_handle,*sel)
        link_before=obj('fs-lstat','/flags-dangling',*sel)
        probe_seq=obj('status')['last_committed_seq']
        for invalid in ('32777','4294967296'):
            for operation in [('fs-setflags','/flags-probe',invalid),
                              ('fs-lsetflags','/flags-dangling',invalid),
                              ('fs-hsetflags',probe_handle,invalid)]:
                rpc(*operation,*sel,error=errno.ENOTSUP)
                assert obj('status')['last_committed_seq']==probe_seq
                assert obj('fs-hstat',probe_handle,*sel)==flag_before
                assert obj('fs-lstat','/flags-dangling',*sel)==link_before
                assert rpc('fs-hread',probe_handle,'0','99',*sel)==b'flag-data'
        rpc('fs-hsetflags',probe_handle,'32768',*sel)
        assert obj('fs-hstat',probe_handle,*sel)['flags']==32768
        rpc('fs-hsetflags',probe_handle,'32769',*sel)
        assert obj('fs-hstat',probe_handle,*sel)['flags']==32769
        rpc('fs-close',probe_handle,*sel)
        rpc('fs-unlink','/flags-probe',*sel)
        rpc('fs-unlink','/flags-dangling',*sel)
        flag_seq=obj('status')['last_committed_seq']
        for invalid in ['8','4294967297']:
            rpc('inode-setattr-flags',fid,str(0o777),'0','0','-','-',invalid,handle,*sel,error=errno.ENOTSUP)
        assert obj('status')['last_committed_seq']==flag_seq
        assert obj('fs-hstat',handle,*sel)['flags']==32769
        before=obj('status')['last_committed_seq']
        rpc('inode-setattr',fid,str(0o777),str((1<<40)+1),'0',handle,*sel,error=errno.EFBIG)
        assert obj('status')['last_committed_seq']==before
        assert obj('fs-hstat',handle,*sel)['mode']==0o600
        st=obj('inode-setattr',fid,str(0o701),'10','0',handle,*sel)
        assert (st['mode'],st['size'],st['modified_ns'])==(0o701,10,0)
        assert rpc('fs-hread',handle,'0','99',*sel)==b'abc\x00def\0\0\0'
        rpc('inode-remove',did,'moved',rid,'file',*sel,error=errno.ESTALE)
        orphan_read=obj('inode-open',fid,'r',*sel)['handle']
        rpc('inode-remove',did,'moved',fid,'file',*sel)
        rpc('inode-remove',rid,'alias',fid,'file',*sel)
        rpc('inode-open',fid,'r',*sel,error=errno.ESTALE)
        assert obj('fs-hstat',handle,*sel)['links']==0
        st=obj('inode-setattr-flags',fid,'-','-','-','-','-','1',handle,*sel);assert st['flags']==1
        orphan_before=obj('fs-hstat',orphan_read,*sel);orphan_seq=obj('status')['last_committed_seq']
        for denied in [('fs-hwrite',orphan_read,0,b'Q'),('fs-hwriteback',orphan_read,0,b'Q'),
                       ('fs-happend',orphan_read,b'Q'),('fs-htruncate',orphan_read,0),
                       ('inode-setattr',fid,'-','1','-',orphan_read)]:
            rpc(*denied,*sel,error=errno.EBADF)
        assert obj('fs-hstat',orphan_read,*sel)==orphan_before
        assert obj('status')['last_committed_seq']==orphan_seq
        rpc('fs-hwrite',handle,'0',b'X',*sel)
        rpc('fs-hchmod',handle,'1777',*sel)
        assert obj('fs-hstat',handle,*sel)['mode']==0o1777
        st=obj('inode-setattr',fid,str(0o700),'4','1',handle,*sel);assert st['size']==4
        assert rpc('fs-hread',handle,'0','99',*sel)==b'Xbc\x00'
        replacement=obj('inode-create',rid,'file',str(0o600),*sel)['handle']
        replacement_info=obj('fs-hstat',replacement,*sel);replacement_id=replacement_info['inode_id'];assert replacement_id!=fid and replacement_info['mode']==0o600
        assert obj('fs-hstat',orphan_read,*sel)['inode_id']==fid and obj('fs-hstat',handle,*sel)['mode']==0o700
        assert rpc('fs-hread',orphan_read,'0','99',*sel)==b'Xbc\x00'
        rpc('fs-close',replacement,*sel);rpc('inode-remove',rid,'file',replacement_id,'file',*sel)
        rpc('fs-close',orphan_read,*sel)
        rpc('inode-stat',fid,*sel,error=errno.ESTALE)
        rpc('fs-close',handle,*sel)
        link=obj('inode-symlink',rid,'link','dir',*sel)
        assert rpc('inode-readlink',link['inode_id'],*sel)==b'dir'
        rpc('inode-readlink',sticky_id,*sel,error=errno.EINVAL)
        cursor=obj('inode-dir-open',rid,*sel)['cursor']
        page=obj('fs-dir-entries',cursor,'100',*sel);assert page['eof'] and {x['name'] for x in page['entries']}=={'dir','link','deep-alias','z'*250,'sticky-dir','sticky-fifo','sticky-file'}
        rpc('fs-dir-close',cursor,*sel)
        ro=obj('session-open','60000')['session'];ro_sel=['--revision','base','--session',ro]
        ro_root=obj('inode-root',*ro_sel)['inode']['inode_id']
        rpc('inode-mkdir',ro_root,'forbidden','493',*ro_sel,error=errno.EROFS)
        rpc('inode-stat',rid,'--world','elsewhere',*sel,error=errno.ESTALE)
        rpc('fs-snapshot','mounted-checkpoint');rpc('fs-check')
        rpc('session-close',session);rpc('fs-mkdir','/released')
        rpc('session-close',other);rpc('session-close',ro)
        if len(sys.argv)>2:
            p=subprocess.run([sys.executable,sys.argv[2],BIN,str(root),'--world','main'],capture_output=True,timeout=15)
            assert p.returncode==0,p.stderr
            descriptor=json.loads((root/'forkfs.json').read_text())
            assert descriptor=={'schema_version':1,'repository':info['repository'],'world':'main'}
            assert (root/'forkfs.json').stat().st_mode&0o077==0
            before=(root/'forkfs.json').read_bytes()
            p=subprocess.run([sys.executable,sys.argv[2],BIN,str(root),'--world','absent'],capture_output=True,timeout=15)
            assert p.returncode!=0 and (root/'forkfs.json').read_bytes()==before
        proc.terminate();proc.wait(timeout=10);assert proc.returncode==0,proc.communicate()
    finally:
        if proc.poll() is None:proc.kill();proc.wait(timeout=10)
    cli('fs-check',db);cli('fs-check',db,'--revision','base');cli('gc',db);cli('fs-check',db)
print('inode mount RPC, exclusive World lease, typed errors, rename/hardlink/orphan I/O and atomic setattr passed')
