#include <functional>

#include "envoy/extensions/geoip_providers/maxmind/v3/maxmind.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/common/stats/utility.h"
#include "source/extensions/geoip_providers/maxmind/config.h"
#include "source/extensions/geoip_providers/maxmind/geoip_provider.h"

#include "test/mocks/server/factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::ReturnRef;
using testing::SaveArg;

namespace Envoy {
namespace Extensions {
namespace GeoipProviders {
namespace Maxmind {

class GeoipProviderPeer {
public:
  static Stats::Scope& providerScope(const DriverSharedPtr& driver) {
    auto provider = std::static_pointer_cast<GeoipProvider>(driver);
    return provider->config_->getStatsScopeForTest();
  }
  // The stats of the database file the provider looks the given type up in.
  static const DbFileStats& dbFileStats(const DriverSharedPtr& driver, absl::string_view db_type) {
    auto provider = std::static_pointer_cast<GeoipProvider>(driver);
    const DbFileProviders& db_file_providers = provider->db_file_providers_;
    for (const DbFileProviderSharedPtr& db_file_provider :
         {db_file_providers.city_db_, db_file_providers.isp_db_, db_file_providers.anon_db_,
          db_file_providers.asn_db_, db_file_providers.country_db_}) {
      if (db_file_provider != nullptr && dbTypeName(db_file_provider->dbType()) == db_type) {
        return db_file_provider->stats_;
      }
    }
    PANIC(absl::StrCat("no Maxmind database file configured for ", db_type));
  }
  static Thread::ThreadSynchronizer& synchronizer(const DriverSharedPtr& driver) {
    auto provider = std::static_pointer_cast<GeoipProvider>(driver);
    return provider->synchronizer_;
  }
  static void setCountryDbToNull(const DriverSharedPtr& driver) {
    auto provider = std::static_pointer_cast<GeoipProvider>(driver);
    auto& db_file_provider = *provider->db_file_providers_.country_db_;
    absl::MutexLock lock(db_file_provider.mmdb_mutex_);
    db_file_provider.db_.reset();
  }
  static void setCityDbToNull(const DriverSharedPtr& driver) {
    auto provider = std::static_pointer_cast<GeoipProvider>(driver);
    auto& db_file_provider = *provider->db_file_providers_.city_db_;
    absl::MutexLock lock(db_file_provider.mmdb_mutex_);
    db_file_provider.db_.reset();
  }
};

namespace {
template <typename... Args> auto UnorderedElementsAreLowercase(Args... args) {
  return testing::UnorderedElementsAre(Http::LowerCaseString(args)...);
}

const std::string default_city_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb";

const std::string default_updated_city_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test-Updated.mmdb";

const std::string default_city_config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";

const std::string default_asn_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb";

const std::string default_updated_asn_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test-Updated.mmdb";

const std::string default_asn_config_yaml = R"EOF(
  common_provider_config:
    geo_field_keys:
      asn: "x-geo-asn"
  asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
)EOF";

const std::string default_isp_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb";

const std::string default_updated_isp_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test-Updated.mmdb";

const std::string default_isp_config_yaml = R"EOF(
  common_provider_config:
    geo_field_keys:
      isp: "x-geo-isp"
  isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
)EOF";

const std::string default_anon_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb";

const std::string default_updated_anon_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test-Updated.mmdb";

const std::string default_anon_config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";

// Country DB reload tests use City-Test databases since they contain country info and we have
// an updated version available. The `GeoIP2-Country-Test` DB is used for non-reload country tests.
const std::string default_country_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb";

const std::string default_updated_country_db_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test-Updated.mmdb";

const std::string default_country_config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";

// Invalid DB path for reload error tests.
const std::string invalid_db_path = "{{ test_rundir "
                                    "}}/test/extensions/geoip_providers/maxmind/test_data/"
                                    "libmaxminddb-offset-integer-overflow.mmdb";

} // namespace

class GeoipProviderTestBase {
public:
  GeoipProviderTestBase() : api_(Api::createApiForTest(stats_store_)) {
    provider_factory_ = dynamic_cast<MaxmindProviderFactory*>(
        Registry::FactoryRegistry<Geolocation::GeoipProviderFactory>::getFactory(
            "envoy.geoip_providers.maxmind"));
    ASSERT(provider_factory_);
  }

  ~GeoipProviderTestBase() {
    absl::WriterMutexLock lock(mutex_);
    on_changed_cbs_.clear();
  };

  void initializeProvider(const std::string& yaml,
                          std::optional<ConditionalInitializer>& conditional) {
    EXPECT_CALL(server_factory_context_, scope()).WillRepeatedly(ReturnRef(*scope_));
    EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillRepeatedly([this, &conditional] {
      Filesystem::MockWatcher* mock_watcher = new NiceMock<Filesystem::MockWatcher>();
      EXPECT_CALL(*mock_watcher, addWatch(_, Filesystem::Watcher::Events::MovedTo, _))
          .WillRepeatedly([this, &conditional](absl::string_view, uint32_t,
                                               Filesystem::Watcher::OnChangedCb cb) {
            {
              absl::WriterMutexLock lock(mutex_);
              on_changed_cbs_.reserve(1);
              on_changed_cbs_.emplace_back(std::move(cb));
            }
            if (on_add_watch_) {
              on_add_watch_();
            }
            if (conditional.has_value()) {
              conditional->setReady();
            }
            return absl::OkStatus();
          });
      return mock_watcher;
    });
    EXPECT_CALL(server_factory_context_, mainThreadDispatcher())
        .WillRepeatedly(ReturnRef(dispatcher_));
    envoy::extensions::geoip_providers::maxmind::v3::MaxMindConfig config;
    TestUtility::loadFromYaml(TestEnvironment::substitute(yaml), config);
    provider_ =
        provider_factory_->createGeoipProviderDriver(config, "prefix.", server_factory_context_);
  }

  void expectStats(const absl::string_view& db_type, const uint32_t total_count = 1,
                   const uint32_t hit_count = 1, const uint32_t error_count = 0,
                   const uint64_t build_epoch = 0) {
    auto& provider_scope = GeoipProviderPeer::providerScope(provider_);
    EXPECT_EQ(provider_scope.counterFromString(absl::StrCat(db_type, ".total")).value(),
              total_count);
    EXPECT_EQ(provider_scope.counterFromString(absl::StrCat(db_type, ".hit")).value(), hit_count);
    EXPECT_EQ(provider_scope.counterFromString(absl::StrCat(db_type, ".lookup_error")).value(),
              error_count);

    if (build_epoch > 0) {
      // Database file level stats belong to the shared database file rather than to this
      // provider. See DbFileStatsLiveInTheProviderScopeAndNameTheFile for their naming.
      EXPECT_EQ(GeoipProviderPeer::dbFileStats(provider_, db_type).db_build_epoch_.value(),
                build_epoch);
    }
  }

  void expectReloadStats(const absl::string_view& db_type, const uint32_t reload_success_count = 0,
                         const uint32_t reload_error_count = 0,
                         const uint32_t load_error_count = 0) {
    const DbFileStats& stats = GeoipProviderPeer::dbFileStats(provider_, db_type);
    EXPECT_EQ(stats.db_load_error_.value(), load_error_count);
    EXPECT_EQ(stats.db_reload_success_.value(), reload_success_count);
    EXPECT_EQ(stats.db_reload_error_.value(), reload_error_count);
  }

