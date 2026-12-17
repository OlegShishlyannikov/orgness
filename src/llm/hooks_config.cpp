#include "llm/global_config.hpp"
#include "util/hooks.hpp"

namespace orgness::util {

std::vector<HookSpec> ParseHooksFromConfig(const llm::GlobalConfig& cfg) {
  std::vector<HookSpec> out;
  out.reserve(cfg.hooks.size());
  for (const auto& entry : cfg.hooks) {
    if (auto spec = ParseHookSpec(entry.name, entry.properties)) {
      out.push_back(std::move(*spec));
    }
  }
  return out;
}

}  // namespace orgness::util
