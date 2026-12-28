#include "app/gdb_session.h"

#include <QFileInfo>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <cstdio>

GdbSession::GdbSession(QObject *parent) : QObject(parent)
{
    m_process.setProcessChannelMode(QProcess::SeparateChannels);
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &GdbSession::readOutput);
    // Not of interest, but it must not pile up in memory.
    connect(&m_process, &QProcess::readyReadStandardError, this, [this] {
        const QByteArray text = m_process.readAllStandardError();
        if (m_log)
            fprintf(stderr, "! %s\n", text.left(1000).constData());
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && !m_quitting) {
            setState(State::Off);
            emit message(tr("GDB could not be started: %1").arg(m_process.errorString()));
        }
    });
    connect(&m_process, &QProcess::finished, this, [this] {
        if (m_quitting)
            return;
        m_replies.clear();
        setState(State::Off);
        emit message(tr("GDB ended unexpectedly"));
    });
}

GdbSession::~GdbSession() { quit(); }

QString GdbSession::findGdb()
{
    for (const char *name : {"arm-none-eabi-gdb", "gdb-multiarch"})
        if (const QString path = QStandardPaths::findExecutable(QLatin1String(name)); !path.isEmpty())
            return path;
    return {};
}

void GdbSession::start(const QString &gdb, const QString &elf)
{
    quit();
    // -nx: somebody's .gdbinit could change how GDB answers.
    m_process.start(gdb, {QStringLiteral("-nx"), QStringLiteral("-q"), QStringLiteral("--interpreter=mi3")});
    setState(State::Offline);
    for (const char *setting : {"mi-async on", "confirm off", "pagination off", "print elements 64",
                                "backtrace limit 64", "style enabled off", "remotetimeout 5"})
        send(QStringLiteral("-gdb-set ") + QLatin1String(setting));
    send(QStringLiteral("-file-exec-and-symbols ") + miQuote(elf), [this](const MiRecord &r) {
        if (r.name == QLatin1String("error"))
            emit message(r.data[QStringLiteral("msg")].toString());
    });
    send(QStringLiteral("-file-list-exec-source-files"), [this](const MiRecord &r) {
        QSet<QString> files;
        for (const QVariant &f : r.data[QStringLiteral("files")].toList()) {
            const QString path = f.toMap()[QStringLiteral("fullname")].toString();
            if (!path.isEmpty())
                files << QFileInfo(path).absoluteFilePath();
        }
        m_sources = QStringList(files.begin(), files.end());
        m_sources.sort();
        emit sourcesChanged();
    });
}

void GdbSession::quit()
{
    if (m_process.state() != QProcess::NotRunning) {
        m_quitting = true;
        m_process.write("-gdb-exit\n");
        if (!m_process.waitForFinished(300)) {
            m_process.kill();
            m_process.waitForFinished(1000);
        }
        m_quitting = false;
    }
    m_buffer.clear();
    m_replies.clear();
    m_whenHalted.clear();
    m_pausing = false;
    m_frames.clear();
    m_locals.clear();
    m_handles.clear();
    m_breakpoints.clear();
    m_sources.clear();
    m_epoch++;
    m_state = State::Off;
}

void GdbSession::send(const QString &command, Reply reply)
{
    if (m_process.state() == QProcess::NotRunning)
        return;
    const int token = ++m_token;
    if (reply)
        m_replies[token] = std::move(reply);
    if (m_log)
        fprintf(stderr, "> %d%s\n", token, qPrintable(command));
    m_process.write(QByteArray::number(token) + command.toUtf8() + '\n');
}

void GdbSession::readOutput()
{
    m_buffer += m_process.readAllStandardOutput();
    for (qsizetype end; (end = m_buffer.indexOf('\n')) >= 0;) {
        const QByteArray line = m_buffer.left(end).trimmed();
        m_buffer.remove(0, end + 1);
        if (m_log)
            fprintf(stderr, "< %s\n", line.left(300).constData());
        handle(parseMi(line)); // may end up in quit(), which empties the buffer
    }
}

void GdbSession::handle(const MiRecord &r)
{
    switch (r.kind) {
    case MiRecord::Kind::Result:
        if (const auto it = m_replies.find(r.token); it != m_replies.end()) {
            const Reply reply = std::move(*it);
            m_replies.erase(it);
            reply(r);
        }
        break;
    case MiRecord::Kind::Exec:
        if (r.name == QLatin1String("running") && m_state == State::Halted)
            setState(State::Running);
        else if (r.name == QLatin1String("stopped"))
            stopped(r.data);
        break;
    case MiRecord::Kind::Notify:
        if (r.name == QLatin1String("breakpoint-modified"))
            updateBreakpoint(r.data[QStringLiteral("bkpt")].toMap());
        break;
    default: break;
    }
}

