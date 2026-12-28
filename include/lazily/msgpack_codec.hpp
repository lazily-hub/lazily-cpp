#ifndef LAZILY_MSGPACK_CODEC_HPP
#define LAZILY_MSGPACK_CODEC_HPP

#include <lazily/json_codec.hpp>
#include <lazily/msgpack.hpp>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lazily {

// lazily IPC wire codec — `msgpack`, the CROSS-LANGUAGE BINARY DEFAULT
// (`#lzcppmsgpackwire`).
//
// protocol.md § Frame codecs makes `msgpack` MUST-level for every binding and
// spells out that shipping *a* MessagePack codec is not implementing it: the
// codec token names ONE wire — the externally tagged frame (`{"Snapshot": …}`)
// over named-field maps whose keys are the `json` field names, with the same
// omit-when-absent rule for optional fields. codec.hpp packs the same tree as
// an INTERNALLY tagged envelope (`{"type": 0, "value": …}`) with integer `kind`
// discriminators, and also offers a positional array form protocol.md excludes
// outright. That is a private framing that happens to use MessagePack; a peer
// that negotiated `msgpack` with lazily-cpp could not decode its frames. This
// header is the wire the token actually names.
//
// It is built ON json_codec.hpp rather than beside it, and that is the point:
// the two codecs differ only in how a value tree is serialized, never in the
// SHAPE of that tree. Deriving the msgpack frame from `json_from_ipc_message`
// makes the external tags, the field names, and both `NodeKey` rules
// (`NodeSnapshot`/`NodeAdd` omit an absent key, `CrdtOp` always writes it,
// `null` when unset) identical by construction — a second hand-written
// transcription of the same shape is exactly the drift that produced
// codec.hpp's divergence.
//
// Byte payloads are ARRAYS OF INTEGERS, not MessagePack `bin`. That is what the
// reference encoder produces (`rmp_serde` serializes `Vec<u8>` through serde's
// default seq impl) and what its decoder accepts, so emitting or accepting
// `bin` would put lazily-cpp outside the wire it claims to speak.
//
// NOT byte-canonical (§ Frame codecs): a MessagePack map's key order is
// encoder-defined, so conformance is `decode(encode(m)) == m` plus a decode of
// a peer's frame, never a golden byte string. This encoder happens to be
// deterministic — allowed, but not a property any peer may rely on.
//
// Failure mode matches the other two codecs: std::runtime_error.

[[noreturn]] inline void msgpack_codec_fail(const std::string& what) {
  throw std::runtime_error("msgpack codec: " + what);
}

// -- generic DOM <-> MessagePack bridge ---------------------------------------

inline void msgpack_pack_json(MsgPacker& packer, const JsonValue& root) {
  struct Open {
    const JsonValue* value;
    size_t next; // index of the next child
  };
  std::vector<Open> open;
  const JsonValue* value = &root;
  for (;;) {
    switch (value->type) {
    case JsonValue::Type::Null:
      packer.nil();
      break;
    case JsonValue::Type::Bool:
      packer.boolean(value->boolean);
      break;
    case JsonValue::Type::Int:
      packer.i64(value->integer);
      break;
    case JsonValue::Type::UInt:
      packer.u64(static_cast<uint64_t>(value->integer));
      break;
    case JsonValue::Type::Double:
      // No `IpcMessage` field is floating point (§ IpcMessage: every field is an
      // integer, string, or byte sequence). Refusing here keeps a future
      // double-valued field from silently acquiring a wire form nothing agreed
      // on, rather than encoding one this packer cannot read back.
      msgpack_codec_fail("frames carry no floating-point fields");
    case JsonValue::Type::String:
      packer.str(value->string);
      break;
    case JsonValue::Type::Array:
      packer.array_header(static_cast<uint32_t>(value->array.size()));
      open.push_back({value, 0});
      break;
    case JsonValue::Type::Object:
      packer.map_header(static_cast<uint32_t>(value->object.size()));
      open.push_back({value, 0});
      break;
    default:
      msgpack_codec_fail("unknown JSON value type");
    }
    // Go on with the next child of the innermost container that has one left.
    while (!open.empty()) {
      const JsonValue& top = *open.back().value;
      if (open.back().next < (top.is_array() ? top.array.size() : top.object.size())) break;
      open.pop_back();
    }
    if (open.empty()) return;
    Open& top = open.back();
    if (top.value->is_array()) {
      value = &top.value->array[top.next++];
    } else {
      const auto& member = top.value->object[top.next++];
      packer.str(member.first);
      value = &member.second;
    }
  }
}

