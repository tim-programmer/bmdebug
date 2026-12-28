#include "probe/connection.h"
#include "probe/cmsis_dap.h"
#include "probe/core_debug.h"
#include "probe/gdb_remote.h"
#include "probe/jlink.h"
#include "probe/mem_ap.h"

namespace probe {
namespace {

class ProbeConnection final : public Connection {
public:
    ProbeConnection(std::unique_ptr<DapLink> link, uint32_t swdHz)
        : m_link(std::move(link)), m_memory(*m_link, swdHz), m_core(m_memory) { }
    std::string name() const override { return m_link->name(); }
    Memory &memory() override { return m_memory; }
    RunControl &core() override { return m_core; }

private:
    std::unique_ptr<DapLink> m_link;
    MemAp m_memory;
    CoreDebug m_core;
};

} // namespace

std::unique_ptr<Connection> connect(const Endpoint &e)
{
    switch (e.kind) {
    case Endpoint::Kind::JLink:
        return std::make_unique<ProbeConnection>(std::make_unique<JLink>(e.serial), e.swdHz);
    case Endpoint::Kind::GdbServer: return std::make_unique<GdbRemote>(e.host, e.port);
    case Endpoint::Kind::CmsisDap: break;
    }
    return std::make_unique<ProbeConnection>(std::make_unique<CmsisDap>(e.serial), e.swdHz);
}

} // namespace probe
