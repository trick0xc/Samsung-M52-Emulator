"""Teste diferencial de memória, SP e desvios contra o Unicorn (o cpudiff.py cobre só processamento de dados em registradores).

Uso: python cpudiff-mem.py RUNNER [--count N] [--seed S] [--cap N]
"""
import argparse, collections, os, random, re, struct, subprocess, tempfile
import unicorn
from unicorn import arm64_const as A
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
import importlib.util
spec = importlib.util.spec_from_file_location('cpudiff', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'cpudiff.py')); base = importlib.util.module_from_spec(spec); spec.loader.exec_module(base)

REC = struct.Struct('<IIII8QQQQQ16Q'); RAM, CODE, DATA = 0x80000000, 0x80010000, 0x80020000
REG = re.compile(r'\b([xwvqdshb])(\d+)\b')
SKIP = re.compile(r'^(stx|stlx|ldx|ldax|ldra|ldg|st[gz2]*g|stgp|ldnf|ldff|prf|svc|brk|hlt|udf|hint|nop|mrs|msr|sys|dc|ic|at$|tlbi|isb|dsb|dmb|clrex|eret|wf|sev|yield|esb|psb|csdb|bti|hvc|smc|dcps|drps|aut|pac|xpac|bra|blra|reta|casp|sb$|ssbb|pssbb|irg|gmi|subp|addg|subg|tstart|tcommit|cfinv|axflag|xaflag|bfcvt|ldm$)')


def encoding(rng):
    raw = rng.getrandbits(32); pick = rng.random()
    if pick < 0.72: raw = raw & ~(1 << 25) | 1 << 27                      # carga e armazenamento
    elif pick < 0.86: raw = raw & 0xE3FFFFFF | 0x14000000                 # desvios
    else: raw = raw & 0xE3FFFFFF | 0x10000000 if rng.random() < .5 else raw & 0xFBFFFFFF | 0x0A000000  # inteiros (com SP)
    raw &= ~(0x18)
    if rng.random() < .75: raw &= ~(0x18 << 5)
    else: raw |= 0x1F << 5
    if rng.random() < .6: raw &= ~(0x18 << 16)
    if rng.random() < .6: raw &= ~(0x18 << 10)
    if (raw >> 27) & 7 == 7 and (raw >> 24) & 3 == 1: raw &= ~(0xFC0 << 10)       # imediato sem sinal pequeno
    return raw


