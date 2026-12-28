#ifndef LAZILY_JSON_HPP
#define LAZILY_JSON_HPP

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lazily {

// Minimal, dependency-free JSON DOM for the `json` REFERENCE codec
// (`#lzcppjsoncodec`).
//
// protocol.md § Frame codecs makes `json` the reference codec: the required,
// dependency-free, human-inspectable interop floor every binding MUST speak,
// what the FFI baseline re-encodes to, and what conformance fixtures are
// written in. "Dependency-free" is the substance of that role, so this lives in
// the library rather than pulling in a third-party parser — lazily-cpp ships
// header-only, and a floor that needs an external JSON dependency is not a
// floor.
//
// tests/test_json.hpp is a fixture READER of the same shape. It is deliberately
// not reused: a test helper cannot be part of the shipped codec, and the
// library has to ENCODE as well as parse — reading a frame you cannot produce
// is the exact gap this header closes.
//
// Scope is what an `IpcMessage` frame needs: objects, arrays, strings,
// integers, doubles, booleans, null. `json_write` is byte-canonical for a given
// DOM (no whitespace, key order = insertion order), which is how protocol.md's
// "json is byte-canonical" holds here: the codec drives insertion order
// deterministically, so one message has exactly one byte form.

struct JsonValue;

// Insertion-ordered, so encoding is deterministic. An IpcMessage frame carries
// a handful of keys per object; a linear scan beats a map at this size.
using JsonObject = std::vector<std::pair<std::string, JsonValue>>;
using JsonArray = std::vector<JsonValue>;

struct JsonValue {
  // `UInt` is an integer above INT64_MAX. Every other integer is an `Int`, so a
  // number has one form only.
  enum class Type { Null, Bool, Int, Double, String, Array, Object, UInt };

  Type type = Type::Null;
  bool boolean = false;
  int64_t integer = 0; // for a `UInt`, the bits of the uint64_t
  double real = 0;
  std::string string;
  JsonArray array;
  JsonObject object;

  JsonValue() = default;
  JsonValue(JsonValue&&) noexcept = default;
  JsonValue& operator=(JsonValue&&) noexcept = default;

  // Copying and destroying walk the tree in a loop. The implicit forms call
  // themselves once per level, and a peer decides how deep a frame nests.
  JsonValue(const JsonValue& other) {
    struct Pending {
      const JsonValue* from;
      JsonValue* to;
    };
    copy_scalars(other);
    if (!other.has_children()) return;
    std::vector<Pending> pending{{&other, this}};
    while (!pending.empty()) {
      const Pending at = pending.back();
      pending.pop_back();
      // Reserved, so the addresses put on the stack stay valid.
      at.to->array.reserve(at.from->array.size());
      for (const auto& element : at.from->array) {
        JsonValue& copy = at.to->array.emplace_back();
        copy.copy_scalars(element);
        if (element.has_children()) pending.push_back({&element, &copy});
      }
      at.to->object.reserve(at.from->object.size());
      for (const auto& member : at.from->object) {
        JsonValue& copy = at.to->object.emplace_back(member.first, JsonValue()).second;
        copy.copy_scalars(member.second);
        if (member.second.has_children()) pending.push_back({&member.second, &copy});
      }
    }
  }
  JsonValue& operator=(const JsonValue& other) {
    if (this != &other) *this = JsonValue(other);
    return *this;
  }

  ~JsonValue() {
    // Descend along the last child and remove it once it has no children left.
    // A destructor must not allocate, so the way back up is kept in the node:
    // `integer` carries no value in one that has children.
    JsonValue* at = this;
    for (;;) {
      if (JsonValue* last = at->last_child()) {
        if (!last->has_children()) {
          at->drop_last_child();
          continue;
        }
        last->integer = static_cast<int64_t>(reinterpret_cast<std::intptr_t>(at));
        at = last;
        continue;
      }
      if (at == this) return;
      at = reinterpret_cast<JsonValue*>(static_cast<std::intptr_t>(at->integer));
      at->drop_last_child();
    }
  }

  static JsonValue null() { return JsonValue{}; }
  // Deliberately NOT overloads of one `of`: `of(3)` would be ambiguous between
  // the bool and int64 forms (both are rank-"conversion"), and a literal
  // silently landing on `bool` is the kind of encoder bug a round-trip test
  // catches late.
  static JsonValue of_bool(bool v) {
    JsonValue j;
    j.type = Type::Bool;
    j.boolean = v;
    return j;
  }
  static JsonValue of_int(int64_t v) {
    JsonValue j;
    j.type = Type::Int;
    j.integer = v;
    return j;
  }
  static JsonValue of_uint(uint64_t v) {
    JsonValue j = of_int(static_cast<int64_t>(v));
    if (v > static_cast<uint64_t>(INT64_MAX)) j.type = Type::UInt;
    return j;
  }
  static JsonValue of_double(double v) {
    JsonValue j;
    j.type = Type::Double;
    j.real = v;
    return j;
  }
  static JsonValue of_string(std::string v) {
    JsonValue j;
    j.type = Type::String;
    j.string = std::move(v);
    return j;
  }
  static JsonValue of_string(const char* v) { return of_string(std::string(v)); }
  static JsonValue of_array(JsonArray v) {
    JsonValue j;
    j.type = Type::Array;
    j.array = std::move(v);
    return j;
  }
  static JsonValue of_object(JsonObject v) {
    JsonValue j;
    j.type = Type::Object;
    j.object = std::move(v);
    return j;
  }
  static JsonValue empty_array() { return of_array(JsonArray{}); }
  static JsonValue empty_object() { return of_object(JsonObject{}); }

  bool is_null() const { return type == Type::Null; }
  bool is_bool() const { return type == Type::Bool; }
  bool is_number() const { return type == Type::Int || type == Type::UInt || type == Type::Double; }
  bool is_string() const { return type == Type::String; }
  bool is_array() const { return type == Type::Array; }
  bool is_object() const { return type == Type::Object; }

  const JsonValue* find(std::string_view key) const {
    for (const auto& kv : object) {
      if (kv.first == key) return &kv.second;
    }
    return nullptr;
  }

  // Append to an object. Callers drive key order, which is what makes the
  // encoded form canonical.
  void set(std::string key, JsonValue value) {
    type = Type::Object;
    object.emplace_back(std::move(key), std::move(value));
  }
  void push(JsonValue value) {
    type = Type::Array;
    array.push_back(std::move(value));
  }

  int64_t as_int() const {
    if (type == Type::Int) return integer;
    if (type == Type::Double) return static_cast<int64_t>(real);
    if (type == Type::UInt)
      throw std::runtime_error("json: number is outside the range of a signed 64-bit integer");
    throw std::runtime_error("json: expected a number");
  }
  uint64_t as_uint() const {
    if (type == Type::UInt || (type == Type::Int && integer >= 0))
      return static_cast<uint64_t>(integer);
    throw std::runtime_error("json: expected an unsigned 64-bit integer");
  }
  double as_double() const {
    if (type == Type::Double) return real;
    if (type == Type::Int) return static_cast<double>(integer);
    if (type == Type::UInt) return static_cast<double>(static_cast<uint64_t>(integer));
    throw std::runtime_error("json: expected a number");
  }
  bool as_bool() const {
    if (type != Type::Bool) throw std::runtime_error("json: expected a bool");
    return boolean;
  }
  const std::string& as_string() const {
    if (type != Type::String) throw std::runtime_error("json: expected a string");
    return string;
  }

private:
  bool has_children() const { return !array.empty() || !object.empty(); }
  JsonValue* last_child() {
    if (!array.empty()) return &array.back();
    if (!object.empty()) return &object.back().second;
    return nullptr;
  }
  void drop_last_child() {
    if (!array.empty())
      array.pop_back();
    else
      object.pop_back();
  }
  void copy_scalars(const JsonValue& other) {
    type = other.type;
    boolean = other.boolean;
    integer = other.integer;
    real = other.real;
    string = other.string;
  }
};

// -- writing ------------------------------------------------------------------

inline void json_write_string(std::string& out, std::string_view s) {
  out += '"';
  for (const char c : s) {
    const auto byte = static_cast<unsigned char>(c);
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    default:
      if (byte < 0x20) {
        // Control bytes are the only ones that MUST be escaped beyond the named
        // set above; multibyte UTF-8 passes through verbatim so the output
        // carries the same bytes the input did.
        static const char kHex[] = "0123456789abcdef";
        out += "\\u00";
        out += kHex[(byte >> 4) & 0xF];
        out += kHex[byte & 0xF];
      } else {
        out += c;
      }
    }
  }
  out += '"';
}

