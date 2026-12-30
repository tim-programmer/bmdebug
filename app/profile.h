// Which functions take the time, from samples of the program counter.
#pragma once
#include "app/history.h"

#include <QHash>
#include <QString>
#include <functional>

struct CodePlace {
    QString function, file; // empty if unknown
    int line = 0;
};

class Profile {
public:
    // Reads as all ones while the core is halted, and as 0 if it does not have this.
    static const probe::Variable &counter(); // DWT_PCSR

    explicit Profile(std::function<CodePlace(uint32_t)> find) : m_find(std::move(find)) { }

    void take(const History &history); // counts what is new in there
    void clear();                      // starts counting over
    void forgetPlaces() { m_places.clear(); } // the program is another one

    struct Line {
        QString file;
        int line = 0; // 0: unknown, and then this is about one address
        uint32_t address = 0; // the most frequent one
        uint64_t samples = 0, most = 0;
    };
    struct Function {
        QString name;
        std::vector<Line> lines; // the most frequent one first
        uint64_t samples = 0;
    };
    struct Result {
        uint64_t samples = 0;
        std::vector<Function> functions; // the most frequent one first
        bool complete = true;    // false: not every address has been looked up. Ask again
        bool unsupported = false; // the core does not tell
    };
    Result all() { return sum(m_counts); }
    Result between(const History &history, double from, double to);

    using Counts = QHash<uint32_t, uint64_t>;
    const Counts &counts() const { return m_counts; }
    // Of a snapshot, whose history has that many samples, which are counted already.
    void restore(Counts counts, uint64_t samples);

private:
    static void count(Counts &counts, const History &history, uint64_t begin, uint64_t end);
    Result sum(const Counts &counts);

    std::function<CodePlace(uint32_t)> m_find;
    QHash<uint32_t, CodePlace> m_places;
    Counts m_counts;
    uint64_t m_next = 0;
};