void GdbSession::setState(State state)
{
    if (state == m_state)
        return;
    m_state = state;
    if (state != State::Halted) {
        m_epoch++;
        m_frames.clear();
        m_locals.clear();
        m_frame = 0;
        // Most steps take only a moment, and the views would flicker.
        if (state != State::Running)
            clearViews();
        else if (!m_pausing)
            QTimer::singleShot(100, this, [this, epoch = m_epoch] {
                if (epoch == m_epoch && m_state == State::Running)
                    clearViews();
            });
    }
    emit stateChanged();
}

void GdbSession::clearViews()
{
    if (!std::exchange(m_shown, false))
        return;
    emit framesChanged();
    emit localsChanged();
}

GdbSession::Frame GdbSession::frameOf(const QVariantMap &f)
{
    Frame frame;
    frame.level = f[QStringLiteral("level")].toInt();
    frame.address = f[QStringLiteral("addr")].toString().toUInt(nullptr, 0);
    frame.function = f[QStringLiteral("func")].toString();
    if (const QString file = f[QStringLiteral("fullname")].toString(); !file.isEmpty())
        frame.file = QFileInfo(file).absoluteFilePath();
    frame.line = f[QStringLiteral("line")].toInt();
    return frame;
}

void GdbSession::connectTarget(quint16 port, bool thenContinue)
{
    if (m_state != State::Offline)
        return;
    setState(State::Connecting);
    m_pausing = thenContinue;
    send(QStringLiteral("-target-select remote localhost:%1").arg(port), [this](const MiRecord &r) {
        if (r.name != QLatin1String("error"))
            return; // "stopped" follows
        m_pausing = false;
        setState(State::Offline);
        emit message(tr("GDB could not connect: %1").arg(r.data[QStringLiteral("msg")].toString()));
    });
}

void GdbSession::disconnected()
{
    if (m_state == State::Off || m_state == State::Offline)
        return;
    m_pausing = false;
    m_whenHalted.clear();
    send(QStringLiteral("-target-disconnect"));
    setState(State::Offline);
}

void GdbSession::stopped(const QVariantMap &data)
{
    if (m_state == State::Off || m_state == State::Offline)
        return; // left over from a connection that is gone
    const QString reason = data[QStringLiteral("reason")].toString();
    if (reason.startsWith(QLatin1String("exited"))) {
        m_pausing = false;
        setState(State::Offline);
        return;
    }
    // Go on if this stop was our own doing, but not if the core ran into something meanwhile.
    const bool ours = m_pausing && (reason.isEmpty() || reason == QLatin1String("signal-received")) &&
                      data[QStringLiteral("signal-name")].toString() != QLatin1String("SIGSEGV");
    m_pausing = ours; // keeps the views as they are for that moment
    setState(State::Halted);
    for (const auto &f : std::exchange(m_whenHalted, {}))
        f();
    if (ours) {
        // Its reply comes after those of everything that was just sent.
        send(QStringLiteral("-exec-continue"), [this](const MiRecord &r) {
            m_pausing = false;
            if (r.name == QLatin1String("error")) {
                emit message(r.data[QStringLiteral("msg")].toString());
                refresh();
            }
        });
        return;
    }
    m_reason = reason;
    refresh();
}

void GdbSession::refresh()
{
    m_shown = true;
    m_epoch++;
    m_frame = 0;
    send(QStringLiteral("-stack-list-frames 0 63"), [this, epoch = m_epoch](const MiRecord &r) {
        if (epoch != m_epoch)
            return;
        m_frames.clear();
        for (const QVariant &f : r.data[QStringLiteral("stack")].toList())
            m_frames.push_back(frameOf(f.toMap()));
        emit framesChanged();
    });
    readLocals();
}

void GdbSession::selectFrame(int level)
{
    if (m_state != State::Halted || level == m_frame || level < 0 || size_t(level) >= m_frames.size())
        return;
    m_epoch++;
    m_frame = level;
    emit framesChanged();
    readLocals();
}

