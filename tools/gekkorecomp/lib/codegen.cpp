// SPDX-License-Identifier: GPL-3.0-or-later

#include "codegen.h"
#include "os/utf8.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace recomp {

using gekko::Op;
namespace f = gekko::fields;

namespace {

constexpr char kHexUp[] = "0123456789ABCDEF";

void append_hex32_upper(std::string& out, u32 v) {
  char buf[8];
  for (int i = 0; i < 8; ++i) buf[i] = kHexUp[(v >> (28 - 4 * i)) & 15u];
  out.append(buf, 8);
}

void append_hex32_u(std::string& out, u32 v) {
  char buf[11];
  buf[0] = '0';
  buf[1] = 'x';
  for (int i = 0; i < 8; ++i) buf[2 + i] = kHexUp[(v >> (28 - 4 * i)) & 15u];
  buf[10] = 'u';
  out.append(buf, 11);
}

void append_label(std::string& out, u32 addr) {
  char buf[12];
  buf[0] = 'l';
  buf[1] = 'o';
  buf[2] = 'c';
  buf[3] = '_';
  for (int i = 0; i < 8; ++i) buf[4 + i] = kHexUp[(addr >> (28 - 4 * i)) & 15u];
  out.append(buf, 12);
}

void append_u32(std::string& out, u32 v) {
  if (v < 10) {
    out.push_back(static_cast<char>('0' + v));
    return;
  }
  if (v < 100) {
    char buf[2] = {static_cast<char>('0' + (v / 10)), static_cast<char>('0' + (v % 10))};
    out.append(buf, 2);
    return;
  }
  char buf[16];
  const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v);
  (void)ec;
  out.append(buf, static_cast<std::size_t>(end - buf));
}

void append_u64(std::string& out, std::size_t v) {
  char buf[24];
  const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v);
  (void)ec;
  out.append(buf, static_cast<std::size_t>(end - buf));
}

void append_s64(std::string& out, s64 v) {
  if (v >= 0 && v < 100) {
    append_u32(out, static_cast<u32>(v));
    return;
  }
  char buf[24];
  const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), v);
  (void)ec;
  out.append(buf, static_cast<std::size_t>(end - buf));
}

void append_hex_u64_upper(std::string& out, u64 v) {
  char buf[18];
  buf[0] = '0';
  buf[1] = 'x';
  if (v == 0) {
    buf[2] = '0';
    out.append(buf, 3);
    return;
  }
  char tmp[16];
  int n = 0;
  while (v) {
    tmp[n++] = kHexUp[v & 15u];
    v >>= 4;
  }
  for (int i = 0; i < n; ++i) buf[2 + i] = tmp[n - 1 - i];
  out.append(buf, static_cast<std::size_t>(2 + n));
}

inline s64 fast_field_get(const gekko::FieldDesc& fd, u32 raw) {
  if (fd.kind == gekko::FieldKind::Spr) return f::spr::get(raw);
  if (fd.kind == gekko::FieldKind::BranchTarget)
    return fd.width == 24 ? f::li::get(raw) : f::bd::get(raw);
  const u32 bits = (raw >> fd.shift) & ((1u << fd.width) - 1);
  return fd.is_signed ? f::sign_extend(bits, fd.width) : static_cast<s64>(bits);
}

void append_args_of(std::string& out, u32 raw, gekko::Sig sig) {
  for (const gekko::FieldDesc& fd : gekko::sig_fields(sig)) {
    out.append(", ", 2);
    const s64 v = fast_field_get(fd, raw);
    switch (fd.kind) {
      case gekko::FieldKind::Hex:
      case gekko::FieldKind::UImm:
        append_hex_u64_upper(out, static_cast<u64>(v));
        break;
      default:
        append_s64(out, v);
        break;
    }
  }
}

class FunctionEmitter {
 public:
  FunctionEmitter(const Program& p, const FunctionAnalysis& a, std::string& body)
      : p_(p), a_(a), fn_(*a.function), body_(body) {}

