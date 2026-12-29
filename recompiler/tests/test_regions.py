"""Region code (nds_recompile --regions) against the interpreter: random ARM and
Thumb programs with loops, calls, interworking and computed jumps, run over RAM,
unmapped pages and devices with polls that yield at random."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import hashlib
import random
import subprocess

p = argparse.ArgumentParser()
for name in ['recompiler', 'compiler', 'cxx', 'runtime_include', 'core_include', 'core_lib', 'work']:
    p.add_argument('--' + name.replace('_', '-'), required=True)
p.add_argument('--programs', type=int, default=400)
p.add_argument('--rounds', type=int, default=40)
p.add_argument('--seed', type=int, default=1)
a = p.parse_args()
work = Path(a.work)
work.mkdir(parents=True, exist_ok=True)
R = random.Random(a.seed)
BASE, SLOT = 0x02010000, 0x400
AL = 14
rnd = R.randrange  
low = lambda: rnd(7)                       # r7 counts loops
src = lambda: rnd(13)
cond = lambda: AL if R.random() < .65 else rnd(14)


def arm():
    c, kind = cond() << 28, R.random()
    if kind < .38:                                      # data processing
        op = rnd(16)
        s = 1 if 8 <= op < 12 else rnd(2)
        rd = 0 if 8 <= op < 12 else low()
        form = R.random()
        if form < .4:
            op2 = 1 << 25 | rnd(4096)
        elif form < .8:
            op2 = rnd(32) << 7 | rnd(4) << 5 | src()
        else:
            op2 = low() << 8 | rnd(4) << 5 | 1 << 4 | src()
        rn = src() if op2 >> 4 & 1 and not op2 >> 25 else rnd(16)
        if rn == 14 or 12 < rn < 15:
            rn = 1
        if op in (13, 15):
            rn = 0
        return c | op << 21 | s << 20 | rn << 16 | rd << 12 | op2
    if kind < .46:                                      # multiplies
        d, n, m, s = low(), low(), low(), low()
        op = R.choice([0, 1, 4, 5, 6, 7])
        if op >= 4 and d == n:
            n = (d + 1) % 7
        if m in (d, n):
            m = next(r for r in range(7) if r not in (d, n))
        return c | op << 21 | rnd(2) << 20 | d << 16 | n << 12 | s << 8 | 0x90 | m
    if kind < .52:                                      # DSP multiplies, Q ops, CLZ
        d, n, m, s = low(), low(), low(), low()
        k = rnd(4)
        if k == 0:
            return c | 0x016F0F10 | d << 12 | m
        if k == 1:
            return c | 0x01000050 | rnd(4) << 21 | n << 16 | d << 12 | m
        op = rnd(4)
        if op == 2 and d == n:
            n = (d + 1) % 7
        return c | 0x01000080 | op << 21 | d << 16 | n << 12 | s << 8 | rnd(4) << 5 | m
    if kind < .55:                                      # SWP(B)
        return c | 0x01000090 | rnd(2) << 22 | rnd(8, 12) << 16 | low() << 12 | low()
    if kind < .59:                                      # MRS, MSR flags / I
        k = rnd(4)
        # The interpreter does not keep CPSR's reserved bits, so a seed has
        # either MRS or an MSR that may set them.
        if k == 0 and a.seed % 2:
            return c | 0x010F0000 | low() << 12
        if k <= 1 and not a.seed % 2:
            return c | 0x0128F000 | low()
        if k == 2:
            return c | 0x0328F000 | 4 << 8 | rnd(32) << 3
        return c | 0x0321F000 | R.choice([0x1F, 0x9F, 0x5F])
    pre, up, wb, load = (rnd(2) for _ in range(4))
    if not pre:
        wb = 0
    rn = rnd(8, 12)
    if kind < .76:                                      # LDR/STR(B)
        off = rnd(64)
        if R.random() < .3:
            off = 1 << 25 | rnd(32) << 7 | rnd(4) << 5 | R.choice([1, 3, 5])
        if load and R.random() < .1:
            return c | 0x059F0000 | low() << 12 | rnd(64) * 4
        return (c | 1 << 26 | pre << 24 | up << 23 | rnd(2) << 22 | wb << 21 |
                load << 20 | rn << 16 | low() << 12 | off)
    if kind < .88:                                      # halfword, signed, double
        sh = rnd(1, 4)
        rd = low()
        if not load and sh > 1:
            rd = rnd(3) * 2
        off = rnd(48)
        return (c | pre << 24 | up << 23 | 1 << 22 | wb << 21 | load << 20 |
                rn << 16 | rd << 12 | (off >> 4) << 8 | 0x90 | sh << 5 | off & 15)
    regs = rnd(1, 128) | (rnd(16) << 8 if R.random() < .3 else 0)
    if load:
        regs &= ~(1 << rn) if wb else 0xFFFF
        regs = regs or 1
    return c | 1 << 27 | pre << 24 | up << 23 | wb << 21 | load << 20 | rn << 16 | regs


def thumb():
    kind, base = R.random(), 6
    lo = lambda: rnd(6)
    if kind < .20:
        return rnd(3) << 11 | rnd(32) << 6 | rnd(8) << 3 | lo()
    if kind < .28:
        return 0x1800 | rnd(4) << 9 | rnd(8) << 6 | rnd(8) << 3 | lo()
    if kind < .42:
        return 0x2000 | rnd(4) << 11 | lo() << 8 | rnd(256)
    if kind < .56:
        return 0x4000 | rnd(16) << 6 | rnd(8) << 3 | lo()
    if kind < .62:                                      # high registers
        op = rnd(3)
        return 0x4400 | op << 8 | R.choice([8, 9, 10, 11, 12, 1, 2]) << 3 | lo()
    if kind < .66:
        return 0x4800 | lo() << 8 | rnd(32)
    if kind < .74:
        return 0x5000 | rnd(8) << 9 | rnd(4) << 6 | base << 3 | lo()
    if kind < .88:
        return R.choice([0x6000, 0x7000, 0x8000]) | rnd(2) << 11 | rnd(32) << 6 | base << 3 | lo()
    if kind < .92:
        return 0x9000 | rnd(2) << 11 | lo() << 8 | rnd(4, 20)  # clear of return addresses
    if kind < .95:
        return 0xA000 | rnd(2) << 11 | lo() << 8 | rnd(64)
    return 0xC000 | rnd(2) << 11 | base << 8 | rnd(1, 64)


def assemble(is_thumb, at, callees, only_arm):
    """One function at `at`: callees are (address, is_thumb)."""
    w = 2 if is_thumb else 4
    code, returns = [], []
    here = lambda: at + len(code) * w
    leaf = not callees and R.random() < .6
    if not leaf:
        code.append(0xB500 if is_thumb else 0xE92D4000)  # push {lr}
    gen = thumb if is_thumb else arm

    def straight(n):
        for _ in range(n):
            code.append(gen())

    def bcond(c, to, where):
        off = to - where - 2
        code[where] = (0xD000 | c << 8 | off & 0xFF) if is_thumb else (
            c << 28 | 0x0A000000 | off & 0xFFFFFF)

    def call(to, to_thumb):
        if is_thumb:
            off = to - (here() + 4 if to_thumb else (here() + 4) & ~3)
            code.append(0xF000 | off >> 12 & 0x7FF)
            code.append((0xF800 if to_thumb else 0xE800) | off >> 1 & 0x7FF)
            return
        off = to - here() - 8
        if to_thumb:
            code.append(0xFA000000 | (off & 2) << 23 | off >> 2 & 0xFFFFFF)
        elif R.random() < .5:
            code.append(cond() << 28 | 0x0B000000 | off >> 2 & 0xFFFFFF)
        else:                                            # mov lr, pc; bx/mov r12
            off = to - (here() + 16)
            code.extend([0xE59FC000 | 8, 0xE1A0E00F,
                         R.choice([0xE12FFF1C, 0xE1A0F00C]), 0xEA000000, to])
            # The finder ends a function at the jump; the game's static scan
            # is what seeds the code behind it.
            returns.append((here() - 8, False))

    for _ in range(rnd(1, 6)):
        straight(rnd(1, 7))
        kind = R.random()
        if kind < .3:                                    # forward skip
            hole = len(code)
            code.append(0)
            straight(rnd(1, 6))
            bcond(rnd(14), len(code), hole)
        elif kind < .6:                                  # counted loop
            k = rnd(1, 6)
            code.append(0x2700 | k if is_thumb else 0xE3A07000 | k)
            top = len(code)
            straight(rnd(1, 9))
            code.append(0x3F01 if is_thumb else 0xE2577001)
            code.append(0)
            bcond(12, top, len(code) - 1)
        elif kind < .7 and not is_thumb:                 # jump ladder
            n = rnd(2, 5)
            code.append(0xE2000000 | rnd(7) << 16 | 5 << 12 | 7)  # and r5, rX, #7
            code.append(0xE3550000 | n - 1)
            code.append(0x908FF105)                      # addls pc, pc, r5, lsl #2
            first = len(code)
            code.extend([0] * (n + 1))
            ends = []
            for i in range(n + 1):
                bcond(AL, len(code), first + i)
                straight(rnd(1, 4))
                ends.append(len(code))
                code.append(0)
            for e in ends:
                bcond(AL, len(code), e)
        elif callees:
            call(*R.choice(callees))
    if leaf:
        code.append(0x4770 if is_thumb else R.choice(
            [0xE12FFF1E, 0xE1A0F00E] if only_arm else [0xE12FFF1E]))
    elif is_thumb and R.random() < .5:
        code.extend([0xBC08, 0x4718])                    # pop {r3}; bx r3
    else:
        code.append(0xBD00 if is_thumb else R.choice([0xE8BD8000, 0xE49DF004]))
    return b''.join(x.to_bytes(w, 'little') for x in code), returns


image, table, seeds = bytearray(), [], ''
for n in range(a.programs):
    slot, parts, pads, blob = BASE + n * SLOT, [], [], bytearray()
    only_arm = n % 3 == 0
    for depth in range(rnd(1, 4)):
        while True:
            t = not only_arm and R.random() < .5
            at = slot + (len(blob) + 3 & ~3)
            f, returns = assemble(t, at, parts, only_arm)
            if at + len(f) <= slot + SLOT:
                break
            if not parts:
                continue
            f = None
            break
        if f is None:
            break
        blob += bytes(at - slot - len(blob)) + f
        parts.append((at, t))
        pads += returns
    image += blob + bytes(SLOT - len(blob))
    table.append(parts[-1])
    seeds += ''.join(f'[[entry_point]]\naddr={x}\nmode="{"thumb" if t else "arm"}"\n'
                     f'name="f{x:x}"\n' for x, t in parts + pads)
image = bytes(image)
(work / 'regions.bin').write_bytes(image)
(work / 'regions.toml').write_text(
    f'[program]\nname="regions"\nid="regions"\nload_address={BASE}\n'
    f'size={len(image)}\nentry_pc={table[0][0]}\n'
    f'[identity]\nsha1="{hashlib.sha1(image).hexdigest()}"\n{seeds}')
subprocess.run([a.recompiler, '--config', work / 'regions.toml', '--bank', 'regions',
                '--validate-live-bytes', '--coalesce-fallthroughs', '--regions', 'arm9',
                '--shards', '8', '--stable-address-shards',
                '--bin', work / 'regions.bin', '--out', work],
               check=True, stdout=subprocess.DEVNULL)
(work / 'region_programs.inc').write_text(
    f'constexpr uint32_t kBase = {BASE:#x}u, kSize = {len(image)}u, kRounds = {a.rounds}u;\n'
    'static const uint32_t programs[] = {' + ','.join(f'{x | t:#x}u' for x, t in table) + '};\n')
here = Path(__file__).parent
flags = ['-O2', '-w', '-DNDS_STATIC_CPU=0', '-I', a.runtime_include, '-I', a.core_include, '-I', work]
sources = [work / f'regions_{i:02d}.c' for i in range(8)] + [work / 'regions_dispatch.c']


def obj(f):
    o = work / (f.stem + '.o')
    subprocess.run([a.compiler, '-x', 'c', *flags, '-c', f, '-o', o], check=True)
    return o


with ThreadPoolExecutor(4) as pool:
    objects = list(pool.map(obj, sources))
exe = work / 'regions.exe'
subprocess.run([a.cxx, '-std=c++20', '-O2', '-w', '-I', a.runtime_include, '-I', a.core_include,
                '-I', work, here / 'region_probe.cpp', *objects, a.core_lib, '-o', exe], check=True)
raise SystemExit(subprocess.run([exe, work / 'regions.bin']).returncode)
