// Round-trip tests for the lazily msgpack codec — covers every variant branch
// of the IpcMessage tree (Snapshot / Delta / CrdtSync) and the optional-key
// present/absent cases. Asserts both decoded field values and canonical
// re-encode equality: encode(decode(encode(x))) == encode(x).
#include <lazily/lazily.hpp>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lazily;

static int test_count = 0;
static int test_passed = 0;
#define TEST(name)                                                                                 \
  static void name();                                                                              \
  struct name##_runner {                                                                           \
    name##_runner() {                                                                              \
      ++test_count;                                                                                \
      name();                                                                                      \
      ++test_passed;                                                                               \
    }                                                                                              \
  } name##_instance;                                                                               \
  static void name()

static bool reencode_equal(const IpcMessage& m) {
  auto b1 = encode(m);
  IpcMessage m2 = decode(b1);
  auto b2 = encode(m2);
  return b1 == b2;
}

// Positional codec round-trip + cross-format interop (#lzcpppositionalcodec).
// Asserts:
//   - encode_positional → decode yields the same message
//   - encode_positional frames are strictly smaller than string-keyed frames
//   - legacy decode (string-keyed path) is still selectable via top-level
//     MAP kind, and positional via ARRAY kind, automatically.
static bool reencode_positional_equal(const IpcMessage& m) {
  auto b1 = encode_positional(m);
  IpcMessage m2 = decode(b1);
  auto b2 = encode_positional(m2);
  return b1 == b2;
}

static bool positional_shrinks(const IpcMessage& m) {
  return encode_positional(m).size() < encode(m).size();
}

TEST(test_snapshot_roundtrip) {
  Snapshot s;
  s.epoch = 7;
  s.nodes.push_back({10, "cell", NodeStatePayload{{1, 2, 3, 4}}, NodeKey::create("doc/a")});
  s.nodes.push_back({11, "blob", NodeStateSharedBlob{{5, 6, 7, 8, 9}}, std::nullopt});
  s.nodes.push_back({12, "opaque", NodeStateOpaque{}, NodeKey::create("doc/b/c")});
  s.edges.push_back({10, 11});
  s.edges.push_back({11, 12});
  s.roots = {10};

  IpcMessage m = IpcMessageSnapshot{std::move(s)};
  auto bytes = encode(m);
  assert(!bytes.empty());
  Snapshot d = std::get<IpcMessageSnapshot>(decode(bytes)).value;
  assert(d.epoch == 7);
  assert(d.nodes.size() == 3);
  assert(d.nodes[0].node == 10 && d.nodes[0].type_tag == "cell");
  assert(std::holds_alternative<NodeStatePayload>(d.nodes[0].state));
  assert((std::get<NodeStatePayload>(d.nodes[0].state).bytes == std::vector<uint8_t>{1, 2, 3, 4}));
  assert(d.nodes[0].key.has_value() && d.nodes[0].key->path() == "doc/a");
  assert(std::holds_alternative<NodeStateSharedBlob>(d.nodes[1].state));
  assert(!d.nodes[1].key.has_value()); // optional absent → nil → nullopt
  const auto& blob = std::get<NodeStateSharedBlob>(d.nodes[1].state).blob;
  assert(blob.offset == 5 && blob.checksum == 9);
  assert(std::holds_alternative<NodeStateOpaque>(d.nodes[2].state));
  assert(d.nodes[2].key.has_value() && d.nodes[2].key->path() == "doc/b/c");
  assert(d.edges.size() == 2 && d.edges[1].dependency == 12);
  assert(d.roots == std::vector<NodeId>{10});
  assert(reencode_equal(m));
}

TEST(test_delta_all_ops_roundtrip) {
  Delta delta;
  delta.base_epoch = 3;
  delta.epoch = 4;
  delta.ops.push_back(DeltaOpCellSet{20, IpcValueInline{{0xAA, 0xBB}}});
  delta.ops.push_back(DeltaOpSlotValue{21, IpcValueSharedBlob{{1, 2, 3, 4, 5}}});
  delta.ops.push_back(DeltaOpInvalidate{22});
  delta.ops.push_back(DeltaOpNodeAdd{23, "slot", NodeStatePayload{{9}}, NodeKey::create("k/x")});
  delta.ops.push_back(DeltaOpNodeRemove{24});
  delta.ops.push_back(DeltaOpEdgeAdd{25, 26});
  delta.ops.push_back(DeltaOpEdgeRemove{27, 28});

  IpcMessage m = IpcMessageDelta{std::move(delta)};
  auto bytes = encode(m);
  Delta d = std::get<IpcMessageDelta>(decode(bytes)).value;
  assert(d.base_epoch == 3 && d.epoch == 4);
  assert(d.ops.size() == 7);
  assert(std::holds_alternative<DeltaOpCellSet>(d.ops[0]));
  assert(
      (ipc_value_equal(std::get<DeltaOpCellSet>(d.ops[0]).payload, IpcValueInline{{0xAA, 0xBB}})));
  assert(std::holds_alternative<DeltaOpSlotValue>(d.ops[1]));
  assert(std::holds_alternative<DeltaOpInvalidate>(d.ops[2]));
  auto& na = std::get<DeltaOpNodeAdd>(d.ops[3]);
  assert(na.node == 23 && na.type_tag == "slot" && na.key.has_value() && na.key->path() == "k/x");
  assert(std::holds_alternative<DeltaOpNodeRemove>(d.ops[4]));
  assert(std::holds_alternative<DeltaOpEdgeAdd>(d.ops[5]) &&
         std::get<DeltaOpEdgeAdd>(d.ops[5]).dependency == 26);
  assert(std::holds_alternative<DeltaOpEdgeRemove>(d.ops[6]) &&
         std::get<DeltaOpEdgeRemove>(d.ops[6]).dependent == 27);
  assert(reencode_equal(m));
}

