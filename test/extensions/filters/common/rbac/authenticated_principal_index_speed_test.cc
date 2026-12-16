// Per-check cost of an OrMatcher of authenticated principals matching a peer certificate, for lists
// of 10 to 10,000 entries.
//
// Every entry in a list is either a case-sensitive exact or a case-sensitive prefix principal name,
// so OrMatcher puts all of them in its AuthenticatedPrincipalIndex: exact names in its hash set and
// prefixes in its radix tree. Each list size and kind of entry runs with the caller matching the
// first, middle or last entry in the list, and with a caller that matches no entry at all. The
// cost of a check should not depend on the length of the list or on where the caller's entry
// appears in it.
//
// The certificate and the connection answer the calls the matcher makes on every check without
// gmock, whose dispatch would otherwise cost more than the lookup being measured.
//
// Note: this should be run with --compilation_mode=opt, and would benefit from a quiescent system
// with disabled cstate power management.

#include <string>
#include <vector>

#include "envoy/config/rbac/v3/rbac.pb.h"

#include "source/extensions/filters/common/rbac/matchers.h"

#include "test/mocks/network/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RBAC {
namespace {

// A peer certificate with one URI SAN, like a SPIFFE workload certificate, and no DNS SANs or
// subject.
class FakeSslConnectionInfo : public Ssl::MockConnectionInfo {
public:
  explicit FakeSslConnectionInfo(std::string uri_san) : uri_sans_({std::move(uri_san)}) {}

  absl::Span<const std::string> uriSanPeerCertificate() const override { return uri_sans_; }
  absl::Span<const std::string> dnsSansPeerCertificate() const override { return {}; }
  const std::string& subjectPeerCertificate() const override { return subject_; }

private:
  const std::vector<std::string> uri_sans_;
  const std::string subject_;
};

// A TLS connection whose peer presented the given certificate.
class FakeConnection : public Network::MockConnection {
public:
  explicit FakeConnection(Ssl::ConnectionInfoConstSharedPtr ssl) : ssl_(std::move(ssl)) {}

  Ssl::ConnectionInfoConstSharedPtr ssl() const override { return ssl_; }

private:
  const Ssl::ConnectionInfoConstSharedPtr ssl_;
};

// The URI SAN of the workload that entry `i` in the list matches.
std::string workloadId(int64_t i) {
  return absl::StrCat("spiffe://cluster.local/ns/namespace-", i, "/sa/default");
}

// The prefix entry that matches every workload in the namespace of workloadId(i). The trailing
// slash keeps namespace-1 from matching namespace-10.
std::string namespacePrefix(int64_t i) {
  return absl::StrCat("spiffe://cluster.local/ns/namespace-", i, "/");
}

// Whether the entries in the list are exact or prefix principal names.
enum class EntryKind { Exact, Prefix };

// Which entry in the list the caller matches. With None, the caller matches no entry, so the check
// fails.
enum class Position { First, Middle, Last, None };

int64_t callerIndex(int64_t principals, Position position) {
  switch (position) {
  case Position::First:
    return 0;
  case Position::Middle:
    return principals / 2;
  case Position::Last:
    return principals - 1;
  case Position::None:
    return principals;
  }
  return principals;
}

// One check of a list of `principals` entries of `kind`, with the caller matching the entry at
// `position`.
void bmAuthenticatedOrList(benchmark::State& state) {
  const int64_t principals = state.range(0);
  const auto kind = static_cast<EntryKind>(state.range(1));
  const auto position = static_cast<Position>(state.range(2));

  envoy::config::rbac::v3::Principal principal;
  auto* ids = principal.mutable_or_ids();
  for (int64_t i = 0; i < principals; ++i) {
    auto* name = ids->add_ids()->mutable_authenticated()->mutable_principal_name();
    if (kind == EntryKind::Exact) {
      name->set_exact(workloadId(i));
    } else {
      name->set_prefix(namespacePrefix(i));
    }
  }

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  const MatcherConstPtr matcher = Matcher::create(principal, factory_context);

  const FakeConnection connection(
      std::make_shared<FakeSslConnectionInfo>(workloadId(callerIndex(principals, position))));
  const Http::TestRequestHeaderMapImpl headers;
  const testing::NiceMock<StreamInfo::MockStreamInfo> info;

  // Checks the answer before the timed loop, so a list that stopped matching cannot pass for a
  // faster matcher.
  RELEASE_ASSERT(matcher->matches(connection, headers, info) == (position != Position::None),
                 "the check gave the wrong answer for the caller's position");

  for (auto _ : state) { // NOLINT
    benchmark::DoNotOptimize(matcher->matches(connection, headers, info));
  }
}
BENCHMARK(bmAuthenticatedOrList)
    ->ArgsProduct({{10, 100, 1000, 10000},
                   {static_cast<int64_t>(EntryKind::Exact),
                    static_cast<int64_t>(EntryKind::Prefix)},
                   {static_cast<int64_t>(Position::First), static_cast<int64_t>(Position::Middle),
                    static_cast<int64_t>(Position::Last), static_cast<int64_t>(Position::None)}})
    ->ArgNames({"principals", "kind", "position"});

} // namespace
} // namespace RBAC
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
