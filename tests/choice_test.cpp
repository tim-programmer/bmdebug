// Chooses between several J-Links in the window. Needs no hardware: they are imitations.
#include "app/main_window.h"
#include "app/probe_box.h"
#include "tests/fake_jlink.h"

#include <QApplication>
#include <QClipboard>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QStandardItemModel>
#include <QStandardPaths>
#include <QTest>
#include <QToolButton>
#include <libusb.h>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

using Kind = probe::Endpoint::Kind;

static QString texts(const ProbeBox &box)
{
    QStringList all;
    for (int i = 0; i < box.count(); i++)
        all << box.itemText(i) + (qobject_cast<QStandardItemModel *>(box.model())->item(i)->isEnabled() ? "" : "!");
    return all.join(" | ");
}

static void choose(ProbeBox &box, int index) // as the user does
{
    box.setCurrentIndex(index);
    emit box.activated(index);
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("choice-test");
    QSettings().clear();

    FakeJLink one, two;
    one.shift = two.shift = [](const probe::Bytes &, const probe::Bytes &out, size_t) { return out; }; // no target
    two.serial = "000087654321";
    two.port = 2;
    fakeJLinks = {&one, &two};
    {
        ProbeBox box;
        box.setKind(Kind::JLink);
        CHECK(texts(box) == "The only one" && box.id().empty());
        box.refresh();
        CHECK(texts(box) == "The only one | J-Link – 12345678 | J-Link – 87654321" && box.currentIndex() == 0);
        choose(box, 2);
        CHECK(box.id() == "87654321");
        two.denied = LIBUSB_ERROR_NOT_SUPPORTED;
        box.refresh();
        std::printf("      %s\n", qPrintable(texts(box)));
        CHECK(box.count() == 4 && texts(box).contains("usb:9-4.2 (") && texts(box).count('!') == 1);
        two.denied = 0;
        fakeJLinks = {&one};
        box.refresh();
        CHECK(texts(box) == "The only one | J-Link – 12345678 | J-Link – 87654321 (not plugged in)" && box.currentIndex() == 2);
        choose(box, 2);
        fakeJLinks = {};
        box.refresh();
        CHECK(texts(box) == "The only one | None found! | J-Link – 87654321 (not plugged in)");
        box.setKind(Kind::CmsisDap); // has a choice of its own
        CHECK(box.id().empty());
        box.setKind(Kind::JLink);
        CHECK(box.id() == "87654321");
    }
    {
        fakeJLinks = {&one, &two};
        MainWindow w;
        w.show();
        auto *box = w.findChild<ProbeBox *>("probe");
        w.setEndpoint(Kind::GdbServer);
        CHECK(box && QTest::qWaitFor([&] { return !box->isVisible(); }, 5000));
        w.setEndpoint(Kind::JLink);
        CHECK(QTest::qWaitFor([&] { return box->isVisible(); }, 5000));
        CHECK(box->id() == "87654321" && box->currentText() == "J-Link – 87654321"); // from the last time
        CHECK(box->toolTip().contains("87654321"));
        CHECK(w.openElf(TEST_DATA "/kernel.elf"));
        w.start();
        CHECK(QTest::qWaitFor([&] { return !two.speeds.empty(); }, 5000));
        w.stop();
        CHECK(one.speeds.empty() && one.transfers == 0);
        box->refresh();
        choose(*box, 1);
        two.speeds.clear();
        w.start();
        CHECK(QTest::qWaitFor([&] { return !one.speeds.empty(); }, 5000));
        w.stop();
        CHECK(two.speeds.empty());
        // The log tells what happened, and can be copied.
        auto *text = w.findChild<QPlainTextEdit *>("logText");
        auto *button = w.findChild<QPushButton *>("logCopy");
        w.start();
        CHECK(QTest::qWaitFor([&] { return w.status().state == probe::LiveSampler::State::Failed; }, 8000));
        auto *title = w.findChild<QLabel *>("plotTitle");
        CHECK(QTest::qWaitFor([&] { return title && title->isVisible() && title->text().contains("failed"); }, 2000));
        for (auto *b : w.findChild<QWidget *>("plotHint")->findChildren<QToolButton *>())
            if (b->text() == "Show log" && b->isVisible())
                b->click();
        CHECK(text->isVisible());
        button->click();
        const QString log = QGuiApplication::clipboard()->text();
        std::printf("%s\n", qPrintable(log));
        CHECK(log.startsWith("bmdebug ") && log.contains(" on ") && log.contains(text->toPlainText()));
        CHECK(log.contains("Opened ") && log.contains("Connecting: J-Link 12345678, SWD at"));
        CHECK(log.contains("Could not connect: ") && log.contains("Stopped after "));
        CHECK(text->blockCount() < 40); // not once for each attempt
        if (argc > 1) {
            box->refresh();
            w.grab().save(QString(argv[1]) + "/choice.png");
        }
    }
    CHECK(!one.opened && !two.opened);
    fakeJLinks = {};
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
