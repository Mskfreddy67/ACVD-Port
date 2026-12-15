// ac4-spurecomp: SPU → C++ recompiler.
//
//   ac4-spurecomp <out_dir> <input>...
//
// Inputs are SPU code records (*.spurec, written by the runtime with --spu-collect) or
// directories containing them. Every entry point in a record is rediscovered as a chunk (the
// same algorithm the runtime uses), deduplicated by its code hash, and emitted as a C++ function
// built from the shared instruction semantics (spu/spu_ops.h). The output is game-derived and
// stays in local/ (never distributed).
#include <algorithm>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/bytes.h"
#include "common/file.h"
#include "spu/spu_isa.h"

namespace fs = std::filesystem;
using namespace spu;

namespace {

struct Image {
  std::unique_ptr<u8[]> ls{new u8[kLsSize]()};
  std::vector<u32> entries;
};

bool load_record(const fs::path& p, Image& img) {
  std::vector<u8> d = ac4::read_file(p.string());
  auto rd = [&](size_t o) { return u32(d[o]) | (u32(d[o + 1]) << 8) | (u32(d[o + 2]) << 16) | (u32(d[o + 3]) << 24); };
  if (d.size() < 16 || std::memcmp(d.data(), "SPUREC1", 8) != 0) return false;
  u32 ne = rd(8), nr = rd(12);
  size_t o = 16;
  if (d.size() < o + 4ull * ne + 8ull * nr) return false;
  for (u32 i = 0; i < ne; ++i, o += 4) img.entries.push_back(rd(o));
  std::vector<std::pair<u32, u32>> ranges;
  for (u32 i = 0; i < nr; ++i, o += 8) ranges.push_back({rd(o), rd(o + 4)});
  for (auto [s, e] : ranges) {
    if (e > kLsSize || s >= e || o + (e - s) > d.size()) return false;
    std::memcpy(img.ls.get() + s, d.data() + o, e - s);
    o += e - s;
  }
  return true;
}

struct Compiled {
  u64 hash;
  Chunk chunk;
  std::vector<u32> words;  // instruction words of all ranges (BE values), in order
};

std::string label(u32 pc) { return ac4::strprintf("L_%05x", pc); }

bool in_chunk(const Chunk& c, u32 pc) {
  for (auto [s, e] : c.ranges)
    if (pc >= s && pc < e) return true;
  return false;
}

// Code that transfers control to `target` (goto inside the chunk, exit otherwise).
std::string branch_to(const Chunk& c, u32 pc, u32 target) {
  if (!in_chunk(c, target)) return ac4::strprintf("SPU_EXIT(0x%05xu)", target);
  if (target <= pc) return ac4::strprintf("SPU_BACKEDGE(0x%05xu, %s)", target, label(target).c_str());
  return "goto " + label(target) + ";";
}

// Per-instruction facts from the round-28 chunk analysis (analyze_chunk).
struct InsnInfo {
  std::string wb;     // write-back statement list for exits taken in this instruction ("" = the chunk-wide wb_)
  std::string clean;  // spu_xclean_ declaration ("" = none)
};

std::string emit_insn(const Chunk& c, u32 pc, u32 w, const InsnInfo* info = nullptr) {
  Op op = decode(w);
  std::string fields = ac4::strprintf("SPU_FIELDS(0x%05xu, 0x%08xu) ", pc, w);
  if (info && !info->clean.empty()) fields += info->clean;
  std::string body;
  switch (op) {
    case Op::BR:
    case Op::BRA:
      body = branch_to(c, pc, branch_target(op, w, pc));
      break;
    case Op::BRSL:
    case Op::BRASL:
      body = ac4::strprintf("g[rt] = ::spu::ops::scalar(pc + 4); SPU_EXIT(0x%05xu)", branch_target(op, w, pc));
      break;
    case Op::BRZ:
      body = "if (SPU_PREF(rt) == 0) " + branch_to(c, pc, branch_target(op, w, pc));
      break;
    case Op::BRNZ:
      body = "if (SPU_PREF(rt) != 0) " + branch_to(c, pc, branch_target(op, w, pc));
      break;
    case Op::BRHZ:
      body = "if ((SPU_PREF(rt) & 0xffff) == 0) " + branch_to(c, pc, branch_target(op, w, pc));
      break;
    case Op::BRHNZ:
      body = "if ((SPU_PREF(rt) & 0xffff) != 0) " + branch_to(c, pc, branch_target(op, w, pc));
      break;
    case Op::BI:
    case Op::IRET:
    case Op::BISL:
    case Op::BISLED:
    case Op::BIZ:
    case Op::BINZ:
    case Op::BIHZ:
    case Op::BIHNZ: {
      std::string cond = "true";
      if (op == Op::BISLED) cond = "R::event_pending(t)";
      if (op == Op::BIZ) cond = "SPU_PREF(rt) == 0";
      if (op == Op::BINZ) cond = "SPU_PREF(rt) != 0";
      if (op == Op::BIHZ) cond = "(SPU_PREF(rt) & 0xffff) == 0";
      if (op == Op::BIHNZ) cond = "(SPU_PREF(rt) & 0xffff) != 0";
      std::string target = op == Op::IRET ? "t.srr0" : "SPU_PREF(ra)";
      u32 de = (w >> 18) & 3;
      body = "{ const bool take_ = " + cond + "; const u32 target_ = " + target + " & 0x3fffc; ";
      if (op == Op::BISL || op == Op::BISLED) body += "g[rt] = ::spu::ops::scalar(pc + 4); ";
      // D/E (interrupt disable/enable) apply only when the branch is taken (ISA 1.2, RPCS3); matches spu_interp.cpp
      if (de == 1) body += "if (take_) t.int_enabled = true; ";
      if (de == 2) body += "if (take_) t.int_enabled = false; ";
      std::string taken = de == 1 ? "R::check_interrupt(t, target_)" : "target_";
      bool cond_op = op == Op::BIZ || op == Op::BINZ || op == Op::BIHZ || op == Op::BIHNZ;
      if (cond_op)
        body += "if (take_) SPU_EXIT(" + taken + ") }";  // not taken: fall through inside the chunk
      else
        body += "SPU_EXIT(take_ ? " + taken + " : pc + 4) }";
      break;
    }
    case Op::RDCH:
      body = "t.pc = pc; g[rt] = ::spu::ops::scalar(::spu::ops::rdch(t, ra));";
      break;
    case Op::RCHCNT:
      body = "t.pc = pc; g[rt] = ::spu::ops::scalar(R::channel_count(t, ra));";
      break;
    case Op::WRCH:
      body =
          "t.pc = pc; ::spu::ops::wrch(t, ra, SPU_PREF(rt)); "
          "if (t.int_enabled) { const u32 n_ = R::check_interrupt(t, pc + 4); if (n_ != pc + 4) SPU_EXIT(n_) }";
      break;
    case Op::STOP:
    case Op::STOPD:
      body = "t.pc = pc; SPU_WB(); if (!R::stop_and_signal(t, w & 0x3fff)) return false; if (t.pc != pc + 4) return true;";
      break;
    case Op::UNK:
      body = "SPU_EXIT(pc)";  // never part of a chunk; the interpreter reports it
      break;
    default:
      body = std::string("SPU_OP_") + op_name(op) + ";";
      break;
  }
  if (info && !info->wb.empty() &&
      (body.find("SPU_EXIT") != std::string::npos || body.find("SPU_BACKEDGE") != std::string::npos ||
       body.find("SPU_WB") != std::string::npos))
    fields += info->wb;
  return label(pc) + ": { " + fields + body + " }\n";
}

// Registers an instruction reads (for entry-load liveness). Conservative where a field is not a
// GPR: immediate/shift fields are not included; every actual operand GPR is listed.
void read_regs(Op op, const Fields& f, std::set<u32>& out) {
  auto add = [&](u32 r) { out.insert(r); };
  switch (op) {
    // RRR
    case Op::SELB: case Op::SHUFB: case Op::MPYA: case Op::FMA: case Op::FMS: case Op::FNMS:
      add(f.ra); add(f.rb); add(f.rt); return;  // rrr_c == rt field
    // no-register ops
    case Op::HBRA: case Op::HBRR: case Op::HBR: case Op::BR: case Op::BRA:
    case Op::STOP: case Op::STOPD: case Op::LNOP: case Op::NOP: case Op::SYNC: case Op::DSYNC:
    case Op::IRET: case Op::FSCRWR: case Op::MTSPR:
      return;
    // writes rt from immediate / link only
    case Op::ILA: case Op::ILH: case Op::ILHU: case Op::IL: case Op::FSMBI: case Op::BRSL: case Op::BRASL:
    case Op::FSCRRD: case Op::MFSPR: case Op::RDCH: case Op::RCHCNT:
      return;
    case Op::IOHL: add(f.rt); return;
    // RI10: read ra, write rt
    case Op::MPYI: case Op::MPYUI: case Op::AI: case Op::AHI: case Op::SFI: case Op::SFHI:
    case Op::ANDI: case Op::ANDHI: case Op::ANDBI: case Op::ORI: case Op::ORHI: case Op::ORBI:
    case Op::XORI: case Op::XORHI: case Op::XORBI: case Op::CEQI: case Op::CEQHI: case Op::CEQBI:
    case Op::CGTI: case Op::CGTHI: case Op::CGTBI: case Op::CLGTI: case Op::CLGTHI: case Op::CLGTBI:
    case Op::LQD: case Op::HEQI: case Op::HGTI: case Op::HLGTI:
      add(f.ra); return;
    case Op::STQD: add(f.ra); add(f.rt); return;
    // RI16
    case Op::LQA: case Op::LQR: return;
    case Op::STQA: case Op::STQR: add(f.rt); return;
    case Op::BRNZ: case Op::BRZ: case Op::BRHNZ: case Op::BRHZ: add(f.rt); return;
    // RI8
    case Op::CFLTS: case Op::CFLTU: case Op::CSFLT: case Op::CUFLT: add(f.ra); return;
    // RR / RI7
    case Op::LQX: case Op::CBX: case Op::CHX: case Op::CWX: case Op::CDX: add(f.ra); add(f.rb); return;
    case Op::STQX: add(f.ra); add(f.rb); add(f.rt); return;
    case Op::CBD: case Op::CHD: case Op::CWD: case Op::CDD: add(f.ra); return;
    case Op::AH: case Op::A: case Op::SFH: case Op::SF: case Op::AND: case Op::ANDC: case Op::OR:
    case Op::ORC: case Op::XOR: case Op::NAND: case Op::NOR: case Op::EQV: case Op::AVGB:
    case Op::ABSDB: case Op::SUMB: case Op::MPY: case Op::MPYU: case Op::MPYH: case Op::MPYS:
    case Op::MPYHH: case Op::MPYHHU: case Op::CG: case Op::BG:
    case Op::MPYHHA: case Op::MPYHHAU:
      add(f.ra); add(f.rb);
      if (op == Op::MPYHHA || op == Op::MPYHHAU) add(f.rt);
      return;
    case Op::ADDX: case Op::CGX: case Op::SFX: case Op::BGX: add(f.ra); add(f.rb); add(f.rt); return;
    case Op::CLZ: case Op::CNTB: case Op::FSMB: case Op::FSMH: case Op::FSM: case Op::GBB:
    case Op::GBH: case Op::GB: case Op::ORX: case Op::XSBH: case Op::XSHW: case Op::XSWD:
    case Op::HEQ: case Op::HGT: case Op::HLGT: case Op::FREST: case Op::FRSQEST: case Op::FRDS:
    case Op::FESD: case Op::DFTSV:
      add(f.ra); return;
    case Op::SHLH: case Op::SHL: case Op::ROTH: case Op::ROT: case Op::ROTM: case Op::ROTMA:
    case Op::ROTHM: case Op::ROTMAH:
      add(f.ra); add(f.rb); return;
    case Op::SHLHI: case Op::SHLI: case Op::ROTHI: case Op::ROTI: case Op::ROTHMI: case Op::ROTMI:
    case Op::ROTMAI: case Op::ROTMAHI:
      add(f.ra); return;
    case Op::SHLQBY: case Op::SHLQBYBI: case Op::ROTQBY: case Op::ROTQBYBI: case Op::ROTQMBY:
    case Op::ROTQMBYBI: case Op::SHLQBI: case Op::ROTQBI: case Op::ROTQMBI:
      add(f.ra); add(f.rb); return;
    case Op::SHLQBYI: case Op::ROTQBYI: case Op::ROTQMBYI: case Op::SHLQBII: case Op::ROTQBII:
    case Op::ROTQMBII:
      add(f.ra); return;
    case Op::CEQB: case Op::CEQH: case Op::CEQ: case Op::CGTB: case Op::CGTH: case Op::CGT:
    case Op::CLGTB: case Op::CLGTH: case Op::CLGT: case Op::FA: case Op::FS: case Op::FM:
    case Op::DFA: case Op::DFS: case Op::DFM: case Op::FCEQ: case Op::FCGT: case Op::FCMEQ:
    case Op::FCMGT: case Op::DFCEQ: case Op::DFCGT: case Op::DFCMEQ: case Op::DFCMGT:
      add(f.ra); add(f.rb); return;
    case Op::DFMA: case Op::DFNMS: case Op::DFMS: case Op::DFNMA: add(f.ra); add(f.rb); add(f.rt); return;
    case Op::FI: add(f.rb); return;
    case Op::BI: add(f.ra); return;
    case Op::BISL: case Op::BISLED: add(f.ra); return;
    case Op::BIZ: case Op::BINZ: case Op::BIHZ: case Op::BIHNZ: add(f.ra); add(f.rt); return;
    case Op::WRCH: add(f.rt); return;
    default:
      // Unknown/rare op: keep the old conservative behaviour (all register fields).
      for (u32 r : {f.rt, f.ra, f.rb, f.rrr_t}) add(r);
      return;
  }
}

// Registers an instruction may write (conservative: every op not listed writes rt; RRR ops write
// rrr_t). A wrong "writes nothing" would lose a result, so only ops that certainly write no GPR
// are listed.
void written_regs(u32 w, std::set<u32>& out) {
  switch (decode(w)) {
    case Op::SELB: case Op::SHUFB: case Op::MPYA: case Op::FMA: case Op::FMS: case Op::FNMS:
      out.insert((w >> 21) & 0x7f);
      return;
    case Op::STQD: case Op::STQX: case Op::STQA: case Op::STQR: case Op::NOP: case Op::LNOP: case Op::HBR:
    case Op::HBRA: case Op::HBRR: case Op::SYNC: case Op::DSYNC: case Op::WRCH: case Op::STOP: case Op::STOPD:
    case Op::HEQ: case Op::HGT: case Op::HLGT: case Op::HEQI: case Op::HGTI: case Op::HLGTI: case Op::FSCRWR:
    case Op::MTSPR: case Op::BR: case Op::BRA: case Op::BRZ: case Op::BRNZ: case Op::BRHZ: case Op::BRHNZ:
    case Op::BI: case Op::IRET: case Op::BIZ: case Op::BINZ: case Op::BIHZ: case Op::BIHNZ:
      return;
    default:
      out.insert(w & 0x7f);
  }
}

// Round 25: with register caching (default; SPU_REGCACHE=0 at generation turns it off) a chunk works on
// a local copy of the GPRs it names: loaded from t.gpr at entry, the ones it may write stored back
// at every exit (SPU_WB in SPU_EXIT and before stop-and-signal). The local array is not aliased by
// LS stores (t.ls) or Thread fields, so the compiler keeps registers in host registers instead of
// re-reading t.gpr / t.ls after every store. Nothing outside the chunk reads t.gpr while it runs
// (channels and stop codes pass values, not registers; dumps are diagnostics).
bool g_regcache = true;
// Round 28 analyses (SPU_EXITWB=0 / SPU_XCLEAN=0 at generation turn them off):
//  - exit write-back: an exit stores back only the registers some path from the chunk entry to it may
//    have written (forward union), not every register the chunk writes. Any superset of the registers
//    the taken path wrote is correct: g[r] always holds r's current value (loaded at entry or written).
//  - xclean: registers that on every path hold the result of a single-precision op of this chunk
//    (fa/fs/fm/fma/fms/fnms/frest/frsqest/csflt/cuflt, copied by fi / ori 0 / or r,r) are finite and not
//    denormal (operands go through xf(); results saturate under RZ and flush under FTZ; frest/frsqest
//    clamp), so xf() is the identity on them and SPU_XF skips it (forward intersection).
bool g_exitwb = true, g_xclean = true;

using Regs = std::bitset<128>;

bool is_float_result(Op op) {
  switch (op) {
    case Op::FA: case Op::FS: case Op::FM: case Op::FMA: case Op::FMS: case Op::FNMS: case Op::FREST: case Op::FRSQEST:
    case Op::CSFLT: case Op::CUFLT:
      return true;
    default:
      return false;
  }
}
bool uses_xf(Op op) {
  switch (op) {
    case Op::FA: case Op::FS: case Op::FM: case Op::FMA: case Op::FMS: case Op::FNMS: case Op::FREST: case Op::FRSQEST:
    case Op::FESD:
      return true;
    default:
      return false;
  }
}

std::vector<InsnInfo> analyze_chunk(const Compiled& cc, Regs* entry_live = nullptr) {
  const Chunk& c = cc.chunk;
  std::vector<u32> pcs;
  for (auto [b, e] : c.ranges)
    for (u32 pc = b; pc < e; pc += 4) pcs.push_back(pc);
  const size_t n = pcs.size();
  std::map<u32, size_t> idx;
  for (size_t i = 0; i < n; ++i) idx[pcs[i]] = i;
  std::vector<std::vector<size_t>> succ(n);
  std::vector<Regs> wr(n), rd(n);
  std::vector<bool> can_exit(n, false);
  for (size_t i = 0; i < n; ++i) {
    const u32 pc = pcs[i], w = cc.words[i];
    const Op op = decode(w);
    const Fields f = fields(w);
    std::set<u32> ws, rs;
    written_regs(w, ws);
    read_regs(op, f, rs);
    for (u32 r : ws) wr[i].set(r);
    for (u32 r : rs) rd[i].set(r);
    auto add = [&](u32 t) {
      if (auto it = idx.find(t); it != idx.end()) succ[i].push_back(it->second);
    };
    switch (flow(op)) {
      case Flow::Jump: {
        u32 t = branch_target(op, w, pc);
        if (t <= pc || !idx.count(t)) can_exit[i] = true;  // forward internal goto loops without exit
        add(t);
        break;
      }
      case Flow::CondJump: {
        u32 t = branch_target(op, w, pc);
        if (t <= pc || !idx.count(t)) can_exit[i] = true;
        add(t);
        add(pc + 4);
        break;
      }
      case Flow::Call: case Flow::Indirect: case Flow::IndirectCall: case Flow::Invalid:
        can_exit[i] = true;
        break;
      default:
        add(pc + 4);
        break;  // CondIndirect, Stop
    }
    if (op == Op::BIZ || op == Op::BINZ || op == Op::BIHZ || op == Op::BIHNZ) can_exit[i] = true;
    if (op == Op::WRCH || op == Op::STOP || op == Op::STOPD) can_exit[i] = true;
    if (i + 1 == n) can_exit[i] = true;  // fall off a code range: emit_chunk exits here
  }
  const size_t entry = idx.at(c.entry);
  // may-written (union), clean (intersection; non-entry nodes start at "all")
  std::vector<Regs> may(n), clean(n);
  for (size_t i = 0; i < n; ++i)
    if (i != entry) clean[i].set();
  auto clean_out = [&](size_t i) {
    const u32 w = cc.words[i];
    const Op op = decode(w);
    const Fields f = fields(w);
    Regs o = clean[i] & ~wr[i];
    const bool rrr = op == Op::FMA || op == Op::FMS || op == Op::FNMS;
    const u32 dst = rrr ? f.rrr_t : f.rt;
    if (is_float_result(op)) o.set(dst);
    else if (op == Op::FI && clean[i].test(f.rb)) o.set(dst);
    else if (op == Op::ORI && f.i10 == 0 && clean[i].test(f.ra)) o.set(dst);
    else if (op == Op::OR && f.ra == f.rb && clean[i].test(f.ra)) o.set(dst);
    return o;
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 0; i < n; ++i) {
      const Regs mo = may[i] | wr[i];
      const Regs co = clean_out(i);
      for (size_t s : succ[i]) {
        const Regs m2 = may[s] | mo;
        if (m2 != may[s]) may[s] = m2, changed = true;
        if (s != entry) {
          const Regs c2 = clean[s] & co;
          if (c2 != clean[s]) clean[s] = c2, changed = true;
        }
      }
    }
  }
  if (g_regcache) {
    std::vector<Regs> live(n);
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t ii = n; ii-- > 0;) {
        Regs out;
        for (size_t s : succ[ii]) out |= live[s];
        if (can_exit[ii]) out |= (may[ii] | wr[ii]);
        out &= ~wr[ii];
        Regs l = rd[ii] | out;
        if (l != live[ii]) live[ii] = l, changed = true;
      }
    }
    *entry_live = live[entry];
  }
  std::vector<InsnInfo> info(n + c.ranges.size());
  auto wb_text = [](const Regs& r) {
    std::string s = "const auto wb_ = [&]() __attribute__((always_inline)) { SPU_WB_BASE(p_);";
    for (u32 k = 0; k < 128; ++k)
      if (r.test(k)) s += ac4::strprintf(" p_[%u] = g[%u];", k, k);
    return s + " }; ";
  };
  for (size_t i = 0; i < n; ++i) {
    if (g_exitwb) info[i].wb = wb_text(may[i] | wr[i]);
    const u32 w = cc.words[i];
    const Op op = decode(w);
    if (g_xclean && uses_xf(op)) {
      const Fields f = fields(w);
      Regs m;
      for (u32 r : {f.ra, f.rb, f.rrr_c})  // a superset of the operands is fine: every set bit is a clean register
        if (clean[i].test(r)) m.set(r);
      if (m.any()) {
        u64 lo = 0, hi = 0;
        for (u32 k = 0; k < 64; ++k) lo |= u64(m.test(k)) << k, hi |= u64(m.test(k + 64)) << k;
        info[i].clean = ac4::strprintf("constexpr unsigned __int128 spu_xclean_ = ((unsigned __int128)0x%llxull << 64) | 0x%llxull; ",
                                       (unsigned long long)hi, (unsigned long long)lo);
      }
    }
  }
  // fall-off exits at range ends (index n + range number): the last instruction's state
  size_t k = 0;
  for (size_t ri = 0; ri < c.ranges.size(); ++ri) {
    k += (c.ranges[ri].second - c.ranges[ri].first) / 4;
    if (g_exitwb) info[n + ri].wb = wb_text(may[k - 1] | wr[k - 1]);
  }
  return info;
}

