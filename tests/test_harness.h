// A minimal test harness: no third-party code, no global state.
//
// A test is a function taking a Context named `ctx`; CHECK and CHECK_EQ record into it.
// Each test file exposes its tests as a list, and main runs every list.
#pragma once

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace spscolour::test {

class Context {
public:
    void begin(std::string_view testName) { test_ = testName; }

    // Returns the condition so a test can stop early when later checks depend on it.
    bool check(bool ok, std::string_view what, const char* file, int line) {
        ++checks_;
        if (!ok) {
            ++failures_;
            std::cout << file << "(" << line << "): FAILED in " << test_ << ": " << what << "\n";
        }
        return ok;
    }

    int checks() const { return checks_; }
    int failures() const { return failures_; }

private:
    std::string test_;
    int checks_ = 0;
    int failures_ = 0;
};

struct TestCase {
    const char* name;
    void (*run)(Context& ctx);
};

template <typename T>
std::string describe(const T& value) {
    if constexpr (std::is_same_v<T, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::is_enum_v<T>) {
        return "enum " + std::to_string(static_cast<long long>(value));
    } else if constexpr (std::is_arithmetic_v<T>) {
        std::ostringstream out;
        out.precision(17);
        out << +value;
        return out.str();
    } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
        return "\"" + std::string(std::string_view(value)) + "\"";
    } else {
        return "<value>";
    }
}

template <typename A, typename B>
bool checkEqual(Context& ctx, const A& a, const B& b, const char* textA, const char* textB, const char* file,
                int line) {
    const bool ok = a == b;
    std::string what;
    if (!ok) {
        what = std::string(textA) + " == " + textB + " (" + describe(a) + " vs " + describe(b) + ")";
    }
    return ctx.check(ok, what, file, line);
}

std::vector<TestCase> bitstreamTests();

}  // namespace spscolour::test

#define CHECK(cond) ctx.check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(a, b) ::spscolour::test::checkEqual(ctx, (a), (b), #a, #b, __FILE__, __LINE__)
