"""Memory runs (codegen version 6) against the same code one instruction at a
time: random ARM and Thumb programs with loops, compiled both ways and executed
over RAM, TCM, mirrors, window edges and non-RAM addresses."""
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


def writes_r7(w, is_thumb):
    if is_thumb:
        if w >> 12 in (0, 1, 2, 3):
            return w >> 8 & 7 == 7 if w >> 13 == 1 else w & 7 == 7
        if w >> 10 == 0x10 or w >> 12 in (5, 6, 7, 8):
            return w & 7 == 7
        if w >> 11 == 9 or w >> 12 == 9:
            return w >> 8 & 7 == 7
        if w >> 12 == 0xB:
            return w >> 11 & 1 and w >> 7 & 1
        return w >> 12 == 0xC and (w >> 8 & 7 == 7 or w >> 7 & 1)
    if w >> 25 & 7 == 4:
        return w >> 20 & 1 and w >> 7 & 1
    if w >> 24 & 15 == 0 and w >> 4 & 15 == 9:
        return w >> 16 & 15 == 7
    return w >> 12 & 15 == 7


def with_loops(code, is_thumb):
    """Turns stretches of a program into counted loops on r7, which nothing
    else then writes. No loop is inside another, and a branch that would skip
    the count lands on it instead, so every program ends."""
    n = len(code)
    gen = thumb if is_thumb else arm
    is_b = (lambda w: w >> 12 == 0xD) if is_thumb else (
        lambda w: w >> 25 & 7 == 5)
    for i in range(n):
        while writes_r7(code[i], is_thumb):
            code[i] = gen(i, n)
    AL, GT, LE = 14, 12, 13

    def branch(at, to, cond):
        off = to - at - 2
        if not is_thumb:
            return cond << 28 | 0x0A000000 | off & 0xFFFFFF
        return 0xE000 | off & 0x7FF if cond == AL else (
            0xD000 | cond << 8 | off & 0xFF)

    count = lambda k: 0x2700 | k if is_thumb else 0xE3A07000 | k
    dec = 0x3F01 if is_thumb else 0xE2577001           # subs r7, r7, #1
    code[0], at, closing = count(R.randrange(1, 6)), 1, set()
    while at + 4 < n:
        top = at + R.randrange(3)
        end = top + R.choice([1, 2, 3, 5, 9, 14, 33])  # index of the back edge
        if end + 1 >= n:
            break
        if end - top >= 2 and R.random() < .4:         # leaves at the top
            code[top] = dec
            code[top + 1] = branch(top + 1, end + 1, LE)
            cuts.append(end + 1)
            code[end] = branch(end, top, AL)
            closing.add(top + 1)
            fixed.update((top, top + 1, end))
        else:                                          # leaves at the bottom
            code[end - 1] = dec
            code[end] = branch(end, top, GT)
            closing.add(end)
            fixed.update((end - 1, end))
        code[end + 1] = count(R.randrange(1, 6))
        fixed.add(end + 1)
        at = end + 2
    for i in range(n):
        if is_b(code[i]) and i not in fixed:
            off = code[i] & (0xFF if is_thumb else 0xFFFFFF)
            if i + 2 + off in closing:
                code[i] = branch(i, i + 1 + off,
                                 code[i] >> 8 & 15 if is_thumb else code[i] >> 28)
    return code


image, entries, table = bytearray(), '', []
for n in range(a.programs):
    is_thumb = n % 3 == 2
    count, width = R.randrange(4, 60), 2 if is_thumb else 4
    code = [(thumb if is_thumb else arm)(i, count) for i in range(count)]
    fixed = set()                                      # the loops' own code
    # The finder ends a function at an unconditional branch: what follows is
    # an entry of its own, and the recompiler merges the pieces again.
    cuts = [0]
    if n % 4 != 3:
        code = with_loops(code, is_thumb)
    code.append(0x4770 if is_thumb else 0xE12FFF1E)
    code = b''.join(w.to_bytes(width, 'little') for w in code)
    at = BASE + n * SLOT
    image += code + bytes(SLOT - len(code))
    mode = 'thumb' if is_thumb else 'arm'
    for i, cut in enumerate(cuts):
        end = cuts[i + 1] if i + 1 < len(cuts) else len(code) // width
        entries += (f'[[entry_point]]\naddr={at + cut * width}\nmode="{mode}"\n'
                    f'name="p{n}{"" if i == 0 else f"_{i}"}"\n'
                    f'size={(end - cut) * width}\n')
    table.append((at, is_thumb, n))
image = bytes(image)
sha = hashlib.sha1(image).hexdigest()
(work / 'runs.bin').write_bytes(image)
(work / 'runs.toml').write_text(
    f'[program]\nname="mem runs"\nid="mem_runs"\nload_address={BASE}\n'
    f'size={len(image)}\nentry_pc={BASE}\nauthoritative_entry_points=true\n'
    f'[identity]\nsha1="{sha}"\n{entries}')
subprocess.run([a.recompiler, '--config', work / 'runs.toml', '--bank',
                'mem_runs', '--validate-live-bytes',
                '--coalesce-fallthroughs', '--bin', work / 'runs.bin', '--out', work],
               check=True, stdout=subprocess.DEVNULL)
bodies = [f for f in work.glob('mem_runs*.c') if 'dispatch' not in f.name]
text = ''.join(f.read_text() for f in bodies)
runs = text.count('#if defined(NDS_BANK_RUNS)')
loops = len(re.findall(r'goto LM_', text))
assert runs > a.programs and loops > a.programs, f'only {runs}, {loops}'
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
print(f'{runs} runs, {loops} direct entries, {len(want)} results equal')
