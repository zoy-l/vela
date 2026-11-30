#include "benchmarks/production/strings.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include <benchmark/benchmark.h>

#include "base/utf8.h"
#include "benchmarks/production/allocation.h"
#include "benchmarks/production/checksum.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {
namespace {

template <bool Counted>
class StringReference final {
 public:
  explicit StringReference(const Case& problem)
      : fragment_(problem.fragment),
        count_(static_cast<std::size_t>(problem.size)),
        points_(count_ * Utf8Length(fragment_)) {}

  [[nodiscard]] std::int64_t Run() const {
    const auto result = Construct();
    std::vector<std::int64_t, Allocator<std::int64_t, Counted>> points;
    points.reserve(points_);
    ForEachUtf8CodePoint(
        result, [&](std::uint32_t point) { points.push_back(static_cast<std::int64_t>(point)); });
    const auto point_count = points.size();
    return RankedChecksum(points, static_cast<std::int64_t>(result.size() + point_count));
  }

 private:
  using String = CountedString<Counted>;

  [[nodiscard]] String Construct() const {
    String result;
    for (std::size_t index = 0; index < count_; ++index) {
      result.append(fragment_);
    }
    return result;
  }

  std::string_view fragment_;
  std::size_t count_;
  std::size_t points_;
};

}  // namespace

void RunStrings(benchmark::State& state, const Case& problem, const Options& options) {
  MeasureReference<StringReference>(state, problem, options);
}

}  // namespace vela::benchmarks::production