std::string emit_chunk(const Compiled& cc) {
  const Chunk& c = cc.chunk;
  std::string s;
  std::vector<InsnInfo> info;
  if (g_regcache) {
    Regs live_in;
    info = analyze_chunk(cc, &live_in);
    std::set<u32> wr;
    for (u32 w : cc.words) written_regs(w, wr);
    s = ac4::strprintf("SPU_CHUNK_CC bool spu_c_%016llx(R::Thread& t) {\n  ppu::v128* const tg_ = t.gpr;\n  ppu::v128 g[128];\n ",
                       (unsigned long long)cc.hash);
    for (u32 r = 0; r < 128; ++r)
      if (live_in.test(r)) s += ac4::strprintf(" g[%u] = tg_[%u];", r, r);
    s += "\n  const auto wb_ = [&]() __attribute__((always_inline)) { SPU_WB_BASE(p_);";
    for (u32 r : wr) s += ac4::strprintf(" p_[%u] = g[%u];", r, r);
    s += " };\n  goto " + label(c.entry) + ";\n";
  } else {
    s = ac4::strprintf("SPU_CHUNK_CC bool spu_c_%016llx(R::Thread& t) {\n  ppu::v128* g = t.gpr;\n  const auto wb_ = []() {};\n  goto %s;\n",
                       (unsigned long long)cc.hash, label(c.entry).c_str());
  }
  size_t wi = 0, ri = 0;
  const size_t n = cc.words.size();
  for (auto [b, e] : c.ranges) {
    for (u32 pc = b; pc < e; pc += 4, ++wi) s += "  " + emit_insn(c, pc, cc.words[wi], info.empty() ? nullptr : &info[wi]);
    if (!info.empty() && !info[n + ri].wb.empty())
      s += "  { " + info[n + ri].wb + ac4::strprintf("SPU_EXIT(0x%05xu) }\n", e);  // fell off the end of a range
    else
      s += ac4::strprintf("  SPU_EXIT(0x%05xu)\n", e);
    ++ri;
  }
  s += "}\n\n";
  return s;
}