inline void json_write_double(std::string& out, double v) {
  // `%.17g` round-trips every finite double exactly. The IpcMessage codec never
  // emits one (every wire field is an integer, string, or byte array); this
  // exists so the DOM is a complete JSON writer rather than a codec-shaped
  // subset that surprises the next caller.
  char buf[40];
  const int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
  out.append(buf, n > 0 ? static_cast<size_t>(n) : 0);
}

inline void json_write_to(std::string& out, const JsonValue& root) {
  struct Open {
    const JsonValue* value;
    size_t next; // index of the next child
  };
  std::vector<Open> open;
  const JsonValue* value = &root;
  for (;;) {
    switch (value->type) {
    case JsonValue::Type::Null:
      out += "null";
      break;
    case JsonValue::Type::Bool:
      out += value->boolean ? "true" : "false";
      break;
    case JsonValue::Type::Int:
      out += std::to_string(value->integer);
      break;
    case JsonValue::Type::UInt:
      out += std::to_string(static_cast<uint64_t>(value->integer));
      break;
    case JsonValue::Type::Double:
      json_write_double(out, value->real);
      break;
    case JsonValue::Type::String:
      json_write_string(out, value->string);
      break;
    case JsonValue::Type::Array:
      out += '[';
      open.push_back({value, 0});
      break;
    case JsonValue::Type::Object:
      out += '{';
      open.push_back({value, 0});
      break;
    }
    // Go on with the next child of the innermost container that has one left.
    for (;;) {
      if (open.empty()) return;
      Open& top = open.back();
      const bool is_array = top.value->is_array();
      const size_t size = is_array ? top.value->array.size() : top.value->object.size();
      if (top.next == size) {
        out += is_array ? ']' : '}';
        open.pop_back();
        continue;
      }
      if (top.next != 0) out += ',';
      if (is_array) {
        value = &top.value->array[top.next++];
      } else {
        const auto& member = top.value->object[top.next++];
        json_write_string(out, member.first);
        out += ':';
        value = &member.second;
      }
      break;
    }
  }
}

