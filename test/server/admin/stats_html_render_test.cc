#include "source/server/admin/admin.h"
#include "source/server/admin/stats_html_render.h"

#include "test/server/admin/stats_render_test_base.h"
#include "test/test_common/test_runtime.h"

#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::EndsWith;
using testing::HasSubstr;
using testing::Not;
using testing::StartsWith;

namespace Envoy {
namespace Server {

static Admin::RequestPtr handlerCallback(AdminStream&) {
  return Admin::makeStaticTextRequest("", Http::Code::OK);
}

const Admin::UrlHandler handler() {
  return Admin::UrlHandler{"/prefix",
                           "help text",
                           handlerCallback,
                           false,
                           false,
                           {{Admin::ParamDescriptor::Type::Boolean, "boolparam", "bool param help"},
                            {Admin::ParamDescriptor::Type::String, "strparam", "str param help"}}};
}

class StatsHtmlRenderTest : public StatsRenderTestBase {
protected:
  // Returns the start tag of the scripts that the Content-Security-Policy header allows.
  std::string scriptTag() {
    const std::string policy = response_headers_.get_("content-security-policy");
    const std::vector<std::string> parts = absl::StrSplit(policy, '\'');
    EXPECT_THAT(policy, StartsWith("script-src 'nonce-"));
    return absl::StrCat("<script nonce='", absl::StripPrefix(parts[1], "nonce-"), "'>\n");
  }

  Http::Utility::QueryParamsMulti query_params_;
};

TEST_F(StatsHtmlRenderTest, String) {
  StatsHtmlRender renderer{response_headers_, response_, params_};
  EXPECT_THAT(render<std::string>(renderer, "name", "abc 123 ~!@#$%^&*()-_=+;:'\",<.>/?"),
              HasSubstr("name: \"abc 123 ~!@#$%^&amp;*()-_=+;:&#39;&quot;,&lt;.&gt;/?\"\n"));
}

TEST_F(StatsHtmlRenderTest, HistogramUnset) {
  constexpr absl::string_view expected =
      "h1: P0(205,205) P25(205,205) P50(303.3333333333333,303.3333333333333) "
      "P75(306.6666666666667,306.6666666666667) "
      "P90(306.6666666666667,306.6666666666667) P95(306.6666666666667,306.6666666666667) "
      "P99(306.6666666666667,306.6666666666667) P99.5(306.6666666666667,306.6666666666667) "
      "P99.9(306.6666666666667,306.6666666666667) P100(306.6666666666667,306.6666666666667)\n";
  StatsHtmlRender renderer{response_headers_, response_, params_};
  EXPECT_THAT(render<>(renderer, "h1", populateHistogram("h1", {200, 300, 300})),
              HasSubstr(expected));
}

TEST_F(StatsHtmlRenderTest, HistogramSummary) {
  constexpr absl::string_view expected =
      "h1: P0(205,205) P25(205,205) P50(303.3333333333333,303.3333333333333) "
      "P75(306.6666666666667,306.6666666666667) "
      "P90(306.6666666666667,306.6666666666667) P95(306.6666666666667,306.6666666666667) "
      "P99(306.6666666666667,306.6666666666667) P99.5(306.6666666666667,306.6666666666667) "
      "P99.9(306.6666666666667,306.6666666666667) P100(306.6666666666667,306.6666666666667)\n";
  params_.histogram_buckets_mode_ = Utility::HistogramBucketsMode::Summary;
  StatsHtmlRender renderer{response_headers_, response_, params_};
  EXPECT_THAT(render<>(renderer, "h1", populateHistogram("h1", {200, 300, 300})),
              HasSubstr(expected));
}

TEST_F(StatsHtmlRenderTest, HistogramStreamingDetailed) {
  // The goal of this test is to show that we have embedded the histogram as a
  // json fragment, which gets streamed out to HTML one histogram at a time,
  // rather than buffered.
  params_.histogram_buckets_mode_ = Utility::HistogramBucketsMode::Detailed;

  StatsHtmlRender renderer{response_headers_, response_, params_};
  renderer.generate(response_, "scalar", 42);
  EXPECT_THAT(response_.toString(), StartsWith("<!DOCTYPE html>\n<html lang='en'>\n<head>\n"));
  EXPECT_THAT(response_.toString(), EndsWith("\nscalar: 42\n"));
  response_.drain(response_.length());

  renderer.generate(response_, "h1", populateHistogram("h1", {200, 300, 300}));
  EXPECT_THAT(response_.toString(),
              StartsWith(absl::StrCat("</pre>\n<div id='histograms'></div>\n", scriptTag(),
                                      "const supportedPercentiles = [")));
  EXPECT_THAT(response_.toString(),
              HasSubstr("\nconst histogramDiv = document.getElementById('histograms');\n"
                        "renderHistogram(histogramDiv, supportedPercentiles,\n"
                        "{\"name\":\"h1\",\"totals\":[{\"lower_bound\":"));
  EXPECT_THAT(response_.toString(), EndsWith("\n</script>\n"));
  response_.drain(response_.length());

  renderer.generate(response_, "h2", populateHistogram("h2", {200, 300, 300}));
  EXPECT_THAT(
      response_.toString(),
      StartsWith(absl::StrCat(scriptTag(), "renderHistogram(histogramDiv, supportedPercentiles,\n"
                                           "{\"name\":\"h2\",\"totals\":[{\"lower_bound\":")));
  EXPECT_THAT(response_.toString(), EndsWith("\n</script>\n"));
  response_.drain(response_.length());

  renderer.finalize(response_);
  EXPECT_EQ("</body>\n</html>\n", response_.toString());
}

TEST_F(StatsHtmlRenderTest, RenderActive) {
  params_.format_ = StatsFormat::ActiveHtml;
  StatsHtmlRender renderer(response_headers_, response_, params_);
  renderer.setupStatsPage(handler(), params_, response_);
  EXPECT_THAT(response_.toString(), HasSubstr(scriptTag()));
  EXPECT_THAT(response_.toString(), HasSubstr("submitOnChange"));
  EXPECT_THAT(response_.toString(), HasSubstr("nameStatsMap"));
  EXPECT_THAT(response_.toString(), Not(HasSubstr("<script>")));
}

TEST_F(StatsHtmlRenderTest, RenderHtml) {
  params_.format_ = StatsFormat::Html;
  StatsHtmlRender renderer(response_headers_, response_, params_);
  renderer.setupStatsPage(handler(), params_, response_);
  EXPECT_THAT(response_.toString(), HasSubstr(scriptTag()));
  EXPECT_THAT(response_.toString(), HasSubstr("submitOnChange"));
  EXPECT_THAT(response_.toString(), Not(HasSubstr("nameStatsMap")));
  EXPECT_THAT(response_.toString(), Not(HasSubstr("<script>")));
}

TEST_F(StatsHtmlRenderTest, SanitizeNameInString) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sanitize_html_stats_names", "true"}});
  StatsHtmlRender renderer{response_headers_, response_, params_};
  EXPECT_THAT(render<std::string>(renderer, "<script>alert(1)</script>", "value"),
              HasSubstr("&lt;script&gt;alert(1)&lt;/script&gt;: \"value\"\n"));
}

TEST_F(StatsHtmlRenderTest, SanitizeNameInUnsigned) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sanitize_html_stats_names", "true"}});
  StatsHtmlRender renderer{response_headers_, response_, params_};
  EXPECT_THAT(render<uint64_t>(renderer, "<script>alert(1)</script>", 42),
              HasSubstr("&lt;script&gt;alert(1)&lt;/script&gt;: 42\n"));
}

