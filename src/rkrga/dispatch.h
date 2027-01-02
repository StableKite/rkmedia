// Shared by the filter and the public rga_blit entry point.
#pragma once

#include "rga_filter.h"
#include <cerrno>

namespace easymedia {
namespace rga {

// Only a capability check can select another provider. Once execution begins
// the destination may have been modified, even on a driver error.
template <class Hardware, class Software>
int Dispatch(int capability, bool execute, RgaBackend &backend,
             Hardware hardware, Software software) {
  backend = RgaBackend::Unselected;
  if (!capability) {
    backend = RgaBackend::Hardware;
    return execute ? hardware() : 0;
  }
  if (capability != -ENODEV && capability != -ENOTSUP)
    return capability;
  const int status = software(false);
  if (status)
    return status;
  backend = RgaBackend::Emulator;
  return execute ? software(true) : 0;
}

} // namespace rga
} // namespace easymedia
