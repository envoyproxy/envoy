#include <chrono>
#include <memory>
#include <string>

#include "source/common/network/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/stat_sinks/common/statsd/statsd.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/host.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace StatSinks {
namespace Common {
namespace Statsd {
namespace {

class TcpStatsdSinkTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  TcpStatsdSinkTest() {
    cluster_manager_.initializeClusters({"fake_cluster"}, {});
    cluster_manager_.initializeThreadLocalClusters({"fake_cluster"});
    createSink(/*scale_histogram_units=*/false);
  }

  void createSink(bool scale_histogram_units) {
    sink_ =
        TcpStatsdSink::create(
            local_info_, "fake_cluster", tls_, cluster_manager_,
            *(cluster_manager_.active_clusters_["fake_cluster"]->info_->stats_store_.rootScope()),
            getDefaultPrefix(), scale_histogram_units)
            .value();
  }

  void expectCreateConnection() {
    connection_ = new NiceMock<Network::MockClientConnection>();
    Upstream::MockHost::MockCreateConnectionData conn_info;
    conn_info.connection_ = connection_;
    conn_info.host_description_ = Upstream::makeTestHost(
        std::make_unique<NiceMock<Upstream::MockClusterInfo>>(), "tcp://127.0.0.1:80");

    EXPECT_CALL(cluster_manager_.thread_local_cluster_, tcpConn_(_)).WillOnce(Return(conn_info));
    EXPECT_CALL(*connection_, setConnectionStats(_));
    EXPECT_CALL(*connection_, connect());
  }

