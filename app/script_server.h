// Lets a script on this computer control the window: see docs/scripting.md. One at a time.
#pragma once
#include "app/script_host.h"

#include <QLocalServer>
#include <functional>

class QLocalSocket;

class ScriptServer : public QObject {
    Q_OBJECT
public:
    // What scripts do to `window` is done in the thread of this object.
    explicit ScriptServer(ScriptWindow &window, QObject *parent = nullptr);
    ~ScriptServer() override; // the script gets no further

    // Only for programs of this user. Throws if that does not work, such as when another window has it.
    void listen();
    // Also ends the script that is connected.
    void close();
    bool listening() const { return m_server.isListening(); }
    QString address() const { return m_server.fullServerName(); }
    bool connected() const { return m_session != nullptr; }

    static QString defaultName();

signals:
    void connectedChanged(bool on);

private:
    void accept();
    void begin(QLocalSocket *socket);
    void refuse(QLocalSocket *socket);
    void finished();

    struct Session;
    ScriptWindow &m_window;
    QLocalServer m_server;
    std::unique_ptr<Session> m_session;
    QLocalSocket *m_next = nullptr; // waits a moment for the one before to be through
};
