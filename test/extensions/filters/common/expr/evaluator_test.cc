#include "source/extensions/filters/common/expr/evaluator.h"

#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "absl/time/time.h"
#include "cel/expr/syntax.pb.h"
#include "eval/public/structs/cel_proto_wrapper.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Expr {
namespace {

TEST(Evaluator, Print) {
  EXPECT_EQ(print(CelValue::CreateBool(false)), "false");
  EXPECT_EQ(print(CelValue::CreateInt64(123)), "123");
  EXPECT_EQ(print(CelValue::CreateUint64(123)), "123");
  EXPECT_EQ(print(CelValue::CreateDouble(1.23)), "1.23");

  std::string test = "test";
  EXPECT_EQ(print(CelValue::CreateString(&test)), "test");
  EXPECT_EQ(print(CelValue::CreateBytes(&test)), "test");

  Protobuf::Arena arena;
  envoy::config::core::v3::Node node;
  std::string node_yaml = "id: test";
  TestUtility::loadFromYaml(node_yaml, node);
  EXPECT_EQ(print(CelValue::CreateNull()), "NULL");
  const std::string node_textproto =
      print(google::api::expr::runtime::CelProtoWrapper::CreateMessage(&node, &arena));
  EXPECT_THAT(node_textproto, ::testing::HasSubstr("id: \"test\""));
  envoy::config::core::v3::Node parsed;
  EXPECT_TRUE(Protobuf::TextFormat::ParseFromString(node_textproto, &parsed));
  EXPECT_EQ(parsed.id(), "test");

  EXPECT_EQ(print(CelValue::CreateDuration(absl::Minutes(1))), "1m");
  absl::Time time = TestUtility::parseTime("Dec 22 01:50:34 2020 GMT", "%b %e %H:%M:%S %Y GMT");
  EXPECT_EQ(print(CelValue::CreateTimestamp(time)), "2020-12-22T01:50:34+00:00");

  absl::Status status = absl::UnimplementedError("unimplemented");
  EXPECT_EQ(print(CelValue::CreateError(&status)), "CelError value");
}

TEST(Evaluator, Activation) {
  NiceMock<StreamInfo::MockStreamInfo> info;
  auto filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::FilterChain);
  info.upstreamInfo()->setUpstreamFilterState(filter_state);
  Protobuf::Arena arena;
  const auto activation = createActivation(nullptr, info, nullptr, nullptr, nullptr);
  EXPECT_TRUE(activation->FindValue("filter_state", &arena).has_value());
  EXPECT_TRUE(activation->FindValue("upstream_filter_state", &arena).has_value());
}

cel::expr::Expr makeValueListExpr(absl::string_view target, absl::string_view field,
                                  absl::string_view header_name) {
  cel::expr::Expr expr;
  auto* call_expr = expr.mutable_call_expr();
  call_expr->set_function("value_list");
  auto* select = call_expr->mutable_target()->mutable_select_expr();
  select->mutable_operand()->mutable_ident_expr()->set_name(std::string(target));
  select->set_field(std::string(field));
  call_expr->add_args()->mutable_const_expr()->set_string_value(std::string(header_name));
  return expr;
}