  void emit_to(std::string& out) {
    body_.clear();
    const std::size_t insn_count = (fn_.end - fn_.start) / 4;
    const std::size_t est_body = insn_count * 96 + 64;
    if (body_.capacity() < est_body) body_.reserve(est_body);

    for (u32 pc = fn_.start; pc < fn_.end; pc += 4) emit_instruction(pc);
    emit_fallthrough();

    out.append("// ", 3);
    append_hex32_upper(out, fn_.start);
    out.append(" - ", 3);
    append_hex32_upper(out, fn_.end);
    if (!fn_.symbol.empty() && fn_.symbol != fn_.cpp_name) {
      out.append(" (", 2);
      out.append(fn_.symbol);
      out.push_back(')');
    }
    out.append("\nPPC_FUNC_IMPL(__imp__", 22);
    out.append(fn_.cpp_name);
    out.append(") {\n  PPC_TRACE_ENTER(", 22);
    append_hex32_u(out, fn_.start);
    out.append(");\n", 3);
    if (needs_entry_capture_) {
      out.append("  const ::ppc::u32 entry_lr = ctx.lr;\n  const ::ppc::u32 entry_sp = ctx.gpr[1];\n", 80);
    }
    out.append(body_);
    out.append("}\nPPC_WEAK_FUNC(", 16);
    out.append(fn_.cpp_name);
    out.append(") { __imp__", 11);
    out.append(fn_.cpp_name);
    out.append("(ctx, base); }\n\n", 16);
  }

 private:
  bool inside(u32 addr) const { return addr >= fn_.start && addr < fn_.end; }

  void append_jump_out_expr(std::string_view target_expr) {
    needs_entry_capture_ = true;
    body_.append("::ppc::jump(ctx, base, ", 23);
    body_.append(target_expr);
    body_.append(", entry_lr, entry_sp); return;", 30);
  }

  void append_jump_out_addr(u32 target) {
    needs_entry_capture_ = true;
    body_.append("::ppc::jump(ctx, base, ", 23);
    append_hex32_u(body_, target);
    body_.append(", entry_lr, entry_sp); return;", 30);
  }

  // Code for "transfer control to `target` and do not come back" (b / bc / fallthrough).
  void append_goto_or_tail(u32 pc, u32 target) {
    if (inside(target)) {
      if (p_.config().interrupt_checks && target <= pc)
        body_.append("::ppc::check_interrupts(ctx, base); ", 36);
      body_.append("goto ", 5);
      append_label(body_, target);
      body_.push_back(';');
      return;
    }
    if (const Function* callee = p_.function_at(target)) {
      body_.append(callee->cpp_name);
      body_.append("(ctx, base); return;", 20);
      return;
    }
    append_jump_out_addr(target);
  }

  // Code for a call to `target` (bl / bcl), after LR has been set.
  void append_call(u32 target) {
    if (const Function* callee = p_.function_at(target)) {
      body_.append(callee->cpp_name);
      if (p_.config().exception_return.count(callee->symbol))
        body_.append("(ctx, base); if (ctx.exception_return) return;", 46);
      else
        body_.append("(ctx, base);", 12);
      return;
    }
    body_.append("::ppc::call(ctx, base, ", 23);
    append_hex32_u(body_, target);
    body_.append(");", 2);
  }

  void append_cond(const char* fn_name, u32 bo, u32 bi) {
    body_.append(fn_name);
    body_.append("(ctx, ", 6);
    append_u32(body_, bo);
    body_.append(", ", 2);
    append_u32(body_, bi);
    body_.push_back(')');
  }

