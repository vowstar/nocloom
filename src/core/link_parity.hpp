#pragma once
#include <nocloom/definition.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Link parity (docs/link-parity.md). A link fragment (width_adapter.hpp fragment_fields) splits
// into a header, every control field in travel order, and a payload of 4-byte lanes: lane k holds
// data<k>, its data user bits data_user<k> and its byte enables be<k>. The header takes one odd
// parity bit and each lane one. Valid, ready and the inherited level sideband carry no parity.
namespace nocloom::detail {
// The bytes of one payload lane.
inline constexpr unsigned parity_lane_bytes = 4;
// The lane of a payload field, or none for a header field.
inline std::optional<unsigned> payload_lane(const std::string &field) {
  for (const std::string stem : {"data_user", "data", "be"})
    if (field.size() > stem.size() && field.starts_with(stem) &&
        field.find_first_not_of("0123456789", stem.size()) == std::string::npos)
      return static_cast<unsigned>(std::stoul(field.substr(stem.size())));
  if (const std::string stem = "granules";
      field.size() > stem.size() && field.starts_with(stem) &&
      field.find_first_not_of("0123456789", stem.size()) == std::string::npos)
    return static_cast<unsigned>(std::stoul(field.substr(stem.size()))) * 4U;
  return std::nullopt;
}
// The parity fields that follow the fragment fields of a word of word_bytes on a link: the
// header bit, the count bit on a link that carries decode miss answers (decode_packet.hpp), then
// one payload bit per lane (lane 0 in bit 0), each when protected. The count bit covers the low
// bits of every lane, where a miss answer holds its beat count.
inline std::vector<std::pair<std::string, unsigned>>
link_parity_fields(const LinkParity &parity, unsigned word_bytes, bool miss_answers) {
  std::vector<std::pair<std::string, unsigned>> fields;
  if (parity.header)
    fields.emplace_back("header_parity", 1);
  if (parity.header && miss_answers)
    fields.emplace_back("count_parity", 1);
  if (parity.payload && word_bytes >= parity_lane_bytes)
    fields.emplace_back("payload_parity", word_bytes / parity_lane_bytes);
  return fields;
}
} // namespace nocloom::detail
