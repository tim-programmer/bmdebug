#include "probe/serial_port.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
// After windows.h
#include <cfgmgr32.h>
#include <setupapi.h>
#else
#include <asm/termbits.h> // for any speed, which termios.h has not
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace probe {

namespace {

constexpr int kWaitMs = 20;
constexpr size_t kMostKept = 4 << 20, kMostWaiting = 64 << 10;

// Open as long as it exists. All of it throws if the port is gone.
class Port {
public:
    Port(const SerialPortInfo &info, uint32_t baud);
    ~Port();
    Port(const Port &) = delete;
    Port &operator=(const Port &) = delete;
    size_t read(std::span<uint8_t> to); // waits up to kWaitMs
    size_t write(std::span<const uint8_t> bytes); // how much was taken

private:
#ifdef _WIN32
    HANDLE m_handle;
#else
    int m_file;
#endif
};

#ifdef _WIN32

[[noreturn]] void fail(const std::string &path, DWORD error = GetLastError())
{
    if (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION)
        throw std::runtime_error(path + " is in use by another program");
    if (error == ERROR_FILE_NOT_FOUND)
        throw std::runtime_error(path + " is not plugged in");
    throw std::runtime_error(path + ": " + std::system_category().message(int(error)));
}

Port::Port(const SerialPortInfo &info, uint32_t baud)
    : m_handle(CreateFileA(("\\\\.\\" + info.path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr))
{
    if (m_handle == INVALID_HANDLE_VALUE)
        fail(info.path);
    DCB dcb{};
    dcb.DCBlength = sizeof dcb;
    dcb.BaudRate = baud;
    dcb.fBinary = TRUE;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fDtrControl = DTR_CONTROL_DISABLE;
    dcb.fRtsControl = RTS_CONTROL_DISABLE;
    // Returns with what there is, or else waits for a first byte.
    COMMTIMEOUTS times{MAXDWORD, MAXDWORD, kWaitMs, 0, 200};
    if (!SetCommState(m_handle, &dcb) || !SetCommTimeouts(m_handle, &times)) {
        const DWORD error = GetLastError();
        CloseHandle(m_handle);
        fail(info.path, error);
    }
    // Many a firmware only sends with DTR on. Windows changes one line after the other, and RTS alone resets an ESP32, so DTR goes first.
    // In Espressif's USB JTAG, both are left off, as DTR alone has it wait for a program at the next reset.
    if (!info.espressif()) {
        EscapeCommFunction(m_handle, SETDTR);
        EscapeCommFunction(m_handle, SETRTS);
    }
}

Port::~Port()
{
    EscapeCommFunction(m_handle, CLRRTS);
    EscapeCommFunction(m_handle, CLRDTR);
    CloseHandle(m_handle);
}

size_t Port::read(std::span<uint8_t> to)
{
    DWORD got = 0;
    if (!ReadFile(m_handle, to.data(), DWORD(to.size()), &got, nullptr)) {
        const DWORD error = GetLastError();
        DWORD errors; // such as a break, or noise while a board gets its power
        if (error != ERROR_OPERATION_ABORTED || !ClearCommError(m_handle, &errors, nullptr))
            throw std::runtime_error("gone");
    }
    return got;
}

size_t Port::write(std::span<const uint8_t> bytes)
{
    DWORD put = 0;
    if (!WriteFile(m_handle, bytes.data(), DWORD(std::min<size_t>(bytes.size(), 256)), &put, nullptr))
        throw std::runtime_error("gone");
    return put;
}

#else

Port::Port(const SerialPortInfo &info, uint32_t baud) : m_file(::open(info.path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC))
{
    if (m_file < 0) {
        const int error = errno;
        if (error == EACCES) {
            struct stat s{};
            const group *const g = ::stat(info.path.c_str(), &s) == 0 ? getgrgid(s.st_gid) : nullptr;
            throw std::runtime_error("no permission for " + info.path + (g ? ". Add yourself to the group \"" + std::string(g->gr_name) + "\", and log in again" : std::string()));
        }
        if (error == EBUSY)
            throw std::runtime_error(info.path + " is in use by another program");
        if (error == ENOENT || error == ENXIO || error == ENODEV)
            throw std::runtime_error(info.path + " is not plugged in");
        throw std::runtime_error(info.path + ": " + std::generic_category().message(error));
    }
    // Two readers would take each other's text. The kernel switches both control lines on at once, which resets no ESP32.
    termios2 t{};
    bool ok = ::ioctl(m_file, TIOCEXCL) == 0 && ::ioctl(m_file, TCGETS2, &t) == 0;
    t.c_iflag = IGNBRK | IGNPAR;
    t.c_oflag = 0;
    t.c_lflag = 0;
    t.c_cflag = CS8 | CREAD | CLOCAL | HUPCL | BOTHER | BOTHER << IBSHIFT;
    t.c_ispeed = t.c_ospeed = baud;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    ok = ok && ::ioctl(m_file, TCSETS2, &t) == 0;
    if (!ok) {
        const int error = errno;
        ::close(m_file);
        throw std::runtime_error(info.path + ": " + std::generic_category().message(error));
    }
}

Port::~Port()
{
    ::ioctl(m_file, TCFLSH, TCOFLUSH); // or closing waits for whoever does not take it
    ::ioctl(m_file, TIOCNXCL);
    ::close(m_file);
}

size_t Port::read(std::span<uint8_t> to)
{
    pollfd p{m_file, POLLIN, 0};
    if (::poll(&p, 1, kWaitMs) <= 0)
        return 0;
    const ssize_t n = ::read(m_file, to.data(), to.size());
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
        throw std::runtime_error("gone");
    return n < 0 ? 0 : size_t(n);
}

size_t Port::write(std::span<const uint8_t> bytes)
{
    const ssize_t n = ::write(m_file, bytes.data(), bytes.size());
    if (n < 0 && errno != EAGAIN && errno != EINTR)
        throw std::runtime_error("gone");
    return n < 0 ? 0 : size_t(n);
}

#endif

} // namespace

std::string SerialPortInfo::id() const
{
    if (!vendor || (serial.empty() && port.empty()))
        return path;
    char usb[16];
    std::snprintf(usb, sizeof usb, "%04x:%04x", vendor, product);
    return std::string(usb) + "/" + (serial.empty() ? port : serial) + "/" + std::to_string(interface);
}

struct SerialPort::Impl {
    SerialPortInfo info;
    uint32_t baud = 0;
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false, open = false, ended = false;
    std::vector<uint8_t> in, out;
    std::string problem;

    void run()
    {
        try {
            Port port(info, baud);
            {
                const std::lock_guard lock(mutex);
                open = true;
            }
            std::vector<uint8_t> buffer(16384);
            for (;;) {
                const size_t n = port.read(buffer);
                std::vector<uint8_t> send;
                {
                    const std::lock_guard lock(mutex);
                    if (stop)
                        break;
                    if (in.size() + n > kMostKept) // nobody takes it
                        in.erase(in.begin(), in.begin() + ptrdiff_t(std::min(in.size(), kMostKept / 2)));
                    in.insert(in.end(), buffer.begin(), buffer.begin() + ptrdiff_t(n));
                    send = out;
                }
                if (send.empty())
                    continue;
                const size_t sent = port.write(send);
                const std::lock_guard lock(mutex);
                out.erase(out.begin(), out.begin() + ptrdiff_t(sent));
            }
        } catch (const std::exception &e) {
            const std::lock_guard lock(mutex);
            problem = open ? info.path + " is not plugged in" : e.what();
        }
        const std::lock_guard lock(mutex);
        open = false;
        ended = true;
        wake.notify_all();
    }
};

SerialPort::SerialPort(const SerialPortInfo &info, uint32_t baud) : d(std::make_shared<Impl>())
{
    d->info = info;
    d->baud = baud;
    std::thread([its = d] { its->run(); }).detach();
}

SerialPort::~SerialPort()
{
    // Closed after this, so it can be opened again. But opening one of Bluetooth can take many seconds, which nobody should wait for.
    std::unique_lock lock(d->mutex);
    d->stop = true;
    d->wake.wait_for(lock, std::chrono::milliseconds(500), [this] { return d->ended; });
}

std::vector<uint8_t> SerialPort::take()
{
    const std::lock_guard lock(d->mutex);
    return std::exchange(d->in, {});
}

bool SerialPort::send(std::span<const uint8_t> bytes)
{
    const std::lock_guard lock(d->mutex);
    if (d->out.size() + bytes.size() > kMostWaiting)
        return false;
    d->out.insert(d->out.end(), bytes.begin(), bytes.end());
    return true;
}

bool SerialPort::isOpen() const
{
    const std::lock_guard lock(d->mutex);
    return d->open;
}

std::string SerialPort::problem() const
{
    const std::lock_guard lock(d->mutex);
    return d->problem;
}

#ifdef _WIN32

static std::string utf8(const wchar_t *text)
{
    std::string s(size_t(std::max(1, WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr))), 0);
    WideCharToMultiByte(CP_UTF8, 0, text, -1, s.data(), int(s.size()), nullptr, nullptr);
    s.pop_back();
    return s;
}

std::vector<SerialPortInfo> SerialPort::list()
{
    std::vector<SerialPortInfo> all;
    // What there is, whoever made it.
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        for (DWORD i = 0;; i++) {
            wchar_t name[256], value[64] = {};
            DWORD length = 256, size = sizeof value - sizeof(wchar_t), type = 0;
            const LSTATUS r = RegEnumValueW(key, i, name, &length, nullptr, &type, reinterpret_cast<BYTE *>(value), &size);
            if (r == ERROR_SUCCESS && type == REG_SZ)
                all.push_back({.path = utf8(value), .description = {}, .serial = {}, .port = {}});
            else if (r != ERROR_SUCCESS && r != ERROR_MORE_DATA)
                break;
        }
        RegCloseKey(key);
    }
    // And what it is.
    static const GUID kPorts{0x4d36e978, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}}; // the device class "Ports"
    const HDEVINFO devices = SetupDiGetClassDevsW(&kPorts, nullptr, nullptr, DIGCF_PRESENT);
    if (devices != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA device{};
        device.cbSize = sizeof device;
        for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &device); i++) {
            wchar_t text[256] = {};
            const HKEY its = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (its == INVALID_HANDLE_VALUE)
                continue;
            DWORD size = sizeof text - sizeof(wchar_t);
            const bool named = RegQueryValueExW(its, L"PortName", nullptr, nullptr, reinterpret_cast<BYTE *>(text), &size) == ERROR_SUCCESS;
            RegCloseKey(its);
            const std::string path = named ? utf8(text) : std::string();
            const auto port = std::find_if(all.begin(), all.end(), [&](const auto &p) { return p.path == path; });
            if (port == all.end())
                continue;
            std::fill(std::begin(text), std::end(text), L'\0');
            if (SetupDiGetDeviceRegistryPropertyW(devices, &device, SPDRP_FRIENDLYNAME, nullptr, reinterpret_cast<BYTE *>(text), sizeof text - sizeof(wchar_t), nullptr)) {
                port->description = utf8(text); // "USB Serial Device (COM3)"
                if (const size_t at = port->description.rfind(" (" + path + ")"); at != std::string::npos)
                    port->description.resize(at);
            }
            // "USB\VID_303A&PID_1001&MI_00\7&2A...", and its parent "USB\VID_303A&PID_1001\SERIAL".
            std::fill(std::begin(text), std::end(text), L'\0');
            if (CM_Get_Device_IDW(device.DevInst, text, 255, 0) != CR_SUCCESS)
                continue;
            std::string id = utf8(text);
            unsigned vendor, product, interface;
            if (std::sscanf(id.c_str(), "USB\\VID_%4x&PID_%4x", &vendor, &product) != 2)
                continue;
            port->vendor = uint16_t(vendor);
            port->product = uint16_t(product);
            if (const size_t at = id.find("&MI_"); at != std::string::npos && std::sscanf(id.c_str() + at, "&MI_%2x", &interface) == 1) {
                port->interface = int(interface);
                DEVINST parent;
                std::fill(std::begin(text), std::end(text), L'\0');
                if (CM_Get_Parent(&parent, device.DevInst, 0) != CR_SUCCESS || CM_Get_Device_IDW(parent, text, 255, 0) != CR_SUCCESS)
                    continue;
                id = utf8(text);
            }
            // Without a number of its own, Windows makes one up, with "&" in it.
            if (const std::string last = id.substr(id.rfind('\\') + 1); last.find('&') == std::string::npos)
                port->serial = last;
        }
        SetupDiDestroyDeviceInfoList(devices);
    }
    const auto number = [](const SerialPortInfo &p) { return p.path.starts_with("COM") ? std::atoi(p.path.c_str() + 3) : 0; };
    std::sort(all.begin(), all.end(), [&](const auto &a, const auto &b) { return number(a) < number(b); });
    return all;
}

