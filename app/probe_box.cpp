#include "app/probe_box.h"

#include <QGuiApplication>
#include <QSettings>
#include <QStandardItemModel>
#include <algorithm>
#include <exception>

ProbeBox::ProbeBox(QWidget *parent, bool keep) : QComboBox(parent), m_keep(keep)
{
    setObjectName(QStringLiteral("probe"));
    setSizeAdjustPolicy(QComboBox::AdjustToContents);
    const QString hint = tr("Choose a probe by serial number or USB port. Takes effect when you next connect.");
    connect(this, &QComboBox::currentTextChanged, this, [this, hint](const QString &text) {
        setToolTip(currentData().toString().isEmpty() ? hint : text + QLatin1Char('\n') + hint);
    });
    connect(this, &QComboBox::activated, this, [this] {
        const QString id = currentData().toString();
        if (id != m_chosen.value(int(m_kind)).id) // or it may say "not plugged in" now
            remember(id, currentText());
    });
    fill({}, false);
}

void ProbeBox::remember(const QString &id, const QString &name)
{
    m_chosen[int(m_kind)] = {id, name};
    if (!m_keep)
        return;
    QSettings settings;
    settings.setValue(key(), id);
    settings.setValue(key() + QStringLiteral("Name"), name);
}

void ProbeBox::choose(const QString &id, const QString &name)
{
    remember(id, name);
    fill({}, false);
}

void ProbeBox::setKind(probe::Endpoint::Kind kind)
{
    m_kind = kind;
    if (!m_chosen.contains(int(kind))) {
        const QSettings settings;
        m_chosen[int(kind)] = {settings.value(key()).toString(), settings.value(key() + QStringLiteral("Name")).toString()};
    }
    fill({}, false);
}

std::string ProbeBox::id() const { return m_chosen.value(int(m_kind)).id.toStdString(); }

void ProbeBox::fill(const std::vector<probe::ProbeInfo> &probes, bool looked)
{
    clear();
    addItem(tr("The only one"), QString());
    const auto addNote = [this](const QString &text, const QVariant &id = {}) {
        addItem(text, id);
        qobject_cast<QStandardItemModel *>(model())->item(count() - 1)->setEnabled(false);
    };
    const Choice chosen = m_chosen.value(int(m_kind));
    for (const auto &p : probes) {
        const QString id = QString::fromStdString(p.id), name = QString::fromStdString(p.name);
        const QString text = name.isEmpty() ? id : QStringLiteral("%1 – %2").arg(name, id);
        if (p.problem.empty())
            addItem(text, id);
        else
            addNote(tr("%1 (%2)").arg(text, QString::fromStdString(p.problem)), id);
    }
    if (looked && probes.empty())
        addNote(tr("None found"));
    if (!chosen.id.isEmpty() && findData(chosen.id) < 0) {
        const QString text = chosen.text.isEmpty() ? chosen.id : chosen.text;
        addItem(looked ? tr("%1 (not plugged in)").arg(text) : text, chosen.id);
    }
    setCurrentIndex(std::max(0, findData(chosen.id)));
}

void ProbeBox::refresh()
{
    QGuiApplication::setOverrideCursor(Qt::WaitCursor);
    std::vector<probe::ProbeInfo> probes;
    try {
        probes = probe::listProbes(m_kind);
    } catch (const std::exception &) { // then there are none to choose from
    }
    fill(probes, true);
    QGuiApplication::restoreOverrideCursor();
}

void ProbeBox::showPopup()
{
    refresh();
    QComboBox::showPopup();
}
