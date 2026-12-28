#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "change_planner/core/canonical.hpp"
#include "tests/support/test_framework.hpp"

namespace {

struct WideElement {
  std::array<std::byte, std::size_t{128} * 1024> content{};
};

WideElement refuse_element(cplan::CanonicalDecoder& in) {
  in.fail(cplan::ErrorCode::malformed_input, "no such element");
  return WideElement{};
}

}  // namespace

// The header promises that a corrupt length cannot drive an enormous allocation.
// A count that fits the payload byte for byte still reserved the full size of
// every element: a terabyte here, before the first element was looked at.
CPLAN_TEST(contract, a_declared_count_does_not_reserve_more_than_the_payload) {
  constexpr std::uint32_t kDeclared = 8000000;
  std::vector<std::byte> payload(std::size_t{8} * 1024 * 1024);
  for (std::size_t i = 0; i < 4; ++i) {
    payload[i] = static_cast<std::byte>((kDeclared >> (8 * i)) & 0xFFu);
  }
  cplan::CanonicalLimits limits;
  limits.max_elements = std::size_t{16} * 1024 * 1024;
  cplan::CanonicalDecoder decoder(payload, limits);
  const std::vector<WideElement> decoded =
      cplan::decode_list<WideElement>(decoder, 1, refuse_element);
  CPLAN_CHECK(decoded.empty());
  CPLAN_CHECK_EQ(decoder.error(), cplan::ErrorCode::malformed_input);
}

// Control: passes on the released code as well.
CPLAN_TEST(contract, a_list_longer_than_its_reservation_is_complete) {
  std::vector<std::uint64_t> values;
  for (std::uint64_t i = 0; i < 5000; ++i) {
    values.push_back(i * 7);
  }
  cplan::CanonicalEncoder encoder;
  cplan::encode_sequence(encoder, values);
  cplan::CanonicalDecoder decoder(encoder.data());
  CPLAN_CHECK(cplan::decode_sequence<std::uint64_t>(decoder, 8) == values);
  CPLAN_CHECK(decoder.ok());
  CPLAN_CHECK(decoder.at_end());
}
