#pragma once

#include <gtest/gtest.h>

#include "cuw4/base/conf.hpp"

// The statement must be stopped by CUW4_ASSERT. It is not executed when the checks are disabled: its behavior is undefined then.
// Use plain EXPECT_DEATH for CUW4_CHECK and CUW4_ABORT.
#define EXPECT_ASSERT(statement, regex) \
    do { \
        if constexpr (::cuw4::conf_checks_enabled) { \
            EXPECT_DEATH(statement, regex); \
        } \
    } while (0)