// Byte-canonical rendering: no whitespace, keys in the order the encoder wrote
// them.
inline std::string json_write(const JsonValue& value) {
  std::string out;
  json_write_to(out, value);
  return out;
}

// -- parsing ------------------------------------------------------------------

// Parsing is an implementation detail behind `json_parse`, so the scanner lives
// in a nested namespace: tests/test_json.hpp has carried its own
// `lazily_test::JsonParser` since #lzspecconf, and a TU that pulls in both
// namespaces (every conformance runner does) would find the name ambiguous.
namespace json_detail {

// Throws std::runtime_error on malformed input, matching the msgpack codec's
// failure mode (msgpack.hpp). A frame that does not parse is not a frame.
class JsonParser {
public:
  explicit JsonParser(std::string_view src) : src_(src) {}

  JsonValue parse_document() {
    JsonValue value = parse_value();
    skip_ws();
    if (pos_ != src_.size()) fail("trailing bytes after the top-level value");
    return value;
  }

private:
  std::string_view src_;
  size_t pos_ = 0;

  [[noreturn]] void fail(const char* what) const {
    throw std::runtime_error("json: " + std::string(what) + " at offset " + std::to_string(pos_));
  }

  void skip_ws() {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        ++pos_;
      else
        break;
    }
  }

  char peek() const {
    if (pos_ >= src_.size()) fail("unexpected end of input");
    return src_[pos_];
  }