TEST(test_crdt_sync_roundtrip) {
  CrdtSync c;
  c.frontier.push_back({1, {100, 2, 1}});
  c.frontier.push_back({2, {200, 0, 2}});
  c.ops.push_back({30, NodeKey::create("crdt/y"), {150, 1, 1}, IpcValueInline{{1, 2}}});
  c.ops.push_back({31, std::nullopt, {160, 0, 1}, IpcValueSharedBlob{{7, 8, 9, 8, 7}}});

  IpcMessage m = IpcMessageCrdtSync{std::move(c)};
  auto bytes = encode(m);
  CrdtSync d = std::get<IpcMessageCrdtSync>(decode(bytes)).value;
  assert(d.frontier.size() == 2);
  assert(d.frontier[0].peer == 1 && d.frontier[0].stamp.wall_time == 100);
  assert(d.frontier[1].stamp.peer == 2);
  assert(d.ops.size() == 2);
  assert(d.ops[0].node == 30 && d.ops[0].key.has_value() && d.ops[0].key->path() == "crdt/y");
  assert(d.ops[0].stamp.logical == 1);
  assert(!d.ops[1].key.has_value());
  assert((ipc_value_equal(d.ops[1].state, IpcValueSharedBlob{{7, 8, 9, 8, 7}})));
  assert(reencode_equal(m));
}

// A round-trip alone cannot distinguish the canonical [peer, stamp] frontier
// tuple from a self-consistent but incompatible {peer, stamp} implementation.
// Inspect the encoder shape independently, then feed the decoder a separately
// constructed canonical frame. The keyless op also pins required `key: nil`.
TEST(test_crdt_sync_canonical_wire_shape) {
  CrdtSync c;
  c.frontier.push_back({7, {100, 2, 7}});
  c.ops.push_back({30, std::nullopt, {150, 1, 7}, IpcValueInline{{1, 2}}});

  MsgPacker encoded;
  pack_crdt_sync(encoded, c);
  MsgUnpacker wire(encoded.bytes());
  assert(wire.read_map_header() == 2);
  assert(wire.read_str() == "frontier");
  assert(wire.read_array_header() == 1);
  assert(wire.peek_kind() == MsgUnpacker::Kind::Array);
  assert(wire.read_array_header() == 2);
  assert(wire.read_i64() == 7);
  wire.skip(); // WireStamp
  assert(wire.read_str() == "ops");
  assert(wire.read_array_header() == 1);
  assert(wire.read_map_header() == 4);
  assert(wire.read_str() == "node");
  assert(wire.read_i64() == 30);
  assert(wire.read_str() == "key");
  assert(wire.peek_kind() == MsgUnpacker::Kind::Nil);
  wire.expect_nil();
  assert(wire.read_str() == "stamp");
  wire.skip();
  assert(wire.read_str() == "state");
  wire.skip();
  assert(wire.eof());

  MsgPacker canonical;
  canonical.map_header(2);
  canonical.str("frontier");
  canonical.array_header(1);
  canonical.array_header(2);
  canonical.i64(9);
  pack_wire_stamp(canonical, {200, 3, 9});
  canonical.str("ops");
  canonical.array_header(1);
  canonical.map_header(4);
  canonical.str("node");
  canonical.i64(31);
  canonical.str("key");
  canonical.nil();
  canonical.str("stamp");
  pack_wire_stamp(canonical, {210, 4, 9});
  canonical.str("state");
  pack_ipc_value(canonical, IpcValueInline{{3, 4}});

  MsgUnpacker input(canonical.bytes());
  CrdtSync decoded = unpack_crdt_sync(input);
  assert(input.eof());
  assert(decoded.frontier.size() == 1);
  assert(decoded.frontier[0].peer == 9);
  assert(decoded.frontier[0].stamp.wall_time == 200);
  assert(decoded.ops.size() == 1);
  assert(decoded.ops[0].node == 31);
  assert(!decoded.ops[0].key.has_value());
  assert((ipc_value_equal(decoded.ops[0].state, IpcValueInline{{3, 4}})));
}

// ── Positional codec (#lzcpppositionalcodec) ──

