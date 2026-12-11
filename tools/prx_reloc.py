# Relocates a decrypted firmware PRX (RPCS3 'Decrypt PS3 Binaries' output, <name>.prx) to a fixed
# base as an LLE image for local\game\BLUS31194\lle (the layout acvd-prep writes; checked byte for
# byte against acvd-prep's libpamf.elf). Usage: python tools/prx_reloc.py <in.prx> <base> <out.elf>
#   libspurs_jq: base 0x0c800000 (the slot after libat3dec).
import struct, sys, hashlib

# Relocates a decrypted PRX (RPCS3 .prx) to a fixed base, in the layout the runtime's
# load_lle_module expects (ELF type 0xffa4, LOAD segments at their final addresses, file offset
# 0x1000 + (va - base), a 0x6f000001 phdr whose vaddr is the module info address).
def relocate(prx, base):
    d = prx
    phoff = struct.unpack('>Q', d[32:40])[0]
    phnum = struct.unpack('>H', d[56:58])[0]
    phs = [struct.unpack('>IIQQQQQQ', d[phoff + i * 56:phoff + i * 56 + 56]) for i in range(phnum)]
    loads = [p for p in phs if p[0] == 1]
    relocs = [p for p in phs if p[0] == 0x700000a4]
    seg_addr = []
    va = base
    for p in loads:
        seg_addr.append(va)
        va += (p[6] + 0xffff) & ~0xffff
    total = va - base
    img = bytearray(total)
    for p, a in zip(loads, seg_addr):
        img[a - base:a - base + p[5]] = d[p[2]:p[2] + p[5]]

    def w16(a, v): img[a - base:a - base + 2] = struct.pack('>H', v & 0xffff)
    def w32(a, v): img[a - base:a - base + 4] = struct.pack('>I', v & 0xffffffff)
    def w64(a, v): img[a - base:a - base + 8] = struct.pack('>Q', v & 0xffffffffffffffff)
    def r32(a): return struct.unpack('>I', img[a - base:a - base + 4])[0]

    for rp in relocs:
        for o in range(rp[2], rp[2] + rp[5], 24):
            off, unk, ia, iv, typ, ptr = struct.unpack('>QHBBIQ', d[o:o + 24])
            raddr = seg_addr[iv] + off
            rdata = ptr if ia == 0xff else seg_addr[ia] + ptr
            if typ == 1: w32(raddr, rdata)
            elif typ == 4: w16(raddr, rdata)
            elif typ == 5: w16(raddr, rdata >> 16)
            elif typ == 6: w16(raddr, (rdata >> 16) + (1 if rdata & 0x8000 else 0))
            elif typ == 10: w32(raddr, (r32(raddr) & ~0x03fffffc) | ((rdata - raddr) & 0x03fffffc))
            elif typ == 11: w32(raddr, (r32(raddr) & ~0xfffc) | ((rdata - raddr) & 0xfffc))
            elif typ == 38: w64(raddr, rdata)
            elif typ == 44: w64(raddr, rdata - raddr)
            elif typ == 57: w16(raddr, (r32(raddr) >> 16 & 3) | (rdata & 0xfffc))
            else: raise SystemExit('unknown reloc type %d at %x' % (typ, raddr))

    modinfo = seg_addr[0] + loads[0][4] - loads[0][2]  # p_paddr: file offset of module info
    out = bytearray(0x1000 + total)
    hdr = bytearray(d[:64])
    struct.pack_into('>QQQ', hdr, 24, 0, 64, 0)  # entry, phoff, shoff
    struct.pack_into(">HHHHHH", hdr, 52, 64, 56, 3, 0, 0, 0)
    out[:64] = hdr
    phdrs = b''
    for p, a in zip(loads, seg_addr):
        phdrs += struct.pack('>IIQQQQQQ', 1, p[1], 0x1000 + a - base, a, a, p[5], p[6], 0x10000)
    phdrs += struct.pack('>IIQQQQQQ', 0x6f000001, 0, 0, modinfo, modinfo, 0, 0, 0)
    out[64:64 + len(phdrs)] = phdrs
    out[0x1000:] = img
    return bytes(out)

if __name__ == '__main__':
    src, base, dst = sys.argv[1], int(sys.argv[2], 0), sys.argv[3]
    o = relocate(open(src, 'rb').read(), base)
    open(dst, 'wb').write(o)
    print(dst, len(o), hashlib.sha256(o).hexdigest())
