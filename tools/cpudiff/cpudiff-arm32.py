"""Teste diferencial do interpretador de 32 bits (ARM, Thumb e Thumb-2, com VFP e NEON) contra o Unicorn.

Uso: python cpudiff-arm32.py RUNNER [--mode arm|thumb] [--class geral|fp] [--count N] [--seed S] [--cap N]
"""
import argparse, collections, importlib.util, os, random, re, struct, subprocess, tempfile
import unicorn
from unicorn import arm_const as A
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB, CS_MODE_V8
spec = importlib.util.spec_from_file_location('cpudiff', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'cpudiff.py')); base = importlib.util.module_from_spec(spec); spec.loader.exec_module(base)

REC = struct.Struct('<4sIII16I32Q'); RAM, CODE, DATA = 0x80000000, 0x80010000, 0x80020000
SKIP = re.compile(r'^(svc|bkpt|udf|hlt|hvc|smc|eret|cps|setend|wf|sev|yield|nop|hint|dbg|esb|csdb|dmb|dsb|isb|pld|pli|mrs|msr|mcr|mrc|mrrc|mcrr|cdp|ldc|stc|ldrex|strex|ldaex|stlex|clrex|srs|rfe|bxj|trap|vmsr|vmrs|sm3|sm4|vjcvt|vcmla|vcadd|vfmal|vfmsl|vsdot|vudot|vusdot|vsudot|vsmmla|vummla|vusmmla|tt|sg|blxns|bxns|vlldm|vlstm|ldrt|strt|setpan|vins|vmovx|aes|sha|vcvtb.f16.b|vcvtt.f16.b|bf|crc32\w*\.w)')
NAMES = {'sb': 9, 'sl': 10, 'fp': 11, 'ip': 12, 'sp': 13, 'lr': 14, 'pc': 15}; TOKEN = re.compile(r'\b(r\d+|sb|sl|fp|ip|sp|lr|pc)\b')
regs = lambda text: [NAMES.get(t) if t in NAMES else int(t[1:]) for t in TOKEN.findall(text)]


def encoding(rng, mode, klass):
    if mode == 'arm':
        raw = rng.getrandbits(32); cond = 0xE if rng.random() < .8 else rng.randrange(15)
        if klass == 'fp': raw = (0xF2000000 | raw & 0x01FFFFFF) if rng.random() < .6 else (0xF4000000 | raw & 0x00BFFFFF) if rng.random() < .15 else cond << 28 | 0x0C000A00 | raw & 0x03FFF1FF
        else: raw = cond << 28 | raw & 0x0FFFFFFF
        return struct.pack('<I', raw)
    if klass == 'fp':
        raw = rng.getrandbits(32); pick = rng.random()
        raw = (0xEF000000 | raw & 0x10FFFFFF) if pick < .6 else (0xF9000000 | raw & 0x00BFFFFF) if pick < .7 else 0xEC000A00 | raw & 0x03FFF1FF
        return struct.pack('<HH', raw >> 16, raw & 0xFFFF)
    if rng.random() < .3: h = rng.getrandbits(16); return struct.pack('<H', h) + b'\0\xbf' if h < 0xE800 else None
    return struct.pack('<HH', rng.randrange(0xE800, 0x10000), rng.getrandbits(16))


