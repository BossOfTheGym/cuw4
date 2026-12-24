#include "cuw4/base/assert.hpp"

#include <string>

#include <gtest/gtest.h>

using namespace cuw4;

namespace {
    // returns true if the given value was rejected
    bool rejects(int value, int& evaluated) {
        if (CUW4_FAILS((evaluated++, value > 0), "value must be positive")) {
            return true;
        }
        return false;
    }

    template<class Function>
    std::string captured_stderr(Function&& function) {
        testing::internal::CaptureStderr();
        function();
        return testing::internal::GetCapturedStderr();
    }

    int abort_without_return_value() {
        CUW4_ABORT("abort is noreturn");
    }
}

TEST(Assert, PassedCheckHasNoEffect) {
    int evaluated = 0;
    std::string output = captured_stderr([&] { CUW4_CHECK(++evaluated == 1, "must pass"); });
    EXPECT_EQ(evaluated, 1);
    EXPECT_EQ(output, "");
}

TEST(AssertDeathTest, CheckAborts) {
    int value = 1;
    EXPECT_EXIT(
        CUW4_CHECK(value == 2, "wrong value"), testing::KilledBySignal(SIGABRT),
        "cuw4: abort: wrong value, condition: value == 2, at .*test_assert.cpp:[0-9]+\n"
    );
}

TEST(AssertDeathTest, AbortAborts) {
    EXPECT_EXIT(
        abort_without_return_value(), testing::KilledBySignal(SIGABRT),
        "cuw4: abort: abort is noreturn, at .*test_assert.cpp:[0-9]+\n"
    );
}

TEST(Assert, AssertEvaluatesConditionOnlyIfEnabled) {
    int evaluated = 0;
    CUW4_ASSERT(++evaluated, "must pass");
    EXPECT_EQ(evaluated, conf_checks_enabled ? 1 : 0);
}

TEST(AssertDeathTest, FailedAssert) {
    if constexpr (conf_checks_enabled) {
        EXPECT_EXIT(
            CUW4_ASSERT(1 == 2, "wrong math"), testing::KilledBySignal(SIGABRT),
            "cuw4: abort: wrong math, condition: 1 == 2, at .*test_assert.cpp:[0-9]+\n"
        );
    } else {
        bool reached = false;
        std::string output = captured_stderr([&] {
            CUW4_ASSERT(1 == 2, "wrong math");
            reached = true;
        });
        EXPECT_TRUE(reached);
        EXPECT_EQ(output, "");
    }
}

TEST(Assert, FailsKeepsControlFlow) {
    int evaluated = 0;
    EXPECT_FALSE(rejects(1, evaluated));
    EXPECT_EQ(evaluated, 1);
    captured_stderr([&] { EXPECT_TRUE(rejects(-1, evaluated)); });
    EXPECT_EQ(evaluated, 2);
}

TEST(Assert, FailsReportsOnlyIfEnabled) {
    int evaluated = 0;
    EXPECT_EQ(captured_stderr([&] { rejects(1, evaluated); }), "");

    std::string output = captured_stderr([&] { rejects(-1, evaluated); });
    if (conf_checks_enabled) {
        EXPECT_NE(output.find("cuw4: check failed: value must be positive, condition: "), std::string::npos) << output;
    } else {
        EXPECT_EQ(output, "");
    }
}

TEST(Assert, MacrosAreSingleStatements) {
    bool reached = false;
    if (reached)
        CUW4_CHECK(false, "not reached");
    else
        reached = true;
    if (!reached)
        CUW4_ASSERT(false, "not reached");
    else
        reached = false;
    EXPECT_FALSE(reached);
}

TEST(Assert, Warn) {
    EXPECT_EQ(captured_stderr([] { warn("something is odd"); }), "cuw4: warning: something is odd\n");
}
