#include <limits>

#include "source/extensions/filters/common/expr/evaluator.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "cel/expr/syntax.pb.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Expr {
namespace {

using ::Envoy::StatusHelpers::HasStatus;
using ::Envoy::StatusHelpers::IsOk;
using ::testing::NiceMock;
using ::testing::Not;

class CelConfigTest : public testing::Test {
protected:
  void SetUp() override { stream_info_ = std::make_shared<NiceMock<StreamInfo::MockStreamInfo>>(); }

  std::shared_ptr<NiceMock<StreamInfo::MockStreamInfo>> stream_info_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
};

TEST_F(CelConfigTest, StringConversionEnabled) {
  Protobuf::Arena arena;

  // Create config with string conversion enabled.
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(true);
  config.set_enable_string_concat(false);
  config.set_enable_string_functions(false);

  // Get builder with configuration.
  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  // Create string conversion expression: string(123)
  cel::expr::Expr string_conv_expr;
  string_conv_expr.mutable_call_expr()->set_function("string");
  string_conv_expr.mutable_call_expr()->add_args()->mutable_const_expr()->set_int64_value(123);

  // String conversion should work.
  auto compiled = CompiledExpression::Create(builder, string_conv_expr);
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "123");
}

TEST_F(CelConfigTest, StringConcatEnabled) {
  Protobuf::Arena arena;

  // Create config with string concatenation enabled.
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(false);
  config.set_enable_string_concat(true);
  config.set_enable_string_functions(false);

  // Get builder with configuration.
  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  // Create string concatenation expression: "foo" + "bar"
  cel::expr::Expr string_concat_expr;
  string_concat_expr.mutable_call_expr()->set_function("_+_");
  string_concat_expr.mutable_call_expr()->add_args()->mutable_const_expr()->set_string_value("foo");
  string_concat_expr.mutable_call_expr()->add_args()->mutable_const_expr()->set_string_value("bar");

  // String concatenation should work.
  auto compiled = CompiledExpression::Create(builder, string_concat_expr);
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "foobar");
}

TEST_F(CelConfigTest, StringFunctionsEnabled) {
  Protobuf::Arena arena;

  // Create config with string functions enabled.
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(false);
  config.set_enable_string_concat(false);
  config.set_enable_string_functions(true);

  // Get builder with configuration.
  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  // Create replace expression: "HELLO".replace("HE", "he")
  cel::expr::Expr replace_expr;
  auto* call_expr = replace_expr.mutable_call_expr();
  call_expr->set_function("replace");
  call_expr->mutable_target()->mutable_const_expr()->set_string_value("HELLO");
  call_expr->add_args()->mutable_const_expr()->set_string_value("HE");
  call_expr->add_args()->mutable_const_expr()->set_string_value("he");

  // replace should work.
  auto compiled = CompiledExpression::Create(builder, replace_expr);
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "heLLO");
}

TEST_F(CelConfigTest, StringFunctionsDisabled) {
  // Create config with string functions disabled (default).
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(false);
  config.set_enable_string_concat(false);
  config.set_enable_string_functions(false);

  // Get builder with configuration.
  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  // Create replace expression: "HELLO".replace("H", "h")
  cel::expr::Expr replace_expr;
  auto* call_expr = replace_expr.mutable_call_expr();
  call_expr->set_function("replace");
  call_expr->mutable_target()->mutable_const_expr()->set_string_value("HELLO");
  call_expr->add_args()->mutable_const_expr()->set_string_value("H");
  call_expr->add_args()->mutable_const_expr()->set_string_value("h");

  // replace should fail when string functions are disabled.
  auto compiled = CompiledExpression::Create(builder, replace_expr);
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, DefaultConfiguration) {
  // Get builder with default configuration.
  auto builder = getBuilder(context_);
  ASSERT_NE(builder, nullptr);

  // Create replace expression: "HELLO".replace("H", "h")
  cel::expr::Expr replace_expr;
  auto* call_expr = replace_expr.mutable_call_expr();
  call_expr->set_function("replace");
  call_expr->mutable_target()->mutable_const_expr()->set_string_value("HELLO");
  call_expr->add_args()->mutable_const_expr()->set_string_value("H");
  call_expr->add_args()->mutable_const_expr()->set_string_value("h");

  // replace should fail with default configuration (string functions disabled).
  auto compiled = CompiledExpression::Create(builder, replace_expr);
  EXPECT_THAT(compiled, Not(IsOk()));
}

