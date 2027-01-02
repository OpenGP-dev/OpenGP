// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for gekkorecomp's inputs: decomp-toolkit symbol files, the TOML
// config, DOL parsing, identifier sanitising and the address header.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <filesystem>
#include <fstream>

#include "analysis.h"
#include "codegen.h"
#include "config.h"
#include "dol.h"
#include "symbols.h"
#include "test_temp.h"

using namespace recomp;

TEST_CASE("symbols.txt parsing") {
  const std::string text =
      "// comment line\n"
      "__start = .init:0x80003100; // type:function size:0x14C scope:global\n"
      "fn_80005678 = .text:0x80005678; // type:function size:0x40\n"
      "jumptable_80345678 = .data:0x80345678; // type:object size:0x28 scope:local\n"
      "lbl_80001234 = .text:0x80001234; // type:label scope:local\n"
      "\"name with space\" = .text:0x80001000; // type:function size:0x8 data:4byte\n"
      "_SDA_BASE_ = 0x80400000; // type:label\n"
      "\n";
  SymbolFile f;
  std::string err;
  REQUIRE_MESSAGE(f.parse(text, &err), err);
  REQUIRE(f.symbols.size() == 6);
  CHECK(f.symbols[0].name == "__start");
  CHECK(f.symbols[0].section == ".init");
  CHECK(f.symbols[0].address == 0x80003100u);
  CHECK(f.symbols[0].type == Symbol::Type::Function);
  CHECK(*f.symbols[0].size == 0x14Cu);
  CHECK(f.symbols[0].scope == "global");
  CHECK_FALSE(f.symbols[3].size.has_value());
  CHECK(f.symbols[3].type == Symbol::Type::Label);
  CHECK(f.symbols[4].name == "name with space");
  CHECK(f.symbols[4].attributes.at("data") == "4byte");
  CHECK(f.symbols[5].section.empty());
  CHECK(f.symbols[5].address == 0x80400000u);

  // Round trip.
  SymbolFile g;
  REQUIRE(g.parse(f.serialize(), &err));
  REQUIRE(g.symbols.size() == f.symbols.size());
  for (std::size_t i = 0; i < f.symbols.size(); ++i) {
    CHECK(g.symbols[i].name == f.symbols[i].name);
    CHECK(g.symbols[i].address == f.symbols[i].address);
    CHECK(g.symbols[i].size == f.symbols[i].size);
    CHECK(g.symbols[i].type == f.symbols[i].type);
  }

  SymbolFile bad;
  CHECK_FALSE(bad.parse("oops .text:0x80000000;\n", &err));
  CHECK(err == "line 1: expected '='");
  CHECK_FALSE(bad.parse("x = .text:0xZZ;\n", &err));
  CHECK(err == "line 1: bad address '.text:0xZZ'");
  CHECK_FALSE(bad.parse("\"unterminated = .text:0x10;\n", &err));
  CHECK(err == "line 1: unterminated quoted name");
  CHECK_FALSE(bad.parse("x = .text:0x10\n", &err));
  CHECK(err == "line 1: expected ';'");
  CHECK_FALSE(bad.parse("x = .text:0x10; // size:bad\n", &err));
  CHECK(err == "line 1: bad size 'bad'");
  CHECK_FALSE(bad.parse("x = 0x100000000;\n", &err));
  CHECK(err == "line 1: bad address '0x100000000'");
  CHECK_FALSE(bad.parse("x = 0x;\n", &err));
  CHECK(err == "line 1: bad address '0x'");

  // CRLF, indented comments, no trailing newline, valueless attributes, decimal numbers.
  SymbolFile crlf;
  const std::string crlf_text =
      "   // indented comment\r\n"
      "   \r\n"
      "  fn_a = .text:0X80001000; // type:function size:64 scope:local hidden align:4\r\n"
      "\"a=b;c\" = 1234; // type:object";
  REQUIRE_MESSAGE(crlf.parse(crlf_text, &err), err);
  REQUIRE(crlf.symbols.size() == 2);
  CHECK(crlf.symbols[0].name == "fn_a");
  CHECK(crlf.symbols[0].address == 0x80001000u);
  CHECK(*crlf.symbols[0].size == 64u);
  CHECK(crlf.symbols[0].scope == "local");
  CHECK(crlf.symbols[0].attributes.at("hidden").empty());
  CHECK(crlf.symbols[0].attributes.at("align") == "4");
  CHECK(crlf.symbols[1].name == "a=b;c");
  CHECK(crlf.symbols[1].address == 1234u);
  CHECK(crlf.symbols[1].section.empty());

  // load() error formatting on missing and malformed files.
  const auto dir = opengp_test::temp_dir("symbols_load");
  SymbolFile missing;
  CHECK_FALSE(missing.load((dir / "does_not_exist.txt").string(), &err));
  CHECK(err.starts_with("cannot open "));
  const auto bad_path = dir / "bad.txt";
  {
    std::ofstream out(bad_path, std::ios::binary);
    out << "good = .text:0x80001000;\nbad_line\n";
  }
  SymbolFile malformed;
  CHECK_FALSE(malformed.load(bad_path.string(), &err));
  CHECK(err == bad_path.string() + ": line 2: expected '='");
  std::filesystem::remove_all(dir);
}

