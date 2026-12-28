// The replay encoding of values of any depth.
#include "depth_support.hpp"

#include <lazily/replay.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lazily;

namespace {

// Deeper than kDepth: a walk that copies every level into the next one takes
// minutes here.
constexpr int kLevels = 200000;

// ---- the encoder and the preview as plain recursions, for shallow values
namespace plain {

using replay_detail::float_bits_hex;

void frame(char tag, const std::string& body, std::string& out) {
  out += tag;
  out += std::to_string(body.size());
  out += ':';
  out += body;
}

bool encode(const ReplayValue& value, const std::string& path, std::string& out,
            std::string& error) {
  switch (value.kind()) {
  case ReplayValue::Kind::Null:
    out += "n0:";
    return true;
  case ReplayValue::Kind::Bool:
    out += value.boolean_value() ? "b1:1" : "b1:0";
    return true;
  case ReplayValue::Kind::Int:
    frame('i', std::to_string(value.int_value()), out);
    return true;
  case ReplayValue::Kind::Float:
    frame('f', float_bits_hex(value.float_value()), out);
    return true;
  case ReplayValue::Kind::Str:
    frame('s', value.text_value(), out);
    return true;
  case ReplayValue::Kind::Bytes:
    frame('y', value.text_value(), out);
    return true;
  case ReplayValue::Kind::Seq: {
    std::string body;
    for (std::size_t i = 0; i < value.items().size(); ++i) {
      if (!encode(value.items()[i], path + "[" + std::to_string(i) + "]", body, error))
        return false;
    }
    frame('l', body, out);
    return true;
  }
  case ReplayValue::Kind::Set: {
    std::vector<std::string> members;
    members.reserve(value.items().size());
    for (const auto& item : value.items()) {
      std::string member;
      if (!encode(item, path + "{}", member, error)) return false;
      members.push_back(std::move(member));
    }
    std::sort(members.begin(), members.end());
    std::string body;
    for (const auto& member : members)
      body += member;
    frame('t', body, out);
    return true;
  }
  case ReplayValue::Kind::Map: {
    std::vector<std::string> entries;
    entries.reserve(value.items().size() / 2);
    for (std::size_t i = 0; i + 1 < value.items().size(); i += 2) {
      std::string entry;
      if (!encode(value.items()[i], path + "[key]", entry, error)) return false;
      if (!encode(value.items()[i + 1], path + "[value]", entry, error)) return false;
      entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end());
    std::string body;
    for (const auto& entry : entries)
      body += entry;
    frame('m', body, out);
    return true;
  }
  case ReplayValue::Kind::Record: {
    std::string body;
    frame('s', value.text_value(), body);
    for (std::size_t i = 0; i < value.items().size(); ++i) {
      frame('s', value.field_names()[i], body);
      if (!encode(value.items()[i], path + "." + value.field_names()[i], body, error)) return false;
    }
    frame('d', body, out);
    return true;
  }
  case ReplayValue::Kind::Opaque:
    break;
  }
  error = path + ": '" + value.text_value() +
          "' has no canonical encoding; observe a plain value, a record, or a "
          "map/sequence/set of them instead. Falling back on a host rendering would embed an "
          "address or a mangled type name and report a false divergence on every run.";
  return false;
}

void render(const ReplayValue& value, std::string& out) {
  switch (value.kind()) {
  case ReplayValue::Kind::Null:
    out += "null";
    return;
  case ReplayValue::Kind::Bool:
    out += value.boolean_value() ? "true" : "false";
    return;
  case ReplayValue::Kind::Int:
    out += std::to_string(value.int_value());
    return;
  case ReplayValue::Kind::Float:
    out += "float(0x" + float_bits_hex(value.float_value()) + ")";
    return;
  case ReplayValue::Kind::Str:
    out += '"' + value.text_value() + '"';
    return;
  case ReplayValue::Kind::Bytes:
    out += "0x" + replay_hex(value.text_value());
    return;
  case ReplayValue::Kind::Seq:
  case ReplayValue::Kind::Set: {
    out += value.kind() == ReplayValue::Kind::Seq ? '[' : '{';
    for (std::size_t i = 0; i < value.items().size(); ++i) {
      if (i != 0) out += ", ";
      render(value.items()[i], out);
    }
    out += value.kind() == ReplayValue::Kind::Seq ? ']' : '}';
    return;
  }
  case ReplayValue::Kind::Map: {
    out += '{';
    for (std::size_t i = 0; i + 1 < value.items().size(); i += 2) {
      if (i != 0) out += ", ";
      render(value.items()[i], out);
      out += ": ";
      render(value.items()[i + 1], out);
    }
    out += '}';
    return;
  }
  case ReplayValue::Kind::Record: {
    out += value.text_value();
    out += '(';
    for (std::size_t i = 0; i < value.items().size(); ++i) {
      if (i != 0) out += ", ";
      out += value.field_names()[i];
      out += '=';
      render(value.items()[i], out);
    }
    out += ')';
    return;
  }
  case ReplayValue::Kind::Opaque:
    out += "<opaque " + value.text_value() + ">";
    return;
  }
}

} // namespace plain

std::string plain_bytes(const ReplayValue& value) {
  std::string out;
  std::string error;
  return plain::encode(value, "value", out, error) ? out : "error: " + error;
}

std::string plain_preview(const ReplayValue& value, std::size_t limit) {
  std::string out;
  plain::render(value, out);
  if (limit != 0 && out.size() > limit) {
    out.resize(limit - 3);
    out += "...";
  }
  return out;
}

std::string bytes_or_error(const ReplayValue& value) {
  try {
    return canonical_bytes(value);
  } catch (const ReplayEncodingError& e) {
    return std::string("error: ") + e.what();
  }
}

ReplayValue random_value(std::mt19937& rng, int depth, unsigned opaque_in) {
  auto word = [&] {
    static const char* const kWords[] = {"", "a", "ab", "b", "1", "\xff", "s1:a", "longer text"};
    return std::string(kWords[rng() % 8]);
  };
  if (opaque_in != 0 && rng() % opaque_in == 0) return ReplayValue::opaque(word());
  const auto kind = rng() % (depth > 0 ? 11 : 6);
  // Few distinct leaves and few items, so equal members and equal lengths occur.
  const std::size_t count = kind < 6 ? 0 : rng() % 4;
  auto item = [&] { return random_value(rng, depth - 1, opaque_in); };
  std::vector<ReplayValue> items;
  switch (kind) {
  case 0:
    return ReplayValue::null();
  case 1:
    return ReplayValue::boolean(rng() % 2 == 0);
  case 2:
    return ReplayValue::integer(static_cast<int>(rng() % 24) - 12);
  case 3:
    return ReplayValue::floating(rng() % 5 == 0 ? std::nan("") : static_cast<int>(rng() % 3) - 1.0);
  case 4:
    return ReplayValue::text(word());
  case 5:
    return ReplayValue::bytes(word());
  case 6:
    for (std::size_t i = 0; i < count; ++i)
      items.push_back(item());
    return ReplayValue::seq(std::move(items));
  case 7:
  case 8:
    for (std::size_t i = 0; i < count; ++i)
      items.push_back(item());
    return ReplayValue::set(std::move(items));
  case 9: {
    std::vector<std::pair<ReplayValue, ReplayValue>> entries;
    for (std::size_t i = 0; i < count; ++i) {
      auto key = item();
      entries.emplace_back(std::move(key), item());
    }
    return ReplayValue::map(std::move(entries));
  }
  default: {
    std::vector<std::pair<std::string, ReplayValue>> fields;
    for (std::size_t i = 0; i < count; ++i) {
      auto name = word();
      fields.emplace_back(std::move(name), item());
    }
    return ReplayValue::record(word(), std::move(fields));
  }
  }
}

void random_values() {
  int refused = 0;
  int encoded = 0;
  for (unsigned seed = 0; seed < 10000; ++seed) {
    std::mt19937 rng(seed);
    const std::string at = "random value, seed " + std::to_string(seed);
    const auto value = random_value(rng, 1 + static_cast<int>(rng() % 5), rng() % 2 * 6);
    const std::string want = plain_bytes(value);
    check(bytes_or_error(value) == want, at + ": bytes");
    ++(want.rfind("error: ", 0) == 0 ? refused : encoded);
    for (std::size_t limit : {0, 3, 10, 120})
      check(replay_preview(value, limit) == plain_preview(value, limit), at + ": preview");

    ReplayValue copy = value;
    check(bytes_or_error(copy) == want, at + ": copy");
    copy = random_value(rng, 2, 0);
    const std::string other = plain_bytes(copy);
    check(bytes_or_error(value) == want, at + ": the copy is separate");
    if (!copy.items().empty()) {
      const std::string first = bytes_or_error(copy.items()[0]);
      copy = copy.items()[0];
      check(bytes_or_error(copy) == first, at + ": assign an own item");
    }
    copy = value;
    check(bytes_or_error(copy) == want, at + ": assign");
    const ReplayValue moved = std::move(copy);
    check(bytes_or_error(moved) == want, at + ": move");
  }
  check(refused > 1000 && encoded > 5000, "random value: one-sided input");
}

// Members of a set or a map beside a deep one are compared without being
// written out first.
void random_members() {
  auto deep = [] {
    auto value = ReplayValue::null();
    for (int i = 0; i < 40; ++i) {
      std::vector<ReplayValue> items;
      items.push_back(std::move(value));
      value = ReplayValue::seq(std::move(items));
    }
    return value;
  };
  for (unsigned seed = 0; seed < 1000; ++seed) {
    std::mt19937 rng(seed);
    const std::string at = "random members, seed " + std::to_string(seed);
    auto item = [&] { return random_value(rng, static_cast<int>(rng() % 4), 0); };
    std::vector<ReplayValue> items{deep()};
    std::vector<std::pair<ReplayValue, ReplayValue>> entries;
    entries.emplace_back(deep(), deep());
    for (int i = 0; i < 8; ++i) {
      items.push_back(item());
      auto key = item();
      entries.emplace_back(std::move(key), item());
      entries.emplace_back(entries.back().first, item());
    }
    const auto set = ReplayValue::set(std::move(items));
    check(canonical_bytes(set) == plain_bytes(set), at + ": set");
    const auto map = ReplayValue::map(std::move(entries));
    check(canonical_bytes(map) == plain_bytes(map), at + ": map");
  }
}

// ---- deep values
enum class Shape { Seq, Set, WideSet, MapKey, MapValue, Record };

ReplayValue wrap(Shape shape, ReplayValue inner) {
  std::vector<ReplayValue> items;
  std::vector<std::pair<ReplayValue, ReplayValue>> entries;
  std::vector<std::pair<std::string, ReplayValue>> fields;
  switch (shape) {
  case Shape::Seq:
    items.push_back(std::move(inner));
    return ReplayValue::seq(std::move(items));
  case Shape::WideSet:
    items.push_back(ReplayValue::text("z"));
    items.push_back(std::move(inner));
    items.push_back(ReplayValue::integer(1));
    return ReplayValue::set(std::move(items));
  case Shape::Set:
    items.push_back(std::move(inner));
    return ReplayValue::set(std::move(items));
  case Shape::MapKey:
    entries.emplace_back(std::move(inner), ReplayValue::null());
    entries.emplace_back(ReplayValue::text("k"), ReplayValue::null());
    return ReplayValue::map(std::move(entries));
  case Shape::MapValue:
    entries.emplace_back(ReplayValue::text("k"), std::move(inner));
    return ReplayValue::map(std::move(entries));
  case Shape::Record:
    fields.emplace_back("f", std::move(inner));
    return ReplayValue::record("R", std::move(fields));
  }
  return ReplayValue::null();
}

ReplayValue deep_value(Shape shape, int levels, ReplayValue inner) {
  for (int i = 0; i < levels; ++i)
    inner = wrap(shape, std::move(inner));
  return inner;
}

// The encoding of deep_value(shape, levels, inner), written back to front.
std::string deep_bytes(Shape shape, int levels, const std::string& inner) {
  std::string before; // reversed
  std::string after;
  std::size_t size = inner.size();
  auto wrapped = [&](char tag, const std::string& front, const std::string& back) {
    size += front.size() + back.size();
    const std::string head = tag + std::to_string(size) + ":" + front;
    before.append(head.rbegin(), head.rend());
    after += back;
    size += head.size() - front.size();
  };
  for (int i = 0; i < levels; ++i) {
    switch (shape) {
    case Shape::Seq:
      wrapped('l', "", "");
      break;
    case Shape::Set:
      wrapped('t', "", "");
      break;
    case Shape::WideSet: // i, then s or t: 'i' < 's' < 't'
      if (i == 0)
        wrapped('t', "i1:1", "s1:z"); // the inner value is null
      else
        wrapped('t', "i1:1s1:z", "");
      break;
    case Shape::MapKey: // the key is null or a map: both come before 's'
      wrapped('m', "", "n0:s1:kn0:");
      break;
    case Shape::MapValue:
      wrapped('m', "s1:k", "");
      break;
    case Shape::Record:
      wrapped('d', "s1:Rs1:f", "");
      break;
    }
  }
  return std::string(before.rbegin(), before.rend()) + inner + after;
}

constexpr Shape kShapes[] = {Shape::Seq,    Shape::Set,      Shape::WideSet,
                             Shape::MapKey, Shape::MapValue, Shape::Record};

void deep_values() {
  for (const Shape shape : kShapes) {
    const std::string at = "deep value, shape " + std::to_string(static_cast<int>(shape));
    for (int levels : {1, 2, 5, 40})
      check(deep_bytes(shape, levels, "n0:") ==
                plain_bytes(deep_value(shape, levels, ReplayValue::null())),
            at + ": expectation");
    const auto value = deep_value(shape, kLevels, ReplayValue::null());
    check(canonical_bytes(value) == deep_bytes(shape, kLevels, "n0:"), at + ": bytes");
    const ReplayValue copy = value;
    check(canonical_bytes(copy) == canonical_bytes(value), at + ": copy");
    check(replay_preview(value).size() == 120, at + ": preview");
    check(replay_preview(value, 0).size() > static_cast<std::size_t>(kLevels), at + ": all of it");
  }
}

// Two deep members that differ only at the bottom.
void deep_members() {
  auto chain = [](int leaf) { return deep_value(Shape::Seq, kLevels, ReplayValue::integer(leaf)); };
  const auto a = ReplayValue::set({chain(1), chain(3), chain(2), chain(1)});
  const auto b = ReplayValue::set({chain(2), chain(1), chain(1), chain(3)});
  check(canonical_bytes(a) == canonical_bytes(b), "deep members: order");
  std::string body;
  for (const char* leaf : {"i1:1", "i1:1", "i1:2", "i1:3"})
    body += deep_bytes(Shape::Seq, kLevels, leaf);
  check(canonical_bytes(a) == "t" + std::to_string(body.size()) + ":" + body,
        "deep members: bytes");
}

void deep_opaque() {
  const std::string tail = ": 'Widget' has no canonical encoding";
  const std::pair<Shape, const char*> steps[] = {{Shape::Seq, "[0]"},
                                                 {Shape::Set, "{}"},
                                                 {Shape::MapKey, "[key]"},
                                                 {Shape::MapValue, "[value]"},
                                                 {Shape::Record, ".f"}};
  for (const auto& [shape, step] : steps) {
    const auto value = deep_value(shape, kLevels, ReplayValue::opaque("Widget"));
    std::string want = "value";
    for (int i = 0; i < kLevels; ++i)
      want += step;
    check(bytes_or_error(value).rfind("error: " + want + tail, 0) == 0,
          std::string("deep opaque value: ") + step);
  }
}

// A graph that observes the last payload.
struct LastPayload : ReplayGraph {
  ReplayValue last;
  void apply(const ReplayEvent& event) override { last = event.payload; }
  ReplayObservation observe() const override { return {{"last", last}}; }
};

void deep_harness() {
  auto log_of = [](int leaf) {
    return ReplayLog::from_records(
        {{"set", deep_value(Shape::Record, kLevels, ReplayValue::integer(leaf))}});
  };
  const ReplayHarness harness([] { return std::make_unique<LastPayload>(); });
  const auto log = log_of(1);
  const auto fingerprint = harness.prove(log);
  check(fingerprint.final_checkpoint().cells[0].second ==
            deep_bytes(Shape::Record, kLevels, "i1:1"),
        "deep harness: digest");
  bool refused = false;
  try {
    (void)harness.check(log_of(2), fingerprint);
  } catch (const ReplayLogMismatchError&) {
    refused = true;
  }
  check(refused, "deep harness: another log");
}

} // namespace

int main(int argc, char** argv) {
  // The random values last: they throw often, and after that AddressSanitizer
  // needs long to find a free frame when the stack is small.
  return run_depth_tests(argc, argv,
                         {{"deep_values", deep_values},
                          {"deep_members", deep_members},
                          {"deep_harness", deep_harness},
                          {"deep_opaque", deep_opaque},
                          {"random_members", random_members},
                          {"random_values", random_values}});
}
