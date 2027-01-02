#include "app/gdb_session.h"

#include <QFile>
#include <QRegularExpression>
#include <memory>
#include <QFileInfo>
#include <QSet>
#include <QDir>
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

QString GdbSession::findGdb(bool riscv)
{
    if (riscv) {
        const QStringList names{QStringLiteral("riscv-none-elf-gdb"), QStringLiteral("riscv32-unknown-elf-gdb"), QStringLiteral("riscv64-unknown-elf-gdb"), QStringLiteral("riscv32-elf-gdb"),
                                QStringLiteral("riscv64-elf-gdb"), QStringLiteral("gdb-multiarch")};
        for (const QString &name : names)
            if (const QString path = QStandardPaths::findExecutable(name); !path.isEmpty())
                return path;
        // Where xPack's compiler and the Pico extension of VS Code put them.
        QStringList folders;
        for (const char *place : {"/.local/xpack", "/AppData/Roaming/xPacks/@xpack-dev-tools/riscv-none-elf-gcc", "/.pico-sdk/toolchain"}) {
            const QDir folder(QDir::homePath() + QLatin1String(place));
            for (const QString &version : folder.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed))
                folders << folder.filePath(version + QStringLiteral("/bin")) << folder.filePath(version + QStringLiteral("/.content/bin"));
        }
        for (const QString &name : names)
            if (const QString path = QStandardPaths::findExecutable(name, folders); !path.isEmpty() && !folders.isEmpty())
                return path;
#ifdef Q_OS_LINUX
        return QStandardPaths::findExecutable(QStringLiteral("gdb")); // Arch's knows all of them, others say so when it starts
#else
        return {};
#endif
    }
    for (const char *name : {"arm-none-eabi-gdb", "gdb-multiarch"})
        if (const QString path = QStandardPaths::findExecutable(QLatin1String(name)); !path.isEmpty())
            return path;
#ifdef Q_OS_WIN
    // Arm's installer does not add it to the path by itself.
    for (const char *variable : {"ProgramFiles", "ProgramFiles(x86)"})
        for (const char *vendor : {"/Arm GNU Toolchain arm-none-eabi", "/Arm", "/GNU Arm Embedded Toolchain"}) {
            const QDir folder(qEnvironmentVariable(variable) + QLatin1String(vendor));
            for (const QString &version : folder.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed))
                if (const QString path = folder.filePath(version + QStringLiteral("/bin/arm-none-eabi-gdb.exe")); QFile::exists(path))
                    return path;
        }
#endif
    return {};
}

void GdbSession::start(const QString &gdb, const std::vector<ProgramFile> &programs)
{
    quit();
    m_copies.reset();
    // -nx: somebody's .gdbinit could change how GDB answers.
    m_process.start(gdb, {QStringLiteral("-nx"), QStringLiteral("-q"), QStringLiteral("--interpreter=mi3")});
    setState(State::Offline);
    // Our server listens before GDB is told of it. If it has gone, a retry would block GDB for 15 s.
    for (const char *setting : {"mi-async on", "confirm off", "pagination off", "print elements 64",
                                "backtrace limit 64", "style enabled off", "remotetimeout 5",
                                "tcp auto-retry off"})
        send(QStringLiteral("-gdb-set ") + QLatin1String(setting));
    m_canLogValues = true;
    send(QStringLiteral("-interpreter-exec console ") + miQuote(QStringLiteral("printf \"%V\\n\", 1")),
         [this](const MiRecord &r) { m_canLogValues = r.name != QLatin1String("error"); });
    m_programs = programs;
    for (size_t i = 0; i < programs.size(); i++)
        addProgram(programs[i].elf, i == 0);
    listSources();
}

// GDB for Windows can fail to read a file on a network share ("file truncated"), and folders of
// WSL are such shares. So it gets a copy of that.
QString GdbSession::forGdb(const QString &elf)
{
    if (!QDir::fromNativeSeparators(elf).startsWith(QStringLiteral("//")))
        return elf;
    if (!m_copies)
        m_copies = std::make_unique<QTemporaryDir>();
    const QString folder = m_copies->filePath(QString::number(++m_copied)); // GDB may still have the last one open
    const QString copy = folder + QLatin1Char('/') + QFileInfo(elf).fileName();
    if (m_copies->isValid() && QDir().mkpath(folder) && QFile::copy(elf, copy))
        return copy;
    emit message(tr("Could not make a local copy of %1 for GDB").arg(elf));
    return elf;
}

