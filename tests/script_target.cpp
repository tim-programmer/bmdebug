// An imitation target for script_test.py: a GDB server that says its port, and at the end of its
// input whether the "program" was left running.
#include "fake_gdb_server.h"

#include <iostream>

int main(int argc, char **argv)
{
    FakeGdbServer server;
    server.running = true;
    if (argc > 1)
        server.counter = uint32_t(std::stoul(argv[1], nullptr, 0));
    std::cout << server.start() << std::endl;
    std::string line;
    while (std::getline(std::cin, line)) { }
    server.stop();
    std::cout << (server.running ? "running" : "halted") << std::endl;
    for (const auto &c : server.complaints)
        std::cout << c << std::endl;
}