TEST(test_positional_snapshot_roundtrip) {
  Snapshot s;
  s.epoch = 7;
  s.nodes.push_back({10, "cell", NodeStatePayload{{1, 2, 3, 4}}, NodeKey::create("doc/a")});
  s.nodes.push_back({11, "blob", NodeStateSharedBlob{{5, 6, 7, 8, 9}}, std::nullopt});
  s.nodes.push_back({12, "opaque", NodeStateOpaque{}, NodeKey::create("doc/b/c")});
  s.edges.push_back({10, 11});
  s.edges.push_back({11, 12});
  s.roots = {10};

  IpcMessage m = IpcMessageSnapshot{std::move(s)};
  auto bytes = encode_positional(m);
  assert(!bytes.empty());
  // Top-level byte must be a fixarray (0x90 | 3) — positional envelope.
  assert((bytes[0] & 0xf0) == 0x90 && (bytes[0] & 0x0f) == 3);
  Snapshot d = std::get<IpcMessageSnapshot>(decode(bytes)).value;
  assert(d.epoch == 7);
  assert(d.nodes.size() == 3);
  assert(d.nodes[0].node == 10 && d.nodes[0].type_tag == "cell");
  assert(std::holds_alternative<NodeStatePayload>(d.nodes[0].state));
  assert((std::get<NodeStatePayload>(d.nodes[0].state).bytes == std::vector<uint8_t>{1, 2, 3, 4}));
  assert(d.nodes[0].key.has_value() && d.nodes[0].key->path() == "doc/a");
  assert(std::holds_alternative<NodeStateSharedBlob>(d.nodes[1].state));
  assert(!d.nodes[1].key.has_value());
  const auto& blob = std::get<NodeStateSharedBlob>(d.nodes[1].state).blob;
  assert(blob.offset == 5 && blob.checksum == 9 && blob.backend == BlobBackendKind::Shm);
  assert(std::holds_alternative<NodeStateOpaque>(d.nodes[2].state));
  assert(d.nodes[2].key.has_value() && d.nodes[2].key->path() == "doc/b/c");
  assert(d.edges.size() == 2 && d.edges[1].dependency == 12);
  assert(d.roots == std::vector<NodeId>{10});
  assert(reencode_positional_equal(m));
  assert(positional_shrinks(m));
}

TEST(test_positional_delta_all_ops_roundtrip) {
  Delta delta;
  delta.base_epoch = 3;
  delta.epoch = 4;
  delta.ops.push_back(DeltaOpCellSet{20, IpcValueInline{{0xAA, 0xBB}}});
  delta.ops.push_back(DeltaOpSlotValue{21, IpcValueSharedBlob{{1, 2, 3, 4, 5}}});
  delta.ops.push_back(DeltaOpInvalidate{22});
  delta.ops.push_back(DeltaOpNodeAdd{23, "slot", NodeStatePayload{{9}}, NodeKey::create("k/x")});
  delta.ops.push_back(DeltaOpNodeRemove{24});
  delta.ops.push_back(DeltaOpEdgeAdd{25, 26});
  delta.ops.push_back(DeltaOpEdgeRemove{27, 28});

  IpcMessage m = IpcMessageDelta{std::move(delta)};
  auto bytes = encode_positional(m);
  Delta d = std::get<IpcMessageDelta>(decode(bytes)).value;
  assert(d.base_epoch == 3 && d.epoch == 4);
  assert(d.ops.size() == 7);
  assert(std::holds_alternative<DeltaOpCellSet>(d.ops[0]));
  assert(
      (ipc_value_equal(std::get<DeltaOpCellSet>(d.ops[0]).payload, IpcValueInline{{0xAA, 0xBB}})));
  assert(std::holds_alternative<DeltaOpSlotValue>(d.ops[1]));
  assert(std::holds_alternative<DeltaOpInvalidate>(d.ops[2]));
  auto& na = std::get<DeltaOpNodeAdd>(d.ops[3]);
  assert(na.node == 23 && na.type_tag == "slot" && na.key.has_value() && na.key->path() == "k/x");
  assert(std::holds_alternative<DeltaOpNodeRemove>(d.ops[4]));
  assert(std::holds_alternative<DeltaOpEdgeAdd>(d.ops[5]) &&
         std::get<DeltaOpEdgeAdd>(d.ops[5]).dependency == 26);
  assert(std::holds_alternative<DeltaOpEdgeRemove>(d.ops[6]) &&
         std::get<DeltaOpEdgeRemove>(d.ops[6]).dependent == 27);
  assert(reencode_positional_equal(m));
  assert(positional_shrinks(m));
}

TEST(test_positional_crdt_sync_roundtrip) {
  CrdtSync c;
  c.frontier.push_back({1, {100, 2, 1}});
  c.frontier.push_back({2, {200, 0, 2}});
  c.ops.push_back({30, NodeKey::create("crdt/y"), {150, 1, 1}, IpcValueInline{{1, 2}}});
  c.ops.push_back({31, std::nullopt, {160, 0, 1}, IpcValueSharedBlob{{7, 8, 9, 8, 7}}});

  IpcMessage m = IpcMessageCrdtSync{std::move(c)};
  auto bytes = encode_positional(m);
  CrdtSync d = std::get<IpcMessageCrdtSync>(decode(bytes)).value;
  assert(d.frontier.size() == 2);
  assert(d.frontier[0].peer == 1 && d.frontier[0].stamp.wall_time == 100);
  assert(d.frontier[1].stamp.peer == 2);
  assert(d.ops.size() == 2);
  assert(d.ops[0].node == 30 && d.ops[0].key.has_value() && d.ops[0].key->path() == "crdt/y");
  assert(d.ops[0].stamp.logical == 1);
  assert(!d.ops[1].key.has_value());
  assert((ipc_value_equal(d.ops[1].state, IpcValueSharedBlob{{7, 8, 9, 8, 7}})));
  assert(reencode_positional_equal(m));
  assert(positional_shrinks(m));
}