  Event::MockDispatcher dispatcher_;
  Stats::IsolatedStoreImpl stats_store_;
  Stats::ScopeSharedPtr scope_{stats_store_.createScope("")};
  Api::ApiPtr api_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  MaxmindProviderFactory* provider_factory_;
  Event::SimulatedTimeSystem time_system_;
  absl::flat_hash_map<std::string, std::string> captured_lookup_response_;
  absl::Mutex mutex_;
  std::vector<Filesystem::Watcher::OnChangedCb> on_changed_cbs_ ABSL_GUARDED_BY(mutex_);
  std::function<void()> on_add_watch_;
  std::optional<ConditionalInitializer> cb_added_nullopt = std::nullopt;
  DriverSharedPtr provider_;
};

class GeoipProviderTest : public testing::Test, public GeoipProviderTestBase {};

TEST_F(GeoipProviderTest, ValidConfigCityAndAsnDbsSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
        asn: "x-geo-asn"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(4, captured_lookup_response_.size());
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("Linköping", city_it->second);
  const auto& region_it = captured_lookup_response_.find("x-geo-region");
  EXPECT_EQ("E", region_it->second);
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ("SE", country_it->second);
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("29518", asn_it->second);
  expectStats("city_db");
  expectStats("asn_db");
}

TEST_F(GeoipProviderTest, CityDbExtendedFieldsLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
        city_geoname_id: "x-geo-city-geoname-id"
        latitude: "x-geo-latitude"
        longitude: "x-geo-longitude"
        time_zone: "x-geo-time-zone"
        region_name: "x-geo-region-name"
        region_geoname_id: "x-geo-region-geoname-id"
        country_geoname_id: "x-geo-country-geoname-id"
        continent_geoname_id: "x-geo-continent-geoname-id"
        country_name: "x-geo-country-name"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  // All 12 keys configured above resolve for this address.
  ASSERT_EQ(12, captured_lookup_response_.size());
  EXPECT_EQ("SE", captured_lookup_response_["x-geo-country"]);
  EXPECT_EQ("Sweden", captured_lookup_response_["x-geo-country-name"]);
  EXPECT_EQ("E", captured_lookup_response_["x-geo-region"]);
  EXPECT_EQ("Link\xc3\xb6ping", captured_lookup_response_["x-geo-city"]);
  EXPECT_EQ("2694762", captured_lookup_response_["x-geo-city-geoname-id"]);
  EXPECT_EQ("58.4167", captured_lookup_response_["x-geo-latitude"]);
  EXPECT_EQ("15.6167", captured_lookup_response_["x-geo-longitude"]);
  EXPECT_EQ("Europe/Stockholm", captured_lookup_response_["x-geo-time-zone"]);
  EXPECT_EQ("\xc3\x96sterg\xc3\xb6tland County", captured_lookup_response_["x-geo-region-name"]);
  EXPECT_EQ("2685867", captured_lookup_response_["x-geo-region-geoname-id"]);
  EXPECT_EQ("2661886", captured_lookup_response_["x-geo-country-geoname-id"]);
  EXPECT_EQ("6255148", captured_lookup_response_["x-geo-continent-geoname-id"]);
  expectStats("city_db");
}

TEST_F(GeoipProviderTest, CountryDbExtendedFieldsLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        country_geoname_id: "x-geo-country-geoname-id"
        continent_geoname_id: "x-geo-continent-geoname-id"
        country_name: "x-geo-country-name"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  ASSERT_EQ(4, captured_lookup_response_.size());
  EXPECT_EQ("SE", captured_lookup_response_["x-geo-country"]);
  EXPECT_EQ("Sweden", captured_lookup_response_["x-geo-country-name"]);
  EXPECT_EQ("2661886", captured_lookup_response_["x-geo-country-geoname-id"]);
  EXPECT_EQ("6255148", captured_lookup_response_["x-geo-continent-geoname-id"]);
  expectStats("country_db");
}

TEST_F(GeoipProviderTest, CountryGeonameIdFallbackToCityDb) {
  // When country_db is NOT configured, country-level fields fall back to city_db.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country_geoname_id: "x-geo-country-geoname-id"
        continent_geoname_id: "x-geo-continent-geoname-id"
        country_name: "x-geo-country-name"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  ASSERT_EQ(3, captured_lookup_response_.size());
  EXPECT_EQ("Sweden", captured_lookup_response_["x-geo-country-name"]);
  EXPECT_EQ("2661886", captured_lookup_response_["x-geo-country-geoname-id"]);
  EXPECT_EQ("6255148", captured_lookup_response_["x-geo-continent-geoname-id"]);
  expectStats("city_db");
}

TEST_F(GeoipProviderTest, CityDbExtendedFieldsUsAddress) {
  // US IP exercises metro_code (UINT16), postal_code, and latitude/longitude formatting.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
        latitude: "x-geo-latitude"
        longitude: "x-geo-longitude"
        time_zone: "x-geo-time-zone"
        postal_code: "x-geo-postal-code"
        metro_code: "x-geo-metro-code"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("216.160.83.56");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  ASSERT_EQ(7, captured_lookup_response_.size());
  EXPECT_EQ("US", captured_lookup_response_["x-geo-country"]);
  EXPECT_EQ("Milton", captured_lookup_response_["x-geo-city"]);
  EXPECT_EQ("47.2513", captured_lookup_response_["x-geo-latitude"]);
  EXPECT_EQ("-122.3149", captured_lookup_response_["x-geo-longitude"]);
  EXPECT_EQ("America/Los_Angeles", captured_lookup_response_["x-geo-time-zone"]);
  EXPECT_EQ("98354", captured_lookup_response_["x-geo-postal-code"]);
  EXPECT_EQ("819", captured_lookup_response_["x-geo-metro-code"]);
  expectStats("city_db");
}

TEST_F(GeoipProviderTest, CityDbSubregionAndFixedPrecisionLookup) {
  // 2.125.160.216 (Boxford, GB) has two subdivisions (England + West Berkshire),
  // a postal code, and round latitude/longitude that distinguish {:.4f} from shortest round-trip
  // (51.7500 vs 51.75, -1.2500 vs -1.25).
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
        region: "x-geo-region"
        latitude: "x-geo-latitude"
        longitude: "x-geo-longitude"
        time_zone: "x-geo-time-zone"
        postal_code: "x-geo-postal-code"
        city_geoname_id: "x-geo-city-geoname-id"
        region_name: "x-geo-region-name"
        region_geoname_id: "x-geo-region-geoname-id"
        subregion_geoname_id: "x-geo-subregion-geoname-id"
        country_geoname_id: "x-geo-country-geoname-id"
        continent_geoname_id: "x-geo-continent-geoname-id"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("2.125.160.216");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  ASSERT_EQ(13, captured_lookup_response_.size());
  EXPECT_EQ("GB", captured_lookup_response_["x-geo-country"]);
  EXPECT_EQ("Boxford", captured_lookup_response_["x-geo-city"]);
  EXPECT_EQ("ENG", captured_lookup_response_["x-geo-region"]);
  EXPECT_EQ("51.7500", captured_lookup_response_["x-geo-latitude"]);
  EXPECT_EQ("-1.2500", captured_lookup_response_["x-geo-longitude"]);
  EXPECT_EQ("Europe/London", captured_lookup_response_["x-geo-time-zone"]);
  EXPECT_EQ("OX1", captured_lookup_response_["x-geo-postal-code"]);
  EXPECT_EQ("2655045", captured_lookup_response_["x-geo-city-geoname-id"]);
  EXPECT_EQ("England", captured_lookup_response_["x-geo-region-name"]);
  EXPECT_EQ("6269131", captured_lookup_response_["x-geo-region-geoname-id"]);
  EXPECT_EQ("3333217", captured_lookup_response_["x-geo-subregion-geoname-id"]);
  EXPECT_EQ("2635167", captured_lookup_response_["x-geo-country-geoname-id"]);
  EXPECT_EQ("6255148", captured_lookup_response_["x-geo-continent-geoname-id"]);
  expectStats("city_db");
}

// The provider reports every configured output key, so the HTTP filter can remove them from a
// request before the lookup; a key that was not configured is not reported.
TEST_F(GeoipProviderTest, GeoHeaderNamesListEveryConfiguredKey) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
        asn: "x-geo-asn"
        anon_vpn: "x-geo-anon-vpn"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  EXPECT_THAT(provider_->geoHeaderNames(),
              UnorderedElementsAreLowercase("x-geo-country", "x-geo-region", "x-geo-city",
                                            "x-geo-asn", "x-geo-anon-vpn"));
}

// The deprecated geo_headers_to_add form, including the is_anon fallback, reports its keys too.
TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(GeoHeaderNamesListDeprecatedGeoHeadersToAdd)) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        country: "x-geo-country"
        is_anon: "x-geo-anon"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  EXPECT_THAT(provider_->geoHeaderNames(),
              UnorderedElementsAreLowercase("x-geo-country", "x-geo-anon"));
}

