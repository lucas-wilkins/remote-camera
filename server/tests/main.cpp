//
// Runs every test registered with TEST(...). Exits non-zero if any fails.
//

#include <csignal>
#include <exception>
#include <format>
#include <iostream>

#include "check.h"


int main()
{
    // A server writing to a socket the test has closed would otherwise kill the test run.
    std::signal(SIGPIPE, SIG_IGN);

    int failed = 0;

    for (const check::Test& test : check::registry())
    {
        try
        {
            test.body();
            std::cout << std::format("PASS {}\n", test.name);
        }
        catch (const std::exception& e)
        {
            failed++;
            std::cout << std::format("FAIL {}: {}\n", test.name, e.what());
        }
    }

    std::cout << std::format("\n{} passed, {} failed\n", check::registry().size() - failed, failed);

    return failed == 0 ? 0 : 1;
}
