// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <string>

#include "gekko/isa.h"

namespace gekko {

namespace {

constexpr char kHexLo[] = "0123456789abcdef";
constexpr char kHexUp[] = "0123456789ABCDEF";

inline s64 fast_field_get(const FieldDesc& f, u32 raw) {
  if (f.kind == FieldKind::Spr) return fields::spr::get(raw);
  if (f.kind == FieldKind::BranchTarget)
    return f.width == 24 ? fields::li::get(raw) : fields::bd::get(raw);
  const u32 bits = (raw >> f.shift) & ((1u << f.width) - 1);
  return f.is_signed ? fields::sign_extend(bits, f.width) : static_cast<s64>(bits);
}

inline char* put_str(char* p, const char* s) {
  while (*s) *p++ = *s++;
  return p;
}

struct DecEntry {
  char c[2];
  u8 len;
};

constexpr DecEntry kDec32[32] = {
    {{'0', 0}, 1},   {{'1', 0}, 1},   {{'2', 0}, 1},   {{'3', 0}, 1},   {{'4', 0}, 1},
    {{'5', 0}, 1},   {{'6', 0}, 1},   {{'7', 0}, 1},   {{'8', 0}, 1},   {{'9', 0}, 1},
    {{'1', '0'}, 2}, {{'1', '1'}, 2}, {{'1', '2'}, 2}, {{'1', '3'}, 2}, {{'1', '4'}, 2},
    {{'1', '5'}, 2}, {{'1', '6'}, 2}, {{'1', '7'}, 2}, {{'1', '8'}, 2}, {{'1', '9'}, 2},
    {{'2', '0'}, 2}, {{'2', '1'}, 2}, {{'2', '2'}, 2}, {{'2', '3'}, 2}, {{'2', '4'}, 2},
    {{'2', '5'}, 2}, {{'2', '6'}, 2}, {{'2', '7'}, 2}, {{'2', '8'}, 2}, {{'2', '9'}, 2},
    {{'3', '0'}, 2}, {{'3', '1'}, 2},
};

inline char* put_reg_num(char* p, u32 v) {
  const DecEntry& e = kDec32[v & 31u];
  p[0] = e.c[0];
  p[1] = e.c[1];
  return p + e.len;
}

inline char* put_u32_dec(char* p, u32 v) {
  if (v < 32u) return put_reg_num(p, v);
  char tmp[10];
  int n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + (v % 10u));
    v /= 10u;
  } while (v != 0);
  while (n > 0) *p++ = tmp[--n];
  return p;
}

inline char* put_s64_dec(char* p, s64 v) {
  if (static_cast<u64>(v) < 32ull) return put_reg_num(p, static_cast<u32>(v));
  u64 u;
  if (v < 0) {
    *p++ = '-';
    u = 0ull - static_cast<u64>(v);
  } else {
    u = static_cast<u64>(v);
  }
  if (u <= 0xFFFFFFFFull) return put_u32_dec(p, static_cast<u32>(u));
  char tmp[20];
  int n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + (u % 10ull));
    u /= 10ull;
  } while (u != 0);
  while (n > 0) *p++ = tmp[--n];
  return p;
}

inline char* put_hex(char* p, s64 v) {
  u64 u;
  if (v < 0) {
    *p++ = '-';
    u = 0ull - static_cast<u64>(v);
  } else {
    u = static_cast<u64>(v);
  }
  *p++ = '0';
  *p++ = 'x';
  const int digits = (67 - std::countl_zero(u | 1ull)) >> 2;
  for (int s = (digits - 1) * 4; s >= 0; s -= 4) *p++ = kHexLo[(u >> s) & 15u];
  return p;
}

inline char* put_addr(char* p, u32 a) {
  *p++ = '0';
  *p++ = 'x';
  *p++ = kHexUp[(a >> 28) & 15u];
  *p++ = kHexUp[(a >> 24) & 15u];
  *p++ = kHexUp[(a >> 20) & 15u];
  *p++ = kHexUp[(a >> 16) & 15u];
  *p++ = kHexUp[(a >> 12) & 15u];
  *p++ = kHexUp[(a >> 8) & 15u];
  *p++ = kHexUp[(a >> 4) & 15u];
  *p++ = kHexUp[a & 15u];
  return p;
}

