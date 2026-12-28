#include "app/mi.h"
#include "app/csv.h"
#include "app/history.h"
#include "app/spectrum.h"
#include "probe/rsp.h"
#include "probe/stream.h"
#include "probe/variables.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QTest>
#include <cmath>
#include <functional>
#include <numbers>

using probe::decodeWord;
using probe::Type;
using probe::Variable;

class UnitTest : public QObject {
    Q_OBJECT
private slots:
    void decode()
    {
        const uint32_t w = 0x80FF7F01;
        QCOMPARE(decodeWord({"", 0x100, Type::U8}, w), 1.0);
        QCOMPARE(decodeWord({"", 0x102, Type::I8}, w), -1.0);
        QCOMPARE(decodeWord({"", 0x102, Type::U16}, w), 33023.0);
        QCOMPARE(decodeWord({"", 0x102, Type::I16}, w), -32513.0);
        QCOMPARE(decodeWord({"", 0x100, Type::U32}, 0xFFFFFFFF), 4294967295.0);
        QCOMPARE(decodeWord({"", 0x100, Type::I32}, 0xFFFFFFFF), -1.0);
        QCOMPARE(decodeWord({"", 0x100, Type::F32}, 0x3FC00000), 1.5);
        QCOMPARE(decodeWord({"", 0x101, Type::U32, 4, 3}, 0x5000), 5.0);
        QCOMPARE(decodeWord({"", 0x101, Type::I32, 4, 3}, 0x5000), -3.0);
        QCOMPARE(decodeWord({"", 0x100, Type::U32, 0, 32}, 0xFFFFFFFF), 4294967295.0);
    }

    void paths()
    {
        using probe::TypeInfo;
        probe::Program p;
        p.types = {{TypeInfo::Kind::Scalar, "int16_t", 2, Type::I16, {}},
                   {TypeInfo::Kind::Struct, "pt", 6, Type::U32, {{"x", 0, 0, 0, 0}, {"xy", 4, 0, 0, 0}}},
                   {TypeInfo::Kind::Array, "pt[4]", 24, Type::U32, {}, 1, 4},
                   {TypeInfo::Kind::Unsupported, "double", 8, Type::U32, {}},
                   {TypeInfo::Kind::Scalar, "uint32_t", 4, Type::U32, {}}};
        p.variables = {{"a", "a", 0x100, 2}, {"ab", "ab", 0x200, 0}, {"d", "d", 0x300, 3}, {"odd", "odd", 0x402, 4}};
        QCOMPARE(p.find("a[3].xy")->address, 0x100u + 18 + 4);
        QCOMPARE(p.find("a[3].xy")->name, std::string("a[3].xy"));
        QCOMPARE(p.find("ab")->address, 0x200u);
        for (const char *bad : {"", "a", "a[4].x", "a[1]", "a[1].z", "a[1", "a[].x", "a[1].x.y", "d", "odd", "abc"})
            QVERIFY2(!p.find(bad), bad);
    }

    // Records f(t) with the timing the MCU-Link really has: 28 samples 83 us apart, then
    // one gap that is 14 us longer.
    static double record(History &h, const Variable &v, int count, double t, const std::function<double(double)> &f)
    {
        for (int i = 0; i < count; i++) {
            h.append({v}, std::vector<double>{t, f(t)});
            t += i % 28 == 27 ? 97e-6 : 83e-6;
        }
        return t;
    }

    void spectrumOfTones_data()
    {
        QTest::addColumn<double>("hz");
        QTest::addColumn<double>("tolerance"); // of the amplitude
        QTest::newRow("low") << 50.3 << 0.001;
        QTest::newRow("sixteenth") << 744.0 << 0.002;
        QTest::newRow("tenth") << 1191.0 << 0.01;
        QTest::newRow("quarter") << 2977.0 << 0.12;
    }

    void spectrumOfTones()
    {
        QFETCH(double, hz);
        QFETCH(double, tolerance);
        History h(16384);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        record(h, v, 9000, 5, [&](double t) { return 100 + 3 * std::sin(2 * std::numbers::pi * hz * t + 1); });
        const auto s = computeSpectrum(h, 0, h.end(), 8192);
        QVERIFY(s);
        QCOMPARE(s->amplitude.size(), size_t(4096));
        qInfo("%g Hz: found %.4f Hz, amplitude %.4f of 3", hz, s->peakHz, s->peakAmplitude);
        QVERIFY(std::abs(s->peakHz - hz) < s->binHz * 0.05);
        QVERIFY(std::abs(s->peakAmplitude / 3 - 1) < tolerance);
        QVERIFY(std::abs(s->mean - 100) < 0.1);
    }

