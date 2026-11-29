#!/usr/bin/env python3
"""Generate nes/cpu6502_asm.asm: the MSP430X assembly 6502 core (CPU_ASM 1).

    python tools/gen_cpu_asm.py [--hot-bytes N]

Register map while 6502 code runs (see the CPU section of docs/CODE_GUIDE.md):
    R4  = -(cycles left)  (counts up; the run ends when R4 >= 0)
    R5  = instructions executed (reserved with --global_register, like the C core)
    R6  = A    R7 = X    R8 = Y     (bytes, upper bits zero)
    R9  = lazy N/Z, same meaning as s_nz: Z = low byte zero, N = bit 7 or bit 15
    R10 = 6502 PC as a 20-bit pointer into the PRG image or nes_ram
    R11 = flags: bit 0 = C, bit 8 = V (a copy of the MSP430 SR after ADC/SBC)
    R12 = 6502 S (byte)
    R13 = s_pcbase (6502 PC = low 16 bits of R10 - R13)
    R14, R15 = scratch
Between runs the state lives in the C globals of nes/cpu6502.c (s_a ... s_pcbase),
so cpu6502_state(), NMI/IRQ entry and the C fallback handlers see the same thing.

Each handler ends with "ADD #cycles,R4 / JGE exit / fetch / BR table(op*2)".
Handlers for the most frequent opcodes (by host measurement) go to LEA RAM
(.TI.ramfunc, copied at boot); the rest go to FRAM and are reached through a
4-byte trampoline in LEA RAM. BRK, PHP, PLP, RTI, JMP (ind) and the unofficial
opcodes run the C handler through a bridge (state synced to the globals).
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "nes", "cpu6502_asm.asm")

# Opcode share of executed instructions (%), SMB 3000 frames, host harness (-DHIST)
FREQ = dict((int(k, 16), float(v)) for k, v in re.findall(r"([0-9A-F]{2})\s+([0-9.]+)", """
C8 6.854 D0 6.782 85 5.067 4A 3.636 F0 3.627 C9 3.582 99 3.553 A5 3.325 AD 3.231 BD 3.227
20 2.919 60 2.759 10 2.379 90 2.324 18 2.309 29 2.308 88 2.269 B5 2.120 CA 2.006 A9 1.793
68 1.735 8D 1.570 B9 1.503 48 1.416 0A 1.404 69 1.304 A8 1.196 B1 1.194 E8 1.187 B0 1.152
4C 1.032 05 1.024 9D 0.995 A0 0.973 A6 0.883 86 0.835 AC 0.809 A4 0.799 38 0.791 C0 0.740
F5 0.732 2A 0.687 E0 0.639 A2 0.639 79 0.636 C5 0.614 30 0.547 BE 0.514 98 0.473 65 0.425
84 0.393 95 0.382 F9 0.363 E9 0.327 AA 0.300 AE 0.231 7E 0.211 7D 0.210 ED 0.206 6A 0.200
C6 0.186 75 0.177 E6 0.171 46 0.162 6C 0.159 CE 0.158 8A 0.142 D5 0.133 91 0.133 CD 0.112
09 0.104 8C 0.085 B4 0.080 E5 0.078 6D 0.076 3D 0.064 DD 0.058 49 0.058 BC 0.057 DE 0.052
8E 0.049 2C 0.046 2D 0.042 39 0.040 26 0.039 D9 0.032 45 0.030 40 0.030 EE 0.029 0D 0.028
24 0.024 25 0.020 F6 0.001 D6 0.001 2E 0.001 0E 0.001
"""))


def read_cycles():
    src = open(os.path.join(ROOT, "nes", "cpu6502.c"), encoding="utf-8").read()
    m = re.search(r"k_cyc\[256\]\s*=\s*\{(.*?)\};", src, re.S)
    cyc = [int(x) for x in re.findall(r"(\d+)u", m.group(1))]
    assert len(cyc) == 256
    return cyc


CYC = read_cycles()

# ---------------------------------------------------------------- layout engine
CG = {"0", "1", "2", "4", "8", "-1", "0xFFFF", "0xffff"}


def opnd_ext(o):
    o = o.strip()
    if o.startswith("#"):
        return 0 if o[1:] in CG else 2
    if o.startswith("&") or re.match(r"^[^@#&]+\(R\d+\)$", o):
        return 2
    return 0


def ins_size(text):
    t = text.split(";")[0].strip()
    if not t:
        return 0
    parts = t.split(None, 1)
    mn = parts[0].upper()
    ops = [x.strip() for x in parts[1].split(",")] if len(parts) > 1 else []
    if mn in ("NOP", "RETA", "CLRC", "SETC"):
        return 2
    if mn in ("PUSHM.A", "POPM.A", "PUSHM.W", "POPM.W"):
        return 2
    if mn in ("BRA", "CALLA"):
        return 4 if ops[0].startswith("#") or opnd_ext(ops[0]) else 2
    if mn in ("MOVA", "ADDA", "SUBA", "CMPA"):
        return 4 if (ops[0].startswith("#") or ops[0].startswith("&") or "(" in ops[0] or "(" in ops[1] or ops[1].startswith("&")) else 2
    size = 2
    if mn.split(".")[0].endswith("X") and mn.split(".")[0] not in ("SXT",):
        size += 2                               # extension word
    if mn.split(".")[0] in ("INC", "DEC", "TST", "CLR", "INV"):
        return size + opnd_ext(ops[0])
    if mn.split(".")[0] in ("RLA", "RLC"):          # ADD dst,dst
        return size + 2 * opnd_ext(ops[0])
    for o in ops:
        size += opnd_ext(o)
    return size


PC_DEST = re.compile(r"^\s*(BRA|RETA|BR|CALLA|\.word)\b|,\s*PC\s*$", re.I)
JUMP = re.compile(r"^\s*(JMP|JEQ|JZ|JNE|JNZ|JC|JNC|JHS|JLO|JN|JGE|JL)\b", re.I)
INV = {"JEQ": "JNE", "JZ": "JNZ", "JNE": "JEQ", "JNZ": "JZ", "JC": "JNC", "JNC": "JC", "JHS": "JLO",
       "JLO": "JHS", "JGE": "JL", "JL": "JGE"}


class Sec:
    def __init__(self, name):
        self.name = name
        self.items = []          # ('L', name) | ('I', text) | ('J', cond, target) | ('D', text)

    def label(self, n): self.items.append(("L", n))
    def ins(self, *ts):
        for t in ts:
            self.items.append(("I", t))
    def j(self, cond, target): self.items.append(("J", cond, target))
    def data(self, t): self.items.append(("D", t))


def layout(secs, near_limit=900):
    """Pick near (Jcc) or far forms; returns final text lines per section."""
    far = set()          # (sec index, item index) of jumps emitted in far form
    for _ in range(20):
        addr = {}
        pos = {}
        for si, s in enumerate(secs):
            a = 0
            for ii, it in enumerate(s.items):
                pos[(si, ii)] = a
                if it[0] == "L":
                    addr[it[1]] = (si, a)
                elif it[0] == "I":
                    a += ins_size(it[1]) + 2          # +2: a CPU40 NOP may follow a jump
                elif it[0] == "D":
                    a += 2
                else:
                    a += 2 if (si, ii) not in far else (4 if it[1] == "JMP" else 10)
        changed = False
        exit_stubs = {}
        for si, s in enumerate(secs):
            for ii, it in enumerate(s.items):
                if it[0] != "J" or (si, ii) in far:
                    continue
                tgt = it[2]
                if tgt == "EXIT":
                    continue
                ts, ta = addr[tgt]
                if ts != si or abs(ta - pos[(si, ii)]) > near_limit:
                    far.add((si, ii))
                    changed = True
        if not changed:
            break
    # resolve EXIT jumps to the nearest exit stub in the same section
    out = []
    for si, s in enumerate(secs):
        stubs = [(a, n) for n, (ss, a) in addr.items() if ss == si and n.startswith("cpu_x")]
        lines = []
        for ii, it in enumerate(s.items):
            if it[0] == "L":
                lines.append(f"{it[1]}:")
            elif it[0] == "I":
                lines.append("        " + it[1])
            elif it[0] == "D":
                lines.append("        " + it[1])
            else:
                cond, tgt = it[1], it[2]
                if tgt == "EXIT":
                    p = pos[(si, ii)]
                    d, tgt = min((abs(a - p), n) for a, n in stubs)
                    assert d <= near_limit, f"no exit stub near {s.name} item {ii}"
                    lines.append(f"        {cond:7} {tgt}")
                elif (si, ii) not in far:
                    lines.append(f"        {cond:7} {tgt}")
                elif cond == "JMP":
                    lines.append(f"        BRA     #{tgt}")
                else:
                    skip = f"cpu_s{si}_{ii}"
                    lines.append(f"        {INV[cond]:7} {skip}")
                    lines.append(f"        BRA     #{tgt}")
                    lines.append(f"{skip}:")
        # CPU40: no PC-destination instruction or data right after a jump
        fixed = []
        for k, ln in enumerate(lines):
            fixed.append(ln)
            if JUMP.match(ln):
                nxt = next((x for x in lines[k + 1:] if not x.endswith(":")), "")
                if PC_DEST.search(nxt.split(";")[0]) or nxt == "":
                    fixed.append("        NOP                     ; CPU40")
        out.append(fixed)
    return out, addr


# ---------------------------------------------------------------- code helpers
U = [0]


def uniq(p):
    U[0] += 1
    return f"{p}{U[0]}"


def dispatch(s):
    s.ins("MOV.B   @R10+,R15",
          "ADD.W   R15,R15",
          "INC.W   R5",
          "MOV.W   cpu6502_asm_tab(R15),PC")


def nxt(s, n):
    """Charge n base cycles, end the run if the budget is spent, else run the next instruction."""
    s.ins(f"ADD.W   #{n},R4")
    s.j("JGE", "EXIT")
    dispatch(s)


def check_next(s):
    s.ins("TST.W   R4")
    s.j("JGE", "EXIT")
    dispatch(s)


def fetch_abs(s):
    s.ins("MOV.B   @R10+,R15", "MOV.B   @R10+,R14", "SWPB    R14", "BIS.W   R14,R15")


def fetch_ind(s, mode, rd):
    """Effective address in R15 for abx/aby/izx/izy (rd: reads charge the page-cross cycle)."""
    if mode in ("abx", "aby"):
        r = "R7" if mode == "abx" else "R8"
        if rd:
            s.ins("MOV.B   @R10+,R15", f"ADD.W   {r},R15", "CMP.W   #0x100,R15", "ADDC.W  #0,R4",
                  "MOV.B   @R10+,R14", "SWPB    R14", "ADD.W   R14,R15")
        else:
            fetch_abs(s)
            s.ins(f"ADD.W   {r},R15")
    elif mode == "izx":
        s.ins("MOV.B   @R10+,R15", "ADD.B   R7,R15", "MOV.B   nes_ram(R15),R14", "INC.B   R15",
              "MOV.B   nes_ram(R15),R15", "SWPB    R15", "BIS.W   R14,R15")
    elif mode == "izy":
        s.ins("MOV.B   @R10+,R15", "MOV.B   nes_ram(R15),R14", "INC.B   R15", "MOV.B   nes_ram(R15),R15",
              "SWPB    R15", "ADD.W   R8,R14")
        if rd:
            s.ins("CMP.W   #0x100,R14", "ADDC.W  #0,R4")
        s.ins("ADD.W   R14,R15")
    elif mode == "abs":
        fetch_abs(s)
    else:
        raise ValueError(mode)


class Tail:
    """Out-of-line blocks emitted after the handler's dispatch."""
    def __init__(self):
        self.blocks = []