TEST_F(StatsHtmlRenderTest, SanitizeNameInHistogramTextMode) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sanitize_html_stats_names", "true"}});
  params_.histogram_buckets_mode_ = Utility::HistogramBucketsMode::Summary;
  StatsHtmlRender renderer{response_headers_, response_, params_};
  Stats::ParentHistogram& histogram = populateHistogram("h1", {200, 300, 300});
  std::string result = render<>(renderer, "<script>alert(1)</script>", histogram);
  EXPECT_THAT(result, HasSubstr("&lt;script&gt;alert(1)&lt;/script&gt;:"));
  EXPECT_THAT(result, Not(HasSubstr("<script>alert(1)</script>:")));
}

TEST_F(StatsHtmlRenderTest, SanitizeNameInHistogramDetailedMode) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sanitize_html_stats_names", "true"}});
  params_.histogram_buckets_mode_ = Utility::HistogramBucketsMode::Detailed;
  StatsHtmlRender renderer{response_headers_, response_, params_};
  Stats::ParentHistogram& histogram = populateHistogram("h1", {200, 300, 300});
  std::string result = render<>(renderer, "</script><script>alert(1)</script>", histogram);
  EXPECT_THAT(result, Not(HasSubstr("<script>alert(1)")));
  EXPECT_THAT(result,
              HasSubstr("{\"name\":\"&lt;/script&gt;&lt;script&gt;alert(1)&lt;/script&gt;\","
                        "\"totals\":["));
}

TEST_F(StatsHtmlRenderTest, DoNotSanitizeNameInHistogramDetailedModeWhenDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sanitize_html_stats_names", "false"}});
  params_.histogram_buckets_mode_ = Utility::HistogramBucketsMode::Detailed;
  StatsHtmlRender renderer{response_headers_, response_, params_};
  Stats::ParentHistogram& histogram = populateHistogram("h1", {200, 300, 300});
  std::string result = render<>(renderer, "<b>h1</b>", histogram);
  EXPECT_THAT(result, HasSubstr("{\"name\":\"<b>h1</b>\",\"totals\":["));
}

} // namespace Server
} // namespace Envoy
