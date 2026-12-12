#include <catch2/catch_test_macros.hpp>

#include "opensd/string_utils.h"

TEST_CASE("Trimming preserves internal whitespace")
{
  std::string text = " \twater  inlet\r\n";
  opensd::strtrim(text);
  REQUIRE(text == "water  inlet");

  text = " \t\n";
  opensd::strtrim(text);
  REQUIRE(text.empty());
}

TEST_CASE("Word count ignores repeated whitespace")
{
  REQUIRE(opensd::word_count("  water\t inlet\nflow ") == 3);
  REQUIRE(opensd::word_count("") == 0);
}
