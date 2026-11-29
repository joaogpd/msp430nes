import sys

rom = open(sys.argv[1], "rb").read()
assert rom[:4] == b"NES\x1a", "Not an iNES ROM"
prg_size = rom[4] * 16384
chr_size = rom[5] * 8192
vert_mirror = 1 if (rom[6] & 1) else 0
mapper = (rom[6] >> 4) | (rom[7] & 0xF0)
assert mapper == 0, f"Mapper {mapper} not supported (need Mapper 0 / NROM)"

prg = rom[16 : 16 + prg_size]
chr_data = rom[16 + prg_size : 16 + prg_size + chr_size]

with open(sys.argv[2], "w") as f:
    f.write("#ifndef NES_ROM_DATA_H_\n#define NES_ROM_DATA_H_\n#include <stdint.h>\n#include <stdbool.h>\n")
    f.write(f"#define ROM_PRG_SIZE {prg_size}u\n#define ROM_VERT_MIRROR {vert_mirror}\n")
    f.write("static const uint8_t k_rom_prg[] = {\n")
    for i in range(0, len(prg), 16):
        f.write("  " + ",".join(f"0x{b:02X}" for b in prg[i:i+16]) + ",\n")
    f.write("};\nstatic const uint8_t k_rom_chr[] = {\n")
    for i in range(0, len(chr_data), 16):
        f.write("  " + ",".join(f"0x{b:02X}" for b in chr_data[i:i+16]) + ",\n")
    f.write("};\n#endif\n")
print(f"Wrote {sys.argv[2]}: PRG={prg_size}B CHR={chr_size}B mirror={'V' if vert_mirror else 'H'}")