// Reads one scalar, or the header of a container, whose element count goes to
// `count`.
inline JsonValue msgpack_unpack_head(MsgUnpacker& unpacker, uint32_t& count) {
  switch (unpacker.peek_kind()) {
  case MsgUnpacker::Kind::Nil:
    unpacker.expect_nil();
    return JsonValue::null();
  case MsgUnpacker::Kind::Bool:
    return JsonValue::of_bool(unpacker.read_bool());
  case MsgUnpacker::Kind::Int:
    if (unpacker.peek_above_i64()) return JsonValue::of_uint(unpacker.read_uint());
    return JsonValue::of_int(unpacker.read_i64());
  case MsgUnpacker::Kind::Str:
    return JsonValue::of_string(unpacker.read_str());
  case MsgUnpacker::Kind::Bin:
    // A byte payload arrives as an array of integers on this wire. The
    // reference decoder rejects `bin` in the same position, so accepting it
    // here would make lazily-cpp read frames no conforming peer can produce
    // and no conforming peer can read — a private extension wearing the
    // `msgpack` token, which is the defect this header exists to remove.
    msgpack_codec_fail("byte payloads are arrays of integers on this wire, not msgpack `bin`");
  case MsgUnpacker::Kind::Array:
    count = unpacker.read_array_header();
    return JsonValue::empty_array();
  case MsgUnpacker::Kind::Map:
    count = unpacker.read_map_header();
    return JsonValue::empty_object();
  default:
    msgpack_codec_fail("unsupported MessagePack value in frame");
  }
}

// Containers are built in place, with the open ones on a stack: a peer decides
// how deep a frame nests. An open container is always the last child of the one
// before it, so their addresses do not change.
inline JsonValue msgpack_unpack_json(MsgUnpacker& unpacker) {
  struct Open {
    JsonValue* value;
    uint32_t left; // children still to read
  };
  JsonValue root;
  std::vector<Open> open;
  JsonValue* slot = &root;
  // Values and keys that open containers have announced and that are not read
  // yet. Each takes at least one byte, so a count is worth reserving for only
  // while the frame can hold them all.
  uint64_t owed = 0;
  for (;;) {
    uint32_t count = 0;
    *slot = msgpack_unpack_head(unpacker, count);
    if (count != 0) {
      owed += slot->is_array() ? uint64_t{count} : uint64_t{2} * count;
      if (owed <= unpacker.remaining()) {
        if (slot->is_array())
          slot->array.reserve(count);
        else
          slot->object.reserve(count);
      }
      open.push_back({slot, count});
    }
    while (!open.empty() && open.back().left == 0)
      open.pop_back();
    if (open.empty()) return root;
    JsonValue& parent = *open.back().value;
    --open.back().left;
    --owed;
    if (parent.is_array()) {
      slot = &parent.array.emplace_back();
      continue;
    }
    --owed;
    if (unpacker.peek_kind() != MsgUnpacker::Kind::Str)
      msgpack_codec_fail("named-field maps require string keys");
    slot = &parent.object.emplace_back(unpacker.read_str(), JsonValue()).second;
  }
}

// -- public API ---------------------------------------------------------------

// Schema-less view of a frame's bytes. The named-field rule is a property of
// the ENCODING, so it is invisible to any assertion over a decoded
// `IpcMessage`: a positional encoder round-trips every value correctly and is
// still non-conforming. Conformance runners introspect through this.
inline JsonValue msgpack_to_json(const uint8_t* data, size_t len) {
  MsgUnpacker unpacker(data, len);
  JsonValue value = msgpack_unpack_json(unpacker);
  if (!unpacker.eof()) msgpack_codec_fail("trailing bytes after frame");
  return value;
}
inline JsonValue msgpack_to_json(const std::vector<uint8_t>& bytes) {
  return msgpack_to_json(bytes.data(), bytes.size());
}

inline std::vector<uint8_t> encode_msgpack(const IpcMessage& message) {
  MsgPacker packer;
  msgpack_pack_json(packer, json_from_ipc_message(message));
  return std::move(packer).take();
}

inline IpcMessage decode_msgpack(const uint8_t* data, size_t len) {
  return json_to_ipc_message(msgpack_to_json(data, len));
}
inline IpcMessage decode_msgpack(const std::vector<uint8_t>& bytes) {
  return decode_msgpack(bytes.data(), bytes.size());
}

} // namespace lazily

#endif // LAZILY_MSGPACK_CODEC_HPP
