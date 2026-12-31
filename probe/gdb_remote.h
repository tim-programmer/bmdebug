// A target behind somebody else's GDB server, such as OpenOCD, pyOCD or SEGGER's.
#pragma once
#include "probe/connection.h"
#include "probe/flash.h"

#include <map>
#include <set>
#include <optional>

namespace probe {

class GdbRemote final : public Connection, public Memory, public RunControl, public FlashServer {
public:
    GdbRemote(const std::string &host, uint16_t port);
    ~GdbRemote() override;

    std::string name() const override { return m_name; }
    Memory &memory() override { return *this; }
    RunControl &core() override { return *this; }
    bool liveReads() const override { return m_live; }

    std::vector<uint32_t> batch(std::span<const Op> ops) override;
    void explain() override;
    void repeat(std::span<const uint32_t> addrs,
                const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt = false,
                Errands *errands = nullptr) override;
    Bytes readBytes(uint32_t addr, uint32_t size) override;
    void writeBytes(uint32_t addr, std::span<const uint8_t> data) override;
    void write32(uint32_t addr, uint32_t value) override;

    FlashServer *flashServer() override { return this; }
    std::vector<Region> flashRegions() override;
    void resetByServer() override;
    void eraseFlash(uint32_t address, uint32_t size) override;
    void writeFlash(uint32_t address, std::span<const uint8_t> data, const std::function<void(size_t)> &written) override;
    void finishFlash() override;
    bool takesPlainWrites() const override { return m_segger; }
    // Such a server says at once that it has written, and does it at a later request. How long that may
    // take: so much, and a millisecond more for every 4 bytes. That is far slower than usual.
    static inline int patienceMs = 60'000;

    State state() override;
    Reason reason(uint32_t *address) override;
    void halt() override;
    void resume() override;
    void step() override;
    void reset(bool stop) override;
    uint32_t readRegister(uint8_t number) override;
    std::vector<uint32_t> readRegisters(std::span<const uint8_t> numbers) override;
    void writeRegister(uint8_t number, uint32_t value) override;
    bool hasFpu() override { return m_registers.contains("d0") || m_registers.contains("s0"); }
    void setBreakpoint(uint32_t address) override;
    void clearBreakpoint(uint32_t address) override;
    void setWatchpoint(uint32_t address, uint32_t size, Access access) override;
    void clearWatchpoint(uint32_t address, uint32_t size, Access access) override;
    void catchFaults(bool) override { } // up to the server
    void leaveHalted() override;
    void detach() override;

private:
    class Socket;
    struct Register {
        unsigned number, bytes;
    };

    std::unique_ptr<Socket> open();
    std::string ask(Socket &s, const std::string &packet, int timeoutMs = 3000);
    // Sends packets back to back, and returns their replies.
    std::vector<std::string> askAll(Socket &s, const std::vector<std::string> &packets);
    bool isStop(const std::string &reply); // and if so, takes note of it
    void waitForStop(const char *what);
    std::optional<bool> reallyHalted(); // by the core itself. Nothing if that cannot be told
    void makeSureHalted();
    void resetByChip(bool stop);
    bool m_byServer = false, m_chipReset = false;
    void readDescription();
    std::string transfer(const std::string &what); // reads a whole document, or as much as there is
    void point(char action, char type, uint32_t address, uint32_t size);
    Bytes readNamed(const std::string &name);
    void fetchRegisters();
    std::map<unsigned, Bytes> m_fetched; // by the server's numbers, while readRegisters() is at it
    // Those that the server's answer to "g" has right. Not known until there is one.
    std::optional<std::set<unsigned>> m_together;
    void writeNamed(const std::string &name, const Bytes &value);
    Socket &reader() { return m_second ? *m_second : *m_control; }

    std::string m_host, m_name;
    uint16_t m_port;
    std::unique_ptr<Socket> m_control;
    std::unique_ptr<Socket> m_second; // for memory, if `m_control` is deaf while the core runs
    size_t m_packetSize = 400;
    bool m_live = false, m_running = false;
    bool m_segger = false;
    size_t m_putOff = 0; // bytes written to flash, that it may not have programmed yet
    int patience(int timeoutMs) const;
    bool m_told = false; // the server said that the core stopped, which has not been checked
    std::string m_stop;
    std::optional<Reason> m_asked; // what we did that makes the next stop expected
    std::map<std::string, Register> m_registers;
    std::map<unsigned, unsigned> m_layout; // sizes in bytes by number
    std::map<uint32_t, bool> m_breakpoints;
    std::vector<std::string> m_watchpoints;
};

} // namespace probe