  void expect(char c) {
    if (peek() != c) fail("unexpected character");
    ++pos_;
  }

  bool literal(std::string_view word) {
    if (src_.size() - pos_ < word.size()) return false;
    if (src_.compare(pos_, word.size(), word) != 0) return false;
    pos_ += word.size();
    return true;
  }

  // Containers are built in place, with the open ones on a stack: a document
  // nests as deep as its author likes. An open container is always the last
  // child of the one before it, so their addresses do not change.
  JsonValue parse_value() {
    JsonValue root;
    std::vector<JsonValue*> open;
    JsonValue* slot = &root;
    for (;;) {
      skip_ws();
      const char first = peek();
      if (first == '{' || first == '[') {
        ++pos_;
        *slot = first == '{' ? JsonValue::empty_object() : JsonValue::empty_array();
        skip_ws();
        if (peek() != (first == '{' ? '}' : ']')) {
          open.push_back(slot);
          slot = next_child(*slot);
          continue;
        }
        ++pos_;
      } else {
        *slot = parse_scalar(first);
      }
      for (;;) {
        if (open.empty()) return root;
        JsonValue& parent = *open.back();
        skip_ws();
        const char c = peek();
        ++pos_;
        if (c == ',') {
          slot = next_child(parent);
          break;
        }
        if (parent.is_object() && c != '}') fail("expected ',' or '}' in object");
        if (parent.is_array() && c != ']') fail("expected ',' or ']' in array");
        open.pop_back();
      }
    }
  }

  // Adds a child to a container, after reading its key if there is one.
  JsonValue* next_child(JsonValue& parent) {
    if (parent.is_array()) return &parent.array.emplace_back();
    skip_ws();
    std::string key = parse_string();
    skip_ws();
    expect(':');
    return &parent.object.emplace_back(std::move(key), JsonValue()).second;
  }

  JsonValue parse_scalar(char first) {
    switch (first) {
    case '"':
      return JsonValue::of_string(parse_string());
    case 't':
      if (!literal("true")) fail("malformed literal");
      return JsonValue::of_bool(true);
    case 'f':
      if (!literal("false")) fail("malformed literal");
      return JsonValue::of_bool(false);
    case 'n':
      if (!literal("null")) fail("malformed literal");
      return JsonValue::null();
    default:
      return parse_number();
    }
  }