const char* spr_name(u32 spr) {
  switch (spr) {
    case 1: return "XER";
    case 8: return "LR";
    case 9: return "CTR";
    case 18: return "DSISR";
    case 19: return "DAR";
    case 22: return "DEC";
    case 25: return "SDR1";
    case 26: return "SRR0";
    case 27: return "SRR1";
    case 268: return "TBL";
    case 269: return "TBU";
    case 272: return "SPRG0";
    case 273: return "SPRG1";
    case 274: return "SPRG2";
    case 275: return "SPRG3";
    case 282: return "EAR";
    case 284: return "TBL_W";
    case 285: return "TBU_W";
    case 287: return "PVR";
    case 912: return "GQR0";
    case 913: return "GQR1";
    case 914: return "GQR2";
    case 915: return "GQR3";
    case 916: return "GQR4";
    case 917: return "GQR5";
    case 918: return "GQR6";
    case 919: return "GQR7";
    case 920: return "HID2";
    case 921: return "WPAR";
    case 922: return "DMA_U";
    case 923: return "DMA_L";
    case 1008: return "HID0";
    case 1009: return "HID1";
    case 1017: return "L2CR";
    default: return nullptr;
  }
}

inline char* put_operand(char* p, const FieldDesc& f, s64 v, u32 pc, bool absolute) {
  switch (f.kind) {
    case FieldKind::Gpr:
      *p++ = 'r';
      return put_u32_dec(p, static_cast<u32>(v));
    case FieldKind::Fpr:
      *p++ = 'f';
      return put_u32_dec(p, static_cast<u32>(v));
    case FieldKind::Crf:
      *p++ = 'c';
      *p++ = 'r';
      return put_u32_dec(p, static_cast<u32>(v));
    case FieldKind::Crb:
    case FieldKind::Dec:
      return put_s64_dec(p, v);
    case FieldKind::Hex:
    case FieldKind::UImm:
    case FieldKind::SImm:
    case FieldKind::Disp:
      return put_hex(p, v);
    case FieldKind::Spr: {
      const char* n = spr_name(static_cast<u32>(v));
      return n ? put_str(p, n) : put_s64_dec(p, v);
    }
    case FieldKind::BranchTarget:
      return put_addr(p, absolute ? static_cast<u32>(v) : pc + static_cast<u32>(v));
    case FieldKind::Flag:
      return p;
  }
  return p;
}

inline const char* cond_name(u32 bit) {
  static constexpr const char* kNames[] = {"lt", "gt", "eq", "so"};
  return kNames[bit & 3];
}

// Simplified mnemonics for conditional branches: "beq cr1, target", "bdnz target", ...
inline char* simplify_bc(u32 raw, u32 pc, const OpInfo& info, char* p) {
  const u32 bo = fields::bo::get(raw);
  const u32 bi = fields::bi::get(raw);
  const u32 lk = fields::lk::get(raw);
  // Ignore the branch-prediction hint bit (bo & 1).
  const u32 bo_nohint = bo & ~1u;

  bool use_cr = false;
  switch (bo_nohint) {
    case 20:
      *p++ = 'b';
      break;
    case 12:
      *p++ = 'b';
      p = put_str(p, cond_name(bi));
      use_cr = true;
      break;
    case 4: {
      static constexpr const char* kNeg[] = {"ge", "le", "ne", "ns"};
      *p++ = 'b';
      p = put_str(p, kNeg[bi & 3]);
      use_cr = true;
      break;
    }
    case 16:
      p = put_str(p, "bdnz");
      break;
    case 18:
      p = put_str(p, "bdz");
      break;
    default:
      return nullptr;
  }

  const bool is_bc = info.op == Op::bc;
  u32 target = 0;
  if (is_bc) {
    const u32 aa = fields::aa::get(raw);
    const s32 bd = fields::bd::get(raw);
    target = aa ? static_cast<u32>(bd) : pc + static_cast<u32>(bd);
    if (lk) *p++ = 'l';
    if (aa) *p++ = 'a';
  } else {
    p = put_str(p, info.op == Op::bclr ? "lr" : "ctr");
    if (lk) *p++ = 'l';
  }

  const u32 crf = bi >> 2;
  const bool emit_cr = use_cr && crf != 0;
  if (emit_cr || is_bc) *p++ = ' ';
  if (emit_cr) {
    *p++ = 'c';
    *p++ = 'r';
    *p++ = static_cast<char>('0' + crf);
    if (is_bc) {
      *p++ = ',';
      *p++ = ' ';
    }
  }
  if (is_bc) p = put_addr(p, target);
  return p;
}

