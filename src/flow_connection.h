#pragma once

#include "flow.h"

namespace easymedia {

// The C channel counters must track actual edges. The public C++ add
// remains idempotent and RemoveDownFlow still removes every matching slot.
struct FlowConnection {
  enum Result { Invalid, Unchanged, Changed };
  static Result Update(Flow &source, std::shared_ptr<Flow> sink,
                       int output, int input, bool add);
  // Only for channel teardown, outside the channel lock and its callback.
  static void DisconnectOutput(Flow &flow);
};

} // namespace easymedia
