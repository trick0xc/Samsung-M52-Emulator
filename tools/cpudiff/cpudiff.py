"""Compara o interpretador AArch64 do emulador com o Unicorn (núcleo do QEMU), instrução por instrução, com entradas aleatórias.

Uso: python cpudiff.py RUNNER [--count N] [--seed S] [--class fp|int|all] [--nan]
Só instruções de processamento de dados (sem memória, sem desvio). Mostra um exemplo por mnemônico divergente.
"""
import argparse, collections, os, random, struct, subprocess, sys, tempfile
import unicorn
from unicorn import arm64_const as A
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM

REC = struct.Struct('<IIII8Q16Q')
F32 = [0x00000000, 0x80000000, 0x3f000000, 0x3f800000, 0xbf800000, 0x40000000, 0x437f0000, 0x42000000, 0x3dcccccd, 0xc1200000, 0x7f800000, 0xff800000,
       0x7f7fffff, 0x00800000, 0x00000001, 0x4f000000, 0x4effffff, 0xcf000000, 0x5f000000, 0x3effffff, 0x3f000001, 0x4b000001, 0x3fc00000, 0x40200000, 0x47000000, 0x33000000]
F64 = [struct.unpack('<Q', struct.pack('<d', v))[0] for v in (0.0, -0.0, 0.5, 1.0, -1.0, 2.0, 255.0, 0.1, -10.0, float('inf'), float('-inf'), 1.5, 2.5, 1e300, 5e-324, 2147483648.0, 9.3e18, 0.49999999999999994, 65504.0, 1e-8)]
F16 = [0x0000, 0x8000, 0x3800, 0x3c00, 0xbc00, 0x4000, 0x5bf8, 0x2e66, 0xc900, 0x7c00, 0xfc00, 0x7bff, 0x0400, 0x0001, 0x3e00, 0x4100]


def value64(rng, nan):
    kind = rng.randrange(8)
    if kind == 0: return rng.getrandbits(64) if nan else rng.getrandbits(64) & 0xBFFFBFFFBFFFBFFF
    if kind == 1: return rng.choice(F64)
    if kind in (2, 3): return rng.choice(F32) | rng.choice(F32) << 32
    if kind == 4: return sum(rng.choice(F16) << 16 * i for i in range(4))
    if kind == 5: return struct.unpack('<Q', struct.pack('<ff', rng.uniform(-300, 300), rng.uniform(-2, 2)))[0]
    if kind == 6: return struct.unpack('<Q', struct.pack('<d', rng.uniform(-70000, 70000)))[0]
    return rng.choice((0, 1, 0xFFFFFFFFFFFFFFFF, 0x8000000000000000, 0x7FFFFFFFFFFFFFFF, 0x0102030405060708, 0x80FF7F0180FF7F01, rng.getrandbits(16)))


def encoding(rng, klass):
    raw = rng.getrandbits(32)
    fp = klass == 'fp' or (klass == 'all' and rng.random() < 0.7)
    if fp:
        pick = rng.randrange(6)
        if pick < 2: raw = raw & 0xE1FFFFFF | 0x0E000000                      # SIMD e FP em geral
        elif pick < 4: raw = 0x1E200000 | raw & 0x00DFFFFF                    # FP escalar
        elif pick == 4: raw = 0x1F000000 | raw & 0x00FFFFFF                   # FMADD e familia
        else: raw = raw & 0xDF7FFC1F | 0x1E000000 | rng.randrange(8) << 5     # conversoes com ponto fixo
    else: raw = raw & 0xE3FFFFFF | 0x10000000 if rng.random() < 0.4 else raw & 0xFBFFFFFF | 0x0A000000
    # registradores 0..7 para o estado caber no registro
    raw &= ~(0x18 | 0x18 << 5 | 0x18 << 16)
    if (raw >> 24) & 0x1F in (0x1F, 0x1B): raw &= ~(0x18 << 10)
    return raw


def kind(ins):
    first = ins.op_str.split(',')[0].strip('{ '); return ins.mnemonic + '.' + (first.split('.')[1] if '.' in first else first[:1])


