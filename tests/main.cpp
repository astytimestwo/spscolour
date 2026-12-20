// Runs every test and prints a summary; the exit code is the number of failed checks, capped at 1.
#include <iostream>

#include "test_harness.h"

int main() {
    spscolour::test::Context ctx;
    for (const auto& test : spscolour::test::bitstreamTests()) {
        ctx.begin(test.name);
        test.run(ctx);
    }
    std::cout << ctx.checks() << " checks, " << ctx.failures() << " failed\n";
    return ctx.failures() == 0 ? 0 : 1;
}