inline char* simplify(u32 raw, u32 pc, const OpInfo& info, char* p) {
  using namespace fields;
  const u32 d = rD::get(raw), a = rA::get(raw), b = rB::get(raw);
  switch (info.op) {
    case Op::addi:
      if (a == 0) {
        p = put_str(p, "li r");
        p = put_u32_dec(p, d);
        *p++ = ',';
        *p++ = ' ';
        return put_hex(p, simm::get(raw));
      }
      return nullptr;
    case Op::addis:
      if (a == 0) {
        p = put_str(p, "lis r");
        p = put_u32_dec(p, d);
        *p++ = ',';
        *p++ = ' ';
        return put_hex(p, uimm::get(raw));
      }
      return nullptr;
    case Op::or_:
      if (d == b && !rc::get(raw)) {
        p = put_str(p, "mr r");
        p = put_u32_dec(p, a);
        p = put_str(p, ", r");
        return put_u32_dec(p, d);
      }
      return nullptr;
    case Op::ori:
      if (raw == 0x60000000) return put_str(p, "nop");
      return nullptr;
    case Op::nor:
      if (d == b) {
        p = put_str(p, rc::get(raw) ? "not. r" : "not r");
        p = put_u32_dec(p, a);
        p = put_str(p, ", r");
        return put_u32_dec(p, d);
      }
      return nullptr;
    case Op::mfspr:
    case Op::mtspr: {
      const u32 s = spr::get(raw);
      const char* n = s == 8 ? "lr" : s == 9 ? "ctr" : s == 1 ? "xer" : nullptr;
      if (!n) return nullptr;
      p = put_str(p, info.op == Op::mfspr ? "mf" : "mt");
      p = put_str(p, n);
      *p++ = ' ';
      *p++ = 'r';
      return put_u32_dec(p, d);
    }
    case Op::cmpi:
    case Op::cmpli:
    case Op::cmp:
    case Op::cmpl: {
      const u32 crf = crfD::get(raw);
      const char* mn = info.op == Op::cmpi ? "cmpwi " : info.op == Op::cmpli ? "cmplwi "
                     : info.op == Op::cmp  ? "cmpw "  : "cmplw ";
      p = put_str(p, mn);
      if (crf) {
        *p++ = 'c';
        *p++ = 'r';
        *p++ = static_cast<char>('0' + crf);
        *p++ = ',';
        *p++ = ' ';
      }
      *p++ = 'r';
      p = put_u32_dec(p, a);
      *p++ = ',';
      *p++ = ' ';
      if (info.op == Op::cmpi) return put_hex(p, simm::get(raw));
      if (info.op == Op::cmpli) return put_hex(p, uimm::get(raw));
      *p++ = 'r';
      return put_u32_dec(p, b);
    }
    case Op::rlwinm: {
      const u32 sh = fields::sh::get(raw), mb = fields::mb::get(raw), me = fields::me::get(raw);
      const char* mn = nullptr;
      u32 imm = 0;
      if (mb == 0 && me == 31 - sh) {
        mn = "slwi";
        imm = sh;
      } else if (me == 31 && sh != 0 && mb == 32 - sh) {
        mn = "srwi";
        imm = mb;
      } else if (sh == 0 && me == 31) {
        mn = "clrlwi";
        imm = mb;
      } else {
        return nullptr;
      }
      p = put_str(p, mn);
      if (rc::get(raw)) *p++ = '.';
      *p++ = ' ';
      *p++ = 'r';
      p = put_u32_dec(p, a);
      p = put_str(p, ", r");
      p = put_u32_dec(p, d);
      *p++ = ',';
      *p++ = ' ';
      return put_u32_dec(p, imm);
    }
    case Op::bc:
    case Op::bclr:
    case Op::bcctr:
      return simplify_bc(raw, pc, info, p);
    default:
      return nullptr;
  }
}