def read_ea(s, tail, dst):
    """Read the byte at 6502 address R15 into dst (RAM inline, ROM/IO out of line)."""
    l_hi, l_io, l_back = uniq("cpu_rh"), uniq("cpu_ri"), uniq("cpu_rb")
    s.ins("CMP.W   #0x2000,R15")
    s.j("JHS", l_hi)
    s.ins("AND.W   #0x07FF,R15", f"MOV.B   nes_ram(R15),{dst}")
    s.label(l_back)

    def blk(t):
        t.label(l_hi)
        t.ins("TST.W   R15")
        t.j("JGE", l_io)
        t.ins("AND.W   &nes_prg_mask,R15", "ADDX.A  &nes_prg,R15", f"MOV.B   @R15,{dst}")
        t.j("JMP", l_back)
        t.label(l_io)
        t.ins("CALLA   #cpu6502_asm_ioread")
        if dst != "R14":
            t.ins(f"MOV.B   R14,{dst}")
        t.j("JMP", l_back)
    tail.blocks.append(blk)


def write_ea(s, tail, src):
    """Write src to 6502 address R15 (RAM inline, IO out of line, ROM ignored)."""
    l_hi, l_back = uniq("cpu_wh"), uniq("cpu_wb")
    s.ins("CMP.W   #0x2000,R15")
    s.j("JHS", l_hi)
    s.ins("AND.W   #0x07FF,R15", f"MOV.B   {src},nes_ram(R15)")
    s.label(l_back)

    def blk(t):
        t.label(l_hi)
        t.ins("TST.W   R15")
        t.j("JN", l_back)
        if src != "R14":
            t.ins(f"MOV.B   {src},R14")
        t.ins("CALLA   #cpu6502_asm_iowrite")
        t.j("JMP", l_back)
    tail.blocks.append(blk)


