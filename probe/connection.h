// Opens a target through any of the supported kinds of connection.
#pragma once
#include "probe/memory.h"
#include "probe/probe_info.h"
#include "probe/run_control.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace probe {

struct Endpoint {
    enum class Kind { CmsisDap, JLink, GdbServer, File, EspJtag };
    Kind kind = Kind::CmsisDap;
    std::string serial;         // probes: a serial number or ProbeInfo::id; empty: the only one
    uint32_t swdHz = 8'000'000; // probes
    std::string host = "localhost"; // GDB server
    uint16_t port = 3333;           // GDB server
    std::string path = {};          // file: see openCoreFile()
    unsigned core = 0;              // probes: which core of the chip, see MemAp
    bool mailbox = false;           // probes: if the chip keeps debuggers out, see MemAp::openMailbox()
    bool pinReset = false;          // probes: first reset the target through its pin
};

// The probe or GDB server itself cannot be reached, whatever the target does.
class Unavailable : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SwoPort;

class Connection {
public:
    virtual ~Connection() = default;
    virtual std::string name() const = 0;
    virtual Memory &memory() = 0;
    virtual RunControl &core() = 0;
    // False if memory can only be read while the core is halted.
    virtual bool liveReads() const { return true; }
    // True if this only is what a halted target once held. Nothing can be changed then.
    virtual bool recorded() const { return false; }
    // Whether Endpoint::mailbox was needed, and worked. The chip was reset then.
    virtual bool unlocked() const { return false; }
    // For what the chip sends by itself. Null if this connection cannot receive it.
    virtual SwoPort *swo() { return nullptr; }
    virtual std::string details() const { return {}; } // for the log
    // Resets a chip that has Arm and RISC-V cores and has it run the others, which wait before the program in flash. This connection is of no
    // use after that. Returns false if the chip does not have both.
    virtual bool changeCores() { return false; }
};

// Leaves the core running. A probe attaches without halting it; most GDB servers halt it
// for a moment when something connects.
std::unique_ptr<Connection> connect(const Endpoint &endpoint);

// The probes of this kind that are plugged in, also those that cannot be used now.
std::vector<ProbeInfo> listProbes(Endpoint::Kind kind);

} // namespace probe
