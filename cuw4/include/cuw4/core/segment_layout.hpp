#pragma once

// How a chunk of the rca is divided into segments and a segment into chunks of one size. Pure math.
//
//     | handles of all segments | reserved |  chunks of segment k  | segment k + 1 | ... |
//     0                                    taken_size()                                  chunk_size
//
// * All segments have equal size, the number of a segment is its offset divided by the size. Its handle has the same number.
// * The place behind the handles is reserved for whoever manages the segments, it may be empty.
// * Chunks are numbered from the beginning of the segment: offset = number * size. This is true also for the segment that is partly taken,
//   just its first numbers are not used. So every chunk has the natural alignment of its size.
// * The first segments may be taken completely. At most one is taken partly, so it is the only one that may have no place for a size
//   that others have place for.

#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/core/pool_size.hpp"

namespace cuw4 {
    struct SegmentLayout {
        // At least one byte is not taken. Everything below requires it.
        constexpr bool valid() const {
            return segment_size_log2 >= PoolSize::min_shift && segment_size_log2 <= conf_max_chunk_size_log2
                && chunk_size && chunk_size <= intpow2<uint64>(conf_max_chunk_size_log2)
                && modpow2((uint64)chunk_size, segment_size_log2) == 0
                && num_segments() <= intpow2(PoolGroup::max_segments_log2)
                && taken_size() < chunk_size;
        }

        constexpr uint32 num_segments() const {
            return divpow2(chunk_size, segment_size_log2);
        }

        constexpr uint64 segment_size() const {
            return intpow2<uint64>(segment_size_log2);
        }

        constexpr uint64 handles_size() const {
            return num_segments() * conf_segment_handle_size;
        }

        constexpr uint64 taken_size() const {
            return handles_size() + reserved_size;
        }

        // the first segment that is not taken completely
        constexpr uint32 first_segment() const {
            return (uint32)divpow2(taken_size(), segment_size_log2);
        }

        // number of the first chunk of the segment that is not taken
        constexpr uint32 first_chunk(uint32 segment, PoolSize size) const {
            const uint64 offset = mulpow2((uint64)segment, segment_size_log2);
            return taken_size() > offset ? (uint32)((taken_size() - offset + size.size() - 1) / size.size()) : 0;
        }

        // number after the last chunk of any segment
        constexpr uint32 end_chunk(PoolSize size) const {
            return (uint32)(segment_size() / size.size());
        }

        // is there at least one chunk
        constexpr bool fits(uint32 segment, PoolSize size) const {
            return first_chunk(segment, size) < end_chunk(size);
        }

        // Is there a segment for every size of the group. If it is true for a chunk of the rca it is true for all bigger ones: their last
        // segment is taken less or not at all.
        constexpr bool fits_all(const PoolConfig& config, uint32 group) const {
            for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
                const PoolSize size{i};
                if (config.has(size) && PoolGroup::of(size) == group && !fits(num_segments() - 1, size)) {
                    return false;
                }
            }
            return true;
        }

        uint32 chunk_size{};        // multiple of the size of a segment, not greater than the maximum chunk size
        uint32 segment_size_log2{};
        uint32 reserved_size{};
    };
}