  void emit_instruction(u32 pc) {
    const u32 raw = a_.word(pc);
    const Op op = a_.op(pc);
    if (!a_.labels.empty() && a_.labels.count(pc)) {
      append_label(body_, pc);
      body_.append(":\n", 2);
    }
    body_.append("  // ", 5);
    append_hex32_upper(body_, pc);
    body_.append(": ", 2);
    gekko::disasm_to(raw, pc, body_);
    body_.push_back('\n');

    bool skip = false;
    if (!p_.config().hooks.empty()) {
      if (const auto it = p_.config().hooks.find(pc); it != p_.config().hooks.end()) {
        body_.append("  ", 2);
        body_.append(it->second.function);
        body_.append("(ctx, base);\n", 13);
        skip = it->second.skip;
        if (it->second.return_after) {
          body_.append("  return;\n", 10);
          return;
        }
      }
    }
    if (skip) return;

    const gekko::OpInfo& info = gekko::op_info(op);
    if (op == Op::Invalid) {
      body_.append("  ::ppc::fatal(\"invalid instruction ", 36);
      append_hex32_u(body_, raw);
      body_.append(" at ", 4);
      append_hex32_u(body_, pc);
      body_.append("\");\n", 4);
      return;
    }
    switch (info.cc) {
      case gekko::CallConv::CTX:
        body_.append("  ::ppc::op::", 13);
        body_.append(info.id);
        body_.append("(ctx", 4);
        append_args_of(body_, raw, info.sig);
        body_.append(");\n", 3);
        return;
      case gekko::CallConv::BASE:
        body_.append("  ::ppc::op::", 13);
        body_.append(info.id);
        body_.append("(ctx, base", 10);
        append_args_of(body_, raw, info.sig);
        body_.append(");\n", 3);
        return;
      case gekko::CallConv::PC:
        body_.append("  ::ppc::op::", 13);
        body_.append(info.id);
        body_.append("(ctx, base, ", 12);
        append_hex32_u(body_, pc);
        append_args_of(body_, raw, info.sig);
        body_.append(");\n", 3);
        return;
      case gekko::CallConv::MEM: {
        const auto it = a_.accesses.find(pc);
        const AccessKind kind = it == a_.accesses.end() ? AccessKind::Checked : it->second;
        body_.append("  ::ppc::op::", 13);
        body_.append(info.id);
        body_.append("<::ppc::Mem::", 13);
        body_.append(access_kind_name(kind));
        body_.append(">(ctx, base", 11);
        append_args_of(body_, raw, info.sig);
        body_.append(");\n", 3);
        return;
      }
      case gekko::CallConv::BRANCH:
        emit_branch(pc, raw, op);
        return;
    }
  }