void GdbSession::addProgram(const QString &path, bool first)
{
    const QString elf = forGdb(path);
    const QString command = first ? QStringLiteral("-file-exec-and-symbols ") + miQuote(elf)
                                  : QStringLiteral("-interpreter-exec console ") + miQuote(QStringLiteral("add-symbol-file ") + miQuote(elf));
    send(command, [this](const MiRecord &r) {
        if (r.name == QLatin1String("error"))
            emit message(r.data[QStringLiteral("msg")].toString());
    });
}

void GdbSession::setPrograms(const std::vector<ProgramFile> &programs)
{
    if (programs == m_programs || programs.empty() || m_state == State::Off)
        return;
    whileHalted([this, programs] {
        const auto old = std::exchange(m_programs, programs);
        const auto among = [](const std::vector<ProgramFile> &all, const ProgramFile &p) {
            return std::find(all.begin() + 1, all.end(), p) != all.end();
        };
        for (size_t i = 1; i < old.size(); i++)
            if (!among(programs, old[i]))
                send(QStringLiteral("-interpreter-exec console \"remove-symbol-file -a %1\"").arg(old[i].address));
        if (old[0] != programs[0])
            addProgram(programs[0].elf, true);
        for (size_t i = 1; i < programs.size(); i++)
            if (!among(old, programs[i]))
                addProgram(programs[i].elf, false);
        m_isListed = false;
        listSources();
        if (m_state == State::Halted && !m_pausing) // the same place may have a name now
            refresh();
    });
}

void GdbSession::listSources()
{
    m_taskEnd = 0;
    send(QStringLiteral("-data-evaluate-expression \"(unsigned long)&prvTaskExitError\""), [this](const MiRecord &r) {
        m_taskEnd = r.data[QStringLiteral("value")].toString().toUInt() & ~1u; // 0 if there is none
    });
    send(QStringLiteral("-file-list-exec-source-files"), [this](const MiRecord &r) {
        QSet<QString> files; // as in the ELF
        for (const QVariant &f : r.data[QStringLiteral("files")].toList()) {
            const QString path = f.toMap()[QStringLiteral("fullname")].toString();
            if (!path.isEmpty())
                files << path;
        }
        m_listed = QStringList(files.begin(), files.end());
        m_listed.sort();
        findSources();
        m_isListed = true;
        for (const auto &then : std::exchange(m_whenListed, {}))
            then();
    });
}

// Names of files cannot be translated for GDB before it has listed them.
void GdbSession::whenListed(std::function<void()> then)
{
    if (m_isListed || m_state == State::Off)
        then();
    else
        m_whenListed.push_back(std::move(then));
}

QString GdbSession::localName(const QString &inElf)
{
    if (inElf.isEmpty())
        return inElf;
    auto &local = m_files[inElf];
    if (local.isEmpty()) {
        local = m_paths.local(inElf);
        if (!m_names.contains(local))
            m_names[local] = inElf;
    }
    return local;
}

void GdbSession::findSources()
{
    QSet<QString> files;
    for (const QString &file : std::as_const(m_listed))
        files << localName(file);
    m_sources = QStringList(files.begin(), files.end());
    m_sources.sort();
    emit sourcesChanged();
}

void GdbSession::setPaths(const PathMap &paths)
{
    m_paths = paths;
    const auto names = std::exchange(m_names, {});
    m_files.clear();
    if (!m_isListed)
        return;
    findSources();
    for (auto &b : m_breakpoints)
        b.file = localName(names.value(b.file, b.file));
    for (auto &f : m_frames)
        f.file = localName(names.value(f.file, f.file));
    emit breakpointsChanged();
    if (!m_frames.empty())
        emit framesChanged();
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
    m_pausing = m_goingOn = false;
    m_frames.clear();
    m_locals.clear();
    m_handles.clear();
    m_breakpoints.clear();
    m_sources.clear();
    m_listed.clear();
    m_files.clear();
    m_names.clear();
    m_isListed = false;
    m_whenListed.clear();
    m_epoch++;
    m_task.clear();
    m_line.clear();
    m_logs.clear();
    m_stale = 0;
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
    if (m_quitting) // whoever listens may be gone already
        return;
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
            const Reply reply = *it;
            if (r.name == QLatin1String("running")) { // an error may still follow
                if (m_runToken != r.token)
                    m_replies.remove(m_runToken);
                m_runToken = r.token;
            } else {
                m_replies.erase(it);
            }
            reply(r);
        }
        m_notes.clear();
        break;
    case MiRecord::Kind::Log:
        m_notes += r.text;
        if (m_state == State::Running && m_line.startsWith(QLatin1Char('\a')))
            logFailed(r.text.trimmed());
        break;
    case MiRecord::Kind::Console: readConsole(r.text); break;
    case MiRecord::Kind::Exec:
        if (r.name == QLatin1String("running") && m_state == State::Halted) {
            setState(State::Running);
            m_goingOn = false;
            if (!m_whenHalted.empty()) // wanted when it was too late
                pause();
        }
        else if (r.name == QLatin1String("stopped"))
            stopped(r.data);
        break;
    case MiRecord::Kind::Notify:
        if (r.name == QLatin1String("breakpoint-modified"))
            updateBreakpoint(r.data[QStringLiteral("bkpt")].toMap());
        else if (r.name == QLatin1String("breakpoint-deleted")) { // such as one for a local variable that is gone
            const int number = r.data[QStringLiteral("id")].toInt();
            if (std::erase_if(m_breakpoints, [&](const auto &b) { return b.number == number; }) > 0)
                emit breakpointsChanged();
        }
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
        m_task.clear();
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
    frame.file = localName(f[QStringLiteral("fullname")].toString());
    frame.line = f[QStringLiteral("line")].toInt();
    return frame;
}