def flags_c(s):
    """C flag of the last MSP430 operation into R11 bit 0 (V kept)."""
    s.ins("BIC.W   #1,R11", "ADDC.W  #0,R11")


# 6502 opcode tables --------------------------------------------------------
ALU = {"ORA": 0x01, "AND": 0x21, "EOR": 0x41, "ADC": 0x61, "CMP": 0xC1, "SBC": 0xE1}
MODE_OFF = {"izx": 0x00, "zp": 0x04, "imm": 0x08, "abs": 0x0C, "izy": 0x10, "zpx": 0x14, "aby": 0x18, "abx": 0x1C}

OPS = {}   # opcode -> (kind, name, mode)
for n, b in ALU.items():
    for m, o in MODE_OFF.items():
        OPS[b + o] = ("alu", n, m)
OPS[0xEB] = ("alu", "SBC", "imm")
for op, (n, m) in {0xA9: ("LDA", "imm"), 0xA5: ("LDA", "zp"), 0xB5: ("LDA", "zpx"), 0xAD: ("LDA", "abs"),
                   0xBD: ("LDA", "abx"), 0xB9: ("LDA", "aby"), 0xA1: ("LDA", "izx"), 0xB1: ("LDA", "izy"),
                   0xA2: ("LDX", "imm"), 0xA6: ("LDX", "zp"), 0xB6: ("LDX", "zpy"), 0xAE: ("LDX", "abs"),
                   0xBE: ("LDX", "aby"), 0xA0: ("LDY", "imm"), 0xA4: ("LDY", "zp"), 0xB4: ("LDY", "zpx"),
                   0xAC: ("LDY", "abs"), 0xBC: ("LDY", "abx"),
                   0xE0: ("CPX", "imm"), 0xE4: ("CPX", "zp"), 0xEC: ("CPX", "abs"),
                   0xC0: ("CPY", "imm"), 0xC4: ("CPY", "zp"), 0xCC: ("CPY", "abs"),
                   0x24: ("BIT", "zp"), 0x2C: ("BIT", "abs")}.items():
    OPS[op] = ("alu", n, m)
