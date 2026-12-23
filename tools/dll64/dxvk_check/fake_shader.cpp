// Minimal DxvkShader for the host DXBC check: keeps the SPIR-V the translator made.
#include <cstdlib>
#include "dxvk_shader.h"
#include "dxbc_options.h"
namespace dxvk {
  SpirvCodeBuffer g_last_code;
  DxvkShader::DxvkShader(VkShaderStageFlagBits stage, uint32_t slotCount, const DxvkResourceSlot *slotInfos,
                         const DxvkInterfaceSlots &iface, SpirvCodeBuffer code, const DxvkShaderOptions &options,
                         DxvkShaderConstData &&constData)
  : m_stage(stage), m_code(code), m_interface(iface), m_options(options), m_constData(std::move(constData)) {
    g_last_code = code;
  }
  DxvkShader::~DxvkShader() { }
  DxbcOptions::DxbcOptions() { }
  DxvkShaderConstData::DxvkShaderConstData() { }
  DxvkShaderConstData::~DxvkShaderConstData() { delete[] m_data; }
}
namespace dxvk {
  DxvkShaderConstData::DxvkShaderConstData(size_t dwordCount, const uint32_t *dwordArray)
  : m_size(dwordCount), m_data(new uint32_t[dwordCount]) { for (size_t i = 0; i < dwordCount; i++) m_data[i] = dwordArray[i]; }
  DxvkShaderConstData::DxvkShaderConstData(DxvkShaderConstData &&o) : m_size(o.m_size), m_data(o.m_data) { o.m_size = 0; o.m_data = nullptr; }
  DxvkShaderConstData &DxvkShaderConstData::operator=(DxvkShaderConstData &&o) {
    if (this != &o) { delete[] m_data; m_size = o.m_size; m_data = o.m_data; o.m_size = 0; o.m_data = nullptr; } return *this; }
  DxvkShaderKey::DxvkShaderKey() { }
  Logger Logger::s_instance("dxbc_check.log");
  namespace env {
    std::string getExePath() { return "dxbc_check"; }
    std::string getExeBaseName() { return "dxbc_check"; }
    std::string getEnvVar(const char *n) { const char *v = getenv(n); return v ? v : ""; }
  }
}
