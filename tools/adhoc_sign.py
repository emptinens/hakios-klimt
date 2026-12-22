#!/usr/bin/env python3
"""Sign an arm64 Mach-O of ours, for a machine without ldid: a program as `ldid -Cadhoc -S FILE` does, a
library as `ldid -S FILE` does. A library's signature is neither marked ad hoc nor as a main program's: dyld left out the
inserted library that said so, without a word (boot_perf4 and 5: SpringBoard without its hooks).

    adhoc_sign.py IN OUT [IDENTIFIER [ENTITLEMENTS]]       (IDENTIFIER: OUT's name; ENTITLEMENTS: a property list, for a program)

The entitlements go in twice, as Apple's own programs have them: the property list's text (what the kernel reads) and the same
in DER (what the daemons are handed).

The same bytes as ldid's for var_store and libhakios-sb.dylib. A file that has a signature already, or is not a thin 64-bit Mach-O, is refused.
"""
import hashlib
import os
import plistlib
import struct
import sys

PAGE = 4096


def designated(identifier):
    """The designated requirement ldid writes: this identifier, and a certificate of Apple's developer programme."""
    name = identifier.encode()
    name = struct.pack('>I', len(name)) + name + bytes(-len(name) % 4)
    tail = bytes.fromhex('000000060000000f000000060000000b000000000000000a') + b'subject.CN\0\0' + bytes.fromhex(
        '000000010000000000000' '00e000000010000000a2a864886f763640602010000' '00000000')
    code = struct.pack('>III', 1, 6, 2) + name + tail
    inner = struct.pack('>II', 0xfade0c00, 8 + len(code)) + code
    return struct.pack('>IIIII', 0xfade0c01, 20 + len(inner), 1, 3, 20) + inner


def der(tag, body):
    size = len(body)
    if size < 0x80:
        return bytes([tag, size]) + body
    size = size.to_bytes((size.bit_length() + 7) // 8, 'big')
    return bytes([tag, 0x80 | len(size)]) + size + body


def der_value(value):
    if isinstance(value, bool):
        return der(0x01, b'\xff' if value else b'\0')
    if isinstance(value, int):
        return der(0x02, value.to_bytes(value.bit_length() // 8 + 1, 'big', signed=True))
    if isinstance(value, str):
        return der(0x0c, value.encode())
    if isinstance(value, bytes):
        return der(0x04, value)
    if isinstance(value, list):
        return der(0x30, b''.join(map(der_value, value)))
    if isinstance(value, dict):
        return der(0xb0, b''.join(der(0x30, der_value(k) + der_value(value[k])) for k in sorted(value, key=str.encode)))
    raise SystemExit('adhoc_sign: an entitlement of a kind that has no DER here: %r' % (value,))


def der_entitlements(entitlements):
    return der(0x70, der(0x02, b'\x01') + der_value(entitlements))


def sign(data, identifier):
    data = bytearray(data)
    if struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        raise SystemExit('adhoc_sign: not a thin 64-bit Mach-O')
    count, size = struct.unpack_from('<II', data, 16)
    at, text, linkedit, first = 32, None, None, len(data)
    for _ in range(count):
        cmd, length = struct.unpack_from('<II', data, at)
        if cmd == 0x1d:
            raise SystemExit('adhoc_sign: signed already')
        if cmd == 0x19:
            name = bytes(data[at + 8:at + 24]).rstrip(b'\0')
            if name == b'__TEXT':
                text = struct.unpack_from('<QQ', data, at + 40)
                for i in range(struct.unpack_from('<I', data, at + 64)[0]):
                    offset = struct.unpack_from('<I', data, at + 72 + 80 * i + 48)[0]
                    first = min(first, offset or first)
            elif name == b'__LINKEDIT':
                linkedit = at
        at += length
    if text is None or linkedit is None or at != 32 + size or at + 16 > first:
        raise SystemExit('adhoc_sign: no room for the load command, or no __TEXT/__LINKEDIT')
    data += b'\0' * (-len(data) % 16)
    limit = len(data)
    slots = (limit + PAGE - 1) // PAGE
    name = identifier.encode() + b'\0'
    requirements = designated(identifier)
    return data, at, linkedit, text, limit, slots, name, requirements


def finish(parts, reserve, entitlements=None):
    data, at, linkedit, text, limit, slots, name, requirements = parts
    library = struct.unpack_from('<I', data, 12)[0] != 2
    struct.pack_into('<IIII', data, at, 0x1d, 16, limit, reserve)
    count, size = struct.unpack_from('<II', data, 16)
    struct.pack_into('<II', data, 16, count + 1, size + 16)
    offset, _ = struct.unpack_from('<QQ', data, linkedit + 40)
    length = limit + reserve - offset
    struct.pack_into('<Q', data, linkedit + 48, length)
    struct.pack_into('<Q', data, linkedit + 32, max(struct.unpack_from('<Q', data, linkedit + 32)[0], (length + 0x3fff) & ~0x3fff))
    blobs = [(2, requirements)]
    if entitlements is not None:
        if library:
            raise SystemExit('adhoc_sign: entitlements are a program\'s')
        text_blob = struct.pack('>II', 0xfade7171, 8 + len(entitlements)) + entitlements
        encoded = der_entitlements(plistlib.loads(entitlements))
        blobs += [(5, text_blob), (7, struct.pack('>II', 0xfade7172, 8 + len(encoded)) + encoded)]
    special = blobs[-1][0]
    ident_at = 88
    hashes_at = ident_at + len(name) + 32 * special
    slot = dict(blobs)
    hashes = b''.join(hashlib.sha256(slot[k]).digest() if k in slot else bytes(32) for k in range(special, 0, -1))
    for i in range(slots):
        hashes += hashlib.sha256(data[i * PAGE:min((i + 1) * PAGE, limit)]).digest()
    head = struct.pack('>IIIIIIIIIBBBBIIIIQQQQ', 0xfade0c02, ident_at + len(name) + len(hashes), 0x20400, 0 if library else 2, hashes_at,
                       ident_at, special, slots, limit, 32, 2, 0, 12, 0, 0, 0, 0, 0, text[0], text[1], 0 if library else 1)
    directory = head + name + hashes
    blobs.insert(0, (0, directory))
    start = 12 + 8 * len(blobs)
    index, body = b'', b''
    for kind, content in blobs:
        index += struct.pack('>II', kind, start + len(body))
        body += content
    blob = struct.pack('>III', 0xfade0cc0, start + len(body), len(blobs)) + index + body
    if len(blob) > reserve:
        raise SystemExit('adhoc_sign: the signature does not fit')
    return bytes(data) + blob + bytes(reserve - len(blob))


def main():
    if len(sys.argv) not in (3, 4, 5):
        raise SystemExit(__doc__)
    name = sys.argv[3] if len(sys.argv) >= 4 else os.path.basename(sys.argv[2])
    entitlements = None
    if len(sys.argv) == 5:
        with open(sys.argv[4], 'rb') as f:
            entitlements = f.read()
    with open(sys.argv[1], 'rb') as f:
        parts = sign(f.read(), name)
    need = 12 + 16 + 88 + len(parts[6]) + 32 * (2 + parts[5]) + len(parts[7])
    if entitlements is not None:
        need += 16 + 32 * 5 + 16 + len(entitlements) + len(der_entitlements(plistlib.loads(entitlements)))
    out = finish(parts, (need + 15) // 16 * 16, entitlements)
    with open(sys.argv[2], 'wb') as f:
        f.write(out)
    os.chmod(sys.argv[2], 0o755)


if __name__ == '__main__':
    main()
