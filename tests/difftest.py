"""
difftest.py - differential test of the libdtusb ARM core against Unicorn.

Generates random ARMv4T (ARM and Thumb) instructions with random register
and memory state, executes one instruction in both emulators and compares
registers, CPSR and data memory. Encodings that are UNPREDICTABLE on ARMv4
or that legitimately differ on Unicorn's ARMv5 model (interworking loads,
v5-only instructions, PC-relative store offsets) are not generated.

usage: python tests/difftest.py path/to/armstep.dll [count] [seed]
"""
import ctypes, random, struct, sys
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import *

DLL = ctypes.CDLL(sys.argv[1])
COUNT = int(sys.argv[2]) if len(sys.argv) > 2 else 200000
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rng = random.Random(SEED)

DLL.t_new.restype = ctypes.c_void_p
DLL.t_set.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint32]
DLL.t_get.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32)]
DLL.t_mem.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_int]
DLL.t_step.argtypes = [ctypes.c_void_p]

RAM = 0x20000
CODE = 0x1000
DATA_LO, DATA_HI = 0x10000, 0x12000
mine = DLL.t_new()

uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
try:
    uc.ctl_set_cpu_model(UC_CPU_ARM_926)
except Exception:
    pass
uc.mem_map(0, RAM)
# Unicorn's count=1 single-step is unreliable here; stop from a code hook
# just before a second instruction would execute.
_seen = [0]
def _hook(u, addr, size, ud):
    _seen[0] += 1
    if _seen[0] > 1:
        u.emu_stop()
uc.hook_add(UC_HOOK_CODE, _hook)
UC_REGS = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC]

def r(n): return rng.getrandbits(n)
def reg(excl=()):
    while True:
        x = rng.randrange(16)
        if x not in excl: return x
def cond(): return 0xe if rng.random() < 0.6 else rng.randrange(15)

# ---------------- ARM generators ----------------
def g_dp_imm():
    while True:
        opc = rng.randrange(16); s = r(1)
        if 8 <= opc <= 11: s = 1
        rd = reg((15,)); rn = reg()
        return cond() << 28 | 1 << 25 | opc << 21 | s << 20 | rn << 16 | rd << 12 | r(12)
def g_dp_shimm():
    opc = rng.randrange(16); s = r(1)
    if 8 <= opc <= 11: s = 1
    return cond() << 28 | opc << 21 | s << 20 | reg() << 16 | reg((15,)) << 12 | r(5) << 7 | r(2) << 5 | reg()
def g_dp_shreg():
    opc = rng.randrange(16); s = r(1)
    if 8 <= opc <= 11: s = 1
    return cond() << 28 | opc << 21 | s << 20 | reg((15,)) << 16 | reg((15,)) << 12 | reg((15,)) << 8 | r(2) << 5 | 1 << 4 | reg((15,))
def g_mul():
    rd = reg((15,)); rm = reg((15, rd))
    return cond() << 28 | r(2) << 20 | rd << 16 | reg((15,)) << 12 | reg((15,)) << 8 | 0x90 | rm
def g_mull():
    hi = reg((15,)); lo = reg((15, hi)); rm = reg((15, hi, lo))
    return cond() << 28 | 1 << 23 | r(3) << 20 | hi << 16 | lo << 12 | reg((15,)) << 8 | 0x90 | rm
def wb_rules(p, w, rn, rd):
    return (p == 0 or w == 1) and (rn == 15 or rn == rd)
def g_ldst_imm():
    while True:
        p, u, b, w, l = r(1), r(1), r(1), r(1), r(1)
        rn = reg(); rd = reg((15,))
        if wb_rules(p, w, rn, rd): continue
        if p == 0: w = 0  # T variants behave the same in privileged mode; keep plain
        return cond() << 28 | 1 << 26 | p << 24 | u << 23 | b << 22 | w << 21 | l << 20 | rn << 16 | rd << 12 | (r(12) & (0xfff if b else 0xffc))
def g_ldst_reg():
    while True:
        p, u, b, w, l = r(1), r(1), r(1), r(1), r(1)
        rn = reg(); rd = reg((15,)); rm = reg((15,))
        if wb_rules(p, w, rn, rd) or (wb_rules(p, w, rn, -1) and rm == rn): continue
        if p == 0: w = 0
        return cond() << 28 | 3 << 25 | p << 24 | u << 23 | b << 22 | w << 21 | l << 20 | rn << 16 | rd << 12 | (r(5) << 7 if b else 0) | rm
