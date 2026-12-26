#include "cuw4/core/segment_layout.hpp"

#include <algorithm>

#include <gtest/gtest.h>

using namespace cuw4;

namespace {
    constexpr uint64 min_segment_log2 = PoolSize::min_shift;
    constexpr uint64 max_log2 = conf_max_chunk_size_log2;
    // 512 is what the ranges of all sizes take: 2 pointers for each of 32 sizes
    constexpr uint32 reserved_sizes[] = {0, 8, 512, 5000};

    // all sizes of chunks and segments, everything that is reserved
    template<class Function>
    void for_all_layouts(Function&& function) {
        for (uint64 segment_log2 = min_segment_log2; segment_log2 <= max_log2; segment_log2++) {
            for (uint64 chunk_log2 = segment_log2; chunk_log2 <= max_log2; chunk_log2++) {
                for (uint32 reserved : reserved_sizes) {
                    function(SegmentLayout{(uint32)1 << chunk_log2, (uint32)segment_log2, reserved});
                }
            }
        }
    }
}

TEST(SegmentLayout, Valid) {
    uint64 num_valid = 0;
    for_all_layouts([&](const SegmentLayout& layout) {
        const uint64 taken = (uint64)layout.chunk_size / layout.segment_size() * conf_segment_handle_size + layout.reserved_size;
        ASSERT_EQ(layout.taken_size(), taken);
        ASSERT_EQ(layout.valid(), taken < layout.chunk_size) << layout.chunk_size << " " << layout.segment_size_log2;
        num_valid += layout.valid();
    });
    EXPECT_GT(num_valid, 900u);

    EXPECT_TRUE((SegmentLayout{3 << 18, 18, 0}.valid())); // any number of segments
    EXPECT_FALSE((SegmentLayout{0, 18, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{1 << 17, 18, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{(1 << 18) + 32, 18, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{1 << 18, 4, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{1u << 31, 18, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{1u << 31, 31, 0}.valid()));
    EXPECT_FALSE((SegmentLayout{1 << 18, 18, (1 << 18) - conf_segment_handle_size}.valid()));
    EXPECT_TRUE((SegmentLayout{1 << 18, 18, (1 << 18) - conf_segment_handle_size - 1}.valid()));
}

// Chunks of every size: they do not overlap what is taken, stay inside of the segment, are aligned, and none is forgotten.
TEST(SegmentLayout, Chunks) {
    for_all_layouts([](const SegmentLayout& layout) {
        if (!layout.valid()) {
            return;
        }
        const uint32 first = layout.first_segment();
        ASSERT_LT(first, layout.num_segments());
        ASSERT_LE(first * layout.segment_size(), layout.taken_size());
        ASSERT_GT((first + 1) * layout.segment_size(), layout.taken_size());

        for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
            const PoolSize size{i};
            const uint32 end = layout.end_chunk(size);
            ASSERT_LE(end * size.size(), layout.segment_size());
            ASSERT_GT((end + uint64{1}) * size.size(), layout.segment_size());
            if (layout.segment_size() >= size.alignment()) {
                ASSERT_EQ(layout.segment_size() % size.alignment(), 0u);
            }
            // completely taken ones, the one that is taken partly, usual ones
            for (uint32 segment : {0u, first / 2, first ? first - 1 : 0, first, first + 1, layout.num_segments() - 1}) {
                if (segment >= layout.num_segments()) {
                    continue;
                }
                const uint64 begin = segment * layout.segment_size();
                const uint32 first_chunk = layout.first_chunk(segment, size);
                ASSERT_GE(begin + first_chunk * size.size(), layout.taken_size() > begin ? layout.taken_size() : begin);
                if (first_chunk) {
                    ASSERT_LT(begin + (first_chunk - 1) * size.size(), layout.taken_size());
                }
                ASSERT_EQ(layout.fits(segment, size), first_chunk < end);
                if (segment < first) {
                    ASSERT_FALSE(layout.fits(segment, size));
                } else if (segment > first) {
                    ASSERT_EQ(layout.fits(segment, size), size.size() <= layout.segment_size());
                }
            }
        }
    });
}

// If all sizes fit into a chunk then they fit into any bigger one.
TEST(SegmentLayout, FitsAll) {
    for (uint64 limit = 0; limit <= PoolSize::max_shift; limit = limit ? limit + 1 : PoolSize::min_shift) {
        for (uint64 half_limit = 0; half_limit <= PoolSize::max_shift + 2; half_limit = half_limit ? half_limit + 1 : 7) {
            for (uint64 segment_log2 = std::max({limit, half_limit, min_segment_log2}); segment_log2 <= max_log2; segment_log2++) {
                const PoolConfig config{limit, half_limit, segment_log2};
                ASSERT_EQ(pool_config_error(config), nullptr);
                for (uint32 reserved : reserved_sizes) {
                    bool fitted = false;
                    for (uint64 chunk_log2 = segment_log2; chunk_log2 <= max_log2; chunk_log2++) {
                        const SegmentLayout layout{(uint32)1 << chunk_log2, (uint32)segment_log2, reserved};
                        const bool fits = layout.valid() && layout.fits_all(config);
                        ASSERT_TRUE(fits || !fitted) << segment_log2 << " " << chunk_log2 << " " << reserved;
                        fitted = fits;
                    }
                }
            }
        }
    }
    // chunk of one segment: only a half of it is certainly free
    EXPECT_TRUE((SegmentLayout{1 << 18, 18, 0}.fits_all({17, 17, 18})));
    EXPECT_FALSE((SegmentLayout{1 << 18, 18, 0}.fits_all({18, 0, 18})));
    EXPECT_FALSE((SegmentLayout{1 << 18, 18, 0}.fits_all({0, 18, 18})));
    EXPECT_TRUE((SegmentLayout{1 << 19, 18, 0}.fits_all({18, 18, 18})));
}