  void emit_branch(u32 pc, u32 raw, Op op) {
    const u32 lk = f::lk::get(raw);
    const u32 next = pc + 4;
    switch (op) {
      case Op::b: {
        const u32 target = (f::aa::get(raw) ? 0 : pc) + static_cast<u32>(f::li::get(raw));
        if (!lk) {
          body_.append("  ", 2);
          append_goto_or_tail(pc, target);
          body_.push_back('\n');
        } else {
          body_.append("  ctx.lr = ", 11);
          append_hex32_u(body_, next);
          body_.append(";\n", 2);
          if (target != next) {  // "bl $+4" only reads the PC
            body_.append("  ", 2);
            append_call(target);
            body_.push_back('\n');
          }
        }
        return;
      }
      case Op::bc: {
        const u32 bo = f::bo::get(raw), bi = f::bi::get(raw);
        const u32 target = (f::aa::get(raw) ? 0 : pc) + static_cast<u32>(f::bd::get(raw));
        const bool always = (bo & 0x14) == 0x14;
        if (lk) {
          // LR is written whether or not the branch is taken.
          body_.append("  { const bool taken = ", 23);
          if (always) body_.append("true", 4);
          else append_cond("::ppc::bc_cond", bo, bi);
          body_.append("; ctx.lr = ", 11);
          append_hex32_u(body_, next);
          body_.append("; if (taken) { ", 15);
          append_call(target);
          body_.append(" } }\n", 5);
        } else if (always) {
          body_.append("  ", 2);
          append_goto_or_tail(pc, target);
          body_.push_back('\n');
        } else {
          body_.append("  if (", 6);
          append_cond("::ppc::bc_cond", bo, bi);
          body_.append(") { ", 4);
          append_goto_or_tail(pc, target);
          body_.append(" }\n", 3);
        }
        return;
      }
      case Op::bclr: {
        const u32 bo = f::bo::get(raw), bi = f::bi::get(raw);
        const bool always = (bo & 0x14) == 0x14;
        if (lk) {
          body_.append("  { const bool taken = ", 23);
          if (always) body_.append("true", 4);
          else append_cond("::ppc::bc_cond", bo, bi);
          body_.append("; const ::ppc::u32 target = ctx.lr & ~3u; ctx.lr = ", 51);
          append_hex32_u(body_, next);
          body_.append("; if (taken) ::ppc::call(ctx, base, target); }\n", 47);
        } else if (always) {
          body_.append("  return;\n", 10);
        } else {
          body_.append("  if (", 6);
          append_cond("::ppc::bc_cond", bo, bi);
          body_.append(") return;\n", 10);
        }
        return;
      }
      case Op::bcctr: {
        const u32 bo = f::bo::get(raw), bi = f::bi::get(raw);
        const bool always = (bo & 0x14) == 0x14;
        if (lk) {
          body_.append("  { const bool taken = ", 23);
          if (always) body_.append("true", 4);
          else append_cond("::ppc::bcctr_cond", bo, bi);
          body_.append("; const ::ppc::u32 target = ctx.ctr & ~3u; ctx.lr = ", 52);
          append_hex32_u(body_, next);
          body_.append("; if (taken) ::ppc::call(ctx, base, target); }\n", 47);
          return;
        }
        if (always) {
          body_.append("  ", 2);
        } else {
          body_.append("  if (", 6);
          append_cond("::ppc::bcctr_cond", bo, bi);
          body_.append(") { ", 4);
        }
        if (const auto jt = a_.jump_tables.find(pc); jt != a_.jump_tables.end()) {
          body_.append("switch (ctx.ctr & ~3u) {", 24);
          std::set<u32> seen;
          for (u32 t : jt->second.targets) {
            if (!seen.insert(t).second) continue;
            body_.append(" case ", 6);
            append_hex32_u(body_, t);
            body_.append(": ", 2);
            append_goto_or_tail(pc, t);
          }
          body_.append(" default: ", 10);
          append_jump_out_expr("ctx.ctr & ~3u");
          body_.append(" }", 2);
        } else {
          append_jump_out_expr("ctx.ctr & ~3u");
        }
        if (always) body_.push_back('\n');
        else body_.append(" }\n", 3);
        return;
      }
      case Op::sc:
        body_.append("  ::ppc::g_hooks.syscall(ctx, base, ", 36);
        append_hex32_u(body_, pc);
        body_.append(");\n", 3);
        return;
      case Op::rfi:
        body_.append("  ::ppc::g_hooks.rfi(ctx, base, ", 32);
        append_hex32_u(body_, pc);
        body_.append("); return;\n", 11);
        return;
      default:
        body_.append("  ::ppc::fatal(\"unhandled branch at ", 36);
        append_hex32_u(body_, pc);
        body_.append("\");\n", 4);
        return;
    }
  }

  // If the last instruction can fall through, continue into the next function.
  void emit_fallthrough() {
    const u32 last = fn_.end - 4;
    const u32 raw = a_.word(last);
    const Op op = a_.op(last);
    const u32 lk = f::lk::get(raw);
    bool ends = false;
    switch (op) {
      case Op::b: ends = !lk; break;
      case Op::bc:
      case Op::bclr:
      case Op::bcctr: ends = !lk && (f::bo::get(raw) & 0x14) == 0x14; break;
      case Op::rfi: ends = true; break;
      default: break;
    }
    if (!p_.config().hooks.empty()) {
      if (const auto it = p_.config().hooks.find(last); it != p_.config().hooks.end() && it->second.return_after)
        ends = true;
    }
    if (ends) return;
    body_.append("  // falls through to ", 22);
    append_hex32_u(body_, fn_.end);
    body_.append("\n  ", 3);
    if (const Function* next = p_.function_at(fn_.end)) {
      body_.append(next->cpp_name);
      body_.append("(ctx, base); return;\n", 21);
    } else {
      append_jump_out_addr(fn_.end);
      body_.push_back('\n');
    }
  }

  const Program& p_;
  const FunctionAnalysis& a_;
  const Function& fn_;
  std::string& body_;
  bool needs_entry_capture_ = false;
};

// Names that only stand for an address: decomp-toolkit's for symbols it has no
// name for (lbl_80001234, jumptable_80001234) and the compiler's (@123,
// @etb_80001234).
bool is_placeholder_name(const std::string& name, u32 address) {
  if (name.empty() || name[0] == '@') return true;
  const std::string_view sv(name);
  if (sv.size() != 12 && sv.size() != 18) return false;
  char hex[8];
  for (int i = 0; i < 8; ++i) hex[i] = kHexUp[(address >> (28 - 4 * i)) & 15u];
  const std::string_view h(hex, 8);
  if (sv.size() == 12) return sv.substr(0, 4) == "lbl_" && sv.substr(4) == h;
  return sv.substr(0, 10) == "jumptable_" && sv.substr(10) == h;
}