TEST_F(GeoipProviderTest, ValidConfigAsnDbsSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("29518", asn_it->second);
  expectStats("asn_db");
}

TEST_F(GeoipProviderTest, ValidConfigAsnDbsWithAsnOrgSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
        asn_org: "x-geo-asn-org"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("29518", asn_it->second);
  const auto& asn_org_it = captured_lookup_response_.find("x-geo-asn-org");
  EXPECT_EQ("Bredband2 AB", asn_org_it->second);
  expectStats("asn_db");
}

TEST_F(GeoipProviderTest, AsnOrgFallbackToIspDbSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn_org: "x-geo-asn-org"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::1.128.0.1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& asn_org_it = captured_lookup_response_.find("x-geo-asn-org");
  EXPECT_EQ("Telstra Internet", asn_org_it->second);
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, AsnDbTakesPrecedenceOverIspDbForAsnOrgLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
        asn_org: "x-geo-asn-org"
        isp: "x-geo-isp"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(3, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("29518", asn_it->second);
  const auto& asn_org_it = captured_lookup_response_.find("x-geo-asn-org");
  EXPECT_EQ("Bredband2 AB", asn_org_it->second);
  expectStats("asn_db");
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, ValidConfigUsingIspDbSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::1.128.0.1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("1221", asn_it->second);
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, ValidConfigUsingAsnAndIspDbsSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
        isp: "x-geo-isp"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("2c0f:ff80::");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("237", asn_it->second);
  expectStats("asn_db");
  const auto& isp_it = captured_lookup_response_.find("x-geo-isp");
  EXPECT_EQ("Merit Network Inc.", isp_it->second);
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, AsnDbAndIspDbNotSetCausesEnvoyBug) {
  // Configuration that exposes the logical bug:
  // 1. ASN header is requested (triggers lookupInAsnDb call)
  // 2. No ASN database path configured (asn_db_ptr will be null)
  // 3. No ISP database path configured (isIspDbSet() returns false)
  // This should trigger IS_ENVOY_BUG.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::1.128.0.1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));

  // This should trigger IS_ENVOY_BUG because there's no fallback database
  // (neither ASN DB nor ISP DB is configured for ASN lookup)
  EXPECT_ENVOY_BUG(provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std)),
                   "Maxmind asn database must be initialised for performing lookups");

  EXPECT_EQ(0, captured_lookup_response_.size());
}

// Test case showing the correct behavior when ISP DB serves as ASN fallback
TEST_F(GeoipProviderTest, AsnLookupFallsBackToIspDb) {
  // This configuration should work correctly:
  // 1. ASN header is requested but no ASN database configured
  // 2. ISP database is configured and should provide ASN as fallback
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::1.128.0.0");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));

  // This should NOT trigger IS_ENVOY_BUG because ISP DB can provide ASN
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));

  // ASN should be retrieved from ISP database
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("1221", asn_it->second);
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, ValidConfigUsingAsnDbNotReadingIspDbsSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        asn: "x-geo-asn"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.0.0.123");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("15169", asn_it->second);
  expectStats("asn_db");
  expectStats("isp_db", 0, 0, 0);
}

TEST_F(GeoipProviderTest, ValidConfigIspDbsSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        isp: "x-geo-isp"
        asn: "x-geo-asn"
        apple_private_relay: "x-geo-apple-private-relay"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::12.96.16.1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(3, captured_lookup_response_.size());
  const auto& isp_it = captured_lookup_response_.find("x-geo-isp");
  EXPECT_EQ("AT&T Services", isp_it->second);
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("7018", asn_it->second);
  const auto& apple_it = captured_lookup_response_.find("x-geo-apple-private-relay");
  EXPECT_EQ("false", apple_it->second);
  expectStats("isp_db");
}

TEST_F(GeoipProviderTest, ValidConfigCityLookupError) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/MaxMind-DB-test-ipv4-24.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("2345:0425:2CA1:0:0:0567:5673:23b5");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  expectStats("city_db", 1, 0, 1);
  EXPECT_EQ(0, captured_lookup_response_.size());
}

// Tests for anonymous database replicate expectations from corresponding Maxmind tests:
// https://github.com/maxmind/GeoIP2-perl/blob/main/t/GeoIP2/Database/Reader-Anonymous-IP.t
TEST_F(GeoipProviderTest, ValidConfigAnonVpnSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
        anon_vpn: "x-geo-anon-vpn"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.2.0.0");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  const auto& anon_vpn_it = captured_lookup_response_.find("x-geo-anon-vpn");
  EXPECT_EQ("true", anon_vpn_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, ValidConfigAnonHostingSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
        anon_hosting: "x-geo-anon-hosting"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("71.160.223.45");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  const auto& anon_hosting_it = captured_lookup_response_.find("x-geo-anon-hosting");
  EXPECT_EQ("true", anon_hosting_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, ValidConfigAnonHostingOnlySuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon_hosting: "x-geo-anon-hosting"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("71.160.223.45");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), lookup_cb.AsStdFunction());
  EXPECT_THAT(captured_lookup_response_,
              testing::UnorderedElementsAre(testing::Pair("x-geo-anon-hosting", "true")));
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, ValidConfigUsingCityDbNoHeadersAddedWhenIpIsNotInDb) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";

  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.2.3.4");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(0, captured_lookup_response_.size());
  expectStats("city_db", 1, 0, 1);
}