TEST(Evaluator, HeadersValueList) {
  auto builder = std::make_shared<BuilderInstance>(createBuilder({}));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "POST"},      {"referer", "dogs.com"}, {"double-header", "foo"},
      {"double-header", "bar"}, {"x-empty", ""},         {"csv-header", "one, two , , three"},
      {"mixed-header", "a, b"}, {"mixed-header", "c"},   {"cookie", "a=1; b=2; c=3"},
  };
  Http::TestResponseHeaderMapImpl response_headers{
      {"set-cookie", "a=1"},
      {"set-cookie", "b=2"},
  };
  Http::TestResponseTrailerMapImpl response_trailers{
      {"x-trailer", "t1"},
      {"x-trailer", "t2"},
  };
  Protobuf::Arena arena;
  const auto activation =
      createActivation(nullptr, info, &request_headers, &response_headers, &response_trailers);

  auto eval_value_list = [&](const Activation& act, absl::string_view target,
                             absl::string_view field,
                             absl::string_view header_name) -> std::vector<std::string> {
    auto compiled =
        CompiledExpression::Create(builder, makeValueListExpr(target, field, header_name));
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return {};
    }
    auto result = compiled->evaluate(act, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return {};
    }
    EXPECT_TRUE(result->IsList()) << print(*result);
    std::vector<std::string> out;
    if (result->IsList()) {
      const auto& list = *result->ListOrDie();
      out.reserve(list.size());
      for (int i = 0; i < list.size(); ++i) {
        EXPECT_TRUE(list[i].IsString());
        out.emplace_back(list[i].StringOrDie().value());
      }
    }
    return out;
  };

  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "double-header"),
              ::testing::ElementsAre("foo", "bar"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "DOUBLE-HEADER"),
              ::testing::ElementsAre("foo", "bar"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "referer"),
              ::testing::ElementsAre("dogs.com"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", ":method"),
              ::testing::ElementsAre("POST"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "csv-header"),
              ::testing::ElementsAre("one", "two", "three"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "mixed-header"),
              ::testing::ElementsAre("a", "b", "c"));
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "x-empty"), ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "missing"), ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", ""), ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "referer\n"),
              ::testing::IsEmpty());
  // Semicolon-delimited Cookie header is not split into individual cookies.
  EXPECT_THAT(eval_value_list(*activation, "request", "headers", "Cookie"),
              ::testing::ElementsAre("a=1; b=2; c=3"));

  EXPECT_THAT(eval_value_list(*activation, "response", "headers", "set-cookie"),
              ::testing::ElementsAre("a=1", "b=2"));
  EXPECT_THAT(eval_value_list(*activation, "response", "headers", "missing"), ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*activation, "response", "trailers", "x-trailer"),
              ::testing::ElementsAre("t1", "t2"));
  EXPECT_THAT(eval_value_list(*activation, "response", "trailers", "missing"),
              ::testing::IsEmpty());

  // Null header/trailer maps yield empty lists.
  const auto empty_activation = createActivation(nullptr, info, nullptr, nullptr, nullptr);
  EXPECT_THAT(eval_value_list(*empty_activation, "request", "headers", "double-header"),
              ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*empty_activation, "response", "headers", "set-cookie"),
              ::testing::IsEmpty());
  EXPECT_THAT(eval_value_list(*empty_activation, "response", "trailers", "x-trailer"),
              ::testing::IsEmpty());

  // Verify interoperability with CEL list operators:
  // "bar" in request.headers.value_list("double-header")
  cel::expr::Expr in_expr;
  auto* in_call = in_expr.mutable_call_expr();
  in_call->set_function("@in");
  in_call->add_args()->mutable_const_expr()->set_string_value("bar");
  *in_call->add_args() = makeValueListExpr("request", "headers", "double-header");
  auto compiled_in = CompiledExpression::Create(builder, in_expr);
  ASSERT_TRUE(compiled_in.ok());
  EXPECT_TRUE(compiled_in->matches(info, request_headers));

  // Verify indexing: request.headers.value_list("double-header")[1] == "bar"
  cel::expr::Expr index_expr;
  auto* index_call = index_expr.mutable_call_expr();
  index_call->set_function("_[_]");
  *index_call->add_args() = makeValueListExpr("request", "headers", "double-header");
  index_call->add_args()->mutable_const_expr()->set_int64_value(1);
  auto compiled_index = CompiledExpression::Create(builder, index_expr);
  ASSERT_TRUE(compiled_index.ok());
  auto index_result = compiled_index->evaluate(*activation, &arena);
  ASSERT_TRUE(index_result.ok());
  ASSERT_TRUE(index_result->IsString());
  EXPECT_EQ("bar", index_result->StringOrDie().value());
}

// Builds the comprehension AST produced by CEL's built-in `exists_one(v, v == expected)` macro.
cel::expr::Expr makeExistsOneEqualsExpr(cel::expr::Expr iter_range, absl::string_view expected) {
  cel::expr::Expr expr;
  auto* comp = expr.mutable_comprehension_expr();
  comp->set_iter_var("v");
  *comp->mutable_iter_range() = std::move(iter_range);
  comp->set_accu_var("__result__");
  comp->mutable_accu_init()->mutable_const_expr()->set_int64_value(0);
  comp->mutable_loop_condition()->mutable_const_expr()->set_bool_value(true);

  auto* step = comp->mutable_loop_step()->mutable_call_expr();
  step->set_function("_?_:_");
  auto* pred = step->add_args()->mutable_call_expr();
  pred->set_function("_==_");
  pred->add_args()->mutable_ident_expr()->set_name("v");
  pred->add_args()->mutable_const_expr()->set_string_value(std::string(expected));
  auto* inc = step->add_args()->mutable_call_expr();
  inc->set_function("_+_");
  inc->add_args()->mutable_ident_expr()->set_name("__result__");
  inc->add_args()->mutable_const_expr()->set_int64_value(1);
  step->add_args()->mutable_ident_expr()->set_name("__result__");

  auto* result = comp->mutable_result()->mutable_call_expr();
  result->set_function("_==_");
  result->add_args()->mutable_ident_expr()->set_name("__result__");
  result->add_args()->mutable_const_expr()->set_int64_value(1);
  return expr;
}