// TODO(cel): This test is temporarily disabled because the MockServerFactoryContext
// doesn't properly handle singleton caching. In production, the BuilderCache singleton
// will correctly cache builders with the same configuration.
TEST_F(CelConfigTest, DISABLED_BuilderCaching) {
  // Create two configs with the same settings.
  envoy::config::core::v3::CelExpressionConfig config1;
  config1.set_enable_string_conversion(true);
  config1.set_enable_string_concat(true);
  config1.set_enable_string_functions(false);

  envoy::config::core::v3::CelExpressionConfig config2;
  config2.set_enable_string_conversion(true);
  config2.set_enable_string_concat(true);
  config2.set_enable_string_functions(false);

  // Get builders with the same configuration.
  auto builder1 = getBuilder(context_, config1);
  auto builder2 = getBuilder(context_, config2);

  // They should be the same cached instance.
  EXPECT_EQ(builder1.get(), builder2.get());

  // Create a different config.
  envoy::config::core::v3::CelExpressionConfig config3;
  config3.set_enable_string_conversion(false);
  config3.set_enable_string_concat(false);
  config3.set_enable_string_functions(true);

  // Get builder with different configuration.
  auto builder3 = getBuilder(context_, config3);

  // It should be a different instance.
  EXPECT_NE(builder1.get(), builder3.get());
}

TEST_F(CelConfigTest, CreateWithConfig) {
  Protobuf::Arena arena;

  // Create config with string functions enabled.
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(false);
  config.set_enable_string_concat(false);
  config.set_enable_string_functions(true);

  // Create replace expression: "hello".replace("he", "we")
  cel::expr::Expr replace_expr;
  auto* call_expr = replace_expr.mutable_call_expr();
  call_expr->set_function("replace");
  call_expr->mutable_target()->mutable_const_expr()->set_string_value("hello");
  call_expr->add_args()->mutable_const_expr()->set_string_value("he");
  call_expr->add_args()->mutable_const_expr()->set_string_value("we");

  // Create expression with configuration.
  auto compiled = CompiledExpression::Create(context_, replace_expr, makeOptRef(config));
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "wello");
}

// Test createBuilder with null arena.
TEST_F(CelConfigTest, CreateBuilderForArenaNullArena) {
  auto builder = createBuilder({}, nullptr);
  EXPECT_NE(builder, nullptr);
}

// Test createBuilder with valid arena and default config.
TEST_F(CelConfigTest, CreateBuilderForArenaWithArena) {
  Protobuf::Arena arena;
  auto builder = createBuilder({}, &arena);
  EXPECT_NE(builder, nullptr);
}

// Test createBuilder with arena and string functions enabled.
TEST_F(CelConfigTest, CreateBuilderForArenaStringFunctions) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_functions(true);

  auto builder_ptr = createBuilder(makeOptRef(config), &arena);
  auto builder = std::make_shared<BuilderInstance>(std::move(builder_ptr), nullptr);
  ASSERT_NE(builder, nullptr);

  // Create replace expression to verify string functions work.
  cel::expr::Expr replace_expr;
  auto* call_expr = replace_expr.mutable_call_expr();
  call_expr->set_function("replace");
  call_expr->mutable_target()->mutable_const_expr()->set_string_value("HELLO");
  call_expr->add_args()->mutable_const_expr()->set_string_value("HE");
  call_expr->add_args()->mutable_const_expr()->set_string_value("he");

  auto compiled = CompiledExpression::Create(builder, replace_expr);
  ASSERT_OK(compiled);

  Protobuf::Arena eval_arena;
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &eval_arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "heLLO");
}

// Test createBuilder with arena and all features enabled.
TEST_F(CelConfigTest, CreateBuilderForArenaAllFeatures) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_string_conversion(true);
  config.set_enable_string_concat(true);
  config.set_enable_string_functions(true);

  auto builder_ptr = createBuilder(makeOptRef(config), &arena);
  auto builder = std::make_shared<BuilderInstance>(std::move(builder_ptr), nullptr);
  ASSERT_NE(builder, nullptr);

  // Test string concatenation: "foo" + "bar"
  cel::expr::Expr concat_expr;
  concat_expr.mutable_call_expr()->set_function("_+_");
  concat_expr.mutable_call_expr()->add_args()->mutable_const_expr()->set_string_value("foo");
  concat_expr.mutable_call_expr()->add_args()->mutable_const_expr()->set_string_value("bar");

  auto compiled = CompiledExpression::Create(builder, concat_expr);
  ASSERT_OK(compiled);

  Protobuf::Arena eval_arena;
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &eval_arena);

  ASSERT_OK(result);
  EXPECT_TRUE(result.value().IsString());
  EXPECT_EQ(result.value().StringOrDie().value(), "foobar");
}

