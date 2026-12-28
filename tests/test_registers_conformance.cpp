// Replays `lazily-spec/conformance/collections/registers_convergence.json`: the
// LWW, multi-value and PN counter registers, and the result of `merge`, which
// says whether the observed value changed.

#include <lazily/crdt.hpp>

#include <algorithm>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "test_assertion_keys.hpp"
#include "test_json.hpp"
#include "test_spec_fixture.hpp"

using namespace lazily;
using lazily_test::Json;

namespace {

using Lww = LwwRegister<std::string>;
using Mv = MvRegister<std::string>;
using Replica = std::variant<Lww, Mv, PnCounter>;

const Json& field(const Json& at, const char* key) {
  const Json* found = at.find(key);
  REQUIRE(found != nullptr, (std::string("missing field ") + key).c_str());
  return *found;
}

const std::string& text(const Json& value) {
  REQUIRE(value.type == Json::Type::String, "expected a string");
  return value.str;
}

int64_t integer(const Json& at, const char* key) { return field(at, key).as_int(); }

HlcStamp stamp_of(const Json& at) {
  return {integer(at, "wall"), integer(at, "logical"), static_cast<PeerId>(integer(at, "peer"))};
}

Replica make_replica(const std::string& kind, const Json& seed) {
  if (kind == "lww") return Lww(text(field(seed, "value")), stamp_of(seed));
  if (kind == "mv") return Mv();
  REQUIRE(kind == "pncounter", ("unknown register kind " + kind).c_str());
  return PnCounter(static_cast<PeerId>(integer(seed, "peer")));
}

Replica fork(const Replica& from, PeerId peer) {
  if (const auto* counter = std::get_if<PnCounter>(&from)) return counter->fork(peer);
  return from;
}

void apply_step(Replica& replica, const Json& step) {
  const std::string& op = text(field(step, "op"));
  const auto peer = static_cast<PeerId>(integer(step, "peer"));
  if (auto* counter = std::get_if<PnCounter>(&replica)) {
    REQUIRE(peer == counter->peer(), "a replica counts under its own peer");
    REQUIRE(op == "incr" || op == "decr", ("unknown counter op " + op).c_str());
    const int64_t amount = integer(step, "amount");
    op == "incr" ? counter->increment_by(amount) : counter->decrement_by(amount);
    return;
  }
  REQUIRE(op == "set", ("unknown register op " + op).c_str());
  const std::string& value = text(field(step, "value"));
  if (auto* lww = std::get_if<Lww>(&replica)) {
    lww->set(value, stamp_of(step));
    return;
  }
  // The fixture gives no time: a write comes after all that it observed.
  auto& mv = std::get<Mv>(replica);
  const auto observed = mv.observed_stamps();
  int64_t wall = 0;
  for (const auto& stamp : observed)
    wall = std::max(wall, stamp.wall_time);
  mv.write(value, {wall + 1, 0, peer}, observed);
}

bool merge_from(Replica& into, const Replica& from) {
  if (auto* lww = std::get_if<Lww>(&into)) return lww->merge_from(std::get<Lww>(from));
  if (auto* mv = std::get_if<Mv>(&into)) return mv->merge(std::get<Mv>(from));
  return std::get<PnCounter>(into).merge(std::get<PnCounter>(from));
}

bool value_is(const Replica& replica, const Json& want) {
  if (const auto* lww = std::get_if<Lww>(&replica)) return lww->value() == text(want);
  return std::get<PnCounter>(replica).value() == want.as_int();
}

// A set: the corpus does not pin an order.
bool values_are(const Replica& replica, const Json& want) {
  std::vector<std::string> got = std::get<Mv>(replica).values();
  std::vector<std::string> wanted;
  for (const auto& value : want.array)
    wanted.push_back(text(*value));
  std::sort(got.begin(), got.end());
  std::sort(wanted.begin(), wanted.end());
  return got == wanted;
}

void run_scenario(const lazily_test::ScenarioView& view) {
  const Json& scenario = view.replay();
  std::map<std::string, Replica> replicas;
  replicas.insert_or_assign(
      "a", make_replica(text(field(scenario, "register")), field(scenario, "seed")));
  std::optional<bool> changed; // what the last merge returned

  for (const auto& step : field(scenario, "steps").array) {
    if (const Json* name = step->find("fork")) {
      replicas.insert_or_assign(
          text(*name), fork(replicas.at("a"), static_cast<PeerId>(integer(*step, "peer"))));
    } else if (const Json* sides = step->find("merge")) {
      changed = merge_from(replicas.at(text(field(*sides, "into"))),
                           replicas.at(text(field(*sides, "from"))));
    } else {
      apply_step(replicas.at(text(field(*step, "on"))), *step);
    }
  }

  lazily_test::AssertionKeys expected("collections/registers_convergence.json scenario " +
                                          std::to_string(view.index()) + " expect",
                                      field(scenario, "expect"));
  expected.with_sub_if_present("value_on", [&](lazily_test::AssertionKeys& on) {
    for (const auto& name : on.keys())
      on.assert_key_with(name, [&](const Json& want) { return value_is(replicas.at(name), want); });
  });
  expected.with_sub_if_present("values_on", [&](lazily_test::AssertionKeys& on) {
    for (const auto& name : on.keys())
      on.assert_key_with(name,
                         [&](const Json& want) { return values_are(replicas.at(name), want); });
  });
  expected.with_sub_if_present("stamp_on", [&](lazily_test::AssertionKeys& on) {
    for (const auto& name : on.keys())
      on.with_sub(name, [&](lazily_test::AssertionKeys& parts) {
        const HlcStamp stamp = std::get<Lww>(replicas.at(name)).stamp();
        const auto as_int = [](const Json& value) { return static_cast<int64_t>(value.as_int()); };
        parts.assert_key("wall", stamp.wall_time, as_int);
        parts.assert_key("logical", stamp.logical, as_int);
        parts.assert_key("peer", static_cast<int64_t>(stamp.peer), as_int);
      });
  });
  expected.assert_key_with_if_present("changed", [&](const Json& want) {
    REQUIRE(changed.has_value(), "`changed` is stated but nothing merged");
    return *changed == lazily_test::json_bool(want);
  });
  expected.finish();
}

void replays_the_fixture() {
  const std::string raw =
      lazily_test::spec_fixture_text("collections", "registers_convergence.json");
  const auto fixture = lazily_test::parse_json(raw);
  const Json& scenarios = field(*fixture, "scenarios");
  REQUIRE(!scenarios.array.empty(), "no scenarios in the fixture");
  for (const auto& view :
       lazily_test::scenario_views("collections/registers_convergence.json", scenarios.array))
    run_scenario(view);
}

using Values = std::vector<std::string>;

void a_replaced_value_does_not_return() {
  Mv a;
  a.write("old", {1, 0, 1}, {});
  Mv b = a;
  a.write("new", {2, 0, 1}, a.observed_stamps());
  a.merge(b);
  REQUIRE(a.values() == Values{"new"}, "a replica that is behind must not undo a write");
  b.merge(a);
  REQUIRE(b.values() == Values{"new"}, "the replaced value must go");
}

void a_write_keeps_what_it_did_not_observe() {
  Mv r;
  r.write("a", {1, 0, 1}, {});
  r.write("b", {1, 0, 2}, {});
  r.write("c", {2, 0, 1}, {HlcStamp{1, 0, 1}});
  REQUIRE((r.values() == Values{"b", "c"}), "only the observed value is replaced");
}

void a_merge_takes_several_values_of_one_peer() {
  Mv a, b;
  b.write("x", {1, 0, 2}, {});
  b.write("y", {2, 0, 2}, {});
  REQUIRE(a.merge(b), "the first merge changes the values");
  REQUIRE(!a.merge(b), "the second merge changes nothing");
  REQUIRE((a.values() == Values{"x", "y"}), "both values arrive");
}

} // namespace

int main() {
  replays_the_fixture();
  a_replaced_value_does_not_return();
  a_write_keeps_what_it_did_not_observe();
  a_merge_takes_several_values_of_one_peer();
  REQUIRE_FIXTURES_LOADED(1);
  std::cout << "registers conformance: passed" << std::endl;
  return 0;
}
