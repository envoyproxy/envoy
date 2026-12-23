#pragma once

#include <memory>
#include <string>
#include <vector>

#include "source/extensions/dynamic_modules/dynamic_modules.h"

#include "test/test_common/status_utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

/**
 * A Go or C++ test module with a pending_task filter or sink, which schedules tasks that hold the
 * scheduler or the object that holds it. Destroying the owner of the scheduler must release the
 * tasks and what they hold, and delete the scheduler that Envoy created for the module. The test
 * must drop what its dispatchers are posted, as if the owner was destroyed before its thread got to
 * it.
 */
class PendingTaskModule {
public:
  explicit PendingTaskModule(const std::string& path) : path_(path), module_(load()) {}

  DynamicModulePtr load() const {
    auto module = newDynamicModule(path_, false);
    EXPECT_OK(module);
    return std::move(module.value());
  }

  /**
   * Runs what a filter left for after its destruction, then expects that one more object that
   * scheduled tasks was released, along with the scheduler that Envoy created for it. A Go module
   * still holds its side of the scheduler, so the object is released only if the SDK closed it.
   * @param target the scheduler target of the object, which only Envoy's scheduler still holds. It
   * is empty for a config that was not created, since the test never gets that one.
   */
  void expectReleased(absl::string_view what, const std::weak_ptr<void>& target) const {
    const auto take =
        module_->getFunctionPointer<bool (*)(uint32_t)>("dynamic_module_test_take_released_owners");
    ASSERT_OK(take);
    EXPECT_TRUE((*take.value())(1))
        << "the scheduler still holds the " << what << ", or dropped a task after it was destroyed";
    EXPECT_TRUE(target.expired()) << "Envoy's scheduler leaked with the " << what;
  }

  /**
   * Destroys a filter and then its config in every mode of the module.
   * @param new_config creates a config from a loaded module and the mode to configure.
   * @param run_filter creates a filter of the config, runs its first hook and destroys it, and
   *                   returns its scheduler target.
   */
  template <class NewConfig, class RunFilter>
  void expectFiltersReleased(const std::string& language, NewConfig new_config,
                             RunFilter run_filter) const {
    std::vector<std::string> modes{"before_destroy", "in_destroy", "after_destroy",
                                   "throw_in_destroy", "no_filter"};
    if (language == "cpp") {
      modes.push_back("in_destructor");
    }
    for (const std::string& mode : modes) {
      SCOPED_TRACE(mode);
      auto config = new_config(load(), mode);
      ASSERT_OK(config);
      const std::weak_ptr<void> filter_target = run_filter(config.value(), mode);
      expectReleased("filter", filter_target);
      const std::weak_ptr<void> config_target = config.value()->scheduler_target_;
      config.value().reset();
      expectReleased("config", config_target);
    }
    EXPECT_FALSE(new_config(load(), "no_config").ok());
    expectReleased("failed config", {});
  }

private:
  const std::string path_;
  // Keeps the module loaded, since its count is read after the config is gone.
  const DynamicModulePtr module_;
};

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
