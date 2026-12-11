#!/usr/bin/env python3
"""Diagnostic: dumps the Setup screen's focus manager (setup+32) at the entry of the screen's
request/dispatch functions. Usage (repo root):
    python tools/probe_focus.py local/gen/ppu/ppu_gen_051.cpp
Idempotent (skips a file that already has FM_DUMP). Regenerating the code removes the probes.

Focus manager layout (M = setup+32), read from f_0047c0a8 / f_0047d300 / f_0047d3e8:
  M+4   u32 stack[32], M+132 count    (top = stack[count-1])
  M+136 u32 stack2[32], M+264 count
  M+268 {u32 state; u32 widget}[32], M+524 count   (state 1/2/3)
"""
import re, sys

HELPER = r'''
// FM_DUMP: focus-manager snapshot for the Setup screen (tools/probe_focus.py)
static void fm_dump(const char* tag, u32 setup) {
  u32 M = setup + 32u;
  u32 n = r32(M + 132u), n2 = r32(M + 264u), ns = r32(M + 524u);
  ppu::probe(tag, u64(setup), u64(n) | (u64(n2) << 16) | (u64(ns) << 32), u64(r32(setup + 692u)));
  ppu::probe("  FM ids +700,+712,+728", u64(r32(setup + 700u)), u64(r32(setup + 712u)), u64(r32(setup + 728u)));
  ppu::probe("  FM q +912(deferred),+7156,+916+6240", u64(r32(setup + 912u)), u64(r32(setup + 7156u)), u64(r32(setup + 916u + 6240u)));
  for (u32 i = 0; i < n && i < 32u; ++i) ppu::probe("  FM stack[i]", u64(i), u64(r32(M + 4u + 4u * i)), 0);
  for (u32 i = 0; i < ns && i < 32u; ++i)
    ppu::probe("  FM state[i] widget,state", u64(i), u64(r32(M + 268u + 8u * i + 4u)), u64(r32(M + 268u + 8u * i)));
}
'''

def entry(src, name, code):
    m = re.search(r"^void %s\(Ctx& __restrict ctx\)\{\n(  ppu::probe\(\"ENTER [^\n]*\n)?" % name, src, re.M)
    if not m: sys.exit(f"function {name} not found")
    return src[:m.end()] + code + "\n" + src[m.end():]

for path in sys.argv[1:]:
    s = open(path, encoding="utf-8", errors="surrogateescape", newline="").read()
    if "FM_DUMP" in s: print("already instrumented:", path); continue
    nl = "\r\n" if "\r\n" in s else "\n"; s = s.replace("\r\n", "\n")
    decl = "namespace ppu { void probe(const char*, u64, u64, u64); }\n"
    if decl not in s: sys.exit("probe declaration not found")
    s = s.replace("#define V(n) ctx.v[n]\n", "#define V(n) ctx.v[n]\n" + HELPER, 1)
    s = entry(s, "f_0049ccf0", '  fm_dump("FM@ccf0 setup,n|n2|ns,+692", u32(R(3)));')
    s = entry(s, "f_0049d0f8", '  fm_dump("FM@d0f8 setup,n|n2|ns,+692", u32(R(3)));')
    s = entry(s, "f_0049ca40", '  ppu::probe("ENTER f_0049ca40 setup,req[0],req[4]", u64(R(3)), u64(r32(u32(R(4)))), u64(r32(u32(R(4))+4u)));\n'
                               '  fm_dump("FM@ca40 setup,n|n2|ns,+692", u32(R(3)));')
    s = entry(s, "f_0049d288", '  ppu::probe("ENTER f_0049d288 setup,msg,param", u64(R(3)), u64(R(4)), u64(R(5)));\n'
                               '  fm_dump("FM@d288 setup,n|n2|ns,+692", u32(R(3)));')
    s = entry(s, "f_0049d288", '  if (u32(R(4)) == 0x2d50u) ppu::probe("ARM_GTRACE", 3000000, u64(R(4)), u64(R(5)));')
    s = entry(s, "f_0049c670", '  ppu::probe("ENTER f_0049c670 setup,r4,r5", u64(R(3)), u64(R(4)), u64(R(5)));\n'
                               '  ppu::probe("  c670 r6,r7", u64(R(6)), u64(R(7)), 0);')
    open(path, "w", encoding="utf-8", errors="surrogateescape", newline="").write(s.replace("\n", nl))
    print("instrumented:", path)