def main():
    p = argparse.ArgumentParser(); p.add_argument('runner'); p.add_argument('--count', type=int, default=9000); p.add_argument('--seed', type=int, default=1); p.add_argument('--cap', type=int, default=60); p.add_argument('--show', type=int, default=60); a = p.parse_args()
    rng = random.Random(a.seed); uc = unicorn.Uc(unicorn.UC_ARCH_ARM64, unicorn.UC_MODE_ARM); uc.ctl_set_cpu_model(A.UC_CPU_ARM64_MAX)
    uc.mem_map(RAM, 0x100000); uc.reg_write(A.UC_ARM64_REG_CPACR_EL1, 3 << 20); page = bytes(rng.getrandbits(8) for _ in range(4096))
    ids = [A.UC_ARM64_REG_X0 + i for i in range(8)] + [A.UC_ARM64_REG_X30, A.UC_ARM64_REG_SP] + [A.UC_ARM64_REG_V0 + i for i in range(8)] + [A.UC_ARM64_REG_NZCV, A.UC_ARM64_REG_PC]
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM); tests, wanted = [], []; tried = 0; seen = collections.Counter()
    while len(tests) < a.count and tried < a.count * 60:
        tried += 1; raw = encoding(rng); ins = next(md.disasm(struct.pack('<I', raw), CODE), None)
        if ins is None or SKIP.match(ins.mnemonic): continue
        regs = [(k, int(n)) for k, n in REG.findall(ins.op_str)]
        if any(n > 7 and not (k == 'x' and n == 30) for k, n in regs): continue
        inside = ins.op_str[ins.op_str.index('['):] if '[' in ins.op_str else ''; outside = ins.op_str[:len(ins.op_str) - len(inside)]; tag = (base.kind(ins), 'sp' in ins.op_str, inside.count(','), inside[-1:] == '!', '],' in inside)
        if seen[tag] >= a.cap: continue
        address = REG.findall(inside.split(']')[0]) if inside else []
        if inside and ('!' in inside or '],' in inside) and address and any(k in 'xw' and int(n) == int(address[0][1]) for k, n in REG.findall(outside)): continue
        if ins.mnemonic.startswith(('ldp', 'ldnp', 'ldpsw')) and len(set(REG.findall(outside))) < 2: continue
        x = [base.value64(rng, True) for _ in range(8)]; v = [(base.value64(rng, True), base.value64(rng, True)) for _ in range(8)]; f = rng.getrandbits(4) << 28; link = CODE + 4 * rng.randrange(-64, 64); sp = DATA + 2048 + 16 * rng.randrange(-8, 8)
        exact = ins.mnemonic.startswith(('cas', 'swp', 'ldadd', 'ldclr', 'ldeor', 'ldset', 'ldsm', 'ldum', 'ldar', 'ldap', 'ldlar', 'stl', 'stll')) and 'ur' not in ins.mnemonic
        if address and address[0][0] == 'x':
            spot = DATA + 2048 + rng.randrange(-100, 100); x[int(address[0][1]) % 8] = spot & ~15 if exact else spot
        late = REG.findall(inside.split(']')[1]) if ']' in inside else []
        for k, n in address[(0 if inside[1:3] == 'sp' else 1):] + late: x[int(n) % 8] = rng.randrange(0, 40) if 'uxtw' in inside or rng.random() < .5 else -rng.randrange(1, 40) & (1 << 64) - 1
        if ins.mnemonic in ('br', 'blr', 'ret') and regs and regs[0][1] < 8: x[regs[0][1]] = CODE + 4 * rng.randrange(-64, 64)
        if ins.mnemonic in ('cbz', 'cbnz') and rng.random() < .4: x[regs[0][1] % 8] = rng.choice((0, 1 << 32))
        uc.mem_write(DATA, page); uc.mem_write(CODE, struct.pack('<I', raw)); uc.ctl_remove_cache(CODE, CODE + 4)
        uc.reg_write_batch(list(zip(ids, x + [link, sp] + [lo | hi << 64 for lo, hi in v] + [f])))
        try: uc.emu_start(CODE, 0, count=1)
        except unicorn.UcError: continue
        seen[tag] += 1; tests.append((raw, ins, x, link, sp, v, f)); wanted.append((uc.reg_read_batch(ids), bytes(uc.mem_read(DATA, 4096))))
    d = tempfile.mkdtemp(prefix='cpudiff'); fi, fo = os.path.join(d, 'in.bin'), os.path.join(d, 'out.bin')
    with open(fi, 'wb') as h:
        h.write(page)
        for raw, ins, x, link, sp, v, f in tests: h.write(REC.pack(raw, f, 0, 0, *x, link, sp, 0, 0, *[q for pair in v for q in pair]))
    subprocess.run([os.path.abspath(a.runner), fi, fo], check=True); got = open(fo, 'rb').read(); os.remove(fo); os.remove(fi); os.rmdir(d)
    bad = collections.defaultdict(list); unsupported = collections.Counter(); total = collections.Counter(); names = [f'x{i}' for i in range(8)] + ['x30', 'sp'] + [f'v{i}' for i in range(8)] + ['nzcv', 'pc']
    for i, ((raw, ins, x, link, sp, v, f), (w, after)) in enumerate(zip(tests, wanted)):
        o = i * (REC.size + 4096); g = REC.unpack_from(got, o); k = base.kind(ins); total[k] += 1
        if g[2] != 0: unsupported[k] += 1; continue
        have = list(g[4:12]) + [g[12], g[13]] + [g[16 + 2 * j] | g[17 + 2 * j] << 64 for j in range(8)] + [g[1] & 0xF0000000, g[14]]
        diff = [f'{n}: nosso {p:#x} certo {q:#x}' for n, p, q in zip(names, have, w) if p != q]; memory = got[o + REC.size:o + REC.size + 4096]
        if memory != after: at = [j for j in range(4096) if memory[j] != after[j]]; diff.append(f'mem +{at[0]:#x}..{at[-1]:#x}: nosso {memory[at[0]:at[-1] + 1][:32].hex()} certo {after[at[0]:at[-1] + 1][:32].hex()}')
        if diff: bad[k].append((raw, ins, x, v, f, diff))
    print(f'{len(tests)} instrucoes, {len(total)} formas, {sum(map(len, bad.values()))} divergencias em {len(bad)} formas')
    for m, l in sorted(bad.items(), key=lambda e: -len(e[1]) / total[e[0]])[:a.show]:
        raw, ins, x, v, f, diff = l[0]; print(f'{m}: {len(l)}/{total[m]}  {raw:08x}  {ins.mnemonic} {ins.op_str}  nzcv={f >> 28:x}'); print('    ', '; '.join(diff)[:260]); print('     entrada', ' '.join(f'x{j}={x[j]:x}' for j in sorted({n for r, n in REG.findall(ins.op_str) and [(r, int(n)) for r, n in REG.findall(ins.op_str)] if r in 'xw' and n < 8})))
    if unsupported: print('recusadas pelo emulador:', ' '.join(f'{k}={n}' for k, n in sorted(unsupported.items())))


if __name__ == '__main__': main()
