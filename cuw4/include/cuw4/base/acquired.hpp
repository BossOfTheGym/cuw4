#pragma once

#include <type_traits>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Result of an attempt to get a resource: a value or the reason why there is none.
    template<class T>
    struct Acquired {
        static_assert(std::is_trivially_copyable_v<T>);

        enum class Status : uint32 { None, Invalid, Acquired };

        Acquired(const T& value) : status{Status::Acquired}, value{value} {}

        // nothing is available
        static Acquired none() {
            return Acquired{Status::None};
        }

        // the request itself is bad
        static Acquired invalid() {
            return Acquired{Status::Invalid};
        }

        bool is_none() const {
            return status == Status::None;
        }

        bool is_invalid() const {
            return status == Status::Invalid;
        }

        explicit operator bool() const {
            return status == Status::Acquired;
        }

        const T& operator*() const {
            CUW4_ASSERT(*this, "nothing is acquired");
            return value;
        }

        const T* operator->() const {
            return &**this;
        }

        Status status;
        T value{};

    private:
        explicit Acquired(Status status) : status{status} {}
    };
}