void GdbSession::readLocals()
{
    for (const QString &h : std::exchange(m_handles, {}))
        send(QStringLiteral("-var-delete ") + h);
    send(QStringLiteral("-stack-list-variables --thread 1 --frame %1 --simple-values").arg(m_frame),
         [this, epoch = m_epoch](const MiRecord &r) {
        if (epoch != m_epoch)
            return;
        m_locals.clear();
        for (const QVariant &v : r.data[QStringLiteral("variables")].toList()) {
            const QVariantMap map = v.toMap();
            Value value{map[QStringLiteral("name")].toString(), map[QStringLiteral("type")].toString(),
                        map[QStringLiteral("value")].toString(), {}, false};
            // GDB leaves out the values of structs and arrays. Pointers can be opened as well.
            value.expandable = !map.contains(QStringLiteral("value")) || value.type.endsWith(QLatin1Char('*'));
            if (value.expandable)
                value.handle = QLatin1Char('=') + value.name; // see children()
            m_locals.push_back(std::move(value));
        }
        emit localsChanged();
    });
}

void GdbSession::children(const QString &handle, std::function<void(std::vector<Value>)> then)
{
    if (m_state != State::Halted)
        return;
    const auto list = [this, then = std::move(then), epoch = m_epoch](const QString &object) {
        send(QStringLiteral("-var-list-children --all-values %1 0 256").arg(object), [this, then, epoch](const MiRecord &r) {
            if (epoch != m_epoch)
                return;
            std::vector<Value> values;
            for (const QVariant &c : r.data[QStringLiteral("children")].toList()) {
                const QVariantMap map = c.toMap();
                const bool expandable = map[QStringLiteral("numchild")].toInt() > 0;
                values.push_back({map[QStringLiteral("exp")].toString(), map[QStringLiteral("type")].toString(),
                                  expandable && !map[QStringLiteral("type")].toString().endsWith(QLatin1Char('*'))
                                      ? QString() : map[QStringLiteral("value")].toString(),
                                  expandable ? map[QStringLiteral("name")].toString() : QString(), expandable});
            }
            then(std::move(values));
        });
    };
    if (!handle.startsWith(QLatin1Char('='))) {
        list(handle);
        return;
    }
    // A local that was not opened before: GDB wants an object for it first.
    send(QStringLiteral("-var-create --thread 1 --frame %1 - * %2").arg(m_frame).arg(handle.mid(1)),
         [this, list, epoch = m_epoch](const MiRecord &r) {
        const QString object = r.data[QStringLiteral("name")].toString();
        if (object.isEmpty())
            return;
        if (epoch != m_epoch) {
            send(QStringLiteral("-var-delete ") + object);
            return;
        }
        m_handles << object;
        list(object);
    });
}

void GdbSession::evaluate(const QString &expression, std::function<void(QString)> then)
{
    if (m_state != State::Halted)
        return;
    send(QStringLiteral("-data-evaluate-expression --thread 1 --frame %1 %2").arg(m_frame).arg(miQuote(expression)),
         [this, then = std::move(then), epoch = m_epoch](const MiRecord &r) {
        if (epoch == m_epoch && r.name == QLatin1String("done"))
            then(r.data[QStringLiteral("value")].toString());
    });
}

void GdbSession::execute(const QString &command)
{
    if (m_state != State::Halted || m_pausing)
        return;
    send(command, [this](const MiRecord &r) {
        if (r.name != QLatin1String("error"))
            return;
        emit message(r.data[QStringLiteral("msg")].toString());
        if (m_state == State::Running) {
            setState(State::Halted);
            refresh();
        }
    });
    setState(State::Running); // from here on GDB takes no other command
}

void GdbSession::resume() { execute(QStringLiteral("-exec-continue")); }
void GdbSession::stepOver() { execute(QStringLiteral("-exec-next")); }
void GdbSession::stepInto() { execute(QStringLiteral("-exec-step")); }
void GdbSession::stepInstruction() { execute(QStringLiteral("-exec-step-instruction")); }

void GdbSession::stepOut()
{
    if (m_frames.size() == 1) {
        emit message(tr("There is no caller to step out to."));
        return;
    }
    execute(QStringLiteral("-exec-finish --thread 1 --frame %1").arg(m_frame));
}

void GdbSession::interrupt()
{
    m_pausing = false; // if a pause was under way, it is for real now
    if (m_state == State::Running)
        send(QStringLiteral("-exec-interrupt"));
}

