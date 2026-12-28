#include <cstdint>
#include <limits>
#include <string>

#include "change_planner/core/json.hpp"
#include "change_planner/core/utf8.hpp"
#include "tests/support/test_framework.hpp"

// As a double the largest integer rounds up to 2^63 (2^64), which no longer fits.
// Converting it anyway returned the smallest integer instead of the fallback.
CPLAN_TEST(contract, numbers_beyond_the_integer_range_give_the_fallback) {
  const cplan::JsonValue signed_edge = cplan::JsonValue::make_real(9223372036854775808.0);
  CPLAN_CHECK_EQ(signed_edge.as_int64(-7), std::int64_t{-7});
  const cplan::JsonValue unsigned_edge = cplan::JsonValue::make_real(18446744073709551616.0);
  CPLAN_CHECK_EQ(unsigned_edge.as_uint64(7), std::uint64_t{7});

  // The largest doubles that do fit are converted.
  CPLAN_CHECK_EQ(cplan::JsonValue::make_real(9223372036854774784.0).as_int64(-7),
                 std::int64_t{9223372036854774784});
  CPLAN_CHECK_EQ(cplan::JsonValue::make_real(18446744073709549568.0).as_uint64(7),
                 std::uint64_t{18446744073709549568u});
  CPLAN_CHECK_EQ(cplan::JsonValue::make_real(-9223372036854775808.0).as_int64(-7),
                 (std::numeric_limits<std::int64_t>::min)());
}

// The reader refuses invalid UTF-8, so the writer may not produce it.
CPLAN_TEST(contract, every_written_document_can_be_read_again) {
  const std::string hostile[] = {
      "\xC4nderung", "cut off \xE6\x97", "\x80\x81", "\xF4\x90\x80\x80", "surrogate \xED\xA0\x80",
  };
  for (const std::string& text : hostile) {
    cplan::JsonValue::object_type members;
    members.emplace_back("text", cplan::JsonValue::make_string(text));
    members.emplace_back(text, cplan::JsonValue::make_bool(true));
    const std::string written = cplan::write_json(cplan::JsonValue::make_object(std::move(members)));
    CPLAN_CHECK(cplan::is_valid_utf8(written));
    CPLAN_CHECK_OK(cplan::parse_json(written));
  }
  // What stands around the damaged bytes is kept.
  const std::string written = cplan::write_json(cplan::JsonValue::make_string("a\xFF\xC3\xA4z"));
  CPLAN_CHECK_EQ(written, std::string("\"a\xEF\xBF\xBD\xC3\xA4z\""));
}

// Control: passes on the released code as well.
CPLAN_TEST(contract, integers_and_control_characters_survive_a_round_trip) {
  cplan::JsonValue::array_type values;
  values.push_back(cplan::JsonValue::make_uint((std::numeric_limits<std::uint64_t>::max)()));
  values.push_back(cplan::JsonValue::make_int((std::numeric_limits<std::int64_t>::min)()));
  values.push_back(cplan::JsonValue::make_uint(9007199254740993u));
  values.push_back(cplan::JsonValue::make_string(std::string("\0\x1F\x7F \"\\\xF0\x9F\x98\x80", 11)));
  const cplan::JsonValue document = cplan::JsonValue::make_array(std::move(values));
  const auto parsed = cplan::parse_json(cplan::write_json(document));
  CPLAN_REQUIRE_OK(parsed);
  CPLAN_CHECK(parsed.value() == document);
}