cel::expr::Expr makeComprehensionExpr(int list_size = 3) {
  // Comprehension AST for: [1, 2, ..., list_size].exists_one(x, x == 2)
  cel::expr::Expr expr;
  auto* comp = expr.mutable_comprehension_expr();
  comp->set_iter_var("x");
  auto* list = comp->mutable_iter_range()->mutable_list_expr();
  for (int i = 1; i <= list_size; ++i) {
    list->add_elements()->mutable_const_expr()->set_int64_value(i);
  }
  comp->set_accu_var("__result__");
  comp->mutable_accu_init()->mutable_const_expr()->set_int64_value(0);
  comp->mutable_loop_condition()->mutable_const_expr()->set_bool_value(true);

  auto* step = comp->mutable_loop_step()->mutable_call_expr();
  step->set_function("_?_:_");
  auto* pred = step->add_args()->mutable_call_expr();
  pred->set_function("_==_");
  pred->add_args()->mutable_ident_expr()->set_name("x");
  pred->add_args()->mutable_const_expr()->set_int64_value(2);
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

TEST_F(CelConfigTest, ComprehensionDisabledByDefault) {
  auto builder = getBuilder(context_);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeComprehensionExpr());
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, ComprehensionDisabled) {
  envoy::config::core::v3::CelExpressionConfig config;

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeComprehensionExpr());
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, ComprehensionEnabled) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension();

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeComprehensionExpr());
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);

  ASSERT_OK(result);
  ASSERT_TRUE(result.value().IsBool());
  EXPECT_TRUE(result.value().BoolOrDie());
}

TEST_F(CelConfigTest, ComprehensionMaxIterationsDefault) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension();

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);

  // cel-cpp enforces iterations < max_iterations, so default 100 allows 99 and rejects 100.
  auto compiled_ok = CompiledExpression::Create(builder, makeComprehensionExpr(99));
  ASSERT_OK(compiled_ok);
  auto result_ok = compiled_ok.value().evaluate(*activation, &arena);
  ASSERT_OK(result_ok);
  ASSERT_TRUE(result_ok.value().IsBool());
  EXPECT_TRUE(result_ok.value().BoolOrDie());

  auto compiled_exceeded = CompiledExpression::Create(builder, makeComprehensionExpr(100));
  ASSERT_OK(compiled_exceeded);
  auto result_exceeded = compiled_exceeded.value().evaluate(*activation, &arena);
  EXPECT_THAT(result_exceeded, Not(IsOk()));
}

TEST_F(CelConfigTest, ComprehensionMaxIterationsCustomLimit) {
  Protobuf::Arena arena;
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);

  envoy::config::core::v3::CelExpressionConfig small_config;
  small_config.mutable_comprehension()->mutable_max_iterations()->set_value(2);
  auto small_builder = getBuilder(context_, small_config);
  auto compiled_small = CompiledExpression::Create(small_builder, makeComprehensionExpr(3));
  ASSERT_OK(compiled_small);
  EXPECT_THAT(compiled_small.value().evaluate(*activation, &arena), Not(IsOk()));

  envoy::config::core::v3::CelExpressionConfig large_config;
  large_config.mutable_comprehension()->mutable_max_iterations()->set_value(200);
  auto large_builder = getBuilder(context_, large_config);
  auto compiled_large = CompiledExpression::Create(large_builder, makeComprehensionExpr(150));
  ASSERT_OK(compiled_large);
  auto result_large = compiled_large.value().evaluate(*activation, &arena);
  ASSERT_OK(result_large);
  ASSERT_TRUE(result_large.value().IsBool());
  EXPECT_TRUE(result_large.value().BoolOrDie());
}

