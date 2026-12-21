//
// Minimal test runner: TEST(name) defines and registers a test, CHECK and CHECK_EQ fail it.
// CHECK_EQ copies both values, so a value read from a temporary is safe to compare.
// tests/main.cpp runs every registered test.
//

#ifndef SERVER_TESTS_CHECK_H
#define SERVER_TESTS_CHECK_H

#include <format>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>


namespace check
{

struct Failure : std::runtime_error
{
    using std::runtime_error::runtime_error;
};


struct Test
{
    std::string name;
    std::function<void()> body;
};


inline std::vector<Test>& registry()
{
    static std::vector<Test> tests;
    return tests;
}


struct Registrar
{
    Registrar(std::string name, std::function<void()> body)
    {
        registry().push_back({std::move(name), std::move(body)});
    }
};


[[noreturn]] inline void fail(const char* file, int line, const std::string& what)
{
    throw Failure(std::format("{}:{}: {}", file, line, what));
}

}


#define TEST(name) \
    static void name(); \
    static check::Registrar registrar_##name(#name, name); \
    static void name()


#define CHECK(condition) \
    do \
    { \
        if (!(condition)) \
            check::fail(__FILE__, __LINE__, "CHECK(" #condition ") failed"); \
    } while (false)


#define CHECK_EQ(actual, expected) \
    do \
    { \
        const auto actual_ = (actual); \
        const auto expected_ = (expected); \
        \
        if (!(actual_ == expected_)) \
            check::fail(__FILE__, __LINE__, \
                        std::format("CHECK_EQ({}, {}) failed: {} != {}", #actual, #expected, actual_, expected_)); \
    } while (false)


#endif //SERVER_TESTS_CHECK_H
