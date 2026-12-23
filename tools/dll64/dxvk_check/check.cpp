// Host check: run dxvk's own DXBC -> SPIR-V translator (android/app/jni/dxvk,
// the version the port ships) on a DXBC blob and write the SPIR-V, so it can be
// validated with spirv-val. DxvkShader is replaced by fake_shader.cpp, which only
// keeps the code; nothing else of the dxvk core is linked.
#include "dxbc_module.h"
#include "dxbc_reader.h"
#include <cstdio>
#include <vector>
using namespace dxvk;
namespace dxvk { extern SpirvCodeBuffer g_last_code; }
int main(int argc, char **argv) {
  if (argc < 3) return 2;
  FILE *f = fopen(argv[1], "rb"); std::vector<char> b(1 << 20);
  size_t n = fread(b.data(), 1, b.size(), f); fclose(f);
  try {
    DxbcReader reader(b.data(), n);
    DxbcModule module(reader);
    DxbcModuleInfo info = {};
    info.options = DxbcOptions();
    info.xfb = nullptr;
    Rc<DxvkShader> sh = module.compile(info, argv[1]);
    FILE *o = fopen(argv[2], "wb");
    fwrite(g_last_code.data(), 1, g_last_code.size(), o); fclose(o);
    printf("%s: %zu bytes of SPIR-V\n", argv[1], g_last_code.size());
  } catch (const DxvkError &e) { printf("dxvk error: %s\n", e.message().c_str()); return 1; }
  return 0;
}
