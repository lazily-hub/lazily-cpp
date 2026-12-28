// Depth of semantic trees, charts and views, whose depth follows a document. The walks are also
// compared with recursive ones on small random inputs.

#include "depth_support.hpp"

#include <lazily/context.hpp>
#include <lazily/sem_tree.hpp>
#include <lazily/statechart.hpp>
#include <lazily/view.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lazily;

namespace {

// ---- semantic tree
int sum_fold(const int& value, const std::vector<int>& kids) {
  int sum = value;
  for (int kid : kids)
    sum += kid;
  return sum;
}

void deep_sem_tree() {
  auto id = [](int i) { return "n" + std::to_string(i); };
  auto build = [&](Context& ctx) {
    auto tree = std::make_unique<SemTree<int, int>>(ctx, id(0), 1, sum_fold);
    for (int i = 1; i < kDepth; ++i)
      tree->add_child(id(i - 1), id(i), 1);
    return tree;
  };
  {
    Context ctx;
    auto tree = build(ctx);
    std::vector<int> seen;
    const auto root = tree->root_handle();
    ctx.effect_void([&](Compute& cv) { seen.push_back(cv.get(root)); });
    tree->set_value(id(kDepth - 1), 5);
    check(tree->value() == kDepth + 4, "sem tree: value");
    check(seen == std::vector<int>{kDepth, kDepth + 4}, "sem tree: effect");
    tree->remove_child(id(0), id(1));
    check(tree->value() == 1 && !tree->node_value(id(kDepth - 1)), "sem tree: remove");
    tree.reset(); // before the context
  }
  std::unique_ptr<SemTree<int, int>> tree;
  {
    Context ctx;
    tree = build(ctx);
    check(tree->value() == kDepth, "sem tree: value");
  }
  tree.reset(); // after the context
}

void random_sem_tree() {
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 rng(seed);
    std::vector<std::string> folds, expected;
    Context ctx;
    using Tree = SemTree<std::string, std::string>;
    Tree tree(ctx, "0", "0", [&](const std::string& value, const std::vector<std::string>& kids) {
      std::string out = value + "(";
      for (const auto& kid : kids)
        out += kid + " ";
      folds.push_back(out + ")");
      return folds.back();
    });
    const int count = 12;
    std::vector<std::vector<int>> below(count);
    std::vector<std::string> values{"0"};
    for (int i = 1; i < count; ++i) {
      const int parent = static_cast<int>(rng() % static_cast<unsigned>(i));
      below[parent].push_back(i);
      values.push_back(std::to_string(i));
      tree.add_child(std::to_string(parent), std::to_string(i), values.back());
    }
    std::set<int> cached;
    std::function<std::string(int)> fold = [&](int i) {
      std::string out = values[i] + "(";
      for (int kid : below[i])
        out += fold(kid) + " ";
      out += ")";
      if (cached.insert(i).second) expected.push_back(out);
      return out;
    };
    // A read computes only what it needs, children first, left to right.
    for (int i : {static_cast<int>(rng() % count), static_cast<int>(rng() % count), 0}) {
      const std::string want = fold(i);
      check(tree.node_value(std::to_string(i)) == want, "random sem tree: value");
      check(folds == expected, "random sem tree: order of folds");
      for (int n = 0; n < count; ++n)
        check(tree.is_cached(std::to_string(n)) == (cached.count(n) > 0),
              "random sem tree: cached");
    }
    const int edited = static_cast<int>(rng() % count);
    values[edited] = "x";
    tree.set_value(std::to_string(edited), "x");
    check(tree.value() == fold(0), "random sem tree: value after an edit");
  }
}

void throwing_fold() {
  Context ctx;
  SemTree<int, int> tree(ctx, "a", 1, [](const int& value, const std::vector<int>& kids) {
    if (value < 0) throw std::runtime_error("negative");
    return sum_fold(value, kids);
  });
  tree.add_child("a", "b", 1);
  tree.add_child("b", "c", -1);
  std::vector<int> seen;
  const auto root = tree.root_handle();
  ctx.effect_void([&](Compute& cv) {
    try {
      seen.push_back(cv.get(root));
    } catch (const std::runtime_error&) {
      seen.push_back(-1);
    }
  });
  // The first value a computed gets is not a change, so only the second edit
  // wakes the effect.
  tree.set_value("c", 3);
  tree.set_value("c", 4);
  check(seen == std::vector<int>{-1, 6}, "sem tree: readers of a throwing fold stay subscribed");
}