def main():
    p = argparse.ArgumentParser(); p.add_argument('runner'); p.add_argument('--mode', default='thumb'); p.add_argument('--class', dest='klass', default='geral'); p.add_argument('--count', type=int, default=8000)
    p.add_argument('--seed', type=int, default=1); p.add_argument('--cap', type=int, default=40); p.add_argument('--show', type=int, default=80); a = p.parse_args()
    rng = random.Random(a.seed); thumb = a.mode == 'thumb'; uc = unicorn.Uc(unicorn.UC_ARCH_ARM, unicorn.UC_MODE_THUMB if thumb else unicorn.UC_MODE_ARM); uc.ctl_set_cpu_model(A.UC_CPU_ARM_MAX)
    uc.mem_map(RAM, 0x100000); uc.reg_write(A.UC_ARM_REG_C1_C0_2, 0xF << 20); uc.reg_write(A.UC_ARM_REG_FPEXC, 1 << 30); page = bytes(rng.getrandbits(8) for _ in range(4096))
    rs = [A.UC_ARM_REG_R0 + i for i in range(13)] + [A.UC_ARM_REG_SP, A.UC_ARM_REG_LR]; ds = [A.UC_ARM_REG_D0 + i for i in range(32)]
    md = Cs(CS_ARCH_ARM, (CS_MODE_THUMB if thumb else CS_MODE_ARM) | CS_MODE_V8); tests, wanted = [], []; tried = 0; seen = collections.Counter(); refused = collections.Counter()
    while len(tests) < a.count and tried < a.count * 60:
        tried += 1; code = encoding(rng, a.mode, a.klass)
        if code is None: continue
        ins = next(md.disasm(code, CODE), None)
        if ins is None or SKIP.match(ins.mnemonic): continue
        text = ins.op_str; k = ins.mnemonic; inside = text[text.index('['):] if '[' in text else ''; used = regs(text); multiple = k.startswith(('ldm', 'stm', 'push', 'pop', 'vldm', 'vstm', 'vpush', 'vpop'))
        tag = (k, len(code.rstrip()) if not thumb else ins.size, inside.count(','), inside[-1:] == '!')
        if seen[tag] >= a.cap: continue
        # PC e SP como operando comum sao quase sempre UNPREDICTABLE; ficam so nas formas que os compiladores usam.
        if 15 in used and not (k.startswith(('b', 'tb', 'pop', 'ldm', 'add', 'adr', 'ldr')) and used.count(15) == 1): continue
        if 15 in used and (k.startswith(('b', 'pop', 'ldm')) and k not in ('bx', 'blx') and '{' not in text or inside and 15 in regs(inside)): continue
        if 13 in used and not (inside and used.index(13) == len(regs(text[:text.index('[')])) or k.startswith(('add', 'sub', 'push', 'pop', 'mov')) and not multiple or multiple and used[0] == 13): continue
        x = [base.value64(rng, True) & 0xFFFFFFFF for _ in range(15)]; x[13] = DATA + 2048 + 8 * rng.randrange(-8, 8); d = [base.value64(rng, True) for _ in range(32)]; cpsr = 0x10 | rng.getrandbits(5) << 27 | rng.getrandbits(4) << 16 | (0x20 if thumb else 0)
        writeback = '!' in text or '],' in text
        if inside:
            inner = regs(inside.split(']')[0]); late = regs(inside.split(']')[1]); outer = regs(text[:len(text) - len(inside)])
            if not inner or writeback and inner[0] in outer or inner[0] in inner[1:] + late: continue
            if k.startswith('ldrd') and (len(set(outer)) < 2 or set(outer) & set(inner[1:] + late)): continue
            if 15 in inner + late: continue
            x[inner[0]] = DATA + 2048 + 4 * rng.randrange(-20, 20) + (rng.randrange(4) if not k.startswith(('ldrd', 'strd', 'ldm', 'stm', 'v', 'lda', 'stl')) else 0)
            for n in inner[1:] + late: x[n] = rng.randrange(0, 40) if rng.random() < .6 else -rng.randrange(1, 40) & 0xFFFFFFFF
        elif multiple:
            if '{' in text and text[0] != '{':
                listed = regs(text[text.index('{'):])
                if used[0] == 15 or used[0] in listed or 13 in listed or 14 in listed and 15 in listed: continue
                x[used[0]] = DATA + 2048 + 4 * rng.randrange(-20, 20)
            elif 13 in used: continue
        if k in ('bx', 'blx') and used and used[0] != 15: x[used[0]] = CODE + 4 * rng.randrange(-64, 64) + rng.randrange(2)
        if k.startswith('ldr') and used[:1] == [15]: continue
        uc.mem_write(DATA, page); uc.mem_write(CODE, code); uc.ctl_remove_cache(CODE, CODE + 4); uc.reg_write(A.UC_ARM_REG_CPSR, cpsr)
        uc.reg_write_batch(list(zip(rs + ds, x + d)) + [(A.UC_ARM_REG_FPSCR, 0)])
        try: uc.emu_start(CODE | thumb, 0, count=1)
        except unicorn.UcError as e: refused[k] += 1; continue
        seen[tag] += 1; tests.append((code, ins, x, d, cpsr)); wanted.append((uc.reg_read_batch(rs + [A.UC_ARM_REG_PC] + ds + [A.UC_ARM_REG_CPSR, A.UC_ARM_REG_FPSCR]), bytes(uc.mem_read(DATA, 4096))))
    t = tempfile.mkdtemp(prefix='cpudiff'); fi, fo = os.path.join(t, 'in.bin'), os.path.join(t, 'out.bin')
    with open(fi, 'wb') as h:
        h.write(page)
        for code, ins, x, d, cpsr in tests: h.write(REC.pack(code, cpsr, 0, 0, *x, CODE, *d))
    subprocess.run([os.path.abspath(a.runner), fi, fo], check=True); got = open(fo, 'rb').read(); os.remove(fi); os.remove(fo); os.rmdir(t)
    bad = collections.defaultdict(list); missing = collections.Counter(); example = {}; total = collections.Counter(); names = [f'r{i}' for i in range(13)] + ['sp', 'lr', 'pc'] + [f'd{i}' for i in range(32)] + ['cpsr', 'fpscr-nzcv']
    for i, ((code, ins, x, d, cpsr), (w, after)) in enumerate(zip(tests, wanted)):
        o = i * (REC.size + 4096); g = REC.unpack_from(got, o); k = ins.mnemonic; total[k] += 1
        if g[3] != 0: missing[k] += 1; example.setdefault(k, f'{code.hex()} {k} {ins.op_str} (resultado {g[3]})'); continue
        have = list(g[4:20]) + list(g[20:52]) + [g[1] & 0xFE0FFC20, g[2] & 0xF0000000]; want = list(w[:-2]) + [w[-2] & 0xFE0FFC20, w[-1] & 0xF0000000]; want[15] &= ~1
        diff = [f'{n}: nosso {p:#x} certo {q:#x}' for n, p, q in zip(names, have, want) if p != q]; memory = got[o + REC.size:o + REC.size + 4096]
        if memory != after: at = [j for j in range(4096) if memory[j] != after[j]]; diff.append(f'mem +{at[0]:#x}..{at[-1]:#x}: nosso {memory[at[0]:at[-1] + 1][:24].hex()} certo {after[at[0]:at[-1] + 1][:24].hex()}')
        if diff: bad[k].append((code, ins, x, d, cpsr, diff))
    print(f'{a.mode}/{a.klass}: {len(tests)} instrucoes, {len(total)} mnemonicos, {sum(map(len, bad.values()))} divergencias em {len(bad)}, {sum(missing.values())} recusas em {len(missing)}')
    for m, l in sorted(bad.items(), key=lambda e: -len(e[1]) / total[e[0]])[:a.show]:
        code, ins, x, d, cpsr, diff = l[0]; print(f'{m}: {len(l)}/{total[m]}  {code[:ins.size].hex()}  {ins.mnemonic} {ins.op_str}  cpsr={cpsr:08x}'); print('    ', '; '.join(diff)[:230])
        print('     entrada', ' '.join(f'r{n}={x[n]:x}' for n in sorted(set(regs(ins.op_str))) if n < 15), ' '.join(f'd{n}={d[n]:016x}' for n in sorted({int(r) for r in re.findall(r'\bd(\d+)', ins.op_str)} | {j for r in re.findall(r'\bq(\d+)', ins.op_str) for j in (2 * int(r), 2 * int(r) + 1)} | {int(r) // 2 for r in re.findall(r'\bs(\d+)', ins.op_str)})[:6]))
    for m, n in sorted(missing.items(), key=lambda e: -e[1]): print(f'RECUSA {m} {n}/{total[m]}  {example[m]}')


if __name__ == '__main__': main()