TEST_F(GeoipProviderTest, ValidConfigAnonTorNodeSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
        anon_tor: "x-geo-anon-tor"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("65.4.3.2");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  const auto& anon_tor_it = captured_lookup_response_.find("x-geo-anon-tor");
  EXPECT_EQ("true", anon_tor_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, ValidConfigAnonProxySuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
        anon_proxy: "x-geo-anon-proxy"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("abcd:1000::1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  const auto& anon_tor_it = captured_lookup_response_.find("x-geo-anon-proxy");
  EXPECT_EQ("true", anon_tor_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, ValidConfigEmptyLookupResult) {
  initializeProvider(default_anon_config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("10.10.10.10");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(0, captured_lookup_response_.size());
  expectStats("anon_db", 1, 0);
}

TEST_F(GeoipProviderTest, ValidConfigCityMultipleLookups) {
  initializeProvider(default_city_config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address1 =
      Network::Utility::parseInternetAddressNoThrow("2.125.160.216");
  Geolocation::LookupRequest lookup_rq1{std::move(remote_address1)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq1), std::move(lookup_cb_std));
  EXPECT_EQ(3, captured_lookup_response_.size());
  // Another lookup request.
  Network::Address::InstanceConstSharedPtr remote_address2 =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_rq2{std::move(remote_address2)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb2;
  auto lookup_cb_std2 = lookup_cb2.AsStdFunction();
  EXPECT_CALL(lookup_cb2, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq2), std::move(lookup_cb_std2));
  EXPECT_EQ(3, captured_lookup_response_.size());
  expectStats("city_db", 2, 2);
}

TEST_F(GeoipProviderTest, DbReloadedOnMmdbFileUpdate) {
  constexpr absl::string_view config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
    city_db_path: {}
  )EOF";
  std::string city_db_path = TestEnvironment::substitute(
      "{{ test_rundir "
      "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb");
  std::string reloaded_city_db_path = TestEnvironment::substitute(
      "{{ test_rundir "
      "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test-Updated.mmdb");
  const std::string formatted_config =
      fmt::format(config_yaml, TestEnvironment::substitute(city_db_path));
  auto cb_added_opt = std::make_optional<ConditionalInitializer>();
  initializeProvider(formatted_config, cb_added_opt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(3, captured_lookup_response_.size());
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("London", city_it->second);
  TestEnvironment::renameFile(city_db_path, city_db_path + "1");
  TestEnvironment::renameFile(reloaded_city_db_path, city_db_path);
  cb_added_opt.value().waitReady();
  {
    absl::ReaderMutexLock guard(mutex_);
    EXPECT_OK(on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo));
  }
  expectReloadStats("city_db", 1, 0);
  captured_lookup_response_.clear();
  EXPECT_EQ(0, captured_lookup_response_.size());
  remote_address = Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_rq2{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb2;
  auto lookup_cb_std2 = lookup_cb2.AsStdFunction();
  EXPECT_CALL(lookup_cb2, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq2), std::move(lookup_cb_std2));

  const auto& city1_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("BoxfordImaginary", city1_it->second);
  // Clean up modifications to mmdb file names.
  TestEnvironment::renameFile(city_db_path, reloaded_city_db_path);
  TestEnvironment::renameFile(city_db_path + "1", city_db_path);
}

TEST_F(GeoipProviderTest, DbEpochGaugeUpdatesWhenReloadedOnMmdbFileUpdate) {
  constexpr absl::string_view config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: {}
  )EOF";
  std::string city_db_path = TestEnvironment::substitute(
      "{{ test_rundir "
      "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb");
  std::string reloaded_city_db_path = TestEnvironment::substitute(
      "{{ test_rundir "
      "}}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test-Updated.mmdb");
  const std::string formatted_config =
      fmt::format(config_yaml, TestEnvironment::substitute(city_db_path));
  auto cb_added_opt = std::make_optional<ConditionalInitializer>();
  initializeProvider(formatted_config, cb_added_opt);
  expectStats("city_db", 0, 0, 0, 1671567063);
  TestEnvironment::renameFile(city_db_path, city_db_path + "1");
  TestEnvironment::renameFile(reloaded_city_db_path, city_db_path);
  cb_added_opt.value().waitReady();
  {
    absl::ReaderMutexLock guard(mutex_);
    EXPECT_OK(on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo));
  }
  expectReloadStats("city_db", 1, 0);
  expectStats("city_db", 0, 0, 0, 1753263760);

  // Clean up modifications to mmdb file names.
  TestEnvironment::renameFile(city_db_path, reloaded_city_db_path);
  TestEnvironment::renameFile(city_db_path + "1", city_db_path);
}

// Country DB specific tests.
TEST_F(GeoipProviderTest, ValidConfigCountryDbSuccessfulLookup) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ("SE", country_it->second);
  expectStats("country_db");
}

TEST_F(GeoipProviderTest, CountryDbTakesPrecedenceOverCityDb) {
  // When both Country DB and City DB are configured, Country DB should be used for country lookup.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ("SE", country_it->second);
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("Linköping", city_it->second);
  // Country DB should be used for country lookup.
  expectStats("country_db", 1, 1, 0);
  // City DB should only be used for city lookup (not country).
  expectStats("city_db", 1, 1, 0);
}

TEST_F(GeoipProviderTest, CountryFallsBackToCityDbWhenCountryDbNotConfigured) {
  // When only City DB is configured, country lookup should fall back to City DB.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ("SE", country_it->second);
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("Linköping", city_it->second);
  // Country should be looked up from City DB.
  expectStats("city_db", 1, 1, 0);
}

// Test Country DB lookup error when MMDB_get_entry_data_list fails due to corrupted entry data.
TEST_F(GeoipProviderTest, CountryDbLookupErrorCorruptedEntryData) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/corrupted-entry-data.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  // Use an IP that should be in the Country DB.
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  // With corrupted entry data, we expect lookup_error to be incremented.
  expectStats("country_db", 1, 0, 1);
}

// Test Country DB lookup when country_db is null but City DB is available.
TEST_F(GeoipProviderTest, CountryDbLookupWithNullDbAndCityFallback) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        city: "x-geo-city"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);

  // Force country_db_ to be null using friend peer class.
  GeoipProviderPeer::setCountryDbToNull(provider_);

  // Use an IP (London, UK) that works in City DB.
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();

  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));

  // Country header should be missing because the country DB is null and the city DB
  // skipped the country lookup because isCountryDbSet() is true.
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ(captured_lookup_response_.end(), country_it);

  // City header should be present proving lookupInCityDb ran and provider didn't crash.
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_NE(captured_lookup_response_.end(), city_it);
  EXPECT_EQ("London", city_it->second);
}

// Test Country DB lookup when country_db is null and NO City DB.
TEST_F(GeoipProviderTest, CountryDbLookupWithNullDbAndNoFallback) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);

  // Force country_db_ to be null.
  GeoipProviderPeer::setCountryDbToNull(provider_);

  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};

  auto lookup_cb_std = [&](Geolocation::LookupResult&&) {};

  // Should trigger IS_ENVOY_BUG.
  EXPECT_ENVOY_BUG(
      { provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std)); },
      "Maxmind country database must be initialised for performing lookups");
}

// A database that cannot be opened at startup rejects the configuration rather than crashing.
TEST_F(GeoipProviderTest, GeoDbPathDoesNotExist) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data_atc/GeoLite2-City-Test.mmdb"
  )EOF";
  EXPECT_THROW_WITH_REGEX(initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
                          "Unable to open Maxmind database file");
}