const char* kPrologue =
    "// Generated by ac4-spurecomp from SPU code collected at run time. Game-derived: local only.\n"
    "#define SPU_WB() wb_()\n"
    "#define SPU_NO_LSWATCH 1\n"
    "#define SPU_CHAIN 1\n"
    "#include \"spu/spu_gen.h\"\n"
    "#include \"spu/spu_ops.h\"\n\n"
    "namespace R = ::rt::spu;\n\n";

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: ac4-spurecomp <out_dir> <record-or-dir>...\n");
    return 2;
  }
  fs::path out = argv[1];
  if (const char* e = std::getenv("SPU_REGCACHE")) g_regcache = std::strcmp(e, "0") != 0;
  if (const char* e = std::getenv("SPU_EXITWB")) g_exitwb = std::strcmp(e, "0") != 0;
  if (const char* e = std::getenv("SPU_XCLEAN")) g_xclean = std::strcmp(e, "0") != 0;
  // SPU_GEN_NS: emit this library into namespace <ns> (a second ISA variant linked beside the
  // baseline spu_gen symbols; its table still uses the shared spu_gen::Chunk type).
  std::string gen_ns;
  if (const char* e = std::getenv("SPU_GEN_NS")) gen_ns = e;
  std::string prologue = kPrologue;
  if (!gen_ns.empty()) prologue += "namespace " + gen_ns + " {\n";
  const std::string epilogue = gen_ns.empty() ? std::string() : "\n}  // namespace " + gen_ns + "\n";
  std::vector<fs::path> files;
  for (int i = 2; i < argc; ++i) {
    fs::path p = argv[i];
    if (fs::is_directory(p)) {
      for (const auto& e : fs::directory_iterator(p))
        if (e.path().extension() == ".spurec") files.push_back(e.path());
    } else {
      files.push_back(p);
    }
  }
  std::sort(files.begin(), files.end());
  std::map<u64, Compiled> chunks;
  size_t records = 0;
  // SPU_SPLIT_FWD=1: split chunks at forward direct branches (see discover_chunk); the branch targets
  // become chunk entries too (worklist per record).
  const bool split_fwd = std::getenv("SPU_SPLIT_FWD") != nullptr && std::strcmp(std::getenv("SPU_SPLIT_FWD"), "0") != 0;
  std::vector<u32> forced;
  if (const char* e = std::getenv("SPU_SPLIT_FORCE"))
    for (const char* p = e; *p;) {
      char* end = nullptr;
      const unsigned long v = std::strtoul(p, &end, 16);
      if (end != p) forced.push_back(u32(v) & (kLsSize - 4));
      p = *end ? end + 1 : end;
    }
  std::vector<u32> all_splits;
  for (const auto& f : files) {
    Image img;
    if (!load_record(f, img)) {
      std::fprintf(stderr, "skipping malformed record %s\n", f.string().c_str());
      continue;
    }
    ++records;
    std::vector<u32> work(img.entries.begin(), img.entries.end());
    std::unordered_set<u32> queued(work.begin(), work.end());
    // Forced split PCs only apply to the kernel-0 HighGraphics ring consumer image (guarded by code).
    const std::vector<u32>* fsplit = nullptr;
    if (!forced.empty() && ls_word(img.ls.get(), 0x5420) == 0x40820038u &&
        ls_word(img.ls.get(), 0x56e8) == 0x143fc285u) {
      fsplit = &forced;
      for (u32 f : forced)
        if (queued.insert(f).second) work.push_back(f);
    }
    while (!work.empty()) {
      const u32 entry = work.back();
      work.pop_back();
      std::vector<u32> splits;
      Chunk c = discover_chunk(img.ls.get(), entry, 8192, split_fwd ? &splits : nullptr, fsplit);
      if (split_fwd)
        for (u32 s : splits)
          if (queued.insert(s).second) work.push_back(s), all_splits.push_back(s);
      if (!c.insns) continue;
      u64 h = chunk_hash(img.ls.get(), c);
      if (chunks.count(h)) continue;
      Compiled cc{h, c, {}};
      for (auto [b, e] : c.ranges)
        for (u32 pc = b; pc < e; pc += 4) cc.words.push_back(ls_word(img.ls.get(), pc));
      chunks.emplace(h, std::move(cc));
    }
  }
  if (split_fwd) {  // every split target has a chunk entry in the table
    std::unordered_set<u32> entries;
    for (const auto& [h, cc] : chunks) entries.insert(cc.chunk.entry);
    size_t missing = 0;
    for (u32 s : all_splits)
      if (!entries.count(s) && ++missing <= 10) std::fprintf(stderr, "split target 0x%05x has no chunk\n", s);
    if (missing) {
      std::fprintf(stderr, "%zu split target(s) without a chunk\n", missing);
      return 1;
    }
  }
  std::error_code ec;
  fs::create_directories(out, ec);

  // Function bodies, split into translation units of bounded size.
  constexpr size_t kInsnsPerUnit = 12000;
  std::vector<std::string> units(1, prologue);
  size_t unit_insns = 0, total_insns = 0;
  for (const auto& [h, cc] : chunks) {
    if (unit_insns >= kInsnsPerUnit) {
      units.push_back(prologue);
      unit_insns = 0;
    }
    units.back() += emit_chunk(cc);
    unit_insns += cc.words.size();
    total_insns += cc.words.size();
  }
  for (std::string& u : units) u += epilogue;
  // Validation table.
  std::string tab = prologue;
  for (const auto& [h, cc] : chunks) tab += ac4::strprintf("SPU_CHUNK_CC bool spu_c_%016llx(R::Thread& t);\n", (unsigned long long)h);
  for (const auto& [h, cc] : chunks) {
    tab += ac4::strprintf("static const u32 r_%016llx[] = {", (unsigned long long)h);
    for (auto [b, e] : cc.chunk.ranges) tab += ac4::strprintf("0x%x,0x%x,", b, e);
    tab += "};\n";
    tab += ac4::strprintf("static const u32 k_%016llx[] = {", (unsigned long long)h);
    for (size_t i = 0; i < cc.words.size(); ++i)
      tab += ac4::strprintf("%s0x%08xu,", i % 8 == 0 ? "\n  " : "", __builtin_bswap32(cc.words[i]));  // LS byte order
    tab += "};\n";
  }
  if (gen_ns.empty())
    tab += "\nnamespace spu_gen {\nconst Chunk g_chunks[] = {\n";
  else
    tab += "\nconst spu_gen::Chunk g_chunks[] = {\n";
  for (const auto& [h, cc] : chunks)
    tab += ac4::strprintf("  {0x%05xu, %zuu, r_%016llx, k_%016llx, &spu_c_%016llx},\n", cc.chunk.entry, cc.chunk.ranges.size(),
                           (unsigned long long)h, (unsigned long long)h, (unsigned long long)h);
  if (chunks.empty()) tab += "  {},\n";
  if (gen_ns.empty())
    tab += ac4::strprintf("};\nconst u32 g_chunk_count = %zuu;\n}  // namespace spu_gen\n", chunks.size());
  else
    tab += ac4::strprintf("};\nconst u32 g_chunk_count = %zuu;\n", chunks.size()) + epilogue;

  // Write only files whose contents changed; remove stale units.
  std::set<std::string> written;
  auto put = [&](const std::string& name, const std::string& text) {
    fs::path p = out / name;
    written.insert(name);
    std::vector<u8> old;
    if (fs::exists(p, ec)) old = ac4::read_file(p.string());
    if (old.size() == text.size() && std::equal(old.begin(), old.end(), text.begin())) return;
    ac4::write_text(p.string(), text);
  };
  for (size_t i = 0; i < units.size(); ++i) put(ac4::strprintf("spu_gen_%03zu.cpp", i), units[i]);
  put("spu_chunks.cpp", tab);
  for (const auto& e : fs::directory_iterator(out, ec))
    if (e.path().extension() == ".cpp" && !written.count(e.path().filename().string())) fs::remove(e.path(), ec);
  std::printf("%zu record(s), %zu chunk(s), %zu instruction(s), %zu unit(s) -> %s\n", records, chunks.size(), total_insns,
              units.size(), out.string().c_str());
  return 0;
}