  NiceMock<ThreadLocal::MockInstance> tls_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  std::unique_ptr<TcpStatsdSink> sink_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  Network::MockClientConnection* connection_{};
  NiceMock<Stats::MockMetricSnapshot> snapshot_;
};

TEST_F(TcpStatsdSinkTest, EmptyFlush) {
  InSequence s;
  expectCreateConnection();
  EXPECT_CALL(*connection_, write(BufferString(""), _));
  sink_->flush(snapshot_, {});
}

TEST_F(TcpStatsdSinkTest, BasicFlow) {
  InSequence s;
  NiceMock<Stats::MockCounter> counter;
  counter.name_ = "test_counter";
  counter.latch_ = 1;
  counter.used_ = true;
  snapshot_.counters_.push_back({1, counter});

  NiceMock<Stats::MockGauge> gauge;
  gauge.name_ = "test_gauge";
  gauge.value_ = 2;
  gauge.used_ = true;
  snapshot_.gauges_.push_back(gauge);

  Stats::PrimitiveCounter host_counter;
  host_counter.add(3);
  Stats::PrimitiveCounterSnapshot host_counter_snap(host_counter);
  host_counter_snap.setName("test_host_counter");
  snapshot_.host_counters_.push_back(host_counter_snap);

  Stats::PrimitiveGauge host_gauge;
  host_gauge.add(4);
  Stats::PrimitiveGaugeSnapshot host_gauge_snap(host_gauge);
  host_gauge_snap.setName("test_host_gauge");
  snapshot_.host_gauges_.push_back(host_gauge_snap);

  expectCreateConnection();
  EXPECT_CALL(*connection_, write(BufferString("envoy.test_counter:1|c\n"
                                               "envoy.test_host_counter:3|c\n"
                                               "envoy.test_gauge:2|g\n"
                                               "envoy.test_host_gauge:4|g\n"),
                                  _));
  sink_->flush(snapshot_, {});

  connection_->runHighWatermarkCallbacks();
  connection_->runLowWatermarkCallbacks();

  // Test a disconnect. We should connect again.
  connection_->raiseEvent(Network::ConnectionEvent::RemoteClose);

  expectCreateConnection();

  NiceMock<Stats::MockHistogram> timer;
  timer.name_ = "test_timer";
  EXPECT_CALL(*connection_, write(BufferString("envoy.test_timer:5|ms\n"), _));
  sink_->onHistogramComplete(timer, 5, {});

  EXPECT_CALL(*connection_, close(Network::ConnectionCloseType::NoFlush));
  tls_.shutdownThread();
}

TEST_F(TcpStatsdSinkTest, SiSuffix) {
  createSink(/*scale_histogram_units=*/true);
  InSequence s;
  expectCreateConnection();

  NiceMock<Stats::MockHistogram> items;
  items.name_ = "items";
  items.unit_ = Stats::Histogram::Unit::Unspecified;

  EXPECT_CALL(*connection_, write(BufferString("envoy.items:1|ms\n"), _));
  sink_->onHistogramComplete(items, 1, {});
  // Unscaled samples keep their integer representation however large they are.
  EXPECT_CALL(*connection_, write(BufferString("envoy.items:1234567|ms\n"), _));
  sink_->onHistogramComplete(items, 1234567, {});

  NiceMock<Stats::MockHistogram> information;
  information.name_ = "information";
  information.unit_ = Stats::Histogram::Unit::Bytes;

  EXPECT_CALL(*connection_, write(BufferString("envoy.information:2|ms\n"), _));
  sink_->onHistogramComplete(information, 2, {});
  EXPECT_CALL(*connection_, write(BufferString("envoy.information:2097152|ms\n"), _));
  sink_->onHistogramComplete(information, 2097152, {});

  NiceMock<Stats::MockHistogram> duration_micro;
  duration_micro.name_ = "duration";
  duration_micro.unit_ = Stats::Histogram::Unit::Microseconds;

  // Microseconds are scaled to milliseconds.
  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:0.003|ms\n"), _));
  sink_->onHistogramComplete(duration_micro, 3, {});
  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:1.5|ms\n"), _));
  sink_->onHistogramComplete(duration_micro, 1500, {});
  // Large scaled samples keep full precision and never use scientific notation.
  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:1234567.891|ms\n"), _));
  sink_->onHistogramComplete(duration_micro, 1234567891, {});

  NiceMock<Stats::MockHistogram> duration_nano;
  duration_nano.name_ = "duration";
  duration_nano.unit_ = Stats::Histogram::Unit::Nanoseconds;

  // Nanoseconds are scaled to milliseconds without losing the sub-microsecond part.
  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:0.0407|ms\n"), _));
  sink_->onHistogramComplete(duration_nano, 40700, {});
  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:3.943277|ms\n"), _));
  sink_->onHistogramComplete(duration_nano, 3943277, {});

  NiceMock<Stats::MockHistogram> duration_milli;
  duration_milli.name_ = "duration";
  duration_milli.unit_ = Stats::Histogram::Unit::Milliseconds;

  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:4|ms\n"), _));
  sink_->onHistogramComplete(duration_milli, 4, {});

  EXPECT_CALL(*connection_, close(Network::ConnectionCloseType::NoFlush));
  tls_.shutdownThread();
}

// Unit scaling is off by default: every sample is reported unscaled with an ms suffix.
TEST_F(TcpStatsdSinkTest, HistogramUnitScalingOffByDefault) {
  InSequence s;
  expectCreateConnection();

  NiceMock<Stats::MockHistogram> duration_micro;
  duration_micro.name_ = "duration";
  duration_micro.unit_ = Stats::Histogram::Unit::Microseconds;

  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:1500|ms\n"), _));
  sink_->onHistogramComplete(duration_micro, 1500, {});

  NiceMock<Stats::MockHistogram> duration_nano;
  duration_nano.name_ = "duration";
  duration_nano.unit_ = Stats::Histogram::Unit::Nanoseconds;

  EXPECT_CALL(*connection_, write(BufferString("envoy.duration:40700|ms\n"), _));
  sink_->onHistogramComplete(duration_nano, 40700, {});

  EXPECT_CALL(*connection_, close(Network::ConnectionCloseType::NoFlush));
  tls_.shutdownThread();
}

TEST_F(TcpStatsdSinkTest, ScaledPercent) {
  expectCreateConnection();

  NiceMock<Stats::MockHistogram> items;
  items.name_ = "items";
  items.unit_ = Stats::Histogram::Unit::Percent;

  EXPECT_CALL(*connection_, write(BufferString("envoy.items:0.5|h\n"), _));
  sink_->onHistogramComplete(items, Stats::Histogram::PercentScale / 2, {});

  EXPECT_CALL(*connection_, close(Network::ConnectionCloseType::NoFlush));
  tls_.shutdownThread();
}

// Verify that when there is no statsd host we correctly empty all output buffers so we don't
// infinitely buffer.
TEST_F(TcpStatsdSinkTest, NoHost) {
  InSequence s;
  NiceMock<Stats::MockCounter> counter;
  counter.name_ = "test_counter";
  counter.latch_ = 1;
  counter.used_ = true;
  snapshot_.counters_.push_back({1, counter});

  Upstream::MockHost::MockCreateConnectionData conn_info;
  EXPECT_CALL(cluster_manager_.thread_local_cluster_, tcpConn_(_))
      .WillOnce(Return(conn_info))
      .WillOnce(Return(conn_info));
  sink_->flush(snapshot_, {});

  // Flush again to make sure we correctly drain the buffer and the output buffer is empty.
  sink_->flush(snapshot_, {});
}

TEST_F(TcpStatsdSinkTest, WithCustomPrefix) {
  sink_ = *TcpStatsdSink::create(
      local_info_, "fake_cluster", tls_, cluster_manager_,
      *(cluster_manager_.active_clusters_["fake_cluster"]->info_->stats_store_.rootScope()),
      "test_prefix");

  NiceMock<Stats::MockCounter> counter;
  counter.name_ = "test_counter";
  counter.latch_ = 1;
  counter.used_ = true;
  snapshot_.counters_.push_back({1, counter});

  expectCreateConnection();
  EXPECT_CALL(*connection_, write(BufferString("test_prefix.test_counter:1|c\n"), _));
  sink_->flush(snapshot_, {});
}

TEST_F(TcpStatsdSinkTest, BufferReallocate) {
  InSequence s;

  NiceMock<Stats::MockCounter> counter;
  counter.name_ = "test_counter";
  counter.latch_ = 1;
  counter.used_ = true;

  snapshot_.counters_.resize(2000, {1, counter});

  expectCreateConnection();
  EXPECT_CALL(*connection_, write(_, _)).WillOnce([](Buffer::Instance& buffer, bool) -> void {
    std::string compare;
    for (int i = 0; i < 2000; i++) {
      compare += "envoy.test_counter:1|c\n";
    }
    EXPECT_EQ(compare, buffer.toString());
    buffer.drain(buffer.length());
  });
  sink_->flush(snapshot_, {});
}

TEST_F(TcpStatsdSinkTest, Overflow) {
  InSequence s;

  NiceMock<Stats::MockCounter> counter;
  counter.name_ = "test_counter";
  counter.latch_ = 1;
  counter.used_ = true;
  snapshot_.counters_.push_back({1, counter});

  // Synthetically set buffer above high watermark. Make sure we don't write anything.
  cluster_manager_.active_clusters_["fake_cluster"]
      ->info_->trafficStats()
      ->upstream_cx_tx_bytes_buffered_.set(1024 * 1024 * 17);
  sink_->flush(snapshot_, {});

  // Lower and make sure we write.
  cluster_manager_.active_clusters_["fake_cluster"]
      ->info_->trafficStats()
      ->upstream_cx_tx_bytes_buffered_.set(1024 * 1024 * 15);
  expectCreateConnection();
  EXPECT_CALL(*connection_, write(BufferString("envoy.test_counter:1|c\n"), _));
  sink_->flush(snapshot_, {});

  // Raise and make sure we don't write and kill connection.
  cluster_manager_.active_clusters_["fake_cluster"]
      ->info_->trafficStats()
      ->upstream_cx_tx_bytes_buffered_.set(1024 * 1024 * 17);
  EXPECT_CALL(*connection_, close(Network::ConnectionCloseType::NoFlush));
  sink_->flush(snapshot_, {});

  EXPECT_EQ(2UL, cluster_manager_.active_clusters_["fake_cluster"]
                     ->info_->stats_store_.counter("statsd.cx_overflow")
                     .value());
  tls_.shutdownThread();
}

TEST_F(TcpStatsdSinkTest, LargeStatNameNoOverflow) {
  InSequence s;

  NiceMock<Stats::MockCounter> counter;
  std::string large_name(20000, 'a');
  counter.name_ = large_name;
  counter.latch_ = 1;
  counter.used_ = true;
  snapshot_.counters_.push_back({1, counter});

  expectCreateConnection();
  EXPECT_CALL(*connection_, write(_, _))
      .WillOnce([&large_name](Buffer::Instance& buffer, bool) -> void {
        std::string compare = fmt::format("envoy.{}:1|c\n", large_name);
        EXPECT_EQ(compare, buffer.toString());
        buffer.drain(buffer.length());
      });
  sink_->flush(snapshot_, {});
}

} // namespace
} // namespace Statsd
} // namespace Common
} // namespace StatSinks
} // namespace Extensions
} // namespace Envoy
