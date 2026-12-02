#pragma once

#include <string>
#include <string_view>

namespace vela::tooling {

struct ParameterPresentation final {
  bool rest = false;
  bool optional = false;
  std::string_view default_value;
};

inline std::string FormatParameter(std::string_view name,
                                   std::string_view type,
                                   ParameterPresentation presentation) {
  std::string text;
  if (presentation.rest) {
    text += "...";
  }
  text += name;
  if (presentation.optional) {
    text += '?';
  }
  text += ": ";
  text += type;
  if (!presentation.default_value.empty()) {
    text += " = ";
    text += presentation.default_value;
  }
  return text;
}

class ParameterList final {
 public:
  void Add(std::string_view parameter) {
    if (text_.size() > 1) {
      text_ += ", ";
    }
    text_ += parameter;
  }

  void Add(std::string_view name, std::string_view type, ParameterPresentation presentation) {
    Add(FormatParameter(name, type, presentation));
  }

  [[nodiscard]] std::string ToString() const { return text_ + ')'; }

 private:
  std::string text_ = "(";
};

}  // namespace vela::tooling