bool write_text(const std::filesystem::path& path, const std::string& text, std::string* error) {
  const std::string utf8_path = os::utf8(path);
  // Only rewrite files whose contents changed, so incremental builds stay fast.
  if (std::FILE* in = os::fopen_utf8(utf8_path, "rb")) {
    bool same = false;
    if (std::fseek(in, 0, SEEK_END) == 0) {
      const long sz = std::ftell(in);
      if (sz >= 0 && static_cast<std::size_t>(sz) == text.size() && std::fseek(in, 0, SEEK_SET) == 0) {
        same = true;
        char buf[65536];
        std::size_t offset = 0;
        while (offset < text.size()) {
          const std::size_t want = std::min(sizeof(buf), text.size() - offset);
          const std::size_t got = std::fread(buf, 1, want, in);
          if (got != want || std::memcmp(buf, text.data() + offset, got) != 0) {
            same = false;
            break;
          }
          offset += got;
        }
      }
    }
    std::fclose(in);
    if (same) return true;
  }
  std::FILE* out = os::fopen_utf8(utf8_path, "wb");
  if (!out) {
    if (error) *error = "cannot write " + utf8_path;
    return false;
  }
  const bool wrote = text.empty() || std::fwrite(text.data(), 1, text.size(), out) == text.size();
  const bool closed = std::fclose(out) == 0;
  if (!wrote || !closed) {
    if (error) *error = "cannot write " + utf8_path;
    return false;
  }
  return true;
}

std::string build_shared_header(const Program& program) {
  const auto& functions = program.functions();
  const Config& config = program.config();
  std::string h;
  h.reserve(functions.size() * 96 + 512);
  h.append("// Generated by gekkorecomp. Derived from the game: do not commit.\n#pragma once\n\n"
           "#include \"ppc/recomp.h\"\n#include \"ppc/module.h\"\n\nnamespace guest {\n\n");
  for (const Function& fn : functions) {
    h.append("PPC_EXTERN_FUNC(", 16);
    h.append(fn.cpp_name);
    h.append(");\nPPC_EXTERN_FUNC(__imp__", 26);
    h.append(fn.cpp_name);
    h.append(");\n", 3);
  }
  std::set<std::string> hooks;
  for (const auto& [addr, hook] : config.hooks) hooks.insert(hook.function);
  if (!hooks.empty()) h.append("\n// Mid-function hooks (defined by the game project).\n");
  for (const std::string& name : hooks) {
    h.append("PPC_HOOK(", 9);
    h.append(name);
    h.append(");\n", 3);
  }
  h.append("\nextern const ::ppc::RecompiledModule g_module;\n\n}  // namespace guest\n");
  return h;
}

std::string build_func_mapping(const Program& program) {
  const auto& functions = program.functions();
  const Config& config = program.config();
  std::string m;
  m.reserve(functions.size() * 48 + config.patches.size() * 36 + 512);
  m.append("// Generated by gekkorecomp. Derived from the game: do not commit.\n"
           "#include \"ppc_recomp_shared.h\"\n\nnamespace guest {\n\n"
           "static const ::ppc::FuncMapping kFunctions[] = {\n");
  for (const Function& fn : functions) {
    m.append("    {", 5);
    append_hex32_u(m, fn.start);
    m.append(", ", 2);
    m.append(fn.cpp_name);
    m.append("},\n", 3);
  }
  m.append("};\n\n", 4);
  if (!config.patches.empty()) {
    m.append("static const ::ppc::InstructionPatch kPatches[] = {\n");
    for (const auto& [addr, value] : config.patches) {
      m.append("    {", 5);
      append_hex32_u(m, addr);
      m.append(", ", 2);
      append_hex32_u(m, value);
      m.append("},\n", 3);
    }
    m.append("};\n\n", 4);
  }
  m.append("extern const ::ppc::RecompiledModule g_module = {\n"
           "    kFunctions,\n    sizeof(kFunctions) / sizeof(kFunctions[0]),\n");
  if (config.patches.empty()) {
    m.append("    nullptr,\n    0,\n");
  } else {
    m.append("    kPatches,\n    sizeof(kPatches) / sizeof(kPatches[0]),\n");
  }
  m.append("    ", 4);
  append_hex32_u(m, program.dol().entry_point());
  m.append(",\n    ", 6);
  append_hex32_u(m, config.sda_base.value_or(0));
  m.append(",\n    ", 6);
  append_hex32_u(m, config.sda2_base.value_or(0));
  m.append(",\n};\n\n}  // namespace guest\n");
  return m;
}

}  // namespace

