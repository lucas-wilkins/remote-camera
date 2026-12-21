//
// Runs every test registered with TEST(...). Exits non-zero if any fails.
//

#include <exception>
#include <format>
#include <iostream>

#include "check.h"


int main()
{
    // SIGPIPE is deliberately left at its default, which kills the process: the servers must not
    // raise it when a client disconnects (they write with MSG_NOSIGNAL), and these tests check that.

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
