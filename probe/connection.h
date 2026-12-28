// Opens a target through any of the supported kinds of connection.
#pragma once
#include "probe/memory.h"
#include "probe/run_control.h"

#include <memory>
#include <string>

namespace probe {

struct Endpoint {
    enum class Kind { CmsisDap, JLink, GdbServer };
    Kind kind = Kind::CmsisDap;
    std::string serial;         // probes; empty: the only one
    uint32_t swdHz = 8'000'000; // probes
    std::string host = "localhost"; // GDB server
    uint16_t port = 3333;           // GDB server
};

class Connection {
public:
    virtual ~Connection() = default;
    virtual std::string name() const = 0;
    virtual Memory &memory() = 0;
    virtual RunControl &core() = 0;
    // False if memory can only be read while the core is halted.
    virtual bool liveReads() const { return true; }
};

// Leaves the core running. A probe attaches without halting it; most GDB servers halt it
// for a moment when something connects.
std::unique_ptr<Connection> connect(const Endpoint &endpoint);

} // namespace probe
