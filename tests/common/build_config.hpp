#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// has the standard defaults
inline std::string repository_config() {
    return std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "cuw4.conf";
}

// The value given to cmake with -D<name>=<value> or the standard one. It comes here directly from tests/CMakeLists.txt, bypassing the way
// from build_config.cmake to conf.hpp, which is what the tests verify.
inline std::string build_config_value(std::string_view name, std::string standard) {
    constexpr std::string_view given = " " CUW4_TEST_BUILD_CONFIG " "; // "name=value" separated by spaces
    std::string prefix = " " + std::string{name} + "=";
    size_t start = given.find(prefix);
    if (start == given.npos) {
        return standard;
    }
    start += prefix.size();
    return std::string{given.substr(start, given.find(' ', start) - start)};
}