TEST(test_positional_control_frames_roundtrip) {
  IpcMessage resync = IpcMessageResyncRequest{ResyncRequest{42}};
  IpcMessage ack = IpcMessageOutboxAck{OutboxAck{99}};

  auto rb = encode_positional(resync);
  auto ab = encode_positional(ack);
  assert(std::get<IpcMessageResyncRequest>(decode(rb)).value.from_epoch == 42);
  assert(std::get<IpcMessageOutboxAck>(decode(ab)).value.through_epoch == 99);
  assert(reencode_positional_equal(resync));
  assert(reencode_positional_equal(ack));
}

TEST(test_positional_and_legacy_interoperate) {
  // A legacy-encoded frame must round-trip through decode() and vice versa;
  // decode() auto-detects MAP vs ARRAY at the top level.
  Snapshot s;
  s.epoch = 5;
  s.nodes.push_back({1, "cell", NodeStatePayload{{9, 9}}, NodeKey::create("p/q")});
  s.roots = {1};
  IpcMessage m = IpcMessageSnapshot{std::move(s)};

  auto legacy_bytes = encode(m);
  auto pos_bytes = encode_positional(m);
  // Top-level discriminator differs (map vs fixarray).
  assert((legacy_bytes[0] & 0xf0) == 0x80);
  assert((pos_bytes[0] & 0xf0) == 0x90);

  // Either flavor decodes through the same `decode()` to the same Snapshot.
  Snapshot from_legacy = std::get<IpcMessageSnapshot>(decode(legacy_bytes)).value;
  Snapshot from_pos = std::get<IpcMessageSnapshot>(decode(pos_bytes)).value;
  assert(from_legacy.epoch == 5 && from_pos.epoch == 5);
  assert(from_legacy.nodes[0].node == 1 && from_pos.nodes[0].node == 1);
  assert(from_pos.nodes[0].key->path() == "p/q");
}

// ─────────────────────────────────────────────────────────────────────────────
// Fail-open audit of the codec's dispatch surface.
//
// The library-side counterpart to the runner sweep. Each test below names one
// site and asserts the verdict recorded in the header comment beside it, so a
// deliberate leniency and a forgotten one stop looking alike from the outside.
// ─────────────────────────────────────────────────────────────────────────────

template <typename F> static bool throws_runtime_error(F&& f) {
  try {
    f();
  } catch (const std::runtime_error&) {
    return true;
  } catch (...) {
    return false; // wrong type is a failure, not a pass
  }
  return false;
}

// INTENTIONAL: an unknown FIELD is skipped (forward compatibility).
// FAIL CLOSED: an unknown DISCRIMINATOR is refused.
TEST(codec_forward_compat_and_closed_discriminators) {
  // (a) The leniency. A WireStamp map carrying a field this reader predates
  //     decodes, and the fields it does know survive intact.
  {
    MsgPacker p;
    p.map_header(4);
    p.str("wall_time");
    p.i64(11);
    p.str("logical");
    p.i64(22);
    p.str("peer");
    p.i64(33);
    p.str("a_field_from_a_newer_writer");
    p.str("ignored");
    MsgUnpacker u(p.bytes());
    WireStamp s = unpack_wire_stamp(u);
    assert(s.wall_time == 11 && s.logical == 22 && s.peer == 33);
  }

  // A NodeState map with the given `kind`, or with no `kind` field at all.
  auto node_state_frame = [](std::optional<int64_t> kind) {
    MsgPacker p;
    p.map_header(kind ? 2 : 1);
    if (kind) {
      p.str("kind");
      p.i64(*kind);
    }
    p.str("bytes");
    p.bin(std::vector<uint8_t>{7, 7});
    return std::move(p).take();
  };
  auto ipc_value_frame = [](std::optional<int64_t> kind) {
    MsgPacker p;
    p.map_header(kind ? 2 : 1);
    if (kind) {
      p.str("kind");
      p.i64(*kind);
    }
    p.str("bytes");
    p.bin(std::vector<uint8_t>{8, 8});
    return std::move(p).take();
  };

  // (b) The three NodeState kinds this codec writes still decode.
  {
    auto payload = node_state_frame(0);
    MsgUnpacker u(payload);
    assert(std::holds_alternative<NodeStatePayload>(unpack_node_state(u)));
    auto opaque = node_state_frame(2);
    MsgUnpacker u2(opaque);
    assert(std::holds_alternative<NodeStateOpaque>(unpack_node_state(u2)));
  }
  // (c) An unknown NodeState kind is refused, not folded into `Opaque`.
  {
    auto frame = node_state_frame(7);
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_node_state(u);
    }));
  }
  // (d) A NodeState map with NO discriminator is refused. It used to decode as
  //     `Opaque` — a real variant meaning "body deliberately not carried".
  {
    auto frame = node_state_frame(std::nullopt);
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_node_state(u);
    }));
  }
  // (e) IpcValue: kind 0 and 1 decode; anything else is refused. The old code
  //     tested only kind 0, so every other value became a `SharedBlob` holding
  //     a zero-initialised descriptor.
  {
    auto inl = ipc_value_frame(0);
    MsgUnpacker u(inl);
    assert(std::holds_alternative<IpcValueInline>(unpack_ipc_value(u)));
  }
  {
    auto frame = ipc_value_frame(9);
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_ipc_value(u);
    }));
  }
  {
    auto frame = ipc_value_frame(std::nullopt);
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_ipc_value(u);
    }));
  }
}