TEST(Evaluator, HeadersValueListExistsOne) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension();
  auto builder = std::make_shared<BuilderInstance>(createBuilder(makeOptRef(config)));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-multi", "foo"},
      {"x-multi", "bar"},
      {"x-multi", "foo"},
  };
  Http::TestResponseHeaderMapImpl response_headers{
      {"set-cookie", "a=1"},
      {"set-cookie", "b=2"},
  };
  Http::TestResponseTrailerMapImpl response_trailers{
      {"x-trailer", "dup"},
      {"x-trailer", "dup"},
  };
  Protobuf::Arena arena;
  const auto activation =
      createActivation(nullptr, info, &request_headers, &response_headers, &response_trailers);

  auto eval_exists_one = [&](absl::string_view target, absl::string_view field,
                             absl::string_view header_name, absl::string_view expected) -> bool {
    auto expr = makeExistsOneEqualsExpr(makeValueListExpr(target, field, header_name), expected);
    auto compiled = CompiledExpression::Create(builder, expr);
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return false;
    }
    auto result = compiled->evaluate(*activation, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return false;
    }
    EXPECT_TRUE(result->IsBool()) << print(*result);
    return result->IsBool() && result->BoolOrDie();
  };

  // Exactly one match -> true.
  EXPECT_TRUE(eval_exists_one("request", "headers", "x-multi", "bar"));
  // Two matches -> false (distinguishes exists_one from exists).
  EXPECT_FALSE(eval_exists_one("request", "headers", "x-multi", "foo"));
  // Zero matches -> false.
  EXPECT_FALSE(eval_exists_one("request", "headers", "x-multi", "baz"));
  // Missing header (empty list) -> false.
  EXPECT_FALSE(eval_exists_one("request", "headers", "missing", "bar"));

  // Response headers and trailers.
  EXPECT_TRUE(eval_exists_one("response", "headers", "set-cookie", "b=2"));
  EXPECT_FALSE(eval_exists_one("response", "trailers", "x-trailer", "dup"));
}

// Builds the comprehension AST produced by CEL's built-in `filter(v, v.startsWith(prefix))` macro.
cel::expr::Expr makeFilterStartsWithExpr(cel::expr::Expr iter_range, absl::string_view prefix) {
  cel::expr::Expr expr;
  auto* comp = expr.mutable_comprehension_expr();
  comp->set_iter_var("v");
  *comp->mutable_iter_range() = std::move(iter_range);
  comp->set_accu_var("__result__");
  comp->mutable_accu_init()->mutable_list_expr();
  comp->mutable_loop_condition()->mutable_const_expr()->set_bool_value(true);

  auto* step = comp->mutable_loop_step()->mutable_call_expr();
  step->set_function("_?_:_");
  auto* pred = step->add_args()->mutable_call_expr();
  pred->set_function("startsWith");
  pred->mutable_target()->mutable_ident_expr()->set_name("v");
  pred->add_args()->mutable_const_expr()->set_string_value(std::string(prefix));
  auto* append = step->add_args()->mutable_call_expr();
  append->set_function("_+_");
  append->add_args()->mutable_ident_expr()->set_name("__result__");
  append->add_args()->mutable_list_expr()->add_elements()->mutable_ident_expr()->set_name("v");
  step->add_args()->mutable_ident_expr()->set_name("__result__");

  comp->mutable_result()->mutable_ident_expr()->set_name("__result__");
  return expr;
}

