// SPDX-License-Identifier: GPL-3.0-or-later
//
// A build tool (Windows): compiles one of the renderer's shaders, converted to
// HLSL by SPIRV-Cross, to DXBC (shader model 5.1) for SDL's Direct3D 12
// backend. It uses the shader compiler that comes with Windows
// (d3dcompiler_47.dll, the compiler fxc.exe uses), so the build needs no
// Windows SDK tools.
//
//   opengp_compile_dxbc vs|ps <input.hlsl> <output.dxbc>

#include <windows.h>

#include <d3dcompiler.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
  const std::string stage = argc == 4 ? argv[1] : "";
  if (stage != "vs" && stage != "ps") {
    std::fprintf(stderr, "usage: opengp_compile_dxbc vs|ps <input.hlsl> <output.dxbc>\n");
    return 2;
  }
  std::ifstream in(argv[2], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "opengp_compile_dxbc: cannot read %s\n", argv[2]);
    return 1;
  }
  const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  // (Through void (*)(), which any function pointer converts from without a
  // -Wcast-function-type warning.)
  HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
  const auto compile = dll ? reinterpret_cast<decltype(&D3DCompile)>(
                                 reinterpret_cast<void (*)()>(GetProcAddress(dll, "D3DCompile")))
                           : nullptr;
  if (!compile) {
    std::fprintf(stderr, "opengp_compile_dxbc: d3dcompiler_47.dll (D3DCompile) not found\n");
    return 1;
  }

  // SPIRV-Cross names the entry point main.
  const std::string target = stage + "_5_1";
  ID3DBlob* code = nullptr;
  ID3DBlob* messages = nullptr;
  const HRESULT result = compile(source.data(), source.size(), argv[2], nullptr, nullptr, "main", target.c_str(),
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
  if (messages) {  // errors, or warnings
    std::fwrite(messages->GetBufferPointer(), 1, messages->GetBufferSize(), stderr);
    messages->Release();
  }
  if (FAILED(result) || !code) {
    std::fprintf(stderr, "opengp_compile_dxbc: compiling %s failed (0x%08lX)\n", argv[2],
                 static_cast<unsigned long>(result));
    return 1;
  }
  std::ofstream out(argv[3], std::ios::binary);
  out.write(static_cast<const char*>(code->GetBufferPointer()), static_cast<std::streamsize>(code->GetBufferSize()));
  code->Release();
  if (!out) {
    std::fprintf(stderr, "opengp_compile_dxbc: cannot write %s\n", argv[3]);
    return 1;
  }
  return 0;
}