TEST_CASE("parallel codegen produces deterministic output and preserves unchanged files") {
  DolBuilder b;
  // Build 40 small functions: li r3, N; blr
  std::vector<u8> text;
  std::string sym_text;
  for (u32 i = 0; i < 40; ++i) {
    const u32 pc = 0x80003100u + i * 8u;
    const u32 insn0 = gekko::encode(gekko::Op::addi, {3, 0, static_cast<gekko::s64>(i)});
    const u32 insn1 = 0x4E800020u;  // blr
    for (u32 w : {insn0, insn1}) {
      text.push_back(static_cast<u8>(w >> 24));
      text.push_back(static_cast<u8>(w >> 16));
      text.push_back(static_cast<u8>(w >> 8));
      text.push_back(static_cast<u8>(w));
    }
    char line[128];
    std::snprintf(line, sizeof(line), "fn_%u = .text:0x%08X; // type:function size:0x8\n", i, pc);
    sym_text += line;
  }
  b.add_text(0x80003100u, text);
  b.set_entry(0x80003100u);

  Dol dol;
  std::string err;
  REQUIRE_MESSAGE(dol.parse(b.build(), &err), err);
  SymbolFile symbols;
  REQUIRE_MESSAGE(symbols.parse(sym_text, &err), err);
  Config cfg;
  cfg.file_count = 16;
  Program prog;
  REQUIRE_MESSAGE(prog.build(dol, &symbols, cfg, &err), err);

  const auto dir1 = opengp_test::temp_dir("gen_par1");
  const auto dir2 = opengp_test::temp_dir("gen_par2");
  GenerateStats st1, st2, st3;
  REQUIRE_MESSAGE(generate(prog, dir1.string(), &st1, &err), err);
  REQUIRE_MESSAGE(generate(prog, dir2.string(), &st2, &err), err);
  // Incremental run over existing unchanged files.
  REQUIRE_MESSAGE(generate(prog, dir1.string(), &st3, &err), err);

  CHECK(st1.functions == 40u);
  CHECK(st1.instructions == 80u);
  CHECK(st2.functions == st1.functions);
  CHECK(st2.instructions == st1.instructions);
  CHECK(st3.functions == st1.functions);
  CHECK(st3.instructions == st1.instructions);

  auto read_all = [](const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  };
  for (const char* name : {"ppc_recomp_shared.h", "ppc_addresses.h", "ppc_func_mapping.cpp", "recomp_report.txt"}) {
    CHECK(read_all(dir1 / name) == read_all(dir2 / name));
  }
  for (u32 i = 0; i < cfg.file_count; ++i) {
    const std::string name = "ppc_recomp." + std::to_string(i) + ".cpp";
    CHECK(read_all(dir1 / name) == read_all(dir2 / name));
  }
  std::filesystem::remove_all(dir1);
  std::filesystem::remove_all(dir2);
}