// INTENTIONAL: `peek_kind` classifies a tag lazily never writes as `Other`
// rather than throwing; every path that consumes the byte still refuses it.
TEST(msgpack_other_kind_is_classified_then_refused) {
  const std::vector<uint8_t> fixext1{0xd4, 0x00, 0x00}; // fixext 1: type 0, one byte
  MsgUnpacker peek(fixext1);
  assert(peek.peek_kind() == MsgUnpacker::Kind::Other);
  assert(throws_runtime_error([&] {
    MsgUnpacker u(fixext1);
    u.skip();
  }));
  assert(throws_runtime_error([&] {
    MsgUnpacker u(fixext1);
    (void)u.read_i64();
  }));
}

// FAIL CLOSED: `nil` means absent, but a PRESENT key that is not a valid
// NodeKey path is refused instead of quietly decoding as absent.
TEST(codec_refuses_an_invalid_nodekey_path) {
  auto key_frame = [](std::string_view path) {
    MsgPacker p;
    p.str(path);
    return std::move(p).take();
  };
  auto nil_frame = [] {
    MsgPacker p;
    p.nil();
    return std::move(p).take();
  };

  // The leniency that must survive (`#lzkeynullstrict`): nil decodes as absent.
  {
    auto frame = nil_frame();
    MsgUnpacker u(frame);
    assert(!unpack_optional_node_key(u).has_value());
    MsgUnpacker u2(frame);
    assert(!unpack_optional_node_key_positional(u2).has_value());
  }
  // A valid path still decodes.
  {
    auto frame = key_frame("doc/a/b");
    MsgUnpacker u(frame);
    assert(unpack_optional_node_key(u)->path() == "doc/a/b");
  }
  // An invalid path is refused by BOTH msgpack forms, matching json_codec.hpp.
  for (const char* bad : {"", "doc//b", "/leading", "trailing/"}) {
    auto frame = key_frame(bad);
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_optional_node_key(u);
    }));
    assert(throws_runtime_error([&] {
      MsgUnpacker u(frame);
      (void)unpack_optional_node_key_positional(u);
    }));
  }
  // A whole frame carrying one is refused, not silently stripped of its key.
  {
    MsgPacker p;
    p.map_header(2);
    p.str("type");
    p.i64(0);
    p.str("value");
    p.map_header(4);
    p.str("epoch");
    p.i64(1);
    p.str("nodes");
    p.array_header(1);
    p.map_header(4);
    p.str("node");
    p.i64(1);
    p.str("type_tag");
    p.str("cell");
    p.str("state");
    p.map_header(1);
    p.str("kind");
    p.i64(2);
    p.str("key");
    p.str("doc//b");
    p.str("edges");
    p.array_header(0);
    p.str("roots");
    p.array_header(0);
    const auto frame = std::move(p).take();
    assert(throws_runtime_error([&] { (void)decode(frame); }));
  }
}

// FAIL CLOSED: a token `stoll`/`stod` refuses must surface as the parser's own
// `std::runtime_error`, not as the `std::logic_error` those functions throw.
// A caller guarding decode with `catch (const std::runtime_error&)` — the
// documented error type — used to miss it and terminate.
TEST(json_parse_refuses_a_malformed_number_as_a_decode_error) {
  for (const char* text : {"-", "+", ".", "e", "-."}) {
    assert(throws_runtime_error([&] { (void)json_parse(text); }));
  }
  // Partial parses. `stoll`/`stod` consume the longest valid prefix and report
  // nothing, so these used to decode as 1, 1.2 and 1 respectively.
  //
  // Both branches must be probed. The number scan sets `floating` only on
  // `.`/`e`/`E`, so every token below that contains one exercises `stod` and
  // NONE of them reaches `stoll` — an all-floating list leaves the integer
  // branch's check unfalsifiable. `1-2` and `12+34` are the integer probes:
  // interior signs keep `floating` false, and `stoll` stops at the sign.
  for (const char* floating : {"1e+", "1.2.3", "1..2", "1e", "--1", "1.2e"}) {
    assert(throws_runtime_error([&] { (void)json_parse(floating); }));
  }
  for (const char* integral : {"1-2", "12+34", "1-", "5+"}) {
    assert(throws_runtime_error([&] { (void)json_parse(integral); }));
  }
  // The out-of-range half of the same contract, already covered by
  // `#lzspecdecoderbound`, must keep working.
  assert(throws_runtime_error([&] { (void)json_parse("99999999999999999999999"); }));
  // And well-formed numbers still parse.
  assert(json_parse("-12").integer == -12);
  assert(json_parse("1e2").real == 100.0);
}

