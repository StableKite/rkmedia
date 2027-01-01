#include "check.h"
#include "encoder.h"
#include "flow.h"
#include "media_reflector.h"

#include <atomic>
#include <cstring>

namespace easymedia {

class RuleProbe : public Flow {
public:
  explicit RuleProbe(const char *) {
    // Product construction may query the same registry.
    CHECK(REFLECTOR(Flow)::IsMatch(GetFlowName(), Rules()));
  }
  static const char *GetFlowName() { return "!rule_probe"; }
  static const char *Rules() {
    return "input_data_type=image:bgr888,image:nv12\n"
           "output_data_type=video:h264\n";
  }
};

DEFINE_FLOW_FACTORY(RuleProbe, Flow)
const char *FACTORY(RuleProbe)::ExpectedInputDataType() {
  return "image:yuv420p\nimage:nv12\nimage:rgb565\n";
}
const char *FACTORY(RuleProbe)::OutPutDataType() {
  return "video:h264\nvideo:h265\n";
}

} // namespace easymedia

using namespace easymedia;

static void TestRegistry() {
  const char *id = RuleProbe::GetFlowName();
  const char *args = RuleProbe::Rules();
  std::atomic<int> ready{0};
  std::list<std::string> cache;
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i) {
    threads.emplace_back([&, i] {
      ++ready;
      while (ready != 6)
        std::this_thread::yield();
      for (int j = 0; j < 80; ++j) {
        CHECK(has_intersection("a,b", "b\nc", &cache));
        CHECK(!has_intersection("ab", "b\nc", &cache));
        CHECK(FlowReflector::IsMatch(id, args));
        CHECK(!FlowReflector::IsMatch(id, "input_data_type=image:nv12\n"));
        CHECK(!FlowReflector::IsMatch(id, "input_data_type=image:nv1\n"
                                          "output_data_type=video:h264\n"));
        CHECK(!strcmp(FlowReflector::FindFirstMatchIdentifier(args), id));
        if (i == 0) {
          std::string alias = "test_" + std::to_string(j);
          FlowReflector::RegisterFactory(alias, &RuleProbeFactory::Instance());
          CHECK(FlowReflector::IsMatch(alias.c_str(), args));
        }
        CHECK(FlowReflector::Create<Flow>(id));
      }
    });
  }
  for (auto &t : threads)
    t.join();
  CHECK(cache == std::list<std::string>({"b", "c"}));
  CHECK(!FlowReflector::IsMatch(nullptr, args));
  CHECK(!FlowReflector::IsMatch(id, nullptr));
  CHECK(!FlowReflector::Create<Flow>(nullptr));
  FlowReflector::RegisterFactory("absent", nullptr);
  CHECK(!FlowReflector::IsMatch("absent", args));
  Flow::RegisterFactory(nullptr);
  CHECK(!Flow::Compatible(nullptr));
  CHECK(has_intersection("a,b", "b\nc", nullptr));
  CHECK(!has_intersection("abc", "ab\nbc", nullptr));
  CHECK(has_intersection("abc", nullptr, nullptr));
}

static void TestParameterCopy() {
  ParameterBuffer value;
  value.SetValue(57);
  ParameterBuffer number = value;
  CHECK(number.GetValue() == 57 && !number.GetPtr());
  ParameterBuffer original(24);
  CHECK(original.GetPtr());
  memset(original.GetPtr(), 7, original.GetSize());
  ParameterBuffer copy(original);
  CHECK(copy.GetPtr() && copy.GetPtr() != original.GetPtr());
  CHECK(!memcmp(copy.GetPtr(), original.GetPtr(), 24));
  number = copy;
  CHECK(number.GetSize() == 24 && number.GetPtr() != copy.GetPtr());
  const void *payload = copy.GetPtr();
  ParameterBuffer moved(std::move(copy));
  CHECK(moved.GetPtr() == payload);
  copy = value;
  CHECK(!copy.GetPtr() && copy.GetValue() == 57);
  original = std::move(moved);
  CHECK(original.GetPtr() == payload && !memcmp(payload, number.GetPtr(), 24));
  moved = value;
  CHECK(!moved.GetPtr() && moved.GetValue() == 57);
  auto ptr = malloc(sizeof(int));
  CHECK(ptr);
  memset(ptr, 0, sizeof(int));
  original.SetPtr(ptr, sizeof(int));
  number = original;
  CHECK(number.GetPtr() && number.GetPtr() != ptr);
}

int main() {
  TestRegistry();
  TestParameterCopy();
}
