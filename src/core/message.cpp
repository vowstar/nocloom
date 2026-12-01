#include "message.hpp"
#include "atomic.hpp"

#include <bit>

namespace nocloom::detail {
unsigned burst_count_bits(unsigned data_bits) {
  const auto bits = static_cast<unsigned>(std::bit_width(data_bits / 8));
  return bits > 6 ? bits : 6;
}

std::vector<std::pair<std::string, unsigned>>
burst_request_fields(unsigned data_bits, BurstProfile profile, unsigned source_bits) {
  std::vector<std::pair<std::string, unsigned>> fields;
  fields.emplace_back("address", profile.address_bits);
  fields.emplace_back("write", 1);
  fields.emplace_back("protection", 3);
  fields.emplace_back("length", profile.packet_len_bits);
  fields.emplace_back("size", 3);
  fields.emplace_back("burst", 2);
  fields.emplace_back("cache", 4);
  if (profile.exclusive)
    fields.emplace_back("lock", 1);
  if (profile.memory_tags)
    fields.emplace_back("tag_op", 2);
  if (profile.atomic)
    fields.emplace_back("atomic", atomic_code_bits);
  if (profile.user_bits)
    fields.emplace_back("user", profile.user_bits);
  if (profile.record_bits)
    fields.emplace_back("record", profile.record_bits);
  if (profile.audit_bits)
    fields.emplace_back("audit", profile.audit_bits);
  if (profile.start_offset_bits)
    fields.emplace_back("start_offset", profile.start_offset_bits);
  else if (profile.start_address)
    fields.emplace_back("start_address", profile.address_bits);
  if (profile.tag_bits)
    fields.emplace_back("tag", profile.tag_bits);
  if (profile.pair_tag_bits)
    fields.emplace_back("pair_tag", profile.pair_tag_bits);
  if (profile.id_bits)
    fields.emplace_back("id", profile.id_bits);
  if (source_bits)
    fields.emplace_back("source", source_bits);
  if (profile.path_bits)
    fields.emplace_back("path", profile.path_bits);
  if (profile.level_bits)
    fields.emplace_back("level", profile.level_bits);
  if (profile.target_bits)
    fields.emplace_back("target", profile.target_bits);
  if (profile.upgrade)
    fields.emplace_back("upgrade", 1);
  fields.emplace_back("count", burst_count_bits(data_bits));
  fields.emplace_back("ends", 1);
  fields.emplace_back("wrap_end", 1);
  fields.emplace_back("error", 1);
  fields.emplace_back("first", 1);
  fields.emplace_back("last", 1);
  fields.emplace_back("data", data_bits);
  if (profile.data_user_bits_per_byte)
    fields.emplace_back("data_user", data_bits / 8 * profile.data_user_bits_per_byte);
  fields.emplace_back("be", data_bits / 8);
  if (profile.memory_tags)
    fields.emplace_back("granules", tag_granules_width(data_bits / 8, false));
  return fields;
}

std::vector<std::pair<std::string, unsigned>>
burst_response_fields(unsigned data_bits, BurstProfile profile, unsigned source_bits) {
  std::vector<std::pair<std::string, unsigned>> fields;
  fields.emplace_back("address", profile.address_bits);
  fields.emplace_back("result", profile.result_bits);
  if (profile.exclusive)
    fields.emplace_back("exclusive_okay", 1);
  if (profile.tag_match)
    fields.emplace_back("tag_match", 2);
  if (profile.response_user_bits)
    fields.emplace_back("user", profile.response_user_bits);
  if (profile.tag_bits)
    fields.emplace_back("tag", profile.tag_bits);
  if (profile.id_bits)
    fields.emplace_back("id", profile.id_bits);
  if (source_bits)
    fields.emplace_back("source", source_bits);
  if (profile.path_bits)
    fields.emplace_back("path", profile.path_bits);
  if (profile.response_level_bits)
    fields.emplace_back("level", profile.response_level_bits);
  fields.emplace_back("count", burst_count_bits(data_bits));
  fields.emplace_back("error", 1);
  fields.emplace_back("first", 1);
  fields.emplace_back("last", 1);
  fields.emplace_back("data", data_bits);
  if (profile.data_user_bits_per_byte)
    fields.emplace_back("data_user", data_bits / 8 * profile.data_user_bits_per_byte);
  if (profile.memory_tags)
    fields.emplace_back("granules", tag_granules_width(data_bits / 8, true));
  return fields;
}

} // namespace nocloom::detail
