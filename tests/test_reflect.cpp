#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "org/document.hpp"
#include "org/parser.hpp"
#include "util/reflect.hpp"

using namespace orgness::util;

namespace {

struct SampleNested {
  std::string tag;
  int weight = 1;
};

struct SampleConfig {
  std::string model_name = "default";
  int max_tokens = 4096;
  bool stream_enabled = true;
  std::optional<std::string> base_url;
  std::vector<std::string> tags;
  SampleNested nested;
};

struct SampleOrgProps {
  std::string tool_call_id;
  int step = 0;
  bool collapsed = false;
  std::optional<std::string> checkpoint;
};

}  // namespace

TEST_CASE("Boost.PFR ToJson / FromJson round-trips aggregates safely",
          "[util][reflect]") {
  SampleConfig orig;
  orig.model_name = "claude-sonnet";
  orig.max_tokens = 8192;
  orig.stream_enabled = false;
  orig.base_url = "https://api.example.com";
  orig.tags = {"fast", "pinned"};
  orig.nested = {"primary", 42};

  const nlohmann::json j = ToJson(orig);
  CHECK(j["model_name"] == "claude-sonnet");
  CHECK(j["max_tokens"] == 8192);
  CHECK(j["stream_enabled"] == false);
  CHECK(j["base_url"] == "https://api.example.com");
  CHECK(j["nested"]["weight"] == 42);

  const auto parsed = FromJson<SampleConfig>(j);
  REQUIRE(parsed.has_value());
  CHECK(StructEqual(*parsed, orig));

  // Null values must never throw; they preserve defaults / reset optionals.
  nlohmann::json with_nulls = j;
  with_nulls["base_url"] = nullptr;
  with_nulls["model_name"] = nullptr;
  const auto parsed_nulls = FromJson<SampleConfig>(with_nulls);
  REQUIRE(parsed_nulls.has_value());
  CHECK_FALSE(parsed_nulls->base_url.has_value());
  CHECK(parsed_nulls->model_name == "default");

  // Wrong types return std::unexpected without throwing.
  nlohmann::json bad = j;
  bad["max_tokens"] = "not-a-number";
  const auto parsed_bad = FromJson<SampleConfig>(bad);
  REQUIRE_FALSE(parsed_bad.has_value());
  CHECK(parsed_bad.error().find("max_tokens") != std::string::npos);
}

TEST_CASE("Boost.PFR ToOrgProperties / FromOrgProperties maps snake_case to UPPER",
          "[util][reflect]") {
  SampleOrgProps src{
      .tool_call_id = "call_42",
      .step = 3,
      .collapsed = true,
      .checkpoint = "cp-abc",
  };
  const auto props = ToOrgProperties(src);
  CHECK(props.size() == 4);
  CHECK(props[0] == std::pair<std::string, std::string>{"TOOL_CALL_ID", "call_42"});
  CHECK(props[1] == std::pair<std::string, std::string>{"STEP", "3"});
  CHECK(props[2] == std::pair<std::string, std::string>{"COLLAPSED", "t"});
  CHECK(props[3] == std::pair<std::string, std::string>{"CHECKPOINT", "cp-abc"});

  const auto round = FromOrgProperties<SampleOrgProps>(props);
  CHECK(StructEqual(round, src));

  const std::string dbg = FormatAggregate(src);
  CHECK(dbg.find("tool_call_id=\"call_42\"") != std::string::npos);
  CHECK(dbg.find("collapsed=true") != std::string::npos);
}

TEST_CASE("Overloaded visitor and OrgDocument::Find deducing-this work",
          "[util][reflect][org]") {
  std::variant<int, std::string> v = std::string("hello");
  const auto out = std::visit(
      Overloaded{
          [](int x) { return std::to_string(x); },
          [](const std::string& s) { return s + "!"; },
      },
      v);
  CHECK(out == "hello!");

  orgness::org::OrgDocument doc = orgness::org::ParseOrg(
      "* USER Hi\n:PROPERTIES:\n:ID: u1\n:END:\nBody\n");
  orgness::org::OrgNode* mut_node = doc.Find("u1");
  REQUIRE(mut_node != nullptr);
  mut_node->title = "Updated";
  const orgness::org::OrgDocument& cdoc = doc;
  const orgness::org::OrgNode* const_node = cdoc.Find("u1");
  REQUIRE(const_node != nullptr);
  CHECK(const_node->title == "Updated");
}

TEST_CASE("Reflect validates integer bounds, compares vector of aggregates, and formats nested containers",
          "[util][reflect]") {
  struct BoundsAndNested {
    int32_t signed_val = 0;
    uint32_t unsigned_val = 0;
    std::optional<SampleNested> maybe_nested;
    std::vector<SampleNested> items;
  };

  BoundsAndNested a;
  a.signed_val = -5;
  a.unsigned_val = 42;
  a.maybe_nested = SampleNested{"opt", 7};
  a.items = {SampleNested{"first", 1}, SampleNested{"second", 2}};

  const nlohmann::json j = ToJson(a);
  const auto round = FromJson<BoundsAndNested>(j);
  REQUIRE(round.has_value());
  CHECK(StructEqual(*round, a));

  BoundsAndNested b = a;
  b.items[1].weight = 99;
  CHECK_FALSE(StructEqual(a, b));

  // Overflow into int32_t must fail cleanly.
  nlohmann::json overflow_signed = j;
  overflow_signed["signed_val"] = int64_t{3000000000LL};
  CHECK_FALSE(FromJson<BoundsAndNested>(overflow_signed).has_value());

  // Negative integer into uint32_t must fail cleanly (no unsigned wrap).
  nlohmann::json neg_unsigned = j;
  neg_unsigned["unsigned_val"] = -1;
  CHECK_FALSE(FromJson<BoundsAndNested>(neg_unsigned).has_value());

  // FormatAggregate supports std::optional<Aggregate> and std::vector<Aggregate>.
  const std::string dbg = FormatAggregate(a);
  CHECK(dbg.find("tag=\"opt\"") != std::string::npos);
  CHECK(dbg.find("tag=\"first\"") != std::string::npos);
  CHECK(dbg.find("tag=\"second\"") != std::string::npos);
}
