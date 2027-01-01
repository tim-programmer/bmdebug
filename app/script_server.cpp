#include "app/script_server.h"

#include <QDir>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QTimer>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

using namespace probe;

namespace {

constexpr qsizetype kMostRequest = 64 << 20;

QByteArray lineOf(const QJsonObject &answer) { return QJsonDocument(answer).toJson(QJsonDocument::Compact) + '\n'; }

} // namespace

// A script, whose requests are carried out in a thread of their own, as many of them wait.
struct ScriptServer::Session : ScriptWindow {
    ScriptServer &server;
    ScriptWindow &window;
    QLocalSocket *socket; // only for the thread of the window
    QByteArray buffer;
    std::mutex mutex;
    std::condition_variable news;
    std::deque<QByteArray> lines;
    std::atomic<bool> gone = false; // the script
    std::atomic<bool> quit = false; // the window, which waits for this thread and does nothing else any more
    std::thread thread;

    Session(ScriptServer &s, QLocalSocket *with) : server(s), window(s.m_window), socket(with)
    {
        thread = std::thread([this] { run(); });
    }
    ~Session() override
    {
        quit = true;
        end();
        thread.join();
        socket->disconnect();
        socket->abort();
        socket->deleteLater();
    }

    void end()
    {
        const std::lock_guard lock(mutex);
        gone = true;
        news.notify_one();
    }

    void receive()
    {
        buffer += socket->readAll();
        const std::lock_guard lock(mutex);
        for (qsizetype n; (n = buffer.indexOf('\n')) >= 0; buffer.remove(0, n + 1))
            lines.push_back(buffer.left(n));
        if (buffer.size() > kMostRequest)
            gone = true;
        news.notify_one();
    }

    void run()
    {
        ScriptHost host(gone, this);
        for (;;) {
            QByteArray line;
            {
                std::unique_lock lock(mutex);
                news.wait_for(lock, std::chrono::milliseconds(20), [&] { return !lines.empty() || gone; });
                if (gone)
                    break;
                if (!lines.empty()) {
                    line = std::move(lines.front());
                    lines.pop_front();
                }
            }
            if (line.isEmpty()) {
                host.idle();
                continue;
            }
            const auto request = QJsonDocument::fromJson(line);
            const QByteArray answer = lineOf(request.isObject() ? host.handle(request.object()) : QJsonObject{{"error", "this is not a request"}, {"kind", "error"}});
            line.clear();
            later([this, answer] {
                socket->write(answer);
                socket->flush();
            });
        }
        host.close();
        later([this] { server.finished(); });
    }

    // Not if the window is about to go, together with this.
    void later(std::function<void()> f)
    {
        QMetaObject::invokeMethod(socket, [this, f = std::move(f)] {
            if (!quit)
                f();
        }, Qt::QueuedConnection);
    }

    // Has the window do something, and waits for that. Throws what it throws.
    template <typename F> auto inWindow(F f) -> decltype(f())
    {
        const auto task = std::make_shared<std::packaged_task<decltype(f())()>>(std::move(f));
        auto done = task->get_future();
        later([task] { (*task)(); });
        while (done.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready)
            if (quit)
                throw std::runtime_error("the window has been closed");
        return done.get();
    }

    LiveSampler &sampler() override { return window.sampler(); }
    std::vector<LiveSampler::Batch> samples() override { return window.samples(); }
    std::vector<TargetEvent> events() override { return window.events(); }
    std::vector<LiveSampler::SwoData::Write> written() override { return window.written(); }
    void traceWrites(const std::vector<Variable> &variables) override
    {
        inWindow([this, variables] { window.traceWrites(variables); });
    }
    Opened open(const QString &elf) override
    {
        return inWindow([this, elf] { return window.open(elf); });
    }
    void release() override
    {
        inWindow([this] { window.release(); });
    }
    void program(const std::optional<Chip> &chip, bool stopAtMain) override
    {
        inWindow([this, chip, stopAtMain] { window.program(chip, stopAtMain); });
    }
    std::optional<ProgramResult> programmed(bool cancel) override
    {
        return inWindow([this, cancel] { return window.programmed(cancel); });
    }
    void sample(const std::vector<Variable> &variables) override
    {
        inWindow([this, variables] { window.sample(variables); });
    }
    EventLog takeEvents(bool on) override
    {
        EventLog log;
        inWindow([this, on, &log] { log = window.takeEvents(on); });
        return log;
    }
    void takeText(bool on) override
    {
        inWindow([this, on] { window.takeText(on); });
    }
    void showText(int channel, const Bytes &text) override
    {
        inWindow([this, channel, text] { window.showText(channel, text); });
    }
    void plot(const QString &name, bool on) override
    {
        inWindow([this, name, on] { window.plot(name, on); });
    }
};

ScriptServer::ScriptServer(ScriptWindow &window, QObject *parent) : QObject(parent), m_window(window)
{
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, &ScriptServer::accept);
}

ScriptServer::~ScriptServer() = default;

// python/bmdebug.py has to come to the same one.
QString ScriptServer::defaultName()
{
    if (const QString chosen = qEnvironmentVariable("BMDEBUG_SOCKET"); !chosen.isEmpty())
        return chosen;
#ifdef Q_OS_WIN
    return QStringLiteral("\\\\.\\pipe\\bmdebug-") + qEnvironmentVariable("USERNAME");
#else
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + QStringLiteral("/bmdebug.socket");
#endif
}

void ScriptServer::listen()
{
    if (listening())
        return;
    const QString name = defaultName();
    QLocalSocket other;
    other.connectToServer(name);
    if (other.waitForConnected(500))
        throw std::runtime_error(tr("another window of bmdebug already takes scripts").toStdString());
    QLocalServer::removeServer(name); // what a crash can leave behind
    if (!m_server.listen(name))
        throw std::runtime_error(m_server.errorString().toStdString());
}

void ScriptServer::close()
{
    m_server.close();
    if (m_session)
        m_session->end(); // it takes a moment, see finished()
}

void ScriptServer::accept()
{
    while (auto *socket = m_server.nextPendingConnection()) {
        if (!m_session) {
            begin(socket);
        } else if (m_next) {
            refuse(socket);
        } else {
            m_next = socket;
            QTimer::singleShot(1500, socket, [this, socket] {
                if (m_next == socket) {
                    m_next = nullptr;
                    refuse(socket);
                }
            });
        }
    }
}

void ScriptServer::refuse(QLocalSocket *socket)
{
    connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
    socket->write(lineOf({{"error", tr("another script is in control of the window")}, {"kind", "error"}}));
    socket->flush();
    // The other side hangs up once it has read that. On Windows it would be lost if we did.
    QTimer::singleShot(5000, socket, &QLocalSocket::abort);
}

void ScriptServer::begin(QLocalSocket *socket)
{
    m_session = std::make_unique<Session>(*this, socket);
    connect(socket, &QLocalSocket::readyRead, this, [this] { m_session->receive(); });
    connect(socket, &QLocalSocket::disconnected, this, [this] { m_session->end(); });
    emit connectedChanged(true);
    m_session->receive(); // what is there already
    if (socket->state() != QLocalSocket::ConnectedState)
        m_session->end();
}

void ScriptServer::finished()
{
    // The caller is a function that belongs to the session, so not yet.
    QMetaObject::invokeMethod(this, [this] {
        m_session.reset();
        emit connectedChanged(false);
        if (auto *next = std::exchange(m_next, nullptr))
            listening() ? begin(next) : refuse(next);
    }, Qt::QueuedConnection);
}