def main():
    p = argparse.ArgumentParser(); p.add_argument('runner'); p.add_argument('--count', type=int, default=60000); p.add_argument('--seed', type=int, default=1)
    p.add_argument('--class', dest='klass', default='all'); p.add_argument('--nan', action='store_true'); p.add_argument('--show', type=int, default=60)
    p.add_argument('--cap', type=int, default=0, help='no maximo N testes por mnemonico e arranjo, para as raras terem cobertura'); a = p.parse_args()
    rng = random.Random(a.seed); uc = unicorn.Uc(unicorn.UC_ARCH_ARM64, unicorn.UC_MODE_ARM); uc.ctl_set_cpu_model(A.UC_CPU_ARM64_MAX)
    uc.mem_map(0x10000, 0x1000); uc.reg_write(A.UC_ARM64_REG_CPACR_EL1, 3 << 20)
    xs = [A.UC_ARM64_REG_X0 + i for i in range(8)]; vs = [A.UC_ARM64_REG_V0 + i for i in range(8)]; ids = xs + vs + [A.UC_ARM64_REG_NZCV]
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM); tests, wanted = [], []; tried = 0; seen = collections.Counter()
    while len(tests) < a.count and tried < a.count * (40 if a.cap else 12):
        tried += 1; raw = encoding(rng, a.klass); ins = next(md.disasm(struct.pack('<I', raw), 0x10000), None)
        if ins is None or ins.mnemonic in ('adr', 'adrp', 'mrs', 'msr', 'svc', 'brk', 'hlt', 'udf', 'hint', 'nop', 'bfcvt') or ins.mnemonic.startswith(('b', 'ret', 'cb', 'tb', 'ld', 'st', 'aut', 'pac', 'xpac', 'irg', 'gmi', 'subp', 'addg', 'subg', 'rmif', 'setf', 'cfinv')) and ins.mnemonic not in ('bic', 'bics', 'bfm', 'bfi', 'bfxil', 'bif', 'bit', 'bsl', 'bfc'): continue
        if 'sp' in ins.op_str.replace('[', ' ').split(', ') or 'wsp' in ins.op_str: continue
        if a.cap and seen[kind(ins)] >= a.cap: continue
        x = [value64(rng, a.nan) for _ in range(8)]; v = [(value64(rng, a.nan), value64(rng, a.nan)) for _ in range(8)]; f = rng.getrandbits(4) << 28
        uc.mem_write(0x10000, struct.pack('<I', raw)); uc.ctl_remove_cache(0x10000, 0x10004)
        uc.reg_write_batch(list(zip(ids, x + [lo | hi << 64 for lo, hi in v] + [f])))
        try: uc.emu_start(0x10000, 0x10004, count=1)
        except unicorn.UcError: continue
        seen[kind(ins)] += 1; r = uc.reg_read_batch(ids); tests.append((raw, ins, x, v, f)); wanted.append(r)
    d = tempfile.mkdtemp(prefix='cpudiff'); fi, fo = os.path.join(d, 'in.bin'), os.path.join(d, 'out.bin')
    with open(fi, 'wb') as h:
        for raw, ins, x, v, f in tests: h.write(REC.pack(raw, f, 0, 0, *x, *[q for pair in v for q in pair]))
    subprocess.run([os.path.abspath(a.runner), fi, fo], check=True); got = open(fo, 'rb').read(); bad = collections.defaultdict(list); unsupported = collections.Counter(); total = collections.Counter()
    for i, ((raw, ins, x, v, f), w) in enumerate(zip(tests, wanted)):
        g = REC.unpack_from(got, i * REC.size); total[ins.mnemonic] += 1
        if g[3] != 0: unsupported[kind(ins)] += 1; continue
        gx = g[4:12]; gv = [g[12 + 2 * k] | g[13 + 2 * k] << 64 for k in range(8)]; diff = []
        for k in range(8):
            if gx[k] != w[k]: diff.append(f'x{k}: nosso {gx[k]:#x} certo {w[k]:#x}')
            if gv[k] != w[8 + k]: diff.append(f'v{k}: nosso {gv[k]:032x} certo {w[8 + k]:032x}')
        if g[1] >> 28 != w[16] >> 28: diff.append(f'nzcv: nosso {g[1] >> 28:x} certo {w[16] >> 28:x}')
        if diff: bad[ins.mnemonic].append((raw, ins, x, v, f, diff))
    print(f'{len(tests)} instrucoes, {len(total)} mnemonicos, {sum(map(len, bad.values()))} divergencias em {len(bad)} mnemonicos')
    for m, l in sorted(bad.items(), key=lambda e: -len(e[1]) / total[e[0]])[:a.show]:
        raw, ins, x, v, f, diff = l[0]; print(f'{m}: {len(l)}/{total[m]}  {raw:08x}  {ins.mnemonic} {ins.op_str}  nzcv={f >> 28:x}'); print('    ', '; '.join(diff)[:200])
        ops = [t for t in ins.op_str.replace('{', ' ').replace('}', ' ').replace(',', ' ').split() if t[0] in 'vqdshb' and t[1:2].isdigit()][:4]; print('     entrada', ' '.join(f'v{t[1]}={v[int(t[1])][1]:016x}{v[int(t[1])][0]:016x}' for t in dict.fromkeys(ops)), ' '.join(f'{t}={x[int(t[1])]:x}' for t in dict.fromkeys(ins.op_str.replace(',', ' ').split()) if t[0] in 'xw' and t[1:].isdigit()))
    if unsupported: print('recusadas pelo emulador:', ' '.join(f'{k}={n}' for k, n in sorted(unsupported.items())))


if __name__ == '__main__': main()