inline char* disasm_buf(u32 raw, u32 pc, char* buf) {
  char* p = buf;
  const Op op = decode(raw);
  if (op == Op::Invalid) {
    p = put_str(p, ".long ");
    return put_addr(p, raw);
  }
  const OpInfo& info = op_info(op);

  if (char* end = simplify(raw, pc, info, p)) return end;

  const auto flds = sig_fields(info.sig);

  // Mnemonic with suffixes from flag fields (always trailing in every signature).
  p = put_str(p, info.mnemonic);
  bool absolute = false;
  if (!flds.empty() && flds.back().kind == FieldKind::Flag) {
    for (const FieldDesc& f : flds) {
      if (f.kind != FieldKind::Flag || fast_field_get(f, raw) == 0) continue;
      if (f.name[0] == 'o' && f.name[1] == 'e' && f.name[2] == '\0') *p++ = 'o';
    }
    for (const FieldDesc& f : flds) {
      if (f.kind != FieldKind::Flag || fast_field_get(f, raw) == 0) continue;
      const char c0 = f.name[0], c1 = f.name[1];
      if (c0 == 'r' && c1 == 'c' && f.name[2] == '\0') *p++ = '.';
      else if (c0 == 'l' && c1 == 'k' && f.name[2] == '\0') *p++ = 'l';
      else if (c0 == 'a' && c1 == 'a' && f.name[2] == '\0') {
        *p++ = 'a';
        absolute = true;
      }
    }
  }

  // Memory forms: rD, d(rA)[, W, I]
  const bool dform = info.sig == Sig::D_LOAD || info.sig == Sig::D_STORE ||
                     info.sig == Sig::D_FLOAD || info.sig == Sig::D_FSTORE ||
                     info.sig == Sig::PSQ_D;
  if (dform) {
    *p++ = ' ';
    p = put_operand(p, flds[0], fast_field_get(flds[0], raw), pc, false);
    *p++ = ',';
    *p++ = ' ';
    p = put_operand(p, flds[2], fast_field_get(flds[2], raw), pc, false);
    *p++ = '(';
    *p++ = 'r';
    p = put_u32_dec(p, static_cast<u32>(fast_field_get(flds[1], raw)));
    *p++ = ')';
    for (std::size_t i = 3; i < flds.size(); ++i) {
      if (flds[i].kind == FieldKind::Flag) continue;
      *p++ = ',';
      *p++ = ' ';
      p = put_operand(p, flds[i], fast_field_get(flds[i], raw), pc, false);
    }
  } else {
    bool first = true;
    for (const FieldDesc& f : flds) {
      if (f.kind == FieldKind::Flag) continue;
      if (first) {
        *p++ = ' ';
        first = false;
      } else {
        *p++ = ',';
        *p++ = ' ';
      }
      p = put_operand(p, f, fast_field_get(f, raw), pc, absolute);
    }
  }
  return p;
}

}  // namespace

void disasm_to(u32 raw, u32 pc, std::string& out) {
  char buf[128];
  const char* end = disasm_buf(raw, pc, buf);
  out.append(buf, static_cast<std::size_t>(end - buf));
}

std::string disasm(u32 raw, u32 pc) {
  char buf[128];
  const char* end = disasm_buf(raw, pc, buf);
  return std::string(buf, static_cast<std::size_t>(end - buf));
}

}  // namespace gekko