def g_half():
    while True:
        p, u, i, w, l = r(1), r(1), r(1), r(1), r(1)
        sh = 1 if l == 0 else rng.choice((1, 2, 3))
        rn = reg(); rd = reg((15,)); rm = reg((15,))
        if wb_rules(p, w, rn, rd): continue
        if p == 0: w = 0
        lo = (r(4) & (0xf if sh == 2 else 0xe)) if i else rm
        return cond() << 28 | p << 24 | u << 23 | i << 22 | w << 21 | l << 20 | rn << 16 | rd << 12 | r(4) << 8 | 1 << 7 | sh << 5 | 1 << 4 | lo
def g_block():
    while True:
        p, u, w, l = r(1), r(1), r(1), r(1)
        rn = reg((15,)); lst = r(15)
        if not lst: continue
        if w and (lst >> rn) & 1: continue
        return cond() << 28 | 4 << 25 | p << 24 | u << 23 | w << 21 | l << 20 | rn << 16 | lst
def g_swp():
    rn = reg((15,)); rd = reg((15, rn)); rm = reg((15, rn))
    return cond() << 28 | 1 << 24 | r(1) << 22 | rn << 16 | rd << 12 | 0x90 | rm
def g_mrs():
    return cond() << 28 | 0x010f0000 | reg((15,)) << 12
def g_msr_flags():
    if r(1):
        return cond() << 28 | 0x0328f000 | r(12)
    return cond() << 28 | 0x0128f000 | reg((15,))
def g_branch():
    off = rng.randrange(-0x300, 0x3000) & 0xffffff
    return cond() << 28 | 5 << 25 | r(1) << 24 | off
def g_bx():
    return cond() << 28 | 0x012fff10 | reg((15,))

ARM_GENS = [(g_dp_imm, 6), (g_dp_shimm, 8), (g_dp_shreg, 5), (g_mul, 2), (g_mull, 2), (g_ldst_imm, 4),
            (g_ldst_reg, 4), (g_half, 4), (g_block, 4), (g_swp, 1), (g_mrs, 1), (g_msr_flags, 1),
            (g_branch, 1), (g_bx, 1)]

# ---------------- Thumb generator ----------------
def g_thumb():
    while True:
        op = r(16)
        top5 = op >> 11
        if top5 in (0x1d, 0x1e, 0x1f):         # BLX suffix (v5), BL halves
            continue
        if (op & 0xff00) in (0xde00, 0xdf00):  # undefined / SWI
            continue
        if (op & 0xf000) == 0xb000:
            ok = (op & 0xff00) == 0xb000 or (op & 0xfe00) == 0xb400 or (op & 0xff00) == 0xbc00
            if (op & 0xff00) == 0xb000 and False: ok = False
            if not ok or ((op & 0xfe00) in (0xb400, 0xbc00) and (op & 0xff) == 0):
                continue
        if (op & 0xfc00) == 0x4400:            # hi register ops
            h1, h2 = (op >> 7) & 1, (op >> 6) & 1
            opc = (op >> 8) & 3
            if opc == 3:
                if h1: continue                # BLX
                if ((op >> 3) & 15) == 15: continue
            elif not (h1 or h2):
                continue                       # unpredictable on v4T
            if opc == 1 and (op & 7 | h1 << 3) == 15: continue
            if opc in (0, 2) and (op & 7 | h1 << 3) == 15 and ((op >> 3) & 15) == 15: continue
        if (op & 0xf000) == 0xc000:            # ldmia/stmia
            rb = (op >> 8) & 7; lst = op & 0xff
            if not lst: continue
            if (lst >> rb) & 1: continue
        return op

def rand_value():
    x = rng.random()
    if x < 0.45:
        return rng.randrange(DATA_LO, DATA_HI) & ~rng.choice((0, 0, 3, 1))  # may be unaligned for ALU ops
    if x < 0.6:
        return rng.choice((0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0xfffffffe, 31, 32, 33, 0x100))
    return r(32)

MEM_GENS = {g_ldst_imm, g_ldst_reg, g_half, g_block, g_swp}

def thumb_is_mem(op):
    return 0x4800 <= op < 0xa000 or 0xc000 <= op < 0xd000 or (op & 0xf600) == 0xb400

