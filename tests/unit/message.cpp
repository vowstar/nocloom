#include "core/message.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <utility>

TEST_CASE("Burst occupancy can encode every admitted full beat", "[message]") {
  using namespace nocloom::detail;
  for (unsigned data : {32U, 64U, 128U, 256U, 512U, 1024U}) {
    const unsigned expected = data == 1024 ? 8 : data == 512 ? 7 : 6;
    CHECK(burst_count_bits(data) == expected);
    for (const auto &fields : {burst_request_fields(data, {4, 8, true, 40}, 2),
                               burst_response_fields(data, {4, 8, true, 40}, 2)}) {
      const auto it =
          std::ranges::find(fields, std::string("count"), &std::pair<std::string, unsigned>::first);
      REQUIRE(it != fields.end());
      CHECK(it->second == expected);
      CHECK((1U << expected) > data / 8);
    }
  }
}
