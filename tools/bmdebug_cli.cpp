// Does what a script asks: one JSON request per line on the input, one answer per line on the
// output. python/bmdebug.py starts it. See docs/scripting.md.
#include "app/script_host.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <csignal>
#endif

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // The window's, for the chips that were chosen there.
    QCoreApplication::setApplicationName(QStringLiteral("bmdebug"));
    QCoreApplication::setOrganizationName(QStringLiteral("bmdebug"));
    if (argc > 1) {
        std::puts("Carries out requests of scripts, given as lines of JSON. Not for use by hand:\nimport python/bmdebug.py in a Python script. See docs/scripting.md.");
        return argc == 2 && std::string(argv[1]) == "--help" ? 0 : 2;
    }
    // Ctrl+C is for the script, which then closes the input.
#ifdef _WIN32
    SetConsoleCtrlHandler(nullptr, TRUE);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#else
    std::signal(SIGINT, SIG_IGN);
    std::signal(SIGPIPE, SIG_IGN);
#endif

    std::atomic<bool> gone = false;
    std::mutex mutex;
    std::condition_variable news;
    std::deque<std::string> lines;
    std::thread reader([&] {
        for (std::string line; std::getline(std::cin, line);) {
            const std::lock_guard lock(mutex);
            lines.push_back(std::move(line));
            news.notify_one();
        }
        gone = true; // the script has ended, in whatever way
        news.notify_one();
    });

    ScriptHost host(gone);
    for (;;) {
        std::string line;
        {
            std::unique_lock lock(mutex);
            news.wait_for(lock, std::chrono::milliseconds(20), [&] { return !lines.empty() || gone; });
            if (gone) // also with requests left: nobody wants the answers
                break;
            if (!lines.empty()) {
                line = std::move(lines.front());
                lines.pop_front();
            }
        }
        if (line.empty()) {
            host.idle();
            continue;
        }
        const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line));
        const QJsonObject answer = request.isObject() ? host.handle(request.object()) : QJsonObject{{"error", "this is not a request"}, {"kind", "error"}};
        const QByteArray text = QJsonDocument(answer).toJson(QJsonDocument::Compact) + '\n';
        std::fwrite(text.data(), 1, size_t(text.size()), stdout);
        std::fflush(stdout);
    }
    host.close();
    reader.join();
}