void deep_computed_chain() {
  Context ctx;
  auto source = ctx.source(1);
  std::vector<Computed<int>> chain{
      ctx.computed<int>([source](Compute& cv) { return cv.get(source); })};
  for (int i = 1; i < kDepth; ++i) {
    const auto previous = chain.back();
    chain.push_back(ctx.computed<int>([previous](Compute& cv) { return cv.get(previous); }));
    (void)ctx.get(chain.back());
  }
  ctx.set(source, 2);
  check(ctx.get(chain.back()) == 2, "computed chain");
}

// ---- charts
std::optional<ChartDef>
chart(const std::vector<std::tuple<std::string, std::string, std::string>>& states) {
  ChartBuilder builder;
  for (const auto& [id, parent, initial] : states) {
    auto state = initial == "*"    ? StateBuilder::parallel(id)
                 : initial.empty() ? StateBuilder::atomic(id)
                                   : StateBuilder::compound(id, initial);
    if (!parent.empty()) state.parent(parent);
    builder.state(std::move(state));
  }
  return builder.build();
}

void deep_chart() {
  auto id = [](int i) { return "s" + std::to_string(i); };
  ChartBuilder builder;
  for (int i = 0; i < kDepth; ++i) {
    auto state =
        i < kDepth - 1 ? StateBuilder::compound(id(i), id(i + 1)) : StateBuilder::atomic(id(i));
    if (i > 0) state.parent(id(i - 1));
    if (i == 0) state.on("again", id(1));
    builder.state(std::move(state));
  }
  auto def = builder.build();
  check(def.has_value(), "chart: build");
  check(def->get_depth(id(kDepth - 1)) == static_cast<size_t>(kDepth) - 1, "chart: depth");
  Context ctx;
  StateChart sc(ctx, std::move(*def));
  check(sc.send(ctx, "again", {}), "chart: send");
  check(sc.active_leaves(ctx) == std::vector<std::string>{id(kDepth - 1)}, "chart: leaves");
}

void chart_cycles() {
  check(chart({{"a", "", "b"}, {"b", "a", ""}}).has_value(), "a chart without a cycle");
  check(!chart({{"a", "", "b"}, {"b", "a", "a"}}), "initial cycle");
  check(!chart({{"a", "", "a"}}), "initial of itself");
  check(!chart({{"a", "", "*"}, {"b", "a", "a"}}), "initial cycle through a region");
  check(!chart({{"r", "", ""}, {"a", "b", ""}, {"b", "a", ""}}), "parent cycle");
  check(!chart({{"r", "", ""}, {"a", "a", ""}}), "parent of itself");
}

void random_chart() {
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 rng(seed);
    const int count = 14;
    std::vector<int> parent(count, -1);
    std::vector<std::vector<int>> kids(count);
    for (int i = 1; i < count; ++i) {
      parent[i] = static_cast<int>(rng() % static_cast<unsigned>(i));
      kids[parent[i]].push_back(i);
    }
    auto id = [](int i) { return "s" + std::to_string(i); };
    std::vector<int> initial(count, -1);
    ChartBuilder builder;
    for (int i = 0; i < count; ++i) {
      if (!kids[i].empty() && rng() % 2 == 0) initial[i] = kids[i][rng() % kids[i].size()];
      auto state = kids[i].empty()  ? StateBuilder::atomic(id(i))
                   : initial[i] < 0 ? StateBuilder::parallel(id(i))
                                    : StateBuilder::compound(id(i), id(initial[i]));
      if (parent[i] >= 0) state.parent(id(parent[i]));
      builder.state(std::move(state.entry("in" + id(i))));
    }
    auto def = builder.build();
    check(def.has_value(), "random chart: build");
    Config want;
    std::vector<std::string> want_actions;
    std::function<void(int)> enter = [&](int i) {
      want.insert(id(i));
      want_actions.push_back("in" + id(i));
      if (initial[i] >= 0) return enter(initial[i]);
      for (int region : kids[i])
        enter(region);
    };
    enter(0);
    Config got;
    std::vector<std::string> actions;
    enter_subtree(*def, id(0), got, actions);
    check(got == want && actions == want_actions, "random chart: entry");
    for (int anc = 0; anc < count; ++anc) {
      Config below;
      for (const auto& state : got)
        if (def->is_proper_descendant(state, id(anc))) below.insert(state);
      check(def->proper_descendants(got, id(anc)) == below, "random chart: descendants");
      check(def->get_depth(id(anc)) == def->ancestors_inclusive(id(anc)).size() - 1,
            "random chart: depth");
    }
  }
}