def run_one(thumb):
    if thumb:
        op = g_thumb(); mem = thumb_is_mem(op)
    else:
        gen = rng.choices([g for g, _ in ARM_GENS], [w for _, w in ARM_GENS])[0]
        op = gen(); mem = gen in MEM_GENS
    regs = [(rand_value() & ~3 if mem else rand_value()) for _ in range(15)] + [CODE]
    if not thumb and (op & 0x0ffffff0) == 0x012fff10 and (regs[op & 15] & 3) == 2:
        return 'skip'  # BX to a non-word-aligned ARM address: UNPREDICTABLE
    regs[13] = rng.randrange(DATA_LO + 0x200, DATA_HI - 0x200) & ~3
    cpsr = (r(4) << 28) | 0xd3 | (0x20 if thumb else 0)
    data = bytes(r(8) for _ in range(DATA_HI - DATA_LO))
    code = struct.pack('<H' if thumb else '<I', op)

    # unicorn
    uc.mem_write(DATA_LO, data)
    uc.mem_write(CODE, code + b'\0' * 8)
    uc.ctl_remove_cache(CODE, CODE + 16)  # drop the stale translated block
    uc.reg_write(UC_ARM_REG_CPSR, cpsr & ~0x20)
    for i in range(15):
        uc.reg_write(UC_REGS[i], regs[i])
    try:
        _seen[0] = 0
        uc.emu_start(CODE | (1 if thumb else 0), 0xffffffff)
    except UcError:
        return 'skip'
    u_regs = [uc.reg_read(x) for x in UC_REGS]
    u_cpsr = uc.reg_read(UC_ARM_REG_CPSR)
    u_mem = bytes(uc.mem_read(DATA_LO, DATA_HI - DATA_LO))

    # mine
    buf = ctypes.create_string_buffer(data, len(data))
    DLL.t_mem(mine, DATA_LO, buf, len(data), 1)
    cb = ctypes.create_string_buffer(code + b'\0' * 8, len(code) + 8)
    DLL.t_mem(mine, CODE, cb, len(code) + 8, 1)
    arr = (ctypes.c_uint32 * 16)(*regs)
    DLL.t_set(mine, arr, cpsr)
    st = DLL.t_step(mine)
    out = (ctypes.c_uint32 * 16)()
    c = ctypes.c_uint32()
    DLL.t_get(mine, out, ctypes.byref(c))
    mbuf = ctypes.create_string_buffer(len(data))
    DLL.t_mem(mine, DATA_LO, mbuf, len(data), 0)
    m_regs = list(out)
    m_cpsr = c.value
    if st:
        return ('mine-exc', op, thumb, st)

    diffs = []
    for i in range(16):
        if m_regs[i] != u_regs[i]:
            diffs.append('r%d mine=%08x uc=%08x' % (i, m_regs[i], u_regs[i]))
    if (m_cpsr & 0xf00000ff) != (u_cpsr & 0xf00000ff):
        diffs.append('cpsr mine=%08x uc=%08x' % (m_cpsr, u_cpsr))
    if mbuf.raw != u_mem:
        for k in range(len(data)):
            if mbuf.raw[k] != u_mem[k]:
                diffs.append('mem[%05x] mine=%02x uc=%02x' % (DATA_LO + k, mbuf.raw[k], u_mem[k]))
                break
    if diffs:
        return ('diff', op, thumb, regs, cpsr, diffs)
    return 'ok'

stats = {'ok': 0, 'skip': 0, 'diff': 0, 'mine-exc': 0}
shown = 0
for n in range(COUNT):
    res = run_one(thumb=(n % 3 == 2))
    key = res if isinstance(res, str) else res[0]
    stats[key] += 1
    if key != 'ok' and key != 'skip' and shown < 25:
        shown += 1
        if key == 'diff':
            _, op, th, regs, cpsr, diffs = res
            print('%s %0*x cpsr=%08x regs=%s\n    %s' % ('T' if th else 'A', 4 if th else 8, op, cpsr,
                  ' '.join('%x' % v for v in regs), '; '.join(diffs)))
        else:
            print('mine raised exception on %s %x (code %d)' % ('T' if res[2] else 'A', res[1], res[3]))
print(stats)
sys.exit(1 if stats['diff'] or stats['mine-exc'] else 0)
