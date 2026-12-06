/*********************************************************************************
 * Modifications Copyright 2017-2019 eBay Inc.
 *
 * Author/Developer(s): Harihara Kadayam
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *    https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed
 * under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
 * CONDITIONS OF ANY KIND, either express or implied. See the License for the
 * specific language governing permissions and limitations under the License.
 *
 *********************************************************************************/
#include <cstdint>
#include <random>
#include <thread>

#include <nlohmann/json.hpp>
#include <gtest/gtest.h>

#include "sisl/fds/thread_vector.hpp"
#include "sisl/fds/stream_tracker.hpp"

using namespace sisl;

SISL_OPTIONS_ENABLE(logging)
SISL_LOGGING_INIT(test_stream_tracker)

namespace {
struct TestData {
    TestData(int val) : m_value(val) {}
    int m_value = 0;

    bool operator==(const TestData& other) const { return (m_value == other.m_value); }
};

struct StreamTrackerTest : public testing::Test {
public:
    StreamTrackerTest(const StreamTrackerTest&) = delete;
    StreamTrackerTest(StreamTrackerTest&&) noexcept = delete;
    StreamTrackerTest& operator=(const StreamTrackerTest&) = delete;
    StreamTrackerTest& operator=(StreamTrackerTest&&) noexcept = delete;
    virtual ~StreamTrackerTest() override = default;

protected:
    StreamTracker< TestData > m_tracker;

    void SetUp() override {}
    void TearDown() override {}

public:
    StreamTrackerTest() {}
    size_t get_mem_size() {
        auto json = MetricsFarm::getInstance().get_result_in_json();
        return (size_t)json["StreamTracker"]["StreamTracker_2"]["Gauges"]["Total Memsize for stream tracker"];
    }
};
} // namespace

TEST_F(StreamTrackerTest, SimpleCompletions) {
    static std::random_device s_rd{};
    static std::default_random_engine s_engine{s_rd()};
    std::uniform_int_distribution< int > gen{0, 999};

    for (auto i = 0; i < 100; ++i) {
        m_tracker.create_and_complete(i, gen(s_engine));
    }
    EXPECT_EQ(m_tracker.completed_upto(), 99);
    m_tracker.truncate();
    EXPECT_EQ(m_tracker.completed_upto(), 99);

    // Do it in reverse
    for (auto i = 150; i >= 100; --i) {
        EXPECT_EQ(m_tracker.completed_upto(), 99);
        m_tracker.create_and_complete(i, gen(s_engine));
    }
    EXPECT_EQ(m_tracker.completed_upto(), 150);

    // Do it in alternate fashion
    auto start_idx = 151;
    auto end_idx = 200;
    bool front = true;
    while (start_idx < end_idx) {
        if (front) {
            m_tracker.create_and_complete(start_idx++, gen(s_engine));
        } else {
            m_tracker.create_and_complete(end_idx--, gen(s_engine));
        }
        EXPECT_EQ(m_tracker.completed_upto(), start_idx - 1);
        front = !front;
    }
    m_tracker.create_and_complete(start_idx, gen(s_engine));
    EXPECT_EQ(m_tracker.completed_upto(), 200);
}

TEST_F(StreamTrackerTest, ForceRealloc) {
    static std::random_device s_rd{};
    static std::default_random_engine s_engine{s_rd()};
    std::uniform_int_distribution< int > gen{0, 999};

    auto prev_size = get_mem_size();
    auto far_idx = (int64_t)StreamTracker< TestData >::alloc_blk_size + 1;
    m_tracker.create_and_complete(far_idx, gen(s_engine));
    // EXPECT_EQ(m_tracker.completed_upto(), -1);
    EXPECT_EQ(get_mem_size(), (prev_size * 2));

    for (int64_t i = 0; i < far_idx; ++i) {
        m_tracker.create_and_complete(i, gen(s_engine));
    }
    EXPECT_EQ(m_tracker.completed_upto(), far_idx);
    EXPECT_EQ(get_mem_size(), prev_size * 2);
}