// ---- views
JsonValue op(const std::string& name, std::vector<JsonValue> args) {
  JsonValue out = JsonValue::empty_object();
  out.set("op", JsonValue::of_string(name));
  out.set("args", JsonValue::of_array(std::move(args)));
  return out;
}

JsonValue view_doc(JsonValue nodes) {
  JsonValue initial = JsonValue::empty_object();
  initial.set("initial", JsonValue::of_int(1));
  JsonValue signals = JsonValue::empty_object();
  signals.set("s", std::move(initial));
  JsonValue doc = JsonValue::empty_object();
  doc.set("id", JsonValue::of_string("v"));
  doc.set("root", JsonValue::of_string("n0"));
  doc.set("signals", std::move(signals));
  doc.set("nodes", std::move(nodes));
  return doc;
}

void deep_view() {
  auto str = [](const std::string& s) { return JsonValue::of_string(s); };
  JsonValue nodes = JsonValue::empty_object();
  for (int i = 0; i < kDepth; ++i) {
    JsonValue node = JsonValue::empty_object();
    node.set("role", str("region"));
    if (i < kDepth - 1) {
      JsonValue kids = JsonValue::empty_array();
      kids.push(str("n" + std::to_string(i + 1)));
      node.set("children", std::move(kids));
    }
    nodes.set("n" + std::to_string(i), std::move(node));
  }
  {
    Context ctx;
    const View view = View::install(ctx, view_doc(std::move(nodes)));
    const JsonValue layout = view.layout_json();
    check(layout.array.size() == kDepth, "view: layout");
    check(layout.array.back().find("id")->string == "n" + std::to_string(kDepth - 1),
          "view: layout order");
  }

  JsonValue expr = op("ref", {str("s")});
  JsonValue effect = op("set", {str("s"), JsonValue::of_int(7)});
  for (int i = 0; i < kDepth; ++i) {
    // Moved in, not copied: an initializer list would copy the tree per level.
    std::vector<JsonValue> args;
    args.push_back(std::move(expr));
    expr = op("concat", std::move(args));
    args.clear();
    args.push_back(std::move(effect));
    effect = op("batch", std::move(args));
  }
  JsonValue effects = JsonValue::empty_object();
  effects.set("activate", std::move(effect));
  JsonValue node = JsonValue::empty_object();
  node.set("role", str("button"));
  node.set("text", std::move(expr));
  node.set("effects", std::move(effects));
  nodes = JsonValue::empty_object();
  nodes.set("n0", std::move(node));
  Context ctx;
  View view = View::install(ctx, view_doc(std::move(nodes)));
  check(view.dispatch("n0", "activate", JsonValue::null()).array.size() == 1, "view: dispatch");
  check(view.expressions_json().find("n0.text")->string == "7", "view: expression");
}

// Evaluates like the library did before, by recursion, for expressions that
// pass validation. Throws the message of the first failure.
View::Value evaluate(const JsonValue& value) {
  using Value = View::Value;
  if (!value.is_object()) return view_detail::literal(value);
  const std::string name = value.find("op")->string;
  const auto& args = value.find("args")->array;
  if (name == "lit") return view_detail::literal(args[0]);
  if (name == "ref") return Value::integer(1);
  if (name == "if") {
    const Value condition = evaluate(args[0]);
    if (condition.kind != Value::Kind::Bool)
      throw std::runtime_error("if condition must be a boolean");
    return evaluate(condition.b ? args[1] : args[2]);
  }
  if (name == "eq") {
    const Value left = evaluate(args[0]);
    return Value::boolean(left == evaluate(args[1]));
  }
  if (name == "concat") {
    std::string out;
    for (const auto& arg : args)
      out += view_detail::stringify(evaluate(arg));
    return Value::str(out);
  }
  if (name == "trim")
    return Value::str(view_detail::trim_copy(view_detail::stringify(evaluate(args[0]))));
  const std::string& call = args[0].string;
  if (call == "add") {
    int64_t sum = 0;
    for (size_t i = 1; i < args.size(); ++i) {
      const Value term = evaluate(args[i]);
      if (term.kind != Value::Kind::Int) throw std::runtime_error("add expects integers");
      sum += term.n;
    }
    return Value::integer(sum);
  }
  const Value only = evaluate(args[1]);
  if (call == "not") {
    if (only.kind != Value::Kind::Bool) throw std::runtime_error("not expects a boolean");
    return Value::boolean(!only.b);
  }
  if (only.kind != Value::Kind::Str) throw std::runtime_error("len expects a string");
  return Value::integer(view_detail::utf8_len(only.s));
}