// Builds the comprehension AST produced by CEL's built-in `map(v, v.size())` macro.
cel::expr::Expr makeMapSizeExpr(cel::expr::Expr iter_range) {
  cel::expr::Expr expr;
  auto* comp = expr.mutable_comprehension_expr();
  comp->set_iter_var("v");
  *comp->mutable_iter_range() = std::move(iter_range);
  comp->set_accu_var("__result__");
  comp->mutable_accu_init()->mutable_list_expr();
  comp->mutable_loop_condition()->mutable_const_expr()->set_bool_value(true);

  auto* step = comp->mutable_loop_step()->mutable_call_expr();
  step->set_function("_+_");
  step->add_args()->mutable_ident_expr()->set_name("__result__");
  auto* elem_size = step->add_args()->mutable_list_expr()->add_elements()->mutable_call_expr();
  elem_size->set_function("size");
  elem_size->mutable_target()->mutable_ident_expr()->set_name("v");

  comp->mutable_result()->mutable_ident_expr()->set_name("__result__");
  return expr;
}

TEST(Evaluator, HeadersValueListFilter) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension();
  auto builder = std::make_shared<BuilderInstance>(createBuilder(makeOptRef(config)));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-tags", "prod-us, dev-eu, prod-ap"},
      {"x-tags", "staging"},
  };
  Protobuf::Arena arena;
  const auto activation = createActivation(nullptr, info, &request_headers, nullptr, nullptr);

  auto eval_filter = [&](absl::string_view header_name,
                         absl::string_view prefix) -> std::vector<std::string> {
    auto expr =
        makeFilterStartsWithExpr(makeValueListExpr("request", "headers", header_name), prefix);
    auto compiled = CompiledExpression::Create(builder, expr);
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return {};
    }
    auto result = compiled->evaluate(*activation, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return {};
    }
    EXPECT_TRUE(result->IsList()) << print(*result);
    std::vector<std::string> out;
    if (result->IsList()) {
      const auto& list = *result->ListOrDie();
      out.reserve(list.size());
      for (int i = 0; i < list.size(); ++i) {
        EXPECT_TRUE(list[i].IsString());
        out.emplace_back(list[i].StringOrDie().value());
      }
    }
    return out;
  };

  EXPECT_THAT(eval_filter("x-tags", "prod-"), ::testing::ElementsAre("prod-us", "prod-ap"));
  EXPECT_THAT(eval_filter("x-tags", "qa-"), ::testing::IsEmpty());
  EXPECT_THAT(eval_filter("missing", "prod-"), ::testing::IsEmpty());
}

TEST(Evaluator, HeadersValueListMap) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension();
  auto builder = std::make_shared<BuilderInstance>(createBuilder(makeOptRef(config)));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-names", "a, bb, ccc"},
      {"x-names", "dddd"},
  };
  Protobuf::Arena arena;
  const auto activation = createActivation(nullptr, info, &request_headers, nullptr, nullptr);

  auto eval_map_sizes = [&](absl::string_view header_name) -> std::vector<int64_t> {
    auto expr = makeMapSizeExpr(makeValueListExpr("request", "headers", header_name));
    auto compiled = CompiledExpression::Create(builder, expr);
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return {};
    }
    auto result = compiled->evaluate(*activation, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return {};
    }
    EXPECT_TRUE(result->IsList()) << print(*result);
    std::vector<int64_t> out;
    if (result->IsList()) {
      const auto& list = *result->ListOrDie();
      out.reserve(list.size());
      for (int i = 0; i < list.size(); ++i) {
        EXPECT_TRUE(list[i].IsInt64());
        out.push_back(list[i].Int64OrDie());
      }
    }
    return out;
  };

  EXPECT_THAT(eval_map_sizes("x-names"), ::testing::ElementsAre(1, 2, 3, 4));
  EXPECT_THAT(eval_map_sizes("missing"), ::testing::IsEmpty());
}

cel::expr::Expr makeStringListExpr(std::initializer_list<absl::string_view> values) {
  cel::expr::Expr expr;
  auto* list = expr.mutable_list_expr();
  for (absl::string_view v : values) {
    list->add_elements()->mutable_const_expr()->set_string_value(std::string(v));
  }
  return expr;
}