// FAIL CLOSED: every `Codec` variant maps to its OWN token. Written as an
// exhaustive switch so a variant added later cannot inherit `msgpack`.
TEST(codec_token_is_distinct_per_variant) {
  assert(std::string(codec_token(Codec::Json)) == "json");
  assert(std::string(codec_token(Codec::MsgPack)) == "msgpack");
  assert(std::string(codec_token(Codec::Json)) != std::string(codec_token(Codec::MsgPack)));
  // Round-trip: the token a peer advertises resolves back to the same variant.
  assert(codec_from_token(codec_token(Codec::Json)) == Codec::Json);
  assert(codec_from_token(codec_token(Codec::MsgPack)) == Codec::MsgPack);
  // And an unspoken token fails the handshake rather than defaulting.
  assert(!codec_from_token("postcard").has_value());
  assert(!codec_from_token("").has_value());
}

// -- QueueCell op-log DeltaOps (`#lzdeltaqueueops`, protocol.md `#queue-oplog`) --
//
// QueuePush / QueuePop / QueueClose are ordinary DeltaOp variants. Each must
// round-trip through EVERY codec this binding ships: the private string-keyed
// msgpack map form, the private positional form, the `json` reference wire and
// the `msgpack` cross-language wire.
static Delta queue_ops_delta() {
  Delta d;
  d.base_epoch = 8;
  d.epoch = 9;
  d.ops.push_back(DeltaOpQueuePush{6, IpcValueInline{{97}}});
  d.ops.push_back(DeltaOpQueuePush{6, IpcValueSharedBlob{{40, 3, 1, 9, 77}}});
  d.ops.push_back(DeltaOpQueuePop{6});
  d.ops.push_back(DeltaOpQueueClose{6});
  return d;
}

static void assert_queue_ops(const Delta& d) {
  assert(d.base_epoch == 8 && d.epoch == 9);
  assert(d.ops.size() == 4);
  const auto* push = std::get_if<DeltaOpQueuePush>(&d.ops[0]);
  assert(push != nullptr && push->node == 6);
  assert(ipc_value_equal(push->payload, IpcValueInline{{97}}));
  const auto* spilled = std::get_if<DeltaOpQueuePush>(&d.ops[1]);
  assert(spilled != nullptr && spilled->node == 6);
  const auto* blob = std::get_if<IpcValueSharedBlob>(&spilled->payload);
  assert(blob != nullptr && blob->blob.offset == 40 && blob->blob.checksum == 77);
  const auto* pop = std::get_if<DeltaOpQueuePop>(&d.ops[2]);
  assert(pop != nullptr && pop->node == 6);
  const auto* close = std::get_if<DeltaOpQueueClose>(&d.ops[3]);
  assert(close != nullptr && close->node == 6);
  assert(std::string(delta_op_variant_name(d.ops[0])) == "QueuePush");
  assert(std::string(delta_op_variant_name(d.ops[2])) == "QueuePop");
  assert(std::string(delta_op_variant_name(d.ops[3])) == "QueueClose");
}

TEST(queue_delta_ops_roundtrip_private_map_codec) {
  IpcMessage m = IpcMessageDelta{queue_ops_delta()};
  Delta d = std::get<IpcMessageDelta>(decode(encode(m))).value;
  assert_queue_ops(d);
  assert(d == queue_ops_delta());
  assert(reencode_equal(m));
}

TEST(queue_delta_ops_roundtrip_private_positional_codec) {
  IpcMessage m = IpcMessageDelta{queue_ops_delta()};
  auto bytes = encode_positional(m);
  Delta d = std::get<IpcMessageDelta>(decode(bytes)).value;
  assert_queue_ops(d);
  assert(d == queue_ops_delta());
  assert(encode_positional(IpcMessage{IpcMessageDelta{d}}) == bytes);
}

TEST(queue_delta_ops_roundtrip_json_wire) {
  IpcMessage m = IpcMessageDelta{queue_ops_delta()};
  const std::string text = encode_json(m);
  // External tags with CellSet's / Invalidate's body shapes, named per spec.
  assert(text.find("\"QueuePush\"") != std::string::npos);
  assert(text.find("\"QueuePop\"") != std::string::npos);
  assert(text.find("\"QueueClose\"") != std::string::npos);
  Delta d = std::get<IpcMessageDelta>(decode_json(text)).value;
  assert_queue_ops(d);
  assert(encode_json(IpcMessage{IpcMessageDelta{d}}) == text);
}

TEST(queue_delta_ops_roundtrip_msgpack_wire) {
  IpcMessage m = IpcMessageDelta{queue_ops_delta()};
  const auto bytes = encode_msgpack(m);
  Delta d = std::get<IpcMessageDelta>(decode_msgpack(bytes)).value;
  assert_queue_ops(d);
  assert(encode_msgpack(IpcMessage{IpcMessageDelta{d}}) == bytes);
}