void GdbSession::connectTarget(quint16 port, bool thenContinue, bool faulted)
{
    if (m_state != State::Offline)
        return;
    setState(State::Connecting);
    m_pausing = thenContinue;
    m_faultedBefore = faulted;
    send(QStringLiteral("-target-select remote 127.0.0.1:%1").arg(port), [this](const MiRecord &r) {
        if (m_stale > 0) {
            m_stale--;
            return;
        }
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
    m_stale += m_state == State::Connecting;
    m_pausing = m_goingOn = false;
    m_whenHalted.clear();
    send(QStringLiteral("-target-disconnect"));
    setState(State::Offline);
}

void GdbSession::stopped(const QVariantMap &data)
{
    if (m_state == State::Off || m_state == State::Offline || m_stale > 0)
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
    m_goingOn = false;
    m_pausing = ours; // keeps the views as they are for that moment
    setState(State::Halted);
    for (const auto &f : std::exchange(m_whenHalted, {}))
        f();
    if (ours) {
        // Its reply comes after those of everything that was just sent.
        resumeOurs();
        return;
    }
    m_reason = reason;
    m_stopNumber = data[QStringLiteral("bkptno")].toInt();
    m_stopDetail.clear();
    m_faulted = std::exchange(m_faultedBefore, false) || data[QStringLiteral("signal-name")].toString() == QLatin1String("SIGSEGV");
    for (const char *key : {"wpt", "hw-rwpt", "hw-awpt"})
        if (const auto w = data[QLatin1String(key)].toMap(); !w.isEmpty()) {
            const auto value = data[QStringLiteral("value")].toMap();
            const QString name = w[QStringLiteral("exp")].toString(), old = value[QStringLiteral("old")].toString(),
                          now = value.contains(QStringLiteral("new")) ? value[QStringLiteral("new")].toString()
                                                                       : value[QStringLiteral("value")].toString();
            m_stopNumber = w[QStringLiteral("number")].toInt();
            m_stopDetail = old.isEmpty() ? tr("%1 was used, and is %2").arg(name, now) : tr("%1 changed from %2 to %3").arg(name, old, now);
        }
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
        // Nothing called a task: it has a return address of 0, or that of a function that complains.
        const auto end = std::find_if(m_frames.begin(), m_frames.end(), [this](const Frame &f) { return !f.address || (m_taskEnd && f.address == m_taskEnd); });
        if (end != m_frames.begin()) // not if it really is there
            m_frames.erase(end, m_frames.end());
        if (m_task.isEmpty() || m_frames.size() < 2)
            return showFrames();
        // FreeRTOS's RISC-V port starts the first task by returning to it, so that one seems to have been called from its own start. Not if there is a call before it.
        const uint32_t from = m_frames.back().address;
        send(QStringLiteral("-data-evaluate-expression \"(unsigned long)&'%1' == %2 && (*(unsigned short *)%3 & 0xfff) != 0xe7 && (*(unsigned short *)%3 & 0xfff) != 0xef && "
                            "(*(unsigned short *)%4 & 0xe003) != 0x2001 && (*(unsigned short *)%4 & 0xf07f) != 0x9002\"")
                 .arg(m_frames[m_frames.size() - 2].function).arg(from).arg(from - 4).arg(from - 2),
             [this, epoch](const MiRecord &called) {
            if (epoch != m_epoch)
                return;
            if (called.data[QStringLiteral("value")].toString() == QLatin1String("1"))
                m_frames.pop_back();
            showFrames();
        });
    });
    readLocals();
}

