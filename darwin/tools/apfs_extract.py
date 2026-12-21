#!/usr/bin/env python3
"""Extract a whole APFS volume (sealed ones too: 7-Zip cannot open those) into a directory.

usage: apfs_extract.py IMAGE OUTDIR

Files compressed with decmpfs type 3/4/9/10/11/12 are written decompressed. LZBITMAP (type 14) files are
written the way 7z leaves them -- an empty NAME plus NAME:com.apple.decmpfs and NAME:com.apple.ResourceFork --
for kernel/deps/build/lzbitmap/unzbm.c (darwin/tools/unpack.sh) to finish.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools/apfs'))
import apfs  # noqa: E402


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    image, out = sys.argv[1], sys.argv[2]
    c = apfs.Container(image)
    vol = apfs.pick_volume(c, None)
    os.makedirs(out, exist_ok=True)
    stats = {'dirs': 0, 'files': 0, 'links': 0, 'lzbitmap': 0, 'bytes': 0}

    def one(path, name, fid, dtype):
        dst = os.path.join(out, path.lstrip('/'))
        ino = vol.inode(fid)
        if ino is None:
            print(f'apfs_extract: no inode {fid} for {path}', file=sys.stderr)
            return
        if dtype == 4:
            os.makedirs(dst, exist_ok=True)
            stats['dirs'] += 1
        elif dtype == 10:
            target = ino.symlink_target_bytes() or b''
            if os.path.lexists(dst):
                os.unlink(dst)
            os.symlink(target.decode('utf-8', 'surrogateescape'), dst)
            stats['links'] += 1
        elif dtype == 8:
            hdr = ino.decmpfs
            ctype = struct.unpack_from('<I', hdr, 4)[0] if hdr and len(hdr) >= 16 else 0
            if ctype == 14:
                with open(dst, 'wb'):
                    pass
                with open(dst + ':com.apple.decmpfs', 'wb') as f:
                    f.write(hdr)
                rsrc = vol.xattr_bytes(fid, apfs.RSRC_FORK_XATTR_NAME, ino.xattrs)
                with open(dst + ':com.apple.ResourceFork', 'wb') as f:
                    f.write(rsrc or b'')
                stats['lzbitmap'] += 1
            else:
                data = ino.contents()
                with open(dst, 'wb') as f:
                    f.write(data)
                stats['bytes'] += len(data)
            os.chmod(dst, ino.mode & 0o7777)
            stats['files'] += 1
        else:
            print(f'apfs_extract: skipped d_type {dtype}: {path}', file=sys.stderr)

    # (directories first in each level: walk yields a directory before its contents)
    for path, name, fid, dtype in apfs.walk(vol, apfs.ROOT_DIR_INO_NUM):
        one(path, name, fid, dtype)
    print('apfs_extract:', stats)


if __name__ == '__main__':
    main()
