#include "probe/connection.h"
#include "probe/cmsis_dap.h"
#include "probe/core_debug.h"
#include "probe/core_file.h"
#include "probe/esp_jtag.h"
#include "probe/gdb_remote.h"
#include "probe/jlink.h"
#include "probe/mem_ap.h"
#include "probe/pause.h"
#include "probe/riscv_debug.h"
#include "probe/swo.h"

#include <chrono>
#include <cstdio>

namespace probe {
namespace {

class ProbeConnection final : public Connection {
public:
    ProbeConnection(std::shared_ptr<DapLink> link, uint32_t swdHz, unsigned core, bool mailbox)
        : m_link(std::move(link)), m_swdHz(swdHz), m_memory(*m_link, swdHz, core), m_unlocked(mailbox && m_memory.openMailbox()), m_core(m_memory) { }
    std::string name() const override { return m_link->name(); }
    Memory &memory() override { return m_memory; }
    RunControl &core() override { return m_core; }
    bool unlocked() const override { return m_unlocked; }
    SwoPort *swo() override
    {
        if (!std::exchange(m_askedSwo, true))
            m_swo = swoPort(*m_link);
        return m_swo.get();
    }
    bool changeCores() override
    {
        if (!m_memory.rp2350())
            return false;
        RiscvMemory::restartAs(*m_link, m_swdHz, 3, 3);
        return true;
    }
    std::string details() const override
    {
        char text[80];
        std::snprintf(text, sizeof text, "debug port ID 0x%08x, access port ID 0x%08x", m_memory.dpIdr(), m_memory.apIdr());
        return text;
    }

private:
    std::shared_ptr<DapLink> m_link;
    uint32_t m_swdHz;
    MemAp m_memory;
    bool m_unlocked;
    CoreDebug m_core;
    bool m_askedSwo = false;
    std::unique_ptr<SwoPort> m_swo;
};

class RiscvConnection final : public Connection {
public:
    RiscvConnection(std::shared_ptr<DapLink> link, uint32_t swdHz, unsigned core) : m_link(std::move(link)), m_swdHz(swdHz), m_memory(*m_link, swdHz, core), m_core(m_memory) { }
    std::string name() const override { return m_link->name(); }
    Memory &memory() override { return m_memory; }
    RunControl &core() override { return m_core; }
    bool changeCores() override
    {
        if (m_link->jtag())
            return false;
        RiscvMemory::restartAs(*m_link, m_swdHz, 0, 3);
        return true;
    }
    std::string details() const override
    {
        char text[100];
        std::snprintf(text, sizeof text, "RISC-V core %u, debug port ID 0x%08x, access port ID 0x%08x", m_memory.core(), m_memory.dpIdr(), m_memory.apIdr());
        return text;
    }

private:
    std::shared_ptr<DapLink> m_link;
    uint32_t m_swdHz;
    RiscvMemory m_memory;
    RiscvDebug m_core;
};

} // namespace

std::unique_ptr<Connection> connect(const Endpoint &e)
{
    const auto reach = [](auto make) {
        try {
            return make();
        } catch (const std::exception &error) {
            throw Unavailable(error.what());
        }
    };
    const auto open = [&](std::shared_ptr<DapLink> link) -> std::unique_ptr<Connection> {
        if (e.pinReset) {
            link->holdReset(true);
            pauseFor(std::chrono::milliseconds(20));
            link->holdReset(false);
        }
        if (link->jtag())
            return std::make_unique<RiscvConnection>(link, e.swdHz, e.core);
        try {
            return std::make_unique<ProbeConnection>(link, e.swdHz, e.core, e.mailbox);
        } catch (const CoresChanged &) {
            return std::make_unique<RiscvConnection>(link, e.swdHz, e.core);
        }
    };
    switch (e.kind) {
    case Endpoint::Kind::JLink:
        return open(reach([&] { return std::make_unique<JLink>(e.serial); }));
    case Endpoint::Kind::EspJtag:
        return open(reach([&] { return std::make_unique<EspJtag>(e.serial); }));
    case Endpoint::Kind::GdbServer: return reach([&] { return std::make_unique<GdbRemote>(e.host, e.port); });
    case Endpoint::Kind::File: return reach([&] { return openCoreFile(e.path); });
    case Endpoint::Kind::CmsisDap: break;
    }
    return open(reach([&] { return std::make_unique<CmsisDap>(e.serial); }));
}

std::vector<ProbeInfo> listProbes(Endpoint::Kind kind)
{
    switch (kind) {
    case Endpoint::Kind::CmsisDap: return CmsisDap::list();
    case Endpoint::Kind::JLink: return JLink::list();
    case Endpoint::Kind::EspJtag: return EspJtag::list();
    case Endpoint::Kind::GdbServer:
    case Endpoint::Kind::File: break;
    }
    return {};
}

} // namespace probe