for op, (n, m) in {0x85: ("STA", "zp"), 0x95: ("STA", "zpx"), 0x8D: ("STA", "abs"), 0x9D: ("STA", "abx"),
                   0x99: ("STA", "aby"), 0x81: ("STA", "izx"), 0x91: ("STA", "izy"),
                   0x86: ("STX", "zp"), 0x96: ("STX", "zpy"), 0x8E: ("STX", "abs"),
                   0x84: ("STY", "zp"), 0x94: ("STY", "zpx"), 0x8C: ("STY", "abs")}.items():
    OPS[op] = ("st", n, m)
for n, b in {"ASL": 0x00, "ROL": 0x20, "LSR": 0x40, "ROR": 0x60}.items():
    OPS[b + 0x0A] = ("rmw", n, "acc")
    OPS[b + 0x06] = ("rmw", n, "zp")
    OPS[b + 0x16] = ("rmw", n, "zpx")
    OPS[b + 0x0E] = ("rmw", n, "abs")
    OPS[b + 0x1E] = ("rmw", n, "abx")
for n, b in {"DEC": 0xC0, "INC": 0xE0}.items():
    OPS[b + 0x06] = ("rmw", n, "zp")
    OPS[b + 0x16] = ("rmw", n, "zpx")
    OPS[b + 0x0E] = ("rmw", n, "abs")
    OPS[b + 0x1E] = ("rmw", n, "abx")
for op, n in {0xAA: "TAX", 0xA8: "TAY", 0x8A: "TXA", 0x98: "TYA", 0xBA: "TSX", 0x9A: "TXS", 0x48: "PHA",
              0x68: "PLA", 0xE8: "INX", 0xC8: "INY", 0xCA: "DEX", 0x88: "DEY", 0x18: "CLC", 0x38: "SEC",
              0x58: "CLI", 0x78: "SEI", 0xB8: "CLV", 0xD8: "CLD", 0xF8: "SED", 0xEA: "NOP"}.items():
    OPS[op] = ("imp", n, None)
for op, n in {0x10: "BPL", 0x30: "BMI", 0x50: "BVC", 0x70: "BVS", 0x90: "BCC", 0xB0: "BCS", 0xD0: "BNE",
              0xF0: "BEQ"}.items():
    OPS[op] = ("br", n, None)
OPS[0x4C] = ("jmp", "JMP", None)
OPS[0x20] = ("jsr", "JSR", None)
OPS[0x60] = ("rts", "RTS", None)
# Not in assembly (C bridge): BRK 00, PHP 08, PLP 28, RTI 40, JMP (ind) 6C, unofficial opcodes

REG = {"A": "R6", "X": "R7", "Y": "R8"}