TEST_CASE("recomp.toml parsing") {
  const auto dir = opengp_test::temp_dir("config");
  const auto path = dir / "recomp.toml";
  const std::string abs_symbols = (dir / "elsewhere" / "symbols.txt").string();
  {
    std::ofstream f(path);
    // TOML literal string ('...'): Windows paths contain backslashes.
    f << "[input]\ndol = \"main.dol\"\nsymbols = '" << abs_symbols << "'\n"
         "[output]\ndirectory = \"gen\"\nfile_count = 8\n"
         "[analysis]\nsda_base = 0x80400000\ninterrupt_checks = false\n"
         "[[function]]\naddress = 0x80003100\nsize = 0x40\nname = \"foo\"\n"
         "[[jump_table]]\nbctr = 0x80003120\ntable = 0x80300000\ncount = 5\n"
         "[[patch]]\naddress = 0x80003104\nvalue = 0x38600001\n"
         "[[hook]]\naddress = 0x80003108\nfunction = \"MyHook\"\nskip = true\nreturn = true\n";
  }
  Config c;
  std::string err;
  REQUIRE_MESSAGE(c.load(path.string(), &err), err);
  CHECK(c.dol_path == (dir / "main.dol").lexically_normal().string());
  CHECK(c.symbols_path == abs_symbols);
  CHECK(c.output_directory == "gen");
  CHECK(c.file_count == 8u);
  CHECK(c.sda_base == 0x80400000u);
  CHECK_FALSE(c.sda2_base.has_value());
  CHECK_FALSE(c.interrupt_checks);
  REQUIRE(c.functions.size() == 1);
  CHECK(c.functions[0].name == "foo");
  REQUIRE(c.jump_tables.size() == 1);
  CHECK(c.jump_tables[0].count == 5u);
  CHECK(c.patches.at(0x80003104) == 0x38600001u);
  CHECK(c.hooks.at(0x80003108).function == "MyHook");
  CHECK(c.hooks.at(0x80003108).skip);
  CHECK(c.hooks.at(0x80003108).return_after);

  {
    std::ofstream f(path);
    f << "[[patch]]\naddress = 0x80003104\n";  // missing value
  }
  Config bad;
  CHECK_FALSE(bad.load(path.string(), &err));
  CHECK(err.find("[[patch]]") != std::string::npos);
  std::filesystem::remove_all(dir);
}

TEST_CASE("DOL round trip") {
  DolBuilder b;
  b.add_text(0x80003100, {0x4E, 0x80, 0x00, 0x20});
  b.add_data(0x80200000, {1, 2, 3, 4, 5, 6, 7, 8});
  b.set_bss(0x80300000, 0x100);
  b.set_entry(0x80003100);
  Dol d;
  std::string err;
  REQUIRE_MESSAGE(d.parse(b.build(), &err), err);
  REQUIRE(d.sections().size() == 2);
  CHECK(d.entry_point() == 0x80003100u);
  CHECK(d.bss_size() == 0x100u);
  CHECK(d.is_text(0x80003100));
  CHECK_FALSE(d.is_text(0x80200000));
  u32 w = 0;
  CHECK(d.read_u32(0x80003100, &w));
  CHECK(w == 0x4E800020u);
  CHECK(d.read_u32(0x80200004, &w));
  CHECK(w == 0x05060708u);
  CHECK_FALSE(d.read_u32(0x80200006, &w));  // runs past the section

  Dol tiny;
  CHECK_FALSE(tiny.parse(std::vector<u8>(16), &err));
}

TEST_CASE("identifier sanitising") {
  CHECK(sanitize_identifier("OSReport", 0x80001000) == "OSReport");
  CHECK(sanitize_identifier("", 0x80001000) == "fn_80001000");
  CHECK(sanitize_identifier("@123", 0x80001000) == "_123");
  CHECK(sanitize_identifier("9lives", 0x80001000) == "_9lives");
  CHECK(sanitize_identifier("operator new", 0x80001000) == "operator_new");
  CHECK(sanitize_identifier("new", 0x80001000) == "new_80001000");
  CHECK(sanitize_identifier("main", 0x80001000) == "main_80001000");
  CHECK(sanitize_identifier("__ct__Q23foo3BarFv", 0x80002000) == "f_ct_Q23foo3BarFv_80002000");
  CHECK(sanitize_identifier("_Unwind", 0x80002000) == "f_Unwind_80002000");
  CHECK(sanitize_identifier("errno", 0x80002000) == "errno_80002000");  // a macro
}

