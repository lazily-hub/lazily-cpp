// Depth of frames and JSON. The walks are also compared with recursive ones on small
// random inputs.

#include "depth_support.hpp"

#include <lazily/codec.hpp>
#include <lazily/json.hpp>
#include <lazily/msgpack_codec.hpp>

#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace lazily;

namespace {

std::string repeat(const std::string& part, int count) {
  std::string out;
  for (int i = 0; i < count; ++i)
    out += part;
  return out;
}

std::vector<uint8_t> bytes(const std::string& text) { return {text.begin(), text.end()}; }

void deep_frames() {
  const std::string head = "\x81\xad"
                           "ResyncRequest"
                           "\x82\xaa"
                           "from_epoch";
  auto unknown_field = [&](const std::string& value) { return bytes(head + "\x07\xa1x" + value); };
  const std::string arrays = repeat("\x91", kDepth) + "\x05";
  const std::string maps = repeat("\x81\xa1"
                                  "a",
                                  kDepth) +
                           "\x05";

  // The whole tree is built, copied, written and destroyed.
  for (const auto& frame : {arrays, maps}) {
    const JsonValue value = msgpack_to_json(bytes(frame));
    JsonValue copy = value;
    JsonValue assigned;
    assigned = copy;
    copy = JsonValue::null();
    check(json_write(assigned) == json_write(value), "nested: copy");
    MsgPacker packer;
    msgpack_pack_json(packer, value);
    check(std::move(packer).take() == bytes(frame), "nested: pack");
    check(json_write(json_parse(json_write(value))) == json_write(value), "nested: parse");
  }

  check(!refusal([&] { (void)decode_msgpack(bytes(arrays)); }).empty(), "msgpack arrays");
  check(!refusal([&] { (void)decode_msgpack(bytes(maps)); }).empty(), "msgpack maps");
  check(std::holds_alternative<IpcMessageResyncRequest>(decode_msgpack(unknown_field(arrays))),
        "msgpack unknown field");
  check(!refusal([&] { (void)decode_json(repeat("[", kDepth)); }).empty(), "json truncated");
  check(!refusal([&] {
           (void)decode_json(repeat("{\"a\":", kDepth) + "1" + repeat("}", kDepth));
         }).empty(),
        "json objects");
  check(std::holds_alternative<IpcMessageResyncRequest>(
            decode_json("{\"ResyncRequest\":{\"from_epoch\":7,\"x\":" + repeat("[", kDepth) + "1" +
                        repeat("]", kDepth) + "}}")),
        "json unknown field");

  const auto nested = bytes(arrays + maps);
  MsgUnpacker unpacker(nested);
  unpacker.skip();
  unpacker.skip();
  check(unpacker.eof(), "skip");
}

// A length prefix is a claim: five bytes must not reserve memory for 2^32
// elements. Allocation then failed with an exception that is not a decode error.
void length_prefixes() {
  const std::string head = "\x81\xad"
                           "ResyncRequest"
                           "\x82\xaa"
                           "from_epoch";
  std::vector<std::vector<uint8_t>> frames;
  std::string nested;
  for (int i = 0; i < 20000; ++i)
    nested += "\xdc\xff\xff";
  frames.push_back(bytes(nested));
  for (const char* tag : {"\xdf", "\xdd", "\xdb", "\xc6"}) {
    const std::string prefix = std::string(tag) + "\xff\xff\xff\xff";
    frames.push_back(bytes(prefix));
    frames.push_back(bytes(head + prefix));
    frames.push_back(bytes(head + "\x07\xa1x" + prefix));
  }
  for (const auto& frame : frames) {
    check(!refusal([&] { (void)decode_msgpack(frame); }).empty(), "length prefix");
    check(!refusal([&] { (void)decode(frame); }).empty(), "length prefix, private framing");
  }
  // Every element list of the private framing, map form and positional form.
  const std::string many = "\xdd\xff\xff\xff\xff";
  for (int kind = 0; kind < 3; ++kind) {
    const std::string tag(1, static_cast<char>(kind));
    for (const char* field : {"\xa5nodes",
                              "\xa5"
                              "edges",
                              "\xa5roots", "\xa3ops",
                              "\xa8"
                              "frontier"})
      check(!refusal([&] {
               (void)decode(bytes("\x82\xa4type" + tag + "\xa5value\x81" + field + many));
             }).empty(),
            "length prefix of a list");
  }
}

void random_json() {
  std::mt19937 rng(5);
  std::function<JsonValue(int)> make = [&](int depth) {
    switch (rng() % (depth == 0 ? 4 : 7)) {
    case 0:
      return JsonValue::null();
    case 1:
      return JsonValue::of_bool(rng() % 2 == 0);
    case 2:
      return JsonValue::of_int(static_cast<int64_t>(rng()) - 1000);
    case 3:
      return JsonValue::of_string("s\"" + std::to_string(rng() % 9));
    case 4: {
      JsonValue out = JsonValue::empty_object();
      for (size_t i = rng() % 4; i > 0; --i)
        out.set("k" + std::to_string(rng() % 9), make(depth - 1));
      return out;
    }
    default: {
      JsonValue out = JsonValue::empty_array();
      for (size_t i = rng() % 4; i > 0; --i)
        out.push(make(depth - 1));
      return out;
    }
    }
  };
  std::function<std::string(const JsonValue&)> write = [&](const JsonValue& value) {
    std::string out;
    if (value.is_array()) {
      for (const auto& element : value.array)
        out += (out.empty() ? "" : ",") + write(element);
      return "[" + out + "]";
    }
    if (value.is_object()) {
      for (const auto& member : value.object)
        out += (out.empty() ? "" : ",") + write(JsonValue::of_string(member.first)) + ":" +
               write(member.second);
      return "{" + out + "}";
    }
    return json_write(value);
  };
  for (int i = 0; i < 3000; ++i) {
    const JsonValue value = make(5);
    const std::string text = write(value);
    check(json_write(value) == text, "random json: write");
    const JsonValue copy = value;
    check(write(copy) == text, "random json: copy");
    check(write(json_parse(text)) == text, "random json: parse");
    MsgPacker packer;
    msgpack_pack_json(packer, value);
    const auto frame = std::move(packer).take();
    check(write(msgpack_to_json(frame)) == text, "random json: msgpack");
    MsgUnpacker unpacker(frame);
    unpacker.skip();
    check(unpacker.eof(), "random json: skip");
    // Every truncation is an ordinary error.
    const size_t cut = rng() % frame.size();
    check(!refusal([&] { (void)msgpack_to_json(frame.data(), cut); }).empty(),
          "random json: truncated msgpack");
    if (value.is_array() || value.is_object())
      check(!refusal([&] { (void)json_parse(text.substr(0, rng() % text.size())); }).empty(),
            "random json: truncated");
  }
}

} // namespace

int main(int argc, char** argv) {
  return run_depth_tests(argc, argv,
                         {{"deep_frames", deep_frames},
                          {"length_prefixes", length_prefixes},
                          {"random_json", random_json}});
}