#else

std::vector<SerialPortInfo> SerialPort::list()
{
    namespace fs = std::filesystem;
    const auto line = [](const fs::path &file) {
        std::string s;
        std::getline(std::ifstream(file), s);
        return s;
    };
    std::vector<SerialPortInfo> all;
    std::error_code error;
    for (fs::directory_iterator i("/sys/class/tty", error), end; !error && i != end; i.increment(error)) {
        std::error_code e;
        const fs::path device = fs::canonical(i->path() / "device", e);
        // Of a PC's own ports there are always many, most of them without a chip behind them.
        if (e || line(i->path() / "type") == "0")
            continue;
        SerialPortInfo p{.path = "/dev/" + i->path().filename().string(), .description = {}, .serial = {}, .port = {}};
        for (fs::path at = device; at.has_relative_path(); at = at.parent_path()) {
            if (const std::string n = line(at / "bInterfaceNumber"); !n.empty() && p.interface < 0)
                p.interface = int(std::strtol(n.c_str(), nullptr, 16));
            if (const std::string vendor = line(at / "idVendor"); !vendor.empty()) {
                p.vendor = uint16_t(std::strtoul(vendor.c_str(), nullptr, 16));
                p.product = uint16_t(std::strtoul(line(at / "idProduct").c_str(), nullptr, 16));
                p.serial = line(at / "serial");
                p.description = line(at / "product");
                p.port = "usb:" + at.filename().string();
                break;
            }
        }
        all.push_back(std::move(p));
    }
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return std::pair(a.path.size(), a.path) < std::pair(b.path.size(), b.path); });
    return all;
}

#endif

} // namespace probe