TEST_CASE("address header") {
  DolBuilder b;
  const std::vector<u8> blr = {0x4E, 0x80, 0x00, 0x20};
  std::vector<u8> text;
  for (int i = 0; i < 3; ++i) text.insert(text.end(), blr.begin(), blr.end());
  b.add_text(0x80003100, text);
  b.add_data(0x80200000, std::vector<u8>(0x80));
  b.set_entry(0x80003100);
  Dol dol;
  std::string err;
  REQUIRE_MESSAGE(dol.parse(b.build(), &err), err);

  SymbolFile symbols;
  REQUIRE_MESSAGE(symbols.parse(
                      "OSReport = .text:0x80003100; // type:function size:0x4\n"
                      "Update__5clFooFv = .text:0x80003104; // type:function size:0x4\n"
                      "g_dup = .text:0x80003108; // type:function size:0x4\n"
                      "g_playerData = .data:0x80200000; // type:object size:0x10\n"
                      "lbl_80200010 = .data:0x80200010; // type:object size:0x4\n"
                      "lbl_80200014 = .data:0x80200018; // type:object size:0x4\n"
                      "jumptable_80200020 = .data:0x80200020; // type:object size:0x8\n"
                      "@123 = .data:0x80200028; // type:object size:0x4 scope:local\n"
                      "@etb_80200030 = .data:0x80200030; // type:object size:0x8 hidden\n"
                      "errno = .data:0x80200040; // type:object size:0x4\n"
                      "g_dup = .data:0x80200050; // type:object size:0x4\n"
                      "__vt__5clFoo = .data:0x80200060; // type:object size:0xC\n"
                      "gLabel = .data:0x80200070; // type:label\n",
                      &err),
                  err);
  Config config;
  Program program;
  REQUIRE_MESSAGE(program.build(dol, &symbols, config, &err), err);
  const std::string h = addresses_header(program);
  auto has = [&](const std::string& name, const std::string& value) {
    return h.find("constexpr std::uint32_t " + name + " = " + value + ";\n") != std::string::npos;
  };
  CHECK(h.find("namespace guest::addr {") != std::string::npos);
  // Functions, named as in the generated code.
  CHECK(has("OSReport", "0x80003100u"));
  CHECK(has("Update_5clFooFv_80003104", "0x80003104u"));
  CHECK(has("g_dup", "0x80003108u"));
  // Data with names of its own.
  CHECK(has("g_playerData", "0x80200000u"));
  CHECK(has("lbl_80200014", "0x80200018u"));  // not at the address it names
  CHECK(has("errno_80200040", "0x80200040u"));
  CHECK(has("g_dup_80200050", "0x80200050u"));  // a function has the name
  CHECK(has("f_vt_5clFoo_80200060", "0x80200060u"));
  // Placeholders and labels are left out.
  CHECK(h.find("lbl_80200010") == std::string::npos);
  CHECK(h.find("jumptable_") == std::string::npos);
  CHECK(h.find("_123") == std::string::npos);
  CHECK(h.find("etb") == std::string::npos);
  CHECK(h.find("gLabel") == std::string::npos);
}

TEST_CASE("address classification") {
  CHECK(classify_address(0x80001000) == AccessKind::Ram);
  CHECK(classify_address(0xC0001000) == AccessKind::Ram);
  CHECK(classify_address(0xE0000010) == AccessKind::Ram);
  CHECK(classify_address(0xCC003000) == AccessKind::Mmio);
  CHECK(classify_address(0xCC008000) == AccessKind::GatherPipe);
  CHECK(classify_address(0xCC008FFC) == AccessKind::GatherPipe);
  CHECK(classify_address(0x00001000) == AccessKind::Checked);
  CHECK(classify_address(0x90000000) == AccessKind::Checked);
}
