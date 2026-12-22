"""Memory runs (codegen version 6) against the same code one instruction at a
time: random ARM and Thumb programs, compiled both ways and executed over RAM,
TCM, mirrors, window edges and non-RAM addresses."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import hashlib
import random
import re
import subprocess

p = argparse.ArgumentParser()
for name in ['recompiler', 'compiler', 'runtime_include', 'core_include', 'work']:
    p.add_argument('--' + name.replace('_', '-'), required=True)
p.add_argument('--programs', type=int, default=120)
p.add_argument('--seed', type=int, default=6)
a = p.parse_args()
work = Path(a.work)
work.mkdir(parents=True, exist_ok=True)
R = random.Random(a.seed)
BASE, SLOT = 0x02010000, 0x100


def arm(i, n):
    cond = 0xE if R.random() < .7 else R.randrange(14)
    kind, low, any_ = R.random(), lambda: R.randrange(8), lambda: R.randrange(15)
    if kind < .06 and i + 2 < n:                       # B<cond> forward
        return R.randrange(14) << 28 | 0x0A000000 | R.randrange(n - i - 1)
    if kind < .30:                                     # data processing
        op = R.randrange(16)
        s = 1 if 8 <= op < 12 else R.randrange(2)
        rn, rd = any_(), low()
        if R.random() < .5:
            op2 = 1 << 25 | R.randrange(4096)
        else:
            op2 = R.randrange(32) << 7 | R.randrange(4) << 5 | any_()
        return cond << 28 | op << 21 | s << 20 | rn << 16 | rd << 12 | op2
    if kind < .35:                                     # MUL
        d, m = R.sample(range(8), 2)
        return cond << 28 | R.randrange(2) << 20 | d << 16 | low() << 8 | 0x90 | m
    if kind < .65:                                     # LDR/STR(B)
        pre, up, byte, wb, load = (R.randrange(2) for _ in range(5))
        rn = R.randrange(8, 15)
        rd = low() if load or R.random() < .9 else 15
        if R.random() < .1:
            rn, pre, wb = 15, 1, 0
        if not pre:
            wb = 0                                     # W here means LDRT
        off = R.randrange(64)
        if R.random() < .3:
            off = 1 << 25 | R.randrange(3) << 7 | R.choice([1, 3, 5, 7])
        return (cond << 28 | 1 << 26 | pre << 24 | up << 23 | byte << 22 |
                wb << 21 | load << 20 | rn << 16 | rd << 12 | off)
    if kind < .80:                                     # halfword / signed
        pre, up, wb, load = (R.randrange(2) for _ in range(4))
        sh = R.randrange(1, 4) if load else 1
        if not pre:
            wb = 0
        off = R.randrange(48)
        return (cond << 28 | pre << 24 | up << 23 | 1 << 22 | wb << 21 |
                load << 20 | R.randrange(8, 15) << 16 | low() << 12 |
                (off >> 4) << 8 | 0x90 | sh << 5 | off & 15)
    load = R.randrange(2)                              # LDM/STM
    rn = R.randrange(8, 15)
    regs = R.randrange(1, 256) | (R.randrange(256) << 8 if R.random() < .2 else 0)
    if load:
        regs &= 0x7FFF
    return (cond << 28 | 1 << 27 | R.randrange(4) << 23 | R.randrange(2) << 21 |
            load << 20 | rn << 16 | (regs or 1))


def thumb(i, n):
    low, kind = lambda: R.randrange(8), R.random()
    base = lambda: R.choice([2, 3, 6, 7])
    if kind < .06 and i + 3 < n:
        return 0xD000 | R.randrange(14) << 8 | R.randrange(n - i - 2)
    if kind < .20:
        return R.randrange(3) << 11 | R.randrange(32) << 6 | low() << 3 | R.choice([0, 1, 4, 5])
    if kind < .35:
        return 0x2000 | R.randrange(4) << 11 | R.choice([0, 1, 4, 5]) << 8 | R.randrange(256)
    if kind < .45:
        return 0x4000 | R.randrange(16) << 6 | low() << 3 | R.choice([0, 1, 4, 5])
    if kind < .50:
        return 0x4800 | low() << 8 | R.randrange(16)
    if kind < .60:
        return 0x5000 | R.randrange(8) << 9 | R.choice([1, 5]) << 6 | base() << 3 | R.choice([0, 1, 4, 5])
    if kind < .80:
        return R.choice([0x6000, 0x7000, 0x8000]) | R.randrange(2) << 11 | R.randrange(32) << 6 | base() << 3 | R.choice([0, 1, 4, 5])
    if kind < .86:
        return 0x9000 | R.randrange(2) << 11 | R.choice([0, 1, 4, 5]) << 8 | R.randrange(16)
    if kind < .93:
        return 0xB400 | R.randrange(2) << 11 | R.randrange(1, 256)
    return 0xC000 | R.randrange(2) << 11 | base() << 8 | R.randrange(1, 256)


image, entries, table = bytearray(), '', []
for n in range(a.programs):
    is_thumb = n % 3 == 2
    count = R.randrange(4, 60)
    if is_thumb:
        code = b''.join(thumb(i, count).to_bytes(2, 'little') for i in range(count))
        code += (0x4770).to_bytes(2, 'little')
    else:
        code = b''.join(arm(i, count).to_bytes(4, 'little') for i in range(count))
        code += (0xE12FFF1E).to_bytes(4, 'little')
    at = BASE + n * SLOT
    image += code + bytes(SLOT - len(code))
    mode = 'thumb' if is_thumb else 'arm'
    entries += (f'[[entry_point]]\naddr={at}\nmode="{mode}"\nname="p{n}"\n'
                f'size={len(code)}\n')
    table.append((at, is_thumb, n))
image = bytes(image)
sha = hashlib.sha1(image).hexdigest()
(work / 'runs.bin').write_bytes(image)
(work / 'runs.toml').write_text(
    f'[program]\nname="mem runs"\nid="mem_runs"\nload_address={BASE}\n'
    f'size={len(image)}\nentry_pc={BASE}\nauthoritative_entry_points=true\n'
    f'[identity]\nsha1="{sha}"\n{entries}')
subprocess.run([a.recompiler, '--config', work / 'runs.toml', '--bank',
                'mem_runs', '--bin', work / 'runs.bin', '--out', work],
               check=True, stdout=subprocess.DEVNULL)
bodies = [f for f in work.glob('mem_runs*.c') if 'dispatch' not in f.name]
text = ''.join(f.read_text() for f in bodies)
runs = text.count('#if defined(NDS_BANK_RUNS)')
assert runs > a.programs, f'only {runs} runs emitted'
names = {int(m[1], 16): m[2] for m in re.finditer(
    r'/\* (0x[0-9A-F]{8})  mode=[^\n]*\nvoid (\w+)\(void\)', text)}
(work / 'mem_run_shims.inc').write_text(
    ''.join(f'void {names[at]}(void);\n' for at, _, _ in table) +
    'static const struct { uint32_t pc; bool thumb; void (*fn)(void); } '
    'programs[] = {\n' + ''.join(
        f'    {{{at:#x}u, {str(t).lower()}, {names[at]}}},\n'
        for at, t, _ in table) + '};\n')

here = Path(__file__).parent
common = ['-O1', '-w', '-DNDS_FLAT_ARM9_TIMING=1', '-I', a.runtime_include,
          '-I', a.core_include, '-I', work]


def build(tag, extra):
    objects = []
    for f in bodies:
        obj = work / f'{f.stem}_{tag}.o'
        subprocess.run([a.compiler, '-x', 'c', *common, '-DNDS_STATIC_CPU=0',
                        *extra, '-c', f, '-o', obj], check=True)
        objects.append(obj)
    exe = work / f'mem_runs_{tag}.exe'
    subprocess.run([a.compiler, '-std=c++20', *common,
                    here / 'mem_run_probe.cpp', *objects, '-o', exe], check=True)
    return subprocess.run([exe], check=True, capture_output=True,
                          text=True).stdout.splitlines()


with ThreadPoolExecutor() as pool:
    got, want = pool.map(lambda v: build(*v), [
        ('runs', []), ('single', ['-DNDS_BANK_NO_RUNS=1'])])
assert len(want) > 3 * a.programs
bad = [(g, w) for g, w in zip(got, want) if g != w]
if bad or len(got) != len(want):
    raise SystemExit(f'{len(bad)} of {len(want)} differ, first: {bad[:3]}')
print(f'{runs} runs, {len(want)} results equal')