TEST_F(StreamTrackerTest, Rollback) {
    static std::random_device s_rd{};
    static std::default_random_engine s_engine{s_rd()};
    std::uniform_int_distribution< int > gen{0, 999};

    for (auto i = 0; i < 200; ++i) {
        m_tracker.create(i, gen(s_engine));
    }
    EXPECT_EQ(m_tracker.active_upto(), 199);
    EXPECT_EQ(m_tracker.completed_upto(), -1);
    m_tracker.complete(0, 99);
    EXPECT_EQ(m_tracker.active_upto(), 199);
    EXPECT_EQ(m_tracker.completed_upto(), 99);

    m_tracker.rollback(169);
    EXPECT_EQ(m_tracker.active_upto(), 169);
    EXPECT_EQ(m_tracker.completed_upto(), 99);

    m_tracker.complete(100, 169);
    EXPECT_EQ(m_tracker.active_upto(), 169);
    EXPECT_EQ(m_tracker.completed_upto(), 169);

    auto new_val1 = gen(s_engine);
    auto new_val2 = gen(s_engine);
    m_tracker.create(170, new_val1);
    m_tracker.create(172, new_val2);
    EXPECT_EQ(m_tracker.active_upto(), 170);
    EXPECT_EQ(m_tracker.completed_upto(), 169);
    m_tracker.complete(170, 170);
    EXPECT_EQ(m_tracker.completed_upto(), 170);
    m_tracker.create_and_complete(171, new_val2);
    m_tracker.complete(172, 172);

    EXPECT_EQ(m_tracker.completed_upto(), 172);
    EXPECT_EQ(m_tracker.at(170), TestData{new_val1});
    EXPECT_EQ(m_tracker.at(171), TestData{new_val2});
    EXPECT_EQ(m_tracker.at(172), TestData{new_val2});

    bool exception_hit{false};
    m_tracker.truncate(80);
    try {
        m_tracker.rollback(1);
    } catch (const std::out_of_range& e) { exception_hit = true; }
    EXPECT_EQ(exception_hit, true);

    exception_hit = false;
    m_tracker.truncate(173);
    try {
        m_tracker.rollback(1);
    } catch (const std::out_of_range& e) { exception_hit = true; }
    EXPECT_EQ(exception_hit, true);
}

TEST_F(StreamTrackerTest, SteadyTruncateKeepsCapacity) {
    using tracker_t = StreamTracker< TestData >;
    auto const window = [this]() { return m_tracker.get_status(2)["alloced_count"].get< size_t >(); };

    // Sliding window: create one, truncate one, keep a few in flight, across several compactions.
    constexpr int64_t inflight = 8;
    int64_t const total = 3 * tracker_t::alloc_blk_size;
    for (int64_t i = 0; i < total; ++i) {
        m_tracker.create(i, static_cast< int >(i));
        if (i < inflight) { continue; }
        auto const upto = i - inflight;
        m_tracker.complete(upto, upto);
        ASSERT_EQ(m_tracker.truncate(upto), static_cast< size_t >(upto));
        ASSERT_GE(window(), tracker_t::alloc_blk_size / 2) << "window shrank after truncating upto " << upto;
        for (auto j = upto + 1; j <= i; ++j) {
            ASSERT_EQ(m_tracker.at(j), TestData{static_cast< int >(j)}) << "in-flight idx " << j << " lost";
        }
    }

    for (int64_t i = total - inflight; i < total; ++i) {
        EXPECT_EQ(m_tracker.at(i), TestData{static_cast< int >(i)});
    }

    m_tracker.rollback(total - 3);
    EXPECT_EQ(m_tracker.active_upto(), total - 3);
    EXPECT_THROW(m_tracker.at(total - 1), std::out_of_range);
    m_tracker.complete(total - inflight, total - 3);
    EXPECT_EQ(m_tracker.completed_upto(), total - 3);
    EXPECT_EQ(m_tracker.at(total - 3), TestData{static_cast< int >(total - 3)});
}

TEST_F(StreamTrackerTest, FullWindowTruncate) {
    using tracker_t = StreamTracker< TestData >;
    int64_t next = 0;
    for (int round = 0; round < 3; ++round) {
        auto const window = m_tracker.get_status(2)["alloced_count"].get< size_t >();
        ASSERT_EQ(window, tracker_t::alloc_blk_size) << "round " << round;

        auto const start = next;
        for (size_t k = 0; k < window; ++k, ++next) {
            m_tracker.create(next, static_cast< int >(next));
        }
        m_tracker.complete(start, next - 1);
        EXPECT_EQ(m_tracker.truncate(), static_cast< size_t >(next - 1));
    }

    m_tracker.create(next, static_cast< int >(next));
    EXPECT_EQ(m_tracker.at(next), TestData{static_cast< int >(next)});
}

int main(int argc, char* argv[]) {
    ::testing::InitGoogleTest(&argc, argv);
    auto ret = RUN_ALL_TESTS();
    return ret;
}