TEST(Evaluator, HeadersValueListWithListsLibrary) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_list_library(true);
  auto builder = std::make_shared<BuilderInstance>(createBuilder(makeOptRef(config)));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-multi", "c"},
      {"x-multi", "a"},
      {"x-multi", "b"},
      {"x-multi", "a"},
  };
  Http::TestResponseHeaderMapImpl response_headers{
      {"set-cookie", "b=2"},
      {"set-cookie", "a=1"},
      {"set-cookie", "b=2"},
  };
  Protobuf::Arena arena;
  const auto activation =
      createActivation(nullptr, info, &request_headers, &response_headers, nullptr);

  auto eval_string_list = [&](const cel::expr::Expr& expr) -> std::vector<std::string> {
    auto compiled = CompiledExpression::Create(builder, expr);
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return {};
    }
    auto result = compiled->evaluate(*activation, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return {};
    }
    EXPECT_TRUE(result->IsList()) << print(*result);
    std::vector<std::string> out;
    if (result->IsList()) {
      const auto& list = *result->ListOrDie();
      out.reserve(list.size());
      for (int i = 0; i < list.size(); ++i) {
        EXPECT_TRUE(list[i].IsString());
        out.emplace_back(list[i].StringOrDie().value());
      }
    }
    return out;
  };

  auto make_unary_list_op = [](absl::string_view fn, absl::string_view target,
                               absl::string_view field, absl::string_view header_name) {
    cel::expr::Expr expr;
    auto* call = expr.mutable_call_expr();
    call->set_function(std::string(fn));
    *call->mutable_target() = makeValueListExpr(target, field, header_name);
    return expr;
  };

  // request.headers.value_list("x-multi").distinct() == ["c", "a", "b"]
  EXPECT_THAT(eval_string_list(make_unary_list_op("distinct", "request", "headers", "x-multi")),
              ::testing::ElementsAre("c", "a", "b"));

  // request.headers.value_list("x-multi").sort() == ["a", "a", "b", "c"]
  EXPECT_THAT(eval_string_list(make_unary_list_op("sort", "request", "headers", "x-multi")),
              ::testing::ElementsAre("a", "a", "b", "c"));

  // request.headers.value_list("x-multi").slice(1, 3) == ["a", "b"]
  {
    cel::expr::Expr slice_expr;
    auto* call = slice_expr.mutable_call_expr();
    call->set_function("slice");
    *call->mutable_target() = makeValueListExpr("request", "headers", "x-multi");
    call->add_args()->mutable_const_expr()->set_int64_value(1);
    call->add_args()->mutable_const_expr()->set_int64_value(3);
    EXPECT_THAT(eval_string_list(slice_expr), ::testing::ElementsAre("a", "b"));
  }

  // response.headers.value_list("set-cookie").distinct() == ["b=2", "a=1"]
  EXPECT_THAT(eval_string_list(make_unary_list_op("distinct", "response", "headers", "set-cookie")),
              ::testing::ElementsAre("b=2", "a=1"));

  // Missing header returns an empty list that works cleanly with lists functions.
  EXPECT_THAT(eval_string_list(make_unary_list_op("distinct", "request", "headers", "missing")),
              ::testing::IsEmpty());
}

TEST(Evaluator, HeadersValueListWithSetsLibrary) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_set_library(true);
  auto builder = std::make_shared<BuilderInstance>(createBuilder(makeOptRef(config)));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-roles", "admin"},
      {"x-roles", "editor"},
      {"x-roles", "admin"},
  };
  Http::TestResponseHeaderMapImpl response_headers{
      {"x-tags", "blue"},
      {"x-tags", "green"},
  };
  Http::TestResponseTrailerMapImpl response_trailers{
      {"x-tr", "t1"},
      {"x-tr", "t2"},
  };
  Protobuf::Arena arena;
  const auto activation =
      createActivation(nullptr, info, &request_headers, &response_headers, &response_trailers);

  auto eval_sets = [&](absl::string_view fn, absl::string_view target, absl::string_view field,
                       absl::string_view header_name,
                       std::initializer_list<absl::string_view> rhs) -> bool {
    cel::expr::Expr expr;
    auto* call = expr.mutable_call_expr();
    call->set_function(std::string(fn));
    call->mutable_target()->mutable_ident_expr()->set_name("sets");
    *call->add_args() = makeValueListExpr(target, field, header_name);
    *call->add_args() = makeStringListExpr(rhs);

    auto compiled = CompiledExpression::Create(builder, expr);
    EXPECT_TRUE(compiled.ok()) << compiled.status();
    if (!compiled.ok()) {
      return false;
    }
    auto result = compiled->evaluate(*activation, &arena);
    EXPECT_TRUE(result.ok()) << result.status();
    if (!result.ok()) {
      return false;
    }
    EXPECT_TRUE(result->IsBool()) << print(*result);
    return result->IsBool() && result->BoolOrDie();
  };

  // sets.contains(request.headers.value_list("x-roles"), ...)
  EXPECT_TRUE(eval_sets("contains", "request", "headers", "x-roles", {"admin", "editor"}));
  EXPECT_FALSE(eval_sets("contains", "request", "headers", "x-roles", {"admin", "viewer"}));

  // sets.intersects(request.headers.value_list("x-roles"), ...)
  EXPECT_TRUE(eval_sets("intersects", "request", "headers", "x-roles", {"viewer", "editor"}));
  EXPECT_FALSE(eval_sets("intersects", "request", "headers", "x-roles", {"viewer", "guest"}));

  // sets.equivalent(request.headers.value_list("x-roles"), ...) ignores order and duplicates.
  EXPECT_TRUE(eval_sets("equivalent", "request", "headers", "x-roles", {"editor", "admin"}));
  EXPECT_FALSE(eval_sets("equivalent", "request", "headers", "x-roles", {"admin"}));

  // Works with response.headers, response.trailers, and missing headers.
  EXPECT_TRUE(eval_sets("contains", "response", "headers", "x-tags", {"green"}));
  EXPECT_TRUE(eval_sets("intersects", "response", "trailers", "x-tr", {"t2", "t3"}));
  EXPECT_FALSE(eval_sets("intersects", "request", "headers", "missing", {"admin"}));
}

