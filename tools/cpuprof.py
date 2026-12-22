#!/usr/bin/env python3
"""Names for what the kernel's profiler says (arch/arm64/kernel/cpuprof.c, boot-arg cpuprof=).

  cpuprof.py LOG [--kernel MACH] [--lib MACH-O]... [--cache-tools DIR] [--top N]

LOG: the phone's log. MACH: the kernel that ran, with its symbols. --lib: a library of ours with its symbols, found by the
size of its code among the program's. --cache-tools: a directory with sym.py, whose nm(ADDRESS) names an address of the shared cache.
"""
import argparse, bisect, collections, re, struct, sys

def macho(path):
    """(address of __TEXT, size of __TEXT, sorted [(address, name)]) of a 64-bit Mach-O"""
    b = open(path, 'rb').read()
    count = struct.unpack_from('<I', b, 16)[0]
    at, base, size, names = 32, None, 0, []
    for _ in range(count):
        kind, length = struct.unpack_from('<II', b, at)
        if kind == 0x19 and b[at + 8:at + 24].rstrip(b'\0') == b'__TEXT':
            base, size = struct.unpack_from('<QQ', b, at + 24)
        elif kind == 2:
            symbols, n, strings, _ = struct.unpack_from('<IIII', b, at + 8)
            for i in range(n):
                s, t, sect, _, value = struct.unpack_from('<IBBHQ', b, symbols + 16 * i)
                if t & 0xe0 == 0 and t & 0xe == 0xe and value:
                    names.append((value, b[strings + s:b.index(b'\0', strings + s)].decode('latin1')))
        at += length
    return base, size, sorted(names)

class Image:
    def __init__(self, path):
        self.path, (self.base, self.size, self.names) = path, macho(path)
        self.at = [a for a, _ in self.names]
    def name(self, address):
        i = bisect.bisect_right(self.at, address) - 1
        return self.names[i][1] if i >= 0 else hex(address)

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('log'); p.add_argument('--kernel'); p.add_argument('--lib', action='append', default=[])
    p.add_argument('--cache-tools'); p.add_argument('--top', type=int, default=45)
    a = p.parse_args()
    cache = None
    if a.cache_tools:
        sys.path.insert(0, a.cache_tools)
        import sym as cache
    kernel = Image(a.kernel) if a.kernel else None
    libs = [Image(l) for l in a.lib]
    code, slide = collections.defaultdict(dict), {}
    reports, now = [], None
    for line in open(a.log, errors='replace').read().replace('\0', '').split('\n'):
        i = line.find('cpuprof: ')
        if i < 0:
            continue
        t = line[i + 9:].strip()
        if m := re.match(r'(\S+): shared cache slide (\S+),', t):
            slide[m[1]] = int(m[2], 16)        # (its code is kept: a log without repeated lines names it once)
        elif m := re.match(r'(\S+): code at (\S+), (\S+) bytes', t):
            code[m[1]][int(m[2], 16)] = int(m[3], 16)
        elif m := re.match(r'(\S+): (\d+) samples, (\d+) of them in the kernel', t):
            now = dict(who=m[1], head=t, samples=int(m[2]), kernel_samples=int(m[3]), self=collections.Counter(), under=collections.Counter(),
                       kernel=collections.Counter(), stacks=[], slide=slide.get(m[1], 0), code=dict(code[m[1]]))
            reports.append(now)
        elif now and (m := re.match(r'(self|under|kernel)((?: [0-9a-f]+\*\d+)+)$', t)):
            for one in m[2].split():
                x, n = one.split('*'); now[m[1]][int(x, 16)] += int(n)
        elif now and (m := re.match(r'stack (\S+) (\S+):((?: [0-9a-f]+)+)$', t)):
            now['stacks'].append((m[1], int(m[2], 16), [int(x, 16) << 2 for x in m[3].split()]))
    def name(r, address, call=False):
        if 0x180000000 <= address - r['slide'] < 0x380000000:
            at = address - r['slide'] - (4 if call else 0)
            return re.sub(r'\+0x[0-9a-f]+$', '', cache.nm(at)) if cache else hex(at)
        for start, size in r['code'].items():
            if start <= address < start + size:
                near = [l for l in libs if abs(l.size - size) < 0x8000]
                return near[0].name(address - start + near[0].base - (4 if call else 0)) if near else 'code at %#x +%#x' % (start, address - start)
        return hex(address)
    for r in reports:
        n = max(r['samples'], 1)
        print('\n=====', r['head'])
        for kind, title in (('self', 'time in'), ('under', 'time under')):
            c = collections.Counter()
            for at, k in r[kind].items():
                c[name(r, at << 4 if kind == 'self' else at << 2, kind == 'under')] += k
            print('--- %s (%% of all samples)' % title)
            for who, k in c.most_common(a.top):
                print('%6.1f  %s' % (100 * k / n, who))
        c = collections.Counter()
        for at, k in r['kernel'].items():
            c[kernel.name(0xfffffff007004000 + (at << 4)) if kernel else hex(at << 4)] += k
        print('--- in the kernel')
        for who, k in c.most_common(a.top):
            print('%6.1f  %s' % (100 * k / n, who))
        print('--- threads by share of the stacks:', collections.Counter(t for t, _, _ in r['stacks']).most_common(8))

if __name__ == '__main__':
    main()