void GdbSession::reset(bool halt)
{
    whileHalted([this, halt] {
        send(QStringLiteral("-interpreter-exec console \"monitor reset halt\""), [this](const MiRecord &r) {
            if (r.name == QLatin1String("error"))
                emit message(r.data[QStringLiteral("msg")].toString());
        });
        // GDB does not expect the registers to change behind its back.
        send(QStringLiteral("-interpreter-exec console \"maintenance flush register-cache\""));
        if (m_pausing) {
            if (halt) {
                m_pausing = false;
                refresh();
            }
        } else if (halt) {
            refresh();
        } else {
            resume();
        }
    });
}

void GdbSession::whileHalted(std::function<void()> f)
{
    if (m_state != State::Running && m_state != State::Connecting) {
        f();
        return;
    }
    m_whenHalted.push_back(std::move(f));
    if (m_state == State::Running && !m_pausing) {
        m_pausing = true;
        send(QStringLiteral("-exec-interrupt"));
    }
}

void GdbSession::updateBreakpoint(const QVariantMap &b)
{
    const int number = b[QStringLiteral("number")].toInt();
    const auto it = std::find_if(m_breakpoints.begin(), m_breakpoints.end(), [&](const auto &x) { return x.number == number; });
    if (it == m_breakpoints.end())
        return; // one of GDB's own, or just removed
    it->hits = b[QStringLiteral("times")].toInt();
    it->condition = b[QStringLiteral("cond")].toString();
    it->enabled = b[QStringLiteral("enabled")].toString() != QLatin1String("n");
    emit breakpointsChanged();
}

void GdbSession::addBreakpoint(const QString &file, int line, const QString &condition, bool enabled)
{
    whileHalted([=, this] {
        QString command = QStringLiteral("-break-insert ");
        if (!condition.isEmpty())
            command += QStringLiteral("-c %1 ").arg(miQuote(condition));
        if (!enabled)
            command += QStringLiteral("-d ");
        send(command + miQuote(QStringLiteral("%1:%2").arg(file).arg(line)), [=, this](const MiRecord &r) {
            if (r.name == QLatin1String("error")) {
                emit message(r.data[QStringLiteral("msg")].toString());
                return;
            }
            const QVariantMap b = r.data[QStringLiteral("bkpt")].toMap();
            // With code in several places, the details are in the locations.
            const QVariantMap at = b.contains(QStringLiteral("line")) ? b
                                 : b[QStringLiteral("locations")].toList().value(0).toMap();
            Breakpoint added;
            added.number = b[QStringLiteral("number")].toInt();
            added.file = file;
            added.line = at.contains(QStringLiteral("line")) ? at[QStringLiteral("line")].toInt() : line; // may have moved
            added.condition = condition;
            added.enabled = enabled;
            const bool twice = std::any_of(m_breakpoints.begin(), m_breakpoints.end(),
                                           [&](const auto &x) { return x.file == file && x.line == added.line; });
            if (twice) {
                removeBreakpoint(added.number);
                return;
            }
            m_breakpoints.push_back(added);
            emit breakpointsChanged();
        });
    });
}

void GdbSession::removeBreakpoint(int number)
{
    std::erase_if(m_breakpoints, [&](const auto &b) { return b.number == number; });
    emit breakpointsChanged();
    whileHalted([this, number] { send(QStringLiteral("-break-delete %1").arg(number)); });
}

void GdbSession::setCondition(int number, const QString &condition)
{
    whileHalted([=, this] {
        send(QStringLiteral("-break-condition %1 %2").arg(number).arg(condition), [=, this](const MiRecord &r) {
            if (r.name == QLatin1String("error")) {
                emit message(r.data[QStringLiteral("msg")].toString());
                return;
            }
            for (auto &b : m_breakpoints)
                if (b.number == number)
                    b.condition = condition;
            emit breakpointsChanged();
        });
    });
}

void GdbSession::setEnabled(int number, bool enabled)
{
    for (auto &b : m_breakpoints)
        if (b.number == number)
            b.enabled = enabled;
    emit breakpointsChanged();
    whileHalted([=, this] {
        send((enabled ? QStringLiteral("-break-enable %1") : QStringLiteral("-break-disable %1")).arg(number));
    });
}

void GdbSession::codeLines(const QString &file, std::function<void(QSet<int>)> then)
{
    // Unlike most commands, this one also works while the core runs.
    send(QStringLiteral("-symbol-list-lines ") + miQuote(file), [then = std::move(then)](const MiRecord &r) {
        QSet<int> lines;
        for (const QVariant &l : r.data[QStringLiteral("lines")].toList())
            lines << l.toMap()[QStringLiteral("line")].toInt();
        lines.remove(0);
        then(lines);
    });
}