void random_view() {
  std::mt19937 rng(7);
  std::function<JsonValue(int)> make = [&](int depth) -> JsonValue {
    if (depth == 0 || rng() % 6 == 0) {
      switch (rng() % 5) {
      case 0:
      case 1:
        return JsonValue::of_bool(rng() % 2 == 0);
      case 2:
        return JsonValue::of_int(static_cast<int64_t>(rng() % 4));
      case 3:
        return JsonValue::of_string(rng() % 2 == 0 ? " a " : "");
      default:
        return op("ref", {JsonValue::of_string("s")});
      }
    }
    std::vector<JsonValue> args;
    auto fill = [&](size_t count) {
      for (; count > 0; --count)
        args.push_back(make(depth - 1));
    };
    switch (rng() % 7) {
    case 0:
      fill(3);
      return op("if", args);
    case 1:
      fill(2);
      return op("eq", args);
    case 2:
      fill(rng() % 4);
      return op("concat", args);
    case 3:
      fill(1);
      return op("trim", args);
    case 4:
      args.push_back(JsonValue::of_string("add"));
      fill(2 + rng() % 2);
      return op("call", args);
    case 5:
      args.push_back(JsonValue::of_string("not"));
      fill(1);
      return op("call", args);
    default:
      args.push_back(JsonValue::of_string("len"));
      fill(1);
      return op("call", args);
    }
  };
  int failed = 0, passed = 0;
  for (int i = 0; i < 6000; ++i) {
    JsonValue expr = make(4);
    if (!expr.is_object()) continue;
    std::string want;
    const std::string want_error = refusal([&] { want = json_write(evaluate(expr).json()); });
    JsonValue node = JsonValue::empty_object();
    node.set("role", JsonValue::of_string("text"));
    node.set("text", std::move(expr));
    JsonValue nodes = JsonValue::empty_object();
    nodes.set("n0", std::move(node));
    std::string got;
    const std::string error = refusal([&] {
      Context ctx;
      got = json_write(*View::install(ctx, view_doc(nodes)).expressions_json().find("n0.text"));
    });
    check(error == want_error && got == want, "random view: " + json_write(nodes) + " gave " + got +
                                                  error + ", want " + want + want_error);
    ++(error.empty() ? passed : failed);
  }
  check(failed > 500 && passed > 500, "random view: one-sided input");
}

void view_errors() {
  auto refused = [](const char* nodes) {
    return refusal([&] {
      Context ctx;
      (void)View::install(ctx, view_doc(json_parse(nodes)));
    });
  };
  check(
      refused(R"({"n0":{"role":"list","children":["a"]},"a":{"role":"list","children":["n0"]}})") ==
          "children cycle at n0",
      "view: cycle");
  check(refused(R"({"n0":{"role":"list","children":["a","b"]},"a":{"role":"list","children":["b"]},
                    "b":{"role":"text"}})") == "node b has more than one parent",
        "view: two parents");
  check(refused(R"({"n0":{"role":"list","children":["a"]}})") == "children name unknown node a",
        "view: unknown child");
  check(refused(R"({"n0":{"role":"list","children":["a","a"]},"a":{"role":"text"}})") ==
            "node n0 repeats child a",
        "view: repeated child");
  check(refused(R"({"n0":{"role":"list"},"a":{"role":"text"}})") ==
            "a node is not reachable from root",
        "view: unreachable node");
  // The first error in document order wins.
  check(refused(R"({"n0":{"role":"text","text":{"op":"concat","args":[
                    {"op":"trim","args":[{"op":"ref","args":["x"]}]},{"op":"y","args":[]}]}}})") ==
            "unknown signal x",
        "view: order of errors");
}

} // namespace

int main(int argc, char** argv) {
  return run_depth_tests(argc, argv,
                         {{"deep_sem_tree", deep_sem_tree},
                          {"random_sem_tree", random_sem_tree},
                          {"throwing_fold", throwing_fold},
                          {"deep_computed_chain", deep_computed_chain},
                          {"deep_chart", deep_chart},
                          {"chart_cycles", chart_cycles},
                          {"random_chart", random_chart},
                          {"deep_view", deep_view},
                          {"random_view", random_view},
                          {"view_errors", view_errors}});
}
