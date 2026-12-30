#pragma once

#include <memory>
#include <utility>

#include "envoy/common/pure.h"
#include "envoy/singleton/instance.h"

namespace Envoy {
namespace Singleton {
class Manager;
} // namespace Singleton

namespace Network {

class HotRestartDrainTracker : public Singleton::Instance {
public:
  class Scope {
  public:
    explicit Scope(std::shared_ptr<HotRestartDrainTracker> tracker) : tracker_(std::move(tracker)) {
      tracker_->incPendingWork();
    }
    ~Scope() { tracker_->decPendingWork(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

  private:
    const std::shared_ptr<HotRestartDrainTracker> tracker_;
  };

  static std::shared_ptr<HotRestartDrainTracker> get(Singleton::Manager& manager);
  virtual bool hasPendingWork() const PURE;

protected:
  virtual void incPendingWork() PURE;
  virtual void decPendingWork() PURE;
};

} // namespace Network
} // namespace Envoy