  uint32_t hex4() {
    if (src_.size() - pos_ < 4) fail("truncated \\u escape");
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = src_[pos_++];
      v <<= 4;
      if (c >= '0' && c <= '9')
        v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f')
        v |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        v |= static_cast<uint32_t>(c - 'A' + 10);
      else
        fail("bad hex digit in a \\u escape");
    }
    return v;
  }

  static void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
      out += static_cast<char>(cp);
    } else if (cp < 0x800) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  std::string parse_string() {
    expect('"');
    std::string out;
    for (;;) {
      if (pos_ >= src_.size()) fail("unterminated string");
      const char c = src_[pos_++];
      if (c == '"') return out;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (pos_ >= src_.size()) fail("unterminated escape");
      const char esc = src_[pos_++];
      switch (esc) {
      case '"':
        out += '"';
        break;
      case '\\':
        out += '\\';
        break;
      case '/':
        out += '/';
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'u': {
        uint32_t cp = hex4();
        // Surrogate pair: the low half arrives as a separate \u escape.
        if (cp >= 0xD800 && cp <= 0xDBFF && src_.size() - pos_ >= 6 && src_[pos_] == '\\' &&
            src_[pos_ + 1] == 'u') {
          pos_ += 2;
          const uint32_t low = hex4();
          if (low >= 0xDC00 && low <= 0xDFFF)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          else
            pos_ -= 6; // not a pair after all — leave the escape for the caller
        }
        append_utf8(out, cp);
        break;
      }
      default:
        fail("unknown escape");
      }
    }
  }

  JsonValue parse_number() {
    const size_t start = pos_;
    bool floating = false;
    if (pos_ < src_.size() && (src_[pos_] == '-' || src_[pos_] == '+')) ++pos_;
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c >= '0' && c <= '9') {
        ++pos_;
      } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
        floating = floating || c == '.' || c == 'e' || c == 'E';
        ++pos_;
      } else {
        break;
      }
    }
    if (pos_ == start) fail("expected a value");
    const std::string token(src_.substr(start, pos_ - start));
    // An integer above INT64_MAX is kept as a `UInt`, for the one wire field that
    // uses the whole u64 range (`ShmBlobRef.checksum`). `as_int` refuses it, so
    // a `NodeId` in the top half of the range is still never rounded or
    // truncated (protocol.md § NodeId / PeerId, `#lzspecdecoderbound`).
    //
    // An integer outside both ranges is refused here. `std::stoll` and
    // `std::stoull` do that by throwing `std::out_of_range`, which derives
    // from `std::logic_error` and NOT from the `std::runtime_error` this parser
    // raises for every other malformed frame. A caller guarding decode with
    // `catch (const std::runtime_error&)` — the documented error type — missed
    // it entirely and terminated. Route it back through `fail()` so an
    // out-of-range identifier is an ordinary, catchable decode error.
    //
    // `std::invalid_argument` needs the same routing for the same reason. The
    // scan above accepts any run of digits, signs, dots and exponent markers, so
    // tokens `stoll`/`stod` refuse outright — a bare `-`, `+`, `.`, or `e` —
    // reach this call. Those threw `std::invalid_argument`, which is also a
    // `std::logic_error` and also escaped a caller guarding decode with
    // `catch (const std::runtime_error&)`: a one-byte malformed frame
    // terminated the process instead of being reported as a decode error.
    //
    // The other half is that `stoll`/`stod` do not report a PARTIAL parse at
    // all — they consume the longest valid prefix and return it. `1e+` decoded
    // as `1`, and `1.2.3` as `1.2`: a malformed number arrived as a plausible
    // one, which is worse than a refusal because nothing downstream can tell.
    // `consumed` is what closes that: the conversion must have used the WHOLE
    // token the scan claimed.
    std::size_t consumed = 0;
    try {
      if (floating) {
        const double value = std::stod(token, &consumed);
        if (consumed != token.size()) fail(("`" + token + "` is not a number").c_str());
        return JsonValue::of_double(value);
      }
      // `std::stoull` negates a token with a minus sign instead of refusing it.
      if (token[0] != '-') {
        const unsigned long long value = std::stoull(token, &consumed);
        if (consumed != token.size()) fail(("`" + token + "` is not a number").c_str());
        return JsonValue::of_uint(static_cast<uint64_t>(value));
      }
      const long long value = std::stoll(token, &consumed);
      if (consumed != token.size()) fail(("`" + token + "` is not a number").c_str());
      return JsonValue::of_int(static_cast<int64_t>(value));
    } catch (const std::out_of_range&) {
      fail("number is outside the range this decoder represents exactly");
    } catch (const std::invalid_argument&) {
      fail(("`" + token + "` is not a number").c_str());
    }
  }
};

} // namespace json_detail

inline JsonValue json_parse(std::string_view text) {
  return json_detail::JsonParser(text).parse_document();
}

} // namespace lazily

#endif // LAZILY_JSON_HPP
