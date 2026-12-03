#pragma once
#include "vk_context.hpp"
namespace nrtest {
struct ProbeResult {bool portable=false;bool rdna3_layout=false;std::string json;std::string failure_summary;};
ProbeResult run_probes(Context& context,const std::filesystem::path& shaders);
}
