#include "benchmarks/production/strings.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>
#include <utf8proc.h>

#include "base/utf8.h"
#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"
#include "runtime/unicode_case_data.h"

namespace vela::benchmarks::production {

template <bool Counted>
class StringReference final {
 public:
  explicit StringReference(const Case& problem)
      : problem_(problem), points_(Utf8Length(problem.text)) {}
  std::int64_t Run() {
    const auto operation = problem_.string_operation;
    if (operation == StringOperation::Graphemes) {
      return Graphemes();
    }
    if (operation == StringOperation::CodePoints) {
      return Checksum(problem_.text, points_);
    }
    String result;
    if (operation == StringOperation::Interpolation) {
      result = "prefix_";
      result.append(problem_.text);
      result += "_suffix";
    } else if (operation == StringOperation::Lower || operation == StringOperation::Upper) {
      result = ConvertCase();
    } else if (operation == StringOperation::GraphemeSlice) {
      std::size_t first = 0;
      std::size_t last = 0;
      WalkClusters(
          [&](std::size_t index, ClusterRange range) {
            if (std::cmp_equal(index, problem_.size)) {
              first = range.start;
            }
            if (index + 1 == static_cast<std::size_t>(problem_.size * 2)) {
              last = range.end;
            }
          },
          static_cast<std::size_t>(problem_.size * 2));
      result.assign(problem_.text.substr(first, last - first));
    } else {
      result = Construct();
    }
    return Checksum(result, Utf8Length(result));
  }

 private:
  using String = std::basic_string<char, std::char_traits<char>, Allocator<char, Counted>>;
  struct ClusterRange final {
    std::size_t start;
    std::size_t end;
  };
  [[nodiscard]] String Construct() const {
    const auto operation = problem_.string_operation;
    const auto unit =
        problem_.text.substr(0, problem_.text.size() / static_cast<std::size_t>(problem_.size));
    String builder;
    if (operation == StringOperation::Join) {
      builder.reserve(problem_.text.size() + static_cast<std::size_t>(problem_.size) - 1);
    }
    for (std::int64_t index = 0; index < problem_.size; ++index) {
      if (operation == StringOperation::Join && index != 0) {
        builder += '|';
      }
      builder.append(unit);
    }
    if (operation == StringOperation::Builder) {
      return String(builder);
    }
    return builder;
  }
  static std::int64_t Checksum(std::string_view text, std::size_t length) {
    std::vector<std::int64_t, Allocator<std::int64_t, Counted>> points;
    points.reserve(length);
    auto remaining = text;
    while (!remaining.empty()) {
      const auto point = DecodeUtf8Prefix(remaining);
      points.push_back(point.value);
      remaining.remove_prefix(point.width);
    }
    auto total = static_cast<std::int64_t>(text.size()) + static_cast<std::int64_t>(points.size());
    for (std::size_t index = 0; index < points.size(); ++index) {
      total += (static_cast<std::int64_t>(index) + 1) * points[index];
    }
    return total;
  }
  template <class Visitor>
  void WalkClusters(Visitor visitor,
                    std::size_t limit = std::numeric_limits<std::size_t>::max()) const {
    auto remaining = problem_.text;
    std::size_t start = 0;
    std::size_t offset = 0;
    std::size_t index = 0;
    utf8proc_int32_t previous = 0;
    utf8proc_int32_t state = 0;
    while (!remaining.empty()) {
      const auto decoded = DecodeUtf8Prefix(remaining);
      const auto point = static_cast<utf8proc_int32_t>(decoded.value);
      if (offset != 0 && utf8proc_grapheme_break_stateful(previous, point, &state)) {
        visitor(index++, ClusterRange{.start = start, .end = offset});
        start = offset;
        if (index == limit) {
          return;
        }
      }
      previous = point;
      offset += decoded.width;
      remaining.remove_prefix(decoded.width);
    }
    if (offset != 0 && index < limit) {
      visitor(index, ClusterRange{.start = start, .end = offset});
    }
  }
  [[nodiscard]] std::int64_t Graphemes() const {
    std::vector<String, Allocator<String, Counted>> clusters;
    WalkClusters([&](std::size_t, ClusterRange range) {
      clusters.emplace_back(problem_.text.substr(range.start, range.end - range.start));
    });
    auto total = static_cast<std::int64_t>(clusters.size());
    for (std::size_t index = 0; index < clusters.size(); ++index) {
      const auto& value = clusters[index];
      total += static_cast<std::int64_t>((index + 1) * (value.size() + Utf8Length(value)));
    }
    return total;
  }
  static bool HasProperty(std::int32_t point,
                          std::span<const runtime::internal::CaseRange> ranges) {
    const auto found =
        std::ranges::lower_bound(ranges, point, {}, &runtime::internal::CaseRange::last);
    return found != ranges.end() && point >= found->first;
  }
  static bool HasFollowingCased(std::string_view remaining) {
    while (!remaining.empty()) {
      const auto point = DecodeUtf8Prefix(remaining);
      remaining.remove_prefix(point.width);
      const auto value = static_cast<std::int32_t>(point.value);
      if (!HasProperty(value, runtime::internal::kCaseIgnorableRanges)) {
        return HasProperty(value, runtime::internal::kCasedRanges);
      }
    }
    return false;
  }
  [[nodiscard]] String ConvertCase() const {
    String result;
    auto remaining = problem_.text;
    bool preceding_cased = false;
    const bool lower = problem_.string_operation == StringOperation::Lower;
    while (!remaining.empty()) {
      const auto decoded = DecodeUtf8Prefix(remaining);
      remaining.remove_prefix(decoded.width);
      const auto point = static_cast<std::int32_t>(decoded.value);
      std::array<std::int32_t, 1> simple{lower ? utf8proc_tolower(point) : utf8proc_toupper(point)};
      std::span<const std::int32_t> mapping(simple);
      const auto mappings = std::span(runtime::internal::kFullCaseMappings);
      const auto found =
          std::ranges::lower_bound(mappings, point, {}, &runtime::internal::CaseMapping::point);
      if (found != mappings.end() && found->point == point) {
        mapping = lower ? std::span(found->lower).first(found->lower_size)
                        : std::span(found->upper).first(found->upper_size);
      }
      constexpr std::int32_t kCapitalSigma = 0x3a3;
      constexpr std::int32_t kFinalSigma = 0x3c2;
      if (lower && point == kCapitalSigma && preceding_cased && !HasFollowingCased(remaining)) {
        simple[0] = kFinalSigma;
        mapping = simple;
      }
      for (const auto output : mapping) {
        std::array<char, 4> bytes{};
        const auto length = EncodeUtf8(static_cast<std::uint32_t>(output), bytes);
        result.append(bytes.data(), length);
      }
      if (!HasProperty(point, runtime::internal::kCaseIgnorableRanges)) {
        preceding_cased = HasProperty(point, runtime::internal::kCasedRanges);
      }
    }
    return result;
  }
  Case problem_;
  std::size_t points_;
};

void RunStrings(benchmark::State& state, const Case& problem, const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    StringReference<true> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    StringReference<false> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}
}