TEST(Evaluator, HeadersValueListInvalidUsage) {
  auto builder = std::make_shared<BuilderInstance>(createBuilder({}));
  NiceMock<StreamInfo::MockStreamInfo> info;
  Http::TestRequestHeaderMapImpl request_headers{{"referer", "dogs.com"}};
  Http::TestResponseHeaderMapImpl response_headers{{"x-resp", "val"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"x-trailer", "tval"}};
  Protobuf::Arena arena;
  const auto activation =
      createActivation(nullptr, info, &request_headers, &response_headers, &response_trailers);

  // Calling value_list directly on request fails with a CEL overload error.
  {
    cel::expr::Expr expr;
    auto* call_expr = expr.mutable_call_expr();
    call_expr->set_function("value_list");
    call_expr->mutable_target()->mutable_ident_expr()->set_name("request");
    call_expr->add_args()->mutable_const_expr()->set_string_value("referer");
    auto compiled = CompiledExpression::Create(builder, expr);
    ASSERT_TRUE(compiled.ok());
    auto result = compiled->evaluate(*activation, &arena);
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result->IsError());
  }

  // Calling value_list directly on response fails with a CEL overload error.
  {
    cel::expr::Expr expr;
    auto* call_expr = expr.mutable_call_expr();
    call_expr->set_function("value_list");
    call_expr->mutable_target()->mutable_ident_expr()->set_name("response");
    call_expr->add_args()->mutable_const_expr()->set_string_value("x-resp");
    auto compiled = CompiledExpression::Create(builder, expr);
    ASSERT_TRUE(compiled.ok());
    auto result = compiled->evaluate(*activation, &arena);
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result->IsError());
  }

  // Calling value_list on a map literal fails with a CEL overload error.
  {
    cel::expr::Expr expr;
    auto* call_expr = expr.mutable_call_expr();
    call_expr->set_function("value_list");
    auto* entry = call_expr->mutable_target()->mutable_struct_expr()->add_entries();
    entry->mutable_map_key()->mutable_const_expr()->set_string_value("a");
    entry->mutable_value()->mutable_const_expr()->set_string_value("b");
    call_expr->add_args()->mutable_const_expr()->set_string_value("a");
    auto compiled = CompiledExpression::Create(builder, expr);
    ASSERT_TRUE(compiled.ok());
    auto result = compiled->evaluate(*activation, &arena);
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result->IsError());
  }

  // Calling value_list with a non-string argument fails with a CEL overload error.
  {
    cel::expr::Expr expr;
    auto* call_expr = expr.mutable_call_expr();
    call_expr->set_function("value_list");
    auto* select = call_expr->mutable_target()->mutable_select_expr();
    select->mutable_operand()->mutable_ident_expr()->set_name("request");
    select->set_field("headers");
    call_expr->add_args()->mutable_const_expr()->set_int64_value(123);
    auto compiled = CompiledExpression::Create(builder, expr);
    ASSERT_TRUE(compiled.ok());
    auto result = compiled->evaluate(*activation, &arena);
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result->IsError());
  }
}

} // namespace
} // namespace Expr
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