// The json/msgpack wire decoders require every body field, exactly as for
// CellSet / Invalidate: a QueuePush without `node` or `payload`, and a
// QueuePop / QueueClose without `node`, are refused rather than defaulted.
// (Unknown body fields are tolerated for EVERY DeltaOp variant — forward
// compatibility — so the queue variants are not stricter than the rest.)
TEST(queue_delta_ops_json_decoder_requires_node_and_payload) {
  auto frame = [](const std::string& op) {
    return std::string(R"({"Delta":{"base_epoch":0,"epoch":1,"ops":[)") + op + "]}}";
  };
  // Well-formed control: these decode.
  (void)decode_json(frame(R"({"QueuePush":{"node":6,"payload":{"Inline":[97]}}})"));
  (void)decode_json(frame(R"({"QueuePop":{"node":6}})"));
  (void)decode_json(frame(R"({"QueueClose":{"node":6}})"));
  assert(throws_runtime_error(
      [&] { (void)decode_json(frame(R"({"QueuePush":{"payload":{"Inline":[97]}}})")); }));
  assert(throws_runtime_error([&] { (void)decode_json(frame(R"({"QueuePush":{"node":6}})")); }));
  assert(throws_runtime_error([&] { (void)decode_json(frame(R"({"QueuePop":{}})")); }));
  assert(throws_runtime_error([&] { (void)decode_json(frame(R"({"QueueClose":{}})")); }));
  assert(throws_runtime_error([&] { (void)decode_json(frame(R"({"QueuePop":6})")); }));
  // A near-miss tag is still an unknown variant, not a queue op.
  assert(throws_runtime_error([&] { (void)decode_json(frame(R"({"QueueDrain":{"node":6}})")); }));
}

// The private positional form refuses a truncated queue-op field list.
TEST(queue_delta_ops_positional_decoder_refuses_short_fields) {
  for (int64_t kind : {7, 8, 9}) {
    MsgPacker p;
    p.array_header(2);
    p.i64(kind);
    p.array_header(0);
    auto bytes = std::move(p).take();
    assert(throws_runtime_error([&] {
      MsgUnpacker u(bytes);
      (void)unpack_delta_op_positional(u);
    }));
  }
}

// QueuePush's payload is an IpcValue spilled exactly like CellSet's, and the
// spilled descriptor resolves back to the original bytes. QueuePop/QueueClose
// carry no bytes and are left untouched.
TEST(queue_push_payload_spills_and_resolves_like_cellset) {
  InProcessBackend backend;
  const std::vector<uint8_t> big(64, 0x5A);
  Delta delta;
  delta.base_epoch = 0;
  delta.epoch = 1;
  delta.ops.push_back(DeltaOpCellSet{5, IpcValueInline{big}});
  delta.ops.push_back(DeltaOpQueuePush{6, IpcValueInline{big}});
  delta.ops.push_back(DeltaOpQueuePush{6, IpcValueInline{{1, 2}}}); // under threshold
  delta.ops.push_back(DeltaOpQueuePop{6});
  delta.ops.push_back(DeltaOpQueueClose{6});
  IpcMessage m = IpcMessageDelta{std::move(delta)};

  const size_t spilled = spill(m, backend, 32);
  assert(spilled == 2 * big.size()); // CellSet's AND QueuePush's payload

  const Delta& d = std::get<IpcMessageDelta>(m).value;
  const auto& push = std::get<DeltaOpQueuePush>(d.ops[1]);
  assert(std::holds_alternative<IpcValueSharedBlob>(push.payload));
  BlobView view = resolve(push.payload, backend);
  assert(view && view.size == big.size());
  assert(std::vector<uint8_t>(view.data, view.data + view.size) == big);
  assert(std::holds_alternative<IpcValueInline>(std::get<DeltaOpQueuePush>(d.ops[2]).payload));
  assert(std::get<DeltaOpQueuePop>(d.ops[3]).node == 6);
  assert(std::get<DeltaOpQueueClose>(d.ops[4]).node == 6);

  // The spilled frame still round-trips every codec with the descriptor intact.
  assert(std::get<IpcMessageDelta>(decode_json(encode_json(m))).value == d);
  assert(std::get<IpcMessageDelta>(decode_msgpack(encode_msgpack(m))).value == d);
  assert(std::get<IpcMessageDelta>(decode(encode(m))).value == d);
  assert(std::get<IpcMessageDelta>(decode(encode_positional(m))).value == d);
}

// The checksum of a descriptor is a u64 on the wire, and `ShmBlobRef::checksum`
// holds its 64 bits in an int64_t. Half of all checksums have the top bit set.

static const uint64_t kChecksums[] = {
    0, 1, INT64_MAX, uint64_t{1} << 63, 13098019626228322701u, UINT64_MAX,
};

// A Delta that carries one descriptor, with the checksum given as JSON text, as
// another binding writes it.
static std::string checksum_frame(const std::string& checksum) {
  return R"({"Delta":{"base_epoch":8,"epoch":9,"ops":[{"SlotValue":{"node":7,"payload":)"
         R"({"SharedBlob":{"offset":40,"len":17,"generation":2,"epoch":5,"checksum":)" +
         checksum + "}}}}]}}";
}

static IpcMessage checksum_message(uint64_t checksum) {
  Delta delta;
  delta.base_epoch = 8;
  delta.epoch = 9;
  delta.ops.push_back(
      DeltaOpSlotValue{7, IpcValueSharedBlob{{40, 17, 2, 5, static_cast<int64_t>(checksum)}}});
  return IpcMessageDelta{std::move(delta)};
}

static uint64_t checksum_of(const IpcMessage& message) {
  const Delta& delta = std::get<IpcMessageDelta>(message).value;
  const auto& op = std::get<DeltaOpSlotValue>(delta.ops.at(0));
  return static_cast<uint64_t>(std::get<IpcValueSharedBlob>(op.payload).blob.checksum);
}