def alu_apply(s, n, src):
    """Apply ALU op n with source operand src (register, @R10+ or nes_ram(R15))."""
    if n in ("LDA", "LDX", "LDY"):
        r = REG[n[2]]
        s.ins(f"MOV.B   {src},{r}", f"MOV.W   {r},R9")
    elif n == "ORA":
        s.ins(f"BIS.B   {src},R6", "MOV.W   R6,R9")
    elif n == "AND":
        s.ins(f"AND.B   {src},R6", "MOV.W   R6,R9")
    elif n == "EOR":
        s.ins(f"XOR.B   {src},R6", "MOV.W   R6,R9")
    elif n == "ADC":
        s.ins("BIT.W   #1,R11", f"ADDC.B  {src},R6", "MOV.W   SR,R11", "MOV.W   R6,R9")
    elif n == "SBC":
        s.ins("BIT.W   #1,R11", f"SUBC.B  {src},R6", "MOV.W   SR,R11", "MOV.W   R6,R9")
    elif n in ("CMP", "CPX", "CPY"):
        r = {"CMP": "R6", "CPX": "R7", "CPY": "R8"}[n]
        s.ins(f"MOV.B   {r},R9", f"SUB.B   {src},R9")
        flags_c(s)
    elif n == "BIT":
        if src != "R14":
            s.ins(f"MOV.B   {src},R14")
        l1, l2 = uniq("cpu_bt"), uniq("cpu_bt")
        s.ins("MOV.B   R14,R9", "AND.B   R6,R9", "BIC.W   #0x100,R11", "BIT.B   #0x80,R14")
        s.j("JZ", l1)
        s.ins("BIS.W   #0x8000,R9")
        s.label(l1)
        s.ins("BIT.B   #0x40,R14")
        s.j("JZ", l2)
        s.ins("BIS.W   #0x100,R11")
        s.label(l2)
    else:
        raise ValueError(n)


def rmw_apply(s, n, r):
    """ASL/LSR/ROL/ROR/INC/DEC on register r, then N/Z."""
    if n == "ASL":
        s.ins(f"RLA.B   {r}")
        flags_c(s)
    elif n == "LSR":
        s.ins("CLRC", f"RRC.B   {r}")
        flags_c(s)
    elif n == "ROL":
        s.ins("BIT.W   #1,R11", f"RLC.B   {r}")
        flags_c(s)
    elif n == "ROR":
        s.ins("BIT.W   #1,R11", f"RRC.B   {r}")
        flags_c(s)
    elif n == "INC":
        s.ins(f"INC.B   {r}")
    elif n == "DEC":
        s.ins(f"DEC.B   {r}")
    s.ins(f"MOV.W   {r},R9")


