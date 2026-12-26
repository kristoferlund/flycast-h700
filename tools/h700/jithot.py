#!/usr/bin/env python3
"""Join perf samples with the blocks logged by a JIT_DUMP build.

usage: jithot.py jit.txt samples.txt [blocks to print]
samples.txt: one hex instruction address per line (perf script -F ip)
Needs objdump for aarch64.
"""
import bisect, collections, os, re, subprocess, sys, tempfile

jit, samples, top = sys.argv[1], sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 15
base, blocks, cur = 0, {}, None
for l in open(jit, errors='replace'):
    if l.startswith('BASE'):
        base = int(l.split()[1], 16)
    elif l.startswith('BLOCK'):
        p = l.split()
        # a later block at the same place replaces the earlier one
        cur = dict(off=int(p[1], 16), size=int(p[2], 16), pc=p[3], info=' '.join(p[4:]), shil=[], code=[])
        blocks[cur['off']] = cur
    elif l.startswith('CODE'):
        cur['code'] = [int(x, 16) for x in l.split()[1:]]
    elif cur:
        cur['shil'].append(l.rstrip())
offs = sorted(blocks)
hits, total, stubs, other = collections.defaultdict(collections.Counter), 0, 0, 0
for l in open(samples):
    try: a = int(l.split()[0], 16) - base
    except (ValueError, IndexError): continue
    total += 1
    if not 0 <= a < 32 << 20: other += 1; continue
    i = bisect.bisect_right(offs, a) - 1
    if i < 0 or a >= offs[i] + blocks[offs[i]]['size']: stubs += 1; continue
    hits[offs[i]][(a - offs[i]) // 4] += 1
print(f'samples {total}: blocks {sum(sum(h.values()) for h in hits.values())}, stubs/unknown {stubs}, outside {other}, distinct hot blocks {len(hits)}')

def disasm(code):
    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as t:
        t.write(b''.join(c.to_bytes(4, 'little') for c in code))
    out = subprocess.run(['objdump', '-D', '-b', 'binary', '-maarch64', '--no-show-raw-insn', t.name], capture_output=True, text=True).stdout
    os.unlink(t.name)
    return [m[1].strip() for m in re.finditer(r'^\s*[0-9a-f]+:\t(.*)$', out, re.M)]

ranked = sorted(hits, key=lambda o: -sum(hits[o].values()))
# cost per kind of host instruction over all the hot blocks
kinds, cum = collections.Counter(), 0
for o in ranked[:400]:
    d = disasm(blocks[o]['code'])
    for k, n in hits[o].items():
        if k < len(d): kinds[d[k].split()[0]] += n
s = sum(kinds.values())
print('by instruction:', ' '.join(f'{k}={100*n/s:.1f}%' for k, n in kinds.most_common(30)))
for r, o in enumerate(ranked):
    n = sum(hits[o].values()); cum += n
    if r < top or r in (50, 100, 200, 400): print(f'#{r+1} {blocks[o]["pc"]} {100*n/total:.2f}% cum {100*cum/total:.1f}% size {blocks[o]["size"]} {blocks[o]["info"]}')
for o in ranked[:top]:
    b, d = blocks[o], disasm(blocks[o]['code'])
    print(f'\n=== {b["pc"]} {b["info"]}'); print('\n'.join(b['shil']))
    for i, t in enumerate(d): print(f'{hits[o].get(i, 0):6d}  {i*4:4x}: {t}')