TEST_F(GeoipProviderTest, AllowsMissingDatabaseAndLoadsItWhenItAppears) {
  const std::string missing_db_path = TestEnvironment::temporaryPath("missing-city.mmdb");
  const std::string config_yaml = absl::StrFormat(R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "%s"
    allow_missing_database: true
  )EOF",
                                                  missing_db_path);
  EXPECT_LOG_CONTAINS("warning", "Starting without Maxmind database city_db",
                      initializeProvider(config_yaml, cb_added_nullopt));
  expectReloadStats("city_db", 0, 0, 1);

  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_request{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillOnce(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_request), std::move(lookup_cb_std));
  EXPECT_TRUE(captured_lookup_response_.empty());
  expectStats("city_db", 1, 0, 1);

  TestEnvironment::writeStringToFileForTest(
      missing_db_path,
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(default_city_db_path)),
      true);
  {
    absl::ReaderMutexLock guard(mutex_);
    ASSERT_EQ(1, on_changed_cbs_.size());
    EXPECT_OK(on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo));
  }
  expectReloadStats("city_db", 1, 0, 1);

  captured_lookup_response_.clear();
  remote_address = Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest second_lookup_request{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> second_lookup_cb;
  auto second_lookup_cb_std = second_lookup_cb.AsStdFunction();
  EXPECT_CALL(second_lookup_cb, Call(_)).WillOnce(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(second_lookup_request), std::move(second_lookup_cb_std));
  EXPECT_EQ("London", captured_lookup_response_["x-geo-city"]);
  expectStats("city_db", 2, 1, 1);
}

TEST_F(GeoipProviderTest, CountsMissingPrimaryDatabasesWhenFallbackFilesAreConfigured) {
  const auto config_yaml = absl::StrFormat(R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        asn: "x-geo-asn"
    country_db_path: "%s"
    asn_db_path: "%s"
    city_db_path: "%s"
    isp_db_path: "%s"
    allow_missing_database: true
  )EOF",
                                           TestEnvironment::temporaryPath("absent-country.mmdb"),
                                           TestEnvironment::temporaryPath("absent-asn.mmdb"),
                                           default_city_db_path, default_isp_db_path);
  initializeProvider(config_yaml, cb_added_nullopt);
  Geolocation::LookupRequest request{Network::Utility::parseInternetAddressNoThrow("81.2.69.144")};
  provider_->lookup(std::move(request),
                    [](Geolocation::LookupResult&& result) { EXPECT_TRUE(result.empty()); });
  expectStats("asn_db", 1, 0, 1);
  expectStats("country_db", 1, 0, 1);
}

TEST_F(GeoipProviderTest, LoadsDatabaseCreatedDuringWatcherRegistration) {
  const std::string missing_db_path = TestEnvironment::temporaryPath("watch-race-city.mmdb");
  const std::string config_yaml = absl::StrFormat(R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "%s"
    allow_missing_database: true
  )EOF",
                                                  missing_db_path);
  on_add_watch_ = [&] {
    TestEnvironment::writeStringToFileForTest(
        missing_db_path,
        TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(default_city_db_path)),
        true);
  };

  initializeProvider(config_yaml, cb_added_nullopt);
  expectReloadStats("city_db");

  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("81.2.69.144");
  Geolocation::LookupRequest lookup_request{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillOnce(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_request), std::move(lookup_cb_std));
  EXPECT_EQ("London", captured_lookup_response_["x-geo-city"]);
  expectStats("city_db");
}

TEST_F(GeoipProviderTest, AllowMissingDatabaseRejectsNonMissingFileOpenError) {
  const std::string regular_file_path = TestEnvironment::temporaryPath("not-a-directory");
  TestEnvironment::writeStringToFileForTest(regular_file_path, "not a directory", true);
  const std::string db_path = absl::StrCat(regular_file_path, "/city.mmdb");
  const std::string config_yaml = absl::StrFormat(R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "%s"
    allow_missing_database: true
  )EOF",
                                                  db_path);

  EXPECT_THROW_WITH_REGEX(initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
                          "Unable to open Maxmind database file");
}

TEST_F(GeoipProviderTest, AllowMissingDatabaseRejectsInvalidDatabase) {
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/libmaxminddb-offset-integer-overflow.mmdb"
    allow_missing_database: true
  )EOF";
  EXPECT_THROW_WITH_REGEX(initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
                          "Unable to open Maxmind database file");
}

TEST_F(GeoipProviderTest, CityOnlyFieldsWithoutCityDbRejected) {
  // city field configured without city_db — rejected at config load.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
        asn: "x-geo-asn"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  EXPECT_THROW_WITH_REGEX(initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
                          "city_db_path is required for the configured geo_field_keys");
}

TEST_F(GeoipProviderTest, ExtendedCityFieldsWithoutCityDbRejected) {
  // Extended city-only field (latitude) configured without city_db.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        latitude: "x-geo-latitude"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
  )EOF";
  EXPECT_THROW_WITH_REGEX(initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
                          "city_db_path is required for the configured geo_field_keys");
}

TEST_F(GeoipProviderTest, CountryFieldsWithoutAnyDbRejected) {
  // country configured with neither country_db_path nor city_db_path.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  EXPECT_THROW_WITH_REGEX(
      initializeProvider(config_yaml, cb_added_nullopt), EnvoyException,
      "country_db_path or city_db_path is required for the configured geo_field_keys");
}

TEST_F(GeoipProviderTest, CityDbLookupWithNullDb) {
  // Config passes validation (city_db_path is set), but the DB is nulled at runtime
  // to keep IS_ENVOY_BUG coverage for lookupInCityDb.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  initializeProvider(config_yaml, cb_added_nullopt);
  GeoipProviderPeer::setCityDbToNull(provider_);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  auto lookup_cb_std = [&](Geolocation::LookupResult&&) {};
  EXPECT_ENVOY_BUG(
      { provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std)); },
      "Maxmind city database must be initialised for performing lookups");
}

struct GeoipProviderGeoDbNotSetTestCase {
  GeoipProviderGeoDbNotSetTestCase() = default;
  GeoipProviderGeoDbNotSetTestCase(const std::string& yaml_config, const std::string& db_type)
      : yaml_config_(yaml_config), db_type_(db_type) {}
  GeoipProviderGeoDbNotSetTestCase(const GeoipProviderGeoDbNotSetTestCase& rhs) = default;

  std::string yaml_config_;
  std::string db_type_;
};

class GeoipProviderGeoDbNotSetDeathTest
    : public ::testing::TestWithParam<GeoipProviderGeoDbNotSetTestCase>,
      public GeoipProviderTestBase {};

TEST_P(GeoipProviderGeoDbNotSetDeathTest, GeoDbNotSetForConfiguredHeader) {
  GeoipProviderGeoDbNotSetTestCase test_case = GetParam();
  initializeProvider(test_case.yaml_config_, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("78.26.243.166");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  EXPECT_ENVOY_BUG(
      provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std)),
      fmt::format("envoy bug failure: false. Details: Maxmind {} database must be initialised for "
                  "performing lookups",
                  test_case.db_type_));
}