TEST_F(CelConfigTest, ComprehensionMaxIterationsExceeded) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension()->mutable_max_iterations()->set_value(10);

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  Http::TestRequestHeaderMapImpl empty_headers;

  // cel-cpp enforces iterations < max_iterations, so 9 elements succeeds with limit 10.
  auto compiled_within_limit = CompiledExpression::Create(builder, makeComprehensionExpr(9));
  ASSERT_OK(compiled_within_limit);
  auto result_within_limit = compiled_within_limit.value().evaluate(*activation, &arena);
  ASSERT_OK(result_within_limit);
  ASSERT_TRUE(result_within_limit.value().IsBool());
  EXPECT_TRUE(result_within_limit.value().BoolOrDie());
  EXPECT_TRUE(compiled_within_limit.value().matches(*stream_info_, empty_headers));

  // Exceeding the limit (10 or more elements) fails with InternalError("Iteration budget
  // exceeded"), returns std::nullopt from the optional evaluate overload, and matches() returns
  // false.
  for (int list_size : {10, 11}) {
    auto compiled_exceeded = CompiledExpression::Create(builder, makeComprehensionExpr(list_size));
    ASSERT_OK(compiled_exceeded);
    auto result_exceeded = compiled_exceeded.value().evaluate(*activation, &arena);
    EXPECT_THAT(result_exceeded,
                HasStatus(absl::StatusCode::kInternal, "Iteration budget exceeded"));
    EXPECT_FALSE(compiled_exceeded.value()
                     .evaluate(arena, nullptr, *stream_info_, nullptr, nullptr, nullptr)
                     .has_value());
    EXPECT_FALSE(compiled_exceeded.value().matches(*stream_info_, empty_headers));
  }
}

TEST_F(CelConfigTest, ComprehensionMaxIterationsUnbounded) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension()->mutable_max_iterations()->set_value(0);

  auto builder = getBuilder(context_, config);
  auto compiled = CompiledExpression::Create(builder, makeComprehensionExpr(150));
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);
  ASSERT_OK(result);
  ASSERT_TRUE(result.value().IsBool());
  EXPECT_TRUE(result.value().BoolOrDie());
}

TEST_F(CelConfigTest, ComprehensionMaxIterationsClampsToIntMax) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.mutable_comprehension()->mutable_max_iterations()->set_value(
      std::numeric_limits<uint32_t>::max());

  auto builder = getBuilder(context_, config);
  auto compiled = CompiledExpression::Create(builder, makeComprehensionExpr(3));
  ASSERT_OK(compiled);

  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);
  auto result = compiled.value().evaluate(*activation, &arena);
  ASSERT_OK(result);
  ASSERT_TRUE(result.value().IsBool());
  EXPECT_TRUE(result.value().BoolOrDie());
}

cel::expr::Expr makeIntListExpr(std::initializer_list<int64_t> values) {
  cel::expr::Expr expr;
  auto* list = expr.mutable_list_expr();
  for (int64_t v : values) {
    list->add_elements()->mutable_const_expr()->set_int64_value(v);
  }
  return expr;
}

cel::expr::Expr makeDistinctExpr(std::initializer_list<int64_t> values) {
  cel::expr::Expr expr;
  auto* call = expr.mutable_call_expr();
  call->set_function("distinct");
  *call->mutable_target() = makeIntListExpr(values);
  return expr;
}

cel::expr::Expr makeSetsCallExpr(absl::string_view fn, std::initializer_list<int64_t> lhs,
                                 std::initializer_list<int64_t> rhs) {
  cel::expr::Expr expr;
  auto* call = expr.mutable_call_expr();
  call->set_function(std::string(fn));
  call->mutable_target()->mutable_ident_expr()->set_name("sets");
  *call->add_args() = makeIntListExpr(lhs);
  *call->add_args() = makeIntListExpr(rhs);
  return expr;
}