def gen_handler(s, op):
    """Emit handler body for opcode op into section s; returns list of tail block emitters."""
    kind, n, mode = OPS[op]
    tail = Tail()
    cyc = CYC[op]
    if kind == "alu":
        if mode == "imm":
            if n == "BIT":
                raise ValueError
            alu_apply(s, n, "@R10+")
        elif mode in ("zp", "zpx", "zpy"):
            s.ins("MOV.B   @R10+,R15")
            if mode == "zpx":
                s.ins("ADD.B   R7,R15")
            if mode == "zpy":
                s.ins("ADD.B   R8,R15")
            alu_apply(s, n, "nes_ram(R15)")
        else:
            fetch_ind(s, mode, rd=True)
            dst = {"LDA": "R6", "LDX": "R7", "LDY": "R8"}.get(n, "R14")
            read_ea(s, tail, dst)
            if dst == "R14":
                alu_apply(s, n, "R14")
            else:
                s.ins(f"MOV.W   {dst},R9")
        nxt(s, cyc)
    elif kind == "st":
        r = REG[n[2]]
        if mode in ("zp", "zpx", "zpy"):
            s.ins("MOV.B   @R10+,R15")
            if mode == "zpx":
                s.ins("ADD.B   R7,R15")
            if mode == "zpy":
                s.ins("ADD.B   R8,R15")
            s.ins(f"MOV.B   {r},nes_ram(R15)")
        else:
            fetch_ind(s, mode, rd=False)
            write_ea(s, tail, r)
        nxt(s, cyc)
    elif kind == "rmw":
        if mode == "acc":
            rmw_apply(s, n, "R6")
        elif mode in ("zp", "zpx"):
            s.ins("MOV.B   @R10+,R15")
            if mode == "zpx":
                s.ins("ADD.B   R7,R15")
            s.ins("MOV.B   nes_ram(R15),R14")
            rmw_apply(s, n, "R14")
            s.ins("MOV.B   R14,nes_ram(R15)")
        else:
            # RAM inline; anything else (IO, ROM) re-runs the whole instruction in C
            fetch_ind(s, "abs", rd=False)
            if mode == "abx":
                s.ins("ADD.W   R7,R15")
            l_slow = uniq("cpu_ms")
            s.ins("CMP.W   #0x2000,R15")
            s.j("JHS", l_slow)
            s.ins("AND.W   #0x07FF,R15", "MOV.B   nes_ram(R15),R14")
            rmw_apply(s, n, "R14")
            s.ins("MOV.B   R14,nes_ram(R15)")

            def blk(t, l_slow=l_slow, op=op):
                t.label(l_slow)
                t.ins("SUBA    #2,R10", f"MOV.W   #0x{op * 2:03X},R15")
                t.j("JMP", "cpu6502_asm_bridge")
            tail.blocks.append(blk)
        nxt(s, cyc)
    elif kind == "imp":
        body = {
            "TAX": ["MOV.W   R6,R7", "MOV.W   R7,R9"], "TAY": ["MOV.W   R6,R8", "MOV.W   R8,R9"],
            "TXA": ["MOV.W   R7,R6", "MOV.W   R6,R9"], "TYA": ["MOV.W   R8,R6", "MOV.W   R6,R9"],
            "TSX": ["MOV.W   R12,R7", "MOV.W   R7,R9"], "TXS": ["MOV.W   R7,R12"],
            "PHA": ["MOV.B   R6,nes_ram+0x100(R12)", "DEC.B   R12"],
            "PLA": ["INC.B   R12", "MOV.B   nes_ram+0x100(R12),R6", "MOV.W   R6,R9"],
            "INX": ["INC.B   R7", "MOV.W   R7,R9"], "INY": ["INC.B   R8", "MOV.W   R8,R9"],
            "DEX": ["DEC.B   R7", "MOV.W   R7,R9"], "DEY": ["DEC.B   R8", "MOV.W   R8,R9"],
            "CLC": ["BIC.W   #1,R11"], "SEC": ["BIS.W   #1,R11"], "CLV": ["BIC.W   #0x100,R11"],
            "CLI": ["BIC.B   #4,&s_id"], "SEI": ["BIS.B   #4,&s_id"],
            "CLD": ["BIC.B   #8,&s_id"], "SED": ["BIS.B   #8,&s_id"], "NOP": [],
        }[n]
        s.ins(*body)
        nxt(s, cyc)
    elif kind == "br":
        test, jnt = {"BPL": ("BIT.W   #0x8080,R9", "JNZ"), "BMI": ("BIT.W   #0x8080,R9", "JZ"),
                     "BVC": ("BIT.W   #0x100,R11", "JNZ"), "BVS": ("BIT.W   #0x100,R11", "JZ"),
                     "BCC": ("BIT.W   #1,R11", "JNZ"), "BCS": ("BIT.W   #1,R11", "JZ"),
                     "BNE": ("TST.B   R9", "JZ"), "BEQ": ("TST.B   R9", "JNZ")}[n]
        l_nt = uniq("cpu_nt")
        s.ins("MOV.B   @R10+,R15", test)
        s.j(jnt, l_nt)
        s.ins("SXT     R15",              # 20-bit sign extension (MSP430X: bits 19:8 = bit 7)
              "MOV.W   R10,R14",
              "ADDA    R15,R10",
              "XOR.W   R10,R14",
              "CMP.W   #0x100,R14",       # C = page crossed
              f"ADDC.W  #{cyc + 1},R4",   # base + taken (+ page cross)
              "CMP.B   #0xF2,R15")        # short backward branch: maybe an idle poll loop
        s.j("JHS", "cpu6502_asm_poll")
        check_next(s)
        s.label(l_nt)
        nxt(s, cyc)
    elif kind == "jmp":
        l_self = uniq("cpu_js")
        fetch_abs(s)
        s.ins(f"ADD.W   #{cyc},R4", "MOV.W   R10,R14", "SUB.W   R13,R14", "SUB.W   #3,R14", "CMP.W   R14,R15")
        s.j("JEQ", l_self)
        s.j("JMP", "cpu6502_asm_setpc")

        def blk(t, l_self=l_self):
            t.label(l_self)
            idle(t)
            t.j("JMP", "cpu6502_asm_setpc")
        tail.blocks.append(blk)
    elif kind == "jsr":
        fetch_abs(s)
        s.ins("MOV.W   R10,R14", "SUB.W   R13,R14", "DEC.W   R14",
              "SWPB    R14", "MOV.B   R14,nes_ram+0x100(R12)", "DEC.B   R12",
              "SWPB    R14", "MOV.B   R14,nes_ram+0x100(R12)", "DEC.B   R12",
              f"ADD.W   #{cyc},R4")
        s.j("JMP", "cpu6502_asm_setpc")
    elif kind == "rts":
        s.ins("INC.B   R12", "MOV.B   nes_ram+0x100(R12),R15",
              "INC.B   R12", "MOV.B   nes_ram+0x100(R12),R14", "SWPB    R14", "BIS.W   R14,R15",
              "INC.W   R15", f"ADD.W   #{cyc},R4")
        s.j("JMP", "cpu6502_asm_setpc")
    else:
        raise ValueError(kind)
    return tail.blocks


def idle(s):
    """idle_skip(): remember the cycles left, end the run."""
    s.ins("MOV.B   #1,&s_idle", "MOV.W   R4,R14", "INV.W   R14", "INC.W   R14", "MOV.W   R14,&s_idle_left",
          "CLR.W   R4")