    void spectrumStopsAtGaps()
    {
        History h(16384);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        const auto f = [](double t) { return std::sin(2 * std::numbers::pi * 200 * t); };
        const double t = record(h, v, 5000, 0, f);
        QCOMPARE(computeSpectrum(h, 0, h.end(), 4096)->amplitude.size(), size_t(2048));
        record(h, v, 200, t + 0.01, f);
        QVERIFY(!computeSpectrum(h, 0, h.end(), 4096)); // too short after the gap
        record(h, v, 1000, h.time(h.end() - 1) + 83e-6, f);
        QCOMPARE(computeSpectrum(h, 0, h.end(), 4096)->amplitude.size(), size_t(512));
        QCOMPARE(computeSpectrum(h, 0, 5000, 4096)->amplitude.size(), size_t(2048)); // looking back
        h.append({}, std::vector<double>{h.time(h.end() - 1) + 83e-6});              // no value
        QVERIFY(!computeSpectrum(h, 0, h.end(), 4096));
        QVERIFY(!computeSpectrum(History(8), 0, 0, 1024));
    }

    void spectrumOfConstant()
    {
        History h(1024);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        record(h, v, 600, 0, [](double) { return 7.0; });
        const auto s = computeSpectrum(h, 0, h.end(), 1024);
        QVERIFY(s && std::isfinite(s->peakHz) && s->peakAmplitude < 1e-9);
    }

    void streamFormats()
    {
        QCOMPARE(*probe::parseFormat("i2u4f4"), (std::vector<Type>{Type::I16, Type::U32, Type::F32}));
        QCOMPARE(probe::parseFormat("JScope_t4b1")->size(), size_t(2));
        QCOMPARE(probe::parseFormat("J-Scope_i1u1u2i4")->size(), size_t(4));
        for (const char *bad : {"", "Terminal", "i3", "i", "i2 i2", "JScope_", "i1i1i1i1i1i1i1i1i1"})
            QVERIFY2(!probe::parseFormat(bad), bad);
    }

    // Blocks of 24 frames, noticed up to 300 us late, from a firmware clock 0.25% slow.
    void frameClock()
    {
        const double rate = 47880;
        probe::FrameClock clock;
        double previous = 0, worst = 0;
        uint64_t next = 0;
        uint32_t noise = 1;
        for (uint64_t n = 24; n < 48000 * 10; n += 24) {
            noise = noise * 1664525 + 1013904223;
            clock.observe(7 + double(n) / rate + (noise >> 16) % 300 * 1e-6, n, next);
            for (; clock.ready() && next < n; next++) {
                const double t = clock.time(next);
                QVERIFY(t > previous);
                previous = t;
                if (n > 48000 * 5)
                    worst = std::max(worst, std::abs(t - 7 - double(next) / rate));
            }
            next = n;
        }
        qInfo("rate %.2f of %.0f, worst timing error %.0f us", clock.rate(), rate, worst * 1e6);
        QVERIFY(std::abs(clock.rate() / rate - 1) < 2e-4);
        QVERIFY(worst < 50e-6);
        QCOMPARE(clock.takeJump(), 0.0);
        // 100 ms go missing.
        for (uint64_t n = 48000 * 10; n < 48000 * 11; n += 24)
            clock.observe(7.1 + double(n) / rate, n, n);
        QVERIFY(std::abs(clock.takeJump() / (0.1 * rate) - 1) < 0.01);
    }

    void csv()
    {
        History h(8);
        const Variable f{"f", 0, Type::F32}, i{"m<1,\"x\">", 4, Type::I32}, u{"u", 8, Type::U32};
        h.setVariables({f, i, u});
        h.append({f, i}, std::vector<double>{0.5, double(0.1f), -2147483648.0});
        h.append({f, u}, std::vector<double>{1.0000000014, 1e-20, 4294967295.0});
        h.append({f, i, u}, std::vector<double>{2, INFINITY, 0, 1});
        QBuffer out;
        out.open(QIODevice::WriteOnly);
        QVERIFY(writeCsv(h, 0, 99, out));
        QCOMPARE(out.data(), QByteArray("time_s,f,\"m<1,\"\"x\"\">\",u\n"
                                        "0.500000000,0.1,-2147483648,\n"
                                        "1.000000001,1e-20,,4294967295\n"
                                        "2.000000000,inf,0,1\n"));
        QBuffer closed; // not open, so writing fails
        QTest::ignoreMessage(QtWarningMsg, "QIODevice::write (QBuffer): device not open");
        QVERIFY(!writeCsv(h, 0, 99, closed));
    }