TEST_F(CelConfigTest, ListsLibraryDisabledByDefault) {
  auto builder = getBuilder(context_);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeDistinctExpr({3, 1, 2, 1}));
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, ListsLibraryDisabled) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_list_library(false);

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeDistinctExpr({3, 1, 2, 1}));
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, ListsLibraryEnabled) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_list_library(true);

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);

  // Test receiver-style list function: [3, 1, 2, 1].distinct() == [3, 1, 2]
  {
    auto compiled = CompiledExpression::Create(builder, makeDistinctExpr({3, 1, 2, 1}));
    ASSERT_OK(compiled);
    auto result = compiled.value().evaluate(*activation, &arena);
    ASSERT_OK(result);
    ASSERT_TRUE(result.value().IsList());
    const auto& list = *result.value().ListOrDie();
    ASSERT_EQ(list.size(), 3);
    EXPECT_EQ(list[0].Int64OrDie(), 3);
    EXPECT_EQ(list[1].Int64OrDie(), 1);
    EXPECT_EQ(list[2].Int64OrDie(), 2);
  }

  // Test receiver-style list function with args: [10, 20, 30].slice(1, 3) == [20, 30]
  {
    cel::expr::Expr slice_expr;
    auto* call = slice_expr.mutable_call_expr();
    call->set_function("slice");
    *call->mutable_target() = makeIntListExpr({10, 20, 30});
    call->add_args()->mutable_const_expr()->set_int64_value(1);
    call->add_args()->mutable_const_expr()->set_int64_value(3);

    auto compiled = CompiledExpression::Create(builder, slice_expr);
    ASSERT_OK(compiled);
    auto result = compiled.value().evaluate(*activation, &arena);
    ASSERT_OK(result);
    ASSERT_TRUE(result.value().IsList());
    const auto& list = *result.value().ListOrDie();
    ASSERT_EQ(list.size(), 2);
    EXPECT_EQ(list[0].Int64OrDie(), 20);
    EXPECT_EQ(list[1].Int64OrDie(), 30);
  }

  // Test namespaced list function: lists.range(3) == [0, 1, 2]
  {
    cel::expr::Expr range_expr;
    auto* call = range_expr.mutable_call_expr();
    call->set_function("range");
    call->mutable_target()->mutable_ident_expr()->set_name("lists");
    call->add_args()->mutable_const_expr()->set_int64_value(3);

    auto compiled = CompiledExpression::Create(builder, range_expr);
    ASSERT_OK(compiled);
    auto result = compiled.value().evaluate(*activation, &arena);
    ASSERT_OK(result);
    ASSERT_TRUE(result.value().IsList());
    const auto& list = *result.value().ListOrDie();
    ASSERT_EQ(list.size(), 3);
    EXPECT_EQ(list[0].Int64OrDie(), 0);
    EXPECT_EQ(list[1].Int64OrDie(), 1);
    EXPECT_EQ(list[2].Int64OrDie(), 2);
  }
}

TEST_F(CelConfigTest, SetsLibraryDisabledByDefault) {
  auto builder = getBuilder(context_);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeSetsCallExpr("contains", {1, 2}, {1}));
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, SetsLibraryDisabled) {
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_set_library(false);

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);

  auto compiled = CompiledExpression::Create(builder, makeSetsCallExpr("contains", {1, 2}, {1}));
  EXPECT_THAT(compiled, Not(IsOk()));
}

TEST_F(CelConfigTest, SetsLibraryEnabled) {
  Protobuf::Arena arena;
  envoy::config::core::v3::CelExpressionConfig config;
  config.set_enable_set_library(true);

  auto builder = getBuilder(context_, config);
  ASSERT_NE(builder, nullptr);
  auto activation = createActivation(nullptr, *stream_info_, nullptr, nullptr, nullptr);

  auto eval_sets = [&](absl::string_view fn, std::initializer_list<int64_t> lhs,
                       std::initializer_list<int64_t> rhs) -> bool {
    auto compiled = CompiledExpression::Create(builder, makeSetsCallExpr(fn, lhs, rhs));
    EXPECT_OK(compiled);
    if (!compiled.ok()) {
      return false;
    }
    auto result = compiled.value().evaluate(*activation, &arena);
    EXPECT_OK(result);
    if (!result.ok()) {
      return false;
    }
    EXPECT_TRUE(result.value().IsBool());
    return result.value().IsBool() && result.value().BoolOrDie();
  };

  EXPECT_TRUE(eval_sets("contains", {1, 2, 3}, {1, 3}));
  EXPECT_FALSE(eval_sets("contains", {1, 2}, {1, 3}));
  EXPECT_TRUE(eval_sets("intersects", {1, 2}, {2, 3}));
  EXPECT_FALSE(eval_sets("intersects", {1, 2}, {3, 4}));
  EXPECT_TRUE(eval_sets("equivalent", {1, 2, 1}, {2, 1}));
  EXPECT_FALSE(eval_sets("equivalent", {1, 2}, {1, 3}));
}

} // namespace
} // namespace Expr
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