def sync_out(s):
    s.ins("MOV.B   R6,&s_a", "MOV.B   R7,&s_x", "MOV.B   R8,&s_y", "MOV.W   R9,&s_nz", "MOV.B   R12,&s_sp",
          "MOV.W   R13,&s_pcbase",
          "MOV.W   R11,R14", "AND.W   #1,R14", "MOV.B   R14,&s_c",
          "MOV.W   R11,R14", "SWPB    R14", "AND.W   #1,R14", "MOV.B   R14,&s_v",
          "INV.W   R4", "INC.W   R4")                        # R4 = cycles left, as the C code sees it


def sync_in(s, lbl):
    s.ins("INV.W   R4", "INC.W   R4",
          "MOV.B   &s_a,R6", "MOV.B   &s_x,R7", "MOV.B   &s_y,R8", "MOV.W   &s_nz,R9", "MOV.B   &s_sp,R12",
          "MOV.W   &s_pcbase,R13", "MOV.B   &s_c,R11", "TST.B   &s_v")
    s.j("JZ", lbl)
    s.ins("BIS.W   #0x100,R11")
    s.label(lbl)


def core(hot, cold):
    """Entry, exit, bridge, set_pc, poll and I/O helpers."""
    h = hot
    h.label("cpu6502_asm_run")          # R12 = pc pointer, R4 = budget, R5 = 0; returns R12 = pc
    h.ins("PUSHM.A #5,R10", "MOVA    R12,R10")
    sync_in(h, "cpu_in1")
    check_next(h)
    h.label("cpu_xa")
    h.label("cpu6502_asm_exit")
    sync_out(h)
    h.ins("MOVA    R10,R12", "POPM.A  #5,R10", "RETA")

    # set PC from 6502 address R15 (PRG ROM, or RAM for anything below $8000), then next
    h.label("cpu6502_asm_setpc")
    h.ins("TST.W   R15")
    h.j("JGE", "cpu_sp_ram")
    h.ins("MOV.W   R15,R14", "AND.W   &nes_prg_mask,R14", "ADDX.A  &nes_prg,R14", "MOVA    R14,R10",
          "MOV.W   R14,R13", "SUB.W   R15,R13")
    check_next(h)
    h.label("cpu_sp_ram")
    h.ins("MOV.W   R15,R14", "AND.W   #0x07FF,R14", "ADD.W   #nes_ram,R14", "MOVA    R14,R10",
          "MOV.W   R14,R13", "SUB.W   R15,R13")
    check_next(h)

    # taken short backward branch: R10 = target, R15 = offset (sign-extended); idle poll check
    h.label("cpu6502_asm_poll")
    h.ins("MOV.W   R10,R14", "SUB.W   R13,R14",          # t = 6502 target
          "CMP.W   &s_poll_t,R14")
    h.j("JNE", "cpu_pl_miss")
    h.ins("SUB.W   R15,R14", "CMP.W   &s_poll_e,R14")     # e = t - offset = address after the branch
    h.j("JNE", "cpu_pl_miss2")
    h.label("cpu_pl_test")
    h.ins("TST.B   &s_poll_ok")
    h.j("JZ", "cpu_pl_done")
    idle(h)
    h.label("cpu_pl_done")
    check_next(h)

    c = cold
    c.label("cpu_pl_miss")
    c.ins("SUB.W   R15,R14")
    c.label("cpu_pl_miss2")
    # cpu6502_poll_miss(t = R12, e = R13, n = R14): updates the cache and s_poll_ok
    c.ins("PUSHM.A #4,R13",
          "MOV.W   R10,R12", "SUB.W   R13,R12", "MOV.W   R14,R13",
          "MOVA    R10,R14",
          "CALLA   #cpu6502_poll_miss",
          "POPM.A  #4,R13")
    c.j("JMP", "cpu_pl_test")

    # C bridge: R15 = opcode * 2, R10 = pc after the opcode
    c.label("cpu6502_asm_bridge")
    sync_out(c)
    c.ins("RRA.W   R15", "MOV.B   k_cyc(R15),R14", "SUB.W   R14,R4",
          "RLA.W   R15", "RLA.W   R15", "MOVX.A  k_ops(R15),R15",
          "MOVA    R10,R12", "CALLA   R15", "MOVA    R12,R10")
    sync_in(c, "cpu_in2")
    check_next(c)
    c.label("cpu_xb")
    c.ins("BRA     #cpu6502_asm_exit")

    # read IO register R15 -> R14 (keeps R4-R13, R15)
    c.label("cpu6502_asm_ioread")
    c.ins("PUSHM.A #3,R13", "PUSHX.A R15", "MOV.W   R15,R12", "CALLA   #nes_bus_read", "MOV.B   R12,R14",
          "POPX.A  R15", "POPM.A  #3,R13", "RETA")
    # write R14 to IO register R15, charge OAM DMA stall
    c.label("cpu6502_asm_iowrite")
    c.ins("PUSHM.A #3,R13", "MOV.W   R15,R12", "MOV.B   R14,R13", "CALLA   #cpu6502_io_write_stall",
          "ADD.W   R12,R4", "POPM.A  #3,R13", "RETA")