std::string emit_function(const Program& program, const FunctionAnalysis& analysis) {
  std::string out;
  std::string body;
  FunctionEmitter(program, analysis, body).emit_to(out);
  return out;
}

std::string addresses_header(const Program& program) {
  std::string h;
  h.reserve((program.functions().size() + program.objects().size()) * 64 + 512);
  h.append("// Generated by gekkorecomp from the symbol file (names and addresses only).\n"
           "//\n"
           "// The address of each function and named data object, for hand-written code\n"
           "// to use in place of a number: addr::<name> + 0x10.\n"
           "#pragma once\n\n#include <cstdint>\n\nnamespace guest::addr {\n\n// Functions.\n");
  std::vector<const Function*> functions;
  functions.reserve(program.functions().size());
  for (const Function& fn : program.functions()) functions.push_back(&fn);
  std::sort(functions.begin(), functions.end(),
            [](const Function* a, const Function* b) { return a->start < b->start; });
  // A function keeps the name it has in the generated code; data that would
  // have the same name gets its address added, as a second function does.
  std::unordered_set<std::string> used;
  used.reserve(functions.size() + program.objects().size());
  for (const Function* fn : functions) {
    used.insert(fn->cpp_name);
    h.append("constexpr std::uint32_t ", 24);
    h.append(fn->cpp_name);
    h.append(" = ", 3);
    append_hex32_u(h, fn->start);
    h.append(";\n", 2);
  }
  h.append("\n// Data.\n", 10);
  for (const DataObject& o : program.objects()) {
    if (is_placeholder_name(o.symbol, o.address)) continue;
    std::string name = sanitize_identifier(o.symbol, o.address);
    if (!used.insert(name).second) {
      name.push_back('_');
      append_hex32_upper(name, o.address);
      if (!used.insert(name).second) continue;
    }
    h.append("constexpr std::uint32_t ", 24);
    h.append(name);
    h.append(" = ", 3);
    append_hex32_u(h, o.address);
    h.append(";\n", 2);
  }
  h.append("\n}  // namespace guest::addr\n", 29);
  return h;
}