// Chooses one of them to begin with.
void GdbSession::showFrames()
{
    // The handler says little. Show the code that went wrong, which is below the exception.
    if (!m_task.isEmpty() && m_frames.size() > 1) {
        if ((m_frame = firstOwnFrame()) > 0) {
            m_epoch++;
            readLocals();
        }
    } else if (m_faulted && std::none_of(m_frames.begin(), m_frames.end(), [](const Frame &f) { return f.function == QLatin1String("<signal handler called>"); })) {
        // A RISC-V core halts where it went wrong. Or nowhere, or in what programs call on purpose to end.
        static const QStringList ends{"panic_abort", "esp_system_abort", "abort", "__assert_func", "__assert"};
        size_t i = 0;
        while (i < m_frames.size() && (m_frames[i].file.isEmpty() || ends.contains(m_frames[i].function)))
            i++;
        if (i > 0 && i < m_frames.size()) {
            m_frame = int(i);
            m_epoch++;
            readLocals();
        }
    } else if (m_faulted)
        for (size_t i = 0; i + 1 < m_frames.size(); i++)
            if (m_frames[i].function == QLatin1String("<signal handler called>")) {
                while (++i < m_frames.size() && m_frames[i].file.isEmpty()) { } // it may have jumped into nowhere
                if (i < m_frames.size()) {
                    m_frame = int(i);
                    m_epoch++;
                    readLocals();
                }
                break;
            }
    emit framesChanged();
}

// A waiting task is always somewhere inside the kernel. What called that is of more interest.
int GdbSession::firstOwnFrame() const
{
    // By a file of FreeRTOS, ThreadX, RTX5 or Zephyr, and how many folders up from it the kernel begins.
    static constexpr std::pair<const char *, int> files[] = {{"/tasks.c", 1}, {"/common/src/tx_thread_create.c", 3}, {"/Source/rtx_thread.c", 2}, {"/kernel/thread.c", 2}};
    QString kernel;
    for (const QString &s : m_sources)
        for (const auto &[file, up] : files)
            if (s.endsWith(QLatin1String(file)))
                kernel = s.section(QLatin1Char('/'), 0, -1 - up) + QLatin1Char('/');
    // CMSIS-RTOS2 on top of another kernel, wherever that is.
    const auto between = [](const QString &file) { return file.endsWith(QLatin1String("/cmsis_os2.c")) || file.endsWith(QLatin1String("/cmsis_os.c")); };
    if (!kernel.isEmpty())
        for (size_t i = 0; i < m_frames.size(); i++)
            // Zephyr also generates some of its functions, next to the program. And kernels use those of CMSIS.
            if (const QString &f = m_frames[i].file; !f.isEmpty() && !between(f) && (!f.startsWith(kernel) || f.startsWith(kernel + QLatin1String("samples/"))) && !f.contains(QLatin1String("/include/generated/")) && !f.contains(QLatin1String("/CMSIS/Core/Include/")))
                return int(i);
    return 0;
}

void GdbSession::showTask(const QString &name, const probe::SavedContext &saved)
{
    if (m_state != State::Halted || m_pausing)
        return;
    send(QStringLiteral("-interpreter-exec console \"monitor registers at %1\"").arg(QString::fromStdString(toText(saved))),
         [this, name, epoch = m_epoch](const MiRecord &r) {
        if (epoch != m_epoch)
            return; // something else happened meanwhile, and undoes it too
        if (r.name == QLatin1String("error")) {
            emit message(tr("The registers of %1 could not be found on its stack").arg(name));
            showCore();
            return;
        }
        m_task = name;
        send(QStringLiteral("-interpreter-exec console \"maintenance flush register-cache\""));
        refresh();
    });
}

void GdbSession::showCore()
{
    if (m_state != State::Halted || m_task.isEmpty())
        return;
    leaveTask();
    refresh();
}

void GdbSession::lookAgain()
{
    if (m_state != State::Halted || m_pausing)
        return;
    leaveTask();
    m_reason.clear();
    m_stopDetail.clear();
    m_stopNumber = 0;
    m_faulted = false;
    send(QStringLiteral("-interpreter-exec console \"maintenance flush register-cache\""));
    refresh();
}