struct GeoipProviderGeoDbNotSetTestCase geo_db_not_set_test_cases[] = {
    {
        R"EOF(
    common_provider_config:
      geo_field_keys:
        city: "x-geo-city"
        asn: "x-geo-asn"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF",
        "asn"},
    // The city-without-city_db case is now rejected at config load time
    // (see CityOnlyFieldsWithoutCityDbRejected), so it is no longer a death test.
    {
        R"EOF(
    common_provider_config:
      geo_field_keys:
        anon: "x-geo-anon"
        asn: "x-geo-asn"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF",
        "anon"},
    {
        R"EOF(
      common_provider_config:
        geo_field_keys:
          isp: "x-geo-isp"
          asn: "x-geo-asn"
      asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
    )EOF",
        "isp"},
};

INSTANTIATE_TEST_SUITE_P(TestName, GeoipProviderGeoDbNotSetDeathTest,
                         ::testing::ValuesIn(geo_db_not_set_test_cases));

struct MmdbReloadTestCase {

  MmdbReloadTestCase() = default;
  MmdbReloadTestCase(const std::string& yaml_config, const std::string& db_type,
                     const std::string& source_db_file_path,
                     const std::string& reloaded_db_file_path,
                     const std::string& expected_header_name,
                     const std::string& expected_header_value,
                     const std::string& expected_reloaded_header_value, const std::string& ip)
      : yaml_config_(yaml_config), db_type_(db_type), source_db_file_path_(source_db_file_path),
        reloaded_db_file_path_(reloaded_db_file_path), expected_header_name_(expected_header_name),
        expected_header_value_(expected_header_value),
        expected_reloaded_header_value_(expected_reloaded_header_value), ip_(ip) {}
  MmdbReloadTestCase(const MmdbReloadTestCase& rhs) = default;

  std::string yaml_config_;
  std::string db_type_;
  std::string source_db_file_path_;
  std::string reloaded_db_file_path_;
  std::string expected_header_name_;
  std::string expected_header_value_;
  std::string expected_reloaded_header_value_;
  std::string ip_;
};

class MmdbReloadImplTest : public ::testing::TestWithParam<MmdbReloadTestCase>,
                           public GeoipProviderTestBase {};

TEST_P(MmdbReloadImplTest, MmdbReloaded) {
  MmdbReloadTestCase test_case = GetParam();
  auto cb_added_opt = std::make_optional<ConditionalInitializer>();
  initializeProvider(test_case.yaml_config_, cb_added_opt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  const auto& geoip_header_it = captured_lookup_response_.find(test_case.expected_header_name_);
  EXPECT_EQ(test_case.expected_header_value_, geoip_header_it->second);
  expectStats(test_case.db_type_, 1, 1);
  std::string source_db_file_path = TestEnvironment::substitute(test_case.source_db_file_path_);
  std::string reloaded_db_file_path = TestEnvironment::substitute(test_case.reloaded_db_file_path_);
  TestEnvironment::renameFile(source_db_file_path, source_db_file_path + "1");
  TestEnvironment::renameFile(reloaded_db_file_path, source_db_file_path);
  cb_added_opt.value().waitReady();
  {
    absl::ReaderMutexLock guard(mutex_);
    EXPECT_OK(on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo));
  }
  expectReloadStats(test_case.db_type_, 1, 0);
  captured_lookup_response_.clear();
  remote_address = Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
  Geolocation::LookupRequest lookup_rq2{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb2;
  auto lookup_cb_std2 = lookup_cb2.AsStdFunction();
  EXPECT_CALL(lookup_cb2, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq2), std::move(lookup_cb_std2));
  const auto& geoip_header1_it = captured_lookup_response_.find(test_case.expected_header_name_);
  EXPECT_EQ(test_case.expected_reloaded_header_value_, geoip_header1_it->second);
  // Clean up modifications to mmdb file names.
  TestEnvironment::renameFile(source_db_file_path, reloaded_db_file_path);
  TestEnvironment::renameFile(source_db_file_path + "1", source_db_file_path);
}

TEST_P(MmdbReloadImplTest, MmdbReloadedInFlightReadsNotAffected) {
  MmdbReloadTestCase test_case = GetParam();
  auto cb_added_opt = std::make_optional<ConditionalInitializer>();
  initializeProvider(test_case.yaml_config_, cb_added_opt);
  GeoipProviderPeer::synchronizer(provider_).enable();
  const auto lookup_sync_point_name = test_case.db_type_.append("_lookup_pre_complete");
  // Start a thread that performs geoip lookup and wait in the worker thread right after reading the
  // copy of mmdb instance.
  GeoipProviderPeer::synchronizer(provider_).waitOn(lookup_sync_point_name);
  std::thread t0([&] {
    Network::Address::InstanceConstSharedPtr remote_address =
        Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
    Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
    testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
    auto lookup_cb_std = lookup_cb.AsStdFunction();
    EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
    provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
    const auto& geoip_header_it = captured_lookup_response_.find(test_case.expected_header_name_);
    EXPECT_EQ(test_case.expected_header_value_, geoip_header_it->second);
    // Second lookup should read the updated value.
    captured_lookup_response_.clear();
    remote_address = Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
    Geolocation::LookupRequest lookup_rq2{std::move(remote_address)};
    testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb2;
    auto lookup_cb_std2 = lookup_cb2.AsStdFunction();
    EXPECT_CALL(lookup_cb2, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
    provider_->lookup(std::move(lookup_rq2), std::move(lookup_cb_std2));
    const auto& geoip_header1_it = captured_lookup_response_.find(test_case.expected_header_name_);
    EXPECT_EQ(test_case.expected_reloaded_header_value_, geoip_header1_it->second);
  });
  // Wait until the thread is actually waiting.
  GeoipProviderPeer::synchronizer(provider_).barrierOn(lookup_sync_point_name);
  std::string source_db_file_path = TestEnvironment::substitute(test_case.source_db_file_path_);
  std::string reloaded_db_file_path = TestEnvironment::substitute(test_case.reloaded_db_file_path_);
  TestEnvironment::renameFile(source_db_file_path, source_db_file_path + "1");
  TestEnvironment::renameFile(reloaded_db_file_path, source_db_file_path);
  cb_added_opt.value().waitReady();
  {
    absl::ReaderMutexLock guard(mutex_);
    EXPECT_OK(on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo));
  }
  GeoipProviderPeer::synchronizer(provider_).signal(lookup_sync_point_name);
  t0.join();
  // Clean up modifications to mmdb file names.
  TestEnvironment::renameFile(source_db_file_path, reloaded_db_file_path);
  TestEnvironment::renameFile(source_db_file_path + "1", source_db_file_path);
}

struct MmdbReloadTestCase mmdb_reload_test_cases[] = {
    {default_city_config_yaml, "city_db", default_city_db_path, default_updated_city_db_path,
     "x-geo-city", "London", "BoxfordImaginary", "81.2.69.144"},
    {default_isp_config_yaml, "isp_db", default_isp_db_path, default_updated_isp_db_path,
     "x-geo-isp", "AT&T Services", "AT&T Services Special", "::12.96.16.1"},
    {default_asn_config_yaml, "asn_db", default_asn_db_path, default_updated_asn_db_path,
     "x-geo-asn", "237", "23742", "2806:2000::"},
    {default_anon_config_yaml, "anon_db", default_anon_db_path, default_updated_anon_db_path,
     "x-geo-anon", "true", "false", "65.4.3.2"},
    // Country DB uses City-Test databases since they contain country info and we have an updated
    // version. Both databases return GB for this IP.
    {default_country_config_yaml, "country_db", default_country_db_path,
     default_updated_country_db_path, "x-geo-country", "GB", "GB", "81.2.69.144"},
};