bool generate(const Program& program, const std::string& directory, GenerateStats* stats,
              std::string* error) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path dir = os::utf8_path(directory);
  fs::create_directories(dir, ec);
  if (ec) {
    if (error) *error = "cannot create " + directory + ": " + ec.message();
    return false;
  }
  const Config& config = program.config();
  const auto& functions = program.functions();
  const u32 file_count = config.file_count;

  struct TaskResult {
    GenerateStats stats;
    std::string warnings;
    std::string error;
    bool ok = true;
  };

  // Tasks 0..2: shared header, addresses header, function mapping.
  // Tasks 3..3+file_count-1: ppc_recomp.<file>.cpp.
  const u32 kExtraTasks = 3;
  const u32 total_tasks = kExtraTasks + file_count;
  const std::size_t per_file = file_count > 0 ? (functions.size() + file_count - 1) / file_count : 0;

  std::vector<TaskResult> results(total_tasks);
  std::atomic<u32> next_task{0};
  std::atomic<bool> failed{false};

  auto worker = [&]() {
    std::string src;
    std::string body;
    while (!failed.load(std::memory_order_relaxed)) {
      const u32 task = next_task.fetch_add(1, std::memory_order_relaxed);
      if (task >= total_tasks) break;
      TaskResult& res = results[task];
      if (task == 0) {
        if (!write_text(dir / "ppc_recomp_shared.h", build_shared_header(program), &res.error)) {
          res.ok = false;
          failed.store(true, std::memory_order_relaxed);
          break;
        }
      } else if (task == 1) {
        if (!write_text(dir / "ppc_addresses.h", addresses_header(program), &res.error)) {
          res.ok = false;
          failed.store(true, std::memory_order_relaxed);
          break;
        }
      } else if (task == 2) {
        if (!write_text(dir / "ppc_func_mapping.cpp", build_func_mapping(program), &res.error)) {
          res.ok = false;
          failed.store(true, std::memory_order_relaxed);
          break;
        }
      } else {
        const u32 file = task - kExtraTasks;
        const std::size_t start_idx = std::min(static_cast<std::size_t>(file) * per_file, functions.size());
        const std::size_t end_idx = std::min(start_idx + per_file, functions.size());
        if (src.capacity() == 0) src.reserve(1u << 20);
        src.clear();
        src.append("// Generated by gekkorecomp. Derived from the game: do not commit.\n"
                   "#include \"ppc_recomp_shared.h\"\n\nnamespace guest {\n\n");
        for (std::size_t idx = start_idx; idx < end_idx; ++idx) {
          const Function& fn = functions[idx];
          const FunctionAnalysis a = program.analyze(fn);
          FunctionEmitter(program, a, body).emit_to(src);
          ++res.stats.functions;
          res.stats.instructions += a.code.size();
          res.stats.jump_tables += a.jump_tables.size();
          for (const auto& [pc, kind] : a.accesses) {
            if (kind == AccessKind::Checked) ++res.stats.checked_accesses;
            if (kind == AccessKind::Mmio || kind == AccessKind::GatherPipe) ++res.stats.io_accesses;
          }
          for (const std::string& w : a.warnings) {
            res.warnings.append(fn.cpp_name);
            res.warnings.append(": ", 2);
            res.warnings.append(w);
            res.warnings.push_back('\n');
            ++res.stats.warnings;
          }
        }
        src.append("}  // namespace guest\n");
        if (!write_text(dir / ("ppc_recomp." + std::to_string(file) + ".cpp"), src, &res.error)) {
          res.ok = false;
          failed.store(true, std::memory_order_relaxed);
          break;
        }
      }
    }
  };

  const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
  const unsigned num_threads = std::min<unsigned>(hw, total_tasks);
  if (num_threads <= 1) {
    worker();
  } else {
    std::vector<std::thread> threads;
    threads.reserve(num_threads - 1);
    for (unsigned t = 1; t < num_threads; ++t) threads.emplace_back(worker);
    worker();
    for (std::thread& t : threads) t.join();
  }

  GenerateStats st;
  std::string report;
  for (u32 task = 0; task < total_tasks; ++task) {
    const TaskResult& res = results[task];
    if (!res.ok) {
      if (error) *error = res.error;
      return false;
    }
    st.functions += res.stats.functions;
    st.instructions += res.stats.instructions;
    st.jump_tables += res.stats.jump_tables;
    st.checked_accesses += res.stats.checked_accesses;
    st.io_accesses += res.stats.io_accesses;
    st.warnings += res.stats.warnings;
    if (!res.warnings.empty()) report.append(res.warnings);
  }

  // Report.
  {
    std::string r;
    r.reserve(512 + report.size());
    r.append("gekkorecomp report\n"
             "functions:          ");
    append_u64(r, st.functions);
    r.append("\ninstructions:       ");
    append_u64(r, st.instructions);
    r.append("\njump tables:        ");
    append_u64(r, st.jump_tables);
    r.append("\nI/O accesses:       ");
    append_u64(r, st.io_accesses);
    r.append("\nchecked accesses:   ");
    append_u64(r, st.checked_accesses);
    r.append("\nwarnings:           ");
    append_u64(r, st.warnings + program.warnings().size());
    r.append("\n\n");
    for (const std::string& w : program.warnings()) {
      r.append(w);
      r.push_back('\n');
    }
    r.append(report);
    if (!write_text(dir / "recomp_report.txt", r, error)) return false;
  }

  if (stats) *stats = st;
  return true;
}

}  // namespace recomp