// GDB must have the core's own registers back before that runs.
void GdbSession::leaveTask()
{
    if (m_task.isEmpty())
        return;
    m_task.clear();
    m_frame = 0;
    send(QStringLiteral("-interpreter-exec console \"monitor registers live\""));
    send(QStringLiteral("-interpreter-exec console \"maintenance flush register-cache\""));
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

void GdbSession::registers(std::function<void(std::vector<Register>)> then, int frame)
{
    if (m_state != State::Halted || m_pausing)
        return;
    // Which there are depends on the chip, and is only known once connected.
    send(QStringLiteral("-data-list-register-names"), [this, frame, then = std::move(then), epoch = m_epoch](const MiRecord &names) {
        if (epoch != m_epoch)
            return;
        // S registers show what is in the D registers in a more useful way.
        static const QRegularExpression wanted(QStringLiteral("^(r\\d+|sp|lr|pc|xpsr|msp|psp|primask|basepri|faultmask|control|s\\d+|fpscr|ra|gp|tp|fp|[at]\\d|mstatus|mcause|mepc|mtval|mtvec|mie|mip|mscratch)$"));
        QStringList all, numbers;
        for (const QVariant &n : names.data[QStringLiteral("register-names")].toList()) {
            if (wanted.match(n.toString()).hasMatch())
                numbers << QString::number(all.size());
            all << n.toString();
        }
        const QString ask = QStringLiteral("-data-list-register-values --thread 1 --frame %1 --skip-unavailable %2 %3").arg(frame < 0 ? m_frame : frame);
        const auto values = std::make_shared<QHash<int, QString>>();
        const auto read = [](const MiRecord &r, QHash<int, QString> &to) {
            for (const QVariant &v : r.data[QStringLiteral("register-values")].toList())
                to[v.toMap()[QStringLiteral("number")].toInt()] = v.toMap()[QStringLiteral("value")].toString();
        };
        send(ask.arg(QStringLiteral("x"), numbers.join(QLatin1Char(' '))), [read, values](const MiRecord &r) { read(r, *values); });
        send(ask.arg(QStringLiteral("N"), numbers.join(QLatin1Char(' '))), [=, this](const MiRecord &r) {
            if (epoch != m_epoch)
                return;
            QHash<int, QString> natural;
            read(r, natural);
            std::vector<Register> list;
            for (const QString &n : numbers) {
                const int i = n.toInt();
                if (!values->contains(i))
                    continue;
                Register reg{all[i], values->value(i), {}};
                if (reg.name.startsWith(QLatin1Char('s')) && reg.name != QLatin1String("sp")) {
                    reg.value = natural.value(i);
                } else {
                    static const QRegularExpression symbol(QStringLiteral("<(.+)>"));
                    reg.symbol = symbol.match(natural.value(i)).captured(1);
                    bool ok = false;
                    const uint32_t v = reg.value.toUInt(&ok, 0);
                    if (ok)
                        reg.value = QStringLiteral("0x%1").arg(v, reg.name.endsWith(QLatin1String("mask")) || reg.name == QLatin1String("basepri") || reg.name == QLatin1String("control") ? 2 : 8, 16, QLatin1Char('0'));
                }
                list.push_back(std::move(reg));
            }
            // GDB puts the S registers last, after its own numbering.
            std::stable_partition(list.begin(), list.end(), [](const Register &x) { return x.name == QLatin1String("sp") || !x.name.startsWith(QLatin1Char('s')); });
            then(std::move(list));
        });
    });
}

void GdbSession::setRegister(const QString &name, const QString &value)
{
    if (m_state != State::Halted || m_pausing || !m_task.isEmpty() || m_frame != 0)
        return;
    send(QStringLiteral("-data-evaluate-expression --thread 1 --frame 0 ") + miQuote(QStringLiteral("$%1 = (%2)").arg(name, value)), [this, epoch = m_epoch](const MiRecord &r) {
        if (r.name == QLatin1String("error"))
            emit message(r.data[QStringLiteral("msg")].toString());
        else if (epoch == m_epoch)
            refresh(); // it may be somewhere else now
    });
}

void GdbSession::disassemble(const QString &place, std::function<void(std::vector<CodeLine>, QString)> then)
{
    if ((m_state != State::Halted && m_state != State::Offline) || m_pausing)
        return;
    const auto instructions = [](const QVariant &list) {
        std::vector<Instruction> all;
        for (const QVariant &v : list.toList()) {
            const QVariantMap i = v.toMap();
            all.push_back({i[QStringLiteral("address")].toString().toUInt(nullptr, 0), i[QStringLiteral("func-name")].toString(),
                           i[QStringLiteral("inst")].toString(), i[QStringLiteral("opcodes")].toString(), i[QStringLiteral("offset")].toInt()});
        }
        return all;
    };
    send(QStringLiteral("-data-disassemble -a %1 -- 5").arg(miQuote(place)), [=, this](const MiRecord &r) {
        if (r.name != QLatin1String("error")) {
            std::vector<CodeLine> lines;
            for (const QVariant &v : r.data[QStringLiteral("asm_insns")].toList()) {
                const QVariantMap l = v.toMap();
                if (l.contains(QStringLiteral("address"))) // without debug info it is just the instructions
                    return then({{{}, 0, instructions(r.data[QStringLiteral("asm_insns")])}}, {});
                lines.push_back({localName(l[QStringLiteral("fullname")].toString()), l[QStringLiteral("line")].toInt(), instructions(l[QStringLiteral("line_asm_insn")])});
            }
            return then(std::move(lines), {});
        }
        bool isNumber = false;
        const uint32_t address = place.toUInt(&isNumber, 0) & ~1u;
        if (!isNumber)
            return then({}, r.data[QStringLiteral("msg")].toString());
        send(QStringLiteral("-data-disassemble -s %1 -e %2 -- 2").arg(address).arg(uint64_t(address) + 64), [=](const MiRecord &raw) {
            auto all = instructions(raw.data[QStringLiteral("asm_insns")]);
            if (all.empty())
                return then({}, raw.data[QStringLiteral("msg")].toString());
            then({{{}, 0, std::move(all)}}, {});
        });
    });
}

void GdbSession::execute(const QString &command)
{
    if (m_state != State::Halted || m_pausing)
        return;
    leaveTask();
    send(command, [this, command](const MiRecord &r) {
        if (r.name != QLatin1String("error"))
            return;
        const bool dropped = dropRefused(r);
        if (!dropped)
            emit message(r.data[QStringLiteral("msg")].toString());
        if (m_state == State::Running) {
            setState(State::Halted);
            dropped ? execute(command) : refresh();
        }
    });
    setState(State::Running); // from here on GDB takes no other command
}

// Lets the core go on after halting it for a moment.
void GdbSession::resumeOurs()
{
    m_goingOn = true;
    send(QStringLiteral("-exec-continue"), [this](const MiRecord &r) {
        if (r.name == QLatin1String("error"))
            m_goingOn = false;
        if (r.name == QLatin1String("error") && dropRefused(r)) {
            resumeOurs();
            return;
        }
        m_pausing = false;
        if (r.name == QLatin1String("error")) {
            emit message(r.data[QStringLiteral("msg")].toString());
            setState(State::Halted);
            for (const auto &f : std::exchange(m_whenHalted, {}))
                f();
            refresh();
        }
    });
}

void GdbSession::pause()
{
    if (m_state != State::Running || m_pausing)
        return;
    m_pausing = true;
    send(QStringLiteral("-exec-interrupt"));
}

bool GdbSession::dropRefused(const MiRecord &error)
{
    // "Could not insert hardware watchpoint 5." or "Cannot insert hardware breakpoint 5."
    static const QRegularExpression refused(QStringLiteral("insert (?:hardware )?(?:break|watch)point (\\d+)"));
    QStringList names; // the details come before the error itself
    for (auto it = refused.globalMatch(m_notes + error.data[QStringLiteral("msg")].toString()); it.hasNext();) {
        const int number = it.next().captured(1).toInt();
        for (auto &b : m_breakpoints)
            if (b.number == number && b.enabled) {
                b.enabled = false;
                names << (b.expression.isEmpty() ? QStringLiteral("%1:%2").arg(QFileInfo(b.file).fileName()).arg(b.line) : b.expression);
                send(QStringLiteral("-break-disable %1").arg(number));
            }
    }
    if (names.isEmpty())
        return false;
    emit breakpointsChanged();
    emit message(tr("The chip has no room for the breakpoint on %1, so it is switched off").arg(names.join(QStringLiteral(", "))));
    return true;
}

void GdbSession::resume() { execute(QStringLiteral("-exec-continue")); }
void GdbSession::stepOver() { execute(QStringLiteral("-exec-next")); }
void GdbSession::stepInto() { execute(QStringLiteral("-exec-step")); }
void GdbSession::stepInstruction() { execute(QStringLiteral("-exec-step-instruction")); }

void GdbSession::stepOut()
{
    if (m_task.isEmpty() && m_frames.size() == 1) {
        emit message(tr("There is no caller to step out to."));
        return;
    }
    execute(QStringLiteral("-exec-finish --thread 1 --frame %1").arg(m_task.isEmpty() ? m_frame : 0));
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
        leaveTask();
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
    if (m_state != State::Running && m_state != State::Connecting && !m_goingOn) {
        f();
        return;
    }
    m_whenHalted.push_back(std::move(f));
    pause();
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

void GdbSession::addBreakpoint(const QString &file, int line)
{
    Breakpoint b;
    b.file = file;
    b.line = line;
    addBreakpoint(b);
}

std::optional<GdbSession::LogFormat> GdbSession::logFormat(const QString &log)
{
    LogFormat f{{QString()}, {}};
    for (qsizetype i = 0; i < log.size(); i++) {
        const QChar c = log[i];
        if ((c == QLatin1Char('{') || c == QLatin1Char('}')) && i + 1 < log.size() && log[i + 1] == c) {
            f.texts.last() += c;
            i++;
        } else if (c == QLatin1Char('{')) {
            const auto end = log.indexOf(QLatin1Char('}'), i);
            const QString expression = end < 0 ? QString() : log.mid(i + 1, end - i - 1).trimmed();
            if (expression.isEmpty() || expression.contains(QLatin1Char('{')))
                return std::nullopt;
            f.expressions << expression;
            f.texts << QString();
            i = end;
        } else if (c == QLatin1Char('}')) {
            return std::nullopt;
        } else {
            f.texts.last() += c;
        }
    }
    return f;
}

// GDB only prints the values, with a bell before each, as its printf does not take all characters.
void GdbSession::readConsole(const QString &text)
{
    m_line += text; // may come in pieces
    for (qsizetype end; (end = m_line.indexOf(QLatin1Char('\n'))) >= 0; m_line.remove(0, end + 1)) {
        const auto start = m_line.indexOf(QLatin1Char('\a'));
        if (start < 0 || start > end)
            continue;
        const auto parts = m_line.mid(start + 1, end - start - 1).split(QLatin1Char('\a'));
        const auto f = m_logs.constFind(parts[0].toInt());
        if (f == m_logs.constEnd() || parts.size() != f->texts.size())
            continue;
        QString all = f->texts[0];
        for (qsizetype i = 1; i < parts.size(); i++)
            all += parts[i] + f->texts[i];
        emit logged(all);
    }
}

// GDB could not read a value halfway through a message. It then forgets to let the core go on.
void GdbSession::logFailed(const QString &error)
{
    const auto f = m_logs.constFind(m_line.section(QLatin1Char('\a'), 1, 1).toInt());
    const auto missing = f == m_logs.constEnd() ? 0 : f->texts.size() - 1 - m_line.count(QLatin1Char('\a')) + 1;
    readConsole(QLatin1Char('<') + error + QLatin1Char('>') + QStringLiteral("\a?").repeated(std::max<qsizetype>(0, missing)) + QLatin1Char('\n'));
    send(QStringLiteral("-exec-continue"));
}

void GdbSession::setLog(int number, const QString &log)
{
    for (const auto &b : std::vector(m_breakpoints))
        if (b.number == number && b.log != log) {
            Breakpoint wanted = b;
            wanted.log = log;
            insert(wanted, number);
        }
}

void GdbSession::addBreakpoint(const Breakpoint &wanted) { insert(wanted, 0); }

void GdbSession::insert(const Breakpoint &wanted, int replaced)
{
    using Kind = Breakpoint::Kind;
    const auto same = [](const Breakpoint &a, const Breakpoint &b) {
        if (a.atInstruction() || b.atInstruction())
            return a.kind == b.kind && a.atInstruction() && b.atInstruction() && a.addresses == b.addresses;
        return a.kind == b.kind && a.file == b.file && a.line == b.line && (!a.file.isEmpty() || a.expression == b.expression);
    };
    const auto keep = [this, same, replaced](const Breakpoint &added) {
        if (replaced) {
            const auto old = std::find_if(m_breakpoints.begin(), m_breakpoints.end(), [&](const auto &x) { return x.number == replaced; });
            const bool there = old != m_breakpoints.end(); // or removed meanwhile
            if (there)
                *old = added;
            whileHalted([this, number = there ? replaced : added.number] { send(QStringLiteral("-break-delete %1").arg(number)); });
            return there;
        }
        if (std::any_of(m_breakpoints.begin(), m_breakpoints.end(), [&](const auto &x) { return same(x, added); })) {
            removeBreakpoint(added.number);
            return false;
        }
        m_breakpoints.push_back(added);
        return true;
    };
    const auto format = logFormat(wanted.log);
    if (!format || (!wanted.log.isEmpty() && wanted.kind != Kind::Code)) {
        emit message(!format ? tr("Each { in a message needs a } after an expression, such as {g_motor.speed}. Write {{ or }} for the character itself.")
                             : tr("Only breakpoints in code can log a message."));
        emit breakpointsChanged(); // back to the old one
        return;
    }
    whenListed([=, this] { whileHalted([=, this] {
        if (wanted.kind != Kind::Code) {
            const QString option = wanted.kind == Kind::Read ? QStringLiteral("-r ") : wanted.kind == Kind::Access ? QStringLiteral("-a ") : QString();
            send(QStringLiteral("-break-watch ") + option + miQuote(wanted.expression), [=, this](const MiRecord &r) {
                if (r.name == QLatin1String("error")) {
                    emit message(r.data[QStringLiteral("msg")].toString());
                    return;
                }
                Breakpoint added = wanted;
                added.condition.clear();
                added.hits = 0;
                for (const char *key : {"wpt", "hw-rwpt", "hw-awpt"})
                    if (r.data.contains(QLatin1String(key)))
                        added.number = r.data[QLatin1String(key)].toMap()[QStringLiteral("number")].toInt();
                if (!keep(added))
                    return;
                if (!wanted.enabled)
                    send(QStringLiteral("-break-disable %1").arg(added.number));
                if (!wanted.condition.isEmpty())
                    setCondition(added.number, wanted.condition);
                emit breakpointsChanged();
            });
            return;
        }
        const bool logs = !wanted.log.isEmpty(), checked = logs && !format->expressions.isEmpty();
        QString command = logs ? QStringLiteral("-dprintf-insert ") : QStringLiteral("-break-insert ");
        QString condition = wanted.condition;
        if (checked) {
            // GDB would only find a mistake on getting there, but checks a condition at once. The real one follows.
            condition = QLatin1Char('(') + format->expressions.join(QStringLiteral("),("));
            condition += wanted.condition.isEmpty() ? QStringLiteral("),1") : QStringLiteral("),(%1)").arg(wanted.condition);
            if (!m_canLogValues) {
                emit message(tr("Values in messages need GDB 13 or newer."));
                emit breakpointsChanged();
                return;
            }
        }
        if (!condition.isEmpty())
            command += QStringLiteral("-c %1 ").arg(miQuote(condition));
        if (!wanted.enabled)
            command += QStringLiteral("-d ");
        QString file = nameInElf(wanted.file);
        int line = wanted.line;
        // GDB does not understand NAME:LINE if the ELF has Windows paths.
        static const QRegularExpression fileAndLine(QStringLiteral("^(.+):(\\d+)$"));
        if (const auto m = fileAndLine.match(wanted.expression); m.hasMatch()) {
            const QString end = QLatin1Char('/') + PathMap::tidy(m.captured(1));
            for (const QString &path : std::as_const(m_listed))
                if (path.contains(QLatin1Char('\\')) && PathMap::tidy(path).endsWith(end, Qt::CaseInsensitive)) {
                    file = path;
                    line = m.captured(2).toInt();
                    break;
                }
        }
        const QString place = file.isEmpty() ? miQuote(wanted.expression)
                                             : QStringLiteral("--source %1 --line %2").arg(miQuote(file)).arg(line);
        if (logs) {
            m_logs[++m_lastLog] = *format;
            command += place + QLatin1Char(' ') + QStringLiteral("\"\\a%1%2\\n\"").arg(m_lastLog).arg(QStringLiteral("\\a%V").repeated(format->expressions.size()));
            for (const QString &e : format->expressions)
                command += QLatin1Char(' ') + miQuote(e);
        } else {
            command += place;
        }
        send(command, [=, this](const MiRecord &r) {
            if (r.name == QLatin1String("error")) {
                emit message(r.data[QStringLiteral("msg")].toString());
                emit breakpointsChanged(); // a typed change was refused
                return;
            }
            const QVariantMap b = r.data[QStringLiteral("bkpt")].toMap();
            const QVariantMap at = b.contains(QStringLiteral("line")) ? b
                                 : b[QStringLiteral("locations")].toList().value(0).toMap();
            Breakpoint added = wanted;
            added.number = b[QStringLiteral("number")].toInt();
            if (checked)
                whileHalted([this, number = added.number, wanted] { send(QStringLiteral("-break-condition %1 %2").arg(number).arg(wanted.condition)); });
            added.hits = 0;
            added.function = at[QStringLiteral("func")].toString();
            added.addresses.clear();
            QVariantList places = b[QStringLiteral("locations")].toList();
            places << b;
            for (const QVariant &p : places) {
                bool ok = false;
                if (const quint32 address = p.toMap()[QStringLiteral("addr")].toString().toUInt(&ok, 0); ok)
                    added.addresses << address;
            }
            if (at.contains(QStringLiteral("line")))
                added.line = at[QStringLiteral("line")].toInt(); // may have moved
            if (!wanted.expression.isEmpty())
                added.file = localName(at[QStringLiteral("fullname")].toString());
            if (keep(added))
                emit breakpointsChanged();
        });
    }); });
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
                emit breakpointsChanged(); // back to the old one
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
    whenListed([=, this] {
    // Unlike most commands, this one also works while the core runs.
    send(QStringLiteral("-symbol-list-lines ") + miQuote(nameInElf(file)), [then](const MiRecord &r) {
        QSet<int> lines;
        for (const QVariant &l : r.data[QStringLiteral("lines")].toList())
            lines << l.toMap()[QStringLiteral("line")].toInt();
        lines.remove(0);
        then(lines);
    });
    });
}