INSTANTIATE_TEST_SUITE_P(TestName, MmdbReloadImplTest, ::testing::ValuesIn(mmdb_reload_test_cases));

// Parametrized test for reload errors. It verifies that when db reload fails, the old db is used.
struct MmdbReloadErrorTestCase {
  MmdbReloadErrorTestCase() = default;
  MmdbReloadErrorTestCase(const std::string& yaml_config, const std::string& db_type,
                          const std::string& source_db_file_path,
                          const std::string& expected_header_name,
                          const std::string& expected_header_value, const std::string& ip,
                          uint32_t expected_lookup_count)
      : yaml_config_(yaml_config), db_type_(db_type), source_db_file_path_(source_db_file_path),
        expected_header_name_(expected_header_name), expected_header_value_(expected_header_value),
        ip_(ip), expected_lookup_count_(expected_lookup_count) {}
  MmdbReloadErrorTestCase(const MmdbReloadErrorTestCase& rhs) = default;

  std::string yaml_config_;
  std::string db_type_;
  std::string source_db_file_path_;
  std::string expected_header_name_;
  std::string expected_header_value_;
  std::string ip_;
  uint32_t expected_lookup_count_;
};

class MmdbReloadErrorImplTest : public ::testing::TestWithParam<MmdbReloadErrorTestCase>,
                                public GeoipProviderTestBase {};

TEST_P(MmdbReloadErrorImplTest, MmdbReloadErrorUsesPreviousDb) {
  MmdbReloadErrorTestCase test_case = GetParam();
  auto cb_added_opt = std::make_optional<ConditionalInitializer>();
  initializeProvider(test_case.yaml_config_, cb_added_opt);
  std::string source_db_file_path = TestEnvironment::substitute(test_case.source_db_file_path_);
  std::string invalid_db_file_path = TestEnvironment::substitute(invalid_db_path);

  // Initial lookup should succeed using the valid DB.
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(test_case.expected_lookup_count_, captured_lookup_response_.size());
  const auto& header_it = captured_lookup_response_.find(test_case.expected_header_name_);
  EXPECT_EQ(test_case.expected_header_value_, header_it->second);

  // Replace db with invalid file and trigger reload.
  TestEnvironment::renameFile(source_db_file_path, source_db_file_path + "1");
  TestEnvironment::renameFile(invalid_db_file_path, source_db_file_path);
  cb_added_opt.value().waitReady();
  {
    absl::ReaderMutexLock guard(mutex_);
    // The reload failure is reported back to the filesystem watcher.
    EXPECT_THAT(
        on_changed_cbs_[0](Filesystem::Watcher::Events::MovedTo),
        StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                 testing::HasSubstr("Unable to open Maxmind database file")));
  }
  // On reload error the old db instance should be used for subsequent lookup requests.
  expectReloadStats(test_case.db_type_, 0, 1);

  // Lookup should still work using the previously loaded valid DB.
  captured_lookup_response_.clear();
  EXPECT_EQ(0, captured_lookup_response_.size());
  remote_address = Network::Utility::parseInternetAddressNoThrow(test_case.ip_);
  Geolocation::LookupRequest lookup_rq2{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb2;
  auto lookup_cb_std2 = lookup_cb2.AsStdFunction();
  EXPECT_CALL(lookup_cb2, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq2), std::move(lookup_cb_std2));
  const auto& header2_it = captured_lookup_response_.find(test_case.expected_header_name_);
  EXPECT_EQ(test_case.expected_header_value_, header2_it->second);

  // Clean up modifications to db file names.
  TestEnvironment::renameFile(source_db_file_path, invalid_db_file_path);
  TestEnvironment::renameFile(source_db_file_path + "1", source_db_file_path);
}

// Config with full path for city_db reload error test.
const std::string city_db_reload_error_config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";

// Config with full path for country_db reload error test.
const std::string country_db_reload_error_config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country"
    country_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb"
  )EOF";

// Country DB reload error test uses actual Country-Test MMDB for testing.
const std::string country_db_reload_error_path =
    "{{ test_rundir "
    "}}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Country-Test.mmdb";

struct MmdbReloadErrorTestCase mmdb_reload_error_test_cases[] = {
    {city_db_reload_error_config_yaml, "city_db", default_city_db_path, "x-geo-city", "London",
     "81.2.69.144", 3},
    {country_db_reload_error_config_yaml, "country_db", country_db_reload_error_path,
     "x-geo-country", "SE", "89.160.20.112", 1},
};

INSTANTIATE_TEST_SUITE_P(TestName, MmdbReloadErrorImplTest,
                         ::testing::ValuesIn(mmdb_reload_error_test_cases));

// Tests for deprecated geo_headers_to_add backward compatibility.
// These tests are disabled when building with ENVOY_DISABLE_DEPRECATED_FEATURES.

TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(DeprecatedGeoHeadersToAddSuccessfulLookup)) {
  // Verify that lookups work correctly when using the deprecated geo_headers_to_add field.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        country: "x-geo-country"
        region: "x-geo-region"
        city: "x-geo-city"
        asn: "x-geo-asn"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
    asn_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-ASN-Test.mmdb"
  )EOF";
  EXPECT_LOG_CONTAINS("warning", "Using deprecated option",
                      initializeProvider(config_yaml, cb_added_nullopt););
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(4, captured_lookup_response_.size());
  const auto& city_it = captured_lookup_response_.find("x-geo-city");
  EXPECT_EQ("Linköping", city_it->second);
  const auto& region_it = captured_lookup_response_.find("x-geo-region");
  EXPECT_EQ("E", region_it->second);
  const auto& country_it = captured_lookup_response_.find("x-geo-country");
  EXPECT_EQ("SE", country_it->second);
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("29518", asn_it->second);
  expectStats("city_db");
  expectStats("asn_db");
}

TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(DeprecatedIsAnonFieldFallback)) {
  // Verify that the deprecated is_anon field correctly falls back to anon.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        is_anon: "x-geo-anon"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  EXPECT_LOG_CONTAINS("warning", "Using deprecated option",
                      initializeProvider(config_yaml, cb_added_nullopt););
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.2.0.0");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  // is_anon falls back to anon header.
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(DeprecatedAnonFieldTakesPrecedenceOverIsAnon)) {
  // When both anon and is_anon are set, anon should take precedence.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        anon: "x-geo-anon-new"
        is_anon: "x-geo-anon-old"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  EXPECT_LOG_CONTAINS("warning", "Using deprecated option",
                      initializeProvider(config_yaml, cb_added_nullopt););
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.2.0.0");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  // anon takes precedence over is_anon.
  EXPECT_EQ(1, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon-new");
  EXPECT_EQ("true", anon_it->second);
  // is_anon should NOT be used.
  EXPECT_EQ(captured_lookup_response_.end(), captured_lookup_response_.find("x-geo-anon-old"));
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(GeoFieldKeysTakesPrecedenceOverGeoHeadersToAdd)) {
  // When both geo_field_keys and geo_headers_to_add are set, geo_field_keys should win.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_field_keys:
        country: "x-geo-country-new"
        city: "x-geo-city-new"
      geo_headers_to_add:
        country: "x-geo-country-old"
        city: "x-geo-city-old"
        region: "x-geo-region-old"
    city_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoLite2-City-Test.mmdb"
  )EOF";
  // geo_field_keys takes precedence, so no deprecation warning for geo_headers_to_add.
  initializeProvider(config_yaml, cb_added_nullopt);
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("89.160.20.112");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  // geo_field_keys values should be used.
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& country_it = captured_lookup_response_.find("x-geo-country-new");
  EXPECT_EQ("SE", country_it->second);
  const auto& city_it = captured_lookup_response_.find("x-geo-city-new");
  EXPECT_EQ("Linköping", city_it->second);
  // Old headers should NOT be present.
  EXPECT_EQ(captured_lookup_response_.end(), captured_lookup_response_.find("x-geo-country-old"));
  EXPECT_EQ(captured_lookup_response_.end(), captured_lookup_response_.find("x-geo-city-old"));
  // Region should NOT be present because geo_field_keys takes precedence and doesn't have region.
  EXPECT_EQ(captured_lookup_response_.end(), captured_lookup_response_.find("x-geo-region-old"));
  expectStats("city_db");
}

TEST_F(GeoipProviderTest, DEPRECATED_FEATURE_TEST(DeprecatedGeoHeadersWithAllAnonFields)) {
  // Test all anonymous IP fields with deprecated geo_headers_to_add.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        anon: "x-geo-anon"
        anon_vpn: "x-geo-anon-vpn"
        anon_hosting: "x-geo-anon-hosting"
        anon_tor: "x-geo-anon-tor"
        anon_proxy: "x-geo-anon-proxy"
    anon_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-Anonymous-IP-Test.mmdb"
  )EOF";
  EXPECT_LOG_CONTAINS("warning", "Using deprecated option",
                      initializeProvider(config_yaml, cb_added_nullopt););
  // IP that is an anonymous VPN.
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("1.2.0.0");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(2, captured_lookup_response_.size());
  const auto& anon_it = captured_lookup_response_.find("x-geo-anon");
  EXPECT_EQ("true", anon_it->second);
  const auto& anon_vpn_it = captured_lookup_response_.find("x-geo-anon-vpn");
  EXPECT_EQ("true", anon_vpn_it->second);
  expectStats("anon_db");
}

TEST_F(GeoipProviderTest,
       DEPRECATED_FEATURE_TEST(DeprecatedGeoHeadersWithIspAndApplePrivateRelay)) {
  // Test ISP and Apple Private Relay fields with deprecated geo_headers_to_add.
  const std::string config_yaml = R"EOF(
    common_provider_config:
      geo_headers_to_add:
        isp: "x-geo-isp"
        asn: "x-geo-asn"
        apple_private_relay: "x-geo-apple-private-relay"
    isp_db_path: "{{ test_rundir }}/test/extensions/geoip_providers/maxmind/test_data/GeoIP2-ISP-Test.mmdb"
  )EOF";
  EXPECT_LOG_CONTAINS("warning", "Using deprecated option",
                      initializeProvider(config_yaml, cb_added_nullopt););
  Network::Address::InstanceConstSharedPtr remote_address =
      Network::Utility::parseInternetAddressNoThrow("::12.96.16.1");
  Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
  testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
  auto lookup_cb_std = lookup_cb.AsStdFunction();
  EXPECT_CALL(lookup_cb, Call(_)).WillRepeatedly(SaveArg<0>(&captured_lookup_response_));
  provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std));
  EXPECT_EQ(3, captured_lookup_response_.size());
  const auto& isp_it = captured_lookup_response_.find("x-geo-isp");
  EXPECT_EQ("AT&T Services", isp_it->second);
  const auto& asn_it = captured_lookup_response_.find("x-geo-asn");
  EXPECT_EQ("7018", asn_it->second);
  const auto& apple_it = captured_lookup_response_.find("x-geo-apple-private-relay");
  EXPECT_EQ("false", apple_it->second);
  expectStats("isp_db");
}

#if !defined(NDEBUG)
class GeoipProviderNonIpAddressDeathTest : public testing::Test, public GeoipProviderTestBase {
protected:
  void expectLookupAsserts(Network::Address::InstanceConstSharedPtr remote_address) {
    initializeProvider(default_city_config_yaml, cb_added_nullopt);
    Geolocation::LookupRequest lookup_rq{std::move(remote_address)};
    testing::MockFunction<void(Geolocation::LookupResult&&)> lookup_cb;
    auto lookup_cb_std = lookup_cb.AsStdFunction();
    EXPECT_CALL(lookup_cb, Call(_)).Times(0);
    EXPECT_DEBUG_DEATH(provider_->lookup(std::move(lookup_rq), std::move(lookup_cb_std)),
                       "geolocation lookup requires an IP address");
  }
};

TEST_F(GeoipProviderNonIpAddressDeathTest, PipeAddress) {
  auto pipe_or_error = Network::Address::PipeInstance::create("/tmp/envoy_geoip_test.sock");
  ASSERT_TRUE(pipe_or_error.ok());
  expectLookupAsserts(std::move(*pipe_or_error));
}

TEST_F(GeoipProviderNonIpAddressDeathTest, EnvoyInternalAddress) {
  expectLookupAsserts(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_address_for_test"));
}

TEST_F(GeoipProviderNonIpAddressDeathTest, NullAddress) { expectLookupAsserts(nullptr); }
#endif

TEST_F(GeoipProviderTest, DbFileStatsLiveInTheProviderScopeAndNameTheFile) {
  initializeProvider(default_city_config_yaml, cb_added_nullopt);

  // A database file is shared between listeners, so the stats describing it are rooted at the
  // provider singleton's "maxmind." scope rather than at this provider's "prefix.maxmind."
  // namespace, and the file's path is part of the stat name so that two files of the same type
  // stay distinguishable. The path is supplied as a db_name tag too, which this store honors;
  // a store running in legacy (non explicit-tags) mode keeps the name but drops the tag.
  const std::string db_name =
      Stats::Utility::sanitizeStatsName(TestEnvironment::substitute(default_city_db_path));
  const Stats::GaugeSharedPtr build_epoch = TestUtility::findGauge(
      stats_store_, absl::StrCat("maxmind.city_db.", db_name, ".db_build_epoch"));
  ASSERT_NE(build_epoch, nullptr);
  EXPECT_EQ(build_epoch->value(), 1671567063);
  EXPECT_EQ(build_epoch->tagExtractedName(), "maxmind.city_db.db_build_epoch");
  const Stats::TagVector tags = build_epoch->tags();
  ASSERT_EQ(tags.size(), 1);
  EXPECT_EQ(tags[0].name_, "db_name");
  EXPECT_EQ(tags[0].value_, db_name);

  // The provider's own namespace carries the lookup stats only.
  EXPECT_EQ(TestUtility::findGauge(stats_store_, "prefix.maxmind.city_db.db_build_epoch"), nullptr);
}

} // namespace Maxmind
} // namespace GeoipProviders
} // namespace Extensions
} // namespace Envoy
