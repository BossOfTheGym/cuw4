#include "cuw4/core/region_pools.hpp"

#include <algorithm>
#include <atomic>
#include <numeric>
#include <random>
#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    constexpr uint32 null_handle = RegionPoolsView::null_handle;

    // regions of 32, 16 and 8 chunks, their handles are [32, 64), [16, 32) and [8, 16)
    struct RegionPoolsTest : testing::Test {
        RegionPoolsTest() {
            RegionPoolsView::create(&pools, specs);
        }

        // by the number of the chunk in the region
        ChunkLocation locate(uint32 region, uint32 chunk) const {
            return specs.locate_handle(specs.first_handle(region) + chunk);
        }

        // takes everything that is not committed
        std::vector<uint32> drain(uint32 region) {
            std::vector<uint32> handles;
            for (uint32 handle = view.take_not_committed(region); handle != null_handle;
                 handle = view.take_not_committed(region)) {
                handles.push_back(handle);
            }
            return handles;
        }

        static std::vector<uint32> range(uint32 first, uint32 last) {
            std::vector<uint32> handles(last - first);
            std::iota(handles.begin(), handles.end(), first);
            return handles;
        }

        RegionSpecs specs = RegionSpecs::create(
            {.region_size_log2 = 17, .min_chunk_size_log2 = 12, .max_chunk_size_log2 = 14, .page_size_log2 = 12},
            {}
        );
        // zero would be a valid link
        std::vector<uint32> links = std::vector<uint32>(specs.num_handles(), 0xABABABAB);
        RegionPools pools;
        RegionPoolsView view{&pools, &specs, links.data()};
    };

    using RegionPoolsDeathTest = RegionPoolsTest;
}

TEST_F(RegionPoolsTest, FreshChunksAreGivenOutInOrder) {
    EXPECT_EQ(drain(0), range(32, 64));
    EXPECT_EQ(drain(1), range(16, 32));
    EXPECT_EQ(drain(2), range(8, 16));
    for (uint32 region = 0; region < 3; region++) {
        EXPECT_EQ(view.take_not_committed(region), null_handle);
        EXPECT_EQ(view.take_committed(region), null_handle);
    }
}

TEST_F(RegionPoolsTest, CommittedAndDecommittedChunksAreNotMixed) {
    drain(0);
    view.put_committed(locate(0, 3));
    view.put_decommitted(locate(0, 4));
    EXPECT_EQ(view.take_committed(1), null_handle);
    EXPECT_EQ(view.take_committed(0), 35u);
    EXPECT_EQ(view.take_committed(0), null_handle);
    EXPECT_EQ(view.take_not_committed(0), 36u);
    EXPECT_EQ(view.take_not_committed(0), null_handle);
}

TEST_F(RegionPoolsTest, ReleasedChunksAreUsedBeforeFreshOnes) {
    EXPECT_EQ(view.take_not_committed(0), 32u);
    EXPECT_EQ(view.take_not_committed(0), 33u);
    view.put_decommitted(locate(0, 0));
    EXPECT_EQ(view.take_not_committed(0), 32u);
    EXPECT_EQ(view.take_not_committed(0), 34u);
}

TEST_F(RegionPoolsTest, LastReleasedIsFirst) {
    drain(0);
    view.put_decommitted(locate(0, 31));
    view.put_decommitted(locate(0, 0));
    view.put_decommitted(locate(0, 8));
    // another region
    drain(2);
    view.put_decommitted(locate(2, 7));
    EXPECT_EQ(view.take_not_committed(0), 40u);
    EXPECT_EQ(view.take_not_committed(0), 32u);
    EXPECT_EQ(view.take_not_committed(0), 63u);
    EXPECT_EQ(view.take_not_committed(0), null_handle);
    EXPECT_EQ(view.take_not_committed(2), 15u);
    EXPECT_EQ(view.take_not_committed(2), null_handle);
}

TEST_F(RegionPoolsDeathTest, InvalidRegion) {
    EXPECT_ASSERT((void)view.take_committed(3), "invalid region");
    EXPECT_ASSERT((void)view.take_not_committed(3), "invalid region");
}

// Threads take, hold and put chunks of a region that is always close to exhaustion.
TEST_F(RegionPoolsTest, ChunkHasOneHolder) {
    constexpr uint num_threads = 8;
    constexpr uint num_operations = 50000;
    constexpr uint64 max_held = 6;

    std::vector<uint32> holders(specs.num_handles()); // not atomic: ownership of a chunk must be enough
    std::atomic<uint64> num_errors{};
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        std::vector<uint32> held;
        auto put = [&] {
            uint64 i = random() % held.size();
            uint32 handle = held[i];
            held[i] = held.back();
            held.pop_back();
            num_errors += holders[handle] != thread + 1;
            holders[handle] = 0;
            if (random() % 2) {
                view.put_committed(specs.locate_handle(handle));
            } else {
                view.put_decommitted(specs.locate_handle(handle));
            }
        };
        for (uint i = 0; i < num_operations; i++) {
            if (held.size() < max_held && random() % 3) {
                uint32 handle = random() % 2 ? view.take_committed(0) : view.take_not_committed(0);
                if (handle != null_handle) {
                    num_errors += holders[handle] != 0;
                    holders[handle] = thread + 1;
                    held.push_back(handle);
                }
            } else if (!held.empty()) {
                put();
            }
        }
        while (!held.empty()) {
            put();
        }
    });
    EXPECT_EQ(num_errors, 0u);

    std::vector<uint32> handles = drain(0);
    for (uint32 handle = view.take_committed(0); handle != null_handle; handle = view.take_committed(0)) {
        handles.push_back(handle);
    }
    std::sort(handles.begin(), handles.end());
    EXPECT_EQ(handles, range(32, 64));
}