    void machineInterface()
    {
        auto r = parseMi("12^done,bkpt={number=\"1\",line=\"81\",locations=[{n=\"1.1\"},{n=\"1.2\"}]},empty={},none=[]");
        QVERIFY(r.kind == MiRecord::Kind::Result && r.token == 12 && r.name == "done");
        const auto bkpt = r.data["bkpt"].toMap();
        QCOMPARE(bkpt["line"].toString(), "81");
        QCOMPARE(bkpt["locations"].toList()[1].toMap()["n"].toString(), "1.2");
        QVERIFY(r.data.contains("empty") && r.data["none"].toList().isEmpty());
        r = parseMi("*stopped,stack=[frame={level=\"0\"},frame={level=\"1\"}],text=\"a \\\"b\\\"\\n\\303\\251 \\\\\"");
        QVERIFY(r.kind == MiRecord::Kind::Exec && r.token == -1);
        QCOMPARE(r.data["stack"].toList()[1].toMap()["level"].toString(), "1");
        QCOMPARE(r.data["text"].toString(), QString::fromUtf8("a \"b\"\n\303\251 \\"));
        QCOMPARE(parseMi("~\"hi\\n\"").text, "hi\n");
        for (const char *odd : {"", "(gdb)", "^", "5", "^done,", "^done,a", "^done,a=", "^done,a={", "^done,a=[x", "^done,a=\"x", "=x,a=[b=", "^done,a=[}", "^done,a={]"})
            parseMi(odd); // must not hang or crash
        QCOMPARE(miQuote("a\"b\\"), QString("\"a\\\"b\\\\\""));
    }
    void gdbPackets()
    {
        using namespace probe::rsp;
        QCOMPARE(frame("OK"), std::string("$OK#9a"));
        std::string buffer = frame("a}b#c$*d") + "$0* #7a$x#00$par", payload;
        QVERIFY(unframe(buffer, payload) == Parse::Packet);
        QCOMPARE(payload, std::string("a}b#c$*d"));
        QVERIFY(unframe(buffer, payload) == Parse::Packet); // run-length encoded
        QCOMPARE(payload, std::string("0000"));
        QVERIFY(unframe(buffer, payload) == Parse::Corrupt);
        QVERIFY(unframe(buffer, payload) == Parse::Incomplete);
        QCOMPARE(buffer, std::string("$par"));
        QCOMPARE(hex(unhex("00ff10")), std::string("00ff10"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, unhex("zz"));
    }
    void csvSpeed()
    {
        History h;
        std::vector<Variable> vars;
        for (uint32_t i = 0; i < 8; i++)
            vars.push_back({"v" + std::to_string(i), 4 * i, i % 2 ? Type::F32 : Type::U32});
        h.setVariables(vars);
        std::vector<double> rows;
        for (int i = 0; i < 1 << 20; i++) {
            rows.push_back(i * 1e-4);
            for (int v = 0; v < 8; v++)
                rows.push_back(v % 2 ? double(float(std::sin(i + v))) : i * 1000.0);
        }
        h.append(vars, rows);
        QBuffer out;
        out.open(QIODevice::WriteOnly);
        QElapsedTimer t;
        t.start();
        QVERIFY(writeCsv(h, h.begin(), h.end(), out));
        qInfo("full history, 8 variables: %lld ms, %lld MB", t.elapsed(), out.size() >> 20);
    }

    void historyWraps()
    {
        History h(8);
        const Variable a{"a", 0, Type::U32};
        h.setVariables({a});
        for (int i = 0; i < 20; i++)
            h.append({a}, std::vector<double>{i * 0.1, double(i)});
        QCOMPARE(h.begin(), uint64_t(12));
        QCOMPARE(h.end(), uint64_t(20));
        QCOMPARE(h.value(0, 12), 12.0);
        QCOMPARE(h.find(1.55), uint64_t(16));
        QCOMPARE(h.find(0), uint64_t(12));
        QCOMPARE(h.find(99), uint64_t(20));
        h.clear();
        QVERIFY(h.empty());
    }

    void historyKeepsColumnsWhenSelectionChanges()
    {
        History h(8);
        const Variable a{"a", 0, Type::U32}, b{"b", 4, Type::U32};
        h.setVariables({a});
        h.append({a}, std::vector<double>{0, 10});
        h.setVariables({b, a});
        QVERIFY(std::isnan(h.value(0, 0)));
        QCOMPARE(h.value(1, 0), 10.0);
        h.append({a}, std::vector<double>{1, 11}); // was still on its way when b was added
        QVERIFY(std::isnan(h.value(0, 1)));
        QCOMPARE(h.value(1, 1), 11.0);
        h.append({b, a}, std::vector<double>{2, 20, 12});
        QCOMPARE(h.value(0, 2), 20.0);
        QCOMPARE(h.value(1, 2), 12.0);
    }
};

QTEST_GUILESS_MAIN(UnitTest)
#include "unit_test.moc"