// The nine bytes of a MessagePack integer with an eight-byte body.
static std::vector<uint8_t> wide_int(uint8_t tag, uint64_t bits) {
  std::vector<uint8_t> out{tag};
  for (int shift = 56; shift >= 0; shift -= 8)
    out.push_back(static_cast<uint8_t>(bits >> shift));
  return out;
}

// Replaces the one occurrence of `from`, and returns false when there is none.
static bool replace_bytes(std::vector<uint8_t>& frame, const std::vector<uint8_t>& from,
                          const std::vector<uint8_t>& to) {
  const auto at = std::search(frame.begin(), frame.end(), from.begin(), from.end());
  if (at == frame.end()) return false;
  std::copy(to.begin(), to.end(), at);
  return true;
}

TEST(blob_checksum_covers_the_u64_range_in_json) {
  for (const uint64_t checksum : kChecksums) {
    const std::string wire = checksum_frame(std::to_string(checksum));
    assert(encode_json(checksum_message(checksum)) == wire);
    assert(checksum_of(decode_json(wire)) == checksum);
  }
}

TEST(blob_checksum_covers_the_u64_range_in_every_msgpack_form) {
  for (const uint64_t checksum : kChecksums) {
    const IpcMessage message = checksum_message(checksum);
    for (const auto& frame :
         {encode_msgpack(message), encode(message), encode_positional(message)}) {
      if (checksum > UINT32_MAX) {
        // `uint 64`, never the signed `int 64`.
        const auto want = wide_int(0xcf, checksum);
        assert(std::search(frame.begin(), frame.end(), want.begin(), want.end()) != frame.end());
      }
    }
    assert(checksum_of(decode_msgpack(encode_msgpack(message))) == checksum);
    assert(checksum_of(decode(encode(message))) == checksum);
    assert(checksum_of(decode(encode_positional(message))) == checksum);
  }
}

TEST(blob_checksum_outside_u64_is_refused) {
  for (const char* checksum : {"-1", "-9223372036854775808", "18446744073709551616", "1.5"})
    assert(throws_runtime_error([&] { (void)decode_json(checksum_frame(checksum)); }));

  auto frame = encode_msgpack(checksum_message(13098019626228322701u));
  assert(replace_bytes(frame, wide_int(0xcf, 13098019626228322701u),
                       wide_int(0xd3, 13098019626228322701u)));
  assert(throws_runtime_error([&] { (void)decode_msgpack(frame); }));

  // The other fields hold no more than 2^63 - 1, and refuse a larger value.
  for (const char* field : {R"("offset":40)", R"("len":17)", R"("generation":2)", R"("epoch":5)"}) {
    std::string wire = checksum_frame("1");
    const std::string from(field);
    const size_t at = wire.find(from);
    assert(at != std::string::npos);
    wire.replace(at, from.size(), from.substr(0, from.find(':') + 1) + "13098019626228322701");
    assert(throws_runtime_error([&] { (void)decode_json(wire); }));
  }
}

TEST(msgpack_read_uint_refuses_a_negative_integer) {
  const std::vector<uint8_t> five{0x05};
  assert(MsgUnpacker(five).read_uint() == 5);
  const std::vector<uint8_t> minus_one{0xff};
  assert(throws_runtime_error([&] { (void)MsgUnpacker(minus_one).read_uint(); }));
}

// `StoredOutbox` keeps private frames on disk. Older versions wrote the upper
// half of the range there as a negative `int 64`.
TEST(blob_checksum_of_an_older_private_frame_still_reads) {
  const uint64_t checksum = 13098019626228322701u;
  const IpcMessage message = checksum_message(checksum);
  for (auto frame : {encode(message), encode_positional(message)}) {
    assert(replace_bytes(frame, wide_int(0xcf, checksum), wide_int(0xd3, checksum)));
    assert(checksum_of(decode(frame)) == checksum);
  }
}

TEST(blob_descriptor_with_a_high_checksum_is_valid_and_resolves) {
  InProcessBackend backend;
  ShmBlobRef ref{};
  std::vector<uint8_t> payload;
  for (int byte = 0; byte < 256 && ref.checksum >= 0; ++byte) {
    payload = {static_cast<uint8_t>(byte)};
    ref = backend.write(payload);
  }
  assert(ref.checksum < 0);
  assert(ShmBlobRef::validate(ref));
  assert(ShmBlobRef::validate(ref, ref.len));
  assert(!ShmBlobRef::validate(ref, ref.len - 1));
  ShmBlobRef negative = ref;
  negative.epoch = -1;
  assert(!ShmBlobRef::validate(negative));

  Delta delta;
  delta.ops.push_back(DeltaOpSlotValue{7, IpcValueSharedBlob{ref}});
  const IpcMessage message = IpcMessageDelta{std::move(delta)};
  for (const auto& read :
       {decode_json(encode_json(message)), decode_msgpack(encode_msgpack(message)),
        decode(encode(message)), decode(encode_positional(message))}) {
    const auto& op = std::get<DeltaOpSlotValue>(std::get<IpcMessageDelta>(read).value.ops.at(0));
    const BlobView view = resolve(op.payload, backend);
    assert(view && std::vector<uint8_t>(view.data, view.data + view.size) == payload);
  }
}

int main() {
  std::cout << "lazily-cpp codec tests: " << test_passed << "/" << test_count << " passed"
            << std::endl;
  return test_passed == test_count ? 0 : 1;
}
