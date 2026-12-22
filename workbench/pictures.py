#!/usr/bin/env python3
"""The pictures of its display a phone took of itself, as PNG files.

boot-arg pictures=N has the Metal driver in backboardd (hakios-metal, metal_driver.m, rw_picture()) write what the display
shows, every ten seconds, to mobile/Library/Caches/hakios-metal-cache/pictures; init/var_store.c keeps that directory in
the storage when the run ends. From Android, as root:

    adb exec-out su -c 'dd if=/dev/block/by-name/xnusys bs=4096 count=1 2>/dev/null' > first
    workbench/pictures.py first                     (says where the store is: after the system image, wherever that ends)
    adb exec-out su -c 'dd if=/dev/block/by-name/xnusys bs=4096 skip=START count=COUNT 2>/dev/null' > store
    workbench/pictures.py first store OUTDIR

Of the store's two slots the newest is taken. The pictures are of whatever was on the screen: they are the owner's, and
not for a repository.
"""
import os
import struct
import sys
import zlib

HEAD = struct.Struct('<8sIIQQQQII')     # init/var_store.c, struct head
ENTRY = struct.Struct('<8IqQ')          # struct entry
MAGIC, BLOCK, FILE = b'RDWVAR\0\0', 4096, 2


def png(path, width, height, rows):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(rows, 1)) + chunk(b'IEND', b''))


def picture(data):
    """(width, height, seconds, PNG rows) of a file of rw_picture_write()'s"""
    magic, width, height, seconds, size = struct.unpack_from('<4s4I', data)
    if magic != b'RWPX' or not 0 < width <= 8192 or not 0 < height <= 8192:
        raise ValueError('not a picture')
    raw = zlib.decompress(data[20:20 + size])
    row = width * 4
    if len(raw) != row * height:
        raise ValueError('%d bytes for %d x %d' % (len(raw), width, height))
    out, above = bytearray(), bytes(row)
    low, high = int.from_bytes(b'\x7f' * row, 'little'), int.from_bytes(b'\x80' * row, 'little')
    for y in range(height):
        # each byte is the difference to the one above: added, all of a row at once, without a carry between bytes
        a, b = int.from_bytes(above, 'little'), int.from_bytes(raw[y * row:(y + 1) * row], 'little')
        above = (((a & low) + (b & low)) ^ ((a ^ b) & high)).to_bytes(row, 'little')
        line = bytearray(1 + width * 3)
        line[1::3], line[2::3], line[3::3] = above[2::4], above[1::4], above[0::4]
        out += line
    return width, height, seconds, bytes(out)


def files(data):
    """(path, contents) of each file in a slot's archive; contents None: past the end of what was read"""
    head = HEAD.unpack_from(data)
    at, end = BLOCK, BLOCK + head[4]
    for _ in range(head[5]):
        if at + ENTRY.size > len(data):
            print('the archive is %d blocks long, %d were read' % ((end + BLOCK - 1) // BLOCK, len(data) // BLOCK))
            return
        kind, _, _, _, _, pathlen, nxattr, _, _, size = ENTRY.unpack_from(data, at)
        at += ENTRY.size
        path = data[at:at + pathlen].decode('utf-8', 'replace')
        at += pathlen
        for _ in range(nxattr):
            namelen, valuelen = struct.unpack_from(XATTR, data, at)
            at += struct.calcsize(XATTR) + namelen + valuelen
        yield path, (data[at:at + size] if at + size <= len(data) else None) if kind == FILE else b''
        at += size
        at += -at % 8                   # (an entry begins at a multiple of 8)


XATTR = '<II'


def layout(first):
    """(first block, blocks of a slot) of klimt's store: init/var_store.c, layout_probe()"""
    blocks = (4 << 30) // BLOCK
    magic, size, image = struct.unpack_from('<4sIQ', first, 32)
    if magic != b'NXSB' or size != BLOCK or image >= blocks:
        sys.exit('no system image in the first block')
    start = (image + 255) // 256 * 256 + 256
    return start, (blocks - 1 - start) // 2


def main():
    if len(sys.argv) not in (2, 4):
        sys.exit(__doc__)
    start, slot = layout(open(sys.argv[1], 'rb').read(BLOCK))
    if len(sys.argv) == 2:
        print('skip=%d count=%d' % (start, slot * 2))
        return
    store, out, slots = open(sys.argv[2], 'rb').read(), sys.argv[3], []
    for n in range(2):
        data = store[n * slot * BLOCK:(n + 1) * slot * BLOCK]
        if len(data) < BLOCK or data[:8] != MAGIC or HEAD.unpack_from(data)[1] != 1:
            print('slot %d: no archive' % n)
            continue
        head = HEAD.unpack_from(data)
        whole = zlib.crc32(data[BLOCK:BLOCK + head[4]]) == head[7]
        print('slot %d: generation %d, %d bytes of %d, %d entries%s' %
              (n, head[3], head[4], (slot - 1) * BLOCK, head[5], '' if whole else ', NOT WHOLE'))
        slots.append((head[3], data))
    if not slots:
        sys.exit('no archive in the store')
    os.makedirs(out, mode=0o700, exist_ok=True)
    made = 0
    for path, data in files(max(slots, key=lambda s: s[0])[1]):
        if '/pictures/' not in path or not data:
            continue
        try:
            width, height, seconds, rows = picture(data)
        except (ValueError, struct.error, zlib.error) as why:
            print('%s: %s' % (path, why))
            continue
        png(os.path.join(out, '%s-%ds.png' % (os.path.basename(path), seconds)), width, height, rows)
        made += 1
    print('%d pictures in %s' % (made, out))


if __name__ == '__main__':
    main()