def main():
    hot_bytes = 2900
    if "--hot-bytes" in sys.argv:
        hot_bytes = int(sys.argv[sys.argv.index("--hot-bytes") + 1])
    hot, cold = Sec("hot"), Sec("cold")
    core(hot, cold)

    # handlers by frequency: LEA RAM until the budget is used, then FRAM (+ 4-byte trampoline)
    order = sorted(OPS, key=lambda o: -FREQ.get(o, 0.0))
    target = {}
    used = sum(ins_size(it[1]) for it in hot.items if it[0] == "I")
    n_cold = sum(1 for o in OPS if FREQ.get(o, 0.0) == 0.0)
    hot_list, cold_list = [], []
    for op in order:
        probe = Sec("probe")
        blocks = gen_handler(probe, op)
        for b in blocks:
            b(probe)
        size = sum(ins_size(it[1]) + (2 if it[0] == "J" else 0) for it in probe.items if it[0] in "IJ")
        if used + size + 4 * (len(OPS) - len(hot_list) - 1) <= hot_bytes and FREQ.get(op, 0.0) > 0.0:
            hot_list.append(op)
            used += size
        else:
            cold_list.append(op)
    since = 0
    for sec, lst in ((hot, hot_list), (cold, cold_list)):
        for op in lst:
            if since > 600:
                sec.label(uniq("cpu_x"))
                sec.ins("BRA     #cpu6502_asm_exit")
                since = 0
            lbl = f"cpu_op{op:02X}" if sec is hot else f"cpu_cop{op:02X}"
            target[op] = lbl if sec is hot else f"cpu_t{op:02X}"
            sec.label(lbl)
            k, nm, md = OPS[op]
            start = len(sec.items)
            blocks = gen_handler(sec, op)
            for b in blocks:
                b(sec)
            since += sum(ins_size(it[1]) + 2 for it in sec.items[start:] if it[0] in "IJ")
        since = 0
        sec.label(uniq("cpu_x"))
        sec.ins("BRA     #cpu6502_asm_exit")
    # trampolines for FRAM handlers (table entries must be 16-bit addresses)
    for op in cold_list:
        hot.label(f"cpu_t{op:02X}")
        hot.ins(f"BRA     #cpu_cop{op:02X}")
    # bridge entries: one per bridged opcode, R15 = opcode * 2 is already set by the dispatch
    hot.label("cpu_bridge_t")
    hot.ins("BRA     #cpu6502_asm_bridge")
    tab = Sec("tab")
    tab.label("cpu6502_asm_tab")
    for op in range(256):
        tab.data(f".word   {target.get(op, 'cpu_bridge_t')}")

    lines, addr = layout([hot, cold])
    lh, lc = lines

    hdr = [
        "; Generated by tools/gen_cpu_asm.py - do not edit by hand.",
        "; MSP430X assembly 6502 core (CPU_ASM 1 in nes/cpu6502.c). Register map: see the generator.",
        f"; LEA RAM handlers ({len(hot_list)}): " + " ".join(f"{o:02X}" for o in hot_list),
        f"; FRAM handlers ({len(cold_list)}): " + " ".join(f"{o:02X}" for o in cold_list),
        "",
        "        .global cpu6502_asm_run, cpu6502_asm_tab",
        "        .global s_a, s_x, s_y, s_sp, s_c, s_v, s_id, s_nz, s_pcbase",
        "        .global s_idle, s_idle_left, s_poll_t, s_poll_e, s_poll_ok",
        "        .global nes_ram, nes_prg, nes_prg_mask, k_ops, k_cyc",
        "        .global nes_bus_read, cpu6502_io_write_stall, cpu6502_poll_miss",
        "",
        "        .cdecls C,NOLIST,\"nes/cpu_config.h\"",
        "        .if CPU_ASM",
        "        .sect   \".TI.ramfunc\"",
        "        .align  2",
    ]
    tl = ["cpu6502_asm_tab:"] + ["        " + it[1] for it in tab.items if it[0] == "D"]
    body = hdr + tl + lh + ["", "        .sect   \".text:cpu6502_asm_cold\"", "        .align  2"] + lc + ["        .endif", ""]
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(body))
    est = sum(ins_size(l) for l in lh if not l.endswith(":")) + 512
    print(f"wrote {OUT}: {len(hot_list)} LEA handlers, {len(cold_list)} FRAM, est. LEA bytes {est}")


if __name__ == "__main__":
    main()
